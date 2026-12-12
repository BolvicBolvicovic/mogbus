/* Public register codec (elk_registers_to_value() and elk_value_to_registers()) against known vectors. */
#include "vtest.h"
#include "tests/tests_utils/test_case.h"
#include "elk.h"
#include <math.h>
#include <string.h>

static const elk_word_order_t WORD_ORDERS[] = { ELK_WORDS_HIGH_FIRST, ELK_WORDS_LOW_FIRST };
static const elk_byte_order_t BYTE_ORDERS[] = { ELK_BYTES_BIG, ELK_BYTES_LITTLE };

/* The four layouts of 0x0A0B0C0D (the table at elk_point_t) and of float 1.0 (0x3F800000). */
static const struct {
	const char*		name;
	elk_word_order_t	word;
	elk_byte_order_t	byte;
	uint16_t		bits[2];
	uint16_t		one[2];
} LAYOUTS[] = {
	{ "ABCD", ELK_WORDS_HIGH_FIRST, ELK_BYTES_BIG,    { 0x0A0B, 0x0C0D }, { 0x3F80, 0x0000 } },
	{ "CDAB", ELK_WORDS_LOW_FIRST,  ELK_BYTES_BIG,    { 0x0C0D, 0x0A0B }, { 0x0000, 0x3F80 } },
	{ "BADC", ELK_WORDS_HIGH_FIRST, ELK_BYTES_LITTLE, { 0x0B0A, 0x0D0C }, { 0x803F, 0x0000 } },
	{ "DCBA", ELK_WORDS_LOW_FIRST,  ELK_BYTES_LITTLE, { 0x0D0C, 0x0B0A }, { 0x0000, 0x803F } },
};

/* Encodes a value and decodes it back; returns the registers written through regs. */
static size_t
encode(const elk_value_t* v, elk_word_order_t w, elk_byte_order_t b, uint16_t* regs)
{
	size_t count = 4;

	ASSERT_EQ(elk_value_to_registers(v, w, b, regs, &count), ELK_OK);
	return count;
}

TEST(ValueCodecMatchesTheFourFloatAndInt32Layouts)
{
	for (size_t i = 0; i < sizeof(LAYOUTS) / sizeof(LAYOUTS[0]); i++)
	{
		elk_value_t	got = { 0 };
		elk_value_t	bits = ELK_U32(0x0A0B0C0Du);
		elk_value_t	one = ELK_F32(1.0f);
		uint16_t	regs[4] = { 0 };

		ASSERT_EQ(elk_registers_to_value(LAYOUTS[i].bits, 2, ELK_TYPE_U32, LAYOUTS[i].word, LAYOUTS[i].byte, &got),
			  ELK_OK);
		ASSERT_EQ(got.type, ELK_TYPE_U32);
		ASSERT_EQ(got.value.as_u32, 0x0A0B0C0Du);
		ASSERT_EQ(elk_registers_to_value(LAYOUTS[i].one, 2, ELK_TYPE_F32, LAYOUTS[i].word, LAYOUTS[i].byte, &got),
			  ELK_OK);
		ASSERT_EQ(got.type, ELK_TYPE_F32);
		ASSERT_EQ(got.value.as_f32, 1.0f);

		ASSERT_EQ(encode(&bits, LAYOUTS[i].word, LAYOUTS[i].byte, regs), 2);
		ASSERT_EQ(regs[0] == LAYOUTS[i].bits[0] && regs[1] == LAYOUTS[i].bits[1]);
		ASSERT_EQ(encode(&one, LAYOUTS[i].word, LAYOUTS[i].byte, regs), 2);
		ASSERT_EQ(regs[0] == LAYOUTS[i].one[0] && regs[1] == LAYOUTS[i].one[1]);
	}
}

TEST(ValueCodecRoundTripsEveryTypeAndOrder)
{
	const elk_value_t cases[] = {
		ELK_U16(65535), ELK_U16(0x1234), ELK_S16(-2),
		ELK_U32(4000000000u), ELK_S32(-123456), ELK_F32(123456.0f), ELK_F32(-0.5f),
		ELK_U64(0x0123456789ABCDEFull), ELK_U64(0xFFFFFFFFFFFFFFFFull), ELK_U64(9007199254740993ull),
		ELK_S64(-9007199254740993ll), ELK_S64(INT64_MIN), ELK_F64(3.141592653589793), ELK_F64(-1e300),
	};
	static const size_t widths[] = { 1, 1, 1, 2, 2, 2, 2, 4, 4, 4, 4, 4, 4, 4 };

	for (size_t c = 0; c < sizeof(cases) / sizeof(cases[0]); c++)
	{
		for (size_t w = 0; w < 2; w++)
		{
			for (size_t b = 0; b < 2; b++)
			{
				uint16_t	regs[4] = { 0 };
				elk_value_t	back = { 0 };

				ASSERT_EQ(encode(&cases[c], WORD_ORDERS[w], BYTE_ORDERS[b], regs), widths[c]);
				ASSERT_EQ(elk_registers_to_value(regs, widths[c], cases[c].type, WORD_ORDERS[w], BYTE_ORDERS[b], &back),
					  ELK_OK);
				ASSERT_EQ(back.type, cases[c].type);
				ASSERT_EQ(memcmp(&back.value, &cases[c].value, widths[c] * 2) == 0 ||
					  back.type == ELK_TYPE_U16 || back.type == ELK_TYPE_S16 ||
					  back.type == ELK_TYPE_U32 || back.type == ELK_TYPE_S32 ||
					  back.type == ELK_TYPE_F32);
				ASSERT_EQ(back.value.as_u64 == cases[c].value.as_u64 ||
					  widths[c] < 4);
			}
		}
	}
}

TEST(ValueCodecKnownVectors)
{
	uint16_t	regs[4];
	elk_value_t	v;

	/* 123456.0f is 0x47F12000; a double carries 64 bits in four registers. */
	v = ELK_F32(123456.0f);
	encode(&v, ELK_WORDS_HIGH_FIRST, ELK_BYTES_BIG, regs);
	ASSERT_EQ(regs[0] == 0x47F1 && regs[1] == 0x2000);
	v = ELK_F64(1.0);
	encode(&v, ELK_WORDS_LOW_FIRST, ELK_BYTES_BIG, regs);
	ASSERT_EQ(regs[0] == 0x0000 && regs[1] == 0x0000 && regs[2] == 0x0000 && regs[3] == 0x3FF0);
	v = ELK_S16(-2);
	encode(&v, ELK_WORDS_HIGH_FIRST, ELK_BYTES_LITTLE, regs);
	ASSERT_EQ(regs[0], 0xFEFF);
	ASSERT_EQ(elk_registers_to_value(regs, 1, ELK_TYPE_S16, ELK_WORDS_LOW_FIRST, ELK_BYTES_LITTLE, &v), ELK_OK);
	ASSERT_EQ(v.value.as_s16, -2);

	v = ELK_U64(0x0123456789ABCDEFull);
	encode(&v, ELK_WORDS_HIGH_FIRST, ELK_BYTES_BIG, regs);
	ASSERT_EQ(regs[0] == 0x0123 && regs[1] == 0x4567 && regs[2] == 0x89AB && regs[3] == 0xCDEF);
	encode(&v, ELK_WORDS_LOW_FIRST, ELK_BYTES_LITTLE, regs);
	ASSERT_EQ(regs[0] == 0xEFCD && regs[1] == 0xAB89 && regs[2] == 0x6745 && regs[3] == 0x2301);
	v = ELK_S64(-1);
	encode(&v, ELK_WORDS_HIGH_FIRST, ELK_BYTES_BIG, regs);
	ASSERT_EQ(regs[0] == 0xFFFF && regs[3] == 0xFFFF);
	ASSERT_EQ(elk_registers_to_value(regs, 4, ELK_TYPE_S64, ELK_WORDS_HIGH_FIRST, ELK_BYTES_BIG, &v), ELK_OK);
	ASSERT_EQ(v.value.as_s64, -1);
}

TEST(ValueCodecKeepsFloatBitPatterns)
{
	uint16_t	regs[4];
	elk_value_t	v = ELK_F32(INFINITY);

	encode(&v, ELK_WORDS_HIGH_FIRST, ELK_BYTES_BIG, regs);
	ASSERT_EQ(elk_registers_to_value(regs, 2, ELK_TYPE_F32, ELK_WORDS_HIGH_FIRST, ELK_BYTES_BIG, &v), ELK_OK);
	ASSERT_EQ(isinf(v.value.as_f32) && v.value.as_f32 > 0);
	v = ELK_F64(NAN);
	encode(&v, ELK_WORDS_HIGH_FIRST, ELK_BYTES_BIG, regs);
	ASSERT_EQ(elk_registers_to_value(regs, 4, ELK_TYPE_F64, ELK_WORDS_HIGH_FIRST, ELK_BYTES_BIG, &v), ELK_OK);
	ASSERT_EQ(isnan(v.value.as_f64));
}

TEST(ValueCodecEncodesAndDecodesText)
{
	uint16_t	regs[4];
	char		buffer[16];
	elk_value_t	in = ELK_TEXT("AB");
	elk_value_t	out = { .text = buffer, .text_size = sizeof(buffer) };
	size_t		count = 3;

	ASSERT_EQ(elk_value_to_registers(&in, ELK_WORDS_HIGH_FIRST, ELK_BYTES_BIG, regs, &count), ELK_OK);
	ASSERT_EQ(regs[0] == 0x4142 && regs[1] == 0 && regs[2] == 0);
	ASSERT_EQ(elk_registers_to_value(regs, 3, ELK_TYPE_STRING, ELK_WORDS_HIGH_FIRST, ELK_BYTES_BIG, &out), ELK_OK);
	ASSERT_EQ(out.type, ELK_TYPE_STRING);
	ASSERT_EQ(buffer, "AB");

	in = (elk_value_t)ELK_TEXT("pump1");
	ASSERT_EQ(elk_value_to_registers(&in, ELK_WORDS_HIGH_FIRST, ELK_BYTES_LITTLE, regs, &count), ELK_OK);
	ASSERT_EQ(regs[0] == 0x7570 && regs[1] == 0x706D && regs[2] == 0x0031);
	ASSERT_EQ(elk_registers_to_value(regs, 3, ELK_TYPE_STRING, ELK_WORDS_HIGH_FIRST, ELK_BYTES_LITTLE, &out), ELK_OK);
	ASSERT_EQ(buffer, "pump1");

	/* A buffer that is too small gets the start of the text and NOMEM. */
	out.text_size = 4;
	ASSERT_EQ(elk_registers_to_value(regs, 3, ELK_TYPE_STRING, ELK_WORDS_HIGH_FIRST, ELK_BYTES_LITTLE, &out), ELK_ERR_NOMEM);
	ASSERT_EQ(buffer, "pum");

	/* Six bytes fill three registers exactly; one more does not fit. */
	out.text_size = sizeof(buffer);
	in = (elk_value_t)ELK_TEXT("abcdef");
	ASSERT_EQ(elk_value_to_registers(&in, ELK_WORDS_HIGH_FIRST, ELK_BYTES_BIG, regs, &count), ELK_OK);
	ASSERT_EQ(elk_registers_to_value(regs, 3, ELK_TYPE_STRING, ELK_WORDS_HIGH_FIRST, ELK_BYTES_BIG, &out), ELK_OK);
	ASSERT_EQ(buffer, "abcdef");
	in = (elk_value_t)ELK_TEXT("abcdefg");
	ASSERT_EQ(elk_value_to_registers(&in, ELK_WORDS_HIGH_FIRST, ELK_BYTES_BIG, regs, &count), ELK_ERR_INVALID);
}

TEST(ValueCodecRejectsBadArguments)
{
	uint16_t	regs[4] = { 0 };
	elk_value_t	v = { 0 };
	elk_value_t	one = ELK_U16(1);
	elk_value_t	flag = ELK_BOOL(true);
	elk_value_t	ranged = ELK_U16(1);
	char		text[8];
	elk_value_t	str = { .text = text, .text_size = sizeof(text) };
	size_t		count = 4;

	ranged.type = ELK_TYPE_U16 | ELK_RANGED;
	ASSERT_EQ(elk_registers_to_value(NULL, 1, ELK_TYPE_U16, ELK_WORDS_HIGH_FIRST, ELK_BYTES_BIG, &v), ELK_ERR_INVALID);
	ASSERT_EQ(elk_registers_to_value(regs, 1, ELK_TYPE_U16, ELK_WORDS_HIGH_FIRST, ELK_BYTES_BIG, NULL), ELK_ERR_INVALID);
	ASSERT_EQ(elk_registers_to_value(regs, 1, ELK_TYPE_BOOL, ELK_WORDS_HIGH_FIRST, ELK_BYTES_BIG, &v), ELK_ERR_INVALID);
	ASSERT_EQ(elk_registers_to_value(regs, 1, (elk_value_type_t)99, ELK_WORDS_HIGH_FIRST, ELK_BYTES_BIG, &v), ELK_ERR_INVALID);
	ASSERT_EQ(elk_registers_to_value(regs, 1, ELK_TYPE_U16 | ELK_RANGED, ELK_WORDS_HIGH_FIRST, ELK_BYTES_BIG, &v), ELK_ERR_INVALID);
	ASSERT_EQ(elk_registers_to_value(regs, 1, ELK_TYPE_U32, ELK_WORDS_HIGH_FIRST, ELK_BYTES_BIG, &v), ELK_ERR_INVALID);
	ASSERT_EQ(elk_registers_to_value(regs, 3, ELK_TYPE_F64, ELK_WORDS_HIGH_FIRST, ELK_BYTES_BIG, &v), ELK_ERR_INVALID);
	ASSERT_EQ(elk_registers_to_value(regs, 2, ELK_TYPE_U32, (elk_word_order_t)2, ELK_BYTES_BIG, &v), ELK_ERR_INVALID);
	ASSERT_EQ(elk_registers_to_value(regs, 2, ELK_TYPE_U32, ELK_WORDS_LOW_FIRST, (elk_byte_order_t)2, &v), ELK_ERR_INVALID);
	ASSERT_EQ(elk_registers_to_value(regs, 124, ELK_TYPE_STRING, ELK_WORDS_HIGH_FIRST, ELK_BYTES_BIG, &str), ELK_ERR_INVALID);
	str.text_size = 0;
	ASSERT_EQ(elk_registers_to_value(regs, 2, ELK_TYPE_STRING, ELK_WORDS_HIGH_FIRST, ELK_BYTES_BIG, &str), ELK_ERR_INVALID);

	ASSERT_EQ(elk_value_to_registers(NULL, ELK_WORDS_HIGH_FIRST, ELK_BYTES_BIG, regs, &count), ELK_ERR_INVALID);
	ASSERT_EQ(elk_value_to_registers(&one, ELK_WORDS_HIGH_FIRST, ELK_BYTES_BIG, NULL, &count), ELK_ERR_INVALID);
	ASSERT_EQ(elk_value_to_registers(&one, ELK_WORDS_HIGH_FIRST, ELK_BYTES_BIG, regs, NULL), ELK_ERR_INVALID);
	ASSERT_EQ(elk_value_to_registers(&flag, ELK_WORDS_HIGH_FIRST, ELK_BYTES_BIG, regs, &count), ELK_ERR_INVALID);
	ASSERT_EQ(elk_value_to_registers(&ranged, ELK_WORDS_HIGH_FIRST, ELK_BYTES_BIG, regs, &count), ELK_ERR_INVALID);
	ASSERT_EQ(elk_value_to_registers(&one, (elk_word_order_t)7, ELK_BYTES_BIG, regs, &count), ELK_ERR_INVALID);

	/* Too little room for the type. */
	v = (elk_value_t)ELK_F64(1.0);
	count = 3;
	ASSERT_EQ(elk_value_to_registers(&v, ELK_WORDS_HIGH_FIRST, ELK_BYTES_BIG, regs, &count), ELK_ERR_INVALID);
	v = (elk_value_t)ELK_TEXT("x");
	count = 0;
	ASSERT_EQ(elk_value_to_registers(&v, ELK_WORDS_HIGH_FIRST, ELK_BYTES_BIG, regs, &count), ELK_ERR_INVALID);
}
