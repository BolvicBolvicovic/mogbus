/**
 * @file
 * @brief Public C API (include/elk.h): a thin top layer over config (optional), device,
 *        endpoint and util.
 *
 * Nothing else includes this module. Handles are structs pushed on the context arena, so the
 * API itself never calls malloc.
 */
#include "elk.h"
#include "api/remote.h"
#include "util/name.h"
#include "util/rs485.h"
#include "build_config.h"
#include "client/client.h"
#include "device/action.h"
#include "device/device.h"
#include "device/point_options.h"
#include "modbus/pdu.h"
#include "net/net_link.h"
#include "net/net_obs.h"
#include "proto/rtu_framer.h"
#include "os/os_console.h"
#include "os/os_mutex.h"
#include "os/os_socket.h"
#include "os/os_time.h"
#include "endpoint/endpoint.h"
#include "util/log.h"
#include "tui/tui.h"
#include "vlib/arena.h"
#include "vlib/macros.h"
#if WITH_CONFIG
#include "config/config.h"
#include "vlib/readfile.h"
#endif
#include <math.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>

/** @brief The public enums are mapped by value, so they must match the internal ones. */
_Static_assert((int)TUI_MAX_DEVICES == (int)ENDPOINT_MAX_DEVICES, "tui and context device limits differ");
_Static_assert(ELK_MAX_POINTS == DEVICE_MAX_POINTS, "public and internal point limits differ");
_Static_assert((int)ELK_CUSTOM_FAULT_MAX == (int)FAULT_MAX_CUSTOM &&
	       (int)ELK_CUSTOM_FAULT_NAME_MAX == (int)FAULT_CUSTOM_NAME_MAX &&
	       (int)ELK_CUSTOM_FAULT_MAX_FCS == (int)FAULT_MAX_FCS &&
	       (int)ELK_FAULT_MAX_STEPS == (int)TRIGGER_MAX_STEPS &&
	       (int)ELK_FAULT_TARGET_DEVICE == (int)FAULT_TARGET_DEVICE &&
	       (int)ELK_FAULT_TARGET_POINT == (int)FAULT_TARGET_POINT &&
	       (int)ELK_FAULT_TARGET_COUNT == (int)FAULT_TARGET_COUNT,
	       "public and internal custom fault limits and target kinds differ");
_Static_assert((int)ELK_COIL == (int)SPACE_COIL &&
	       (int)ELK_DISCRETE == (int)SPACE_DISCRETE &&
	       (int)ELK_INPUT == (int)SPACE_INPUT &&
	       (int)ELK_HOLDING == (int)SPACE_HOLDING &&
	       (int)ELK_SPACE_COUNT == (int)SPACE_COUNT, "space enum");
_Static_assert((int)ELK_TYPE_U16 == (int)VT_U16 && (int)ELK_TYPE_S16 == (int)VT_S16 &&
	       (int)ELK_TYPE_U32 == (int)VT_U32 && (int)ELK_TYPE_S32 == (int)VT_S32 &&
	       (int)ELK_TYPE_F32 == (int)VT_F32 && (int)ELK_TYPE_BOOL == (int)VT_BOOL &&
	       (int)ELK_TYPE_U64 == (int)VT_U64 && (int)ELK_TYPE_S64 == (int)VT_S64 &&
	       (int)ELK_TYPE_F64 == (int)VT_F64 && (int)ELK_TYPE_STRING == (int)VT_STRING,
	       "value type enum");
_Static_assert((int)ELK_BYTES_BIG == (int)BYTES_BIG &&
	       (int)ELK_BYTES_LITTLE == (int)BYTES_LITTLE, "byte order enum");
_Static_assert((int)ELK_WORDS_HIGH_FIRST == (int)WORDS_HIGH_FIRST &&
	       (int)ELK_WORDS_LOW_FIRST == (int)WORDS_LOW_FIRST, "word order enum");
_Static_assert((int)ELK_POINT_STATIC == (int)POINT_STATIC &&
	       (int)ELK_POINT_RAMP == (int)POINT_RAMP, "point kind enum");
_Static_assert((int)ELK_RAMP_WRAP == (int)RAMP_WRAP &&
	       (int)ELK_RAMP_BOUNCE == (int)RAMP_BOUNCE &&
	       (int)ELK_RAMP_HOLD == (int)RAMP_HOLD, "ramp mode enum");
_Static_assert((int)ELK_PARITY_NONE == (int)PARITY_NONE &&
	       (int)ELK_PARITY_EVEN == (int)PARITY_EVEN &&
	       (int)ELK_PARITY_ODD == (int)PARITY_ODD &&
	       (int)ELK_PARITY_MARK == (int)PARITY_MARK &&
	       (int)ELK_PARITY_SPACE == (int)PARITY_SPACE, "parity enum");
_Static_assert((int)ELK_LOG_DEBUG == (int)LOG_LEVEL_DEBUG &&
	       (int)ELK_LOG_INFO == (int)LOG_LEVEL_INFO &&
	       (int)ELK_LOG_WARN == (int)LOG_LEVEL_WARN &&
	       (int)ELK_LOG_OFF == (int)LOG_LEVEL_OFF, "log level enum");
_Static_assert((int)ELK_FAULT_DELAY == (int)FAULT_DELAY &&
	       (int)ELK_FAULT_DROP == (int)FAULT_DROP &&
	       (int)ELK_FAULT_ERROR == (int)FAULT_ERROR &&
	       (int)ELK_FAULT_CORRUPT == (int)FAULT_CORRUPT &&
	       (int)ELK_FAULT_DISCONNECT == (int)FAULT_DISCONNECT &&
	       (int)ELK_FAULT_RESTART == (int)FAULT_RESTART &&
	       (int)ELK_FAULT_SENSOR_DISCONNECT == (int)FAULT_SENSOR_DISCONNECT &&
	       (int)ELK_FAULT_KIND_COUNT == (int)FAULT_KIND_COUNT, "fault kind enum");
_Static_assert((int)ELK_MAX_DEVICES == (int)ENDPOINT_MAX_DEVICES, "device limit");
_Static_assert(sizeof(((elk_device_info_t*)0)->functions) /
	       sizeof(((elk_device_info_t*)0)->functions[0]) == DEVICE_MAX_FUNCTIONS,
	       "custom function code limit");
_Static_assert((int)ELK_LOG_TEXT == (int)LOG_FORMAT_TEXT &&
	       (int)ELK_LOG_JSON == (int)LOG_FORMAT_JSON, "log format enum");

_Static_assert(ELK_MAX_REMOTES == REMOTE_MAX, "remote limit");

#define VERSION_STRING_(a, b, c)	#a "." #b "." #c
#define VERSION_STRING(a, b, c)		VERSION_STRING_(a, b, c)

/**
 * @brief An endpoint slot.
 *
 * Slots are reused after close because arena memory cannot be freed one by one. Strings of the
 * options are copied into `strings` (elk_endpoint_check() validates into a stack copy of the
 * same struct).
 */
struct elk_endpoint_t
{
	endpoint_t	endpoint;
	elk_t*	ctx;
	bool		in_use;
	device_t*	devices[ENDPOINT_MAX_DEVICES];	/**< the devices this endpoint serves, fixed at creation */
	u32		device_count;
	elk_frame_fn	frame_fn;	/**< frame hook of the host, or NULL */
	void*		frame_user;
	elk_connection_fn conn_fn;	/**< connection hook of the host, or NULL */
	void*		conn_user;
	endpoint_options_t options;	/**< as created; its strings point into `strings` */
	/** @brief Copies of the option strings, so they outlive the caller's buffers. */
	struct strings_t
	{
		char	id[ENDPOINT_ID_MAX];
		char	bind[ENDPOINT_BIND_MAX];
		char	http_bind[ENDPOINT_BIND_MAX];
		char	http_hosts[NET_OBS_HOSTS_MAX];
		char	path[ENDPOINT_PATH_MAX];
		char	certificate[ENDPOINT_TLS_PATH_MAX];
		char	private_key[ENDPOINT_TLS_PATH_MAX];
		char	ca_certificate[ENDPOINT_TLS_PATH_MAX];
		char	tls1_2_ciphers[ENDPOINT_TLS_CIPHER_MAX];
		char	tls1_3_ciphersuites[ENDPOINT_TLS_CIPHER_MAX];
	} strings;
};

/** @brief State of one context: its arena, the loaded config, devices and endpoint slots. */
struct elk_t
{
	arena_t*	arena;
#if WITH_CONFIG
	config_t	config;		/**< last loaded file: server sections only are used */
	bool		has_config;
#endif
	net_poll_group_t group;		/**< scratch of the shared wait of elk_step() */
	tui_t		tui;		/**< live register TUI, open while an endpoint asked for it */
	remote_hub_t	remotes;	/**< PLCs the context is the master of, see elk_context_add_remote() */
	device_t*	devices[ENDPOINT_MAX_DEVICES];
	u32		device_count;
	device_t*	spare[ENDPOINT_MAX_DEVICES];	/**< removed devices, taken again by elk_add_device() (the arena cannot free them) */
	u32		spare_count;
	os_stop_flag_t	stopped;	/**< elk_stop() was called: the next elk_step() reports done and clears it */
	elk_endpoint_t* endpoints[ELK_MAX_ENDPOINTS];
	char		error[1024];	/**< message of the last failed call; empty if none */
	os_mutex_t	lock;		/**< recursive; held by every call that touches the context, released while a step waits */
};

/** @brief Locks a context (NULL is a no-op) and hands it back, for LOCK(). */
static inline elk_t*
lock_ctx(const elk_t* ctx)
{
	if (ctx)
		os_mutex_lock(&((elk_t*)ctx)->lock);
	return (elk_t*)ctx;
}

static inline void
unlock_ctx(elk_t** held)
{
	if (*held)
		os_mutex_unlock(&(*held)->lock);
}

/** @brief Holds the context lock until the end of the enclosing function, whatever way it returns. */
#define LOCK(ctx)	elk_t* lock_guard_ __attribute__((cleanup(unlock_ctx))) = lock_ctx(ctx)

/** @brief Records a failure message in the context and returns the code, so callers can `return fail(...)`. */
static elk_result_t __attribute__((format(printf, 3, 4)))
fail(elk_t* ctx, elk_result_t code, const char* fmt, ...)
{
	va_list	args;

	if (!ctx)
		return code;
	va_start(args, fmt);
	vsnprintf(ctx->error, sizeof(ctx->error), fmt, args);
	va_end(args);
	return code;
}

const char*
elk_last_error(const elk_t* ctx)
{
	return ctx ? ctx->error : client_detached_error();
}

const char*
elk_version(void)
{
	return VERSION_STRING(ELK_VERSION_MAJOR, ELK_VERSION_MINOR, ELK_VERSION_PATCH);
}

/** @brief Creates a context whose arena reserves @p reserve bytes. */
static elk_result_t
context_create(elk_t** out, u32 reserve)
{
	/* ARENA_ALLOC() sets every default, so naming a field again overrides it. */
#pragma GCC diagnostic push
#ifdef __clang__
#pragma GCC diagnostic ignored "-Winitializer-overrides"
#else
#pragma GCC diagnostic ignored "-Woverride-init"
#endif
	arena_t*	arena = ARENA_ALLOC(
		.reserve_size	= reserve,
		.commit_size	= MIN(reserve, ARENA_COMMIT_SIZE_DEFAULT));
#pragma GCC diagnostic pop
	elk_t*	ctx   = NULL;

	*out = NULL;
	if (arena)
		ctx = ARENA_PUSH_ARRAY_ALIGNED(arena, elk_t, 1, 16);
	if (!ctx)
	{
		if (arena)
			arena_release(arena);
		client_detached_errorf("out of memory mapping the context arena");
		return ELK_ERR_NOMEM;
	}
	if (!os_mutex_init(&ctx->lock))
	{
		arena_release(arena);
		client_detached_errorf("cannot create the context lock");
		return ELK_ERR_NOMEM;
	}
	ctx->arena      = arena;
	remote_hub_init(&ctx->remotes);
	*out = ctx;
	return ELK_OK;
}

elk_result_t
elk_create(elk_t** out)
{
	return context_create(out, ARENA_RESERVE_SIZE_DEFAULT);
}

void
elk_destroy(elk_t* ctx)
{
	if (!ctx)
		return;
	for (u32 i = 0; i < ELK_MAX_ENDPOINTS; i++)
	{
		if (ctx->endpoints[i] && ctx->endpoints[i]->in_use)
			elk_remove_endpoint(ctx->endpoints[i]);
	}
	tui_close(&ctx->tui);
	remote_hub_close(&ctx->remotes);
	os_mutex_destroy(&ctx->lock);
	arena_release(ctx->arena);	/* the context lives in its own arena */
}

static inline device_t*
find_device(const elk_t* ctx, u8 unit)
{
	for (u32 i = 0; i < ctx->device_count; i++)
	{
		if (ctx->devices[i]->unit_id == unit)
			return ctx->devices[i];
	}
	return NULL;
}

/** @brief Text for people about where a remote is, e.g. "tcp 127.0.0.1:4242". */
static inline void
describe_endpoint(const elk_client_options_t* o, char* out, size_t size)
{
	const char* mode = elk_transport_name(o->transport);

	if (transport_is(o->transport, TRANSPORT_SERIAL))
		snprintf(out, size, "%s %s", mode, o->path ? o->path : "");
	else
		snprintf(out, size, "%s%s %s:%u", mode, o->tls_enabled ? "+tls" : "",
			 o->address ? o->address : "127.0.0.1", o->port);
}

static elk_result_t	entry_fail(elk_t* ctx, elk_result_t code, const char* where);
static elk_result_t	remote_open(elk_t* ctx, const char* name, const elk_client_options_t* options,
				    uint8_t unit_id, elk_client_t** out);
static elk_result_t	remote_commit(elk_t* ctx, const char* name, const elk_client_options_t* options,
				      uint8_t unit_id, elk_client_t* client);

/* Makes @p dev a device of @p ctx: elk_add_device() and elk_load_config() both end here. */
static void
device_adopt(elk_t* ctx, device_t* dev)
{
	dev->owner      = ctx;
	dev->remote_ops = &ctx->remotes.ops;
	ctx->devices[ctx->device_count++] = dev;
}

#if WITH_CONFIG
static elk_result_t	load_config(elk_t* ctx, const char* text, const char* source);

elk_result_t
elk_load_config(elk_t* ctx, const char* path)
{
	arena_t*	scratch = ARENA_ALLOC();
	const char*	text;
	elk_result_t	result;
	LOCK(ctx);

	if (!scratch)
		return fail(ctx, ELK_ERR_NOMEM, "out of memory allocating scratch arena");
	text = path ? readfile(scratch, path) : NULL;
	result = text ? load_config(ctx, text, path) :
			fail(ctx, ELK_ERR_CONFIG, "cannot read file '%s'", path ? path : "(null)");
	arena_release(scratch);
	return result;
}

elk_result_t
elk_load_config_text(elk_t* ctx, const char* text)
{
	return load_config(ctx, text, NULL);
}

static elk_result_t
load_config(elk_t* ctx, const char* text, const char* source)
{
	config_t	loaded;
	arena_t*	scratch = ARENA_ALLOC();
	char		known[REMOTE_MAX][REMOTE_NAME_MAX];
	u8		known_mqtt = 0;
	elk_client_t*	clients[REMOTE_MAX] = { NULL };
	u32		pos;
	u32		remotes_before;
	elk_result_t	error   = ELK_ERR_CONFIG;
	LOCK(ctx);

	pos = arena_pos(ctx->arena);
	remotes_before = ctx->remotes.count;
	if (!scratch)
		return fail(ctx, ELK_ERR_NOMEM, "out of memory allocating scratch arena");
	for (u32 i = 0; i < ctx->remotes.count; i++)
	{
		memcpy(known[i], ctx->remotes.remotes[i]->name, REMOTE_NAME_MAX);
		if (ctx->remotes.remotes[i]->mqtt)
			known_mqtt |= (u8)(1u << i);
	}
	if (!text)
	{
		error = fail(ctx, ELK_ERR_INVALID, "config text is required");
		goto done;
	}
	if (!config_load(ctx->arena, scratch, text, source, (const char (*)[REMOTE_NAME_MAX])known,
			 ctx->remotes.count, known_mqtt, &loaded))
	{
		fail(ctx, ELK_ERR_CONFIG, "%s", loaded.error);
		goto done;
	}
	if (ctx->device_count + loaded.device_count > ENDPOINT_MAX_DEVICES)
	{
		fail(ctx, ELK_ERR_CONFIG, "too many devices (max %d per context)", ENDPOINT_MAX_DEVICES);
		goto done;
	}
	for (u32 i = 0; i < loaded.device_count; i++)
	{
		if (device_find_unit_conflict(ctx->devices, ctx->device_count, loaded.devices[i]))
		{
			fail(ctx, ELK_ERR_CONFIG, "unit id %u is already used by another device",
			     loaded.devices[i]->unit_id);
			goto done;
		}
	}
	for (u32 i = 0; i < loaded.device_count; i++)
	{
		const device_t*	dev = loaded.devices[i];
		u32		point = 0;
		u32		other_point = 0;
		const device_t*	owner = device_find_mqtt_clash(ctx->devices, ctx->device_count, dev,
								       dev->mqtt_prefix, &point, &other_point);

		if (owner)
		{
			char	path[DEVICE_MQTT_PATH_MAX];

			device_mqtt_path(dev->mqtt_prefix, dev->points[point].mqtt_topic, path);
			fail(ctx, ELK_ERR_CONFIG, "devices '%s' and '%s' publish the same mqtt topic '%s'",
			     owner->name, dev->name, path);
			goto done;
		}
	}
	for (u32 i = 0; i < loaded.device_count; i++)
	{
		const device_t*	clash = loaded.devices[i]->any_unit ?
			device_find_any_unit_clash(ctx->devices, ctx->device_count, loaded.devices[i]) : NULL;

		if (clash)
		{
			fail(ctx, ELK_ERR_CONFIG,
			     "devices '%s' and '%s' both set any-unit; only one device may answer every unit id",
			     clash->name, loaded.devices[i]->name);
			goto done;
		}
	}
	/* Open every client before the context takes any remote. */
	for (u32 i = 0; i < loaded.remote_count; i++)
	{
		const elk_remote_options_t*	r = &loaded.remotes[i];

		if (remote_open(ctx, r->name, &r->options, r->unit_id, &clients[i]) != ELK_OK)
		{
			char	where[REMOTE_NAME_MAX + 16];

			snprintf(where, sizeof(where), "remote '%s'", r->name);
			entry_fail(ctx, ELK_ERR_CONFIG, where);
			goto done;
		}
	}
	for (u32 i = 0; i < loaded.remote_count; i++)
	{
		const elk_remote_options_t*	r = &loaded.remotes[i];
		elk_client_t*			client = clients[i];

		clients[i] = NULL;
		if (remote_commit(ctx, r->name, &r->options, r->unit_id, client) != ELK_OK)
		{
			error = ELK_ERR_CONFIG;
			goto done;
		}
	}
	/* The terminal UI belongs to the context: a config turns it on even with no endpoint. */
	if (loaded.tui_ms &&
	    !tui_open(&ctx->tui, ctx->arena, loaded.tui_ms))
	{
		fail(ctx, ELK_ERR_NOMEM, "out of memory opening the terminal UI");
		goto done;
	}
	for (u32 i = 0; i < loaded.device_count; i++)
		device_adopt(ctx, loaded.devices[i]);
	ctx->config     = loaded;
	ctx->has_config = true;
	error = ELK_OK;

done:
	/* Give back what a rejected load took from the context: its remotes live in that arena. */
	if (error != ELK_OK)
	{
		remote_hub_truncate(&ctx->remotes, remotes_before);
		arena_pop_to(ctx->arena, pos);
	}
	for (u32 i = 0; i < REMOTE_MAX; i++)
		client_free(clients[i]);
	arena_release(scratch);
	return error;
}
#else
elk_result_t
elk_load_config(elk_t* ctx, const char* path)
{
	LOCK(ctx);
	(void)path;
	return fail(ctx, ELK_ERR_UNSUPPORTED, "built without config support");
}

elk_result_t
elk_load_config_text(elk_t* ctx, const char* text)
{
	LOCK(ctx);
	(void)text;
	return fail(ctx, ELK_ERR_UNSUPPORTED, "built without config support");
}
#endif

/**
 * @brief Validates a remote and opens its client into @p out; the context takes nothing yet.
 *        An mqtt remote has no client (the hub connects it), so @p out is NULL.
 */
static elk_result_t
remote_open(elk_t* ctx, const char* name, const elk_client_options_t* options, uint8_t unit_id,
	    elk_client_t** out)
{
	bool		serial;
	elk_result_t	result;

	*out = NULL;
	if (!name ||
	    !options)
		return fail(ctx, ELK_ERR_INVALID, "a remote needs a name and client options");
	serial = transport_is(options->transport, TRANSPORT_SERIAL);
	if (options->transport == ELK_TRANSPORT_MQTT)
	{
		if (!options->address ||
		    !options->address[0])
			return fail(ctx, ELK_ERR_INVALID, "an mqtt remote needs the broker address");
	}
	if (!serial &&
	    options->address &&
	    !os_ip_is_literal(options->address))
		return fail(ctx, ELK_ERR_INVALID,
			    "remote address '%s' must be an IP address (a name would be resolved while the endpoints wait)",
			    options->address);
	if (options->transport == ELK_TRANSPORT_MQTT)
	{
		if (options->tls_enabled ||
		    options->path ||
		    serial)
			return fail(ctx, ELK_ERR_INVALID, "an mqtt remote takes no serial or tls options");
	}
	else if (unit_id == 0 ||
		 (!transport_is(options->transport, TRANSPORT_MBAP) && unit_id > 247))
		return fail(ctx, ELK_ERR_INVALID, "remote unit id %u is outside the valid range", unit_id);
	if (ctx->remotes.count >= REMOTE_MAX)
		return fail(ctx, ELK_ERR_INVALID, "too many remotes (max %d per context)", ELK_MAX_REMOTES);
	if (options->transport == ELK_TRANSPORT_MQTT)
		return ELK_OK;
	result = elk_client_open(options, out);
	if (result != ELK_OK)
		return fail(ctx, result, "%s", elk_last_error(NULL));
	return ELK_OK;
}

/** @brief Adds a remote that remote_open() accepted; takes the client, which it closes on failure. */
static elk_result_t
remote_commit(elk_t* ctx, const char* name, const elk_client_options_t* options, uint8_t unit_id,
	      elk_client_t* client)
{
	char		endpoint[96];
	const char*	text;

	if (options->transport == ELK_TRANSPORT_MQTT)
	{
		u16	port = options->port ? options->port : 1883;

		snprintf(endpoint, sizeof(endpoint), "mqtt %s:%u", options->address, port);
		text = remote_hub_add_mqtt(&ctx->remotes, ctx->arena, name, options->address, port, 0,
					   ctx->devices, &ctx->device_count, endpoint);
	}
	else
	{
		describe_endpoint(options, endpoint, sizeof(endpoint));
		text = remote_hub_add(&ctx->remotes, ctx->arena, name, client, unit_id, endpoint);
	}
	if (text)
	{
		elk_client_close(client);
		return fail(ctx, text == REMOTE_NOMEM_TEXT ? ELK_ERR_NOMEM : ELK_ERR_INVALID,
			    "remote '%s': %s", name, text);
	}
	return ELK_OK;
}

elk_result_t
elk_context_add_remote(elk_t* ctx, const char* name, const elk_client_options_t* options,
			  uint8_t unit_id)
{
	elk_client_t*	client = NULL;
	elk_result_t	result;
	LOCK(ctx);

	result = remote_open(ctx, name, options, unit_id, &client);
	if (result != ELK_OK)
		return result;
	return remote_commit(ctx, name, options, unit_id, client);
}

size_t
elk_remote_count(const elk_t* ctx)
{
	LOCK(ctx);
	return remote_hub_live(&ctx->remotes);
}

elk_result_t
elk_remove_remote(elk_t* ctx, const char* name)
{
	u32 index;
	LOCK(ctx);

	if (!ctx ||
	    !name)
		return ELK_ERR_INVALID;
	index = remote_hub_find(&ctx->remotes, name);
	if (index == REMOTE_MAX)
		return fail(ctx, ELK_ERR_INVALID, "no remote called '%s'", name);
	for (u32 i = 0; i < ctx->device_count; i++)
	{
		if (device_uses_remote(ctx->devices[i], (u8)index))
			return fail(ctx, ELK_ERR_INVALID, "remote '%s' is used by device '%s'; remove the device first",
				    name, ctx->devices[i]->name);
	}
	remote_hub_remove(&ctx->remotes, index);
	return ELK_OK;
}

static elk_result_t
fill_remote_info(const remote_t* r, elk_remote_info_t* out)
{
	u64 now = os_now_ms();

	memset(out, 0, sizeof(*out));
	snprintf(out->name, sizeof(out->name), "%s", r->name);
	snprintf(out->endpoint, sizeof(out->endpoint), "%s", r->endpoint);
	out->unit_id     = r->unit;
	out->ok          = r->ok;
	out->has_replied = r->ever;
	out->age_ms      = r->ever && now > r->last_ok_ms ? now - r->last_ok_ms : 0;
	out->sent        = r->sent;
	out->replied     = r->replied;
	out->failed      = r->failed;
	out->dropped     = r->dropped;
	out->queued      = r->count;
	snprintf(out->last_error, sizeof(out->last_error), "%s", r->error);
	return ELK_OK;
}

elk_result_t
elk_remote_info_at(const elk_t* ctx, size_t index, elk_remote_info_t* out)
{
	LOCK(ctx);

	if (!ctx ||
	    !out ||
	    index >= remote_hub_live(&ctx->remotes))
		return ELK_ERR_INVALID;
	return fill_remote_info(remote_hub_nth(&ctx->remotes, (u32)index), out);
}

elk_result_t
elk_remote_info(const elk_t* ctx, const char* name, elk_remote_info_t* out)
{
	u32 index;
	LOCK(ctx);

	if (!ctx ||
	    !name ||
	    !out)
		return ELK_ERR_INVALID;
	index = remote_hub_find(&ctx->remotes, name);
	if (index == REMOTE_MAX)
		return ELK_ERR_INVALID;
	return fill_remote_info(ctx->remotes.remotes[index], out);
}

elk_result_t
elk_remote_write(elk_t* ctx, const char* name, uint8_t unit, elk_space_t space,
		    uint32_t address, uint16_t value)
{
	u32	index;
	val_t	v;
	LOCK(ctx);

	if (!ctx ||
	    !name)
		return ELK_ERR_INVALID;
	index = remote_hub_find(&ctx->remotes, name);
	if (index == REMOTE_MAX)
		return fail(ctx, ELK_ERR_INVALID, "unknown remote '%s'", name);
	if (ctx->remotes.remotes[index]->mqtt)
		return fail(ctx, ELK_ERR_INVALID, "remote '%s' is an mqtt publisher; it takes no Modbus requests", name);
	if ((space != ELK_COIL && space != ELK_HOLDING) ||
	    address > 0xFFFF ||
	    unit > 247)
		return fail(ctx, ELK_ERR_INVALID,
			    "a remote write needs a coil or holding register at 0-65535 and a unit of 0-247");
	v = space == ELK_COIL ? (val_t){ .type = VAL_BOOL, .b = value != 0 } :
				   (val_t){ .type = VAL_NUM, .n = value };
	if (!ctx->remotes.ops.write(ctx->remotes.ops.hub, (u8)index, unit, (space_kind_t)space, address, &v))
		return fail(ctx, ELK_ERR_INVALID, "remote '%s': request queue full", name);
	return ELK_OK;
}

elk_result_t
elk_remote_read(elk_t* ctx, const char* name, uint8_t unit, elk_space_t space,
		   uint32_t address, elk_device_t* dev, elk_space_t into_space,
		   uint32_t into_address)
{
	u32		index;
	u32		point;
	remote_dest_t	dest;
	LOCK(ctx);

	if (!ctx ||
	    !name ||
	    !dev ||
	    dev->owner != ctx)
		return ctx ? fail(ctx, ELK_ERR_INVALID, "a remote read needs a remote name and a device of the context") :
			     ELK_ERR_INVALID;
	index = remote_hub_find(&ctx->remotes, name);
	if (index == REMOTE_MAX)
		return fail(ctx, ELK_ERR_INVALID, "unknown remote '%s'", name);
	if (ctx->remotes.remotes[index]->mqtt)
		return fail(ctx, ELK_ERR_INVALID, "remote '%s' is an mqtt publisher; it takes no Modbus requests", name);
	if ((unsigned)space >= SPACE_COUNT ||
	    address > 0xFFFF ||
	    unit > 247)
		return fail(ctx, ELK_ERR_INVALID, "a remote read needs a table, an address of 0-65535 and a unit of 0-247");
	point = (unsigned)into_space < SPACE_COUNT ?
		device_find_point(dev, (space_kind_t)into_space, into_address) : DEVICE_MAX_POINTS;
	if (point == DEVICE_MAX_POINTS ||
	    dev->points[point].type == VT_STRING)
		return fail(ctx, ELK_ERR_INVALID, "the target must be the first address of a non-string point");
	if (space_is_bit((space_kind_t)space) != space_is_bit((space_kind_t)into_space))
		return fail(ctx, ELK_ERR_INVALID, "a bit is read into a coil or discrete input, a register into a register");
	dest = (remote_dest_t){ .dev = dev, .to_point = true, .host = true, .space = (u8)into_space,
				.address = into_address };
	if (!ctx->remotes.ops.read(ctx->remotes.ops.hub, (u8)index, unit, (space_kind_t)space, address, &dest))
		return fail(ctx, ELK_ERR_INVALID, "remote '%s': request queue full", name);
	return ELK_OK;
}

elk_result_t
elk_add_device(elk_t* ctx, const elk_protocol_ids_t* ids, const char* name, elk_device_t** out)
{
	device_t*	dev = NULL;
	LOCK(ctx);

	*out = NULL;
	if (!ids ||
	    ids->modbus.address > 255)
		return fail(ctx, ELK_ERR_INVALID, "a device needs an id with a Modbus unit id of 0-255");
	if (ids->mqtt &&
	    ids->mqtt[0] &&
	    !device_mqtt_prefix_ok(ids->mqtt))
		return fail(ctx, ELK_ERR_INVALID, "the mqtt prefix must be at most %d bytes without '+' or '#'",
			    DEVICE_MQTT_PREFIX_MAX - 1);
	if (ctx->device_count >= ENDPOINT_MAX_DEVICES)
		return fail(ctx, ELK_ERR_INVALID, "too many devices (max %d per context)", ENDPOINT_MAX_DEVICES);
	if (name &&
	    !name_ok(name, DEVICE_NAME_MAX))
		return fail(ctx, ELK_ERR_INVALID, "the device name must be 1 to %d lowercase letters, digits or '-'",
			    DEVICE_NAME_MAX - 1);
	for (u32 i = 0; name && i < ctx->device_count; i++)
	{
		if (strcmp(ctx->devices[i]->name, name) == 0)
			return fail(ctx, ELK_ERR_INVALID, "device name '%s' is already used", name);
	}
	if (ctx->spare_count)
	{
		dev = ctx->spare[--ctx->spare_count];
		device_reset(dev, os_now_ms());
	}
	else
		dev = device_new(ctx->arena, os_now_ms());
	if (!dev)
		return fail(ctx, ELK_ERR_NOMEM, "out of memory while creating a device");
	dev->unit_id = (u8)ids->modbus.address;
	if (ids->mqtt)
		strcpy(dev->mqtt_prefix, ids->mqtt);
	strcpy(dev->name, name ? name : "unnamed");
	device_adopt(ctx, dev);
	*out = dev;
	return ELK_OK;
}

elk_device_t*
elk_find_device(elk_t* ctx, uint8_t unit_id)
{
	LOCK(ctx);
	return find_device(ctx, unit_id);
}

elk_result_t
elk_device_add_endpoint(elk_device_t* dev, const char* id)
{
	elk_t*	ctx   = dev->owner;
	u32		count;
	const char*	error;
	LOCK(ctx);

	count = dev->endpoint_count;
	error = device_add_endpoint(dev, id);
	if (error)
		return fail(ctx, ELK_ERR_INVALID, "%s", error);
	if (dev->endpoint_count != count)
	{
		/* Another device with this unit id may already be served by `id`. */
		device_t* other = device_find_unit_conflict(ctx->devices, ctx->device_count, dev);

		if (other)
		{
			dev->endpoint_count = count;
			return fail(ctx, ELK_ERR_INVALID,
				    "unit id %u of device '%s' is already used by device '%s' on endpoint '%s'",
				    dev->unit_id, dev->name, other->name, id);
		}
		device_t* clash = dev->any_unit ?
			device_find_any_unit_clash(ctx->devices, ctx->device_count, dev) : NULL;

		if (clash)
		{
			dev->endpoint_count = count;
			return fail(ctx, ELK_ERR_INVALID,
				    "devices '%s' and '%s' both answer every unit id on endpoint '%s'",
				    clash->name, dev->name, id);
		}
	}
	return ELK_OK;
}

elk_result_t
elk_device_remove_endpoint(elk_device_t* dev, const char* id)
{
	elk_t*	ctx = dev ? dev->owner : NULL;
	LOCK(ctx);

	if (!dev ||
	    !id)
		return ELK_ERR_INVALID;
	if (!device_bound_to(dev, id))
		return fail(ctx, ELK_ERR_INVALID, "device '%s' is not assigned to endpoint '%s'", dev->name, id);
	for (u32 i = 0; i < ELK_MAX_ENDPOINTS; i++)
	{
		const elk_endpoint_t*	endpoint = ctx->endpoints[i];

		for (u32 d = 0; endpoint && endpoint->in_use && d < endpoint->device_count; d++)
		{
			if (endpoint->devices[d] == dev &&
			    strcmp(endpoint->strings.id, id) == 0)
				return fail(ctx, ELK_ERR_INVALID,
					    "endpoint '%s' serves device '%s'; remove the endpoint first", id, dev->name);
		}
	}
	device_remove_endpoint(dev, id);
	return ELK_OK;
}

elk_device_t*
elk_endpoint_device_at(const elk_endpoint_t* endpoint, size_t index)
{
	LOCK(endpoint ? endpoint->ctx : NULL);

	return endpoint && endpoint->in_use && index < endpoint->device_count ? endpoint->devices[index] : NULL;
}

const char*
elk_device_endpoint_at(const elk_device_t* dev, size_t index)
{
	LOCK(dev ? dev->owner : NULL);

	return index < dev->endpoint_count ? dev->endpoints[index] : NULL;
}

size_t
elk_device_count(const elk_t* ctx)
{
	LOCK(ctx);
	return ctx->device_count;
}

elk_device_t*
elk_device_at(elk_t* ctx, size_t index)
{
	LOCK(ctx);
	return index < ctx->device_count ? ctx->devices[index] : NULL;
}

elk_result_t
elk_remove_device(elk_device_t* dev)
{
	elk_t*	ctx = dev ? dev->owner : NULL;
	u32	index = 0;
	LOCK(ctx);

	if (!dev ||
	    !ctx)
		return ELK_ERR_INVALID;
	while (index < ctx->device_count &&
	       ctx->devices[index] != dev)
		index++;
	if (index == ctx->device_count)
		return fail(ctx, ELK_ERR_INVALID, "the device is not (or no longer) in the context");
	for (u32 i = 0; i < ELK_MAX_ENDPOINTS; i++)
	{
		const elk_endpoint_t*	endpoint = ctx->endpoints[i];

		for (u32 d = 0; endpoint && endpoint->in_use && d < endpoint->device_count; d++)
		{
			if (endpoint->devices[d] == dev)
				return fail(ctx, ELK_ERR_INVALID,
					    "device '%s' is served by an open endpoint; remove the endpoint first",
					    dev->name);
		}
	}
	remote_hub_forget_device(&ctx->remotes, dev);
	for (u32 i = index + 1; i < ctx->device_count; i++)
		ctx->devices[i - 1] = ctx->devices[i];
	ctx->devices[--ctx->device_count] = NULL;
	if (ctx->spare_count < ENDPOINT_MAX_DEVICES)
		ctx->spare[ctx->spare_count++] = dev;
	return ELK_OK;
}

bool
elk_device_info(const elk_device_t* dev, elk_device_info_t* out)
{
	LOCK(dev ? dev->owner : NULL);

	if (!dev || !out)
		return false;
	memset(out, 0, sizeof(*out));
	out->name    = dev->name;
	out->unit_id = dev->unit_id;
	out->any_unit = dev->any_unit;
	for (u32 i = 0; i < dev->point_count; i++)
	{
		if (dev->points[i].space != SPACE_NONE)
			out->point_count[dev->points[i].space]++;
	}
	for (u32 i = 0; i < FAULT_KIND_COUNT; i++)
	{
		const fault_t* fault = &dev->faults.by_kind[i];

		if ((dev->faults.present & FAULT_BIT(i)) == 0)
			continue;
		out->faults[i].present        = true;
		out->faults[i].scheduled      = fault->schedule_id != 0;
		out->faults[i].percent        = fault->percent;
		out->faults[i].delay_ms       = fault->delay_ms;
		out->faults[i].code = fault->error_code;
	}
	out->function_count = dev->function_count;
	for (u32 i = 0; i < dev->function_count; i++)
	{
		out->functions[i].id.modbus = dev->functions[i].modbus_code;
		out->functions[i].name = dev->functions[i].name;
	}
	if (dev->gateway &&
	    dev->owner &&
	    dev->gateway_remote < dev->owner->remotes.count)
	{
		out->gateway      = dev->owner->remotes.remotes[dev->gateway_remote]->name;
		out->gateway_unit = dev->gateway_unit;
	}
	return true;
}

/** @brief A point's callback and its user pointer, the `user` of the trampoline. */
struct point_hook_t
{
	elk_point_fn	fn;
	void*		user;
};

/* Device-level callback: maps the layer-neutral access onto the public one. */
static void
point_trampoline(void* user, device_t* dev, const device_access_t* in)
{
	const struct point_hook_t*	hook   = user;
	elk_access_t			access = {
		.kind          = in->write ? ELK_ACCESS_WRITE : ELK_ACCESS_READ,
		.space         = (elk_space_t)in->space,
		.address       = in->address,
		.count         = in->count,
		.values        = in->values,
		.function_code = in->function_code,
		.target        = (elk_access_target_t)in->target,
		.file          = in->file_no,
		.node          = in->node_id,
		.subindex      = in->subindex,
		.index         = in->index,
		.data          = in->data,
		.data_len      = in->data_len,
	};

	hook->fn(hook->user, dev, &access);
}

/**
 * @brief Installs (or, with @p fn NULL, removes) one point callback, keeping the holder across
 *        replacements and the device's point_hooks counter in step. The context lock is held.
 */
static elk_result_t
point_hook_install(device_t* dev, device_point_fn* slot_fn, void** slot_user,
		   elk_point_fn fn, void* user)
{
	struct point_hook_t*	hook = NULL;

	if (!fn)
	{
		/* The holder stays in the slot, unused, for the next install: the arena never frees. */
		if (*slot_fn)
			dev->point_hooks--;
		*slot_fn = NULL;
		return ELK_OK;
	}
	hook = *slot_user ? *slot_user
		: ARENA_PUSH_ARRAY_ALIGNED(dev->arena, struct point_hook_t, 1, _Alignof(struct point_hook_t));
	if (!hook)
		return fail(dev->owner, ELK_ERR_NOMEM, "out of memory while installing the callback");
	hook->fn   = fn;
	hook->user = user;
	if (!*slot_fn)
		dev->point_hooks++;
	*slot_fn   = point_trampoline;
	*slot_user = hook;
	return ELK_OK;
}

/**
 * @brief Sets or clears the on-read or on-write callback of the point that starts at
 *        @p address; the context lock is held.
 */
static elk_result_t
point_on_event(elk_device_t* dev, elk_space_t space, uint32_t address,
	       action_event_t event, elk_point_fn fn, void* user)
{
	elk_t*	ctx = dev ? dev->owner : NULL;
	u32	index = 0;
	LOCK(ctx);

	if (!dev ||
	    (unsigned)space >= SPACE_COUNT)
		return fail(ctx, ELK_ERR_INVALID, "a device and a valid table are required");
	index = device_find_point(dev, (space_kind_t)space, address);
	if (index == DEVICE_MAX_POINTS)
		return fail(ctx, ELK_ERR_INVALID, "no point starts at %s %u",
			    space_name((space_kind_t)space), address);
	if (event == ACTION_ON_READ)
		return point_hook_install(dev, &dev->points[index].on_read,
					  &dev->points[index].on_read_user, fn, user);
	return point_hook_install(dev, &dev->points[index].on_write,
				  &dev->points[index].on_write_user, fn, user);
}

bool
elk_device_point_at(const elk_device_t* dev, uint32_t index, elk_point_t* out)
{
	const point_t*	point;
	LOCK(dev ? dev->owner : NULL);

	if (!dev ||
	    !out ||
	    index >= dev->point_count)
		return false;
	point = &dev->points[index];
	memset(out, 0, sizeof(*out));
	out->id.modbus.space   = (elk_space_t)point->space;
	out->id.modbus.address = point->address;
	out->id.mqtt           = point->mqtt_topic;
	out->type        = (elk_value_type_t)point->type;
	out->word_order  = (elk_word_order_t)point->order;
	if (point->has_range)
	{
		/* The start is the static value; a point with its own start (ramp, sine, lag) reports 0. */
		f64	min   = point->range_min;
		f64	max   = point->range_max;
		f64	start = point->kind == POINT_STATIC ||
				(point->kind == POINT_MODEL &&
				 point->model.shape == MODEL_BASE) ? point->static_value : 0;

		out->type = (elk_value_type_t)((unsigned)out->type | ELK_RANGED);
		switch (point->type)
		{
		case VT_U16: { out->range.as_u16 = (__typeof__(out->range.as_u16)){ (uint16_t)min, (uint16_t)max, (uint16_t)start }; } break;
		case VT_S16: { out->range.as_s16 = (__typeof__(out->range.as_s16)){ (int16_t)min, (int16_t)max, (int16_t)start }; } break;
		case VT_U32: { out->range.as_u32 = (__typeof__(out->range.as_u32)){ (uint32_t)min, (uint32_t)max, (uint32_t)start }; } break;
		case VT_S32: { out->range.as_s32 = (__typeof__(out->range.as_s32)){ (int32_t)min, (int32_t)max, (int32_t)start }; } break;
		case VT_F32: { out->range.as_f32 = (__typeof__(out->range.as_f32)){ (float)min, (float)max, (float)start }; } break;
		case VT_F64: { out->range.as_f64 = (__typeof__(out->range.as_f64)){ min, max, start }; } break;
		case VT_U64: { out->range.as_u64 = (__typeof__(out->range.as_u64)){ (uint64_t)min, (uint64_t)max, (uint64_t)start }; } break;
		case VT_S64: { out->range.as_s64 = (__typeof__(out->range.as_s64)){ (int64_t)min, (int64_t)max, (int64_t)start }; } break;
		case VT_BOOL:
		case VT_STRING: break;
		default: { INVALID_CODE_PATH; } break;
		}
	}
	out->byte_order  = (elk_byte_order_t)point->byte_order;
	switch (point->kind)
	{
	case POINT_RAMP: { out->kind = ELK_POINT_RAMP; } break;
	case POINT_CLOCK: { out->kind = ELK_POINT_CLOCK; } break;
	case POINT_MACHINE: { out->kind = ELK_POINT_MACHINE; } break;
	case POINT_MODEL:
	{
		out->kind = point->model.shape == MODEL_SINE ? ELK_POINT_SINE :
			    point->model.shape == MODEL_LAG  ? ELK_POINT_LAG : ELK_POINT_MODEL;
	} break;
	default: { out->kind = ELK_POINT_STATIC; } break;
	}
	if (point->model.shape == MODEL_SINE)
	{
		out->sine.offset    = point->model.offset;
		out->sine.amplitude = point->model.amplitude;
		out->sine.period_ms = point->model.period_ms;
		out->sine.phase_deg = point->model.phase_deg;
	}
	if (point->model.shape == MODEL_LAG)
	{
		out->lag.target_is_point = point->model.target_is_point;
		out->lag.target          = point->model.target_value;
		out->lag.target_space    = (elk_space_t)point->model.target_space;
		out->lag.target_address  = point->model.target_address;
		out->lag.tau_ms          = point->model.tau_ms;
		out->lag.has_initial     = point->model.has_initial;
		out->lag.initial         = point->model.initial;
		out->lag.gain            = point->model.gain;
		out->lag.offset          = point->model.offset;
	}
	out->noise.amplitude = point->model.noise.amplitude;
	out->noise.every_ms  = point->model.noise.every_ms;
	out->noise.gaussian  = point->model.noise.gaussian;
	out->degradation.after_ms              = point->model.degradation.after_ms;
	out->degradation.drift_per_hour        = point->model.degradation.drift_per_hour;
	out->degradation.noise_growth_per_hour = point->model.degradation.noise_growth_per_hour;
	out->degradation.has_stuck             = point->model.degradation.has_stuck;
	out->degradation.stuck_after_ms        = point->model.degradation.stuck_after_ms;
	out->degradation.has_fail              = point->model.degradation.has_fail;
	out->degradation.fail_after_ms         = point->model.degradation.fail_after_ms;
	out->length      = point->length;
	out->read_only   = point->read_only;
	out->clock_field = (elk_clock_field_t)point->clock_field;
	out->clock_utc   = point->clock_utc;
	out->note        = point->note;
	out->unit        = point->unit;
	out->name        = point->name;
	out->readable    = point->readable;
	if (point->on_read)
	{
		const struct point_hook_t* hook = point->on_read_user;

		out->on_read      = hook->fn;
		out->on_read_user = hook->user;
	}
	if (point->on_write)
	{
		const struct point_hook_t* hook = point->on_write_user;

		out->on_write      = hook->fn;
		out->on_write_user = hook->user;
	}
	return true;
}

bool
elk_device_action_at(const elk_device_t* dev, uint32_t index, elk_action_t* out)
{
	const action_instance_t* inst;
	LOCK(dev ? dev->owner : NULL);

	inst = device_action_at(dev, index);

	if (!inst || !out)
		return false;
	memset(out, 0, sizeof(*out));
	out->space       = (elk_space_t)inst->space;
	out->address     = inst->address;
	out->on_write    = inst->event == ACTION_ON_WRITE;
	out->name        = inst->name;
	out->param_count = inst->param_count;
	for (u32 i = 0; i < inst->param_count && i < ARRAY_COUNT(out->params); i++)
	{
		out->params[i].name    = inst->defs[i].name;
		out->params[i].is_bool = inst->vars[i].type == VAL_BOOL;
		out->params[i].flag    = inst->vars[i].b;
		out->params[i].number  = inst->vars[i].n;
	}
	return true;
}

elk_result_t
elk_device_set_action_param(elk_device_t* dev, elk_space_t space, uint32_t address,
			       bool on_write, const char* name, double value)
{
	elk_t*	ctx = dev ? dev->owner : NULL;
	action_event_t	event = on_write ? ACTION_ON_WRITE : ACTION_ON_READ;
	val_t		current = { 0 };
	val_t		next = { 0 };
	LOCK(ctx);

	if (!dev ||
	    !name ||
	    (unsigned)space >= SPACE_COUNT)
		return fail(ctx, ELK_ERR_INVALID, "device, space and parameter name are required");
	if (!device_action_param_get(dev, (space_kind_t)space, address, event, name, &current))
	{
		return fail(ctx, ELK_ERR_INVALID, "no parameter '%s' on the %s action at %s %u", name,
			    on_write ? "on-write" : "on-read", space_name((space_kind_t)space), address);
	}
	if (!isfinite(value))
		return fail(ctx, ELK_ERR_INVALID, "parameter value must be a finite number");
	next.type = current.type;
	if (current.type == VAL_BOOL)
	{
		if (value != 0 &&
		    value != 1)
			return fail(ctx, ELK_ERR_INVALID, "boolean parameter '%s' takes 0 or 1", name);
		next.b = value != 0;
	}
	else
		next.n = value;
	device_action_param_set(dev, (space_kind_t)space, address, event, name, &next);
	return ELK_OK;
}

elk_result_t
elk_device_get_action_param(elk_device_t* dev, elk_space_t space, uint32_t address,
			       bool on_write, const char* name, double* out)
{
	elk_t*	ctx = dev ? dev->owner : NULL;
	val_t		v = { 0 };
	LOCK(ctx);

	if (!dev ||
	    !name ||
	    !out ||
	    (unsigned)space >= SPACE_COUNT)
		return fail(ctx, ELK_ERR_INVALID, "device, space, parameter name and output are required");
	if (!device_action_param_get(dev, (space_kind_t)space, address,
				     on_write ? ACTION_ON_WRITE : ACTION_ON_READ, name, &v))
	{
		return fail(ctx, ELK_ERR_INVALID, "no parameter '%s' on the %s action at %s %u", name,
			    on_write ? "on-write" : "on-read", space_name((space_kind_t)space), address);
	}
	*out = v.type == VAL_BOOL ? (v.b ? 1 : 0) : v.n;
	return ELK_OK;
}

uint64_t
elk_now_ms(void)
{
	return os_now_ms();
}

void
elk_rtu_timing(uint32_t baud, uint32_t frame_gap_ms, uint32_t* t35_us, uint32_t* gap_ms)
{
	if (t35_us)
		*t35_us = rtu_t35_us(baud);
	if (gap_ms)
		*gap_ms = rtu_effective_gap_ms(frame_gap_ms, baud);
}

/* Fails when a point of @p dev with @p topic would publish, under @p prefix, where a point of
 * another device of the context does. device_add_point() checks the points of @p dev itself. */
static elk_result_t
mqtt_topic_clash(elk_t* ctx, const device_t* dev, const char* prefix, const char* topic)
{
	char		path[DEVICE_MQTT_PATH_MAX];
	const device_t*	owner;
	u32		index = 0;

	if (!prefix[0])
		return ELK_OK;
	device_mqtt_path(prefix, topic, path);
	owner = device_mqtt_find(ctx->devices, ctx->device_count, path, dev, &index);
	if (owner)
		return fail(ctx, ELK_ERR_INVALID, "devices '%s' and '%s' would publish the same mqtt topic '%s'",
			    owner->name, dev->name, path);
	return ELK_OK;
}

elk_result_t
elk_device_add_point(elk_device_t* dev, const elk_point_t* in)
{
	elk_t*	ctx   = dev ? dev->owner : NULL;
	point_t		point = { 0 };
	const char*	error = NULL;
	LOCK(ctx);

	if (!dev ||
	    !in)
		return fail(ctx, ELK_ERR_INVALID, "device and point are required");
	if (dev->gateway)
		return fail(ctx, ELK_ERR_INVALID, "device '%s' is a gateway, it has no points", dev->name);
	if (in->id.modbus.space == ELK_SPACE_NONE &&
	    (in->on_read ||
	     in->on_write))
		return fail(ctx, ELK_ERR_INVALID,
			    "on_read and on_write need a Modbus mapping: no client can read or write an unmapped point");
	error = point_from_public(in, &point);
	if (error)
		return fail(ctx, ELK_ERR_INVALID, "%s", error);
	if (point.mqtt_topic &&
	    point.mqtt_topic[0] &&
	    device_mqtt_topic_ok(point.mqtt_topic) &&
	    mqtt_topic_clash(ctx, dev, dev->mqtt_prefix, point.mqtt_topic) != ELK_OK)
		return ELK_ERR_INVALID;
	error = device_add_point(dev, &point);
	if (error)
		return fail(ctx, ELK_ERR_INVALID, "%s %u: %s", space_name(point.space),
			    point.address, error);
	if (in->on_read ||
	    in->on_write)
	{
		point_t*	stored = &dev->points[dev->point_count - 1];
		elk_result_t	result = point_hook_install(dev, &stored->on_read,
							    &stored->on_read_user,
							    in->on_read, in->on_read_user);

		if (result != ELK_OK)
			return result;
		return point_hook_install(dev, &stored->on_write, &stored->on_write_user,
					  in->on_write, in->on_write_user);
	}
	return ELK_OK;
}

elk_fault_t
elk_fault_defaults(elk_fault_kind_t kind)
{
	(void)kind;
	return (elk_fault_t){ .percent = 100, .mode = ELK_CORRUPT_PDU };
}

/* Maps the public fault of one kind onto a fault_t, checking what does not depend on a mode. */
static elk_result_t
fault_from_public(elk_t* ctx, elk_fault_kind_t kind, const elk_fault_t* in, fault_t* fault)
{
	if (kind != ELK_FAULT_DELAY &&
	    kind != ELK_FAULT_RESTART &&
	    in->delay_ms != 0)
		return fail(ctx, ELK_ERR_INVALID, "delay_ms is only valid for kind delay and restart");
	if (kind != ELK_FAULT_ERROR &&
	    in->code != 0)
		return fail(ctx, ELK_ERR_INVALID, "code is only valid for kind error");
	if (in->schedule_count > ELK_FAULT_MAX_STEPS)
		return fail(ctx, ELK_ERR_INVALID, "a schedule has at most %d steps", ELK_FAULT_MAX_STEPS);
	if (in->schedule_count != 0 &&
	    in->percent != 0)
		return fail(ctx, ELK_ERR_INVALID, "percent cannot be combined with a schedule");
	if ((unsigned)in->mode > ELK_CORRUPT_CHECKSUM)
		return fail(ctx, ELK_ERR_INVALID, "invalid corrupt mode");
	*fault = (fault_t){ 0 };
	fault->delay_ms       = in->delay_ms;
	fault->error_code = in->code;
	fault->percent        = in->schedule_count != 0 ? 100 : in->percent;
	fault->corrupt_mode   = kind == ELK_FAULT_CORRUPT ? (fault_corrupt_mode_t)(in->mode + 1) :
				FAULT_CORRUPT_NONE;
	for (u32 i = 0; i < in->schedule_count; i++)
	{
		if (in->schedule[i].after_ms > 86400000 ||
		    in->schedule[i].count < 1 ||
		    in->schedule[i].count > 1000000)
			return fail(ctx, ELK_ERR_INVALID,
				    "schedule step %u: after_ms must be 0-86400000 and count 1-1000000", i + 1);
		fault->schedule[i] = (trigger_step_t){
			.after_ms = in->schedule[i].after_ms,
			.count    = in->schedule[i].count,
		};
	}
	if (in->schedule_count != 0)
	{
		fault->schedule_count = (u8)in->schedule_count;
		fault->schedule_id    = trigger_schedule_hash(fault->schedule_count, fault->schedule);
	}
	return ELK_OK;
}

elk_result_t
elk_device_set_fault(elk_device_t* dev, elk_fault_kind_t kind, const elk_fault_t* in)
{
	elk_t*	ctx   = dev ? dev->owner : NULL;
	fault_t		fault = { 0 };
	const char*	error = NULL;
	bool		any_endpoint = false;
	elk_result_t	result;
	LOCK(ctx);

	if (!dev ||
	    !in ||
	    (unsigned)kind >= FAULT_KIND_COUNT)
		return fail(ctx, ELK_ERR_INVALID, "device, fault and a valid fault kind are required");
	result = fault_from_public(ctx, kind, in, &fault);
	if (result != ELK_OK)
		return result;
	for (u32 i = 0; i < ELK_MAX_ENDPOINTS; i++)
	{
		const elk_endpoint_t*	endpoint = ctx->endpoints[i];
		elk_transport_t		mode;
		bool			serves = false;

		if (!endpoint ||
		    !endpoint->in_use)
			continue;
		for (u32 d = 0; d < endpoint->device_count; d++)
			serves = serves || endpoint->devices[d] == dev;
		if (!serves)
			continue;
		mode = endpoint->endpoint.transport;
		any_endpoint = true;
		error = fault_check((fault_kind_t)kind, &fault,
				    transport_is(mode, TRANSPORT_TCP), transport_is(mode, TRANSPORT_MBAP), false);
		if (error)
			return fail(ctx, ELK_ERR_INVALID, "%s", error);
	}
	if (!any_endpoint)
	{
		error = fault_check((fault_kind_t)kind, &fault, true, false, false);
		if (error)
			return fail(ctx, ELK_ERR_INVALID, "%s", error);
	}
	fault_set_install(&dev->faults, &dev->fault_runtime, (fault_kind_t)kind, &fault);
	return ELK_OK;
}

elk_result_t
elk_device_clear_fault(elk_device_t* dev, elk_fault_kind_t kind)
{
	elk_t*	ctx = dev ? dev->owner : NULL;
	LOCK(ctx);

	if (!dev ||
	    (unsigned)kind >= FAULT_KIND_COUNT)
		return fail(ctx, ELK_ERR_INVALID, "device and a valid fault kind are required");
	if (!fault_set_remove(&dev->faults, &dev->fault_runtime, (fault_kind_t)kind))
		return fail(ctx, ELK_ERR_INVALID, "fault is not set");
	return ELK_OK;
}

/* Maps a public endpoint fault and checks it against the transport of the endpoint. */
static elk_result_t
endpoint_fault_from_public(elk_t* ctx, elk_transport_t transport, elk_fault_kind_t kind,
			   const elk_fault_t* in, fault_t* fault)
{
	const char*	error;
	elk_result_t	result;

	if (in->mode != ELK_CORRUPT_PDU)
		return fail(ctx, ELK_ERR_INVALID, "an endpoint fault corrupts bytes: only corrupt mode pdu applies");
	result = fault_from_public(ctx, kind, in, fault);
	if (result != ELK_OK)
		return result;
	error = endpoint_check_fault(transport, (fault_kind_t)kind, fault);
	if (error)
		return fail(ctx, ELK_ERR_INVALID, "%s", error);
	return ELK_OK;
}

elk_result_t
elk_endpoint_set_fault(elk_endpoint_t* endpoint, elk_fault_kind_t kind, const elk_fault_t* in)
{
	elk_t*		ctx = endpoint ? endpoint->ctx : NULL;
	fault_t		fault = { 0 };
	const char*	error;
	elk_result_t	result;
	LOCK(ctx);

	if (!endpoint ||
	    !endpoint->in_use ||
	    !in)
		return fail(ctx, ELK_ERR_INVALID, "a running endpoint and a fault are required");
	if ((unsigned)kind >= FAULT_KIND_COUNT)
		return fail(ctx, ELK_ERR_INVALID,
			    "an endpoint fault is one of delay, drop, disconnect, corrupt or restart");
	result = endpoint_fault_from_public(ctx, endpoint->endpoint.transport, kind, in, &fault);
	if (result != ELK_OK)
		return result;
	error = endpoint_set_fault(&endpoint->endpoint, (fault_kind_t)kind, &fault);
	if (error)
		return fail(ctx, ELK_ERR_INVALID, "%s", error);
	return ELK_OK;
}

elk_result_t
elk_endpoint_clear_fault(elk_endpoint_t* endpoint, elk_fault_kind_t kind)
{
	elk_t*		ctx = endpoint ? endpoint->ctx : NULL;
	LOCK(ctx);

	if (!endpoint ||
	    !endpoint->in_use ||
	    (unsigned)kind >= FAULT_KIND_COUNT)
		return fail(ctx, ELK_ERR_INVALID, "a running endpoint and an endpoint fault kind are required");
	if (!endpoint_clear_fault(&endpoint->endpoint, (fault_kind_t)kind))
		return fail(ctx, ELK_ERR_INVALID, "endpoint fault is not set");
	return ELK_OK;
}

bool
elk_endpoint_fault(elk_endpoint_t* endpoint, elk_fault_kind_t kind, elk_fault_t* out)
{
	elk_t*		ctx = endpoint ? endpoint->ctx : NULL;
	fault_t		fault = { 0 };
	LOCK(ctx);

	if (!endpoint ||
	    !endpoint->in_use ||
	    !out ||
	    (unsigned)kind >= FAULT_KIND_COUNT)
		return false;
	if (!proto_control_endpoint_fault(&endpoint->endpoint.obs.link, (fault_kind_t)kind, &fault))
		return false;
	*out = (elk_fault_t){
		.percent        = fault.schedule_count ? 0 : fault.percent,
		.delay_ms       = fault.delay_ms,
		.mode           = ELK_CORRUPT_PDU,
		.schedule_count = fault.schedule_count,
	};
	for (u32 i = 0; i < fault.schedule_count; i++)
	{
		out->schedule[i].after_ms = fault.schedule[i].after_ms;
		out->schedule[i].count    = fault.schedule[i].count;
	}
	return true;
}

/** @brief The host's handler and user pointer of one custom fault, the `user` of its trampoline. */
struct custom_fault_holder_t
{
	elk_fault_fn	fn;
	void*		user;
};

/* Internal handler of a fault set through the API: maps the request onto the public types. */
static bool
custom_fault_trampoline(void* user, device_t* dev, const fault_target_t* in_target,
			const fault_request_t* request, bool fired)
{
	const struct custom_fault_holder_t*	holder = user;
	elk_fault_target_t			target;
	elk_access_t				access;

	if (holder == NULL ||
	    holder->fn == NULL ||
	    in_target == NULL ||
	    request == NULL)
		return false;
	target = (elk_fault_target_t){ .kind = (elk_fault_target_kind_t)in_target->kind };
	access = (elk_access_t){
		.kind          = ELK_ACCESS_READ,
		.space         = (elk_space_t)request->space,
		.address    = request->address,
		.count         = request->has_range ? request->count : 0,
		.function_code = request->fc,
		.target        = ELK_TARGET_TABLE,
	};

	switch (request->fc)
	{
	case FC_WRITE_SINGLE_COIL:
	case FC_WRITE_SINGLE_REGISTER:
	case FC_WRITE_MULTIPLE_COILS:
	case FC_WRITE_MULTIPLE_REGISTERS:
	case FC_MASK_WRITE_REGISTER:
	{
		access.kind = ELK_ACCESS_WRITE;
	} break;
	default: {} break;
	}
	if (!request->has_range)
	{
		access.space   = ELK_COIL;
		access.address = 0;
	}
	if (in_target->kind == FAULT_TARGET_POINT)
	{
		target.point.space   = (elk_space_t)in_target->space;
		target.point.address = in_target->address;
	}
	return holder->fn(holder->user, dev, &target, &access, fired) == ELK_OK;
}

elk_custom_fault_t
elk_custom_fault_defaults(void)
{
	elk_custom_fault_t out = { 0 };

	out.percent = 100;
	out.fire    = 1;
	return out;
}

elk_result_t
elk_device_set_custom_fault(elk_device_t* dev, const elk_custom_fault_t* in)
{
	elk_t*			ctx    = dev ? dev->owner : NULL;
	fault_custom_t			fault  = fault_custom_defaults();
	struct custom_fault_holder_t*	pool;
	struct custom_fault_holder_t*	holder = NULL;
	const char*			error;
	bool				replaces = false;
	LOCK(ctx);

	if (!dev ||
	    !in)
		return fail(ctx, ELK_ERR_INVALID, "device and custom fault are required");
	if (dev->custom_running)
		return fail(ctx, ELK_ERR_INVALID, "custom faults cannot be changed from a custom fault handler");
	if (!in->fn)
		return fail(ctx, ELK_ERR_INVALID, "a custom fault needs a handler");
	if (in->schedule_count > ELK_FAULT_MAX_STEPS ||
	    in->fc_count > ELK_CUSTOM_FAULT_MAX_FCS)
		return fail(ctx, ELK_ERR_INVALID, "too many schedule steps or function codes");
	if ((unsigned)in->target.kind >= ELK_FAULT_TARGET_COUNT)
		return fail(ctx, ELK_ERR_INVALID, "invalid custom fault target kind");
	memcpy(fault.name, in->name, sizeof(fault.name));
	fault.percent        = in->percent;
	fault.every          = in->every;
	fault.fire           = in->fire;
	fault.schedule_count = (u8)in->schedule_count;
	for (u32 i = 0; i < in->schedule_count; i++)
	{
		if (in->schedule[i].after_ms > 86400000 ||
		    in->schedule[i].count < 1 ||
		    in->schedule[i].count > 1000000)
			return fail(ctx, ELK_ERR_INVALID,
				    "schedule step %u: after_ms must be 0-86400000 and count 1-1000000", i + 1);
		fault.schedule[i] = (trigger_step_t){
			.after_ms = in->schedule[i].after_ms,
			.count    = in->schedule[i].count,
		};
	}
	fault.fc_count = (u8)in->fc_count;
	memcpy(fault.fcs, in->fcs, sizeof(fault.fcs));
	fault.address_filter = in->address_filter;
	fault.address_first  = in->address_first;
	fault.address_last   = in->address_last;
	fault.target.kind    = (fault_target_kind_t)in->target.kind;
	if (in->target.kind == ELK_FAULT_TARGET_POINT)
	{
		if ((unsigned)in->target.point.space >= SPACE_COUNT)
			return fail(ctx, ELK_ERR_INVALID, "invalid table in the custom fault target");
		fault.target.space   = (u8)in->target.point.space;
		fault.target.address = in->target.point.address;
	}
	fault.fn = custom_fault_trampoline;
	error = fault_custom_check(&fault);
	if (error)
		return fail(ctx, ELK_ERR_INVALID, "%s", error);
	if (fault.target.kind == FAULT_TARGET_POINT &&
	    device_find_point(dev, (space_kind_t)fault.target.space, fault.target.address) == DEVICE_MAX_POINTS)
		return fail(ctx, ELK_ERR_INVALID,
			    "the custom fault target is not the first address of a configured point");
	for (u32 i = 0; i < dev->custom_faults.count; i++)
	{
		const fault_custom_t* old = &dev->custom_faults.faults[i];

		if (strncmp(old->name, fault.name, FAULT_CUSTOM_NAME_MAX) == 0)
		{
			replaces = true;
			holder   = old->fn == custom_fault_trampoline ? old->user : NULL;
		}
	}
	if (!replaces &&
	    dev->custom_faults.count >= FAULT_MAX_CUSTOM)
		return fail(ctx, ELK_ERR_INVALID, "a device can have at most %d custom faults",
			    (int)FAULT_MAX_CUSTOM);
	/* One holder per installable fault, allocated on first use and handed out again after a clear. */
	if (!dev->custom_holders)
		dev->custom_holders = ARENA_PUSH_ARRAY_ALIGNED(dev->arena, struct custom_fault_holder_t,
							       FAULT_MAX_CUSTOM,
							       _Alignof(struct custom_fault_holder_t));
	pool = dev->custom_holders;
	if (!pool)
		return fail(ctx, ELK_ERR_NOMEM, "out of memory while installing the custom fault");
	for (u32 i = 0; !holder && i < FAULT_MAX_CUSTOM; i++)
	{
		bool used = false;

		for (u32 f = 0; f < dev->custom_faults.count; f++)
			used = used || dev->custom_faults.faults[f].user == &pool[i];
		if (!used)
			holder = &pool[i];
	}
	if (!holder)
		return fail(ctx, ELK_ERR_NOMEM, "no handler slot left for the custom fault");
	holder->fn   = in->fn;
	holder->user = in->user;
	fault.user   = holder;
	if (!device_install_custom_fault(dev, &fault))
		return fail(ctx, ELK_ERR_INVALID, "cannot install the custom fault");
	return ELK_OK;
}

elk_result_t
elk_device_clear_custom_fault(elk_device_t* dev, const char* name)
{
	elk_t*	ctx = dev ? dev->owner : NULL;
	LOCK(ctx);

	if (!dev ||
	    !name)
		return fail(ctx, ELK_ERR_INVALID, "device and custom fault name are required");
	if (dev->custom_running)
		return fail(ctx, ELK_ERR_INVALID, "custom faults cannot be changed from a custom fault handler");
	if (!device_remove_custom_fault(dev, name))
		return fail(ctx, ELK_ERR_INVALID, "the device has no custom fault named '%s'", name);
	return ELK_OK;
}

uint32_t
elk_device_custom_fault_count(const elk_device_t* dev)
{
	LOCK(dev ? dev->owner : NULL);

	return dev ? dev->custom_faults.count : 0;
}

bool
elk_device_custom_fault_at(const elk_device_t* dev, uint32_t index, elk_custom_fault_t* out)
{
	const fault_custom_t*	fault;
	LOCK(dev ? dev->owner : NULL);

	if (!dev ||
	    !out ||
	    index >= dev->custom_faults.count)
		return false;
	fault = &dev->custom_faults.faults[index];
	memset(out, 0, sizeof(*out));
	memcpy(out->name, fault->name, sizeof(out->name));
	out->percent        = fault->percent;
	out->every          = fault->every;
	out->fire           = fault->fire;
	out->schedule_count = fault->schedule_count;
	for (u32 i = 0; i < fault->schedule_count; i++)
	{
		out->schedule[i].after_ms = fault->schedule[i].after_ms;
		out->schedule[i].count    = fault->schedule[i].count;
	}
	out->fc_count = fault->fc_count;
	memcpy(out->fcs, fault->fcs, sizeof(out->fcs));
	out->address_filter = fault->address_filter;
	out->address_first  = fault->address_first;
	out->address_last   = fault->address_last;
	out->target.kind    = (elk_fault_target_kind_t)fault->target.kind;
	if (fault->target.kind == FAULT_TARGET_POINT)
	{
		out->target.point.space   = (elk_space_t)fault->target.space;
		out->target.point.address = fault->target.address;
	}
	if (fault->fn == custom_fault_trampoline)
	{
		const struct custom_fault_holder_t* holder = fault->user;

		out->fn   = holder->fn;
		out->user = holder->user;
	}
	return true;
}

elk_result_t
elk_device_read(elk_device_t* dev, elk_space_t space, uint32_t address,
		   uint32_t count, uint16_t* out)
{
	elk_t*	ctx = dev ? dev->owner : NULL;
	LOCK(ctx);

	if ((unsigned)space >= SPACE_COUNT ||
	    count == 0 ||
	    !out)
		return fail(ctx, ELK_ERR_INVALID, "invalid table, count or output buffer");
	device_tick(dev, os_now_ms());
	if (!device_read(dev, (space_kind_t)space, address, count, out))
		return fail(ctx, ELK_ERR_INVALID, "an address in %u..%u is undefined or out of range",
			    address, address + count - 1);
	return ELK_OK;
}

elk_result_t
elk_device_write(elk_device_t* dev, elk_space_t space, uint32_t address,
		    uint32_t count, const uint16_t* in)
{
	elk_t*	ctx = dev ? dev->owner : NULL;
	LOCK(ctx);

	if ((unsigned)space >= SPACE_COUNT ||
	    count == 0 ||
	    !in)
		return fail(ctx, ELK_ERR_INVALID, "invalid table, count or input buffer");
	if (space_is_bit((space_kind_t)space))
	{
		for (u32 i = 0; i < count; i++)
		{
			if (in[i] > 1)
				return fail(ctx, ELK_ERR_INVALID, "bit tables accept only 0 or 1");
		}
	}
	device_tick(dev, os_now_ms());
	if (!device_write_in_limits(dev, (space_kind_t)space, address, count, in))
		return fail(ctx, ELK_ERR_INVALID, "the write takes a point in %u..%u outside its range",
			    address, address + count - 1);
	if (!device_write(dev, (space_kind_t)space, address, count, in))
		return fail(ctx, ELK_ERR_INVALID,
			    "an address in %u..%u is undefined, out of range or driven by a machine or the host",
			    address, address + count - 1);
	return ELK_OK;
}

/** @brief Reads point @p index into @p out, in the type of the point. */
static elk_result_t
point_get(elk_t* ctx, device_t* dev, u32 index, elk_value_t* out, const char* what)
{
	const point_t*	point = NULL;
	val_t		val;
	f64		n = 0;

	if (!dev || !out)
		return fail(ctx, ELK_ERR_INVALID, "a device and an output pointer are required");
	if (index == DEVICE_MAX_POINTS)
		return fail(ctx, ELK_ERR_INVALID, "no point %s", what);
	point = &dev->points[index];
	out->type = (elk_value_type_t)point->type;
	if (point->type == VT_STRING)
	{
		if (!device_get_string(dev, point->space, point->address, out->text, out->text_size))
			return fail(ctx, ELK_ERR_INVALID, "the text of the point %s does not fit in the buffer", what);
		return ELK_OK;
	}
	if (!device_get_point_at(dev, index, &val))
		return fail(ctx, ELK_ERR_INVALID, "no point %s", what);
	n = val.type == VAL_BOOL ? (val.b ? 1.0 : 0.0) : val.n;
	switch (point->type)
	{
		case VT_BOOL: { out->value.as_bool = n != 0; } break;
		case VT_U16: { out->value.as_u16 = (u16)n; } break;
		case VT_S16: { out->value.as_s16 = (s16)n; } break;
		case VT_U32: { out->value.as_u32 = (u32)n; } break;
		case VT_S32: { out->value.as_s32 = (s32)n; } break;
		case VT_F32: { out->value.as_f32 = (float)n; } break;
		case VT_F64: { out->value.as_f64 = n; } break;
		case VT_U64: { out->value.as_u64 = n <= 0 ? 0 : (n >= 18446744073709551615.0 ? UINT64_MAX : (u64)n); } break;
		case VT_S64: { out->value.as_s64 = n >= 9223372036854775807.0 ? INT64_MAX : (n <= -9223372036854775808.0 ? INT64_MIN : (s64)n); } break;
		default: INVALID_CODE_PATH;
	}
	return ELK_OK;
}

/** @brief Checks @p in against point @p index and converts a numeric value to the library's form. */
static elk_result_t
point_value(elk_t* ctx, device_t* dev, u32 index, const elk_value_t* in, val_t* out, const char* what)
{
	const f64	limit = 9007199254740992.0;
	f64		n = 0;

	if (!dev || !in)
		return fail(ctx, ELK_ERR_INVALID, "a device and a value are required");
	if (index == DEVICE_MAX_POINTS)
		return fail(ctx, ELK_ERR_INVALID, "no point %s", what);
	if (dev->points[index].type == VT_STRING)
	{
		if (((unsigned)in->type & ELK_TYPE_MASK) != ELK_TYPE_STRING ||
		    !in->text)
			return fail(ctx, ELK_ERR_INVALID, "the point %s holds text", what);
		return ELK_OK;
	}
	switch ((elk_value_type_t)((unsigned)in->type & ELK_TYPE_MASK))
	{
		case ELK_TYPE_BOOL: { n = in->value.as_bool ? 1.0 : 0.0; } break;
		case ELK_TYPE_U16: { n = in->value.as_u16; } break;
		case ELK_TYPE_S16: { n = in->value.as_s16; } break;
		case ELK_TYPE_U32: { n = in->value.as_u32; } break;
		case ELK_TYPE_S32: { n = in->value.as_s32; } break;
		case ELK_TYPE_F32: { n = in->value.as_f32; } break;
		case ELK_TYPE_F64: { n = in->value.as_f64; } break;
		case ELK_TYPE_U64:
		{
			if (in->value.as_u64 > (u64)limit)
				return fail(ctx, ELK_ERR_INVALID, "an integer above 2^53 does not fit the point %s", what);
			n = (f64)in->value.as_u64;
		} break;
		case ELK_TYPE_S64:
		{
			if (in->value.as_s64 > (s64)limit ||
			    in->value.as_s64 < -(s64)limit)
				return fail(ctx, ELK_ERR_INVALID, "an integer above 2^53 does not fit the point %s", what);
			n = (f64)in->value.as_s64;
		} break;
		case ELK_TYPE_STRING: { return fail(ctx, ELK_ERR_INVALID, "the point %s is not text", what); } break;
		default: return fail(ctx, ELK_ERR_INVALID, "unknown value type %d", (int)in->type);
	}
	if (dev->points[index].type == VT_BOOL)
	{
		out->type = VAL_BOOL;
		out->b    = n != 0;
		return ELK_OK;
	}
	if (!device_value_in_limits(dev, index, n))
		return fail(ctx, ELK_ERR_INVALID, "the value is outside the range of the point %s", what);
	out->type = VAL_NUM;
	out->n    = n;
	return ELK_OK;
}

elk_result_t
elk_device_get_value(elk_device_t* dev, elk_space_t space, uint32_t address, elk_value_t* out)
{
	elk_t*	ctx = dev ? dev->owner : NULL;
	char	what[48];
	LOCK(ctx);

	if ((unsigned)space >= SPACE_COUNT)
		return fail(ctx, ELK_ERR_INVALID, "invalid table");
	device_tick(dev, os_now_ms());
	snprintf(what, sizeof(what), "starts at address %u", address);
	return point_get(ctx, dev, device_find_point(dev, (space_kind_t)space, address), out, what);
}

elk_result_t
elk_device_set_value(elk_device_t* dev, elk_space_t space, uint32_t address, const elk_value_t* value)
{
	elk_t*		ctx = dev ? dev->owner : NULL;
	val_t		val = { 0 };
	char		what[48];
	u32		index = 0;
	elk_result_t	result = ELK_OK;
	LOCK(ctx);

	if (!dev)
		return fail(ctx, ELK_ERR_INVALID, "a device is required");
	if ((unsigned)space >= SPACE_COUNT)
		return fail(ctx, ELK_ERR_INVALID, "invalid table");
	device_tick(dev, os_now_ms());
	snprintf(what, sizeof(what), "starts at address %u", address);
	index  = device_find_point(dev, (space_kind_t)space, address);
	result = point_value(ctx, dev, index, value, &val, what);
	if (result != ELK_OK)
		return result;
	if (dev->points[index].type == VT_STRING)
	{
		if (!device_set_string(dev, (space_kind_t)space, address, value->text))
			return fail(ctx, ELK_ERR_INVALID, "the text is longer than its registers (point at address %u)", address);
		return ELK_OK;
	}
	if (!device_set_point(dev, (space_kind_t)space, address, &val))
		return fail(ctx, ELK_ERR_INVALID, "no point %s", what);
	return ELK_OK;
}

elk_result_t
elk_device_get_point_value(elk_device_t* dev, const char* name, elk_value_t* out)
{
	elk_t*	ctx = dev ? dev->owner : NULL;
	char	what[DEVICE_POINT_NAME_MAX + 16];
	LOCK(ctx);

	if (!dev ||
	    !name)
		return fail(ctx, ELK_ERR_INVALID, "a device and a point name are required");
	device_tick(dev, os_now_ms());
	snprintf(what, sizeof(what), "named '%s'", name);
	return point_get(ctx, dev, device_find_point_named(dev, name), out, what);
}

elk_result_t
elk_device_set_point_value(elk_device_t* dev, const char* name, const elk_value_t* value)
{
	elk_t*		ctx = dev ? dev->owner : NULL;
	val_t		val = { 0 };
	char		what[DEVICE_POINT_NAME_MAX + 16];
	u32		index = 0;
	elk_result_t	result = ELK_OK;
	LOCK(ctx);

	if (!dev ||
	    !name)
		return fail(ctx, ELK_ERR_INVALID, "a device and a point name are required");
	device_tick(dev, os_now_ms());
	snprintf(what, sizeof(what), "named '%s'", name);
	index  = device_find_point_named(dev, name);
	result = point_value(ctx, dev, index, value, &val, what);
	if (result != ELK_OK)
		return result;
	if (dev->points[index].type == VT_STRING)
	{
		if (!device_set_string(dev, dev->points[index].space, dev->points[index].address, value->text))
			return fail(ctx, ELK_ERR_INVALID, "the text is longer than its registers (point %s)", what);
		return ELK_OK;
	}
	if (!device_set_point_host_at(dev, index, &val))
		return fail(ctx, ELK_ERR_INVALID, "no point %s", what);
	return ELK_OK;
}

/** @brief The host's hook and user pointer of one device, the `user` of its trampoline. */
struct access_hook_t
{
	elk_access_fn fn;
	void*		user;
};

/* Device-level hook: maps the layer-neutral access onto the public one. */
static u8
access_trampoline(void* user, device_t* dev, const device_access_t* in)
{
	const struct access_hook_t*	hook   = user;
	elk_access_t			access = {
		.kind          = in->write ? ELK_ACCESS_WRITE : ELK_ACCESS_READ,
		.space         = (elk_space_t)in->space,
		.address    = in->address,
		.count         = in->count,
		.values        = in->values,
		.function_code = in->function_code,
		.target        = (elk_access_target_t)in->target,
		.file          = in->file_no,
		.node          = in->node_id,
		.subindex      = in->subindex,
		.index         = in->index,
		.data          = in->data,
		.data_len      = in->data_len,
	};

	return hook->fn(hook->user, dev, &access);
}

/** @brief The host's post-write hook and user pointer of one device, the `user` of its trampoline. */
struct written_hook_t
{
	elk_written_fn fn;
	void*		user;
};

static void
written_trampoline(void* user, device_t* dev, const device_access_t* in)
{
	const struct written_hook_t*	hook   = user;
	elk_access_t			access = {
		.kind          = ELK_ACCESS_WRITE,
		.space         = (elk_space_t)in->space,
		.address    = in->address,
		.count         = in->count,
		.values        = in->values,
		.function_code = in->function_code,
		.target        = (elk_access_target_t)in->target,
		.file          = in->file_no,
	};

	hook->fn(hook->user, dev, &access);
}

elk_result_t
elk_device_add_file_record(elk_device_t* dev, uint16_t file, uint16_t record, uint16_t count,
			      const uint16_t* values)
{
	elk_t*	ctx   = dev ? dev->owner : NULL;
	const char*	error = NULL;
	LOCK(ctx);

	if (!dev ||
	    !values)
		return fail(ctx, ELK_ERR_INVALID, "device and values are required");
	error = device_add_file_record(dev, file, record, count, values);
	return error ? fail(ctx, ELK_ERR_INVALID, "%s", error) : ELK_OK;
}

elk_result_t
elk_device_read_file_records(elk_device_t* dev, uint16_t file, uint16_t record, uint16_t count,
				uint16_t* out)
{
	elk_t*	ctx = dev ? dev->owner : NULL;
	LOCK(ctx);
	if (!dev ||
	    !out)
		return fail(ctx, ELK_ERR_INVALID, "device and output buffer are required");
	if (!device_read_file_records(dev, file, record, count, out))
		return fail(ctx, ELK_ERR_INVALID,
			    "file %u records %u..%u are not all defined", file, record, record + count - 1);
	return ELK_OK;
}

elk_result_t
elk_device_write_file_records(elk_device_t* dev, uint16_t file, uint16_t record, uint16_t count,
				 const uint16_t* values)
{
	elk_t*	ctx = dev ? dev->owner : NULL;
	LOCK(ctx);
	if (!dev ||
	    !values)
		return fail(ctx, ELK_ERR_INVALID, "device and values are required");
	if (!device_write_file_records(dev, file, record, count, values))
		return fail(ctx, ELK_ERR_INVALID,
			    "file %u records %u..%u are not all defined", file, record, record + count - 1);
	return ELK_OK;
}

elk_result_t
elk_device_add_fifo(elk_device_t* dev, uint16_t address, uint16_t count, const uint16_t* values)
{
	elk_t*	ctx   = dev ? dev->owner : NULL;
	const char*	error = NULL;
	LOCK(ctx);

	if (!dev ||
	    (count > 0 && !values))
		return fail(ctx, ELK_ERR_INVALID, "device and values are required");
	error = device_add_fifo(dev, address, count, values);
	return error ? fail(ctx, ELK_ERR_INVALID, "%s", error) : ELK_OK;
}

elk_result_t
elk_device_set_fifo(elk_device_t* dev, uint16_t address, uint16_t count, const uint16_t* values)
{
	elk_t*	ctx = dev ? dev->owner : NULL;
	LOCK(ctx);
	if (!dev ||
	    (count > 0 && !values))
		return fail(ctx, ELK_ERR_INVALID, "device and values are required");
	if (!device_set_fifo(dev, address, count, values))
		return fail(ctx, ELK_ERR_INVALID,
			    "no FIFO is defined at address %u, or it cannot hold %u values", address, count);
	return ELK_OK;
}

elk_result_t
elk_device_add_canopen_object(elk_device_t* dev, uint8_t node, uint16_t index, uint8_t subindex,
				 uint16_t length, const uint8_t* data)
{
	elk_t*	ctx   = dev ? dev->owner : NULL;
	const char*	error = NULL;
	LOCK(ctx);

	if (!dev ||
	    !data)
		return fail(ctx, ELK_ERR_INVALID, "device and data are required");
	error = device_add_canopen_object(dev, node, index, subindex, length, data);
	return error ? fail(ctx, ELK_ERR_INVALID, "%s", error) : ELK_OK;
}

elk_result_t
elk_device_read_canopen(elk_device_t* dev, uint8_t node, uint16_t index, uint8_t subindex,
			   uint16_t offset, uint16_t count, uint8_t* out)
{
	elk_t*	ctx = dev ? dev->owner : NULL;
	LOCK(ctx);
	if (!dev ||
	    !out)
		return fail(ctx, ELK_ERR_INVALID, "device and output buffer are required");
	if (!device_canopen_read(dev, node, index, subindex, offset, count, out))
		return fail(ctx, ELK_ERR_INVALID,
			    "CANopen object %u:%04X:%u does not exist or the range is outside its length",
			    node, index, subindex);
	return ELK_OK;
}

elk_result_t
elk_device_write_canopen(elk_device_t* dev, uint8_t node, uint16_t index, uint8_t subindex,
			    uint16_t offset, uint16_t count, const uint8_t* data)
{
	elk_t*	ctx = dev ? dev->owner : NULL;
	LOCK(ctx);
	if (!dev ||
	    !data)
		return fail(ctx, ELK_ERR_INVALID, "device and data are required");
	if (!device_canopen_write(dev, node, index, subindex, offset, count, data))
		return fail(ctx, ELK_ERR_INVALID,
			    "CANopen object %u:%04X:%u does not exist or the range is outside its length",
			    node, index, subindex);
	return ELK_OK;
}

elk_result_t
elk_device_set_gateway(elk_device_t* dev, const char* remote, uint8_t unit)
{
	elk_t*	ctx   = dev ? dev->owner : NULL;
	u32		index = REMOTE_MAX;
	LOCK(ctx);

	if (!ctx)
		return fail(ctx, ELK_ERR_INVALID, "a device is required");
	if (!remote)
	{
		dev->gateway      = false;
		dev->gateway_unit = 0;
		return ELK_OK;
	}
	index = remote_hub_find(&ctx->remotes, remote);
	if (index == REMOTE_MAX)
		return fail(ctx, ELK_ERR_INVALID, "unknown remote '%s'", remote);
	if (ctx->remotes.remotes[index]->mqtt)
		return fail(ctx, ELK_ERR_INVALID, "remote '%s' is an mqtt publisher; a gateway needs a Modbus remote", remote);
	if (dev->point_count > 0 ||
	    dev->machines ||
	    dev->actions ||
	    dev->function_count > 0)
		return fail(ctx, ELK_ERR_INVALID,
			    "device '%s' has points, machines or functions, a gateway device has none", dev->name);
	dev->gateway        = true;
	dev->gateway_remote = (u8)index;
	dev->gateway_unit   = unit;
	return ELK_OK;
}

elk_result_t
elk_device_set_any_unit(elk_device_t* dev, bool on)
{
	elk_t*	ctx = dev ? dev->owner : NULL;
	LOCK(ctx);

	if (!ctx)
		return fail(ctx, ELK_ERR_INVALID, "a device is required");
	if (on)
	{
		const device_t*	clash = device_find_any_unit_clash(ctx->devices, ctx->device_count, dev);

		if (clash)
			return fail(ctx, ELK_ERR_INVALID, "device '%s' of the same endpoint already answers every unit id",
				    clash->name);
	}
	dev->any_unit = on;
	return ELK_OK;
}

elk_result_t
elk_device_set_access_hook(elk_device_t* dev, elk_access_fn fn, void* user)
{
	elk_t*		ctx  = dev ? dev->owner : NULL;
	struct access_hook_t*	hook = NULL;
	LOCK(ctx);

	if (!dev)
		return fail(NULL, ELK_ERR_INVALID, "a device is required");
	if (!fn)
	{
		dev->access_fn   = NULL;
		dev->access_user = NULL;
		return ELK_OK;
	}
	/* The holder is allocated once per device and reused by later calls. */
	hook = dev->access_fn == access_trampoline ? dev->access_user : ARENA_PUSH_ARRAY_ALIGNED(dev->arena, struct access_hook_t, 1, _Alignof(struct access_hook_t));
	if (!hook)
		return fail(ctx, ELK_ERR_NOMEM, "out of memory while installing the hook");
	hook->fn         = fn;
	hook->user       = user;
	dev->access_fn   = access_trampoline;
	dev->access_user = hook;
	return ELK_OK;
}

elk_result_t
elk_device_set_written_hook(elk_device_t* dev, elk_written_fn fn, void* user)
{
	elk_t*		ctx  = dev ? dev->owner : NULL;
	struct written_hook_t*	hook = NULL;
	LOCK(ctx);

	if (!dev)
		return fail(NULL, ELK_ERR_INVALID, "a device is required");
	if (!fn)
	{
		dev->written_fn   = NULL;
		dev->written_user = NULL;
		return ELK_OK;
	}
	hook = dev->written_fn == written_trampoline ? dev->written_user : ARENA_PUSH_ARRAY_ALIGNED(dev->arena, struct written_hook_t, 1, _Alignof(struct written_hook_t));
	if (!hook)
		return fail(ctx, ELK_ERR_NOMEM, "out of memory while installing the hook");
	hook->fn          = fn;
	hook->user        = user;
	dev->written_fn   = written_trampoline;
	dev->written_user = hook;
	return ELK_OK;
}

elk_result_t
elk_point_on_read(elk_device_t* dev, elk_space_t space, uint32_t address,
		  elk_point_fn fn, void* user)
{
	return point_on_event(dev, space, address, ACTION_ON_READ, fn, user);
}

elk_result_t
elk_point_on_write(elk_device_t* dev, elk_space_t space, uint32_t address,
		   elk_point_fn fn, void* user)
{
	return point_on_event(dev, space, address, ACTION_ON_WRITE, fn, user);
}

elk_result_t
elk_device_set_mqtt_prefix(elk_device_t* dev, const char* prefix)
{
	elk_t*	ctx = dev ? dev->owner : NULL;
	LOCK(ctx);

	if (!dev)
		return fail(ctx, ELK_ERR_INVALID, "a device is required");
	if (!prefix)
		prefix = "";
	if (!device_mqtt_prefix_ok(prefix))
		return fail(ctx, ELK_ERR_INVALID,
			    "mqtt prefix must be at most 127 bytes without '+' or '#'");
	{
		u32		point = 0;
		u32		other_point = 0;
		const device_t*	owner = device_find_mqtt_clash(ctx->devices, ctx->device_count, dev, prefix,
								       &point, &other_point);

		if (owner)
		{
			char	path[DEVICE_MQTT_PATH_MAX];

			device_mqtt_path(prefix, dev->points[point].mqtt_topic, path);
			return fail(ctx, ELK_ERR_INVALID, "devices '%s' and '%s' would publish the same mqtt topic '%s'",
				    owner->name, dev->name, path);
		}
	}
	snprintf(dev->mqtt_prefix, sizeof(dev->mqtt_prefix), "%s", prefix);
	return ELK_OK;
}

elk_endpoint_options_t
elk_endpoint_options_defaults(void)
{
	return ELK_ENDPOINT_OPTIONS_INIT();
}

/** @brief Copies src into dst; NULL stays NULL and a too-long string fails with *ok = false. */
static const char*
copy_string(elk_t* ctx, char* dst, size_t cap, const char* src, const char* what, bool* ok)
{
	if (!src)
		return NULL;
	if (strlen(src) >= cap)
	{
		fail(ctx, ELK_ERR_INVALID, "%s is too long (max %zu bytes)", what, cap - 1);
		*ok = false;
		return NULL;
	}
	strcpy(dst, src);
	return dst;
}

/**
 * @brief The validation shared by create and elk_endpoint_check(): fails for no devices, a
 *        missing path or fd, a bad serial line, over-long strings and unusable TLS files.
 *
 * `o` borrows its strings; they are copied into `st`, so the caller's storage may go away, and
 * `o` is repointed at the copies. Opens nothing.
 */
static elk_result_t
validate_options(elk_t* ctx, endpoint_options_t* o, struct strings_t* st, device_t** devices, u32* count)
{
	bool ok = true;

	*count = 0;
	if (!o->id ||
	    !o->id[0])
		return fail(ctx, ELK_ERR_INVALID,
			    "the endpoint has no id; set options.id (or use (endpoint \"ID\" ...))");
	for (u32 i = 0; i < ctx->device_count; i++)
	{
		if (device_bound_to(ctx->devices[i], o->id))
			devices[(*count)++] = ctx->devices[i];
	}
	if (ctx->device_count == 0)
		return fail(ctx, ELK_ERR_INVALID, "the context has no devices to serve");
	if (*count == 0)
		return fail(ctx, ELK_ERR_INVALID,
			    "no device is assigned to endpoint '%s'; see elk_device_add_endpoint()", o->id);
	for (u32 i = 0; i < *count; i++)
	{
		const device_t*	same = device_find_unit_conflict(devices, i, devices[i]);
		const device_t*	any  = devices[i]->any_unit ?
			device_find_any_unit_clash(devices, i, devices[i]) : NULL;

		if (same)
			return fail(ctx, ELK_ERR_INVALID,
				    "unit id %u is used by devices '%s' and '%s' of the same endpoint; "
				    "assign them to different endpoints with elk_device_add_endpoint()",
				    devices[i]->unit_id, same->name, devices[i]->name);
		if (any)
			return fail(ctx, ELK_ERR_INVALID,
				    "devices '%s' and '%s' of the same endpoint both answer every unit id",
				    any->name, devices[i]->name);
		u32	lag = device_find_lag_without_target(devices[i], 0);

		if (lag != DEVICE_MAX_POINTS)
			return fail(ctx, ELK_ERR_INVALID,
				    "device '%s': %s %u: lag target %s %u is not the first address of a configured point",
				    devices[i]->name, space_name(devices[i]->points[lag].space),
				    devices[i]->points[lag].address,
				    space_name((space_kind_t)devices[i]->points[lag].model.target_space),
				    devices[i]->points[lag].model.target_address);
		if (!transport_unit_ok(o->transport, devices[i]->unit_id))
			return fail(ctx, ELK_ERR_INVALID,
				    "device '%s': unit id %u is not valid for %s (allowed: 1-247; 0 is broadcast, 248-255 reserved)",
				    devices[i]->name, devices[i]->unit_id, elk_transport_name(o->transport));
	}
	for (u32 i = 0; i < ELK_MAX_ENDPOINTS; i++)
	{
		const elk_endpoint_t*	other = ctx->endpoints[i];

		if (!other ||
		    !other->in_use)
			continue;
		if (strcmp(other->strings.id, o->id) == 0)
			return fail(ctx, ELK_ERR_INVALID, "an endpoint with id '%s' already exists", o->id);
		if (transport_is(o->transport, TRANSPORT_SERIAL) &&
		    transport_is(other->options.transport, TRANSPORT_SERIAL) &&
		    o->path &&
		    strcmp(other->strings.path, o->path) == 0)
			return fail(ctx, ELK_ERR_INVALID, "endpoints '%s' and '%s' both use the serial device %s",
				    other->strings.id, o->id, o->path);
	}
	if (!name_ok(o->id, ENDPOINT_ID_MAX))
		return fail(ctx, ELK_ERR_INVALID, "the endpoint id must be 1 to %d lowercase letters, digits or '-'",
			    ENDPOINT_ID_MAX - 1);
	o->id = copy_string(ctx, st->id, sizeof(st->id), o->id, "endpoint id", &ok);
	if (transport_is(o->transport, TRANSPORT_SERIAL) &&
	    (!o->path || !o->path[0]))
	{
		return fail(ctx, ELK_ERR_INVALID, "this mode needs a device path");
	}
	if (transport_is(o->transport, TRANSPORT_FD) && o->fd < 0)
	{
		return fail(ctx, ELK_ERR_INVALID, "this mode needs an open fd");
	}
	if (o->char_timing &&
	    !(transport_is(o->transport, TRANSPORT_RTU) && transport_is(o->transport, TRANSPORT_STREAM)))
		return fail(ctx, ELK_ERR_INVALID, "char_timing is only valid in the RTU serial modes");
	if (o->char_timing &&
	    o->baud == 0 &&
	    o->transport != ELK_TRANSPORT_RTU_DEVICE)
		return fail(ctx, ELK_ERR_INVALID, "char_timing needs a baud rate");
	if (o->rs485.mode != RS485_OFF &&
	    (o->transport != ELK_TRANSPORT_RTU_DEVICE &&
	     o->transport != ELK_TRANSPORT_ASCII_DEVICE))
		return fail(ctx, ELK_ERR_INVALID, "rs485 is only valid in the rtu-device and ascii-device modes");
	if (!os_rs485_valid(&o->rs485))
		return fail(ctx, ELK_ERR_INVALID, "invalid RS-485 settings (rs485 off, kernel or rts, RTS delays 0 to 100000 microseconds, set_rts only with rts)");
	if ((o->data_bits != 7 && o->data_bits != 8) ||
	    (o->stop_bits != 1 && o->stop_bits != 2) ||
	    (unsigned)o->parity > PARITY_SPACE)
	{
		return fail(ctx, ELK_ERR_INVALID,
			    "serial line needs 7 or 8 data bits, 1 or 2 stop bits and a valid parity");
	}

	o->address = copy_string(ctx, st->bind, sizeof(st->bind), o->address, "address", &ok);
	o->http_address = copy_string(ctx, st->http_bind, sizeof(st->http_bind), o->http_address,
				      "HTTP address", &ok);
	/* Names are resolved here so a typo fails with its own message; the transport resolves again to bind. */
	for (u32 i = 0; i < 2 && ok; i++)
	{
		const char*	host = i == 0 ? o->address : o->http_address;
		os_addr_t	addr;

		if (host &&
		    i == 0 &&
		    transport_is(o->transport, TRANSPORT_STREAM))
			continue;
		if (host &&
		    !os_ip_is_literal(host) &&
		    (!os_host_name_valid(host) ||
		     os_resolve(host, 0, false, &addr, 1) == 0))
		{
			return fail(ctx, ELK_ERR_INVALID, "%saddress '%s' is not an IP address and does not resolve to one",
				    i == 0 ? "" : "HTTP ", host);
		}
	}
	if (o->http_allowed_hosts && !net_obs_hosts_valid(o->http_allowed_hosts))
	{
		return fail(ctx, ELK_ERR_INVALID, "HTTP allowed hosts must be at most %d comma-separated host names "
			    "of letters, digits, '.', '-' and '_' (%d characters in all)",
			    NET_OBS_HOSTS_COUNT, NET_OBS_HOSTS_MAX - 1);
	}
	o->http_allowed_hosts = copy_string(ctx, st->http_hosts, sizeof(st->http_hosts), o->http_allowed_hosts,
					    "HTTP allowed hosts", &ok);
	o->path         = copy_string(ctx, st->path, sizeof(st->path), o->path, "device path", &ok);
	o->tls.certificate = copy_string(ctx, st->certificate, sizeof(st->certificate), o->tls.certificate,
					 "TLS certificate path", &ok);
	o->tls.private_key = copy_string(ctx, st->private_key, sizeof(st->private_key), o->tls.private_key,
					 "TLS private key path", &ok);
	o->tls.ca_certificate = copy_string(ctx, st->ca_certificate, sizeof(st->ca_certificate),
					    o->tls.ca_certificate, "TLS CA path", &ok);
	o->tls.tls1_2_ciphers = copy_string(ctx, st->tls1_2_ciphers, sizeof(st->tls1_2_ciphers),
					    o->tls.tls1_2_ciphers, "TLS 1.2 cipher list", &ok);
	o->tls.tls1_3_ciphersuites = copy_string(ctx, st->tls1_3_ciphersuites, sizeof(st->tls1_3_ciphersuites),
						 o->tls.tls1_3_ciphersuites, "TLS 1.3 ciphersuites", &ok);
	if (!ok)
		return ELK_ERR_INVALID;
	if (o->tls_enabled)
	{
		net_tls_ctx_t	tls;

		if (!endpoint_check_tls(o, &tls))
			return fail(ctx, ELK_ERR_LISTEN, "%s", tls.error);
	}
	return ELK_OK;
}

/** @brief A string option as the public struct shows it: NULL when unset or empty. */
static inline const char*
nonempty(const char* text)
{
	return text && text[0] ? text : NULL;
}

/** @brief Internal endpoint options as the public struct (strings borrowed from @p o). */
static elk_endpoint_options_t
options_to_public(const endpoint_options_t* o)
{
	return (elk_endpoint_options_t){
		.id                             = o->id,
		.transport                           = o->transport,
		.address                = o->address,
		.port                           = o->port,
		.http_address              = o->http_address,
		.http_port                      = o->http_port,
		.http_control                   = o->http_control,
		.http_ui                        = o->http_ui,
		.http_allowed_hosts             = o->http_allowed_hosts,
		.path                           = nonempty(o->path),
		.fd                             = -1,
		.seed                           = o->seed,
		.idle_timeout_ms                = o->idle_timeout_ms,
		.frame_gap_ms                   = o->frame_gap_ms,
		.baud                           = o->baud,
		.strict_t15                     = o->strict_t15,
		.char_timing                    = o->char_timing,
		.broadcast_execute              = o->broadcast_execute,
		.data_bits                      = o->data_bits,
		.parity                         = (elk_parity_t)o->parity,
		.stop_bits                      = o->stop_bits,
		.rs485                          = rs485_to_public(&o->rs485),
		.tls_enabled                    = o->tls_enabled,
		.tls_handshake_timeout_ms       = o->tls_handshake_timeout_ms,
		.tls_certificate                = nonempty(o->tls.certificate),
		.tls_private_key                = nonempty(o->tls.private_key),
		.tls_ca_certificate             = o->tls.ca_certificate,
		.tls_require_client_certificate = o->tls.require_client_certificate,
		.tls_min_version                = (elk_tls_version_t)o->tls.min_version,
		.tls_ciphers_1_2                = o->tls.tls1_2_ciphers,
		.tls_ciphersuites_1_3           = o->tls.tls1_3_ciphersuites,
	};
}

/** @brief Common tail of both create functions; the failure message is left in the context. */
static elk_result_t
create_endpoint(elk_t* ctx, endpoint_options_t o, elk_endpoint_t** out)
{
	elk_endpoint_t*	s     = NULL;
	elk_result_t		error = ELK_OK;
	elk_result_t		rc    = ELK_OK;

	*out = NULL;
	for (u32 i = 0; i < ELK_MAX_ENDPOINTS && !s; i++)
	{
		if (!ctx->endpoints[i])
			ctx->endpoints[i] = ARENA_PUSH_ARRAY_ALIGNED(ctx->arena, elk_endpoint_t, 1, 16);
		if (ctx->endpoints[i] && !ctx->endpoints[i]->in_use)
			s = ctx->endpoints[i];
		else if (!ctx->endpoints[i])
			return fail(ctx, ELK_ERR_NOMEM, "out of memory while creating an endpoint");
	}
	if (!s)
		return fail(ctx, ELK_ERR_INVALID, "too many endpoints (max %d per context)", ELK_MAX_ENDPOINTS);

	error = validate_options(ctx, &o, &s->strings, s->devices, &s->device_count);
	if (error != ELK_OK)
	{
		/* An endpoint that fails on TLS has always logged it; keep that for log readers. */
		if (error == ELK_ERR_LISTEN)
			LOG_WARN("cannot configure TLS: %s", ctx->error);
		return error;
	}

	o.devices      = s->devices;
	o.device_count = s->device_count;
	rc = endpoint_init(&s->endpoint, &o);
	switch (rc)
	{
	case ELK_OK: { } break;
	case ELK_ERR_SERIAL:
	{
		return fail(ctx, rc, o.rs485.mode == RS485_RTS ?
			    "cannot open the serial device, or RS-485 RTS control was refused (see the log)" :
			    o.rs485.mode != RS485_OFF ?
			    "cannot open the serial device, or its driver refused RS-485 mode (see the log)" :
			    "cannot open the serial device or PTY");
	} break;
	case ELK_ERR_LISTEN:
	{
		return fail(ctx, rc, "cannot listen on %s:%u (address in use, invalid, or TLS setup failed)",
			    o.address ? o.address : "", o.port);
	} break;
	default: { return fail(ctx, rc, "cannot start the %s endpoint", elk_transport_name(o.transport)); } break;
	}
	/* A port 0 request now holds the port the OS picked. */
	if (endpoint_port(&s->endpoint) != 0)
		o.port = endpoint_port(&s->endpoint);
	if (endpoint_http_port(&s->endpoint) != 0)
		o.http_port = endpoint_http_port(&s->endpoint);
	s->ctx        = ctx;
	s->options    = o;
	s->endpoint.obs.lock = &ctx->lock;
	s->endpoint.obs.wait_hook = remote_hub_wait_hook(&ctx->remotes);
	s->in_use     = true;
	s->frame_fn   = NULL;
	s->frame_user = NULL;
	s->conn_fn    = NULL;
	s->conn_user  = NULL;
	*out = s;
	return ELK_OK;
}

/** @brief Public options to internal ones; false and a failure in ctx for an enum out of range. */
static bool
options_from_public(elk_t* ctx, const elk_endpoint_options_t* in, endpoint_options_t* o)
{
	if (!in ||
	    (unsigned)in->transport >= TRANSPORT_COUNT ||
	    (unsigned)in->parity > ELK_PARITY_SPACE ||
	    (unsigned)in->rs485.mode > ELK_RS485_RTS ||
	    (unsigned)in->tls_min_version > ELK_TLS_1_3)
	{
		fail(ctx, ELK_ERR_INVALID, "invalid mode, parity, RS-485 mode or TLS version");
		return false;
	}
	*o = (endpoint_options_t){
		.id                       = in->id,
		.transport                     = in->transport,
		.address          = in->address ? in->address : "127.0.0.1",
		.http_address        = in->http_address,
		.http_port                = in->http_port,
		.http_control             = in->http_control,
		.http_ui                  = in->http_ui,
		.http_allowed_hosts       = in->http_allowed_hosts,
		.port                     = in->port,
		.path                     = in->path,
		.fd                       = in->fd,
		.seed                     = in->seed,
		.idle_timeout_ms          = in->idle_timeout_ms,
		.frame_gap_ms             = in->frame_gap_ms,
		.baud                     = in->baud,
		.strict_t15               = in->strict_t15,
		.char_timing              = in->char_timing,
		.broadcast_execute        = in->broadcast_execute,
		.data_bits                = in->data_bits,
		.parity                   = (parity_t)in->parity,
		.stop_bits                = in->stop_bits,
		.rs485                    = rs485_from_public(&in->rs485),
		.tls_enabled              = in->tls_enabled,
		.tls_handshake_timeout_ms = in->tls_handshake_timeout_ms,
		.tls = {
			.certificate                = in->tls_certificate,
			.private_key                = in->tls_private_key,
			.ca_certificate             = in->tls_ca_certificate,
			.require_client_certificate = in->tls_require_client_certificate,
			.min_version                = in->tls_min_version,
			.tls1_2_ciphers             = in->tls_ciphers_1_2,
			.tls1_3_ciphersuites        = in->tls_ciphersuites_1_3,
		},
	};
	return true;
}

/** @brief Adds the entry name to the error a failed call left in the context. */
static elk_result_t
entry_fail(elk_t* ctx, elk_result_t code, const char* where)
{
	char	detail[sizeof(ctx->error)];

	snprintf(detail, sizeof(detail), "%s", ctx->error[0] ? ctx->error : "failed");
	return fail(ctx, code, "%s: %s", where, detail);
}

elk_result_t
elk_endpoint_create(elk_t* ctx, const elk_endpoint_options_t* in, elk_endpoint_t** out)
{
	endpoint_options_t	o;
	elk_result_t		result;
	LOCK(ctx);

	*out = NULL;
	if (!options_from_public(ctx, in, &o))
		return ELK_ERR_INVALID;
	result = create_endpoint(ctx, o, out);
	if (result != ELK_OK ||
	    !in->faults)
		return result;
	for (u32 kind = 0; kind < ELK_FAULT_KIND_COUNT; kind++)
	{
		char	where[32];

		if (!in->faults[kind])
			continue;
		snprintf(where, sizeof(where), "faults[%s]", FAULT_KIND_NAMES[kind]);
		result = elk_endpoint_set_fault(*out, (elk_fault_kind_t)kind, in->faults[kind]);
		if (result != ELK_OK)
		{
			elk_remove_endpoint(*out);
			*out = NULL;
			return entry_fail(ctx, result, where);
		}
	}
	return ELK_OK;
}

/** @brief Sets a failure for a description that could not even create a context. */
static elk_result_t __attribute__((format(printf, 1, 2)))
build_options_error(const char* fmt, ...)
{
	va_list	args;
	char	text[512];

	va_start(args, fmt);
	vsnprintf(text, sizeof(text), fmt, args);
	va_end(args);
	client_detached_errorf("%s", text);
	return ELK_ERR_INVALID;
}

/** @brief Destroys a half-built context, keeping its error for elk_last_error(NULL). */
static elk_result_t
build_abort(elk_t** out, elk_result_t code)
{
	char	error[sizeof((*out)->error)];

	snprintf(error, sizeof(error), "%s", (*out)->error[0] ? (*out)->error : "cannot build the context");
	elk_destroy(*out);
	*out = NULL;
	client_detached_errorf("%s", error);
	return code;
}

/** @brief Names an entry for an error: `devices[boiler]`, or `devices[0]` when it has no name. */
static void
entry_where(char* out, size_t size, const char* parent, const char* kind, const char* name, u32 index)
{
	char	entry[128];

	if (name && name[0])
		snprintf(entry, sizeof(entry), "%s[%s]", kind, name);
	else
		snprintf(entry, sizeof(entry), "%s[%u]", kind, index);
	if (parent && parent[0])
		snprintf(out, size, "%s.%s", parent, entry);
	else
		snprintf(out, size, "%s", entry);
}

/** @brief Builds the tables and identity of one description entry that points do not cover. */
static elk_result_t
build_device_data(elk_t* ctx, elk_device_t* dev, const elk_device_options_t* d, const char* parent)
{
	elk_result_t	result;
	char		where[128];

	for (u32 j = 0; j < d->file_record_count; j++)
	{
		const elk_file_record_t*	r = &d->file_records[j];

		snprintf(where, sizeof(where), "%s.file_records[%u]", parent, j);
		result = elk_device_add_file_record(dev, r->file, r->record, r->count, r->values);
		if (result != ELK_OK)
			return entry_fail(ctx, result, where);
	}
	for (u32 j = 0; j < d->fifo_count; j++)
	{
		const elk_fifo_t*	f = &d->fifos[j];

		snprintf(where, sizeof(where), "%s.fifos[%u]", parent, j);
		result = elk_device_add_fifo(dev, f->address, f->count, f->values);
		if (result != ELK_OK)
			return entry_fail(ctx, result, where);
	}
	for (u32 j = 0; j < d->canopen_object_count; j++)
	{
		const elk_canopen_object_t*	o = &d->canopen_objects[j];

		snprintf(where, sizeof(where), "%s.canopen_objects[%u]", parent, j);
		result = elk_device_add_canopen_object(dev, o->node, o->index, o->subindex,
						       o->length, o->data);
		if (result != ELK_OK)
			return entry_fail(ctx, result, where);
	}
	for (u32 j = 0; j < d->device_id_object_count; j++)
	{
		const elk_id_object_t*	o = &d->device_id_objects[j];
		const char*		error = NULL;

		snprintf(where, sizeof(where), "%s.device_id_objects[%u]", parent, j);
		if (!o->value)
			return fail(ctx, ELK_ERR_INVALID, "%s: value is required", where);
		/* Extended ids are checked on insert; a standard one would be overwritten silently. */
		for (u32 k = 0; k < j; k++)
		{
			if (d->device_id_objects[k].id == o->id)
				return fail(ctx, ELK_ERR_INVALID, "%s: object %u is configured more than once",
					    where, o->id);
		}
		error = device_add_id_object(dev, o->id, o->value);
		if (error)
			return fail(ctx, ELK_ERR_INVALID, "%s: object %u %s", where, o->id, error);
	}
	if (d->server_id_additional_data_len > DEVICE_SERVER_ID_ADDITIONAL_DATA_MAX)
		return fail(ctx, ELK_ERR_INVALID, "%s.server_id_additional_data has %u bytes, at most %d fit",
			    parent, d->server_id_additional_data_len, DEVICE_SERVER_ID_ADDITIONAL_DATA_MAX);
	if (d->com_event_log_count > DEVICE_MAX_COM_EVENTS)
		return fail(ctx, ELK_ERR_INVALID, "%s.com_event_log has %u events, at most %d fit",
			    parent, d->com_event_log_count, DEVICE_MAX_COM_EVENTS);
	if (d->server_id_additional_data_len)
		memcpy(dev->server_id_additional_data, d->server_id_additional_data, d->server_id_additional_data_len);
	dev->server_id_additional_data_len = (u8)d->server_id_additional_data_len;
	if (d->com_event_log_count)
		memcpy(dev->com_events, d->com_event_log, d->com_event_log_count);
	dev->com_event_log_count = (u16)d->com_event_log_count;
	dev->server_id        = d->server_id;
	dev->exception_status = d->exception_status;
	dev->com_status       = d->com_status;
	if (d->has_run_indicator)
		dev->run_indicator = d->run_indicator;
	return ELK_OK;
}

/**
 * @brief Adds one device of a description to the context, with everything that needs no remote
 *        and no endpoint: the gateway and the faults are set after those exist.
 */
static elk_result_t
build_device(elk_t* ctx, const elk_device_options_t* d, const char* device_where, elk_device_t** out)
{
	elk_device_t*	dev;
	elk_result_t	result;
	char		where[256];

	result = elk_add_device(ctx, &d->id, d->name, &dev);
	if (result != ELK_OK)
		return entry_fail(ctx, result, device_where);
	for (u32 j = 0; j < d->point_count; j++)
	{
		entry_where(where, sizeof(where), device_where, "points", d->points[j].name, j);
		result = elk_device_add_point(dev, &d->points[j]);
		if (result != ELK_OK)
			return entry_fail(ctx, result, where);
	}
	result = build_device_data(ctx, dev, d, device_where);
	if (result != ELK_OK)
		return result;
	for (u32 j = 0; j < d->function_count; j++)
	{
		snprintf(where, sizeof(where), "%s.functions[%u]", device_where, j);
		result = elk_device_add_function(dev, &d->functions[j]);
		if (result != ELK_OK)
			return entry_fail(ctx, result, where);
	}
	if (device_find_topic_without_prefix(dev) != DEVICE_MAX_POINTS)
	{
		u32	j = device_find_topic_without_prefix(dev);

		entry_where(where, sizeof(where), device_where, "points", d->points[j].name, j);
		return fail(ctx, ELK_ERR_INVALID,
			    "%s: the point has an mqtt topic but the device has no mqtt prefix (id.mqtt)", where);
	}
	for (u32 j = 0; j < d->custom_fault_count; j++)
	{
		snprintf(where, sizeof(where), "%s.custom_faults[%u]", device_where, j);
		for (u32 k = 0; k < j; k++)
		{
			if (strncmp(d->custom_faults[k].name, d->custom_faults[j].name,
				    sizeof(d->custom_faults[j].name)) == 0)
				return fail(ctx, ELK_ERR_INVALID, "%s: custom_faults[%u] has the same name '%.*s'",
					    where, k, (int)sizeof(d->custom_faults[j].name),
					    d->custom_faults[j].name);
		}
		result = elk_device_set_custom_fault(dev, &d->custom_faults[j]);
		if (result != ELK_OK)
			return entry_fail(ctx, result, where);
	}
	if (d->any_unit)
	{
		snprintf(where, sizeof(where), "%s.any_unit", device_where);
		result = elk_device_set_any_unit(dev, true);
		if (result != ELK_OK)
			return entry_fail(ctx, result, where);
	}
	for (u32 j = 0; j < d->endpoint_count; j++)
	{
		entry_where(where, sizeof(where), device_where, "endpoints", d->endpoints[j], j);
		if (!d->endpoints[j])
			return fail(ctx, ELK_ERR_INVALID, "%s: endpoint id is NULL", where);
		result = elk_device_add_endpoint(dev, d->endpoints[j]);
		if (result != ELK_OK)
			return entry_fail(ctx, result, where);
	}
	*out = dev;
	return ELK_OK;
}

/** @brief The most a build reserves up front; the arena still chains when a description needs more. */
#define BUILD_ARENA_MAX	MB(256)

/** @brief Bytes a description reserves before it is built, from its device, endpoint and remote counts. */
static u32
build_arena_reserve(const elk_options_t* options)
{
	u64	bytes = sizeof(elk_t) + PAGE_SIZE;

	for (u32 i = 0; i < options->device_count; i++)
	{
		const elk_device_options_t*	d = &options->devices[i];

		bytes += device_arena_bytes(d->point_count);
		/* File records and FIFO queues are copied; a FIFO reserves its full capacity. */
		for (u32 j = 0; d->file_records && j < d->file_record_count; j++)
			bytes += (u64)d->file_records[j].count * sizeof(u16);
		bytes += (u64)d->fifo_count * DEVICE_MAX_FIFO_VALUES * sizeof(u16);
	}
	bytes += (u64)options->endpoint_count * (sizeof(elk_endpoint_t) + endpoint_arena_bytes());
	bytes += (u64)options->remote_count * remote_hub_arena_bytes();
	/* Faults, function codes and custom faults are small but their tables are per entry. */
	bytes += (u64)(options->device_count + options->endpoint_count + options->remote_count) * PAGE_SIZE;
	return (u32)ALIGN(MIN(bytes, (u64)BUILD_ARENA_MAX), PAGE_SIZE);
}

elk_result_t
elk_build(elk_t** out, const elk_options_t* options)
{
	elk_result_t		result;
	elk_t*			ctx;
	elk_device_t*		devices[ELK_MAX_DEVICES] = { 0 };
	char			where[256];

	if (!out)
		return build_options_error("the context output is required");
	*out = NULL;
	if (!options)
		return build_options_error("options are required");
	if (options->device_count > ELK_MAX_DEVICES)
		return build_options_error("the options have %u devices, at most %d fit",
					options->device_count, ELK_MAX_DEVICES);
	if (options->endpoint_count > ELK_MAX_ENDPOINTS)
		return build_options_error("the options have %u endpoints, at most %d fit",
					options->endpoint_count, ELK_MAX_ENDPOINTS);
	if (options->remote_count > ELK_MAX_REMOTES)
		return build_options_error("the options have %u remotes, at most %d fit",
					options->remote_count, ELK_MAX_REMOTES);
	if (options->device_count && !options->devices)
		return build_options_error("device_count is not 0 but devices is NULL");
	if (options->endpoint_count && !options->endpoints)
		return build_options_error("endpoint_count is not 0 but endpoints is NULL");
	if (options->remote_count && !options->remotes)
		return build_options_error("remote_count is not 0 but remotes is NULL");
	if (options->tui_ms &&
	    (options->tui_ms < 10 || options->tui_ms > 60000))
		return build_options_error("tui_ms must be 0 or 10 to 60000");
	for (u32 i = 0; i < options->device_count; i++)
	{
		char	device_where[80];

		entry_where(device_where, sizeof(device_where), NULL, "devices", options->devices[i].name, i);
		if (options->devices[i].point_count > ELK_MAX_POINTS)
			return build_options_error("%s has %u points, at most %d fit", device_where,
						options->devices[i].point_count, ELK_MAX_POINTS);
		if (options->devices[i].point_count && !options->devices[i].points)
			return build_options_error("%s.point_count is not 0 but points is NULL", device_where);
		if (options->devices[i].endpoint_count && !options->devices[i].endpoints)
			return build_options_error("%s.endpoint_count is not 0 but endpoints is NULL", device_where);
		if (options->devices[i].function_count && !options->devices[i].functions)
			return build_options_error("%s.function_count is not 0 but functions is NULL", device_where);
		if (options->devices[i].custom_fault_count && !options->devices[i].custom_faults)
			return build_options_error("%s.custom_fault_count is not 0 but custom_faults is NULL", device_where);
		if (options->devices[i].file_record_count && !options->devices[i].file_records)
			return build_options_error("%s.file_record_count is not 0 but file_records is NULL", device_where);
		if (options->devices[i].fifo_count && !options->devices[i].fifos)
			return build_options_error("%s.fifo_count is not 0 but fifos is NULL", device_where);
		if (options->devices[i].canopen_object_count && !options->devices[i].canopen_objects)
			return build_options_error("%s.canopen_object_count is not 0 but canopen_objects is NULL", device_where);
		if (options->devices[i].device_id_object_count && !options->devices[i].device_id_objects)
			return build_options_error("%s.device_id_object_count is not 0 but device_id_objects is NULL", device_where);
		if (options->devices[i].server_id_additional_data_len && !options->devices[i].server_id_additional_data)
			return build_options_error("%s.server_id_additional_data_len is not 0 but server_id_additional_data is NULL", device_where);
		if (options->devices[i].com_event_log_count && !options->devices[i].com_event_log)
			return build_options_error("%s.com_event_log_count is not 0 but com_event_log is NULL", device_where);
	}

	result = context_create(out, build_arena_reserve(options));
	if (result != ELK_OK)
		return result;
	ctx = *out;

	for (u32 i = 0; i < options->device_count; i++)
	{
		const elk_device_options_t*	d = &options->devices[i];
		char				device_where[80];

		entry_where(device_where, sizeof(device_where), NULL, "devices", d->name, i);
		result = build_device(ctx, d, device_where, &devices[i]);
		if (result != ELK_OK)
			return build_abort(out, result);
	}

	for (u32 i = 0; i < options->remote_count; i++)
	{
		const elk_remote_options_t*	r = &options->remotes[i];

		entry_where(where, sizeof(where), NULL, "remotes", r->name, i);
		if (!r->name || !r->name[0])
			return build_abort(out, fail(ctx, ELK_ERR_INVALID, "%s.name is required", where));
		result = elk_context_add_remote(ctx, r->name, &r->options, r->unit_id);
		if (result != ELK_OK)
			return build_abort(out, entry_fail(ctx, result, where));
	}

	/* A gateway needs its remote, and a gateway device takes no points, so it is set here. */
	for (u32 i = 0; i < options->device_count; i++)
	{
		const elk_device_options_t*	d = &options->devices[i];
		char				device_where[80];

		if (!d->gateway)
			continue;
		entry_where(device_where, sizeof(device_where), NULL, "devices", d->name, i);
		snprintf(where, sizeof(where), "%s.gateway", device_where);
		result = elk_device_set_gateway(devices[i], d->gateway, d->gateway_unit);
		if (result != ELK_OK)
			return build_abort(out, entry_fail(ctx, result, where));
	}

	for (u32 i = 0; i < options->endpoint_count; i++)
	{
		elk_endpoint_t*	endpoint;

		entry_where(where, sizeof(where), NULL, "endpoints", options->endpoints[i].id, i);
		result = elk_endpoint_create(ctx, &options->endpoints[i], &endpoint);
		if (result != ELK_OK)
			return build_abort(out, entry_fail(ctx, result, where));
	}

	/* An endpoint id that names no endpoint of the description is a typo: that device would be served by nothing. */
	for (u32 i = 0; i < options->device_count; i++)
	{
		const elk_device_options_t*	d = &options->devices[i];
		char				device_where[80];

		entry_where(device_where, sizeof(device_where), NULL, "devices", d->name, i);
		for (u32 j = 0; j < d->endpoint_count; j++)
		{
			bool	found = false;

			for (u32 k = 0; k < options->endpoint_count && !found; k++)
				found = options->endpoints[k].id && strcmp(options->endpoints[k].id, d->endpoints[j]) == 0;
			if (found)
				continue;
			entry_where(where, sizeof(where), device_where, "endpoints", d->endpoints[j], j);
			return build_abort(out, fail(ctx, ELK_ERR_INVALID, "%s: no endpoint of the description has this id",
						     where));
		}
	}

	/* Device faults are checked against the endpoint transports, so they come after the endpoints. */
	for (u32 i = 0; i < options->device_count; i++)
	{
		const elk_device_options_t*	d = &options->devices[i];
		char				device_where[80];

		if (!d->faults)
			continue;
		entry_where(device_where, sizeof(device_where), NULL, "devices", d->name, i);
		for (u32 kind = 0; kind < ELK_FAULT_KIND_COUNT; kind++)
		{
			if (!d->faults[kind])
				continue;
			snprintf(where, sizeof(where), "%s.faults[%s]", device_where, FAULT_KIND_NAMES[kind]);
			result = elk_device_set_fault(devices[i], (elk_fault_kind_t)kind, d->faults[kind]);
			if (result != ELK_OK)
				return build_abort(out, entry_fail(ctx, result, where));
		}
	}

	if (options->tui_ms)
	{
		result = elk_set_tui(ctx, options->tui_ms);
		if (result != ELK_OK)
			return build_abort(out, entry_fail(ctx, result, "tui"));
	}
	return ELK_OK;
}

elk_result_t
elk_endpoint_check(elk_t* ctx, const elk_endpoint_options_t* in)
{
	endpoint_options_t	o;
	struct strings_t	strings;
	device_t*		devices[ENDPOINT_MAX_DEVICES];
	u32			count;
	elk_result_t		result;
	LOCK(ctx);

	if (!options_from_public(ctx, in, &o))
		return ELK_ERR_INVALID;
	result = validate_options(ctx, &o, &strings, devices, &count);
	if (result != ELK_OK ||
	    !in->faults)
		return result;
	for (u32 kind = 0; kind < ELK_FAULT_KIND_COUNT; kind++)
	{
		fault_t	fault;
		char	where[32];

		if (!in->faults[kind])
			continue;
		result = endpoint_fault_from_public(ctx, o.transport, (elk_fault_kind_t)kind, in->faults[kind], &fault);
		if (result != ELK_OK)
		{
			snprintf(where, sizeof(where), "faults[%s]", FAULT_KIND_NAMES[kind]);
			return entry_fail(ctx, result, where);
		}
	}
	return ELK_OK;
}

#if WITH_CONFIG
size_t
elk_config_endpoint_count(const elk_t* ctx)
{
	LOCK(ctx);
	return ctx->has_config ? ctx->config.endpoint_count : 0;
}

elk_result_t
elk_endpoint_create_from_config_at(elk_t* ctx, size_t index, elk_endpoint_t** out)
{
	endpoint_options_t	o;
	LOCK(ctx);

	*out = NULL;
	if (!ctx->has_config)
		return fail(ctx, ELK_ERR_INVALID, "no config loaded; call elk_load_config first");
	if (index >= ctx->config.endpoint_count)
		return fail(ctx, ELK_ERR_INVALID, "the config has %u endpoint%s, no endpoint %zu",
			    ctx->config.endpoint_count, ctx->config.endpoint_count == 1 ? "" : "s", index);
	if (!options_from_public(ctx, &ctx->config.endpoints[index].options, &o))
		return ELK_ERR_INVALID;
	o.faults = &ctx->config.endpoints[index].faults;
	return create_endpoint(ctx, o, out);
}

elk_result_t
elk_endpoint_create_from_config(elk_t* ctx, elk_endpoint_t** out)
{
	LOCK(ctx);
	return elk_endpoint_create_from_config_at(ctx, 0, out);
}

elk_result_t
elk_config_endpoint_options_at(elk_t* ctx, size_t index, elk_endpoint_options_t* out)
{
	LOCK(ctx);

	if (!ctx->has_config)
		return fail(ctx, ELK_ERR_INVALID, "no config loaded; call elk_load_config first");
	if (index >= ctx->config.endpoint_count)
		return fail(ctx, ELK_ERR_INVALID, "the config has %u endpoint%s, no endpoint %zu",
			    ctx->config.endpoint_count, ctx->config.endpoint_count == 1 ? "" : "s", index);
	*out = ctx->config.endpoints[index].options;
	return ELK_OK;
}

bool
elk_config_endpoint_fault(elk_t* ctx, size_t index, elk_fault_kind_t kind, elk_fault_t* out)
{
	const fault_set_t*	set;
	const fault_t*		fault;
	LOCK(ctx);

	if (!ctx ||
	    !ctx->has_config ||
	    index >= ctx->config.endpoint_count ||
	    (unsigned)kind >= FAULT_KIND_COUNT ||
	    !out)
		return false;
	set = &ctx->config.endpoints[index].faults;
	if ((set->present & FAULT_BIT(kind)) == 0)
		return false;
	fault = &set->by_kind[kind];
	*out = (elk_fault_t){
		.percent        = fault->schedule_count ? 0 : fault->percent,
		.delay_ms       = fault->delay_ms,
		.mode           = ELK_CORRUPT_PDU,
		.schedule_count = fault->schedule_count,
	};
	for (u32 i = 0; i < fault->schedule_count; i++)
	{
		out->schedule[i].after_ms = fault->schedule[i].after_ms;
		out->schedule[i].count    = fault->schedule[i].count;
	}
	return true;
}

elk_result_t
elk_config_endpoint_options(elk_t* ctx, elk_endpoint_options_t* out)
{
	LOCK(ctx);
	return elk_config_endpoint_options_at(ctx, 0, out);
}
#else
size_t
elk_config_endpoint_count(const elk_t* ctx)
{
	LOCK(ctx);
	(void)ctx;
	return 0;
}

elk_result_t
elk_endpoint_create_from_config_at(elk_t* ctx, size_t index, elk_endpoint_t** out)
{
	LOCK(ctx);
	(void)index;
	*out = NULL;
	return fail(ctx, ELK_ERR_UNSUPPORTED, "built without config support");
}

elk_result_t
elk_endpoint_create_from_config(elk_t* ctx, elk_endpoint_t** out)
{
	LOCK(ctx);
	return elk_endpoint_create_from_config_at(ctx, 0, out);
}

elk_result_t
elk_config_endpoint_options_at(elk_t* ctx, size_t index, elk_endpoint_options_t* out)
{
	LOCK(ctx);
	(void)index;
	(void)out;
	return fail(ctx, ELK_ERR_UNSUPPORTED, "built without config support");
}

bool
elk_config_endpoint_fault(elk_t* ctx, size_t index, elk_fault_kind_t kind, elk_fault_t* out)
{
	LOCK(ctx);
	(void)index;
	(void)kind;
	(void)out;
	return false;
}

elk_result_t
elk_config_endpoint_options(elk_t* ctx, elk_endpoint_options_t* out)
{
	LOCK(ctx);
	return elk_config_endpoint_options_at(ctx, 0, out);
}
#endif

int
elk_endpoint_step(elk_endpoint_t* endpoint, int max_wait_ms)
{
	LOCK(endpoint ? endpoint->ctx : NULL);
	return endpoint_step(&endpoint->endpoint, max_wait_ms);
}

/** @brief One frame of elk_run(): the devices tick and the endpoints are polled together. */
enum
{
	ELK_FRAME_MS = 10,
};

/* Appends what the remotes wait on to the gathered table of the context. */
static void
gather_remotes(elk_t* ctx)
{
	net_poll_group_t* group = &ctx->group;

	group->count += remote_hub_gather(&ctx->remotes, &group->entries[group->count],
					  NET_OBS_GROUP_MAX - group->count, os_now_ms(),
					  &group->timeout_ms);
}

/**
 * @brief The one wait of a frame: what the endpoints gathered plus the remotes, without the lock.
 *        The remotes are handled when it returns. False if the wait failed.
 */
static bool
frame_wait(elk_t* ctx, int max_wait_ms, bool* waited)
{
	net_poll_group_t*	group = &ctx->group;
	int			timeout;
	int			rc;

	gather_remotes(ctx);
	timeout = group->timeout_ms < 0 ? 1000 : group->timeout_ms;
	if (max_wait_ms >= 0 &&
	    max_wait_ms < timeout)
		timeout = max_wait_ms;
	os_mutex_unlock(&ctx->lock);
	rc = os_wait(group->entries, group->count, timeout);
	os_mutex_lock(&ctx->lock);
	*waited = rc >= 0;
	if (rc < 0)
	{
		if (os_interrupted())
			return true;
		LOG_WARN("poll failed: %s", os_last_error_text());
		return false;
	}
	remote_hub_pump(&ctx->remotes, os_now_ms());
	return true;
}

/**
 * @brief Runs the gather phase of a group step for `endpoints` and copies the wait table out.
 *
 * Returns ELK_ERR_INVALID (nothing copied) if `cap` is too small. The timeout is 0 when a
 * gathered step already reports done/error (stop requested), so the host steps at once.
 */
static elk_result_t
poll_fds_of(elk_t* ctx, endpoint_t* const* endpoints, u32 n, elk_poll_fd_t* out, size_t cap,
	    size_t* count, int* timeout_ms)
{
	net_poll_group_t*	group = &ctx->group;
	u32			present = 0;
	u32			live  = 0;
	bool			ready = false;
	bool			remotes_alone;

	group->phase      = NET_POLL_GATHER;
	group->count      = 0;
	group->timeout_ms = -1;
	for (u32 i = 0; i < n; i++)
	{
		endpoint_t* s = endpoints[i];

		if (!s)
			continue;
		present++;
		if (s->done)
			continue;
		s->obs.group = group;
		if (endpoint_step(s, -1) == ELK_STEP_CONTINUE)
			live++;
		else
			ready = true;
		s->obs.group = NULL;
	}
	/* With no endpoint at all the remotes still have descriptors and deadlines of their own. */
	remotes_alone = !present && ctx->remotes.count && !ctx->stopped;
	if (live ||
	    remotes_alone)
		gather_remotes(ctx);
	*count      = group->count;
	*timeout_ms = (ready || (!live && !remotes_alone)) ? 0 : (group->timeout_ms < 0 || group->timeout_ms > 1000) ? 1000 : group->timeout_ms;
	if (group->count > cap)
		return fail(ctx, ELK_ERR_INVALID, "poll table needs %u entries, got room for %zu", group->count, cap);
	*count = 0;
	for (u32 i = 0; i < group->count; i++)
	{
		const os_wait_entry_t* e = &group->entries[i];

		if (!os_socket_valid(e->fd))
			continue;
		/* A COM port on Windows: the host cannot watch it, so it steps again soon instead. */
		if (!os_wait_watchable(e->fd))
		{
			if (*timeout_ms > OS_WAIT_POLL_MS)
				*timeout_ms = OS_WAIT_POLL_MS;
			continue;
		}
		out[(*count)++] = (elk_poll_fd_t){
			.fd     = (uint64_t)e->fd,
			.events = ((e->events & OS_WAIT_IN) ? ELK_POLL_IN : 0) |
				  ((e->events & OS_WAIT_OUT) ? ELK_POLL_OUT : 0),
		};
	}
	return ELK_OK;
}

elk_result_t
elk_endpoint_poll_fds(elk_endpoint_t* endpoint, elk_poll_fd_t* out, size_t cap, size_t* count,
		       int* timeout_ms)
{
	endpoint_t*	one;
	LOCK(endpoint ? endpoint->ctx : NULL);

	if (!endpoint ||
	    !endpoint->in_use ||
	    !count ||
	    !timeout_ms ||
	    (!out && cap))
		return ELK_ERR_INVALID;
	one = &endpoint->endpoint;
	return poll_fds_of(endpoint->ctx, &one, 1, out, cap, count, timeout_ms);
}

elk_result_t
elk_poll_fds(elk_t* ctx, elk_poll_fd_t* out, size_t cap, size_t* count, int* timeout_ms)
{
	endpoint_t*	endpoints[ELK_MAX_ENDPOINTS] = { NULL };
	elk_result_t	rc;
	LOCK(ctx);

	if (!ctx ||
	    !count ||
	    !timeout_ms ||
	    (!out && cap))
		return ELK_ERR_INVALID;
	for (u32 i = 0; i < ELK_MAX_ENDPOINTS; i++)
	{
		if (ctx->endpoints[i] &&
		    ctx->endpoints[i]->in_use)
			endpoints[i] = &ctx->endpoints[i]->endpoint;
	}
	rc = poll_fds_of(ctx, endpoints, ELK_MAX_ENDPOINTS, out, cap, count, timeout_ms);
	if (rc == ELK_OK &&
	    ctx->device_count &&
	    !ctx->stopped)
	{
		/* The host wakes at least once per frame to move the devices, idle endpoints or not. */
		bool any = false;

		for (u32 i = 0; i < ELK_MAX_ENDPOINTS; i++)
			any = any || (ctx->endpoints[i] && ctx->endpoints[i]->in_use);
		if ((!any && !ctx->remotes.count) ||
		    *timeout_ms > ELK_FRAME_MS)
			*timeout_ms = ELK_FRAME_MS;
	}
	if (rc == ELK_OK &&
	    ctx->tui.interval_ms)
	{
		u32 due = tui_wait_ms(&ctx->tui, os_now_ms());

		if ((u32)*timeout_ms > due)
			*timeout_ms = (int)due;
	}
	return rc;
}

void
elk_endpoint_stop(elk_endpoint_t* endpoint)
{
	endpoint_stop(&endpoint->endpoint);
}

void
elk_stop(elk_t* ctx)
{
	ctx->stopped = true;
	for (u32 i = 0; i < ELK_MAX_ENDPOINTS; i++)
	{
		if (ctx->endpoints[i] &&
		    ctx->endpoints[i]->in_use)
			endpoint_stop(&ctx->endpoints[i]->endpoint);
	}
}

static elk_endpoint_t* volatile* g_stop_slot;
static elk_t* volatile* g_stop_ctx_slot;

static inline void
stop_from_signal(void)
{
	elk_endpoint_t*	endpoint = g_stop_slot ? *g_stop_slot : NULL;
	elk_t*		ctx    = g_stop_ctx_slot ? *g_stop_ctx_slot : NULL;

	if (endpoint)
		elk_endpoint_stop(endpoint);
	if (ctx)
		elk_stop(ctx);
}

void
elk_stop_on_signals(elk_endpoint_t* volatile* slot)
{
	g_stop_slot = slot;
	os_console_on_stop(stop_from_signal);
}

void
elk_stop_context_on_signals(elk_t* volatile* slot)
{
	g_stop_ctx_slot = slot;
	os_console_on_stop(stop_from_signal);
}

int
elk_step(elk_t* ctx, int max_wait_ms)
{
	endpoint_t*	endpoints[ELK_MAX_ENDPOINTS] = { NULL };
	u32		live = 0;
	u64		now;
	int		rc;
	bool		waited = false;
	LOCK(ctx);

	/* A stop ends the run under way, not the context: reported once, a later step serves again. */
	if (atomic_exchange(&ctx->stopped, 0))
		return ELK_STEP_DONE;
	/* Devices belong to the frame loop: no frame waits longer than this, served or not. */
	if (ctx->device_count &&
	    (max_wait_ms < 0 || max_wait_ms > ELK_FRAME_MS))
		max_wait_ms = ELK_FRAME_MS;
	now = os_now_ms();
	if (ctx->tui.interval_ms)
	{
		u32 due = tui_wait_ms(&ctx->tui, now);

		if (max_wait_ms < 0 ||
		    (u32)max_wait_ms > due)
			max_wait_ms = due > 60000 ? 60000 : (int)due;
	}
	for (u32 i = 0; i < ctx->device_count; i++)
		device_tick(ctx->devices[i], now);
	for (u32 i = 0; i < ELK_MAX_ENDPOINTS; i++)
	{
		if (ctx->endpoints[i] &&
		    ctx->endpoints[i]->in_use)
		{
			endpoints[i] = &ctx->endpoints[i]->endpoint;
			live++;
		}
	}
	/* Endpoints record what they wait for; with none, devices and remotes keep the loop alive. */
	rc = endpoint_group_gather(endpoints, ELK_MAX_ENDPOINTS, &ctx->group, max_wait_ms);
	if (!live &&
	    (ctx->device_count || ctx->remotes.count))
		rc = ELK_STEP_CONTINUE;
	if (rc == ELK_STEP_CONTINUE)
	{
		/* With devices only the table is empty and the frame is slept out, the lock free too. */
		if (!frame_wait(ctx, max_wait_ms, &waited))
			rc = ELK_STEP_ERROR;
		else if (waited &&
			 live)
			rc = endpoint_group_replay(endpoints, ELK_MAX_ENDPOINTS, &ctx->group);
	}
	/* The TUI ticks the devices it draws: at the time after the wait and the requests, since
	 * a request may have ticked them later than the frame's start (no tick goes backwards). */
	tui_update(&ctx->tui, ctx->devices, ctx->device_count, os_now_ms());
	return rc;
}

int
elk_run(elk_t* ctx)
{
	int rc;
	bool any = false;

	for (u32 i = 0; i < ELK_MAX_ENDPOINTS; i++)
		any = any || (ctx->endpoints[i] && ctx->endpoints[i]->in_use);
	if (!any)
		LOG_WARN(ctx->remotes.count ? "no endpoint to run; the devices are simulated and the remotes served" :
					      "no endpoint to run; the devices are only simulated");
	/* One frame at a time: the lock is free between frames for other threads. */
	while ((rc = elk_step(ctx, ELK_FRAME_MS)) == ELK_STEP_CONTINUE)
		;
	LOCK(ctx);
	/* The endpoints may have ended the run before a step saw the stop: it is used up either way. */
	ctx->stopped = 0;
	for (u32 i = 0; i < ELK_MAX_ENDPOINTS; i++)
	{
		if (ctx->endpoints[i] &&
		    ctx->endpoints[i]->in_use)
			endpoint_close(&ctx->endpoints[i]->endpoint);
	}
	tui_close(&ctx->tui);
	return rc == ELK_STEP_ERROR ? 1 : 0;
}

int
elk_endpoint_run(elk_endpoint_t* endpoint)
{
	int rc;

	while ((rc = elk_endpoint_step(endpoint, -1)) == ELK_STEP_CONTINUE)
		;
	{
		LOCK(endpoint->ctx);
		endpoint_close(&endpoint->endpoint);
	}
	return rc == ELK_STEP_ERROR ? 1 : 0;
}

void
elk_remove_endpoint(elk_endpoint_t* endpoint)
{
	LOCK(endpoint ? endpoint->ctx : NULL);
	if (!endpoint || !endpoint->in_use)
		return;
	endpoint_close(&endpoint->endpoint);
	endpoint->in_use = false;
}

/** @brief Adapts the net-layer frame hook to the public one. */
static u32
frame_trampoline(void* user, net_frame_dir_t dir, const char* peer, u8* data, u32 len, u32 capacity)
{
	elk_endpoint_t*	endpoint = user;
	elk_frame_t		frame  = {
		.direction = dir == NET_FRAME_SENT ? ELK_FRAME_SENT : ELK_FRAME_RECEIVED,
		.transport      = endpoint->endpoint.transport,
		.peer      = peer ? peer : "",
		.data      = data,
		.len       = len,
		.capacity  = capacity,
	};
	size_t			out    = endpoint->frame_fn(endpoint->frame_user, endpoint, &frame);

	return out > capacity ? capacity + 1 : (u32)out;
}

elk_result_t
elk_endpoint_set_frame_hook(elk_endpoint_t* endpoint, elk_frame_fn fn, void* user)
{
	LOCK(endpoint ? endpoint->ctx : NULL);
	if (!endpoint ||
	    !endpoint->in_use)
		return fail(endpoint ? endpoint->ctx : NULL, ELK_ERR_INVALID, "a running endpoint is required");
	endpoint->frame_fn          = fn;
	endpoint->frame_user        = user;
	endpoint->endpoint.obs.frame_fn   = fn ? frame_trampoline : NULL;
	endpoint->endpoint.obs.frame_user = endpoint;
	return ELK_OK;
}

/** @brief Adapts the net-layer connection hook to the public one. */
static void
conn_trampoline(void* user, u64 id, const char* peer, net_close_reason_t reason)
{
	elk_endpoint_t*	endpoint = user;
	elk_connection_t	event  = {
		.connected = reason == NET_CLOSE_NONE,
		.id        = id,
		.transport      = endpoint->endpoint.transport,
		.peer      = peer,
		.reason    = (elk_close_reason_t)reason,
	};

	endpoint->conn_fn(endpoint->conn_user, endpoint, &event);
}

elk_result_t
elk_endpoint_set_connection_hook(elk_endpoint_t* endpoint, elk_connection_fn fn, void* user)
{
	LOCK(endpoint ? endpoint->ctx : NULL);
	if (!endpoint ||
	    !endpoint->in_use)
		return fail(endpoint ? endpoint->ctx : NULL, ELK_ERR_INVALID, "a running endpoint is required");
	endpoint->conn_fn              = fn;
	endpoint->conn_user            = user;
	endpoint->endpoint.obs.conn_fn   = fn ? conn_trampoline : NULL;
	endpoint->endpoint.obs.conn_user = endpoint;
	return ELK_OK;
}

const char*
elk_endpoint_pty_name(const elk_endpoint_t* endpoint)
{
	LOCK(endpoint ? endpoint->ctx : NULL);
	return endpoint_pty_name(&endpoint->endpoint);
}

elk_endpoint_t*
elk_endpoint_at(elk_t* ctx, size_t index)
{
	LOCK(ctx);
	for (u32 i = 0; ctx && i < ELK_MAX_ENDPOINTS; i++)
	{
		if (ctx->endpoints[i] &&
		    ctx->endpoints[i]->in_use &&
		    index-- == 0)
			return ctx->endpoints[i];
	}
	return NULL;
}

elk_result_t
elk_endpoint_options(const elk_endpoint_t* endpoint, elk_endpoint_options_t* out)
{
	if (!endpoint ||
	    !out)
		return ELK_ERR_INVALID;
	LOCK(endpoint->ctx);
	*out = options_to_public(&endpoint->options);
	return ELK_OK;
}

/** @brief The log sink is process-wide, like util/log itself. */
static struct
{
	elk_log_fn	fn;
	void*		user;
} g_log_sink;

static inline void
log_trampoline(void* ctx, log_level_t level, const char* message)
{
	(void)ctx;
	g_log_sink.fn(g_log_sink.user, (elk_log_level_t)level, message);
}

void
elk_set_log_sink(elk_log_fn fn, void* user)
{
	g_log_sink.fn   = fn;
	g_log_sink.user = user;
	log_set_sink(fn ? log_trampoline : NULL, NULL);
}

void
elk_set_log_level(elk_log_level_t level)
{
	log_set_level((log_level_t)level);
}

void
elk_set_log_format(elk_log_format_t format)
{
	log_set_format((log_format_t)format);
}

elk_result_t
elk_set_tui(elk_t* ctx, uint32_t interval_ms)
{
	LOCK(ctx);
	if (!ctx ||
	    (interval_ms != 0 && (interval_ms < 10 || interval_ms > 60000)))
		return fail(ctx, ELK_ERR_INVALID, "the terminal UI interval must be 0 or 10 to 60000 milliseconds");
	if (!interval_ms)
	{
		tui_close(&ctx->tui);
		return ELK_OK;
	}
	if (!tui_open(&ctx->tui, ctx->arena, interval_ms))
		return fail(ctx, ELK_ERR_NOMEM, "out of memory opening the terminal UI");
	return ELK_OK;
}

size_t
elk_endpoint_metrics(const elk_endpoint_t* endpoint, char* out, size_t size)
{
	LOCK(endpoint ? endpoint->ctx : NULL);
	if (!endpoint ||
	    !endpoint->in_use ||
	    !out ||
	    size == 0)
		return 0;
	return net_obs_render_metrics(&endpoint->endpoint.obs, out, size > UINT32_MAX ? UINT32_MAX : (u32)size);
}

/** @brief The host's callback, user pointer and name of one function. */
struct function_hook_t
{
	elk_function_fn fn;
	void*		user;
	char		name[DEVICE_NAME_MAX];
};

/* Adapts the device layer's Modbus-shaped callback to the tagged call and reply of the public one. */
static int
function_trampoline(void* user, device_t* dev, u8 unit, u8 code, const u8* data, u32 len,
		    u8* reply, u32 cap, u32* reply_len)
{
	const struct function_hook_t*	hook  = user;
	elk_call_t			call  = {
		.kind     = ELK_CALL_MODBUS,
		.function = hook->name,
		.payload.modbus = { .unit_id = unit, .function_code = code, .data = data, .len = len },
	};
	elk_reply_t			out   = { .data = reply, .cap = cap };

	hook->fn(hook->user, dev, &call, &out);
	switch (out.kind)
	{
	case ELK_REPLY_DATA:
	{
		*reply_len = out.len > cap ? cap + 1 : (u32)out.len;
		return 0;
	} break;
	case ELK_REPLY_EXCEPTION: { return out.code ? out.code : EXC_SLAVE_DEVICE_FAILURE; } break;
	case ELK_REPLY_NONE: { return DEVICE_FUNCTION_NO_RESPONSE; } break;
	default: { return -2; } break;	/* a broken callback: the device layer answers exception 04 */
	}
}

elk_result_t
elk_device_add_function(elk_device_t* dev, const elk_function_t* function)
{
	elk_t*		ctx  = dev ? dev->owner : NULL;
	struct function_hook_t*	hook = NULL;
	device_function_t	entry = { 0 };
	const char*		error = NULL;
	LOCK(ctx);

	if (!dev ||
	    !function ||
	    !function->fn)
		return fail(ctx, ELK_ERR_INVALID, "a function needs a device and a callback");
	if (!function->name ||
	    !name_ok(function->name, sizeof(entry.name)))
		return fail(ctx, ELK_ERR_INVALID, "the function name must be 1 to %u lowercase letters, digits or '-'",
			    (u32)sizeof(entry.name) - 1);
	if (function->id.modbus == 0)
		return fail(ctx, ELK_ERR_INVALID, "function '%s' needs an id: set id.modbus", function->name);
	if (function->id.modbus > 127 ||
	    modbus_fc_is_builtin(function->id.modbus))
		return fail(ctx, ELK_ERR_INVALID, "function '%s': function code %u must be 1-127 and not built in",
			    function->name, function->id.modbus);
	if (dev->gateway)
		return fail(ctx, ELK_ERR_INVALID, "device '%s' is a gateway, it has no functions", dev->name);
	hook = ARENA_PUSH_ARRAY_ALIGNED(dev->arena, struct function_hook_t, 1, _Alignof(struct function_hook_t));
	if (!hook)
		return fail(ctx, ELK_ERR_NOMEM, "out of memory while adding the function");
	hook->fn   = function->fn;
	hook->user = function->user;
	strcpy(hook->name, function->name);
	strcpy(entry.name, function->name);
	entry.modbus_code = function->id.modbus;
	entry.fn          = function_trampoline;
	entry.user        = hook;
	error = device_add_function(dev, &entry);
	return error ? fail(ctx, ELK_ERR_INVALID, "%s", error) : ELK_OK;
}
