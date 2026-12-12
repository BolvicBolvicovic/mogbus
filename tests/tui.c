/* The live register TUI: the table drawn for a fake terminal size and the line output. */
#include "vtest.h"
#include "tests/tests_utils/test_support.h"
#include "elk.h"
#include "tui/tui.h"
#include <stdio.h>
#include <string.h>

TS_CONTEXT_PER_TEST(ts_ctx)

static device_t*
make_device(elk_t* ctx, uint8_t unit, uint32_t points)
{
	elk_device_t* dev = NULL;

	elk_add_device(ctx, &(elk_protocol_ids_t){ .modbus = { .address = unit } }, "d", &dev);
	for (uint32_t i = 0; i < points; i++)
	{
		elk_point_t p = { .id.modbus.space = ELK_HOLDING, .id.modbus.address = i, .type = ELK_TYPE_U16, .value.as_u16 = 100 + i, .readable = true };

		elk_device_add_point(dev, &p);
	}
	return dev;
}

static u32
count_char(const char* text, char c)
{
	u32 n = 0;

	for (; *text; text++)
		n += *text == c;
	return n;
}

TEST(ViewTableShowsHeaderRateAndPoints)
{
	static char	out[TUI_FRAME_MAX];
	device_t*	devices[1];
	tui_t		tui = { .interval_ms = 250, .table = true };

	devices[0] = make_device(ts_ctx, 7, 3);
	tui_render_table(&tui, devices, 1, 24, 80, 1000, out, sizeof(out));
	ASSERT_EQ(strstr(out, "elk  1 device, 3 points  refresh 250 ms, achieved -") != NULL);
	ASSERT_EQ(strstr(out, "UNIT  TABLE") != NULL);
	ASSERT_EQ(strstr(out, "7     holding       1  u16     101") != NULL);
	ASSERT_EQ(tui.height, 5);
	ASSERT_EQ(out[0] == '\r' && strstr(out, "\x1b[J") != NULL);
	ASSERT_EQ(strstr(out, "more point"), NULL);

	/* The second frame moves back over the first one and reports the achieved rate. */
	tui.last_ms = 1000;
	tui_render_table(&tui, devices, 1, 24, 80, 1500, out, sizeof(out));
	ASSERT_EQ(strncmp(out, "\r\x1b[4A", 5) == 0);
	ASSERT_EQ(strstr(out, "achieved 2.00/s") != NULL);
}

TEST(ViewTableFitsTheTerminalHeight)
{
	static char	out[TUI_FRAME_MAX];
	device_t*	devices[1];
	tui_t		tui = { .interval_ms = 1000, .table = true };

	devices[0] = make_device(ts_ctx, 1, 40);
	tui_render_table(&tui, devices, 1, 10, 80, 1000, out, sizeof(out));
	ASSERT_EQ(tui.height, 10);
	ASSERT_EQ(count_char(out, '\n'), 9);
	ASSERT_EQ(strstr(out, "... 33 more points") != NULL);
	ASSERT_EQ(strstr(out, "holding       6  u16") != NULL && strstr(out, "holding       7  u16") == NULL);
}

TEST(ViewTableCutsLinesToTheWidthAndKeepsALogPane)
{
	static char	out[TUI_FRAME_MAX];
	device_t*	devices[1];
	tui_t		tui = { .interval_ms = 1000, .table = true };

	devices[0] = make_device(ts_ctx, 1, 2);
	snprintf(tui.log[0], TUI_LOG_WIDTH, "[warn] something went wrong");
	tui.log_count = 1;
	tui.log_next  = 1;
	tui_render_table(&tui, devices, 1, 20, 30, 1000, out, sizeof(out));
	ASSERT_EQ(strstr(out, "-- log --") != NULL && strstr(out, "[warn] something went wrong") != NULL);
	ASSERT_EQ(strstr(out, "elk  1 device, 2 points  r") != NULL && strstr(out, "refresh") == NULL);
	ASSERT_EQ(tui.height == 2 + 2 + 2 && tui.pane == 2);
	/* Closing erases the pane (its lines go to stderr once) and shows the cursor. */
	tui_render_close(&tui, out, sizeof(out));
	ASSERT_EQ(out, "\r\x1b[1A\x1b[J\x1b[?25h");
	tui.pane = 0;
	tui_render_close(&tui, out, sizeof(out));
	ASSERT_EQ(out, "\n\x1b[?25h");
}

TEST(ViewShowsPointNotes)
{
	static u64	shown[TUI_MAX_DEVICES][DEVICE_MAX_POINTS];
	static char	out[TUI_FRAME_MAX];
	elk_device_t* dev = NULL;
	device_t*	devices[1];
	tui_t		tui = { .interval_ms = 1000, .table = true, .shown = shown };
	elk_point_t	p = { .id.modbus.space = ELK_HOLDING, .id.modbus.address = 0, .type = ELK_TYPE_U16, .value.as_u16 = 5,
			      .note = "Setpoint \"C\"", .unit = "bar", .readable = true };
	elk_point_t	q = { .id.modbus.space = ELK_HOLDING, .id.modbus.address = 1, .type = ELK_TYPE_U16, .value.as_u16 = 6, .readable = true };
	elk_point_t	back;
	char		text[512];
	FILE*		f = tmpfile();
	size_t		n;

	elk_add_device(ts_ctx, &(elk_protocol_ids_t){ .modbus = { .address = 2 } }, "d", &dev);
	ASSERT_EQ(elk_device_add_point(dev, &p), ELK_OK);
	ASSERT_EQ(elk_device_add_point(dev, &q), ELK_OK);
	ASSERT_EQ(elk_device_point_at(dev, 0, &back) && strcmp(back.note, "Setpoint \"C\"") == 0);
	ASSERT_EQ(elk_device_point_at(dev, 1, &back) && back.note == NULL);
	devices[0] = dev;
	tui_render_table(&tui, devices, 1, 24, 80, 1000, out, sizeof(out));
	ASSERT_EQ(strstr(out, "VALUE  NOTE") != NULL);
	ASSERT_EQ(strstr(out, "u16     5      Setpoint \"C\"") != NULL);
	tui_render_lines(&tui, devices, 1, true, 1000, f);
	tui.json = true;
	tui_render_lines(&tui, devices, 1, true, 1000, f);
	rewind(f);
	n = fread(text, 1, sizeof(text) - 1, f);
	text[n] = '\0';
	fclose(f);
	ASSERT_EQ(strstr(text, "unit 2 holding 0 = 5 bar  # Setpoint \"C\"\nunit 2 holding 1 = 6\n") != NULL);
	ASSERT_EQ(strstr(text, "\"value\":5,\"unit\":\"bar\",\"note\":\"Setpoint \\\"C\\\"\"}\n") != NULL);
	ASSERT_EQ(strstr(text, "\"value\":6}\n") != NULL);
	/* A 64-byte note is refused. */
	p.id.modbus.address = 9;
	p.note = "01234567890123456789012345678901234567890123456789012345678901230123456789012345678901234567890123456789012345678901234567890123";
	ASSERT_EQ(elk_device_add_point(dev, &p) != ELK_OK);
}

TEST(ViewLinesPrintTheSnapshotThenOnlyChanges)
{
	static u64	shown[TUI_MAX_DEVICES][DEVICE_MAX_POINTS];
	device_t*	devices[1];
	tui_t		tui = { .interval_ms = 1000, .shown = shown };
	char		text[512];
	FILE*		f = tmpfile();
	size_t		n;

	devices[0] = make_device(ts_ctx, 7, 2);
	tui_render_lines(&tui, devices, 1, true, 1000, f);
	ts_set_number((elk_device_t*)devices[0], ELK_HOLDING, 1, 5);
	tui_render_lines(&tui, devices, 1, false, 2000, f);
	rewind(f);
	n = fread(text, 1, sizeof(text) - 1, f);
	text[n] = '\0';
	fclose(f);
	ASSERT_EQ(strstr(text, "unit 7 holding 0 = 100\nunit 7 holding 1 = 101\nunit 7 holding 1 = 5\n") != NULL);
	ASSERT_EQ(count_char(text, '\n'), 3);
}

/* Closing a tui keeps its buffers for the next open: toggling the terminal UI all day does not
 * grow the arena (arena memory is never freed). */
TEST(ViewReopenReusesItsBuffers)
{
	arena_t*	arena = ARENA_ALLOC();
	tui_t		tui  = { 0 };
	u32		pos;

	DEFER(ts_defer_arena_release, &arena);
	ASSERT_EQ(tui_open(&tui, arena, 100));
	tui_close(&tui);
	pos = arena_pos(arena);
	for (u32 i = 0; i < 1000; i++)
	{
		ASSERT_EQ(tui_open(&tui, arena, 100));
		ASSERT_EQ(tui.interval_ms, 100);
		tui_close(&tui);
		ASSERT_EQ(tui.interval_ms, 0);
	}
	ASSERT_EQ(arena_pos(arena), pos);
}

/* An unmapped point has no table and address: the tui shows its own value and its name. */
TEST(ViewShowsUnmappedPointsByNameWithTheirValue)
{
	static char	out[TUI_FRAME_MAX];
	static u64	shown[TUI_MAX_DEVICES][DEVICE_MAX_POINTS];
	elk_device_t*	dev = NULL;
	device_t*	devices[1];
	tui_t		tui = { .interval_ms = 250, .table = true, .shown = shown };
	elk_point_t	scratch = { .id.modbus.space = ELK_SPACE_NONE, .type = ELK_TYPE_U16, .value.as_u16 = 42, .name = "scratch" };
	elk_point_t	label = { .id.modbus.space = ELK_SPACE_NONE, .type = ELK_TYPE_STRING, .length = 4, .text = "hi", .name = "label" };
	char		text[512];
	FILE*		f = tmpfile();
	size_t		n;

	elk_add_device(ts_ctx, &(elk_protocol_ids_t){ .modbus = { .address = 3 } }, "d", &dev);
	ASSERT_EQ(elk_device_add_point(dev, &scratch), ELK_OK);
	ASSERT_EQ(elk_device_add_point(dev, &label), ELK_OK);
	devices[0] = (device_t*)dev;
	tui_render_table(&tui, devices, 1, 24, 100, 1000, out, sizeof(out));
	ASSERT_MSG(strstr(out, "none          -  u16     42     scratch") != NULL, "%s", out);
	
	ASSERT_EQ(strstr(out, "\"hi\"") != NULL);
	ASSERT_EQ(strstr(out, "label") != NULL);
	tui_render_lines(&tui, devices, 1, true, 1000, f);
	tui.json = true;
	tui_render_lines(&tui, devices, 1, true, 1000, f);
	rewind(f);
	n = fread(text, 1, sizeof(text) - 1, f);
	text[n] = '\0';
	fclose(f);
	ASSERT_EQ(strstr(text, "unit 3 none scratch = 42\nunit 3 none label = \"hi\"\n") != NULL);
	ASSERT_EQ(strstr(text, "\"name\":\"scratch\",\"value\":42}") != NULL);
}
