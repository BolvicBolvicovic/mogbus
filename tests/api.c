/* Public C API (include/elk.h), driven in-process the way an embedding host would. */
#define _GNU_SOURCE
#include "device/device.h"
#include "vtest.h"
#include "tests/tests_utils/test_case.h"
#include "build_config.h"
#include "elk.h"
#include "modbus/ascii.h"
#include "modbus/pdu.h"
#include "modbus/rtu.h"
#include "proto/rtu_framer.h"
#include "os/os_time.h"
#include "util/rng.h"
#include "tests/tests_utils/test_support.h"
#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

TS_CONTEXT_PER_TEST(ts_ctx)

/* The options initializers deliberately override their defaults, like vlib's ARENA_ALLOC. */
#pragma GCC diagnostic ignored "-Woverride-init"

static const u8 READ_HOLDING[] = { FC_READ_HOLDING_REGISTERS, 0x00, 0x00, 0x00, 0x01 };

/* A custom fault handler that does nothing. */
static elk_result_t
noop_fault(void* user, elk_device_t* dev, const elk_fault_target_t* target,
	   const elk_access_t* access, bool fired)
{
	(void)user;
	(void)dev;
	(void)target;
	(void)access;
	(void)fired;
	return ELK_OK;
}

/* Answers a user-defined function code with the request data. */
static void
echo_function(void* user, elk_device_t* dev, const elk_call_t* call, elk_reply_t* reply)
{
	(void)user;
	(void)dev;
	memcpy(reply->data, call->payload.modbus.data, call->payload.modbus.len);
	reply->len = call->payload.modbus.len;
}

static elk_point_t
holding(uint32_t address, double value)
{
	return (elk_point_t){
		.id.modbus.space = ELK_HOLDING, .id.modbus.address = address, .type = ELK_TYPE_U16, .value.as_u16 = value,
	 .readable = true };
}

/* Steps the endpoint until fd is readable. */
static bool
pump(elk_endpoint_t* endpoint, int fd)
{
	u64 deadline = os_now_ms() + 2000;

	while (os_now_ms() < deadline)
	{
		struct pollfd pfd = { .fd = fd, .events = POLLIN };

		(void)elk_endpoint_step(endpoint, 1);
		if (poll(&pfd, 1, 0) > 0)
			return true;
	}
	return false;
}

TEST(ApiVersionAndDefaults)
{
	elk_endpoint_options_t o = elk_endpoint_options_defaults();

	ASSERT_EQ(elk_version(), "0.0.1");
	ASSERT_EQ(o.transport == ELK_TRANSPORT_TCP && strcmp(o.address, "127.0.0.1") == 0);
	ASSERT_EQ(o.port == 1502 && o.fd == -1 && o.idle_timeout_ms == 0);
	ASSERT_EQ(o.data_bits == 8 && o.parity == ELK_PARITY_NONE && o.stop_bits == 1);
	ASSERT_EQ(o.tls_require_client_certificate && o.tls_handshake_timeout_ms == 10000);
	elk_destroy(NULL);
}

TEST(ApiEndpointOptionsInitializerOverridesDefaults)
{
	elk_endpoint_options_t o = ELK_ENDPOINT_OPTIONS_INIT(.http_port = 8000, .port = 4242, .id = "plc");

	ASSERT_EQ(o.port, 4242);
	ASSERT_EQ(o.http_port, 8000);
	ASSERT_EQ(strcmp(o.id, "plc"), 0);
	ASSERT_EQ(o.transport, ELK_TRANSPORT_TCP);
	ASSERT_EQ(strcmp(o.address, "127.0.0.1"), 0);
	ASSERT_EQ(o.data_bits, 8);
	ASSERT_EQ(o.tls_handshake_timeout_ms, 10000);
	ASSERT(!o.tls_enabled);
}

TEST(ApiResultAndModeNames)
{
	elk_client_options_t	c = elk_client_options_defaults();
	elk_client_t*	client = NULL;

	ASSERT_EQ(elk_result_name(ELK_OK), "ELK_OK");
	ASSERT_EQ(elk_result_name(ELK_ERR_TIMEOUT), "ELK_ERR_TIMEOUT");
	ASSERT_EQ(elk_result_name(ELK_PENDING), "ELK_PENDING");
	ASSERT_EQ(elk_result_name((elk_result_t)-1), "ELK_RESULT_UNKNOWN");
	ASSERT_EQ(elk_result_name((elk_result_t)(ELK_PENDING + 1)), "ELK_RESULT_UNKNOWN");
	ASSERT_EQ(elk_transport_name(ELK_TRANSPORT_TCP), "tcp");
	ASSERT_EQ(elk_transport_name(ELK_TRANSPORT_RTU_DEVICE), "rtu-device");
	ASSERT_EQ(elk_transport_name(ELK_TRANSPORT_RTU_UDP), "rtu-udp");
	ASSERT_EQ(elk_transport_name(ELK_TRANSPORT_MQTT), "mqtt");
	for (u32 i = 0; i <= ELK_TRANSPORT_MQTT; i++)
		ASSERT_MSG(elk_transport_name((elk_transport_t)i)[0] != '\0', "mode %u has no name", i);
	ASSERT_EQ(elk_transport_name((elk_transport_t)(ELK_TRANSPORT_MQTT + 1)), "");
	/* An endpoint-only mode is not a client transport. */
	c.transport = ELK_TRANSPORT_RTU_PTY;
	ASSERT_EQ(elk_client_open(&c, &client), ELK_ERR_INVALID);
	ASSERT_EQ(client == NULL && strstr(elk_last_error(NULL), "not a client transport") != NULL);
}

TEST(ApiCharTimingIsValidated)
{
	elk_device_t*	dev;
	elk_point_t		p = holding(0, 1);
	elk_endpoint_options_t	o = elk_endpoint_options_defaults();

	ASSERT_EQ(!o.char_timing);
	elk_add_device(ts_ctx, &(elk_protocol_ids_t){ .modbus = { .address = 1 } }, "d", &dev);
	ASSERT_EQ(elk_device_add_point(dev, &p), ELK_OK);
	ASSERT_EQ(elk_device_add_endpoint(dev, "ep"), ELK_OK);
	o.id = "ep";
	o.char_timing = true;
	ASSERT_EQ(elk_endpoint_check(ts_ctx, &o) == ELK_ERR_INVALID &&
		  strstr(elk_last_error(ts_ctx), "RTU serial modes") != NULL);
	o.transport = ELK_TRANSPORT_RTU_PTY;
	ASSERT_EQ(elk_endpoint_check(ts_ctx, &o) == ELK_ERR_INVALID &&
		  strstr(elk_last_error(ts_ctx), "needs a baud") != NULL);
	o.baud = 9600;
	ASSERT_EQ(elk_endpoint_check(ts_ctx, &o), ELK_OK);
}

TEST(ApiTuiIsValidated)
{
	static const uint32_t	values[] = { 0, 1, 9, 10, 1000, 60000, 60001 };

	for (size_t i = 0; i < sizeof(values) / sizeof(values[0]); i++)
		ASSERT_EQ(elk_set_tui(ts_ctx, values[i]) == ELK_OK,
			  (values[i] == 0 || (values[i] >= 10 && values[i] <= 60000)));
	ASSERT_EQ(elk_set_tui(ts_ctx, 5) == ELK_ERR_INVALID &&
		  strstr(elk_last_error(ts_ctx), "terminal UI") != NULL);
	ASSERT_EQ(elk_set_tui(NULL, 50), ELK_ERR_INVALID);
	ASSERT_EQ(elk_set_tui(ts_ctx, 0), ELK_OK);
}

TEST(ApiBuildCreatesDevicesPointsAndEndpoint)
{
	elk_t*			ctx = NULL;
	const elk_point_t	points[] = {
		holding(0, 42),
		{ .id.modbus.space = ELK_INPUT, .id.modbus.address = 3, .type = ELK_TYPE_U16, .value.as_u16 = 9 },
	};
	const char*		endpoints[] = { "ep" };
	const elk_device_options_t	device = {
		.name = "pump",
		.id.modbus.address = 7,
		.points = points,
		.point_count = ARRAY_COUNT(points),
		.endpoints = endpoints,
		.endpoint_count = ARRAY_COUNT(endpoints),
	};
	elk_endpoint_options_t	options = ELK_ENDPOINT_OPTIONS_INIT(.id = "ep", .port = 0);
	const elk_options_t	opts = {
		.devices = &device,
		.device_count = 1,
		.endpoints = &options,
		.endpoint_count = 1,
	};
	elk_endpoint_options_t	actual;
	elk_device_t*		dev;
	double			value;

	ASSERT_EQ(elk_build(&ctx, &opts), ELK_OK);
	DEFER(ts_defer_destroy, &ctx);
	ASSERT(ctx != NULL);
	ASSERT_EQ(elk_device_count(ctx), 1);
	ASSERT_EQ(elk_endpoint_at(ctx, 0) != NULL);
	dev = elk_find_device(ctx, 7);
	ASSERT(dev != NULL);
	ASSERT_EQ(strcmp(elk_device_endpoint_at(dev, 0), "ep"), 0);
	ASSERT_EQ(ts_get_number(dev, ELK_HOLDING, 0, &value), ELK_OK);
	ASSERT_EQ(value, 42);
	ASSERT_EQ(ts_get_number(dev, ELK_INPUT, 3, &value), ELK_OK);
	ASSERT_EQ(value, 9);
	ASSERT_EQ(elk_endpoint_options(elk_endpoint_at(ctx, 0), &actual), ELK_OK);
	ASSERT(actual.port != 0);
}

TEST(ApiBuildAppliesDeviceFaults)
{
	elk_t*				ctx = NULL;
	static const elk_fault_t	delay = { .percent = 100, .delay_ms = 10 };
	static const elk_fault_t* const	faults[ELK_FAULT_KIND_COUNT] = { [ELK_FAULT_DELAY] = &delay };
	const elk_device_options_t	device = {
		.id.modbus.address = 3,
		.faults = faults,
	};
	const elk_options_t	opts = { .devices = &device, .device_count = 1 };
	elk_device_info_t	info;

	ASSERT_EQ(elk_build(&ctx, &opts), ELK_OK);
	DEFER(ts_defer_destroy, &ctx);
	ASSERT_EQ(elk_device_count(ctx), 1);
	ASSERT(elk_device_info(elk_device_at(ctx, 0), &info));
	ASSERT(info.faults[ELK_FAULT_DELAY].present);
	ASSERT_EQ(info.faults[ELK_FAULT_DELAY].delay_ms, 10);
}

TEST(ApiBuildAppliesEndpointFaults)
{
	elk_t*				ctx = NULL;
	static const elk_fault_t	delay = { .percent = 100, .delay_ms = 10 };
	static const elk_fault_t* const	faults[ELK_FAULT_KIND_COUNT] = { [ELK_FAULT_DELAY] = &delay };
	const char*			endpoint_ids[] = { "ep" };
	const elk_device_options_t	device = {
		.id.modbus.address = 3,
		.endpoints = endpoint_ids,
		.endpoint_count = ARRAY_COUNT(endpoint_ids),
	};
	elk_endpoint_options_t		endpoint = ELK_ENDPOINT_OPTIONS_INIT();
	const elk_options_t		opts = {
		.devices = &device,
		.device_count = 1,
		.endpoints = &endpoint,
		.endpoint_count = 1,
	};
	elk_fault_t			got;

	endpoint.id = "ep";
	endpoint.port = 0;
	endpoint.faults = faults;
	ASSERT_EQ(elk_build(&ctx, &opts), ELK_OK);
	DEFER(ts_defer_destroy, &ctx);
	ASSERT(elk_endpoint_fault(elk_endpoint_at(ctx, 0), ELK_FAULT_DELAY, &got));
	ASSERT_EQ(got.delay_ms, 10);
}

TEST(ApiBuildNamesAnInvalidEndpointFault)
{
	elk_t*				ctx = NULL;
	static const elk_fault_t	error = { .percent = 100, .code = 4 };
	static const elk_fault_t* const	faults[ELK_FAULT_KIND_COUNT] = { [ELK_FAULT_ERROR] = &error };
	const char*			endpoint_ids[] = { "ep" };
	const elk_device_options_t	device = {
		.id.modbus.address = 3,
		.endpoints = endpoint_ids,
		.endpoint_count = ARRAY_COUNT(endpoint_ids),
	};
	elk_endpoint_options_t		endpoint = ELK_ENDPOINT_OPTIONS_INIT();
	const elk_options_t		opts = {
		.devices = &device,
		.device_count = 1,
		.endpoints = &endpoint,
		.endpoint_count = 1,
	};

	endpoint.id = "ep";
	endpoint.port = 0;
	endpoint.faults = faults;
	ASSERT_EQ(elk_build(&ctx, &opts), ELK_ERR_INVALID);
	ASSERT(ctx == NULL);
	ASSERT(strstr(elk_last_error(NULL), "endpoints[ep]: faults[error]") != NULL);
}

TEST(ApiEndpointCreateAppliesFaults)
{
	elk_device_t*			device = NULL;
	elk_endpoint_t*			endpoint = NULL;
	static const elk_fault_t	delay = { .percent = 100, .delay_ms = 10 };
	static const elk_fault_t* const	faults[ELK_FAULT_KIND_COUNT] = { [ELK_FAULT_DELAY] = &delay };
	elk_endpoint_options_t		options = ELK_ENDPOINT_OPTIONS_INIT(.id = "ep", .port = 0, .faults = faults);
	elk_fault_t			got;

	ASSERT_EQ(elk_add_device(ts_ctx, &(elk_protocol_ids_t){ .modbus = { .address = 3 } }, NULL, &device), ELK_OK);
	ASSERT_EQ(elk_device_add_endpoint(device, "ep"), ELK_OK);
	ASSERT_EQ(elk_endpoint_create(ts_ctx, &options, &endpoint), ELK_OK);
	ASSERT(endpoint != NULL);
	ASSERT(elk_endpoint_fault(endpoint, ELK_FAULT_DELAY, &got));
	ASSERT_EQ(got.delay_ms, 10);
}

TEST(ApiEndpointCreateRejectsAnInvalidFault)
{
	elk_device_t*			device = NULL;
	elk_endpoint_t*			endpoint = NULL;
	static const elk_fault_t	error = { .percent = 100, .code = 4 };
	static const elk_fault_t* const	faults[ELK_FAULT_KIND_COUNT] = { [ELK_FAULT_ERROR] = &error };
	elk_endpoint_options_t		options = ELK_ENDPOINT_OPTIONS_INIT(.id = "ep", .port = 0, .faults = faults);

	ASSERT_EQ(elk_add_device(ts_ctx, &(elk_protocol_ids_t){ .modbus = { .address = 3 } }, NULL, &device), ELK_OK);
	ASSERT_EQ(elk_device_add_endpoint(device, "ep"), ELK_OK);
	ASSERT_EQ(elk_endpoint_create(ts_ctx, &options, &endpoint), ELK_ERR_INVALID);
	ASSERT(endpoint == NULL);
	ASSERT(strstr(elk_last_error(ts_ctx), "faults[error]") != NULL);
	options.faults = NULL;	/* the failed endpoint released its slot */
	ASSERT_EQ(elk_endpoint_create(ts_ctx, &options, &endpoint), ELK_OK);
}

TEST(ApiBuildNamesTheFailingEntry)
{
	elk_point_t	points[] = { holding(0, 1), holding(0, 2) };
	const elk_device_options_t	device = {
		.name = "boiler",
		.id.modbus.address = 1,
		.points = points,
		.point_count = ARRAY_COUNT(points),
	};
	const elk_options_t	opts = { .devices = &device, .device_count = 1 };
	elk_t*		ctx = NULL;

	points[1].name = "temperature";
	ASSERT_EQ(elk_build(&ctx, &opts), ELK_ERR_INVALID);
	ASSERT(ctx == NULL);
	ASSERT(strstr(elk_last_error(NULL), "devices[boiler].points[temperature]") != NULL);
}

TEST(ApiBuildRejectsInvalidDescriptions)
{
	elk_t*			ctx = (elk_t*)1;
	const elk_options_t	empty = { 0 };
	const elk_options_t	bad_tui = { .tui_ms = 9 };
	elk_device_options_t	device = { 0 };
	const elk_options_t	missing_points = { .devices = &device, .device_count = 1 };

	ASSERT_EQ(elk_build(NULL, &empty), ELK_ERR_INVALID);
	ASSERT_EQ(elk_build(&ctx, NULL), ELK_ERR_INVALID);
	ASSERT(ctx == NULL);
	ASSERT_EQ(elk_build(&ctx, &bad_tui), ELK_ERR_INVALID);
	ASSERT(ctx == NULL);
	device.point_count = 1;
	ASSERT_EQ(elk_build(&ctx, &missing_points), ELK_ERR_INVALID);
	ASSERT(ctx == NULL);
	ASSERT(strstr(elk_last_error(NULL), "devices[0].point_count") != NULL);
}

/* Runs elk_build() on `opts` and checks it fails with `fragment` in the message. */
static void
build_fails_with(const elk_options_t* opts, const char* fragment)
{
	elk_t*	ctx = NULL;

	ASSERT_EQ(elk_build(&ctx, opts), ELK_ERR_INVALID);
	ASSERT(ctx == NULL);
	ASSERT_MSG(strstr(elk_last_error(NULL), fragment) != NULL, "expected '%s', got: %s",
		   fragment, elk_last_error(NULL));
}

TEST(ApiBuildDeclaresDeviceData)
{
	elk_t*				ctx = NULL;
	static const uint16_t		words[] = { 11, 12 };
	static const uint8_t		bytes[] = { 0xAB, 0xCD };
	static const elk_file_record_t	record = { .file = 4, .record = 7, .count = 2, .values = words };
	static const elk_fifo_t		fifo = { .address = 100, .count = 2, .values = words };
	static const elk_canopen_object_t object = { .node = 1, .index = 0x1000, .length = 2, .data = bytes };
	static const elk_id_object_t	ids[] = {
		{ .id = 0x81, .value = "second" },
		{ .id = ELK_ID_VENDOR_NAME, .value = "acme" },
		{ .id = 0x80, .value = "first" },
	};
	const elk_device_options_t	device = {
		.name = "d",
		.id.modbus.address = 1,
		.file_records = &record,
		.file_record_count = 1,
		.fifos = &fifo,
		.fifo_count = 1,
		.canopen_objects = &object,
		.canopen_object_count = 1,
		.device_id_objects = ids,
		.device_id_object_count = ARRAY_COUNT(ids),
		.server_id_additional_data = bytes,
		.server_id_additional_data_len = 2,
		.com_event_log = bytes,
		.com_event_log_count = 2,
		.server_id = 42,
		.has_run_indicator = true,
		.exception_status = 5,
		.com_status = 0xFFFF,
	};
	const elk_options_t		desc = { .devices = &device, .device_count = 1 };
	uint16_t			read[2] = { 0 };
	uint8_t				data[2] = { 0 };

	ASSERT_MSG(elk_build(&ctx, &desc) == ELK_OK, "%s", elk_last_error(NULL));
	DEFER(ts_defer_destroy, &ctx);
	ASSERT_EQ(elk_device_read_file_records(elk_device_at(ctx, 0), 4, 7, 2, read), ELK_OK);
	ASSERT_EQ(read[1], 12);
	ASSERT_EQ(elk_device_read_canopen(elk_device_at(ctx, 0), 1, 0x1000, 0, 0, 2, data), ELK_OK);
	ASSERT_EQ(data[1], 0xCD);
	{
		const device_t*	dev = elk_device_at(ctx, 0);

		ASSERT_EQ(dev->server_id, 42);
		ASSERT_EQ(dev->run_indicator, 0);
		ASSERT_EQ(dev->server_id_additional_data_len, 2);
		ASSERT_EQ(dev->com_event_log_count, 2);
		ASSERT_EQ(dev->exception_status, 5);
		ASSERT_EQ(dev->com_status, 0xFFFF);
		ASSERT(strcmp(dev->device_id[ELK_ID_VENDOR_NAME], "acme") == 0);
		/* Extended objects are kept in id order, whatever order they are listed in. */
		ASSERT_EQ(dev->extended_id_count, 2);
		ASSERT_EQ(dev->extended_id[0].id, 0x80);
	}
}

TEST(ApiBuildNamesInvalidDeviceData)
{
	static const elk_id_object_t	twice[] = { { .id = 0, .value = "a" }, { .id = 0, .value = "b" } };
	static const elk_id_object_t	range = { .id = 7, .value = "a" };
	static const elk_fifo_t		fifos[] = { { .address = 1 }, { .address = 1 } };
	elk_device_options_t		device = { .name = "d", .device_id_objects = twice, .device_id_object_count = 2 };
	const elk_options_t		desc = { .devices = &device, .device_count = 1 };

	build_fails_with(&desc, "devices[d].device_id_objects[1]");
	device.device_id_objects = &range;
	device.device_id_object_count = 1;
	build_fails_with(&desc, "devices[d].device_id_objects[0]");
	device = (elk_device_options_t){ .name = "d", .fifos = fifos, .fifo_count = 2 };
	build_fails_with(&desc, "devices[d].fifos[1]");
	device = (elk_device_options_t){ .name = "d", .com_event_log_count = 1 };
	build_fails_with(&desc, "devices[d].com_event_log_count");
}

/* elk_build() applies the checks a config applies (#199). */
TEST(ApiBuildAppliesTheChecksOfAConfig)
{
	const char*		endpoints[] = { "ep", "ep-typo" };
	elk_point_t		points[2] = { holding(0, 1), holding(1, 2) };
	elk_custom_fault_t	faults[2] = { elk_custom_fault_defaults(), elk_custom_fault_defaults() };
	elk_device_options_t	devices[2] = {
		{ .name = "a", .id.modbus.address = 1, .endpoints = endpoints, .endpoint_count = 1 },
		{ .name = "b", .id.modbus.address = 2, .endpoints = endpoints, .endpoint_count = 1 },
	};
	elk_endpoint_options_t	endpoint = ELK_ENDPOINT_OPTIONS_INIT(.id = "ep", .port = 0);
	elk_options_t		opts = { .devices = devices, .device_count = 2, .endpoints = &endpoint,
					 .endpoint_count = 1 };

	/* A mistyped endpoint id of a device whose endpoint serves another device. */
	devices[1].endpoints = &endpoints[1];
	build_fails_with(&opts, "devices[b].endpoints[ep-typo]: no endpoint of the description has this id");
	devices[1].endpoints = endpoints;

	/* Unit 0 and 248-255 on an RTU endpoint; a zeroed device is unit 0. */
	endpoint.transport = ELK_TRANSPORT_RTU_PTY;
	devices[0].id.modbus.address = 0;
	build_fails_with(&opts, "device 'a': unit id 0 is not valid for rtu-pty");
	devices[0].id.modbus.address = 248;
	build_fails_with(&opts, "device 'a': unit id 248 is not valid");
	devices[0].id.modbus.address = 1;
	endpoint.transport = ELK_TRANSPORT_TCP;

	/* Two custom faults with one name. */
	snprintf(faults[0].name, sizeof(faults[0].name), "cf");
	snprintf(faults[1].name, sizeof(faults[1].name), "cf");
	faults[0].fn = noop_fault;
	faults[1].fn = noop_fault;
	devices[0].custom_faults = faults;
	devices[0].custom_fault_count = 2;
	build_fails_with(&opts, "devices[a].custom_faults[1]: custom_faults[0] has the same name 'cf'");
	devices[0].custom_fault_count = 0;

	/* Duplicate point names or topics, a topic without a device prefix, a name outside the charset. */
	devices[0].points = points;
	devices[0].point_count = 2;
	points[0].name = "level";
	points[1].name = "level";
	build_fails_with(&opts, "another point of the device has this name");
	points[1].name = "Level";
	build_fails_with(&opts, "point name must be 1 to 63 lowercase letters, digits or '-'");
	points[1].name = "flow";
	points[0].id.mqtt = "/t";
	points[1].id.mqtt = "/t";
	devices[0].id.mqtt = "/a";
	build_fails_with(&opts, "another point of the device publishes this mqtt topic");
	points[1].id.mqtt = NULL;
	devices[0].id.mqtt = NULL;
	build_fails_with(&opts, "the point has an mqtt topic but the device has no mqtt prefix");
	devices[0].id.mqtt = "/a";

	/* What is left is valid, and any_unit on devices of two separate endpoints is too. */
	{
		elk_t*			ctx = NULL;
		elk_endpoint_options_t	two[2] = {
			ELK_ENDPOINT_OPTIONS_INIT(.id = "ep", .port = 0),
			ELK_ENDPOINT_OPTIONS_INIT(.id = "ep-typo", .port = 0),
		};

		devices[0].any_unit = true;
		devices[1].any_unit = true;
		devices[1].endpoints = &endpoints[1];
		opts.endpoints = two;
		opts.endpoint_count = 2;
		ASSERT_MSG(elk_build(&ctx, &opts) == ELK_OK, "%s", elk_last_error(NULL));
		DEFER(ts_defer_destroy, &ctx);
	}
	devices[1].endpoints = endpoints;
	opts.endpoints = &endpoint;
	opts.endpoint_count = 1;
	build_fails_with(&opts, "devices[b].endpoints[ep]: devices 'a' and 'b' both answer every unit id on endpoint 'ep'");
}

#ifndef _WIN32	/* PTY mode does not exist on Windows */
/* Two serial endpoints cannot open one serial device (#199). */
TEST(ApiEndpointRejectsASerialDeviceInUse)
{
	elk_device_t*		dev = NULL;
	elk_endpoint_t*		pty = NULL;
	elk_endpoint_t*		serial = NULL;
	elk_endpoint_options_t	o = elk_endpoint_options_defaults();
	char			path[256];

	ASSERT_EQ(elk_add_device(ts_ctx, &(elk_protocol_ids_t){ .modbus = { .address = 1 } }, "d", &dev), ELK_OK);
	ASSERT_EQ(elk_device_add_endpoint(dev, "pty"), ELK_OK);
	ASSERT_EQ(elk_device_add_endpoint(dev, "one"), ELK_OK);
	ASSERT_EQ(elk_device_add_endpoint(dev, "two"), ELK_OK);
	o.id = "pty";
	o.transport = ELK_TRANSPORT_RTU_PTY;
	ASSERT_EQ(elk_endpoint_create(ts_ctx, &o, &pty), ELK_OK);
	snprintf(path, sizeof(path), "%s", elk_endpoint_pty_name(pty));
	o.id = "one";
	o.transport = ELK_TRANSPORT_RTU_DEVICE;
	o.path = path;
	o.baud = 9600;
	ASSERT_MSG(elk_endpoint_create(ts_ctx, &o, &serial) == ELK_OK, "%s", elk_last_error(ts_ctx));
	o.id = "two";
	ASSERT_EQ(elk_endpoint_check(ts_ctx, &o), ELK_ERR_INVALID);
	ASSERT(strstr(elk_last_error(ts_ctx), "endpoints 'one' and 'two' both use the serial device") != NULL);
}
#endif

TEST(ApiBuildDeclaresRemotes)
{
	elk_t*			ctx = NULL;
	elk_client_options_t	options = ELK_CLIENT_OPTIONS_INIT(.port = 4242);
	elk_remote_options_t	remote = { 0 };
	const elk_options_t	desc = { .remotes = &remote, .remote_count = 1 };
	elk_remote_info_t	info;

	remote.name = "plc";
	remote.options = options;
	remote.unit_id = 3;
	ASSERT_EQ(elk_build(&ctx, &desc), ELK_OK);
	DEFER(ts_defer_destroy, &ctx);
	ASSERT_EQ(elk_remote_count(ctx), 1);
	ASSERT_EQ(elk_remote_info(ctx, "plc", &info), ELK_OK);
	ASSERT_EQ(info.unit_id, 3);
}

TEST(ApiBuildDeclaresAGateway)
{
	elk_t*				ctx = NULL;
	elk_client_options_t		options = ELK_CLIENT_OPTIONS_INIT(.port = 4242);
	elk_remote_options_t		remote = { .name = "plc", .options = options, .unit_id = 1 };
	const elk_device_options_t	device = {
		.name = "gw",
		.gateway = "plc",
		.gateway_unit = 7,
	};
	const elk_options_t		desc = {
		.devices = &device,
		.device_count = 1,
		.remotes = &remote,
		.remote_count = 1,
	};
	elk_device_info_t		info;

	ASSERT_EQ(elk_build(&ctx, &desc), ELK_OK);
	DEFER(ts_defer_destroy, &ctx);
	ASSERT(elk_device_info(elk_device_at(ctx, 0), &info));
	ASSERT(info.gateway != NULL && strcmp(info.gateway, "plc") == 0);
	ASSERT_EQ(info.gateway_unit, 7);
}

TEST(ApiBuildNamesAnInvalidGateway)
{
	elk_t*				ctx = NULL;
	elk_device_options_t		device = { .name = "gw", .gateway = "nope" };
	const elk_options_t		desc = { .devices = &device, .device_count = 1 };

	ASSERT_EQ(elk_build(&ctx, &desc), ELK_ERR_INVALID);
	ASSERT(ctx == NULL);
	ASSERT(strstr(elk_last_error(NULL), "devices[gw].gateway") != NULL);
}

TEST(ApiBuildDeclaresFunctionCodes)
{
	elk_t*				ctx = NULL;
	static const elk_function_t	functions[] = { { .name = "echo", .id.modbus = 0x64, .fn = echo_function } };
	const elk_device_options_t	device = {
		.name = "d",
		.id.modbus.address = 1,
		.functions = functions,
		.function_count = ARRAY_COUNT(functions),
	};
	const elk_options_t		desc = { .devices = &device, .device_count = 1 };
	elk_device_info_t		info;

	ASSERT_EQ(elk_build(&ctx, &desc), ELK_OK);
	DEFER(ts_defer_destroy, &ctx);
	ASSERT(elk_device_info(elk_device_at(ctx, 0), &info));
	ASSERT_EQ(info.function_count, 1);
	ASSERT_EQ(info.functions[0].id.modbus, 0x64);
	ASSERT_EQ(strcmp(info.functions[0].name, "echo"), 0);
}

TEST(ApiBuildNamesAnInvalidFunction)
{
	elk_t*				ctx = NULL;
	static const elk_function_t	functions[] = { { .name = "fc", .id.modbus = 0x03, .fn = echo_function } };	/* built in */
	const elk_device_options_t	device = {
		.name = "d",
		.functions = functions,
		.function_count = ARRAY_COUNT(functions),
	};
	const elk_options_t		desc = { .devices = &device, .device_count = 1 };

	ASSERT_EQ(elk_build(&ctx, &desc), ELK_ERR_INVALID);
	ASSERT(ctx == NULL);
	ASSERT(strstr(elk_last_error(NULL), "devices[d].functions[0]") != NULL);
}

TEST(ApiBuildDeclaresCustomFaults)
{
	elk_t*			ctx = NULL;
	elk_custom_fault_t	fault = elk_custom_fault_defaults();
	elk_custom_fault_t	got;
	const elk_device_options_t device = {
		.name = "d",
		.id.modbus.address = 1,
		.custom_faults = &fault,
		.custom_fault_count = 1,
	};
	const elk_options_t	desc = { .devices = &device, .device_count = 1 };

	snprintf(fault.name, sizeof(fault.name), "cf");
	fault.fn = noop_fault;
	ASSERT_EQ(elk_build(&ctx, &desc), ELK_OK);
	DEFER(ts_defer_destroy, &ctx);
	ASSERT_EQ(elk_device_custom_fault_count(elk_device_at(ctx, 0)), 1);
	ASSERT(elk_device_custom_fault_at(elk_device_at(ctx, 0), 0, &got));
	ASSERT_EQ(strcmp(got.name, "cf"), 0);
}

TEST(ApiBuildNamesAnInvalidCustomFault)
{
	elk_t*			ctx = NULL;
	elk_custom_fault_t	fault = elk_custom_fault_defaults();	/* no handler */
	const elk_device_options_t device = {
		.name = "d",
		.custom_faults = &fault,
		.custom_fault_count = 1,
	};
	const elk_options_t	desc = { .devices = &device, .device_count = 1 };

	snprintf(fault.name, sizeof(fault.name), "cf");
	ASSERT_EQ(elk_build(&ctx, &desc), ELK_ERR_INVALID);
	ASSERT(ctx == NULL);
	ASSERT(strstr(elk_last_error(NULL), "devices[d].custom_faults[0]") != NULL);
}

TEST(ApiBuildNamesAnInvalidRemote)
{
	elk_t*			ctx = NULL;
	elk_client_options_t	options = ELK_CLIENT_OPTIONS_INIT(.port = 4242);
	elk_remote_options_t	remote = { 0 };
	const elk_options_t	desc = { .remotes = &remote, .remote_count = 1 };

	remote.name = "plc";
	remote.options = options;
	remote.unit_id = 0;	/* unit 0 addresses no PLC */
	ASSERT_EQ(elk_build(&ctx, &desc), ELK_ERR_INVALID);
	ASSERT(ctx == NULL);
	ASSERT(strstr(elk_last_error(NULL), "remotes[plc]") != NULL);
	remote.unit_id = 1;
	remote.name = NULL;
	ASSERT_EQ(elk_build(&ctx, &desc), ELK_ERR_INVALID);
	ASSERT(ctx == NULL);
	ASSERT(strstr(elk_last_error(NULL), "remotes[0].name") != NULL);
}

/* A failing point is named by its name, with or without a topic, however long (#200). */
TEST(ApiBuildNamesAFailingPointByName)
{
	elk_t*			ctx = NULL;
	char			name[64];
	elk_point_t		points[2] = { holding(0, 1), holding(0, 1) };
	elk_device_options_t	device = { .points = points, .point_count = 2 };
	const elk_options_t	desc = { .devices = &device, .device_count = 1 };

	memset(name, 'a', sizeof(name) - 1);
	name[sizeof(name) - 1] = '\0';
	device.name = "boiler";
	points[0].name = "first";
	points[1].name = name;
	ASSERT_EQ(elk_build(&ctx, &desc), ELK_ERR_INVALID);
	ASSERT(ctx == NULL);
	ASSERT(strstr(elk_last_error(NULL), "devices[boiler].points[") != NULL);
	ASSERT(strstr(elk_last_error(NULL), name) != NULL);
	ASSERT(strstr(elk_last_error(NULL), "address") != NULL);

	points[1].name = NULL;
	ASSERT_EQ(elk_build(&ctx, &desc), ELK_ERR_INVALID);
	ASSERT(strstr(elk_last_error(NULL), "devices[boiler].points[1]") != NULL);

	points[0].name = "first";
	points[1] = holding(1, 1);
	points[1].name = "second";
	points[1].id.mqtt = "topic";
	ASSERT_EQ(elk_build(&ctx, &desc), ELK_ERR_INVALID);
	ASSERT(strstr(elk_last_error(NULL), "devices[boiler].points[second]") != NULL);
}

#if !WITH_TLS
/* A remote the build cannot support reports ELK_ERR_UNSUPPORTED, not ELK_ERR_INVALID (#200). */
TEST(ApiBuildKeepsTheCodeOfAFailedRemote)
{
	elk_t*			ctx = NULL;
	elk_client_options_t	options = ELK_CLIENT_OPTIONS_INIT(.port = 4242, .tls_enabled = true);
	elk_remote_options_t	remote = { .name = "plc", .unit_id = 1 };
	const elk_options_t	desc = { .remotes = &remote, .remote_count = 1 };

	remote.options = options;
	ASSERT_EQ(elk_build(&ctx, &desc), ELK_ERR_UNSUPPORTED);
	ASSERT(ctx == NULL);
	ASSERT(strstr(elk_last_error(NULL), "remotes[plc]") != NULL);
}
#endif

/* Addresses near UINT32_MAX must not wrap the range checks (#209). */
TEST(ApiAddressesNearUint32MaxAreRejected)
{
	elk_device_t*	dev = NULL;
	elk_point_t	p;
	uint16_t	words[2] = { 1, 1 };

	ASSERT_EQ(elk_add_device(ts_ctx, &(elk_protocol_ids_t){ .modbus = { .address = 1 } }, "d", &dev), ELK_OK);
	p = holding(0, 42);
	ASSERT_EQ(elk_device_add_point(dev, &p), ELK_OK);

	ASSERT_EQ(elk_device_read(dev, ELK_HOLDING, 0xFFFFFFFFu, 2, words), ELK_ERR_INVALID);
	ASSERT_EQ(elk_device_read(dev, ELK_HOLDING, 0xFFFFFFFFu, 1, words), ELK_ERR_INVALID);
	ASSERT_EQ(elk_device_read(dev, ELK_HOLDING, 1, 0xFFFFFFFFu, words), ELK_ERR_INVALID);
	ASSERT_EQ(elk_device_write(dev, ELK_HOLDING, 0xFFFFFFFFu, 2, words), ELK_ERR_INVALID);
	ASSERT_EQ(elk_device_write(dev, ELK_HOLDING, 0xFFFFFFFEu, 2, words), ELK_ERR_INVALID);
	for (uint32_t address = 0xFFFFFFFEu; address != 0; address++)
	{
		p = (elk_point_t){ .id.modbus.space = ELK_HOLDING, .id.modbus.address = address,
				   .type = ELK_TYPE_U32, .readable = true };
		ASSERT_EQ(elk_device_add_point(dev, &p), ELK_ERR_INVALID);
	}
	p = (elk_point_t){ .id.modbus.space = ELK_HOLDING, .id.modbus.address = 65535,
			   .type = ELK_TYPE_U32, .readable = true };
	ASSERT_EQ(elk_device_add_point(dev, &p), ELK_ERR_INVALID);
	p.id.modbus.address = 65534;
	ASSERT_EQ(elk_device_add_point(dev, &p), ELK_OK);
}

TEST(ApiStatic64BitStartValuesAreExact)
{
	elk_device_t*	dev;
	elk_point_t	p;
	uint16_t	words[4] = { 0 };

	ASSERT_EQ(elk_add_device(ts_ctx, &(elk_protocol_ids_t){ .modbus = { .address = 1 } }, "meter", &dev), ELK_OK);

	/* 2^53 + 1, which a double cannot hold, and the most negative S64. */
	p = (elk_point_t){ .id.modbus.space = ELK_HOLDING, .type = ELK_TYPE_U64, .value.as_u64 = 9007199254740993ull };
	ASSERT_EQ(elk_device_add_point(dev, &p), ELK_OK);
	ASSERT_EQ(elk_device_read(dev, ELK_HOLDING, 0, 4, words), ELK_OK);
	ASSERT_MSG(words[0] == 0x20 && words[1] == 0 && words[2] == 0 && words[3] == 1, "%u %u %u %u",
		   words[0], words[1], words[2], words[3]);
	p = (elk_point_t){ .id.modbus.space = ELK_HOLDING, .id.modbus.address = 4, .type = ELK_TYPE_S64,
			   .value.as_s64 = INT64_MIN + 1 };
	ASSERT_EQ(elk_device_add_point(dev, &p), ELK_OK);
	ASSERT_EQ(elk_device_read(dev, ELK_HOLDING, 4, 4, words), ELK_OK);
	ASSERT(words[0] == 0x8000 && words[1] == 0 && words[2] == 0 && words[3] == 1);
}

TEST(ApiEveryTypeStartsFromItsOwnValueMember)
{
	elk_device_t*	dev;
	double		v = 0;

	ASSERT_EQ(elk_add_device(ts_ctx, &(elk_protocol_ids_t){ .modbus = { .address = 1 } }, "meter", &dev), ELK_OK);

	const struct
	{
		elk_point_t	point;
		double		expected;
	} cases[] = {
		{ { .type = ELK_TYPE_U16, .value.as_u16 = 65535 },	65535 },
		{ { .type = ELK_TYPE_S16, .value.as_s16 = -2 },		-2 },
		{ { .type = ELK_TYPE_U32, .value.as_u32 = 4000000000u },	4000000000.0 },
		{ { .type = ELK_TYPE_S32, .value.as_s32 = -100000 },	-100000 },
		{ { .type = ELK_TYPE_F32, .value.as_f32 = 1.5f },		1.5 },
		{ { .type = ELK_TYPE_F64, .value.as_f64 = -2.25 },	-2.25 },
	};

	for (uint32_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++)
	{
		elk_point_t	p = cases[i].point;

		p.id.modbus.space   = ELK_HOLDING;
		p.id.modbus.address = 4 * i;
		ASSERT_EQ(elk_device_add_point(dev, &p), ELK_OK);
		ASSERT_EQ(ts_get_number(dev, ELK_HOLDING, 4 * i, &v), ELK_OK);
		ASSERT_MSG(v == cases[i].expected, "case %u: %f", i, v);
	}
}

TEST(ApiDevicesPointsAndValues)
{
	elk_device_t* dev;
	elk_point_t	p;
	uint16_t	words[2] = { 0, 0 };
	double		v = 0;

	ASSERT_EQ(ts_ctx != NULL);
	elk_add_device(ts_ctx, &(elk_protocol_ids_t){ .modbus = { .address = 7 } }, "pump", &dev);
	ASSERT_EQ(dev != NULL && elk_find_device(ts_ctx, 7) == dev);
	ASSERT_EQ(elk_find_device(ts_ctx, 8), NULL);
	ASSERT_EQ(elk_add_device(ts_ctx, &(elk_protocol_ids_t){ .modbus = { .address = 8 } }, "pump", &dev), ELK_ERR_INVALID);
	ASSERT(dev == NULL && strstr(elk_last_error(ts_ctx), "already used") != NULL);
	dev = elk_find_device(ts_ctx, 7);

	p = holding(0, 42);
	ASSERT_EQ(elk_device_add_point(dev, &p), ELK_OK);
	p = (elk_point_t){ .id.modbus.space = ELK_INPUT, .id.modbus.address = 10, .type = ELK_TYPE_F32, .value.as_f32 = 1.5,
			      .word_order = ELK_WORDS_LOW_FIRST, .readable = true };
	ASSERT_EQ(elk_device_add_point(dev, &p), ELK_OK);
	p = (elk_point_t){ .id.modbus.space = ELK_COIL, .id.modbus.address = 3, .type = ELK_TYPE_BOOL, .value.as_bool = true, .readable = true };
	ASSERT_EQ(elk_device_add_point(dev, &p), ELK_OK);
	p = (elk_point_t){ .id.modbus.space = ELK_HOLDING, .id.modbus.address = 20, .type = ELK_TYPE_U16,
			      .kind = ELK_POINT_RAMP,
			      .ramp = { .from = 5, .to = 5, .step = 1, .every_ms = 1000, .mode = ELK_RAMP_HOLD }, .readable = true };
	ASSERT_EQ(elk_device_add_point(dev, &p), ELK_OK);

	ASSERT_EQ(elk_device_read(dev, ELK_HOLDING, 0, 1, words) == ELK_OK && words[0] == 42);
	ASSERT_EQ(ts_get_number(dev, ELK_INPUT, 10, &v) == ELK_OK && v == 1.5);
	ASSERT_EQ(ts_get_number(dev, ELK_COIL, 3, &v) == ELK_OK && v == 1.0);
	ASSERT_EQ(ts_get_number(dev, ELK_HOLDING, 20, &v) == ELK_OK && v == 5.0);
	ASSERT_EQ(ts_get_number(dev, ELK_HOLDING, 1, &v) != ELK_OK);	/* undefined */
	ASSERT_EQ(elk_device_read(dev, ELK_HOLDING, 0, 2, words) != ELK_OK);	/* 1 is undefined */

	/* A raw write behaves like a client write; the point stays writable. */
	words[0] = 99;
	ASSERT_EQ(elk_device_write(dev, ELK_HOLDING, 0, 1, words), ELK_OK);
	ASSERT_EQ(ts_get_number(dev, ELK_HOLDING, 0, &v) == ELK_OK && v == 99);
	words[0] = 2;
	ASSERT_EQ(elk_device_write(dev, ELK_COIL, 3, 1, words) != ELK_OK);	/* bits are 0/1 */

	/* set_value claims the point for the host, also on read-only spaces. */
	ASSERT_EQ(ts_set_number(dev, ELK_INPUT, 10, -2.25), ELK_OK);
	ASSERT_EQ(ts_get_number(dev, ELK_INPUT, 10, &v) == ELK_OK && v == -2.25);
	ASSERT_EQ(ts_set_number(dev, ELK_COIL, 3, 0), ELK_OK);
	ASSERT_EQ(ts_get_number(dev, ELK_COIL, 3, &v) == ELK_OK && v == 0.0);
	words[0] = 1;
	ASSERT_EQ(elk_device_write(dev, ELK_COIL, 3, 1, words) != ELK_OK);	/* host-owned now */
	ASSERT_EQ(ts_set_number(dev, ELK_HOLDING, 5, 1) != ELK_OK);	/* no point there */
}

TEST(ApiReadOnlyPointsRefuseClientsButNotTheHost)
{
	elk_device_t* dev = NULL;
	elk_add_device(ts_ctx, &(elk_protocol_ids_t){ .modbus = { .address = 1 } }, "ro", &dev);
	elk_point_t	p = holding(0, 5);
	uint16_t	words[1] = { 77 };
	double		v = 0;

	p.read_only = true;
	ASSERT_EQ(elk_device_add_point(dev, &p), ELK_OK);
	p = (elk_point_t){ .id.modbus.space = ELK_INPUT, .id.modbus.address = 0, .type = ELK_TYPE_U16, .read_only = true };
	ASSERT_EQ(elk_device_add_point(dev, &p) != ELK_OK);

	ASSERT_EQ(elk_device_write(dev, ELK_HOLDING, 0, 1, words), ELK_OK);
	ASSERT_EQ(ts_get_number(dev, ELK_HOLDING, 0, &v) == ELK_OK && v == 77);
	ASSERT_EQ(ts_set_number(dev, ELK_HOLDING, 0, 12), ELK_OK);
	ASSERT_EQ(ts_get_number(dev, ELK_HOLDING, 0, &v) == ELK_OK && v == 12);
}

TEST(ApiClockPointsShowTheWallClock)
{
	elk_device_t* dev = NULL;
	elk_add_device(ts_ctx, &(elk_protocol_ids_t){ .modbus = { .address = 1 } }, "clock", &dev);
	elk_point_t	p = { .id.modbus.space = ELK_HOLDING, .type = ELK_TYPE_U16, .kind = ELK_POINT_CLOCK,
			      .clock_field = ELK_CLOCK_YEAR, .clock_utc = true, .readable = true };
	double		v = 0;

	ASSERT_EQ(elk_device_add_point(dev, &p), ELK_OK);
	ASSERT_EQ(ts_get_number(dev, ELK_HOLDING, 0, &v) == ELK_OK && v >= 2024);
	p.id.modbus.address     = 1;
	p.clock_field = ELK_CLOCK_UNIX;
	ASSERT_EQ(elk_device_add_point(dev, &p) != ELK_OK);
	ASSERT_EQ(strstr(elk_last_error(ts_ctx), "32-bit") != NULL);
}

/* ---- access hook ---- */

static struct hook_log_t
{
	int		calls;
	int		reads;
	int		writes;
	elk_access_t	last;
	uint16_t	values[8];
	uint8_t		order[4];	/* kinds in call order */
	uint8_t		answer;		/* exception to return */
	double		refresh;	/* READ: set holding 0 to this */
} hook_log;

static uint8_t
test_hook(void* user, elk_device_t* dev, const elk_access_t* a)
{
	(void)user;
	if (hook_log.calls < 4)
		hook_log.order[hook_log.calls] = (uint8_t)a->kind;
	hook_log.calls++;
	hook_log.last = *a;
	if (a->values)
		memcpy(hook_log.values, a->values, a->count * sizeof(uint16_t) > sizeof(hook_log.values) ?
		       sizeof(hook_log.values) : a->count * sizeof(uint16_t));
	if (a->kind == ELK_ACCESS_READ)
	{
		hook_log.reads++;
		if (!hook_log.answer)
			ts_set_number(dev, ELK_HOLDING, 0, hook_log.refresh);
	}
	else
		hook_log.writes++;
	return hook_log.answer;
}

static uint32_t
hook_pdu(elk_device_t* dev, const u8* req, u32 len, u8* resp)
{
	return modbus_handle_pdu(dev, 0, req, len, resp);
}

static elk_device_t*
hook_device(elk_t** ctx)
{
	elk_device_t*	dev = NULL;
	elk_point_t		p   = holding(0, 1);

	elk_create(ctx);
	elk_add_device(*ctx, &(elk_protocol_ids_t){ .modbus = { .address = 1 } }, "hook", &dev);
	for (uint32_t i = 0; i < 4; i++)
	{
		p = holding(i, 1);
		(void)elk_device_add_point(dev, &p);
	}
	p = holding(10, 5);
	p.read_only = true;
	(void)elk_device_add_point(dev, &p);
	p = (elk_point_t){ .id.modbus.space = ELK_COIL, .id.modbus.address = 0, .type = ELK_TYPE_BOOL, .readable = true };
	(void)elk_device_add_point(dev, &p);
	memset(&hook_log, 0, sizeof(hook_log));
	ASSERT_EQ(elk_device_set_access_hook(dev, test_hook, NULL), ELK_OK);
	return dev;
}

TEST(ApiAccessHookRefreshesValuesBeforeAClientRead)
{
	elk_t*	ctx = NULL;
	DEFER(ts_defer_destroy, &ctx);
	elk_device_t* dev = hook_device(&ctx);
	u8		resp[260];
	u8		req[] = { FC_READ_HOLDING_REGISTERS, 0, 0, 0, 2 };

	hook_log.refresh = 321;
	ASSERT_EQ(hook_pdu(dev, req, sizeof(req), resp), 6);
	ASSERT_EQ(resp[2] == 0x01 && resp[3] == 0x41 && resp[5] == 1);
	ASSERT_EQ(hook_log.calls == 1 && hook_log.last.kind == ELK_ACCESS_READ);
	ASSERT_EQ(hook_log.last.space == ELK_HOLDING && hook_log.last.address == 0);
	ASSERT_EQ(hook_log.last.count == 2 && hook_log.last.values == NULL);
	ASSERT_EQ(hook_log.last.function_code, FC_READ_HOLDING_REGISTERS);
}

TEST(ApiAccessHookReadExceptionAnswersIt)
{
	elk_t*	ctx = NULL;
	DEFER(ts_defer_destroy, &ctx);
	elk_device_t* dev = hook_device(&ctx);
	u8		resp[260];
	u8		req[] = { FC_READ_HOLDING_REGISTERS, 0, 0, 0, 1 };

	hook_log.answer = 6;
	ASSERT_EQ(hook_pdu(dev, req, sizeof(req), resp), 2);
	ASSERT_EQ(resp[0] == (FC_READ_HOLDING_REGISTERS | 0x80) && resp[1] == 6);
}

TEST(ApiAccessHookWriteVetoChangesNothing)
{
	elk_t*	ctx = NULL;
	DEFER(ts_defer_destroy, &ctx);
	elk_device_t* dev = hook_device(&ctx);
	u8		resp[260];
	u8		req[] = { FC_WRITE_MULTIPLE_REGISTERS, 0, 0, 0, 3, 6, 0, 7, 0, 8, 0, 9 };
	uint16_t	words[3];

	hook_log.answer = 4;
	ASSERT_EQ(hook_pdu(dev, req, sizeof(req), resp) == 2 && resp[1] == 4);
	ASSERT_EQ(hook_log.writes == 1 && hook_log.last.count == 3);
	ASSERT_EQ(hook_log.values[0] == 7 && hook_log.values[1] == 8 && hook_log.values[2] == 9);
	ASSERT_EQ(elk_device_read(dev, ELK_HOLDING, 0, 3, words), ELK_OK);
	ASSERT_EQ(words[0] == 1 && words[1] == 1 && words[2] == 1);

	hook_log.answer = 0;
	ASSERT_EQ(hook_pdu(dev, req, sizeof(req), resp), 5);
	ASSERT_EQ(elk_device_read(dev, ELK_HOLDING, 0, 3, words), ELK_OK);
	ASSERT_EQ(words[0] == 7 && words[1] == 8 && words[2] == 9);
}

TEST(ApiAccessHookSeesSingleCoilAndMaskWriteResults)
{
	elk_t*	ctx = NULL;
	DEFER(ts_defer_destroy, &ctx);
	elk_device_t* dev = hook_device(&ctx);
	u8		resp[260];
	u8		coil[] = { FC_WRITE_SINGLE_COIL, 0, 0, 0xFF, 0x00 };
	u8		mask[] = { FC_MASK_WRITE_REGISTER, 0, 1, 0x00, 0xF0, 0x00, 0x0A };
	u8		single[] = { FC_WRITE_SINGLE_REGISTER, 0, 2, 0x12, 0x34 };

	ASSERT_EQ(hook_pdu(dev, coil, sizeof(coil), resp), 5);
	ASSERT_EQ(hook_log.last.kind == ELK_ACCESS_WRITE && hook_log.last.space == ELK_COIL);
	ASSERT_EQ(hook_log.values[0] == 1 && hook_log.last.function_code == FC_WRITE_SINGLE_COIL);
	/* holding 1 is 1: (1 & 0x00F0) | (0x000A & ~0x00F0) = 0x0A */
	ASSERT_EQ(hook_pdu(dev, mask, sizeof(mask), resp), 7);
	ASSERT_EQ(hook_log.last.address == 1 && hook_log.last.count == 1 && hook_log.values[0] == 0x0A);
	ASSERT_EQ(hook_log.last.function_code, FC_MASK_WRITE_REGISTER);
	ASSERT_EQ(hook_pdu(dev, single, sizeof(single), resp), 5);
	ASSERT_EQ(hook_log.values[0] == 0x1234 && hook_log.last.function_code == FC_WRITE_SINGLE_REGISTER);
}

TEST(ApiAccessHookReadWriteMultipleWritesFirst)
{
	elk_t*	ctx = NULL;
	DEFER(ts_defer_destroy, &ctx);
	elk_device_t* dev = hook_device(&ctx);
	u8		resp[260];
	u8		req[] = { FC_READ_WRITE_MULTIPLE_REGISTERS, 0, 0, 0, 1, 0, 1, 0, 1, 2, 0, 9 };

	hook_log.refresh = 100;
	ASSERT_EQ(hook_pdu(dev, req, sizeof(req), resp), 4);
	ASSERT_EQ(hook_log.calls == 2 && hook_log.order[0] == ELK_ACCESS_WRITE);
	ASSERT_EQ(hook_log.order[1], ELK_ACCESS_READ);
	ASSERT_EQ(resp[2] == 0 && resp[3] == 100);
}

TEST(ApiAccessHookIsSkippedForBadRangesAndHostCalls)
{
	elk_t*	ctx = NULL;
	DEFER(ts_defer_destroy, &ctx);
	elk_device_t* dev = hook_device(&ctx);
	u8		resp[260];
	u8		undefined_read[] = { FC_READ_HOLDING_REGISTERS, 0x01, 0x00, 0, 1 };
	u8		undefined_write[] = { FC_WRITE_SINGLE_REGISTER, 0x01, 0x00, 0, 1 };
	u8		read_only_write[] = { FC_WRITE_SINGLE_REGISTER, 0, 10, 0, 1 };
	uint16_t	word = 5;

	ASSERT_EQ(hook_pdu(dev, undefined_read, sizeof(undefined_read), resp) == 2 && resp[1] == 2);
	ASSERT_EQ(hook_pdu(dev, undefined_write, sizeof(undefined_write), resp) == 2 && resp[1] == 2);
	ASSERT_EQ(hook_pdu(dev, read_only_write, sizeof(read_only_write), resp) == 2 && resp[1] == 2);
	ASSERT_EQ(elk_device_write(dev, ELK_HOLDING, 0, 1, &word), ELK_OK);
	ASSERT_EQ(ts_set_number(dev, ELK_HOLDING, 1, 3), ELK_OK);
	ASSERT_EQ(elk_device_read(dev, ELK_HOLDING, 0, 1, &word), ELK_OK);
	ASSERT_EQ(hook_log.calls, 0);
}

TEST(ApiAccessHookCanBeReplacedAndCleared)
{
	elk_t*	ctx = NULL;
	DEFER(ts_defer_destroy, &ctx);
	elk_device_t* dev = hook_device(&ctx);
	u8		resp[260];
	u8		req[] = { FC_READ_HOLDING_REGISTERS, 0, 0, 0, 1 };

	ASSERT_EQ(elk_device_set_access_hook(dev, test_hook, NULL), ELK_OK);	/* replace */
	ASSERT_EQ(hook_pdu(dev, req, sizeof(req), resp) == 4 && hook_log.calls == 1);
	ASSERT_EQ(elk_device_set_access_hook(dev, NULL, NULL), ELK_OK);
	ASSERT_EQ(hook_pdu(dev, req, sizeof(req), resp) == 4 && hook_log.calls == 1);
	ASSERT_EQ(elk_device_set_access_hook(NULL, test_hook, NULL) != ELK_OK);
}

static struct written_log_t
{
	int		calls;
	elk_access_t	seen[8];
	uint16_t	values[8][8];
	int		reentrant;	/* set holding 3 to calls on every notification */
} written_log;

static void
test_written(void* user, elk_device_t* dev, const elk_access_t* a)
{
	int	n = written_log.calls++;

	(void)user;
	if (n < 8)
	{
		written_log.seen[n] = *a;
		if (a->values)
			memcpy(written_log.values[n], a->values, (a->count < 8 ? a->count : 8) * sizeof(uint16_t));
	}
	if (written_log.reentrant)
		(void)ts_set_number(dev, ELK_HOLDING, 3, written_log.calls);
}

TEST(ApiWrittenHookRunsAfterEachClientWriteFunction)
{
	elk_t*	ctx = NULL;
	DEFER(ts_defer_destroy, &ctx);
	elk_device_t* dev = hook_device(&ctx);
	u8		resp[260];
	u8		coil[] = { FC_WRITE_SINGLE_COIL, 0, 0, 0xFF, 0x00 };
	u8		single[] = { FC_WRITE_SINGLE_REGISTER, 0, 2, 0x12, 0x34 };
	u8		multi[] = { FC_WRITE_MULTIPLE_REGISTERS, 0, 0, 0, 2, 4, 0, 7, 0, 8 };
	u8		coils[] = { FC_WRITE_MULTIPLE_COILS, 0, 0, 0, 1, 1, 0 };
	u8		mask[] = { FC_MASK_WRITE_REGISTER, 0, 1, 0x00, 0xF0, 0x00, 0x0A };
	u8		rw[] = { FC_READ_WRITE_MULTIPLE_REGISTERS, 0, 0, 0, 1, 0, 1, 0, 1, 2, 0, 9 };
	u8		read[] = { FC_READ_HOLDING_REGISTERS, 0, 0, 0, 1 };
	double		v = 0;

	written_log.calls = 0;
	written_log.reentrant = 1;
	ASSERT_EQ(elk_device_set_written_hook(dev, test_written, NULL), ELK_OK);

	ASSERT_EQ(hook_pdu(dev, coil, sizeof(coil), resp), 5);
	ASSERT_EQ(written_log.calls == 1 && written_log.seen[0].kind == ELK_ACCESS_WRITE);
	ASSERT_EQ(written_log.seen[0].space == ELK_COIL && written_log.seen[0].count == 1);
	ASSERT_EQ(written_log.values[0][0] == 1 && written_log.seen[0].function_code == FC_WRITE_SINGLE_COIL);
	ASSERT_EQ(hook_pdu(dev, single, sizeof(single), resp), 5);
	ASSERT_EQ(written_log.calls == 2 && written_log.seen[1].space == ELK_HOLDING);
	ASSERT_EQ(written_log.seen[1].address == 2 && written_log.values[1][0] == 0x1234);
	ASSERT_EQ(hook_pdu(dev, multi, sizeof(multi), resp), 5);
	ASSERT_EQ(written_log.calls == 3 && written_log.seen[2].count == 2);
	ASSERT_EQ(written_log.values[2][0] == 7 && written_log.values[2][1] == 8);
	ASSERT_EQ(written_log.seen[2].function_code, FC_WRITE_MULTIPLE_REGISTERS);
	ASSERT_EQ(hook_pdu(dev, coils, sizeof(coils), resp), 5);
	ASSERT_EQ(written_log.calls == 4 && written_log.seen[3].space == ELK_COIL);
	ASSERT_EQ(written_log.values[3][0] == 0 && written_log.seen[3].function_code == FC_WRITE_MULTIPLE_COILS);
	/* holding 1 is 1: (1 & 0x00F0) | (0x000A & ~0x00F0) = 0x0A, the stored value */
	ASSERT_EQ(hook_pdu(dev, mask, sizeof(mask), resp), 7);
	ASSERT_EQ(written_log.calls == 5 && written_log.values[4][0] == 0x0A);
	ASSERT_EQ(written_log.seen[4].function_code, FC_MASK_WRITE_REGISTER);
	ASSERT_EQ(hook_pdu(dev, rw, sizeof(rw), resp), 4);
	ASSERT_EQ(written_log.calls == 6 && written_log.seen[5].address == 1 && written_log.values[5][0] == 9);
	ASSERT_EQ(written_log.seen[5].function_code, FC_READ_WRITE_MULTIPLE_REGISTERS);

	/* the hook's own host writes did not recurse, and reads are not notified */
	ASSERT_EQ(hook_pdu(dev, read, sizeof(read), resp) == 4 && written_log.calls == 6);
	ASSERT_EQ(ts_get_number(dev, ELK_HOLDING, 3, &v) == ELK_OK && v == 6);
}

TEST(ApiWrittenHookRunsOncePerFileRecordSubRequest)
{
	elk_t*	ctx = NULL;
	DEFER(ts_defer_destroy, &ctx);
	elk_device_t* dev = hook_device(&ctx);
	u8		resp[260];
	u8		req[] = { FC_WRITE_FILE_RECORD, 20,
			  6, 0, 1, 0, 0, 0, 2, 0, 5, 0, 6,	/* file 1, records 0-1 */
			  6, 0, 2, 0, 5, 0, 1, 0, 7 };		/* file 2, record 5 */
	u8		again[] = { FC_WRITE_FILE_RECORD, 9, 6, 0, 1, 0, 0, 0, 1, 0, 5 };
	uint16_t	file1[] = { 1, 2, 3 };
	uint16_t	file2[] = { 4 };
	uint16_t	out[3];

	ASSERT_EQ(elk_device_add_file_record(dev, 1, 0, 3, file1), ELK_OK);
	ASSERT_EQ(elk_device_add_file_record(dev, 2, 5, 1, file2), ELK_OK);
	written_log.calls = 0;
	written_log.reentrant = 0;
	ASSERT_EQ(elk_device_set_written_hook(dev, test_written, NULL), ELK_OK);

	ASSERT_EQ(hook_pdu(dev, req, sizeof(req), resp), sizeof(req));
	ASSERT_EQ(written_log.calls, 2);
	ASSERT_EQ(written_log.seen[0].target == ELK_TARGET_FILE_RECORD && written_log.seen[0].file == 1);
	ASSERT_EQ(written_log.seen[0].address == 0 && written_log.seen[0].count == 2);
	ASSERT_EQ(written_log.values[0][0] == 5 && written_log.values[0][1] == 6);
	ASSERT_EQ(written_log.seen[0].function_code, FC_WRITE_FILE_RECORD);
	ASSERT_EQ(written_log.seen[1].file == 2 && written_log.seen[1].address == 5 && written_log.values[1][0] == 7);
	ASSERT_EQ(elk_device_read_file_records(dev, 1, 0, 3, out) == ELK_OK && out[0] == 5 && out[1] == 6 && out[2] == 3);

	/* a veto by the access hook happens before anything is written and never reaches it */
	memset(&hook_log, 0, sizeof(hook_log));
	hook_log.answer = 4;
	ASSERT_EQ(hook_pdu(dev, again, sizeof(again), resp) == 2 && resp[1] == 4);
	ASSERT_EQ(written_log.calls, 2);
}

TEST(ApiWrittenHookIsSkippedForVetoesExceptionsAndHostWrites)
{
	elk_t*	ctx = NULL;
	DEFER(ts_defer_destroy, &ctx);
	elk_device_t* dev = hook_device(&ctx);
	u8		resp[260];
	u8		write[] = { FC_WRITE_SINGLE_REGISTER, 0, 0, 0, 5 };
	u8		undefined[] = { FC_WRITE_SINGLE_REGISTER, 0x01, 0x00, 0, 1 };
	u8		read_only[] = { FC_WRITE_SINGLE_REGISTER, 0, 10, 0, 1 };
	u8		bad_value[] = { FC_WRITE_SINGLE_COIL, 0, 0, 0x12, 0x34 };
	uint16_t	word = 5;

	written_log.calls = 0;
	written_log.reentrant = 0;
	ASSERT_EQ(elk_device_set_written_hook(dev, test_written, NULL), ELK_OK);

	hook_log.answer = 6;
	ASSERT_EQ(hook_pdu(dev, write, sizeof(write), resp) == 2 && resp[1] == 6);
	hook_log.answer = 0;
	ASSERT_EQ(hook_pdu(dev, undefined, sizeof(undefined), resp) == 2 && resp[1] == 2);
	ASSERT_EQ(hook_pdu(dev, read_only, sizeof(read_only), resp) == 2 && resp[1] == 2);
	ASSERT_EQ(hook_pdu(dev, bad_value, sizeof(bad_value), resp) == 2 && resp[1] == 3);
	ASSERT_EQ(elk_device_write(dev, ELK_HOLDING, 0, 1, &word), ELK_OK);
	ASSERT_EQ(ts_set_number(dev, ELK_HOLDING, 1, 3), ELK_OK);
	ASSERT_EQ(written_log.calls, 0);

	ASSERT_EQ(hook_pdu(dev, write, sizeof(write), resp) == 5 && written_log.calls == 1);
	ASSERT_EQ(elk_device_set_written_hook(dev, NULL, NULL), ELK_OK);
	ASSERT_EQ(hook_pdu(dev, write, sizeof(write), resp) == 5 && written_log.calls == 1);
	ASSERT_EQ(elk_device_set_written_hook(NULL, test_written, NULL) != ELK_OK);
}

TEST(ApiWrittenHookRunsOncePerDeviceOnBroadcastExecute)
{
	elk_device_t* a = NULL;
	elk_add_device(ts_ctx, &(elk_protocol_ids_t){ .modbus = { .address = 1 } }, "a", &a);
	elk_device_t* b = NULL;
	elk_add_device(ts_ctx, &(elk_protocol_ids_t){ .modbus = { .address = 2 } }, "b", &b);
	elk_point_t	p = holding(0, 0);
	device_t*	devices[2] = { a, b };
	rtu_framer_t	framer;
	rng_t		rng;
	rtu_framer_ctx_t fctx = { .devices = devices, .device_count = 2, .rng = &rng, .broadcast_execute = true };
	u8		pdu[] = { FC_WRITE_SINGLE_REGISTER, 0, 0, 0, 0x2A };
	u8		frame[MODBUS_RTU_MAX_FRAME];
	u32		len = modbus_rtu_encode(frame, 0, pdu, sizeof(pdu));

	ASSERT_EQ(elk_device_add_point(a, &p), ELK_OK);
	ASSERT_EQ(elk_device_add_point(b, &p), ELK_OK);
	written_log.calls = 0;
	written_log.reentrant = 0;
	ASSERT_EQ(elk_device_set_written_hook(a, test_written, NULL), ELK_OK);
	ASSERT_EQ(elk_device_set_written_hook(b, test_written, NULL), ELK_OK);
	rng_seed(&rng, 1);
	rtu_framer_init(&framer);
	rtu_framer_handle_frame(&framer, &fctx, 0, frame, len, NULL);
	ASSERT_EQ(written_log.calls == 2 && !framer.pending.active);
	ASSERT_EQ(written_log.values[0][0] == 0x2A && written_log.values[1][0] == 0x2A);
}

/* ---- per-point on-read/on-write callbacks ---- */

/* Tags handed to the logging callback as its user pointer, so a test can tell which point ran. */
enum point_tag_t
{
	TAG_HOLDING_0,
	TAG_HOLDING_1,
	TAG_HOLDING_2,
	TAG_COIL_0,
	TAG_DISCRETE_0,
	TAG_INPUT_0,
	TAG_DECL_READ,
	TAG_DECL_WRITE,
};

#define POINT_LOG_MAX 8

static struct point_log_t
{
	int		calls;
	int		tags[POINT_LOG_MAX];	/* tag of the callback that ran, in call order */
	elk_access_t	seen[POINT_LOG_MAX];
	uint16_t	values[POINT_LOG_MAX][8];
	double		refresh;	/* the on-read of holding 0 sets it to this */
	bool		reentrant;	/* every on-write sets holding 3 to the call count */
} point_log;

/* One logging callback serves as every on-read and on-write installed below. */
static void
log_point(void* user, elk_device_t* dev, const elk_access_t* a)
{
	int	n = point_log.calls++;

	if (a->kind == ELK_ACCESS_READ &&
	    point_log.refresh &&
	    (int)(intptr_t)user == TAG_HOLDING_0)
		(void)ts_set_number(dev, ELK_HOLDING, 0, point_log.refresh);
	if (a->kind == ELK_ACCESS_WRITE &&
	    point_log.reentrant)
		(void)ts_set_number(dev, ELK_HOLDING, 3, point_log.calls);
	if (n >= POINT_LOG_MAX)
		return;
	point_log.tags[n] = (int)(intptr_t)user;
	point_log.seen[n] = *a;
	if (a->values)
		memcpy(point_log.values[n], a->values,
		       (a->count < 8 ? a->count : 8) * sizeof(uint16_t));
}

static void
install_on_read(elk_device_t* dev, elk_space_t space, uint32_t address, int tag)
{
	ASSERT_EQ(elk_point_on_read(dev, space, address, log_point, (void*)(intptr_t)tag), ELK_OK);
}

static void
install_on_write(elk_device_t* dev, elk_space_t space, uint32_t address, int tag)
{
	ASSERT_EQ(elk_point_on_write(dev, space, address, log_point, (void*)(intptr_t)tag), ELK_OK);
}

static uint32_t
point_pdu(elk_device_t* dev, const u8* req, u32 len, u8* resp)
{
	return modbus_handle_pdu(dev, 0, req, len, resp);
}

static elk_device_t*
point_device(elk_t** ctx)
{
	elk_device_t*	dev = NULL;
	elk_point_t	p;

	elk_create(ctx);
	elk_add_device(*ctx, &(elk_protocol_ids_t){ .modbus = { .address = 1 } }, "hook", &dev);
	for (uint32_t i = 0; i < 4; i++)
	{
		p = holding(i, 1);
		(void)elk_device_add_point(dev, &p);
	}
	p = holding(10, 5);
	p.read_only = true;
	(void)elk_device_add_point(dev, &p);
	p = (elk_point_t){ .id.modbus.space = ELK_COIL, .id.modbus.address = 0, .type = ELK_TYPE_BOOL, .readable = true };
	(void)elk_device_add_point(dev, &p);
	p = (elk_point_t){ .id.modbus.space = ELK_DISCRETE, .id.modbus.address = 0, .type = ELK_TYPE_BOOL, .value.as_bool = true, .readable = true };
	(void)elk_device_add_point(dev, &p);
	p = (elk_point_t){ .id.modbus.space = ELK_INPUT, .id.modbus.address = 0, .type = ELK_TYPE_U16, .value.as_u16 = 2, .readable = true };
	(void)elk_device_add_point(dev, &p);
	p = (elk_point_t){ .id.modbus.space = ELK_HOLDING, .id.modbus.address = 20, .type = ELK_TYPE_STRING,
			   .length = 2, .text = "hi", .readable = true };
	(void)elk_device_add_point(dev, &p);
	memset(&point_log, 0, sizeof(point_log));
	return dev;
}

/* A point without a Modbus mapping has no table and address: the host reaches it by name. */
TEST(ApiUnmappedPointsAreReachedByName)
{
	elk_device_t*	dev = NULL;
	elk_point_t	scratch = { .id.modbus.space = ELK_SPACE_NONE, .type = ELK_TYPE_F32, .value.as_f32 = 1.5, .name = "scratch" };
	elk_point_t	flag = { .id.modbus.space = ELK_SPACE_NONE, .type = ELK_TYPE_BOOL, .name = "flag" };
	elk_point_t	mapped = { .id.modbus.space = ELK_HOLDING, .id.modbus.address = 4, .type = ELK_TYPE_U16, .value.as_u16 = 9, .name = "mapped", .readable = true };
	elk_point_t	with_hook = scratch;
	double		out = 0;

	ASSERT_EQ(elk_add_device(ts_ctx, &(elk_protocol_ids_t){ .modbus = { .address = 1 } }, "d", &dev), ELK_OK);
	ASSERT_EQ(elk_device_add_point(dev, &scratch), ELK_OK);
	ASSERT_EQ(elk_device_add_point(dev, &flag), ELK_OK);
	ASSERT_EQ(elk_device_add_point(dev, &mapped), ELK_OK);
	ASSERT_EQ(ts_get_point_number(dev, "scratch", &out), ELK_OK);
	ASSERT_EQ(out, 1.5);
	ASSERT_EQ(ts_set_point_number(dev, "scratch", -7.25), ELK_OK);
	ASSERT_EQ(ts_get_point_number(dev, "scratch", &out), ELK_OK);
	ASSERT_EQ(out, -7.25);
	ASSERT_EQ(ts_set_point_number(dev, "flag", 3), ELK_OK);
	ASSERT_EQ(ts_get_point_number(dev, "flag", &out), ELK_OK);
	ASSERT_EQ(out, 1.0);
	ASSERT_EQ(ts_set_point_number(dev, "mapped", 12), ELK_OK);
	ASSERT_EQ(ts_get_number(dev, ELK_HOLDING, 4, &out), ELK_OK);
	ASSERT_EQ(out, 12.0);
	ASSERT_EQ(ts_get_point_number(dev, "nosuch", &out), ELK_ERR_INVALID);
	ASSERT_EQ(ts_set_point_number(dev, "nosuch", 1), ELK_ERR_INVALID);
	ASSERT_EQ(ts_get_point_number(dev, NULL, &out), ELK_ERR_INVALID);

	/* A callback on a point no client can reach could never run: refused like the config does. */
	with_hook.name    = "hooked";
	with_hook.on_read = log_point;
	ASSERT_EQ(elk_device_add_point(dev, &with_hook), ELK_ERR_INVALID);
}

TEST(ApiPointOnReadRefreshesValuesBeforeAClientRead)
{
	elk_t*	ctx = NULL;
	DEFER(ts_defer_destroy, &ctx);
	elk_device_t* dev = point_device(&ctx);
	u8	resp[260];
	u8	req[] = { FC_READ_HOLDING_REGISTERS, 0, 0, 0, 2 };

	install_on_read(dev, ELK_HOLDING, 0, TAG_HOLDING_0);
	point_log.refresh = 321;
	ASSERT_EQ(point_pdu(dev, req, sizeof(req), resp), 6);
	ASSERT_EQ(resp[2] == 0x01 && resp[3] == 0x41 && resp[5] == 1);
	/* one call for the one point with a callback, for the whole request range */
	ASSERT_EQ(point_log.calls == 1 && point_log.tags[0] == TAG_HOLDING_0);
	ASSERT_EQ(point_log.seen[0].kind == ELK_ACCESS_READ);
	ASSERT_EQ(point_log.seen[0].space == ELK_HOLDING && point_log.seen[0].address == 0);
	ASSERT_EQ(point_log.seen[0].count == 2 && point_log.seen[0].values == NULL);
	ASSERT_EQ(point_log.seen[0].function_code, FC_READ_HOLDING_REGISTERS);
}

TEST(ApiPointOnReadRunsForEveryReadFunction)
{
	elk_t*	ctx = NULL;
	DEFER(ts_defer_destroy, &ctx);
	elk_device_t* dev = point_device(&ctx);
	u8	resp[260];
	u8	coils[] = { FC_READ_COILS, 0, 0, 0, 1 };
	u8	discrete[] = { FC_READ_DISCRETE_INPUTS, 0, 0, 0, 1 };
	u8	holding[] = { FC_READ_HOLDING_REGISTERS, 0, 0, 0, 1 };
	u8	input[] = { FC_READ_INPUT_REGISTERS, 0, 0, 0, 1 };
	u8	rw[] = { FC_READ_WRITE_MULTIPLE_REGISTERS, 0, 0, 0, 1, 0, 2, 0, 1, 2, 0, 5 };

	install_on_read(dev, ELK_COIL, 0, TAG_COIL_0);
	install_on_read(dev, ELK_DISCRETE, 0, TAG_DISCRETE_0);
	install_on_read(dev, ELK_INPUT, 0, TAG_INPUT_0);
	install_on_read(dev, ELK_HOLDING, 0, TAG_HOLDING_0);

	ASSERT_EQ(point_pdu(dev, coils, sizeof(coils), resp) == 3);
	ASSERT_EQ(point_log.calls == 1 && point_log.tags[0] == TAG_COIL_0);
	ASSERT_EQ(point_log.seen[0].kind == ELK_ACCESS_READ && point_log.seen[0].space == ELK_COIL);
	ASSERT_EQ(point_log.seen[0].count == 1 && point_log.seen[0].function_code == FC_READ_COILS);

	ASSERT_EQ(point_pdu(dev, discrete, sizeof(discrete), resp) == 3);
	ASSERT_EQ(point_log.calls == 2 && point_log.tags[1] == TAG_DISCRETE_0);
	ASSERT_EQ(point_log.seen[1].space == ELK_DISCRETE && point_log.seen[1].function_code == FC_READ_DISCRETE_INPUTS);

	ASSERT_EQ(point_pdu(dev, holding, sizeof(holding), resp) == 4);
	ASSERT_EQ(point_log.calls == 3 && point_log.tags[2] == TAG_HOLDING_0);
	ASSERT_EQ(point_log.seen[2].space == ELK_HOLDING && point_log.seen[2].function_code == FC_READ_HOLDING_REGISTERS);

	ASSERT_EQ(point_pdu(dev, input, sizeof(input), resp) == 4);
	ASSERT_EQ(point_log.calls == 4 && point_log.tags[3] == TAG_INPUT_0);
	ASSERT_EQ(point_log.seen[3].space == ELK_INPUT && point_log.seen[3].function_code == FC_READ_INPUT_REGISTERS);

	/* only the read half of 17 notifies: the write half touches holding 2, without a callback */
	ASSERT_EQ(point_pdu(dev, rw, sizeof(rw), resp) == 4);
	ASSERT_EQ(point_log.calls == 5 && point_log.tags[4] == TAG_HOLDING_0);
	ASSERT_EQ(point_log.seen[4].function_code == FC_READ_WRITE_MULTIPLE_REGISTERS);
	ASSERT_EQ(point_log.seen[4].space == ELK_HOLDING && point_log.seen[4].address == 0);
}

TEST(ApiPointOnWriteRunsAfterEachClientWriteFunction)
{
	elk_t*	ctx = NULL;
	DEFER(ts_defer_destroy, &ctx);
	elk_device_t* dev = point_device(&ctx);
	u8	resp[260];
	u8	coil[] = { FC_WRITE_SINGLE_COIL, 0, 0, 0xFF, 0x00 };
	u8	single[] = { FC_WRITE_SINGLE_REGISTER, 0, 2, 0x12, 0x34 };
	u8	multi[] = { FC_WRITE_MULTIPLE_REGISTERS, 0, 0, 0, 2, 4, 0, 7, 0, 8 };
	u8	coils[] = { FC_WRITE_MULTIPLE_COILS, 0, 0, 0, 1, 1, 0 };
	u8	mask[] = { FC_MASK_WRITE_REGISTER, 0, 1, 0x00, 0xF0, 0x00, 0x0A };
	u8	rw[] = { FC_READ_WRITE_MULTIPLE_REGISTERS, 0, 0, 0, 1, 0, 1, 0, 1, 2, 0, 9 };
	u8	read[] = { FC_READ_HOLDING_REGISTERS, 0, 0, 0, 1 };
	double	v = 0;

	install_on_write(dev, ELK_COIL, 0, TAG_COIL_0);
	install_on_write(dev, ELK_HOLDING, 0, TAG_HOLDING_0);
	install_on_write(dev, ELK_HOLDING, 1, TAG_HOLDING_1);
	install_on_write(dev, ELK_HOLDING, 2, TAG_HOLDING_2);
	point_log.reentrant = true;

	ASSERT_EQ(point_pdu(dev, coil, sizeof(coil), resp), 5);
	ASSERT_EQ(point_log.calls == 1 && point_log.tags[0] == TAG_COIL_0);
	ASSERT_EQ(point_log.seen[0].kind == ELK_ACCESS_WRITE);
	ASSERT_EQ(point_log.seen[0].space == ELK_COIL && point_log.seen[0].address == 0);
	ASSERT_EQ(point_log.seen[0].count == 1);
	ASSERT_EQ(point_log.values[0][0] == 1 && point_log.seen[0].function_code == FC_WRITE_SINGLE_COIL);

	ASSERT_EQ(point_pdu(dev, single, sizeof(single), resp), 5);
	ASSERT_EQ(point_log.calls == 2 && point_log.tags[1] == TAG_HOLDING_2);
	ASSERT_EQ(point_log.seen[1].space == ELK_HOLDING);
	ASSERT_EQ(point_log.seen[1].address == 2 && point_log.values[1][0] == 0x1234);
	ASSERT_EQ(point_log.seen[1].function_code, FC_WRITE_SINGLE_REGISTER);

	/* a write spanning holding 0 and 1 notifies both points, in address order */
	ASSERT_EQ(point_pdu(dev, multi, sizeof(multi), resp), 5);
	ASSERT_EQ(point_log.calls == 4 &&
		  point_log.tags[2] == TAG_HOLDING_0 && point_log.tags[3] == TAG_HOLDING_1);
	ASSERT_EQ(point_log.seen[2].count == 2 && point_log.seen[2].address == 0);
	ASSERT_EQ(point_log.values[2][0] == 7 && point_log.values[2][1] == 8);
	ASSERT_EQ(point_log.values[3][0] == 7 && point_log.values[3][1] == 8);
	ASSERT_EQ(point_log.seen[2].function_code, FC_WRITE_MULTIPLE_REGISTERS);

	ASSERT_EQ(point_pdu(dev, coils, sizeof(coils), resp), 5);
	ASSERT_EQ(point_log.calls == 5 && point_log.tags[4] == TAG_COIL_0);
	ASSERT_EQ(point_log.seen[4].space == ELK_COIL);
	ASSERT_EQ(point_log.values[4][0] == 0 && point_log.seen[4].function_code == FC_WRITE_MULTIPLE_COILS);

	/* holding 1 is 1: (1 & 0x00F0) | (0x000A & ~0x00F0) = 0x0A, the stored value */
	ASSERT_EQ(point_pdu(dev, mask, sizeof(mask), resp), 7);
	ASSERT_EQ(point_log.calls == 6 && point_log.tags[5] == TAG_HOLDING_1);
	ASSERT_EQ(point_log.values[5][0] == 0x0A);
	ASSERT_EQ(point_log.seen[5].function_code, FC_MASK_WRITE_REGISTER);

	/* only the write half of 17 notifies */
	ASSERT_EQ(point_pdu(dev, rw, sizeof(rw), resp), 4);
	ASSERT_EQ(point_log.calls == 7 && point_log.tags[6] == TAG_HOLDING_1);
	ASSERT_EQ(point_log.seen[6].address == 1 && point_log.values[6][0] == 9);
	ASSERT_EQ(point_log.seen[6].function_code, FC_READ_WRITE_MULTIPLE_REGISTERS);

	/* the callback's own host write did not recurse, and reads are not notified */
	ASSERT_EQ(point_pdu(dev, read, sizeof(read), resp) == 4 && point_log.calls == 7);
	ASSERT_EQ(ts_get_number(dev, ELK_HOLDING, 3, &v) == ELK_OK && v == 7);
}

TEST(ApiPointOnWriteRunsBeforeOnReadForReadWriteMultiple)
{
	elk_t*	ctx = NULL;
	DEFER(ts_defer_destroy, &ctx);
	elk_device_t* dev = point_device(&ctx);
	u8	resp[260];
	u8	req[] = { FC_READ_WRITE_MULTIPLE_REGISTERS, 0, 0, 0, 1, 0, 0, 0, 1, 2, 0, 9 };

	install_on_write(dev, ELK_HOLDING, 0, TAG_HOLDING_0);
	install_on_read(dev, ELK_HOLDING, 0, TAG_HOLDING_0);
	point_log.refresh = 100;
	ASSERT_EQ(point_pdu(dev, req, sizeof(req), resp), 4);
	ASSERT_EQ(point_log.calls == 2 &&
		  point_log.seen[0].kind == ELK_ACCESS_WRITE &&
		  point_log.seen[1].kind == ELK_ACCESS_READ);
	ASSERT_EQ(point_log.seen[0].address == 0 && point_log.values[0][0] == 9);
	ASSERT_EQ(point_log.seen[1].count == 1 && point_log.seen[1].values == NULL);
	/* the read half served the refreshed value, not what the write half stored */
	ASSERT_EQ(resp[2] == 0 && resp[3] == 100);
}

TEST(ApiPointCallbacksRunOncePerPointInAddressOrder)
{
	elk_t*	ctx = NULL;
	DEFER(ts_defer_destroy, &ctx);
	elk_device_t* dev = point_device(&ctx);
	u8	resp[260];
	u8	read[] = { FC_READ_HOLDING_REGISTERS, 0, 0, 0, 3 };
	u8	write[] = { FC_WRITE_MULTIPLE_REGISTERS, 0, 0, 0, 3, 6, 0, 7, 0, 8, 0, 9 };
	uint16_t words[3];

	install_on_read(dev, ELK_HOLDING, 0, TAG_HOLDING_0);
	install_on_read(dev, ELK_HOLDING, 1, TAG_HOLDING_1);
	install_on_read(dev, ELK_HOLDING, 2, TAG_HOLDING_2);
	install_on_write(dev, ELK_HOLDING, 0, TAG_HOLDING_0);
	install_on_write(dev, ELK_HOLDING, 1, TAG_HOLDING_1);
	install_on_write(dev, ELK_HOLDING, 2, TAG_HOLDING_2);

	ASSERT_EQ(point_pdu(dev, read, sizeof(read), resp), 8);
	ASSERT_EQ(point_log.calls == 3);
	for (int i = 0; i < 3; i++)
	{
		ASSERT_EQ(point_log.tags[i] == TAG_HOLDING_0 + i);
		ASSERT_EQ(point_log.seen[i].kind == ELK_ACCESS_READ);
		ASSERT_EQ(point_log.seen[i].address == 0 && point_log.seen[i].count == 3);
		ASSERT_EQ(point_log.seen[i].values == NULL);
	}

	point_log.calls = 0;
	ASSERT_EQ(point_pdu(dev, write, sizeof(write), resp), 5);
	ASSERT_EQ(point_log.calls == 3);
	for (int i = 0; i < 3; i++)
	{
		ASSERT_EQ(point_log.tags[i] == TAG_HOLDING_0 + i);
		ASSERT_EQ(point_log.seen[i].kind == ELK_ACCESS_WRITE);
		ASSERT_EQ(point_log.seen[i].address == 0 && point_log.seen[i].count == 3);
		ASSERT_EQ(point_log.values[i][0] == 7 &&
			  point_log.values[i][1] == 8 &&
			  point_log.values[i][2] == 9);
	}
	ASSERT_EQ(elk_device_read(dev, ELK_HOLDING, 0, 3, words), ELK_OK);
	ASSERT_EQ(words[0] == 7 && words[1] == 8 && words[2] == 9);
}

TEST(ApiPointCallbacksAreSkippedForHostCallsAndExceptions)
{
	elk_t*	ctx = NULL;
	DEFER(ts_defer_destroy, &ctx);
	elk_device_t* dev = point_device(&ctx);
	u8	resp[260];
	u8	undefined_read[] = { FC_READ_HOLDING_REGISTERS, 0x01, 0x00, 0, 1 };
	u8	undefined_write[] = { FC_WRITE_SINGLE_REGISTER, 0x01, 0x00, 0, 1 };
	u8	read_only_write[] = { FC_WRITE_SINGLE_REGISTER, 0, 10, 0, 1 };
	u8	bad_value[] = { FC_WRITE_SINGLE_COIL, 0, 0, 0x12, 0x34 };
	char	text[8];
	uint16_t word = 5;

	install_on_read(dev, ELK_HOLDING, 0, TAG_HOLDING_0);
	install_on_write(dev, ELK_HOLDING, 0, TAG_HOLDING_0);

	/* requests answered with an exception never reach the callbacks */
	ASSERT_EQ(point_pdu(dev, undefined_read, sizeof(undefined_read), resp) == 2 && resp[1] == 2);
	ASSERT_EQ(point_pdu(dev, undefined_write, sizeof(undefined_write), resp) == 2 && resp[1] == 2);
	ASSERT_EQ(point_pdu(dev, read_only_write, sizeof(read_only_write), resp) == 2 && resp[1] == 2);
	ASSERT_EQ(point_pdu(dev, bad_value, sizeof(bad_value), resp) == 2 && resp[1] == 3);

	/* host reads and writes see the stored value, with no callback */
	ASSERT_EQ(elk_device_write(dev, ELK_HOLDING, 0, 1, &word), ELK_OK);
	ASSERT_EQ(ts_set_number(dev, ELK_HOLDING, 1, 3), ELK_OK);
	ASSERT_EQ(elk_device_read(dev, ELK_HOLDING, 0, 1, &word), ELK_OK);
	ASSERT_EQ(ts_get_text(dev, ELK_HOLDING, 20, text, sizeof(text)), ELK_OK);
	ASSERT_EQ(point_log.calls, 0);
}

TEST(ApiPointCallbacksCanBeReplacedAndCleared)
{
	elk_t*	ctx = NULL;
	DEFER(ts_defer_destroy, &ctx);
	elk_device_t* dev = point_device(&ctx);
	u8	resp[260];
	u8	read[] = { FC_READ_HOLDING_REGISTERS, 0, 0, 0, 1 };
	u8	write[] = { FC_WRITE_SINGLE_REGISTER, 0, 0, 0, 5 };

	install_on_read(dev, ELK_HOLDING, 0, TAG_HOLDING_0);
	ASSERT_EQ(point_pdu(dev, read, sizeof(read), resp) == 4 && point_log.calls == 1);
	install_on_read(dev, ELK_HOLDING, 0, TAG_HOLDING_1);	/* replaces */
	ASSERT_EQ(point_pdu(dev, read, sizeof(read), resp) == 4 && point_log.calls == 2);
	ASSERT_EQ(point_log.tags[1] == TAG_HOLDING_1);
	ASSERT_EQ(elk_point_on_read(dev, ELK_HOLDING, 0, NULL, NULL), ELK_OK);
	ASSERT_EQ(point_pdu(dev, read, sizeof(read), resp) == 4 && point_log.calls == 2);

	install_on_write(dev, ELK_HOLDING, 0, TAG_HOLDING_0);
	ASSERT_EQ(point_pdu(dev, write, sizeof(write), resp) == 5 && point_log.calls == 3);
	ASSERT_EQ(elk_point_on_write(dev, ELK_HOLDING, 0, NULL, NULL), ELK_OK);
	ASSERT_EQ(point_pdu(dev, write, sizeof(write), resp) == 5 && point_log.calls == 3);

	/* no point starts at the address, and the device and table are checked */
	ASSERT_EQ(elk_point_on_read(dev, ELK_HOLDING, 100, log_point, NULL), ELK_ERR_INVALID);
	ASSERT_EQ(elk_point_on_write(dev, ELK_HOLDING, 100, log_point, NULL), ELK_ERR_INVALID);
	ASSERT_EQ(elk_point_on_read(NULL, ELK_HOLDING, 0, log_point, NULL) != ELK_OK);
	ASSERT_EQ(elk_point_on_read(dev, (elk_space_t)9, 0, log_point, NULL) != ELK_OK);
}

TEST(ApiPointAtReturnsTheCallbacksAsSet)
{
	elk_t*	ctx = NULL;
	DEFER(ts_defer_destroy, &ctx);
	elk_device_t* dev = point_device(&ctx);
	elk_device_info_t info;
	elk_point_t	p = holding(30, 1);
	elk_point_t	q = holding(31, 1);
	elk_point_t	out;
	u32		index = 0;
	u8		resp[260];
	u8		read[] = { FC_READ_HOLDING_REGISTERS, 0, 30, 0, 1 };
	u8		write[] = { FC_WRITE_SINGLE_REGISTER, 0, 30, 0, 5 };

	p.on_read       = log_point;
	p.on_read_user  = (void*)(intptr_t)TAG_DECL_READ;
	p.on_write      = log_point;
	p.on_write_user = (void*)(intptr_t)TAG_DECL_WRITE;
	ASSERT_EQ(elk_device_add_point(dev, &p), ELK_OK);
	ASSERT_EQ(elk_device_info(dev, &info));
	for (int s = 0; s < ELK_SPACE_COUNT; s++)
		index += info.point_count[s];
	ASSERT_EQ(elk_device_point_at(dev, index - 1, &out));
	ASSERT_EQ(out.on_read == p.on_read && out.on_read_user == p.on_read_user);
	ASSERT_EQ(out.on_write == p.on_write && out.on_write_user == p.on_write_user);

	/* declarative callbacks fire like the ones installed with the setters */
	ASSERT_EQ(point_pdu(dev, read, sizeof(read), resp) == 4 && point_log.calls == 1);
	ASSERT_EQ(point_log.tags[0] == TAG_DECL_READ);
	ASSERT_EQ(point_pdu(dev, write, sizeof(write), resp) == 5 && point_log.calls == 2);
	ASSERT_EQ(point_log.tags[1] == TAG_DECL_WRITE);

	/* a point configured through the setters reports the same callbacks */
	ASSERT_EQ(elk_device_add_point(dev, &q), ELK_OK);
	ASSERT_EQ(elk_point_on_read(dev, ELK_HOLDING, 31, p.on_read, p.on_read_user), ELK_OK);
	ASSERT_EQ(elk_point_on_write(dev, ELK_HOLDING, 31, p.on_write, p.on_write_user), ELK_OK);
	ASSERT_EQ(elk_device_point_at(dev, index, &out));
	ASSERT_EQ(out.on_read == p.on_read && out.on_read_user == p.on_read_user);
	ASSERT_EQ(out.on_write == p.on_write && out.on_write_user == p.on_write_user);
}

TEST(ApiPointOnWriteRunsOncePerPointPerDeviceOnBroadcastExecute)
{
	elk_device_t* a = NULL;
	elk_add_device(ts_ctx, &(elk_protocol_ids_t){ .modbus = { .address = 1 } }, "a", &a);
	elk_device_t* b = NULL;
	elk_add_device(ts_ctx, &(elk_protocol_ids_t){ .modbus = { .address = 2 } }, "b", &b);
	elk_point_t	p = holding(0, 0);
	device_t*	devices[2] = { a, b };
	rtu_framer_t	framer;
	rng_t		rng;
	rtu_framer_ctx_t fctx = { .devices = devices, .device_count = 2, .rng = &rng, .broadcast_execute = true };
	u8	pdu[] = { FC_WRITE_SINGLE_REGISTER, 0, 0, 0, 0x2A };
	u8	frame[MODBUS_RTU_MAX_FRAME];
	u32	len = modbus_rtu_encode(frame, 0, pdu, sizeof(pdu));

	ASSERT_EQ(elk_device_add_point(a, &p), ELK_OK);
	ASSERT_EQ(elk_device_add_point(b, &p), ELK_OK);
	memset(&point_log, 0, sizeof(point_log));
	ASSERT_EQ(elk_point_on_write(a, ELK_HOLDING, 0, log_point, (void*)(intptr_t)TAG_HOLDING_0), ELK_OK);
	ASSERT_EQ(elk_point_on_write(b, ELK_HOLDING, 0, log_point, (void*)(intptr_t)TAG_HOLDING_0), ELK_OK);
	rng_seed(&rng, 1);
	rtu_framer_init(&framer);
	rtu_framer_handle_frame(&framer, &fctx, 0, frame, len, NULL);
	ASSERT_EQ(point_log.calls == 2 && !framer.pending.active);
	ASSERT_EQ(point_log.values[0][0] == 0x2A && point_log.values[1][0] == 0x2A);
	ASSERT_EQ(point_log.tags[0] == TAG_HOLDING_0 && point_log.tags[1] == TAG_HOLDING_0);
}

TEST(ApiLastErrorKeepsTheMostRecentFailure)
{
	elk_point_t	p = holding(0, 1);
	elk_device_t* dev;

	ASSERT_EQ(ts_ctx != NULL);
	ASSERT_EQ(elk_last_error(ts_ctx)[0], '\0');
	elk_add_device(ts_ctx, &(elk_protocol_ids_t){ .modbus = { .address = 1 } }, "a", &dev);
	ASSERT_EQ(dev != NULL);
	ASSERT_EQ(elk_device_add_endpoint(dev, ""), ELK_ERR_INVALID);
	ASSERT_EQ(elk_last_error(ts_ctx)[0] != '\0');
	/* A call that returns the code reports it itself, and its text replaces the previous one. */
	ASSERT_EQ(elk_load_config(ts_ctx, "/nonexistent/elk.scm") != ELK_OK);
	ASSERT_EQ(elk_last_error(ts_ctx)[0] != '\0');
	/* Success leaves the last error alone. */
	ASSERT_EQ(elk_device_add_point(dev, &p), ELK_OK);
	ASSERT_EQ(elk_last_error(ts_ctx)[0] != '\0');
	ASSERT_EQ(elk_device_add_point(dev, &p) == ELK_ERR_INVALID && strstr(elk_last_error(ts_ctx), "already used"));
	ASSERT_EQ(elk_probe(NULL, 1, 100) == ELK_ERR_INVALID && elk_last_error(NULL)[0] != '\0');
}

TEST(ApiRejectsBadInput)
{
	elk_device_t* dev;
	elk_device_t* again;
	elk_point_t	p;
	char		name[100];

	ASSERT_EQ(ts_ctx != NULL);
	elk_add_device(ts_ctx, &(elk_protocol_ids_t){ .modbus = { .address = 1 } }, NULL, &dev);
	ASSERT_EQ(dev != NULL);

	/* The same unit id is accepted (another endpoint may use it) but one endpoint cannot serve both. */
	ASSERT_EQ(elk_add_device(ts_ctx, &(elk_protocol_ids_t){ .modbus = { .address = 1 } }, "again", &again), ELK_OK);
	ASSERT_EQ(elk_device_add_endpoint(dev, "ep"), ELK_OK);
	ASSERT_EQ(elk_device_add_endpoint(again, "ep") == ELK_ERR_INVALID &&
		  strstr(elk_last_error(ts_ctx), "unit id 1") != NULL);
	memset(name, 'x', sizeof(name) - 1);
	name[sizeof(name) - 1] = '\0';
	ASSERT_EQ(elk_add_device(ts_ctx, &(elk_protocol_ids_t){ .modbus = { .address = 2 } }, name, &(elk_device_t*){ NULL }) != ELK_OK && strstr(elk_last_error(ts_ctx), "must be 1 to 63"));
	ASSERT_EQ(elk_add_device(ts_ctx, &(elk_protocol_ids_t){ .modbus = { .address = 2 } }, "Pump station", &(elk_device_t*){ NULL }) != ELK_OK &&
		  strstr(elk_last_error(ts_ctx), "lowercase letters, digits or '-'") != NULL);
	ASSERT_EQ(elk_add_device(ts_ctx, &(elk_protocol_ids_t){ .modbus = { .address = 2 } }, "ok", &(elk_device_t*){ NULL }), ELK_OK);
	ASSERT_EQ(elk_add_device(ts_ctx, NULL, "no id", &(elk_device_t*){ NULL }) != ELK_OK &&
		  strstr(elk_last_error(ts_ctx), "unit id") != NULL);
	ASSERT_EQ(elk_add_device(ts_ctx, &(elk_protocol_ids_t){ .modbus = { .address = 256 } }, "big", &(elk_device_t*){ NULL }) != ELK_OK);
	ASSERT_EQ(elk_add_device(ts_ctx, &(elk_protocol_ids_t){ .modbus = { .address = 3 }, .mqtt = "a/+" }, "bad", &(elk_device_t*){ NULL }) != ELK_OK &&
		  strstr(elk_last_error(ts_ctx), "prefix") != NULL);

	p = holding(0, 1);
	p.type = ELK_TYPE_BOOL;					/* bool in a register table */
	ASSERT_EQ(elk_device_add_point(dev, &p) != ELK_OK && elk_last_error(ts_ctx)[0]);
	p = holding(65535, 1);
	p.type = ELK_TYPE_U32;					/* does not fit */
	ASSERT_EQ(elk_device_add_point(dev, &p) != ELK_OK);
	p = holding(5, 1);
	ASSERT_EQ(elk_device_add_point(dev, &p), ELK_OK);
	ASSERT_EQ(elk_device_add_point(dev, &p) != ELK_OK && strstr(elk_last_error(ts_ctx), "already used"));
	p = holding(6, 0);
	p.kind = ELK_POINT_RAMP;					/* step 0 */
	ASSERT_EQ(elk_device_add_point(dev, &p) != ELK_OK);
	p = (elk_point_t){ .id.modbus.space = ELK_COIL, .id.modbus.address = 1, .type = ELK_TYPE_BOOL,
			      .kind = ELK_POINT_RAMP, .ramp = { .step = 1, .every_ms = 1 }, .readable = true };
	ASSERT_EQ(elk_device_add_point(dev, &p) != ELK_OK);	/* ramping coil */
	p = holding(7, 0);
	p.id.modbus.space = (elk_space_t)9;
	ASSERT_EQ(elk_device_add_point(dev, &p) != ELK_OK);

	for (int unit = 3; unit < ELK_MAX_DEVICES; unit++)
		ASSERT_EQ(elk_add_device(ts_ctx, &(elk_protocol_ids_t){ .modbus = { .address = (uint8_t)unit } }, NULL, &(elk_device_t*){ NULL }), ELK_OK);
	ASSERT_EQ(elk_add_device(ts_ctx, &(elk_protocol_ids_t){ .modbus = { .address = 100 } }, NULL, &(elk_device_t*){ NULL }) != ELK_OK);
	ASSERT_EQ(strstr(elk_last_error(ts_ctx), "too many devices") != NULL);
}

TEST(ApiServesDevicesOverTcpAndRejectsBadServers)
{
	elk_device_t* dev;
	elk_point_t	p = holding(0, 0x1234);
	elk_endpoint_options_t o = elk_endpoint_options_defaults();
	elk_endpoint_t* endpoint;
	elk_endpoint_t* other;
	u8		resp[MODBUS_MAX_PDU];
	u32		len = 0;
	int		fd;

	ASSERT_EQ(ts_ctx != NULL);
	o.id = "ep";
	o.port = ts_free_port();
	ASSERT_EQ(elk_endpoint_create(ts_ctx, &o, &(elk_endpoint_t*){ NULL }) != ELK_OK);	/* no devices yet */
	ASSERT_EQ(strstr(elk_last_error(ts_ctx), "no devices") != NULL);

	elk_add_device(ts_ctx, &(elk_protocol_ids_t){ .modbus = { .address = 1 } }, "tcp", &dev);
	ASSERT_EQ(dev != NULL && elk_device_add_point(dev, &p) == ELK_OK);
	ASSERT_EQ(elk_device_add_endpoint(dev, "ep"), ELK_OK);
	ASSERT_EQ(elk_device_add_endpoint(dev, "busy"), ELK_OK);
	elk_endpoint_create(ts_ctx, &o, &endpoint);
	ASSERT_EQ(endpoint != NULL);
	ASSERT_EQ(elk_endpoint_pty_name(endpoint), NULL);
	o.id = "busy";		/* a fresh id: the tcp port itself is in use */
	ASSERT_EQ(elk_endpoint_create(ts_ctx, &o, &(elk_endpoint_t*){ NULL }) != ELK_OK && elk_last_error(ts_ctx)[0]);	/* port in use */

	fd = ts_connect_loopback(o.port, AF_INET, 1000);
	DEFER(ts_defer_close_fd, &fd);
	ASSERT_EQ(fd >= 0);
	ASSERT_EQ(ts_mbap_send(fd, 1, 7, READ_HOLDING, sizeof(READ_HOLDING)));
	ASSERT_EQ(pump(endpoint, fd));
	ASSERT_EQ(ts_mbap_recv(fd, 1, 7, resp, &len, 1000));
	ASSERT_EQ(len == 4 && resp[2] == 0x12 && resp[3] == 0x34);

	/* A host change shows up on the wire. */
	ASSERT_EQ(ts_set_number(dev, ELK_HOLDING, 0, 0x4321), ELK_OK);
	ASSERT_EQ(ts_mbap_send(fd, 1, 8, READ_HOLDING, sizeof(READ_HOLDING)));
	ASSERT_EQ(pump(endpoint, fd));
	ASSERT_EQ(ts_mbap_recv(fd, 1, 8, resp, &len, 1000));
	ASSERT_EQ(resp[2] == 0x43 && resp[3] == 0x21);

	elk_endpoint_stop(endpoint);
	ASSERT_EQ(elk_endpoint_step(endpoint, 0), ELK_STEP_DONE);
	elk_remove_endpoint(endpoint);
	elk_remove_endpoint(NULL);

	/* The slot and the port are free again. */
	o.id = "ep";
	elk_endpoint_create(ts_ctx, &o, &other);
	ASSERT_EQ(other != NULL);
	o.id = "busy";		/* keep the running endpoint's id out of the way */
	o.transport = ELK_TRANSPORT_RTU_DEVICE;
	o.path = NULL;
	ASSERT_EQ(elk_endpoint_create(ts_ctx, &o, &(elk_endpoint_t*){ NULL }) != ELK_OK && strstr(elk_last_error(ts_ctx), "path"));
	o.transport = ELK_TRANSPORT_ASCII_FD;
	ASSERT_EQ(elk_endpoint_create(ts_ctx, &o, &(elk_endpoint_t*){ NULL }) != ELK_OK && strstr(elk_last_error(ts_ctx), "fd"));
	o = elk_endpoint_options_defaults();
	o.id = "busy";
	o.tls_enabled = true;	/* unreadable files, or a build without TLS */
	o.tls_certificate = "/nonexistent/cert.pem";
	o.tls_private_key = "/nonexistent/key.pem";
	ASSERT_EQ(elk_endpoint_create(ts_ctx, &o, &(elk_endpoint_t*){ NULL }) != ELK_OK && elk_last_error(ts_ctx)[0]);
	o = elk_endpoint_options_defaults();
	o.id = "busy";
	o.address = "01234567890123456789012345678901234567890123456789012345678901234567890123456789"
			 "01234567890123456789012345678901234567890123456789";
	ASSERT_EQ(elk_endpoint_create(ts_ctx, &o, &(elk_endpoint_t*){ NULL }) != ELK_OK && strstr(elk_last_error(ts_ctx), "too long"));
}

/* Runs elk_probe() == ELK_OK on a thread (it blocks) while this thread steps the endpoint. */
typedef struct probe_job probe_job_t;
struct probe_job
{
	const elk_endpoint_options_t*	o;
	uint8_t				unit;
	_Atomic int			done;
	bool				ok;
};

static void*
probe_thread(void* arg)
{
	probe_job_t* job = arg;

	job->ok = elk_probe(job->o, job->unit, 2000) == ELK_OK;
	atomic_store(&job->done, 1);
	return NULL;
}

static bool
probe_child(elk_endpoint_t* endpoint, const elk_endpoint_options_t* o, uint8_t unit)
{
	probe_job_t job = { .o = o, .unit = unit };
	pthread_t thread;

	if (pthread_create(&thread, NULL, probe_thread, &job) != 0)
		return false;
	while (!atomic_load(&job.done))
	{
		if (endpoint)
			(void)elk_endpoint_step(endpoint, 1);
		else
			usleep(1000);
	}
	pthread_join(thread, NULL);
	return job.ok;
}

TEST(ApiProbeAnswersOnEveryNetworkMode)
{
	static const elk_transport_t modes[] = {
		ELK_TRANSPORT_TCP, ELK_TRANSPORT_UDP, ELK_TRANSPORT_RTU_TCP, ELK_TRANSPORT_RTU_UDP,
		ELK_TRANSPORT_ASCII_TCP, ELK_TRANSPORT_ASCII_UDP,
	};

	for (size_t i = 0; i < sizeof(modes) / sizeof(modes[0]); i++)
	{
		elk_t*	ctx = NULL;
		elk_create(&ctx);
		DEFER(ts_defer_destroy, &ctx);
		elk_endpoint_options_t o = elk_endpoint_options_defaults();
		elk_device_t* dev;
		elk_endpoint_t* endpoint;

		ASSERT_EQ(ctx != NULL && elk_add_device(ctx, &(elk_protocol_ids_t){ .modbus = { .address = 9 } }, "probe", &dev) == ELK_OK && dev != NULL);
		ASSERT_EQ(elk_device_add_endpoint(dev, "ep"), ELK_OK);
		o.id = "ep";
		o.transport = modes[i];
		o.port = ts_free_port();
		elk_endpoint_create(ctx, &o, &endpoint);
		ASSERT_EQ(endpoint != NULL);
		ASSERT_EQ(probe_child(endpoint, &o, 9));
		o.address = "0.0.0.0";	/* a wildcard bind is probed through loopback */
		ASSERT_EQ(probe_child(endpoint, &o, 9));
	}
}

TEST(ApiProbeFailsWithoutAServer)
{
	elk_endpoint_options_t o = elk_endpoint_options_defaults();

	o.port = ts_free_port();
	ASSERT_EQ(elk_probe(&o, 1, 500) != ELK_OK && strstr(elk_last_error(NULL), "connect") != NULL);
	o.transport = ELK_TRANSPORT_UDP;
	ASSERT_EQ(elk_probe(&o, 1, 500) != ELK_OK && elk_last_error(NULL)[0]);
	o.transport = ELK_TRANSPORT_RTU_PTY;
	ASSERT_EQ(elk_probe(&o, 1, 500) != ELK_OK && strstr(elk_last_error(NULL), "network mode") != NULL);
	o.transport = ELK_TRANSPORT_TCP;
	ASSERT_EQ(elk_probe(&o, 0, 500) != ELK_OK && strstr(elk_last_error(NULL), "broadcast") != NULL);
	ASSERT_EQ(elk_probe(NULL, 1, 500) != ELK_OK);
}

TEST(ApiProbeFailsWhenTheUnitIsUnknownOrSilent)
{
	elk_endpoint_options_t o = elk_endpoint_options_defaults();
	elk_device_t* dev;
	elk_endpoint_t* endpoint;

	ASSERT_EQ(ts_ctx != NULL && elk_add_device(ts_ctx, &(elk_protocol_ids_t){ .modbus = { .address = 9 } }, "probe", &dev) == ELK_OK && dev != NULL);
	ASSERT_EQ(elk_device_add_endpoint(dev, "ep"), ELK_OK);
	o.id = "ep";
	o.transport = ELK_TRANSPORT_RTU_TCP;	/* an unknown RTU unit gets no reply */
	o.port = ts_free_port();
	elk_endpoint_create(ts_ctx, &o, &endpoint);
	ASSERT_EQ(endpoint != NULL);
	ASSERT_EQ(!probe_child(endpoint, &o, 10));
	ASSERT_EQ(probe_child(endpoint, &o, 9));
}

/* Steps the endpoint until `fd` has a full HTTP response (the endpoint closes after it). */
static bool
http_get(elk_endpoint_t* endpoint, u16 port, const char* path, char* out, u32 cap)
{
	char	req[128];
	int	fd = ts_connect_loopback(port, AF_INET, 1000);
	u32	len = 0;
	u64	deadline = os_now_ms() + 2000;

	if (fd < 0)
		return false;
	snprintf(req, sizeof(req), "GET %s HTTP/1.1\r\nHost: test\r\n\r\n", path);
	if (send(fd, req, strlen(req), MSG_NOSIGNAL) != (ssize_t)strlen(req))
	{
		close(fd);
		return false;
	}
	while (os_now_ms() < deadline && len + 1 < cap)
	{
		struct pollfd	pfd = { .fd = fd, .events = POLLIN };
		ssize_t		got;

		(void)elk_endpoint_step(endpoint, 5);
		if (poll(&pfd, 1, 0) <= 0)
			continue;
		got = recv(fd, out + len, cap - 1 - len, 0);
		if (got <= 0)
			break;
		len += (u32)got;
	}
	out[len] = '\0';
	close(fd);
	return len > 0;
}

TEST(ApiServesHealthAndMetricsOverHttp)
{
	elk_device_t* dev;
	elk_point_t	p = holding(0, 0x1234);
	elk_endpoint_options_t o = elk_endpoint_options_defaults();
	elk_endpoint_options_t clash;
	elk_endpoint_t* endpoint;
	static char	text[40000];
	u8		resp[MODBUS_MAX_PDU];
	u32		len = 0;
	int		fd;

	ASSERT_EQ(ts_ctx != NULL);
	elk_add_device(ts_ctx, &(elk_protocol_ids_t){ .modbus = { .address = 1 } }, "http", &dev);
	ASSERT_EQ(dev != NULL && elk_device_add_point(dev, &p) == ELK_OK);
	ASSERT_EQ(elk_device_add_endpoint(dev, "ep"), ELK_OK);
	ASSERT_EQ(elk_device_add_endpoint(dev, "http"), ELK_OK);
	ASSERT_EQ(o.http_address == NULL && o.http_port == 9102);
	ASSERT_EQ(!o.http_ui && o.http_allowed_hosts == NULL);
	o.id                = "ep";
	o.port              = ts_free_port();
	o.http_address = "127.0.0.1";
	o.http_port         = ts_free_port();
	elk_endpoint_create(ts_ctx, &o, &endpoint);
	ASSERT_EQ(endpoint != NULL);

	fd = ts_connect_loopback(o.port, AF_INET, 1000);
	DEFER(ts_defer_close_fd, &fd);
	ASSERT_EQ(fd >= 0 && ts_mbap_send(fd, 1, 9, READ_HOLDING, sizeof(READ_HOLDING)));
	ASSERT_EQ(pump(endpoint, fd) && ts_mbap_recv(fd, 1, 9, resp, &len, 1000));

	ASSERT_EQ(http_get(endpoint, o.http_port, "/healthz", text, sizeof(text)));
	ASSERT_EQ(strncmp(text, "HTTP/1.1 200 OK", 15) == 0);
	ASSERT_EQ(http_get(endpoint, o.http_port, "/readyz", text, sizeof(text)));
	ASSERT_EQ(strncmp(text, "HTTP/1.1 200 OK", 15) == 0);
	ASSERT_EQ(http_get(endpoint, o.http_port, "/metrics", text, sizeof(text)));
	ASSERT_EQ(strstr(text, "\nelk_requests_total{fc=\"3\"} 1\n") != NULL);
	ASSERT_EQ(strstr(text, "\nelk_device_responses_total{unit=\"1\",result=\"ok\"} 1\n") != NULL);
	ASSERT_EQ(strstr(text, "\nelk_connections_total 1\n") != NULL);

	len = (u32)elk_endpoint_metrics(endpoint, text, sizeof(text));
	ASSERT_EQ(len, strlen(text));
	ASSERT_EQ(strstr(text, "\nelk_ready 1\n") != NULL);
	ASSERT_EQ(elk_endpoint_metrics(endpoint, text, 16), 0);

	/* The endpoint port is taken now: a second endpoint fails like a busy listener. */
	clash                   = o;
	clash.id                = "http";	/* a fresh id: the HTTP port itself is in use */
	clash.port              = ts_free_port();
	ASSERT_EQ(elk_endpoint_create(ts_ctx, &clash, &(elk_endpoint_t*){ NULL }), ELK_ERR_LISTEN);
	clash.http_address = "bad host!";
	ASSERT_EQ(elk_endpoint_create(ts_ctx, &clash, &(elk_endpoint_t*){ NULL }) == ELK_ERR_INVALID && strstr(elk_last_error(ts_ctx), "HTTP address") != NULL);
	clash.http_address = "127.0.0.1";
	clash.http_allowed_hosts = "a b";
	ASSERT_EQ(elk_endpoint_check(ts_ctx, &clash) != ELK_OK && strstr(elk_last_error(ts_ctx), "allowed hosts") != NULL);
	clash.http_allowed_hosts = "sim.lab,elk";
	ASSERT_EQ(elk_endpoint_check(ts_ctx, &clash), ELK_OK);

	elk_endpoint_stop(endpoint);
	ASSERT_EQ(elk_endpoint_step(endpoint, 0), ELK_STEP_DONE);
	elk_remove_endpoint(endpoint);
}

TEST(ApiBindsHostNames)
{
	static const char UNRESOLVABLE[] = "elk-no-such-host.invalid";
	elk_device_t* dev;
	elk_point_t	p = holding(0, 0x1234);
	elk_endpoint_options_t o = elk_endpoint_options_defaults();
	elk_endpoint_t* endpoint;
	static char	text[40000];
	u8		resp[MODBUS_MAX_PDU];
	u32		len = 0;
	int		fd;

	ASSERT_EQ(ts_ctx != NULL);
	elk_add_device(ts_ctx, &(elk_protocol_ids_t){ .modbus = { .address = 1 } }, "names", &dev);
	ASSERT_EQ(dev != NULL && elk_device_add_point(dev, &p) == ELK_OK);
	ASSERT_EQ(elk_device_add_endpoint(dev, "ep"), ELK_OK);

	/* A name resolves at creation; IPv4 is tried first, so "localhost" is 127.0.0.1. */
	o.id           = "ep";
	o.address      = "localhost";
	o.port              = ts_free_port();
	o.http_address = "localhost";
	o.http_port         = ts_free_port();
	ASSERT_EQ(elk_endpoint_check(ts_ctx, &o), ELK_OK);
	ASSERT_EQ(elk_endpoint_create(ts_ctx, &o, &endpoint) == ELK_OK && endpoint != NULL);
	fd = ts_connect_loopback(o.port, AF_INET, 1000);
	DEFER(ts_defer_close_fd, &fd);
	ASSERT_EQ(fd >= 0 && ts_mbap_send(fd, 1, 9, READ_HOLDING, sizeof(READ_HOLDING)));
	ASSERT_EQ(pump(endpoint, fd) && ts_mbap_recv(fd, 1, 9, resp, &len, 1000));
	ASSERT_EQ(len == 4 && resp[2] == 0x12 && resp[3] == 0x34);
	ASSERT_EQ(http_get(endpoint, o.http_port, "/healthz", text, sizeof(text)));
	ASSERT_EQ(strncmp(text, "HTTP/1.1 200 OK", 15) == 0);
	elk_remove_endpoint(endpoint);
	ts_defer_close_fd(&fd);

	/* The same for a datagram transport. */
	o.transport = ELK_TRANSPORT_UDP;
	o.http_address = NULL;
	o.port = ts_free_port();
	ASSERT_EQ(elk_endpoint_create(ts_ctx, &o, &endpoint) == ELK_OK && endpoint != NULL);
	fd = ts_udp_loopback(o.port, AF_INET, 1000);
	ASSERT_EQ(fd >= 0 && ts_mbap_send(fd, 1, 7, READ_HOLDING, sizeof(READ_HOLDING)));
	ASSERT_EQ(pump(endpoint, fd) && ts_udp_mbap_recv(fd, 1, 7, resp, &len, 1000));
	elk_remove_endpoint(endpoint);

	/* A name that does not resolve fails with its own message, in check and in create. */
	o = elk_endpoint_options_defaults();
	o.id = "ep";
	o.address = UNRESOLVABLE;
	ASSERT_EQ(elk_endpoint_check(ts_ctx, &o), ELK_ERR_INVALID);
	ASSERT_EQ(strstr(elk_last_error(ts_ctx), "does not resolve") != NULL);
	ASSERT_EQ(strstr(elk_last_error(ts_ctx), UNRESOLVABLE) != NULL);
	ASSERT_EQ(elk_endpoint_create(ts_ctx, &o, &endpoint) == ELK_ERR_INVALID && endpoint == NULL);
	o = elk_endpoint_options_defaults();
	o.id = "ep";
	o.http_address = UNRESOLVABLE;
	ASSERT_EQ(elk_endpoint_check(ts_ctx, &o), ELK_ERR_INVALID);
	ASSERT_EQ(strstr(elk_last_error(ts_ctx), "HTTP address") != NULL);
	ASSERT_EQ(strstr(elk_last_error(ts_ctx), "does not resolve") != NULL);
	o.http_address = "bad host!";
	ASSERT_EQ(elk_endpoint_check(ts_ctx, &o), ELK_ERR_INVALID);
}

TEST(ApiServesDevicesOverDatagramModes)
{
	static const elk_transport_t modes[] = { ELK_TRANSPORT_UDP, ELK_TRANSPORT_ASCII_UDP, ELK_TRANSPORT_RTU_UDP };

	for (u32 c = 0; c < sizeof(modes) / sizeof(modes[0]); c++)
	{
		elk_t*	ctx = NULL;
		elk_create(&ctx);
		DEFER(ts_defer_destroy, &ctx);
		elk_device_t* dev;
		elk_point_t	p = holding(0, 0x1234);
		elk_endpoint_options_t o = elk_endpoint_options_defaults();
		elk_endpoint_t* endpoint;
		u8		raw[MODBUS_ASCII_MAX_FRAME];
		u8		decoded[MODBUS_MAX_PDU + 2];
		u8		addr = 1;
		const u8*	pdu = NULL;
		u32		pdu_len = 0;
		s32		got;
		int		fd;

		ASSERT_EQ(ctx != NULL);
		elk_add_device(ctx, &(elk_protocol_ids_t){ .modbus = { .address = 1 } }, "datagram", &dev);
		ASSERT_EQ(dev != NULL && elk_device_add_point(dev, &p) == ELK_OK);
		ASSERT_EQ(elk_device_add_endpoint(dev, "ep"), ELK_OK);
		o.id = "ep";
		o.transport = modes[c];
		o.port = ts_free_port();
		elk_endpoint_create(ctx, &o, &endpoint);
		ASSERT_EQ(endpoint != NULL);

		fd = ts_udp_loopback(o.port, AF_INET, 1000);
		DEFER(ts_defer_close_fd, &fd);
		ASSERT_EQ(fd >= 0);
		if (modes[c] == ELK_TRANSPORT_UDP)
		{
			ASSERT_EQ(ts_mbap_send(fd, 1, 7, READ_HOLDING, sizeof(READ_HOLDING)));
			ASSERT_EQ(pump(endpoint, fd));
			ASSERT_EQ(ts_udp_mbap_recv(fd, 1, 7, decoded, &pdu_len, 1000));
			pdu = decoded;
		}
		else
		{
			got = (s32)(modes[c] == ELK_TRANSPORT_ASCII_UDP
				    ? modbus_ascii_encode(raw, 1, READ_HOLDING, sizeof(READ_HOLDING))
				    : modbus_rtu_encode(raw, 1, READ_HOLDING, sizeof(READ_HOLDING)));
			ASSERT_EQ(got > 0 && send(fd, raw, (size_t)got, 0) == got);
			ASSERT_EQ(pump(endpoint, fd));
			got = ts_udp_recv(fd, raw, sizeof(raw), 1000);
			ASSERT_EQ(got > 0);
			if (modes[c] == ELK_TRANSPORT_ASCII_UDP)
				ASSERT_EQ(modbus_ascii_decode(raw, (u32)got, decoded, &addr, &pdu, &pdu_len));
			else
				ASSERT_EQ(modbus_rtu_decode(raw, (u32)got, &addr, &pdu, &pdu_len));
		}
		ASSERT_EQ(addr == 1 && pdu_len == 4 && pdu[2] == 0x12 && pdu[3] == 0x34);

		elk_endpoint_stop(endpoint);
		ASSERT_EQ(elk_endpoint_step(endpoint, 0), ELK_STEP_DONE);
		elk_remove_endpoint(endpoint);

		o.transport = (elk_transport_t)(ELK_TRANSPORT_MQTT + 1);
		ASSERT_EQ(elk_endpoint_create(ctx, &o, &(elk_endpoint_t*){ NULL }) != ELK_OK && elk_last_error(ctx)[0]);
		o.transport = (elk_transport_t)99;
		ASSERT_EQ(elk_endpoint_create(ctx, &o, &(elk_endpoint_t*){ NULL }) != ELK_OK && elk_last_error(ctx)[0]);
	}
}

TEST(ApiListsRunningServersWithTheirOptions)
{
	elk_device_t*	dev = NULL;
	elk_point_t		p = holding(0, 1);
	elk_endpoint_options_t	o = elk_endpoint_options_defaults();
	elk_endpoint_options_t	got;
	elk_endpoint_t*	a = NULL;
	elk_endpoint_t*	b = NULL;

	elk_add_device(ts_ctx, &(elk_protocol_ids_t){ .modbus = { .address = 1 } }, "dev", &dev);
	ASSERT_EQ(elk_device_add_point(dev, &p), ELK_OK);
	ASSERT_EQ(elk_device_add_endpoint(dev, "a"), ELK_OK);
	ASSERT_EQ(elk_device_add_endpoint(dev, "b"), ELK_OK);
	ASSERT_EQ(elk_endpoint_at(ts_ctx, 0), NULL);
	o.id   = "a";
	o.port = ts_free_port();
	ASSERT_MSG(elk_endpoint_create(ts_ctx, &o, &a) == ELK_OK, "%s", elk_last_error(ts_ctx));
	o.id   = "b";
	o.transport = ELK_TRANSPORT_UDP;
	o.port = ts_free_port();
	ASSERT_EQ(elk_endpoint_create(ts_ctx, &o, &b), ELK_OK);

	ASSERT_EQ(elk_endpoint_at(ts_ctx, 0), a);
	ASSERT_EQ(elk_endpoint_at(ts_ctx, 1), b);
	ASSERT_EQ(elk_endpoint_at(ts_ctx, 2), NULL);
	ASSERT_EQ(elk_endpoint_options(b, &got), ELK_OK);
	ASSERT_EQ(strcmp(got.id, "b"), 0);
	ASSERT_EQ(got.transport, ELK_TRANSPORT_UDP);
	ASSERT_EQ(got.port, o.port);
	ASSERT_EQ(got.fd, -1);
	ASSERT_EQ(elk_endpoint_options(NULL, &got), ELK_ERR_INVALID);

	elk_remove_endpoint(a);
	ASSERT_EQ(elk_endpoint_at(ts_ctx, 0), b);
	ASSERT_EQ(elk_endpoint_at(ts_ctx, 1), NULL);
}

TEST(ApiPortZeroReportsThePortTheOsPicked)
{
	static const elk_transport_t	modes[] = {
		ELK_TRANSPORT_TCP, ELK_TRANSPORT_RTU_TCP, ELK_TRANSPORT_ASCII_TCP,
		ELK_TRANSPORT_UDP, ELK_TRANSPORT_RTU_UDP, ELK_TRANSPORT_ASCII_UDP,
	};
	elk_device_t*	dev = NULL;
	elk_point_t	p   = holding(0, 0x1234);

	ASSERT_EQ(elk_add_device(ts_ctx, &(elk_protocol_ids_t){ .modbus = { .address = 1 } }, "dev", &dev), ELK_OK);
	ASSERT_EQ(elk_device_add_point(dev, &p), ELK_OK);
	ASSERT_EQ(elk_device_add_endpoint(dev, "ep"), ELK_OK);
	for (u32 i = 0; i < sizeof(modes) / sizeof(modes[0]); i++)
	{
		elk_endpoint_options_t	o = elk_endpoint_options_defaults();
		elk_endpoint_options_t	got;
		elk_endpoint_t*		endpoint = NULL;
		bool			udp = modes[i] == ELK_TRANSPORT_UDP || modes[i] == ELK_TRANSPORT_RTU_UDP ||
					      modes[i] == ELK_TRANSPORT_ASCII_UDP;
		int			fd;

		o.transport              = modes[i];
		o.id                = "ep";
		o.port              = 0;
		o.http_address = "127.0.0.1";
		o.http_port         = 0;
		ASSERT_MSG(elk_endpoint_create(ts_ctx, &o, &endpoint) == ELK_OK, "%s: %s",
			   elk_transport_name(modes[i]), elk_last_error(ts_ctx));
		ASSERT_EQ(elk_endpoint_options(endpoint, &got), ELK_OK);
		ASSERT_MSG(got.port != 0, "%s", elk_transport_name(modes[i]));
		ASSERT_MSG(got.http_port != 0 && got.http_port != got.port, "%s", elk_transport_name(modes[i]));
		fd = udp ? ts_udp_loopback(got.port, AF_INET, 1000) : ts_connect_loopback(got.port, AF_INET, 1000);
		DEFER(ts_defer_close_fd, &fd);
		ASSERT_MSG(fd >= 0, "%s", elk_transport_name(modes[i]));
		if (modes[i] == ELK_TRANSPORT_TCP ||
		    modes[i] == ELK_TRANSPORT_UDP)
		{
			u8	resp[MODBUS_MAX_PDU];
			u32	len = 0;

			ASSERT(ts_mbap_send(fd, 1, 7, READ_HOLDING, sizeof(READ_HOLDING)));
			ASSERT(pump(endpoint, fd));
			ASSERT(udp ? ts_udp_mbap_recv(fd, 1, 7, resp, &len, 1000) :
				     ts_mbap_recv(fd, 1, 7, resp, &len, 1000));
			ASSERT_EQ(len, 4);
			ASSERT_EQ(resp[2], 0x12);
			ASSERT_EQ(resp[3], 0x34);
		}
		ts_defer_close_fd(&fd);
		elk_remove_endpoint(endpoint);
	}
}

#if WITH_TLS
TEST(ApiPortZeroReportsThePortOfATlsEndpoint)
{
	elk_endpoint_options_t	o   = elk_endpoint_options_defaults();
	elk_endpoint_options_t	got;
	elk_endpoint_t*		endpoint = NULL;
	elk_device_t*		dev = NULL;
	elk_point_t		p = holding(0, 1);
	int			fd;

	ASSERT_EQ(elk_add_device(ts_ctx, &(elk_protocol_ids_t){ .modbus = { .address = 1 } }, "dev", &dev), ELK_OK);
	ASSERT_EQ(elk_device_add_point(dev, &p), ELK_OK);
	ASSERT_EQ(elk_device_add_endpoint(dev, "ep"), ELK_OK);
	o.port                           = 0;
	o.id                             = "ep";
	o.tls_enabled                    = true;
	o.tls_certificate                = "tests/tls/server.pem";
	o.tls_private_key                = "tests/tls/server.key";
	o.tls_ca_certificate             = "tests/tls/ca.pem";
	ASSERT_MSG(elk_endpoint_create(ts_ctx, &o, &endpoint) == ELK_OK, "%s", elk_last_error(ts_ctx));
	ASSERT_EQ(elk_endpoint_options(endpoint, &got), ELK_OK);
	ASSERT(got.port != 0);
	fd = ts_connect_loopback(got.port, AF_INET, 1000);
	DEFER(ts_defer_close_fd, &fd);
	ASSERT(fd >= 0);
	elk_remove_endpoint(endpoint);
}
#endif

TEST(ApiAnyUnitAllowsOnlyOneDeviceAndShowsInInfo)
{
	elk_device_t*	a = NULL;
	elk_add_device(ts_ctx, &(elk_protocol_ids_t){ .modbus = { .address = 1 } }, "a", &a);
	elk_device_t*	b = NULL;
	elk_add_device(ts_ctx, &(elk_protocol_ids_t){ .modbus = { .address = 2 } }, "b", &b);
	elk_device_info_t	info;

	ASSERT_EQ(a != NULL && b != NULL);
	ASSERT_EQ(elk_device_add_endpoint(a, "ep"), ELK_OK);
	ASSERT_EQ(elk_device_add_endpoint(b, "ep"), ELK_OK);
	ASSERT_EQ(elk_device_info(a, &info) && !info.any_unit);
	ASSERT_EQ(elk_device_set_any_unit(a, true), ELK_OK);
	ASSERT_EQ(elk_device_info(a, &info) && info.any_unit);
	ASSERT_EQ(elk_device_set_any_unit(b, true) != ELK_OK);
	ASSERT_EQ(elk_device_set_any_unit(a, true), ELK_OK);	/* idempotent */
	ASSERT_EQ(elk_device_set_any_unit(b, false), ELK_OK);
	ASSERT_EQ(elk_device_set_any_unit(a, false), ELK_OK);
	ASSERT_EQ(elk_device_set_any_unit(b, true), ELK_OK);
	ASSERT_EQ(elk_device_info(b, &info) && info.any_unit);
	ASSERT_EQ(elk_device_set_any_unit(NULL, true) != ELK_OK);

	/* Devices of separate endpoints may each answer every unit id, as in a config (#199). */
	elk_device_t*	c = NULL;
	ASSERT_EQ(elk_add_device(ts_ctx, &(elk_protocol_ids_t){ .modbus = { .address = 3 } }, "c", &c), ELK_OK);
	ASSERT_EQ(elk_device_set_any_unit(c, true), ELK_OK);
	ASSERT_EQ(elk_device_add_endpoint(c, "other"), ELK_OK);
	ASSERT_EQ(elk_device_add_endpoint(c, "ep"), ELK_ERR_INVALID);	/* b answers every unit id there */
	ASSERT(strstr(elk_last_error(ts_ctx), "both answer every unit id") != NULL);
	ASSERT_EQ(elk_device_endpoint_at(c, 1), NULL);
}

#if WITH_CONFIG

TEST(ApiLoadsConfigText)
{
	double		v   = 0;

	ASSERT_EQ(elk_load_config_text(ts_ctx, NULL), ELK_ERR_INVALID);
	ASSERT_EQ(elk_load_config_text(ts_ctx, "(device \"dev-3\" (id (modbus 3)) (point \"holding-0\" (id (modbus (holding 0))) readable writable (statik 1)))"), ELK_ERR_CONFIG);
	ASSERT_EQ(elk_device_count(ts_ctx), (size_t)0);
	ASSERT_EQ(elk_load_config_text(ts_ctx, "(device \"dev-3\" (id (modbus 3)) (point \"holding-0\" (id (modbus (holding 0))) readable writable (static 9)))"), ELK_OK);
	ASSERT_EQ(ts_get_number(elk_find_device(ts_ctx, 3), ELK_HOLDING, 0, &v), ELK_OK);
	ASSERT_EQ(v, 9.0);
	ASSERT_EQ(elk_load_config(ts_ctx, NULL), ELK_ERR_CONFIG);
}

TEST(ApiConfigErrorsStartWithTheirPosition)
{
	char		path[] = "/tmp/elk-api-XXXXXX";
	char		text[] = "(device \"dev-1\" (id (modbus 1)))\n(endpoint \"ep\"\n  (port 0))\n";
	char		want[128];
	int		cfd = mkstemp(path);

	DEFER(ts_defer_close_fd, &cfd);
	DEFER(ts_defer_unlink, path);
	ASSERT(cfd >= 0);
	ASSERT_EQ(write(cfd, text, strlen(text)), (ssize_t)strlen(text));

	/* From a file: FILE:LINE, then the message. */
	ASSERT_EQ(elk_load_config(ts_ctx, path), ELK_ERR_CONFIG);
	snprintf(want, sizeof(want), "%s:3: (port 0): must be between 1 and 65535", path);
	ASSERT_MSG(strcmp(elk_last_error(ts_ctx), want) == 0, "got: %s", elk_last_error(ts_ctx));

	/* From text: line N. */
	ASSERT_EQ(elk_load_config_text(ts_ctx, text), ELK_ERR_CONFIG);
	ASSERT_MSG(strcmp(elk_last_error(ts_ctx), "line 3: (port 0): must be between 1 and 65535") == 0,
		   "got: %s", elk_last_error(ts_ctx));

	/* Not about a form: the text stays as it was. */
	ASSERT_EQ(elk_load_config(ts_ctx, "/nonexistent/elk.scm"), ELK_ERR_CONFIG);
	ASSERT_MSG(strcmp(elk_last_error(ts_ctx), "cannot read file '/nonexistent/elk.scm'") == 0,
		   "got: %s", elk_last_error(ts_ctx));
}

TEST(ApiLoadsConfigAndServesFromIt)
{
	char		path[] = "/tmp/elk-api-XXXXXX";
	char		text[256];
	int		cfd = mkstemp(path);
	elk_device_t* dev;
	elk_endpoint_t* endpoint;
	u16		port = ts_free_port();
	u8		resp[MODBUS_MAX_PDU];
	u32		len = 0;
	double		v = 0;
	int		fd;

	DEFER(ts_defer_close_fd, &cfd);
	DEFER(ts_defer_unlink, path);
	ASSERT_EQ(cfd >= 0 && ts_ctx != NULL);
	snprintf(text, sizeof(text),
		 "(endpoint \"ep\" (transport tcp) (port %u))\n(device \"cfg\" (id (modbus 4)) (endpoints \"ep\") (point \"holding-0\" (id (modbus (holding 0))) readable writable (static 77)))\n", port);
	ASSERT_EQ(write(cfd, text, strlen(text)), (ssize_t)strlen(text));

	ASSERT_EQ(elk_endpoint_create_from_config(ts_ctx, &(elk_endpoint_t*){ NULL }) != ELK_OK);	/* nothing loaded */
	ASSERT_EQ(strstr(elk_last_error(ts_ctx), "no config") != NULL);
	ASSERT_EQ(elk_load_config(ts_ctx, "/nonexistent/elk.scm") != ELK_OK && elk_last_error(ts_ctx)[0]);
	ASSERT_EQ(elk_load_config(ts_ctx, path), ELK_OK);
	dev = elk_find_device(ts_ctx, 4);
	ASSERT_EQ(dev != NULL && ts_get_number(dev, ELK_HOLDING, 0, &v) == ELK_OK && v == 77);

	/* Loading again would duplicate unit 4: rejected, context unchanged. */
	ASSERT_EQ(elk_load_config(ts_ctx, path) != ELK_OK && strstr(elk_last_error(ts_ctx), "unit id 4"));
	ASSERT_EQ(elk_find_device(ts_ctx, 4), dev);

	/* Devices built in code list the config's endpoint id to be served next to the loaded ones. */
	{
		elk_device_t* extra = NULL;
		elk_add_device(ts_ctx, &(elk_protocol_ids_t){ .modbus = { .address = 5 } }, "extra", &extra);
		elk_point_t p = holding(0, 5);

		ASSERT_EQ(extra != NULL && elk_device_add_point(extra, &p) == ELK_OK);
		ASSERT_EQ(elk_device_add_endpoint(extra, "ep"), ELK_OK);
	}
	elk_endpoint_create_from_config(ts_ctx, &endpoint);
	ASSERT_EQ(endpoint != NULL);
	fd = ts_connect_loopback(port, AF_INET, 1000);
	DEFER(ts_defer_close_fd, &fd);
	ASSERT_EQ(fd >= 0);
	ASSERT_EQ(ts_mbap_send(fd, 5, 1, READ_HOLDING, sizeof(READ_HOLDING)));
	ASSERT_EQ(pump(endpoint, fd));
	ASSERT_EQ(ts_mbap_recv(fd, 5, 1, resp, &len, 1000));
	ASSERT_EQ(len == 4 && resp[3] == 5);
	ASSERT_EQ(ts_mbap_send(fd, 4, 2, READ_HOLDING, sizeof(READ_HOLDING)));
	ASSERT_EQ(pump(endpoint, fd));
	ASSERT_EQ(ts_mbap_recv(fd, 4, 2, resp, &len, 1000));
	ASSERT_EQ(len == 4 && resp[3] == 77);
}
#else
TEST(ApiConfigFunctionsFailWithoutConfigSupport)
{

	ASSERT_EQ(ts_ctx != NULL);
	ASSERT_EQ(elk_load_config(ts_ctx, "/nonexistent/elk.scm") != ELK_OK);
	ASSERT_EQ(elk_last_error(ts_ctx), "built without config support");
	ASSERT_EQ(elk_endpoint_create_from_config(ts_ctx, &(elk_endpoint_t*){ NULL }) != ELK_OK);
	ASSERT_EQ(elk_last_error(ts_ctx), "built without config support");
}
#endif

#ifndef _WIN32	/* fd mode does not exist on Windows */
TEST(ApiServesAnExistingFdInRtuAndAsciiModes)
{
	static const elk_transport_t modes[] = { ELK_TRANSPORT_RTU_FD, ELK_TRANSPORT_ASCII_FD };

	for (u32 i = 0; i < 2; i++)
	{
		bool		ascii = modes[i] == ELK_TRANSPORT_ASCII_FD;
		elk_t*	ctx = NULL;
		elk_create(&ctx);
		DEFER(ts_defer_destroy, &ctx);
		elk_device_t* dev = NULL;
		elk_add_device(ctx, &(elk_protocol_ids_t){ .modbus = { .address = 3 } }, "fd", &dev);
		elk_point_t	p = holding(0, 0xABCD);
		elk_endpoint_options_t o = elk_endpoint_options_defaults();
		elk_endpoint_t* endpoint;
		int		pair[2];
		u8		resp[MODBUS_MAX_PDU];
		u8		addr = 0;
		u32		len = 0;
		bool		sent;

		ASSERT_EQ(dev != NULL && elk_device_add_point(dev, &p) == ELK_OK);
		ASSERT_EQ(elk_device_add_endpoint(dev, "ep"), ELK_OK);
		ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM, 0, pair), 0);
		DEFER(ts_defer_close_fd, &pair[0]);
		DEFER(ts_defer_close_fd, &pair[1]);
		o.transport = modes[i];
		o.id = "ep";
		o.fd = pair[1];
		o.frame_gap_ms = 2;
		elk_endpoint_create(ctx, &o, &endpoint);
		ASSERT_EQ(endpoint != NULL);
		sent = ascii ? ts_ascii_send(pair[0], 3, READ_HOLDING, sizeof(READ_HOLDING), true) :
			       ts_rtu_send(pair[0], 3, READ_HOLDING, sizeof(READ_HOLDING), true);
		ASSERT_EQ(sent);
		ASSERT_EQ(pump(endpoint, pair[0]));
		if (ascii)
			ASSERT_EQ(ts_ascii_recv_response(pair[0], &addr, resp, &len, 500, true));
		else
			ASSERT_EQ(ts_rtu_recv(pair[0], &addr, resp, &len, 500, true));
		ASSERT_EQ(addr == 3 && len == 4 && resp[2] == 0xAB && resp[3] == 0xCD);

		elk_endpoint_stop(endpoint);
		ASSERT_EQ(elk_endpoint_run(endpoint), 0);	/* returns at once */
		elk_remove_endpoint(endpoint);
		ASSERT_EQ(write(pair[1], "x", 1), 1);		/* the fd stayed ours */
	}
}
#endif

typedef struct sink_t sink_t;
struct sink_t
{
	unsigned		count;
	elk_log_level_t	level;
	char			last[256];
};

static void
sink_fn(void* user, elk_log_level_t level, const char* message)
{
	sink_t* s = user;

	s->count++;
	s->level = level;
	snprintf(s->last, sizeof(s->last), "%s", message);
}

/* The sink and the level are process-wide and the sink points into the test's frame. */
static void
reset_log(void* unused)
{
	(void)unused;
	elk_set_log_sink(NULL, NULL);
	elk_set_log_level(ELK_LOG_INFO);
}

TEST(ApiLogSinkReceivesServerLogs)
{
	sink_t		sink = { 0 };
	elk_device_t* dev = NULL;
	elk_add_device(ts_ctx, &(elk_protocol_ids_t){ .modbus = { .address = 1 } }, NULL, &dev);
	elk_point_t	p = holding(0, 1);
	elk_endpoint_options_t o = elk_endpoint_options_defaults();
	elk_endpoint_t* endpoint;

	ASSERT_EQ(dev != NULL && elk_device_add_point(dev, &p) == ELK_OK);
	ASSERT_EQ(elk_device_add_endpoint(dev, "ep"), ELK_OK);
	o.id = "ep";
	o.port = ts_free_port();
	DEFER(reset_log, NULL);
	elk_set_log_sink(sink_fn, &sink);
	elk_endpoint_create(ts_ctx, &o, &endpoint);
	ASSERT_EQ(endpoint != NULL);
	ASSERT_EQ(sink.count >= 1 && sink.level == ELK_LOG_INFO);
	ASSERT_EQ(strstr(sink.last, "listening") != NULL);

	/* Below the level nothing is delivered; closing logs at INFO. */
	elk_set_log_level(ELK_LOG_WARN);
	{
		unsigned before = sink.count;

		elk_remove_endpoint(endpoint);
		ASSERT_EQ(sink.count, before);
	}
}

TEST(ApiRtuTimingMatchesTheServer)
{
	uint32_t t35 = 99;
	uint32_t gap = 99;

	elk_rtu_timing(9600, 0, &t35, &gap);
	ASSERT_EQ(t35 == 4011 && gap == 5);
	elk_rtu_timing(19200, 0, &t35, &gap);
	ASSERT_EQ(t35 == 2006 && gap == 3);
	elk_rtu_timing(115200, 0, &t35, &gap);
	ASSERT_EQ(t35 == 1750 && gap == 2);
	elk_rtu_timing(9600, 12, &t35, &gap);	/* an explicit gap wins over the baud */
	ASSERT_EQ(t35 == 4011 && gap == 12);
	elk_rtu_timing(0, 0, &t35, &gap);		/* unknown baud: the default gap */
	ASSERT_EQ(t35 == 0 && gap == 20);
	elk_rtu_timing(9600, 0, NULL, &gap);
	elk_rtu_timing(9600, 0, &t35, NULL);
	ASSERT_EQ(gap == 5 && t35 == 4011);
}

TEST(ApiRejectsEndpointIdWithOtherCharacters)
{
	elk_device_t*		dev      = NULL;
	elk_endpoint_t*		endpoint = NULL;
	elk_endpoint_options_t	o        = elk_endpoint_options_defaults();

	ASSERT_EQ(elk_add_device(ts_ctx, &(elk_protocol_ids_t){ .modbus = { .address = 1 } }, "dev", &dev), ELK_OK);
	o.id = "Main_Line";
	ASSERT_EQ(elk_device_add_endpoint(dev, "Main_Line"), ELK_OK);
	ASSERT_EQ(elk_endpoint_create(ts_ctx, &o, &endpoint), ELK_ERR_INVALID);
	ASSERT_EQ(endpoint == NULL && strstr(elk_last_error(ts_ctx), "endpoint id must be 1 to 31") != NULL);
}

TEST(ApiEndpointRejectsLagWithoutTargetPoint)
{
	elk_device_t*		dev      = NULL;
	elk_endpoint_t*		endpoint = NULL;
	elk_endpoint_options_t	o        = elk_endpoint_options_defaults();
	elk_point_t		lag      = { .id.modbus.space = ELK_INPUT, .id.modbus.address = 1, .type = ELK_TYPE_U16,
					     .kind = ELK_POINT_LAG, .readable = true,
					     .lag = { .target_is_point = true, .target_space = ELK_HOLDING,
						      .target_address = 7, .tau_ms = 1000 } };

	ASSERT_EQ(elk_add_device(ts_ctx, &(elk_protocol_ids_t){ .modbus = { .address = 1 } }, "dev", &dev), ELK_OK);
	ASSERT_EQ(elk_device_add_point(dev, &lag), ELK_OK);	/* the target may come later */
	o.id = "ep";
	ASSERT_EQ(elk_device_add_endpoint(dev, "ep"), ELK_OK);
	ASSERT_EQ(elk_endpoint_create(ts_ctx, &o, &endpoint), ELK_ERR_INVALID);
	ASSERT_EQ(endpoint == NULL && strstr(elk_last_error(ts_ctx), "lag target holding 7") != NULL);
}

TEST(ApiRemoveDeviceNeedsItsEndpointRemovedFirst)
{
	elk_device_t*		first    = NULL;
	elk_device_t*		second   = NULL;
	elk_device_t*		again    = NULL;
	elk_endpoint_t*		endpoint = NULL;
	elk_endpoint_options_t	o        = elk_endpoint_options_defaults();

	ASSERT_EQ(elk_add_device(ts_ctx, &(elk_protocol_ids_t){ .modbus = { .address = 1 } }, "first", &first), ELK_OK);
	ASSERT_EQ(elk_add_device(ts_ctx, &(elk_protocol_ids_t){ .modbus = { .address = 2 } }, "second", &second), ELK_OK);
	ASSERT_EQ(elk_device_add_endpoint(first, "ep"), ELK_OK);
	o.id   = "ep";
	o.port = ts_free_port();
	ASSERT_EQ(elk_endpoint_create(ts_ctx, &o, &endpoint), ELK_OK);

	ASSERT_EQ(elk_remove_device(first), ELK_ERR_INVALID);
	ASSERT_EQ(strstr(elk_last_error(ts_ctx), "device 'first' is served by an open endpoint") != NULL);
	ASSERT_EQ(elk_device_count(ts_ctx), 2);
	elk_remove_endpoint(endpoint);

	ASSERT_EQ(elk_remove_device(NULL), ELK_ERR_INVALID);
	ASSERT_EQ(elk_remove_device(first), ELK_OK);
	ASSERT_EQ(elk_device_count(ts_ctx), 1);
	ASSERT_EQ(elk_device_at(ts_ctx, 0) == second);
	ASSERT_EQ(elk_find_device(ts_ctx, 1) == NULL);
	ASSERT_EQ(elk_find_device(ts_ctx, 2) == second);
	/* The unit id and the name are free again. */
	ASSERT_EQ(elk_add_device(ts_ctx, &(elk_protocol_ids_t){ .modbus = { .address = 1 } }, "first", &again), ELK_OK);
	ASSERT_EQ(elk_device_count(ts_ctx), 2);
	ASSERT_EQ(elk_device_at(ts_ctx, 1) == again);
	/* A device that is a member of no endpoint goes with the endpoint's devices left alone. */
	ASSERT_EQ(elk_remove_device(second), ELK_OK);
	ASSERT_EQ(elk_device_at(ts_ctx, 0) == again);
}

TEST(ApiBindingsCanBeListedAndDropped)
{
	elk_device_t*		a        = NULL;
	elk_device_t*		b        = NULL;
	elk_endpoint_t*		endpoint = NULL;
	elk_endpoint_options_t	o        = elk_endpoint_options_defaults();

	ASSERT_EQ(elk_add_device(ts_ctx, &(elk_protocol_ids_t){ .modbus = { .address = 1 } }, "a", &a), ELK_OK);
	ASSERT_EQ(elk_add_device(ts_ctx, &(elk_protocol_ids_t){ .modbus = { .address = 2 } }, "b", &b), ELK_OK);
	ASSERT_EQ(elk_device_add_endpoint(a, "one"), ELK_OK);
	ASSERT_EQ(elk_device_add_endpoint(a, "two"), ELK_OK);
	ASSERT_EQ(elk_device_add_endpoint(b, "one"), ELK_OK);
	o.id   = "one";
	o.port = ts_free_port();
	ASSERT_EQ(elk_endpoint_create(ts_ctx, &o, &endpoint), ELK_OK);
	ASSERT(elk_endpoint_device_at(endpoint, 0) == a);
	ASSERT(elk_endpoint_device_at(endpoint, 1) == b);
	ASSERT(elk_endpoint_device_at(endpoint, 2) == NULL);

	/* An open endpoint keeps its devices, so its binding stays; the other one can go. */
	ASSERT_EQ(elk_device_remove_endpoint(a, "one"), ELK_ERR_INVALID);
	ASSERT_EQ(strstr(elk_last_error(ts_ctx), "endpoint 'one' serves device 'a'") != NULL);
	ASSERT_EQ(elk_device_remove_endpoint(a, "two"), ELK_OK);
	ASSERT_EQ(strcmp(elk_device_endpoint_at(a, 0), "one"), 0);
	ASSERT(elk_device_endpoint_at(a, 1) == NULL);
	ASSERT_EQ(elk_device_remove_endpoint(a, "two"), ELK_ERR_INVALID);
	ASSERT_EQ(elk_device_remove_endpoint(NULL, "two"), ELK_ERR_INVALID);
	ASSERT_EQ(elk_device_remove_endpoint(a, NULL), ELK_ERR_INVALID);

	/* Once the endpoint is gone the binding can be dropped, and the next endpoint skips the device. */
	elk_remove_endpoint(endpoint);
	ASSERT(elk_endpoint_device_at(endpoint, 0) == NULL);
	ASSERT_EQ(elk_device_remove_endpoint(a, "one"), ELK_OK);
	ASSERT(elk_device_endpoint_at(a, 0) == NULL);
	o.port = ts_free_port();
	ASSERT_EQ(elk_endpoint_create(ts_ctx, &o, &endpoint), ELK_OK);
	ASSERT(elk_endpoint_device_at(endpoint, 0) == b);
	ASSERT(elk_endpoint_device_at(endpoint, 1) == NULL);
}

TEST(ApiPointsCarryAnEngineeringUnit)
{
	elk_device_t*	dev = NULL;
	elk_point_t	p   = { .id.modbus = { .space = ELK_HOLDING, .address = 0 }, .type = ELK_TYPE_F32,
				.unit = "m3/h", .readable = true };
	elk_point_t	back;

	ASSERT_EQ(elk_add_device(ts_ctx, &(elk_protocol_ids_t){ .modbus = { .address = 1 } }, "dev", &dev), ELK_OK);
	ASSERT_EQ(elk_device_add_point(dev, &p), ELK_OK);
	p.id.modbus.address = 2;
	p.unit  = NULL;
	ASSERT_EQ(elk_device_add_point(dev, &p), ELK_OK);
	ASSERT_EQ(elk_device_point_at(dev, 0, &back), true);
	ASSERT_EQ(strcmp(back.unit, "m3/h"), 0);
	ASSERT_EQ(elk_device_point_at(dev, 1, &back), true);
	ASSERT(back.unit == NULL);

	/* It describes a number: bool, string and clock points refuse it, and it has a size limit. */
	p = (elk_point_t){ .id.modbus = { .space = ELK_COIL, .address = 0 }, .type = ELK_TYPE_BOOL, .unit = "bar" };
	ASSERT_EQ(elk_device_add_point(dev, &p), ELK_ERR_INVALID);
	ASSERT_EQ(strstr(elk_last_error(ts_ctx), "needs a numeric point") != NULL);
	p = (elk_point_t){ .id.modbus = { .space = ELK_HOLDING, .address = 10 }, .type = ELK_TYPE_STRING, .length = 2,
			   .unit = "bar" };
	ASSERT_EQ(elk_device_add_point(dev, &p), ELK_ERR_INVALID);
	p = (elk_point_t){ .id.modbus = { .space = ELK_HOLDING, .address = 10 }, .type = ELK_TYPE_U16,
			   .kind = ELK_POINT_CLOCK, .clock_field = ELK_CLOCK_SECOND, .unit = "s" };
	ASSERT_EQ(elk_device_add_point(dev, &p), ELK_ERR_INVALID);
	p = (elk_point_t){ .id.modbus = { .space = ELK_HOLDING, .address = 10 }, .type = ELK_TYPE_U16,
			   .unit = "0123456789abcdef" };
	ASSERT_EQ(elk_device_add_point(dev, &p), ELK_ERR_INVALID);
	ASSERT_EQ(strstr(elk_last_error(ts_ctx), "longer than 15 bytes") != NULL);
	p.unit = "0123456789abcde";
	ASSERT_EQ(elk_device_add_point(dev, &p), ELK_OK);
}

TEST(ApiRangedPointsKeepTheirLimitsAndStart)
{
	elk_device_t*	dev = NULL;
	elk_point_t	back;
	uint16_t	regs[1] = { 0 };
	double		out = 0;

	ASSERT_EQ(elk_add_device(ts_ctx, &(elk_protocol_ids_t){ .modbus = { .address = 1 } }, "dev", &dev), ELK_OK);

	/* Distinct min, start and max, so a reader that mixes up the shared bytes of `value` fails. */
	elk_point_t	u = { .id.modbus = { .space = ELK_HOLDING, .address = 0 }, .type = ELK_TYPE_U16 | ELK_RANGED,
			      .range.as_u16 = { .min = 10, .max = 90, .start = 37 }, .readable = true };
	elk_point_t	f = { .id.modbus = { .space = ELK_HOLDING, .address = 2 }, .type = ELK_TYPE_F32 | ELK_RANGED,
			      .range.as_f32 = { .min = -1.5f, .max = 8.5f, .start = 2.25f }, .readable = true };
	elk_point_t	r = { .id.modbus = { .space = ELK_HOLDING, .address = 4 }, .type = ELK_TYPE_S16 | ELK_RANGED,
			      .kind = ELK_POINT_RAMP, .ramp = { .from = -5, .to = 5, .step = 1, .every_ms = 100 },
			      .range.as_s16 = { .min = -10, .max = 10, .start = 0 } };

	ASSERT_EQ(elk_device_add_point(dev, &u), ELK_OK);
	ASSERT_EQ(elk_device_add_point(dev, &f), ELK_OK);
	ASSERT_EQ(elk_device_add_point(dev, &r), ELK_OK);
	ASSERT_EQ(elk_device_point_at(dev, 0, &back), true);
	ASSERT_EQ(back.type, ELK_TYPE_U16 | ELK_RANGED);
	ASSERT_EQ(back.range.as_u16.min, 10);
	ASSERT_EQ(back.range.as_u16.start, 37);
	ASSERT_EQ(back.range.as_u16.max, 90);
	ASSERT_EQ(elk_device_point_at(dev, 1, &back), true);
	ASSERT_EQ(back.range.as_f32.min, -1.5f);
	ASSERT_EQ(back.range.as_f32.start, 2.25f);
	ASSERT_EQ(elk_device_point_at(dev, 2, &back), true);
	ASSERT_EQ(back.kind, ELK_POINT_RAMP);
	ASSERT_EQ(back.range.as_s16.start, 0);
	ASSERT_EQ(ts_get_number(dev, ELK_HOLDING, 0, &out), ELK_OK);
	ASSERT_EQ(out, 37.0);

	/* A plain type is not a flagged one: the register codecs refuse the flag. */
	elk_value_t	decoded = { 0 };

	ASSERT_EQ(elk_registers_to_value(regs, 1, ELK_TYPE_U16 | ELK_RANGED, ELK_WORDS_HIGH_FIRST, ELK_BYTES_BIG, &decoded),
		  ELK_ERR_INVALID);

	/* What the build refuses. */
	elk_point_t	bad = u;

	bad.id.modbus.address = 10;
	bad.range.as_u16 = (__typeof__(bad.range.as_u16)){ .min = 50, .max = 40, .start = 45 };
	ASSERT_EQ(elk_device_add_point(dev, &bad), ELK_ERR_INVALID);
	ASSERT_EQ(strstr(elk_last_error(ts_ctx), "min <= max") != NULL);
	bad.range.as_u16 = (__typeof__(bad.range.as_u16)){ .min = 10, .max = 90, .start = 91 };
	ASSERT_EQ(elk_device_add_point(dev, &bad), ELK_ERR_INVALID);
	ASSERT_EQ(strstr(elk_last_error(ts_ctx), "start value is outside the range") != NULL);
	bad = r;
	bad.id.modbus.address = 10;
	bad.ramp.to = 11;
	ASSERT_EQ(elk_device_add_point(dev, &bad), ELK_ERR_INVALID);
	ASSERT_EQ(strstr(elk_last_error(ts_ctx), "ramp from and to") != NULL);
	bad = (elk_point_t){ .id.modbus = { .space = ELK_HOLDING, .address = 10 }, .type = ELK_TYPE_U16 | ELK_RANGED,
			     .kind = ELK_POINT_SINE, .sine = { .offset = 50, .amplitude = 45, .period_ms = 1000 },
			     .range.as_u16 = { .min = 10, .max = 90 } };
	ASSERT_EQ(elk_device_add_point(dev, &bad), ELK_ERR_INVALID);
	ASSERT_EQ(strstr(elk_last_error(ts_ctx), "sine offset +- amplitude") != NULL);
	bad.sine.amplitude = 40;
	ASSERT_EQ(elk_device_add_point(dev, &bad), ELK_OK);
	bad = (elk_point_t){ .id.modbus = { .space = ELK_HOLDING, .address = 11 }, .type = ELK_TYPE_U16 | ELK_RANGED,
			     .kind = ELK_POINT_LAG, .lag = { .target = 95, .tau_ms = 1000 },
			     .range.as_u16 = { .min = 10, .max = 90 } };
	ASSERT_EQ(elk_device_add_point(dev, &bad), ELK_ERR_INVALID);
	ASSERT_EQ(strstr(elk_last_error(ts_ctx), "lag goal") != NULL);
	bad.lag.target  = 50;
	bad.lag.has_initial = true;
	bad.lag.initial = 5;
	ASSERT_EQ(elk_device_add_point(dev, &bad), ELK_ERR_INVALID);
	ASSERT_EQ(strstr(elk_last_error(ts_ctx), "lag initial") != NULL);
	bad = (elk_point_t){ .id.modbus = { .space = ELK_COIL, .address = 0 }, .type = ELK_TYPE_BOOL | ELK_RANGED };
	ASSERT_EQ(elk_device_add_point(dev, &bad), ELK_ERR_INVALID);
	bad = (elk_point_t){ .id.modbus = { .space = ELK_HOLDING, .address = 12 }, .type = (elk_value_type_t)0x200 };
	ASSERT_EQ(elk_device_add_point(dev, &bad), ELK_ERR_INVALID);
}

TEST(ApiHostWritesAndTheModelStayInsideARange)
{
	elk_device_t*	dev = NULL;
	elk_point_t	level = { .id.modbus = { .space = ELK_HOLDING, .address = 0 }, .name = "level",
				  .type = ELK_TYPE_U16 | ELK_RANGED, .readable = true,
				  .range.as_u16 = { .min = 10, .max = 90, .start = 37 } };
	elk_point_t	noisy = { .id.modbus = { .space = ELK_HOLDING, .address = 2 }, .type = ELK_TYPE_U16 | ELK_RANGED,
				  .kind = ELK_POINT_RAMP, .ramp = { .from = 20, .to = 80, .step = 1, .every_ms = 10 },
				  .noise = { .amplitude = 60, .every_ms = 1 },
				  .range.as_u16 = { .min = 10, .max = 90 } };
	uint16_t	regs[1];
	double		value = 0;

	ASSERT_EQ(elk_add_device(ts_ctx, &(elk_protocol_ids_t){ .modbus = { .address = 1 } }, "dev", &dev), ELK_OK);
	ASSERT_EQ(elk_device_add_point(dev, &level), ELK_OK);
	ASSERT_EQ(elk_device_add_point(dev, &noisy), ELK_OK);

	regs[0] = 95;
	ASSERT_EQ(elk_device_write(dev, ELK_HOLDING, 0, 1, regs), ELK_ERR_INVALID);
	ASSERT_EQ(strstr(elk_last_error(ts_ctx), "outside its range") != NULL);
	ASSERT_EQ(ts_set_number(dev, ELK_HOLDING, 0, 9), ELK_ERR_INVALID);
	ASSERT_EQ(strstr(elk_last_error(ts_ctx), "outside the range") != NULL);
	ASSERT_EQ(ts_set_point_number(dev, "level", 91), ELK_ERR_INVALID);
	ASSERT_EQ(ts_get_number(dev, ELK_HOLDING, 0, &value), ELK_OK);
	ASSERT_EQ(value, 37.0);
	regs[0] = 90;
	ASSERT_EQ(elk_device_write(dev, ELK_HOLDING, 0, 1, regs), ELK_OK);
	ASSERT_EQ(ts_set_number(dev, ELK_HOLDING, 0, 10), ELK_OK);
	ASSERT_EQ(ts_set_point_number(dev, "level", 55), ELK_OK);

	/* A ramp with noise much wider than its range saturates at the limits instead of leaving them. */
	for (int i = 0; i < 50; i++)
	{
		ASSERT_EQ(elk_device_read(dev, ELK_HOLDING, 2, 1, regs), ELK_OK);
		ASSERT(regs[0] >= 10 && regs[0] <= 90);
		usleep(3000);
	}
}

TEST(ApiRemovedDevicesAreReusedAndStartClean)
{
	elk_device_t*	dev = NULL;
	elk_point_t	p   = { .id.modbus.space = ELK_HOLDING, .id.modbus.address = 7, .type = ELK_TYPE_U16,
				.readable = true, .name = "tank-level" };
	elk_device_info_t info;
	uint16_t	word = 0;

	/* A device is megabytes of tables, so the removed one is taken again instead of a new one. */
	for (int i = 0; i < 200; i++)
	{
		elk_device_t*	before = dev;

		ASSERT_EQ(elk_add_device(ts_ctx, &(elk_protocol_ids_t){ .modbus = { .address = 5 } }, "again", &dev), ELK_OK);
		ASSERT_EQ(i == 0 || dev == before);
		ASSERT_EQ(elk_device_info(dev, &info));
		ASSERT_EQ(info.point_count[ELK_HOLDING], 0);
		ASSERT_EQ(elk_device_read(dev, ELK_HOLDING, 7, 1, &word), ELK_ERR_INVALID);	/* nothing of the last one */
		ASSERT_EQ(elk_device_add_point(dev, &p), ELK_OK);
		ASSERT_EQ(ts_set_number(dev, ELK_HOLDING, 7, 321), ELK_OK);
		ASSERT_EQ(elk_remove_device(dev), ELK_OK);
	}
	ASSERT_EQ(elk_device_count(ts_ctx), 0);
}

TEST(ApiRemoveRemoteKeepsTheOthersAndRefusesWhileADeviceUsesIt)
{
	elk_device_t*		gateway = NULL;
	elk_client_options_t	co      = elk_client_options_defaults();
	elk_remote_info_t	info;
	elk_device_info_t	dinfo;

	co.port = 1;
	ASSERT_EQ(elk_context_add_remote(ts_ctx, "one", &co, 1), ELK_OK);
	ASSERT_EQ(elk_context_add_remote(ts_ctx, "two", &co, 1), ELK_OK);
	ASSERT_EQ(elk_context_add_remote(ts_ctx, "three", &co, 1), ELK_OK);
	ASSERT_EQ(elk_add_device(ts_ctx, &(elk_protocol_ids_t){ .modbus = { .address = 1 } }, "gw", &gateway), ELK_OK);
	ASSERT_EQ(elk_device_set_gateway(gateway, "two", 0), ELK_OK);

	ASSERT_EQ(elk_remove_remote(ts_ctx, "two"), ELK_ERR_INVALID);
	ASSERT_EQ(strstr(elk_last_error(ts_ctx), "remote 'two' is used by device 'gw'") != NULL);
	ASSERT_EQ(elk_remove_remote(ts_ctx, "nope"), ELK_ERR_INVALID);
	ASSERT_EQ(elk_remove_remote(ts_ctx, NULL), ELK_ERR_INVALID);
	ASSERT_EQ(elk_remove_remote(NULL, "one"), ELK_ERR_INVALID);

	ASSERT_EQ(elk_remove_remote(ts_ctx, "one"), ELK_OK);
	ASSERT_EQ(elk_remote_count(ts_ctx), 2);
	ASSERT_EQ(elk_remote_info(ts_ctx, "one", &info), ELK_ERR_INVALID);
	ASSERT_EQ(elk_remote_info_at(ts_ctx, 0, &info), ELK_OK);
	ASSERT_EQ(info.name, "two");
	ASSERT_EQ(elk_remote_info_at(ts_ctx, 1, &info), ELK_OK);
	ASSERT_EQ(info.name, "three");
	ASSERT_EQ(elk_remote_info_at(ts_ctx, 2, &info), ELK_ERR_INVALID);
	/* The gateway still names its own remote: the others do not move into the freed place. */
	ASSERT_EQ(elk_remove_remote(ts_ctx, "three"), ELK_OK);
	ASSERT_EQ(elk_device_info(gateway, &dinfo));
	ASSERT_EQ(dinfo.gateway, "two");

	ASSERT_EQ(elk_remove_device(gateway), ELK_OK);
	ASSERT_EQ(elk_remove_remote(ts_ctx, "two"), ELK_OK);
	ASSERT_EQ(elk_remote_count(ts_ctx), 0);
	/* Adding and removing again and again does not run out of places. */
	for (int i = 0; i < 3 * ELK_MAX_REMOTES; i++)
	{
		ASSERT_EQ(elk_context_add_remote(ts_ctx, "again", &co, 1), ELK_OK);
		ASSERT_EQ(elk_remove_remote(ts_ctx, "again"), ELK_OK);
	}
	ASSERT_EQ(elk_remote_count(ts_ctx), 0);
}

TEST(ApiFailuresSetOutToNullAndKeepText)
{
	elk_device_t*	dev    = (elk_device_t*)1;
	elk_endpoint_t*	endpoint = (elk_endpoint_t*)1;
	elk_endpoint_options_t	o      = elk_endpoint_options_defaults();
	uint16_t		words[1];

	ASSERT_EQ(elk_add_device(ts_ctx, &(elk_protocol_ids_t){ .modbus = { .address = 1 } }, "this name is much too long for a device, it has more than 63 bytes", &dev),
		  ELK_ERR_INVALID);
	ASSERT_EQ(dev == NULL && strstr(elk_last_error(ts_ctx), "must be 1 to 63") != NULL);
	o.id = "ep";
	ASSERT_EQ(elk_endpoint_create(ts_ctx, &o, &endpoint), ELK_ERR_INVALID);	/* no devices */
	ASSERT_EQ(endpoint == NULL && strstr(elk_last_error(ts_ctx), "no devices") != NULL);
	ASSERT_EQ(elk_endpoint_create_from_config(ts_ctx, &endpoint) != ELK_OK && endpoint == NULL);
	ASSERT_EQ(elk_add_device(ts_ctx, &(elk_protocol_ids_t){ .modbus = { .address = 1 } }, "ok", &dev) == ELK_OK && dev != NULL);
	ASSERT_EQ(elk_device_read(dev, ELK_HOLDING, 0, 1, words), ELK_ERR_INVALID);
	ASSERT_EQ(strstr(elk_last_error(ts_ctx), "undefined") != NULL);
}

TEST(ApiEndpointCheckValidatesFaultsAsCreateDoes)
{
	static const elk_fault_t	error = { .percent = 100 };
	static const elk_fault_t	delay = { .percent = 100, .delay_ms = 10 };
	static const elk_fault_t	no_delay = { .percent = 100 };
	static const elk_fault_t	disconnect = { .percent = 100 };
	const struct
	{
		elk_fault_kind_t	kind;
		const elk_fault_t*	fault;
		elk_transport_t		transport;
		const char*		message;
	} cases[] = {
		{ ELK_FAULT_ERROR, &error, ELK_TRANSPORT_TCP, "faults[error]: an endpoint fault is one of" },
		{ ELK_FAULT_DELAY, &no_delay, ELK_TRANSPORT_TCP, "faults[delay]: delay_ms must be" },
		{ ELK_FAULT_DISCONNECT, &disconnect, ELK_TRANSPORT_UDP, "faults[disconnect]: disconnect is not valid" },
		{ ELK_FAULT_DELAY, &delay, ELK_TRANSPORT_TCP, NULL },
		{ ELK_FAULT_DISCONNECT, &disconnect, ELK_TRANSPORT_TCP, NULL },
	};
	elk_device_t*	dev;

	ASSERT_EQ(ts_ctx != NULL);
	elk_add_device(ts_ctx, &(elk_protocol_ids_t){ .modbus = { .address = 1 } }, "chk", &dev);
	ASSERT_EQ(dev != NULL && elk_device_add_endpoint(dev, "ep") == ELK_OK);
	for (u32 i = 0; i < ARRAY_COUNT(cases); i++)
	{
		const elk_fault_t*	faults[ELK_FAULT_KIND_COUNT] = { NULL };
		elk_endpoint_options_t	o = elk_endpoint_options_defaults();
		elk_endpoint_t*		endpoint = NULL;
		elk_result_t		expected = cases[i].message ? ELK_ERR_INVALID : ELK_OK;

		faults[cases[i].kind] = cases[i].fault;
		o.id		= "ep";
		o.transport	= cases[i].transport;
		o.port		= 0;
		o.faults	= faults;
		ASSERT_EQ(elk_endpoint_check(ts_ctx, &o), expected);
		if (cases[i].message)
			ASSERT_MSG(strstr(elk_last_error(ts_ctx), cases[i].message), "check: %s", elk_last_error(ts_ctx));
		ASSERT_EQ(elk_endpoint_create(ts_ctx, &o, &endpoint), expected);
		if (cases[i].message)
			ASSERT_MSG(strstr(elk_last_error(ts_ctx), cases[i].message), "create: %s", elk_last_error(ts_ctx));
		else
			elk_remove_endpoint(endpoint);
	}
}

TEST(ApiServerCheckValidatesWithoutOpeningAnything)
{
	elk_device_t* dev;
	elk_point_t	p = holding(0, 1);
	elk_endpoint_options_t o = elk_endpoint_options_defaults();
	elk_endpoint_t* endpoint;

	ASSERT_EQ(ts_ctx != NULL);
	o.id = "ep";
	ASSERT_EQ(elk_endpoint_check(ts_ctx, &o) != ELK_OK && strstr(elk_last_error(ts_ctx), "no devices"));
	ASSERT_EQ(elk_endpoint_create(ts_ctx, &o, &(elk_endpoint_t*){ NULL }), ELK_ERR_INVALID);
	elk_add_device(ts_ctx, &(elk_protocol_ids_t){ .modbus = { .address = 1 } }, "chk", &dev);
	ASSERT_EQ(dev != NULL && elk_device_add_point(dev, &p) == ELK_OK);
	ASSERT_EQ(elk_device_add_endpoint(dev, "ep"), ELK_OK);
	ASSERT_EQ(elk_device_add_endpoint(dev, "busy"), ELK_OK);

	/* A port that is already in use passes the check, but not the create. */
	o.port = ts_free_port();
	ASSERT_EQ(elk_endpoint_check(ts_ctx, &o), ELK_OK);
	elk_endpoint_create(ts_ctx, &o, &endpoint);
	ASSERT_EQ(endpoint != NULL);
	o.id = "busy";		/* a fresh id: the port itself is in use */
	ASSERT_EQ(elk_endpoint_check(ts_ctx, &o), ELK_OK);
	ASSERT_EQ(elk_endpoint_create(ts_ctx, &o, &(elk_endpoint_t*){ NULL }), ELK_ERR_LISTEN);

	/* A missing serial device passes the check (nothing is opened) and fails on create. */
	o = elk_endpoint_options_defaults();
	o.id = "busy";
	o.transport = ELK_TRANSPORT_RTU_DEVICE;
	o.path = "/nonexistent/ttyELK";
	ASSERT_EQ(elk_endpoint_check(ts_ctx, &o), ELK_OK);
	ASSERT_EQ(elk_endpoint_create(ts_ctx, &o, &(elk_endpoint_t*){ NULL }) == ELK_ERR_SERIAL && strstr(elk_last_error(ts_ctx), "serial") != NULL);
	o.path = NULL;
	ASSERT_EQ(elk_endpoint_check(ts_ctx, &o) != ELK_OK && strstr(elk_last_error(ts_ctx), "path"));
	ASSERT_EQ(elk_endpoint_create(ts_ctx, &o, &(elk_endpoint_t*){ NULL }), ELK_ERR_INVALID);
	o = elk_endpoint_options_defaults();
	o.id = "busy";
	o.stop_bits = 3;
	ASSERT_EQ(elk_endpoint_check(ts_ctx, &o) != ELK_OK && strstr(elk_last_error(ts_ctx), "serial line"));
	o = elk_endpoint_options_defaults();
	o.id = "busy";
	o.address = "01234567890123456789012345678901234567890123456789012345678901234567890123456789"
			 "01234567890123456789012345678901234567890123456789";
	ASSERT_EQ(elk_endpoint_check(ts_ctx, &o) != ELK_OK && strstr(elk_last_error(ts_ctx), "too long"));
	o = elk_endpoint_options_defaults();
	o.id = "busy";
	o.transport = (elk_transport_t)99;
	ASSERT_EQ(elk_endpoint_check(ts_ctx, &o) != ELK_OK && elk_last_error(ts_ctx)[0]);

	/* TLS files are loaded for the check (unreadable here, or a build without TLS). */
	o = elk_endpoint_options_defaults();
	o.id = "busy";
	o.tls_enabled = true;
	o.tls_certificate = "/nonexistent/cert.pem";
	o.tls_private_key = "/nonexistent/key.pem";
	ASSERT_EQ(elk_endpoint_check(ts_ctx, &o) != ELK_OK && elk_last_error(ts_ctx)[0]);
	ASSERT_EQ(elk_endpoint_check(ts_ctx, &o) != ELK_OK);
	ASSERT_EQ(elk_endpoint_create(ts_ctx, &o, &(elk_endpoint_t*){ NULL }), ELK_ERR_LISTEN);
#if WITH_TLS
	o.tls_certificate = "tests/tls/server.pem";
	o.tls_private_key = "tests/tls/server.key";
	o.tls_ca_certificate = "tests/tls/ca.pem";
	ASSERT_EQ(elk_endpoint_check(ts_ctx, &o), ELK_OK);
	o.tls_ca_certificate = NULL;	/* client certificates are required by default */
	ASSERT_EQ(elk_endpoint_check(ts_ctx, &o) != ELK_OK && strstr(elk_last_error(ts_ctx), "CA"));
	o.tls_require_client_certificate = false;
	ASSERT_EQ(elk_endpoint_check(ts_ctx, &o), ELK_OK);
#endif
}

#if WITH_CONFIG
static bool
write_config(char* path, const char* text)
{
	int fd = mkstemp(path);
	bool ok = fd >= 0 && write(fd, text, strlen(text)) == (ssize_t)strlen(text);

	if (fd >= 0)
		close(fd);
	ts_defer_remove(path);	/* the file lives until the calling test ends */
	return ok;
}

TEST(ApiConfigServerOptionsRoundTrip)
{
	char		path[] = "/tmp/elk-api-XXXXXX";
	elk_t*	ctx = NULL;
	elk_create(&ctx);
	DEFER(ts_defer_destroy, &ctx);
	elk_endpoint_options_t o;

	ASSERT_EQ(ctx != NULL && elk_config_endpoint_options(ctx, &o) != ELK_OK);	/* nothing loaded */
	ASSERT_EQ(write_config(path,
		"(endpoint \"ep\" (transport rtu-device) (path \"/dev/ttyUSB9\") (baud 19200)\n        (parity even) (stop-bits 2) (strict-t15 on) (broadcast-execute on)\n        (seed 42))\n(device \"dev-1\" (id (modbus 1)) (endpoints \"ep\") (point \"holding-0\" (id (modbus (holding 0))) readable writable))\n"));
	ASSERT_EQ(elk_load_config(ctx, path), ELK_OK);
	ASSERT_EQ(elk_config_endpoint_options(ctx, &o), ELK_OK);
	ASSERT_EQ(o.transport == ELK_TRANSPORT_RTU_DEVICE && strcmp(o.path, "/dev/ttyUSB9") == 0);
	ASSERT_EQ(o.baud == 19200 && o.frame_gap_ms == 0 && o.seed == 42);
	ASSERT_EQ(o.data_bits == 8 && o.parity == ELK_PARITY_EVEN && o.stop_bits == 2);
	ASSERT_EQ(o.strict_t15 && o.broadcast_execute && !o.tls_enabled && o.fd == -1);

	ts_defer_destroy(&ctx);	/* the DEFER above destroys the last one */
	elk_create(&ctx);
	strcpy(path, "/tmp/elk-api-XXXXXX");
	ASSERT_EQ(write_config(path,
		"(endpoint \"ep\" (transport ascii-device) (path \"/dev/ttyUSB8\") (data-bits 7) (parity even))\n(device \"dev-1\" (id (modbus 1)) (endpoints \"ep\") (point \"holding-0\" (id (modbus (holding 0))) readable writable))\n"));
	ASSERT_EQ(elk_load_config(ctx, path), ELK_OK);
	ASSERT_EQ(elk_config_endpoint_options(ctx, &o), ELK_OK);
	ASSERT_EQ(o.transport == ELK_TRANSPORT_ASCII_DEVICE && o.data_bits == 7 && o.stop_bits == 1);

	ts_defer_destroy(&ctx);	/* the DEFER above destroys the last one */
	elk_create(&ctx);
	strcpy(path, "/tmp/elk-api-XXXXXX");
	ASSERT_EQ(write_config(path,
		"(endpoint \"ep\" (transport ascii-tcp) (port 4321) (address \"0.0.0.0\") (idle-timeout-ms 1500))\n(device \"dev-1\" (id (modbus 1)) (endpoints \"ep\") (point \"holding-0\" (id (modbus (holding 0))) readable writable))\n"));
	ASSERT_EQ(elk_load_config(ctx, path), ELK_OK);
	ASSERT_EQ(elk_config_endpoint_options(ctx, &o), ELK_OK);
	ASSERT_EQ(o.transport == ELK_TRANSPORT_ASCII_TCP && o.port == 4321 && o.idle_timeout_ms == 1500);
	ASSERT_EQ(strcmp(o.address, "0.0.0.0") == 0 && o.path == NULL);
	ASSERT_EQ(elk_endpoint_check(ctx, &o), ELK_OK);

#if WITH_TLS
	ts_defer_destroy(&ctx);	/* the DEFER above destroys the last one */
	elk_create(&ctx);
	strcpy(path, "/tmp/elk-api-XXXXXX");
	ASSERT_EQ(write_config(path,
		"(endpoint \"ep\" (transport tcp) (port 4802) (tls (certificate \"tests/tls/server.pem\")\n  (private-key \"tests/tls/server.key\") (ca-certificate \"tests/tls/ca.pem\")\n  (handshake-timeout-ms 777) (min-version tls1.3)))\n(device \"dev-1\" (id (modbus 1)) (endpoints \"ep\") (point \"holding-0\" (id (modbus (holding 0))) readable writable))\n"));
	ASSERT_EQ(elk_load_config(ctx, path), ELK_OK);
	ASSERT_EQ(elk_config_endpoint_options(ctx, &o), ELK_OK);
	ASSERT_EQ(o.transport == ELK_TRANSPORT_TCP && o.port == 4802 && o.tls_enabled);
	ASSERT_EQ(o.tls_certificate, "tests/tls/server.pem");
	ASSERT_EQ(o.tls_private_key, "tests/tls/server.key");
	ASSERT_EQ(o.tls_ca_certificate, "tests/tls/ca.pem");
	ASSERT_EQ(o.tls_handshake_timeout_ms == 777 && o.tls_require_client_certificate);
	ASSERT_EQ(o.tls_min_version == ELK_TLS_1_3 && o.tls_ciphers_1_2 == NULL);
	ASSERT_EQ(elk_endpoint_check(ctx, &o), ELK_OK);

	/* Without a CA and without required client certificates TLS still works. */
	ts_defer_destroy(&ctx);	/* the DEFER above destroys the last one */
	elk_create(&ctx);
	strcpy(path, "/tmp/elk-api-XXXXXX");
	ASSERT_EQ(write_config(path,
		"(endpoint \"ep\" (transport tcp) (tls (certificate \"tests/tls/server.pem\")\n  (private-key \"tests/tls/server.key\") (require-client-certificate off)))\n(device \"dev-1\" (id (modbus 1)) (endpoints \"ep\") (point \"holding-0\" (id (modbus (holding 0))) readable writable))\n"));
	ASSERT_EQ(elk_load_config(ctx, path), ELK_OK);
	ASSERT_EQ(elk_config_endpoint_options(ctx, &o) == ELK_OK && o.tls_ca_certificate == NULL);
	ASSERT_EQ(elk_endpoint_check(ctx, &o), ELK_OK);
#endif
}

TEST(ApiEnumeratesDevicesAndDescribesThem)
{
	char		path[] = "/tmp/elk-api-XXXXXX";
	elk_device_info_t info;
	elk_point_t	p = holding(0, 1);

	ASSERT_EQ(elk_device_count(ts_ctx) == 0 && elk_device_at(ts_ctx, 0) == NULL);
	ASSERT_EQ(write_config(path,
		"(device \"meter\" (id (modbus 3)) (point \"coil-0\" (id (modbus (coil 0))) readable writable (static 1)) (point \"coil-1\" (id (modbus (coil 1))) readable writable (static 0)) (point \"discrete-5\" (id (modbus (discrete 5))) readable (static 1)) (point \"input-0\" (id (modbus (input 0))) readable (static 1)) (point \"holding-0\" (id (modbus (holding 0))) readable writable (static 2)) (point \"holding-1\" (id (modbus (holding 1))) readable writable (static 3)) (point \"holding-2\" (id (modbus (holding 2))) readable writable (static 4)) (fault (kind delay) (percent 25) (delay-ms 40)) (fault (kind error) (code 6) (percent 10)) (fault (kind drop) (schedule (step (after-ms 100) (count 2)))) (fault (kind sensor-disconnect) (percent 100)))\n(device \"dev-9\" (id (modbus 9)) (point \"holding-0\" (id (modbus (holding 0))) readable writable) (point \"input-0\" (id (modbus (input 0))) readable (sine (offset 5) (amplitude 1) (period-ms 1000))))\n"));
	ASSERT_EQ(elk_load_config(ts_ctx, path), ELK_OK);
	{
		elk_device_t* extra = NULL;
		elk_add_device(ts_ctx, &(elk_protocol_ids_t){ .modbus = { .address = 11 } }, "code", &extra);

		ASSERT_EQ(extra != NULL && elk_device_add_point(extra, &p) == ELK_OK);
	}
	ASSERT_EQ(elk_device_count(ts_ctx), 3);
	ASSERT_EQ(elk_device_at(ts_ctx, 3), NULL);
	ASSERT_EQ(elk_device_at(ts_ctx, 0), elk_find_device(ts_ctx, 3));
	ASSERT_EQ(elk_device_at(ts_ctx, 2), elk_find_device(ts_ctx, 11));

	ASSERT_EQ(elk_device_info(elk_device_at(ts_ctx, 0), &info));
	ASSERT_EQ(strcmp(info.name, "meter") == 0 && info.unit_id == 3);
	ASSERT_EQ(info.point_count[ELK_COIL] == 2 && info.point_count[ELK_DISCRETE] == 1);
	ASSERT_EQ(info.point_count[ELK_INPUT] == 1 && info.point_count[ELK_HOLDING] == 3);
	ASSERT_EQ(info.faults[ELK_FAULT_DELAY].present && !info.faults[ELK_FAULT_DELAY].scheduled);
	ASSERT_EQ(info.faults[ELK_FAULT_DELAY].percent == 25 && info.faults[ELK_FAULT_DELAY].delay_ms == 40);
	ASSERT_EQ(info.faults[ELK_FAULT_ERROR].present && info.faults[ELK_FAULT_ERROR].percent == 10);
	ASSERT_EQ(info.faults[ELK_FAULT_ERROR].code, 6);
	ASSERT_EQ(info.faults[ELK_FAULT_DROP].present && info.faults[ELK_FAULT_DROP].scheduled);
	ASSERT_EQ(info.faults[ELK_FAULT_SENSOR_DISCONNECT].present);
	ASSERT_EQ(!info.faults[ELK_FAULT_CORRUPT].present && !info.faults[ELK_FAULT_DISCONNECT].present);
	ASSERT_EQ(!info.faults[ELK_FAULT_RESTART].present);

	ASSERT_EQ(elk_device_info(elk_device_at(ts_ctx, 2), &info));
	ASSERT_EQ(strcmp(info.name, "code") == 0 && info.point_count[ELK_HOLDING] == 1);
	ASSERT_EQ(!info.faults[ELK_FAULT_DELAY].present && !elk_device_info(NULL, &info));
	{
		elk_point_t pt;
		uint32_t       n = 0;

		/* 7 points in definition order (two coils, discrete, input, three holding), then the end. */
		while (elk_device_point_at(elk_device_at(ts_ctx, 0), n, &pt))
			n++;
		ASSERT_EQ(n, 7);
		ASSERT_EQ(elk_device_point_at(elk_device_at(ts_ctx, 0), 0, &pt));
		ASSERT_EQ(pt.id.modbus.space == ELK_COIL && pt.id.modbus.address == 0 && pt.type == ELK_TYPE_BOOL);
		ASSERT_EQ(elk_device_point_at(elk_device_at(ts_ctx, 0), 6, &pt));
		ASSERT_EQ(pt.id.modbus.space == ELK_HOLDING && pt.id.modbus.address == 2 && pt.type == ELK_TYPE_U16 &&
			  pt.kind == ELK_POINT_STATIC);
		ASSERT_EQ(elk_device_point_at(elk_device_at(ts_ctx, 1), 1, &pt));
		ASSERT_EQ(pt.id.modbus.space == ELK_INPUT && pt.kind == ELK_POINT_SINE);
		ASSERT_EQ(!elk_device_point_at(NULL, 0, &pt) &&
			  !elk_device_point_at(elk_device_at(ts_ctx, 0), 0, NULL));
	}
}

TEST(ApiLoadConfigRejectsSecondAnyUnitDevice)
{
	char		path[] = "/tmp/elk-api-XXXXXX";
	elk_device_t* a = NULL;
	elk_add_device(ts_ctx, &(elk_protocol_ids_t){ .modbus = { .address = 1 } }, "a", &a);

	ASSERT_EQ(write_config(path, "(endpoint \"ep\" (port 1601))\n(device \"b\" (id (modbus 2)) (any-unit on) (endpoints \"ep\") (point \"holding-0\" (id (modbus (holding 0))) readable writable))\n"));
	ASSERT_EQ(a != NULL && elk_device_set_any_unit(a, true) == ELK_OK);
	ASSERT_EQ(elk_device_add_endpoint(a, "ep"), ELK_OK);
	ASSERT_EQ(elk_load_config(ts_ctx, path) != ELK_OK);
	ASSERT_EQ(strstr(elk_last_error(ts_ctx), "both set any-unit") != NULL && elk_device_count(ts_ctx) == 1);
	ASSERT_EQ(elk_device_set_any_unit(a, false), ELK_OK);
	ASSERT_EQ(elk_load_config(ts_ctx, path), ELK_OK);
	ASSERT_EQ(elk_device_set_any_unit(a, true) != ELK_OK);
}
#else
TEST(ApiConfigOptionsAreUnavailableWithoutConfigSupport)
{
	elk_endpoint_options_t o;

	ASSERT_EQ(ts_ctx != NULL && elk_config_endpoint_options(ts_ctx, &o) != ELK_OK);
}
#endif

TEST(ApiDeviceValuesAreTaggedByTheTypeOfThePoint)
{
	elk_device_t*	dev;
	elk_value_t	value = { 0 };
	char		text[16] = { 0 };

	ASSERT_EQ(ts_ctx != NULL);
	elk_add_device(ts_ctx, &(elk_protocol_ids_t){ .modbus = { .address = 1 } }, NULL, &dev);
	ASSERT_EQ(dev != NULL);
	ASSERT_EQ(elk_device_add_point(dev, &(elk_point_t){ .id.modbus = { ELK_COIL, 0 }, .type = ELK_TYPE_BOOL,
							    .readable = true }), ELK_OK);
	ASSERT_EQ(elk_device_add_point(dev, &(elk_point_t){ .id.modbus = { ELK_HOLDING, 0 }, .type = ELK_TYPE_U32,
							    .readable = true }), ELK_OK);
	ASSERT_EQ(elk_device_add_point(dev, &(elk_point_t){ .id.modbus = { ELK_HOLDING, 2 }, .type = ELK_TYPE_S16,
							    .readable = true }), ELK_OK);
	ASSERT_EQ(elk_device_add_point(dev, &(elk_point_t){ .id.modbus = { ELK_HOLDING, 3 }, .type = ELK_TYPE_F32,
							    .readable = true }), ELK_OK);
	ASSERT_EQ(elk_device_add_point(dev, &(elk_point_t){ .id.modbus = { ELK_HOLDING, 5 }, .type = ELK_TYPE_STRING,
							    .length = 2, .text = "AB", .readable = true }), ELK_OK);

	/* A bit takes a bool or any number (nonzero is on) and reads back as a bool. */
	ASSERT_EQ(elk_device_set_value(dev, ELK_COIL, 0, &ELK_BOOL(true)), ELK_OK);
	ASSERT_EQ(elk_device_get_value(dev, ELK_COIL, 0, &value), ELK_OK);
	ASSERT_EQ(value.type, ELK_TYPE_BOOL);
	ASSERT_EQ(value.value.as_bool, true);
	ASSERT_EQ(elk_device_set_value(dev, ELK_COIL, 0, &ELK_U16(0)), ELK_OK);
	ASSERT_EQ(elk_device_get_value(dev, ELK_COIL, 0, &value), ELK_OK);
	ASSERT_EQ(value.value.as_bool, false);

	/* A point reads back in its own type, whatever type was written. */
	ASSERT_EQ(elk_device_set_value(dev, ELK_HOLDING, 0, &ELK_F64(4000000000.0)), ELK_OK);
	ASSERT_EQ(elk_device_get_value(dev, ELK_HOLDING, 0, &value), ELK_OK);
	ASSERT_EQ(value.type, ELK_TYPE_U32);
	ASSERT_EQ(value.value.as_u32, 4000000000u);
	ASSERT_EQ(elk_device_set_value(dev, ELK_HOLDING, 2, &ELK_S64(-12)), ELK_OK);
	ASSERT_EQ(elk_device_get_value(dev, ELK_HOLDING, 2, &value), ELK_OK);
	ASSERT_EQ(value.type, ELK_TYPE_S16);
	ASSERT_EQ(value.value.as_s16, -12);
	ASSERT_EQ(elk_device_set_value(dev, ELK_HOLDING, 3, &ELK_F32(1.5f)), ELK_OK);
	ASSERT_EQ(elk_device_get_value(dev, ELK_HOLDING, 3, &value), ELK_OK);
	ASSERT_EQ(value.type, ELK_TYPE_F32);
	ASSERT_EQ(value.value.as_f32, 1.5f);

	/* A string point takes and gives text, and only text. */
	value = (elk_value_t){ .type = ELK_TYPE_STRING, .text = text, .text_size = sizeof(text) };
	ASSERT_EQ(elk_device_get_value(dev, ELK_HOLDING, 5, &value), ELK_OK);
	ASSERT_EQ(text, "AB");
	ASSERT_EQ(elk_device_set_value(dev, ELK_HOLDING, 5, &ELK_TEXT("XY")), ELK_OK);
	ASSERT_EQ(elk_device_get_value(dev, ELK_HOLDING, 5, &value), ELK_OK);
	ASSERT_EQ(text, "XY");
	ASSERT_EQ(elk_device_set_value(dev, ELK_HOLDING, 5, &ELK_TEXT("TOO LONG")), ELK_ERR_INVALID);
	ASSERT_EQ(elk_device_set_value(dev, ELK_HOLDING, 5, &ELK_U16(1)), ELK_ERR_INVALID);
	ASSERT_EQ(elk_device_set_value(dev, ELK_HOLDING, 3, &ELK_TEXT("1")), ELK_ERR_INVALID);
	value.text_size = 2;
	ASSERT_EQ(elk_device_get_value(dev, ELK_HOLDING, 5, &value), ELK_ERR_INVALID);

	/* Integers above 2^53 are refused, not rounded. */
	ASSERT_EQ(elk_device_set_value(dev, ELK_HOLDING, 0, &ELK_U64(9007199254740993ull)), ELK_ERR_INVALID);
	ASSERT_EQ(elk_device_set_value(dev, ELK_HOLDING, 0, &ELK_S64(-9007199254740993ll)), ELK_ERR_INVALID);
	ASSERT_EQ(elk_device_set_value(dev, ELK_HOLDING, 0, NULL), ELK_ERR_INVALID);
}

TEST(ApiSixtyFourBitByteOrderAndStringPoints)
{
	elk_device_t* dev;
	elk_point_t	p;
	uint16_t	w[4] = { 0 };
	double		v = 0;
	char		text[16];

	ASSERT_EQ(ts_ctx != NULL);
	elk_add_device(ts_ctx, &(elk_protocol_ids_t){ .modbus = { .address = 1 } }, NULL, &dev);
	ASSERT_EQ(dev != NULL);

	p = (elk_point_t){ .id.modbus.space = ELK_HOLDING, .id.modbus.address = 0, .type = ELK_TYPE_U64,
			      .value.as_u64 = 4294967296ull, .byte_order = ELK_BYTES_LITTLE, .readable = true };
	ASSERT_EQ(elk_device_add_point(dev, &p), ELK_OK);
	ASSERT_EQ(elk_device_read(dev, ELK_HOLDING, 0, 4, w), ELK_OK);
	ASSERT_EQ(w[0] == 0 && w[1] == 0x0100 && w[2] == 0 && w[3] == 0);
	ASSERT_EQ(ts_get_number(dev, ELK_HOLDING, 0, &v) == ELK_OK && v == 4294967296.0);
	p = (elk_point_t){ .id.modbus.space = ELK_HOLDING, .id.modbus.address = 4, .type = ELK_TYPE_F64,
			      .value.as_f64 = -2.5, .word_order = ELK_WORDS_LOW_FIRST, .readable = true };
	ASSERT_EQ(elk_device_add_point(dev, &p), ELK_OK);
	ASSERT_EQ(elk_device_read(dev, ELK_HOLDING, 4, 4, w), ELK_OK);
	ASSERT_EQ(w[0] == 0 && w[1] == 0 && w[2] == 0 && w[3] == 0xC004);
	p = (elk_point_t){ .id.modbus.space = ELK_HOLDING, .id.modbus.address = 8, .type = ELK_TYPE_S64, .value.as_s64 = -1, .readable = true };
	ASSERT_EQ(elk_device_add_point(dev, &p), ELK_OK);
	ASSERT_EQ(ts_get_number(dev, ELK_HOLDING, 8, &v) == ELK_OK && v == -1);

	p = (elk_point_t){ .id.modbus.space = ELK_HOLDING, .id.modbus.address = 20, .type = ELK_TYPE_STRING,
			      .length = 4, .text = "SN-1234", .readable = true };
	ASSERT_EQ(elk_device_add_point(dev, &p), ELK_OK);
	ASSERT_EQ(ts_get_text(dev, ELK_HOLDING, 20, text, sizeof(text)), ELK_OK);
	ASSERT_EQ(text, "SN-1234");
	ASSERT_EQ(ts_get_number(dev, ELK_HOLDING, 20, &v) != ELK_OK);	/* a string has no number */
	ASSERT_EQ(ts_set_number(dev, ELK_HOLDING, 20, 1) != ELK_OK);
	ASSERT_EQ(ts_get_text(dev, ELK_HOLDING, 20, text, 4) != ELK_OK);	/* too small */
	ASSERT_EQ(ts_get_text(dev, ELK_HOLDING, 0, text, sizeof(text)) != ELK_OK);	/* not a string */
	ASSERT_EQ(ts_set_text(dev, ELK_HOLDING, 20, "NEW"), ELK_OK);
	ASSERT_EQ(ts_get_text(dev, ELK_HOLDING, 20, text, sizeof(text)), ELK_OK);
	ASSERT_EQ(text, "NEW");
	ASSERT_EQ(ts_set_text(dev, ELK_HOLDING, 20, "123456789") != ELK_OK);	/* > 2*length */
	ASSERT_EQ(ts_set_text(dev, ELK_HOLDING, 21, "A") != ELK_OK);
	/* A client write still works and shows up in get_string. */
	w[0] = 0x4F4B;
	w[1] = w[2] = w[3] = 0;
	ASSERT_EQ(elk_device_write(dev, ELK_HOLDING, 20, 4, w), ELK_OK);
	ASSERT_EQ(ts_get_text(dev, ELK_HOLDING, 20, text, sizeof(text)), ELK_OK);
	ASSERT_EQ(text, "OK");

	/* strings are limited to 1..123 registers and need a register table */
	p = (elk_point_t){ .id.modbus.space = ELK_HOLDING, .id.modbus.address = 100, .type = ELK_TYPE_STRING, .readable = true };
	ASSERT_EQ(elk_device_add_point(dev, &p) != ELK_OK && strstr(elk_last_error(ts_ctx), "between 1 and 123"));
	p.length = 124;
	ASSERT_EQ(elk_device_add_point(dev, &p) != ELK_OK);
	p = (elk_point_t){ .id.modbus.space = ELK_HOLDING, .id.modbus.address = 100, .type = ELK_TYPE_STRING,
			      .length = 1, .text = "TOO LONG", .readable = true };
	ASSERT_EQ(elk_device_add_point(dev, &p) != ELK_OK);
	p = (elk_point_t){ .id.modbus.space = ELK_COIL, .id.modbus.address = 0, .type = ELK_TYPE_STRING, .length = 1, .readable = true };
	ASSERT_EQ(elk_device_add_point(dev, &p) != ELK_OK);
	p = (elk_point_t){ .id.modbus.space = ELK_HOLDING, .id.modbus.address = 100, .type = ELK_TYPE_U16,
			      .byte_order = (elk_byte_order_t)7, .readable = true };
	ASSERT_EQ(elk_device_add_point(dev, &p) != ELK_OK);
}

/* ---- host API for file records, FIFO queues and CANopen objects, and their hook ---- */

static struct target_log_t
{
	int		calls;
	elk_access_t	seen[8];
	uint16_t	values[8][4];
	uint8_t		data[8][4];
	int		veto_call;	/* 1-based call that answers `answer`; 0 = never */
	uint8_t		answer;
	bool		refresh;	/* reads: replace the target's content first */
} target_log;

static uint8_t
target_hook(void* user, elk_device_t* dev, const elk_access_t* a)
{
	int	n = target_log.calls++;

	(void)user;
	if (n < 8)
	{
		target_log.seen[n] = *a;
		if (a->target == ELK_TARGET_FILE_RECORD &&
		    a->values)
			memcpy(target_log.values[n], a->values, a->count * sizeof(uint16_t));
		if (a->target == ELK_TARGET_CANOPEN &&
		    a->data)
			memcpy(target_log.data[n], a->data, a->data_len);
	}
	if (target_log.veto_call == n + 1)
		return target_log.answer;
	if (target_log.refresh &&
	    a->kind == ELK_ACCESS_READ)
	{
		uint16_t	fifo[2]   = { 7, 8 };
		uint16_t	record[1] = { 99 };
		uint8_t		bytes[2]  = { 0xAB, 0xCD };

		if (a->target == ELK_TARGET_FIFO)
			(void)elk_device_set_fifo(dev, (uint16_t)a->address, 2, fifo);
		else if (a->target == ELK_TARGET_FILE_RECORD)
			(void)elk_device_write_file_records(dev, a->file, (uint16_t)a->address, 1, record);
		else if (a->target == ELK_TARGET_CANOPEN)
			(void)elk_device_write_canopen(dev, a->node, a->index, a->subindex, 0, 2, bytes);
	}
	return 0;
}

static elk_device_t*
target_device(elk_t** ctx)
{
	elk_device_t*	dev    = NULL;
	uint16_t		file1[] = { 10, 20, 30 };
	uint16_t		file2[] = { 40 };
	uint16_t		fifo[]  = { 1, 2, 3 };
	uint8_t			obj[]   = { 1, 2, 3, 4 };

	elk_create(ctx);
	elk_add_device(*ctx, &(elk_protocol_ids_t){ .modbus = { .address = 1 } }, "targets", &dev);
	ASSERT_EQ(elk_device_add_file_record(dev, 1, 0, 3, file1), ELK_OK);
	ASSERT_EQ(elk_device_add_file_record(dev, 2, 5, 1, file2), ELK_OK);
	ASSERT_EQ(elk_device_add_fifo(dev, 0x0100, 3, fifo), ELK_OK);
	ASSERT_EQ(elk_device_add_canopen_object(dev, 5, 0x6041, 0, 4, obj), ELK_OK);
	memset(&target_log, 0, sizeof(target_log));
	ASSERT_EQ(elk_device_set_access_hook(dev, target_hook, NULL), ELK_OK);
	return dev;
}

TEST(ApiHostFileRecordFifoAndCanopenFunctions)
{
	elk_device_t* dev = NULL;
	elk_add_device(ts_ctx, &(elk_protocol_ids_t){ .modbus = { .address = 1 } }, "host", &dev);
	uint16_t	in[3]  = { 1, 2, 3 };
	uint16_t	out[3] = { 0 };
	uint8_t		bin[4] = { 9, 8, 7, 6 };
	uint8_t		bout[4] = { 0 };

	/* file records */
	ASSERT_EQ(elk_device_add_file_record(dev, 3, 10, 3, in), ELK_OK);
	ASSERT_EQ(elk_device_read_file_records(dev, 3, 11, 2, out) == ELK_OK && out[0] == 2 && out[1] == 3);
	ASSERT_EQ(elk_device_write_file_records(dev, 3, 10, 2, in + 1), ELK_OK);
	ASSERT_EQ(elk_device_read_file_records(dev, 3, 10, 3, out) == ELK_OK && out[0] == 2 && out[1] == 3 && out[2] == 3);
	ASSERT_EQ(elk_device_add_file_record(dev, 3, 12, 2, in) != ELK_OK);	/* overlap */
	ASSERT_EQ(strstr(elk_last_error(ts_ctx), "overlaps") != NULL);
	ASSERT_EQ(elk_device_add_file_record(dev, 0, 0, 1, in) != ELK_OK);
	ASSERT_EQ(elk_device_add_file_record(dev, 4, 9999, 2, in) != ELK_OK);
	ASSERT_EQ(elk_device_add_file_record(dev, 4, 0, 0, in) != ELK_OK);
	ASSERT_EQ(elk_device_add_file_record(dev, 4, 0, 1, NULL) != ELK_OK);
	ASSERT_EQ(elk_device_add_file_record(NULL, 4, 0, 1, in) != ELK_OK);
	ASSERT_EQ(elk_device_read_file_records(dev, 3, 12, 2, out) != ELK_OK);	/* record 13 is undefined */
	ASSERT_EQ(elk_device_read_file_records(dev, 9, 0, 1, out) != ELK_OK);
	ASSERT_EQ(elk_device_write_file_records(dev, 3, 12, 2, in) != ELK_OK);
	ASSERT_EQ(elk_device_read_file_records(dev, 3, 12, 1, out) == ELK_OK && out[0] == 3);	/* untouched */
	ASSERT_EQ(elk_device_read_file_records(dev, 3, 10, 0, out) != ELK_OK);

	/* FIFO */
	ASSERT_EQ(elk_device_add_fifo(dev, 7, 0, NULL), ELK_OK);	/* empty queue */
	ASSERT_EQ(elk_device_set_fifo(dev, 7, 3, in), ELK_OK);
	ASSERT_EQ(elk_device_add_fifo(dev, 7, 1, in) != ELK_OK);	/* duplicate */
	ASSERT_EQ(strstr(elk_last_error(ts_ctx), "already defined") != NULL);
	ASSERT_EQ(elk_device_set_fifo(dev, 8, 1, in) != ELK_OK);
	ASSERT_EQ(elk_device_set_fifo(dev, 7, 32, in) != ELK_OK);
	ASSERT_EQ(elk_device_add_fifo(dev, 9, 32, in) != ELK_OK);
	ASSERT_EQ(elk_device_set_fifo(dev, 7, 0, NULL), ELK_OK);

	/* CANopen */
	ASSERT_EQ(elk_device_add_canopen_object(dev, 5, 0x6041, 1, 4, bin), ELK_OK);
	ASSERT_EQ(elk_device_read_canopen(dev, 5, 0x6041, 1, 1, 2, bout) == ELK_OK && bout[0] == 8 && bout[1] == 7);
	ASSERT_EQ(elk_device_write_canopen(dev, 5, 0x6041, 1, 2, 2, bin), ELK_OK);
	ASSERT_EQ(elk_device_read_canopen(dev, 5, 0x6041, 1, 0, 4, bout), ELK_OK);
	ASSERT_EQ(bout[0] == 9 && bout[1] == 8 && bout[2] == 9 && bout[3] == 8);
	ASSERT_EQ(elk_device_write_canopen(dev, 5, 0x6041, 1, 3, 2, bin) != ELK_OK);	/* past the length */
	ASSERT_EQ(elk_device_read_canopen(dev, 5, 0x6041, 1, 0, 5, bout) != ELK_OK);
	ASSERT_EQ(elk_device_read_canopen(dev, 5, 0x6041, 2, 0, 1, bout) != ELK_OK);
	ASSERT_EQ(elk_device_add_canopen_object(dev, 5, 0x6041, 1, 4, bin) != ELK_OK);
	ASSERT_EQ(elk_device_add_canopen_object(dev, 0, 0x6041, 2, 4, bin) != ELK_OK);
	ASSERT_EQ(elk_device_add_canopen_object(dev, 128, 0x6041, 2, 4, bin) != ELK_OK);
	ASSERT_EQ(elk_device_add_canopen_object(dev, 5, 0x6041, 2, 0, bin) != ELK_OK);
	ASSERT_EQ(elk_device_add_canopen_object(dev, 5, 0x6041, 2, 239, bin) != ELK_OK);
}

TEST(ApiAccessHookFileRecordReadRunsPerSubRequestAndRefreshes)
{
	elk_t*	ctx = NULL;
	DEFER(ts_defer_destroy, &ctx);
	elk_device_t* dev = target_device(&ctx);
	u8		resp[260];
	u8		req[] = { FC_READ_FILE_RECORD, 14,
			  6, 0, 1, 0, 1, 0, 2,		/* file 1, records 1-2 */
			  6, 0, 2, 0, 5, 0, 1 };	/* file 2, record 5 */

	target_log.refresh = true;
	ASSERT_EQ(hook_pdu(dev, req, sizeof(req), resp), 2 + 5 + 3 + 2);
	ASSERT_EQ(target_log.calls, 2);
	ASSERT_EQ(target_log.seen[0].target == ELK_TARGET_FILE_RECORD &&
		  target_log.seen[0].kind == ELK_ACCESS_READ &&
		  target_log.seen[0].file == 1 &&
		  target_log.seen[0].address == 1 &&
		  target_log.seen[0].count == 2 &&
		  target_log.seen[0].values == NULL &&
		  target_log.seen[0].function_code == FC_READ_FILE_RECORD);
	ASSERT_EQ(target_log.seen[1].file == 2 && target_log.seen[1].address == 5 && target_log.seen[1].count == 1);
	/* the hook rewrote record 1 and record 5 before the response was built */
	ASSERT_EQ(resp[0] == FC_READ_FILE_RECORD && resp[1] == 10);
	ASSERT_EQ(resp[2] == 5 && resp[3] == 6 && resp[4] == 0 && resp[5] == 99 && resp[6] == 0 && resp[7] == 30);
	ASSERT_EQ(resp[8] == 3 && resp[9] == 6 && resp[10] == 0 && resp[11] == 99);

	/* a veto on the second sub-request answers that exception */
	memset(&target_log, 0, sizeof(target_log));
	target_log.veto_call = 2;
	target_log.answer    = 6;
	ASSERT_EQ(hook_pdu(dev, req, sizeof(req), resp) == 2 && resp[0] == (FC_READ_FILE_RECORD | 0x80) && resp[1] == 6);
	ASSERT_EQ(target_log.calls, 2);
}

TEST(ApiAccessHookFileRecordSkippedForInvalidRequests)
{
	elk_t*	ctx = NULL;
	DEFER(ts_defer_destroy, &ctx);
	elk_device_t* dev = target_device(&ctx);
	u8		resp[260];
	u8		bad_record[] = { FC_READ_FILE_RECORD, 14,
				 6, 0, 1, 0, 1, 0, 1,
				 6, 0, 1, 0, 3, 0, 1 };	/* file 1 has no record 3 */
	u8		bad_shape[] = { FC_READ_FILE_RECORD, 7, 5, 0, 1, 0, 0, 0, 1 };
	u8		bad_write[] = { FC_WRITE_FILE_RECORD, 18,
				6, 0, 1, 0, 0, 0, 1, 0, 7,
				6, 0, 1, 0, 3, 0, 1, 0, 8 };

	ASSERT_EQ(hook_pdu(dev, bad_record, sizeof(bad_record), resp) == 2 && resp[1] == 2);
	ASSERT_EQ(hook_pdu(dev, bad_shape, sizeof(bad_shape), resp) == 2 && resp[1] == 3);
	ASSERT_EQ(hook_pdu(dev, bad_write, sizeof(bad_write), resp) == 2 && resp[1] == 2);
	ASSERT_EQ(target_log.calls, 0);
}

TEST(ApiAccessHookFileRecordWriteVetoWritesNothing)
{
	elk_t*	ctx = NULL;
	DEFER(ts_defer_destroy, &ctx);
	elk_device_t* dev = target_device(&ctx);
	u8		resp[260];
	u8		req[] = { FC_WRITE_FILE_RECORD, 18,
			  6, 0, 1, 0, 0, 0, 1, 0, 77,		/* file 1, record 0 = 77 */
			  6, 0, 1, 0, 1, 0, 1, 0, 88 };	/* file 1, record 1 = 88 */
	uint16_t	out[3];

	target_log.veto_call = 2;
	target_log.answer    = 4;
	ASSERT_EQ(hook_pdu(dev, req, sizeof(req), resp) == 2 && resp[0] == (FC_WRITE_FILE_RECORD | 0x80) && resp[1] == 4);
	ASSERT_EQ(target_log.calls, 2);
	ASSERT_EQ(target_log.seen[0].kind == ELK_ACCESS_WRITE &&
		  target_log.seen[0].target == ELK_TARGET_FILE_RECORD &&
		  target_log.seen[0].file == 1 &&
		  target_log.seen[0].address == 0 &&
		  target_log.seen[0].count == 1 &&
		  target_log.values[0][0] == 77);
	ASSERT_EQ(target_log.values[1][0] == 88 && target_log.seen[1].address == 1);
	ASSERT_EQ(elk_device_read_file_records(dev, 1, 0, 3, out), ELK_OK);
	ASSERT_EQ(out[0] == 10 && out[1] == 20 && out[2] == 30);

	memset(&target_log, 0, sizeof(target_log));
	ASSERT_EQ(hook_pdu(dev, req, sizeof(req), resp) == sizeof(req) && memcmp(resp, req, sizeof(req)) == 0);
	ASSERT_EQ(target_log.calls, 2);
	ASSERT_EQ(elk_device_read_file_records(dev, 1, 0, 3, out), ELK_OK);
	ASSERT_EQ(out[0] == 77 && out[1] == 88 && out[2] == 30);
}

TEST(ApiAccessHookFifoRefreshesBeforeTheRead)
{
	elk_t*	ctx = NULL;
	DEFER(ts_defer_destroy, &ctx);
	elk_device_t* dev = target_device(&ctx);
	u8		resp[260];
	u8		req[]     = { FC_READ_FIFO_QUEUE, 0x01, 0x00 };
	u8		missing[] = { FC_READ_FIFO_QUEUE, 0x02, 0x00 };

	ASSERT_EQ(hook_pdu(dev, missing, sizeof(missing), resp) == 2 && resp[1] == 2);
	ASSERT_EQ(target_log.calls, 0);

	target_log.refresh = true;
	ASSERT_EQ(hook_pdu(dev, req, sizeof(req), resp), 5 + 4);
	ASSERT_EQ(target_log.calls == 1 &&
		  target_log.seen[0].target == ELK_TARGET_FIFO &&
		  target_log.seen[0].kind == ELK_ACCESS_READ &&
		  target_log.seen[0].address == 0x0100 &&
		  target_log.seen[0].function_code == FC_READ_FIFO_QUEUE);
	ASSERT_EQ(resp[3] == 0 && resp[4] == 2 && resp[6] == 7 && resp[8] == 8);

	memset(&target_log, 0, sizeof(target_log));
	target_log.veto_call = 1;
	target_log.answer    = 6;
	ASSERT_EQ(hook_pdu(dev, req, sizeof(req), resp) == 2 && resp[0] == (FC_READ_FIFO_QUEUE | 0x80) && resp[1] == 6);
}

TEST(ApiAccessHookCanopenReadRefreshesAndWriteVetoUsesAbortCode)
{
	elk_t*	ctx = NULL;
	DEFER(ts_defer_destroy, &ctx);
	elk_device_t* dev = target_device(&ctx);
	u8		resp[260];
	u8		read[]  = { FC_ENCAPSULATED_INTERFACE_TRANSPORT, 0x0D, 0x00, 0x00, 5, 0x60, 0x41, 0,
				    0, 0, 0, 4 };
	u8		write[] = { FC_ENCAPSULATED_INTERFACE_TRANSPORT, 0x0D, 0x01, 0x00, 5, 0x60, 0x41, 0,
				    0, 1, 0, 2, 0x11, 0x22 };
	u8		missing[] = { FC_ENCAPSULATED_INTERFACE_TRANSPORT, 0x0D, 0x00, 0x00, 5, 0x60, 0x42, 0,
				      0, 0, 0, 1 };
	u8		out[4];

	ASSERT_EQ(hook_pdu(dev, missing, sizeof(missing), resp) == 10 && resp[6] == 0x0B);
	ASSERT_EQ(target_log.calls, 0);

	target_log.refresh = true;
	ASSERT_EQ(hook_pdu(dev, read, sizeof(read), resp), 12 + 4);
	ASSERT_EQ(target_log.calls == 1 &&
		  target_log.seen[0].target == ELK_TARGET_CANOPEN &&
		  target_log.seen[0].kind == ELK_ACCESS_READ &&
		  target_log.seen[0].node == 5 &&
		  target_log.seen[0].index == 0x6041 &&
		  target_log.seen[0].subindex == 0 &&
		  target_log.seen[0].address == 0 &&
		  target_log.seen[0].count == 4 &&
		  target_log.seen[0].data == NULL &&
		  target_log.seen[0].function_code == FC_ENCAPSULATED_INTERFACE_TRANSPORT);
	ASSERT_EQ(resp[12] == 0xAB && resp[13] == 0xCD && resp[14] == 3 && resp[15] == 4);

	memset(&target_log, 0, sizeof(target_log));
	target_log.veto_call = 1;
	target_log.answer    = 6;
	ASSERT_EQ(hook_pdu(dev, write, sizeof(write), resp), 10);
	{
		const u8 want[] = { 0xAB, 0xFF, 0x00, 0x06, 0x0D, 0xCE, 0x20, 0x00, 0x00, 0x08 };

		ASSERT_EQ(resp, want, sizeof(want));
	}
	ASSERT_EQ(target_log.seen[0].kind == ELK_ACCESS_WRITE &&
		  target_log.seen[0].address == 1 &&
		  target_log.seen[0].count == 2 &&
		  target_log.seen[0].data_len == 2 &&
		  target_log.data[0][0] == 0x11 &&
		  target_log.data[0][1] == 0x22);
	ASSERT_EQ(elk_device_read_canopen(dev, 5, 0x6041, 0, 0, 4, out), ELK_OK);
	ASSERT_EQ(out[0] == 0xAB && out[1] == 0xCD && out[2] == 3 && out[3] == 4);	/* the read refresh, not the vetoed write */

	memset(&target_log, 0, sizeof(target_log));
	ASSERT_EQ(hook_pdu(dev, write, sizeof(write), resp), 12);
	ASSERT_EQ(elk_device_read_canopen(dev, 5, 0x6041, 0, 0, 4, out), ELK_OK);
	ASSERT_EQ(out[0] == 0xAB && out[1] == 0x11 && out[2] == 0x22 && out[3] == 4);
}

TEST(ApiHostCallsNeverRunTheTargetHook)
{
	elk_t*	ctx = NULL;
	DEFER(ts_defer_destroy, &ctx);
	elk_device_t* dev = target_device(&ctx);
	uint16_t	word = 1;
	uint8_t		byte = 1;

	ASSERT_EQ(elk_device_write_file_records(dev, 1, 0, 1, &word), ELK_OK);
	ASSERT_EQ(elk_device_read_file_records(dev, 1, 0, 1, &word), ELK_OK);
	ASSERT_EQ(elk_device_set_fifo(dev, 0x0100, 1, &word), ELK_OK);
	ASSERT_EQ(elk_device_write_canopen(dev, 5, 0x6041, 0, 0, 1, &byte), ELK_OK);
	ASSERT_EQ(elk_device_read_canopen(dev, 5, 0x6041, 0, 0, 1, &byte), ELK_OK);
	ASSERT_EQ(target_log.calls, 0);
}

/* ---- Programmable user-defined function codes ---- */

static struct function_log
{
	int		calls;
	uint8_t		unit;
	uint8_t		code;
	size_t		len;
	uint8_t		data[8];
	int		result;
	size_t		reply_len;
} fn_log;

/* Replies with the request data reversed, plus a live holding value; the first data byte picks
 * the other outcomes. */
static void
station_fn(void* user, elk_device_t* dev, const elk_call_t* call, elk_reply_t* reply)
{
	const uint8_t*	data = call->payload.modbus.data;
	size_t		len  = call->payload.modbus.len;
	double		v    = 0;

	fn_log.calls++;
	fn_log.unit = call->payload.modbus.unit_id;
	fn_log.code = call->payload.modbus.function_code;
	fn_log.len  = len;
	memcpy(fn_log.data, data, len < sizeof(fn_log.data) ? len : sizeof(fn_log.data));
	if (user)
		(*(int*)user)++;
	if (len > 0 && data[0] == 0xE0)
	{
		reply->kind = ELK_REPLY_EXCEPTION;
		reply->code = data[1];
		return;
	}
	if (len > 0 && data[0] == 0xE1)
	{
		reply->kind = ELK_REPLY_NONE;
		return;
	}
	if (len > 0 && data[0] == 0xE2)
	{
		memset(reply->data, 0xAB, reply->cap);
		reply->len = reply->cap;
		return;
	}
	if (len > 0 && data[0] == 0xE3)
	{
		reply->len = reply->cap + 1;
		return;
	}
	if (len > 0 && data[0] == 0xE4)
	{
		reply->kind = (elk_reply_kind_t)99;
		return;
	}
	if (len > 0 && data[0] == 0xE5)
	{
		reply->kind = ELK_REPLY_EXCEPTION;	/* code 0 is not an exception */
		return;
	}
	(void)ts_get_number(dev, ELK_HOLDING, 0, &v);
	for (size_t i = 0; i < len; i++)
		reply->data[i] = data[len - 1 - i];
	reply->data[len] = (uint8_t)v;
	reply->len       = len + 1;
}

static elk_device_t*
function_device(elk_t** ctx, int* user)
{
	elk_device_t* dev = NULL;
	elk_point_t	p = holding(0, 7);

	elk_create(ctx);
	elk_add_device(*ctx, &(elk_protocol_ids_t){ .modbus = { .address = 1 } }, "fn", &dev);
	(void)elk_device_add_point(dev, &p);
	memset(&fn_log, 0, sizeof(fn_log));
	ASSERT_EQ(elk_device_add_function(dev, &(elk_function_t){ .name = "station", .id.modbus = 0x41,
								     .fn = station_fn, .user = user }), ELK_OK);
	return dev;
}

TEST(ApiFunctionAnswersWithTheCallbackReply)
{
	elk_t*	ctx = NULL;
	DEFER(ts_defer_destroy, &ctx);
	int		count = 0;
	elk_device_t* dev = function_device(&ctx, &count);
	u8		resp[MODBUS_MAX_PDU];
	const u8	req[] = { 0x41, 1, 2, 3 };
	elk_device_info_t info;

	ASSERT_EQ(hook_pdu(dev, req, sizeof(req), resp), 5);
	ASSERT_EQ(resp[0] == 0x41 && resp[1] == 3 && resp[2] == 2 && resp[3] == 1 && resp[4] == 7);
	ASSERT_EQ(count == 1 && fn_log.code == 0x41 && fn_log.len == 3 && fn_log.data[0] == 1);
	ts_set_number(dev, ELK_HOLDING, 0, 9);
	ASSERT_EQ(hook_pdu(dev, req, sizeof(req), resp) == 5 && resp[4] == 9);
	ASSERT_EQ(elk_device_info(dev, &info));
	ASSERT_EQ(info.function_count == 1 && info.functions[0].id.modbus == 0x41 &&
		  strcmp(info.functions[0].name, "station") == 0);
	ASSERT_EQ(dev->message_count == 2 && dev->com_event_count == 2);
}

TEST(ApiFunctionExceptionNoResponseAndBrokenCallbacks)
{
	elk_t*	ctx = NULL;
	DEFER(ts_defer_destroy, &ctx);
	elk_device_t* dev = function_device(&ctx, NULL);
	u8		resp[MODBUS_MAX_PDU];
	const u8	exc[]   = { 0x41, 0xE0, 6 };
	const u8	silent[] = { 0x41, 0xE1 };
	const u8	full[]  = { 0x41, 0xE2 };
	const u8	over[]  = { 0x41, 0xE3 };
	const u8	bad[]   = { 0x41, 0xE4 };
	const u8	zero[]  = { 0x41, 0xE5 };
	const u8	empty[] = { 0x41 };

	ASSERT_EQ(hook_pdu(dev, exc, sizeof(exc), resp), 2);
	ASSERT_EQ(resp[0] == 0xC1 && resp[1] == 6);
	ASSERT_EQ(dev->diag_exception_count, 1);
	ASSERT_EQ(hook_pdu(dev, silent, sizeof(silent), resp), 0);
	ASSERT_EQ(hook_pdu(dev, full, sizeof(full), resp), MODBUS_MAX_PDU);
	ASSERT_EQ(resp[0] == 0x41 && resp[1] == 0xAB && resp[252] == 0xAB);
	ASSERT_EQ(hook_pdu(dev, over, sizeof(over), resp), 2);	/* too long: exception 04 */
	ASSERT_EQ(resp[0] == 0xC1 && resp[1] == 4);
	ASSERT_EQ(hook_pdu(dev, bad, sizeof(bad), resp), 2);	/* unknown reply kind */
	ASSERT_EQ(resp[0] == 0xC1 && resp[1] == 4);
	ASSERT_EQ(hook_pdu(dev, zero, sizeof(zero), resp), 2);	/* exception code 0 */
	ASSERT_EQ(resp[0] == 0xC1 && resp[1] == 4);
	ASSERT_EQ(hook_pdu(dev, empty, sizeof(empty), resp), 2);
	ASSERT_EQ(resp[0] == 0x41 && resp[1] == 7 && fn_log.len == 0);
}

static void
noop_fn(void* user, elk_device_t* dev, const elk_call_t* call, elk_reply_t* reply)
{
	(void)user; (void)dev; (void)call; (void)reply;
}

TEST(ApiFunctionRejectsBuiltinDuplicatesAndTheLimit)
{
	elk_t*	ctx = NULL;
	DEFER(ts_defer_destroy, &ctx);
	elk_device_t* dev = function_device(&ctx, NULL);
	char	name[8];

	ASSERT_EQ(elk_device_add_function(NULL, &(elk_function_t){ .name = "a", .id.modbus = 0x42, .fn = noop_fn }) != ELK_OK);
	ASSERT_EQ(elk_device_add_function(dev, NULL) != ELK_OK);
	ASSERT_EQ(elk_device_add_function(dev, &(elk_function_t){ .name = "a", .id.modbus = 0x42 }) != ELK_OK);	/* no callback */
	ASSERT_EQ(elk_device_add_function(dev, &(elk_function_t){ .name = "a", .fn = noop_fn }) != ELK_OK);	/* no id */
	ASSERT(strstr(elk_last_error(ctx), "id.modbus") != NULL);
	ASSERT_EQ(elk_device_add_function(dev, &(elk_function_t){ .id.modbus = 0x42, .fn = noop_fn }) != ELK_OK);	/* no name */
	ASSERT_EQ(elk_device_add_function(dev, &(elk_function_t){ .name = "Bad Name", .id.modbus = 0x42, .fn = noop_fn }) != ELK_OK);
	ASSERT_EQ(elk_device_add_function(dev, &(elk_function_t){ .name = "a", .id.modbus = 128, .fn = noop_fn }) != ELK_OK);
	ASSERT_EQ(elk_device_add_function(dev, &(elk_function_t){ .name = "a", .id.modbus = 0x03, .fn = noop_fn }) != ELK_OK);	/* built in */
	ASSERT_EQ(elk_device_add_function(dev, &(elk_function_t){ .name = "a", .id.modbus = 0x2B, .fn = noop_fn }) != ELK_OK);
	ASSERT_EQ(elk_device_add_function(dev, &(elk_function_t){ .name = "a", .id.modbus = 0x41, .fn = noop_fn }) != ELK_OK);	/* duplicate code */
	ASSERT_EQ(elk_device_add_function(dev, &(elk_function_t){ .name = "station", .id.modbus = 0x42, .fn = noop_fn }) != ELK_OK);	/* duplicate name */
	for (uint8_t c = 0x42; c <= 0x48; c++)
	{
		snprintf(name, sizeof(name), "f%u", c);
		ASSERT_EQ(elk_device_add_function(dev, &(elk_function_t){ .name = name, .id.modbus = c, .fn = noop_fn }), ELK_OK);
	}
	ASSERT_EQ(elk_device_add_function(dev, &(elk_function_t){ .name = "ninth", .id.modbus = 0x49, .fn = noop_fn }) != ELK_OK);
}

#if WITH_CONFIG
TEST(ApiFunctionConflictsWithConfigAndSharesFaultsAndListenOnly)
{
	char		path[] = "/tmp/elk-api-XXXXXX";
	elk_device_t* dev = NULL;
	elk_device_info_t info;
	u8		resp[MODBUS_MAX_PDU];
	const u8	req[] = { 0x41, 5 };
	const u8	cfg[] = { 0x42, 1 };
	fault_decision_t decision;
	rng_t		rng;

	ASSERT_EQ(write_config(path,
		"(device \"dev-1\" (id (modbus 1)) (point \"holding-0\" (id (modbus (holding 0))) readable writable (static 7)) (function \"cfg\" (id (modbus 66)) (on (modbus \"01\") (reply \"AA\"))) (fault (kind error) (code 6) (percent 100)))\n"));
	ASSERT_EQ(elk_load_config(ts_ctx, path), ELK_OK);
	dev = elk_find_device(ts_ctx, 1);
	ASSERT_EQ(elk_device_add_function(dev, &(elk_function_t){ .name = "other", .id.modbus = 66, .fn = noop_fn }) != ELK_OK);	/* code defined by config */
	ASSERT_EQ(elk_device_add_function(dev, &(elk_function_t){ .name = "cfg", .id.modbus = 67, .fn = noop_fn }) != ELK_OK);	/* name defined by config */
	ASSERT_EQ(elk_device_add_function(dev, &(elk_function_t){ .name = "station", .id.modbus = 0x41, .fn = station_fn }), ELK_OK);
	ASSERT_EQ(elk_device_info(dev, &info) && info.function_count == 2);
	ASSERT_EQ(info.functions[0].id.modbus == 66 && strcmp(info.functions[0].name, "cfg") == 0);
	ASSERT_EQ(info.functions[1].id.modbus == 0x41 && strcmp(info.functions[1].name, "station") == 0);
	rng_seed(&rng, 1);
	ASSERT_EQ(modbus_handle_request(dev, &rng, 0, req, sizeof(req), resp, &decision) > 0);
	ASSERT_EQ(decision.exception_code, 6);	/* the fault still replaces the answer */
	ASSERT_EQ(modbus_handle_request(dev, &rng, 0, cfg, sizeof(cfg), resp, &decision),
		  2);
	ASSERT_EQ(decision.exception_code, 6);
	/* listen-only: no call, no response */
	{
		const u8 listen[] = { 0x08, 0x00, 0x04, 0x00, 0x00 };
		int	 before   = fn_log.calls;

		ASSERT_EQ(modbus_handle_pdu(dev, 0, listen, sizeof(listen), resp), 0);
		ASSERT_EQ(modbus_handle_pdu(dev, 0, req, sizeof(req), resp), 0);
		ASSERT_EQ(fn_log.calls, before);
	}
}
#endif

/* ---- Frame hook ---- */

enum frame_action_t
{
	FRAME_PASS,
	FRAME_EDIT,	/* decode the PDU, set pdu[edit_index] = edit_value, encode again */
	FRAME_DROP,
	FRAME_TOO_LONG,
	FRAME_BAD_CHECKSUM,
};

static struct frame_log_t
{
	unsigned		calls;
	elk_frame_direction_t dir[8];
	elk_transport_t		transport;
	elk_endpoint_t*	endpoint;
	char			peer[64];
	size_t			len[8];
	size_t			capacity;
	struct frame_rule_t
	{
		enum frame_action_t	action;
		unsigned		edit_index;
		uint8_t			edit_value;
	} rule[2];	/* by direction */
	unsigned		long_warnings;
} frame_log;

static void
frame_warn_sink(void* user, elk_log_level_t level, const char* message)
{
	(void)user;
	if (level == ELK_LOG_WARN && strstr(message, "frame hook returned"))
		frame_log.long_warnings++;
}

/* Rewrites the PDU of a frame in any framing and encodes the frame again. */
static size_t
frame_edit_pdu(elk_frame_t* f, unsigned index, uint8_t value)
{
	u8		pdu[MODBUS_MAX_PDU];
	u8		decoded[MODBUS_MAX_PDU + 2];
	u8		addr = 0;
	const u8*	in = NULL;
	u32		n = 0;

	switch (f->transport)
	{
	case ELK_TRANSPORT_TCP:
	case ELK_TRANSPORT_UDP:
		f->data[7 + index] = value;
		return f->len;
	case ELK_TRANSPORT_RTU_TCP:
	case ELK_TRANSPORT_RTU_UDP:
	case ELK_TRANSPORT_RTU_FD:
		if (!modbus_rtu_decode(f->data, (u32)f->len, &addr, &in, &n))
			return 0;
		memcpy(pdu, in, n);
		pdu[index] = value;
		return modbus_rtu_encode(f->data, addr, pdu, n);
	default:
		if (!modbus_ascii_decode(f->data, (u32)f->len, decoded, &addr, &in, &n))
			return 0;
		memcpy(pdu, in, n);
		pdu[index] = value;
		return modbus_ascii_encode(f->data, addr, pdu, n);
	}
}

static size_t
frame_hook(void* user, elk_endpoint_t* endpoint, elk_frame_t* f)
{
	const struct frame_rule_t* rule = &frame_log.rule[f->direction];

	(void)user;
	if (frame_log.calls < 8)
	{
		frame_log.dir[frame_log.calls] = f->direction;
		frame_log.len[frame_log.calls] = f->len;
	}
	frame_log.calls++;
	frame_log.transport     = f->transport;
	frame_log.endpoint   = endpoint;
	frame_log.capacity = f->capacity;
	snprintf(frame_log.peer, sizeof(frame_log.peer), "%s", f->peer);
	switch (rule->action)
	{
	case FRAME_EDIT:
		return frame_edit_pdu(f, rule->edit_index, rule->edit_value);
	case FRAME_DROP:
		return 0;
	case FRAME_TOO_LONG:
		return f->capacity + 1;
	case FRAME_BAD_CHECKSUM:
		if (f->transport == ELK_TRANSPORT_ASCII_TCP || f->transport == ELK_TRANSPORT_ASCII_UDP ||
		    f->transport == ELK_TRANSPORT_ASCII_FD)
			f->data[f->len - 4] = f->data[f->len - 4] == '0' ? '1' : '0';
		else
			f->data[f->len - 1] ^= 0xFF;
		return f->len;
	default:
		return f->len;
	}
}

/* Sends the read of holding register 0 of unit 1 in the framing of the mode. */
static bool
frame_send(elk_transport_t mode, int fd)
{
	switch (mode)
	{
	case ELK_TRANSPORT_TCP:
	case ELK_TRANSPORT_UDP:
		return ts_mbap_send(fd, 1, 7, READ_HOLDING, sizeof(READ_HOLDING));
	case ELK_TRANSPORT_RTU_TCP:
	case ELK_TRANSPORT_RTU_UDP:
	case ELK_TRANSPORT_RTU_FD:
		return ts_rtu_send(fd, 1, READ_HOLDING, sizeof(READ_HOLDING), true);
	default:
		return ts_ascii_send(fd, 1, READ_HOLDING, sizeof(READ_HOLDING), true);
	}
}

/* Sends the request, steps the endpoint and returns the register value of the answer, or -1. */
static int
frame_roundtrip(elk_endpoint_t* endpoint, elk_transport_t mode, int fd)
{
	u8		raw[MODBUS_ASCII_MAX_FRAME];
	u8		decoded[MODBUS_MAX_PDU + 2];
	u8		pdu[MODBUS_MAX_PDU];
	u8		addr = 0;
	const u8*	in = pdu;
	u32		n = 0;
	s32		got = 0;
	bool		ok = frame_send(mode, fd) && pump(endpoint, fd);

	if (!ok)
		return -1;
	switch (mode)
	{
	case ELK_TRANSPORT_TCP:
		ok = ts_mbap_recv(fd, 1, 7, pdu, &n, 1000);
		break;
	case ELK_TRANSPORT_UDP:
		ok = ts_udp_mbap_recv(fd, 1, 7, pdu, &n, 1000);
		break;
	case ELK_TRANSPORT_RTU_TCP:
	case ELK_TRANSPORT_RTU_FD:
		ok = ts_rtu_recv(fd, &addr, pdu, &n, 1000, true);
		break;
	case ELK_TRANSPORT_ASCII_TCP:
	case ELK_TRANSPORT_ASCII_FD:
		ok = ts_ascii_recv_response(fd, &addr, pdu, &n, 1000, true);
		break;
	default:
		got = ts_udp_recv(fd, raw, sizeof(raw), 1000);
		ok = got > 0;
		if (ok && mode == ELK_TRANSPORT_RTU_UDP)
			ok = modbus_rtu_decode(raw, (u32)got, &addr, &in, &n);
		else if (ok)
			ok = modbus_ascii_decode(raw, (u32)got, decoded, &addr, &in, &n);
		break;
	}
	if (!ok || n != 4)
		return -1;
	return (in[2] << 8) | in[3];
}

/* Steps the endpoint for a while and reports whether the peer got nothing. */
static bool
frame_silent(elk_endpoint_t* endpoint, int fd)
{
	u64 until = os_now_ms() + 150;

	while (os_now_ms() < until)
		(void)elk_endpoint_step(endpoint, 1);
	return ts_no_data(fd, 50);
}

TEST(ApiFrameHookSeesRewritesAndDropsFramesOnEveryTransport)
{
	static const struct
	{
		elk_transport_t	transport;
		const char*	name;
		bool		datagram;
		bool		fd;
		size_t		capacity;
		size_t		req_len;
		size_t		resp_len;
	} modes[] = {
		{ ELK_TRANSPORT_TCP,       "tcp",       false, false, 260, 12, 11 },
		{ ELK_TRANSPORT_UDP,       "udp",       true,  false, 260, 12, 11 },
		{ ELK_TRANSPORT_RTU_TCP,   "rtu-tcp",   false, false, 256, 8,  7 },
		{ ELK_TRANSPORT_RTU_UDP,   "rtu-udp",   true,  false, 256, 8,  7 },
		{ ELK_TRANSPORT_RTU_FD,    "rtu-fd",    false, true,  256, 8,  7 },
		{ ELK_TRANSPORT_ASCII_TCP, "ascii-tcp", false, false, 513, 17, 15 },
		{ ELK_TRANSPORT_ASCII_UDP, "ascii-udp", true,  false, 513, 17, 15 },
		{ ELK_TRANSPORT_ASCII_FD,  "ascii-fd",  false, true,  513, 17, 15 },
	};
	static const struct
	{
		const char*		name;
		struct frame_rule_t	rule[2];
		int			value;		/* answer, or -1 for none */
		unsigned		calls;
		bool			warns;
		bool			checksum;	/* frames with a checksum only */
	} cases[] = {
		{ "pass",        { { .action = FRAME_PASS }, { .action = FRAME_PASS } },                  0x1111, 2, false, false },
		{ "rx-edit",     { { FRAME_EDIT, 2, 1 }, { .action = FRAME_PASS } },            0x2222, 2, false, false },
		{ "tx-edit",     { { .action = FRAME_PASS }, { .action = FRAME_EDIT, 3, 0x99 } },         0x1199, 2, false, false },
		{ "rx-drop",     { { .action = FRAME_DROP }, { .action = FRAME_PASS } },                  -1,     1, false, false },
		{ "tx-drop",     { { .action = FRAME_PASS }, { .action = FRAME_DROP } },                  -1,     2, false, false },
		{ "rx-too-long", { { .action = FRAME_TOO_LONG }, { .action = FRAME_PASS } },              -1,     1, true,  false },
		{ "tx-too-long", { { .action = FRAME_PASS }, { .action = FRAME_TOO_LONG } },              -1,     2, true,  false },
		{ "rx-bad-sum",  { { .action = FRAME_BAD_CHECKSUM }, { .action = FRAME_PASS } },          -1,     1, false, true  },
	};
	char name[64];

	DEFER(reset_log, NULL);
	for (u32 m = 0; m < sizeof(modes) / sizeof(modes[0]); m++)
	{
		for (u32 c = 0; c < sizeof(cases) / sizeof(cases[0]); c++)
		{
			elk_t*	ctx = NULL;
			int		pair[2] = { -1, -1 };
			int		sock = -1;
			elk_device_t* dev = NULL;
			elk_point_t	p0 = holding(0, 0x1111);
			elk_point_t	p1 = holding(1, 0x2222);
			elk_endpoint_options_t o = elk_endpoint_options_defaults();
			elk_endpoint_t* endpoint;
			int		fd;
			unsigned	calls;

			if (cases[c].checksum && (modes[m].transport == ELK_TRANSPORT_TCP || modes[m].transport == ELK_TRANSPORT_UDP))
				continue;
#ifdef _WIN32
			if (modes[m].fd)	/* fd modes do not exist on Windows */
				continue;
#endif
			snprintf(name, sizeof(name), "%s %s", modes[m].name, cases[c].name);
			test_case = name;
			DEFER(ts_defer_close_fd, &pair[0]);
			DEFER(ts_defer_close_fd, &pair[1]);
			DEFER(ts_defer_close_fd, &sock);
			DEFER(ts_defer_destroy, &ctx);
			ASSERT_EQ(elk_create(&ctx), ELK_OK);
			elk_add_device(ctx, &(elk_protocol_ids_t){ .modbus = { .address = 1 } }, "frames", &dev);
			memset(&frame_log, 0, sizeof(frame_log));
			memcpy(frame_log.rule, cases[c].rule, sizeof(frame_log.rule));
			ASSERT_EQ(dev != NULL && elk_device_add_point(dev, &p0) == ELK_OK &&
				  elk_device_add_point(dev, &p1) == ELK_OK);
			ASSERT_EQ(elk_device_add_endpoint(dev, "ep"), ELK_OK);
			o.id = "ep";
			o.transport = modes[m].transport;
			o.frame_gap_ms = 2;
			if (modes[m].fd)
			{
				ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0);
				o.fd = pair[1];
				fd = pair[0];
			}
			else
				o.port = ts_free_port();
			elk_endpoint_create(ctx, &o, &endpoint);
			ASSERT_EQ(endpoint != NULL);
			if (!modes[m].fd)
			{
				sock = modes[m].datagram ? ts_udp_loopback(o.port, AF_INET, 1000) :
							   ts_connect_loopback(o.port, AF_INET, 1000);
				fd   = sock;
				ASSERT_EQ(fd >= 0);
			}
			ASSERT_EQ(elk_endpoint_set_frame_hook(NULL, frame_hook, &frame_log) != ELK_OK);
			ASSERT_EQ(elk_endpoint_set_frame_hook(endpoint, frame_hook, &frame_log) == ELK_OK);
			elk_set_log_sink(frame_warn_sink, NULL);

			if (cases[c].value >= 0)
				ASSERT_EQ(frame_roundtrip(endpoint, modes[m].transport, fd) == cases[c].value);
			else
			{
				ASSERT_EQ(frame_send(modes[m].transport, fd));
				ASSERT_EQ(frame_silent(endpoint, fd));
			}
			ASSERT_EQ(frame_log.calls == cases[c].calls);
			ASSERT_EQ(frame_log.dir[0] == ELK_FRAME_RECEIVED);
			ASSERT_EQ(cases[c].calls < 2 || frame_log.dir[1] == ELK_FRAME_SENT);
			ASSERT_EQ(frame_log.transport == modes[m].transport && frame_log.endpoint == endpoint);
			ASSERT_EQ(frame_log.capacity == modes[m].capacity);
			ASSERT_EQ(frame_log.len[0] == modes[m].req_len ||
				  cases[c].rule[0].action == FRAME_TOO_LONG);
			ASSERT_EQ(cases[c].calls < 2 || frame_log.len[1] == modes[m].resp_len);
			if (modes[m].fd)
				ASSERT_EQ(frame_log.peer[0] == 0);
			else
				ASSERT_EQ(strncmp(frame_log.peer, "127.0.0.1:", 10) == 0);
			ASSERT_EQ(frame_log.long_warnings == (cases[c].warns ? 1u : 0u));

			/* The connection and the endpoint are fine afterwards; removing the hook stops the calls. */
			calls = frame_log.calls;
			ASSERT_EQ(elk_endpoint_set_frame_hook(endpoint, NULL, NULL) == ELK_OK);
			ASSERT_EQ(frame_roundtrip(endpoint, modes[m].transport, fd) == 0x1111);
			ASSERT_EQ(frame_log.calls == calls);

			elk_set_log_sink(NULL, NULL);
			elk_remove_endpoint(endpoint);
		}
	}
	test_case = 0;
}

/* Steps every endpoint of the context until fd is readable. */
static bool
pump_context(elk_t* ctx, int fd)
{
	u64 deadline = os_now_ms() + 2000;

	while (os_now_ms() < deadline)
	{
		struct pollfd pfd = { .fd = fd, .events = POLLIN };

		(void)elk_step(ctx, 1);
		if (poll(&pfd, 1, 0) > 0)
			return true;
	}
	return false;
}

/* One FC 03 read of holding register 0 over MBAP; returns the value, -1 for no reply and -2
 * (exception code in *exception) for an exception. */
static int
mbap_read(elk_t* ctx, int fd, bool udp, u8 unit, u8* exception)
{
	u8	pdu[MODBUS_MAX_PDU];
	u32	len = 0;
	u16	tid = ts_next_tid();

	if (!ts_mbap_send(fd, unit, tid, READ_HOLDING, sizeof(READ_HOLDING)) ||
	    !pump_context(ctx, fd) ||
	    !(udp ? ts_udp_mbap_recv(fd, unit, tid, pdu, &len, 1000) :
		    ts_mbap_recv(fd, unit, tid, pdu, &len, 1000)))
		return -1;
	if (pdu[0] & 0x80)
	{
		*exception = pdu[1];
		return -2;
	}
	return (pdu[2] << 8) | pdu[3];
}

TEST(ApiServersServeTheirAssignedDevicesTogether)
{
	elk_device_t* one;
	elk_device_t* two;
	elk_point_t	p1 = holding(0, 11);
	elk_point_t	p2 = holding(0, 22);
	elk_endpoint_options_t a = elk_endpoint_options_defaults();
	elk_endpoint_options_t b = elk_endpoint_options_defaults();
	elk_endpoint_options_t none = elk_endpoint_options_defaults();
	elk_endpoint_t* sa;
	elk_endpoint_t* sb;
	u8		exception = 0;
	int		tcp;
	int		udp;

	ASSERT_EQ(ts_ctx != NULL);
	elk_add_device(ts_ctx, &(elk_protocol_ids_t){ .modbus = { .address = 1 } }, "one", &one);
	elk_add_device(ts_ctx, &(elk_protocol_ids_t){ .modbus = { .address = 2 } }, "two", &two);
	ASSERT_EQ(one != NULL && two != NULL);
	ASSERT_EQ(elk_device_add_point(one, &p1) == ELK_OK && elk_device_add_point(two, &p2) == ELK_OK);
	ASSERT_EQ(elk_device_endpoint_at(one, 0), NULL);

	/* Bad assignments. */
	ASSERT_EQ(elk_device_add_endpoint(one, ""), ELK_ERR_INVALID);
	ASSERT_EQ(elk_device_add_endpoint(one, "0123456789012345678901234567890123456789") == ELK_ERR_INVALID &&
		  strstr(elk_last_error(ts_ctx), "too long") != NULL);

	ASSERT_EQ(elk_device_add_endpoint(one, "tcp"), ELK_OK);
	ASSERT_EQ(elk_device_add_endpoint(one, "tcp"), ELK_OK);	/* twice is fine */
	ASSERT_EQ(elk_device_add_endpoint(two, "udp"), ELK_OK);
	ASSERT_EQ(elk_device_add_endpoint(one, "udp"), ELK_OK);	/* served by both */
	ASSERT_EQ(strcmp(elk_device_endpoint_at(one, 0), "tcp") == 0 &&
		  strcmp(elk_device_endpoint_at(one, 1), "udp") == 0 &&
		  elk_device_endpoint_at(one, 2) == NULL);

	/* A second unit 1 may exist, on another endpoint only. */
	{
		elk_device_t* dup = NULL;
		elk_add_device(ts_ctx, &(elk_protocol_ids_t){ .modbus = { .address = 1 } }, "dup", &dup);

		ASSERT_EQ(dup != NULL);
		ASSERT_EQ(elk_device_add_endpoint(dup, "tcp") == ELK_ERR_INVALID &&
			  strstr(elk_last_error(ts_ctx), "unit id 1") != NULL);
		ASSERT_EQ(elk_device_add_endpoint(dup, "other"), ELK_OK);
	}

	a.id   = "tcp";
	a.port = ts_free_port();
	b.id   = "udp";
	b.transport = ELK_TRANSPORT_UDP;
	b.port = ts_free_port();

	/* An endpoint needs devices that list its id, and every endpoint needs an id. */
	none.id   = "nobody";
	none.port = ts_free_port();
	ASSERT_EQ(elk_endpoint_create(ts_ctx, &none, &(elk_endpoint_t*){ NULL }) != ELK_OK && strstr(elk_last_error(ts_ctx), "nobody") != NULL);
	none.id = NULL;
	ASSERT_EQ(elk_endpoint_create(ts_ctx, &none, &(elk_endpoint_t*){ NULL }) == ELK_ERR_INVALID &&
		  strstr(elk_last_error(ts_ctx), "the endpoint has no id") != NULL);
	ASSERT_EQ(elk_endpoint_check(ts_ctx, &none) == ELK_ERR_INVALID &&
		  strstr(elk_last_error(ts_ctx), "the endpoint has no id") != NULL);
	none.id = "";
	ASSERT_EQ(elk_endpoint_create(ts_ctx, &none, &(elk_endpoint_t*){ NULL }) != ELK_OK);

	ASSERT_EQ(elk_step(ts_ctx, 0), ELK_STEP_CONTINUE);	/* no endpoint yet: the devices tick */
	elk_endpoint_create(ts_ctx, &a, &sa);
	elk_endpoint_create(ts_ctx, &b, &sb);
	ASSERT_EQ(sa != NULL && sb != NULL);
	ASSERT_EQ(elk_endpoint_create(ts_ctx, &a, &(elk_endpoint_t*){ NULL }) != ELK_OK && strstr(elk_last_error(ts_ctx), "already exists") != NULL);

	tcp = ts_connect_loopback(a.port, AF_INET, 1000);
	DEFER(ts_defer_close_fd, &tcp);
	udp = ts_udp_loopback(b.port, AF_INET, 1000);
	DEFER(ts_defer_close_fd, &udp);
	ASSERT_EQ(tcp >= 0 && udp >= 0);

	/* One elk_step() serves both transports; unit 1 is on both, unit 2 only on UDP. */
	ASSERT_EQ(mbap_read(ts_ctx, tcp, false, 1, &exception), 11);
	ASSERT_EQ(mbap_read(ts_ctx, udp, true, 1, &exception), 11);
	ASSERT_EQ(mbap_read(ts_ctx, udp, true, 2, &exception), 22);
	ASSERT_EQ(mbap_read(ts_ctx, tcp, false, 2, &exception) == -2 && exception == 0x0B);

	/* The shared device shows a host write on both transports. */
	ASSERT_EQ(ts_set_number(one, ELK_HOLDING, 0, 33), ELK_OK);
	ASSERT_EQ(mbap_read(ts_ctx, tcp, false, 1, &exception), 33);
	ASSERT_EQ(mbap_read(ts_ctx, udp, true, 1, &exception), 33);

	/* An endpoint closed on its own leaves the others running; elk_stop() ends the combined step. */
	ASSERT_EQ(elk_step(ts_ctx, 0), ELK_STEP_CONTINUE);
	elk_remove_endpoint(sb);
	ASSERT_EQ(mbap_read(ts_ctx, tcp, false, 1, &exception), 33);
	elk_stop(ts_ctx);
	ASSERT_EQ(elk_step(ts_ctx, 0), ELK_STEP_DONE);
	ASSERT_EQ(elk_run(ts_ctx), 0);
}

/* elk_stop() ends the run under way, not the context: a later step or run serves again. */
TEST(ApiContextRunsAgainAfterStop)
{
	elk_device_t*		dev = NULL;
	elk_point_t		p   = holding(0, 44);
	elk_endpoint_options_t	o   = elk_endpoint_options_defaults();
	elk_endpoint_t*		ep  = NULL;
	u8			exception = 0;
	int			fd;

	ASSERT_EQ(elk_add_device(ts_ctx, &(elk_protocol_ids_t){ .modbus = { .address = 1 } }, "d", &dev), ELK_OK);
	ASSERT_EQ(elk_device_add_point(dev, &p), ELK_OK);
	ASSERT_EQ(elk_device_add_endpoint(dev, "tcp"), ELK_OK);

	/* A device-only simulation: the stop is reported once, then the devices tick again. */
	elk_stop(ts_ctx);
	ASSERT_EQ(elk_step(ts_ctx, 0), ELK_STEP_DONE);
	ASSERT_EQ(elk_step(ts_ctx, 0), ELK_STEP_CONTINUE);

	/* A stop before the run is not lost: the run returns at once. */
	elk_stop(ts_ctx);
	ASSERT_EQ(elk_run(ts_ctx), 0);
	ASSERT_EQ(elk_step(ts_ctx, 0), ELK_STEP_CONTINUE);

	/* A stopped and closed endpoint gives way to a new one that is served. */
	o.id   = "tcp";
	o.port = ts_free_port();
	ASSERT_EQ(elk_endpoint_create(ts_ctx, &o, &ep), ELK_OK);
	elk_stop(ts_ctx);
	ASSERT_EQ(elk_run(ts_ctx), 0);
	elk_remove_endpoint(ep);
	o.port = ts_free_port();
	ASSERT_EQ(elk_endpoint_create(ts_ctx, &o, &ep), ELK_OK);
	fd = ts_connect_loopback(o.port, AF_INET, 1000);
	DEFER(ts_defer_close_fd, &fd);
	ASSERT_EQ(fd >= 0);
	ASSERT_EQ(mbap_read(ts_ctx, fd, false, 1, &exception), 44);
	ASSERT_EQ(elk_step(ts_ctx, 0), ELK_STEP_CONTINUE);
}

#if WITH_CONFIG
TEST(ApiLoadsSeveralServersFromAConfig)
{
	char		path[] = "/tmp/elk-api-XXXXXX";
	char		text[1024];
	int		cfd = mkstemp(path);
	elk_endpoint_options_t o;
	elk_endpoint_t* s0;
	elk_endpoint_t* s1;
	u16		tcp_port = ts_free_port();
	u16		udp_port = ts_free_port();
	u8		exception = 0;
	int		tcp;
	int		udp;

	DEFER(ts_defer_close_fd, &cfd);
	DEFER(ts_defer_unlink, path);
	ASSERT_EQ(cfd >= 0 && ts_ctx != NULL);
	ASSERT_EQ(elk_config_endpoint_count(ts_ctx), 0);
	snprintf(text, sizeof(text),
		 "(endpoint \"t\" (transport tcp) (port %u))\n(endpoint \"u\" (transport udp) (port %u))\n(device \"a\" (id (modbus 1)) (endpoints \"t\") (point \"holding-0\" (id (modbus (holding 0))) readable writable (static 5)))\n(device \"b\" (id (modbus 1)) (endpoints \"u\") (point \"holding-0\" (id (modbus (holding 0))) readable writable (static 6)))\n",
		 tcp_port, udp_port);
	ASSERT_EQ(write(cfd, text, strlen(text)), (ssize_t)strlen(text));

	ASSERT_EQ(elk_load_config(ts_ctx, path), ELK_OK);
	ASSERT_EQ(elk_config_endpoint_count(ts_ctx), 2);
	ASSERT_EQ(elk_config_endpoint_options_at(ts_ctx, 1, &o) == ELK_OK && strcmp(o.id, "u") == 0 &&
		  o.transport == ELK_TRANSPORT_UDP && o.port == udp_port);
	ASSERT_EQ(elk_config_endpoint_options(ts_ctx, &o) == ELK_OK && strcmp(o.id, "t") == 0);
	ASSERT_EQ(elk_config_endpoint_options_at(ts_ctx, 2, &o) != ELK_OK);
	ASSERT_EQ(elk_endpoint_create_from_config_at(ts_ctx, 2, &(elk_endpoint_t*){ NULL }), ELK_ERR_INVALID);

	/* The same unit id on different endpoints coexists; loading the file again would not. */
	ASSERT_EQ(elk_device_count(ts_ctx), 2);
	ASSERT_EQ(elk_load_config(ts_ctx, path) != ELK_OK && strstr(elk_last_error(ts_ctx), "unit id 1") != NULL);
	ASSERT_EQ(elk_device_count(ts_ctx), 2);

	elk_endpoint_create_from_config(ts_ctx, &s0);
	elk_endpoint_create_from_config_at(ts_ctx, 1, &s1);
	ASSERT_EQ(s0 != NULL && s1 != NULL);
	tcp = ts_connect_loopback(tcp_port, AF_INET, 1000);
	DEFER(ts_defer_close_fd, &tcp);
	udp = ts_udp_loopback(udp_port, AF_INET, 1000);
	DEFER(ts_defer_close_fd, &udp);
	ASSERT_EQ(tcp >= 0 && udp >= 0);
	ASSERT_EQ(mbap_read(ts_ctx, tcp, false, 1, &exception), 5);
	ASSERT_EQ(mbap_read(ts_ctx, udp, true, 1, &exception), 6);
}
#endif

static struct conn_log_t
{
	unsigned	n;
	struct conn_event_t
	{
		bool			connected;
		uint64_t		id;
		elk_close_reason_t	reason;
		elk_transport_t		transport;
		elk_endpoint_t*	endpoint;
		char			peer[64];
	} ev[16];
} conn_log;

static void
conn_hook(void* user, elk_endpoint_t* endpoint, const elk_connection_t* c)
{
	struct conn_event_t* e = &conn_log.ev[conn_log.n % 16];

	(void)user;
	e->connected = c->connected;
	e->id        = c->id;
	e->reason    = c->reason;
	e->transport      = c->transport;
	e->endpoint    = endpoint;
	snprintf(e->peer, sizeof(e->peer), "%s", c->peer);
	conn_log.n++;
}

/* Steps the endpoint until the log holds `count` events; returns whether it holds exactly that. */
static bool
conn_wait(elk_endpoint_t* endpoint, unsigned count)
{
	u64 deadline = os_now_ms() + 3000;

	while (conn_log.n < count &&
	       os_now_ms() < deadline)
		(void)elk_endpoint_step(endpoint, 10);
	return conn_log.n == count;
}

static void
conn_steps(elk_endpoint_t* endpoint, u32 ms)
{
	u64 until = os_now_ms() + ms;

	while (os_now_ms() < until)
		(void)elk_endpoint_step(endpoint, 10);
}

static void
conn_local_peer(int fd, char* out, size_t cap)
{
	struct sockaddr_in	sa;
	socklen_t		len = sizeof(sa);

	snprintf(out, cap, "?");
	if (getsockname(fd, (struct sockaddr*)&sa, &len) == 0)
		snprintf(out, cap, "127.0.0.1:%u", (unsigned)ntohs(sa.sin_port));
}

TEST(ApiConnectionHookReportsOpenAndCloseOnTcpTransports)
{
	static const struct { elk_transport_t transport; const char* name; } modes[] = {
		{ ELK_TRANSPORT_TCP, "tcp" }, { ELK_TRANSPORT_RTU_TCP, "rtu-tcp" }, { ELK_TRANSPORT_ASCII_TCP, "ascii-tcp" },
	};

	for (u32 m = 0; m < ARRAY_COUNT(modes); m++)
	{
		elk_t*		ctx = NULL;
		elk_device_t*	dev = NULL;
		elk_point_t		p0  = holding(0, 0x1111);
		elk_endpoint_options_t	o   = elk_endpoint_options_defaults();
		elk_endpoint_t*	endpoint = NULL;
		char			peer[64];
		char			peer2[64];
		uint64_t		id1;
		int			c1 = -1, c2 = -1, c3 = -1, c4 = -1;

		test_case = modes[m].name;
		memset(&conn_log, 0, sizeof(conn_log));
		DEFER(ts_defer_close_fd, &c1);
		DEFER(ts_defer_close_fd, &c2);
		DEFER(ts_defer_close_fd, &c3);
		DEFER(ts_defer_close_fd, &c4);
		DEFER(ts_defer_destroy, &ctx);
		ASSERT_EQ(elk_create(&ctx) == ELK_OK);
		ASSERT_EQ(elk_add_device(ctx, &(elk_protocol_ids_t){ .modbus = { .address = 1 } }, "conn", &dev) == ELK_OK && elk_device_add_point(dev, &p0) == ELK_OK);
		ASSERT_EQ(elk_device_add_endpoint(dev, "ep"), ELK_OK);
		o.transport            = modes[m].transport;
		o.id              = "ep";
		o.port            = ts_free_port();
		o.idle_timeout_ms = 400;
		o.frame_gap_ms    = 2;
		ASSERT_EQ(elk_endpoint_create(ctx, &o, &endpoint) == ELK_OK);
		ASSERT_EQ(elk_endpoint_set_connection_hook(NULL, conn_hook, NULL) != ELK_OK);
		ASSERT_EQ(elk_endpoint_set_connection_hook(endpoint, conn_hook, NULL) == ELK_OK);

		/* Open, then the client leaves. */
		c1 = ts_connect_loopback(o.port, AF_INET, 1000);
		ASSERT_EQ(c1 >= 0);
		conn_local_peer(c1, peer, sizeof(peer));
		ASSERT_EQ(conn_wait(endpoint, 1));
		ASSERT_EQ(conn_log.ev[0].connected && conn_log.ev[0].id != 0 && conn_log.ev[0].reason == ELK_CLOSE_NONE);
		ASSERT_EQ(conn_log.ev[0].transport == modes[m].transport && conn_log.ev[0].endpoint == endpoint);
		ASSERT_EQ(strcmp(conn_log.ev[0].peer, peer) == 0);
		id1 = conn_log.ev[0].id;
		ASSERT_EQ(frame_roundtrip(endpoint, modes[m].transport, c1) == 0x1111);
		ASSERT_EQ(conn_log.n == 1);
		ts_defer_close_fd(&c1);
		ASSERT_EQ(conn_wait(endpoint, 2));
		ASSERT_EQ(!conn_log.ev[1].connected && conn_log.ev[1].id == id1 && conn_log.ev[1].reason == ELK_CLOSE_PEER);
		ASSERT_EQ(strcmp(conn_log.ev[1].peer, peer) == 0);

		/* The slot is reused by the next client: a new id; it idles out. */
		c2 = ts_connect_loopback(o.port, AF_INET, 1000);
		ASSERT_EQ(c2 >= 0);
		conn_local_peer(c2, peer2, sizeof(peer2));
		ASSERT_EQ(conn_wait(endpoint, 3));
		ASSERT_EQ(conn_log.ev[2].connected && conn_log.ev[2].id != id1 && strcmp(conn_log.ev[2].peer, peer2) == 0);
		ASSERT_EQ(conn_wait(endpoint, 4));
		ASSERT_EQ(!conn_log.ev[3].connected && conn_log.ev[3].id == conn_log.ev[2].id);
		ASSERT_EQ(conn_log.ev[3].reason == ELK_CLOSE_IDLE_TIMEOUT);
		ts_defer_close_fd(&c2);

		/* A connection made while no hook is installed is never announced, nor is its close. */
		ASSERT_EQ(elk_endpoint_set_connection_hook(endpoint, NULL, NULL) == ELK_OK);
		c4 = ts_connect_loopback(o.port, AF_INET, 1000);
		ASSERT_EQ(c4 >= 0);
		conn_steps(endpoint, 100);
		ASSERT_EQ(elk_endpoint_set_connection_hook(endpoint, conn_hook, NULL) == ELK_OK);
		ts_defer_close_fd(&c4);
		conn_steps(endpoint, 100);
		ASSERT_EQ(conn_log.n == 4);

		/* Closing the endpoint reports the client that is still connected. */
		c3 = ts_connect_loopback(o.port, AF_INET, 1000);
		ASSERT_EQ(c3 >= 0);
		ASSERT_EQ(conn_wait(endpoint, 5));
		ASSERT_EQ(conn_log.ev[4].connected);
		elk_remove_endpoint(endpoint);
		ASSERT_EQ(conn_log.n == 6);
		ASSERT_EQ(!conn_log.ev[5].connected && conn_log.ev[5].id == conn_log.ev[4].id);
		ASSERT_EQ(conn_log.ev[5].reason == ELK_CLOSE_ENDPOINT_STOP && conn_log.ev[5].endpoint == endpoint);
		ts_defer_close_fd(&c3);
		ts_defer_destroy(&ctx);
		ASSERT_EQ(conn_log.n == 6);
	}
	test_case = 0;
}

TEST(ApiConnectionHookAcceptsNoConnectionTransportsAndNeverFires)
{
	elk_device_t*	dev = NULL;
	elk_point_t		p0  = holding(0, 0x1111);
	elk_endpoint_options_t	o   = elk_endpoint_options_defaults();
	elk_endpoint_t*	endpoint = NULL;
	int			fd;

	memset(&conn_log, 0, sizeof(conn_log));
	ASSERT_EQ(elk_add_device(ts_ctx, &(elk_protocol_ids_t){ .modbus = { .address = 1 } }, "udp", &dev) == ELK_OK && elk_device_add_point(dev, &p0) == ELK_OK);
	ASSERT_EQ(elk_device_add_endpoint(dev, "ep"), ELK_OK);
	o.transport = ELK_TRANSPORT_UDP;
	o.id = "ep";
	o.port = ts_free_port();
	ASSERT_EQ(elk_endpoint_create(ts_ctx, &o, &endpoint), ELK_OK);
	ASSERT_EQ(elk_endpoint_set_connection_hook(endpoint, conn_hook, NULL), ELK_OK);
	fd = ts_udp_loopback(o.port, AF_INET, 1000);
	DEFER(ts_defer_close_fd, &fd);
	ASSERT_EQ(fd >= 0);
	ASSERT_EQ(frame_roundtrip(endpoint, ELK_TRANSPORT_UDP, fd), 0x1111);
	elk_remove_endpoint(endpoint);
	ASSERT_EQ(conn_log.n, 0);
	ASSERT_EQ(elk_endpoint_set_connection_hook(endpoint, conn_hook, NULL) != ELK_OK);	/* closed */
}

#if WITH_CONFIG
TEST(ApiConnectionHookReportsDisconnectFault)
{
	static const struct { elk_transport_t transport; const char* name; } modes[] = {
		{ ELK_TRANSPORT_TCP, "tcp" }, { ELK_TRANSPORT_RTU_TCP, "rtu-tcp" }, { ELK_TRANSPORT_ASCII_TCP, "ascii-tcp" },
	};

	for (u32 m = 0; m < ARRAY_COUNT(modes); m++)
	{
		char			path[] = "/tmp/elk-api-XXXXXX";
		elk_t*		ctx = NULL;
		elk_endpoint_options_t	o   = elk_endpoint_options_defaults();
		elk_endpoint_t*	endpoint = NULL;
		int			fd;

		test_case = modes[m].name;
		memset(&conn_log, 0, sizeof(conn_log));
		ASSERT_EQ(write_config(path, "(device \"dev-1\" (id (modbus 1)) (point \"holding-0\" (id (modbus (holding 0))) readable writable (static 7)) (fault (kind disconnect) (percent 100)))\n"));
		ASSERT_EQ(elk_create(&ctx), ELK_OK);
		DEFER(ts_defer_destroy, &ctx);
		ASSERT_EQ(elk_load_config(ctx, path), ELK_OK);
		ASSERT_EQ(elk_device_add_endpoint(elk_find_device(ctx, 1), "ep"), ELK_OK);
		o.transport         = modes[m].transport;
		o.id           = "ep";
		o.port         = ts_free_port();
		o.frame_gap_ms = 2;
		ASSERT_EQ(elk_endpoint_create(ctx, &o, &endpoint) == ELK_OK);
		ASSERT_EQ(elk_endpoint_set_connection_hook(endpoint, conn_hook, NULL) == ELK_OK);
		fd = ts_connect_loopback(o.port, AF_INET, 1000);
		DEFER(ts_defer_close_fd, &fd);
		ASSERT_EQ(fd >= 0);
		ASSERT_EQ(conn_wait(endpoint, 1));
		ASSERT_EQ(frame_send(modes[m].transport, fd));
		ASSERT_EQ(conn_wait(endpoint, 2));
		ASSERT_EQ(!conn_log.ev[1].connected && conn_log.ev[1].id == conn_log.ev[0].id);
		ASSERT_EQ(conn_log.ev[1].reason == ELK_CLOSE_DISCONNECT_FAULT);
		conn_steps(endpoint, 100);
		ASSERT_EQ(conn_log.n == 2);
	}
	test_case = 0;
}
#endif

TEST(ApiConnectionHookReportsErrorForBadMbapHeader)
{
	static const u8		bad[] = { 0, 1, 0, 9, 0, 6, 1, 3, 0, 0, 0, 1 };	/* protocol id 9 */
	elk_device_t*	dev = NULL;
	elk_point_t		p0  = holding(0, 1);
	elk_endpoint_options_t	o   = elk_endpoint_options_defaults();
	elk_endpoint_t*	endpoint = NULL;
	int			fd;

	memset(&conn_log, 0, sizeof(conn_log));
	ASSERT_EQ(elk_add_device(ts_ctx, &(elk_protocol_ids_t){ .modbus = { .address = 1 } }, "bad", &dev) == ELK_OK && elk_device_add_point(dev, &p0) == ELK_OK);
	ASSERT_EQ(elk_device_add_endpoint(dev, "ep"), ELK_OK);
	o.id = "ep";
	o.port = ts_free_port();
	ASSERT_EQ(elk_endpoint_create(ts_ctx, &o, &endpoint), ELK_OK);
	ASSERT_EQ(elk_endpoint_set_connection_hook(endpoint, conn_hook, NULL), ELK_OK);
	fd = ts_connect_loopback(o.port, AF_INET, 1000);
	DEFER(ts_defer_close_fd, &fd);
	ASSERT_EQ(fd >= 0);
	ASSERT_EQ(conn_wait(endpoint, 1));
	ASSERT_EQ(ts_send_socket(fd, bad, sizeof(bad)));
	ASSERT_EQ(conn_wait(endpoint, 2));
	ASSERT_EQ(!conn_log.ev[1].connected && conn_log.ev[1].id == conn_log.ev[0].id);
	ASSERT_EQ(conn_log.ev[1].reason, ELK_CLOSE_ERROR);
}

#if WITH_TLS
TEST(ApiConnectionHookReportsTlsHandshakeFailureAndTimeout)
{
	static const u8		garbage[] = "GET / HTTP/1.1\r\nHost: x\r\n\r\n";
	elk_device_t*	dev = NULL;
	elk_point_t		p0  = holding(0, 1);
	elk_endpoint_options_t	o   = elk_endpoint_options_defaults();
	elk_endpoint_t*	endpoint = NULL;
	int			fd;

	memset(&conn_log, 0, sizeof(conn_log));
	ASSERT_EQ(elk_add_device(ts_ctx, &(elk_protocol_ids_t){ .modbus = { .address = 1 } }, "tls", &dev) == ELK_OK && elk_device_add_point(dev, &p0) == ELK_OK);
	ASSERT_EQ(elk_device_add_endpoint(dev, "ep"), ELK_OK);
	o.port                           = ts_free_port();
	o.id                             = "ep";
	o.tls_enabled                    = true;
	o.tls_certificate                = "tests/tls/server.pem";
	o.tls_private_key                = "tests/tls/server.key";
	o.tls_require_client_certificate = false;
	o.tls_handshake_timeout_ms       = 200;
	ASSERT_EQ(elk_endpoint_create(ts_ctx, &o, &endpoint), ELK_OK);
	ASSERT_EQ(elk_endpoint_set_connection_hook(endpoint, conn_hook, NULL), ELK_OK);

	/* Plaintext instead of a ClientHello. */
	fd = ts_connect_loopback(o.port, AF_INET, 1000);
	DEFER(ts_defer_close_fd, &fd);
	ASSERT_EQ(fd >= 0);
	ASSERT_EQ(conn_wait(endpoint, 1));
	ASSERT_EQ(ts_send_socket(fd, garbage, sizeof(garbage) - 1));
	ASSERT_EQ(conn_wait(endpoint, 2));
	ASSERT_EQ(!conn_log.ev[1].connected && conn_log.ev[1].id == conn_log.ev[0].id);
	ASSERT_EQ(conn_log.ev[1].reason, ELK_CLOSE_TLS);

	/* Silence past the handshake timeout. */
	ts_defer_close_fd(&fd);
	fd = ts_connect_loopback(o.port, AF_INET, 1000);
	ASSERT_EQ(fd >= 0);
	ASSERT_EQ(conn_wait(endpoint, 3));
	ASSERT_EQ(conn_wait(endpoint, 4));
	ASSERT_EQ(!conn_log.ev[3].connected && conn_log.ev[3].id == conn_log.ev[2].id);
	ASSERT_EQ(conn_log.ev[3].id != conn_log.ev[0].id && conn_log.ev[3].reason == ELK_CLOSE_TLS);
}
#endif
