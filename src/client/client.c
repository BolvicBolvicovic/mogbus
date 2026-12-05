/**
 * @file
 * @brief Modbus client transport: framing, connection handling, deadlines and retries.
 *
 * One request is a small state machine (connect, TLS handshake, send, receive) advanced by
 * client_step() without ever blocking; client_request() is client_begin() plus client_step()
 * until it is done, waiting on client_wait_entry() in between. Stream carriers (TCP, serial)
 * are closed on a timeout so a late reply can never be taken for the next one; datagram
 * carriers drop what arrives before a request is sent.
 */
#include "client/client.h"
#include "modbus/ascii.h"
#include "modbus/bytes.h"
#include "modbus/mbap.h"
#include "modbus/pdu.h"
#include "modbus/rtu.h"
#include "net/net_tls.h"
#include "os/os_socket.h"
#include "os/os_time.h"
#include "os/os_wait.h"
#include "util/log.h"
#include "util/mode.h"
#include "vlib/arena.h"
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

/** @brief Defaults and sizes of a client. */
enum
{
	CLIENT_DEFAULT_TIMEOUT_MS = 1000,
	CLIENT_HOST_MAX		  = 256,
	CLIENT_ADDR_MAX		  = 4,
	CLIENT_TLS_PORT		  = 802,
	CLIENT_PATH_MAX		  = 128,
	CLIENT_ERROR_MAX	  = 256,
};

/** @brief Result of looking for the reply at the start of the receive buffer. */
enum
{
	PARSE_MORE  = 0,	/* incomplete */
	PARSE_REPLY = 1,	/* the reply to this request */
	PARSE_SKIP  = 2,	/* a frame that is not ours (stale, other unit): consume and go on */
	PARSE_BAD   = -1,	/* malformed */
};

/** @brief Where the request in flight is; every state but OP_IDLE is advanced by client_step(). */
enum
{
	OP_IDLE,
	OP_CONNECT,	/* serial open, or name resolution */
	OP_OPEN,	/* start connecting to addrs[op_addr] */
	OP_CONNECTING,	/* waiting for the socket to become writable */
	OP_HANDSHAKE,	/* TLS */
	OP_SEND,
	OP_RECV,
};

/**
 * @brief One client: its arena (which holds this struct), settings, descriptor and receive buffer.
 *
 * The tag is the public handle's (`mogbus_client_t` in include/mogbus.h), so a handle is a client
 * without a cast.
 */
struct mogbus_client_t
{
	arena_t*	arena;
	client_options_t o;
	char		host[CLIENT_HOST_MAX];
	char		path[CLIENT_PATH_MAX];
	os_addr_t	addrs[CLIENT_ADDR_MAX];	/* the literal, or what the last resolve returned */
	u32		addr_count;
	bool		literal;	/* host is an IP literal: never resolved */
	net_tls_ctx_t	tls_ctx;
	net_tls_conn_t*	tls;		/* the session of the connected socket, or NULL */
	bool		tls_retry;	/* the last TLS read/write wants the socket first */
	char		tls_name[CLIENT_HOST_MAX];
	os_socket_t	sock;
	os_serial_t	ser;
	os_serial_t	slave;		/* unused PTY slave of os_serial_open() */
	bool		connected;
	u16		tid;
	u8		exception;
	u32		rx_len;
	u8		rx[MODBUS_ASCII_MAX_FRAME];
	u8		decoded[MODBUS_MAX_PDU + 2];
	char		error[CLIENT_ERROR_MAX];
	/* the request in flight */
	u8		op;
	u8		op_unit;
	bool		op_broadcast;
	bool		op_started;	/* a byte of the reply has arrived */
	u32		op_attempts;	/* attempts left after the current one */
	u32		op_addr;	/* index into addrs of the address being tried */
	u32		op_req_len;
	u32		op_frame_len;
	u32		op_sent;
	u64		op_deadline;	/* of the attempt */
	u64		op_conn_deadline; /* of the address being tried */
	u64		op_last_byte_ms;
	u8		op_req[MODBUS_MAX_PDU];
	u8		op_frame[MODBUS_ASCII_MAX_FRAME];
};

/* client_new() has no client to own its message, so each thread keeps the last one. */
static _Thread_local char detached_error[CLIENT_ERROR_MAX];

const char*
client_detached_error(void)
{
	return detached_error;
}

void
client_detached_errorf(const char* fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	vsnprintf(detached_error, sizeof(detached_error), fmt, ap);
	va_end(ap);
}

const char*
client_error(const client_t* c)
{
	return c ? c->error : "";
}

u8
client_exception(const client_t* c)
{
	return c ? c->exception : 0;
}

static mogbus_result_t __attribute__((format(printf, 3, 4)))
fail(client_t* c, mogbus_result_t status, const char* fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	vsnprintf(c->error, sizeof(c->error), fmt, ap);
	va_end(ap);
	return status;
}

void
client_set_error(client_t* c, const char* fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	vsnprintf(c->error, sizeof(c->error), fmt, ap);
	va_end(ap);
}

static inline bool
is_serial(const client_t* c)
{
	return mode_is(c->o.mode, MODE_SERIAL);
}

static inline bool
is_datagram(const client_t* c)
{
	return mode_is(c->o.mode, MODE_UDP);
}

static inline bool
is_rtu(const client_t* c)
{
	return mode_is(c->o.mode, MODE_RTU);
}

static inline bool
is_ascii(const client_t* c)
{
	return mode_is(c->o.mode, MODE_ASCII);
}

mogbus_result_t
client_new(const client_options_t* options, client_t** out)
{
	arena_t*	arena;
	client_t*	c;
	const char*	host;
	mogbus_result_t	status = MOGBUS_ERR_INVALID;

	detached_error[0] = '\0';
	*out = NULL;
	if (!options)
	{
		client_detached_errorf("options are required");
		return MOGBUS_ERR_INVALID;
	}
	if (!mode_is(options->mode, MODE_CLIENT))
	{
		client_detached_errorf("mode %d is not a client mode", (int)options->mode);
		return MOGBUS_ERR_INVALID;
	}
	if (options->tls && options->mode != MOGBUS_MODE_TCP)
	{
		client_detached_errorf("TLS is only available in the tcp mode");
		return MOGBUS_ERR_INVALID;
	}
	if (options->tls && !net_tls_supported())
	{
		client_detached_errorf("TLS is not available: built without TLS support");
		return MOGBUS_ERR_UNSUPPORTED;
	}
	arena = ARENA_ALLOC();
	c     = arena ? ARENA_PUSH_ARRAY_ALIGNED(arena, client_t, 1, 16) : NULL;
	if (!c)
	{
		if (arena)
			arena_release(arena);
		client_detached_errorf("out of memory");
		return MOGBUS_ERR_NOMEM;
	}
	c->arena = arena;
	c->o     = *options;
	c->sock  = OS_SOCKET_INVALID;
	c->ser   = OS_SERIAL_INVALID;
	c->slave = OS_SERIAL_INVALID;
	if (c->o.timeout_ms == 0)
		c->o.timeout_ms = CLIENT_DEFAULT_TIMEOUT_MS;

	if (is_serial(c))
	{
		if (!options->path ||
		    options->path[0] == '\0' ||
		    strlen(options->path) >= sizeof(c->path))
		{
			client_detached_errorf("serial modes need a device path of 1 to %zu characters",
					       sizeof(c->path) - 1);
			goto bad;
		}
		if (!os_serial_supported())
		{
			client_detached_errorf("serial lines are not supported on this platform");
			status = MOGBUS_ERR_UNSUPPORTED;
			goto bad;
		}
		if ((options->data_bits != 7 && options->data_bits != 8) ||
		    (is_rtu(c) && options->data_bits != 8) ||
		    (options->stop_bits != 1 && options->stop_bits != 2) ||
		    options->parity > PARITY_SPACE ||
		    (options->baud != 0 && !os_baud_is_standard(options->baud)))
		{
			client_detached_errorf("invalid serial line settings (8 data bits for RTU, 7 or 8 "
					       "for ASCII, 1 or 2 stop bits, a standard baud rate)");
			goto bad;
		}
		snprintf(c->path, sizeof(c->path), "%s", options->path);
		*out = c;
		return MOGBUS_OK;
	}

	host = options->host ? options->host : "127.0.0.1";
	if (options->port == 0 && options->tls)
		c->o.port = CLIENT_TLS_PORT;
	if (c->o.port == 0)
	{
		client_detached_errorf("a port is required");
		goto bad;
	}
	c->literal = strlen(host) < sizeof(c->host) && os_addr_parse(&c->addrs[0], host, c->o.port);
	if (strlen(host) >= sizeof(c->host) ||
	    (!c->literal && !os_host_name_valid(host)))
	{
		client_detached_errorf("host '%s' is not an IP address or a host name", host);
		goto bad;
	}
	c->addr_count = c->literal ? 1 : 0;
	snprintf(c->host, sizeof(c->host), "%s", host);
	if (options->tls)
	{
		const char*		name = options->tls_server_name ? options->tls_server_name : host;
		net_tls_client_config_t	config = { .ca_certificate = options->tls_ca_file,
						   .certificate    = options->tls_cert_file,
						   .private_key    = options->tls_key_file,
						   .verify         = options->tls_verify };

		if (strlen(name) >= sizeof(c->tls_name))
		{
			client_detached_errorf("TLS server name is longer than %zu characters",
					       sizeof(c->tls_name) - 1);
			goto bad;
		}
		snprintf(c->tls_name, sizeof(c->tls_name), "%s", name);
		if (!net_tls_client_ctx_init(&c->tls_ctx, &config))
		{
			client_detached_errorf("TLS: %s", c->tls_ctx.error);
			goto bad;
		}
	}
	*out = c;
	return MOGBUS_OK;

bad:
	arena_release(arena);
	return status;
}

static void
disconnect(client_t* c)
{
	if (c->tls)
		net_tls_conn_close(c->tls);
	c->tls = NULL;
	if (os_socket_valid(c->sock))
		os_socket_close(c->sock);
	if (c->ser != OS_SERIAL_INVALID)
		os_serial_close(c->ser);
	if (c->slave != OS_SERIAL_INVALID)
		os_serial_close(c->slave);
	c->sock      = OS_SOCKET_INVALID;
	c->ser       = OS_SERIAL_INVALID;
	c->slave     = OS_SERIAL_INVALID;
	c->connected = false;
	c->rx_len    = 0;
}

void
client_free(client_t* c)
{
	if (!c)
		return;
	disconnect(c);
	net_tls_ctx_close(&c->tls_ctx);
	arena_release(c->arena);	/* the client lives in its own arena */
}

/* Like os_socket_recv(): bytes, 0 at the end of the stream, -1 on error or when it would block
 * (would_block()); the TLS session is read through net_tls. */
static s64
carrier_read(client_t* c, void* buf, u32 len)
{
	if (c->tls)
	{
		int			got = 0;
		net_tls_status_t	st  = net_tls_conn_read(c->tls, buf, (int)len, &got);

		c->tls_retry = st == NET_TLS_WANT_READ || st == NET_TLS_WANT_WRITE;
		return st == NET_TLS_OK ? got : st == NET_TLS_EOF ? 0 : -1;
	}
	return is_serial(c) ? os_serial_read(c->ser, buf, len) : os_socket_recv(c->sock, buf, len);
}

static s64
carrier_write(client_t* c, const void* buf, u32 len)
{
	if (c->tls)
	{
		int			put = 0;
		net_tls_status_t	st  = net_tls_conn_write(c->tls, buf, (int)len, &put);

		c->tls_retry = st == NET_TLS_WANT_READ || st == NET_TLS_WANT_WRITE;
		return st == NET_TLS_OK ? put : -1;
	}
	return is_serial(c) ? os_serial_write(c->ser, buf, len) : os_socket_send(c->sock, buf, len);
}

/* After a failed carrier call: true when waiting for the descriptor is the answer. */
static inline bool
would_block(const client_t* c)
{
	return c->tls ? c->tls_retry : os_retry();
}

static inline const char*
carrier_error_text(const client_t* c)
{
	return c->tls ? c->tls->error : os_last_error_text();
}

/* What to wait for after a would-block: what the TLS session asked for, else `fallback`. */
static inline u32
wait_events(const client_t* c, u32 fallback)
{
	u32 events = c->tls ? net_tls_conn_poll_events(c->tls) : 0;

	return events ? events : fallback;
}

static inline bool
past(u64 deadline)
{
	return os_now_ms() >= deadline;
}

static inline int
remaining_ms(u64 deadline)
{
	u64 now = os_now_ms();

	return deadline > now ? (int)(deadline - now) : 0;
}

/* Gives up on the address being tried: the next one, or the failure when none is left. */
static inline mogbus_result_t
next_addr(client_t* c)
{
	disconnect(c);
	if (++c->op_addr < c->addr_count)
	{
		c->op = OP_OPEN;
		return MOGBUS_PENDING;
	}
	return MOGBUS_ERR_IO;
}

/* Advances the connect and TLS handshake states (OP_CONNECT to OP_HANDSHAKE) by what is possible
 * now: MOGBUS_PENDING while the request goes on (c->op says where), a failure otherwise. */
static mogbus_result_t
step_connect(client_t* c)
{
	switch (c->op)
	{
	case OP_CONNECT:
	{
		c->rx_len = 0;
		if (is_serial(c))
		{
			c->ser = os_serial_open(false, "client", c->path, c->o.baud, c->o.data_bits,
						c->o.parity, c->o.stop_bits, &c->slave, NULL, 0);
			if (c->ser == OS_SERIAL_INVALID)
				return fail(c, MOGBUS_ERR_IO, "cannot open serial device '%s'", c->path);
			c->connected = true;
			c->op        = OP_SEND;
			return MOGBUS_PENDING;
		}
		/* A name is resolved on every connect, so a changed address is picked up. This
		 * blocks for as long as the resolver takes. */
		if (!c->literal)
		{
			c->addr_count = os_resolve(c->host, c->o.port, is_datagram(c), c->addrs,
						   CLIENT_ADDR_MAX);
			if (c->addr_count == 0)
				return fail(c, MOGBUS_ERR_IO, "cannot resolve host '%s'", c->host);
		}
		c->op_addr = 0;
		c->op      = OP_OPEN;
		return MOGBUS_PENDING;
	} break;
	case OP_OPEN:
	{
		/* Each address gets an equal share of what is left. */
		u64 now  = os_now_ms();
		u64 left = c->op_deadline > now ? c->op_deadline - now : 0;
		int rc;

		c->op_conn_deadline = now + left / (c->addr_count - c->op_addr);
		c->sock = os_socket_open(&c->addrs[c->op_addr], is_datagram(c));
		if (!os_socket_valid(c->sock))
		{
			fail(c, MOGBUS_ERR_IO, "socket: %s", os_last_error_text());
			return next_addr(c);
		}
		rc = os_connect(c->sock, &c->addrs[c->op_addr]);
		if (rc < 0)
		{
			fail(c, MOGBUS_ERR_IO, "connect %s:%u: %s", c->host, c->o.port,
			     os_error_text(os_last_error()));
			return next_addr(c);
		}
		c->op = OP_CONNECTING;
		return MOGBUS_PENDING;
	} break;
	case OP_CONNECTING:
	{
		os_wait_entry_t	pfd = { .fd = c->sock, .events = OS_WAIT_OUT };
		int		so_error;

		if (os_wait(&pfd, 1, 0) <= 0)
		{
			if (!past(c->op_conn_deadline))
				return MOGBUS_PENDING;
			fail(c, MOGBUS_ERR_IO, "connect %s:%u: timed out", c->host, c->o.port);
			return next_addr(c);
		}
		so_error = os_connect_status(c->sock);
		if (so_error != 0)
		{
			fail(c, MOGBUS_ERR_IO, "connect %s:%u: %s", c->host, c->o.port,
			     os_error_text(so_error));
			return next_addr(c);
		}
		if (!is_datagram(c))
			(void)os_tcp_nodelay(c->sock);
		if (!c->o.tls)
		{
			c->connected = true;
			c->op        = OP_SEND;
			return MOGBUS_PENDING;
		}
		c->tls = net_tls_client_conn_new(&c->tls_ctx, c->sock, c->tls_name);
		if (!c->tls)
		{
			fail(c, MOGBUS_ERR_IO, "TLS: %s", c->tls_ctx.error);
			disconnect(c);
			return MOGBUS_ERR_IO;
		}
		c->op = OP_HANDSHAKE;
		return MOGBUS_PENDING;
	} break;
	case OP_HANDSHAKE:
	{
		net_tls_status_t hs = net_tls_conn_handshake(c->tls);

		switch (hs)
		{
		case NET_TLS_OK:
		{
			c->connected = true;
			c->op        = OP_SEND;
			return MOGBUS_PENDING;
		} break;
		case NET_TLS_WANT_READ:
		case NET_TLS_WANT_WRITE:
		{
			if (!past(c->op_deadline))
				return MOGBUS_PENDING;
			fail(c, MOGBUS_ERR_IO, "TLS handshake with %s:%u timed out", c->host, c->o.port);
		} break;
		default:
		{
			fail(c, MOGBUS_ERR_IO, "TLS handshake with %s:%u failed: %s", c->host, c->o.port,
			     hs == NET_TLS_EOF ? "the server closed the connection" : c->tls->error);
		} break;
		}
		disconnect(c);
		return MOGBUS_ERR_IO;
	} break;
	default: { INVALID_CODE_PATH; } break;	/* OP_IDLE and the exchange states are not stepped here */
	}
}

bool
client_wait_entry(const client_t* c, os_wait_entry_t* entry, u64* deadline_ms)
{
	u32 events;

	if (!c || c->op == OP_IDLE)
		return false;
	*deadline_ms = c->op_deadline;
	switch (c->op)
	{
	case OP_CONNECTING:
	{
		*entry = (os_wait_entry_t){ .fd = c->sock, .events = OS_WAIT_OUT };
		*deadline_ms = c->op_conn_deadline;
		return true;
	} break;
	case OP_HANDSHAKE: { events = net_tls_conn_poll_events(c->tls); } break;
	case OP_SEND: { events = wait_events(c, OS_WAIT_OUT); } break;
	case OP_RECV:
	{
		events = wait_events(c, OS_WAIT_IN);
		if (c->op_started &&
		    c->o.byte_timeout_ms &&
		    c->op_last_byte_ms + c->o.byte_timeout_ms < c->op_deadline)
			*deadline_ms = c->op_last_byte_ms + c->o.byte_timeout_ms;
	} break;
	default:	/* nothing to wait for: step again */
	{
		*entry = (os_wait_entry_t){ .fd = OS_SOCKET_INVALID };
		*deadline_ms = 0;
		return true;
	} break;
	}
	*entry = (os_wait_entry_t){ .fd = os_socket_valid(c->sock) ? c->sock : (os_socket_t)c->ser,
				    .events = (short)events };
	return true;
}

/* Waits for the request in flight to be ready to step, up to its deadline. */
static void
wait_op(const client_t* c)
{
	os_wait_entry_t	pfd;
	u64		until;

	if (!client_wait_entry(c, &pfd, &until))
		return;
	for (;;)
	{
		int n = os_wait(&pfd, 1, remaining_ms(until));

		if (n < 0 && os_interrupted())
			continue;
		return;
	}
}

mogbus_result_t
client_connect(client_t* c)
{
	mogbus_result_t	st = MOGBUS_PENDING;

	if (!c)
		return MOGBUS_ERR_INVALID;
	if (c->connected)
		return MOGBUS_OK;
	if (c->op != OP_IDLE)
		return fail(c, MOGBUS_ERR_INVALID, "a request is in flight");
	c->op_deadline = os_now_ms() + c->o.timeout_ms;
	c->op          = OP_CONNECT;
	while (c->op != OP_SEND && st == MOGBUS_PENDING)
	{
		u8 before = c->op;

		st = step_connect(c);
		if (st == MOGBUS_PENDING && c->op == before)
			wait_op(c);
	}
	c->op = OP_IDLE;
	return st == MOGBUS_PENDING ? MOGBUS_OK : st;
}

/* Reply length of an RTU response whose first bytes are in buf: 1 known (*need), 0 need more
 * bytes to tell, -1 not derivable (user-defined or encapsulated function code). */
static int
rtu_reply_len(const u8* buf, u32 len, u32* need)
{
	u8 fc;

	if (len < 2)
		return 0;
	fc = buf[1];
	if (fc == (FC_ENCAPSULATED_INTERFACE_TRANSPORT | 0x80))
		return -1;	/* extended failure: a variable length after the code */
	if (fc & 0x80)
	{
		*need = 5;
		return 1;
	}
	switch (fc)
	{
	case FC_DIAGNOSTICS:
	{
		/* sub-function 0 echoes data of any length */
		if (len < 4)
			return 0;
		if (get_be16(buf + 2) == 0)
			return -1;
		*need = 8;
	} break;
	case FC_WRITE_SINGLE_COIL:
	case FC_WRITE_SINGLE_REGISTER:
	case FC_GET_COM_EVENT_COUNTER:
	case FC_WRITE_MULTIPLE_COILS:
	case FC_WRITE_MULTIPLE_REGISTERS: { *need = 8; } break;
	case FC_MASK_WRITE_REGISTER: { *need = 10; } break;
	case FC_READ_EXCEPTION_STATUS: { *need = 5; } break;
	case FC_READ_COILS:
	case FC_READ_DISCRETE_INPUTS:
	case FC_READ_HOLDING_REGISTERS:
	case FC_READ_INPUT_REGISTERS:
	case FC_GET_COM_EVENT_LOG:
	case FC_REPORT_SERVER_ID:
	case FC_READ_FILE_RECORD:
	case FC_WRITE_FILE_RECORD:
	case FC_READ_WRITE_MULTIPLE_REGISTERS:
	{
		if (len < 3)
			return 0;
		*need = 5u + buf[2];
	} break;
	case FC_READ_FIFO_QUEUE:
	{
		if (len < 4)
			return 0;
		*need = 6u + get_be16(buf + 2);
	} break;
	default: { return -1; } break;
	}
	return 1;
}

/* Looks for the reply to (unit, tid) at the start of c->rx. */
static int
parse(client_t* c, u8 unit, u16 tid, const u8** pdu, u32* pdu_len, u32* used)
{
	const u8*	rx  = c->rx;
	u32		len = c->rx_len;
	u8		addr = 0;

	if (is_rtu(c))
	{
		u32 need = len;
		int known = is_datagram(c) ? 0 : rtu_reply_len(rx, len, &need);

		if (known == 0 && !is_datagram(c))
			return PARSE_MORE;
		if (known == 1 && len < need)
			return PARSE_MORE;
		if (!modbus_rtu_decode(rx, need, &addr, pdu, pdu_len))
			return known == 1 ? PARSE_BAD : PARSE_MORE;
		*used = need;
		return addr == unit ? PARSE_REPLY : PARSE_SKIP;
	}
	if (is_ascii(c))
	{
		u32 frame_len = 0;

		switch (modbus_ascii_scan(rx, len, &frame_len))
		{
		case MODBUS_ASCII_SCAN_NONE: { return PARSE_MORE; } break;
		case MODBUS_ASCII_SCAN_FRAME: { } break;
		default:
		{
			*used = frame_len;
			return PARSE_SKIP;
		} break;
		}
		*used = frame_len;
		if (!modbus_ascii_decode(rx, frame_len, c->decoded, &addr, pdu, pdu_len))
			return PARSE_BAD;
		return addr == unit ? PARSE_REPLY : PARSE_SKIP;
	}
	{
		mbap_header_t header;

		if (len < MBAP_HEADER_SIZE)
			return PARSE_MORE;
		mbap_decode(rx, &header);
		if (!mbap_is_valid(&header) ||
		    mbap_frame_size(&header) > MBAP_MAX_FRAME)
			return PARSE_BAD;
		if (len < mbap_frame_size(&header))
			return PARSE_MORE;
		*used    = mbap_frame_size(&header);
		*pdu     = rx + MBAP_HEADER_SIZE;
		*pdu_len = *used - MBAP_HEADER_SIZE;
		if (header.transaction != tid)
			return PARSE_SKIP;
		return header.unit == unit ? PARSE_REPLY : PARSE_BAD;
	}
}

/* Starts one attempt: frames the request and begins at the connection. */
static void
begin_attempt(client_t* c)
{
	u8 unit = c->op_unit;

	c->op_deadline = os_now_ms() + c->o.timeout_ms;
	if (is_rtu(c))
		c->op_frame_len = modbus_rtu_encode(c->op_frame, unit, c->op_req, c->op_req_len);
	else if (is_ascii(c))
		c->op_frame_len = modbus_ascii_encode(c->op_frame, unit, c->op_req, c->op_req_len);
	else
	{
		mbap_header_t header = { .transaction = ++c->tid,
					 .length      = (u16)(c->op_req_len + 1),
					 .unit        = unit };

		mbap_encode(c->op_frame, &header);
		memcpy(c->op_frame + MBAP_HEADER_SIZE, c->op_req, c->op_req_len);
		c->op_frame_len = MBAP_HEADER_SIZE + c->op_req_len;
	}
	c->op_sent    = 0;
	c->op_started = false;
	c->rx_len     = 0;
	c->op         = c->connected ? OP_SEND : OP_CONNECT;
	if (c->connected && (is_datagram(c) || is_serial(c)))
	{
		/* Anything already waiting belongs to an earlier request. */
		u8 scratch[16];

		while (carrier_read(c, scratch, sizeof(scratch)) > 0)
			;
	}
}

/* Sends and receives (OP_SEND, OP_RECV) as far as the carrier allows: MOGBUS_PENDING when it
 * would block, MOGBUS_OK with the reply PDU copied, or a failure. */
static mogbus_result_t
step_exchange(client_t* c, u8* reply, u32 reply_cap, u32* reply_len)
{
	u8 unit = c->op_unit;

	while (c->op == OP_SEND)
	{
		s64 n;

		if (c->op_sent == c->op_frame_len)
		{
			if (c->op_broadcast)
			{
				*reply_len = 0;
				return MOGBUS_OK;
			}
			c->op = OP_RECV;
			break;
		}
		n = carrier_write(c, c->op_frame + c->op_sent, c->op_frame_len - c->op_sent);
		if (n < 0 && would_block(c))
		{
			if (!past(c->op_deadline))
				return MOGBUS_PENDING;
			disconnect(c);
			return fail(c, MOGBUS_ERR_IO, "send: timed out");
		}
		if (n <= 0)
		{
			fail(c, MOGBUS_ERR_IO, "send: %s", carrier_error_text(c));
			disconnect(c);
			return MOGBUS_ERR_IO;
		}
		c->op_sent += (u32)n;
	}

	for (;;)
	{
		const u8*	pdu     = NULL;
		u32		pdu_len = 0;
		u32		used    = 0;
		int		r       = c->rx_len ? parse(c, unit, c->tid, &pdu, &pdu_len, &used) : PARSE_MORE;
		s64		n;

		switch (r)
		{
		case PARSE_REPLY:
		{
			if (pdu_len > reply_cap)
				return fail(c, MOGBUS_ERR_FRAME, "reply of %u bytes does not fit the %u-byte buffer",
					    pdu_len, reply_cap);
			memcpy(reply, pdu, pdu_len);
			*reply_len = pdu_len;
			c->rx_len  = 0;
			return MOGBUS_OK;
		} break;
		case PARSE_SKIP:
		{
			memmove(c->rx, c->rx + used, c->rx_len - used);
			c->rx_len -= used;
			continue;
		} break;
		/* A datagram is one frame: a bad or short one is dropped. */
		case PARSE_BAD:
		{
			if (!is_datagram(c))
			{
				fail(c, MOGBUS_ERR_FRAME, "malformed reply from unit %u", unit);
				disconnect(c);
				return MOGBUS_ERR_FRAME;
			}
			c->rx_len = 0;
		} break;
		case PARSE_MORE:
		{
			if (is_datagram(c))
				c->rx_len = 0;
		} break;
		default: { INVALID_CODE_PATH; } break;
		}
		if (c->rx_len == sizeof(c->rx))
		{
			fail(c, MOGBUS_ERR_FRAME, "reply from unit %u is longer than any frame", unit);
			disconnect(c);
			return MOGBUS_ERR_FRAME;
		}

		n = carrier_read(c, c->rx + c->rx_len, (u32)sizeof(c->rx) - c->rx_len);
		if (n < 0 && would_block(c))
		{
			u64	wait_until = c->op_deadline;
			bool	stalled    = false;

			if (c->op_started &&
			    c->o.byte_timeout_ms &&
			    c->op_last_byte_ms + c->o.byte_timeout_ms < wait_until)
			{
				wait_until = c->op_last_byte_ms + c->o.byte_timeout_ms;
				stalled    = true;
			}
			if (!past(wait_until))
				return MOGBUS_PENDING;
			if (!is_datagram(c) && !is_serial(c))
				disconnect(c);	/* a late reply must not answer the next request */
			if (stalled)
				return fail(c, MOGBUS_ERR_TIMEOUT, "reply from unit %u stalled: no byte for %u ms", unit,
					    c->o.byte_timeout_ms);
			return fail(c, MOGBUS_ERR_TIMEOUT, "no reply from unit %u within %u ms", unit,
				    c->o.timeout_ms);
		}
		if (n > 0)
		{
			c->op_started      = true;
			c->op_last_byte_ms = os_now_ms();
		}
		if (n < 0 || (n == 0 && !is_datagram(c)))
		{
			if (n < 0)
				fail(c, MOGBUS_ERR_IO, "recv: %s", carrier_error_text(c));
			else
				fail(c, MOGBUS_ERR_IO, "connection closed without a reply");
			disconnect(c);
			return MOGBUS_ERR_IO;
		}
		c->rx_len += (u32)n;
	}
}

mogbus_result_t
client_begin(client_t* c, u8 unit, const u8* req, u32 req_len)
{
	bool rtu_or_ascii;

	if (!c)
		return MOGBUS_ERR_INVALID;
	if (c->op != OP_IDLE)
		return fail(c, MOGBUS_ERR_INVALID, "a request is already in flight");
	c->error[0] = '\0';
	if (!req ||
	    req_len == 0 ||
	    req_len > MODBUS_MAX_PDU)
		return fail(c, MOGBUS_ERR_INVALID, "a request needs 1 to %d bytes and a reply length", MODBUS_MAX_PDU);
	rtu_or_ascii   = is_rtu(c) || is_ascii(c);
	c->op_broadcast = unit == 0 && rtu_or_ascii;
	if (unit == 0 && !c->op_broadcast)
		return fail(c, MOGBUS_ERR_INVALID, "unit 0 is only the broadcast address in the RTU and ASCII modes");
	if (rtu_or_ascii && unit > 247)
		return fail(c, MOGBUS_ERR_INVALID, "unit %u is outside 1-247", unit);

	c->op_unit     = unit;
	c->op_req_len  = req_len;
	c->op_attempts = c->o.retries;
	memcpy(c->op_req, req, req_len);
	begin_attempt(c);
	return MOGBUS_OK;
}

mogbus_result_t
client_step(client_t* c, u8* reply, u32 reply_cap, u32* reply_len)
{
	mogbus_result_t st;

	if (!c ||
	    !reply_len ||
	    (reply_cap && !reply))
		return MOGBUS_ERR_INVALID;
	if (c->op == OP_IDLE)
		return fail(c, MOGBUS_ERR_INVALID, "no request in flight");
	*reply_len = 0;
	for (;;)
	{
		u8 before = c->op;

		st = c->op < OP_SEND ? step_connect(c) : step_exchange(c, reply, reply_cap, reply_len);
		if (st == MOGBUS_PENDING)
		{
			if (c->op != before)	/* moved on: keep going until something has to be waited for */
				continue;
			return MOGBUS_PENDING;
		}
		if (st == MOGBUS_ERR_TIMEOUT && c->op_attempts > 0)
		{
			c->op_attempts--;
			begin_attempt(c);
			continue;
		}
		break;
	}
	c->op = OP_IDLE;
	if (st != MOGBUS_OK || c->op_broadcast)
		return st;

	if (*reply_len >= 1 && reply[0] == (c->op_req[0] | 0x80))
	{
		if (*reply_len < 2)
			return fail(c, MOGBUS_ERR_FRAME, "exception reply without a code");
		c->exception = reply[1];
		return fail(c, MOGBUS_ERR_EXCEPTION, "unit %u answered function code 0x%02X with exception 0x%02X",
			    c->op_unit, c->op_req[0], reply[1]);
	}
	if (*reply_len < 1 || reply[0] != c->op_req[0])
		return fail(c, MOGBUS_ERR_FRAME, "reply to function code 0x%02X has function code 0x%02X",
			    c->op_req[0], *reply_len ? reply[0] : 0);
	return MOGBUS_OK;
}

void
client_cancel(client_t* c)
{
	if (!c || c->op == OP_IDLE)
		return;
	/* A half-sent or unanswered stream request must not be followed by another on the same
	 * connection. */
	if (!is_datagram(c) && !is_serial(c))
		disconnect(c);
	c->op = OP_IDLE;
}

bool
client_busy(const client_t* c)
{
	return c && c->op != OP_IDLE;
}

mogbus_result_t
client_request(client_t* c, u8 unit, const u8* req, u32 req_len, u8* reply, u32 reply_cap, u32* reply_len)
{
	mogbus_result_t	st;

	if (!c)
		return MOGBUS_ERR_INVALID;
	if (!reply_len || (reply_cap && !reply))
		return fail(c, MOGBUS_ERR_INVALID, "a request needs 1 to %d bytes and a reply length", MODBUS_MAX_PDU);
	*reply_len = 0;
	st = client_begin(c, unit, req, req_len);
	if (st != MOGBUS_OK)
		return st;
	while ((st = client_step(c, reply, reply_cap, reply_len)) == MOGBUS_PENDING)
		wait_op(c);
	return st;
}
