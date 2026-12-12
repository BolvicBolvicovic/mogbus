/**
 * @file
 * @brief Browser playground runtime: steps the contexts of the page, also while a call blocks.
 *
 * The page attaches its contexts and drives them with wasm_step() from its own loop. While a
 * blocking call (a client request, a probe) waits, os_wait() runs the idle callback below, which
 * steps the attached contexts once: the call then gets its reply from an endpoint of the same
 * instance. A blocking call made from inside a step (a hook, a callback) cannot step again and
 * waits until its timeout, as it would on a desktop where the step holds the thread.
 */
#include "elk.h"
#include "device/device.h"
#include "device/fault.h"
#include "os/os_wasm.h"
#include "endpoint/endpoint.h"
#include <stdarg.h>
#include <stddef.h>
#include <stdio.h>

#define WASM_EXPORT __attribute__((used, visibility("default")))

typedef struct layout_t layout_t;

/** @brief Limits of the runtime. */
enum
{
	WASM_MAX_CONTEXTS = 8,
	WASM_LAYOUT_SIZE  = 4096,
};

/** @brief The JSON text wasm_layout() builds once. */
struct layout_t
{
	char	text[WASM_LAYOUT_SIZE];
	size_t	len;
};

static elk_t*	g_contexts[WASM_MAX_CONTEXTS];
static bool		g_stepping;
static layout_t		g_layout;

/** @brief One nonblocking step of every attached context; false when already inside one. */
static inline bool
step_all(void* user)
{
	(void)user;
	if (g_stepping)
		return false;
	g_stepping = true;
	for (int i = 0; i < WASM_MAX_CONTEXTS; i++)
	{
		if (g_contexts[i])
			(void)elk_step(g_contexts[i], 0);
	}
	g_stepping = false;
	return true;
}

/** @brief Adds a context to the ones the page steps; false when all slots are taken. */
WASM_EXPORT bool
wasm_attach(elk_t* ctx)
{
	for (int i = 0; i < WASM_MAX_CONTEXTS; i++)
	{
		if (!g_contexts[i])
		{
			g_contexts[i] = ctx;
			os_wasm_set_idle(step_all, NULL);
			return true;
		}
	}
	return false;
}

/** @brief Removes a context; call before elk_destroy(). */
WASM_EXPORT void
wasm_detach(elk_t* ctx)
{
	for (int i = 0; i < WASM_MAX_CONTEXTS; i++)
	{
		if (g_contexts[i] == ctx)
			g_contexts[i] = NULL;
	}
}

/** @brief The page loop's step: one nonblocking step of every attached context. */
WASM_EXPORT void
wasm_step(void)
{
	(void)step_all(NULL);
}

/** @brief Forgets every context and closes every virtual socket (after destroying the contexts). */
WASM_EXPORT void
wasm_reset(void)
{
	for (int i = 0; i < WASM_MAX_CONTEXTS; i++)
		g_contexts[i] = NULL;
	os_wasm_reset();
}

static void __attribute__((format(printf, 1, 2)))
emit(const char* fmt, ...)
{
	va_list args;

	va_start(args, fmt);
	if (g_layout.len < sizeof(g_layout.text))
		g_layout.len += (size_t)vsnprintf(g_layout.text + g_layout.len,
						  sizeof(g_layout.text) - g_layout.len, fmt, args);
	va_end(args);
}

/** @brief Emits `"field":offset`, comma-separated. */
#define FIELD(type, field)	emit(",\"%s\":%zu", #field, offsetof(type, field))

static inline const char* transport_name(int i)	{ return elk_transport_name((elk_transport_t)i); }
static inline const char* space(int i)		{ return space_name((space_kind_t)i); }
static inline const char* fault_name(int i)	{ return fault_kind_name((fault_kind_t)i); }
/* elk_corrupt_mode_t is the internal mode minus one (FAULT_CORRUPT_NONE has no public value). */
static inline const char* corrupt_mode(int i)	{ return fault_corrupt_mode_name((fault_corrupt_mode_t)(i + 1)); }

/** @brief Emits `,"key":[names...]` from the library's own name function. */
static inline void
names(const char* key, const char* (*name)(int), int count)
{
	emit(",\"%s\":[", key);
	for (int i = 0; i < count; i++)
		emit("%s\"%s\"", i ? "," : "", name(i));
	emit("]");
}

/**
 * @brief Struct offsets and enum names the page needs, as one JSON object.
 *
 * The page reads elk_* structs straight from wasm memory; taking the offsets from the compiler
 * keeps it right when include/elk.h changes, and the names come from the library's tables.
 */
WASM_EXPORT const char*
wasm_layout(void)
{
	if (g_layout.len)
		return g_layout.text;
	emit("{\"endpoint\":{\"size\":%zu", sizeof(elk_endpoint_options_t));
	FIELD(elk_endpoint_options_t, id);
	FIELD(elk_endpoint_options_t, transport);
	FIELD(elk_endpoint_options_t, address);
	FIELD(elk_endpoint_options_t, port);
	emit("},\"device\":{\"size\":%zu", sizeof(elk_device_info_t));
	FIELD(elk_device_info_t, name);
	FIELD(elk_device_info_t, unit_id);
	FIELD(elk_device_info_t, faults);
	emit(",\"fault_size\":%zu", sizeof(((elk_device_info_t*)0)->faults[0]));
	emit(",\"fault_present\":%zu,\"fault_percent\":%zu,\"fault_delay_ms\":%zu,\"fault_code\":%zu",
	     offsetof(elk_device_info_t, faults[0].present) - offsetof(elk_device_info_t, faults),
	     offsetof(elk_device_info_t, faults[0].percent) - offsetof(elk_device_info_t, faults),
	     offsetof(elk_device_info_t, faults[0].delay_ms) - offsetof(elk_device_info_t, faults),
	     offsetof(elk_device_info_t, faults[0].code) - offsetof(elk_device_info_t, faults));
	emit(",\"fault_scheduled\":%zu",
	     offsetof(elk_device_info_t, faults[0].scheduled) - offsetof(elk_device_info_t, faults));
	emit("},\"point\":{\"size\":%zu", sizeof(elk_point_t));
	emit(",\"space\":%zu,\"address\":%zu", offsetof(elk_point_t, id.modbus.space),
	     offsetof(elk_point_t, id.modbus.address));
	FIELD(elk_point_t, type);
	FIELD(elk_point_t, kind);
	FIELD(elk_point_t, read_only);
	FIELD(elk_point_t, note);
	FIELD(elk_point_t, unit);
	emit("},\"value\":{\"size\":%zu", sizeof(elk_value_t));
	FIELD(elk_value_t, type);
	FIELD(elk_value_t, value);
	FIELD(elk_value_t, text);
	FIELD(elk_value_t, text_size);
	emit("},\"fault\":{\"size\":%zu", sizeof(elk_fault_t));
	FIELD(elk_fault_t, percent);
	FIELD(elk_fault_t, delay_ms);
	FIELD(elk_fault_t, code);
	FIELD(elk_fault_t, mode);
	FIELD(elk_fault_t, schedule_count);
	emit("},\"remote\":{\"size\":%zu", sizeof(elk_remote_info_t));
	FIELD(elk_remote_info_t, name);
	FIELD(elk_remote_info_t, endpoint);
	FIELD(elk_remote_info_t, ok);
	FIELD(elk_remote_info_t, sent);
	FIELD(elk_remote_info_t, failed);
	FIELD(elk_remote_info_t, last_error);
	emit("},\"client\":{\"size\":%zu", sizeof(elk_client_options_t));
	FIELD(elk_client_options_t, transport);
	FIELD(elk_client_options_t, address);
	FIELD(elk_client_options_t, port);
	FIELD(elk_client_options_t, timeout_ms);
	emit("}");
	names("transports", transport_name, ELK_TRANSPORT_RTU_UDP + 1);
	names("spaces", space, ELK_SPACE_COUNT);
	names("faults", fault_name, ELK_FAULT_KIND_COUNT);
	names("corrupt_modes", corrupt_mode, ELK_CORRUPT_CHECKSUM + 1);
	emit("}");
	return g_layout.text;
}
