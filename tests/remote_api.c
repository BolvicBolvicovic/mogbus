/* Remotes with the C API only (no config): declaring them, names, limits, option checks, the state
 * a remote reports, and the host requests elk_remote_write()/elk_remote_read() queue. */
#include "vtest.h"
#include "elk.h"
#include <pthread.h>
#include "tests/tests_utils/test_support.h"
#include <stdio.h>
#include <string.h>

TS_CONTEXT_PER_TEST(ts_ctx)

TEST(RemoteApiDeclaresAndReportsRemotes)
{
	elk_client_options_t	o = elk_client_options_defaults();
	elk_remote_info_t	info;

	o.port = 4242;
	ASSERT_EQ(elk_remote_count(ts_ctx), 0);
	ASSERT_EQ(elk_context_add_remote(ts_ctx, "plc", &o, 7), ELK_OK);
	ASSERT_EQ(elk_remote_count(ts_ctx), 1);
	ASSERT_EQ(elk_remote_info(ts_ctx, "plc", &info), ELK_OK);
	ASSERT_EQ(!info.ok && !info.has_replied && info.unit_id == 7 && info.sent == 0);
	ASSERT_EQ(info.endpoint, "tcp 127.0.0.1:4242");
	ASSERT_EQ(elk_remote_info_at(ts_ctx, 0, &info) == ELK_OK && strcmp(info.name, "plc") == 0);
	ASSERT_EQ(elk_remote_info_at(ts_ctx, 1, &info), ELK_ERR_INVALID);
	ASSERT_EQ(elk_remote_info(ts_ctx, "nope", &info), ELK_ERR_INVALID);

	ASSERT_EQ(elk_context_add_remote(ts_ctx, "plc", &o, 1), ELK_ERR_INVALID);		/* duplicate */
	ASSERT_EQ(strstr(elk_last_error(ts_ctx), "already exists") != NULL);
	ASSERT_EQ(elk_context_add_remote(ts_ctx, "bad name", &o, 1), ELK_ERR_INVALID);
	ASSERT_EQ(elk_context_add_remote(ts_ctx, "x", &o, 0), ELK_ERR_INVALID);
	ASSERT_EQ(elk_context_add_remote(ts_ctx, NULL, &o, 1), ELK_ERR_INVALID);
	ASSERT_EQ(elk_context_add_remote(ts_ctx, "x", NULL, 1), ELK_ERR_INVALID);
	o.address = "plc.example";
	ASSERT_EQ(elk_context_add_remote(ts_ctx, "x", &o, 1), ELK_ERR_INVALID);
	ASSERT_EQ(strstr(elk_last_error(ts_ctx), "IP address") != NULL);
	o.address = "127.0.0.1";
	o.port = 0;
	ASSERT_EQ(elk_context_add_remote(ts_ctx, "x", &o, 1), ELK_ERR_INVALID);
	o.port = 1;
	for (u32 i = 1; i < ELK_MAX_REMOTES; i++)
	{
		char name[8];

		snprintf(name, sizeof(name), "r%u", i);
		ASSERT_EQ(elk_context_add_remote(ts_ctx, name, &o, 1), ELK_OK);
	}
	ASSERT_EQ(elk_context_add_remote(ts_ctx, "one-too-many", &o, 1), ELK_ERR_INVALID);
	ASSERT_EQ(strstr(elk_last_error(ts_ctx), "too many remotes") != NULL);
}

TEST(RemoteApiQueuesHostRequests)
{
	elk_t*		other = NULL;
	elk_device_t*	dev = NULL;
	elk_device_t*	stranger = NULL;
	elk_client_options_t	o = elk_client_options_defaults();
	elk_endpoint_options_t	so = elk_endpoint_options_defaults();
	elk_endpoint_t*	silent = NULL;
	elk_remote_info_t	info;
	elk_point_t		reg = { .id.modbus.space = ELK_HOLDING, .id.modbus.address = 7, .type = ELK_TYPE_U16 };
	elk_point_t		bit = { .id.modbus.space = ELK_COIL, .id.modbus.address = 6, .type = ELK_TYPE_BOOL };
	elk_point_t		text = { .id.modbus.space = ELK_HOLDING, .id.modbus.address = 20, .type = ELK_TYPE_STRING,
					 .length = 2, .text = "ab" };

	ASSERT_EQ(elk_create(&other), ELK_OK);
	DEFER(ts_defer_destroy, &other);
	ASSERT_EQ(elk_add_device(ts_ctx, &(elk_protocol_ids_t){ .modbus = { .address = 1 } }, "dev", &dev), ELK_OK);
	ASSERT_EQ(elk_add_device(other, &(elk_protocol_ids_t){ .modbus = { .address = 1 } }, "stranger", &stranger), ELK_OK);
	ASSERT_EQ(elk_device_add_point(dev, &reg), ELK_OK);
	ASSERT_EQ(elk_device_add_point(dev, &bit), ELK_OK);
	ASSERT_EQ(elk_device_add_point(dev, &text), ELK_OK);
	ASSERT_EQ(elk_device_add_point(stranger, &reg), ELK_OK);
	ASSERT_EQ(elk_device_add_endpoint(stranger, "ep"), ELK_OK);
	/* The PLC is an endpoint that is never stepped: it accepts the connection and never answers. */
	so.id = "ep";
	so.port = ts_free_port();
	ASSERT_EQ(so.port != 0);
	ASSERT_EQ(elk_endpoint_create(other, &so, &silent), ELK_OK);
	o.port = so.port;
	o.timeout_ms = 60000;
	ASSERT_EQ(elk_context_add_remote(ts_ctx, "plc", &o, 1), ELK_OK);

	ASSERT_EQ(elk_remote_write(ts_ctx, "plc", 0, ELK_HOLDING, 3, 42), ELK_OK);
	ASSERT_EQ(elk_remote_write(ts_ctx, "plc", 2, ELK_COIL, 4, 1), ELK_OK);
	ASSERT_EQ(elk_remote_read(ts_ctx, "plc", 0, ELK_INPUT, 3, dev, ELK_HOLDING, 7), ELK_OK);
	ASSERT_EQ(elk_remote_read(ts_ctx, "plc", 0, ELK_DISCRETE, 2, dev, ELK_COIL, 6), ELK_OK);
	ASSERT_EQ(elk_remote_info(ts_ctx, "plc", &info), ELK_OK);
	ASSERT_EQ(info.queued + info.sent, 4);

	ASSERT_EQ(elk_remote_write(ts_ctx, "nope", 0, ELK_HOLDING, 3, 1), ELK_ERR_INVALID);
	ASSERT_EQ(strstr(elk_last_error(ts_ctx), "nope") != NULL);
	ASSERT_EQ(elk_remote_write(ts_ctx, "plc", 0, ELK_INPUT, 3, 1), ELK_ERR_INVALID);	/* read-only table */
	ASSERT_EQ(elk_remote_write(ts_ctx, "plc", 0, ELK_HOLDING, 65536, 1), ELK_ERR_INVALID);
	ASSERT_EQ(elk_remote_write(ts_ctx, "plc", 248, ELK_HOLDING, 3, 1), ELK_ERR_INVALID);
	ASSERT_EQ(elk_remote_write(ts_ctx, NULL, 0, ELK_HOLDING, 3, 1), ELK_ERR_INVALID);
	ASSERT_EQ(elk_remote_read(ts_ctx, "plc", 0, ELK_INPUT, 3, dev, ELK_HOLDING, 8), ELK_ERR_INVALID);	/* no point */
	ASSERT_EQ(elk_remote_read(ts_ctx, "plc", 0, ELK_INPUT, 3, dev, ELK_COIL, 6), ELK_ERR_INVALID);	/* register into a bit */
	ASSERT_EQ(elk_remote_read(ts_ctx, "plc", 0, ELK_COIL, 3, dev, ELK_HOLDING, 7), ELK_ERR_INVALID);	/* bit into a register */
	ASSERT_EQ(elk_remote_read(ts_ctx, "plc", 0, ELK_HOLDING, 3, dev, ELK_HOLDING, 20), ELK_ERR_INVALID);	/* string */
	ASSERT_EQ(elk_remote_read(ts_ctx, "plc", 0, ELK_HOLDING, 3, stranger, ELK_HOLDING, 7), ELK_ERR_INVALID);
	ASSERT_EQ(elk_remote_read(ts_ctx, "plc", 0, ELK_HOLDING, 3, NULL, ELK_HOLDING, 7), ELK_ERR_INVALID);
	ASSERT_EQ(elk_remote_info(ts_ctx, "plc", &info), ELK_OK);
	ASSERT_EQ(info.queued + info.sent, 4);

	/* The queue holds 16 behind the one in flight; the rest is refused and counted. */
	for (uint32_t i = 0; i < 13; i++)
		ASSERT_EQ(elk_remote_write(ts_ctx, "plc", 0, ELK_HOLDING, 3, (uint16_t)i), ELK_OK);
	ASSERT_EQ(elk_remote_write(ts_ctx, "plc", 0, ELK_HOLDING, 3, 99), ELK_ERR_INVALID);
	ASSERT_EQ(strstr(elk_last_error(ts_ctx), "queue full") != NULL);
	ASSERT_EQ(elk_remote_info(ts_ctx, "plc", &info), ELK_OK);
	ASSERT_EQ(info.dropped, 1);
}

/* The PLC of the tests below: an endpoint with holding register 3, stepped by the test itself. */
static elk_t*
plc_create(uint16_t* port, elk_device_t** dev)
{
	elk_t*			plc = NULL;
	elk_endpoint_t*		endpoint = NULL;
	elk_endpoint_options_t	so = elk_endpoint_options_defaults();
	elk_point_t		reg = { .id.modbus.space = ELK_HOLDING, .id.modbus.address = 3, .type = ELK_TYPE_U16 };

	if (elk_create(&plc) != ELK_OK)
		return NULL;
	so.id   = "ep";
	so.port = *port = ts_free_port();
	if (elk_add_device(plc, &(elk_protocol_ids_t){ .modbus = { .address = 1 } }, "plc", dev) != ELK_OK ||
	    elk_device_add_point(*dev, &reg) != ELK_OK ||
	    elk_device_add_endpoint(*dev, "ep") != ELK_OK ||
	    elk_endpoint_create(plc, &so, &endpoint) != ELK_OK)
	{
		elk_destroy(plc);
		return NULL;
	}
	return plc;
}

TEST(RemoteApiStepServesRemotesWithoutEndpointsOrDevices)
{
	elk_t*			plc = NULL;
	elk_device_t*		dev = NULL;
	elk_client_options_t	o = elk_client_options_defaults();
	elk_remote_info_t	info = { 0 };
	elk_poll_fd_t		fds[8];
	size_t			n = 0;
	int			timeout = -1;
	uint16_t		port = 0;
	double			value = 0;

	plc = plc_create(&port, &dev);
	DEFER(ts_defer_destroy, &plc);
	ASSERT(plc != NULL);
	ASSERT_EQ(elk_step(ts_ctx, 0), ELK_STEP_DONE);
	o.port       = port;
	o.timeout_ms = 60000;
	ASSERT_EQ(elk_context_add_remote(ts_ctx, "plc", &o, 1), ELK_OK);
	ASSERT_EQ(elk_remote_write(ts_ctx, "plc", 0, ELK_HOLDING, 3, 42), ELK_OK);

	/* A host loop gets the socket of the request in flight and the next deadline. */
	ASSERT_EQ(elk_poll_fds(ts_ctx, fds, 8, &n, &timeout), ELK_OK);
	ASSERT_EQ(n, 1);
	ASSERT(timeout > 0 && timeout <= 1000);

	for (u32 i = 0; i < 300 && !info.has_replied; i++)
	{
		ASSERT_EQ(elk_step(plc, 0), ELK_STEP_CONTINUE);
		ASSERT_EQ(elk_step(ts_ctx, 10), ELK_STEP_CONTINUE);
		ASSERT_EQ(elk_remote_info(ts_ctx, "plc", &info), ELK_OK);
	}
	ASSERT(info.ok && info.sent == 1);
	ASSERT_EQ(ts_get_number(dev, ELK_HOLDING, 3, &value), ELK_OK);
	ASSERT_EQ(value, 42.0);

	/* A stop makes the host step at once and ends that run; a later step serves the remotes again. */
	elk_stop(ts_ctx);
	ASSERT_EQ(elk_poll_fds(ts_ctx, fds, 8, &n, &timeout), ELK_OK);
	ASSERT(n == 0 && timeout == 0);
	ASSERT_EQ(elk_step(ts_ctx, 0), ELK_STEP_DONE);
	ASSERT_EQ(elk_poll_fds(ts_ctx, fds, 8, &n, &timeout), ELK_OK);
	ASSERT(timeout > 0);
	ASSERT_EQ(elk_step(ts_ctx, 0), ELK_STEP_CONTINUE);
}

static void*
run_context(void* arg)
{
	(void)elk_run(arg);
	return NULL;
}

TEST(RemoteApiRunWithoutAnEndpointWaitsWithoutTheLock)
{
	elk_t*			plc = NULL;
	elk_device_t*		dev = NULL;
	elk_client_options_t	o = elk_client_options_defaults();
	elk_remote_info_t	info = { 0 };
	pthread_t		thread;
	uint16_t		port = 0;
	u64			start;
	u64			took;

	/* The PLC is never stepped, so the request stays in flight and elk_run() waits on it. */
	plc = plc_create(&port, &dev);
	DEFER(ts_defer_destroy, &plc);
	ASSERT(plc != NULL);
	o.port       = port;
	o.timeout_ms = 60000;
	ASSERT_EQ(elk_context_add_remote(ts_ctx, "plc", &o, 1), ELK_OK);
	ASSERT_EQ(elk_remote_write(ts_ctx, "plc", 0, ELK_HOLDING, 3, 42), ELK_OK);
	ASSERT_EQ(pthread_create(&thread, NULL, run_context, ts_ctx), 0);
	start = elk_now_ms();
	for (u32 i = 0; i < 100; i++)
		(void)elk_remote_info(ts_ctx, "plc", &info);
	took = elk_now_ms() - start;
	elk_stop(ts_ctx);
	pthread_join(thread, NULL);
	ASSERT_MSG(took < 2000, "100 calls took %llu ms", (unsigned long long)took);
}
