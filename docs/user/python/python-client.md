# Talking to a Modbus server from Python

Use \ref elk::core::Client "Client" to read and write a Modbus server from a script or a test, without a third-party Modbus library.

A Client is a Modbus master. It is independent of every \ref elk::core::Context "Context" and \ref elk::core::Endpoint "Endpoint": it writes to an endpoint over the wire, so it can query a server that runs in the same process on its background thread, the `elk` binary, or a real device. It wraps the [C client](../library/library-client.md).

## Connect and call

```python
import elk

with elk.Client(transport="tcp", address="127.0.0.1", port=1502, unit=1, timeout_ms=1000) as c:
    print(c.read_holding_registers(0, 4))        # [100, 101, 102, 103]
    c.write_register(10, 500)
    c.write_registers(20, [0x41C8, 0x0000])
    c.mask_write_register(30, 0x00FF, 0x0F00)
    print(c.read_coils(0, 8))                    # [False, True, ...]
    print(c.request(0x41, b"\x01"))              # any function code: the reply data as bytes
```

`mode` is `"tcp"`, `"udp"`, `"rtu-tcp"`, `"rtu-udp"`, `"ascii-tcp"`, `"ascii-udp"`, or `"rtu-device"` and `"ascii-device"` with `path`, `baud`, `data_bits`, `parity` and `stop_bits` for a serial line (and `rs485=Rs485Options(...)`, with `mode`, `rts_active_low`, `rts_delay_before_us`, `rts_delay_after_us` and `set_rts`, for an RS-485 bus, see [RS-485](../transports/transport-rtu.md#rs-485)). `host` is an IP address or a host name; a name is resolved when the client connects (see [the C client](../library/library-client.md)). `unit` is the default unit id; every call takes `unit=` to ask another one. The client connects on the first call (or on \ref elk::core::Client::connect "connect()") and again on the first call after a connection error. `retries` repeats a call that timed out.

| Method | Function code | Returns |
|---|---|---|
| `read_coils(address, count)` | 01 | list of bool |
| `read_discrete_inputs(address, count)` | 02 | list of bool |
| `read_holding_registers(address, count)` | 03 | list of int |
| `read_input_registers(address, count)` | 04 | list of int |
| `write_coil(address, value)` | 05 | |
| `write_register(address, value)` | 06 | |
| `write_coils(address, values)` | 15 | |
| `write_registers(address, values)` | 16 | |
| `mask_write_register(address, and_mask, or_mask)` | 22 | |
| `read_write_registers(read_address, read_count, write_address, values)` | 23 | list of int |
| `read_exception_status()` | 07 | int |
| `diagnostics(sub_function, data=b"")` | 08 | the reply data as bytes |
| `get_comm_event_counter()` | 0B | `CommEventCounter(status, event_count)` |
| `get_comm_event_log()` | 0C | `CommEventLog(status, event_count, message_count, events)` |
| `report_server_id()` | 11 | the report as bytes |
| `read_file_records([(file, record, length), ...])` | 14 | list of lists of int |
| `write_file_records([(file, record, values), ...])` | 21 (0x15) | |
| `read_fifo(address)` | 24 (0x18) | list of int |
| `canopen_request(request)` | 43 (MEI 13) | the reply bytes after `2B 0D` |
| `read_device_identification(read_code=1, object_id=0)` | 43 (MEI 14) | `DeviceIdentification(conformity, objects)` |
| `request(function_code, data=b"")` | any | the reply data as bytes |

`read_device_identification()` follows up a server that says more objects follow, so a device with many objects is read completely. `canopen_request()` takes and returns the raw bytes after `2B 0D`; a failure of the CANopen service raises \ref elk::core::ModbusException "ModbusException" with `code == 255` and the failure bytes in `.data`.

```python
print(c.read_file_records([(1, 0, 2), (1, 4, 1)]))     # [[10, 11], [14]]
print(c.read_fifo(100))                                  # [4660, 22136, 42]
print(c.read_device_identification(3).objects)           # every object, however many replies it took
```

Registers are raw 16-bit values. \ref elk::core::registers_to_value "registers_to_value()" and \ref elk::core::value_to_registers "value_to_registers()" decode and encode numbers with the encoding of the simulator's points, for every type and every word and byte order (`ABCD` is `high-first` with `big`, `CDAB` is `low-first` with `big`, `BADC` and `DCBA` use `little`); \ref elk::core::registers_to_text "registers_to_text()" and \ref elk::core::text_to_registers "text_to_registers()" do the same for ASCII text. 64-bit integers are exact.

```python
regs = c.read_holding_registers(0, 2)
temperature = elk.registers_to_value(regs, "f32", word_order="low-first")   # 25.0
c.write_registers(20, elk.value_to_registers(25.0, "f32", word_order="low-first"))
print(elk.registers_to_text(c.read_holding_registers(40, 8)))
```

## Byte timeout and TLS

`byte_timeout_ms=50` fails a call with `Status.TIMEOUT` when, once the first byte of a reply has arrived, no further byte comes within 50 ms (stream and serial modes; `timeout_ms` still bounds the whole wait). TLS is `Client(tls=True, tls_ca_file=..., tls_cert_file=..., tls_key_file=..., tls_server_name=..., tls_verify=True)` in `"tcp"` mode, with port 802 by default; the server is verified against `tls_ca_file` (the system trust store when omitted) and `tls_server_name` (`address` when omitted). A library built without TLS raises `ElkError` with `Status.UNSUPPORTED`. See [the C client](../library/library-client.md) for the details.

```python
with elk.Client(address="plc.example", tls=True, tls_ca_file="ca.pem",
                   tls_cert_file="client.pem", tls_key_file="client.key") as c:
    print(c.read_holding_registers(0, 4))
```

## Errors

A Modbus exception raises \ref elk::core::ModbusException "ModbusException", a subclass of \ref elk::core::ElkError "ElkError", with the exception code in `.code`. Everything else is a `ElkError` whose `status` says what happened: `Status.TIMEOUT` (no reply, after the retries), `Status.IO` (connect, send or receive failed, or the server closed the connection), `Status.FRAME` (a malformed reply) or `Status.INVALID` (a bad argument, nothing sent).

```python
try:
    c.read_holding_registers(5000, 1)
except elk.ModbusException as e:
    print("exception", e.code)                   # 2: illegal data address
except elk.ElkError as e:
    print(e.status, e)                           # Status.TIMEOUT, ...
```

## Reading and writing one point

`read()` and `write()` move a *value* of a point instead of raw registers: they take the table, the address and the type (and `length`, `word_order`, `byte_order` where the type needs them), pick the function code and decode or encode for you (`elk_client_read()` and `elk_client_write()`). A read returns a `bool`, an `int` (exact for the 64-bit types), a `float` or a `str` by the type; a write takes the same. A write must fit the type exactly: an integer type refuses a fraction or a number outside its range (`ElkError` with `Status.INVALID`, nothing is sent), a float type rounds, and only coils and holding registers can be written. A read never waits for a change; it returns what the server holds now.

```python
c.write("holding", 10, "u64", 2**64 - 1)               # one write, four registers
print(c.read("holding", 10, "u64"))                      # 18446744073709551615, exact
print(c.read("holding", 40, "string", length=8))         # "ELK-1"
c.write("coil", 0, "bool", True)
```

The methods above stay for raw registers and for the function codes that are not a read or a write of one point.

## Against a server of the same process

```python
import elk

with elk.Context() as ctx:
    dev = ctx.add_device(1)
    dev.add_point("holding", 0, "u16", 1234)
    dev.add_endpoint("main")
    with ctx.serve(id="main", port=0).start() as endpoint:   # steps on a background thread
        with elk.Client(port=endpoint.port) as c:
            assert c.read_holding_registers(0, 1) == [1234]
```

The endpoint serves the devices that list its id (`add_endpoint`), and `port=0` picks a free port. The server must be started (`start()`): the client blocks until the reply arrives, so it cannot share the thread that steps the server. A Client takes its own lock per call, so threads may share one, though it handles one request at a time; use one Client per thread to talk in parallel.

## From asyncio

\ref elk::core::AsyncClient "AsyncClient" has the same constructor and methods as coroutines (`await c.read_holding_registers(0, 4)`) and never blocks the event loop; see [asyncio](python-asyncio.md).

## Where next

- [Talking to a Modbus server from C](../library/library-client.md) for the C API under it.
- [Using elk in an asyncio program](python-asyncio.md) to serve in the event loop and use `AsyncClient`.
- [Testing with pytest or unittest](python-testing.md) to use a Client and a server in one test.
- [User-defined function codes](../modbus/user-defined-function-codes.md#calling-a-user-defined-code-with-the-elk-client) for `request()` with a vendor code.
