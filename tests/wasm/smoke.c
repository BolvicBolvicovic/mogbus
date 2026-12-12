/**
 * @file
 * @brief Node smoke test of the WebAssembly build (`make wasm-test`).
 *
 * Runs in one wasm instance, like the playground: a config loaded from text, endpoints on the
 * virtual network, and blocking client calls answered by those endpoints through the idle step of
 * src/wasm/runtime.c. Prints one line per check and exits nonzero on the first failure.
 */
#include "elk.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

bool	wasm_attach(elk_t* ctx);
void	wasm_detach(elk_t* ctx);
void	wasm_step(void);

static const char config[] =
	"(endpoint \"tcp\" (transport tcp) (port 1502))\n"
	"(endpoint \"udp\" (transport udp) (port 1503))\n"
	"(endpoint \"rtu\" (transport rtu-tcp) (port 1504))\n"
	"(device \"dev-1\" (id (modbus 1)) (endpoints \"tcp\" \"udp\" \"rtu\")\n"
	"  (point \"holding-0\" (id (modbus (holding 0))) readable writable (static 42))\n"
	"  (point \"holding-1\" (id (modbus (holding 1))) readable writable (static 0)))\n";

static elk_t*	g_ctx;
static elk_result_t	g_nested = ELK_OK;

static void
check(bool ok, const char* what)
{
	printf("%s %s\n", ok ? "ok  " : "FAIL", what);
	if (!ok)
	{
		printf("     last error: %s\n", elk_last_error(g_ctx));
		exit(1);
	}
}

static elk_client_t*
open_client(elk_transport_t transport, uint16_t port, uint32_t timeout_ms)
{
	elk_client_options_t	o = elk_client_options_defaults();
	elk_client_t*	c = NULL;

	o.transport       = transport;
	o.address    = "127.0.0.1";
	o.port       = port;
	o.timeout_ms = timeout_ms;
	return elk_client_open(&o, &c) == ELK_OK ? c : NULL;
}

/** A blocking call from inside a step cannot step again: it must time out, not recurse or hang. */
static void
on_written(void* user, elk_device_t* dev, const elk_access_t* access)
{
	elk_client_t*	c = open_client(ELK_TRANSPORT_TCP, 1502, 50);
	uint16_t		v = 0;

	(void)user;
	(void)dev;
	(void)access;
	g_nested = c ? elk_client_read_holding_registers(c, 1, 0, 1, &v) : ELK_ERR_IO;
	elk_client_close(c);
}

int
main(void)
{
	elk_client_t*	c;
	uint16_t		v[2] = { 0 };
	elk_value_t		value = { 0 };

	elk_set_log_level(ELK_LOG_WARN);
	check(elk_create(&g_ctx) == ELK_OK, "create a context");
	check(elk_load_config_text(g_ctx, config) == ELK_OK, "load config text");
	for (size_t i = 0; i < elk_config_endpoint_count(g_ctx); i++)
		check(elk_endpoint_create_from_config_at(g_ctx, i, &(elk_endpoint_t*){ NULL }) == ELK_OK,
		      "start a server from the config");
	check(wasm_attach(g_ctx), "attach the context to the runtime");

	c = open_client(ELK_TRANSPORT_TCP, 1502, 1000);
	check(c && elk_client_read_holding_registers(c, 1, 0, 1, v) == ELK_OK && v[0] == 42,
	      "tcp: blocking read answered by a server of the same instance");
	check(elk_client_write_register(c, 1, 1, 7) == ELK_OK &&
	      elk_device_get_value(elk_find_device(g_ctx, 1), ELK_HOLDING, 1, &value) == ELK_OK &&
	      value.type == ELK_TYPE_U16 && value.value.as_u16 == 7, "tcp: write reaches the device");
	elk_client_close(c);

	c = open_client(ELK_TRANSPORT_UDP, 1503, 1000);
	check(c && elk_client_read_holding_registers(c, 1, 0, 2, v) == ELK_OK && v[0] == 42 && v[1] == 7,
	      "udp: blocking read");
	elk_client_close(c);

	c = open_client(ELK_TRANSPORT_RTU_TCP, 1504, 1000);
	check(c && elk_client_read_holding_registers(c, 1, 0, 1, v) == ELK_OK && v[0] == 42,
	      "rtu-tcp: blocking read");
	elk_client_close(c);

	c = open_client(ELK_TRANSPORT_TCP, 1599, 1000);
	check(c && elk_client_read_holding_registers(c, 1, 0, 1, v) != ELK_OK,
	      "nothing listens: the request fails");
	elk_client_close(c);

	check(elk_point_on_write(elk_find_device(g_ctx, 1), ELK_HOLDING, 1, on_written, NULL) == ELK_OK,
	      "install a point on-write callback");
	c = open_client(ELK_TRANSPORT_TCP, 1502, 1000);
	check(c && elk_client_write_register(c, 1, 1, 8) == ELK_OK, "write that runs the callback");
	check(g_nested == ELK_ERR_TIMEOUT, "a blocking call inside a step times out");
	elk_client_close(c);

	for (int i = 0; i < 3; i++)
		wasm_step();
	wasm_detach(g_ctx);
	elk_destroy(g_ctx);
	printf("wasm smoke test passed\n");
	return 0;
}
