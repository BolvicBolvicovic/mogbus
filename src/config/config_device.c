/**
 * @file
 * @brief Parses one (device ...) form: points, identification, files, FIFOs, faults, machines.
 */
#include "config/config_device.h"
#include "config/config_fault.h"
#include "config/config_machine.h"
#include "device/point_options.h"
#include "elk.h"
#include "util/log.h"
#include "util/name.h"
#include "vlib/macros.h"
#include <math.h>
#include <stdio.h>
#include <string.h>

typedef struct item_entry_t item_entry_t;
typedef struct id_member_t id_member_t;

/** @brief Value types as the config spells them; VT_BOOL is implied by coils and discrete inputs. */
static const char* const TYPE_NAMES[] = {
	[VT_U16] = "u16", [VT_S16] = "s16", [VT_U32] = "u32", [VT_S32] = "s32", [VT_F32] = "float32",
	[VT_U64] = "u64", [VT_S64] = "s64", [VT_F64] = "float64", [VT_STRING] = "string",
};
static const char* const CLOCK_NAMES[] = {
	[CLOCKF_YEAR] = "year", [CLOCKF_MONTH] = "month", [CLOCKF_DAY] = "day", [CLOCKF_WEEKDAY] = "weekday",
	[CLOCKF_HOUR] = "hour", [CLOCKF_MINUTE] = "minute", [CLOCKF_SECOND] = "second", [CLOCKF_UNIX] = "unix",
};
static const char* const RAMP_MODE_NAMES[] = { [RAMP_WRAP] = "wrap", [RAMP_BOUNCE] = "bounce", [RAMP_HOLD] = "hold" };
/** @brief Option values that are not enums: the index is the meaning (0 the default). */
static const char* const PADDING_NAMES[] = { "nul", "space" };
static const char* const DIST_NAMES[]  = { "uniform", "gaussian" };

/* --- simple device options --- */

static bool
parse_device_id_string(form_ctx_t* ctx, s7_pointer item, device_t* dev, u32 id)
{
	FORM_SCOPE(ctx, item);
	static const char* const names[DEVICE_ID_STANDARD_COUNT] = {
		[DEVICE_ID_VENDOR_NAME]           = "vendor-name",
		[DEVICE_ID_PRODUCT_CODE]          = "product-code",
		[DEVICE_ID_MAJOR_MINOR_REVISION]  = "major-minor-revision",
		[DEVICE_ID_VENDOR_URL]            = "vendor-url",
		[DEVICE_ID_PRODUCT_NAME]          = "product-name",
		[DEVICE_ID_MODEL_NAME]            = "model-name",
		[DEVICE_ID_USER_APPLICATION_NAME] = "user-application-name",
	};
	const char*	value = NULL;

	if (!form_get_string(ctx, item, &value))
		return false;

	if (strlen(value) > DEVICE_ID_OBJECT_MAX)
		return form_fail(ctx, "%s: %s is too long (max %d bytes, "
				 "limited by FC 43 / 0x2B MEI 14 response size)",
				 form_text(ctx, item), names[id], DEVICE_ID_OBJECT_MAX);

	strcpy(dev->device_id[id], value);
	return true;
}

static inline bool parse_vendor_name(form_ctx_t* ctx, s7_pointer item, device_t* dev) { return parse_device_id_string(ctx, item, dev, DEVICE_ID_VENDOR_NAME); }
static inline bool parse_product_code(form_ctx_t* ctx, s7_pointer item, device_t* dev) { return parse_device_id_string(ctx, item, dev, DEVICE_ID_PRODUCT_CODE); }
static inline bool parse_major_minor_revision(form_ctx_t* ctx, s7_pointer item, device_t* dev) { return parse_device_id_string(ctx, item, dev, DEVICE_ID_MAJOR_MINOR_REVISION); }
static inline bool parse_vendor_url(form_ctx_t* ctx, s7_pointer item, device_t* dev) { return parse_device_id_string(ctx, item, dev, DEVICE_ID_VENDOR_URL); }
static inline bool parse_product_name(form_ctx_t* ctx, s7_pointer item, device_t* dev) { return parse_device_id_string(ctx, item, dev, DEVICE_ID_PRODUCT_NAME); }
static inline bool parse_model_name(form_ctx_t* ctx, s7_pointer item, device_t* dev) { return parse_device_id_string(ctx, item, dev, DEVICE_ID_MODEL_NAME); }
static inline bool parse_user_application_name(form_ctx_t* ctx, s7_pointer item, device_t* dev) { return parse_device_id_string(ctx, item, dev, DEVICE_ID_USER_APPLICATION_NAME); }

/** @brief Repeatable (device-id-object ID "Text"), stored in ascending ID order. */
static bool
parse_device_id_object(form_ctx_t* ctx, s7_pointer item, device_t* dev)
{
	FORM_SCOPE(ctx, item);
	const char*	value = NULL;
	const char*	error = NULL;
	s64		id    = 0;

	if (s7_list_length(ctx->sc, item) != 3)
		return form_fail(ctx, "%s: expected (device-id-object ID \"Text\")",
				 form_text(ctx, item));
	if (!s7_is_integer(s7_cadr(item)))
		return form_fail(ctx, "%s: device-id-object ID must be a whole number",
				 form_text(ctx, item));

	id = (s64)s7_integer(s7_cadr(item));
	if (id < 0x80 || id > 0xFF)
		return form_fail(ctx, "%s: device-id-object ID must be between 128 and 255",
				 form_text(ctx, item));
	if (!s7_is_string(s7_caddr(item)))
		return form_fail(ctx, "%s: device-id-object text must be in double quotes",
				 form_text(ctx, item));

	value = s7_string(s7_caddr(item));
	if (value[0] == '\0')
		return form_fail(ctx, "%s: device-id-object text must not be empty",
				 form_text(ctx, item));
	if (strlen(value) > DEVICE_ID_OBJECT_MAX)
		return form_fail(ctx, "%s: device-id-object text is too long (max %d bytes, "
				 "limited by FC 43 / 0x2B MEI response size)",
				 form_text(ctx, item), DEVICE_ID_OBJECT_MAX);
	if (dev->extended_id_count >= DEVICE_MAX_EXTENDED_IDS)
		return form_fail(ctx, "%s: too many device-id-object entries (max %d)",
				 form_text(ctx, item), DEVICE_MAX_EXTENDED_IDS);

	error = device_add_id_object(dev, (u8)id, value);
	if (error)
		return form_fail(ctx, "%s: device-id-object %d %s", form_text(ctx, item), (int)id, error);
	return true;
}

static inline bool
parse_any_unit(form_ctx_t* ctx, s7_pointer item, device_t* dev)
{
	FORM_SCOPE(ctx, item);
	return form_get_bool(ctx, item, &dev->any_unit);
}

/* --- (id ...) --- */

/** @brief Reads one protocol member of an (id ...) form into the ids. */
typedef bool (*id_member_parser_t)(form_ctx_t*, s7_pointer, elk_protocol_ids_t*);

/** @brief One protocol of an (id ...) form: its name and the parser of its member. */
struct id_member_t
{
	const char*		name;
	id_member_parser_t	parse;
};

/* (modbus UNIT) addresses a device, (modbus (TABLE ADDRESS)) a point: both spell the one
 * Modbus id, and the device and point parsers reject the form of the other target. */
static bool
parse_modbus_id(form_ctx_t* ctx, s7_pointer form, elk_protocol_ids_t* ids)
{
	FORM_SCOPE(ctx, form);
	static const struct { const char* name; space_kind_t space; } MAPPINGS[] = {
		{ "coil", SPACE_COIL }, { "discrete", SPACE_DISCRETE },
		{ "input", SPACE_INPUT }, { "holding", SPACE_HOLDING },
	};
	s7_pointer	address_form = s7_cadr(form);
	const char*	head         = NULL;
	s64		value        = 0;
	u32		m            = 0;

	if (s7_list_length(ctx->sc, form) != 2)
		return form_fail(ctx, "%s: expected (modbus UNIT) or (modbus (TABLE ADDRESS))",
				 form_text(ctx, form));

	if (s7_is_integer(address_form))
	{
		value = (s64)s7_integer(address_form);
		if (value < 0 || value > 255)
			return form_fail(ctx, "%s: expected (modbus UNIT) with a whole number between 0 and 255",
					 form_text(ctx, form));
		ids->modbus.space   = ELK_SPACE_NONE;
		ids->modbus.address = (uint32_t)value;
		return true;
	}

	head = form_head_name(address_form);
	if (!head)
		return form_fail(ctx, "%s: expected (modbus UNIT) or (modbus (TABLE ADDRESS))",
				 form_text(ctx, form));
	while (m < ARRAY_COUNT(MAPPINGS) &&
	       strcmp(head, MAPPINGS[m].name) != 0)
		m++;
	if (m == ARRAY_COUNT(MAPPINGS))
		return form_fail(ctx, "%s: unknown space '%s' (use coil, discrete, input or holding)",
				 form_text(ctx, form), head);
	if (s7_list_length(ctx->sc, address_form) != 2 ||
	    !s7_is_integer(s7_cadr(address_form)))
		return form_fail(ctx, "%s: expected (%s ADDRESS) with a whole-number address",
				 form_text(ctx, form), head);
	value = (s64)s7_integer(s7_cadr(address_form));
	if (value < 0 || value > 65535)
		return form_fail(ctx, "%s: address must be between 0 and 65535",
				 form_text(ctx, address_form));
	ids->modbus.space   = (elk_space_t)MAPPINGS[m].space;
	ids->modbus.address = (uint32_t)value;
	return true;
}

/* (mqtt "TOPIC"): the topic prefix of a device or the topic of a point; the target parser
 * checks its own length limit. */
static bool
parse_mqtt_id(form_ctx_t* ctx, s7_pointer form, elk_protocol_ids_t* ids)
{
	FORM_SCOPE(ctx, form);
	const char*	text = NULL;

	if (!form_get_string(ctx, form, &text))
		return false;
	if (!text[0])
		return form_fail(ctx, "%s: the mqtt id must not be empty", form_text(ctx, form));
	ids->mqtt = text;
	return true;
}

/** @brief The members of an (id ...) form: a new application protocol adds one entry. */
static const id_member_t ID_MEMBERS[] = {
	{ "modbus", parse_modbus_id },
	{ "mqtt",   parse_mqtt_id   },
};

/**
 * @brief Parses the (id ...) form of a device or a point into @p ids.
 *
 * The form names its protocol members only; the device and point parsers check that each
 * member fits the target and copy the ids into the device or point.
 */
static bool
parse_id(form_ctx_t* ctx, s7_pointer item, elk_protocol_ids_t* ids)
{
	FORM_SCOPE(ctx, item);
	const char*	names[ARRAY_COUNT(ID_MEMBERS)];
	s7_pointer	options = s7_cdr(item);

	*ids = (elk_protocol_ids_t){ 0 };
	for (u32 i = 0; i < ARRAY_COUNT(ID_MEMBERS); i++)
		names[i] = ID_MEMBERS[i].name;
	if (!form_check_keys(ctx, options, names, ARRAY_COUNT(names), "id"))
		return false;
	for (s7_pointer p = options; s7_is_pair(p); p = s7_cdr(p))
	{
		const char*	head = form_head_name(s7_car(p));

		for (u32 m = 0; m < ARRAY_COUNT(ID_MEMBERS); m++)
		{
			if (strcmp(head, ID_MEMBERS[m].name) != 0)
				continue;
			if (!ID_MEMBERS[m].parse(ctx, s7_car(p), ids))
				return false;
			break;
		}
	}
	return true;
}

/* (id (modbus UNIT) (mqtt "/prefix")): the per-protocol addresses of the device. Modbus
 * clients address it by the unit id; an MQTT publisher puts the (mqtt ...) topics of its
 * points below the prefix. */
static bool
parse_device_id(form_ctx_t* ctx, s7_pointer item, device_t* dev)
{
	FORM_SCOPE(ctx, item);
	elk_protocol_ids_t	ids    = { 0 };
	s7_pointer		modbus = NULL;

	if (!parse_id(ctx, item, &ids))
		return false;
	modbus = form_find(ctx, s7_cdr(item), "modbus");
	if (form_is_absent(ctx, modbus))
		return form_fail(ctx, "%s: the id needs (modbus UNIT): Modbus clients address the device by its unit id",
				 form_text(ctx, item));
	if (ids.modbus.space != ELK_SPACE_NONE)
		return form_fail(ctx, "%s: expected (modbus UNIT) with a whole number between 0 and 255",
				 form_text(ctx, modbus));
	dev->unit_id = (u8)ids.modbus.address;
	if (ids.mqtt)
	{
		if (!device_mqtt_prefix_ok(ids.mqtt))
			return form_fail(ctx, "%s: the mqtt prefix must be 1 to %d bytes without '+' or '#'",
					 form_text(ctx, item), DEVICE_MQTT_PREFIX_MAX - 1);
		strcpy(dev->mqtt_prefix, ids.mqtt);
	}
	return true;
}

/* (endpoints "a" "b" ...): the endpoints of the file that serve this device. */
static bool
parse_endpoints(form_ctx_t* ctx, s7_pointer item, device_t* dev)
{
	FORM_SCOPE(ctx, item);
	if (dev->endpoint_count > 0)
		return form_fail(ctx, "device '%s': endpoints is given more than once", dev->name);
	if (!s7_is_pair(s7_cdr(item)))
		return form_fail(ctx, "%s: expected (endpoints \"ID\" ...) with at least one endpoint id",
				 form_text(ctx, item));
	for (s7_pointer p = s7_cdr(item); s7_is_pair(p); p = s7_cdr(p))
	{
		const char*	error;

		if (!s7_is_string(s7_car(p)))
			return form_fail(ctx, "%s: endpoint ids are strings", form_text(ctx, item));
		if (device_bound_to(dev, s7_string(s7_car(p))))
			return form_fail(ctx, "device '%s': endpoint '%s' is listed twice", dev->name,
					 s7_string(s7_car(p)));
		error = device_add_endpoint(dev, s7_string(s7_car(p)));
		if (error)
			return form_fail(ctx, "%s: %s", form_text(ctx, item), error);
	}
	return true;
}

static bool
parse_exception_status(form_ctx_t* ctx, s7_pointer item, device_t* dev)
{
	FORM_SCOPE(ctx, item);
	s64	status = 0;

	if (!form_get_int(ctx, item, 0, 255, &status))
		return false;

	dev->exception_status = (u8)status;
	return true;
}

static bool
parse_server_id(form_ctx_t* ctx, s7_pointer item, device_t* dev)
{
	FORM_SCOPE(ctx, item);
	s64	id = 0;

	if (!form_get_int(ctx, item, 0, 255, &id))
		return false;

	dev->server_id = (u8)id;
	return true;
}

static bool
parse_run_indicator(form_ctx_t* ctx, s7_pointer item, device_t* dev)
{
	FORM_SCOPE(ctx, item);
	s64	status = 0;

	if (!form_get_int(ctx, item, 0, 255, &status))
		return false;

	dev->run_indicator = (u8)status;
	return true;
}

static inline int
hex_digit(char c)
{
	if (c >= '0' && c <= '9')
		return c - '0';
	if (c >= 'a' && c <= 'f')
		return c - 'a' + 10;
	if (c >= 'A' && c <= 'F')
		return c - 'A' + 10;
	return -1;
}

static bool
parse_server_id_additional_data(form_ctx_t* ctx, s7_pointer item, device_t* dev)
{
	FORM_SCOPE(ctx, item);
	u8	bytes[DEVICE_SERVER_ID_ADDITIONAL_DATA_MAX];
	const char*	label = "server-id-additional-data";
	const char*	text  = NULL;
	size_t	len   = 0;

	if (!form_get_string(ctx, item, &text))
		return false;

	len = strlen(text);
	if (len > 2u * DEVICE_SERVER_ID_ADDITIONAL_DATA_MAX)
		return form_fail(ctx, "%s: too many hex digits (max %d bytes of additional data, "
				 "limited by the FC 17 response PDU size)",
				 label, DEVICE_SERVER_ID_ADDITIONAL_DATA_MAX);
	if (len % 2 != 0)
		return form_fail(ctx, "%s: expected an even number of hex digits", label);

	for (size_t i = 0; i < len; i += 2)
	{
		int	hi = hex_digit(text[i]);
		int	lo = hex_digit(text[i + 1]);

		if (hi < 0 || lo < 0)
			return form_fail(ctx, "%s: invalid hex digit at position %u (use 0-9, a-f or A-F)",
					 label, (u32)(hi < 0 ? i : i + 1));
		bytes[i / 2] = (u8)((hi << 4) | lo);
	}

	memcpy(dev->server_id_additional_data, bytes, len / 2);
	dev->server_id_additional_data_len = (u8)(len / 2);
	return true;
}

/** @brief Repeatable (canopen-object NODE INDEX SUBINDEX "HEXBYTES"). */
static bool
parse_canopen_object(form_ctx_t* ctx, s7_pointer item, device_t* dev)
{
	FORM_SCOPE(ctx, item);
	s7_pointer		hex_f = NULL;
	const char*		text  = NULL;
	const char*		error = NULL;
	s64			node  = 0;
	s64			index = 0;
	s64			sub   = 0;
	u8			bytes[DEVICE_MAX_CANOPEN_OBJECT_BYTES];
	size_t			len   = 0;

	if (s7_list_length(ctx->sc, item) != 5 ||
	    !s7_is_integer(s7_list_ref(ctx->sc, item, 1)) ||
	    !s7_is_integer(s7_list_ref(ctx->sc, item, 2)) ||
	    !s7_is_integer(s7_list_ref(ctx->sc, item, 3)))
		return form_fail(ctx, "%s: expected (canopen-object NODE INDEX SUBINDEX \"HEXBYTES\")",
				 form_text(ctx, item));

	node  = s7_integer(s7_list_ref(ctx->sc, item, 1));
	index = s7_integer(s7_list_ref(ctx->sc, item, 2));
	sub   = s7_integer(s7_list_ref(ctx->sc, item, 3));
	if (node < 1 || node > 127)
		return form_fail(ctx, "%s: CANopen node must be between 1 and 127", form_text(ctx, item));
	if (index < 0 || index > 65535)
		return form_fail(ctx, "%s: CANopen index must be between 0 and 65535", form_text(ctx, item));
	if (sub < 0 || sub > 255)
		return form_fail(ctx, "%s: CANopen subindex must be between 0 and 255", form_text(ctx, item));

	hex_f = s7_list_ref(ctx->sc, item, 4);
	if (!s7_is_string(hex_f))
		return form_fail(ctx, "%s: HEXBYTES must be in double quotes", form_text(ctx, item));

	text = s7_string(hex_f);
	len  = strlen(text);
	if (len < 2)
		return form_fail(ctx, "%s: too few hex digits (at least 1 byte)", form_text(ctx, item));
	if (len > 2u * DEVICE_MAX_CANOPEN_OBJECT_BYTES)
		return form_fail(ctx, "%s: too many hex digits (max %u bytes of CANopen object data)",
				 form_text(ctx, item), (u32)DEVICE_MAX_CANOPEN_OBJECT_BYTES);
	if (len % 2 != 0)
		return form_fail(ctx, "%s: expected an even number of hex digits", form_text(ctx, item));

	for (size_t i = 0; i < len; i += 2)
	{
		int	hi = hex_digit(text[i]);
		int	lo = hex_digit(text[i + 1]);

		if (hi < 0 || lo < 0)
			return form_fail(ctx, "%s: invalid hex digit at position %u (use 0-9, a-f or A-F)",
					 form_text(ctx, item), (u32)(hi < 0 ? i : i + 1));
		bytes[i / 2] = (u8)((hi << 4) | lo);
	}

	error = device_add_canopen_object(dev, (u8)node, (u16)index, (u8)sub, (u16)(len / 2), bytes);
	if (error)
		return form_fail(ctx, "%s: %s", form_text(ctx, item), error);
	return true;
}

static bool
parse_com_status(form_ctx_t* ctx, s7_pointer item, device_t* dev)
{
	FORM_SCOPE(ctx, item);
	s64	status = 0;

	if (!form_get_int(ctx, item, 0, 65535, &status))
		return false;
	if (status != 0 && status != 65535)
		return form_fail(ctx, "%s: must be 0 (ready) or 65535 (busy)",
				 form_text(ctx, item));

	dev->com_status = (u16)status;
	return true;
}

static bool
parse_com_event(form_ctx_t* ctx, s7_pointer item, device_t* dev)
{
	FORM_SCOPE(ctx, item);
	s64	event = 0;

	if (!form_get_int(ctx, item, 0, 255, &event))
		return false;
	if (dev->com_event_log_count >= DEVICE_MAX_COM_EVENTS)
		return form_fail(ctx, "%s: too many (com-event ...) entries (max %d)",
				 form_text(ctx, item), DEVICE_MAX_COM_EVENTS);

	dev->com_events[dev->com_event_log_count++] = (u8)event;
	return true;
}

/**
 * @brief Device-level (note "text") is documentation for humans.
 *
 * It is checked and ignored; a note inside a point is kept and shown next to the point.
 */
static inline bool
parse_note(form_ctx_t* ctx, s7_pointer item, device_t* dev)
{
	FORM_SCOPE(ctx, item);
	const char*	text = NULL;

	(void)dev;
	return form_get_string(ctx, item, &text);
}

static inline bool
parse_fault(form_ctx_t* ctx, s7_pointer item, device_t* dev)
{
	FORM_SCOPE(ctx, item);
	return config_parse_fault(ctx, item, &dev->faults, CONFIG_FAULT_DEVICE, "device");
}

/* --- points --- */

static bool
parse_ramp(form_ctx_t* ctx, s7_pointer item, elk_point_t* point)
{
	FORM_SCOPE(ctx, item);
	static const char* const keys[] = { "from", "to", "step", "every-ms", "mode" };
	s7_pointer	options = s7_cdr(item);
	s64		every   = 1000;
	u32		mode    = RAMP_WRAP;

	point->ramp.step = 1.0;

	if (!form_check_keys(ctx, options, keys, ARRAY_COUNT(keys), "ramp"))
		return false;

	if (!form_need(ctx, options, "from", "ramp") || !form_need(ctx, options, "to", "ramp"))
		return false;

	if (!form_opt_number(ctx, options, "from", &point->ramp.from))
		return false;

	if (!form_opt_number(ctx, options, "to", &point->ramp.to))
		return false;

	if (!form_opt_number(ctx, options, "step", &point->ramp.step))
		return false;

	if (!form_opt_int(ctx, options, "every-ms", 1, 86400000, &every))
		return false;

	if (!form_opt_choice(ctx, options, "mode", RAMP_MODE_NAMES, ARRAY_COUNT(RAMP_MODE_NAMES), &mode))
		return false;

	point->kind           = ELK_POINT_RAMP;
	point->ramp.every_ms  = (u32)every;
	point->ramp.mode      = (elk_ramp_mode_t)mode;
	return true;
}

/** @brief Reads (clock FIELD) or (clock FIELD (utc on)). */
static bool
parse_clock(form_ctx_t* ctx, s7_pointer item, elk_point_t* point)
{
	FORM_SCOPE(ctx, item);
	static const char* const keys[] = { "utc" };
	s7_pointer	field = s7_is_pair(s7_cdr(item)) ? s7_cadr(item) : s7_nil(ctx->sc);
	s7_pointer	options = s7_is_pair(s7_cdr(item)) ? s7_cddr(item) : s7_nil(ctx->sc);
	bool		utc = false;

	if (!s7_is_symbol(field))
		return form_fail(ctx, "%s: expected (clock FIELD) with FIELD one of year, month, day, weekday, hour, minute, second, unix",
				 form_text(ctx, item));
	for (u32 i = 0; i < ARRAY_COUNT(CLOCK_NAMES); i++)
	{
		if (strcmp(s7_symbol_name(field), CLOCK_NAMES[i]) != 0)
			continue;
		point->clock_field = (elk_clock_field_t)i;
		break;
	}
	if (strcmp(s7_symbol_name(field), CLOCK_NAMES[point->clock_field]) != 0)
		return form_fail(ctx, "%s: unknown clock field '%s' (use year, month, day, weekday, hour, minute, second or unix)",
				 form_text(ctx, item), s7_symbol_name(field));
	if (!form_check_keys(ctx, options, keys, ARRAY_COUNT(keys), "clock") ||
	    !form_opt_bool(ctx, options, "utc", &utc))
		return false;
	point->kind      = ELK_POINT_CLOCK;
	point->clock_utc = utc;
	return true;
}

/** @brief Sets the member of `value` that matches the point's type, rounded and clamped as the registers are. */
static void
set_start_value(elk_point_t* point, f64 value)
{
	u16	words[4] = { 0 };
	u32	width = encode_value((value_type_t)point->type, WORDS_HIGH_FIRST, BYTES_BIG, value, words);
	u64	raw = 0;

	for (u32 i = 0; i < width; i++)
		raw = raw << 16 | words[i];
	switch (point->type)
	{
	case ELK_TYPE_U16: { point->value.as_u16 = (u16)raw; } break;
	case ELK_TYPE_S16: { point->value.as_s16 = (s16)raw; } break;
	case ELK_TYPE_U32: { point->value.as_u32 = (u32)raw; } break;
	case ELK_TYPE_S32: { point->value.as_s32 = (s32)raw; } break;
	case ELK_TYPE_F32:
	{
		u32	bits = (u32)raw;

		memcpy(&point->value.as_f32, &bits, sizeof(bits));
	} break;
	case ELK_TYPE_U64: { point->value.as_u64 = raw; } break;
	case ELK_TYPE_S64: { point->value.as_s64 = (s64)raw; } break;
	case ELK_TYPE_F64: { memcpy(&point->value.as_f64, &raw, sizeof(raw)); } break;
	default: { INVALID_CODE_PATH; } break;
	}
}

/** @brief The start value `set_start_value()` stored, as a double. */
static f64
start_value(const elk_point_t* point)
{
	switch (point->type)
	{
	case ELK_TYPE_U16: { return point->value.as_u16; } break;
	case ELK_TYPE_S16: { return point->value.as_s16; } break;
	case ELK_TYPE_U32: { return point->value.as_u32; } break;
	case ELK_TYPE_S32: { return point->value.as_s32; } break;
	case ELK_TYPE_F32: { return (f64)point->value.as_f32; } break;
	case ELK_TYPE_U64: { return (f64)point->value.as_u64; } break;
	case ELK_TYPE_S64: { return (f64)point->value.as_s64; } break;
	case ELK_TYPE_F64: { return point->value.as_f64; } break;
	default: { INVALID_CODE_PATH; } break;
	}
	return 0;
}

/**
 * @brief Reads (range (min N) (max N)): the limits of the value.
 *
 * The start value of a static point moves into `range.start`, so this runs after the behaviour was
 * parsed.
 */
static bool
parse_range(form_ctx_t* ctx, s7_pointer item, elk_point_t* point)
{
	FORM_SCOPE(ctx, item);
	static const char* const keys[] = { "min", "max" };
	s7_pointer	options = s7_cdr(item);
	f64		min   = 0;
	f64		max   = 0;
	f64		start = 0;
	f64		limit[3];
	elk_point_t	scratch = { .type = point->type };
	u32		size;

	if (point->type == ELK_TYPE_BOOL ||
	    point->type == ELK_TYPE_STRING ||
	    point->kind == ELK_POINT_CLOCK)
		return form_fail(ctx, "%s: a range needs a numeric point (not bool, string or clock)", form_text(ctx, item));
	if (!form_check_keys(ctx, options, keys, ARRAY_COUNT(keys), "range") ||
	    !form_need(ctx, options, "min", "range") ||
	    !form_need(ctx, options, "max", "range") ||
	    !form_opt_number(ctx, options, "min", &min) ||
	    !form_opt_number(ctx, options, "max", &max))
		return false;
	if (point->kind == ELK_POINT_STATIC)
		start = start_value(point);
	limit[0] = min;
	limit[1] = max;
	limit[2] = start;
	size = point->type == ELK_TYPE_U16 || point->type == ELK_TYPE_S16 ? 2 :
	       point->type == ELK_TYPE_U64 || point->type == ELK_TYPE_S64 || point->type == ELK_TYPE_F64 ? 8 : 4;
	/* min, max and start are three consecutive members of the type, converted as the registers are. */
	memset(&point->value, 0, sizeof(point->value));
	memset(&point->range, 0, sizeof(point->range));
	for (u32 i = 0; i < 3; i++)
	{
		set_start_value(&scratch, limit[i]);
		memcpy((char*)&point->range + i * size, &scratch.value, size);
	}
	point->type = (elk_value_type_t)((unsigned)point->type | ELK_RANGED);
	return true;
}

static bool
parse_static(form_ctx_t* ctx, s7_pointer item, elk_point_t* point)
{
	FORM_SCOPE(ctx, item);
	f64	number = 0;
	bool	on = false;

	point->kind = ELK_POINT_STATIC;
	if (point->type == ELK_TYPE_STRING)
	{
		const char*	text = NULL;

		if (!form_get_string(ctx, item, &text))
			return false;
		for (const char* c = text; *c; c++)
		{
			if (*c < 0x20 ||
			    *c > 0x7E)
				return form_fail(ctx, "%s: string text can only use printable ASCII (0x20-0x7E)",
						 form_text(ctx, item));
		}
		if (strlen(text) > 2u * point->length)
			return form_fail(ctx, "%s: text is longer than %u bytes (2 per register, length %u)",
					 form_text(ctx, item), 2u * point->length, point->length);
		point->text = text;
		return true;
	}

	if (point->type == ELK_TYPE_BOOL)
	{
		if (!form_get_bool(ctx, item, &on))
			return false;
		point->value.as_bool = on;
		return true;
	}

	if (!form_get_number(ctx, item, &number))
		return false;
	if (!isfinite(number) &&
	    point->type != ELK_TYPE_F32 &&
	    point->type != ELK_TYPE_F64)
		return form_fail(ctx, "%s: only float32 and float64 static values can be NaN or infinity",
				 form_text(ctx, item));

	/* s7 integers are 64-bit: keep a 64-bit integer exactly instead of through f64. */
	if (point->type == ELK_TYPE_U64 &&
	    s7_is_integer(s7_cadr(item)))
		point->value.as_u64 = (u64)s7_integer(s7_cadr(item));
	else if (point->type == ELK_TYPE_S64 &&
		 s7_is_integer(s7_cadr(item)))
		point->value.as_s64 = (s64)s7_integer(s7_cadr(item));
	else
		set_start_value(point, number);
	return true;
}

static bool
parse_sine(form_ctx_t* ctx, s7_pointer item, elk_point_t* point)
{
	FORM_SCOPE(ctx, item);
	static const char* const keys[] = { "offset", "amplitude", "period-ms", "phase-deg" };
	s7_pointer	options = s7_cdr(item);
	s64		period  = 0;

	if (!form_check_keys(ctx, options, keys, ARRAY_COUNT(keys), "sine") ||
	    !form_need(ctx, options, "offset", "sine") ||
	    !form_need(ctx, options, "amplitude", "sine") ||
	    !form_need(ctx, options, "period-ms", "sine"))
		return false;

	if (!form_opt_number(ctx, options, "offset", &point->sine.offset) ||
	    !form_opt_number(ctx, options, "amplitude", &point->sine.amplitude) ||
	    !form_opt_number(ctx, options, "phase-deg", &point->sine.phase_deg) ||
	    !form_opt_int(ctx, options, "period-ms", 1, 86400000, &period))
		return false;

	if (!isfinite(point->sine.offset) ||
	    !isfinite(point->sine.amplitude) ||
	    !isfinite(point->sine.phase_deg))
		return form_fail(ctx, "%s: sine numbers must be finite", form_text(ctx, item));

	point->kind           = ELK_POINT_SINE;
	point->sine.period_ms = (u32)period;
	return true;
}

/** @brief Reads (target NUMBER) or (target (holding|input|coil|discrete ADDRESS)). */
static bool
parse_lag_target(form_ctx_t* ctx, s7_pointer options, elk_point_t* point)
{
	s7_pointer	form  = form_find(ctx, options, "target");
	s7_pointer	value = NULL;
	const char*	head  = NULL;
	s64		address = 0;

	if (!form_need(ctx, options, "target", "lag"))
		return false;

	if (s7_list_length(ctx->sc, form) != 2)
		return form_fail(ctx, "%s: expected (target NUMBER) or (target (holding ADDRESS))",
				 form_text(ctx, form));

	value = s7_cadr(form);
	if (s7_is_real(value))
	{
		point->lag.target = (f64)s7_real(value);
		if (!isfinite(point->lag.target))
			return form_fail(ctx, "%s: lag numbers must be finite", form_text(ctx, form));
		return true;
	}

	head = form_head_name(value);
	if (!head ||
	    s7_list_length(ctx->sc, value) != 2 ||
	    !s7_is_integer(s7_cadr(value)))
		return form_fail(ctx, "%s: expected a number or a point like (holding 1)",
				 form_text(ctx, form));

	for (space_kind_t space = 0; space < SPACE_COUNT; space++)
	{
		if (strcmp(head, space_name(space)) != 0)
			continue;

		address = (s64)s7_integer(s7_cadr(value));
		if (address < 0 || address > 65535)
			return form_fail(ctx, "%s: address must be between 0 and 65535",
					 form_text(ctx, value));
		point->lag.target_is_point = true;
		point->lag.target_space    = (elk_space_t)space;
		point->lag.target_address  = (u32)address;
		return true;
	}
	return form_fail(ctx, "%s: expected a number or a point like (holding 1)",
			 form_text(ctx, form));
}

static bool
parse_lag(form_ctx_t* ctx, s7_pointer item, elk_point_t* point)
{
	FORM_SCOPE(ctx, item);
	static const char* const keys[] = { "target", "tau-ms", "initial", "gain", "offset" };
	s7_pointer	options = s7_cdr(item);
	s64		tau     = 0;

	point->lag.gain = 1.0;
	if (!form_check_keys(ctx, options, keys, ARRAY_COUNT(keys), "lag") ||
	    !form_need(ctx, options, "tau-ms", "lag") ||
	    !parse_lag_target(ctx, options, point))
		return false;

	point->lag.has_initial = !form_is_absent(ctx, form_find(ctx, options, "initial"));
	if (!form_opt_int(ctx, options, "tau-ms", 1, 86400000, &tau) ||
	    !form_opt_number(ctx, options, "initial", &point->lag.initial) ||
	    !form_opt_number(ctx, options, "gain", &point->lag.gain) ||
	    !form_opt_number(ctx, options, "offset", &point->lag.offset))
		return false;

	if (!isfinite(point->lag.initial) ||
	    !isfinite(point->lag.gain) ||
	    !isfinite(point->lag.offset))
		return form_fail(ctx, "%s: lag numbers must be finite", form_text(ctx, item));
	/* elk_point_t reads a gain of 0 as 1, so the config cannot say it either. */
	if (point->lag.gain == 0)
		return form_fail(ctx, "%s: gain must not be 0: the value would only be the offset, use (static ...)",
				 form_text(ctx, item));

	point->kind       = ELK_POINT_LAG;
	point->lag.tau_ms = (u32)tau;
	return true;
}

static bool
parse_noise(form_ctx_t* ctx, s7_pointer item, elk_point_t* point)
{
	FORM_SCOPE(ctx, item);
	static const char* const keys[] = { "amplitude", "every-ms", "distribution" };
	s7_pointer	options = s7_cdr(item);
	s64		every   = 1000;
	u32		dist    = 0;

	if (!form_check_keys(ctx, options, keys, ARRAY_COUNT(keys), "noise") ||
	    !form_need(ctx, options, "amplitude", "noise"))
		return false;

	if (!form_opt_number(ctx, options, "amplitude", &point->noise.amplitude) ||
	    !form_opt_int(ctx, options, "every-ms", 1, 86400000, &every) ||
	    !form_opt_choice(ctx, options, "distribution", DIST_NAMES, ARRAY_COUNT(DIST_NAMES), &dist))
		return false;

	if (!isfinite(point->noise.amplitude) ||
	    point->noise.amplitude < 0)
		return form_fail(ctx, "%s: noise amplitude must be 0 or more", form_text(ctx, item));

	point->noise.every_ms  = (u32)every;
	point->noise.gaussian  = dist == 1;
	return true;
}

static bool
parse_degradation(form_ctx_t* ctx, s7_pointer item, bool is_bit, elk_point_t* point)
{
	FORM_SCOPE(ctx, item);
	static const char* const keys[] = { "after-ms", "drift-per-hour", "noise-growth-per-hour",
		"stuck-after-ms", "fail-after-ms" };
	s7_pointer	options = s7_cdr(item);
		s64		after = 0;
	s64		stuck = 0;
	s64		fail  = 0;

	if (!form_check_keys(ctx, options, keys, ARRAY_COUNT(keys), "degradation"))
		return false;

	if (!form_opt_int(ctx, options, "after-ms", 0, 4294967295LL, &after) ||
	    !form_opt_int(ctx, options, "stuck-after-ms", 0, 4294967295LL, &stuck) ||
	    !form_opt_int(ctx, options, "fail-after-ms", 0, 4294967295LL, &fail) ||
	    !form_opt_number(ctx, options, "drift-per-hour", &point->degradation.drift_per_hour) ||
	    !form_opt_number(ctx, options, "noise-growth-per-hour", &point->degradation.noise_growth_per_hour))
		return false;

	if (!isfinite(point->degradation.drift_per_hour) ||
	    !isfinite(point->degradation.noise_growth_per_hour))
		return form_fail(ctx, "%s: degradation numbers must be finite", form_text(ctx, item));

	if (point->degradation.noise_growth_per_hour < 0)
		return form_fail(ctx, "%s: noise-growth-per-hour must be 0 or more", form_text(ctx, item));

	point->degradation.after_ms        = (u32)after;
	point->degradation.has_stuck       = !form_is_absent(ctx, form_find(ctx, options, "stuck-after-ms"));
	point->degradation.stuck_after_ms  = (u32)stuck;
	point->degradation.has_fail        = !form_is_absent(ctx, form_find(ctx, options, "fail-after-ms"));
	point->degradation.fail_after_ms   = (u32)fail;

	if (point->degradation.drift_per_hour == 0 &&
	    point->degradation.noise_growth_per_hour == 0 &&
	    !point->degradation.has_stuck &&
	    !point->degradation.has_fail)
		return form_fail(ctx, "%s: degradation needs at least one of drift-per-hour, "
				      "noise-growth-per-hour, stuck-after-ms and fail-after-ms",
				 form_text(ctx, item));

	if (is_bit &&
	    (point->degradation.drift_per_hour != 0 ||
	     point->degradation.noise_growth_per_hour != 0))
		return form_fail(ctx, "%s: coils and discrete inputs only support stuck-after-ms and "
				      "fail-after-ms", form_text(ctx, item));
	return true;
}

/**
 * @brief Reads (static ...), (ramp ...), (sine ...) or (lag ...), then an optional (noise ...)
 *        and (degradation ...).
 *
 * With none of the four, the point is a static 0.
 */
static bool
parse_behaviour(form_ctx_t* ctx, s7_pointer options, bool is_bit, elk_point_t* point)
{
	static const char* const names[] = { "static", "ramp", "sine", "lag", "clock" };
	s7_pointer	found[ARRAY_COUNT(names)];
	s7_pointer	noise = form_find(ctx, options, "noise");
	s7_pointer	degradation = form_find(ctx, options, "degradation");
	u32		present = 0;

	for (u32 i = 0; i < ARRAY_COUNT(names); i++)
	{
		found[i] = form_find(ctx, options, names[i]);
		if (!form_is_absent(ctx, found[i]))
			present++;
	}

	if (present > 1)
		return form_fail(ctx, "a point can have only one of (static ...), (ramp ...), (sine ...), (lag ...) and (clock ...)");

	if (point->type == ELK_TYPE_STRING)
	{
		for (u32 i = 1; i < ARRAY_COUNT(names); i++)
		{
			if (!form_is_absent(ctx, found[i]))
				return form_fail(ctx, "%s: string points can only be (static \"TEXT\")",
						 form_text(ctx, found[i]));
		}
		if (!form_is_absent(ctx, noise) ||
		    !form_is_absent(ctx, degradation))
			return form_fail(ctx, "%s: string points cannot have (noise ...) or (degradation ...)",
					 form_text(ctx, form_is_absent(ctx, noise) ? degradation : noise));
	}

	if (is_bit)
	{
		for (u32 i = 1; i < ARRAY_COUNT(names); i++)
		{
			if (!form_is_absent(ctx, found[i]))
				return form_fail(ctx, "%s: coils and discrete inputs can only be (static on/off)",
						 form_text(ctx, found[i]));
		}
		if (!form_is_absent(ctx, noise))
			return form_fail(ctx, "%s: coils and discrete inputs cannot have (noise ...)",
					 form_text(ctx, noise));
	}

	if (!form_is_absent(ctx, found[4]) &&
	    (!form_is_absent(ctx, noise) || !form_is_absent(ctx, degradation)))
		return form_fail(ctx, "%s: a (clock ...) point cannot have (noise ...) or (degradation ...)",
				 form_text(ctx, form_is_absent(ctx, noise) ? degradation : noise));

	if (!form_is_absent(ctx, noise) && present == 0)
		return form_fail(ctx, "%s: (noise ...) needs a (static ...), (ramp ...), (sine ...) or (lag ...) to disturb",
				 form_text(ctx, noise));

	if (!form_is_absent(ctx, degradation) && present == 0)
		return form_fail(ctx, "%s: (degradation ...) needs a (static ...), (ramp ...), (sine ...) or (lag ...) to age",
				 form_text(ctx, degradation));

	point->kind = ELK_POINT_STATIC;
	if (!form_is_absent(ctx, found[1]) && !parse_ramp(ctx, found[1], point))
		return false;
	if (!form_is_absent(ctx, found[2]) && !parse_sine(ctx, found[2], point))
		return false;
	if (!form_is_absent(ctx, found[3]) && !parse_lag(ctx, found[3], point))
		return false;
	if (!form_is_absent(ctx, found[4]) && !parse_clock(ctx, found[4], point))
		return false;
	if (!form_is_absent(ctx, found[0]) && !parse_static(ctx, found[0], point))
		return false;

	if (!form_is_absent(ctx, noise) && !parse_noise(ctx, noise, point))
		return false;

	if (!form_is_absent(ctx, degradation) && !parse_degradation(ctx, degradation, is_bit, point))
		return false;

	return true;
}

/** @brief Reads (type ...), (word-order ...), (byte-order ...), (length ...) and (padding ...). */
static bool
parse_encoding(form_ctx_t* ctx, s7_pointer options, bool is_bit, elk_point_t* point, char* padding)
{
	u32	type  = 0;
	u32	order = WORDS_HIGH_FIRST;
	u32	bytes = BYTES_BIG;
	u32	spaced = 0;
	s64	length  = 0;

	point->type = is_bit ? ELK_TYPE_BOOL : ELK_TYPE_U16;
	if (is_bit && !form_is_absent(ctx, form_find(ctx, options, "type")))
		return form_fail(ctx, "coils and discrete inputs are always on/off: remove (type ...)");

	if (!form_opt_choice(ctx, options, "type", TYPE_NAMES, ARRAY_COUNT(TYPE_NAMES), &type))
		return false;

	if (!form_opt_choice(ctx, options, "word-order", WORD_ORDER_NAMES, WORDS_COUNT, &order))
		return false;

	if (!form_opt_choice(ctx, options, "byte-order", BYTE_ORDER_NAMES, BYTES_COUNT, &bytes))
		return false;

	if (is_bit &&
	    !form_is_absent(ctx, form_find(ctx, options, "byte-order")))
		return form_fail(ctx, "coils and discrete inputs are single bits: remove (byte-order ...)");

	point->type       = is_bit ? ELK_TYPE_BOOL : (elk_value_type_t)type;
	point->word_order = (elk_word_order_t)order;
	point->byte_order = (elk_byte_order_t)bytes;

	if (point->type != ELK_TYPE_STRING)
	{
		if (!form_is_absent(ctx, form_find(ctx, options, "length")) ||
		    !form_is_absent(ctx, form_find(ctx, options, "padding")))
			return form_fail(ctx, "(length ...) and (padding ...) only apply to (type string)");
		return true;
	}

	if (!form_is_absent(ctx, form_find(ctx, options, "word-order")))
		return form_fail(ctx, "strings have no word order: remove (word-order ...)");
	if (!form_need(ctx, options, "length", "a string point") ||
	    !form_opt_int(ctx, options, "length", 1, DEVICE_MAX_STRING_REGISTERS, &length) ||
	    !form_opt_choice(ctx, options, "padding", PADDING_NAMES, ARRAY_COUNT(PADDING_NAMES), &spaced))
		return false;
	point->length = (u32)length;
	*padding      = spaced == 1 ? ' ' : '\0';
	return true;
}

/* (point "NAME" (id (modbus (coil 0)) (mqtt "/topic")) readable writable ...): one named signal
 * of the device. A mapped point is neither readable nor writable for Modbus clients unless the
 * matching flag is given. */
static bool
parse_point(form_ctx_t* ctx, s7_pointer item, device_t* dev)
{
	FORM_SCOPE(ctx, item);
	static const char* const keys[] = { "type", "word-order", "byte-order", "length", "padding", "static", "ramp", "sine", "lag", "clock",
		"noise", "degradation", "count", "note", "unit", "range", "id", "on-read", "on-write" };
	static const char* const flags[] = { "readable", "writable" };
	s7_pointer	options = s7_cddr(item);
	elk_point_t	in      = { .id.modbus.space = ELK_SPACE_NONE };
	point_t		point   = { 0 };
	s7_pointer	id      = NULL;
	const char*	name    = NULL;
	const char*	text    = NULL;
	const char*	mqtt    = NULL;
	const char*	shared  = NULL;
	const char*	unit_text   = NULL;
	const char*	shared_unit = NULL;
	const char*	invalid = NULL;
	char		padding = '\0';
	s64		count   = 1;
	bool		readable = false;
	bool		writable = false;
	space_kind_t	space   = SPACE_NONE;
	u32		base    = 0;
	u32		width   = 0;

	if (s7_list_length(ctx->sc, item) < 3 || !s7_is_string(s7_cadr(item)))
		return form_fail(ctx, "%s: expected (point \"NAME\" ...) with the point name in double quotes",
				 form_text(ctx, item));
	name = s7_string(s7_cadr(item));
	if (!name_ok(name, DEVICE_POINT_NAME_MAX))
		return form_fail(ctx, "%s: the point name '%s' must be 1 to %d lowercase letters, digits or '-'",
				 form_text(ctx, item), name, DEVICE_POINT_NAME_MAX - 1);
	id = form_find(ctx, options, "id");
	if (!form_is_absent(ctx, id))
	{
		elk_protocol_ids_t	ids    = { 0 };
		s7_pointer		modbus = NULL;

		if (!parse_id(ctx, id, &ids))
			return false;
		modbus = form_find(ctx, s7_cdr(id), "modbus");
		if (!form_is_absent(ctx, modbus) &&
		    s7_is_integer(s7_cadr(modbus)))
			return form_fail(ctx, "%s: expected (modbus (coil 0)), (modbus (discrete 0)), "
					 "(modbus (input 0)) or (modbus (holding 0))",
					 form_text(ctx, modbus));
		if (!form_is_absent(ctx, modbus))
		{
			in.id.modbus.space   = ids.modbus.space;
			in.id.modbus.address = ids.modbus.address;
		}
		if (ids.mqtt &&
		    !device_mqtt_topic_ok(ids.mqtt))
			return form_fail(ctx, "%s: the mqtt topic must be 1 to %d bytes without '+' or '#'",
					 form_text(ctx, id), DEVICE_MQTT_TOPIC_MAX - 1);
		mqtt = ids.mqtt;
	}
	space = (space_kind_t)in.id.modbus.space;
	base  = space == SPACE_NONE ? 0 : in.id.modbus.address;

	for (s7_pointer p = options; s7_is_pair(p); p = s7_cdr(p))
	{
		s7_pointer	entry = s7_car(p);

		if (!s7_is_symbol(entry))
			continue;
		if (strcmp(s7_symbol_name(entry), "readable") == 0)
		{
			if (readable)
				return form_fail_at(ctx, entry, "point: readable is given more than once");
			readable = true;
		}
		else if (strcmp(s7_symbol_name(entry), "writable") == 0)
		{
			if (writable)
				return form_fail_at(ctx, entry, "point: writable is given more than once");
			writable = true;
		}
	}

	if (!form_check_keys_flags(ctx, options, keys, ARRAY_COUNT(keys), flags, ARRAY_COUNT(flags), "point"))
		return false;

	if (writable &&
	    space != SPACE_COIL &&
	    space != SPACE_HOLDING)
		return form_fail(ctx, "%s: only coil and holding points can be writable",
				 form_text(ctx, item));
	in.readable  = readable;
	in.read_only = (space == SPACE_COIL ||
			space == SPACE_HOLDING) && !writable;

	if (!parse_encoding(ctx, options, space_is_bit(space), &in, &padding))
		return false;

	if (!parse_behaviour(ctx, options, space_is_bit(space), &in))
		return false;

	{
		s7_pointer	range = form_find(ctx, options, "range");

		if (!form_is_absent(ctx, range) &&
		    !parse_range(ctx, range, &in))
			return false;
	}

	if (!form_opt_string(ctx, options, "note", &text))
		return false;
	if (text &&
	    strlen(text) >= DEVICE_NOTE_MAX)
		return form_fail(ctx, "%s: note is longer than %d bytes", form_text(ctx, item), DEVICE_NOTE_MAX - 1);

	if (!form_opt_string(ctx, options, "unit", &unit_text))
		return false;
	if (unit_text &&
	    strlen(unit_text) >= DEVICE_UNIT_MAX)
		return form_fail(ctx, "%s: unit is longer than %d bytes", form_text(ctx, item), DEVICE_UNIT_MAX - 1);

	if (!form_opt_int(ctx, options, "count", 1, 65536, &count))
		return false;

	/* The same conversion elk_device_add_point() uses. */
	invalid = point_from_public(&in, &point);
	if (invalid)
		return form_fail(ctx, "point '%s': %s", name, invalid);
	/* The pad byte is the one thing elk_point_t does not say: a program pads its text itself. */
	point.padding = padding;

	width = point_width(&point);
	if ((u64)count > (u64)DEVICE_MAX_POINTS - dev->point_count)
		return form_fail(ctx, "%s: count %lld would exceed the %d-point limit for one device (%u already used)",
				 form_text(ctx, item), (long long)count, DEVICE_MAX_POINTS, dev->point_count);
	if (point.space != SPACE_NONE &&
	    (u64)point.address + (u64)count * width > ADDRESS_SPACE_SIZE)
		return form_fail(ctx, "%s: count %lld does not fit before address 65535",
				 form_text(ctx, item), (long long)count);

	for (u32 e = 0; e < ACTION_EVENT_COUNT; e++)
	{
		s7_pointer found = form_find(ctx, options, ACTION_EVENT_NAMES[e]);

		if (form_is_absent(ctx, found))
			continue;
		if (point.space == SPACE_NONE)
			return form_fail(ctx, "%s: %s needs an (id (modbus ...)) mapping",
					 form_text(ctx, item), ACTION_EVENT_NAMES[e]);
		if (count != 1)
			return form_fail(ctx, "%s: %s needs a single point (remove (count %lld))",
					 form_text(ctx, item), ACTION_EVENT_NAMES[e], (long long)count);
		if (point.type == VT_STRING)
			return form_fail(ctx, "%s: %s is not valid on a string point",
					 form_text(ctx, item), ACTION_EVENT_NAMES[e]);
		if (e == ACTION_ON_WRITE &&
		    !writable)
			return form_fail(ctx, "%s: on-write is only valid on a writable point",
					 form_text(ctx, item));
		if (!s7_is_pair(s7_cdr(found)))
			return form_fail(ctx, "%s: %s needs a body", form_text(ctx, item), ACTION_EVENT_NAMES[e]);
	}

	for (s64 i = 0; i < count; i++)
	{
		char		suffixed[DEVICE_POINT_NAME_MAX];
		const char*	error = NULL;

		point.address = base + (u32)i * width;
		if (i == 0)
			point.name = name;
		else
		{
			snprintf(suffixed, sizeof(suffixed), "%s-%lld", name, (long long)(i + 1));
			point.name = suffixed;
		}
		point.note       = i == 0 ? text : NULL;
		point.unit       = i == 0 ? unit_text : NULL;
		point.mqtt_topic = i == 0 ? mqtt : NULL;
		error = device_add_point(dev, &point);
		if (error)
			return form_fail(ctx, "point '%s': %s", point.name, error);
		/* count N shares the first point's copy of the note and topic */
		if (i == 0)
		{
			shared = dev->points[dev->point_count - 1].note;
			shared_unit = dev->points[dev->point_count - 1].unit;
			mqtt   = dev->points[dev->point_count - 1].mqtt_topic;
		}
		else
		{
			dev->points[dev->point_count - 1].note       = shared;
			dev->points[dev->point_count - 1].unit       = shared_unit;
			dev->points[dev->point_count - 1].mqtt_topic = NULL;
		}
	}
	for (u32 e = 0; e < ACTION_EVENT_COUNT; e++)
	{
		s7_pointer found = form_find(ctx, options, ACTION_EVENT_NAMES[e]);

		if (!form_is_absent(ctx, found) &&
		    !config_action_defer(ctx, point.space, base, name, (action_event_t)e, found))
			return false;
	}
	return true;
}

static bool
parse_record_values(form_ctx_t* ctx, s7_pointer rec, u16* values, u32* count)
{
	s7_pointer	v = s7_cddr(rec);

	for (; s7_is_pair(v); v = s7_cdr(v))
	{
		s7_pointer	val = s7_car(v);

		if (!s7_is_integer(val))
			return form_fail(ctx, "%s: record values must be whole numbers",
					 form_text(ctx, rec));
		if ((s64)s7_integer(val) < 0 || (s64)s7_integer(val) > 65535)
			return form_fail(ctx, "%s: record values must be between 0 and 65535",
					 form_text(ctx, rec));
		if (*count >= DEVICE_MAX_RECORD_VALUES)
			return form_fail(ctx, "%s: too many record values (max %d)",
					 form_text(ctx, rec), DEVICE_MAX_RECORD_VALUES);
		values[(*count)++] = (u16)s7_integer(val);
	}
	if (!s7_is_null(ctx->sc, v))
		return form_fail(ctx, "%s: malformed record", form_text(ctx, rec));

	if (*count == 0)
		return form_fail(ctx, "%s: record needs at least one value", form_text(ctx, rec));

	return true;
}

static bool
parse_file_record(form_ctx_t* ctx, s7_pointer item, u16 file_no, s7_pointer rec, device_t* dev)
{
	FORM_SCOPE(ctx, item);
	const char*	rhead  = form_head_name(rec);
	s64		record = 0;
	u32		count  = 0;
	u16		values[DEVICE_MAX_RECORD_VALUES];
	const char*	error  = NULL;

	if (!rhead || strcmp(rhead, "record") != 0)
		return form_fail(ctx, "%s: expected (record REC_NO VALUE ...), got %s",
				 form_text(ctx, item), form_text(ctx, rec));

	if (s7_list_length(ctx->sc, rec) < 3 || !s7_is_integer(s7_cadr(rec)))
		return form_fail(ctx, "%s: expected (record REC_NO VALUE ...)", form_text(ctx, rec));

	record = (s64)s7_integer(s7_cadr(rec));
	if (record < 0 || record > 0x270F)
		return form_fail(ctx, "%s: record number must be between 0 and 9999",
				 form_text(ctx, rec));

	if (!parse_record_values(ctx, rec, values, &count))
		return false;

	error = device_add_file_record(dev, file_no, (u16)record, (u16)count, values);
	if (error)
		return form_fail(ctx, "%s: %s", form_text(ctx, rec), error);

	return true;
}

static bool
parse_file(form_ctx_t* ctx, s7_pointer item, device_t* dev)
{
	FORM_SCOPE(ctx, item);
	s64		file_no = 0;
	s7_pointer	p       = NULL;

	if (s7_list_length(ctx->sc, item) < 2 || !s7_is_integer(s7_cadr(item)))
		return form_fail(ctx, "%s: expected (file FILE_NO (record ...) ...)", form_text(ctx, item));

	file_no = (s64)s7_integer(s7_cadr(item));
	if (file_no < 0x0001 || file_no > 0xFFFF)
		return form_fail(ctx, "%s: file number must be between 1 and 65535", form_text(ctx, item));

	if (s7_list_length(ctx->sc, item) < 3)
		return form_fail(ctx, "%s: file needs at least one (record ...)", form_text(ctx, item));

	for (p = s7_cddr(item); s7_is_pair(p); p = s7_cdr(p))
	{
		if (!parse_file_record(ctx, item, (u16)file_no, s7_car(p), dev))
			return false;
	}
	if (!s7_is_null(ctx->sc, p))
		return form_fail(ctx, "%s: malformed file form", form_text(ctx, item));

	return true;
}

static bool
parse_fifo(form_ctx_t* ctx, s7_pointer item, device_t* dev)
{
	FORM_SCOPE(ctx, item);
	s64		address  = 0;
	s7_pointer	values_f = NULL;
	const char*	vhead    = NULL;
	u16		values[DEVICE_MAX_FIFO_VALUES];
	u32		count    = 0;
	s7_pointer	v        = NULL;

	if (s7_list_length(ctx->sc, item) != 3 || !s7_is_integer(s7_cadr(item)))
		return form_fail(ctx, "%s: expected (fifo ADDRESS (values ...))", form_text(ctx, item));

	address = (s64)s7_integer(s7_cadr(item));
	if (address < 0 || address > 65535)
		return form_fail(ctx, "%s: FIFO address must be between 0 and 65535", form_text(ctx, item));

	values_f = s7_caddr(item);
	vhead    = form_head_name(values_f);
	if (!vhead || strcmp(vhead, "values") != 0)
		return form_fail(ctx, "%s: expected (values ...), got %s", form_text(ctx, item),
				 form_text(ctx, values_f));

	for (v = s7_cdr(values_f); s7_is_pair(v); v = s7_cdr(v))
	{
		s7_pointer	val = s7_car(v);

		if (!s7_is_integer(val))
			return form_fail(ctx, "%s: FIFO values must be whole numbers", form_text(ctx, values_f));
		if ((s64)s7_integer(val) < 0 || (s64)s7_integer(val) > 65535)
			return form_fail(ctx, "%s: FIFO values must be between 0 and 65535", form_text(ctx, values_f));
		if (count >= DEVICE_MAX_FIFO_VALUES)
			return form_fail(ctx, "%s: FIFO queue can have at most %d values",
					 form_text(ctx, values_f), DEVICE_MAX_FIFO_VALUES);
		values[count++] = (u16)s7_integer(val);
	}
	if (!s7_is_null(ctx->sc, v))
		return form_fail(ctx, "%s: malformed values list", form_text(ctx, values_f));

	{
		const char*	error = device_add_fifo(dev, (u16)address, (u16)count, values);

		if (error)
			return form_fail(ctx, "%s: %s", form_text(ctx, item), error);
	}
	return true;
}

/* Function codes the PDU handler implements; a device may define only the others. Kept equal to
 * modbus_fc_is_builtin() by a test (config cannot include modbus/). */
static const u8 BUILTIN_FCS[] = {
	0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x0B, 0x0C, 0x0F, 0x10, 0x11,
	0x14, 0x15, 0x16, 0x17, 0x18, 0x2B,
};

bool
config_fc_is_builtin(u8 fc)
{
	for (u32 i = 0; i < ARRAY_COUNT(BUILTIN_FCS); i++)
	{
		if (BUILTIN_FCS[i] == fc)
			return true;
	}
	return false;
}

/* "01 0A ff" -> bytes: pairs of hex digits, spaces between pairs allowed. */
static bool
parse_hex_bytes(form_ctx_t* ctx, s7_pointer value, const char* what, u8* out, u32 cap, u32* len)
{
	const char*	text;
	u32		n = 0;

	if (!s7_is_string(value))
		return form_fail(ctx, "%s: expected a string of hex bytes like \"01 0A FF\", got %s", what,
				 form_text(ctx, value));
	text = s7_string(value);
	for (u32 i = 0; text[i];)
	{
		int hi;
		int lo;

		if (text[i] == ' ')
		{
			i++;
			continue;
		}
		hi = hex_digit(text[i]);
		lo = text[i + 1] ? hex_digit(text[i + 1]) : -1;
		if (hi < 0 || lo < 0)
			return form_fail(ctx, "%s: \"%s\" is not a list of hex bytes (two digits 0-9, a-f or A-F "
					 "per byte, spaces between bytes)", what, text);
		if (n >= cap)
			return form_fail(ctx, "%s: too many bytes (max %u)", what, cap);
		out[n++] = (u8)((hi << 4) | lo);
		i += 2;
	}
	*len = n;
	return true;
}

/* One action of a function: (reply "HEX"), (echo), (exception N),
 * (registers SPACE ADDRESS COUNT) or (no-response). */
static bool
parse_function_action(form_ctx_t* ctx, s7_pointer action, struct device_function_case_t* c)
{
	const char*	head = form_head_name(action);
	long		len  = s7_list_length(ctx->sc, action);
	u32		n    = 0;

	if (!head)
		return form_fail(ctx, "%s: expected (reply \"HEX\"), (echo), (exception N), "
				 "(registers SPACE ADDRESS COUNT) or (no-response)", form_text(ctx, action));
	if (strcmp(head, "reply") == 0 && len == 2)
	{
		c->action = FUNCTION_REPLY;
		if (!parse_hex_bytes(ctx, s7_cadr(action), "reply", c->reply, DEVICE_FUNCTION_REPLY_MAX, &n))
			return false;
		c->reply_len = (u16)n;
		return true;
	}
	if (strcmp(head, "echo") == 0 && len == 1)
	{
		c->action = FUNCTION_ECHO;
		return true;
	}
	if (strcmp(head, "no-response") == 0 && len == 1)
	{
		c->action = FUNCTION_NO_RESPONSE;
		return true;
	}
	if (strcmp(head, "exception") == 0 && len == 2)
	{
		s64 code = 0;

		c->action = FUNCTION_EXCEPTION;
		if (!form_get_int(ctx, action, 1, 255, &code))
			return false;
		c->exception_code = (u8)code;
		return true;
	}
	if (strcmp(head, "registers") == 0 && len == 4)
	{
		const char*	space = s7_is_symbol(s7_cadr(action)) ? s7_symbol_name(s7_cadr(action)) : "";
		s7_pointer	addr  = s7_caddr(action);
		s7_pointer	count = s7_cadddr(action);
		u32		max;

		c->action = FUNCTION_REGISTERS;
		c->space  = SPACE_COUNT;
		for (space_kind_t i = 0; i < SPACE_COUNT; i++)
		{
			if (strcmp(space, space_name(i)) == 0)
				c->space = i;
		}
		if (c->space == SPACE_COUNT)
			return form_fail(ctx, "%s: the space must be coil, discrete, input or holding",
					 form_text(ctx, action));
		max = space_is_bit(c->space) ? 2000 : 125;
		if (!s7_is_integer(addr) ||
		    !s7_is_integer(count) ||
		    s7_integer(addr) < 0 ||
		    s7_integer(count) < 1 ||
		    (u64)s7_integer(count) > max ||
		    s7_integer(addr) + s7_integer(count) > 65536)
			return form_fail(ctx, "%s: expected ADDRESS 0-65535 and COUNT 1-%u that stay below 65536",
					 form_text(ctx, action), max);
		c->address = (u16)s7_integer(addr);
		c->count   = (u16)s7_integer(count);
		return true;
	}
	return form_fail(ctx, "%s: expected (reply \"HEX\"), (echo), (exception N), "
			 "(registers SPACE ADDRESS COUNT) or (no-response)", form_text(ctx, action));
}

/** @brief Reads the selector of one protocol of an (on ...) case into the case. */
typedef bool (*selector_parser_t)(form_ctx_t*, s7_pointer, struct device_function_case_t*);

/* (modbus "HEX"): the case matches when the bytes after the function code start with HEX. */
static bool
parse_modbus_selector(form_ctx_t* ctx, s7_pointer form, struct device_function_case_t* c)
{
	u32	n = 0;

	if (s7_list_length(ctx->sc, form) != 2)
		return form_fail(ctx, "%s: expected (modbus \"HEX PREFIX\")", form_text(ctx, form));
	if (!parse_hex_bytes(ctx, s7_cadr(form), "modbus", c->modbus_prefix, DEVICE_FUNCTION_PREFIX_MAX, &n))
		return false;
	c->modbus_prefix_len = (u8)n;
	return true;
}

/** @brief The protocols an (on ...) case can select on: a new protocol adds one entry and one `id` member. */
static const struct { const char* name; selector_parser_t parse; } SELECTOR_MEMBERS[] = {
	{ "modbus", parse_modbus_selector },
};

/* (function "NAME" (id (modbus CODE)) (on (modbus "HEX") ACTION)...): a named entry point of the
 * device. The id gives its address in each protocol, each (on ...) case a selector per protocol and
 * the response. */
static bool
parse_function(form_ctx_t* ctx, s7_pointer item, device_t* dev)
{
	FORM_SCOPE(ctx, item);
	static const char* const keys[] = { "id", "on" };
	device_function_t	fc      = { 0 };
	elk_protocol_ids_t	ids     = { 0 };
	s7_pointer		options = s7_is_pair(s7_cdr(item)) ? s7_cddr(item) : s7_nil(ctx->sc);
	s7_pointer		id      = NULL;
	const char*		name    = NULL;
	const char*		error;
	s7_pointer		bodies[DEVICE_MAX_FUNCTION_CASES] = { 0 };	/* statements of each case */
	u32			body_counts[DEVICE_MAX_FUNCTION_CASES] = { 0 };
	s7_pointer		entries[DEVICE_MAX_FUNCTION_CASES] = { 0 };

	if (s7_list_length(ctx->sc, item) < 3 || !s7_is_string(s7_cadr(item)))
		return form_fail(ctx, "%s: expected (function \"NAME\" (id (modbus CODE)) (on (modbus \"HEX\") ACTION)...) "
				 "with the name in double quotes", form_text(ctx, item));
	name = s7_string(s7_cadr(item));
	if (!name_ok(name, sizeof(fc.name)))
		return form_fail(ctx, "%s: the name '%s' must be 1 to %u lowercase letters, digits or '-'",
				 form_text(ctx, item), name, (u32)sizeof(fc.name) - 1);
	strcpy(fc.name, name);
	if (!form_check_keys_repeat(ctx, options, keys, ARRAY_COUNT(keys), "function", "on"))
		return false;

	id = form_find(ctx, options, "id");
	if (form_is_absent(ctx, id))
		return form_fail(ctx, "%s: needs an (id (modbus CODE)): the function code Modbus clients call it by",
				 form_text(ctx, item));
	if (!parse_id(ctx, id, &ids))
		return false;
	if (ids.mqtt)
		return form_fail(ctx, "%s: a function is reached over Modbus only for now, write (id (modbus CODE))",
				 form_text(ctx, id));
	if (ids.modbus.space != ELK_SPACE_NONE ||
	    ids.modbus.address < 1 ||
	    ids.modbus.address > 127)
		return form_fail(ctx, "%s: expected (modbus CODE) with a function code between 1 and 127",
				 form_text(ctx, id));
	fc.modbus_code = (u8)ids.modbus.address;
	if (config_fc_is_builtin(fc.modbus_code))
		return form_fail(ctx, "%s: function code %u (0x%02X) is implemented by elk and cannot be "
				 "redefined", form_text(ctx, id), fc.modbus_code, fc.modbus_code);

	for (s7_pointer p = options; s7_is_pair(p); p = s7_cdr(p))
	{
		s7_pointer			entry = s7_car(p);
		struct device_function_case_t*	c;
		s7_pointer			last = s7_nil(ctx->sc);
		bool				seen[ARRAY_COUNT(SELECTOR_MEMBERS)] = { 0 };
		bool				any = false;

		const char*			entry_head = form_head_name(entry);

		if (!entry_head ||
		    strcmp(entry_head, "on") != 0)
			continue;
		if (fc.case_count >= DEVICE_MAX_FUNCTION_CASES)
			return form_fail(ctx, "%s: too many cases (max %d)", form_text(ctx, item),
					 DEVICE_MAX_FUNCTION_CASES);
		c = &fc.cases[fc.case_count];
		if (s7_list_length(ctx->sc, entry) < 3)
			return form_fail(ctx, "%s: expected (on (modbus \"HEX PREFIX\") ACTION)", form_text(ctx, entry));
		for (s7_pointer q = s7_cdr(entry); s7_is_pair(q); q = s7_cdr(q))
		{
			const char*	head = NULL;
			bool		known = false;

			last = s7_car(q);
			if (!s7_is_pair(s7_cdr(q)))
				break;
			head = form_head_name(last);
			for (u32 m = 0; head && m < ARRAY_COUNT(SELECTOR_MEMBERS); m++)
			{
				if (strcmp(head, SELECTOR_MEMBERS[m].name) != 0)
					continue;
				if (seen[m])
					return form_fail(ctx, "%s: the (%s ...) selector is given twice",
							 form_text(ctx, entry), head);
				if (!SELECTOR_MEMBERS[m].parse(ctx, last, c))
					return false;
				known = true;
				seen[m] = true;
				any     = true;
			}
			if (!known)
			{
				/* Past the selectors: every form but the last is a statement. */
				if (!any)
					return form_fail(ctx, "%s: expected a selector such as (modbus \"HEX PREFIX\") before the action",
							 form_text(ctx, last));
				bodies[fc.case_count] = q;
				entries[fc.case_count] = entry;
				for (s7_pointer r = q; s7_is_pair(r); r = s7_cdr(r))
				{
					last = s7_car(r);
					if (!s7_is_pair(s7_cdr(r)))
						break;
					head = form_head_name(last);
					if (head &&
					    (strcmp(head, "reply") == 0 ||
					     strcmp(head, "echo") == 0 ||
					     strcmp(head, "exception") == 0 ||
					     strcmp(head, "registers") == 0 ||
					     strcmp(head, "no-response") == 0))
						return form_fail(ctx, "%s: the response (%s ...) must be the last form of the case",
								 form_text(ctx, entry), head);
					body_counts[fc.case_count]++;
				}
				break;
			}
		}
		if (!any)
			return form_fail(ctx, "%s: expected (on (modbus \"HEX PREFIX\") ACTION)", form_text(ctx, entry));
		if (!parse_function_action(ctx, last, c))
			return false;
		fc.case_count++;
	}
	if (fc.case_count == 0)
		return form_fail(ctx, "%s: needs at least one (on (modbus \"HEX\") ACTION)", form_text(ctx, item));
	error = device_add_function(dev, &fc);
	if (error)
		return form_fail(ctx, "%s: %s", form_text(ctx, item), error);
	for (u32 i = 0; i < fc.case_count; i++)
	{
		if (body_counts[i] > 0 &&
		    !config_function_defer(ctx, entries[i], fc.modbus_code, (u8)i, bodies[i], body_counts[i]))
			return false;
	}
	return true;
}

static inline bool
parse_machine(form_ctx_t* ctx, s7_pointer item, device_t* dev)
{
	FORM_SCOPE(ctx, item);
	return config_machine_add(ctx, item, dev);
}

/* (gateway "REMOTE" (unit-id N)): forwards every request of the device to a remote of the file. */
static bool
parse_gateway(form_ctx_t* ctx, s7_pointer item, device_t* dev)
{
	FORM_SCOPE(ctx, item);
	static const char* const	keys[] = { "unit-id" };
	const char*			name  = NULL;
	s64				unit  = 0;
	s7_pointer			options = NULL;

	if (dev->gateway)
		return form_fail(ctx, "device '%s': gateway is given more than once", dev->name);
	if (s7_list_length(ctx->sc, item) < 2 ||
	    !s7_is_string(s7_cadr(item)))
		return form_fail(ctx, "%s: expected (gateway \"REMOTE\") or (gateway \"REMOTE\" (unit-id N))",
				 form_text(ctx, item));
	name    = s7_string(s7_cadr(item));
	options = s7_cddr(item);
	if (!form_check_keys(ctx, options, keys, ARRAY_COUNT(keys), "gateway") ||
	    !form_opt_int(ctx, options, "unit-id", 0, 255, &unit))
		return false;
	for (u32 i = 0; i < ctx->remote_count; i++)
	{
		if (strcmp(ctx->remote_names[i], name) != 0)
			continue;
		if (ctx->remote_mqtt & (1u << i))
			return form_fail(ctx, "device '%s': gateway names remote '%s', an mqtt publisher; a gateway needs a Modbus remote",
					 dev->name, name);
		dev->gateway        = true;
		dev->gateway_remote = (u8)i;
		dev->gateway_unit   = (u8)unit;
		return true;
	}
	return form_fail(ctx, "device '%s': gateway names unknown remote '%s'; declare it with (remote \"%s\" ...)",
			 dev->name, name, name);
}

/* --- device --- */

/** @brief Parses one item form of a `(device ...)` section into the device. */
typedef bool (*item_parser_t)(form_ctx_t*, s7_pointer, device_t*);

/** @brief Maps the head symbol of a device item form to its parser. */
struct item_entry_t
{
	const char*	head;
	item_parser_t	parse;
};

static const item_entry_t DEVICE_ITEMS[] = {
	{ "any-unit",         parse_any_unit         },
	{ "id",               parse_device_id        },
	{ "endpoints",        parse_endpoints        },
	{ "exception-status", parse_exception_status },
	{ "server-id",        parse_server_id        },
	{ "run-indicator",    parse_run_indicator    },
	{ "server-id-additional-data", parse_server_id_additional_data },
	{ "com-status",       parse_com_status       },
	{ "com-event",        parse_com_event        },
	{ "vendor-name",      parse_vendor_name      },
	{ "product-code",     parse_product_code     },
	{ "major-minor-revision", parse_major_minor_revision },
	{ "vendor-url",       parse_vendor_url       },
	{ "product-name",     parse_product_name     },
	{ "model-name",       parse_model_name       },
	{ "user-application-name", parse_user_application_name },
	{ "device-id-object", parse_device_id_object  },
	{ "fault",            parse_fault            },
	{ "note",             parse_note             },
	{ "point",            parse_point            },
	{ "file",             parse_file             },
	{ "fifo",             parse_fifo             },
	{ "canopen-object",   parse_canopen_object   },
	{ "function",         parse_function         },
	{ "machine",          parse_machine          },
	{ "gateway",          parse_gateway          },
};

static inline const item_entry_t*
find_item(const char* head)
{
	for (u32 i = 0; i < ARRAY_COUNT(DEVICE_ITEMS); i++)
	{
		if (strcmp(DEVICE_ITEMS[i].head, head) == 0)
			return &DEVICE_ITEMS[i];
	}
	return NULL;
}

static bool
parse_item(form_ctx_t* ctx, s7_pointer item, device_t* dev)
{
	FORM_SCOPE(ctx, item);
	const char*		head  = form_head_name(item);
	const item_entry_t*	entry = head ? find_item(head) : NULL;

	if (!head)
		return form_fail(ctx, "device: expected something like (holding 0 ...), got %s",
				 form_text(ctx, item));

	if (strcmp(head, "name") == 0)
		return form_fail_moved(ctx, item, "device", "name", "device");

	if (strcmp(head, "function-code") == 0)
		return form_fail(ctx, "%s: function-code was replaced by (function \"NAME\" (id (modbus CODE)) "
				 "(on (modbus \"HEX\") ACTION)...)", form_text(ctx, item));

	if (!entry)
		return form_fail(ctx, "device: unknown item '%s'. Use id, any-unit, endpoints, exception-status, server-id, "
				 "run-indicator, server-id-additional-data, com-status, com-event, vendor-name, "
				 "product-code, major-minor-revision, vendor-url, product-name, model-name, "
				 "user-application-name, device-id-object, fault, note, point, "
				 "file, fifo, canopen-object, function, machine or gateway (unit-id moved into (id (modbus UNIT)))", head);

	return entry->parse(ctx, item, dev);
}

/** @brief Checks that the lag targets of the points from index `first` on are other configured points. */
static bool
check_lag_targets(form_ctx_t* ctx, const device_t* dev, u32 first)
{
	u32	i = device_find_lag_without_target(dev, first);

	if (i != DEVICE_MAX_POINTS)
	{
		const point_t*	point = &dev->points[i];

		return form_fail(ctx, "device '%s': %s %u: lag target %s %u is not the first address of a configured point",
				 dev->name, space_name(point->space), point->address,
				 space_name((space_kind_t)point->model.target_space), point->model.target_address);
	}
	return true;
}

bool
config_parse_device(form_ctx_t* ctx, s7_pointer form, arena_t* arena,
		    u64 start_ms, device_t** out)
{
	FORM_SCOPE(ctx, form);
	device_t*	dev         = device_new(arena, start_ms);
	const char*	name        = NULL;
	bool		has_id      = false;

	if (!dev)
		return form_fail(ctx, "out of memory while creating a device");

	if (s7_list_length(ctx->sc, form) < 2 || !s7_is_string(s7_cadr(form)))
		return form_fail(ctx, "%s: expected (device \"NAME\" ...) with the device name in double quotes",
				 form_text(ctx, form));
	name = s7_string(s7_cadr(form));
	if (!name_ok(name, DEVICE_NAME_MAX))
		return form_fail(ctx, "%s: the device name '%s' must be 1 to %d lowercase letters, digits or '-'",
				 form_text(ctx, form), name, DEVICE_NAME_MAX - 1);
	strcpy(dev->name, name);

	for (s7_pointer p = s7_cddr(form); s7_is_pair(p); p = s7_cdr(p))
	{
		const char* head = form_head_name(s7_car(p));

		if (head && strcmp(head, "id") == 0)
		{
			if (has_id)
				return form_fail(ctx, "device '%s': id is given more than once", dev->name);
			has_id = true;
		}
		if (!parse_item(ctx, s7_car(p), dev))
			return false;
	}
	if (dev->gateway &&
	    (dev->point_count > 0 ||
	     dev->machines ||
	     dev->function_count > 0))
		return form_fail(ctx, "device '%s': a gateway device forwards everything, so it cannot also have "
				 "points, machines or function codes", dev->name);
	/* Clients address devices by unit id, so it is never implied. */
	if (!has_id)
		return form_fail(ctx, "device '%s': missing (id (modbus UNIT)); every device must set its Modbus unit id",
				 dev->name);

	if (!check_lag_targets(ctx, dev, 0))
		return false;
	/* Duplicate point names and topics were rejected by device_add_point(). */
	if (device_find_topic_without_prefix(dev) != DEVICE_MAX_POINTS)
		return form_fail(ctx, "device '%s': point '%s' has (mqtt ...) but the device has no (id (mqtt \"/prefix\"))",
				 dev->name, dev->points[device_find_topic_without_prefix(dev)].name);
	device_reset_models(dev, dev->start_ms);

	if (!config_machine_check_points(ctx, dev) ||
	    !config_action_compile(ctx, dev))
		return false;

	*out = dev;
	return true;
}
