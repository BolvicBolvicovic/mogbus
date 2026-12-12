"""@file
@brief Python API of elk: devices, endpoints and helpers over libelk.so.

The package wraps the C library with `ctypes` (no compiled
extension, standard library only, Python 3.9 or newer). Everything below is importable from
`elk`; the names are the ones of `include/elk.h` in snake_case. See the
[pumping station tutorial](../../docs/user/tutorial/tutorial-start.md) for a walk-through.

## Names

Spaces (`"coil"`, `"discrete"`, `"input"`, `"holding"`, plus `"none"` for an unmapped point), value
types (`"u16"`, `"s16"`, `"u32"`,
`"s32"`, `"f32"`/`"float32"`, `"bool"`, `"u64"`, `"s64"`, `"f64"`/`"float64"`, `"string"`), word
orders (`"high-first"`, `"low-first"`), byte orders (`"big"`, `"little"`), ramp modes (`"wrap"`,
`"bounce"`, `"hold"`), transports (`"tcp"`, `"rtu-tcp"`, `"ascii-udp"`, ...) and the other
enumerations are accepted as strings (case-insensitive, `-` or `_`), as the enum members, or as
plain ints. Anything else raises ElkError listing the valid names.

## Library lookup

The library is searched in this order: the `ELK_LIB` path (an error if it fails to load, no
fallback), a `libelk.so` inside the package (`make python` puts it there), `libelk.so` at
the checkout root when running from `python/`, then `ctypes.util.find_library("elk")`. The
import fails with a message listing what was tried, or when the major.minor version of the
library differs from the package. library_version() returns the version of the loaded library.

## Errors

Every failure raises ElkError with the message of `elk_last_error`; a failure of the C library
also sets `ElkError.status`. Invalid arguments (a name that is not valid, a number out of
range, a closed context) raise it too, before the C library is called.

## Threading

The C library is thread-safe per context; every Context, Device and Endpoint method also takes one
re-entrant Python lock per context, which guards the package's own state (closed handles, hook
registries, the background thread): once an endpoint runs with Endpoint.start(), any thread may read and
write device values. Endpoint.stop() takes no lock. Logging is process-wide (set_log_sink()).

## C equivalents

The classes mirror `elk.h`: Context is `elk_create`/`elk_destroy`, Context.load_config
`elk_load_config`, Context.add_device/find_device `elk_add_device`/`elk_find_device`,
Device.add_point `elk_device_add_point`, Device.read/write `elk_device_read/write` (raw
registers), Device.get_value/set_value `elk_device_get_value/set_value` (decoded), Device.get_point_value/set_point_value `elk_device_get_point_value/set_point_value` (decoded, by name),
Device.set_access_hook
`elk_device_set_access_hook`, Device.set_written_hook `elk_device_set_written_hook`,
Device.point_on_read/point_on_write `elk_point_on_read`/`elk_point_on_write`, Device.set_mqtt_prefix `elk_device_set_mqtt_prefix`, Device.add_function `elk_device_add_function`, Device.set_fault/clear_fault `elk_device_set_fault`/`elk_device_clear_fault`, Device.set_custom_fault/clear_custom_fault/custom_faults `elk_device_set_custom_fault`/`elk_device_clear_custom_fault`/`elk_device_custom_fault_at`, Device.info `elk_device_info`, Device.points `elk_device_point_at`, Device.actions `elk_device_action_at`, Device.set_action_param/get_action_param `elk_device_set_action_param`/`elk_device_get_action_param`, Context.serve
`elk_endpoint_create`, Context.serve_config `elk_endpoint_create_from_config`, Context.config_endpoint_faults `elk_config_endpoint_fault`, Endpoint.step/run/stop/close
`elk_endpoint_step/run/stop/close`, Endpoint.metrics `elk_endpoint_metrics`, Endpoint.set_frame_hook `elk_endpoint_set_frame_hook`, Endpoint.set_connection_hook `elk_endpoint_set_connection_hook`, Endpoint.set_fault/clear_fault `elk_endpoint_set_fault`/`elk_endpoint_clear_fault`, probe `elk_probe`,
Client `elk_client_*` (a Modbus master, independent of every Context), decode_frame `elk_decode_frame`, rtu_timing `elk_rtu_timing` and the set_log_* functions `elk_set_log_level/format/sink`.

## Limits

Linux only (on Windows it works inside WSL2). The limits of the C API apply: 16 devices and 8
endpoints per context, an endpoint serves exactly the devices that list its id (config
`(endpoints ...)` or `Device.add_endpoint`), and machines
and faults can only be defined in config files. A TLS endpoint needs a library built with TLS. The
package installs no signal handlers. The wheel
contains a native library, so build and install it on the machine that runs the tests.
"""
from __future__ import annotations

import asyncio
import concurrent.futures
import contextlib
import ctypes
import math
import dataclasses
import enum
import functools
import inspect
import json
import os
import re
import tempfile
import threading
import time
import traceback
from dataclasses import dataclass, field
from typing import Any, Callable, Dict, Iterator, List, Mapping, NamedTuple, Optional, Sequence, Tuple, Union

from . import _lib
from ._lib import lib

class ElkError(Exception):
    """@brief A failed elk call.

    Raised for every error of the library and for invalid arguments.
    @param message The message of `elk_last_error`, or a description of the invalid argument.
    @param status The Status the C library reported, else None for an invalid argument.
    """

    def __init__(self, message: str, status: Optional["Status"] = None):
        super().__init__(message)
        self.status = status


class Space(enum.IntEnum):
    """@brief The four Modbus tables of a device, plus NONE for an unmapped point.
    """
    ## Read/write bits.
    COIL = 0
    ## Read-only bits.
    DISCRETE = 1
    ## Read-only 16-bit registers.
    INPUT = 2
    ## Read/write 16-bit registers.
    HOLDING = 3
    ## No Modbus mapping: the point keeps its value in itself; address-based reads and writes and
    ## Modbus clients cannot reach it; use get_point_value() and set_point_value(). add_point() uses it for a point with neither `modbus` nor
    ## `space`/`address`.
    NONE = 4


class AccessKind(enum.IntEnum):
    """@brief Whether a client access reads or writes.
    """
    ## A read request.
    READ = 0
    ## A write request.
    WRITE = 1


class AccessTarget(enum.IntEnum):
    """@brief What a client access touches; see Access.
    """
    ## A coil, discrete, input or holding table.
    TABLE = 0
    ## A file record (FC 14, 15).
    FILE_RECORD = 1
    ## A FIFO queue (FC 18).
    FIFO = 2
    ## A CANopen object (FC 2B/0D).
    CANOPEN = 3


class ValueType(enum.IntEnum):
    """@brief How a point's registers are decoded; `F32` and `F64` have the config names `FLOAT32` and `FLOAT64` as aliases.
    """
    ## Unsigned 16-bit, one register.
    U16 = 0
    ## Signed 16-bit, one register.
    S16 = 1
    ## Unsigned 32-bit, two registers.
    U32 = 2
    ## Signed 32-bit, two registers.
    S32 = 3
    ## IEEE 754 single, two registers.
    F32 = 4
    ## Alias of F32.
    FLOAT32 = 4  # alias of F32, as in the config file
    ## One bit (coils and discrete inputs).
    BOOL = 5
    ## Unsigned 64-bit, four registers.
    U64 = 6
    ## Signed 64-bit, four registers.
    S64 = 7
    ## IEEE 754 double, four registers.
    F64 = 8
    ## Alias of F64.
    FLOAT64 = 8  # alias of F64, as in the config file
    ## ASCII text in `length` registers (holding and input, static only).
    STRING = 9


class WordOrder(enum.IntEnum):
    """@brief Order of the registers of a 32 or 64-bit point.
    """
    ## The high word is at the lower address.
    HIGH_FIRST = 0
    ## The low word is at the lower address.
    LOW_FIRST = 1


class ByteOrder(enum.IntEnum):
    """@brief Order of the two bytes inside every register of a point; with WordOrder it gives the ABCD, CDAB, BADC and DCBA layouts.
    """
    ## High byte first in every register.
    BIG = 0
    ## The two bytes of every register swapped.
    LITTLE = 1


class RampMode(enum.IntEnum):
    """@brief What a ramp does when it reaches its end.
    """
    ## Jump back to the start after the end.
    WRAP = 0
    ## Turn around at the ends.
    BOUNCE = 1
    ## Stay at the end.
    HOLD = 2


class ClockField(enum.IntEnum):
    """@brief The wall-clock field a clock point shows.
    """
    ## Calendar year.
    YEAR = 0
    ## Month, 1-12.
    MONTH = 1
    ## Day of month.
    DAY = 2
    ## Day of week.
    WEEKDAY = 3
    ## Hour, 0-23.
    HOUR = 4
    ## Minute, 0-59.
    MINUTE = 5
    ## Second, 0-59.
    SECOND = 6
    ## Seconds since the Unix epoch (needs 32 bits, always UTC).
    UNIX = 7


class Transport(enum.IntEnum):
    """@brief The transport of an endpoint, a client or a remote. The names are the config's transport names (`"rtu-tcp"` is `RTU_TCP`).
    """
    ## Modbus TCP (MBAP), optionally TLS.
    TCP = 0
    ## RTU on a new PTY; see Endpoint.pty_name.
    RTU_PTY = 1
    ## RTU on the serial device `path`.
    RTU_DEVICE = 2
    ## RTU frames over TCP.
    RTU_TCP = 3
    ## ASCII on a new PTY; see Endpoint.pty_name.
    ASCII_PTY = 4
    ## ASCII on the serial device `path`.
    ASCII_DEVICE = 5
    ## ASCII frames over TCP.
    ASCII_TCP = 6
    ## RTU on an open byte-stream fd you own.
    RTU_FD = 7
    ## ASCII on an open byte-stream fd you own.
    ASCII_FD = 8
    ## Modbus UDP: one MBAP ADU per datagram.
    UDP = 9
    ## One CRLF-terminated ASCII frame per datagram.
    ASCII_UDP = 10
    ## One RTU frame per UDP datagram.
    RTU_UDP = 11
    ## MQTT 3.1.1 publisher to a broker; a remote transport (`(remote ... (transport mqtt))` or
    ## Context.add_remote() with transport MQTT), never an endpoint or client transport.
    MQTT = 12


class Parity(enum.IntEnum):
    """@brief Serial line parity; mark and space need CMSPAR support.
    """
    ## No parity.
    NONE = 0
    ## Even parity.
    EVEN = 1
    ## Odd parity.
    ODD = 2
    ## Mark parity.
    MARK = 3
    ## Space parity.
    SPACE = 4


class Rs485(enum.IntEnum):
    """@brief How a serial line is switched between receiving and transmitting on an RS-485 bus.

    Most USB adapters switch by themselves and need `OFF`.
    """
    ## Nothing: the adapter or the wiring handles the direction.
    OFF = 0
    ## The serial driver toggles RTS around each transmission (Linux TIOCSRS485, Windows RTS toggle); fails if the driver has no RS-485 support.
    KERNEL = 1
    ## Elk toggles RTS itself, or calls `Rs485Options.set_rts`: assert, wait the delay before, send, wait until the last bit has left the UART, wait the delay after, release.
    RTS = 2


@dataclass
class Rs485Options:
    """@brief RS-485 direction control of a serial line (`rs485=` of EndpointOptions, Client, AsyncClient and Context.add_remote).
    @param mode An Rs485 or its name (`"off"`, `"kernel"`, `"rts"`); only serial transports accept anything but off.
    @param rts_active_low With the kernel and rts modes: False asserts RTS while sending (the usual wiring), True while receiving; Windows supports only False in the kernel mode.
    @param rts_delay_before_us 0 to 100000, RTS to the first bit. The kernel mode rounds it up to whole milliseconds (Windows supports only 0); the rts mode is exact.
    @param rts_delay_after_us 0 to 100000, last bit to RTS release; like the delay before.
    @param set_rts With the rts mode only: `set_rts(transmit)` is called instead of driving the RTS line, with True to enable the transmitter and False to receive (`rts_active_low` is not applied to it). It runs inside the endpoint or client step with the context lock held: it must return quickly and must not call into the same Context. An exception it raises is printed with its traceback. It is not reported back by `Endpoint.options`.
    """
    mode: Union[str, int, Rs485] = Rs485.OFF
    rts_active_low: bool = False
    rts_delay_before_us: int = 0
    rts_delay_after_us: int = 0
    set_rts: Optional[Callable[[bool], None]] = None

    def _to_c(self):
        """Returns the C struct; the callback object it points to lives as long as this instance."""
        c = _lib.Rs485OptionsC()
        c.mode = int(_coerce(Rs485, self.mode, "rs485 mode"))
        c.rts_active_low = bool(self.rts_active_low)
        c.rts_delay_before_us = _u(self.rts_delay_before_us, "rts_delay_before_us", 1 << 32)
        c.rts_delay_after_us = _u(self.rts_delay_after_us, "rts_delay_after_us", 1 << 32)
        if self.set_rts is not None:
            if not callable(self.set_rts):
                raise ElkError(f"set_rts must be callable or None, got {self.set_rts!r}")
            hook = self.set_rts
            cached = getattr(self, "_rts_ref", None)
            if cached is None or cached[0] is not hook:
                def trampoline(_user, transmit):
                    try:
                        hook(bool(transmit))
                    except BaseException:  # an exception must not unwind into C
                        traceback.print_exc()

                cached = (hook, _lib.RTS_FN(trampoline))
                self._rts_ref = cached
            c.set_rts = cached[1]
        return c

    @classmethod
    def _from_c(cls, c) -> "Rs485Options":
        return cls(Rs485(c.mode), bool(c.rts_active_low), c.rts_delay_before_us, c.rts_delay_after_us)


class TlsVersion(enum.IntEnum):
    """@brief Minimum TLS version of a TLS endpoint.
    """
    ## TLS 1.2 (`"1.2"`).
    V1_2 = 0
    ## TLS 1.3 (`"1.3"`).
    V1_3 = 1


class FaultKind(enum.IntEnum):
    """@brief The kinds of fault a device can have; see DeviceInfo.faults.
    """
    ## Delay the response.
    DELAY = 0
    ## Send no response.
    DROP = 1
    ## Answer with a protocol error (Modbus: an exception response, default code 04).
    ERROR = 2
    ## Corrupt the response.
    CORRUPT = 3
    ## Drop the response and close the client (TCP-family).
    DISCONNECT = 4
    ## Reset the device state after the response (on an endpoint: restart the endpoint, see Endpoint.set_fault()).
    RESTART = 5
    ## Turn successful FC 02/04 reads into exception 04.
    SENSOR_DISCONNECT = 6


class CorruptMode(enum.IntEnum):
    """@brief How a `corrupt` fault damages the response; see Device.set_fault().
    """
    ## Flip one byte of the response PDU.
    PDU = 0
    ## Flip one register value before it is encoded.
    REGISTER = 1
    ## Damage the CRC or LRC (serial and RTU/ASCII-over-IP modes only).
    CHECKSUM = 2


class FaultTargetKind(enum.IntEnum):
    """@brief What a custom fault acts on; see FaultTarget.
    """
    ## The whole device; the fault's own filters choose the requests.
    DEVICE = 0
    ## One configured point; only requests touching it match.
    POINT = 1


class Status(enum.IntEnum):
    """@brief Why a call of the C library failed; see ElkError.status. Every part of the library (endpoints,
    clients, probes, the frame decoder) reports one of these codes; result_name() gives the C constant's name.
    """
    ## No error.
    OK = 0
    ## Bad options, no devices, or a limit reached.
    INVALID = 1
    ## The serial device or PTY could not be opened.
    SERIAL = 2
    ## The port could not be bound.
    LISTEN = 3
    ## A config file could not be read or is invalid.
    CONFIG = 4
    ## Not in this build or on this platform: config support, TLS, serial lines.
    UNSUPPORTED = 5
    ## The memory is exhausted (an arena, or the output buffer of decode_frame()).
    NOMEM = 6
    ## Connect, send, receive or wait failed, or the peer closed the connection (clients, probe()).
    IO = 7
    ## No reply within the timeout (after the retries).
    TIMEOUT = 8
    ## A client got a Modbus exception reply; see ModbusException.
    EXCEPTION = 9
    ## A malformed reply, or one that does not answer the request (elk_decode_frame(): a malformed frame, which decode_frame() reports in its result instead).
    FRAME = 10
    ## Not an error: a stepwise operation is not finished yet (internal; no call returns it).
    PENDING = 11


class LogLevel(enum.IntEnum):
    """@brief Verbosity of the library's log; see set_log_level().
    """
    ## Everything.
    DEBUG = 0
    ## Start, stop and client events.
    INFO = 1
    ## Warnings and errors only.
    WARN = 2
    ## Nothing.
    OFF = 3


class LogFormat(enum.IntEnum):
    """@brief Layout of the library's log lines; see set_log_format().
    """
    ## Human-readable lines.
    TEXT = 0
    ## One JSON object per line.
    JSON = 1


class Framing(enum.IntEnum):
    """@brief The ADU format of a captured frame; see decode_frame().
    """
    ## Detect it from the bytes.
    AUTO = 0
    ## Modbus TCP/UDP: 7-byte MBAP header and PDU.
    MBAP = 1
    ## Address, PDU, CRC (low byte first).
    RTU = 2
    ## `:`, hex of address, PDU and LRC, CR LF.
    ASCII = 3


class Direction(enum.IntEnum):
    """@brief Whether a captured PDU is a request or a response; see decode_frame().
    """
    ## Infer it from the length and the byte count.
    AUTO = 0
    ## A request.
    REQUEST = 1
    ## A response.
    RESPONSE = 2




def _coerce(cls, value, what):
    """Accepts a member, its int value or a name such as "rtu-tcp", "f32" or "high-first"."""
    if isinstance(value, cls):
        return value
    if isinstance(value, str):
        key = value.strip().upper().replace("-", "_").replace(".", "_")
        if key[:1].isdigit():
            key = "V" + key
        try:
            return cls[key]
        except KeyError:
            pass
    elif isinstance(value, int) and not isinstance(value, bool):
        try:
            return cls(value)
        except ValueError:
            pass
    names = ", ".join(m.name.lower().replace("_", "-") for m in cls)
    raise ElkError(f"invalid {what} {value!r} (expected one of: {names})")


def _coerce_choice(value, choices, what):
    if isinstance(value, str) and value.strip().lower() in choices:
        return value.strip().lower()
    raise ElkError(f"invalid {what} {value!r} (expected one of: {', '.join(choices)})")


def _u(value, what, limit):
    if isinstance(value, bool) or not isinstance(value, int) or not 0 <= value < limit:
        raise ElkError(f"{what} must be an integer from 0 to {limit - 1}, got {value!r}")
    return value


def _text(value: Optional[str]) -> Optional[bytes]:
    return None if value is None else os.fsencode(value)


_UNSET = object()  # "keyword not given", for add_point's type default


def _decode(value: Optional[bytes]) -> Optional[str]:
    return None if value is None else os.fsdecode(value)


def _protocol_ids_c(ids: "ProtocolIds") -> "_lib.ProtocolIdsC":
    """Fills the ctypes mirror of elk_protocol_ids_t."""
    c = _lib.ProtocolIdsC()
    modbus = ids.modbus or ModbusId()
    c.modbus.space = int(_coerce(Space, modbus.space, "space"))
    c.modbus.address = _u(modbus.address, "address", 1 << 32)
    if ids.mqtt is not None:
        if not isinstance(ids.mqtt, str):
            raise ElkError(f"mqtt must be a string or None, got {ids.mqtt!r}")
        c.mqtt = ids.mqtt.encode("utf-8")
    return c


@dataclass
class Access:
    """@brief A Modbus client access handed to a Device access hook, a per-point callback or a
    custom fault handler.

    Check `target` first: an access hook written for tables is also called for file records, FIFO
    queues and CANopen objects; a point callback only sees tables.
    @param kind READ or WRITE.
    @param space The table (for other targets, the table of the function code, usually HOLDING).
    @param address First address. FILE_RECORD: the first record. FIFO: the queue address. CANOPEN: the byte offset.
    @param count Registers or bits; FILE_RECORD: the records; CANOPEN: the bytes.
    @param values For writes of a table or a file record, the raw values about to be stored (bits as 0/1); for reads, None.
    @param function_code The Modbus function code of the request.
    @param target What is touched, an AccessTarget (default TABLE).
    @param file FILE_RECORD: the file number.
    @param node CANOPEN: the node id.
    @param index CANOPEN: the object index.
    @param subindex CANOPEN: the object subindex.
    @param data CANOPEN writes: the bytes about to be stored; otherwise None.
    """
    kind: AccessKind
    space: Space
    address: int
    count: int  # registers or bits
    values: Optional[List[int]]  # TABLE/FILE_RECORD writes: the raw values about to be stored (bits as 0/1); reads: None
    function_code: int
    # What is touched. For FILE_RECORD, `address` is the first record and `count` the records; for
    # FIFO, `address` is the queue address; for CANOPEN, `address` is the byte offset and `count` the bytes.
    target: AccessTarget = AccessTarget.TABLE
    file: int = 0  # FILE_RECORD: file number
    node: int = 0  # CANOPEN
    index: int = 0  # CANOPEN
    subindex: int = 0  # CANOPEN
    data: Optional[bytes] = None  # CANOPEN writes: the bytes about to be stored; reads: None


class FrameDirection(enum.IntEnum):
    """@brief Which way a Frame seen by a frame hook was going.
    """
    ## A request frame, before it is validated or decoded.
    RECEIVED = 0
    ## A response frame, before it is written or queued.
    SENT = 1


@dataclass
class Frame:
    """@brief A transport frame handed to an Endpoint frame hook.

    `data` is the frame as it travels on the wire: the MBAP ADU (7-byte header plus PDU) for the
    TCP and UDP transports, the RTU frame (unit id, PDU, CRC) for the RTU transports, the ASCII frame
    from the colon through CR LF for the ASCII transports.
    @param direction RECEIVED or SENT.
    @param transport The Transport of the endpoint.
    @param peer The client as in the request log line (`"ip:port"`), `""` on a serial byte stream.
    @param data The frame bytes.
    @param capacity The most bytes a replacement may have: 260 (MBAP), 256 (RTU) or 513 (ASCII).
    """
    direction: FrameDirection
    transport: Transport
    peer: str
    data: bytes
    capacity: int


class CloseReason(enum.IntEnum):
    """@brief Why a client connection seen by a connection hook closed.
    """
    ## Not a close: the connection opened.
    NONE = 0
    ## The client closed it (end of stream or hang-up).
    PEER = 1
    ## No traffic for the endpoint's idle timeout.
    IDLE_TIMEOUT = 2
    ## A disconnect fault fired.
    DISCONNECT_FAULT = 3
    ## TLS setup failed, or the handshake failed or timed out.
    TLS = 4
    ## The endpoint was closed while the client was connected.
    ENDPOINT_STOP = 5
    ## Socket error, or a protocol violation (bad MBAP header, full receive buffer).
    ERROR = 6
    ## An endpoint `restart` fault fired.
    RESTART_FAULT = 7


@dataclass
class Connection:
    """@brief A client connection opening or closing, handed to an Endpoint connection hook.
    @param connected True when the connection opened, False when it closed.
    @param id Per-endpoint connection id, the same in the open and the close event.
    @param transport The Transport of the endpoint.
    @param peer The client as in the log lines (`"ip:port"`).
    @param reason Why it closed (CloseReason); NONE for an open event.
    """
    connected: bool
    id: int
    transport: Transport
    peer: str
    reason: CloseReason


@dataclass
class Ramp:
    """@brief A point that moves over time: from `from_` to `to` by `step` every `every_ms`.

    Anywhere a Ramp is accepted, a dict works with the key `"from"` in place of `from_`, for
    example `{"from": 0, "to": 100, "step": 10, "every_ms": 1000, "mode": "bounce"}`. Like the
    config's `(ramp ...)`, `step` defaults to 1 and `every_ms` to 1000.
    @param from_ Start value.
    @param to End value.
    @param step Amount added at every step; 1 by default.
    @param every_ms Milliseconds between two steps; 1000 by default.
    @param mode A RampMode or its name: `"wrap"` (default), `"bounce"` or `"hold"`.
    """
    from_: float
    to: float
    step: float = 1.0
    every_ms: int = 1000
    mode: Union[str, int, RampMode] = "wrap"

    @classmethod
    def of(cls, value: Union["Ramp", Dict[str, Any]]) -> "Ramp":
        """@brief Returns `value` as a Ramp.
        @param value A Ramp, or a dict with the keys of its fields (`"from"` for `from_`).
        @return The Ramp.
        @throws ElkError If the dict has missing or unknown keys, or the value is neither.
        """
        if isinstance(value, Ramp):
            return value
        if not isinstance(value, dict):
            raise ElkError(f"ramp must be a Ramp or a dict, got {value!r}")
        data = dict(value)
        if "from" in data:
            data["from_"] = data.pop("from")
        try:
            return cls(**data)
        except TypeError as exc:
            raise ElkError(f"invalid ramp: {exc}") from None


def _from_dict(cls, value, what):
    if isinstance(value, cls):
        return value
    if not isinstance(value, dict):
        raise ElkError(f"{what} must be a {cls.__name__} or a dict, got {value!r}")
    try:
        return cls(**value)
    except TypeError as exc:
        raise ElkError(f"invalid {what}: {exc}") from None


@dataclass
class Sine:
    """@brief A point that follows a sine wave of the time since the device started.

    The value is `offset + amplitude * sin(2 pi t / period + phase)`. Anywhere a Sine is accepted a
    dict with the same keys works.
    @param offset Centre value.
    @param amplitude Peak distance from the centre.
    @param period_ms Milliseconds per cycle, 1-86400000.
    @param phase_deg Starting angle in degrees.
    """
    offset: float
    amplitude: float
    period_ms: int
    phase_deg: float = 0.0


@dataclass
class Lag:
    """@brief A first-order lag: the point closes 63% of the distance to its goal every `tau_ms`.

    The goal is `gain * target + offset`. Anywhere a Lag is accepted a dict with the same keys works.
    @param target A number, or `(space, address)` to follow the point that starts there (a bit counts as 0 or 1); it cannot be the point itself, and one that does not exist reads as 0.
    @param tau_ms Time constant, 1-86400000.
    @param initial Value at start and after a restart; None starts at the goal.
    @param gain Multiplier of the target.
    @param offset Added to `gain * target`.
    """
    target: Union[float, Tuple[Union[str, int, Space], int]]
    tau_ms: int
    initial: Optional[float] = None
    gain: float = 1.0
    offset: float = 0.0


@dataclass
class Noise:
    """@brief Noise on a static, ramp, sine or lag value (registers only).

    The sample is a fixed function of the unit id, the point's position and the time, so it is
    reproducible. Anywhere a Noise is accepted a dict with the same keys works.
    @param amplitude Uniform: the value moves within +-amplitude; gaussian: the standard deviation (limited to +-4 times it). 0 or more.
    @param every_ms A new sample every this many milliseconds, 1-86400000.
    @param distribution `"uniform"` (default) or `"gaussian"`.
    """
    amplitude: float
    every_ms: int = 1000
    distribution: str = "uniform"


@dataclass
class Degradation:
    """@brief Sensor ageing: the value drifts, gets noisier, sticks and finally fails.

    Times are milliseconds since the device started, so a restart repairs the sensor. At least one
    effect is required; coils and discrete inputs support `stuck_after_ms` and `fail_after_ms` only.
    Anywhere a Degradation is accepted a dict with the same keys works.
    @param after_ms Drift and noise growth start here.
    @param drift_per_hour Added to the value per hour after `after_ms`.
    @param noise_growth_per_hour Added to the noise amplitude per hour after `after_ms`; 0 or more.
    @param stuck_after_ms From here on the value stays as it was; None for never.
    @param fail_after_ms From here on client reads of the point answer exception 04; None for never.
    """
    after_ms: int = 0
    drift_per_hour: float = 0.0
    noise_growth_per_hour: float = 0.0
    stuck_after_ms: Optional[int] = None
    fail_after_ms: Optional[int] = None


@dataclass
class FaultInfo:
    """@brief One fault of a device as the config defined it; see DeviceInfo.faults.
    @param scheduled True when the fault fires on a schedule rather than by percent.
    @param percent Percent of requests it affects (percent faults).
    @param delay_ms Delay of a `delay` fault, in milliseconds.
    @param code Code of an `error` fault, 0 when it uses the protocol default.
    """
    scheduled: bool
    percent: int
    delay_ms: int
    code: int


@dataclass
class FaultTarget:
    """@brief What a custom fault acts on; build it with FaultTarget.device() or FaultTarget.point().
    @param kind DEVICE or POINT.
    @param space POINT: the table of the point; None for DEVICE.
    @param address POINT: the first address of the point; 0 for DEVICE.
    """
    kind: FaultTargetKind = FaultTargetKind.DEVICE
    space: Optional[Space] = None
    address: int = 0

    @classmethod
    def device(cls) -> "FaultTarget":
        """@brief The whole device (the default); the fault's own filters choose the requests.
        @return A DEVICE target.
        """
        return cls()

    @classmethod
    def point(cls, space, address: int) -> "FaultTarget":
        """@brief One configured point, named by its table and first address; only requests touching it match.
        @param space A Space or its name.
        @param address The first address of the point (not an address inside it).
        @return A POINT target.
        """
        return cls(FaultTargetKind.POINT, _coerce(Space, space, "table"), address)


@dataclass
class CustomFault:
    """@brief A custom fault of a device as set by Device.set_custom_fault(); see Device.custom_faults().
    @param name Name, unique on the device.
    @param handler The handler given to set_custom_fault(); None for a fault that did not come from it.
    @param target What the fault acts on.
    @param percent Chance per matching request, 0-100 (100 with `every` or `schedule`).
    @param every 0, or N: of each N consecutive matching requests the first `fire` fire.
    @param fire How many of each `every` requests fire.
    @param schedule A list of `(after_ms, count)` steps; empty when the fault is not scheduled.
    @param function_codes Function codes the fault applies to; empty means all.
    @param address The `(first, last)` address range a device-target request must overlap, or None.
    """
    name: str
    handler: Optional[Callable[..., Any]] = None
    target: FaultTarget = field(default_factory=FaultTarget)
    percent: int = 100
    every: int = 0
    fire: int = 1
    schedule: List[Tuple[int, int]] = field(default_factory=list)
    function_codes: List[int] = field(default_factory=list)
    address: Optional[Tuple[int, int]] = None


@dataclass
class FunctionInfo:
    """@brief A function of a device (config `(function ...)`, or Device.add_function()).
    @param name Its name.
    @param modbus Its Modbus function code, 1-127; 0 when Modbus does not reach it.
    """
    name: str
    modbus: int


class CallKind(enum.IntEnum):
    """@brief The protocol a Call came in on; it tells which member of the Call is set.
    """
    ## A Modbus request, in `Call.modbus`.
    MODBUS = 0


@dataclass
class ModbusCall:
    """@brief A Modbus request to a function.
    @param unit_id Unit id of the request (the device's own, the one an any-unit device received, or 0 for a broadcast).
    @param function_code The function code, 1-127.
    @param data The request data: the bytes after the function code.
    """
    unit_id: int
    function_code: int
    data: bytes


@dataclass
class Call:
    """@brief One call of a function: the protocol it came in on and what the client sent.
    @param kind The protocol; read the member that matches it.
    @param function Name of the called function.
    @param modbus The request when `kind` is `CallKind.MODBUS`, otherwise None.
    """
    kind: CallKind
    function: str
    modbus: Optional[ModbusCall] = None


@dataclass
class BuildFunction:
    """@brief A function of a BuildDevice, like `Device.add_function()`.
    @param name The function's name: lowercase letters, digits and '-'.
    @param callback `callback(call)`, see `Device.add_function()`.
    @param modbus The Modbus function code, 1-127.
    """
    name: str
    callback: Callable[["Call"], Union[bytes, int, None]]
    modbus: int = 0


@dataclass
class ModbusId:
    """@brief The Modbus id of a device or a point.
    @param space The table of a point; `Space.NONE` for a device or an unmapped point.
    @param address The unit id of a device (0-255), or the first address of a point.
    """
    space: Space = Space.NONE
    address: int = 0


@dataclass
class ProtocolIds:
    """@brief The ids of a device or a point, one per protocol.
    @param modbus The Modbus id: a unit id for a device, a table and address for a point.
    @param mqtt The MQTT topic prefix of a device, or the topic of a point; None for none.
    """
    modbus: ModbusId = field(default_factory=ModbusId)
    mqtt: Optional[str] = None

    @classmethod
    def device(cls, unit_id: int, mqtt: Optional[str] = None) -> "ProtocolIds":
        """@brief The ids of a device: a Modbus unit id and an optional MQTT prefix.
        @param unit_id Modbus unit id, 0-255.
        @param mqtt MQTT topic prefix of the device's points, or None.
        @return The ids.
        """
        return cls(ModbusId(Space.NONE, _u(unit_id, "unit_id", 256)), mqtt)

    @classmethod
    def point(cls, space: Union[Space, str], address: int = 0,
              mqtt: Optional[str] = None) -> "ProtocolIds":
        """@brief The ids of a point: an optional Modbus mapping and an optional MQTT topic.
        @param space Table of the point, or `Space.NONE` for an unmapped point.
        @param address First address in that table, 0-65535; ignored when unmapped.
        @param mqtt MQTT topic of the point, or None.
        @return The ids.
        """
        table = _coerce(Space, space, "space") if space is not None else Space.NONE
        address = 0 if table == Space.NONE else _u(address, "address", 65536)
        return cls(ModbusId(table, address), mqtt)


@dataclass
class PointInfo:
    """@brief The layout of one point, from Device.points().
    @param space The table.
    @param address First address.
    @param type How the registers are decoded.
    @param word_order Word order of a 32 or 64-bit point.
    @param byte_order Byte order inside every register.
    @param length Registers of a string point, else 0.
    @param read_only True when Modbus writes to the point are refused.
    @param note The note of the point; empty when none.
    @param kind How the value behaves: `"static"`, `"ramp"`, `"clock"`, `"sine"`, `"lag"`, `"model"` (a static value with noise or degradation) or `"machine"`.
    @param sine The Sine parameters of a sine point, else None.
    @param lag The Lag parameters of a lag point, else None.
    @param noise The Noise of the point, None when it has none.
    @param degradation The Degradation of the point, None when it has none.
    @param readable True when the point answers Modbus client reads (FC 01-04); always False for an unmapped point.
    @param name The point name; None when unnamed.
    @param mqtt_topic The MQTT topic of the point, relative to the device prefix; None when it is not published.
    @param unit The unit of the point (`"degC"`); empty when none.
    @param range `(min, max)` of the point; None when it has no range.
    """
    space: Space
    address: int
    type: ValueType
    word_order: WordOrder
    byte_order: ByteOrder
    length: int
    read_only: bool
    note: str = ""
    kind: str = "static"
    sine: Optional[Sine] = None
    lag: Optional[Lag] = None
    noise: Optional[Noise] = None
    degradation: Optional[Degradation] = None
    readable: bool = False
    name: Optional[str] = None
    mqtt_topic: Optional[str] = None
    unit: str = ""
    range: Optional[Tuple[float, float]] = None


@dataclass
class ActionInfo:
    """@brief One point action of a device, from Device.actions().
    @param space The table of the point the action is attached to.
    @param address Address of that point.
    @param event `"read"` (`on-read`) or `"write"` (`on-write`).
    @param name The `define-action` name; `""` for an inline body.
    @param params The parameters with their current values: a bool for a boolean parameter, else a float.
    """
    space: Space
    address: int
    event: str
    name: str
    params: Dict[str, Union[bool, float]]


@dataclass
class DeviceInfo:
    """@brief What Device.info() returns.
    @param name Device name.
    @param unit_id Unit id.
    @param any_unit True when the device also answers unit ids no other device has.
    @param point_counts Number of points per table, keyed `"coil"`, `"discrete"`, `"input"`, `"holding"`.
    @param faults The configured faults only, keyed by kind name (for example `"delay"`, `"sensor-disconnect"`).
    @param functions The device's functions.
    @param gateway Name of the remote the device forwards every request to (Device.set_gateway()); None for an ordinary device.
    @param gateway_unit Unit id sent to that remote; 0 means the unit of each request.
    """
    name: str
    unit_id: int
    any_unit: bool
    point_counts: Dict[str, int]
    faults: Dict[str, FaultInfo]
    functions: List[FunctionInfo]
    gateway: Optional[str] = None
    gateway_unit: int = 0


@dataclass
class RemoteInfo:
    """@brief State and counters of one remote (a PLC the context is the master of), from Context.remotes.
    @param name Name the actions use, for example `"plc"`.
    @param endpoint Where it is, for example `"tcp 127.0.0.1:4242"`.
    @param unit_id Unit id of calls that do not name one.
    @param ok True while the last request got a reply (a Modbus exception counts).
    @param age_ms Milliseconds since that reply; None before the first one.
    @param sent Requests started.
    @param replied Requests answered without an exception.
    @param failed Timeouts, connection errors, malformed replies and exceptions.
    @param dropped Requests refused because the queue (16) was full.
    @param queued Requests waiting behind the one in flight.
    @param last_error Why the last failed request failed; `""` when it did not.
    """
    name: str
    endpoint: str
    unit_id: int
    ok: bool
    age_ms: Optional[int]
    sent: int
    replied: int
    failed: int
    dropped: int
    queued: int
    last_error: str

    @classmethod
    def _from_c(cls, c) -> "RemoteInfo":
        return cls(c.name.decode(errors="replace"), c.endpoint.decode(errors="replace"), c.unit_id,
                   bool(c.ok), c.age_ms if c.has_replied else None, c.sent, c.replied, c.failed,
                   c.dropped, c.queued, c.last_error.decode(errors="replace"))


@dataclass
class EndpointOptions:
    """@brief Endpoint settings, with the defaults of a config file: TCP on `127.0.0.1:1502`.

    The fields are those of `elk_endpoint_options_t` in snake_case. Fields a transport does not use are
    ignored. Strings are encoded for the duration of the C call and copied by the library. A field
    holding an enum accepts the member, its name or its int. See the configuration reference for the
    meaning of each in a config file.
    @param transport Transport: a Transport or its name (`"tcp"`, `"rtu-tcp"`, `"ascii-tcp"`, `"udp"`, `"rtu-udp"`, `"ascii-udp"`, the PTY, device and fd transports).
    @param address TCP-family and UDP transports: address to listen on; `"0.0.0.0"` opts in to remote access.
    @param port TCP-family and UDP transports; 0 asks serve() for a free loopback port; 802 by convention with TLS.
    @param path `*_DEVICE` transports: the serial device.
    @param fd `*_FD` transports: an open byte-stream fd you own; the library never closes it.
    @param seed Seed of the fault dice; 0 is a fixed default.
    @param idle_timeout_ms TCP-family transports: drop idle clients after this; 0 never.
    @param frame_gap_ms RTU transports: inter-frame gap override; 0 derives it from the baud rate.
    @param baud RTU timing and serial speed; 0 unknown.
    @param strict_t15 RTU byte streams: discard frames with a t1.5 gap.
    @param broadcast_execute RTU transports: run unit-0 requests (still no reply).
    @param data_bits Serial: 7 or 8 (RTU always uses 8).
    @param parity Serial: a Parity or its name.
    @param stop_bits Serial: 1 or 2.
    @param tls_enabled TCP transport only; needs a library built with TLS.
    @param tls_handshake_timeout_ms Close unfinished TLS handshakes after this many milliseconds.
    @param tls_certificate Server certificate chain, PEM file.
    @param tls_private_key Server private key, PEM file.
    @param tls_ca_certificate CA used to verify clients; None does not verify them.
    @param tls_require_client_certificate Reject clients without a certificate.
    @param tls_min_version A TlsVersion or its name (`"1.2"`, `"1.3"`).
    @param tls_ciphers_1_2 TLS 1.2 cipher list; None is the OpenSSL default.
    @param tls_ciphersuites_1_3 TLS 1.3 cipher suites; None is the OpenSSL default.
    @param http_address Address of the HTTP endpoint (`/healthz`, `/readyz`, `/metrics`); None turns it off.
    @param http_port Port of that endpoint; used when `http_address` is set.
    @param http_control Serve the runtime control API under `/api/` (needs the endpoint; no authentication, keep it on loopback).
    @param http_ui Serve the web UI on `/` (needs the endpoint; implies `http_control`).
    @param http_allowed_hosts Extra Host names `/api/` and the UI accept (loopback and the endpoint address always pass): a comma-separated string or a list of at most 8 names.
    @param id Names the endpoint (at most 31 bytes, unique in the context; required and non-empty); it serves the devices that list it with `Device.add_endpoint`.
    @param char_timing RTU byte streams: date every character so t1.5 and t3.5 are measured between characters, and send replies at the line rate when the handle is not a real serial port; needs `baud` (a device may take it from the tty); supersedes `strict_t15`.
    @param rs485 `*_DEVICE` transports only: RS-485 direction control, an Rs485Options; other transports reject anything but mode off.
    """
    transport: Union[str, int, Transport] = Transport.TCP
    address: Optional[str] = "127.0.0.1"
    port: int = 1502
    path: Optional[str] = None
    fd: int = -1
    seed: int = 0
    idle_timeout_ms: int = 0
    frame_gap_ms: int = 0
    baud: int = 0
    strict_t15: bool = False
    broadcast_execute: bool = False
    data_bits: int = 8
    parity: Union[str, int, Parity] = Parity.NONE
    stop_bits: int = 1
    tls_enabled: bool = False
    tls_handshake_timeout_ms: int = 10000
    tls_certificate: Optional[str] = None
    tls_private_key: Optional[str] = None
    tls_ca_certificate: Optional[str] = None
    tls_require_client_certificate: bool = True
    tls_min_version: Union[str, int, TlsVersion] = TlsVersion.V1_2
    tls_ciphers_1_2: Optional[str] = None
    tls_ciphersuites_1_3: Optional[str] = None
    http_address: Optional[str] = None
    http_port: int = 9102
    http_control: bool = False
    http_ui: bool = False
    http_allowed_hosts: Union[None, str, Sequence[str]] = None
    id: Optional[str] = None
    char_timing: bool = False
    rs485: Rs485Options = field(default_factory=Rs485Options)

    def _to_c(self):
        """Returns (struct, keepalive). The struct points into the bytes objects in keepalive."""
        c = _lib.EndpointOptionsC()
        keep = []
        for f in dataclasses.fields(self):
            value = getattr(self, f.name)
            if f.name == "transport":
                value = int(_coerce(Transport, value, "transport"))
            elif f.name == "parity":
                value = int(_coerce(Parity, value, "parity"))
            elif f.name == "rs485":
                if not isinstance(value, Rs485Options):
                    raise ElkError(f"rs485 must be an Rs485Options, got {value!r}")
                value = value._to_c()
            elif f.name == "tls_min_version":
                value = int(_coerce(TlsVersion, value, "tls_min_version"))
            elif f.name == "http_allowed_hosts":
                if isinstance(value, (list, tuple)):
                    value = ",".join(value)
                if value is not None and not isinstance(value, str):
                    raise ElkError(f"http_allowed_hosts must be a string, a list of strings or None, got {value!r}")
                value = _text(value)
                keep.append(value)
            elif f.name in ("address", "path", "tls_certificate", "tls_private_key",
                            "tls_ca_certificate", "tls_ciphers_1_2", "tls_ciphersuites_1_3",
                            "http_address", "id"):
                if value is not None and not isinstance(value, (str, os.PathLike)):
                    raise ElkError(f"{f.name} must be a string or None, got {value!r}")
                value = _text(None if value is None else os.fspath(value))
                keep.append(value)
            elif f.name in ("port", "http_port"):
                value = _u(value, f.name, 65536)
            elif f.name == "fd":
                if not isinstance(value, int) or isinstance(value, bool):
                    raise ElkError(f"fd must be an integer, got {value!r}")
            elif f.name in ("strict_t15", "broadcast_execute", "tls_enabled",
                            "tls_require_client_certificate", "http_control", "http_ui",
                            "char_timing"):
                value = bool(value)
            else:
                value = _u(value, f.name, 1 << 32)
            setattr(c, f.name, value)
        return c, keep

    @classmethod
    def _from_c(cls, c) -> "EndpointOptions":
        kwargs = {}
        for f in dataclasses.fields(cls):
            value = getattr(c, f.name)
            if f.name == "transport":
                value = Transport(value)
            elif f.name == "parity":
                value = Parity(value)
            elif f.name == "rs485":
                value = Rs485Options._from_c(value)
            elif f.name == "tls_min_version":
                value = TlsVersion(value)
            elif isinstance(value, bytes):
                value = os.fsdecode(value)
            kwargs[f.name] = value
        return cls(**kwargs)


class IdObject(enum.IntEnum):
    """@brief The standard identification objects of FC 43 / 14 (`elk_id_object_kind_t`)."""
    ## Vendor name.
    VENDOR_NAME = 0
    ## Product code.
    PRODUCT_CODE = 1
    ## Major and minor revision.
    MAJOR_MINOR_REVISION = 2
    ## Vendor URL.
    VENDOR_URL = 3
    ## Product name.
    PRODUCT_NAME = 4
    ## Model name.
    MODEL_NAME = 5
    ## User application name.
    USER_APPLICATION_NAME = 6


@dataclass
class BuildDevice:
    """@brief One device of a BuildDesc.

    The fields match `elk_device_options_t`: a name, protocol ids, points, endpoint bindings, device
    faults and `any_unit`. Points are keyword dictionaries for `Device.add_point()`, so every point
    option the Python API already has (ramp, sine, lag, clock, noise, degradation, callbacks, ...)
    works in a build.
    @param name Device name (1 to 63 lowercase letters, digits or "-"); None leaves it unnamed.
    @param ids A ProtocolIds, or a Modbus unit id; 0 by default.
    @param points Point keyword dictionaries, in definition order.
    @param endpoints Ids of the endpoints that serve the device.
    @param faults Device faults by kind name (for example `"delay"`), each a dictionary of
        `Device.set_fault()` options.
    @param any_unit Also answer every unit id that no other device has.
    @param gateway Name of the remote the device forwards every request to, like
        `Device.set_gateway()`; None for an ordinary device. A gateway device has no points.
    @param gateway_unit Unit id sent to that remote; 0 means the unit of each request.
    @param functions BuildFunction entries, added with `Device.add_function()` in order.
    @param custom_faults Keyword dictionaries for `Device.set_custom_fault()`, in order.
    @param file_records `(file, record, values)` entries, like `Device.add_file_record()`.
    @param fifos `(address, values)` entries, like `Device.add_fifo()`.
    @param canopen_objects `(node, index, subindex, data)` entries, like `Device.add_canopen_object()`.
    @param device_id_objects Identification texts by object id: an IdObject, or 128-255 for an extended one.
    @param server_id Server id byte of Report Server ID (FC 17).
    @param run_indicator Run indicator byte of FC 17; None keeps 255 (run).
    @param server_id_additional_data Additional data of FC 17.
    @param exception_status Byte of Read Exception Status (FC 07).
    @param com_status Status word of FC 11 and 12: 0 ready, 65535 busy.
    @param com_event_log Event bytes of Get Comm Event Log (FC 12).
    """
    name: Optional[str] = None
    ids: Union[ProtocolIds, int] = 0
    points: Sequence[Mapping[str, Any]] = ()
    endpoints: Sequence[str] = ()
    faults: Mapping[str, Mapping[str, Any]] = field(default_factory=dict)
    any_unit: bool = False
    gateway: Optional[str] = None
    gateway_unit: int = 0
    functions: Sequence[BuildFunction] = ()
    custom_faults: Sequence[Mapping[str, Any]] = ()
    file_records: Sequence[Tuple[int, int, Sequence[int]]] = ()
    fifos: Sequence[Tuple[int, Sequence[int]]] = ()
    canopen_objects: Sequence[Tuple[int, int, int, bytes]] = ()
    device_id_objects: Mapping[int, str] = field(default_factory=dict)
    server_id: int = 0
    run_indicator: Optional[int] = None
    server_id_additional_data: bytes = b""
    exception_status: int = 0
    com_status: int = 0
    com_event_log: bytes = b""


def _registers(values):
    """@brief A ctypes register array of `values`, and its length."""
    values = [_u(v, "register value", 65536) for v in values]
    return (ctypes.c_uint16 * max(len(values), 1))(*values), len(values)


def _bytes_c(data):
    """@brief A ctypes byte array of `data`, and its length."""
    data = bytes(data)
    return (ctypes.c_uint8 * max(len(data), 1)).from_buffer_copy(data or b"\0"), len(data)


def _device_data_c(spec, d, keep):
    """@brief Fills the tables and identity of a DeviceOptionsC from a BuildDevice; `keep` holds the buffers."""
    records = (_lib.FileRecordC * max(len(spec.file_records), 1))()
    for r, (number, record, values) in zip(records, spec.file_records):
        r.file = _u(number, "file", 65536)
        r.record = _u(record, "record", 65536)
        r.values, count = _registers(values)
        r.count = _u(count, "record count", 65536)
    fifos = (_lib.FifoC * max(len(spec.fifos), 1))()
    for f, (address, values) in zip(fifos, spec.fifos):
        f.address = _u(address, "address", 65536)
        f.values, count = _registers(values)
        f.count = _u(count, "fifo count", 65536)
    objects = (_lib.CanopenObjectC * max(len(spec.canopen_objects), 1))()
    for o, (node, index, subindex, data) in zip(objects, spec.canopen_objects):
        o.node = _u(node, "node", 256)
        o.index = _u(index, "index", 65536)
        o.subindex = _u(subindex, "subindex", 256)
        o.data, length = _bytes_c(data)
        o.length = _u(length, "CANopen length", 65536)
    ids = (_lib.IdObjectC * max(len(spec.device_id_objects), 1))()
    for entry, (number, value) in zip(ids, spec.device_id_objects.items()):
        entry.id = _u(number, "identification object id", 256)
        entry.value = _text(value)
        keep.append(entry.value)
    d.file_records, d.file_record_count = records, len(spec.file_records)
    d.fifos, d.fifo_count = fifos, len(spec.fifos)
    d.canopen_objects, d.canopen_object_count = objects, len(spec.canopen_objects)
    d.device_id_objects, d.device_id_object_count = ids, len(spec.device_id_objects)
    d.server_id_additional_data, d.server_id_additional_data_len = _bytes_c(spec.server_id_additional_data)
    d.com_event_log, d.com_event_log_count = _bytes_c(spec.com_event_log)
    d.server_id = _u(spec.server_id, "server_id", 256)
    d.has_run_indicator = spec.run_indicator is not None
    if spec.run_indicator is not None:
        d.run_indicator = _u(spec.run_indicator, "run_indicator", 256)
    d.exception_status = _u(spec.exception_status, "exception_status", 256)
    d.com_status = _u(spec.com_status, "com_status", 65536)
    keep.extend([records, fifos, objects, ids])


@dataclass
class BuildEndpoint:
    """@brief One endpoint of a BuildDesc.

    The same options as `Context.serve()`, plus the endpoint faults to set once the endpoint runs.
    In C they are the `faults` field of `elk_endpoint_options_t`, which `elk_endpoint_create()`
    applies as well.
    @param options Endpoint settings: an EndpointOptions or a dictionary of its keyword arguments.
    @param faults Endpoint faults by kind name (`"delay"`, `"drop"`, `"disconnect"`, `"corrupt"`
        or `"restart"`), each a dictionary of `Endpoint.set_fault()` options.
    """
    options: Union[EndpointOptions, Mapping[str, Any]] = field(default_factory=EndpointOptions)
    faults: Mapping[str, Mapping[str, Any]] = field(default_factory=dict)


@dataclass
class BuildRemote:
    """@brief One remote of a BuildDesc.

    The fields match `elk_remote_options_t`: a name and the settings of `Context.add_remote()`.
    @param name Name of the remote: 1 to 31 letters, digits, `.`, `-` or `_`; unique in the context.
    @param options `Context.add_remote()` keyword arguments except `name`, for example
        `{"port": 4242, "unit": 3}`.
    """
    name: str
    options: Mapping[str, Any] = field(default_factory=dict)


@dataclass
class BuildDesc:
    """@brief A whole context for Context.build().

    The descriptions are read once during the call and not kept. Endpoints are created but not
    started, exactly like Context.serve(): drive them with Context.serve_all(), Endpoint.step() or
    Endpoint.start().
    @param devices Devices, built in order.
    @param remotes Remotes (real PLCs the context is the master of), built in order.
    @param endpoints Endpoints, built in order: a BuildEndpoint, an EndpointOptions or a dictionary
        of EndpointOptions keyword arguments.
    @param tui_ms Terminal UI interval, 0 = off, otherwise 10 to 60000.
    """
    devices: Sequence[BuildDevice] = ()
    remotes: Sequence[BuildRemote] = ()
    endpoints: Sequence[Union[BuildEndpoint, EndpointOptions, Mapping[str, Any]]] = ()
    tui_ms: int = 0


class RtuTiming(NamedTuple):
    """@brief The RTU timing an endpoint would use; see rtu_timing().
    @param t35_us The Modbus t3.5 in microseconds; 0 when the baud rate is 0.
    @param gap_ms The inter-frame gap in milliseconds.
    """
    t35_us: int
    gap_ms: int


def _value_c(value) -> "_lib.ValueC":
    """@brief An elk_value_t for a Python bool, int, float or str."""
    out = _lib.ValueC()
    if isinstance(value, bool):
        out.type, out.value.as_bool = ValueType.BOOL, value
    elif isinstance(value, int):
        if value >= 0:
            out.type, out.value.as_u64 = ValueType.U64, value
        else:
            out.type, out.value.as_s64 = ValueType.S64, value
    elif isinstance(value, float):
        out.type, out.value.as_f64 = ValueType.F64, value
    elif isinstance(value, str):
        out.type, out.text = ValueType.STRING, value.encode("latin-1")
    else:
        raise TypeError(f"a value is a bool, an int, a float or a str, not {type(value).__name__}")
    return out


def _value_out():
    """@brief An elk_value_t to read into, and the buffer its text goes to (2 * 123 + 1 bytes hold any)."""
    buf = ctypes.create_string_buffer(2 * 123 + 1)
    out = _lib.ValueC(text_size=len(buf))
    out.text = ctypes.cast(buf, ctypes.c_char_p)
    return out, buf


def _value_py(value: "_lib.ValueC", buf):
    """@brief The Python bool, int, float or str of a value read with _value_out()."""
    kind = ValueType(value.type & 0xFF)
    if kind == ValueType.STRING:
        return buf.value.decode("latin-1")
    number = getattr(value.value, "as_" + kind.name.lower())
    return bool(number) if kind == ValueType.BOOL else number


def _fail(handle, code, default):
    """Builds the ElkError for a failed call: the message the C library kept for `handle`
    (None for the context-free probe), with `code` as its status."""
    msg = lib.elk_last_error(handle)
    return ElkError(msg.decode(errors="replace") if msg else default, Status(code))


def _locked(method):
    @functools.wraps(method)
    def wrapper(self, *args, **kwargs):
        with self._ctx._lock:
            return method(self, *args, **kwargs)
    return wrapper


def _fault_struct(percent, delay_ms, code, mode, schedule):
    """Builds the FaultC of Device.set_fault and Endpoint.set_fault; raises ElkError for a bad option."""
    c = _lib.FaultC()
    steps = list(schedule) if schedule is not None else []
    if len(steps) > 8:
        raise ElkError("a schedule has at most 8 steps")
    if steps and percent is not None:
        raise ElkError("percent cannot be combined with a schedule")
    c.percent = 0 if steps else _u(100 if percent is None else percent, "percent", 1 << 32)
    c.delay_ms = _u(delay_ms, "delay_ms", 1 << 32)
    c.code = _u(code, "code", 256)
    c.mode = int(_coerce(CorruptMode, mode, "corrupt mode"))
    c.schedule_count = len(steps)
    for i, step in enumerate(steps):
        if isinstance(step, dict):
            if set(step) != {"after_ms", "count"}:
                raise ElkError(f"a schedule step needs exactly after_ms and count, got {step!r}")
            after, count = step["after_ms"], step["count"]
        else:
            try:
                after, count = step
            except (TypeError, ValueError):
                raise ElkError(f"a schedule step is (after_ms, count), got {step!r}") from None
        c.schedule[i].after_ms = _u(after, "schedule after_ms", 1 << 32)
        c.schedule[i].count = _u(count, "schedule count", 1 << 32)
    return c


def _fault_array(faults):
    """Builds the `const elk_fault_t* const*` of a device or endpoint description; None when empty."""
    if not faults:
        return None, []
    # The options of a fault: the keyword arguments of Device.set_fault and Endpoint.set_fault.
    options = {name: p.default for name, p in inspect.signature(Device.set_fault).parameters.items()
               if name not in ("self", "kind")}
    arr = (ctypes.POINTER(_lib.FaultC) * len(FaultKind))()
    keep = []
    for kind, params in faults.items():
        if not isinstance(params, Mapping):
            raise ElkError(f"fault {kind!r}: expected a dictionary of set_fault() options, got {params!r}")
        unknown = sorted(set(params) - set(options), key=str)
        if unknown:
            raise ElkError(f"fault {kind!r}: unknown option {', '.join(map(repr, unknown))}; "
                           f"valid: {', '.join(options)}")
        params = {**options, **params}
        c = _fault_struct(params["percent"], params["delay_ms"], params["code"], params["mode"],
                          params["schedule"])
        keep.append(c)
        arr[int(_coerce(FaultKind, kind, "fault kind"))] = ctypes.pointer(c)
    keep.append(arr)
    return arr, keep


class Device:
    """@brief A simulated device: points in four tables, and the host side of the process.

    Obtain it from Context.add_device(), Context.find_device() or Context.devices; it is valid
    until Context.remove_device() or until its Context is closed. Two kinds of write exist. write() is what a client write does: it also
    writes `read_only` points and fails on a point the host owns. set_value() is the host side: it
    makes the point host-owned (a ramp or model stops, a client write no longer changes it) and
    ignores `read_only`. Neither reaches the access hook nor runs point callbacks or actions,
    which see only client requests.
    """

    def __init__(self, ctx: "Context", handle: int):
        self._ctx = ctx
        self._h = handle
        self._access_ref = None  # the C callback object, alive while the hook is installed
        self._written_ref = None  # same for the post-write hook
        self._point_refs = []  # C callback objects of add_point(on_read=/on_write=), alive as long as the device
        self._point_cb_refs = {}  # (space, address, on_read) -> C callback object installed by point_on_read/write
        self._function_refs = []  # C callback objects of add_function(), alive as long as the device
        self._fault_refs = {}  # name -> (C callback object, handler) of each installed custom fault

    def _live(self):
        self._ctx._check_open()
        if not self._h:
            raise ElkError("the device was removed")
        return self._h

    def __repr__(self):
        return f"<Device unit={self.unit_id}>" if self._h else "<Device removed>"

    @property
    @_locked
    def unit_id(self) -> int:
        """@brief The unit id of the device.
        """
        return self.info().unit_id

    @property
    @_locked
    def name(self) -> str:
        """@brief The device name; empty when none was given.
        """
        return self.info().name

    @_locked
    def add_point(self, *args, ids=None, space=None, address=None, name=None, type=_UNSET, value=0,
                  word_order="high-first", ramp=None, byte_order="big", length=0, text=None,
                  read_only=False, writable=None, clock=None, clock_utc=False, note=None, unit=None, range=None,
                  sine=None, lag=None, noise=None, degradation=None, on_read=None, on_write=None,
                  modbus=None, mqtt=None, readable=None):
        """@brief Adds a point.

        Two forms exist. The named-point form matches the config's `(point "name" ...)`:

        ```python
        dev.add_point("temperature", type="f32", value=3.14, modbus=("holding", 0),
                      readable=True, mqtt="/temperature", unit="degC")
        ```

        The first argument is the point name (1 to 63 lowercase letters, digits or `-`, like the
        config; None leaves the point unnamed). Without `modbus` and without `space`/`address` the
        point is unmapped (`Space.NONE`): it keeps its value in itself and only get_point_value()/set_point_value()
        (by name), the TUI and the MQTT publisher reach it. on_read and on_write need a mapping. `modbus=(space, address)` maps it into a Modbus table; a dict
        `{"space": "holding", "address": 0}` works too.

        The positional form of earlier versions still works and stays backward compatible:

        ```python
        dev.add_point("holding", 0, "u16", 1234)   # = space, address, type, value
        ```

        A point is static (`value`), a ramp (`ramp`), a sine wave (`sine`), a lag (`lag`) or a clock
        (`clock`); the five are exclusive. `noise` and `degradation` modify a static, ramp, sine or lag
        value. A multi-register type occupies consecutive addresses; an address that is already owned
        is rejected. An `int` start value of a static `u64`/`s64` point is stored exactly; the other
        numbers of a point are floats, so integers above 2^53 round. `byte_order="little"` swaps the two bytes inside every register of the
        point.
        @param args The point name (named form), or the table and up to three values (legacy
            positional form), as described above.
        @param name The point name, or None; also the first positional argument of the named form.
        @param ids The protocol ids of the point (a ProtocolIds): its Modbus id is the mapping
            (Space.NONE for an unmapped point) and its mqtt the topic. Replaces space, address,
            modbus and mqtt.
        @param space The table of a mapped point: a Space or its name. Given with `address` it is
            the legacy keyword form; a point with neither `space` nor `modbus` is unmapped.
        @param address First register or bit address, 0-65535 (with `space`, or inside `modbus`).
        @param modbus The Modbus mapping of the named form: `(space, address)` — a Space or its
            name, then the first address — or `{"space": ..., "address": ...}`. None maps nothing.
        @param type A ValueType or its name; defaults to `"bool"` for a coil or discrete-input
            mapping and `"u16"` everywhere else, like the config.
        @param value Initial value of a static point.
        @param word_order `"high-first"` (default) or `"low-first"` for 32 and 64-bit types.
        @param ramp A Ramp or dict: the point moves by itself; excludes `clock`.
        @param byte_order `"big"` (default) or `"little"`.
        @param length For type `"string"`: the number of registers, 1-123.
        @param text For type `"string"`: the initial text (Latin-1).
        @param read_only Coils and holding registers: Modbus writes fail with exception 02. Device.write() and set_value() still change the point.
        @param writable True lets a coil or holding point accept Modbus client writes. With the
            named form (`modbus=`) it defaults to False, like the config's `writable` flag, so a
            named point is read-only until this is set; the legacy `space`/`address` form keeps the
            old behaviour (writable unless `read_only=True`).
        @param readable True lets the mapped point answer Modbus client reads (FC 01-04). With the
            named form (`modbus=`) it defaults to False, like the config's `readable` flag; the
            legacy `space`/`address` form keeps the old behaviour and defaults to True. Client reads
            of a mapped point without it answer exception 02. Host reads through the elk_device_*
            calls (read(), get_value(), ...) always work. Unmapped points are never readable.
        @param mqtt MQTT topic of the point, relative to the device prefix (Device.set_mqtt_prefix()):
            an MQTT broker connection of the context publishes the point there when its value
            changed; at most 255 bytes, no `+` or `#`, and no topic another point publishes at
            (`"/t"` and `"t"` are one topic). None does not publish the point.
        @param clock `"year"`, `"month"`, `"day"`, `"weekday"`, `"hour"`, `"minute"`, `"second"` or `"unix"`: an integer register that shows that field of the wall clock (`"unix"` needs 32 bits and is always UTC); excludes `ramp`.
        @param clock_utc Show the clock field in UTC rather than local time.
        @param note A short note (at most 127 bytes of UTF-8) shown next to the point in the register view and the web UI.
        @param unit The unit of the value, such as `"degC"` or `"bar"` (at most 15 bytes of UTF-8). Metadata only; numeric points only, an error on bool, string and clock points.
        @param range `(min, max)`: the value stays inside it. `value` is the start of a static point and must lie inside; a ramp, sine or lag point must keep its own bounds inside. Numeric points only.
        @param sine A Sine or dict: the point follows a sine wave (registers only).
        @param lag A Lag or dict: the point follows a goal with a first-order lag (registers only).
        @param noise A Noise or dict added to the value (registers only).
        @param degradation A Degradation or dict that ages the value.
        @param on_read Runs `on_read(access)` when a Modbus client reads the point, before the table
            value is served (like an `(on-read ...)` action in a config). See the on_read parameter.
        @param on_write Runs `on_write(access)` after a Modbus client write that touches the point was
            applied, before the response is sent (like an `(on-write ...)` action). See on_write.
        @throws ElkError If the point is invalid, overlaps another or does not fit the table.
        """
        p, refs = _point_c(*args, ids=ids, space=space, address=address, name=name, type=type,
                           value=value, word_order=word_order, ramp=ramp, byte_order=byte_order,
                           length=length, text=text, read_only=read_only, writable=writable,
                           clock=clock, clock_utc=clock_utc, note=note, unit=unit, range=range, sine=sine, lag=lag,
                           noise=noise, degradation=degradation, on_read=on_read, on_write=on_write,
                           modbus=modbus, mqtt=mqtt, readable=readable)
        code = lib.elk_device_add_point(self._live(), ctypes.byref(p))
        if code:
            raise _fail(self._ctx._h, code, "cannot add point")
        self._point_refs.extend(refs)

    def _point_callback(self, hook: Callable[[Access], None]):
        return _point_callback(hook)


    def _set_point_callback(self, space, address, fn, on_read: bool):
        """Installs, replaces or clears a per-point callback through the C API."""
        space = int(_coerce(Space, space, "space"))
        address = _u(address, "address", 65536)
        ref = None
        if fn is not None:
            if not callable(fn):
                raise ElkError(f"callback must be callable or None, got {fn!r}")
            ref = self._point_callback(fn)
        code = (lib.elk_point_on_read if on_read else lib.elk_point_on_write)(
            self._live(), space, address,
            ref if ref is not None else ctypes.cast(None, _lib.POINT_FN), None)
        if code:
            raise _fail(self._ctx._h, code, "cannot set the point callback")
        # The C side copied the function pointer; keep the ctypes object (and its closure) alive
        # while it is installed, and let a replaced or removed one go.
        if ref is not None:
            self._point_cb_refs[(space, address, on_read)] = ref
        else:
            self._point_cb_refs.pop((space, address, on_read), None)

    @_locked
    def point_on_read(self, space, address, fn) -> None:
        """@brief Sets, replaces or clears the on-read callback of an existing point.

        Runs `fn(access)` when a Modbus client reads the point, before the table value is served,
        like `add_point(..., on_read=...)`: it attaches one to a point that was created elsewhere
        (a config file, a machine). A new call replaces the callback; `fn=None` removes it. The
        callback must be callable, or None. See the on_read parameter of add_point() for what the
        callback receives and may do.
        @param space The table: a Space or its name.
        @param address First address of the point.
        @param fn The callback `fn(access)`, or None to remove it.
        @throws ElkError If no point starts at `address` in `space`, or the callback is neither callable nor None.
        """
        self._set_point_callback(space, address, fn, True)

    @_locked
    def point_on_write(self, space, address, fn) -> None:
        """@brief Sets, replaces or clears the on-write callback of an existing point.

        Runs `fn(access)` after a Modbus client write that touches the point was applied, before
        the response is sent, like `add_point(..., on_write=...)`: it attaches one to a point that
        was created elsewhere (a config file, a machine). A new call replaces the callback;
        `fn=None` removes it. See point_on_read() and the on_write parameter of add_point().
        @param space The table: a Space or its name.
        @param address First address of the point.
        @param fn The callback `fn(access)`, or None to remove it.
        @throws ElkError If no point starts at `address` in `space`, or the callback is neither callable nor None.
        """
        self._set_point_callback(space, address, fn, False)

    @_locked
    def read(self, space, address, count=1) -> List[int]:
        """@brief Reads raw register (or bit) values the way a client read would, without the access hook
        or point callbacks and actions.
        @param space The table.
        @param address First address.
        @param count Number of values; 0 returns an empty list.
        @return The values as ints (bits as 0/1).
        @throws ElkError If an address is undefined or out of range.
        """
        space = int(_coerce(Space, space, "space"))
        address = _u(address, "address", 65536)
        count = _u(count, "count", 65537)
        if count == 0:
            return []
        out = (ctypes.c_uint16 * count)()
        if lib.elk_device_read(self._live(), space, address, count, out):
            raise ElkError(f"cannot read {count} value(s) at {Space(space).name.lower()} "
                              f"{address}: an address is undefined or out of range")
        return list(out)

    @_locked
    def write(self, space, address, values: Union[int, Sequence[int]]) -> None:
        """@brief Writes raw values the way a client write would, without the access hook or point
        callbacks and actions.

        It also writes `read_only` points. All or nothing.
        @param space The table; clients can only write coils and holding registers, the host may also fill the others.
        @param address First address.
        @param values One value or a sequence of values.
        @throws ElkError If an address is undefined or out of range, a value does not fit, or the point is driven by a machine or claimed by set_value().
        """
        if isinstance(values, int):
            values = [values]
        space = int(_coerce(Space, space, "space"))
        address = _u(address, "address", 65536)
        values = [_u(v, "register value", 65536) for v in values]
        if not values:
            return
        arr = (ctypes.c_uint16 * len(values))(*values)
        if lib.elk_device_write(self._live(), space, address, len(values), arr):
            raise ElkError(f"cannot write {len(values)} value(s) at {Space(space).name.lower()} "
                              f"{address}: an address is undefined or out of range, a value does "
                              "not fit, or the point is driven by a machine or the host")

    @_locked
    def get_value(self, space, address):
        """@brief The decoded value of the point that starts at `address`.
        @param space The table.
        @param address First address of the point.
        @return A bool for a bit point, an int for an integer point, a float for a float point, a str
                (Latin-1) for a string point.
        @throws ElkError If no point starts there.
        """
        space = int(_coerce(Space, space, "space"))
        address = _u(address, "address", 65536)
        out, buf = _value_out()
        if lib.elk_device_get_value(self._live(), space, address, ctypes.byref(out)):
            raise ElkError(f"no point starts at {Space(space).name.lower()} {address}")
        return _value_py(out, buf)

    @_locked
    def set_value(self, space, address, value) -> None:
        """@brief Sets the decoded value of the point that starts at `address` from the host.

        A numeric point becomes host-owned: a ramp or model stops moving it and a later client write does
        not change it. This is how a test or simulation drives a process value. `read_only` is ignored.
        A string point is not made host-owned: clients can still write it.
        @param space The table.
        @param address First address of the point.
        @param value A bool or a number (nonzero is on for a bit point), or a str for a string point.
        @throws ElkError If no point starts there, the value does not suit the point (its kind, its range,
                an integer above 2^53, a text longer than its registers).
        """
        space = int(_coerce(Space, space, "space"))
        address = _u(address, "address", 65536)
        code = lib.elk_device_set_value(self._live(), space, address, ctypes.byref(_value_c(value)))
        if code:
            raise _fail(self._ctx._h, code, f"no point starts at {Space(space).name.lower()} {address}")

    @_locked
    def get_point_value(self, name: str):
        """@brief The decoded value of the point called `name`, mapped or not.

        This is how the host reaches an unmapped point (`Space.NONE`), which has no table and address.
        @param name The point's name.
        @return The value, as for get_value().
        @throws ElkError If no point has that name.
        """
        out, buf = _value_out()
        if lib.elk_device_get_point_value(self._live(), str(name).encode(), ctypes.byref(out)):
            raise ElkError(f"no point named {name!r}")
        return _value_py(out, buf)

    @_locked
    def set_point_value(self, name: str, value) -> None:
        """@brief Sets the decoded value of the point called `name` from the host, mapped or not.

        Like set_value(): a numeric point becomes host-owned and no callback or action runs.
        @param name The point's name.
        @param value The new value, as for set_value().
        @throws ElkError If no point has that name, or the value does not suit it.
        """
        code = lib.elk_device_set_point_value(self._live(), str(name).encode(), ctypes.byref(_value_c(value)))
        if code:
            raise _fail(self._ctx._h, code, f"no point named {name!r}")

    @_locked
    def set_any_unit(self, on: bool = True) -> None:
        """@brief Makes this device also answer every unit id no other device has.

        RTU and ASCII keep 0 and 248-255 unanswered.
        @param on True to turn it on, False to turn it off.
        @throws ElkError If another device that shares an endpoint with it already has it.
        """
        if lib.elk_device_set_any_unit(self._live(), bool(on)):
            raise ElkError("another device of the same endpoint already answers any unit id")

    @_locked
    def set_gateway(self, remote: Optional[str], unit: int = 0) -> None:
        """@brief Makes this device a gateway to a remote of its context: every request, of any function code, is
        forwarded as is and the remote's reply goes back to the client.

        The remote comes from Context.add_remote() or a config. The server never blocks: the client's
        connection waits for the reply while other clients are served. The device's faults apply to the
        forwarded reply as to a local one. The client gets exception 0x0B when the remote does not answer in
        time, 0x0A when it cannot be reached or answers garbage, 0x06 when its request queue (16, shared with
        actions) is full; the remote's own exceptions pass through. Only the `tcp` transport forwards for now, other
        modes answer 0x0A. A gateway device has no points, machines or function codes: add_point() and
        add_function() fail on it.
        @param remote Name of the remote, or None to make the device an ordinary one again.
        @param unit Unit id sent to the remote; 0 means the unit of each request.
        @throws ElkError If the remote is unknown or an MQTT publisher, or the device already has points, machines or function codes.
        """
        unit = _u(unit, "unit", 256)
        code = lib.elk_device_set_gateway(self._live(), None if remote is None else _text(remote), unit)
        if code:
            raise _fail(self._ctx._h, code, "cannot set the gateway")

    @_locked
    def set_mqtt_prefix(self, prefix: Optional[str]) -> None:
        """@brief Sets (or, with `prefix` None or empty, clears) the MQTT topic prefix of the device:
        the base of the `mqtt` topic of its points.

        An MQTT broker connection of the context (`(remote (transport mqtt))` in a config) publishes a
        point at `prefix` + its `mqtt` topic when its value changed, so a device can be published by
        several brokers at once. The prefix has no effect while the context has no such connection.
        @param prefix Topic prefix, e.g. `"/my-device"`, at most 127 bytes without `+` or `#`; None or `""` clears it.
        @throws ElkError If the prefix is invalid, or a point of the device would then publish at the
            same topic as a point of another device (`"/a"` + `"/b/c"` and `"a/b"` + `"c"` are one topic).
        """
        code = lib.elk_device_set_mqtt_prefix(self._live(), _text(prefix))
        if code:
            raise _fail(self._ctx._h, code, "cannot set the MQTT prefix")

    @_locked
    def set_fault(self, kind, percent=None, delay_ms=0, code=0, mode="pdu", schedule=None) -> None:
        """@brief Sets a fault on this device, replacing the fault of that kind it had.

        The options are those of a config `(fault ...)` form. The fault applies from the next request.
        @param kind A FaultKind or its name: `"delay"`, `"drop"`, `"error"`, `"corrupt"`, `"disconnect"`, `"restart"` or `"sensor-disconnect"`.
        @param percent Chance per request, 0-100; default 100. Not with `schedule`.
        @param delay_ms `delay` only: milliseconds 1-60000, required.
        @param code `error` only: the Modbus exception code 1-8, 10 or 11; 0 (default) answers exception 04.
        @param mode `corrupt` only: a CorruptMode or `"pdu"` (default), `"register"` or `"checksum"`.
        @param schedule A list of steps, each `(after_ms, count)` or `{"after_ms": ..., "count": ...}` (at most 8): the fault fires for `count` consecutive requests per step instead of by percent.
        @throws ElkError If an option is missing, out of range, belongs to another kind, or a running endpoint serving the device cannot honour the fault (`disconnect` needs a TCP-like transport, `checksum` corruption a transport with a checksum).
        """
        k = int(_coerce(FaultKind, kind, "fault kind"))
        c = _fault_struct(percent, delay_ms, code, mode, schedule)
        result = lib.elk_device_set_fault(self._live(), k, ctypes.byref(c))
        if result:
            raise _fail(self._ctx._h, result, "cannot set the fault")

    @_locked
    def clear_fault(self, kind) -> None:
        """@brief Removes the fault of a kind from this device (raises ElkError when the kind is not set).
        @param kind A FaultKind or its name.
        """
        k = int(_coerce(FaultKind, kind, "fault kind"))
        result = lib.elk_device_clear_fault(self._live(), k)
        if result:
            raise _fail(self._ctx._h, result, "cannot clear the fault")

    @_locked
    def set_custom_fault(self, name, handler, target=None, percent=None, every=0, fire=1, schedule=None,
                         function_codes=None, address=None) -> None:
        """@brief Sets a custom fault on this device, replacing the one of the same name.

        A custom fault is a named trigger, request filters, a target and a handler. The handler runs
        before every matching request is processed, whether the trigger fired or not, so it can change
        values the request then reads and undo it when the fault stops firing. It runs on the thread that
        steps the endpoint with the context lock held, so it must not block, and it may call the methods of
        this device (they take the host path: no hook, point callback, action or machine handler runs).
        The request is served
        normally afterwards. Calling set_custom_fault() or clear_custom_fault() from a handler raises
        ElkError. At most 4 per device; exactly one trigger: `percent` (default 100), `schedule` or `every`.

        ```python
        frozen = 777

        def decouple(dev, target, access, fired):
            if fired:
                dev.write("holding", 1, [frozen])                    # holding 1 keeps its own value
            else:
                dev.write("holding", 1, dev.read("holding", 0, 1))   # and follows holding 0 again

        dev.set_custom_fault("decouple", decouple, target=elk.FaultTarget.point("holding", 1), every=4)
        ```
        @param name Name of 1-31 letters, digits, `_` and `-`.
        @param handler A callable `(device, target, access, fired)`: the Device, the FaultTarget, the Access of the matching request (`values` and `data` are None) and whether the trigger fired. It returns None (success) or a Status or int (0 is success); anything else, or an exception (printed with its traceback), counts as a failure. A failure of a fired request is only logged at the debug level.
        @param target A FaultTarget; None means the whole device.
        @param percent Chance per matching request, 0-100. Not with `every` or `schedule`.
        @param every N (2-65535): of each N consecutive matching requests the first `fire` fire.
        @param fire With `every`: 1 to every-1 (default 1).
        @param schedule A list of steps, each `(after_ms, count)` or `{"after_ms": ..., "count": ...}` (at most 8), as for set_fault().
        @param function_codes Function codes (1-127, at most 8) the fault applies to; None means all.
        @param address A `(first, last)` address range; with a device target only requests whose range overlaps it match.
        @throws ElkError If an option is out of range or inconsistent, the name is invalid, a point target is not the first address of a point, the device already has 4 other custom faults, or the call comes from a custom fault handler.
        """
        c = _lib.CustomFaultC()
        steps = list(schedule) if schedule is not None else []
        fcs = list(function_codes) if function_codes is not None else []
        if not callable(handler):
            raise ElkError(f"handler must be callable, got {handler!r}")
        if len(steps) > 8:
            raise ElkError("a schedule has at most 8 steps")
        if len(fcs) > 8:
            raise ElkError("a custom fault filters on at most 8 function codes")
        if (steps or every) and percent is not None:
            raise ElkError("percent cannot be combined with every or a schedule")
        if not isinstance(name, str):
            raise ElkError(f"name must be a string, got {name!r}")
        raw = name.encode()
        if len(raw) > 31:
            raise ElkError("custom fault name must be at most 31 characters")
        c.name = raw
        c.percent = _u(100 if percent is None else percent, "percent", 1 << 32)
        c.every = _u(every, "every", 1 << 32)
        c.fire = _u(fire, "fire", 1 << 32)
        c.schedule_count = len(steps)
        for i, step in enumerate(steps):
            if isinstance(step, dict):
                if set(step) != {"after_ms", "count"}:
                    raise ElkError(f"a schedule step needs exactly after_ms and count, got {step!r}")
                after, count = step["after_ms"], step["count"]
            else:
                try:
                    after, count = step
                except (TypeError, ValueError):
                    raise ElkError(f"a schedule step is (after_ms, count), got {step!r}") from None
            c.schedule[i].after_ms = _u(after, "schedule after_ms", 1 << 32)
            c.schedule[i].count = _u(count, "schedule count", 1 << 32)
        c.fc_count = len(fcs)
        for i, fc in enumerate(fcs):
            c.fcs[i] = _u(fc, "function code", 256)
        if address is not None:
            try:
                first, last = address
            except (TypeError, ValueError):
                raise ElkError(f"address is (first, last), got {address!r}") from None
            c.address_filter = True
            c.address_first = _u(first, "address", 1 << 16)
            c.address_last = _u(last, "address", 1 << 16)
        if target is not None:
            if not isinstance(target, FaultTarget):
                raise ElkError(f"target must be a FaultTarget, got {target!r}")
            c.target.kind = int(_coerce(FaultTargetKind, target.kind, "target kind"))
            if target.kind == FaultTargetKind.POINT:
                c.target.point.space = int(_coerce(Space, target.space, "table"))
                c.target.point.address = _u(target.address, "target address", 1 << 32)

        def trampoline(_user, _dev, target_ptr, access_ptr, fired):
            try:
                t = target_ptr.contents
                if t.kind == FaultTargetKind.POINT:
                    py_target = FaultTarget(FaultTargetKind.POINT, Space(t.point.space), t.point.address)
                else:
                    py_target = FaultTarget()
                a = access_ptr.contents
                result = handler(self, py_target,
                                 Access(AccessKind(a.kind), Space(a.space), a.address, a.count, None,
                                        a.function_code, AccessTarget(a.target)),
                                 bool(fired))
                return 0 if result is None else int(result)
            except BaseException:  # an exception must not unwind into C
                traceback.print_exc()
                return int(Status.INVALID)

        ref = _lib.FAULT_FN(trampoline)
        c.fn = ref
        result = lib.elk_device_set_custom_fault(self._live(), ctypes.byref(c))
        if result:
            raise _fail(self._ctx._h, result, "cannot set the custom fault")
        self._fault_refs[name] = (ref, handler)  # the callback must stay alive while it is installed

    @_locked
    def clear_custom_fault(self, name) -> None:
        """@brief Removes the custom fault of that name from this device.
        @param name The name given to set_custom_fault().
        @throws ElkError If the device has no custom fault of that name, or the call comes from a custom fault handler.
        """
        result = lib.elk_device_clear_custom_fault(self._live(), _text(name))
        if result:
            raise _fail(self._ctx._h, result, "cannot clear the custom fault")
        self._fault_refs.pop(name, None)

    @_locked
    def custom_faults(self) -> List[CustomFault]:
        """@brief Lists the custom faults of this device in installation order.
        @return A list of CustomFault; `handler` is the callable given to set_custom_fault().
        """
        out = []
        c = _lib.CustomFaultC()
        while lib.elk_device_custom_fault_at(self._live(), len(out), ctypes.byref(c)):
            name = c.name.decode()
            if c.target.kind == FaultTargetKind.POINT:
                target = FaultTarget(FaultTargetKind.POINT, Space(c.target.point.space), c.target.point.address)
            else:
                target = FaultTarget()
            ref = self._fault_refs.get(name)
            out.append(CustomFault(
                name=name, handler=ref[1] if ref and c.fn else None, target=target,
                percent=c.percent, every=c.every, fire=c.fire,
                schedule=[(s.after_ms, s.count) for s in c.schedule[:c.schedule_count]],
                function_codes=list(c.fcs[:c.fc_count]),
                address=(c.address_first, c.address_last) if c.address_filter else None))
        return out

    @_locked
    def add_endpoint(self, server_id: str) -> None:
        """@brief Assigns this device to the endpoint created with `EndpointOptions(id=server_id)`.

        Call it again to serve the device from several endpoints. A device that lists no endpoint is
        served by nothing. Binding affects the endpoints created afterwards.
        @param server_id The server id, 1 to 31 bytes; at most 8 endpoints per device.
        @throws ElkError If the id is empty or too long, the device has too many endpoints, or its
            unit id is already used by a device of that endpoint.
        """
        code = lib.elk_device_add_endpoint(self._live(), _text(server_id))
        if code:
            raise _fail(self._ctx._h, code, "cannot assign the endpoint")

    @_locked
    def remove_endpoint(self, server_id: str) -> None:
        """@brief Drops the assignment made by add_endpoint(); the next endpoint with that id does not serve the device.
        @param server_id The endpoint id.
        @throws ElkError If the device is not assigned to it, or an open endpoint with that id serves
            the device (close the endpoint first).
        """
        code = lib.elk_device_remove_endpoint(self._live(), _text(server_id))
        if code:
            raise _fail(self._ctx._h, code, "cannot drop the endpoint assignment")

    @property
    @_locked
    def endpoints(self) -> List[str]:
        """@brief The ids of the endpoints this device is assigned to, in the order of add_endpoint().
        """
        out: List[str] = []
        handle = self._live()
        while True:
            text = lib.elk_device_endpoint_at(handle, len(out))
            if text is None:
                return out
            out.append(text.decode())

    @_locked
    def set_access_hook(self, hook: Optional[Callable[[Access], Optional[int]]]) -> None:
        """@brief Runs `hook(access)` on every Modbus client read or write of this device; None removes it.

        The hook sees a read after the range validates and before the table is read, and a write after
        the range is defined and writable and before anything is written. Besides the tables it runs for
        file records (FC 14, 15), FIFO queues (FC 18) and CANopen objects (FC 2B/0D); check Access.target.
        Diagnostics and identification are not covered, and host calls such as set_value() and write()
        never reach it.

        Return None (or 0) to let the request go on, or a Modbus exception code (1-255) to answer it
        instead. A vetoed write changes nothing; a CANopen veto is answered as the extended failure
        `CE 0x08000020` whatever code the hook returns. The hook runs on the thread that steps the endpoint
        with the context lock held. The lock is reentrant, so the hook may call the methods of this
        device, for example set_value() to refresh a value just before a read. An exception raised by the
        hook is printed with its traceback and answered with exception 04.

        ```python
        def hook(access):
            if access.kind == elk.AccessKind.READ:
                dev.set_value("holding", 0, read_sensor())   # refresh just before the client reads
            elif access.values[0] > 1000:
                return 3                                      # illegal data value

        dev.set_access_hook(hook)
        ```
        @param hook A callable taking an Access and returning None or an exception code; None removes the hook.
        @throws ElkError If the hook cannot be installed.
        """
        handle = self._live()
        if hook is None:
            if lib.elk_device_set_access_hook(handle, ctypes.cast(None, _lib.ACCESS_FN), None):
                raise ElkError("cannot remove the access hook")
            self._access_ref = None
            return

        def trampoline(_user, _dev, access):
            try:
                a = access.contents
                values = None
                if a.kind == AccessKind.WRITE and a.values:
                    values = [a.values[i] for i in range(a.count)]
                data = ctypes.string_at(a.data, a.data_len) if a.data else None
                code = hook(Access(AccessKind(a.kind), Space(a.space), a.address, a.count, values,
                                   a.function_code, AccessTarget(a.target), a.file, a.node, a.index,
                                   a.subindex, data))
                code = 0 if code is None else int(code)
                if not 0 <= code <= 255:
                    raise ValueError(f"exception code {code} is not in 0..255")
                return code
            except BaseException:  # an exception must not unwind into C
                traceback.print_exc()
                return 4

        ref = _lib.ACCESS_FN(trampoline)
        if lib.elk_device_set_access_hook(handle, ref, None):
            raise ElkError("cannot install the access hook (out of memory)")
        self._access_ref = ref

    @_locked
    def set_written_hook(self, hook: Optional[Callable[[Access], None]]) -> None:
        """@brief Runs `hook(access)` after every Modbus client write of this device was applied; None removes it.

        This is the equivalent of pymodbus `setValues`: react to a client write (a mode change, a command
        register) instead of polling for it. The hook runs once per written range, after the write is
        applied, for FC 05, 06, 15 (0x0F), 16 (0x10), 22 (0x16, the masked result), 23 (0x17, the write half,
        before the read half is answered) and, once per sub-request, for FC 21 (0x15) file records
        (Access.target is FILE_RECORD). Access.values holds the stored registers (bits as 0/1). It is not
        called for a write the access hook vetoed, for a request answered with an exception, or for host
        calls such as set_value() and write(). Built-in faults only alter the response, so it also runs when
        the response is then dropped or corrupted.

        The hook runs on the thread that steps the endpoint with the context lock held. The lock is
        reentrant, so the hook may call the methods of this device, for example set_value() to update a
        status register. An exception raised by the hook is printed with its traceback and otherwise
        ignored: the write stays applied and the response is unchanged.

        ```python
        def written(access):
            if access.space == elk.Space.HOLDING and access.address == 0:
                dev.set_value("holding", 1, access.values[0])   # mirror the command into a status register

        dev.set_written_hook(written)
        ```
        @param hook A callable taking an Access and returning None; None removes the hook.
        @throws ElkError If the hook cannot be installed.
        """
        handle = self._live()
        if hook is None:
            if lib.elk_device_set_written_hook(handle, ctypes.cast(None, _lib.WRITTEN_FN), None):
                raise ElkError("cannot remove the written hook")
            self._written_ref = None
            return

        def trampoline(_user, _dev, access):
            try:
                a = access.contents
                values = [a.values[i] for i in range(a.count)] if a.values else None
                hook(Access(AccessKind(a.kind), Space(a.space), a.address, a.count, values,
                            a.function_code, AccessTarget(a.target), a.file, a.node, a.index,
                            a.subindex, None))
            except BaseException:  # an exception must not unwind into C
                traceback.print_exc()

        ref = _lib.WRITTEN_FN(trampoline)
        if lib.elk_device_set_written_hook(handle, ref, None):
            raise ElkError("cannot install the written hook (out of memory)")
        self._written_ref = ref

    def add_function(self, name: str, callback: Callable[["Call"], Union[bytes, int, None]], *,
                     modbus: int = 0) -> None:
        """@brief Adds the function `name`, answered by calling `callback(call)`.

        Like `(function "NAME" (id (modbus CODE)) ...)` in a config, with code in place of the `(on ...)`
        cases: unit routing, faults, listen-only, the FC 08 counters, metrics and the access log treat the
        request as any other. `call` is a Call; `call.kind` tells the protocol it came in on and
        `call.modbus.data` holds the bytes after the function code. The callback returns bytes (at most 252)
        to answer with that reply data, an int (1-255) to answer that Modbus exception, or None to send no
        response. Anything else, a reply that is too long, or an exception raised by the callback is
        answered with exception 04 (an exception is also printed with its traceback). With the endpoint's
        `broadcast-execute` the callback runs for a broadcast and its reply is dropped.

        It runs on the thread that steps the endpoint with the context lock held. The lock is reentrant,
        so the callback may call the methods of this device, for example get_value() to build a reply from
        live values. A function cannot be removed or redefined; it counts toward the limit of 8 per device.

        ```python
        def status(call):
            if call.modbus.data[:1] != b"\x01":
                return 3                                  # illegal data value
            return struct.pack(">H", int(dev.get_value("holding", 0)))

        dev.add_function("status", status, modbus=0x41)
        ```
        @param name Lowercase letters, digits and '-', unique on the device.
        @param callback A callable taking a Call and returning bytes, an exception code or None.
        @param modbus Modbus function code, 1-127 and not one elk implements.
        @throws ElkError If the name or the code is invalid, the code is built in, either is already
            used, the device has 8 functions or is out of memory.
        """
        fc = _u(modbus, "modbus function code", 128)

        def trampoline(_user, _dev, call, reply):
            out = reply.contents
            try:
                c = call.contents
                m = c.payload.modbus
                result = callback(Call(CallKind(c.kind), _decode(c.function) or "",
                                       ModbusCall(m.unit_id, m.function_code,
                                                  ctypes.string_at(m.data, m.len) if m.len else b"")))
                if result is None:
                    out.kind = 2  # ELK_REPLY_NONE
                    return
                if isinstance(result, int) and not isinstance(result, bool):
                    if not 1 <= result <= 255:
                        raise ValueError(f"exception code {result} is not in 1..255")
                    out.kind = 1  # ELK_REPLY_EXCEPTION
                    out.code = result
                    return
                result = bytes(result)
                if len(result) > out.cap:
                    raise ValueError(f"reply of {len(result)} bytes is longer than {out.cap}")
                ctypes.memmove(out.data, result, len(result))
                out.len = len(result)
            except BaseException:  # an exception must not unwind into C
                traceback.print_exc()
                out.kind = 1
                out.code = 4

        ref = _lib.FUNCTION_FN(trampoline)
        fn = _lib.FunctionC(name.encode(), _lib.FunctionIdsC(fc), ref, None)
        status = lib.elk_device_add_function(self._live(), ctypes.byref(fn))
        if status:
            raise _fail(self._ctx._h, status, f"cannot add function '{name}'")
        self._function_refs.append(ref)

    @_locked
    def add_file_record(self, file, record, values: Sequence[int]) -> None:
        """@brief Adds file records `record` onward of file `file` (FC 14/15) with these initial register values.
        @param file File number.
        @param record First record number.
        @param values Initial register values, 1-126.
        @throws ElkError If the records are invalid or overlap existing ones.
        """
        file = _u(file, "file", 65536)
        record = _u(record, "record", 65536)
        values = [_u(v, "register value", 65536) for v in values]
        arr = (ctypes.c_uint16 * max(len(values), 1))(*values)
        code = lib.elk_device_add_file_record(self._live(), file, record, len(values), arr)
        if code:
            raise _fail(self._ctx._h, code, "cannot add file record")

    @_locked
    def read_file_records(self, file, record, count=1) -> List[int]:
        """@brief The values of `count` consecutive file records (host side: no access hook).
        @param file File number.
        @param record First record.
        @param count Number of records.
        @return The values.
        @throws ElkError If a record is undefined.
        """
        file = _u(file, "file", 65536)
        record = _u(record, "record", 65536)
        count = _u(count, "count", 65536)
        out = (ctypes.c_uint16 * max(count, 1))()
        if lib.elk_device_read_file_records(self._live(), file, record, count, out):
            raise ElkError(f"cannot read {count} record(s) at file {file} record {record}: "
                              "a record is undefined")
        return list(out)[:count]

    @_locked
    def write_file_records(self, file, record, values: Union[int, Sequence[int]]) -> None:
        """@brief Writes consecutive file records (host side: no access hook); all or nothing.
        @param file File number.
        @param record First record.
        @param values One value or a sequence of values.
        @throws ElkError If a record is undefined.
        """
        if isinstance(values, int):
            values = [values]
        file = _u(file, "file", 65536)
        record = _u(record, "record", 65536)
        values = [_u(v, "register value", 65536) for v in values]
        arr = (ctypes.c_uint16 * max(len(values), 1))(*values)
        if lib.elk_device_write_file_records(self._live(), file, record, len(values), arr):
            raise ElkError(f"cannot write {len(values)} record(s) at file {file} record {record}: "
                              "a record is undefined")

    @_locked
    def add_fifo(self, address, values: Sequence[int] = ()) -> None:
        """@brief Adds a FIFO queue read by FC 18 at `address`.
        @param address Queue address.
        @param values Up to 31 initial values (the storage always has room for 31).
        @throws ElkError If the address is already used or there are too many values.
        """
        address = _u(address, "address", 65536)
        values = [_u(v, "register value", 65536) for v in values]
        arr = (ctypes.c_uint16 * max(len(values), 1))(*values)
        code = lib.elk_device_add_fifo(self._live(), address, len(values), arr)
        if code:
            raise _fail(self._ctx._h, code, "cannot add FIFO")

    @_locked
    def set_fifo(self, address, values: Sequence[int] = ()) -> None:
        """@brief Replaces the contents of the FIFO queue at `address` (host side).
        @param address Queue address.
        @param values Up to 31 values.
        @throws ElkError If no FIFO is defined there, or there are more than 31 values.
        """
        address = _u(address, "address", 65536)
        values = [_u(v, "register value", 65536) for v in values]
        arr = (ctypes.c_uint16 * max(len(values), 1))(*values)
        if lib.elk_device_set_fifo(self._live(), address, len(values), arr):
            raise ElkError(f"no FIFO is defined at {address}, or more than 31 values")

    @_locked
    def add_canopen_object(self, node, index, subindex, data: bytes) -> None:
        """@brief Adds a CANopen object (FC 2B/0D) of fixed length `len(data)`.
        @param node Node id, 1-127.
        @param index Object index.
        @param subindex Object subindex.
        @param data Initial bytes, 1-238; the object keeps this length.
        @throws ElkError If the object is invalid or exists.
        """
        node = _u(node, "node", 256)
        index = _u(index, "index", 65536)
        subindex = _u(subindex, "subindex", 256)
        data = bytes(data)
        arr = (ctypes.c_uint8 * max(len(data), 1)).from_buffer_copy(data or b"\0")
        code = lib.elk_device_add_canopen_object(self._live(), node, index, subindex, len(data), arr)
        if code:
            raise _fail(self._ctx._h, code, "cannot add CANopen object")

    @_locked
    def read_canopen(self, node, index, subindex, count, offset=0) -> bytes:
        """@brief `count` bytes at `offset` of a CANopen object (host side: no access hook).
        @param node Node id.
        @param index Object index.
        @param subindex Object subindex.
        @param count Number of bytes.
        @param offset First byte.
        @return The bytes.
        @throws ElkError If the object does not exist or the range is outside it.
        """
        node = _u(node, "node", 256)
        index = _u(index, "index", 65536)
        subindex = _u(subindex, "subindex", 256)
        count = _u(count, "count", 65536)
        offset = _u(offset, "offset", 65536)
        out = (ctypes.c_uint8 * max(count, 1))()
        if lib.elk_device_read_canopen(self._live(), node, index, subindex, offset, count, out):
            raise ElkError("no such CANopen object, or the range is outside it")
        return bytes(out)[:count]

    @_locked
    def write_canopen(self, node, index, subindex, data: bytes, offset=0) -> None:
        """@brief Writes bytes at `offset` of a CANopen object; its length never changes (host side).
        @param node Node id.
        @param index Object index.
        @param subindex Object subindex.
        @param data Bytes to store.
        @param offset First byte.
        @throws ElkError If the object does not exist or the range is outside it.
        """
        node = _u(node, "node", 256)
        index = _u(index, "index", 65536)
        subindex = _u(subindex, "subindex", 256)
        offset = _u(offset, "offset", 65536)
        data = bytes(data)
        arr = (ctypes.c_uint8 * max(len(data), 1)).from_buffer_copy(data or b"\0")
        if lib.elk_device_write_canopen(self._live(), node, index, subindex, offset, len(data), arr):
            raise ElkError("no such CANopen object, or the range is outside it")

    @_locked
    def info(self) -> DeviceInfo:
        """@brief Describes the device: name, unit id, point counts, configured faults and custom function codes.
        @return A DeviceInfo.
        """
        c = _lib.DeviceInfoC()
        if not lib.elk_device_info(self._live(), ctypes.byref(c)):
            raise ElkError("cannot read device info")
        faults = {
            FaultKind(i).name.lower().replace("_", "-"):
                FaultInfo(f.scheduled, f.percent, f.delay_ms, f.code)
            for i, f in enumerate(c.faults) if f.present
        }
        functions = [FunctionInfo(_decode(c.functions[i].name) or "", c.functions[i].id.modbus)
                     for i in range(min(c.function_count, 8))]
        return DeviceInfo(
            name=_decode(c.name) or "",
            unit_id=c.unit_id,
            any_unit=bool(c.any_unit),
            point_counts={Space(i).name.lower(): c.point_count[i] for i in range(4)},
            faults=faults,
            functions=functions,
            gateway=_decode(c.gateway),
            gateway_unit=c.gateway_unit)

    @_locked
    def points(self) -> List[PointInfo]:
        """@brief Describes every point of the device in definition order; read values with get_value().
        @return A list of PointInfo.
        """
        out = []
        c = _lib.PointC()
        while lib.elk_device_point_at(self._live(), len(out), ctypes.byref(c)):
            kind = ("static", "ramp", "clock", "model", "machine", "sine", "lag")[c.kind]
            sine = Sine(c.sine.offset, c.sine.amplitude, c.sine.period_ms, c.sine.phase_deg) \
                if kind == "sine" else None
            lag = None
            if kind == "lag":
                target = (Space(c.lag.target_space), c.lag.target_address) if c.lag.target_is_point \
                    else c.lag.target
                lag = Lag(target, c.lag.tau_ms, c.lag.initial if c.lag.has_initial else None,
                          c.lag.gain, c.lag.offset)
            noise = Noise(c.noise.amplitude, c.noise.every_ms,
                          "gaussian" if c.noise.gaussian else "uniform") if c.noise.amplitude else None
            d = c.degradation
            degradation = None
            if d.drift_per_hour or d.noise_growth_per_hour or d.has_stuck or d.has_fail:
                degradation = Degradation(d.after_ms, d.drift_per_hour, d.noise_growth_per_hour,
                                          d.stuck_after_ms if d.has_stuck else None,
                                          d.fail_after_ms if d.has_fail else None)
            out.append(PointInfo(Space(c.id.modbus.space), c.id.modbus.address, ValueType(c.type & 0xFF),
                                 WordOrder(c.word_order), ByteOrder(c.byte_order), c.length,
                                 bool(c.read_only), (c.note or b"").decode("utf-8", "replace"), kind,
                                 sine, lag, noise, degradation, bool(c.readable), _decode(c.name),
                                 _decode(c.id.mqtt), (c.unit or b"").decode("utf-8", "replace"), _range_of(c)))
        return out

    @_locked
    def actions(self) -> List[ActionInfo]:
        """@brief Lists the point actions (`on-read`, `on-write` from a config file) with their current parameter values.
        @return A list of ActionInfo ordered by table, address, then read before write.
        """
        out = []
        c = _lib.ActionC()
        while lib.elk_device_action_at(self._live(), len(out), ctypes.byref(c)):
            params = {}
            for i in range(min(c.param_count, 16)):
                p = c.params[i]
                params[_decode(p.name) or ""] = bool(p.flag) if p.is_bool else p.number
            out.append(ActionInfo(Space(c.space), c.address, "write" if c.on_write else "read",
                                  _decode(c.name) or "", params))
        return out

    @_locked
    def set_action_param(self, space, address, event, name, value) -> None:
        """@brief Changes a parameter of a point action; the new value is used from the action's next run.

        A device restart keeps the current value. A boolean parameter takes a bool, 0 or 1.
        @param space The table of the point the action is attached to: a Space or its name.
        @param address Address of that point.
        @param event `"read"` or `"write"`.
        @param name The parameter name.
        @param value A bool or a finite number.
        @throws ElkError If no such action or parameter exists, or the value does not fit it.
        """
        sp = int(_coerce(Space, space, "space"))
        addr = _u(address, "address", 65536)
        if event not in ("read", "write"):
            raise ElkError("event must be 'read' or 'write'")
        code = lib.elk_device_set_action_param(self._live(), sp, addr, event == "write",
                                                  name.encode(), float(value))
        if code != 0:
            raise _fail(self._ctx._h, code, "cannot set action parameter")

    @_locked
    def get_action_param(self, space, address, event, name) -> Union[bool, float]:
        """@brief Reads the current value of a point action parameter.
        @param space The table of the point the action is attached to: a Space or its name.
        @param address Address of that point.
        @param event `"read"` or `"write"`.
        @param name The parameter name.
        @return A bool for a boolean parameter, else a float.
        @throws ElkError If no such action or parameter exists.
        """
        sp = int(_coerce(Space, space, "space"))
        addr = _u(address, "address", 65536)
        if event not in ("read", "write"):
            raise ElkError("event must be 'read' or 'write'")
        out = ctypes.c_double()
        code = lib.elk_device_get_action_param(self._live(), sp, addr, event == "write",
                                                  name.encode(), ctypes.byref(out))
        if code != 0:
            raise _fail(self._ctx._h, code, "cannot read action parameter")
        for a in self.actions():
            if a.space == sp and a.address == addr and a.event == event:
                if isinstance(a.params.get(name), bool):
                    return out.value != 0
        return out.value


class Endpoint:
    """@brief A transport serving the devices of a Context.

    Create it with Context.serve() or Context.serve_config(). It does nothing until you call
    start() (background thread), run() (blocks) or step() (one poll iteration, for a loop of your
    own). Usable as a context manager that closes it. The attribute `last_step_result` holds the result of
    the last step of the background thread (0 continue, 1 done, 2 poll error), None before any.
    """

    ## Milliseconds the background thread waits in one step.
    STEP_MS = 10

    def __init__(self, ctx: "Context", handle: int):
        self._ctx = ctx
        self._h = handle
        self._thread: Optional[threading.Thread] = None
        self._stopping = False
        self._serving = False  # a serve() coroutine drives this endpoint
        self._waiter: Optional["_Waiter"] = None
        self._frame_ref = None  # the C callback object, alive while the frame hook is installed
        self._rs485 = None  # the Rs485Options of serve(): owns the RTS callback
        self._connection_ref = None  # same for the connection hook
        self.last_step_result: Optional[int] = None

    def _live(self):
        if not self._h:
            raise ElkError("endpoint is closed")
        return self._h

    @_locked
    def step(self, max_wait_ms: int = 0) -> int:
        """@brief Runs one poll iteration: accepts, reads, answers and writes whatever is ready.
        @param max_wait_ms Longest time to block: 0 does not block, -1 waits until the endpoint's next deadline (at most 1 s).
        @return 0 to continue, 1 when done (stopped, or the byte-stream peer went away), 2 on a poll error.
        """
        return lib.elk_endpoint_step(self._live(), int(max_wait_ms))

    def _loop(self):
        ctx = self._ctx
        while not self._stopping:
            with ctx._lock:
                if not self._h:
                    return 0
                result = lib.elk_endpoint_step(self._h, self.STEP_MS)
            self.last_step_result = result
            if result != 0:
                return 1 if result == 2 else 0
            # A Python lock is not fair: give a waiting caller the chance to take it.
            time.sleep(0.0002)
        return 0

    async def serve(self, poll_interval: float = 0.005) -> int:
        """@brief Serves this endpoint inside the running asyncio event loop, without a background thread.

        Returns when the endpoint stops: stop() (also from a hook or another thread), a finished byte
        stream (`rtu-fd`, PTY peer gone) or a poll error. Between steps the coroutine waits on the sockets of
        the endpoint with the loop's own `add_reader()`/`add_writer()` (the C library tells it which with
        `elk_endpoint_poll_fds()`), so it costs nothing while idle and answers as soon as a request
        arrives. Every step runs with a wait of 0 on the loop's thread, with the context lock held, so hooks
        and callbacks run on the loop's thread and a slow one delays the loop. An exception raised by a
        hook or a point callback is printed with its traceback and handled as the respective method
        documents (a failing hook answers exception 04, a failing callback is ignored).

        Cancelling the task (or leaving `async with endpoint.running()`) stops the endpoint and runs a final
        step, then raises CancelledError; it does not close the transport, so call close() to free the
        port. When the loop cannot watch descriptors (the Windows ProactorEventLoop, a serial fd that
        epoll rejects) it steps every `poll_interval` seconds instead, at most.

        ```python
        endpoint = ctx.serve(id="main", port=1502)     # its devices called add_endpoint("main")
        task = asyncio.create_task(endpoint.serve())
        ...
        endpoint.stop()
        await task
        ```
        @param poll_interval Longest sleep between steps in the fallback that cannot watch descriptors, in seconds.
        @return 0 after a clean stop, 1 on a poll error.
        @throws ElkError If the endpoint is closed, already started on a thread or already served.
        """
        with self._ctx._lock:
            self._live()
            if self._thread is not None or self._serving:
                raise ElkError("endpoint is already running")
            self._serving = True
            self._stopping = False
        ctx = self._ctx
        try:
            return await _drive(ctx, self, poll_interval)
        finally:
            self._serving = False

    @contextlib.asynccontextmanager
    async def running(self, poll_interval: float = 0.005):
        """@brief Async context manager: serves this endpoint in the event loop for the body, then stops and closes it.

        The endpoint runs as a task of the current loop (see serve()); on exit the task is cancelled, a
        final step runs and the endpoint is closed, like `with endpoint:` does for a threaded one. An
        exception that ended the serving task early (a poll error) is raised at exit.

        ```python
        async with ctx.serve(id="main", port=1502).running():
            await asyncio.sleep(60)
        ```
        @param poll_interval See serve().
        @return The endpoint (as `async with ... as endpoint`).
        """
        task = asyncio.ensure_future(self.serve(poll_interval))
        try:
            yield self
        finally:
            task.cancel()
            with contextlib.suppress(asyncio.CancelledError):
                await task
            self.close()

    def run(self, exclusive: bool = False) -> int:
        """@brief Steps until stopped; blocks the calling thread.

        By default the context lock is released between steps so other threads can use the devices.
        @param exclusive True calls the C `elk_endpoint_run()`, which holds the lock for the whole run.
        @return 0 after a clean stop, 1 on a poll error.
        """
        if exclusive:
            with self._ctx._lock:
                return lib.elk_endpoint_run(self._live())
        return self._loop()

    def start(self) -> "Endpoint":
        """@brief Runs the endpoint on a background thread; stop() or close() joins it.

        The thread calls step() under the context lock and releases it between steps, so a call from
        another thread waits for the current step (at most about 10 ms when the endpoint is idle).
        @return The endpoint, so `ctx.serve(...).start()` chains.
        @throws ElkError If the endpoint is closed or already started.
        """
        with self._ctx._lock:
            self._live()
            if self._thread is not None:
                raise ElkError("endpoint thread already started")
            if self._serving:
                raise ElkError("endpoint is being served by serve()")
            self._stopping = False
            self._thread = threading.Thread(target=self._loop, name="elk-endpoint", daemon=True)
            self._thread.start()
        return self

    def stop(self) -> None:
        """@brief Asks the endpoint to stop and joins the background thread, if any. Takes no lock.
        """
        self._stopping = True
        h = self._h
        if h:
            lib.elk_endpoint_stop(h)
        for waiter in (self._waiter, self._ctx._waiter):
            if waiter is not None:
                waiter.wake()
        thread = self._thread
        if thread is not None and thread is not threading.current_thread():
            thread.join()
            self._thread = None

    def close(self) -> None:
        """@brief Stops, joins the thread and removes the endpoint from its context (elk_remove_endpoint()). Safe to call twice.
        """
        self.stop()
        with self._ctx._lock:
            if self._h:
                lib.elk_remove_endpoint(self._h)
                self._h = None
                with contextlib.suppress(ValueError):
                    self._ctx._endpoints.remove(self)

    @property
    def closed(self) -> bool:
        """@brief True once close() ran.
        """
        return not self._h

    @property
    @_locked
    def devices(self) -> List["Device"]:
        """@brief The devices this endpoint serves: the ones assigned to its id when it was created.
        """
        out: List[Device] = []
        handle = self._live()
        while True:
            dev = lib.elk_endpoint_device_at(handle, len(out))
            if not dev:
                return out
            out.append(self._ctx._device(dev))

    def _bound_options(self) -> "EndpointOptions":
        c = _lib.EndpointOptionsC()
        lib.elk_endpoint_options(self._live(), ctypes.byref(c))
        return EndpointOptions._from_c(c)

    @property
    @_locked
    def port(self) -> int:
        """@brief The port a TCP-family or UDP endpoint is bound to; created with `port=0` it is the one the OS picked.

        A restart fault reopens the endpoint on this port. In the serial transports it is the (unused) option.
        """
        return self._bound_options().port

    @property
    @_locked
    def http_port(self) -> int:
        """@brief The port of the HTTP endpoint; created with `http_port=0` it is the one the OS picked.

        Meaningful when the options had an `http_address`.
        """
        return self._bound_options().http_port

    @property
    @_locked
    def pty_name(self) -> Optional[str]:
        """@brief The slave path of the PTY of an `rtu-pty` or `ascii-pty` endpoint, else None.
        """
        return _decode(lib.elk_endpoint_pty_name(self._live()))

    @_locked
    def set_frame_hook(self, hook: Optional[Callable[[Frame], Union[bytes, None]]]) -> None:
        """@brief Runs `hook(frame)` for every frame this endpoint receives or sends; None removes it.

        pymodbus offers `trace_packet`; this shows each frame so a test can log traffic, rewrite a
        request or an answer (a changed address, a corrupted checksum) or drop it. The hook returns None
        to pass the frame on unchanged, or the replacement bytes; `b""` drops the frame. Replacement
        bytes longer than `Frame.capacity` drop the frame and log a warning.

        Received frames are shown once per complete frame as the transport delimits it, before any
        validation: the MBAP ADU (TCP, UDP; TLS frames as plaintext), the RTU frame (on byte streams and
        RTU over TCP only frames with a valid CRC, a UDP datagram whole), the ASCII frame from the colon
        through CR LF. The replacement is validated and decoded as if it had arrived. A dropped request
        counts as never received. Sent frames are shown once per complete response, after fault
        injection and just before it is written (with a delay fault, when the response is built, not when
        it leaves); nothing is shown when there is no response. A dropped response is not sent and the
        TCP connection stays open.

        The hook runs on the thread that steps the endpoint with the context lock held, so it may call
        the methods of the devices but must not close or step this endpoint. An exception raised by the
        hook is printed with its traceback and the frame passes unchanged. The hook is not part of a
        config and an endpoint has one; a new one replaces it.

        ```python
        def hook(frame):
            print(frame.direction.name, frame.peer, frame.data.hex())
            if frame.direction == elk.FrameDirection.SENT and frame.transport == elk.Transport.RTU_TCP:
                return frame.data[:-1] + bytes([frame.data[-1] ^ 0xFF])   # break the CRC of every answer

        endpoint.set_frame_hook(hook)
        ```
        @param hook A callable taking a Frame and returning None or bytes; None removes the hook.
        @throws ElkError If the endpoint is closed or the hook cannot be installed.
        """
        handle = self._live()
        if hook is None:
            if lib.elk_endpoint_set_frame_hook(handle, ctypes.cast(None, _lib.FRAME_FN), None):
                raise ElkError("cannot remove the frame hook")
            self._frame_ref = None
            return

        def trampoline(_user, _server, frame):
            f = frame.contents
            try:
                out = hook(Frame(FrameDirection(f.direction), Transport(f.transport), _decode(f.peer) or "",
                                 ctypes.string_at(f.data, f.len), f.capacity))
                if out is None:
                    return f.len
                out = bytes(out)
                if len(out) <= f.capacity:
                    ctypes.memmove(f.data, out, len(out))
                return len(out)  # longer than the capacity: the library drops the frame and warns
            except BaseException:  # an exception must not unwind into C
                traceback.print_exc()
                return f.len

        ref = _lib.FRAME_FN(trampoline)
        if lib.elk_endpoint_set_frame_hook(handle, ref, None):
            raise ElkError("cannot install the frame hook")
        self._frame_ref = ref

    @_locked
    def set_fault(self, kind, percent=None, delay_ms=0, code=0, mode="pdu", schedule=None) -> None:
        """@brief Sets a fault on this endpoint, replacing the fault of that kind it had.

        An endpoint fault belongs to the connection or line, not to a device: it acts on every reply frame
        of this endpoint, after the frame hook, on the bytes on the wire. It adds to the faults of the
        devices. It applies from the next reply; the dice use the endpoint's seed on a stream of their own.
        @param kind A FaultKind or its name: `"delay"` (hold the reply `delay_ms` longer), `"drop"` (never write it), `"disconnect"` (close the connection; `tcp`, `rtu-tcp` and `ascii-tcp` only), `"corrupt"` (flip one byte of the frame) or `"restart"` (do not write the reply, close every connection and the listener, socket or line for `delay_ms`, then serve again at the same address; the devices keep their state; a serial line is kept open and its input discarded while down).
        @param percent Chance per reply, 0-100; default 100. Not with `schedule`.
        @param delay_ms `delay`: milliseconds 1-60000, required. `restart`: how long the endpoint stays down, milliseconds 0-60000; 0 (default) reopens at the next step.
        @param code Must stay 0: an endpoint fault has no exception code.
        @param mode Only `"pdu"` (default, the corrupt kind flips a byte of the frame); other modes do not apply to an endpoint.
        @param schedule A list of steps, each `(after_ms, count)` or `{"after_ms": ..., "count": ...}` (at most 8): the fault fires for `count` consecutive replies per step instead of by percent.
        @throws ElkError If the kind is not one of the five, an option is out of range or belongs to another kind, `disconnect` is asked of a mode without connections, or the endpoint is closed.
        """
        k = int(_coerce(FaultKind, kind, "fault kind"))
        c = _fault_struct(percent, delay_ms, code, mode, schedule)
        result = lib.elk_endpoint_set_fault(self._live(), k, ctypes.byref(c))
        if result:
            raise _fail(self._ctx._h, result, "cannot set the fault")

    @_locked
    def clear_fault(self, kind) -> None:
        """@brief Removes the fault of a kind from this endpoint (raises ElkError when the kind is not set).
        @param kind A FaultKind or its name.
        """
        k = int(_coerce(FaultKind, kind, "fault kind"))
        result = lib.elk_endpoint_clear_fault(self._live(), k)
        if result:
            raise _fail(self._ctx._h, result, "cannot clear the fault")

    @_locked
    def fault(self, kind) -> Optional[Dict[str, Any]]:
        """@brief The endpoint fault of a kind, as Endpoint.set_fault() takes it.
        @param kind A FaultKind or its name.
        @return `{"percent": N, "delay_ms": N}` (the delay is the restart down time when the kind is restart),
                `{"schedule": [(after_ms, count), ...], "delay_ms": N}`, or None when that fault is not set.
        """
        k = int(_coerce(FaultKind, kind, "fault kind"))
        c = _lib.FaultC()
        if not lib.elk_endpoint_fault(self._live(), k, ctypes.byref(c)):
            return None
        entry: Dict[str, Any] = {}
        if c.schedule_count:
            entry["schedule"] = [(c.schedule[i].after_ms, c.schedule[i].count)
                                 for i in range(c.schedule_count)]
        else:
            entry["percent"] = c.percent
        if k in (FaultKind.DELAY, FaultKind.RESTART):
            entry["delay_ms"] = c.delay_ms
        return entry

    @_locked
    def set_connection_hook(self, hook: Optional[Callable[[Connection], None]]) -> None:
        """@brief Runs `hook(connection)` when a client connects to or leaves this endpoint; None removes it.

        pymodbus offers `trace_connect`. It fires for the `tcp` (also with TLS), `rtu-tcp` and
        `ascii-tcp` modes; on the others there are no connections, so it is accepted and never called.
        The open event comes when the socket is accepted, before any data or TLS handshake (a failed
        handshake then closes with `CloseReason.TLS`). A close event follows exactly once for every
        announced connection, also for the clients still connected when the endpoint is closed
        (`CloseReason.ENDPOINT_STOP`). Connections already open when the hook is installed are not
        announced. `Connection.id` is the same in both events and never reused by the endpoint.

        The hook runs on the thread that steps the endpoint with the context lock held, so it may call
        the methods of the devices but must not close or step this endpoint. An exception it raises is
        printed with its traceback. An endpoint has one hook; a new one replaces it.

        ```python
        endpoint.set_connection_hook(lambda c: print(c.id, c.peer, "open" if c.connected else c.reason.name))
        ```
        @param hook A callable taking a Connection; None removes the hook.
        @throws ElkError If the endpoint is closed or the hook cannot be installed.
        """
        handle = self._live()
        if hook is None:
            if lib.elk_endpoint_set_connection_hook(handle, ctypes.cast(None, _lib.CONNECTION_FN), None):
                raise ElkError("cannot remove the connection hook")
            self._connection_ref = None
            return

        def trampoline(_user, _server, event):
            e = event.contents
            try:
                hook(Connection(bool(e.connected), e.id, Transport(e.transport), _decode(e.peer) or "",
                                CloseReason(e.reason)))
            except BaseException:  # an exception must not unwind into C
                traceback.print_exc()

        ref = _lib.CONNECTION_FN(trampoline)
        if lib.elk_endpoint_set_connection_hook(handle, ref, None):
            raise ElkError("cannot install the connection hook")
        self._connection_ref = ref

    @_locked
    def metrics(self) -> str:
        """@brief Prometheus text of this endpoint's counters (the same as `/metrics`).
        @return The text exposition.
        @throws ElkError If it does not fit in 64 MiB.
        """
        size = 32 * 1024
        while size <= 64 * 1024 * 1024:
            buf = ctypes.create_string_buffer(size)
            n = lib.elk_endpoint_metrics(self._live(), buf, size)
            if n:
                return buf.raw[:n].decode()
            size *= 2
        raise ElkError("metrics do not fit in 64 MiB")

    def __enter__(self):
        return self

    def __exit__(self, *exc):
        self.close()


class _Waiter:
    """Sleeps until a descriptor of the endpoint is ready, a deadline passes or wake() is called (any thread)."""

    def __init__(self, loop: "asyncio.AbstractEventLoop"):
        self.loop = loop
        self.future: Optional["asyncio.Future"] = None
        self.watch = True  # False once the loop cannot watch descriptors

    def _set(self) -> None:
        future = self.future
        if future is not None and not future.done():
            future.set_result(None)

    def wake(self) -> None:
        with contextlib.suppress(RuntimeError):  # the loop is closed
            self.loop.call_soon_threadsafe(self._set)

    async def wait(self, entries, seconds: float, interval: float) -> None:
        """Waits at most `seconds` (the library's deadline) for one of `entries` (fd, events) to be ready."""
        if self.watch and entries:
            self.future = self.loop.create_future()
            added = []
            timer = self.loop.call_later(seconds, self._set)
            try:
                try:
                    for fd, events in entries:
                        if events & 1:
                            self.loop.add_reader(fd, self._set)
                            added.append((self.loop.remove_reader, fd))
                        if events & 2:
                            self.loop.add_writer(fd, self._set)
                            added.append((self.loop.remove_writer, fd))
                except NotImplementedError:
                    self.watch = False  # Proactor loop: no add_reader
                except (OSError, ValueError):
                    pass  # an fd this loop cannot watch right now: sleep for this round
                else:
                    await self.future
                    return
            finally:
                timer.cancel()
                for remove, fd in added:
                    with contextlib.suppress(Exception):
                        remove(fd)
                self.future = None
        await asyncio.sleep(min(seconds, interval))


async def _drive(ctx: "Context", endpoint: Optional["Endpoint"], interval: float) -> int:
    """Steps `endpoint` (or every endpoint of `ctx`) on the running loop: poll_fds, wait, step(0), until done."""
    loop = asyncio.get_running_loop()
    waiter = _Waiter(loop)
    owner = endpoint if endpoint is not None else ctx
    owner._waiter = waiter
    table = (_lib.PollFdC * (64 if endpoint is not None else 512))()
    count = ctypes.c_size_t()
    timeout = ctypes.c_int()

    def call(poll, handle):
        """One locked poll_fds + the entries; None if the owner is gone."""
        with ctx._lock:
            if not ctx._h or (endpoint is not None and not endpoint._h):
                return None
            code = poll(handle, table, len(table), ctypes.byref(count), ctypes.byref(timeout))
            if code:
                raise _fail(ctx._h, code, "cannot poll the endpoint")
            return [(table[i].fd, table[i].events) for i in range(count.value)]

    def step(max_wait_ms):
        with ctx._lock:
            if not ctx._h or (endpoint is not None and not endpoint._h):
                return 1
            if endpoint is not None:
                return lib.elk_endpoint_step(endpoint._h, max_wait_ms)
            return lib.elk_step(ctx._h, max_wait_ms)

    try:
        while True:
            if endpoint is not None:
                entries = call(lib.elk_endpoint_poll_fds, endpoint._h)
            else:
                entries = call(lib.elk_poll_fds, ctx._h)
            if entries is None:
                return 0
            if timeout.value > 0:
                await waiter.wait(entries, timeout.value / 1000.0, interval)
            else:
                await asyncio.sleep(0)  # let other tasks run between steps that have no wait
            result = step(0)
            if endpoint is not None:
                endpoint.last_step_result = result
            if result != 0:
                return 1 if result == 2 else 0
    except asyncio.CancelledError:
        if endpoint is not None:
            endpoint.stop()
        else:
            for sv in list(ctx._endpoints):
                sv.stop()
        step(0)  # the final step sees the stop and closes the connections
        raise
    finally:
        owner._waiter = None


class Context:
    """@brief Owns devices and endpoints; the root of the API.

    All methods of a context, its devices and its endpoints share one re-entrant lock, so they may be
    called from any thread. Usable as a context manager; `len(ctx)` is the number of devices and
    iterating it yields them. At most 16 devices and 8 endpoints per context.
    """

    def __init__(self):
        self._lock = threading.RLock()
        out = ctypes.c_void_p()
        lib.elk_create(ctypes.byref(out))
        self._h = out.value
        if not self._h:
            raise ElkError("cannot create a context (memory cannot be mapped)")
        self._endpoints: List[Endpoint] = []
        self._remote_rs485: List[Rs485Options] = []  # own the RTS callbacks of the remotes
        self._devices: Dict[int, Device] = {}
        self._waiter: Optional[_Waiter] = None
        self._serving_all = False
        self._build_refs: List[Any] = []  # objects the description kept alive after elk_build()

    @classmethod
    def _adopt(cls, handle: int) -> "Context":
        """Wraps a context that elk_build() already created; the caller owns the handle."""
        self = cls.__new__(cls)
        self._lock = threading.RLock()
        self._h = handle
        self._endpoints: List[Endpoint] = []
        self._remote_rs485: List[Rs485Options] = []
        self._devices: Dict[int, Device] = {}
        self._waiter: Optional[_Waiter] = None
        self._serving_all = False
        self._build_refs = []
        return self

    @classmethod
    def build(cls, desc: BuildDesc) -> "Context":
        """@brief Builds a whole context in one call from a BuildDesc.

        The Python counterpart of `elk_build()`: devices, their points, endpoint bindings, device
        faults, remotes and endpoints are described as data and created together. Endpoints are
        created but not started, like Context.serve(); drive them with Context.serve_all(),
        Endpoint.step() or Endpoint.start(). On failure the half-built context is closed and the
        exception is raised.
        @param desc The description.
        @return The new Context.
        @throws ElkError If the description is invalid or a device or endpoint cannot be created.
        """
        if not isinstance(desc, BuildDesc):
            raise ElkError(f"build takes a BuildDesc, got {desc!r}")
        # elk_build() copies everything during the call; the ctypes arrays and the strings they
        # point to must stay alive until it returns, and the point callbacks for the context's life.
        keep: List[Any] = []

        devices_c = (_lib.DeviceOptionsC * max(len(desc.devices), 1))()
        for i, spec in enumerate(desc.devices):
            d = devices_c[i]
            name = _text(spec.name)
            d.name = name
            keep.append(name)
            ids = spec.ids
            if isinstance(ids, int) and not isinstance(ids, bool):
                ids = ProtocolIds.device(ids)
            if not isinstance(ids, ProtocolIds):
                raise ElkError(f"ids must be a ProtocolIds or a unit id, got {ids!r}")
            _u((ids.modbus or ModbusId()).address, "unit_id", 256)
            ids_c = _protocol_ids_c(ids)
            ids_c.mqtt = _text(ids.mqtt) if ids.mqtt is not None else None
            d.id = ids_c
            keep.extend([ids_c, ids_c.mqtt])
            gateway = _text(spec.gateway)
            d.gateway = gateway
            d.gateway_unit = _u(spec.gateway_unit, "gateway_unit", 256)
            d.any_unit = bool(spec.any_unit)
            keep.append(gateway)
            points_c = (_lib.PointC * max(len(spec.points), 1))()
            for j, point in enumerate(spec.points):
                p, refs = _point_c(**dict(point))
                points_c[j] = p
                keep.extend(refs)
            d.points = points_c
            d.point_count = len(spec.points)
            keep.append(points_c)
            endpoint_ids = [_text(endpoint_id) for endpoint_id in spec.endpoints]
            endpoints_c = (ctypes.c_char_p * max(len(endpoint_ids), 1))(*endpoint_ids)
            d.endpoints = endpoints_c
            d.endpoint_count = len(endpoint_ids)
            keep.extend(endpoint_ids)
            keep.append(endpoints_c)
            faults_c, faults_keep = _fault_array(spec.faults)
            d.faults = faults_c
            keep.extend(faults_keep)
            _device_data_c(spec, d, keep)
        keep.append(devices_c)

        endpoint_options_c = (_lib.EndpointOptionsC * max(len(desc.endpoints), 1))()
        for i, spec in enumerate(desc.endpoints):
            if isinstance(spec, BuildEndpoint):
                options, faults = spec.options, spec.faults
            else:
                options, faults = spec, {}
            if not isinstance(options, EndpointOptions):
                options = _merge(None, dict(options))
            c, c_keep = options._to_c()
            keep.extend(c_keep)
            faults_c, faults_keep = _fault_array(faults)
            if faults_c is not None:
                c.faults = ctypes.cast(faults_c, ctypes.c_void_p)
            keep.extend(faults_keep)
            endpoint_options_c[i] = c
        keep.append(endpoint_options_c)

        remotes_c = (_lib.RemoteOptionsC * max(len(desc.remotes), 1))()
        for i, spec in enumerate(desc.remotes):
            settings = dict(spec.options)
            unit = settings.pop("unit", 1)
            defaults = dict(transport="tcp", address="127.0.0.1", port=None, timeout_ms=1000,
                            retries=0, path=None, baud=0, data_bits=8, parity=Parity.NONE,
                            stop_bits=1, byte_timeout_ms=0, tls=False, tls_ca_file=None,
                            tls_cert_file=None, tls_key_file=None, tls_server_name=None,
                            tls_verify=True, rs485=None)
            unknown = sorted(set(settings) - set(defaults), key=str)
            if unknown:
                raise ElkError(f"remote {spec.name!r}: unknown option {', '.join(map(repr, unknown))}; "
                               "the options are those of Context.add_remote()")
            defaults.update(settings)
            name = _text(spec.name)
            remotes_c[i].name = name
            remotes_c[i].unit_id = _u(unit, "unit", 256)
            remotes_c[i].options = _client_options(**defaults)
            keep.append(name)
        keep.append(remotes_c)

        options_c = _lib.OptionsC()
        options_c.devices = devices_c
        options_c.device_count = len(desc.devices)
        options_c.endpoints = endpoint_options_c
        options_c.endpoint_count = len(desc.endpoints)
        options_c.remotes = remotes_c
        options_c.remote_count = len(desc.remotes)
        options_c.tui_ms = _u(desc.tui_ms, "tui_ms", 1 << 32)
        out = ctypes.c_void_p()
        code = lib.elk_build(ctypes.byref(out), ctypes.byref(options_c))
        if code:
            raise _fail(None, code, "cannot build the context")

        ctx = cls._adopt(out.value)
        ctx._build_refs = keep
        try:
            i = 0
            while True:
                handle = lib.elk_endpoint_at(ctx._h, i)
                if not handle:
                    break
                ctx._endpoints.append(Endpoint(ctx, handle))
                i += 1
            for i, spec in enumerate(desc.devices):
                dev = ctx._device(lib.elk_device_at(ctx._h, i))
                for function in spec.functions:
                    dev.add_function(function.name, function.callback, modbus=function.modbus)
                for params in spec.custom_faults:
                    dev.set_custom_fault(**dict(params))
            return ctx
        except BaseException:
            ctx.close()
            raise

    def _check_open(self):
        if not self._h:
            raise ElkError("context is closed")

    def _device(self, handle) -> Optional[Device]:
        if not handle:
            return None
        dev = self._devices.get(handle)
        if dev is None:
            dev = self._devices[handle] = Device(self, handle)
        return dev

    def close(self) -> None:
        """@brief Closes every endpoint and releases all memory. Safe to call twice.

        After it, the context's devices and endpoints raise ElkError("context is closed").
        """
        for endpoint in list(self._endpoints):
            endpoint.close()
        with self._lock:
            if self._h:
                lib.elk_destroy(self._h)
                self._h = None
                self._devices.clear()

    @property
    def closed(self) -> bool:
        """@brief True once close() ran.
        """
        return not self._h

    def __enter__(self):
        return self

    def __exit__(self, *exc):
        self.close()

    def __del__(self):
        with contextlib.suppress(Exception):
            self.close()

    def load_config(self, path) -> None:
        """@brief Loads a config file: its devices (and its `(endpoint ...)` section, see config_endpoint_options()).
        @param path Path to the `.scm` file.
        @throws ElkError If the file cannot be read or is invalid; the message names the line.
        """
        with self._lock:
            self._check_open()
            code = lib.elk_load_config(self._h, _text(os.fspath(path)))
            if code:
                raise _fail(self._h, code, "cannot load config")

    def load_config_text(self, text: str) -> None:
        """@brief Loads config text (the contents of a `.scm` file), same as load_config().
        @param text Scheme config text; it is read as data, never evaluated.
        @throws ElkError If the text is invalid; the message names the line.
        """
        with self._lock:
            self._check_open()
            code = lib.elk_load_config_text(self._h, _text(text))
            if code:
                raise _fail(self._h, code, "cannot load config text")

    def set_tui(self, interval_ms: int = 0) -> None:
        """@brief Turns the terminal UI on, changes its interval, or turns it off.

        The terminal UI is the command-line counterpart of the web UI: while it is on, the calls
        that step the context (`Endpoint.serve()`, `Context.serve_all()`) show the point values of
        every device of the context every `interval_ms` milliseconds, as a table when stdout is a
        terminal and as text or JSON lines otherwise. It belongs to the context, not to an endpoint,
        so a context with no endpoint shows its devices too.
        @param interval_ms 0 turns it off; otherwise 10 to 60000.
        @throws ElkError If the context is closed or the interval is out of range.
        """
        with self._lock:
            self._check_open()
            code = lib.elk_set_tui(self._h, int(interval_ms))
            if code:
                raise _fail(self._h, code, "cannot set the terminal UI")

    def add_device(self, ids: Union[ProtocolIds, int], name: Optional[str] = None) -> Device:
        """@brief Adds an empty device.

        Devices may share a unit id as long as they are served by different endpoints: the conflict
        is reported by Device.add_endpoint() when both are assigned to the same endpoint.
        @param ids Its ProtocolIds (a Modbus unit id of 0-255 and an optional MQTT prefix), or
            just the unit id.
        @param name Optional name (1 to 63 lowercase letters, digits or "-"), shown in logs and by Device.info().
        @return The Device.
        @throws ElkError If the unit id is above 255, the MQTT prefix is invalid or too long, the name
            is longer than 63 bytes or the limit of 16 devices is reached.
        """
        with self._lock:
            self._check_open()
            if isinstance(ids, int) and not isinstance(ids, bool):
                ids = ProtocolIds.device(ids)
            if not isinstance(ids, ProtocolIds):
                raise ElkError(f"ids must be a ProtocolIds or a unit id, got {ids!r}")
            _u((ids.modbus or ModbusId()).address, "unit_id", 256)
            c = _protocol_ids_c(ids)
            out = ctypes.c_void_p()
            code = lib.elk_add_device(self._h, ctypes.byref(c), _text(name), ctypes.byref(out))
            if code:
                raise _fail(self._h, code, "cannot add device")
            return self._device(out.value)

    def remove_device(self, device: Device) -> None:
        """@brief Removes a device from the context; the object raises ElkError afterwards.

        Its unit id, name and MQTT prefix can be used again, and the devices after it move up one
        position in `devices`. The next add_device() reuses its memory.
        @param device A Device of this context.
        @throws ElkError If an endpoint still serves it (close the endpoint first) or it was
            already removed.
        """
        with self._lock:
            self._check_open()
            if not isinstance(device, Device) or device._ctx is not self:
                raise ElkError("device must be a Device of this context")
            handle = device._live()
            code = lib.elk_remove_device(handle)
            if code:
                raise _fail(self._h, code, "cannot remove device")
            device._h = None
            self._devices.pop(handle, None)

    def find_device(self, unit_id: int) -> Optional[Device]:
        """@brief The device with this unit id.
        @param unit_id Unit id.
        @return The Device, or None.
        """
        with self._lock:
            self._check_open()
            return self._device(lib.elk_find_device(self._h, _u(unit_id, "unit_id", 256)))

    @property
    def devices(self) -> List[Device]:
        """@brief The devices of the context, in the order they were added.
        """
        with self._lock:
            self._check_open()
            return [self._device(lib.elk_device_at(self._h, i))
                    for i in range(lib.elk_device_count(self._h))]

    def __iter__(self) -> Iterator[Device]:
        return iter(self.devices)

    def __len__(self) -> int:
        with self._lock:
            self._check_open()
            return lib.elk_device_count(self._h)

    def add_remote(self, name: str, transport: Union[str, int, Transport] = "tcp", address: str = "127.0.0.1",
                   port: Optional[int] = None, unit: int = 1, timeout_ms: int = 1000, retries: int = 0,
                   path: Optional[str] = None, baud: int = 0, data_bits: int = 8,
                   parity: Union[str, int, Parity] = Parity.NONE, stop_bits: int = 1,
                   byte_timeout_ms: int = 0, tls: bool = False, tls_ca_file: Optional[str] = None,
                   tls_cert_file: Optional[str] = None, tls_key_file: Optional[str] = None,
                   tls_server_name: Optional[str] = None, tls_verify: bool = True,
                   rs485: Optional[Rs485Options] = None) -> RemoteInfo:
        """@brief Declares a remote: a real PLC this context is the master of (the `(remote ...)` form of a config).

        Point actions and machines reach it with `remote-write`, `remote-read`, `remote-ok?` and
        `remote-age-ms`. Requests are queued (16 per remote), sent one at a time and completed on
        later steps of the context's wait loop, so no server ever blocks. A remote lives until the
        context is closed. The settings are those of Client; network transports need an IP address as
        `address`.
        @param name 1 to 31 letters, digits, `.`, `-` or `_`; unique in the context.
        @param transport Framing and carrier as for Client: `"tcp"`, `"udp"`, `"rtu-tcp"`, `"rtu-udp"`, `"ascii-tcp"`, `"ascii-udp"`, `"rtu-device"`, `"ascii-device"` or `"mqtt"` (an MQTT 3.1.1 publisher to the broker at `address`/`port`; publishes the devices that set a MQTT prefix).
        @param address IP address of the PLC (network transports); a host name is refused.
        @param port Port of the PLC; defaults to 1502, 802 with `tls`, or 1883 for `"mqtt"`.
        @param unit Unit id of calls that do not name one.
        @param timeout_ms How long to wait for each reply.
        @param retries Extra attempts after a timeout.
        @param path Serial transports: the device, for example `/dev/ttyUSB0`.
        @param baud Serial transports: the speed; 0 keeps the device's.
        @param data_bits Serial transports: 7 or 8 (RTU always uses 8).
        @param parity Serial transports: parity.
        @param stop_bits Serial transports: 1 or 2.
        @param byte_timeout_ms Stream transports: longest gap between the bytes of one reply; 0 is off.
        @param tls TLS over TCP (`"tcp"` transport only).
        @param tls_ca_file TLS: PEM file of the CA(s) trusted; None is the system trust store.
        @param tls_cert_file TLS: PEM client certificate.
        @param tls_key_file TLS: PEM private key; None means it is in `tls_cert_file`.
        @param tls_server_name TLS: name to verify and send as SNI; None is `address`.
        @param tls_verify TLS: verify the server certificate (the default); False trusts anyone.
        @param rs485 Serial transports: RS-485 direction control, an Rs485Options; None is off.
        @return The state of the new remote.
        @throws ElkError If the name is taken or invalid, the limit of 8 is reached, the options are invalid or
                the address is not an IP address.
        """
        c = _client_options(transport, address, port, timeout_ms, retries, path, baud, data_bits, parity, stop_bits,
                            byte_timeout_ms, tls, tls_ca_file, tls_cert_file, tls_key_file, tls_server_name,
                            tls_verify, rs485)
        with self._lock:
            self._check_open()
            code = lib.elk_context_add_remote(self._h, _text(name), ctypes.byref(c), _u(unit, "unit", 256))
            if code:
                raise _fail(self._h, code, "cannot add the remote")
            if rs485 is not None:
                self._remote_rs485.append(rs485)  # keeps the RTS callback alive
            return self.remote(name)

    @property
    def remotes(self) -> List[RemoteInfo]:
        """@brief The state of every remote, in declaration order (config files first as they were read).
        """
        with self._lock:
            self._check_open()
            out = []
            for i in range(lib.elk_remote_count(self._h)):
                info = _lib.RemoteInfoC()
                if lib.elk_remote_info_at(self._h, i, ctypes.byref(info)) == 0:
                    out.append(RemoteInfo._from_c(info))
            return out

    def remove_remote(self, name: str) -> None:
        """@brief Removes the remote called `name` and closes its connection.

        Requests still waiting for it are dropped, and a gateway request in flight is answered with
        exception 0x0A.
        @param name Remote name.
        @throws ElkError If there is no such remote, or a device still uses it (as its gateway, or
            in a machine, point action or custom fault of a config): remove that device first.
        """
        with self._lock:
            self._check_open()
            code = lib.elk_remove_remote(self._h, _text(name))
            if code:
                raise _fail(self._h, code, f"cannot remove remote {name!r}")

    def remote(self, name: str) -> RemoteInfo:
        """@brief The state of the remote called `name`.
        @param name Remote name.
        @return A snapshot; call again for fresh counters.
        @throws ElkError If there is no such remote.
        """
        with self._lock:
            self._check_open()
            info = _lib.RemoteInfoC()
            code = lib.elk_remote_info(self._h, _text(name), ctypes.byref(info))
            if code:
                raise ElkError(f"no remote named {name!r}", Status(code))
            return RemoteInfo._from_c(info)

    def remote_write(self, name: str, space, address: int, value: int, unit: Optional[int] = None) -> None:
        """@brief Queues a write of one coil (FC 05) or holding register (FC 06) of a remote; it is sent, not awaited.

        The host counterpart of the `remote-write` statement: it never blocks, so a hook or a point
        callback may call it (a written hook or an on_write callback that forwards a client write to
        the PLC). The writes of one remote are sent in the
        order they were queued; the reply is only counted (remote()).
        @param name Remote name.
        @param space `"coil"` or `"holding"` (or a Space).
        @param address Address on the remote, 0-65535.
        @param value Coil: true or nonzero is on. Holding register: the raw value 0-65535.
        @param unit Unit id 1-247 to address; None is the remote's own.
        @throws ElkError If the remote is unknown or an MQTT publisher, an argument is invalid or its queue (16) is full.
        """
        sp = int(_coerce(Space, space, "space"))
        with self._lock:
            self._check_open()
            code = lib.elk_remote_write(self._h, _text(name), _u(unit or 0, "unit", 248), sp,
                                           _u(address, "address", 65536), _u(int(value), "value", 65536))
            if code:
                raise _fail(self._h, code, "cannot queue the remote write")

    def remote_read(self, name: str, space, address: int, device: "Device", into_space, into_address: int,
                    unit: Optional[int] = None) -> None:
        """@brief Queues a read of one point of a remote; the reply is stored in a point of `device` when it arrives.

        The host counterpart of the `remote-read` statement: it never blocks, so a hook or a point
        callback may call it (an access hook or an on_read callback that refreshes a point from the
        PLC, the client getting the previous reply). The reply is stored on a later step like a host
        write: the point freezes as after a client write and no hook or point callback runs. An
        exception, a timeout or a connection error stores nothing.
        @param name Remote name.
        @param space Table of the remote point.
        @param address Address on the remote, 0-65535.
        @param device Device of this context that receives the value.
        @param into_space Table of the target point: a bit table for a bit, a register table for a register.
        @param into_address First address of the target point (not a string).
        @param unit Unit id 1-247 to address; None is the remote's own.
        @throws ElkError If the remote is unknown or an MQTT publisher, an argument is invalid, the target point is missing or does not match, or the queue is full.
        """
        sp = int(_coerce(Space, space, "space"))
        into = int(_coerce(Space, into_space, "space"))
        with self._lock:
            self._check_open()
            code = lib.elk_remote_read(self._h, _text(name), _u(unit or 0, "unit", 248), sp,
                                          _u(address, "address", 65536), device._live(), into,
                                          _u(into_address, "address", 65536))
            if code:
                raise _fail(self._h, code, "cannot queue the remote read")

    def config_endpoint_options(self) -> Optional[EndpointOptions]:
        """@brief The `(endpoint ...)` section of the loaded config as EndpointOptions.
        @return The options, or None when no config is loaded or it has no `(endpoint ...)` section.
        """
        with self._lock:
            self._check_open()
            c = _lib.EndpointOptionsC()
            if lib.elk_config_endpoint_options(self._h, ctypes.byref(c)):
                return None
            return EndpointOptions._from_c(c)

    def config_endpoint_faults(self, index: int = 0) -> Dict[str, Dict[str, Any]]:
        """@brief The endpoint faults of the `(endpoint ...)` section number `index` of the loaded config.
        @param index Position of the section (0 is config_endpoint_options()).
        @return One entry per `(fault ...)`, keyed by kind name (`"delay"`, `"drop"`, `"disconnect"`, `"corrupt"`, `"restart"`), as the keyword arguments of Endpoint.set_fault(); empty when there are none or no config is loaded. Context.serve_config() sets them on the endpoint it starts.
        """
        with self._lock:
            self._check_open()
            out: Dict[str, Dict[str, Any]] = {}
            for kind in (FaultKind.DELAY, FaultKind.DROP, FaultKind.DISCONNECT, FaultKind.CORRUPT, FaultKind.RESTART):
                c = _lib.FaultC()
                if not lib.elk_config_endpoint_fault(self._h, index, int(kind), ctypes.byref(c)):
                    continue
                entry: Dict[str, Any] = {}
                if c.schedule_count:
                    entry["schedule"] = [(c.schedule[i].after_ms, c.schedule[i].count)
                                         for i in range(c.schedule_count)]
                else:
                    entry["percent"] = c.percent
                if kind in (FaultKind.DELAY, FaultKind.RESTART):
                    entry["delay_ms"] = c.delay_ms
                out[kind.name.lower()] = entry
            return out

    @property
    def endpoints(self) -> List["Endpoint"]:
        """@brief The endpoint objects of the context, in creation order.

        They may be created but not started, as after Context.build(); a closed endpoint is removed.
        """
        with self._lock:
            self._check_open()
            return list(self._endpoints)

    @property
    def running_endpoints(self) -> List[EndpointOptions]:
        """@brief The options of every running endpoint of the context, in creation order.
        """
        with self._lock:
            self._check_open()
            out = []
            while True:
                h = lib.elk_endpoint_at(self._h, len(out))
                if not h:
                    return out
                c = _lib.EndpointOptionsC()
                lib.elk_endpoint_options(h, ctypes.byref(c))
                out.append(EndpointOptions._from_c(c))

    def check_endpoint(self, options: Optional[EndpointOptions] = None, **overrides) -> None:
        """@brief Validates options exactly as serve() would, without starting anything.
        @param options Endpoint settings; default settings when None.
        @param overrides EndpointOptions fields to override, as keyword arguments.
        @throws ElkError If serve() would reject them.
        """
        options = _merge(options, overrides)
        with self._lock:
            self._check_open()
            c, keep = options._to_c()
            code = lib.elk_endpoint_check(self._h, ctypes.byref(c))
            del keep
            if code:
                raise _fail(self._h, code, "invalid endpoint options")

    def serve(self, options: Optional[EndpointOptions] = None, **overrides) -> Endpoint:
        """@brief Creates an endpoint for the devices assigned to its id.

        The id is required (`id=` or EndpointOptions.id), and the endpoint serves only the devices
        that list it with Device.add_endpoint(); a device that lists no endpoint is not served.
        Not started: call Endpoint.start(), Endpoint.run() or Endpoint.step(). A device added later is not
        served by this endpoint.

        ```python
        dev = ctx.add_device(1)
        dev.add_endpoint("main")
        endpoint = ctx.serve(id="main", port=0).start()
        ```
        @param options Endpoint settings; default settings (TCP on 127.0.0.1:1502, no id) when None.
        @param overrides EndpointOptions fields to override, as keyword arguments.
        @return The Endpoint.
        @throws ElkError If the options are invalid, the id is missing, no device is assigned to it or the transport cannot start (for example the port is in use); `status` tells which.
        """
        options = _merge(options, overrides)
        with self._lock:
            self._check_open()
            c, keep = options._to_c()
            out = ctypes.c_void_p()
            code = lib.elk_endpoint_create(self._h, ctypes.byref(c), ctypes.byref(out))
            del keep
            endpoint = self._new_endpoint(code, out.value)
            endpoint._rs485 = options.rs485  # keeps the RTS callback alive
            return endpoint

    def serve_config(self) -> Endpoint:
        """@brief Creates an endpoint from the `(endpoint ...)` section of the loaded config.
        @return The Endpoint, not started.
        @throws ElkError As serve().
        """
        with self._lock:
            self._check_open()
            out = ctypes.c_void_p()
            code = lib.elk_endpoint_create_from_config(self._h, ctypes.byref(out))
            return self._new_endpoint(code, out.value)

    async def serve_all(self, poll_interval: float = 0.005) -> int:
        """@brief Serves every endpoint of this context inside the running asyncio event loop with one wait.

        The asyncio counterpart of `elk_run()`: one coroutine drives all endpoints (`elk_step()`),
        watching their sockets together, and returns once every endpoint stopped or finished. With no
        endpoint it keeps stepping the context while it has devices or remotes, so devices tick and
        remotes are served in the same loop, until the task is cancelled. Everything said for Endpoint.serve() applies: no thread, the steps run on the
        loop's thread, cancelling stops every endpoint after a final step and does not close them, and
        `poll_interval` is the fallback sleep. The endpoints must not be started on threads or served
        individually meanwhile.

        ```python
        dev.add_endpoint("tcp")
        dev.add_endpoint("udp")
        a = ctx.serve(id="tcp", port=1502)
        b = ctx.serve(id="udp", transport="udp", port=1502)
        await ctx.serve_all()          # until a and b are stopped
        ```
        @param poll_interval Longest sleep between steps in the fallback that cannot watch descriptors, in seconds.
        @return 0 after a clean stop, 1 on a poll error.
        @throws ElkError If the context is closed, an endpoint runs on a thread or is served, or this coroutine already runs.
        """
        with self._lock:
            self._check_open()
            if self._serving_all or any(sv._thread is not None or sv._serving for sv in self._endpoints):
                raise ElkError("endpoints of this context are already running")
            self._serving_all = True
            for sv in self._endpoints:
                sv._stopping = False
        try:
            return await _drive(self, None, poll_interval)
        finally:
            self._serving_all = False

    def _new_endpoint(self, code, handle):
        if code:
            raise _fail(self._h, code, "cannot create endpoint")
        endpoint = Endpoint(self, handle)
        self._endpoints.append(endpoint)
        return endpoint


def _merge(options: Optional[EndpointOptions], overrides) -> EndpointOptions:
    options = EndpointOptions() if options is None else options
    if overrides:
        try:
            options = dataclasses.replace(options, **overrides)
        except TypeError as exc:
            raise ElkError(f"invalid endpoint option: {exc}") from None
    return options


def probe(options: EndpointOptions, unit_id: int, timeout_ms: int = 2000) -> bool:
    """@brief Checks that a server answers: one FC 08 sub-function 0 echo to `unit_id`; see probe_or_raise().

    It blocks the caller and takes no lock, so it works while a started endpoint runs on its thread.
    @param options Settings of the endpoint to probe, for example Context.config_endpoint_options().
    @param unit_id Unit to ask, not 0.
    @param timeout_ms Time to wait for the reply.
    @return True for the echo or a Modbus exception reply; False otherwise.
    """
    try:
        probe_or_raise(options, unit_id, timeout_ms)
    except ElkError:
        return False
    return True


def probe_or_raise(options: EndpointOptions, unit_id: int, timeout_ms: int = 2000) -> None:
    """@brief As probe(), but raises with the reason.

    Works over tcp, udp, rtu-tcp, rtu-udp, ascii-tcp and ascii-udp. An address of `0.0.0.0` is reached
    through loopback; a TLS endpoint is only connected to. A fault that drops or delays replies on the
    unit makes it fail.
    @param options Settings of the endpoint to probe.
    @param unit_id Unit to ask, not 0.
    @param timeout_ms Time to wait for the reply.
    @throws ElkError On a timeout, a refused connection, a malformed reply, a serial or fd transport, or unit 0.
    """
    c, keep = options._to_c()
    code = lib.elk_probe(ctypes.byref(c), _u(unit_id, "unit_id", 256),
                            _u(timeout_ms, "timeout_ms", 1 << 32))
    del keep
    if code:
        raise _fail(None, code, "probe failed")


def rtu_timing(baud: int, frame_gap_ms: int = 0) -> RtuTiming:
    """@brief Computes the RTU timing an endpoint would use.
    @param baud Baud rate; 0 unknown.
    @param frame_gap_ms Explicit inter-frame gap; 0 derives it from `baud` (20 ms when `baud` is 0).
    @return An RtuTiming.
    """
    t35 = ctypes.c_uint32()
    gap = ctypes.c_uint32()
    lib.elk_rtu_timing(_u(baud, "baud", 1 << 32), _u(frame_gap_ms, "frame_gap_ms", 1 << 32),
                          ctypes.byref(t35), ctypes.byref(gap))
    return RtuTiming(t35.value, gap.value)


def _frame_bytes(data) -> bytes:
    """Bytes of a frame given as bytes-like, as hex text ("01 03 00", "01:03", "0x01,0x03") or as
    ASCII frame text starting with ':' (CR LF is added when missing)."""
    if not isinstance(data, str):
        return bytes(data)
    text = data.strip()
    if text.startswith(":"):
        return text.encode("latin-1", errors="replace") + b"\r\n"
    digits = text.replace("0x", "").replace("0X", "")
    for sep in " \t\r\n:,-":
        digits = digits.replace(sep, "")
    try:
        return bytes.fromhex(digits)
    except ValueError:
        raise ElkError(f"cannot read the frame {data[:40]!r} as hex") from None


def decode_frame(data, framing="auto", direction="auto", as_dict: bool = False) -> Union[str, dict]:
    """@brief Decodes one captured Modbus frame into readable text, or a dict.

    The result lists the ADU fields (MBAP transaction/protocol/length/unit, RTU or ASCII address and
    CRC or LRC with whether it matches), the function code and its name, the direction and every
    field of the PDU of each function code elk supports; other function codes keep their data
    raw. A damaged frame (bad checksum, wrong length, truncated fields) is not an error: every field
    that could be read is there, then the problems (`errors`, and `ok` is False; values a server
    would refuse are `warnings`). A frame that is valid in several framings lists each candidate
    (`ambiguous`). It needs no context and no endpoint; see `elk --decode` for the same thing on
    the command line.
    @param data The frame: bytes-like, hex text (`"01 03 00 00 00 01 84 0A"`, also `01:03:...` or `0x01,...`), or the ASCII frame text starting with `:`.
    @param framing A Framing or its name: `"auto"` (default), `"mbap"`, `"rtu"` or `"ascii"`.
    @param direction A Direction or its name: `"auto"` (default), `"request"` or `"response"`.
    @param as_dict Return the parsed JSON object (a dict) instead of the text.
    @return The text, one `key: value` line per field, or the dict with the same fields.
    @throws ElkError For a frame above 4096 bytes, text that is not hex, or an unknown framing or direction.
    """
    frame = _frame_bytes(data)
    framing = int(_coerce(Framing, framing, "framing"))
    direction = int(_coerce(Direction, direction, "direction"))
    out = ctypes.create_string_buffer(65536)
    out_len = ctypes.c_size_t()
    code = lib.elk_decode_frame(frame, len(frame), framing, direction, bool(as_dict), out, len(out),
                                   ctypes.byref(out_len))
    if code not in (Status.OK, Status.FRAME):
        raise ElkError("cannot decode the frame (at most 4096 bytes)", Status(code))
    text = out.raw[:out_len.value].decode("ascii", errors="replace")
    return json.loads(text) if as_dict else text


_VALUE_WIDTH = {ValueType.U16: 1, ValueType.S16: 1, ValueType.U32: 2, ValueType.S32: 2, ValueType.F32: 2,
                ValueType.U64: 4, ValueType.S64: 4, ValueType.F64: 4}


def _value_args(type, word_order, byte_order):
    type = _coerce(ValueType, type, "type")
    if type not in _VALUE_WIDTH:
        raise ElkError("type must be a numeric ValueType (BOOL and STRING have no register value)",
                          Status.INVALID)
    return (type, int(type), int(_coerce(WordOrder, word_order, "word_order")),
            int(_coerce(ByteOrder, byte_order, "byte_order")))


def registers_to_value(registers, type=ValueType.U16, word_order=WordOrder.HIGH_FIRST,
                       byte_order=ByteOrder.BIG) -> Union[int, float]:
    """@brief Decodes one number from raw registers, as a point of that type and orders is read.

    It is the code that serves the points (`elk_registers_to_value()`), so it also decodes what a
    client read from a elk server. The four usual layouts of 32-bit values are `ABCD`
    (`HIGH_FIRST`, `BIG`), `CDAB` (`LOW_FIRST`, `BIG`), `BADC` (`HIGH_FIRST`, `LITTLE`) and `DCBA`
    (`LOW_FIRST`, `LITTLE`). Only as many registers as the type uses are read (1, 2 or 4).
    @param registers The raw 16-bit register values, low address first, as `Client.read_holding_registers()` returns them.
    @param type A ValueType or its name (`"f32"`, `"s64"`...); `U16` by default. Not `BOOL` or `STRING`.
    @param word_order A WordOrder or its name: which register of a 32 or 64-bit value comes first.
    @param byte_order A ByteOrder or its name; `LITTLE` swaps the two bytes of every register.
    @return An int for the integer types (U64 and S64 are exact) and a float for `F32` and `F64`.
    @throws ElkError For a type that is not numeric, an unknown order or too few registers.
    """
    kind, code, word, byte = _value_args(type, word_order, byte_order)
    width = _VALUE_WIDTH[kind]
    regs = [int(r) for r in registers]
    if len(regs) < width:
        raise ElkError(f"{kind.name} needs {width} register{'s' if width > 1 else ''}, got {len(regs)}",
                          Status.INVALID)
    if any(not 0 <= r <= 0xFFFF for r in regs[:width]):
        raise ElkError("registers are 16-bit unsigned values", Status.INVALID)
    array = (ctypes.c_uint16 * width)(*regs[:width])
    out = _lib.ValueC()
    status = lib.elk_registers_to_value(array, width, code, word, byte, ctypes.byref(out))
    if status != Status.OK:
        raise ElkError("cannot decode the registers", Status(status))
    return _value_py(out, None)


_INT_RANGE = {ValueType.U16: (0, 0xFFFF), ValueType.S16: (-0x8000, 0x7FFF),
              ValueType.U32: (0, 0xFFFFFFFF), ValueType.S32: (-(1 << 31), (1 << 31) - 1),
              ValueType.U64: (0, (1 << 64) - 1), ValueType.S64: (-(1 << 63), (1 << 63) - 1)}
_F32_MAX = 3.4028234663852886e38


def _number_c(kind, value):
    """@brief The elk_value_t of a number as the register encoding of `kind` takes it.

    Integer types clamp to their range, round fractions (half away from zero) and take NaN as 0;
    `F32` turns a finite value outside its range into an infinity.
    """
    out = _lib.ValueC()
    out.type = kind
    name = "as_" + kind.name.lower()
    if kind in _INT_RANGE:
        low, high = _INT_RANGE[kind]
        if isinstance(value, float):
            if math.isnan(value):
                number = 0
            elif math.isinf(value):
                number = high if value > 0 else low
            else:
                number = int(math.floor(abs(value) + 0.5)) * (1 if value >= 0 else -1)
        else:
            number = int(value)
        setattr(out.value, name, min(max(number, low), high))
    else:
        number = float(value)
        if kind == ValueType.F32 and math.isfinite(number) and abs(number) > _F32_MAX:
            number = math.copysign(math.inf, number)
        setattr(out.value, name, number)
    return out


def _exact_value_c(kind, value) -> "_lib.ValueC":
    """@brief The elk_value_t a write of `value` to a point of type `kind` takes, refusing what does not fit.

    The C call takes the point's own type and converts nothing, so the checks are here: a bool for a
    bit, an int (or an integral float) inside the range for an integer type, any number for a float
    type, a str for text.
    """
    out = _lib.ValueC()
    out.type = kind
    if kind == ValueType.BOOL:
        if not isinstance(value, bool):
            raise ElkError("a coil takes a bool", Status.INVALID)
        out.value.as_bool = value
    elif kind == ValueType.STRING:
        if not isinstance(value, str):
            raise ElkError("a string point takes a str", Status.INVALID)
        out.text = value.encode("latin-1", errors="replace")
    elif isinstance(value, bool) or not isinstance(value, (int, float)):
        raise ElkError(f"cannot write a {type(value).__name__}: use a number", Status.INVALID)
    elif kind in (ValueType.F32, ValueType.F64):
        setattr(out.value, "as_" + kind.name.lower(), float(value))
    elif kind in _INT_RANGE:
        if isinstance(value, float) and (not math.isfinite(value) or value != int(value)):
            raise ElkError(f"{value} is not a whole number, which {kind.name} needs", Status.INVALID)
        low, high = _INT_RANGE[kind]
        if not low <= int(value) <= high:
            raise ElkError(f"{value} is outside the range of {kind.name}", Status.INVALID)
        setattr(out.value, "as_" + kind.name.lower(), int(value))
    else:
        raise ElkError("the type has no register encoding", Status.INVALID)
    return out


def value_to_registers(value, type=ValueType.U16, word_order=WordOrder.HIGH_FIRST,
                       byte_order=ByteOrder.BIG) -> List[int]:
    """@brief Encodes one number into raw registers, the inverse of registers_to_value().

    Integer types clamp to their range, round fractions and take NaN as 0; `F32` and `F64` keep NaN
    and infinity. An int given for `U64` or `S64` is encoded exactly (`elk_value_to_registers()`).
    @param value The number.
    @param type A ValueType or its name; `U16` by default. Not `BOOL` or `STRING`.
    @param word_order A WordOrder or its name: which register of a 32 or 64-bit value comes first.
    @param byte_order A ByteOrder or its name; `LITTLE` swaps the two bytes of every register.
    @return The registers (1, 2 or 4 ints), low address first, ready for `Client.write_registers()`.
    @throws ElkError For a type that is not numeric or an unknown order.
    """
    kind, _, word, byte = _value_args(type, word_order, byte_order)
    regs = (ctypes.c_uint16 * 4)()
    count = ctypes.c_size_t(4)
    status = lib.elk_value_to_registers(ctypes.byref(_number_c(kind, value)), word, byte, regs,
                                           ctypes.byref(count))
    if status != Status.OK:
        raise ElkError("cannot encode the value", Status(status))
    return list(regs)[:count.value]


def registers_to_text(registers, byte_order=ByteOrder.BIG) -> str:
    """@brief Decodes ASCII text from registers (two characters each) up to the first zero byte.
    @param registers The raw register values holding the text.
    @param byte_order A ByteOrder or its name; `LITTLE` swaps the two bytes of every register.
    @return The text.
    @throws ElkError For more than 123 registers or an unknown byte order.
    """
    regs = [int(r) & 0xFFFF for r in registers]
    out, buf = _value_out()
    status = lib.elk_registers_to_value((ctypes.c_uint16 * max(len(regs), 1))(*regs), len(regs),
                                           int(ValueType.STRING), int(WordOrder.HIGH_FIRST),
                                           int(_coerce(ByteOrder, byte_order, "byte_order")), ctypes.byref(out))
    if status != Status.OK:
        raise ElkError("cannot decode the text (at most 123 registers)", Status(status))
    return buf.value.decode("ascii", errors="replace")


def text_to_registers(text: str, count: int, byte_order=ByteOrder.BIG) -> List[int]:
    """@brief Encodes ASCII text into `count` registers, padding with zero bytes.
    @param text The text, at most `2 * count` ASCII characters.
    @param count How many registers to fill, 1 to 123.
    @param byte_order A ByteOrder or its name; `LITTLE` swaps the two bytes of every register.
    @return The registers.
    @throws ElkError For text that does not fit or is not ASCII, a bad count or an unknown byte order.
    """
    try:
        data = text.encode("ascii")
    except UnicodeEncodeError:
        raise ElkError("text must be ASCII", Status.INVALID) from None
    value = _lib.ValueC()
    value.type, value.text = ValueType.STRING, data
    regs = (ctypes.c_uint16 * max(count, 1))()
    room = ctypes.c_size_t(count)
    status = lib.elk_value_to_registers(ctypes.byref(value), int(WordOrder.HIGH_FIRST),
                                           int(_coerce(ByteOrder, byte_order, "byte_order")), regs,
                                           ctypes.byref(room))
    if status != Status.OK:
        raise ElkError(f"cannot encode the text into {count} registers", Status(status))
    return list(regs)[:count]


def library_version() -> str:
    """@brief The version of the loaded library (`elk_version()`).
    @return The version string.
    """
    return _lib.LIBRARY_VERSION


_log_ref = None


def set_log_level(level) -> None:
    """@brief Sets the minimum level of the process-wide log.
    @param level A LogLevel or its name.
    """
    lib.elk_set_log_level(int(_coerce(LogLevel, level, "log level")))


def set_log_format(fmt) -> None:
    """@brief Sets the layout of the process-wide log lines.
    @param fmt A LogFormat or its name: `"text"` or `"json"`; with JSON, `message` of a log sink is a JSON object.
    """
    lib.elk_set_log_format(int(_coerce(LogFormat, fmt, "log format")))


def set_log_sink(callback: Optional[Callable[[LogLevel, str], None]]) -> None:
    """@brief Sends log lines to `callback(level, message)` instead of stderr; None restores stderr.

    Process-wide. The callback runs on the thread that logs, which is the endpoint thread while a
    endpoint is started, and with the context lock held: keep it short and do not block in it. An
    exception it raises is ignored.
    @param callback A callable taking a LogLevel and the message string, or None.
    """
    global _log_ref

    if callback is None:
        lib.elk_set_log_sink(ctypes.cast(None, _lib.LOG_FN), None)
        _log_ref = None
        return

    def trampoline(_user, level, message):
        try:
            callback(LogLevel(level), message.decode(errors="replace"))
        except Exception:  # an exception must not unwind into C
            pass

    ref = _lib.LOG_FN(trampoline)
    _log_ref = ref  # keep it alive for as long as C may call it
    lib.elk_set_log_sink(ref, None)


@dataclass
class Served:
    """@brief What serve() yields.
    @param context The Context.
    @param endpoint The started Endpoint.
    @param port The port actually served (the HTTP endpoint port is separate).
    """
    context: Context
    endpoint: Endpoint
    port: int

    def device(self, unit_id: int) -> Device:
        """@brief The device with this unit id.
        @param unit_id Unit id.
        @return The Device.
        @throws ElkError If there is none.
        """
        dev = self.context.find_device(unit_id)
        if dev is None:
            raise ElkError(f"no device with unit id {unit_id}")
        return dev


@contextlib.contextmanager
def serve(config=None, config_text: Optional[str] = None, **options):
    """@brief Context manager for tests: loads a config, serves it from a background thread and cleans up on exit.

    The endpoint uses the config's first `(endpoint ...)` section and serves the devices assigned to
    it; the keyword arguments you pass override its fields (`transport`, `port`, `address`, any
    EndpointOptions field). A config without an `(endpoint ...)` section, which the binary only
    simulates, gets an endpoint with the config defaults (TCP 1502) and the id `"default"` (or the
    `id` you pass), and every device of the config is assigned to it. In a network transport, `port=0`
    picks a free port (read it from Served.port). On exit it stops the thread and destroys the context.

    ```python
    with elk.serve(config="profiles/minimal.scm", port=0) as srv:
        srv.device(1).set_value("holding", 0, 1234)   # a client on srv.port now reads 1234
    ```
    @param config Path to a config file; this or `config_text` is required.
    @param config_text The config as text (written to a temporary file); not with `config`.
    @param options EndpointOptions fields to override.
    @return A context manager yielding a Served.
    @throws ElkError If neither or both of `config` and `config_text` are given, the config is invalid or the endpoint cannot start.
    """
    if config is not None and config_text is not None:
        raise ElkError("pass config or config_text, not both")
    if config is None and config_text is None:
        raise ElkError("serve() needs config or config_text: the devices to serve come from a config")
    ctx = Context()
    try:
        base = None
        tmp = None
        try:
            if config_text is not None:
                with tempfile.NamedTemporaryFile("w", suffix=".scm", delete=False) as f:
                    f.write(config_text)
                tmp = config = f.name
            ctx.load_config(config)
            base = ctx.config_endpoint_options()
        finally:
            if tmp:
                os.unlink(tmp)
        opts = _merge(base or EndpointOptions(id="default"), options)
        if base is None:
            # No (endpoint ...) section: no device lists an endpoint, so assign them all to this one.
            for dev in ctx.devices:
                dev.add_endpoint(opts.id)
        endpoint = ctx.serve(opts)
        endpoint.start()
        yield Served(ctx, endpoint, endpoint.port)
    finally:
        ctx.close()


class ModbusException(ElkError):
    """@brief The server answered a request with a Modbus exception.

    A subclass of ElkError, so `except ElkError` catches it too; its `status` is Status.EXCEPTION.
    @param message The message of the client.
    @param code The Modbus exception code: 1 illegal function, 2 illegal data address, 3 illegal data
        value, 4 server device failure, 11 gateway target failed to respond; a server may use others.
        255 is a CANopen service failure of Client.canopen_request().
    @param data Reply bytes that came with the exception (the CANopen failure payload), else empty.
    """

    def __init__(self, message: str, code: int, data: bytes = b""):
        super().__init__(message, Status.EXCEPTION)
        self.code = code
        self.data = data


class CommEventCounter(NamedTuple):
    """@brief The reply of Client.get_comm_event_counter().
    @param status The status word: 0 ready, 0xFFFF busy.
    @param event_count The device's communication event counter.
    """
    status: int
    event_count: int


class CommEventLog(NamedTuple):
    """@brief The reply of Client.get_comm_event_log().
    @param status The status word.
    @param event_count The communication event counter.
    @param message_count The message counter.
    @param events The event bytes, at most 64.
    """
    status: int
    event_count: int
    message_count: int
    events: bytes


class DeviceIdentification(NamedTuple):
    """@brief The reply of Client.read_device_identification().
    @param conformity The conformity level of the server (0x81-0x83, 0x01-0x03 for individual access).
    @param objects The objects by id, as bytes.
    """
    conformity: int
    objects: Dict[int, bytes]


def _client_options(transport, address, port, timeout_ms, retries, path, baud, data_bits, parity, stop_bits,
                    byte_timeout_ms, tls, tls_ca_file, tls_cert_file, tls_key_file, tls_server_name,
                    tls_verify, rs485=None):
    """Builds the elk_client_options_t of Client and Context.add_remote()."""
    c = _lib.ClientOptionsC()
    c.transport = int(_coerce(Transport, transport, "transport"))
    address_b, path_b = _text(address), _text(path)
    c.address = address_b
    if port is None:  # 0 lets the C library pick the MQTT default, 1883
        port = 0 if c.transport == Transport.MQTT else 802 if tls else 1502
    c.port = _u(port, "port", 1 << 16)
    c.path = path_b
    c.baud = _u(baud, "baud", 1 << 32)
    c.data_bits = _u(data_bits, "data_bits", 1 << 32)
    c.parity = int(_coerce(Parity, parity, "parity"))
    c.stop_bits = _u(stop_bits, "stop_bits", 1 << 32)
    c.tls_enabled = bool(tls)
    c.timeout_ms = _u(timeout_ms, "timeout_ms", 1 << 32)
    c.retries = _u(retries, "retries", 1 << 32)
    c.byte_timeout_ms = _u(byte_timeout_ms, "byte_timeout_ms", 1 << 32)
    tls_bytes = [_text(v) for v in (tls_ca_file, tls_cert_file, tls_key_file, tls_server_name)]
    c.tls_ca_file, c.tls_cert_file, c.tls_key_file, c.tls_server_name = tls_bytes
    c.tls_verify = bool(tls_verify)
    if rs485 is not None and not isinstance(rs485, Rs485Options):
        raise ElkError(f"rs485 must be an Rs485Options or None, got {rs485!r}")
    c.rs485 = (rs485 or Rs485Options())._to_c()
    return c


class Client:
    """@brief A Modbus client (master): a connection to one endpoint, wrapping `elk_client_*`.

    Independent of every Context and Endpoint: it only talks to the endpoint over the wire, so it can
    query an Endpoint of the same process started with Endpoint.start() or one that runs elsewhere. It connects
    on the first call and again on the first call after a connection error (that call raises a
    ElkError with Status.IO). Use it as a context manager, or call close(). Each call is serialized
    by a lock, so a Client may be shared by threads, though it handles one request at a time.

    Every call takes an optional `unit` that overrides the default one given at construction. A
    Modbus exception reply raises ModbusException, a missing reply ElkError with Status.TIMEOUT
    (after `retries` further attempts), other failures ElkError with Status.IO or Status.FRAME.
    In the RTU and ASCII transports unit 0 broadcasts: writes return at once, nothing is awaited.
    @param transport Transport: a Transport or its name: `"tcp"` (default), `"udp"`, `"rtu-tcp"`, `"rtu-udp"`,
        `"ascii-tcp"`, `"ascii-udp"`, or `"rtu-device"`/`"ascii-device"` for a serial line.
    @param address IP address (or `"localhost"`) of the server; network transports.
    @param port Port of the server; network transports.
    @param unit Default unit id of the calls.
    @param timeout_ms How long to wait for each reply.
    @param retries Extra attempts after a timeout; any other error is not retried.
    @param path Serial device, e.g. `"/dev/ttyUSB0"`; serial transports.
    @param baud Serial speed; 0 keeps the device's.
    @param data_bits Serial data bits: 7 or 8 (RTU: 8).
    @param parity Serial Parity, a member or its name.
    @param stop_bits Serial stop bits: 1 or 2.
    @param byte_timeout_ms Stream and serial transports: a reply fails with Status.TIMEOUT when, once its
        first byte arrived, no further byte comes within this many milliseconds (0 = off).
    @param tls Talk TLS (`"tcp"` transport only, a build with TLS; otherwise ElkError with Status.UNSUPPORTED).
    @param tls_ca_file PEM file of the CA(s) that signed the server's certificate; the system trust store when None.
    @param tls_cert_file PEM client certificate to present, or None.
    @param tls_key_file PEM private key of `tls_cert_file`; None when the key is in that file.
    @param tls_server_name Name the server certificate must carry, also sent as SNI; `address` when None.
    @param tls_verify Check the server certificate (the default); False trusts anyone.
    @param rs485 Serial transports: RS-485 direction control, an Rs485Options (its `set_rts` callback runs on the calling thread with the client's lock held); None is off; other transports reject anything but mode off.
    @throws ElkError If the options are invalid (not an address or host name, a server-only transport, ...).

    `address` may be a name: it is resolved when the client connects, which blocks for as long as the
    resolver takes. `port` defaults to 1502, or 802 with `tls`.
    """

    def __init__(self, transport: Union[str, int, Transport] = "tcp", address: str = "127.0.0.1",
                 port: Optional[int] = None,
                 unit: int = 1, timeout_ms: int = 1000, retries: int = 0, path: Optional[str] = None,
                 baud: int = 0, data_bits: int = 8, parity: Union[str, int, Parity] = Parity.NONE,
                 stop_bits: int = 1, byte_timeout_ms: int = 0, tls: bool = False,
                 tls_ca_file: Optional[str] = None, tls_cert_file: Optional[str] = None,
                 tls_key_file: Optional[str] = None, tls_server_name: Optional[str] = None,
                 tls_verify: bool = True, rs485: Optional[Rs485Options] = None):
        self._h = None
        self._lock = threading.RLock()
        c = _client_options(transport, address, port, timeout_ms, retries, path, baud, data_bits, parity,
                            stop_bits, byte_timeout_ms, tls, tls_ca_file, tls_cert_file, tls_key_file,
                            tls_server_name, tls_verify, rs485)
        self.unit = _u(unit, "unit", 256)
        self._rs485 = rs485  # keeps the RTS callback alive
        out = ctypes.c_void_p()
        code = lib.elk_client_open(ctypes.byref(c), ctypes.byref(out))
        self._h = out.value
        if code:
            msg = lib.elk_last_error(None)
            raise ElkError(msg.decode(errors="replace") if msg else "cannot open the client", Status(code))

    def __enter__(self) -> "Client":
        return self

    def __exit__(self, *exc) -> None:
        self.close()

    def __del__(self):
        try:
            self.close()
        except Exception:
            pass

    def close(self) -> None:
        """@brief Closes the connection and frees the client; calling it again does nothing.
        """
        with self._lock:
            if self._h:
                lib.elk_client_close(self._h)
                self._h = None

    def _live(self):
        if not self._h:
            raise ElkError("the client is closed")
        return self._h

    def _check(self, code: int, data: bytes = b"") -> None:
        if code == 0:
            return
        msg = lib.elk_client_last_error(self._h)
        text = msg.decode(errors="replace") if msg else "client call failed"
        if code == Status.EXCEPTION:
            raise ModbusException(text, lib.elk_client_last_exception(self._h), data)
        raise ElkError(text, Status(code))

    def _unit(self, unit: Optional[int]) -> int:
        return self.unit if unit is None else _u(unit, "unit", 256)

    def connect(self) -> None:
        """@brief Connects now instead of at the first call, to find out early that the endpoint is not there.
        @throws ElkError With Status.IO if the connection fails.
        """
        with self._lock:
            self._check(lib.elk_client_connect(self._live()))

    def _read_bits(self, fn, address, count, unit):
        buf = (ctypes.c_uint8 * max(_u(count, "count", 1 << 16), 1))()
        with self._lock:
            self._check(fn(self._live(), self._unit(unit), _u(address, "address", 1 << 16), count, buf))
        return [bool(b) for b in buf[:count]]

    def _read_registers(self, fn, address, count, unit):
        buf = (ctypes.c_uint16 * max(_u(count, "count", 1 << 16), 1))()
        with self._lock:
            self._check(fn(self._live(), self._unit(unit), _u(address, "address", 1 << 16), count, buf))
        return list(buf[:count])

    def read_coils(self, address: int, count: int, unit: Optional[int] = None) -> List[bool]:
        """@brief Reads coils (function code 01).
        @param address First coil.
        @param count Number of coils, 1-2000.
        @param unit Unit id; the client's default when None.
        @return `count` booleans.
        """
        return self._read_bits(lib.elk_client_read_coils, address, count, unit)

    def read_discrete_inputs(self, address: int, count: int, unit: Optional[int] = None) -> List[bool]:
        """@brief Reads discrete inputs (function code 02).
        @param address First input.
        @param count Number of inputs, 1-2000.
        @param unit Unit id; the client's default when None.
        @return `count` booleans.
        """
        return self._read_bits(lib.elk_client_read_discrete_inputs, address, count, unit)

    def read_holding_registers(self, address: int, count: int, unit: Optional[int] = None) -> List[int]:
        """@brief Reads holding registers (function code 03).
        @param address First register.
        @param count Number of registers, 1-125.
        @param unit Unit id; the client's default when None.
        @return `count` raw 16-bit values.
        """
        return self._read_registers(lib.elk_client_read_holding_registers, address, count, unit)

    def read_input_registers(self, address: int, count: int, unit: Optional[int] = None) -> List[int]:
        """@brief Reads input registers (function code 04).
        @param address First register.
        @param count Number of registers, 1-125.
        @param unit Unit id; the client's default when None.
        @return `count` raw 16-bit values.
        """
        return self._read_registers(lib.elk_client_read_input_registers, address, count, unit)

    def write_coil(self, address: int, value: bool, unit: Optional[int] = None) -> None:
        """@brief Writes one coil (function code 05).
        @param address Coil.
        @param value The new state.
        @param unit Unit id; the client's default when None.
        """
        with self._lock:
            self._check(lib.elk_client_write_coil(self._live(), self._unit(unit),
                                                     _u(address, "address", 1 << 16), bool(value)))

    def write_register(self, address: int, value: int, unit: Optional[int] = None) -> None:
        """@brief Writes one holding register (function code 06).
        @param address Register.
        @param value The new raw value, 0-65535.
        @param unit Unit id; the client's default when None.
        """
        with self._lock:
            self._check(lib.elk_client_write_register(self._live(), self._unit(unit),
                                                         _u(address, "address", 1 << 16),
                                                         _u(value, "value", 1 << 16)))

    def write_coils(self, address: int, values: Sequence[bool], unit: Optional[int] = None) -> None:
        """@brief Writes consecutive coils (function code 15).
        @param address First coil.
        @param values The new states, 1-1968.
        @param unit Unit id; the client's default when None.
        """
        buf = (ctypes.c_uint8 * max(len(values), 1))(*[1 if v else 0 for v in values])
        with self._lock:
            self._check(lib.elk_client_write_coils(self._live(), self._unit(unit),
                                                      _u(address, "address", 1 << 16),
                                                      _u(len(values), "count", 1 << 16), buf))

    def write_registers(self, address: int, values: Sequence[int], unit: Optional[int] = None) -> None:
        """@brief Writes consecutive holding registers (function code 16).
        @param address First register.
        @param values The new raw values, 1-123, each 0-65535.
        @param unit Unit id; the client's default when None.
        """
        buf = (ctypes.c_uint16 * max(len(values), 1))(*[_u(v, "value", 1 << 16) for v in values])
        with self._lock:
            self._check(lib.elk_client_write_registers(self._live(), self._unit(unit),
                                                          _u(address, "address", 1 << 16),
                                                          _u(len(values), "count", 1 << 16), buf))

    def _point(self, space, address, type, length, word_order, byte_order):
        kind = _coerce(ValueType, type, "type")
        p = _lib.PointC()
        p.id.modbus.space = int(_coerce(Space, space, "space"))
        p.id.modbus.address = _u(address, "address", 1 << 32)
        p.type = int(kind)
        p.word_order = int(_coerce(WordOrder, word_order, "word_order"))
        p.byte_order = int(_coerce(ByteOrder, byte_order, "byte_order"))
        p.length = _u(length, "length", 124)
        return p, kind

    def read(self, space, address: int, type="u16", length: int = 0, word_order="high-first",
             byte_order="big", unit: Optional[int] = None) -> Union[bool, int, float, str]:
        """@brief Reads the value of a point as a Python value (`elk_client_read()`), in one exchange.

        It returns what the server holds now and never waits for a change. The registers are decoded
        with `type` and the orders, the way a point of that type is read; the per-function-code calls
        (read_holding_registers() and the others) stay for raw registers.
        @param space The table: a Space or its name (`"coil"`, `"discrete"`, `"input"`, `"holding"`).
        @param address First address of the point.
        @param type A ValueType or its name; `"bool"` for coils and discrete inputs, a register type otherwise.
        @param length Strings only: the registers of the text, 1-123.
        @param word_order A WordOrder or its name; 32- and 64-bit types.
        @param byte_order A ByteOrder or its name.
        @param unit Unit id; the client's default when None.
        @return A bool, an int (exact for 64-bit types), a float or a str, by the type.
        @throws ElkError With Status.INVALID for a point the transport cannot reach.
        @throws ModbusException If the server answered with an exception.
        """
        p, _ = self._point(space, address, type, length, word_order, byte_order)
        v, buf = _value_out()
        with self._lock:
            self._check(lib.elk_client_read(self._live(), self._unit(unit), ctypes.byref(p), ctypes.byref(v)))
        return _value_py(v, buf)

    def write(self, space, address: int, type, value, length: int = 0, word_order="high-first",
              byte_order="big", unit: Optional[int] = None) -> None:
        """@brief Writes a Python value to a point (`elk_client_write()`), in one exchange.

        A bool is written to a coil, an int or float to a numeric register type, a str to a string.
        The value must fit the type exactly: an integer type refuses a fraction or a number outside
        its range (nothing is sent), a float type rounds to its precision. Only coils and holding
        registers can be written.
        @param space The table: a Space or its name; `"coil"` or `"holding"`.
        @param address First address of the point.
        @param type A ValueType or its name.
        @param value The bool, number or text.
        @param length Strings only: the registers of the text, 1-123.
        @param word_order A WordOrder or its name; 32- and 64-bit types.
        @param byte_order A ByteOrder or its name.
        @param unit Unit id; the client's default when None.
        @throws ElkError With Status.INVALID for a value that does not fit the point.
        @throws ModbusException If the server answered with an exception.
        """
        p, kind = self._point(space, address, type, length, word_order, byte_order)
        v = _exact_value_c(kind, value)
        with self._lock:
            self._check(lib.elk_client_write(self._live(), self._unit(unit), ctypes.byref(p), ctypes.byref(v)))

    def mask_write_register(self, address: int, and_mask: int, or_mask: int,
                            unit: Optional[int] = None) -> None:
        """@brief Changes bits of a holding register (function code 22): new = (old AND and_mask) OR (or_mask AND NOT and_mask).
        @param address Register.
        @param and_mask Bits to keep.
        @param or_mask Bits to set where `and_mask` is 0.
        @param unit Unit id; the client's default when None.
        """
        with self._lock:
            self._check(lib.elk_client_mask_write_register(
                self._live(), self._unit(unit), _u(address, "address", 1 << 16),
                _u(and_mask, "and_mask", 1 << 16), _u(or_mask, "or_mask", 1 << 16)))

    def read_write_registers(self, read_address: int, read_count: int, write_address: int,
                             values: Sequence[int], unit: Optional[int] = None) -> List[int]:
        """@brief Writes holding registers, then reads holding registers, in one request (function code 23).
        @param read_address First register to read.
        @param read_count Registers to read, 1-125.
        @param write_address First register to write.
        @param values The raw values to write, 1-121.
        @param unit Unit id; the client's default when None.
        @return The `read_count` raw values read after the write.
        """
        out = (ctypes.c_uint16 * max(_u(read_count, "read_count", 1 << 16), 1))()
        buf = (ctypes.c_uint16 * max(len(values), 1))(*[_u(v, "value", 1 << 16) for v in values])
        with self._lock:
            self._check(lib.elk_client_read_write_registers(
                self._live(), self._unit(unit), _u(read_address, "read_address", 1 << 16), read_count, out,
                _u(write_address, "write_address", 1 << 16), _u(len(values), "count", 1 << 16), buf))
        return list(out[:read_count])

    def read_device_identification(self, read_code: int = 1, object_id: int = 0,
                                   unit: Optional[int] = None) -> DeviceIdentification:
        """@brief Reads device identification objects (function code 43, MEI type 14), following up "more follows" replies.
        @param read_code 1 basic (objects 0-2), 2 regular (0-6), 3 extended (0-6, then 0x80-0xFF) or 4 the one object `object_id`.
        @param object_id First object to read.
        @param unit Unit id; the client's default when None.
        @return The conformity level and the objects by id.
        """
        buf = (ctypes.c_uint8 * 65536)()
        n = ctypes.c_size_t()
        level = ctypes.c_uint8()
        with self._lock:
            self._check(lib.elk_client_read_device_identification(
                self._live(), self._unit(unit), _u(read_code, "read_code", 256), _u(object_id, "object_id", 256),
                buf, len(buf), ctypes.byref(n), ctypes.byref(level)))
        raw, objects, i = bytes(buf[:n.value]), {}, 0
        while i + 2 <= len(raw) and i + 2 + raw[i + 1] <= len(raw):
            objects[raw[i]] = raw[i + 2:i + 2 + raw[i + 1]]
            i += 2 + raw[i + 1]
        return DeviceIdentification(level.value, objects)

    def read_exception_status(self, unit: Optional[int] = None) -> int:
        """@brief Reads the exception status byte (function code 07).
        @param unit Unit id; the client's default when None.
        @return The status byte, 0-255.
        """
        out = ctypes.c_uint8()
        with self._lock:
            self._check(lib.elk_client_read_exception_status(self._live(), self._unit(unit), ctypes.byref(out)))
        return out.value

    def diagnostics(self, sub_function: int, data: bytes = b"", unit: Optional[int] = None) -> bytes:
        """@brief Sends a diagnostics request (function code 08).
        @param sub_function The sub-function code, 0-65535.
        @param data The request data after the sub-function, at most 250 bytes (sub-function 0 echoes any length, the others take 2).
        @param unit Unit id; the client's default when None.
        @return The reply data after the sub-function.
        @throws ElkError With Status.FRAME if the sub-function is not echoed.
        """
        data = bytes(data)
        req = (ctypes.c_uint8 * max(len(data), 1)).from_buffer_copy(data or b"\0")
        out = (ctypes.c_uint8 * 252)()
        n = ctypes.c_size_t()
        with self._lock:
            self._check(lib.elk_client_diagnostics(self._live(), self._unit(unit),
                                                      _u(sub_function, "sub_function", 1 << 16), req, len(data),
                                                      out, 252, ctypes.byref(n)))
        return bytes(out[:n.value])

    def get_comm_event_counter(self, unit: Optional[int] = None) -> CommEventCounter:
        """@brief Reads the communication event counter (function code 0B).
        @param unit Unit id; the client's default when None.
        @return The status word and the event counter.
        """
        status, count = ctypes.c_uint16(), ctypes.c_uint16()
        with self._lock:
            self._check(lib.elk_client_get_comm_event_counter(self._live(), self._unit(unit),
                                                                 ctypes.byref(status), ctypes.byref(count)))
        return CommEventCounter(status.value, count.value)

    def get_comm_event_log(self, unit: Optional[int] = None) -> CommEventLog:
        """@brief Reads the communication event log (function code 0C).
        @param unit Unit id; the client's default when None.
        @return The status word, the event and message counters and the event bytes.
        """
        status, count, messages = ctypes.c_uint16(), ctypes.c_uint16(), ctypes.c_uint16()
        events = (ctypes.c_uint8 * 64)()
        n = ctypes.c_size_t()
        with self._lock:
            self._check(lib.elk_client_get_comm_event_log(
                self._live(), self._unit(unit), ctypes.byref(status), ctypes.byref(count),
                ctypes.byref(messages), events, 64, ctypes.byref(n)))
        return CommEventLog(status.value, count.value, messages.value, bytes(events[:n.value]))

    def report_server_id(self, unit: Optional[int] = None) -> bytes:
        """@brief Reads the server id report (function code 11).
        @param unit Unit id; the client's default when None.
        @return The device specific data; elk devices send the server id, the run indicator (0xFF on) and their additional data.
        """
        out = (ctypes.c_uint8 * 252)()
        n = ctypes.c_size_t()
        with self._lock:
            self._check(lib.elk_client_report_server_id(self._live(), self._unit(unit), out, 252,
                                                           ctypes.byref(n)))
        return bytes(out[:n.value])

    def _file_records(self, records, with_values):
        arr = (_lib.ClientFileRecordC * max(len(records), 1))()
        buffers = []
        for i, rec in enumerate(records):
            file, record, third = rec
            if with_values:
                values = [_u(v, "value", 1 << 16) for v in third]
                length = len(values)
            else:
                length = _u(third, "length", 1 << 16)
                values = [0] * length
            buf = (ctypes.c_uint16 * max(length, 1))(*values)
            buffers.append(buf)
            arr[i].file = _u(file, "file", 1 << 16)
            arr[i].record = _u(record, "record", 1 << 16)
            arr[i].length = _u(length, "length", 1 << 16)
            arr[i].values = ctypes.cast(buf, ctypes.POINTER(ctypes.c_uint16))
        return arr, buffers

    def read_file_records(self, requests: Sequence[Sequence[int]], unit: Optional[int] = None) -> List[List[int]]:
        """@brief Reads file records (function code 14); one request answers every sub-request.
        @param requests 1-35 tuples `(file, record, length)`: file 1-65535, first record 0-9999, number of records.
        @param unit Unit id; the client's default when None.
        @return The values of each sub-request, in order.
        """
        arr, buffers = self._file_records(requests, False)
        with self._lock:
            self._check(lib.elk_client_read_file_records(self._live(), self._unit(unit), arr, len(requests)))
        return [list(b[:req[2]]) for b, req in zip(buffers, requests)]

    def write_file_records(self, records: Sequence[Sequence[Any]], unit: Optional[int] = None) -> None:
        """@brief Writes file records (function code 15); all or nothing.
        @param records Tuples `(file, record, values)`: file 1-65535, first record 0-9999 and the raw 16-bit values; at most 251 request bytes in all.
        @param unit Unit id; the client's default when None.
        """
        arr, _keep = self._file_records(records, True)
        with self._lock:
            self._check(lib.elk_client_write_file_records(self._live(), self._unit(unit), arr, len(records)))

    def read_fifo(self, address: int, unit: Optional[int] = None) -> List[int]:
        """@brief Reads a FIFO queue (function code 18).
        @param address FIFO pointer address.
        @param unit Unit id; the client's default when None.
        @return The queued raw values, at most 31.
        """
        out = (ctypes.c_uint16 * 31)()
        n = ctypes.c_size_t()
        with self._lock:
            self._check(lib.elk_client_read_fifo(self._live(), self._unit(unit), _u(address, "address", 1 << 16),
                                                    out, 31, ctypes.byref(n)))
        return list(out[:n.value])

    def canopen_request(self, request: bytes, unit: Optional[int] = None) -> bytes:
        """@brief Sends a CANopen general reference request (function code 2B, MEI type 0D) and returns the raw reply.
        @param request The bytes after `2B 0D`: control byte, 0, optional network id and data type, node, index, subindex, start, count and the data of a write (1-251 bytes).
        @param unit Unit id; the client's default when None.
        @return The reply bytes after `2B 0D` (control byte onward).
        @throws ModbusException With code 255 for a failure of the CANopen service; `data` holds `FF len 0D AE|CE payload`.
        """
        request = bytes(request)
        req = (ctypes.c_uint8 * max(len(request), 1)).from_buffer_copy(request or b"\0")
        out = (ctypes.c_uint8 * 260)()
        n = ctypes.c_size_t()
        with self._lock:
            code = lib.elk_client_canopen_request(self._live(), self._unit(unit), req, len(request), out, 260,
                                                     ctypes.byref(n))
            self._check(code, bytes(out[:n.value]))
        return bytes(out[:n.value])

    def request(self, function_code: int, data: bytes = b"", unit: Optional[int] = None) -> bytes:
        """@brief Sends any request, including a user-defined function code, and returns the reply data.
        @param function_code The function code, 1-127.
        @param data The request data after the function code, at most 252 bytes.
        @param unit Unit id; the client's default when None.
        @return The reply data after the function code (empty for a broadcast).
        @throws ModbusException If the server answered with an exception.
        """
        data = bytes(data)
        req = (ctypes.c_uint8 * max(len(data), 1)).from_buffer_copy(data or b"\0")
        reply = (ctypes.c_uint8 * 252)()
        r = _lib.RequestC(self._unit(unit), _u(function_code, "function_code", 256), ctypes.cast(req, ctypes.POINTER(ctypes.c_uint8)),
                     len(data), ctypes.cast(reply, ctypes.POINTER(ctypes.c_uint8)), 252, 0)
        with self._lock:
            self._check(lib.elk_client_request(self._live(), ctypes.byref(r)))
        return bytes(reply[:r.reply_len])


class AsyncClient:
    """@brief The asyncio counterpart of Client: the same calls as coroutines, so they never block the event loop.

    Each call runs the blocking C call of a Client on one worker thread owned by this object, so the
    calls of one AsyncClient are serialized in the order they were made (the C client handles one
    request at a time), and several AsyncClients talk in parallel. Cancelling an awaiting task
    abandons the wait, not the request: the call finishes on the worker thread and the calls queued
    after it wait for it. Everything else, including the arguments, the return values, the default `unit` (fixed at construction; pass `unit=` per call to ask another one), the
    connect-on-first-call and reconnect behaviour and the errors (ModbusException, ElkError with a
    Status), is that of Client. Use it as `async with`, or await close().

    ```python
    async with elk.AsyncClient(port=1502) as c:
        regs, coils = await asyncio.gather(c.read_holding_registers(0, 4), c.read_coils(0, 8))
    ```
    The constructor takes the arguments of Client and does not connect.
    @param transport Transport: a Transport or its name (see Client).
    @param address IP address of the server; network transports.
    @param port Port of the server; network transports.
    @param unit Default unit id of the calls.
    @param timeout_ms How long to wait for each reply.
    @param retries Extra attempts after a timeout.
    @param path Serial device; serial transports.
    @param baud Serial speed; 0 keeps the device's.
    @param data_bits Serial data bits: 7 or 8 (RTU: 8).
    @param parity Serial Parity, a member or its name.
    @param stop_bits Serial stop bits: 1 or 2.
    @param byte_timeout_ms Stream and serial transports: longest gap between the bytes of a reply (0 = off).
    @param tls Talk TLS (`"tcp"` transport only).
    @param tls_ca_file PEM file of the trusted CA(s); the system trust store when None.
    @param tls_cert_file PEM client certificate, or None.
    @param tls_key_file PEM private key of `tls_cert_file`; None when the key is in that file.
    @param tls_server_name Name the server certificate must carry, also sent as SNI; `address` when None.
    @param tls_verify Check the server certificate (the default).
    @param rs485 Serial transports: RS-485 direction control, an Rs485Options or None (see Client).
    @throws ElkError If the options are invalid.
    """

    def __init__(self, transport: Union[str, int, Transport] = "tcp", address: str = "127.0.0.1",
                 port: Optional[int] = None,
                 unit: int = 1, timeout_ms: int = 1000, retries: int = 0, path: Optional[str] = None,
                 baud: int = 0, data_bits: int = 8, parity: Union[str, int, Parity] = Parity.NONE,
                 stop_bits: int = 1, byte_timeout_ms: int = 0, tls: bool = False,
                 tls_ca_file: Optional[str] = None, tls_cert_file: Optional[str] = None,
                 tls_key_file: Optional[str] = None, tls_server_name: Optional[str] = None,
                 tls_verify: bool = True, rs485: Optional[Rs485Options] = None):
        self._client = Client(transport, address, port, unit, timeout_ms, retries, path, baud, data_bits,
                              parity, stop_bits, byte_timeout_ms, tls, tls_ca_file, tls_cert_file,
                              tls_key_file, tls_server_name, tls_verify, rs485)
        self._pool: Optional[concurrent.futures.ThreadPoolExecutor] = concurrent.futures.ThreadPoolExecutor(
            max_workers=1, thread_name_prefix="elk-client")

    async def __aenter__(self) -> "AsyncClient":
        return self

    async def __aexit__(self, *exc) -> None:
        await self.close()

    def __del__(self):
        with contextlib.suppress(Exception):
            if self._pool is not None:
                self._pool.shutdown(wait=False)
            self._client.close()

    async def _call(self, fn, *args):
        pool = self._pool
        if pool is None:
            raise ElkError("the client is closed")
        return await asyncio.get_running_loop().run_in_executor(pool, fn, *args)

    async def close(self) -> None:
        """@brief Waits for the calls in flight, closes the connection and the worker thread; calling it again does nothing.
        """
        pool, self._pool = self._pool, None
        if pool is None:
            return
        await asyncio.get_running_loop().run_in_executor(pool, self._client.close)
        pool.shutdown(wait=False)

    async def connect(self) -> None:
        """@brief Connects now instead of at the first call (see Client.connect()).
        @throws ElkError With Status.IO if the connection fails.
        """
        await self._call(self._client.connect)

    async def read_coils(self, address: int, count: int, unit: Optional[int] = None) -> List[bool]:
        """@brief Reads coils (function code 01), see Client.read_coils().
        @param address First coil.
        @param count Number of coils, 1-2000.
        @param unit Unit id; the client's default when None.
        @return `count` booleans.
        """
        return await self._call(self._client.read_coils, address, count, unit)

    async def read_discrete_inputs(self, address: int, count: int, unit: Optional[int] = None) -> List[bool]:
        """@brief Reads discrete inputs (function code 02), see Client.read_discrete_inputs().
        @param address First input.
        @param count Number of inputs, 1-2000.
        @param unit Unit id; the client's default when None.
        @return `count` booleans.
        """
        return await self._call(self._client.read_discrete_inputs, address, count, unit)

    async def read_holding_registers(self, address: int, count: int, unit: Optional[int] = None) -> List[int]:
        """@brief Reads holding registers (function code 03), see Client.read_holding_registers().
        @param address First register.
        @param count Number of registers, 1-125.
        @param unit Unit id; the client's default when None.
        @return `count` raw 16-bit values.
        """
        return await self._call(self._client.read_holding_registers, address, count, unit)

    async def read_input_registers(self, address: int, count: int, unit: Optional[int] = None) -> List[int]:
        """@brief Reads input registers (function code 04), see Client.read_input_registers().
        @param address First register.
        @param count Number of registers, 1-125.
        @param unit Unit id; the client's default when None.
        @return `count` raw 16-bit values.
        """
        return await self._call(self._client.read_input_registers, address, count, unit)

    async def write_coil(self, address: int, value: bool, unit: Optional[int] = None) -> None:
        """@brief Writes one coil (function code 05), see Client.write_coil().
        @param address Coil.
        @param value On or off.
        @param unit Unit id; the client's default when None.
        """
        await self._call(self._client.write_coil, address, value, unit)

    async def write_register(self, address: int, value: int, unit: Optional[int] = None) -> None:
        """@brief Writes one holding register (function code 06), see Client.write_register().
        @param address Register.
        @param value Raw 16-bit value.
        @param unit Unit id; the client's default when None.
        """
        await self._call(self._client.write_register, address, value, unit)

    async def write_coils(self, address: int, values: Sequence[bool], unit: Optional[int] = None) -> None:
        """@brief Writes several coils (function code 15), see Client.write_coils().
        @param address First coil.
        @param values The values, 1-1968.
        @param unit Unit id; the client's default when None.
        """
        await self._call(self._client.write_coils, address, values, unit)

    async def write_registers(self, address: int, values: Sequence[int], unit: Optional[int] = None) -> None:
        """@brief Writes several holding registers (function code 16), see Client.write_registers().
        @param address First register.
        @param values The raw values, 1-123.
        @param unit Unit id; the client's default when None.
        """
        await self._call(self._client.write_registers, address, values, unit)

    async def read(self, space, address: int, type="u16", length: int = 0, word_order="high-first",
                   byte_order="big", unit: Optional[int] = None) -> Union[bool, int, float, str]:
        """@brief Reads the value of a point as a Python value, see Client.read().
        @param space The table: a Space or its name.
        @param address First address of the point.
        @param type A ValueType or its name.
        @param length Strings only: the registers of the text, 1-123.
        @param word_order A WordOrder or its name.
        @param byte_order A ByteOrder or its name.
        @param unit Unit id; the client's default when None.
        @return A bool, an int, a float or a str, by the type.
        """
        return await self._call(self._client.read, space, address, type, length, word_order, byte_order, unit)

    async def write(self, space, address: int, type, value, length: int = 0, word_order="high-first",
                    byte_order="big", unit: Optional[int] = None) -> None:
        """@brief Writes a Python value to a point, see Client.write().
        @param space The table: a Space or its name; `"coil"` or `"holding"`.
        @param address First address of the point.
        @param type A ValueType or its name.
        @param value The bool, number or text.
        @param length Strings only: the registers of the text, 1-123.
        @param word_order A WordOrder or its name.
        @param byte_order A ByteOrder or its name.
        @param unit Unit id; the client's default when None.
        """
        return await self._call(self._client.write, space, address, type, value, length, word_order, byte_order, unit)

    async def mask_write_register(self, address: int, and_mask: int, or_mask: int,
                                  unit: Optional[int] = None) -> None:
        """@brief Changes bits of a holding register (function code 22), see Client.mask_write_register().
        @param address Register.
        @param and_mask Bits to keep.
        @param or_mask Bits to set where `and_mask` is 0.
        @param unit Unit id; the client's default when None.
        """
        await self._call(self._client.mask_write_register, address, and_mask, or_mask, unit)

    async def read_write_registers(self, read_address: int, read_count: int, write_address: int,
                                   values: Sequence[int], unit: Optional[int] = None) -> List[int]:
        """@brief Writes then reads holding registers in one request (function code 23), see Client.read_write_registers().
        @param read_address First register to read.
        @param read_count Registers to read, 1-125.
        @param write_address First register to write.
        @param values The raw values to write, 1-121.
        @param unit Unit id; the client's default when None.
        @return The `read_count` raw values read after the write.
        """
        return await self._call(self._client.read_write_registers, read_address, read_count,
                                write_address, values, unit)

    async def read_device_identification(self, read_code: int = 1, object_id: int = 0,
                                         unit: Optional[int] = None) -> DeviceIdentification:
        """@brief Reads device identification objects and the conformity level, see Client.read_device_identification().
        @param read_code 1 basic, 2 regular, 3 extended or 4 one object.
        @param object_id First object to read.
        @param unit Unit id; the client's default when None.
        @return The conformity level and the objects by id.
        """
        return await self._call(self._client.read_device_identification, read_code, object_id, unit)

    async def read_exception_status(self, unit: Optional[int] = None) -> int:
        """@brief Reads the exception status byte (function code 07), see Client.read_exception_status().
        @param unit Unit id; the client's default when None.
        @return The status byte.
        """
        return await self._call(self._client.read_exception_status, unit)

    async def diagnostics(self, sub_function: int, data: bytes = b"", unit: Optional[int] = None) -> bytes:
        """@brief Sends a diagnostics request (function code 08), see Client.diagnostics().
        @param sub_function The sub-function code.
        @param data The request data after the sub-function.
        @param unit Unit id; the client's default when None.
        @return The reply data after the sub-function.
        """
        return await self._call(self._client.diagnostics, sub_function, data, unit)

    async def get_comm_event_counter(self, unit: Optional[int] = None) -> CommEventCounter:
        """@brief Reads the communication event counter (function code 0B), see Client.get_comm_event_counter().
        @param unit Unit id; the client's default when None.
        @return The status word and the event counter.
        """
        return await self._call(self._client.get_comm_event_counter, unit)

    async def get_comm_event_log(self, unit: Optional[int] = None) -> CommEventLog:
        """@brief Reads the communication event log (function code 0C), see Client.get_comm_event_log().
        @param unit Unit id; the client's default when None.
        @return The status word, the counters and the event bytes.
        """
        return await self._call(self._client.get_comm_event_log, unit)

    async def report_server_id(self, unit: Optional[int] = None) -> bytes:
        """@brief Reads the server id report (function code 11), see Client.report_server_id().
        @param unit Unit id; the client's default when None.
        @return The device specific report data.
        """
        return await self._call(self._client.report_server_id, unit)

    async def read_file_records(self, requests: Sequence[Sequence[int]], unit: Optional[int] = None) -> List[List[int]]:
        """@brief Reads file records (function code 14), see Client.read_file_records().
        @param requests Tuples `(file, record, length)`.
        @param unit Unit id; the client's default when None.
        @return The values of each sub-request.
        """
        return await self._call(self._client.read_file_records, requests, unit)

    async def write_file_records(self, records: Sequence[Sequence[Any]], unit: Optional[int] = None) -> None:
        """@brief Writes file records (function code 15), see Client.write_file_records().
        @param records Tuples `(file, record, values)`.
        @param unit Unit id; the client's default when None.
        """
        await self._call(self._client.write_file_records, records, unit)

    async def read_fifo(self, address: int, unit: Optional[int] = None) -> List[int]:
        """@brief Reads a FIFO queue (function code 18), see Client.read_fifo().
        @param address FIFO pointer address.
        @param unit Unit id; the client's default when None.
        @return The queued raw values.
        """
        return await self._call(self._client.read_fifo, address, unit)

    async def canopen_request(self, request: bytes, unit: Optional[int] = None) -> bytes:
        """@brief Sends a CANopen general reference request (function code 2B, MEI 0D), see Client.canopen_request().
        @param request The bytes after `2B 0D`.
        @param unit Unit id; the client's default when None.
        @return The reply bytes after `2B 0D`.
        """
        return await self._call(self._client.canopen_request, request, unit)

    async def request(self, function_code: int, data: bytes = b"", unit: Optional[int] = None) -> bytes:
        """@brief Sends any request, including a user-defined function code, see Client.request().
        @param function_code The function code, 1-127.
        @param data The request data after the function code, at most 252 bytes.
        @param unit Unit id; the client's default when None.
        @return The reply data after the function code.
        @throws ModbusException If the server answered with an exception.
        """
        return await self._call(self._client.request, function_code, data, unit)


# Point conversion and callbacks shared by Device.add_point() and Context.build().

def _set_static_value(p, value):
    """@brief Fills the member of `p.value` that matches `p.type`; a string has `text` instead."""
    kind = ValueType(p.type)
    if kind == ValueType.STRING:
        return
    if kind == ValueType.BOOL:
        p.value.as_bool = float(value) != 0
        return
    if kind in (ValueType.F32, ValueType.F64):
        setattr(p.value, "as_" + kind.name.lower(), float(value))
        return
    if isinstance(value, float) and not math.isfinite(value):
        raise ElkError("only float32 and float64 static values can be NaN or infinity")
    # An int in range stays exact; anything else rounds and saturates like a decoded write.
    setattr(p.value, "as_" + kind.name.lower(), registers_to_value(value_to_registers(value, kind), kind))


RANGED = 0x100  # ELK_RANGED: the flag of elk_point_t.type


def _set_range(p, limits, start):
    """@brief Turns `p` into a ranged point: `limits` is (min, max), `start` the start value (0 for a point with its own)."""
    kind = ValueType(p.type)
    if kind in (ValueType.BOOL, ValueType.STRING) or p.kind == 2:
        raise ElkError("a range needs a numeric point (not bool, string or clock)")
    try:
        lo, hi = limits
    except (TypeError, ValueError):
        raise ElkError("range is (min, max)") from None
    name = "as_" + kind.name.lower()
    scratch = _lib.PointC()
    scratch.type = p.type
    triple = []
    for v in (lo, hi, start):
        _set_static_value(scratch, v)
        triple.append(getattr(scratch.value, name))
    target = getattr(p.range, name)
    target.min, target.max, target.start = triple
    p.type |= RANGED


def _range_of(c):
    """@brief `(min, max)` of an elk_point_t read back from the library, or None."""
    if not c.type & RANGED:
        return None
    limits = getattr(c.range, "as_" + ValueType(c.type & 0xFF).name.lower())
    return (limits.min, limits.max)


def _static_start(p):
    """@brief The start value `_set_static_value()` stored in `p.value`."""
    kind = ValueType(p.type)
    return 0 if kind in (ValueType.BOOL, ValueType.STRING) else getattr(p.value, "as_" + kind.name.lower())


def _point_c(*args, ids=None, space=None, address=None, name=None, type=_UNSET, value=0,
              word_order="high-first", ramp=None, byte_order="big", length=0, text=None,
              read_only=False, writable=None, clock=None, clock_utc=False, note=None, unit=None, range=None,
              sine=None, lag=None, noise=None, degradation=None, on_read=None, on_write=None,
              modbus=None, mqtt=None, readable=None):

    """@brief Adds a point.

    Two forms exist. The named-point form matches the config's `(point "name" ...)`:

    ```python
    dev.add_point("temperature", type="f32", value=3.14, modbus=("holding", 0),
                  readable=True, mqtt="/temperature", unit="degC")
    ```

    The first argument is the point name (1 to 63 lowercase letters, digits or `-`, like the
    config; None leaves the point unnamed). Without `modbus` and without `space`/`address` the
    point is unmapped (`Space.NONE`): it keeps its value in itself and only the host methods and
    the MQTT publisher reach it. `modbus=(space, address)` maps it into a Modbus table; a dict
    `{"space": "holding", "address": 0}` works too.

    The positional form of earlier versions still works and stays backward compatible:

    ```python
    dev.add_point("holding", 0, "u16", 1234)   # = space, address, type, value
    ```

    A point is static (`value`), a ramp (`ramp`), a sine wave (`sine`), a lag (`lag`) or a clock
    (`clock`); the five are exclusive. `noise` and `degradation` modify a static, ramp, sine or lag
    value. A multi-register type occupies consecutive addresses; an address that is already owned
    is rejected. `u64`/`s64` values are stored as floats here, so integers above 2^53 round
    (read() is exact). `byte_order="little"` swaps the two bytes inside every register of the
    point.
    @param args The point name (named form), or the table and up to three values (legacy
        positional form), as described above.
    @param name The point name, or None; also the first positional argument of the named form.
    @param ids The protocol ids of the point (a ProtocolIds): its Modbus id is the mapping
        (Space.NONE for an unmapped point) and its mqtt the topic. Replaces space, address,
        modbus and mqtt.
    @param space The table of a mapped point: a Space or its name. Given with `address` it is
        the legacy keyword form; a point with neither `space` nor `modbus` is unmapped.
    @param address First register or bit address, 0-65535 (with `space`, or inside `modbus`).
    @param modbus The Modbus mapping of the named form: `(space, address)` — a Space or its
        name, then the first address — or `{"space": ..., "address": ...}`. None maps nothing.
    @param type A ValueType or its name; defaults to `"bool"` for a coil or discrete-input
        mapping and `"u16"` everywhere else, like the config.
    @param value Initial value of a static point.
    @param word_order `"high-first"` (default) or `"low-first"` for 32 and 64-bit types.
    @param ramp A Ramp or dict: the point moves by itself; excludes `clock`.
    @param byte_order `"big"` (default) or `"little"`.
    @param length For type `"string"`: the number of registers, 1-123.
    @param text For type `"string"`: the initial text (Latin-1).
    @param read_only Coils and holding registers: Modbus writes fail with exception 02. Device.write() and set_value() still change the point.
    @param writable True lets a coil or holding point accept Modbus client writes. With the
        named form (`modbus=`) it defaults to False, like the config's `writable` flag, so a
        named point is read-only until this is set; the legacy `space`/`address` form keeps the
        old behaviour (writable unless `read_only=True`).
    @param readable True lets the mapped point answer Modbus client reads (FC 01-04). With the
        named form (`modbus=`) it defaults to False, like the config's `readable` flag; the
        legacy `space`/`address` form keeps the old behaviour and defaults to True. Client reads
        of a mapped point without it answer exception 02. Host reads through the elk_device_*
        calls (read(), get_value(), ...) always work. Unmapped points are never readable.
    @param mqtt MQTT topic of the point, relative to the device prefix (Device.set_mqtt_prefix()):
        an MQTT broker connection of the context publishes the point there when its value
        changed; at most 255 bytes, no `+` or `#`. None does not publish the point.
    @param clock `"year"`, `"month"`, `"day"`, `"weekday"`, `"hour"`, `"minute"`, `"second"` or `"unix"`: an integer register that shows that field of the wall clock (`"unix"` needs 32 bits and is always UTC); excludes `ramp`.
    @param clock_utc Show the clock field in UTC rather than local time.
    @param note A short note (at most 127 bytes of UTF-8) shown next to the point in the register view and the web UI.
    @param unit The unit of the value, such as `"degC"` or `"bar"` (at most 15 bytes of UTF-8). Metadata only; numeric points only, an error on bool, string and clock points.
    @param range `(min, max)`: the value stays inside it. `value` is the start of a static point and must lie inside; a ramp, sine or lag point must keep its own bounds inside. Numeric points only.
    @param sine A Sine or dict: the point follows a sine wave (registers only).
    @param lag A Lag or dict: the point follows a goal with a first-order lag (registers only).
    @param noise A Noise or dict added to the value (registers only).
    @param degradation A Degradation or dict that ages the value.
    @param on_read Runs `on_read(access)` when a Modbus client reads the point, before the table
        value is served (like an `(on-read ...)` action in a config). See the on_read parameter.
    @param on_write Runs `on_write(access)` after a Modbus client write that touches the point was
        applied, before the response is sent (like an `(on-write ...)` action). See on_write.
    @throws ElkError If the point is invalid, overlaps another or does not fit the table.
    """
    # The two forms share one signature: a first positional argument that is a table (or a
    # space-name string followed by an integer address) starts the legacy positional form
    # (space, address[, type[, value]]); otherwise the first positional argument is the name.
    args = list(args)
    if args:
        first = args[0]
        if isinstance(first, Space) or (isinstance(first, int) and not isinstance(first, bool)):
            legacy = True
        elif isinstance(first, str):
            try:
                _coerce(Space, first, "space")
                legacy = len(args) >= 2 and isinstance(args[1], int) and not isinstance(args[1], bool)
            except ElkError:
                legacy = False
        else:
            legacy = False
        if legacy:
            if len(args) > 4:
                raise ElkError("add_point takes at most (space, address, type, value) positionally")
            if space is not None or address is not None:
                raise ElkError("pass space and address either positionally or by keyword, not both")
            space, address = first, args[1]
            if len(args) >= 3:
                type = args[2]
            if len(args) >= 4:
                value = args[3]
            args = []
        elif len(args) == 1:
            if name is not None:
                raise ElkError("the point name is given both positionally and as name=")
            name, args = args[0], []
        else:
            raise ElkError("add_point takes the point name, or (space, address, type, value), "
                           "positionally; everything else is a keyword argument")
    if ids is not None:
        if modbus is not None or mqtt is not None or space is not None or address is not None:
            raise ElkError("pass ids, or space/address/modbus/mqtt, not both")
        if not isinstance(ids, ProtocolIds):
            raise ElkError(f"ids must be a ProtocolIds, got {ids!r}")
        modbus = ids.modbus or ModbusId()
        mqtt = ids.mqtt
    if modbus is not None:
        if isinstance(modbus, ModbusId):
            m_space, m_address = modbus.space, modbus.address
        elif isinstance(modbus, dict):
            if "space" not in modbus or not set(modbus) <= {"space", "address"}:
                raise ElkError(f"modbus takes the keys 'space' and 'address', got {sorted(modbus)}")
            m_space, m_address = modbus["space"], modbus.get("address", 0)
        else:
            try:
                m_space, m_address = modbus
            except (TypeError, ValueError):
                raise ElkError(f"modbus must be (space, address) or a dict with 'space' and "
                               f"'address', got {modbus!r}") from None
        m_space = int(_coerce(Space, m_space, "space"))
        if isinstance(m_address, bool) or not isinstance(m_address, int):
            raise ElkError(f"modbus address must be an integer, got {m_address!r}")
        _u(m_address, "modbus address", 65536)
        if space is not None and int(_coerce(Space, space, "space")) != m_space:
            raise ElkError("modbus and space name different tables")
        if address is not None and address != m_address:
            raise ElkError("modbus and address name different addresses")
        space, address = m_space, m_address
        via_modbus = True
    else:
        via_modbus = False
    if readable is None:
        # The named form follows the config: a mapped point answers client reads only with
        # readable=True. The legacy space/address form keeps the old behaviour (always readable).
        readable = space is not None and not via_modbus
    writable_kind = space is not None and int(_coerce(Space, space, "space")) in (
        int(Space.COIL), int(Space.HOLDING))
    if writable is None:
        # The named form follows the config here too: only a coil or holding point is writable,
        # and only with writable=True. The legacy form keeps the old behaviour.
        writable = (not read_only) if not via_modbus else False
    elif writable and not writable_kind:
        raise ElkError("only coil and holding points can be writable")
    if writable and read_only:
        raise ElkError("a point is either writable or read_only, not both")
    if name is not None and (not isinstance(name, str) or not re.fullmatch(r"[a-z0-9-]{1,63}", name)):
        raise ElkError(f"the point name must be 1 to 63 lowercase letters, digits or '-', got {name!r}")
    if type is _UNSET:
        # Like the config: a coil or discrete input is on/off, every other table u16.
        type = "bool" if space is not None and int(_coerce(Space, space, "space")) in (int(Space.COIL),
                                                                                        int(Space.DISCRETE)) \
            else "u16"
    p = _lib.PointC()
    if space is None:
        if address is not None:
            raise ElkError("an address without a table: pass modbus=(space, address) or space=")
        p.id.modbus.space = int(Space.NONE)  # the C side forces the address to 0
    else:
        if address is None:
            raise ElkError("a mapped point needs an address")
        p.id.modbus.space = int(_coerce(Space, space, "space"))
        p.id.modbus.address = _u(address, "address", 65536)
    p.readable = bool(readable)
    if name is not None:
        p.name = name.encode("utf-8")
    if mqtt is not None:
        if not isinstance(mqtt, str) or not mqtt:
            raise ElkError(f"mqtt must be a non-empty topic without '+' or '#', got {mqtt!r}")
        p.id.mqtt = mqtt.encode("utf-8")
    p.type = int(_coerce(ValueType, type, "type"))
    p.word_order = int(_coerce(WordOrder, word_order, "word_order"))
    p.byte_order = int(_coerce(ByteOrder, byte_order, "byte_order"))
    p.length = _u(length, "length", 1 << 32)
    p.read_only = bool(read_only) or (writable_kind and not writable)
    if note:
        p.note = note.encode("utf-8")
    if unit:
        p.unit = unit.encode("utf-8")
    if text is not None:
        if p.type != ValueType.STRING:
            raise ElkError("text only applies to type \"string\"")
        p.text = text.encode("latin-1")
    if sum(x is not None for x in (clock, ramp, sine, lag)) > 1:
        raise ElkError("a point has only one of ramp, sine, lag and clock")
    if noise is not None:
        n = _from_dict(Noise, noise, "noise")
        p.noise.amplitude = float(n.amplitude)
        p.noise.every_ms = _u(n.every_ms, "noise every_ms", 1 << 32)
        p.noise.gaussian = _coerce_choice(n.distribution, ("uniform", "gaussian"),
                                          "noise distribution") == "gaussian"
    if degradation is not None:
        g = _from_dict(Degradation, degradation, "degradation")
        p.degradation.after_ms = _u(g.after_ms, "degradation after_ms", 1 << 32)
        p.degradation.drift_per_hour = float(g.drift_per_hour)
        p.degradation.noise_growth_per_hour = float(g.noise_growth_per_hour)
        if g.stuck_after_ms is not None:
            p.degradation.has_stuck = True
            p.degradation.stuck_after_ms = _u(g.stuck_after_ms, "degradation stuck_after_ms", 1 << 32)
        if g.fail_after_ms is not None:
            p.degradation.has_fail = True
            p.degradation.fail_after_ms = _u(g.fail_after_ms, "degradation fail_after_ms", 1 << 32)
    if clock is not None:
        p.kind = 2
        p.clock_field = int(_coerce(ClockField, clock, "clock field"))
        p.clock_utc = bool(clock_utc)
    elif sine is not None:
        w = _from_dict(Sine, sine, "sine")
        p.kind = 5
        p.sine.offset = float(w.offset)
        p.sine.amplitude = float(w.amplitude)
        p.sine.period_ms = _u(w.period_ms, "sine period_ms", 1 << 32)
        p.sine.phase_deg = float(w.phase_deg)
    elif lag is not None:
        g = _from_dict(Lag, lag, "lag")
        p.kind = 6
        if isinstance(g.target, (tuple, list)):
            if len(g.target) != 2:
                raise ElkError("a lag target is a number or (space, address)")
            p.lag.target_is_point = True
            p.lag.target_space = int(_coerce(Space, g.target[0], "lag target space"))
            p.lag.target_address = _u(g.target[1], "lag target address", 65536)
        else:
            p.lag.target = float(g.target)
        p.lag.tau_ms = _u(g.tau_ms, "lag tau_ms", 1 << 32)
        if g.initial is not None:
            p.lag.has_initial = True
            p.lag.initial = float(g.initial)
        p.lag.gain = float(g.gain)
        p.lag.offset = float(g.offset)
    elif ramp is None:
        p.kind = 0
        _set_static_value(p, value)
        if range is not None:
            _set_range(p, range, _static_start(p))
    else:
        r = Ramp.of(ramp)
        p.kind = 1
        p.ramp.from_ = float(r.from_)
        p.ramp.to = float(r.to)
        p.ramp.step = float(r.step)
        p.ramp.every_ms = _u(r.every_ms, "ramp every_ms", 1 << 32)
        p.ramp.mode = int(_coerce(RampMode, r.mode, "ramp mode"))
    if range is not None and p.kind != 0:
        _set_range(p, range, 0)
    refs = []
    if on_read is not None:
        refs.append(_point_callback(on_read))
        p.on_read = refs[-1]
    if on_write is not None:
        refs.append(_point_callback(on_write))
        p.on_write = refs[-1]
    return p, refs


def _point_callback(hook):
    """Wraps a per-point on_read/on_write handler into the C callback type."""
    def trampoline(_user, _dev, access):
        try:
            a = ctypes.cast(access, ctypes.POINTER(_lib.AccessC)).contents
            values = None
            if a.kind == AccessKind.WRITE and a.values:
                values = [a.values[i] for i in range(a.count)]
            hook(Access(AccessKind(a.kind), Space(a.space), a.address, a.count, values,
                        a.function_code, AccessTarget(a.target), a.file, a.node, a.index,
                        a.subindex, None))
        except BaseException:  # an exception must not unwind into C
            traceback.print_exc()

    return _lib.POINT_FN(trampoline)

