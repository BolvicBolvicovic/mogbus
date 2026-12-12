/**
 * @file
 * @brief Turns a public elk_point_t into the device's point_t.
 */
#include "device/point_options.h"
#include "util/log.h"
#include "vlib/macros.h"

const char*
point_from_public(const elk_point_t* in, point_t* out)
{
	point_t		point = { 0 };
	unsigned	kind_bits = (unsigned)in->type & ELK_TYPE_MASK;
	bool		ranged    = ((unsigned)in->type & ELK_RANGED) != 0;

	if (((unsigned)in->type & ~(unsigned)(ELK_TYPE_MASK | ELK_RANGED)) != 0)
		return "point has an invalid type";
	if ((unsigned)in->id.modbus.space > ELK_SPACE_NONE ||
	    kind_bits > ELK_TYPE_STRING ||
	    (unsigned)in->word_order > ELK_WORDS_LOW_FIRST ||
	    (unsigned)in->byte_order > ELK_BYTES_LITTLE ||
	    (in->kind != ELK_POINT_STATIC &&
	     in->kind != ELK_POINT_RAMP &&
	     in->kind != ELK_POINT_CLOCK &&
	     in->kind != ELK_POINT_SINE &&
	     in->kind != ELK_POINT_LAG) ||
	    (unsigned)in->clock_field > ELK_CLOCK_UNIX ||
	    (unsigned)in->ramp.mode > ELK_RAMP_HOLD)
	{
		return "point has an invalid space, type, word order, byte order, kind, clock field or ramp mode";
	}
	point.space   = (space_kind_t)in->id.modbus.space;
	point.address = point.space == SPACE_NONE ? 0 : in->id.modbus.address;
	point.type    = (value_type_t)kind_bits;
	point.order   = (word_order_t)in->word_order;
	point.byte_order = (byte_order_t)in->byte_order;
	point.read_only  = in->read_only;
	point.readable   = in->readable;
	point.name       = in->name;
	point.note       = in->note;
	point.unit       = in->unit;
	point.mqtt_topic = in->id.mqtt;
	if (point.type == VT_STRING)
	{
		if (in->length > DEVICE_MAX_STRING_REGISTERS)
		{
			return "string length must be between 1 and 123 registers";
		}
		point.length = (u16)in->length;
		point.text   = in->text;
	}
	point.clock_field = (clock_field_t)in->clock_field;
	point.clock_utc   = in->clock_utc;
	switch (in->kind)
	{
	case ELK_POINT_CLOCK:
	{
		point.kind         = POINT_CLOCK;
		point.static_value = 0;
	} break;
	case ELK_POINT_RAMP:
	{
		if (space_is_bit(point.space))
		{
			return "coils and discrete inputs can only be static";
		}
		point.kind = POINT_RAMP;
		point.ramp = (ramp_params_t){
			.from     = in->ramp.from,
			.to       = in->ramp.to,
			.step     = in->ramp.step,
			.every_ms = in->ramp.every_ms,
			.mode     = (ramp_mode_t)in->ramp.mode,
		};
	} break;
	case ELK_POINT_SINE:
	case ELK_POINT_LAG:
	{
		model_t*	model = &point.model;

		if (space_is_bit(point.space) ||
		    point.type == VT_STRING)
			return "sine and lag points need a register type";
		point.kind = POINT_MODEL;
		if (in->kind == ELK_POINT_SINE)
		{
			model->shape     = MODEL_SINE;
			model->offset    = in->sine.offset;
			model->amplitude = in->sine.amplitude;
			model->period_ms = in->sine.period_ms;
			model->phase_deg = in->sine.phase_deg;
		}
		else
		{
			if ((unsigned)in->lag.target_space >= SPACE_COUNT ||
			    in->lag.target_address >= 65536)
				return "lag target has an invalid table or address";
			model->shape           = MODEL_LAG;
			model->target_is_point = in->lag.target_is_point;
			model->target_value    = in->lag.target_is_point ? 0 : in->lag.target;
			model->target_space    = (u32)in->lag.target_space;
			model->target_address  = in->lag.target_address;
			model->tau_ms          = in->lag.tau_ms;
			model->has_initial     = in->lag.has_initial;
			model->initial         = in->lag.has_initial ? in->lag.initial : 0;
			model->gain            = in->lag.gain != 0 ? in->lag.gain : 1.0;
			model->offset          = in->lag.offset;
		}
	} break;
	default:
	{
		point.kind = POINT_STATIC;
		switch (point.type)
		{
		case VT_BOOL: { point.static_value = in->value.as_bool ? 1.0 : 0.0; } break;
		case VT_U16: { point.static_value = ranged ? in->range.as_u16.start : in->value.as_u16; } break;
		case VT_S16: { point.static_value = ranged ? in->range.as_s16.start : in->value.as_s16; } break;
		case VT_U32: { point.static_value = ranged ? in->range.as_u32.start : in->value.as_u32; } break;
		case VT_S32: { point.static_value = ranged ? in->range.as_s32.start : in->value.as_s32; } break;
		case VT_F32: { point.static_value = (f64)(ranged ? in->range.as_f32.start : in->value.as_f32); } break;
		case VT_F64: { point.static_value = ranged ? in->range.as_f64.start : in->value.as_f64; } break;
		/* The double is what noise and degradation start from; the registers get the exact bits. */
		case VT_U64:
		{
			point.static_raw   = ranged ? in->range.as_u64.start : in->value.as_u64;
			point.static_exact = true;
			point.static_value = (f64)point.static_raw;
		} break;
		case VT_S64:
		{
			point.static_raw   = (u64)(ranged ? in->range.as_s64.start : in->value.as_s64);
			point.static_exact = true;
			point.static_value = (f64)(s64)point.static_raw;
		} break;
		case VT_STRING: break;
		default: { INVALID_CODE_PATH; } break;
		}
	} break;
	}

	if (ranged)
	{
		point.has_range = true;
		switch (point.type)
		{
		case VT_U16: { point.range_min = in->range.as_u16.min; point.range_max = in->range.as_u16.max; } break;
		case VT_S16: { point.range_min = in->range.as_s16.min; point.range_max = in->range.as_s16.max; } break;
		case VT_U32: { point.range_min = in->range.as_u32.min; point.range_max = in->range.as_u32.max; } break;
		case VT_S32: { point.range_min = in->range.as_s32.min; point.range_max = in->range.as_s32.max; } break;
		case VT_F32: { point.range_min = in->range.as_f32.min; point.range_max = in->range.as_f32.max; } break;
		case VT_F64: { point.range_min = in->range.as_f64.min; point.range_max = in->range.as_f64.max; } break;
		case VT_U64: { point.range_min = (f64)in->range.as_u64.min; point.range_max = (f64)in->range.as_u64.max; } break;
		case VT_S64: { point.range_min = (f64)in->range.as_s64.min; point.range_max = (f64)in->range.as_s64.max; } break;
		case VT_BOOL:
		case VT_STRING: { return "a range needs a numeric point (not bool, string or clock)"; } break;
		default: { INVALID_CODE_PATH; } break;
		}
	}

	if (in->kind != ELK_POINT_CLOCK)
	{
		model_t*	model = &point.model;

		if (in->noise.amplitude != 0)
		{
			if (in->noise.every_ms > 86400000)
				return "noise every_ms must be between 1 and 86400000";
			model->noise.amplitude = in->noise.amplitude;
			model->noise.every_ms  = in->noise.every_ms != 0 ? in->noise.every_ms : 1000;
			model->noise.gaussian  = in->noise.gaussian;
		}
		if (!(in->degradation.noise_growth_per_hour >= 0))
			return "degradation noise growth must be 0 or more";
		model->degradation.after_ms              = in->degradation.after_ms;
		model->degradation.drift_per_hour        = in->degradation.drift_per_hour;
		model->degradation.noise_growth_per_hour = in->degradation.noise_growth_per_hour;
		model->degradation.has_stuck             = in->degradation.has_stuck;
		model->degradation.stuck_after_ms        = in->degradation.stuck_after_ms;
		model->degradation.has_fail              = in->degradation.has_fail;
		model->degradation.fail_after_ms         = in->degradation.fail_after_ms;
		/* A static value with noise or degradation is evaluated like a model; a ramp keeps its own kind. */
		if (point.kind == POINT_STATIC &&
		    (model->noise.amplitude > 0 ||
		     model_has_degradation(model)))
			point.kind = POINT_MODEL;
	}
	else if (in->noise.amplitude != 0 ||
		 in->degradation.drift_per_hour != 0 ||
		 in->degradation.noise_growth_per_hour != 0 ||
		 in->degradation.has_stuck ||
		 in->degradation.has_fail)
		return "clock points cannot have noise or degradation";

	*out = point;
	return NULL;
}
