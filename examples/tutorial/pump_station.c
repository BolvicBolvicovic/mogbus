/**
 * @file
 * @brief Tutorial program: a water pumping station outstation embedded in a test harness.
 *
 * Builds the pumping-station device in code, serves it over Modbus TCP from the program's own loop,
 * simulates the process (tank level, pump, alarms, run time) from the host side, reacts to client
 * writes with per-point on-write callbacks (an out-of-range value is put back), keeps an event log
 * in file records and a level history in a FIFO, and shuts down on Ctrl-C. `--self-test` makes the
 * program its own Modbus client and exits 0 when every check passes. Only "elk.h" is included from
 * the library; see docs/user/tutorial/tutorial-start.md.
 */
#include "elk.h"
#include <sys/socket.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

/** @brief Addresses of the scenario, shared by the device, the point callbacks and the self-test. */
enum
{
	HOLD_SETPOINT   = 0,	/* float32, metres */
	HOLD_MODE       = 2,	/* u16 */
	HOLD_SITE       = 10,	/* string, 8 registers */
	COIL_RUN        = 0,
	DISC_HIGH       = 0,
	DISC_LOW        = 1,
	DISC_RUNNING    = 2,
	IN_LEVEL        = 0,	/* float32, metres */
	IN_OUTFLOW      = 2,	/* float32, m3/h */
	IN_CURRENT      = 4,	/* u16, 0.1 A */
	IN_INLET_TEMP   = 6,	/* float32, ramp */
	IN_RUN_SECONDS  = 10,	/* u32 */
	IN_CLOCK_MINUTE = 20,	/* u16, wall clock */
	FIFO_ADDRESS    = 0,
	LOG_FILE        = 1,	/* file 1: record 1 = event counter, records 2-100 = ring of codes */
	LOG_RECORDS     = 100,
	FIFO_MAX        = 31,
	FC_STATUS_BLOCK = 0x41,	/* vendor function code: read the station status block */
};

/** @brief Values of the mode register. */
enum
{
	MODE_OFF,
	MODE_AUTO,
	MODE_MANUAL,
};

/** @brief Event codes written to the log file: high byte = what, low byte = value. */
enum
{
	EVT_HIGH     = 0x0100,
	EVT_LOW      = 0x0200,
	EVT_PUMP     = 0x0300,
	EVT_MODE     = 0x0400,
	EVT_SETPOINT = 0x0500,
};

/** @brief The simulated process and what the point callbacks count. */
struct station
{
	elk_device_t*	dev;
	double			level;			/**< tank level, m */
	double			run_s;			/**< pump run time, s */
	double			sample_s;		/**< time since the last FIFO sample */
	bool			pump;
	bool			high;
	bool			low;
	uint16_t		samples[FIFO_MAX];	/**< level history in cm, newest last */
	size_t			sample_count;
	uint32_t		events;
	double		setpoint;		/**< last good setpoint, put back after a bad write */
	uint16_t		mode;			/**< last good mode, put back after a bad write */
	unsigned		repaired;		/**< writes the on-write callbacks put back */
	unsigned		accepted;		/**< writes the on-write callbacks let stand */
};

/** @brief Where the signal handler finds the endpoint (see elk_stop_on_signals). */
static elk_endpoint_t* volatile	g_server;
static unsigned				g_warnings;
static int				g_failed;

/** @brief Log sink: prefixes the library's lines and counts warnings. */
static void
log_sink(void* user, elk_log_level_t level, const char* message)
{
	(void)user;
	if (level >= ELK_LOG_WARN)
		g_warnings++;
	fprintf(stderr, "  [elk %s] %s\n",
		level == ELK_LOG_DEBUG ? "debug" : level == ELK_LOG_INFO ? "info" : "warn", message);
}

/** @brief Decodes two registers as a float32, high word first. */
static double
float_of(const uint16_t* regs)
{
	uint32_t	raw = ((uint32_t)regs[0] << 16) | regs[1];
	float		f;

	memcpy(&f, &raw, sizeof(f));
	return f;
}

/** @brief Encodes a float32 as two registers, high word first (for elk_device_write). */
static void
regs_of(double value, uint16_t regs[2])
{
	uint32_t	raw;
	float		f = (float)value;

	memcpy(&raw, &f, sizeof(raw));
	regs[0] = (uint16_t)(raw >> 16);
	regs[1] = (uint16_t)raw;
}

/** @brief Appends an event to the file-record log (a host call, so no point callback runs). */
static void
log_event(struct station* st, uint16_t code)
{
	uint16_t slot = (uint16_t)(2 + st->events % (LOG_RECORDS - 1));
	uint16_t count = (uint16_t)++st->events;

	elk_device_write_file_records(st->dev, LOG_FILE, slot, 1, &code);
	elk_device_write_file_records(st->dev, LOG_FILE, 1, 1, &count);
}

/** @brief Builds the device of the scenario. The failure text is in elk_last_error(ctx). */
static elk_result_t
build_device(elk_t* ctx, struct station* st, uint8_t unit)
{
	const elk_point_t points[] = {
		{ .id.modbus.space = ELK_HOLDING, .id.modbus.address = HOLD_SETPOINT, .type = ELK_TYPE_F32, .value.as_f32 = 2.5,
		  .name = "setpoint", .readable = true },
		{ .id.modbus.space = ELK_HOLDING, .id.modbus.address = HOLD_MODE, .type = ELK_TYPE_U16, .value.as_u16 = MODE_AUTO,
		  .name = "mode", .readable = true },
		{ .id.modbus.space = ELK_HOLDING, .id.modbus.address = HOLD_SITE, .type = ELK_TYPE_STRING, .length = 8,
		  .text = "NORTH-01", .read_only = true, .name = "site-name", .readable = true },
		{ .id.modbus.space = ELK_COIL, .id.modbus.address = COIL_RUN, .type = ELK_TYPE_BOOL,
		  .name = "run", .readable = true },
		{ .id.modbus.space = ELK_DISCRETE, .id.modbus.address = DISC_HIGH, .type = ELK_TYPE_BOOL,
		  .name = "high-alarm", .readable = true },
		{ .id.modbus.space = ELK_DISCRETE, .id.modbus.address = DISC_LOW, .type = ELK_TYPE_BOOL,
		  .name = "low-alarm", .readable = true },
		{ .id.modbus.space = ELK_DISCRETE, .id.modbus.address = DISC_RUNNING, .type = ELK_TYPE_BOOL,
		  .name = "running", .readable = true },
		{ .id.modbus.space = ELK_INPUT, .id.modbus.address = IN_LEVEL, .type = ELK_TYPE_F32, .value.as_f32 = 2.4,
		  .name = "level", .readable = true },
		{ .id.modbus.space = ELK_INPUT, .id.modbus.address = IN_OUTFLOW, .type = ELK_TYPE_F32,
		  .name = "outflow", .readable = true },
		{ .id.modbus.space = ELK_INPUT, .id.modbus.address = IN_CURRENT, .type = ELK_TYPE_U16,
		  .name = "current", .readable = true },
		/* Not simulated by the host: the library moves these by itself. */
		{ .id.modbus.space = ELK_INPUT, .id.modbus.address = IN_INLET_TEMP, .type = ELK_TYPE_F32, .kind = ELK_POINT_RAMP,
		  .ramp = { .from = 12, .to = 18, .step = 0.5, .every_ms = 1000, .mode = ELK_RAMP_BOUNCE },
		  .name = "inlet-temp", .readable = true },
		{ .id.modbus.space = ELK_INPUT, .id.modbus.address = IN_RUN_SECONDS, .type = ELK_TYPE_U32,
		  .name = "run-seconds", .readable = true },
		{ .id.modbus.space = ELK_INPUT, .id.modbus.address = IN_CLOCK_MINUTE, .type = ELK_TYPE_U16, .kind = ELK_POINT_CLOCK,
		  .clock_field = ELK_CLOCK_MINUTE, .clock_utc = true, .name = "clock-minute", .readable = true },
	};
	uint16_t zeros[LOG_RECORDS] = { 0 };

	elk_result_t error = elk_add_device(ctx, &(elk_protocol_ids_t){ .modbus = { .address = unit } }, "pump-station", &st->dev);

	if (error != ELK_OK)
		return error;
	for (size_t i = 0; i < sizeof(points) / sizeof(points[0]); i++)
	{
		error = elk_device_add_point(st->dev, &points[i]);
		if (error != ELK_OK)
			return error;
	}
	st->level = 2.4;
	st->setpoint = 2.5;
	st->mode = MODE_AUTO;
	error = elk_device_add_file_record(st->dev, LOG_FILE, 1, LOG_RECORDS, zeros);
	return error != ELK_OK ? error : elk_device_add_fifo(st->dev, FIFO_ADDRESS, 0, NULL);
}

/**
 * @brief On-write callback of the setpoint: runs after a client write that covers it was applied.
 *
 * A setpoint outside 0.5-4.5 m, or a write that does not carry both registers of the float32, is
 * put back to the last good value; an accepted one is logged. A callback cannot refuse the write,
 * so the station repairs it instead.
 */
static void
on_setpoint_write(void* user, elk_device_t* dev, const elk_access_t* a)
{
	struct station*	st = user;
	uint32_t	end = a->address + a->count;

	if (a->address <= HOLD_SETPOINT && end > HOLD_SETPOINT + 1)
	{
		double	sp = float_of(a->values + (HOLD_SETPOINT - a->address));

		if (sp >= 0.5 && sp <= 4.5)
		{
			st->setpoint = sp;
			st->accepted++;
			printf("  client write: FC %02X, setpoint %.1f m\n", a->function_code, sp);
			log_event(st, EVT_SETPOINT | (uint16_t)(sp * 10));
			return;
		}
	}
	st->repaired++;
	printf("  client write: FC %02X, setpoint out of range, %.1f m put back\n",
	       a->function_code, st->setpoint);
	{
		uint16_t regs[2];

		regs_of(st->setpoint, regs);
		elk_device_write(dev, ELK_HOLDING, HOLD_SETPOINT, 2, regs);
	}
}

/**
 * @brief On-write callback of the mode register: an unknown mode is put back to the last good one.
 */
static void
on_mode_write(void* user, elk_device_t* dev, const elk_access_t* a)
{
	struct station*	st = user;

	if (a->address <= HOLD_MODE && a->address + a->count > HOLD_MODE)
	{
		uint16_t	mode = a->values[HOLD_MODE - a->address];

		if (mode <= MODE_MANUAL)
		{
			st->mode = mode;
			st->accepted++;
			printf("  client write: FC %02X, mode %u\n", a->function_code, mode);
			log_event(st, EVT_MODE | mode);
			return;
		}
		st->repaired++;
		printf("  client write: FC %02X, mode %u is not a mode, %u put back\n",
		       a->function_code, mode, st->mode);
		elk_device_write(dev, ELK_HOLDING, HOLD_MODE, 1, &st->mode);
	}
}

/** @brief On-write callback of the run command coil: counts the accepted writes. */
static void
on_run_write(void* user, elk_device_t* dev, const elk_access_t* a)
{
	struct station*	st = user;

	(void)dev;
	st->accepted++;
	printf("  client write: FC %02X, run command %u\n", a->function_code, a->values[0]);
}

/** @brief The number a point holds, or @p fallback if the host cannot read it. */
static double
host_number(elk_device_t* dev, elk_space_t space, uint32_t address, double fallback)
{
	elk_value_t	value = { 0 };

	if (elk_device_get_value(dev, space, address, &value) != ELK_OK)
		return fallback;
	switch (value.type)
	{
		case ELK_TYPE_BOOL: { return value.value.as_bool ? 1.0 : 0.0; } break;
		case ELK_TYPE_U16: { return value.value.as_u16; } break;
		case ELK_TYPE_U32: { return value.value.as_u32; } break;
		case ELK_TYPE_F32: { return value.value.as_f32; } break;
		default: return fallback;
	}
}

/**
 * @brief On-read callback of the motor current: runs before the table value is served, so the
 *        client always reads the current of the running pump, however slow the host loop is.
 */
static void
on_current_read(void* user, elk_device_t* dev, const elk_access_t* a)
{
	struct station*	st = user;

	(void)a;
	elk_device_set_value(dev, ELK_INPUT, IN_CURRENT, &ELK_U16(st->pump ? 85 : 0));
}

/** @brief Moves the process forward by dt seconds and publishes it with host-side writes. */
static void
simulate(struct station* st, double dt)
{
	elk_device_t*	dev = st->dev;
	double			mode = MODE_AUTO;
	double			setpoint = 2.5;
	uint16_t		coil = 0;
	bool			pump = st->pump;

	mode     = host_number(dev, ELK_HOLDING, HOLD_MODE, mode);
	setpoint = host_number(dev, ELK_HOLDING, HOLD_SETPOINT, setpoint);
	elk_device_read(dev, ELK_COIL, COIL_RUN, 1, &coil);

	if (mode == MODE_OFF)
		pump = false;
	else if (mode == MODE_MANUAL)
		pump = coil != 0;
	else if (st->level > setpoint + 0.2)
		pump = true;
	else if (st->level < setpoint - 0.2)
		pump = false;
	if (pump != st->pump)
		log_event(st, EVT_PUMP | pump);
	st->pump = pump;
	/* The coil is the client's run command: outside manual mode the host plays the PLC and
	 * mirrors the pump into it. elk_device_write behaves like a client write. */
	if (mode != MODE_MANUAL && coil != pump)
	{
		uint16_t v = pump;

		elk_device_write(dev, ELK_COIL, COIL_RUN, 1, &v);
	}

	st->level += (0.02 - (pump ? 0.05 : 0.0)) * dt;
	st->level = st->level < 0 ? 0 : st->level > 5 ? 5 : st->level;
	if (pump)
		st->run_s += dt;
	if ((st->level > 4.0) != st->high)
		log_event(st, EVT_HIGH | (st->level > 4.0));
	if ((st->level < 0.5) != st->low)
		log_event(st, EVT_LOW | (st->level < 0.5));
	st->high = st->level > 4.0;
	st->low = st->level < 0.5;

	st->sample_s += dt;
	if (st->sample_s >= 1.0)
	{
		st->sample_s -= 1.0;
		if (st->sample_count == FIFO_MAX)
			memmove(st->samples, st->samples + 1, (FIFO_MAX - 1) * sizeof(st->samples[0]));
		else
			st->sample_count++;
		st->samples[st->sample_count - 1] = (uint16_t)(st->level * 100);
		elk_device_set_fifo(dev, FIFO_ADDRESS, (uint16_t)st->sample_count, st->samples);
	}

	/* set_value makes a point host-owned: right for sensor readings clients must not write. The
	 * motor current is not published here: its on-read callback computes it when a client asks. */
	elk_device_set_value(dev, ELK_INPUT, IN_LEVEL, &ELK_F32((float)st->level));
	elk_device_set_value(dev, ELK_INPUT, IN_OUTFLOW, &ELK_F32(pump ? 120.0f : 0.0f));
	elk_device_set_value(dev, ELK_INPUT, IN_RUN_SECONDS, &ELK_U32((uint32_t)st->run_s));
	elk_device_set_value(dev, ELK_DISCRETE, DISC_HIGH, &ELK_BOOL(st->high));
	elk_device_set_value(dev, ELK_DISCRETE, DISC_LOW, &ELK_BOOL(st->low));
	elk_device_set_value(dev, ELK_DISCRETE, DISC_RUNNING, &ELK_BOOL(pump));
}

static double
now_s(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

/** @brief Asks the kernel for a free loopback port (the port is reused right away). */
static uint16_t
free_port(void)
{
	struct sockaddr_in	addr = { .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
	socklen_t		len  = sizeof(addr);
	int			fd   = socket(AF_INET, SOCK_STREAM, 0);
	uint16_t		port = 0;

	if (fd < 0)
		return 0;
	if (bind(fd, (struct sockaddr*)&addr, sizeof(addr)) == 0 &&
	    getsockname(fd, (struct sockaddr*)&addr, &len) == 0)
		port = ntohs(addr.sin_port);
	close(fd);
	return port;
}

/**
 * @brief Runs elk_probe in a child process while this one keeps stepping the endpoint.
 *
 * The probe blocks, so the thread that steps the endpoint cannot call it itself.
 */
static bool
probe_self(elk_endpoint_t* endpoint, const elk_endpoint_options_t* options, uint8_t unit)
{
	pid_t	pid = fork();
	int	status = 0;

	if (pid < 0)
		return false;
	if (pid == 0)
	{
		bool ok = elk_probe(options, unit, 2000) == ELK_OK;

		if (!ok)
			fprintf(stderr, "probe: %s\n", elk_last_error(NULL));
		_exit(ok ? 0 : 1);
	}
	for (int i = 0; i < 1000; i++)
	{
		if (waitpid(pid, &status, WNOHANG) == pid)
			return WIFEXITED(status) && WEXITSTATUS(status) == 0;
		elk_endpoint_step(endpoint, 5);
	}
	return false;
}

/** @brief Sends one request PDU as a Modbus TCP frame and steps the endpoint until the reply is in. */
static int
exchange(elk_endpoint_t* endpoint, int fd, uint8_t unit, const uint8_t* pdu, size_t pdu_len, uint8_t* reply)
{
	static uint16_t	tid;
	uint8_t		frame[260] = { 0 };
	size_t		got = 0;

	tid++;
	frame[0] = (uint8_t)(tid >> 8);
	frame[1] = (uint8_t)tid;
	frame[5] = (uint8_t)(pdu_len + 1);
	frame[6] = unit;
	memcpy(frame + 7, pdu, pdu_len);
	if (write(fd, frame, 7 + pdu_len) != (ssize_t)(7 + pdu_len))
		return -1;
	for (int i = 0; i < 2000; i++)
	{
		struct pollfd pfd = { .fd = fd, .events = POLLIN };

		if (elk_endpoint_step(endpoint, 1) != ELK_STEP_CONTINUE)
			return -1;
		if (poll(&pfd, 1, 0) > 0)
		{
			ssize_t n = read(fd, reply + got, 260 - got);

			if (n <= 0)
				return -1;
			got += (size_t)n;
		}
		if (got >= 7 && got >= 6 + (size_t)(reply[4] << 8 | reply[5]))
			return (int)got - 7;		/* PDU length; the PDU starts at reply + 7 */
	}
	return -1;
}

static void
check(bool ok, const char* what)
{
	printf("  %-4s %s\n", ok ? "ok" : "FAIL", what);
	if (!ok)
		g_failed++;
}

static bool
is_exception(const uint8_t* pdu, uint8_t fc, uint8_t code)
{
	return pdu[0] == (fc | 0x80) && pdu[1] == code;
}

static double
float_at(const uint8_t* p)
{
	uint16_t regs[2] = { (uint16_t)(p[0] << 8 | p[1]), (uint16_t)(p[2] << 8 | p[3]) };

	return float_of(regs);
}

static void
put_float(uint8_t* p, float f)
{
	uint32_t raw;

	memcpy(&raw, &f, sizeof(raw));
	for (int i = 0; i < 4; i++)
		p[i] = (uint8_t)(raw >> (24 - 8 * i));
}

/** @brief The program as its own Modbus client: returns 0 when every check passes. */
static int
self_test(elk_endpoint_t* endpoint, const elk_endpoint_options_t* options, struct station* st, uint8_t unit)
{
	struct sockaddr_in addr = { .sin_family = AF_INET, .sin_port = htons(options->port),
				    .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
	int		fd = socket(AF_INET, SOCK_STREAM, 0);
	uint8_t		r[260];
	uint8_t*	pdu = r + 7;
	char		text[32];
	elk_value_t	site = { .type = ELK_TYPE_STRING };
	double		sp = 0;
	double		mode = 0;
	uint8_t		write_setpoint[] = { 0x10, 0, HOLD_SETPOINT, 0, 2, 4, 0, 0, 0, 0 };
	uint8_t		write_site[] = { 0x10, 0, HOLD_SITE, 0, 1, 2, 0, 0 };
	uint8_t		write_mode[] = { 0x06, 0, HOLD_MODE, 0, 0 };
	uint8_t		write_coil[] = { 0x05, 0, COIL_RUN, 0xFF, 0 };
	uint8_t		read_setpoint[] = { 0x03, 0, HOLD_SETPOINT, 0, 2 };
	uint8_t		read_site[] = { 0x03, 0, HOLD_SITE, 0, 8 };
	uint8_t		read_discrete[] = { 0x02, 0, 0, 0, 3 };
	uint8_t		read_level[] = { 0x04, 0, IN_LEVEL, 0, 2 };
	uint8_t		read_log[] = { 0x14, 7, 6, 0, LOG_FILE, 0, 1, 0, 1 };
	uint8_t		read_fifo[] = { 0x18, 0, FIFO_ADDRESS };
	uint8_t		read_status[] = { FC_STATUS_BLOCK, 1 };
	uint8_t		read_status_bad[] = { FC_STATUS_BLOCK, 9 };

	if (fd < 0 || connect(fd, (struct sockaddr*)&addr, sizeof(addr)) != 0)
	{
		perror("self-test connect");
		return 1;
	}
	puts("self-test:");
	check(probe_self(endpoint, options, unit), "elk_probe answers from a child process");

	check(exchange(endpoint, fd, unit, read_setpoint, sizeof(read_setpoint), r) == 6 && pdu[0] == 3 &&
	      float_at(pdu + 2) == 2.5, "FC 03 reads the setpoint, 2.5 m");
	check(exchange(endpoint, fd, unit, read_site, sizeof(read_site), r) == 18 && memcmp(pdu + 2, "NORTH-01", 8) == 0,
	      "FC 03 reads the site name string");

	uint32_t	events_before = st->events;

	put_float(write_setpoint + 6, 9.0f);
	check(exchange(endpoint, fd, unit, write_setpoint, sizeof(write_setpoint), r) == 5 && pdu[0] == 0x10,
	      "FC 16 setpoint 9.0 m is accepted: nothing refuses a write");
	check(exchange(endpoint, fd, unit, read_setpoint, sizeof(read_setpoint), r) == 6 &&
	      float_at(pdu + 2) == 2.5, "the on-write callback put the last good setpoint back");
	check(st->events == events_before, "the repaired write logged no setpoint event");
	put_float(write_setpoint + 6, 3.0f);
	check(exchange(endpoint, fd, unit, write_setpoint, sizeof(write_setpoint), r) == 5 && pdu[0] == 0x10,
	      "FC 16 setpoint 3.0 m is accepted");
	check(st->events == events_before + 1, "the on-write callback logged the setpoint event");
	sp = host_number(st->dev, ELK_HOLDING, HOLD_SETPOINT, -1);
	check(sp == 3.0,
	      "the host reads the new setpoint back");
	check(exchange(endpoint, fd, unit, write_site, sizeof(write_site), r) == 2 && is_exception(pdu, 0x10, 2),
	      "FC 16 on the read-only site name: exception 02");

	write_mode[4] = 7;
	check(exchange(endpoint, fd, unit, write_mode, sizeof(write_mode), r) == 5 && pdu[0] == 6,
	      "FC 06 mode 7 is applied, the on-write callback repairs it");
	mode = host_number(st->dev, ELK_HOLDING, HOLD_MODE, -1);
	check(mode == MODE_AUTO,
	      "the mode reads back as the last good one");
	write_mode[4] = MODE_MANUAL;
	check(exchange(endpoint, fd, unit, write_mode, sizeof(write_mode), r) == 5, "FC 06 switches to manual");
	check(exchange(endpoint, fd, unit, write_coil, sizeof(write_coil), r) == 5, "FC 05 sets the run command");
	simulate(st, 1.0);
	check(exchange(endpoint, fd, unit, read_discrete, sizeof(read_discrete), r) == 3 && pdu[1] == 1 && pdu[2] == 4,
	      "FC 02: only 'pump running' is set");

	write_mode[4] = MODE_OFF;
	check(exchange(endpoint, fd, unit, write_mode, sizeof(write_mode), r) == 5, "FC 06 switches the station off");
	for (int i = 0; i < 100; i++)
		simulate(st, 1.0);
	check(exchange(endpoint, fd, unit, read_discrete, sizeof(read_discrete), r) == 3 && (pdu[2] & 1),
	      "100 s later the high-level alarm is set");
	check(exchange(endpoint, fd, unit, read_level, sizeof(read_level), r) == 6 && float_at(pdu + 2) > 4.0,
	      "FC 04 reads a level above 4 m");

	check(exchange(endpoint, fd, unit, read_log, sizeof(read_log), r) == 6 && pdu[0] == 0x14 &&
	      (pdu[4] << 8 | pdu[5]) >= 5, "FC 14 reads the event counter (at least 5 events)");
	check(exchange(endpoint, fd, unit, read_fifo, sizeof(read_fifo), r) > 4 && pdu[0] == 0x18 &&
	      (pdu[3] << 8 | pdu[4]) == FIFO_MAX, "FC 18 returns the last 31 level samples");

	check(exchange(endpoint, fd, unit, read_status, sizeof(read_status), r) == 12 && pdu[0] == FC_STATUS_BLOCK &&
	      pdu[1] == 1 && pdu[2] == MODE_OFF && (pdu[3] & 1) && (pdu[4] << 8 | pdu[5]) > 400 &&
	      (pdu[8] << 8 | pdu[9]) == 2, "FC 0x41 returns the status block computed from the live values");
	check(exchange(endpoint, fd, unit, read_status_bad, sizeof(read_status_bad), r) == 2 &&
	      is_exception(pdu, FC_STATUS_BLOCK, 3), "FC 0x41 with an unknown block id: exception 03");

	write_mode[4] = MODE_AUTO;
	check(exchange(endpoint, fd, unit, write_mode, sizeof(write_mode), r) == 5, "FC 06 switches back to auto");
	site.text      = text;
	site.text_size = sizeof(text);
	check(elk_device_get_value(st->dev, ELK_HOLDING, HOLD_SITE, &site) == ELK_OK &&
	      strcmp(text, "NORTH-01") == 0, "the host reads the site name with elk_device_get_value");
	check(st->repaired == 2 && st->accepted >= 5,
	      "the callbacks repaired 2 writes and counted the accepted ones");
	close(fd);
	return g_failed ? 1 : 0;
}

/**
 * @brief Vendor function code 0x41, "read station status block": the reply is computed from the live
 *        values when the request arrives, as a vendor PLC would.
 *
 * Request data: one byte, the block id (1). Reply data: block id, mode, flags (bit 0 high, 1 low,
 * 2 running), level in cm (u16), outflow in 0.1 m3/h (u16), repaired and accepted writes (u16 each).
 */
static void
status_block(void* user, elk_device_t* dev, const elk_call_t* call, elk_reply_t* out)
{
	const struct station*	st = user;
	const uint8_t*		data = call->payload.modbus.data;
	size_t			len  = call->payload.modbus.len;
	uint8_t*		reply = out->data;
	double			mode = 0, level = 0, outflow = 0;
	uint16_t		fields[4];
	uint8_t			discrete[3] = { 0 };
	uint16_t		bits[3];

	if (len != 1 ||
	    data[0] != 1 ||
	    out->cap < 11)
	{
		out->kind = ELK_REPLY_EXCEPTION;	/* exception 03: unknown block */
		out->code = 3;
		return;
	}
	mode    = host_number(dev, ELK_HOLDING, HOLD_MODE, mode);
	level   = host_number(dev, ELK_INPUT, IN_LEVEL, level);
	outflow = host_number(dev, ELK_INPUT, IN_OUTFLOW, outflow);
	elk_device_read(dev, ELK_DISCRETE, DISC_HIGH, 3, bits);
	for (int i = 0; i < 3; i++)
		discrete[0] |= (uint8_t)((bits[i] ? 1 : 0) << i);
	fields[0] = (uint16_t)(level * 100.0 + 0.5);
	fields[1] = (uint16_t)(outflow * 10.0 + 0.5);
	fields[2] = (uint16_t)st->repaired;
	fields[3] = (uint16_t)st->accepted;
	reply[0] = 1;
	reply[1] = (uint8_t)mode;
	reply[2] = discrete[0];
	for (int i = 0; i < 4; i++)
	{
		reply[3 + 2 * i] = (uint8_t)(fields[i] >> 8);
		reply[4 + 2 * i] = (uint8_t)fields[i];
	}
	out->len = 11;
}

static void
print_metrics(const elk_endpoint_t* endpoint)
{
	static char	text[32768];
	char*		line;

	if (elk_endpoint_metrics(endpoint, text, sizeof(text)) == 0)
		return;
	puts("metrics:");
	for (line = strtok(text, "\n"); line; line = strtok(NULL, "\n"))
		if (strncmp(line, "elk_requests_total", sizeof "elk_requests_total" - 1) == 0 ||
		    strncmp(line, "elk_device_exceptions_total", sizeof "elk_device_exceptions_total" - 1) == 0 ||
		    strncmp(line, "elk_connections_total", sizeof "elk_connections_total" - 1) == 0)
			printf("  %s\n", line);
}

static void
usage(void)
{
	puts("usage: pump_station [--self-test] [--config FILE] [--unit N] [--port N] [--http PORT]\n"
	     "                    [--speed X] [--seconds N] [--verbose]");
}

int
main(int argc, char** argv)
{
	struct station		st = { 0 };
	elk_t*		ctx = NULL;
	elk_endpoint_t*	endpoint = NULL;
	elk_endpoint_options_t	options = elk_endpoint_options_defaults();
	const char*		config = NULL;
	bool			test = false;
	uint8_t			unit = 1;
	uint16_t		http_port = 0;
	double			speed = 10, limit = 0;
	int			result = 1;

	for (int i = 1; i < argc; i++)
	{
		bool more = i + 1 < argc;

		if (strcmp(argv[i], "--self-test") == 0)
			test = true;
		else if (strcmp(argv[i], "--verbose") == 0)
			elk_set_log_level(ELK_LOG_DEBUG);
		else if (strcmp(argv[i], "--config") == 0 && more)
			config = argv[++i];
		else if (strcmp(argv[i], "--unit") == 0 && more)
			unit = (uint8_t)atoi(argv[++i]);
		else if (strcmp(argv[i], "--port") == 0 && more)
			options.port = (uint16_t)atoi(argv[++i]);
		else if (strcmp(argv[i], "--http") == 0 && more)
			http_port = (uint16_t)atoi(argv[++i]);
		else if (strcmp(argv[i], "--speed") == 0 && more)
			speed = atof(argv[++i]);
		else if (strcmp(argv[i], "--seconds") == 0 && more)
			limit = atof(argv[++i]);
		else
		{
			usage();
			return 2;
		}
	}
	if (elk_create(&ctx) != ELK_OK)
	{
		fprintf(stderr, "%s\n", elk_last_error(NULL));
		return 1;
	}
	setvbuf(stdout, NULL, _IOLBF, 0);
	elk_set_log_sink(log_sink, NULL);
	elk_stop_on_signals(&g_server);
	printf("elk %s pump station\n", elk_version());

	if (config)
	{
		elk_endpoint_options_t from_config;

		if (elk_load_config(ctx, config) != ELK_OK)
		{
			fprintf(stderr, "config %s: %s\n", config, elk_last_error(ctx));
			goto done;
		}
		printf("loaded %s: %zu device(s)\n", config, elk_device_count(ctx));
		if (elk_config_endpoint_options(ctx, &from_config) == ELK_OK)
		{
			uint16_t port = options.port;

			options = from_config;
			if (port)
				options.port = port;
		}
	}
	if (build_device(ctx, &st, unit) != ELK_OK)
	{
		fprintf(stderr, "device: %s\n", elk_last_error(ctx));
		goto done;
	}
	/* The endpoint id is required: a loaded config names its endpoint and only devices that list
	 * that id are served; without a config the endpoint falls back to "pump-station". */
	if (!options.id || !options.id[0])
		options.id = "pump-station";
	if (elk_device_add_endpoint(st.dev, options.id) != ELK_OK)
	{
		fprintf(stderr, "device: %s\n", elk_last_error(ctx));
		goto done;
	}
	{
		elk_device_info_t info;

		elk_device_info(st.dev, &info);
		printf("device \"%s\", unit %u: %u holding, %u input, %u coil, %u discrete points\n", info.name,
		       info.unit_id, info.point_count[ELK_HOLDING], info.point_count[ELK_INPUT],
		       info.point_count[ELK_COIL], info.point_count[ELK_DISCRETE]);
	}
	/* Per-point callbacks: the on-write side reacts to client writes (and repairs bad values),
	 * the on-read side refreshes the motor current just before it is served. */
	if (elk_point_on_read(st.dev, ELK_INPUT, IN_CURRENT, on_current_read, &st) != ELK_OK ||
	    elk_point_on_write(st.dev, ELK_HOLDING, HOLD_SETPOINT, on_setpoint_write, &st) != ELK_OK ||
	    elk_point_on_write(st.dev, ELK_HOLDING, HOLD_MODE, on_mode_write, &st) != ELK_OK ||
	    elk_point_on_write(st.dev, ELK_COIL, COIL_RUN, on_run_write, &st) != ELK_OK)
	{
		fprintf(stderr, "callbacks: %s\n", elk_last_error(ctx));
		goto done;
	}
	if (elk_device_add_function(st.dev, &(elk_function_t){ .name = "status-block", .id.modbus = FC_STATUS_BLOCK,
						       .fn = status_block, .user = &st }) != ELK_OK)
	{
		fprintf(stderr, "cannot define function code 0x%02X\n", FC_STATUS_BLOCK);
		goto done;
	}

	if (test)
	{
		options.transport = ELK_TRANSPORT_TCP;
		options.address = "127.0.0.1";
		options.port = free_port();
		http_port = 0;
	}
	if (http_port)
	{
		options.http_address = "127.0.0.1";
		options.http_port = http_port;
		options.http_ui = true;
	}
	if (elk_endpoint_check(ctx, &options) != ELK_OK)
	{
		fprintf(stderr, "options: %s\n", elk_last_error(ctx));
		goto done;
	}
	if (elk_endpoint_create(ctx, &options, &endpoint) != ELK_OK)
	{
		fprintf(stderr, "server: %s\n", elk_last_error(ctx));
		goto done;
	}
	g_server = endpoint;
	printf("serving %zu device(s) on %s:%u%s\n", elk_device_count(ctx),
	       options.address ? options.address : "127.0.0.1", options.port,
	       http_port ? ", web UI on the HTTP port" : "");

	if (test)
	{
		result = self_test(endpoint, &options, &st, unit);
		if (config)
			check(probe_self(endpoint, &options, 2), "the config's device (unit 2) is served too");
		printf("self-test: %s\n", g_failed ? "FAILED" : "all checks passed");
		result = g_failed ? 1 : 0;
	}
	else
	{
		double start = now_s(), last = start, report = start;

		if (probe_self(endpoint, &options, unit))
			puts("self-check: elk_probe answered");
		else
			fprintf(stderr, "self-check probe failed\n");
		puts("press Ctrl-C to stop");
		/* The host owns the loop: serve for up to 100 ms, then advance the process. */
		while (elk_endpoint_step(endpoint, 100) == ELK_STEP_CONTINUE)
		{
			double t = now_s();

			simulate(&st, (t - last) * speed);
			last = t;
			if (t - report >= 2)
			{
				report = t;
				printf("level %.2f m, pump %s, events %u, client writes %u ok / %u repaired\n", st.level,
				       st.pump ? "ON" : "off", st.events, st.accepted, st.repaired);
			}
			if (limit > 0 && t - start >= limit)
				break;
		}
		puts("stopping");
		result = 0;
	}
	print_metrics(endpoint);
	if (g_warnings)
		printf("%u warning(s) logged\n", g_warnings);

done:
	g_server = NULL;
	elk_remove_endpoint(endpoint);
	elk_destroy(ctx);
	return result;
}
