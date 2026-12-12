# Talking to a Modbus server from C

Use the elk client to read and write a Modbus server (a real device, the `elk` binary or a server of your own process) with one call per function code.

The server side of the library simulates devices. The client side does the opposite: it is a Modbus master that sends requests to an endpoint and returns the replies. A @ref elk_client_t "elk_client_t" is independent of every @ref elk_t "elk_t" and of every server: it writes to an endpoint over the wire (or a serial line) and shares no memory with the server, even when the server is in the same process on another thread.

## Open a client

Start from @ref elk_client_options_defaults "elk_client_options_defaults()" (TCP to `127.0.0.1:1502`, 1000 ms timeout, no retries), change what you need and open the client:

```c
elk_client_options_t o = elk_client_options_defaults();
o.transport  = ELK_TRANSPORT_RTU_TCP;   /* or TCP, UDP, RTU_UDP, ASCII_TCP, ASCII_UDP */
o.address    = "192.168.1.20";        /* an IP address or a host name */
o.port       = 502;
o.timeout_ms = 500;
o.retries    = 2;                     /* extra attempts after a timeout */
o.byte_timeout_ms = 50;               /* stream modes: longest gap inside one reply (0 = off) */

elk_client_t* c = NULL;
if (elk_client_open(&o, &c) != ELK_OK)
	fprintf(stderr, "client: %s\n", elk_last_error(NULL));
```

| Transport | Fields |
|---|---|
| `ELK_TRANSPORT_TCP`, `UDP`, `RTU_TCP`, `RTU_UDP`, `ASCII_TCP`, `ASCII_UDP` | `address`, `port` |
| `ELK_TRANSPORT_RTU_DEVICE`, `ASCII_DEVICE` (a serial line) | `path`, `baud`, `data_bits`, `parity`, `stop_bits`, and for an RS-485 bus the `rs485` member (a @ref elk_rs485_options_t "elk_rs485_options_t": `mode`, `rts_active_low`, `rts_delay_before_us`, `rts_delay_after_us`, `set_rts`, `set_rts_user`) |

The other modes are for servers and are refused. `rs485.mode` is `ELK_RS485_OFF` (the default), `ELK_RS485_KERNEL`, which asks the serial driver to toggle RTS around each transmission, or `ELK_RS485_RTS`, where the client toggles RTS itself (see [RS-485](../transports/transport-rtu.md#rs-485)); any other mode with `rs485.mode` set is refused with `ELK_ERR_INVALID`, and a driver that cannot do it fails the first call with `ELK_ERR_IO` and a message naming the device. The delays are 0 to 100000 microseconds; in the `RTS` mode they are exact, and the reply timeout starts when RTS has been released, not when the request was written, so a slow baud rate does not eat it. `rs485.set_rts` (only with `ELK_RS485_RTS`, `ELK_ERR_INVALID` otherwise) replaces the RTS line, as described for [servers](library-serve.md#rs-485-from-code); the client calls it on the thread that makes the call (or steps the remote), and it must not block.

### Host names

`host` is an IP literal or a host name (letters, digits, `-`, `_` and `.`). A name is resolved with `getaddrinfo` at connect time, not when the client is opened, and again on every reconnect, so a changed address is picked up. IPv4 and IPv6 addresses are both used: the client tries them in the resolver's order, giving each an equal share of what is left of `timeout_ms`, and the first that accepts the connection wins. Resolution blocks the calling thread for as long as the system resolver takes (its own timeout, which `timeout_ms` cannot cut short), and the time it takes counts against the deadline. A name that does not resolve fails the connecting call with `ELK_ERR_IO` (`cannot resolve host 'NAME'`). IP literals are never resolved.

### Byte timeout

`timeout_ms` bounds the whole wait for a reply. `byte_timeout_ms` (0 = off, the default) additionally bounds the silence inside a reply on the stream modes (TCP, RTU and ASCII over TCP, serial lines, TLS): once the first byte of a reply has arrived, a gap longer than `byte_timeout_ms` before the next byte fails the call with `ELK_ERR_TIMEOUT` (`reply from unit N stalled: no byte for N ms`), without waiting for `timeout_ms`. It never applies before the first byte (a slow device is `timeout_ms`'s business) and not to the UDP modes, where a reply is one datagram. It is a timeout like any other: the connection is closed, and the call is retried when `retries` allows.

### TLS

Set `tls_enabled` to talk Modbus TCP over TLS (`ELK_TRANSPORT_TCP` only; port 0 then means 802). The handshake runs when the connection is made, within `timeout_ms`, and verifies the server by default:

```c
elk_client_options_t o = elk_client_options_defaults();
o.tls_enabled   = true;
o.port          = 802;
o.address      = "plc.example";          /* also the name the certificate must carry (and the SNI) */
o.tls_ca_file   = "ca.pem";               /* the CA that signed the server certificate */
o.tls_cert_file = "client.pem";           /* only when the server requires a client certificate */
o.tls_key_file  = "client.key";           /* NULL when the key is in tls_cert_file */
```

| Field | Meaning |
|---|---|
| `tls_ca_file` | PEM file of the trusted CA(s); NULL uses the system trust store |
| `tls_cert_file`, `tls_key_file` | the client certificate and key to present (mutual TLS) |
| `tls_server_name` | the name the server certificate must carry, also sent as SNI; NULL uses `address`. An IP literal is checked against the certificate's IP addresses |
| `tls_verify` | true by default; false accepts any certificate and any name (no protection against an impostor) |

TLS 1.2 and 1.3 are used. A failed handshake (an untrusted or expired certificate, a name that does not match, a server that speaks plain Modbus) fails the connecting call with `ELK_ERR_IO` and a message such as `TLS handshake with 127.0.0.1:802 failed: ... certificate verify failed (hostname mismatch)`. When the server requires a certificate and the client has none, TLS 1.3 reports it on the first read, so the failure comes with that call. Bad or missing files make @ref elk_client_open "elk_client_open()" fail. A library built without TLS (`WITH_TLS=0`, and every Windows build) fails the open with `ELK_ERR_UNSUPPORTED`.

@ref elk_client_open "elk_client_open()" only checks the options and allocates; the connection is made by the first call. Call @ref elk_client_connect "elk_client_connect()" to connect at once and learn early that the endpoint is not there.

Because there is no client yet to own the message of a failed open, it is kept per thread, like the message of @ref elk_probe "elk_probe()": read it with `elk_last_error(NULL)`. Every later call reports its error through its return value, and the client keeps the text: @ref elk_client_last_error "elk_client_last_error()".

## Read and write

Every call takes the unit id of the server to ask and returns a @ref elk_result_t "elk_result_t". Reads fill a buffer you pass in: bits as one byte each (0 or 1), registers as raw 16-bit values.

```c
uint16_t regs[4];
uint8_t  bits[8];

if (elk_client_read_holding_registers(c, 1, 0, 4, regs) != ELK_OK)
	fprintf(stderr, "read: %s\n", elk_client_last_error(c));

elk_client_read_coils(c, 1, 0, 8, bits);
elk_client_write_register(c, 1, 10, 500);
elk_client_write_registers(c, 1, 20, 2, (uint16_t[]){ 0x41C8, 0x0000 });	/* the float 25.0, by hand */
elk_client_mask_write_register(c, 1, 30, 0x00FF, 0x0F00);
```

### Reading and writing one point

@ref elk_client_read "elk_client_read()" and @ref elk_client_write "elk_client_write()" move the *value* of a point, one exchange each, instead of raw registers. The target is an @ref elk_point_t, the same struct that defines a point on a device: `id.modbus` is the table and the first address, and `type`, `word_order`, `byte_order` and `length` are the register layout. The call picks the function code (01, 02, 03 or 04 to read; 05, 06 or 16 to write) and decodes or encodes the registers with @ref elk_registers_to_value "elk_registers_to_value()" and @ref elk_value_to_registers "elk_value_to_registers()". The value is an @ref elk_value_t, the type the device calls use, so a 64-bit integer is exact.

```c
elk_point_t level = { .id.modbus = { ELK_HOLDING, 10 }, .type = ELK_TYPE_U64 };
elk_point_t name  = { .id.modbus = { ELK_HOLDING, 40 }, .type = ELK_TYPE_STRING, .length = 8 };
elk_value_t big = ELK_U64(UINT64_MAX);
char        text[17];
elk_value_t site = { .text = text, .text_size = sizeof text };

elk_client_write(c, 1, &level, &big);		/* one write, four registers */
elk_client_read(c, 1, &name, &site);		/* site.text is "ELK-1" */
```

A write takes a value of the point's own type and converts nothing: a `ELK_S32` value for a U16 point, text longer than `2 * length` bytes or a non-bool for a coil is refused with `ELK_ERR_INVALID` before anything is sent. Only coils and holding registers can be written. A coil or discrete input reads as `ELK_TYPE_BOOL` whatever `type` says. A read never waits for a change; it returns what the server holds now. The per-function-code calls below stay for raw registers and for the function codes beyond reading and writing a point.

### Floats, 32-bit and 64-bit integers and text

Registers are raw 16-bit values. @ref elk_registers_to_value "elk_registers_to_value()" and @ref elk_value_to_registers "elk_value_to_registers()" turn them into an @ref elk_value_t and back with the same encoding the simulator uses for its points, in any of the four layouts of a 32-bit value (`ABCD` is `ELK_WORDS_HIGH_FIRST` with `ELK_BYTES_BIG`, `CDAB` is `ELK_WORDS_LOW_FIRST` with `ELK_BYTES_BIG`, `BADC` and `DCBA` use `ELK_BYTES_LITTLE`; the table is at @ref elk_point_t). They are what libmodbus calls `modbus_get_float_abcd()` and friends, for every type and order. They need no client and no context.

```c
uint16_t    regs[2];
elk_value_t temperature = { 0 };
elk_value_t setpoint = ELK_F32(25.0f);
size_t      count = 2;

elk_client_read_holding_registers(c, 1, 0, 2, regs);
elk_registers_to_value(regs, 2, ELK_TYPE_F32, ELK_WORDS_LOW_FIRST, ELK_BYTES_BIG, &temperature);
/* temperature.value.as_f32 */

elk_value_to_registers(&setpoint, ELK_WORDS_LOW_FIRST, ELK_BYTES_BIG, regs, &count);
elk_client_write_registers(c, 1, 20, (uint16_t)count, regs);
```

The value keeps its own type, so a 64-bit integer is exact (`value.as_u64`, `value.as_s64`) and a float keeps its bit pattern; nothing is converted, clamped or rounded on the way (the Python helpers do clamp and round). Text is the same two calls with `ELK_TYPE_STRING`: two ASCII characters per register, read into the buffer of `text` and `text_size`, and written from `text` into as many registers as `count` says. Failures are only `ELK_ERR_INVALID` (a NULL argument, a type with no register encoding, an unknown order, too few registers, text that does not fit) and, for a text read, `ELK_ERR_NOMEM` when the buffer was too small; there is no error message to read.

| Call | Function code |
|---|---|
| @ref elk_client_read_coils "elk_client_read_coils()" | 01 |
| @ref elk_client_read_discrete_inputs "elk_client_read_discrete_inputs()" | 02 |
| @ref elk_client_read_holding_registers "elk_client_read_holding_registers()" | 03 |
| @ref elk_client_read_input_registers "elk_client_read_input_registers()" | 04 |
| @ref elk_client_write_coil "elk_client_write_coil()" | 05 |
| @ref elk_client_write_register "elk_client_write_register()" | 06 |
| @ref elk_client_write_coils "elk_client_write_coils()" | 15 |
| @ref elk_client_write_registers "elk_client_write_registers()" | 16 |
| @ref elk_client_mask_write_register "elk_client_mask_write_register()" | 22 |
| @ref elk_client_read_write_registers "elk_client_read_write_registers()" | 23 |
| @ref elk_client_read_exception_status "elk_client_read_exception_status()" | 07 |
| @ref elk_client_diagnostics "elk_client_diagnostics()" | 08 |
| @ref elk_client_get_comm_event_counter "elk_client_get_comm_event_counter()" | 0B |
| @ref elk_client_get_comm_event_log "elk_client_get_comm_event_log()" | 0C |
| @ref elk_client_report_server_id "elk_client_report_server_id()" | 11 |
| @ref elk_client_read_file_records "elk_client_read_file_records()" | 14 |
| @ref elk_client_write_file_records "elk_client_write_file_records()" | 21 (0x15) |
| @ref elk_client_read_fifo "elk_client_read_fifo()" | 24 (0x18) |
| @ref elk_client_canopen_request "elk_client_canopen_request()" | 43 (MEI 13) |
| @ref elk_client_read_device_identification "elk_client_read_device_identification()" | 43 (MEI 14, any read code, follows up "more") |
| @ref elk_client_request "elk_client_request()" | any, including user-defined codes |

The quantities are the protocol's limits (2000 bits or 125 registers per read, 1968 coils or 123 registers per write); a call over the limit fails with `ELK_ERR_INVALID` before anything is sent. The client checks the reply: a write must echo its request, a read must return the number of values asked for, and every typed call below checks the lengths and echoes of its reply, otherwise the call fails with `ELK_ERR_FRAME`.

## Diagnostics, logs, files, FIFOs, CANopen and identification

The rarer function codes have typed calls too; the ones that return data fill buffers you pass in, with a capacity and a length out parameter.

```c
uint8_t  status;
elk_client_read_exception_status(c, 1, &status);                         /* FC 07 */

uint8_t  data[250];  size_t n;
elk_client_diagnostics(c, 1, 0x0000, (uint8_t[]){ 0x12, 0x34 }, 2,       /* FC 08: echo */
                          data, sizeof(data), &n);

uint16_t st, events, messages;
elk_client_get_comm_event_counter(c, 1, &st, &events);                   /* FC 0B */
uint8_t  log[64];
elk_client_get_comm_event_log(c, 1, &st, &events, &messages, log, sizeof(log), &n);  /* FC 0C */
elk_client_report_server_id(c, 1, data, sizeof(data), &n);               /* FC 11 */

uint16_t a[2], b[1];
elk_client_file_record_t reads[] = { { 1, 0, 2, a }, { 1, 4, 1, b } };    /* FC 14, one reply */
elk_client_read_file_records(c, 1, reads, 2);
elk_client_write_file_records(c, 1, reads, 1);                           /* FC 15 */

uint16_t fifo[31];
elk_client_read_fifo(c, 1, 100, fifo, 31, &n);                           /* FC 18 */
```

- **FC 08** returns the data after the sub-function and checks that the server echoed the sub-function (`ELK_ERR_FRAME` otherwise). The data of sub-function `0x0000` is echoed back and may be longer than 2 bytes; the stream framing of the RTU modes allows for that.
- **FC 11** returns the device specific report as bytes: for a elk device the server id, the run indicator (`0xFF` on) and the additional data.
- **FC 14 and 15** take an array of @ref elk_client_file_record_t "elk_client_file_record_t" (file, first record, number of records and a buffer of that many 16-bit values: filled by a read, written by a write). A read accepts up to 35 sub-requests and returns all values in one reply; a write must fit the 251 bytes of a request and is all or nothing.
- **FC 24** returns at most 31 values.
- **FC 43/13 (CANopen)**: @ref elk_client_canopen_request "elk_client_canopen_request()" sends the raw request bytes after `2B 0D` (control byte, reserved 0, optional network id and data type, node, index, subindex, start, count, write data) and returns the raw reply bytes after `2B 0D`; the CANopen payload is yours to build and decode. A failure of the CANopen service (`AB FF len 0D AE|CE ...`, for example an object that does not exist) is a `ELK_ERR_EXCEPTION` with @ref elk_client_last_exception "elk_client_last_exception()" `0xFF`, and the reply buffer holds `FF len 0D AE|CE payload` so you can read the failure code. See [CANopen general reference](../modbus/fc2b-0d-canopen-general-reference.md).
- **FC 43/14 (identification)**: @ref elk_client_read_device_identification "elk_client_read_device_identification()" takes the read code (1 basic, 2 regular, 3 extended, 4 one object) and the first object id, and repeats the request while the server says more objects follow (`more follows`), so a device with many or large objects is read completely into one buffer of `[id][length][value]` triples, together with the conformity level. A reply that does not make progress (a next object that is not after the last one returned) fails with `ELK_ERR_FRAME` instead of looping.

In every typed call a Modbus exception is `ELK_ERR_EXCEPTION` with the code in @ref elk_client_last_exception "elk_client_last_exception()", as for the other calls.

## Errors

| Result | Meaning |
|---|---|
| `ELK_ERR_EXCEPTION` | the server answered with a Modbus exception; the code is @ref elk_client_last_exception "elk_client_last_exception()" |
| `ELK_ERR_TIMEOUT` | no reply within `timeout_ms`, after `retries` further attempts |
| `ELK_ERR_IO` | connecting, sending or receiving failed, or the server closed the connection |
| `ELK_ERR_FRAME` | a malformed reply, or one that does not answer the request |
| `ELK_ERR_INVALID` | a bad argument; nothing was sent |

```c
if (elk_client_read_holding_registers(c, 1, 5000, 1, regs) == ELK_ERR_EXCEPTION)
	printf("exception %u\n", elk_client_last_exception(c));   /* 2: illegal data address */
```

A timeout is the only error that is retried. A request that timed out may still have reached the server, so a retried write can be applied twice: keep `retries` at 0 for writes that must not repeat. A Modbus exception is an answer and leaves the connection usable.

## Connections

A stream connection (TCP, RTU or ASCII over TCP, serial) is made by the first call. After an `ELK_ERR_IO` or a timeout the client has closed it, and the next call connects again, so a server that restarted is picked up without any code of yours (the call that found the connection dead still fails). UDP has no connection: a stale reply is told apart by its transaction id in Modbus UDP and discarded before each request in the RTU and ASCII UDP modes.

In the RTU and ASCII modes unit 0 is the broadcast address: the frame is sent, nothing is awaited and the call returns `ELK_OK`. Only writes are meaningful there, and the servers answer none.

## Threads and the server

A client may be used from any thread, but one thread at a time; use one client per thread to talk in parallel. A call blocks the calling thread until the reply or the deadline, so a client must not run on the thread that steps a server in the same process: the server would never get to answer. Run the server with @ref elk_endpoint_run "elk_endpoint_run()" on its own thread (stopped with the thread-safe @ref elk_endpoint_stop "elk_endpoint_stop()"), or talk to a server in another process. Logging stays process-wide.

## A complete example

[examples/client_function_code.c](https://github.com/BolvicBolvicovic/elk/blob/main/examples/client_function_code.c) runs a server with a vendor function code on a thread and calls it from a client; `make lib-check` builds and runs it against both libraries. It is walked through in [user-defined function codes](../modbus/user-defined-function-codes.md#calling-a-user-defined-code-with-the-elk-client). The client is also what the [Python client](../python/python-client.md) wraps.

## Where next

- [Python client](../python/python-client.md) for the same calls from Python.
- [Serving and stepping](library-serve.md) for the server side, and [lifetimes](library-lifetimes.md) for who owns what.
- [Exception codes](../modbus/exceptions.md) for what the server can answer.
