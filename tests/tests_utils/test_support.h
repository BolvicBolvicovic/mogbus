#ifndef TESTS_TESTS_UTILS_TEST_SUPPORT_H
#define TESTS_TESTS_UTILS_TEST_SUPPORT_H

#include "device/device.h"
#include "elk.h"
#include "modbus/mbap.h"
#include "tests/tests_utils/test_os.h"
#include "vlib/bits.h"
#include "vlib/c_types.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

/* Shared infrastructure for integration tests that run the real server binary.
 * Everything here is assertion-free: suites keep their own ASSERT wrappers. */
enum
{
	TS_READY_POLL_MS	= 2,
	TS_START_TIMEOUT_MS	= 5000,
	TS_START_FALLBACK_MS	= 300,
	TS_STOP_ATTEMPTS	= 200,
	TS_STOP_POLL_US		= 10000
};

enum
{
	TS_CAPTURE_STDERR	= BIT0,
	TS_CAPTURE_STDOUT	= BIT1,
	TS_NULL_STDIN		= BIT2,
	TS_NULL_STDOUT		= BIT3,
	TS_DEATH_SIGNAL		= BIT4,
	TS_CLEAN_EXIT		= BIT5,
	TS_EXIT_IS_READY	= BIT6
};

typedef struct ts_server ts_server_t;
struct ts_server
{
	pid_t	pid;		/* the process id; on Windows the process HANDLE (32 significant bits) */
	int	master_fd;
	u16	probe_port;	/* set for network fixtures: fallback readiness probe in verbose runs */
	int	probe_family;
	u32	nofile;
	u32	flags;
	char	label[24];
	char	ready_needle[64];
	char	config[80];
	char	stderr_path[80];
	char	stdout_path[80];
};

void	ts_server_init(ts_server_t* s, const char* label);
bool	ts_temp_file(char* path, size_t cap, const char* tmpl);
bool	ts_write_config(ts_server_t* s, const char* tmpl, const char* text);
bool	ts_server_start(ts_server_t* s, char* const argv[]);
bool	ts_server_stop(ts_server_t* s);		/* asserts via the caller's return value */
void	ts_server_cleanup(ts_server_t* s);		/* best effort, never asserts */

/* Starts the binary on a free loopback port with the config
 * `(endpoint "ep" (transport M) (port P) (address B) options)` followed by `devices` (written through the
 * mkstemp template `tmpl`); the cleanup is deferred to test end. ts_listener_stop() also
 * clears probe_port. */
bool	ts_listener_start(ts_server_t* s, const char* mode, const char* bind, int family,
			  const char* tmpl, const char* options, const char* devices);
bool	ts_listener_stop(ts_server_t* s);

/* Runs argv without a shell, `input` (may be NULL) on stdin; stdout and stderr, merged, land in
 * out (NUL-terminated, truncated at cap). Returns the exit status, or -1 when it did not run. */
int	ts_exec(char* const argv[], const char* input, char* out, size_t cap);

/* Splits line in place into argv (at most max - 1 words, NULL-terminated): words are separated by
 * blanks and a '...' group keeps its blanks (no escapes). Returns the word count. */
int	ts_split_args(char* line, char* argv[], int max);

bool	ts_verbose(void);
void	ts_dump_stderr(const ts_server_t* s);
bool	ts_file_contains(const char* path, const char* needle);
bool	ts_process_done(pid_t pid);
bool	ts_wait_startup(ts_server_t* s, pid_t pid);
bool	ts_wait_pid(pid_t pid, int* status, u32 timeout_ms);
bool	ts_wait_eof(int fd, u32 timeout_ms);

/* fd and socket I/O */
bool	ts_send_fd(int fd, const u8* buf, u32 len);
bool	ts_send_socket(int fd, const u8* buf, u32 len);
void	ts_set_recv_timeout(int fd, u32 timeout_ms);
bool	ts_recv_exact(int fd, u8* buf, u32 len, u32 timeout_ms);
bool	ts_no_data(int fd, u32 timeout_ms);

/* loopback/network */
u16	ts_free_port(void);
u16	ts_refused_port(void);	/* bound for the test, never listening: every connect is refused */
bool	ts_ipv6_loopback_available(void);
int	ts_connect_loopback(u16 port, int family, u32 timeout_ms);

/* UDP: a connected datagram socket to the loopback port; one datagram per recv */
int	ts_udp_loopback(u16 port, int family, u32 timeout_ms);
s32	ts_udp_recv(int fd, u8* buf, u32 cap, u32 timeout_ms);	/* length, or -1 on timeout */
bool	ts_udp_mbap_recv(int fd, u8 unit, u16 tid, u8* pdu, u32* pdu_len, u32 timeout_ms);

/* wire frames; `on_socket` selects send()/recv() instead of write()/poll() */
u16	ts_next_tid(void);
u32	ts_mbap_encode(u8* frame, u8 unit, u16 tid, const u8* pdu, u32 pdu_len);
bool	ts_mbap_reply_header(const u8* raw, u8 unit, u16 tid, u32* pdu_len);
bool	ts_mbap_send(int fd, u8 unit, u16 tid, const u8* pdu, u32 pdu_len);
bool	ts_mbap_recv(int fd, u8 unit, u16 tid, u8* pdu, u32* pdu_len, u32 timeout_ms);
bool	ts_rtu_send(int fd, u8 addr, const u8* pdu, u32 pdu_len, bool on_socket);
bool	ts_rtu_recv(int fd, u8* addr, u8* pdu, u32* pdu_len, u32 timeout_ms, bool on_socket);
bool	ts_ascii_send(int fd, u8 addr, const u8* pdu, u32 pdu_len, bool on_socket);
bool	ts_ascii_recv_frame(int fd, u8* frame, u32* len, u32 timeout_ms, bool on_socket);
bool	ts_ascii_recv_response(int fd, u8* addr, u8* pdu, u32* pdu_len, u32 timeout_ms,
			       bool on_socket);
bool	ts_ascii_recv_frames(int fd, u32 expected, u8* addrs, u8 (*pdus)[MODBUS_MAX_PDU],
			     u32* lens, u32 timeout_ms);

/* Cleanup callbacks for vtest's DEFER(fn, arg). DEFER is bound to its enclosing block and runs
 * when the block exits, with the block's locals alive: pass the address of the variable, so the
 * cleanup sees its current value, and a test that closes early just resets it (NULL, or -1 for
 * a descriptor). Several DEFERs of one variable in one block would all see its last value:
 * close it and reset it before reassigning, or use another variable. A helper that returns the
 * resource to its caller cannot DEFER it: it registers a test-end cleanup with vtest_defer(fn,
 * arg, __LINE__), whose arg must outlive the helper (heap, arena or static object). */
/**
 * Declares the context `var` of a test file: made before every test of the file and destroyed after
 * it and after its DEFER cleanups, a failing test included. A test that needs another context (a
 * build, a second one) makes its own.
 */
#define TS_CONTEXT_PER_TEST(var)					\
	static elk_t*	var;						\
	PRE_TEST() { ASSERT_EQ(elk_create(&var), ELK_OK); }		\
	POST_TEST() { ts_defer_destroy(&var); }

void	ts_defer_destroy(void* ctx);		/* arg: a elk_t** (*arg NULL ok), reset to NULL */
void	ts_defer_endpoint_close(void* endpoint);	/* arg: a elk_endpoint_t** (*arg NULL ok), reset to NULL */
void	ts_defer_client_close(void* client);	/* arg: a elk_client_t** (*arg NULL ok), reset to NULL */
void	ts_defer_close_fd(void* fd);		/* arg: an int*; closed and set to -1 when >= 0 */
void	ts_defer_server_cleanup(void* server);	/* arg: the ts_server_t* */
void	ts_defer_arena_release(void* arena);	/* arg: an arena_t** (*arg NULL ok), reset to NULL */
void	ts_defer_unlink(void* path);		/* arg: a char* path buffer; unlinked when non-empty */
/* Only for a helper that must register a test-end cleanup from a function that returns: copies
 * the path and calls vtest_defer directly. In a test body use DEFER(ts_defer_unlink, path). */
void	ts_defer_remove(const char* path);	/* NULL or "" ok */

/* A device (name "test") with one static u16 point; NULL on failure. */
device_t*	ts_make_device(arena_t* arena, u8 unit, space_kind_t space, u32 address, u16 value);
#define ts_make_holding_device(arena, unit, value)	ts_make_device(arena, unit, SPACE_HOLDING, 0, value)

/* Adds `count` public-API u16 points of `space` at addresses 0.., with values base + address. */
bool	ts_add_u16_points(elk_device_t* dev, elk_space_t space, u32 count, u16 base);

/* The point value calls with a plain double or a text: what most tests need of an elk_value_t. */
elk_result_t	ts_get_number(elk_device_t* dev, elk_space_t space, uint32_t address, double* out);
elk_result_t	ts_set_number(elk_device_t* dev, elk_space_t space, uint32_t address, double value);
elk_result_t	ts_get_point_number(elk_device_t* dev, const char* name, double* out);
elk_result_t	ts_set_point_number(elk_device_t* dev, const char* name, double value);
elk_result_t	ts_get_text(elk_device_t* dev, elk_space_t space, uint32_t address, char* out, size_t size);
elk_result_t	ts_set_text(elk_device_t* dev, elk_space_t space, uint32_t address, const char* text);

#endif
