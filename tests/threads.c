/* Thread safety of the library: one context used by a serving thread, host threads and a client
 * at once, callbacks that call back into the context, and a stop from another thread. */
#define _GNU_SOURCE
#include "vtest.h"
#include "tests/tests_utils/test_case.h"
#include "elk.h"
#include "os/os_time.h"
#include "tests/tests_utils/test_support.h"
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

TS_CONTEXT_PER_TEST(ts_ctx)

enum
{
	HAMMER_ROUNDS = 20000,
	CLIENT_READS  = 300,
	REPLY_WAIT_MS = 3000,
	STOP_BOUND_MS = 1500,	/* the documented bound is one second */
	IDLE_CALLS    = 50,
	IDLE_CALL_MS  = 200,	/* a frame is 10 ms; a call waiting behind a sleeping frame took seconds */
	CUSTOM_FC     = 0x41,
};

typedef struct fx_t fx_t;
typedef struct hammer_t hammer_t;

struct fx_t
{
	elk_t*		ctx;
	elk_device_t*	dev;
	elk_endpoint_t*	endpoint;
	u16			port;
	pthread_t		thread;
	bool			serving;
	atomic_int		hook_calls;
	atomic_int		fc_calls;
};

struct hammer_t
{
	fx_t*		fx;
	uint32_t	address;
	bool		ok;
	pthread_t	thread;
};

/* The point on-read callback runs on the serving thread with the context locked and calls the
 * context again. */
static void
reentrant_read(void* user, elk_device_t* dev, const elk_access_t* access)
{
	fx_t*	fx    = user;
	double	value = 0;

	(void)access;
	atomic_fetch_add(&fx->hook_calls, 1);
	if (ts_get_number(dev, ELK_HOLDING, 2, &value) != ELK_OK ||
	    ts_set_number(dev, ELK_HOLDING, 2, value + 1) != ELK_OK)
		return;
}

static void
reentrant_fc(void* user, elk_device_t* dev, const elk_call_t* call, elk_reply_t* reply)
{
	fx_t* fx = user;

	(void)call;
	atomic_fetch_add(&fx->fc_calls, 1);
	if (ts_set_number(dev, ELK_HOLDING, 3, 7) != ELK_OK)
	{
		reply->kind = ELK_REPLY_EXCEPTION;
		reply->code = 4;
		return;
	}
	reply->data[0] = 0x2a;
	reply->len     = 1;
}

static void*
serve_thread(void* arg)
{
	fx_t* fx = arg;

	elk_endpoint_run(fx->endpoint);
	return NULL;
}

static void*
run_thread(void* arg)
{
	elk_run(arg);
	return NULL;
}

static void*
hammer_thread(void* arg)
{
	hammer_t* h = arg;

	h->ok = true;
	for (uint32_t i = 0; i < HAMMER_ROUNDS; i++)
	{
		double value = 0;

		if (ts_set_number(h->fx->dev, ELK_HOLDING, h->address, i % 60000) != ELK_OK ||
		    ts_get_number(h->fx->dev, ELK_HOLDING, h->address, &value) != ELK_OK ||
		    value != (double)(i % 60000))
			h->ok = false;
	}
	return NULL;
}

static bool
fx_start(fx_t* fx)
{
	elk_endpoint_options_t o = elk_endpoint_options_defaults();

	memset(fx, 0, sizeof(*fx));
	fx->port = ts_free_port();
	if (fx->port == 0 ||
	    elk_create(&fx->ctx) != ELK_OK ||
	    elk_add_device(fx->ctx, &(elk_protocol_ids_t){ .modbus = { .address = 1 } }, "threads", &fx->dev) != ELK_OK ||
	    elk_device_add_endpoint(fx->dev, "ep") != ELK_OK)
		return false;
	for (uint32_t i = 0; i < 4; i++)
	{
		elk_point_t p = { .id.modbus.space = ELK_HOLDING, .id.modbus.address = i, .type = ELK_TYPE_U16, .readable = true };

		if (elk_device_add_point(fx->dev, &p) != ELK_OK)
			return false;
	}
	o.id   = "ep";
	o.port = fx->port;
	if (elk_endpoint_create(fx->ctx, &o, &fx->endpoint) != ELK_OK)
		return false;
	fx->serving = pthread_create(&fx->thread, NULL, serve_thread, fx) == 0;
	return fx->serving;
}

/* Stops from this thread (not a signal); returns how long elk_endpoint_run took to return. */
static u64
fx_stop(fx_t* fx)
{
	u64 start = os_now_ms();

	if (fx->serving)
	{
		elk_endpoint_stop(fx->endpoint);
		pthread_join(fx->thread, NULL);
		fx->serving = false;
	}
	start = os_now_ms() - start;
	if (fx->ctx)
		elk_destroy(fx->ctx);
	fx->ctx = NULL;
	return start;
}

/* DEFER callback: fx_stop() reports the time, a cleanup returns nothing. */
static void
fx_cleanup(void* fx)
{
	(void)fx_stop(fx);
}

static elk_client_t*
client_for(const fx_t* fx)
{
	elk_client_options_t o      = elk_client_options_defaults();
	elk_client_t*	client = NULL;

	o.port       = fx->port;
	o.timeout_ms = REPLY_WAIT_MS;
	elk_client_open(&o, &client);
	return client;
}

TEST(HostThreadsAndClientShareARunningServer)
{
	hammer_t		a = { .address = 0 };
	hammer_t		b = { .address = 1 };
	elk_client_t*	client;
	bool			reads_ok = true;
	fx_t			fixture = { 0 };

	DEFER(fx_cleanup, &fixture);
	ASSERT_EQ(fx_start(&fixture));
	a.fx = b.fx = &fixture;
	client = client_for(&fixture);
	ASSERT_EQ(client != NULL);
	DEFER(ts_defer_client_close, &client);
	ASSERT_EQ(pthread_create(&a.thread, NULL, hammer_thread, &a), 0);
	ASSERT_EQ(pthread_create(&b.thread, NULL, hammer_thread, &b), 0);
	for (u32 i = 0; i < CLIENT_READS; i++)
	{
		uint16_t regs[2] = { 0, 0 };

		if (elk_client_read_holding_registers(client, 1, 0, 2, regs) != ELK_OK ||
		    regs[0] >= 60000 ||
		    regs[1] >= 60000)
			reads_ok = false;
	}
	pthread_join(a.thread, NULL);
	pthread_join(b.thread, NULL);
	ASSERT_EQ(a.ok && b.ok);
	ASSERT_EQ(reads_ok);
	ASSERT_EQ(fx_stop(&fixture) < STOP_BOUND_MS);
}

TEST(CallbacksMayCallBackIntoTheContext)
{
	elk_client_t*	client;
	uint16_t		regs[1] = { 0 };
	uint8_t			reply[8];
	size_t			reply_len = 0;
	double			value = 0;
	fx_t			fixture = { 0 };

	DEFER(fx_cleanup, &fixture);
	ASSERT_EQ(fx_start(&fixture));
	ASSERT_EQ(elk_point_on_read(fixture.dev, ELK_HOLDING, 0, reentrant_read, &fixture), ELK_OK);
	ASSERT_EQ(elk_device_add_function(fixture.dev, &(elk_function_t){ .name = "reentrant", .id.modbus = CUSTOM_FC, .fn = reentrant_fc, .user = &fixture }), ELK_OK);
	client = client_for(&fixture);
	ASSERT_EQ(client != NULL);
	DEFER(ts_defer_client_close, &client);
	ASSERT_EQ(elk_client_read_holding_registers(client, 1, 0, 1, regs), ELK_OK);
	ASSERT_EQ(elk_client_read_holding_registers(client, 1, 0, 1, regs), ELK_OK);
	ASSERT_EQ(atomic_load(&fixture.hook_calls), 2);
	ASSERT_EQ(ts_get_number(fixture.dev, ELK_HOLDING, 2, &value) == ELK_OK && value == 2);
	{
		elk_request_t request = { .unit = 1, .function_code = CUSTOM_FC, .reply = reply, .reply_cap = sizeof(reply) };

		ASSERT_EQ(elk_client_request(client, &request), ELK_OK);
		reply_len = request.reply_len;
	}
	ASSERT_EQ(reply_len == 1 && reply[0] == 0x2a && atomic_load(&fixture.fc_calls) == 1);
	ASSERT_EQ(fx_stop(&fixture) < STOP_BOUND_MS);
}

/* elk_run() with devices and no endpoint sleeps out each frame without the lock, so a host thread
 * gets in between frames. */
TEST(RunWithoutAnEndpointLetsHostThreadsIn)
{
	elk_device_t*	dev = NULL;
	elk_point_t	p   = { .id.modbus.space = ELK_HOLDING, .type = ELK_TYPE_U16, .readable = true };
	pthread_t	thread;
	u64		worst = 0;

	ASSERT_EQ(elk_add_device(ts_ctx, &(elk_protocol_ids_t){ .modbus = { .address = 1 } }, "idle", &dev), ELK_OK);
	ASSERT_EQ(elk_device_add_point(dev, &p), ELK_OK);
	ASSERT_EQ(pthread_create(&thread, NULL, run_thread, ts_ctx), 0);
	for (u32 i = 0; i < IDLE_CALLS; i++)
	{
		double	value = 0;
		u64	start;
		u64	took;

		/* Land the calls at random points of the frames, the run thread at work. */
		nanosleep(&(struct timespec){ .tv_nsec = 3000000 }, NULL);
		start = os_now_ms();

		ASSERT_EQ(ts_get_number(dev, ELK_HOLDING, 0, &value), ELK_OK);
		took  = os_now_ms() - start;
		worst = took > worst ? took : worst;
	}
	elk_stop(ts_ctx);
	pthread_join(thread, NULL);
	ASSERT_MSG(worst < IDLE_CALL_MS, "slowest call %llu ms", (unsigned long long)worst);
}

#if WITH_CONFIG
enum
{
	SLOW_READ_MS  = 20,
	SLOW_CLIENTS  = 8,
	TICK_RUN_MS   = 1500,
	TICK_SLACK_MS = 150,
};

typedef struct poller_t poller_t;

/* One client connection reading the slow point until the deadline. */
struct poller_t
{
	fx_t*		fx;
	u64		until_ms;
	bool		ok;
	pthread_t	thread;
};

/* An on-read callback that takes a while, so the later requests of a frame end well after it
 * started. */
static void
slow_read(void* user, elk_device_t* dev, const elk_access_t* access)
{
	(void)user; (void)dev; (void)access;
	nanosleep(&(struct timespec){ .tv_nsec = SLOW_READ_MS * 1000000L }, NULL);
}

static void*
poll_thread(void* arg)
{
	poller_t*	p      = arg;
	elk_client_t*	client = client_for(p->fx);

	p->ok = client != NULL;
	while (p->ok &&
	       os_now_ms() < p->until_ms)
	{
		uint16_t reg = 0;

		p->ok = elk_client_read_holding_registers(client, 1, 2, 1, &reg) == ELK_OK;
	}
	elk_client_close(client);
	return NULL;
}

/* With the terminal UI on, the view ticks the devices after the requests of a frame: at the
 * current time, never at the frame's start, so a machine summing (elapsed-ms) keeps real time
 * while several clients make each frame long. */
TEST(TuiTicksDevicesForwardOnly)
{
	fx_t			fx = { 0 };
	poller_t		pollers[SLOW_CLIENTS];
	elk_endpoint_options_t	o = elk_endpoint_options_defaults();
	double			total = 0;
	u64			start;
	u64			wall;

	DEFER(fx_cleanup, &fx);
	fx.port = ts_free_port();
	start   = os_now_ms();
	ASSERT_EQ(elk_create(&fx.ctx), ELK_OK);
	ASSERT_EQ(elk_load_config_text(fx.ctx,
		"(device \"d\" (id (modbus 1))"
		"  (point \"total\" (id (modbus (holding 0))) readable (type u32) (static 0))"
		"  (point \"slow\" (id (modbus (holding 2))) readable (type u16) (static 0))"
		"  (machine clock (initial a) (var total 0)"
		"    (state a (on-tick (set! total (+ total (elapsed-ms))) (set! (holding 0) total)))))"), ELK_OK);
	fx.dev = elk_find_device(fx.ctx, 1);
	ASSERT_EQ(fx.dev != NULL);
	ASSERT_EQ(elk_device_add_endpoint(fx.dev, "ep"), ELK_OK);
	ASSERT_EQ(elk_point_on_read(fx.dev, ELK_HOLDING, 2, slow_read, NULL), ELK_OK);
	ASSERT_EQ(elk_set_tui(fx.ctx, 50), ELK_OK);
	o.id   = "ep";
	o.port = fx.port;
	ASSERT_EQ(elk_endpoint_create(fx.ctx, &o, &fx.endpoint), ELK_OK);
	ASSERT_EQ(pthread_create(&fx.thread, NULL, run_thread, fx.ctx), 0);
	fx.serving = true;
	for (u32 i = 0; i < SLOW_CLIENTS; i++)
	{
		pollers[i] = (poller_t){ .fx = &fx, .until_ms = start + TICK_RUN_MS };
		ASSERT_EQ(pthread_create(&pollers[i].thread, NULL, poll_thread, &pollers[i]), 0);
	}
	for (u32 i = 0; i < SLOW_CLIENTS; i++)
		pthread_join(pollers[i].thread, NULL);
	elk_stop(fx.ctx);
	pthread_join(fx.thread, NULL);
	fx.serving = false;
	wall = os_now_ms() - start;
	for (u32 i = 0; i < SLOW_CLIENTS; i++)
		ASSERT_EQ(pollers[i].ok);
	ASSERT_EQ(ts_get_number(fx.dev, ELK_HOLDING, 0, &total), ELK_OK);
	ASSERT_MSG(total > 0 && total <= (double)(wall + TICK_SLACK_MS),
		   "summed elapsed-ms %.0f over %llu ms", total, (unsigned long long)wall);
}
#endif
