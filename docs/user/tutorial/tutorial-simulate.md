# Step 3: Make it behave

> **Summary:** Make the station move like a plant: the tank fills, the pump runs in auto or manual mode, the alarms follow the level and the motor current follows the pump, described in the config or computed by your own program.

So far every value is fixed. The *process* behind the tables (water in, water out, a motor drawing
current) is yours to model. All three routes can describe it and let elk compute it, at the moment a
request arrives; nothing runs between requests:

- **Scheme / Bash**: the config file holds the behaviours of the points (sine, lag, noise, clock) and two *machines*, small state machines that own some points.
- **C**: the program adds the same behaviours as points ([`elk_point_t`](../library/library-device.md#behaviours)), and what the machines do is plain C in its server loop: it reads what clients wrote and publishes the measurements with `set_value`.
- **Python**: the same, with `add_point(sine=..., lag=..., noise=...)` and a loop of the script.

Machines are how a config holds logic without code. A program already has code, so it plays the plant
itself; the [hooks and point callbacks](tutorial-guard.md) of step 4 are its way to react at the moment
a request arrives, as machines and actions do.

All routes model the same plant:

- The tank gains 2 cm per second while the pump is stopped and loses 4 cm per second while it runs.
- Mode 0 (off): the pump is stopped. Mode 1 (auto): it starts when the level is more than 0.3 m above the setpoint and stops when the level is more than 0.3 m below it. Mode 2 (manual): it follows the run command coil.
- The high-level alarm is on above 4 m, the low-level alarm below 1 m.
- The motor current is 12 A while the pump runs.

## The model

Save this as `pump-station.scm`. It is the device of step 1 with live values and two *machines*. The C
and Python programs below build the same device in code and run the same process themselves.

```scheme
; pump-station.scm - the pump station of step 1 with live values and a process behind them.

(endpoint "tcp" (transport tcp) (port 1502) (seed 7))

(device "pump-station"
  (id (modbus 1))

  ; Holding registers, coil and discrete inputs: as in step 1.
  (point "holding-1" (id (modbus (holding 0))) readable writable (type float32) (static 2.5))      ; level setpoint in metres
  (point "holding-2" (id (modbus (holding 2))) readable writable (type u16) (static 1))            ; mode: 0 off, 1 auto, 2 manual
  (point "holding-3" (id (modbus (holding 10))) readable (type string) (length 8) (static "NORTH-01"))
  (point "coil-1" (id (modbus (coil 0))) readable writable)                                     ; pump run command (manual mode)
  (point "discrete-1" (id (modbus (discrete 0))) readable)                                 ; high-level alarm, set by the alarms machine
  (point "discrete-2" (id (modbus (discrete 1))) readable)                                 ; low-level alarm, set by the alarms machine
  (point "discrete-3" (id (modbus (discrete 2))) readable)                                 ; pump running, set by the pump machine

  ; Tank level in metres and pump run time in seconds: the pump machine below writes them.
  (point "input-1" (id (modbus (input 0))) readable (type float32) (static 2.5))
  (point "input-2" (id (modbus (input 10))) readable (type u32) (static 0))

  ; Outflow in m3/h: 40 plus or minus 6 over a two-minute period, with some random noise.
  (point "input-3" (id (modbus (input 2))) readable (type float32)
    (sine (offset 40) (amplitude 6) (period-ms 120000))
    (noise (amplitude 0.8) (every-ms 500) (distribution gaussian)))

  ; Motor current in tenths of an ampere: heads for 12.0 A (120) while "pump running" is on
  ; and back to 0 when it is off, closing 63% of the gap every 1.5 seconds.
  (point "input-4" (id (modbus (input 4))) readable (type u16)
    (lag (target (discrete 2)) (tau-ms 1500) (gain 120))
    (noise (amplitude 2) (every-ms 250)))

  ; Wall clock, seconds since 1970.
  (point "input-5" (id (modbus (input 20))) readable (type u32) (clock unix))

  ; The pump. The tank gains 2 cm per second while the pump is stopped and loses 4 cm per
  ; second while it runs. (elapsed-ms) is the time since the machine last ran.
  (machine pump
    (initial stopped)
    (var seconds 0)

    (state stopped
      (on-enter (set! (discrete 2) #f))
      (on-tick (set! (input 0) (min 5 (+ (input 0) (/ (* 0.02 (elapsed-ms)) 1000))))))
    (state running
      (on-enter (set! (discrete 2) #t))
      (on-tick (set! (input 0) (max 0 (- (input 0) (/ (* 0.04 (elapsed-ms)) 1000))))
               (set! seconds (+ seconds (/ (elapsed-ms) 1000)))
               (set! (input 10) seconds)))

    ; Start: auto mode (holding 2 = 1) and the level above setpoint + 0.3 m, or manual mode
    ; (holding 2 = 2) and the run command coil on.
    (transition stopped running
      (when (or (and (= (holding 2) 1) (> (input 0) (+ (holding 0) 0.3)))
                (and (= (holding 2) 2) (coil 0)))))
    ; Stop: mode off, or auto mode and the level below setpoint - 0.3 m, or manual mode and
    ; the run command off.
    (transition running stopped
      (when (or (= (holding 2) 0)
                (and (= (holding 2) 1) (< (input 0) (- (holding 0) 0.3)))
                (and (= (holding 2) 2) (not (coil 0)))))))

  ; The alarms: high above 4 m, low below 1 m.
  (machine alarms
    (initial watching)
    (state watching
      (on-tick (set! (discrete 0) (> (input 0) 4))
               (set! (discrete 1) (< (input 0) 1))))))
```

```c
/* simulate.c - build the pump station with live values and a process behind them, and serve it. */
#include <stdbool.h>
#include <stdio.h>
#include "elk.h"

int
main(void)
{
	elk_t* ctx = NULL;
	elk_device_t* dev = NULL;
	elk_endpoint_t* server = NULL;

	if (elk_create(&ctx) != ELK_OK)
	{
		fprintf(stderr, "error: %s\n", elk_last_error(NULL));
		return 1;
	}
	if (elk_add_device(ctx, &(elk_protocol_ids_t){ .modbus = { .address = 1 } }, "pump-station", &dev) != ELK_OK)
	{
		fprintf(stderr, "error: %s\n", elk_last_error(ctx));
		return 1;
	}

	elk_point_t points[] = {
		/* As in step 1: the points a client writes, and the ones the program drives. */
		{ .id = { .modbus = { .space = ELK_HOLDING, .address = 0 } }, .type = ELK_TYPE_F32, .value.as_f32 = 2.5 },  /* setpoint, m */
		{ .id = { .modbus = { .space = ELK_HOLDING, .address = 2 } }, .type = ELK_TYPE_U16, .value.as_u16 = 1 },    /* mode */
		{ .id = { .modbus = { .space = ELK_HOLDING, .address = 10 } }, .type = ELK_TYPE_STRING, .length = 8,
		  .text = "NORTH-01", .read_only = true },                                         /* site name */
		{ .id = { .modbus = { .space = ELK_COIL, .address = 0 } }, .type = ELK_TYPE_BOOL },                  /* run command */
		{ .id = { .modbus = { .space = ELK_DISCRETE, .address = 0 } }, .type = ELK_TYPE_BOOL },              /* high alarm */
		{ .id = { .modbus = { .space = ELK_DISCRETE, .address = 1 } }, .type = ELK_TYPE_BOOL },              /* low alarm */
		{ .id = { .modbus = { .space = ELK_DISCRETE, .address = 2 } }, .type = ELK_TYPE_BOOL },              /* pump running */
		{ .id = { .modbus = { .space = ELK_INPUT, .address = 0 } }, .type = ELK_TYPE_F32, .value.as_f32 = 2.5 },    /* level, m */
		{ .id = { .modbus = { .space = ELK_INPUT, .address = 10 } }, .type = ELK_TYPE_U32, .value.as_u32 = 0 },     /* run seconds */

		/* Outflow in m3/h: 40 plus or minus 6 over a two-minute period, with some gaussian noise. */
		{ .id = { .modbus = { .space = ELK_INPUT, .address = 2 } }, .type = ELK_TYPE_F32, .kind = ELK_POINT_SINE,
		  .sine = { .offset = 40, .amplitude = 6, .period_ms = 120000 },
		  .noise = { .amplitude = 0.8, .every_ms = 500, .gaussian = true } },

		/* Motor current in tenths of an ampere: heads for 12.0 A (120) while "pump running" is on
		 * and back to 0 when it is off, closing 63% of the gap every 1.5 seconds. */
		{ .id = { .modbus = { .space = ELK_INPUT, .address = 4 } }, .type = ELK_TYPE_U16, .kind = ELK_POINT_LAG,
		  .lag = { .target_is_point = true, .target_space = ELK_DISCRETE, .target_address = 2,
			   .tau_ms = 1500, .gain = 120 },
		  .noise = { .amplitude = 2, .every_ms = 250 } },

		/* Wall clock, seconds since 1970. */
		{ .id = { .modbus = { .space = ELK_INPUT, .address = 20 } }, .type = ELK_TYPE_U32, .kind = ELK_POINT_CLOCK,
		  .clock_field = ELK_CLOCK_UNIX },
	};

	for (size_t i = 0; i < sizeof points / sizeof points[0]; i++)
	{
		if (elk_device_add_point(dev, &points[i]) != ELK_OK)
		{
			fprintf(stderr, "error: %s\n", elk_last_error(ctx));
			return 1;
		}
	}

	/* seed 7 makes the random parts repeat on every run. */
	elk_endpoint_options_t options = elk_endpoint_options_defaults();

	options.seed = 7;
	if (elk_endpoint_create(ctx, &options, &server) != ELK_OK)
	{
		fprintf(stderr, "error: %s\n", elk_last_error(ctx));
		return 1;
	}

	/* The state of the process, kept by the program: what the machines of the config keep. */
	double level = 2.5;      /* tank level in metres */
	bool pump = false;       /* the pump machine: true in its "running" state */
	double run_seconds = 0;  /* its variable `seconds` */
	uint64_t last_ms = elk_now_ms();

	while (elk_endpoint_step(server, 100) == ELK_STEP_CONTINUE)
	{
		/* Seconds since the previous pass of this loop: the (elapsed-ms) of the machines. */
		uint64_t now_ms = elk_now_ms();
		double seconds = (double)(now_ms - last_ms) / 1000.0;

		last_ms = now_ms;

		/* What a client may have written: the setpoint (holding 0), the mode (holding 2)
		 * and the run command (coil 0). The calls below can only fail when no point starts
		 * at the address, and the points are there, so the results are not checked. */
		elk_value_t setpoint = { 0 };	/* a float32: value.as_f32 */
		elk_value_t mode = { 0 };	/* a u16: value.as_u16 */
		elk_value_t run_command = { 0 };	/* a coil: value.as_bool */

		elk_device_get_value(dev, ELK_HOLDING, 0, &setpoint);
		elk_device_get_value(dev, ELK_HOLDING, 2, &mode);
		elk_device_get_value(dev, ELK_COIL, 0, &run_command);

		/* The on-tick of each state: the tank gains 2 cm per second while the pump is stopped
		 * and loses 4 cm per second while it runs. */
		if (pump)
		{
			level -= 0.04 * seconds;
			run_seconds += seconds;
		}
		else
			level += 0.02 * seconds;
		if (level < 0)
			level = 0;
		if (level > 5)
			level = 5;

		/* The transitions. Start: auto mode (1) and the level above setpoint + 0.3 m, or
		 * manual mode (2) and the run command on. Stop: mode off (0), or auto mode and the
		 * level below setpoint - 0.3 m, or manual mode and the run command off. */
		if (!pump &&
		    ((mode.value.as_u16 == 1 && level > setpoint.value.as_f32 + 0.3) ||
		     (mode.value.as_u16 == 2 && run_command.value.as_bool)))
			pump = true;
		else if (pump &&
			 (mode.value.as_u16 == 0 || (mode.value.as_u16 == 1 && level < setpoint.value.as_f32 - 0.3) ||
			  (mode.value.as_u16 == 2 && !run_command.value.as_bool)))
			pump = false;

		/* Publish what the machines set. Clients can read these points but not write them. */
		elk_device_set_value(dev, ELK_INPUT, 0, &ELK_F32(level));          /* level, m */
		elk_device_set_value(dev, ELK_INPUT, 10, &ELK_U32(run_seconds));   /* run time, s */
		elk_device_set_value(dev, ELK_DISCRETE, 2, &ELK_BOOL(pump));        /* pump running */
		elk_device_set_value(dev, ELK_DISCRETE, 0, &ELK_BOOL(level > 4));   /* the alarms machine: high */
		elk_device_set_value(dev, ELK_DISCRETE, 1, &ELK_BOOL(level < 1));   /* and low */
	}

	elk_destroy(ctx);
	return 0;
}
```

```python
# simulate.py - build the pump station with live values and a process behind them, and serve it.
import time
import elk

with elk.Context() as ctx:
    dev = ctx.add_device(1, "pump-station")

    # As in step 1: the points a client writes, and the ones the script drives.
    dev.add_point("holding", 0, "f32", 2.5)   # level setpoint in metres
    dev.add_point("holding", 2, "u16", 1)     # mode: 0 off, 1 auto, 2 manual
    dev.add_point("holding", 10, "string", length=8, text="NORTH-01", read_only=True)
    dev.add_point("coil", 0, "bool", 0)       # pump run command
    dev.add_point("discrete", 0, "bool", 0)   # high-level alarm
    dev.add_point("discrete", 1, "bool", 0)   # low-level alarm
    dev.add_point("discrete", 2, "bool", 0)   # pump running
    dev.add_point("input", 0, "f32", 2.5)     # tank level in metres
    dev.add_point("input", 10, "u32", 0)      # pump run time in seconds

    # Outflow in m3/h: 40 plus or minus 6 over a two-minute period, with some gaussian noise.
    dev.add_point("input", 2, "f32", sine=elk.Sine(40, 6, 120000),
                  noise=elk.Noise(0.8, every_ms=500, distribution="gaussian"))
    # Motor current in tenths of an ampere: heads for 12.0 A (120) while "pump running" is on
    # and back to 0 when it is off, closing 63% of the gap every 1.5 seconds.
    dev.add_point("input", 4, "u16", lag=elk.Lag(("discrete", 2), 1500, gain=120),
                  noise=elk.Noise(2, every_ms=250))
    # Wall clock, seconds since 1970.
    dev.add_point("input", 20, "u32", clock="unix")

    # The state of the process, kept by the script: what the machines of the config keep.
    level = 2.5               # tank level in metres
    pump = False              # the pump machine: True in its "running" state
    run_seconds = 0.0         # its variable `seconds`
    last = time.monotonic()
    shown = last

    try:
        # seed 7 makes the random parts repeat on every run.
        with ctx.serve(elk.EndpointOptions(port=1502, seed=7)).start():  # serves on a background thread
            while True:
                time.sleep(0.1)
                now = time.monotonic()
                seconds = now - last   # the (elapsed-ms) of the machines, in seconds
                last = now

                # What a client may have written: the setpoint (holding 0), the mode (holding 2)
                # and the run command (coil 0).
                setpoint = dev.get_value("holding", 0)
                mode = dev.get_value("holding", 2)
                run_command = dev.get_value("coil", 0)

                # The on-tick of each state: the tank gains 2 cm per second while the pump is
                # stopped and loses 4 cm per second while it runs.
                if pump:
                    level -= 0.04 * seconds
                    run_seconds += seconds
                else:
                    level += 0.02 * seconds
                level = min(max(level, 0.0), 5.0)

                # The transitions. Start: auto mode (1) and the level above setpoint + 0.3 m, or
                # manual mode (2) and the run command on. Stop: mode off (0), or auto mode and the
                # level below setpoint - 0.3 m, or manual mode and the run command off.
                if not pump and ((mode == 1 and level > setpoint + 0.3) or (mode == 2 and run_command)):
                    pump = True
                elif pump and (mode == 0 or (mode == 1 and level < setpoint - 0.3)
                               or (mode == 2 and not run_command)):
                    pump = False

                # Publish what the machines set. Clients can read these points but not write them.
                dev.set_value("input", 0, level)           # level, m
                dev.set_value("input", 10, run_seconds)    # run time, s
                dev.set_value("discrete", 2, pump)         # pump running
                dev.set_value("discrete", 0, level > 4)    # the alarms machine: high
                dev.set_value("discrete", 1, level < 1)    # and low

                if now - shown >= 1:   # show the tank once a second
                    shown = now
                    print(f"level {level:.2f} m, pump {'running' if pump else 'stopped'}")
    except KeyboardInterrupt:
        pass                  # Ctrl-C ends the script; the with blocks have closed everything
```

- **Scheme / Bash.** `sine` and `noise` make the outflow wander around 40 m3/h, and `lag` makes the motor current follow the "pump running" bit like a real motor ([`sine`](../config/behaviours/sine.md), [`noise`](../config/behaviours/noise.md), [`lag`](../config/behaviours/lag.md), [`clock`](../config/behaviours/clock.md)). `(seed 7)` makes the random parts repeat on every run ([`seed`](../config/endpoint/seed.md)). The `pump` machine is the control logic: its `transition` lines read the mode, the setpoint and the coil that a client can write, and `elapsed-ms` is the time since the machine last ran, so the result does not depend on how often a client polls. See [machines](../config/machines/index.md) and [expressions](../config/machines/expressions.md).
- **C.** The behaviours are fields of the point: `.kind = ELK_POINT_SINE` with `.sine`, `.kind = ELK_POINT_LAG` with `.lag` (here following the discrete input 2, the "pump running" bit), and `.noise`, which also works on a static, ramp or lag point. A lag with no `gain` set has gain 1; here `.gain = 120` turns the bit into tenths of an ampere. `options.seed` is the `(seed 7)` of the config. The machines become the loop around @ref elk_endpoint_step "elk_endpoint_step()": the program keeps their state in its own variables, reads what a client may have written with @ref elk_device_get_value "elk_device_get_value()", and publishes what the machines would set with @ref elk_device_set_value "elk_device_set_value()". Both take the table and the first address of the point.
- **Python.** The same, with the `Sine`, `Lag` and `Noise` classes (dicts work too), \ref elk::core::Device::get_value "Device.get_value()" and \ref elk::core::Device::set_value "Device.set_value()". The server runs on its own thread, and the loop of the script is the plant. `Ctrl-C` ends the script.

If you load `pump-station.scm` with `elk_load_config()` / `Context.load_config()` in a C or Python
program instead, you get the same station from the file, machines included: use whichever you prefer.
The loop works the same on a device loaded from a file without machines, such as `station.scm` of step 1.
A machine runs at the moment a request arrives; a program that wants exactly that does its computing in
an [access hook](../library/library-device.md#machines-and-actions-in-code) instead of its loop.

## Watch it run

Start the server of your route: `./elk pump-station.scm`, `./simulate` (build `simulate.c` as in the
[start page](tutorial-start.md#before-you-start)) or `PYTHONPATH=python python3 simulate.py`. Then watch
the tank level from a second terminal. `--watch 1` repeats the read every second:

```bash
./tools/modbus_probe.py --watch 1 input 0 2 --as float32
```

```text
[2.5212600231170654]
[2.5412800312042236]
[2.5612800121307373]
[2.581279993057251]
```

The level climbs 0.02 m per second. In auto mode it passes 2.8 m, the setpoint plus 0.3 m, after about 15
seconds: the pump starts and the level falls 0.04 m per second until it reaches 2.2 m, where the pump stops
and the level climbs again. The other values:

```bash
./tools/modbus_probe.py discrete 0 3                 # high alarm, low alarm, pump running
./tools/modbus_probe.py input 2 2 --as float32       # outflow, m3/h
./tools/modbus_probe.py input 20 2 --as u32          # wall clock
```

The outflow wanders around 40 and the wall clock counts seconds since 1970. (This step leaves out the
inlet temperature ramp, the event log and the FIFO of step 1.)

## Start the pump by hand

Switch to manual mode (mode 2) and set the run command coil. The pump starts and the motor current climbs
towards 12 A, which is 120 in tenths of an ampere:

```bash
./tools/modbus_probe.py write-reg 2 2        # mode 2 = manual
./tools/modbus_probe.py write-coil 0 on      # run command
./tools/modbus_probe.py discrete 2 1         # pump running
./tools/modbus_probe.py --watch 1 input 4 1  # motor current, 0.1 A
```

```text
ok
ok
[1]
[0]
[58]
[86]
[102]
[112]
[117]
```

The two `ok` are the writes and `[1]` is "pump running". The motor current follows the pump with the `lag`,
over a few seconds.

Writes a real device would refuse are refused here too: a write to the read-only site name, to an address
with no point, or to the tank level, which the machine (or the host program) owns, answers `error:
exception 0x02: illegal data address`. Writing a point that moves by itself with a ramp, sine or clock
freezes it at the written value, which is how a test changes a sensor ([client
writes](../config/behaviours/client-writes.md)).

## Who owns a point

A point that a machine or the host program writes belongs to it, and a client write to it fails with
exception 02: the simulation stays in control. In C and Python this is the difference between the two ways
to change a value from the host:

| | `set_value` | `write` |
|---|---|---|
| Address | first address of a point, a decoded number | raw registers |
| Works on read-only points, inputs, discrete inputs | yes | yes |
| Afterwards a client write to the point | refused with exception 02 | allowed as before |
| A ramp | stops | becomes static |

Use `set_value` (@ref elk_device_set_value "elk_device_set_value()", \ref elk::core::Device::set_value "Device.set_value()") for what a sensor would
measure, and `write` (@ref elk_device_write "elk_device_write()", \ref elk::core::Device::write "Device.write()") when the host should act like a client. Details: [the host
side in C](../library/library-simulate.md) and [in Python](../python/python-simulate.md).

A config can also run statements when a client reads or writes a point, for example a counter that
increases at every read: [point actions](../config/actions/index.md). Step 4 shows them next to the
hooks and point callbacks that do the same in C and Python.

## Next

- [Step 4: Guard clients and keep records](tutorial-guard.md)
