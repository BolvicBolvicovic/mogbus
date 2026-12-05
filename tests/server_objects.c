/* Server objects: every transport is a caller-owned struct with init/step/stop/close
 * and no process-global state, so one process can host several servers and drive
 * them from its own loop. These tests run the servers in-process. */
#define _GNU_SOURCE
#include "vtest.h"
#include "build_config.h"
#include "device/device.h"
#include "modbus/ascii.h"
#include "modbus/bytes.h"
#include "modbus/pdu.h"
#include "modbus/rtu.h"
#include "net/ascii_server.h"
#include "net/ascii_tcp_server.h"
#include "net/rtu_server.h"
#include "net/rtu_tcp_server.h"
#include "net/tcp_server.h"
#include "tests/tests_utils/test_support.h"
#if WITH_TLS && !defined(_WIN32)
#include "tests/tests_utils/tls_client.h"
#endif
#include "vlib/arena.h"
#include "os/os_time.h"
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

enum
{
	PUMP_TIMEOUT_MS = 2000,
};

/* Steps both TCP servers (either may be NULL) until fd is readable. */
static bool
pump_tcp(tcp_server_t* a, tcp_server_t* b, int fd)
{
	u64 deadline = os_now_ms() + PUMP_TIMEOUT_MS;

	while (os_now_ms() < deadline)
	{
		struct pollfd pfd = { .fd = fd, .events = POLLIN };

		if (a)
			(void)tcp_server_step(a, 1);
		if (b)
			(void)tcp_server_step(b, 1);
		if (poll(&pfd, 1, 0) > 0)
			return true;
	}
	return false;
}

static bool
read_holding_tcp(tcp_server_t* a, tcp_server_t* b, int fd, u16 tid, u16* value)
{
	u8	req[] = { FC_READ_HOLDING_REGISTERS, 0x00, 0x00, 0x00, 0x01 };
	u8	resp[MODBUS_MAX_PDU];
	u32	len = 0;

	if (!ts_mbap_send(fd, 1, tid, req, sizeof(req)) ||
	    !pump_tcp(a, b, fd) ||
	    !ts_mbap_recv(fd, 1, tid, resp, &len, 1000) ||
	    len != 4 ||
	    resp[0] != FC_READ_HOLDING_REGISTERS)
		return false;
	*value = (u16)((resp[2] << 8) | resp[3]);
	return true;
}

/* DEFER callbacks for the servers. Every close is idempotent, but none may run on a struct whose
 * init was never reached, so each is registered right after a successful init. */
static void
close_tcp(void* s)
{
	tcp_server_close(s);
}

static void
close_rtu(void* s)
{
	rtu_server_close(s);
}

static void
close_ascii(void* s)
{
	ascii_server_close(s);
}

static void
close_rtu_tcp(void* s)
{
	rtu_tcp_server_close(s);
}

static void
close_ascii_tcp(void* s)
{
	ascii_tcp_server_close(s);
}

static tcp_server_options_t
tcp_options(device_t** devs, u32 count, u16 port)
{
	return (tcp_server_options_t){
		.bind_address = "127.0.0.1",
		.port = port,
		.seed = 1,
		.devices = devs,
		.device_count = count,
	};
}

TEST(ServerObjectsTwoTcpServersInOneProcess)
{
	arena_t*		arena = ARENA_ALLOC();
	device_t*		dev_a = ts_make_holding_device(arena, 1, 0x1111);
	device_t*		dev_b = ts_make_holding_device(arena, 1, 0x2222);
	tcp_server_t	sa;
	tcp_server_t	sb;
	tcp_server_options_t	oa = tcp_options(&dev_a, 1, ts_free_port());
	tcp_server_options_t	ob = tcp_options(&dev_b, 1, ts_free_port());
	u16			va = 0;
	u16			vb = 0;
	int			ca;
	int			cb;

	DEFER(ts_defer_arena_release, &arena);
	ASSERT_EQ(dev_a != NULL && dev_b != NULL);
	ASSERT_EQ(oa.port != 0 && ob.port != 0 && oa.port != ob.port);
	ASSERT_EQ(tcp_server_init(&sa, &oa), MOGBUS_OK);
	DEFER(close_tcp, &sa);
	ASSERT_EQ(tcp_server_init(&sb, &ob), MOGBUS_OK);
	DEFER(close_tcp, &sb);
	ca = ts_connect_loopback(oa.port, AF_INET, 1000);
	DEFER(ts_defer_close_fd, &ca);
	cb = ts_connect_loopback(ob.port, AF_INET, 1000);
	DEFER(ts_defer_close_fd, &cb);
	ASSERT_EQ(ca >= 0 && cb >= 0);

	/* Each server answers from its own device, stepped alternately by the test. */
	for (u16 tid = 1; tid <= 3; tid++)
	{
		ASSERT_EQ(read_holding_tcp(&sa, &sb, ca, tid, &va));
		ASSERT_EQ(read_holding_tcp(&sa, &sb, cb, tid, &vb));
		ASSERT_EQ(va, 0x1111);
		ASSERT_EQ(vb, 0x2222);
	}

	/* Stopping one leaves the other serving. */
	tcp_server_stop(&sa);
	ASSERT_EQ(tcp_server_step(&sa, 0), MOGBUS_STEP_DONE);
	ASSERT_EQ(read_holding_tcp(NULL, &sb, cb, 9, &vb));
	ASSERT_EQ(vb, 0x2222);
}

TEST(ServerObjectsStepZeroIsNonblockingAndWaitIsBounded)
{
	arena_t*		arena = ARENA_ALLOC();
	device_t*		dev   = ts_make_holding_device(arena, 1, 1);
	tcp_server_t	s;
	tcp_server_options_t	o = tcp_options(&dev, 1, ts_free_port());
	u64			t0;
	u64			elapsed;

	DEFER(ts_defer_arena_release, &arena);
	ASSERT_EQ(dev != NULL && o.port != 0);
	ASSERT_EQ(tcp_server_init(&s, &o), MOGBUS_OK);
	DEFER(close_tcp, &s);

	t0 = os_now_ms();
	for (u32 i = 0; i < 20; i++)
		ASSERT_EQ(tcp_server_step(&s, 0), MOGBUS_STEP_CONTINUE);
	elapsed = os_now_ms() - t0;
	ASSERT_EQ(elapsed < 100);	/* idle servers would otherwise wait 1 s per step */

	t0 = os_now_ms();
	ASSERT_EQ(tcp_server_step(&s, 60), MOGBUS_STEP_CONTINUE);
	elapsed = os_now_ms() - t0;
	ASSERT_EQ(elapsed >= 40 && elapsed < 500);
}

TEST(ServerObjectsStopEndsSteppingAndCloseIsIdempotent)
{
	arena_t*		arena = ARENA_ALLOC();
	device_t*		dev   = ts_make_holding_device(arena, 1, 1);
	tcp_server_t	s;
	tcp_server_t	again;
	tcp_server_options_t	o = tcp_options(&dev, 1, ts_free_port());
	u64			t0;

	DEFER(ts_defer_arena_release, &arena);
	ASSERT_EQ(dev != NULL && o.port != 0);
	ASSERT_EQ(tcp_server_init(&s, &o), MOGBUS_OK);
	DEFER(close_tcp, &s);
	ASSERT_EQ(tcp_server_step(&s, 0), MOGBUS_STEP_CONTINUE);
	tcp_server_stop(&s);
	t0 = os_now_ms();
	ASSERT_EQ(tcp_server_step(&s, -1), MOGBUS_STEP_DONE);
	ASSERT_EQ(os_now_ms() - t0 < 200);	/* does not wait for the poll timeout */
	tcp_server_close(&s);
	tcp_server_close(&s);

	/* The listener is really gone: the same port can be bound again. */
	ASSERT_EQ(tcp_server_init(&again, &o), MOGBUS_OK);
	DEFER(close_tcp, &again);
}

TEST(ServerObjectsInitFailureReportsAndLeavesNothingOpen)
{
	arena_t*		arena = ARENA_ALLOC();
	device_t*		dev   = ts_make_holding_device(arena, 1, 1);
	tcp_server_t	first;
	tcp_server_t	second;
	tcp_server_options_t	o = tcp_options(&dev, 1, ts_free_port());

	DEFER(ts_defer_arena_release, &arena);
	ASSERT_EQ(tcp_server_init(&first, &o), MOGBUS_OK);
	DEFER(close_tcp, &first);
	ASSERT_EQ(tcp_server_init(&second, &o), MOGBUS_ERR_LISTEN);	/* port in use */
	tcp_server_close(&second);
}

#ifndef _WIN32	/* a forked child and SIGTERM; the binary's stop request is covered by tcp_server.c */
static tcp_server_t* volatile g_child_server;

/* arg: a pid_t*, 0 when there is nothing to kill or the child is reaped. */
static void
kill_child(void* arg)
{
	pid_t* pid = arg;

	if (*pid > 0)
	{
		kill(*pid, SIGKILL);
		waitpid(*pid, NULL, 0);
	}
	*pid = 0;
}

static void
child_on_term(int signo)
{
	(void)signo;
	tcp_server_stop(g_child_server);
}

TEST(ServerObjectsRunReturnsPromptlyWhenHostStopsFromSignalHandler)
{
	arena_t*		arena = ARENA_ALLOC();
	device_t*		dev   = ts_make_holding_device(arena, 1, 1);
	tcp_server_options_t	o = tcp_options(&dev, 1, ts_free_port());
	pid_t			pid;
	int			probe;
	int			status = 0;
	u64			t0;

	DEFER(ts_defer_arena_release, &arena);
	ASSERT_EQ(dev != NULL && o.port != 0);
	pid = fork();
	ASSERT_EQ(pid >= 0);
	DEFER(kill_child, &pid);	/* the child never returns: it ends with _exit() */
	if (pid == 0)
	{
		tcp_server_t	server;
		struct sigaction	sa = { 0 };

		/* Same arrangement as the binary: the host owns the handler. */
		g_child_server = &server;
		sa.sa_handler = child_on_term;
		sigaction(SIGTERM, &sa, NULL);
		_exit(tcp_server_run(&server, &o) == MOGBUS_OK ? 0 : 3);
	}

	probe = -1;
	for (u32 i = 0; i < 200 && probe < 0; i++)	/* wait for the child's listener */
	{
		probe = ts_connect_loopback(o.port, AF_INET, 200);
		if (probe < 0)
			usleep(10000);
	}
	DEFER(ts_defer_close_fd, &probe);
	ASSERT_EQ(probe >= 0);
	usleep(50000);	/* let the child accept and enter poll() */
	t0 = os_now_ms();
	kill(pid, SIGTERM);
	ASSERT_EQ(ts_wait_pid(pid, &status, 1000));
	pid = 0;
	ASSERT_EQ(WIFEXITED(status) && WEXITSTATUS(status) == 0);
	ASSERT_EQ(os_now_ms() - t0 < 500);
}

#endif

static bool
rtu_exchange(rtu_server_t** servers, u32 n, int fd, u8 unit, u16* value)
{
	u8	req[] = { FC_READ_HOLDING_REGISTERS, 0x00, 0x00, 0x00, 0x01 };
	u8	resp[MODBUS_MAX_PDU];
	u8	addr = 0;
	u32	len = 0;
	u64	deadline = os_now_ms() + PUMP_TIMEOUT_MS;

	if (!ts_rtu_send(fd, unit, req, sizeof(req), true))
		return false;
	while (os_now_ms() < deadline)
	{
		struct pollfd pfd = { .fd = fd, .events = POLLIN };

		for (u32 i = 0; i < n; i++)
			(void)rtu_server_step(servers[i], 1);
		if (poll(&pfd, 1, 0) > 0)
			break;
	}
	if (!ts_rtu_recv(fd, &addr, resp, &len, 500, true) ||
	    addr != unit ||
	    len != 4)
		return false;
	*value = (u16)((resp[2] << 8) | resp[3]);
	return true;
}

#ifndef _WIN32	/* byte-stream fd modes do not exist on Windows */
TEST(ServerObjectsTwoRtuServersSteppedFromHostEndOnEofOrStop)
{
	arena_t*		arena = ARENA_ALLOC();
	device_t*		dev_a = ts_make_holding_device(arena, 1, 0xAAAA);
	device_t*		dev_b = ts_make_holding_device(arena, 1, 0xBBBB);
	int			pa[2];
	int			pb[2];
	rtu_server_t	sa;
	rtu_server_t	sb;
	rtu_server_t*		both[2] = { &sa, &sb };
	rtu_server_options_t	oa = { .seed = 1, .frame_gap_ms = 2, .devices = &dev_a, .device_count = 1 };
	rtu_server_options_t	ob = { .seed = 1, .frame_gap_ms = 2, .devices = &dev_b, .device_count = 1 };
	u16			va = 0;
	u16			vb = 0;

	DEFER(ts_defer_arena_release, &arena);
	ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM, 0, pa), 0);
	DEFER(ts_defer_close_fd, &pa[1]);	/* pa[0] is closed by the test: the peer's EOF is what it checks */
	ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM, 0, pb), 0);
	DEFER(ts_defer_close_fd, &pb[0]);
	DEFER(ts_defer_close_fd, &pb[1]);
	oa.fd = pa[1];
	ob.fd = pb[1];
	ASSERT_EQ(rtu_server_init(&sa, &oa), MOGBUS_OK);
	DEFER(close_rtu, &sa);
	ASSERT_EQ(rtu_server_init(&sb, &ob), MOGBUS_OK);
	DEFER(close_rtu, &sb);

	ASSERT_EQ(rtu_exchange(both, 2, pa[0], 1, &va));
	ASSERT_EQ(rtu_exchange(both, 2, pb[0], 1, &vb));
	ASSERT_EQ(va == 0xAAAA && vb == 0xBBBB);

	/* Peer EOF ends only that server; stop ends the other. */
	close(pa[0]);
	{
		s32 rc = MOGBUS_STEP_CONTINUE;

		for (u32 i = 0; i < 50 && rc == MOGBUS_STEP_CONTINUE; i++)
			rc = rtu_server_step(&sa, 10);
		ASSERT_EQ(rc, MOGBUS_STEP_DONE);
	}
	ASSERT_EQ(rtu_server_step(&sb, 0), MOGBUS_STEP_CONTINUE);
	rtu_server_stop(&sb);
	ASSERT_EQ(rtu_server_step(&sb, 0), MOGBUS_STEP_DONE);
	rtu_server_close(&sa);
	rtu_server_close(&sa);
}
#endif

#ifndef _WIN32	/* byte-stream fd modes do not exist on Windows */
TEST(ServerObjectsAsciiServerSteppedFromHost)
{
	arena_t*		arena = ARENA_ALLOC();
	device_t*		dev   = ts_make_holding_device(arena, 1, 0x0A0B);
	int			fds[2];
	ascii_server_t	s;
	ascii_server_options_t	o = { .seed = 1, .devices = &dev, .device_count = 1 };
	u8			req[] = { FC_READ_HOLDING_REGISTERS, 0x00, 0x00, 0x00, 0x01 };
	u8			resp[MODBUS_MAX_PDU];
	u8			addr = 0;
	u32			len = 0;
	u64			deadline = os_now_ms() + PUMP_TIMEOUT_MS;

	DEFER(ts_defer_arena_release, &arena);
	ASSERT_EQ(dev != NULL);
	ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM, 0, fds), 0);
	DEFER(ts_defer_close_fd, &fds[0]);
	DEFER(ts_defer_close_fd, &fds[1]);
	o.fd = fds[1];
	ASSERT_EQ(ascii_server_init(&s, &o), MOGBUS_OK);
	DEFER(close_ascii, &s);
	ASSERT_EQ(ts_ascii_send(fds[0], 1, req, sizeof(req), true));
	while (os_now_ms() < deadline)
	{
		struct pollfd pfd = { .fd = fds[0], .events = POLLIN };

		ASSERT_EQ(ascii_server_step(&s, 1), MOGBUS_STEP_CONTINUE);
		if (poll(&pfd, 1, 0) > 0)
			break;
	}
	ASSERT_EQ(ts_ascii_recv_response(fds[0], &addr, resp, &len, 500, true));
	ASSERT_EQ(addr == 1 && len == 4 && resp[2] == 0x0A && resp[3] == 0x0B);

	ascii_server_stop(&s);
	ASSERT_EQ(ascii_server_step(&s, -1), MOGBUS_STEP_DONE);
	ascii_server_close(&s);
	ascii_server_close(&s);
}
#endif

TEST(ServerObjectsRtuTcpAndAsciiTcpStopAndReopen)
{
	arena_t*			arena = ARENA_ALLOC();
	device_t*			dev   = ts_make_holding_device(arena, 1, 1);
	rtu_tcp_server_t		r;
	ascii_tcp_server_t	a;
	rtu_tcp_server_options_t	ro = { .bind_address = "127.0.0.1", .port = ts_free_port(),
					       .seed = 1, .devices = &dev, .device_count = 1 };
	ascii_tcp_server_options_t	ao = { .bind_address = "127.0.0.1", .port = ts_free_port(),
					       .seed = 1, .devices = &dev, .device_count = 1 };
	u64				t0;

	DEFER(ts_defer_arena_release, &arena);
	ASSERT_EQ(rtu_tcp_server_init(&r, &ro), MOGBUS_OK);
	DEFER(close_rtu_tcp, &r);
	ASSERT_EQ(ascii_tcp_server_init(&a, &ao), MOGBUS_OK);
	DEFER(close_ascii_tcp, &a);
	t0 = os_now_ms();
	for (u32 i = 0; i < 10; i++)
	{
		ASSERT_EQ(rtu_tcp_server_step(&r, 0), MOGBUS_STEP_CONTINUE);
		ASSERT_EQ(ascii_tcp_server_step(&a, 0), MOGBUS_STEP_CONTINUE);
	}
	ASSERT_EQ(os_now_ms() - t0 < 100);
	rtu_tcp_server_stop(&r);
	ascii_tcp_server_stop(&a);
	ASSERT_EQ(rtu_tcp_server_step(&r, -1), MOGBUS_STEP_DONE);
	ASSERT_EQ(ascii_tcp_server_step(&a, -1), MOGBUS_STEP_DONE);
	rtu_tcp_server_close(&r);
	rtu_tcp_server_close(&r);
	ascii_tcp_server_close(&a);
	ascii_tcp_server_close(&a);

	ASSERT_EQ(rtu_tcp_server_init(&r, &ro), MOGBUS_OK);
	ASSERT_EQ(ascii_tcp_server_init(&a, &ao), MOGBUS_OK);
}

#if WITH_TLS && !defined(_WIN32)	/* forked TLS clients; the session pools are not platform code */
#define TLS_CA		"tests/tls/ca.pem"
#define TLS_CERT	"tests/tls/server.pem"
#define TLS_KEY		"tests/tls/server.key"
#define TLS_CLIENT_CERT	"tests/tls/client.pem"
#define TLS_CLIENT_KEY	"tests/tls/client.key"

/* arg: a pid_t[2], an entry 0 when the child is reaped. */
static void
kill_tls_children(void* arg)
{
	pid_t* pids = arg;

	for (u32 i = 0; i < 2; i++)
		kill_child(&pids[i]);
}

/* Runs in a forked child: the blocking TLS client needs the parent's loop to
 * keep stepping the servers while it handshakes. */
static void
tls_child(u16 port, u16 expected)
{
	tls_client_t	client = { .fd = -1, .ssl = NULL };
	u8		req[] = { FC_READ_HOLDING_REGISTERS, 0x00, 0x00, 0x00, 0x01 };
	u8		frame[MBAP_MAX_FRAME];
	u8		raw[MBAP_HEADER_SIZE + 4];
	u32		n = ts_mbap_encode(frame, 1, 7, req, sizeof(req));
	bool		ok;

	ok = tls_client_open(port, TLS_CLIENT_CERT, TLS_CLIENT_KEY, TLS_CA, &client) &&
	     tls_client_write_all(&client, frame, MBAP_HEADER_SIZE + (n - MBAP_HEADER_SIZE)) &&
	     tls_client_read_exact(&client, raw, sizeof(raw)) &&
	     raw[MBAP_HEADER_SIZE] == FC_READ_HOLDING_REGISTERS &&
	     (u16)((raw[MBAP_HEADER_SIZE + 2] << 8) | raw[MBAP_HEADER_SIZE + 3]) == expected;
	tls_client_close(&client);
	_exit(ok ? 0 : 1);
}

TEST(ServerObjectsTwoTlsServersInOneProcessKeepSeparateSessionPools)
{
	arena_t*		arena = ARENA_ALLOC();
	device_t*		dev_a = ts_make_holding_device(arena, 1, 0x1234);
	device_t*		dev_b = ts_make_holding_device(arena, 1, 0x5678);
	tcp_server_t	sa;
	tcp_server_t	sb;
	tcp_server_options_t	oa = tcp_options(&dev_a, 1, ts_free_port());
	tcp_server_options_t	ob = tcp_options(&dev_b, 1, ts_free_port());
	pid_t			pids[2] = { 0, 0 };
	bool			done[2] = { false, false };
	bool			ok[2]   = { false, false };
	u64			deadline = os_now_ms() + 5000;

	oa.tls_enabled = ob.tls_enabled = true;
	oa.tls = (net_tls_config_t){ .certificate = TLS_CERT, .private_key = TLS_KEY,
				     .ca_certificate = TLS_CA,
				     .require_client_certificate = true };
	ob.tls = oa.tls;
	DEFER(ts_defer_arena_release, &arena);
	ASSERT_EQ(dev_a != NULL && dev_b != NULL);
	ASSERT_EQ(tcp_server_init(&sa, &oa), MOGBUS_OK);
	DEFER(close_tcp, &sa);
	ASSERT_EQ(tcp_server_init(&sb, &ob), MOGBUS_OK);
	DEFER(close_tcp, &sb);
	DEFER(kill_tls_children, pids);

	pids[0] = fork();
	ASSERT_EQ(pids[0] >= 0);
	if (pids[0] == 0)
		tls_child(oa.port, 0x1234);
	pids[1] = fork();
	ASSERT_EQ(pids[1] >= 0);
	if (pids[1] == 0)
		tls_child(ob.port, 0x5678);

	while ((!done[0] || !done[1]) && os_now_ms() < deadline)
	{
		(void)tcp_server_step(&sa, 1);
		(void)tcp_server_step(&sb, 1);
		for (u32 i = 0; i < 2; i++)
		{
			int status = 0;

			if (!done[i] && waitpid(pids[i], &status, WNOHANG) == pids[i])
			{
				done[i] = true;
				pids[i] = 0;
				ok[i] = WIFEXITED(status) && WEXITSTATUS(status) == 0;
			}
		}
	}
	ASSERT_EQ(ok[0] && ok[1]);
}
#endif
