# Functions and user-defined function codes

A device declares a function to answer a function code that elk does not implement, such as the vendor codes of commercial PLCs and meters, with a fixed reply, an echo, an exception, live register values or silence.

## Syntax

```text
Request:   CODE | request data ...
Response:  CODE | response data ...     (what the matching case defines)
Exception: CODE+80 | code (1)
```

```scheme
(function "NAME"
  (id (modbus CODE))
  (on (modbus "HEX PREFIX") ACTION)
  (on (modbus "") ACTION))
```

## Default

None: any code that is not built in gets exception 01.

## Valid in

- all transports
- every device, up to 8 functions each

## Behaviour

- A function has a name and an address in each protocol that reaches it. Modbus is the only one for now, so the address is `(id (modbus CODE))` and each case selects on `(modbus "HEX PREFIX")`; a protocol added later gets its own id and selector in the same form, and the case body stays the same.
- `CODE` is 1 to 127 and not one of the 19 built-in codes (01-08, 0B, 0C, 0F, 10, 11, 14-18 and 2B).
  The Modbus specification reserves 65-72 and 100-110 for user-defined codes; other unused codes are
  allowed because real products use them too.
- The request data (the bytes after the function code) is compared with the cases in the order
  written; the first case whose prefix matches answers. A request that matches no case gets exception 03.
- The actions are `reply` (fixed bytes), `echo` (the request data), `exception` (a Modbus exception),
  `registers` (the live values of a range, laid out like function codes 01 to 04) and `no-response`.
  The config reference lists every action and limit.
- A user-defined code is processed like a built-in one: the request counts in the FC 08, 0x0B and
  0x0C diagnostic counters and in the [metrics](../observability/metrics/metrics.md), exception answers
  count as exceptions, listen-only mode suppresses the response, and the faults `delay`, `drop`,
  `error`, `corrupt`, `disconnect` and `restart` apply. `sensor-disconnect` affects only
  function codes 02 and 04.
- A user-defined code changes no device state: `(registers ...)` only reads.
- The `(on ...)` cases are config text; a C or Python program declares a function answered by a callback instead (below). `elk_device_info()` lists both kinds.

### Programmable from C and Python

When fixed replies are not enough (a status block computed from live values, a counter, a checksum over the request), the host declares the function with a callback. One callback serves every protocol of the function and tells them apart by the tag of the call. In C:

```c
void status(void* user, elk_device_t* dev, const elk_call_t* call, elk_reply_t* reply);

elk_device_add_function(dev, &(elk_function_t){ .name = "status", .id.modbus = 0x41,
                                               .fn = status, .user = &state });
```

`call->kind` tags `call->payload`: for `ELK_CALL_MODBUS` read `call->payload.modbus` (the unit id, the function code and the request data). The callback fills `reply->data` (at most `reply->cap`, 252 bytes) and `reply->len`, which answers with that data. To refuse, set `reply->kind = ELK_REPLY_EXCEPTION` and `reply->code` to 1-255; for silence, `ELK_REPLY_NONE`. An untouched reply is an empty answer; an unknown kind, exception code 0 or a longer reply is answered with exception 04. In Python, @ref elk::core::Device::add_function "Device.add_function(name, callback, modbus=CODE)" takes `callback(call) -> bytes | int | None` with a @ref elk::core::Call "Call": bytes are the reply, an int is the exception code and None is no response; an exception raised by the callback is printed and answered with exception 04.

- The same rules as a config function apply: a unique name of lowercase letters, digits and `-`, a Modbus code of 1 to 127 that is not built in and not defined twice on a device, and the same limit of 8 per device; a function cannot be removed. The call fails (`ELK_ERR_INVALID`, `ElkError`) otherwise.
- The request goes through the same path: unit routing, faults, listen-only, the diagnostic counters, metrics and the access log. With `broadcast-execute` on, the callback runs once per device for a broadcast (`payload.modbus.unit_id` is 0) and its reply is dropped.
- The callback runs on the thread that steps the server and must not block. It may call the other device functions, for example to read the live values it reports (the [C tutorial](../library/library-hooks.md#a-vendor-function-code) and the [Python tutorial](../python/python-hooks.md#a-vendor-function-code) build a station status block this way).
- `elk_device_info()` lists such a function with its name and its Modbus code.

### Calling a user-defined code with the elk client

elk also has a client, so the request side needs no third-party Modbus library. The reply data is what the server put after the function code, and an exception reply is an error with the code attached. The client is independent of the server: it only writes to its endpoint.

In C, @ref elk_client_request "elk_client_request()" sends any function code:

```c
elk_client_options_t o = elk_client_options_defaults();
o.port = 1502;
elk_client_t* c = NULL;
elk_client_open(&o, &c);

uint8_t data[] = { 0x01 };               /* request data after function code 0x41 */
uint8_t reply[252];
elk_request_t request = { .unit = 1, .function_code = 0x41,
                             .data = data, .data_len = sizeof(data),
                             .reply = reply, .reply_cap = sizeof(reply) };

elk_result_t err = elk_client_request(c, &request);
if (err == ELK_OK)
	printf("%zu reply bytes\n", request.reply_len);
else if (err == ELK_ERR_EXCEPTION)
	printf("exception %u\n", elk_client_last_exception(c));
else if (err == ELK_ERR_TIMEOUT)
	printf("no response\n");                    /* a (no-response) action, or a dropped reply */
elk_client_close(c);
```

In Python, @ref elk::core::Client::request "Client.request(function_code, data)" returns the reply data as bytes and raises @ref elk::core::ModbusException "ModbusException" (with `.code`) for an exception:

```python
with elk.Client(port=1502, unit=1) as c:
    print(c.request(0x41, b"\x01").hex())     # 0456454e44: the (reply ...) of the example below
    try:
        c.request(0x41, b"\x09")
    except elk.ModbusException as e:
        print(e.code)                          # 3: no case matches
```

A complete program, [examples/client_function_code.c](https://github.com/BolvicBolvicovic/elk/blob/main/examples/client_function_code.c), serves a device whose function code 0x41 is answered by a callback, on a thread, and calls it with the client; `make lib-check` builds and runs it against both libraries. Without its error checks and the helper that finds a free port, it is:

```c
#include "elk.h"
#include <pthread.h>
#include <stdio.h>

/* Request 41 01 answers with the live value of holding register 0; anything else is exception 03. */
static void status(void* user, elk_device_t* dev, const elk_call_t* call, elk_reply_t* reply)
{
	elk_value_t value = { 0 };

	if (call->payload.modbus.len != 1 || call->payload.modbus.data[0] != 0x01)
	{
		reply->kind = ELK_REPLY_EXCEPTION;
		reply->code = 3;
		return;
	}
	elk_device_get_value(dev, ELK_HOLDING, 0, &value);
	reply->data[0] = (uint8_t)((unsigned)value.value.as_u16 >> 8);
	reply->data[1] = (uint8_t)value.value.as_u16;
	reply->len = 2;
}

static void* serve(void* server) { elk_endpoint_run(server); return NULL; }

int main(void)
{
	elk_t* ctx = NULL;
	elk_device_t* dev = NULL;
	elk_endpoint_t* server = NULL;
	elk_client_t* client = NULL;
	elk_point_t point = { .id = { .modbus = { .space = ELK_HOLDING, .address = 0 } }, .type = ELK_TYPE_U16, .value.as_u16 = 1234 };
	elk_endpoint_options_t so = elk_endpoint_options_defaults();
	elk_client_options_t co = elk_client_options_defaults();
	uint8_t ask[] = { 0x01 }, reply[252];
	elk_request_t request = { .unit = 1, .function_code = 0x41, .data = ask, .data_len = sizeof(ask),
	                             .reply = reply, .reply_cap = sizeof(reply) };
	pthread_t thread;

	elk_create(&ctx);
	elk_add_device(ctx, &(elk_protocol_ids_t){ .modbus = { .address = 1 } }, "meter", &dev);
	elk_device_add_point(dev, &point);
	elk_device_add_function(dev, &(elk_function_t){ .name = "status", .id.modbus = 0x41, .fn = status });
	so.port = co.port = 1502;                       /* the file asks the kernel for a free port */
	elk_endpoint_create(ctx, &so, &server);
	pthread_create(&thread, NULL, serve, server);   /* the server has its own thread ... */

	elk_client_open(&co, &client);               /* ... the client only knows host and port */
	if (elk_client_request(client, &request) == ELK_OK)
		printf("0x41 -> %d\n", (reply[0] << 8) | reply[1]);   /* 1234 */

	elk_client_close(client);
	elk_endpoint_stop(server);                     /* lock-free: any thread or a signal handler */
	pthread_join(thread, NULL);
	elk_remove_endpoint(server);
	elk_destroy(ctx);
	return 0;
}
```

See @ref elk_device_add_function "elk_device_add_function()" and @ref elk_function_fn "elk_function_fn".

## Errors

| Code | When |
|---|---|
| 03 | no case matches the request data |
| 02 | a `(registers ...)` action covers an address that is not configured |
| any | the code of an `(exception N)` action |

## Examples

```scheme
(device "device-1"
  (id (modbus 1))
  (point "holding-1" (id (modbus (holding 0))) readable writable (count 2) (static 7))
  (function "vendor-info"
    (id (modbus #x41))
    (on (modbus "01") (reply "04 56 45 4E 44"))   ; request 41 01 -> 41 04 56 45 4E 44
    (on (modbus "02") (registers holding 0 2))    ; request 41 02 -> 41 04 00 07 00 07
    (on (modbus "03") (echo)))
  (function "fc-64"
    (id (modbus #x64))
    (on (modbus "7E") (no-response))
    (on (modbus "") (exception 4))))              ; any other request -> exception 04
```

```text
request:   41 01
response:  41 04 56 45 4E 44
```

Send any function code with a hex payload and print the reply PDU as hex, exceptions included:

```bash
./tools/modbus_probe.py raw 0x41 01         # 4104564e44
```

Ask for it with the [elk client](#calling-a-user-defined-code-with-the-elk-client): `elk_client_request()` with a `elk_request_t` (unit 1, code 0x41, data `01`) in C, `c.request(0x41, b"\x01")` in Python; both return the reply data `04 56 45 4E 44`, and an exception answer is `ELK_ERR_EXCEPTION` or @ref elk::core::ModbusException "ModbusException". Silence (a `(no-response)` action or a `drop` fault) is a timeout.

## See also

- [Talking to a Modbus server from C](../library/library-client.md) and [from Python](../python/python-client.md)
- [Config reference: function](../config/device/function.md)
- [Profile vendor-function-codes.scm](https://github.com/BolvicBolvicovic/elk/blob/main/profiles/vendor-function-codes.scm)
- [Exception codes](exceptions.md)
