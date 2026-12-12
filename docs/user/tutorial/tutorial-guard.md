# Step 4: Guard clients and keep records

> **Summary:** Make the station refuse what the real PLC would refuse, keep an event log and an alarm history that clients can read, and answer a vendor function code, with hooks in C and Python and with point actions in a config, and say plainly where a config cannot do it.

The real controller does not accept every write, and it keeps records a data logger reads. In C and
Python, two kinds of *hooks*, functions of your program that elk calls on a Modbus client request, do
this:

- The *access hook* runs before a client request touches the device. It returns 0 to let the request through, or a Modbus exception code to refuse it. A refused write changes nothing.
- The *written hook* runs after a client write was accepted and stored.

Hooks see only what a Modbus client does. Your own `set_value` and `write` calls (step 3) never call them,
so a hook can change the device without calling itself again.

A config has no hooks, because it holds no code of yours. What it has instead is
[point actions](../config/actions/index.md): statements attached to a point with `on-read` and `on-write`
that run when a client reads or writes it. They cover part of what the hooks do here, and the page says
where they stop:

| | Hooks (C, Python) | Actions (config) |
|---|---|---|
| Refuse a write with an exception code of your choice | yes, the access hook | no: an action runs after the write was stored and can only put another value back |
| React after an accepted write | yes, the written hook | yes, `on-write` |
| Write other points | yes | yes, with `set!` |
| Write file records and FIFO queues | yes | no: statements reach points and variables only |
| Plain refusal of every write | no need | a mapped point without `writable`, exception 02 |

`file` and `fifo` data (step 1) and `function` (below) are config forms too.

## Refuse writes and record them

The station of this step has two rules and two records:

- A write of the mode (holding 2) with a value above 2 is refused with exception 03 (illegal data value).
- After an accepted write of the mode, the event log (file 1) holds the number of mode changes in record 0 and the latest mode in record 1, and the alarm history (FIFO 0) holds the last modes, up to 31 of them.

The programs below load `station.scm` of step 1 and then play both the station and a client that tries it.
For the C route the client is a second program, `try_guard.c`. The config route cannot do the first rule
and the two records as they are written (see the table above), so its station, `guard.scm`, does the
closest thing with an action: it puts a mode that does not exist back to the last good one, and it keeps
the number of accepted mode changes and the latest mode in two more input registers, 30 and 31, in place
of the file and the FIFO.

```scheme
; guard.scm - the pump station of step 1, with the mode guarded by an action.

(endpoint "tcp" (transport tcp) (port 1502))

(device "pump-station"
  (id (modbus 1))

  ; The mode: after every client write, a value that is not 0, 1 or 2 is put back to the last
  ; good mode, and every accepted write is counted in input 30 and recorded in input 31.
  (point "holding-1" (id (modbus (holding 2))) readable writable (type u16) (static 1)
    (on-write
      (var last 1)
      (var bad #f)
      (set! bad (> self 2))
      (when bad
        (set! self last))
      (unless bad
        (set! last self)
        (set! (input 30) (+ (input 30) 1))
        (set! (input 31) self))))

  (point "holding-2" (id (modbus (holding 0))) readable writable (type float32) (static 2.5))      ; level setpoint in metres
  (point "holding-3" (id (modbus (holding 10))) readable (type string) (length 8) (static "NORTH-01"))  ; site name
  (point "coil-1" (id (modbus (coil 0))) readable writable)
  (point "discrete-1" (id (modbus (discrete 0))) readable)
  (point "discrete-2" (id (modbus (discrete 1))) readable)
  (point "discrete-3" (id (modbus (discrete 2))) readable)
  (point "input-1" (id (modbus (input 0))) readable (type float32) (static 2.5))
  (point "input-2" (id (modbus (input 2))) readable (type float32) (static 40))
  (point "input-3" (id (modbus (input 4))) readable (type u16) (static 0))
  (point "input-4" (id (modbus (input 10))) readable (type u32) (static 0))

  ; The mode changes of the actions: how many were accepted, and the latest mode.
  (point "input-5" (id (modbus (input 30))) readable (type u16) (static 0))
  (point "input-6" (id (modbus (input 31))) readable (type u16) (static 1)))
```

```c
/* guard.c - serve the pump station and guard what clients write to it. */
#include <stdio.h>
#include <string.h>
#include "elk.h"

/* The last modes a client wrote, kept by the program and handed to the hook as `user`. */
struct mode_history
{
	uint16_t modes[31]; /* oldest first; a FIFO holds at most 31 values */
	size_t count;       /* how many of them are used */
};

/* Runs before every write a Modbus client makes to the device. Return 0 to let the request
 * through, or a Modbus exception code to refuse it (nothing is written then). */
static uint8_t
check_write(void* user, elk_device_t* dev, const elk_access_t* access)
{
	(void)user;
	(void)dev;

	/* Only writes to the holding registers are checked. */
	if (access->kind != ELK_ACCESS_WRITE
	    || access->target != ELK_TARGET_TABLE
	    || access->space != ELK_HOLDING)
		return 0;

	/* Does the write cover holding register 2, the mode? `values` are the registers about to be
	 * stored, starting at access->address. */
	if (access->address <= 2 && access->address + access->count > 2)
	{
		uint16_t mode = access->values[2 - access->address];

		if (mode > 2)
			return 3; /* exception 03, illegal data value: the modes are 0, 1 and 2 */
	}
	return 0;
}

/* Runs after a client write was accepted and stored. */
static void
record_mode_change(void* user, elk_device_t* dev, const elk_access_t* access)
{
	struct mode_history* history = user;

	/* Only a write that covers holding register 2, the mode, is recorded. */
	if (access->target != ELK_TARGET_TABLE
	    || access->space != ELK_HOLDING
	    || access->address > 2
	    || access->address + access->count <= 2)
		return;

	uint16_t mode = access->values[2 - access->address];

	/* Event log, file 1: record 0 counts the changes, record 1 is the latest mode. */
	uint16_t event_log[2] = { 0, 0 };

	elk_device_read_file_records(dev, 1, 0, 2, event_log);
	event_log[0] += 1;
	event_log[1] = mode;
	elk_device_write_file_records(dev, 1, 0, 2, event_log);

	/* Alarm history, FIFO 0: the last 31 modes, oldest first. */
	if (history->count == 31)
	{
		memmove(history->modes, history->modes + 1, 30 * sizeof history->modes[0]);
		history->count = 30;
	}
	history->modes[history->count] = mode;
	history->count += 1;
	elk_device_set_fifo(dev, 0, (uint16_t)history->count, history->modes);
}

int
main(void)
{
	elk_t* ctx = NULL;
	elk_endpoint_t* server = NULL;
	struct mode_history history = { .count = 0 };

	if (elk_create(&ctx) != ELK_OK)
	{
		fprintf(stderr, "error: %s\n", elk_last_error(NULL));
		return 1;
	}
	if (elk_load_config(ctx, "station.scm") != ELK_OK)
	{
		fprintf(stderr, "error: %s\n", elk_last_error(ctx));
		return 1;
	}

	elk_device_t* dev = elk_find_device(ctx, 1); /* the device with unit id 1 */

	if (elk_device_set_access_hook(dev, check_write, NULL) != ELK_OK
	    || elk_device_set_written_hook(dev, record_mode_change, &history) != ELK_OK)
	{
		fprintf(stderr, "error: %s\n", elk_last_error(ctx));
		return 1;
	}

	elk_endpoint_options_t options = elk_endpoint_options_defaults();

	if (elk_endpoint_create(ctx, &options, &server) != ELK_OK)
	{
		fprintf(stderr, "error: %s\n", elk_last_error(ctx));
		return 1;
	}

	while (elk_endpoint_step(server, 100) == ELK_STEP_CONTINUE)
	{
	}

	elk_destroy(ctx);
	return 0;
}
```

```python
# guard.py - serve the pump station, guard what clients write to it, then try it as a client.
import elk

with elk.Context() as ctx:
    ctx.load_config("station.scm")
    dev = ctx.find_device(1)  # the device with unit id 1
    history = []              # the last modes a client wrote, oldest first

    def check_write(access):
        """Runs before every write a Modbus client makes. Return None to let it through, or a
        Modbus exception code to refuse it (nothing is written then)."""
        # Only writes to the holding registers are checked.
        if access.kind != elk.AccessKind.WRITE or access.space != elk.Space.HOLDING:
            return None
        # Does the write cover holding register 2, the mode? access.values are the registers
        # about to be stored, starting at access.address.
        if access.address <= 2 < access.address + access.count:
            mode = access.values[2 - access.address]
            if mode > 2:
                return 3  # exception 03, illegal data value: the modes are 0, 1 and 2
        return None

    def record_mode_change(access):
        """Runs after a client write was accepted and stored."""
        # Only a write that covers holding register 2, the mode, is recorded.
        if access.space != elk.Space.HOLDING or not access.address <= 2 < access.address + access.count:
            return
        mode = access.values[2 - access.address]

        # Event log, file 1: record 0 counts the changes, record 1 is the latest mode.
        changes = dev.read_file_records(1, 0, 1)[0] + 1
        dev.write_file_records(1, 0, [changes, mode])

        # Alarm history, FIFO 0: the last 31 modes, oldest first.
        history.append(mode)
        dev.set_fifo(0, history[-31:])

    dev.set_access_hook(check_write)
    dev.set_written_hook(record_mode_change)

    with ctx.serve(elk.EndpointOptions(port=1502)).start():
        with elk.Client(port=1502, unit=1) as plc:
            # A mode that does not exist is refused with exception 03 ...
            try:
                plc.write_register(2, 7)
            except elk.ModbusException as exc:
                print("mode 7 refused: exception", exc.code)

            # ... and a valid one is accepted, then recorded.
            plc.write_register(2, 2)
            plc.write_register(2, 1)

            # File 1, records 0 and 1: (file, first record, number of records).
            print("event log:", plc.read_file_records([(1, 0, 2)])[0])
            print("alarm history:", plc.read_fifo(0))
```

- **Scheme / Bash.** `on-write` is the [action](../config/actions/on-write.md) that runs after a client write was stored. `self` is the value just written; `(var ...)` items are the action's own variables, which keep their value between runs (here `last`, the last good mode). The action stores the check in `bad` first, because putting the value back changes `self`. The counter and the latest mode are other points, written with `set!`. A write of 7 is answered like any accepted write, and the mode reads back as the last good one. The `var` that an action keeps between runs is, in a hook, a variable of your program (here `history`).
- **Hook arguments.** The access passed to a hook is a @ref elk_access_t "elk_access_t" (Python \ref elk::core::Access "Access"): the `kind` (read or write), the `target` (a table, a file record, a FIFO), the table `space`, the first `address`, the `count` and, for a write, the `values` that are about to be stored, starting at that address. A write of several registers can cover the mode register without starting there, which is why the hooks compute `2 - address`.
- **C.** @ref elk_device_set_access_hook "elk_device_set_access_hook()" and @ref elk_device_set_written_hook "elk_device_set_written_hook()" take your function and one pointer, `user`, that elk hands back on every call; the program passes its `history` structure that way. The hook returns `uint8_t`: 0 or an exception code.
- **Python.** \ref elk::core::Device::set_access_hook "Device.set_access_hook()" and \ref elk::core::Device::set_written_hook "Device.set_written_hook()" take any function that accepts an `Access`. The access hook returns `None` or an exception code.
- **Host side.** The hooks write the records with @ref elk_device_write_file_records "elk_device_write_file_records()" and @ref elk_device_set_fifo "elk_device_set_fifo()" (Python `write_file_records()` and `set_fifo()`). The host fills the stores; a client only reads them, with function codes 0x14 and 0x18.

A hook runs on the thread that serves, with the context locked, so keep it short. An undefined address, a
read-only point or a point that a machine drives answers exception 02 without calling the hook. More,
including the per-point `on_read`/`on_write` callbacks — which run next to a point's actions but,
unlike the access hook, cannot refuse a request — and the hooks for file records and FIFO reads:
[hooks in C](../library/library-hooks.md) and [hooks in
Python](../python/python-hooks.md).

## Try it

The Python script is its own client and prints:

```text
mode 7 refused: exception 3
event log: [2, 1]
alarm history: [2, 1]
```

For the Scheme route, start `./elk guard.scm` and use the probe tool (no program is needed):

```bash
./tools/modbus_probe.py write-reg 2 7     # not a mode: the action puts the last good one back
./tools/modbus_probe.py holding 2 1       # still mode 1
./tools/modbus_probe.py write-reg 2 2
./tools/modbus_probe.py write-reg 2 1
./tools/modbus_probe.py input 30 2        # accepted changes, latest mode
```

```text
ok
[1]
ok
ok
[2, 1]
```

The write of 7 is answered `ok` and not refused with exception 03: that is the difference from the hooks,
and why a config cannot be a strict guard. Only the two accepted writes are counted.

For the C route, build `guard.c` and `try_guard.c`, start `./guard` in one terminal and run this client in
another:

```c
/* try_guard.c - a Modbus client that tries the rules of guard.c. */
#include <stdio.h>
#include "elk.h"

int
main(void)
{
	elk_client_t* plc = NULL;
	elk_client_options_t options = elk_client_options_defaults(); /* TCP to 127.0.0.1:1502 */

	if (elk_client_open(&options, &plc) != ELK_OK)
	{
		fprintf(stderr, "error: %s\n", elk_last_error(NULL));
		return 1;
	}

	/* A mode that does not exist is refused with exception 03 ... */
	if (elk_client_write_register(plc, 1, 2, 7) != ELK_OK)
		printf("mode 7 refused: exception %u\n", (unsigned)elk_client_last_exception(plc));

	/* ... and a valid one is accepted, then recorded. */
	elk_client_write_register(plc, 1, 2, 2);
	elk_client_write_register(plc, 1, 2, 1);

	/* File 1, records 0 and 1: the event log. */
	uint16_t event_log[2] = { 0, 0 };
	elk_client_file_record_t request = { .file = 1, .record = 0, .length = 2, .values = event_log };

	if (elk_client_read_file_records(plc, 1, &request, 1) != ELK_OK)
	{
		fprintf(stderr, "error: %s\n", elk_client_last_error(plc));
		return 1;
	}
	printf("event log: %u changes, latest mode %u\n", (unsigned)event_log[0], (unsigned)event_log[1]);

	/* FIFO 0: the alarm history. */
	uint16_t history[31];
	size_t history_count = 0;

	if (elk_client_read_fifo(plc, 1, 0, history, 31, &history_count) != ELK_OK)
	{
		fprintf(stderr, "error: %s\n", elk_client_last_error(plc));
		return 1;
	}
	printf("alarm history:");
	for (size_t i = 0; i < history_count; i++)
		printf(" %u", (unsigned)history[i]);
	printf("\n");

	elk_client_close(plc);
	return 0;
}
```

```text
mode 7 refused: exception 3
event log: 2 changes, latest mode 1
alarm history: 2 1
```

The refused write of 7 is not counted: only the two accepted writes (mode 2, then mode 1) are in the log
and in the history. Reading file records and FIFO queues from a client is the same on every route; with
the `modbus_probe.py` tool you can see the refusal (`./tools/modbus_probe.py write-reg 2 7` prints `error:
exception 0x03: illegal data value`).

## A vendor function code

Some devices answer function codes the standard does not define. This station answers 0x41, "read station
status": the request has one data byte, the block number 1, and the reply is the mode followed by 1 if the
pump runs. In a config, `(function ...)` matches the request data against patterns and replies with
fixed bytes, live registers or an echo; C and Python compute the reply in a function.

```scheme
(function "station-status"
  (id (modbus #x41))
  (on (modbus "01") (registers input 0 2))   ; block 1: reply with the two input registers 0 and 1, the level
  (on (modbus "02") (echo)))                 ; block 2: reply with the request data
```

```c
/* Function code 0x41, "read station status": the request data is one byte, the block number 1.
 * The reply is two bytes: the mode, then 1 if the pump runs and 0 if not. */
static void
status_block(void* user, elk_device_t* dev, const elk_call_t* call, elk_reply_t* reply)
{
	(void)user;

	if (call->payload.modbus.len != 1 || call->payload.modbus.data[0] != 1)
	{
		reply->kind = ELK_REPLY_EXCEPTION; /* exception 03: only block 1 exists */
		reply->code = 3;
		return;
	}

	elk_value_t mode = { 0 };
	elk_value_t running = { 0 };

	elk_device_get_value(dev, ELK_HOLDING, 2, &mode);
	elk_device_get_value(dev, ELK_DISCRETE, 2, &running);
	reply->data[0] = (uint8_t)mode.value.as_u16;
	reply->data[1] = running.value.as_bool ? 1 : 0;
	reply->len = 2; /* the default kind, ELK_REPLY_DATA, sends the reply */
}
```

```python
    def status_block(call):
        """Function code 0x41, "read station status": the request data is one byte, the block
        number 1. The reply is two bytes: the mode, then 1 if the pump runs and 0 if not."""
        if call.modbus.data != b"\x01":
            return 3  # exception 03: only block 1 exists
        mode = int(dev.get_value("holding", 2))
        running = int(dev.get_value("discrete", 2))
        return bytes([mode, running])  # bytes are the reply; an int is the exception code to answer

    dev.add_function("status-block", status_block, modbus=0x41)
```

The Scheme form goes inside the `(device ...)` form. The C function goes above `main()` of `guard.c`, and
this call goes into `main()` of `guard.c` after `dev` is found and before the server is created:

```c
	if (elk_device_add_function(dev, &(elk_function_t){ .name = "status-block", .id.modbus = 0x41,
	                                                  .fn = status_block }) != ELK_OK)
	{
		fprintf(stderr, "error: %s\n", elk_last_error(ctx));
		return 1;
	}
```

The Python function and its `add_function()` call go into `guard.py` before `dev.set_access_hook(check_write)`.
The client side is a raw request: in `try_guard.c`, before `elk_client_close(plc)`:

```c
	/* Ask for status block 1 with function code 0x41; the reply is the mode, then the pump. */
	uint8_t block_number[1] = { 1 };
	uint8_t status[2] = { 0, 0 };
	elk_request_t status_request = {
		.unit = 1, .function_code = 0x41,
		.data = block_number, .data_len = 1,
		.reply = status, .reply_cap = sizeof status,
	};

	if (elk_client_request(plc, &status_request) != ELK_OK)
	{
		fprintf(stderr, "error: %s\n", elk_client_last_error(plc));
		return 1;
	}
	printf("status block: mode %u, pump %u\n", (unsigned)status[0], (unsigned)status[1]);
```

and in `guard.py`, after the last `print`:

```python
            # Ask for status block 1 with function code 0x41; the reply is the mode, then the pump.
            reply = plc.request(0x41, b"\x01")
            print("status block:", list(reply))
```

```text
status block: mode 1, pump 0
```

(The Python script prints `status block: [1, 0]`.) The request goes through the same path as any other:
faults, counters and metrics apply. A C callback sets `reply->len` (in Python it returns bytes) to answer, `ELK_REPLY_EXCEPTION`
with a code to refuse (in Python an int), and `ELK_REPLY_NONE` (Python `None`) to stay silent. The rules are in
[functions](../modbus/user-defined-function-codes.md) and
[`function`](../config/device/function.md).

## Watching traffic

Two more hooks exist only in C and Python, and a config has no equivalent for rewriting or dropping
frames: a *frame hook* per server shows every frame the server receives and
sends and lets a test rewrite or drop them, and a *connection hook* tells you when a client connects or
leaves. For plain watching, `elk -v` logs every request ([step 6](tutorial-observe.md)). See [hooks in C](../library/library-hooks.md#watching-and-rewriting-frames) and [hooks in
Python](../python/python-hooks.md#watching-and-rewriting-frames). `elk --decode` and
[`elk_decode_frame()`](../modbus/decoding-frames.md) turn captured bytes into text.

## Next

- [Step 5: Break it on purpose](tutorial-faults.md)
