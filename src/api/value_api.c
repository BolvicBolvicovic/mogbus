/**
 * @file
 * @brief elk_registers_to_value() and elk_value_to_registers(): the register encoding of the points, public.
 *
 * They reuse `device/encode.c`, so a value read or written here is laid out exactly as a point
 * of the same type and orders. They work on an elk_value_t, the type the device calls and the
 * client share, so a 64-bit integer, a float and a text all go through the same two calls.
 * No context, no lock, no error text.
 */
#include "elk.h"
#include "device/encode.h"
#include "util/log.h"
#include <string.h>

/** @brief Most registers a text value takes (the string point limit). */
enum
{
	TEXT_MAX_REGS = 123,
};

/* Registers a numeric type takes, or 0 for BOOL (a bit), STRING and anything else. */
static inline u32
numeric_width(elk_value_type_t type)
{
	switch (type)
	{
		case ELK_TYPE_U16:
		case ELK_TYPE_S16:	return 1;
		case ELK_TYPE_U32:
		case ELK_TYPE_S32:
		case ELK_TYPE_F32:	return 2;
		case ELK_TYPE_U64:
		case ELK_TYPE_S64:
		case ELK_TYPE_F64:	return 4;
		case ELK_TYPE_BOOL:
		case ELK_TYPE_STRING:
		default:		return 0;
	}
}

static inline bool
orders_valid(elk_word_order_t word_order, elk_byte_order_t byte_order)
{
	return (unsigned)word_order <= ELK_WORDS_LOW_FIRST &&
	       (unsigned)byte_order <= ELK_BYTES_LITTLE;
}

/* The bits of a numeric scalar, exactly: floats keep their pattern, NaN included. */
static u64
scalar_bits(elk_value_type_t type, const elk_scalar_t* value)
{
	switch (type)
	{
		case ELK_TYPE_U16:	return value->as_u16;
		case ELK_TYPE_S16:	return (u16)value->as_s16;
		case ELK_TYPE_U32:	return value->as_u32;
		case ELK_TYPE_S32:	return (u32)value->as_s32;
		case ELK_TYPE_F32:	{ u32 bits; memcpy(&bits, &value->as_f32, sizeof(bits)); return bits; }
		case ELK_TYPE_U64:	return value->as_u64;
		case ELK_TYPE_S64:	return (u64)value->as_s64;
		case ELK_TYPE_F64:	{ u64 bits; memcpy(&bits, &value->as_f64, sizeof(bits)); return bits; }
		case ELK_TYPE_BOOL:
		case ELK_TYPE_STRING:
		default:		INVALID_CODE_PATH;
	}
	return 0;
}

/* Inverse of scalar_bits(). */
static void
scalar_from_bits(elk_value_type_t type, u64 bits, elk_scalar_t* out)
{
	memset(out, 0, sizeof(*out));
	switch (type)
	{
		case ELK_TYPE_U16:	out->as_u16 = (u16)bits; break;
		case ELK_TYPE_S16:	out->as_s16 = (s16)(u16)bits; break;
		case ELK_TYPE_U32:	out->as_u32 = (u32)bits; break;
		case ELK_TYPE_S32:	out->as_s32 = (s32)(u32)bits; break;
		case ELK_TYPE_F32:	{ u32 b = (u32)bits; memcpy(&out->as_f32, &b, sizeof(b)); } break;
		case ELK_TYPE_U64:	out->as_u64 = bits; break;
		case ELK_TYPE_S64:	out->as_s64 = (s64)bits; break;
		case ELK_TYPE_F64:	memcpy(&out->as_f64, &bits, sizeof(bits)); break;
		case ELK_TYPE_BOOL:
		case ELK_TYPE_STRING:
		default:		INVALID_CODE_PATH;
	}
}

elk_result_t
elk_registers_to_value(const uint16_t* regs, size_t count, elk_value_type_t type,
			  elk_word_order_t word_order, elk_byte_order_t byte_order, elk_value_t* out)
{
	u32 width = numeric_width(type);

	if (!regs ||
	    !out ||
	    !orders_valid(word_order, byte_order))
		return ELK_ERR_INVALID;
	if (type == ELK_TYPE_STRING)
	{
		u8	bytes[2 * TEXT_MAX_REGS];
		size_t	len = 0;

		if (!out->text ||
		    out->text_size == 0 ||
		    count > TEXT_MAX_REGS)
			return ELK_ERR_INVALID;
		decode_string((byte_order_t)byte_order, regs, (u32)count, bytes);
		while (len < 2 * count &&
		       bytes[len] != 0)
			len++;
		out->type = ELK_TYPE_STRING;
		memset(&out->value, 0, sizeof(out->value));
		if (len >= out->text_size)
		{
			memcpy(out->text, bytes, out->text_size - 1);
			out->text[out->text_size - 1] = '\0';
			return ELK_ERR_NOMEM;
		}
		memcpy(out->text, bytes, len);
		out->text[len] = '\0';
		return ELK_OK;
	}
	if (width == 0 ||
	    count < width)
		return ELK_ERR_INVALID;
	out->type = type;
	scalar_from_bits(type, decode_bits(width, (word_order_t)word_order, (byte_order_t)byte_order, regs),
			 &out->value);
	return ELK_OK;
}

elk_result_t
elk_value_to_registers(const elk_value_t* value, elk_word_order_t word_order,
			  elk_byte_order_t byte_order, uint16_t* regs, size_t* count)
{
	u32 width = 0;

	if (!value ||
	    !regs ||
	    !count ||
	    !orders_valid(word_order, byte_order))
		return ELK_ERR_INVALID;
	if (value->type == ELK_TYPE_STRING)
	{
		u8	bytes[2 * TEXT_MAX_REGS] = { 0 };
		size_t	len = 0;

		if (!value->text ||
		    *count == 0 ||
		    *count > TEXT_MAX_REGS)
			return ELK_ERR_INVALID;
		len = strlen(value->text);
		if (len > 2 * *count)
			return ELK_ERR_INVALID;
		memcpy(bytes, value->text, len);
		encode_string((byte_order_t)byte_order, bytes, (u32)*count, regs);
		return ELK_OK;
	}
	width = numeric_width(value->type);
	if (width == 0 ||
	    *count < width)
		return ELK_ERR_INVALID;
	encode_bits(width, (word_order_t)word_order, (byte_order_t)byte_order,
		    scalar_bits(value->type, &value->value), regs);
	*count = width;
	return ELK_OK;
}
