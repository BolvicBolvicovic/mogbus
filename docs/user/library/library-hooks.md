# Hooks in C

Refresh a value just before a client reads it, vet client writes, react after accepted writes, log events in file records, serve a FIFO that is refreshed just before a client reads it, answer a vendor function code, and watch or rewrite frames.

## Per-point callbacks

A *point callback* (@ref elk_point_fn "elk_point_fn") runs on the Modbus client path of one point: the embedded counterpart of subclassing a datastore. `on_read` runs when a Modbus client reads the point, before the table value is served, so the client receives what the callback stored — like an `(on-read ...)` [action](../config/actions/on-read.md) of a config. `on_write` runs after a client write that touches the point was applied, before the response is sent — the counterpart of pymodbus `setValues`, so a host can react to a write (a mode change, a command register) instead of polling for it.

The callback gets the `user` pointer, the device and a @ref elk_access_t "elk_access_t" describing the request: `kind` is `ELK_ACCESS_READ` before the table value is served or `ELK_ACCESS_WRITE` after the write was applied (`values` then holds the registers that were stored, bits as 0 or 1; NULL for reads), and `space`, the first `address`, the `count` and the `function_code` describe the request range, with `target` always `ELK_TARGET_TABLE`. The range may extend past the point: a write of ten registers around the point calls the callback once, for the point.

Declare the callback with the point (the @ref elk_point_t "elk_point_t" fields `on_read` and `on_write`, with the `user` pointers `on_read_user` and `on_write_user`), or set and replace it later with @ref elk_point_on_read "elk_point_on_read()" and @ref elk_point_on_write "elk_point_on_write()" (NULL removes it). The callback is not part of a config and does not survive @ref elk_destroy "elk_destroy()".

In the tutorial program, `main()` installs its functions on the station's points, passing the address of its `struct station` (see [step 1](../tutorial/tutorial-device.md)) as the `user` pointer, which the library hands back on every call:

```c
elk_point_on_read(st.dev, ELK_INPUT, IN_CURRENT, on_current_read, &st);
elk_point_on_write(st.dev, ELK_HOLDING, HOLD_SETPOINT, on_setpoint_write, &st);
elk_point_on_write(st.dev, ELK_HOLDING, HOLD_MODE, on_mode_write, &st);
elk_point_on_write(st.dev, ELK_COIL, COIL_RUN, on_run_write, &st);
```

Each point has its own callback, so the program does not switch on addresses inside one function. The real controller does not accept every setpoint, but a callback cannot refuse a write — the write is applied before the callback runs, and only a device-wide access hook ([below](#the-device-wide-access-hook)) can end a request, before the point side runs — so the station repairs instead: the on-write callback of the setpoint puts the last good value back when the client wrote something out of range, and logs the accepted changes in the event log (below) instead of polling the register every tick:

```c
static void
on_setpoint_write(void* user, elk_device_t* dev, const elk_access_t* a)
{
	struct station*	st = user;
	uint32_t	end = a->address + a->count;
	uint16_t	regs[2];

	if (a->address <= HOLD_SETPOINT && end > HOLD_SETPOINT + 1)
	{
		double	sp = float_of(a->values + (HOLD_SETPOINT - a->address));

		if (sp >= 0.5 && sp <= 4.5)
		{
			st->setpoint = sp;
			st->accepted++;
			log_event(st, EVT_SETPOINT | (uint16_t)(sp * 10));
			return;
		}
	}
	st->repaired++;
	regs_of(st->setpoint, regs);
	elk_device_write(dev, ELK_HOLDING, HOLD_SETPOINT, 2, regs);	/* put the good value back */
}
```

The on-read callback of the motor current refreshes the value at request time, so the client always reads the current of the running pump, however slow the host loop is:

```c
static void
on_current_read(void* user, elk_device_t* dev, const elk_access_t* a)
{
	struct station*	st = user;

	(void)a;
	elk_device_set_value(dev, ELK_INPUT, IN_CURRENT, &ELK_U16(st->pump ? 85 : 0));
}
```

In the self-test, an out-of-range setpoint is put back and an accepted one advances the event counter:

```text
  ok   FC 16 setpoint 9.0 m is accepted: nothing refuses a write
  ok   the on-write callback put the last good setpoint back
  ok   the repaired write logged no setpoint event
  ok   the on-write callback logged the setpoint event
```

## Where a callback runs

- Reads (FC 01, 02, 03, 04, the read half of FC 0x17 (decimal 23, Read/Write Multiple Registers) and the `registers` action of [user-defined function codes](../modbus/user-defined-function-codes.md)): after the range is known to be defined and before the table is read, so the client receives what the callback stored.
- Writes (FC 05, 06, 0F, 10, 16 and the write half of FC 0x17): after the write was applied, before the response is sent. FC 16 reports the masked result that was stored. FC 0x17 runs the write side first — `on_write` of the written range — and then the read side, so what `on_write` repaired is what the read half serves.
- The callback runs next to the point's config actions, in address order: for every point the request touches, first its callback, then its `(on-read ...)`/`(on-write ...)` [actions](../config/actions/index.md); a request that spans several points walks them in address order. A device-wide access hook ([below](#the-device-wide-access-hook)) may have ended the request before the point side ran; from there on, only a failing config action still fails the request (exception 04, after it ran).
- An undefined address, a read-only point or a machine-driven point answers exception 02 without calling anything. That is why the example's read-only site name needs no callback.
- A callback cannot end the request or answer an exception: a device-wide access hook ([below](#the-device-wide-access-hook)) may veto the whole request before the point side runs, and only a failing config action still fails the request with exception 04 (after it ran). The write stays applied whatever the callback does — which is why the example repairs a bad value with a host write, itself a host call that runs no callback.
- Host calls never run callbacks: `elk_device_read()`, `elk_device_write()`, `elk_device_set_value()`, `elk_device_get_value()`, the HTTP control API and machines see the stored values, so a callback may call them without triggering itself. A request answered with an exception never runs `on_write`.
- Built-in faults only alter the response, so `on_write` also runs when the response is then dropped, delayed or corrupted, and a `restart` fault resets the device after the response is built, so the callback has already run. With `broadcast-execute` on, the callback runs once per device.
- File records (FC 14, 15), FIFO queues (FC 18) and CANopen objects (FC 2B/0D) have no callbacks: the host fills and reads them with `elk_device_*` calls.

The callback runs on the thread that steps the endpoint, so it may call the other `elk_device_*` functions on the same device (the example calls `set_value`, `write` and the file-record writes), but it must not block: no other client is served meanwhile. The pointers in the access are valid only during the call.

## The device-wide access hook

A *device-wide access hook* (@ref elk_access_fn "elk_access_fn") runs on the Modbus client path of one device, before the point side of the request. It is the other half of subclassing a datastore: where a point callback only sees one point after the fact, the access hook sees every request to the device before it is served — and it may veto it. Install it with @ref elk_device_set_access_hook "elk_device_set_access_hook()" (NULL removes it; a device has one hook and a new one replaces it). The tutorial program corrects bad writes instead of refusing them (above); a program that refuses them instead installs a hook like this one:

```c
static uint8_t
on_access(void* user, elk_device_t* dev, const elk_access_t* a)
{
	if (a->kind == ELK_ACCESS_WRITE && a->space == ELK_HOLDING
	    && a->address <= HOLD_MODE && a->address + a->count > HOLD_MODE
	    && a->values[HOLD_MODE - a->address] > 2)
		return 3; /* exception 03, illegal data value: the write is not made */
	return 0;
}

elk_device_set_access_hook(st.dev, on_access, &st);
```

The hook gets the `user` pointer, the device and a @ref elk_access_t "elk_access_t" describing the request: `kind` (read or write), the `target`, the `function_code` and the fields the target uses. For the four tables those are `space`, the first `address`, the `count` of registers or bits and, for writes, the raw `values` about to be stored (bits as 0 or 1; NULL for reads). Return 0 to let the request go on, or a Modbus exception code to answer instead. A vetoed write changes nothing, so [writes stay all-or-nothing](../modbus/writes.md).

Ordering with the point side: the hook runs first. A vetoed request never reaches the points — no `on_read`/`on_write` callback and no `(on-read ...)`/`(on-write ...)` action runs, and a vetoed write is never applied, so it is never reported to an `on_write` callback either. A request the hook lets through continues to the point side described above: on a read, the points' `on_read` callbacks and `(on-read ...)` actions run before the value is served; on a write, the write is applied and then the points' `on_write` callbacks and `(on-write ...)` actions run. A hook cannot act *after* a write — for that, see the post-write hook below or the per-point `on_write` callback above.

## Where the access hook runs

- Reads (FC 01, 02, 03, 04, the read half of FC 17 and the `registers` action of [user-defined function codes](../modbus/user-defined-function-codes.md)): after the range is known to be defined and before the table is read, so the client receives what the hook stored.
- Writes (FC 05, 06, 0F, 10, 16 and the write half of FC 17): after the range is known to be defined and writable, before anything is stored. FC 16 reports the masked result that would be stored. FC 17 runs the write hook first, then (once the write is applied) the read hook; an exception from the read hook leaves the write applied.
- An undefined address, a read-only point or a machine-driven point answers exception 02 without calling the hook.
- The exception counts like any other the simulator answers (diagnostic counter, metrics). With `broadcast-execute` on, the hook runs once per device, and faults still act on the response.
- Diagnostics (FC 08) and device identification (FC 2B/0E) are not covered.

The hook runs on the thread that steps the endpoint, so it may call the other `elk_device_*` functions on the same device (for example `get_value` and `set_fifo`), but it must not block: no other client is served meanwhile. The pointers in the access are valid only during the call. A hook is not part of a config and does not survive @ref elk_destroy "elk_destroy()".

## Reacting after a write

The access hook runs before a write, so it cannot tell that the write happened. A *post-write hook* (@ref elk_written_fn "elk_written_fn", installed with @ref elk_device_set_written_hook "elk_device_set_written_hook()") runs after a Modbus client write was applied: the embedded counterpart of pymodbus `setValues`, like the per-point `on_write` callback above, but one function for the whole device — table points and file records — instead of one per point. Where the tutorial program logs accepted writes in its on-write callbacks, a program that keeps one log for the whole device installs a written hook like this:

```c
static void
on_written(void* user, elk_device_t* dev, const elk_access_t* a)
{
	struct station* st = user;
	uint32_t end = a->address + a->count;

	if (a->address <= HOLD_MODE && end > HOLD_MODE)
		log_event(st, EVT_MODE | a->values[HOLD_MODE - a->address]);
}

elk_device_set_written_hook(st.dev, on_written, &st);
```

In the excerpt, `a` is the access describing the write that was applied and `end` the first address after the written range; the program writes a line to its event log when the range covers the mode register. It gets the same @ref elk_access_t "elk_access_t" as the access hook, with `kind` always `ELK_ACCESS_WRITE` and `values` the registers that were stored (bits as 0 or 1; for FC 16 the masked result). It runs once per written range: FC 05, 06, 0F, 10, 16, the write half of FC 17 (before the read half is answered) and, once per sub-request in order, FC 15 file records (`ELK_TARGET_FILE_RECORD`). With `broadcast-execute` on it runs once per device.

- It does not run for a write the access hook vetoed, for a request answered with an exception, or for host calls (`elk_device_write`, `set_value`, the HTTP control API, machines). That is why `log_event` and the other `elk_device_*` calls it makes do not trigger it again.
- Built-in faults only alter the response, so the hook runs even when the response is then dropped, delayed or corrupted, and a `restart` fault resets the device after the response is built, so the hook has already run.
- There is one per device, a new one replaces it and NULL removes it. It runs on the endpoint thread, must not block and the `values` pointer is valid only during the call.

For a single table point, the per-point `on_write` callback above does the same next to the point's `(on-write ...)` actions; the written hook covers every write to the device, file records included, in one function, and runs even when the write spans several points.

## Targets of the access hook

`target` is `ELK_TARGET_TABLE` (0) unless the request reaches another store, and the fields a target does not use are zero. Code that handles only tables must check it, because the other targets also reach hooks written before they existed.

| `target` | Function codes | Fields used |
|---|---|---|
| `ELK_TARGET_TABLE` | 01-06, 0F, 10, 16, 17, user-defined `registers` | `space`, `address`, `count`, `values` (writes) |
| `ELK_TARGET_FILE_RECORD` | 14, 15 | `file`, `address` (first record), `count` (records), `values` (writes) |
| `ELK_TARGET_FIFO` | 18 | `address` (the queue's pointer address), reads only |
| `ELK_TARGET_CANOPEN` | 2B/0D | `node`, `index`, `subindex`, `address` (byte offset), `count` (bytes), `data`/`data_len` (writes) |

- FC 14 (Read File Record): after the whole request is validated, the read hook runs once per sub-request in request order, then the response is built, so records the hook rewrote are what the client reads. A nonzero return answers that exception and later sub-requests are not offered to the hook.
- FC 15 (Write File Record): after validation, the write hook runs for every sub-request in order before anything is written; a nonzero return writes nothing.
- FC 18 (Read FIFO Queue): after the address is known to exist and before the queue is read.
- FC 2B/0D (CANopen): once the object exists and the range is inside it. A veto is answered as the extended failure `CE` with the SDO abort code `0x08000020`, whatever nonzero value is returned, because the CANopen response has no place for a Modbus exception code (see [CANopen General Reference](../modbus/fc2b-0d-canopen-general-reference.md)).

## A vendor function code

Some devices answer function codes the standard does not define. The pump station answers the vendor code 0x41, "read station status block", with a block computed from the live values at request time. @ref elk_device_add_function "elk_device_add_function()" declares it with a callback (@ref elk_function_fn "elk_function_fn"), the programmable counterpart of the config's `(function ...)`:

```c
elk_device_add_function(st.dev, &(elk_function_t){ .name = "status-block", .id.modbus = FC_STATUS_BLOCK,
                                                  .fn = status_block, .user = &st });
```

`FC_STATUS_BLOCK` is the program's constant for 0x41, `status_block` its callback and `&st` the `user` pointer again. `status_block` gets the call (`call->payload.modbus.data` is one byte, the block id) and writes the reply data into `reply->data`: block id, mode, flags (high, low, running), level in cm, outflow in 0.1 m3/h and the repaired and accepted write counts, read with `host_number()` (a wrapper of `elk_device_get_value()`) and `elk_device_read()`. It sets `reply->len` to reply, `reply->kind = ELK_REPLY_EXCEPTION` with a `reply->code` to refuse (an unknown block id answers 3) or `ELK_REPLY_NONE` for silence. The request counts in the diagnostic counters and metrics like any other, and faults and listen-only apply. See [functions](../modbus/user-defined-function-codes.md#programmable-from-c-and-python) for the rules (a unique name, a code of 1-127 that is not built in, 8 per device).

```text
  ok   FC 0x41 returns the status block computed from the live values
  ok   FC 0x41 with an unknown block id: exception 03
```

## CANopen objects

For FC 2B/0D, @ref elk_device_add_canopen_object "elk_device_add_canopen_object()" adds an object (node 1-127, index, subindex, 1-238 bytes), and @ref elk_device_read_canopen "elk_device_read_canopen()" and @ref elk_device_write_canopen "elk_device_write_canopen()" move bytes at an offset from the host. The pump station has none; the access hook receives `ELK_TARGET_CANOPEN` accesses with `node`, `index` and `subindex` when a client reads or writes one (there are no point callbacks for CANopen objects), and the protocol rules, including the extended `CE` failure codes, are in the [CANopen General Reference](../modbus/fc2b-0d-canopen-general-reference.md).

## Watching and rewriting frames

The hooks above work on requests the device understood. A *frame hook* (@ref elk_frame_fn "elk_frame_fn", installed per endpoint with @ref elk_endpoint_set_frame_hook "elk_endpoint_set_frame_hook()") sees the transport frames themselves, so a host can log traffic, or rewrite and drop frames to test a client against corrupt or missing answers; fixed fault injection covers only fixed cases. It is the counterpart of pymodbus `trace_packet`. It works on every transport: TCP (also with TLS, as plaintext), UDP, RTU (PTY, device, fd), RTU over TCP and UDP, ASCII (PTY, device, fd), ASCII over TCP and UDP.

This example is not part of the tutorial program. The hook below prints every frame and breaks the CRC of every RTU-over-TCP answer (it uses the `elk_frame_t` described after it):

```c
static size_t
trace(void* user, elk_endpoint_t* endpoint, elk_frame_t* f)
{
	(void)user;
	(void)endpoint;
	printf("%s %s %zu bytes\n", f->direction == ELK_FRAME_RECEIVED ? "rx" : "tx", f->peer, f->len);
	if (f->direction == ELK_FRAME_SENT && f->mode == ELK_TRANSPORT_RTU_TCP)
		f->data[f->len - 1] ^= 0xFF;	/* break the CRC of every answer */
	return f->len;
}

elk_endpoint_set_frame_hook(endpoint, trace, NULL);
```

What the hook sees, as `elk_frame_t` (`direction`, `transport`, `peer`, `data`, `len`, `capacity`):

- **Received**: once per complete frame as the transport delimits it, before any validation or decoding. That is the MBAP ADU (7-byte header plus PDU) for TCP and UDP (for UDP every datagram that is not empty or oversized, well formed or not), the RTU frame with unit id and CRC for the RTU modes, and the ASCII frame from the colon through CR LF for the ASCII modes. On RTU byte streams and RTU over TCP the CRC is what delimits a frame, so only frames with a valid CRC reach the hook (the hook can still break it); an RTU-over-UDP datagram is passed whole. Bytes the framer throws away before a frame exists (resynchronization garbage, partial-frame timeouts, CR, LF and spaces between ASCII frames) are not shown.
- **Sent**: once per complete encoded response, after fault injection (a `corrupt` fault is already applied) and just before it is written or queued. With a `delay` fault the hook runs when the response is built, not when the delayed bytes leave. Nothing is shown when there is no response (broadcast, `drop` fault, listen-only, bad CRC, unknown unit). A [endpoint fault](library-endpoint-faults.md) acts after the hook: the hook sees the frame as the endpoint built it, before the link delays, drops or corrupts it.
- `peer` is the client text of the request log line (`ip:port`); it is `""` on a serial byte stream. `data` holds `len` bytes and has room for `capacity`: 260 for MBAP, 256 for RTU and 513 for ASCII, so a rewrite may lengthen a frame up to that.

The return value is the new length of the frame:

- The length it was given (or another length up to `capacity`) lets the frame go on. A received frame is then validated and decoded exactly as if the rewritten bytes had arrived: the hook can corrupt a CRC or LRC, change a register address, change the unit id. On TCP a rewritten MBAP header that no longer fits the frame is ignored and counted as rejected; the connection stays open.
- 0 drops the frame. A dropped received frame is treated as never received: no processing, no counters, no response. A dropped response is not sent; the TCP connection stays open and the metrics already recorded for the request are unchanged.
- A value above `capacity` drops the frame like 0 and logs a warning.

The hook runs on the thread that calls @ref elk_endpoint_step "elk_endpoint_step()" or @ref elk_endpoint_run "elk_endpoint_run()", must not block, and must not close or step the endpoint; it may call `elk_device_*`. The frame and `peer` are valid only during the call. An endpoint has one hook, a new one replaces it and NULL removes it. It is not part of a config, and HTTP endpoint traffic is not shown.

To read what the hook sees, @ref elk_decode_frame "elk_decode_frame()" turns the bytes of a frame into text or JSON (every field of the ADU and the PDU, with the checksum verdict), without a context or an endpoint; it is the library side of `elk --decode` ([Decoding frames](../modbus/decoding-frames.md)). It only reads its input, so the hook may call it on `f->data`:

```c
char text[ELK_DECODE_BUFFER_SIZE];
size_t len;

elk_decode_frame(f->data, f->len, ELK_FRAMING_AUTO, ELK_DIRECTION_AUTO, false, text, sizeof(text), &len);
puts(text);
```

It returns `ELK_OK`, or `ELK_ERR_FRAME` for a damaged frame (the text is complete and lists the problems), `ELK_ERR_NOMEM` when the buffer is too small (`ELK_DECODE_BUFFER_SIZE` always suffices) and `ELK_ERR_INVALID` for NULL arguments or a frame above 4096 bytes.

## Watching connections

A *connection hook* (@ref elk_connection_fn "elk_connection_fn", installed per endpoint with @ref elk_endpoint_set_connection_hook "elk_endpoint_set_connection_hook()") tells the host when a client connects to or leaves an endpoint. It is the counterpart of pymodbus `trace_connect`:

```c
static void
on_connection(void* user, elk_endpoint_t* endpoint, const elk_connection_t* c)
{
	(void)user;
	(void)endpoint;
	if (c->connected)
		printf("#%llu %s connected\n", (unsigned long long)c->id, c->peer);
	else
		printf("#%llu %s left (reason %d)\n", (unsigned long long)c->id, c->peer, c->reason);
}

elk_endpoint_set_connection_hook(endpoint, on_connection, NULL);
```

`elk_connection_t` holds `connected`, `id`, `transport`, `peer` and `reason`:

- It works for the connection-oriented transports `ELK_TRANSPORT_TCP` (also with TLS), `ELK_TRANSPORT_RTU_TCP` and `ELK_TRANSPORT_ASCII_TCP`. UDP, serial, PTY and fd endpoints have no connections: setting the hook there succeeds (so a host can treat every endpoint the same) and it never fires.
- **Open**: sent when the endpoint accepts the socket, before any data and before a TLS handshake. A client refused because all 32 slots are in use is never accepted and is not reported.
- **Close**: sent exactly once for every connection that was announced, with `reason`: `ELK_CLOSE_PEER` (end of stream or hang-up), `ELK_CLOSE_IDLE_TIMEOUT`, `ELK_CLOSE_DISCONNECT_FAULT`, `ELK_CLOSE_RESTART_FAULT` (an [endpoint restart](../config/endpoint/fault-restart.md) took the endpoint down), `ELK_CLOSE_TLS` (TLS setup failure, failed handshake or handshake timeout; the open event came first), `ELK_CLOSE_ENDPOINT_STOP` (the endpoint or context was closed with the client connected, including at the end of @ref elk_run "elk_run()") or `ELK_CLOSE_ERROR` (socket error, bad MBAP header, full receive buffer). Connections already open when the hook is installed are not announced and produce no close event.
- `id` is the same in the open and the close event and is never reused by the endpoint, so a reused connection slot gets a new id. `peer` is `ip:port`, as in the log lines and in `elk_frame_t.peer`, and is valid only during the call.

The hook runs with the context lock held on the thread that steps or closes the endpoint, must not block, and must not close or step the endpoint; it may call `elk_*` functions. An endpoint has one hook, a new one replaces it and NULL removes it. It is not part of a config.

