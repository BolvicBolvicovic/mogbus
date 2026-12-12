import contextlib
import ctypes
import io
import json
import os
import re
import socket
import struct
import sys
import tempfile
import threading
import time
import unittest
from pathlib import Path

import elk
from elk import ElkError, EndpointOptions

CONFIG = """
(endpoint "ep-1" (transport tcp) (port {port}))
(device "cfg" (id (modbus 7))
  (point "p0" (id (modbus (holding 0))) readable (static 42))
  (point "p1" (id (modbus (holding 1))) readable (ramp (from 0) (to 100) (step 10) (every-ms 1000) (mode wrap))))
"""


DEVICES = CONFIG.split("\n", 2)[2]  # the config without its (endpoint ...) line

# The devices alone, plus an endpoint that serves them: a config without an (endpoint ...) form
# has none, and the serve helper needs an endpoint id.
SERVED_DEVICES = '(endpoint "ep" (port 15020))\n' + DEVICES


def free_port(kind=socket.SOCK_STREAM):
    with socket.socket(socket.AF_INET, kind) as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


def mbap_read(sock, unit, address, count=1, fc=3):
    """Sends an MBAP read request and returns the register values (or the exception code)."""
    sock.sendall(struct.pack(">HHHBBHH", 1, 0, 6, unit, fc, address, count))
    reply = b""
    while len(reply) < 9:
        chunk = sock.recv(256)
        if not chunk:
            raise EOFError("connection closed")
        reply += chunk
    length = struct.unpack(">H", reply[4:6])[0]
    while len(reply) < 6 + length:
        reply += sock.recv(256)
    if reply[7] & 0x80:
        return ("exception", reply[8])
    return list(struct.unpack(">%dH" % (reply[8] // 2), reply[9:9 + reply[8]]))


class VersionTest(unittest.TestCase):
    def test_version(self):
        self.assertEqual(elk.library_version(), elk.__version__)

    def test_version_matches_header(self):
        header = Path(__file__).resolve().parents[2] / "include" / "elk.h"
        if not header.exists():
            self.skipTest("not in a checkout")
        text = header.read_text()
        parts = [next(l.split()[-1] for l in text.splitlines()
                      if l.startswith("#define ELK_VERSION_" + n)) for n in
                 ("MAJOR", "MINOR", "PATCH")]
        self.assertEqual(".".join(parts), elk.__version__)

    def test_defaults_match_c(self):
        from elk import _lib
        c = _lib.lib.elk_endpoint_options_defaults()
        self.assertEqual(EndpointOptions._from_c(c), EndpointOptions())

    def test_enums_match_c(self):
        from elk import _lib
        for s in elk.Status:
            prefix = "ELK_" if s in (elk.Status.OK, elk.Status.PENDING) else "ELK_ERR_"
            self.assertEqual(_lib.lib.elk_result_name(s), (prefix + s.name).encode())
        self.assertEqual(_lib.lib.elk_result_name(len(elk.Status)), b"ELK_RESULT_UNKNOWN")
        for m in elk.Transport:
            self.assertEqual(_lib.lib.elk_transport_name(m), m.name.lower().replace("_", "-").encode())
        self.assertEqual(_lib.lib.elk_transport_name(len(elk.Transport)), b"")


def header_fields(text, tag):
    """Field names of `struct TAG { ... };` in elk.h; nested anonymous structs and unions
    give "outer.inner" names next to "outer"."""
    body = re.search(r"\n(?:struct|union) %s\s*\{(.*?)\n\};" % tag, text, re.S).group(1)
    body = re.sub(r"/\*.*?\*/", "", body, flags=re.S)
    stack = [[]]
    for line in body.split("\n"):
        line = line.strip()
        if not line or line in ("struct", "union"):
            continue
        if line == "{":
            stack.append([])
        elif line.startswith("}"):
            name = re.match(r"\}\s*(\w+)", line).group(1)
            inner = stack.pop()
            stack[-1].append(name)
            stack[-1].extend(f"{name}.{n}" for n in inner)
        else:
            for part in line.rstrip(";").split(","):
                part = re.sub(r"\[.*?\]", "", part).strip()
                stack[-1].append(part.split()[-1].lstrip("*"))
    assert len(stack) == 1
    return set(stack[0])


class LayoutTest(unittest.TestCase):
    """The ctypes structs must match the C structs field by field (see python/tests/layout.c)."""

    def test_layout(self):
        path = os.environ.get("ELK_LAYOUT")
        if not path:
            self.skipTest("ELK_LAYOUT not set; run `make python-tests`")
        from elk import _lib
        c = {}
        for line in Path(path).read_text().split("\n"):
            if line:
                name, *nums = line.split()
                c[name] = tuple(int(n) for n in nums)

        def mine(prefix, cls, nested):
            """Top-level fields plus the given (path, member, struct) nested ones."""
            out = {prefix: (ctypes.sizeof(cls),)}
            for name, _ in cls._fields_:
                d = getattr(cls, name)
                out[f"{prefix}.{name.rstrip('_')}"] = (d.offset, d.size)
            for base, inner in nested:
                off = getattr(cls, base.split("[")[0]).offset
                for name, _ in inner._fields_:
                    d = getattr(inner, name)
                    out[f"{prefix}.{base}.{name.rstrip('_')}"] = (off + d.offset, d.size)
            return out

        expected = {}
        expected.update(mine("O", _lib.EndpointOptionsC, []))
        expected.update(mine("P", _lib.PointC, [("ramp", _lib._Ramp), ("sine", _lib._Sine),
                                                ("lag", _lib._Lag), ("noise", _lib._Noise),
                                                ("degradation", _lib._Degradation),
                                                ("value", _lib._PointValue), ("range", _lib._PointRange)]))
        expected.update(mine("PID", _lib.ProtocolIdsC, []))
        expected.update(mine("MID", _lib.ModbusIdC, []))
        expected.update(mine("I", _lib.DeviceInfoC, [("faults[0]", _lib._FaultInfo),
                                                     ("functions[0]", _lib._InfoFunction)]))
        expected.update(mine("A", _lib.AccessC, []))
        expected.update(mine("FR", _lib.FrameC, []))
        expected.update(mine("AC", _lib.ActionC, [("params[0]", _lib._ActionParam)]))
        expected.update(mine("CN", _lib.ConnectionC, []))
        expected.update(mine("CO", _lib.ClientOptionsC, []))
        expected.update(mine("RS", _lib.Rs485OptionsC, []))
        expected.update(mine("PF", _lib.PollFdC, []))
        expected.update(mine("CF", _lib.ClientFileRecordC, []))
        expected.update(mine("RQ", _lib.RequestC, []))
        expected.update(mine("FL", _lib.FaultC, [("schedule[0]", _lib._FaultStep)]))
        expected.update(mine("VL", _lib.ValueC, [("value", _lib._PointValue)]))
        expected.update(mine("RI", _lib.RemoteInfoC, []))
        expected.update(mine("CU", _lib.CustomFaultC, [("schedule[0]", _lib._FaultStep)]))
        expected.update(mine("DO", _lib.DeviceOptionsC, []))
        expected.update(mine("RO", _lib.RemoteOptionsC, []))
        expected.update(mine("OP", _lib.OptionsC, []))
        expected.update(mine("FC", _lib.FunctionC, []))
        expected.update(mine("FID", _lib.FunctionIdsC, []))
        expected.update(mine("CL", _lib.CallC, [("payload", _lib._CallPayloadC)]))
        base = _lib.CallC.payload.offset + _lib._CallPayloadC.modbus.offset
        for name, _ in _lib._ModbusCallC._fields_:
            d = getattr(_lib._ModbusCallC, name)
            expected[f"CL.payload.modbus.{name}"] = (base + d.offset, d.size)
        expected.update(mine("RP", _lib.ReplyC, []))
        expected.update(mine("IO", _lib.IdObjectC, []))
        expected.update(mine("REC", _lib.FileRecordC, []))
        expected.update(mine("FI", _lib.FifoC, []))
        expected.update(mine("CAN", _lib.CanopenObjectC, []))
        expected["FT"] = (ctypes.sizeof(_lib.FaultTargetC),)
        expected["FT.kind"] = (_lib.FaultTargetC.kind.offset, _lib.FaultTargetC.kind.size)
        expected["FT.point"] = (_lib.FaultTargetC.point.offset, _lib.FaultTargetC.point.size)
        for name in ("space", "address"):
            field = getattr(_lib._FaultPointC, name)
            expected[f"FT.point.{name}"] = (_lib.FaultTargetC.point.offset + field.offset, field.size)
        for key in ("faults_count", "space_count", "fault_steps", "custom_fault_max"):
            self.assertIn(key, c)
        self.assertEqual(c.pop("custom_fault_max"), (4, 32, 8))
        self.assertEqual(c.pop("faults_count"), (7,))
        self.assertEqual(c.pop("space_count"), (4,))
        self.assertEqual(c.pop("fault_steps"), (8,))
        self.assertEqual(c, expected)

        # The field lists come from the header itself, so a field added to a C struct without
        # a matching ctypes field or layout.c entry fails here.
        header = Path(__file__).resolve().parents[2] / "include" / "elk.h"
        if not header.exists():
            self.skipTest("include/elk.h not found")
        text = header.read_text()
        nested = {"P": {"ramp": _lib._Ramp, "sine": _lib._Sine, "lag": _lib._Lag, "noise": _lib._Noise,
                        "degradation": _lib._Degradation, "value": _lib._PointValue,
                        "range": _lib._PointRange},
                  "FL": {"schedule": _lib._FaultStep},
                  "CU": {"schedule": _lib._FaultStep},
                  "I": {"faults": _lib._FaultInfo, "functions": _lib._InfoFunction},
                  "AC": {"params": _lib._ActionParam},
                  "VL": {"value": _lib._PointValue}}
        for key, tag, cls in (("O", "elk_endpoint_options_t", _lib.EndpointOptionsC),
                              ("P", "elk_point_t", _lib.PointC),
                              ("PID", "elk_protocol_ids_t", _lib.ProtocolIdsC),
                              ("MID", "elk_modbus_id_t", _lib.ModbusIdC),
                              ("I", "elk_device_info_t", _lib.DeviceInfoC),
                              ("A", "elk_access_t", _lib.AccessC),
                              ("FR", "elk_frame_t", _lib.FrameC),
                              ("AC", "elk_action_t", _lib.ActionC),
                              ("CN", "elk_connection_t", _lib.ConnectionC),
                              ("CO", "elk_client_options_t", _lib.ClientOptionsC),
                              ("RS", "elk_rs485_options_t", _lib.Rs485OptionsC),
                              ("PF", "elk_poll_fd_t", _lib.PollFdC),
                              ("CF", "elk_client_file_record_t", _lib.ClientFileRecordC),
                              ("RQ", "elk_request_t", _lib.RequestC),
                              ("FL", "elk_fault_t", _lib.FaultC),
                              ("VL", "elk_value_t", _lib.ValueC),
                              ("RI", "elk_remote_info_t", _lib.RemoteInfoC),
                              ("CU", "elk_custom_fault_t", _lib.CustomFaultC),
                              ("DO", "elk_device_options_t", _lib.DeviceOptionsC),
                              ("RO", "elk_remote_options_t", _lib.RemoteOptionsC),
                              ("OP", "elk_options_t", _lib.OptionsC),
                              ("FC", "elk_function_t", _lib.FunctionC),
                              ("FID", "elk_function_ids_t", _lib.FunctionIdsC),
                              ("CL", "elk_call_t", _lib.CallC),
                              ("RP", "elk_reply_t", _lib.ReplyC),
                              ("IO", "elk_id_object_t", _lib.IdObjectC),
                              ("REC", "elk_file_record_t", _lib.FileRecordC),
                              ("FI", "elk_fifo_t", _lib.FifoC),
                              ("CAN", "elk_canopen_object_t", _lib.CanopenObjectC)):
            want = header_fields(text, tag)
            have = set()
            for name, _ in cls._fields_:
                have.add(name.rstrip("_"))
                for inner, icls in nested.get(key, {}).items():
                    if name == inner:
                        have.update(f"{inner}.{n.rstrip('_')}" for n, _ in icls._fields_)
                if key == "CL" and name == "payload":
                    have.update(["payload.modbus"] + [f"payload.modbus.{n}" for n, _ in _lib._ModbusCallC._fields_])
            laid_out = {re.sub(r"\[\d+\]", "", k[len(key) + 1:]) for k in c if k.startswith(key + ".")}
            # `value` and `range` are named unions (elk_scalar_t, elk_range_t): checked on their own below.
            for union in ("value", "range"):
                if key in ("P", "VL"):
                    have = {n for n in have if not n.startswith(union + ".")}
                    laid_out = {n for n in laid_out if not n.startswith(union + ".")}
            self.assertEqual(want, have, f"{tag}: header and ctypes fields differ")
            self.assertEqual(want, laid_out, f"{tag}: header and layout.c fields differ")
        for tag, cls, prefixes in (("elk_scalar_t", _lib._PointValue, ("P.value.", "VL.value.")),
                                   ("elk_range_t", _lib._PointRange, ("P.range.",))):
            want = header_fields(text, tag)
            self.assertEqual(want, {n for n, _ in cls._fields_}, f"{tag}: header and ctypes fields differ")
            for prefix in prefixes:
                laid_out = {k[len(prefix):] for k in c if k.startswith(prefix) and k.count(".") == prefix.count(".")}
                self.assertEqual(want, laid_out, f"{tag}: header and layout.c fields differ ({prefix})")


class DeviceTest(unittest.TestCase):
    def setUp(self):
        self.ctx = elk.Context()
        self.addCleanup(self.ctx.close)
        self.dev = self.ctx.add_device(1, "unit-one")

    def test_devices(self):
        self.assertIs(self.ctx.find_device(1), self.dev)
        self.assertIsNone(self.ctx.find_device(2))
        self.ctx.add_device(2)
        self.assertEqual([d.unit_id for d in self.ctx.devices], [1, 2])
        self.assertEqual([d.unit_id for d in self.ctx], [1, 2])
        self.assertEqual(self.dev.name, "unit-one")
        with self.assertRaises(ElkError):
            self.ctx.add_device(3, "x" * 64)
        with self.assertRaisesRegex(ElkError, "already used"):
            self.ctx.add_device(3, "unit-one")

    def test_remove_device(self):
        other = self.ctx.add_device(2)
        self.ctx.remove_device(self.dev)
        self.assertEqual([d.unit_id for d in self.ctx.devices], [2])
        self.assertIsNone(self.ctx.find_device(1))
        self.assertIs(self.ctx.find_device(2), other)
        with self.assertRaisesRegex(ElkError, "removed"):
            self.dev.unit_id
        with self.assertRaisesRegex(ElkError, "removed"):
            self.ctx.remove_device(self.dev)
        self.assertEqual(repr(self.dev), "<Device removed>")
        # The unit id and the name are free again.
        again = self.ctx.add_device(1, "unit-one")
        self.assertIsNot(again, self.dev)
        self.assertEqual(len(self.ctx), 2)
        with self.assertRaisesRegex(ElkError, "must be a Device"):
            self.ctx.remove_device(object())
        with elk.Context() as foreign:
            with self.assertRaisesRegex(ElkError, "this context"):
                foreign.remove_device(again)

    def test_remove_device_is_refused_while_an_endpoint_serves_it(self):
        self.dev.add_endpoint("ep")
        endpoint = self.ctx.serve(EndpointOptions(port=0, id="ep"))
        with self.assertRaisesRegex(ElkError, "open endpoint"):
            self.ctx.remove_device(self.dev)
        endpoint.close()
        self.ctx.remove_device(self.dev)
        self.assertEqual(len(self.ctx), 0)

    def test_bindings_are_listed_and_dropped(self):
        other = self.ctx.add_device(2, "other")
        self.dev.add_endpoint("ep")
        self.dev.add_endpoint("spare")
        other.add_endpoint("ep")
        self.assertEqual(self.dev.endpoints, ["ep", "spare"])
        endpoint = self.ctx.serve(EndpointOptions(port=0, id="ep"))
        self.assertEqual(endpoint.devices, [self.dev, other])
        with self.assertRaisesRegex(ElkError, "serves device"):
            self.dev.remove_endpoint("ep")
        self.dev.remove_endpoint("spare")
        self.assertEqual(self.dev.endpoints, ["ep"])
        with self.assertRaisesRegex(ElkError, "not assigned"):
            self.dev.remove_endpoint("spare")
        endpoint.close()
        self.dev.remove_endpoint("ep")
        self.assertEqual(self.dev.endpoints, [])
        again = self.ctx.serve(EndpointOptions(port=0, id="ep"))
        self.assertEqual(again.devices, [other])

    def test_static_64_bit_start_values_are_exact(self):
        cases = [("u64", 2 ** 64 - 1), ("s64", -(2 ** 63) + 1), ("u64", 2 ** 53 + 1)]
        for i, (type_, value) in enumerate(cases):
            self.dev.add_point("holding", 4 * i, type_, value)
            self.assertEqual(self.dev.read("holding", 4 * i, 4), elk.value_to_registers(value, type_))

    def test_shared_unit_id_conflicts_only_on_one_endpoint(self):
        twin = self.ctx.add_device(1, "twin")  # a shared unit id is not an error by itself
        self.dev.add_endpoint("a")
        twin.add_endpoint("b")
        with self.assertRaisesRegex(ElkError, "unit id 1 .* already used .* endpoint 'a'"):
            twin.add_endpoint("a")

    def test_any_unit(self):
        other = self.ctx.add_device(2)
        separate = self.ctx.add_device(3, "separate")
        self.dev.add_endpoint("ep")
        other.add_endpoint("ep")
        separate.add_endpoint("other-ep")
        separate.set_any_unit()  # devices of separate endpoints may each have it
        self.assertFalse(self.dev.info().any_unit)
        self.dev.set_any_unit()
        self.assertTrue(self.dev.info().any_unit)
        with self.assertRaises(ElkError):
            other.set_any_unit(True)
        self.dev.set_any_unit(False)
        other.set_any_unit(True)
        self.assertTrue(other.info().any_unit)
        self.assertFalse(self.dev.info().any_unit)

    def test_points_and_read_write(self):
        d = self.dev
        d.add_point("holding", 0, "u16", 1234)
        d.add_point(elk.Space.HOLDING, 1, "f32", 1.5)
        d.add_point("holding", 3, "u32", 0x12345678, word_order="low-first")
        d.add_point("coil", 0, "bool", 1)
        d.add_point("input", 0, "s16", -5)
        self.assertEqual(d.read("holding", 0, 1), [1234])
        self.assertEqual(d.read("holding", 1, 2), [0x3FC0, 0])
        self.assertEqual(d.read("holding", 3, 2), [0x5678, 0x1234])
        self.assertEqual(d.read("coil", 0, 1), [1])
        self.assertEqual(d.get_value("holding", 1), 1.5)
        self.assertEqual(d.get_value("input", 0), -5)
        d.write("holding", 0, [7])
        self.assertEqual(d.get_value("holding", 0), 7)
        d.write("input", 0, 0xFFFB)  # the host plays the physical side
        self.assertEqual(d.get_value("input", 0), -5)
        d.set_value("holding", 1, 2.25)
        self.assertEqual(d.get_value("holding", 1), 2.25)
        self.assertEqual(d.read("holding", 0, 0), [])
        info = d.info()
        self.assertEqual(info.unit_id, 1)
        self.assertEqual(info.name, "unit-one")
        self.assertEqual(info.point_counts["holding"], 3)
        self.assertEqual(info.point_counts["coil"], 1)
        self.assertEqual(info.faults, {})
        self.assertEqual(info.functions, [])
        pts = d.points()
        self.assertEqual([(q.space, q.address, q.type) for q in pts],
                         [(elk.Space.HOLDING, 0, elk.ValueType.U16),
                          (elk.Space.HOLDING, 1, elk.ValueType.F32),
                          (elk.Space.HOLDING, 3, elk.ValueType.U32),
                          (elk.Space.COIL, 0, elk.ValueType.BOOL),
                          (elk.Space.INPUT, 0, elk.ValueType.S16)])
        self.assertEqual(pts[2].word_order, elk.WordOrder.LOW_FIRST)

    def test_named_points(self):
        d = self.dev
        d.add_point("temperature", type="f32", value=3.14, modbus=("holding", 0),
                    readable=True, mqtt="/temperature", note="deg C")
        d.add_point("setpoint", value=7, modbus={"space": "holding", "address": 2},
                    readable=True, writable=True)
        d.add_point("flag", modbus=("coil", 4), readable=True)
        d.add_point("scratch")
        d.set_mqtt_prefix("/boiler")
        pts = d.points()
        self.assertEqual([(p.name, p.space, p.address) for p in pts],
                         [("temperature", elk.Space.HOLDING, 0),
                          ("setpoint", elk.Space.HOLDING, 2),
                          ("flag", elk.Space.COIL, 4),
                          ("scratch", elk.Space.NONE, 0)])
        self.assertTrue(pts[0].readable)
        self.assertEqual(pts[0].mqtt_topic, "/temperature")
        self.assertEqual(pts[0].note, "deg C")
        self.assertTrue(pts[0].read_only)  # a named point is not writable unless asked
        self.assertFalse(pts[1].read_only)
        self.assertEqual(pts[2].type, elk.ValueType.BOOL)
        self.assertFalse(pts[3].readable)
        self.assertIsNone(pts[3].mqtt_topic)
        self.assertEqual(d.read("holding", 0, 2), [0x4048, 0xF5C3])
        with self.assertRaises(ElkError):
            d.set_mqtt_prefix("/bad+")

        for kwargs, why in [
            (dict(name="Bad_Name"), "lowercase"),
            (dict(name="x" * 64), "63"),
            (dict(modbus="holding"), "modbus must be"),
            (dict(modbus={"address": 5}), "modbus takes the keys"),
            (dict(space="holding"), "needs an address"),
            (dict(address=5), "without a table"),
            (dict(mqtt=""), "non-empty"),
            (dict(name="published", mqtt="/a/+"), "without"),
            (dict(name="unmapped-readable", readable=True), "cannot be readable"),
            (dict(name="bit", modbus=("input", 0), readable=True, writable=True), "can be writable"),
            (dict(name="both", modbus=("holding", 9), read_only=True, writable=True), "either writable"),
        ]:
            with self.assertRaisesRegex(ElkError, why):
                d.add_point(**kwargs)

    def test_protocol_ids(self):
        other = self.ctx.add_device(elk.ProtocolIds.device(7, "/boiler"), "ids")
        self.assertEqual(other.info().unit_id, 7)
        other.add_point("temperature", type="f32", value=3.5, readable=True,
                        ids=elk.ProtocolIds.point("holding", 0, "/temperature"))
        point = other.points()[0]
        self.assertEqual((point.space, point.address), (elk.Space.HOLDING, 0))
        self.assertEqual((point.name, point.mqtt_topic), ("temperature", "/temperature"))
        self.assertTrue(point.readable)
        self.assertTrue(point.read_only)  # ids follow the named form: not writable unless asked
        other.add_point("scratch", ids=elk.ProtocolIds(elk.ModbusId(elk.Space.NONE, 0)))
        self.assertEqual(other.points()[1].space, elk.Space.NONE)
        with self.assertRaisesRegex(ElkError, "not both"):
            other.add_point("x", ids=elk.ProtocolIds.point("coil", 1), space="coil", address=1)
        with self.assertRaisesRegex(ElkError, "0 to 255"):
            elk.ProtocolIds.device(999)
        with self.assertRaisesRegex(ElkError, "prefix"):
            self.ctx.add_device(elk.ProtocolIds.device(3, "/bad+"), "bad")

    def test_ramp(self):
        self.dev.add_point("holding", 0, "u16",
                           ramp={"from": 10, "to": 20, "step": 5, "every_ms": 60000, "mode": "hold"})
        self.dev.add_point("holding", 1, "u16", ramp=elk.Ramp(1, 9, 2, 1000, "bounce"))
        self.assertEqual(self.dev.get_value("holding", 0), 10)
        self.assertEqual(self.dev.read("holding", 1, 1), [1])
        with self.assertRaises(ElkError):
            self.dev.add_point("holding", 2, "u16", ramp={"from": 0, "to": 1, "step": 0, "every_ms": 1})
        with self.assertRaisesRegex(ElkError, "invalid ramp"):
            self.dev.add_point("holding", 2, "u16", ramp={"bogus": 1})

    def test_clock(self):
        self.dev.add_point("holding", 0, "u16", clock="year", clock_utc=True)
        self.dev.add_point("holding", 1, "u32", clock="unix")
        self.assertGreaterEqual(self.dev.get_value("holding", 0), 2024)
        self.assertGreater(self.dev.get_value("holding", 1), 1_700_000_000)
        with self.assertRaisesRegex(ElkError, "32-bit"):
            self.dev.add_point("holding", 5, "u16", clock="unix")
        with self.assertRaises(ElkError):
            self.dev.add_point("holding", 6, "float32", clock="hour")

    def test_errors(self):
        d = self.dev
        d.add_point("holding", 0)
        with self.assertRaisesRegex(ElkError, "invalid space"):
            d.read("nowhere", 0, 1)
        with self.assertRaisesRegex(ElkError, "invalid type"):
            d.add_point("holding", 5, "f128")
        with self.assertRaises(ElkError):
            d.add_point("holding", 0)  # overlap: the C message comes through
        with self.assertRaisesRegex(ElkError, "undefined or out of range"):
            d.read("holding", 100, 1)
        with self.assertRaises(ElkError):
            d.write("holding", 100, [1])
        with self.assertRaises(ElkError):
            d.write("holding", 0, [70000])
        with self.assertRaisesRegex(ElkError, "no point starts"):
            d.get_value("holding", 100)
        with self.assertRaises(ElkError):
            d.set_value("holding", 100, 1)
        with self.assertRaises(ElkError):
            d.read("holding", 70000, 1)

    def test_closed_context(self):
        self.ctx.close()
        self.ctx.close()
        with self.assertRaisesRegex(ElkError, "closed"):
            self.dev.read("holding", 0, 1)
        with self.assertRaisesRegex(ElkError, "closed"):
            self.ctx.add_device(3)


class DataTypeTest(unittest.TestCase):
    """64-bit types, byte order and strings, checked against Python's struct module."""

    def setUp(self):
        self.ctx = elk.Context()
        self.addCleanup(self.ctx.close)
        self.dev = self.ctx.add_device(1)

    @staticmethod
    def registers(raw, word_order, byte_order):
        """The registers for the big-endian bytes `raw` the way the point layouts define them."""
        words = [raw[i:i + 2] for i in range(0, len(raw), 2)]
        if word_order == "low-first":
            words.reverse()
        if byte_order == "little":
            words = [w[::-1] for w in words]
        return [struct.unpack(">H", w)[0] for w in words]

    def test_every_type_word_order_and_byte_order(self):
        cases = [("u16", ">H", 0xBEEF), ("s16", ">h", -1234), ("u32", ">I", 0xDEADBEEF),
                 ("s32", ">i", -123456789), ("f32", ">f", 1.5),
                 ("u64", ">Q", 0x0102030405060000), ("s64", ">q", -0x0102030405060000),
                 ("f64", ">d", -123.456), ("float64", ">d", 2.5)]
        address = 0
        for name, fmt, value in cases:
            for word_order in ("high-first", "low-first"):
                for byte_order in ("big", "little"):
                    # Only 16-bit types ignore the word order, so skip the duplicate.
                    width = struct.calcsize(fmt) // 2
                    self.dev.add_point("holding", address, name, value, word_order=word_order,
                                       byte_order=byte_order)
                    want = self.registers(struct.pack(fmt, value), word_order, byte_order)
                    with self.subTest(type=name, word_order=word_order, byte_order=byte_order):
                        self.assertEqual(self.dev.read("holding", address, width), want)
                        if name in ("u64", "s64"):
                            # Above 2^53 the decoded value is a double; compare as one.
                            self.assertEqual(self.dev.get_value("holding", address), float(value))
                        else:
                            self.assertEqual(self.dev.get_value("holding", address),
                                             struct.unpack(fmt, struct.pack(fmt, value))[0])
                    address += width

    def test_four_common_32_bit_layouts(self):
        # 1.5f = 3F C0 00 00
        for word_order, byte_order, want in (("high-first", "big", [0x3FC0, 0x0000]),   # ABCD
                                              ("low-first", "big", [0x0000, 0x3FC0]),    # CDAB
                                              ("high-first", "little", [0xC03F, 0x0000]),  # BADC
                                              ("low-first", "little", [0x0000, 0xC03F])):  # DCBA
            ctx = elk.Context()
            self.addCleanup(ctx.close)
            dev = ctx.add_device(1)
            dev.add_point("input", 0, "f32", 1.5, word_order=word_order, byte_order=byte_order)
            self.assertEqual(dev.read("input", 0, 2), want)

    def test_set_value_and_client_writes_use_the_layout(self):
        d = self.dev
        d.add_point("holding", 0, "f64", 0, word_order="low-first", byte_order="little")
        d.write("holding", 0, self.registers(struct.pack(">d", 99.5), "low-first", "little"))
        self.assertEqual(d.get_value("holding", 0), 99.5)
        d.set_value("holding", 0, -7.25)  # claims the point for the host
        want = self.registers(struct.pack(">d", -7.25), "low-first", "little")
        self.assertEqual(d.read("holding", 0, 4), want)

    def test_sixty_four_bit_ramp(self):
        self.dev.add_point("holding", 0, "u64", ramp={"from": 5, "to": 5, "step": 1,
                                                       "every_ms": 1000, "mode": "hold"})
        self.assertEqual(self.dev.read("holding", 0, 4), [0, 0, 0, 5])

    def test_strings(self):
        d = self.dev
        d.add_point("holding", 0, "string", length=3, text="ABCDE")
        d.add_point("input", 0, "string", length=2, text="AB", byte_order="little")
        d.add_point("holding", 10, "string", length=2)
        self.assertEqual(d.read("holding", 0, 3), [0x4142, 0x4344, 0x4500])
        self.assertEqual(d.read("input", 0, 2), [0x4241, 0x0000])
        self.assertEqual(d.get_value("holding", 0), "ABCDE")
        self.assertEqual(d.get_value("input", 0), "AB")
        self.assertEqual(d.get_value("holding", 10), "")
        # A client write of raw registers updates the text.
        d.write("holding", 0, list(struct.unpack(">3H", b"Hi\0\0\0\0")))
        self.assertEqual(d.get_value("holding", 0), "Hi")
        d.set_value("holding", 0, "XYZ")
        self.assertEqual(d.read("holding", 0, 3), [0x5859, 0x5A00, 0])
        d.write("holding", 0, [0x5859, 0x5A00, 0x1234])  # clients may write anything
        with self.assertRaisesRegex(ElkError, "longer than its registers"):
            d.set_value("holding", 0, "1234567")
        with self.assertRaises(ElkError):
            d.get_value("holding", 5)
        with self.assertRaises(ElkError):
            d.set_value("holding", 0, 1)

    def test_string_errors(self):
        d = self.dev
        with self.assertRaisesRegex(ElkError, "between 1 and 123"):
            d.add_point("holding", 0, "string")
        with self.assertRaisesRegex(ElkError, "between 1 and 123"):
            d.add_point("holding", 0, "string", length=124)
        with self.assertRaisesRegex(ElkError, "longer than its registers"):
            d.add_point("holding", 0, "string", length=1, text="abc")
        with self.assertRaisesRegex(ElkError, "only applies"):
            d.add_point("holding", 0, "u16", text="abc")
        with self.assertRaisesRegex(ElkError, "invalid byte_order"):
            d.add_point("holding", 0, "u16", byte_order="middle")
        d.add_point("holding", 0, "string", length=123, text="x" * 246)
        self.assertEqual(d.get_value("holding", 0), "x" * 246)


class ConfigTest(unittest.TestCase):
    def test_load_config_and_serve_config(self):
        port = free_port()
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "cfg.scm"
            path.write_text(CONFIG.format(port=port))
            with elk.Context() as ctx:
                self.assertIsNone(ctx.config_endpoint_options())
                with self.assertRaises(ElkError) as caught:
                    ctx.serve_config()
                self.assertEqual(caught.exception.status, elk.Status.INVALID)
                ctx.load_config(path)
                self.assertEqual(ctx.config_endpoint_options().port, port)
                self.assertEqual(ctx.find_device(7).get_value("holding", 0), 42)
                with ctx.serve_config().start() as endpoint:
                    with socket.create_connection(("127.0.0.1", port), timeout=2) as sock:
                        self.assertEqual(mbap_read(sock, 7, 0), [42])
                    self.assertTrue(elk.probe(ctx.config_endpoint_options(), 7))
                    self.assertTrue(endpoint.closed is False)
                self.assertTrue(endpoint.closed)
                with self.assertRaises(ElkError):
                    ctx.load_config(Path(tmp) / "missing.scm")

    def test_config_endpoint_faults(self):
        port = free_port()
        text = (f"(endpoint \"ep-2\" (port {port}) (fault (kind drop) (schedule (step (after-ms 0) (count 1))))"
                " (fault (kind delay) (delay-ms 5) (percent 30))"
                " (fault (kind restart) (delay-ms 250) (percent 0)))"
                " (device \"dev-3\" (id (modbus 7)) (point \"p0\" (id (modbus (holding 0))) readable (static 42)))")
        with elk.Context() as ctx:
            self.assertEqual(ctx.config_endpoint_faults(), {})
            ctx.load_config_text(text)
            self.assertEqual(ctx.config_endpoint_faults(),
                             {"delay": {"percent": 30, "delay_ms": 5},
                              "drop": {"schedule": [(0, 1)]},
                              "restart": {"percent": 0, "delay_ms": 250}})
            self.assertEqual(ctx.config_endpoint_faults(3), {})
            with ctx.serve_config().start() as endpoint:
                with socket.create_connection(("127.0.0.1", port), timeout=2) as sock:
                    sock.sendall(struct.pack(">HHHBBHH", 1, 0, 6, 7, 3, 0, 1))
                    sock.settimeout(0.3)
                    with self.assertRaises(socket.timeout):
                        sock.recv(16)
                    sock.settimeout(2)
                    self.assertEqual(mbap_read(sock, 7, 0), [42])
                self.assertIn('elk_endpoint_faults_total{kind="drop"} 1', endpoint.metrics())
        with elk.Context() as ctx:
            with self.assertRaisesRegex(ElkError, "only one is allowed per kind"):
                ctx.load_config_text("(endpoint \"ep-4\" (fault (kind drop)) (fault (kind drop)))"
                                     " (device \"dev-5\" (id (modbus 1)) (point \"p\" (id (modbus (holding 0))) readable))")

    def test_load_config_text(self):
        port = free_port()
        with elk.Context() as ctx:
            ctx.load_config_text(CONFIG.format(port=port))
            self.assertEqual(ctx.config_endpoint_options().port, port)
            self.assertEqual(ctx.find_device(7).get_value("holding", 0), 42)
        with elk.Context() as ctx:
            with self.assertRaises(ElkError) as caught:
                ctx.load_config_text("(device \"dev-6\" (id (modbus 1)) (point \"p\" (id (modbus (holding 0))) (statik 1)))")
            self.assertEqual(caught.exception.status, elk.Status.CONFIG)
            self.assertEqual(len(ctx.devices), 0)

    def test_config_errors_name_their_line(self):
        text = "(device \"dev-7\" (id (modbus 1)))\n(endpoint \"ep\"\n  (port 0))\n"
        with elk.Context() as ctx:
            with self.assertRaises(ElkError) as caught:
                ctx.load_config_text(text)
            self.assertEqual(str(caught.exception), "line 3: (port 0): must be between 1 and 65535")
            with tempfile.TemporaryDirectory() as tmp:
                path = Path(tmp) / "plc.scm"
                path.write_text(text)
                with self.assertRaises(ElkError) as caught:
                    ctx.load_config(path)
                self.assertEqual(str(caught.exception), f"{path}:3: (port 0): must be between 1 and 65535")

    def test_running_endpoints(self):
        with elk.Context() as ctx:
            self.assertEqual(ctx.running_endpoints, [])
            ctx.load_config_text(CONFIG.format(port=1502))
            endpoint = ctx.serve(EndpointOptions(port=0, id="ep-1"))
            running = ctx.running_endpoints
            self.assertEqual(len(running), 1)
            self.assertGreater(endpoint.port, 0)
            self.assertEqual(running[0].port, endpoint.port)
            endpoint.close()
            self.assertEqual(ctx.running_endpoints, [])

    def test_load_config_error_carries_the_loader_message(self):
        with elk.Context() as ctx, tempfile.TemporaryDirectory() as tmp:
            bad = Path(tmp) / "bad.scm"
            bad.write_text("(device \"dev-8\" (id (modbus 1)) (point \"p\" (id (modbus (holding 0))) (statik 1)))")
            with self.assertRaisesRegex(ElkError, "unknown option 'statik'") as caught:
                ctx.load_config(bad)
            self.assertEqual(caught.exception.status, elk.Status.CONFIG)
            self.assertEqual(len(ctx.devices), 0)

    def test_rs485_options(self):
        opts = elk.EndpointOptions(transport="rtu-device", path="/dev/ttyUSB0",
                                    rs485=elk.Rs485Options("kernel", rts_active_low=True,
                                                              rts_delay_before_us=1500, rts_delay_after_us=100000))
        c, _keep = opts._to_c()
        back = elk.EndpointOptions._from_c(c)
        self.assertEqual(back.rs485, elk.Rs485Options(elk.Rs485.KERNEL, True, 1500, 100000))
        self.assertEqual(elk.EndpointOptions().rs485, elk.Rs485Options())
        self.assertEqual(elk.EndpointOptions().rs485.mode, elk.Rs485.OFF)
        with elk.Context() as ctx:
            ctx.add_device(1).add_point("holding", 0)
            ctx.find_device(1).add_endpoint("ep")
            ctx.check_endpoint(transport="rtu-device", path="/dev/ttyUSB0", id="ep",
                               rs485=elk.Rs485Options("kernel"))
            with self.assertRaises(ElkError) as caught:
                ctx.check_endpoint(transport="tcp", port=0, id="ep", rs485=elk.Rs485Options("kernel"))
            self.assertEqual(caught.exception.status, elk.Status.INVALID)
            with self.assertRaises(ElkError):
                ctx.check_endpoint(transport="rtu-device", path="/dev/ttyUSB0", id="ep",
                                 rs485=elk.Rs485Options("kernel", rts_delay_before_us=100001))

    @unittest.skipUnless(hasattr(os, "openpty"), "needs a PTY")
    def test_rs485_refused_by_a_pty(self):
        master, slave = os.openpty()
        self.addCleanup(os.close, master)
        self.addCleanup(os.close, slave)
        with elk.Context() as ctx:
            ctx.add_device(1).add_point("holding", 0)
            ctx.find_device(1).add_endpoint("ep")
            with self.assertRaisesRegex(ElkError, "RS-485") as caught:
                ctx.serve(transport="rtu-device", path=os.ttyname(slave), baud=19200, id="ep",
                          rs485=elk.Rs485Options("kernel"))
            self.assertEqual(caught.exception.status, elk.Status.SERIAL)

    def test_rs485_rts_mode_and_callback(self):
        self.assertEqual(elk.Rs485.RTS, 2)
        calls = []
        opts = elk.EndpointOptions(transport="rtu-device", path="/dev/ttyUSB0", id="ep",
                                    rs485=elk.Rs485Options("rts", rts_delay_before_us=500, set_rts=calls.append))
        c, _keep = opts._to_c()
        self.assertTrue(bool(c.rs485.set_rts))
        c.rs485.set_rts(None, True)  # the trampoline, as the library would call it
        c.rs485.set_rts(None, False)
        self.assertEqual(calls, [True, False])
        back = elk.EndpointOptions._from_c(c)
        self.assertEqual(back.rs485.mode, elk.Rs485.RTS)
        self.assertEqual(back.rs485.rts_delay_before_us, 500)
        with elk.Context() as ctx:
            ctx.add_device(1).add_point("holding", 0)
            ctx.find_device(1).add_endpoint("ep")
            ctx.check_endpoint(opts)
            ctx.check_endpoint(transport="ascii-device", path="/dev/ttyUSB0", id="ep", rs485=elk.Rs485Options("rts"))
            for bad in (dict(transport="tcp", port=0, id="ep", rs485=elk.Rs485Options("rts")),
                        dict(transport="rtu-pty", id="ep", rs485=elk.Rs485Options("rts")),
                        dict(transport="rtu-device", path="/dev/ttyUSB0", id="ep",
                             rs485=elk.Rs485Options("kernel", set_rts=calls.append)),
                        dict(transport="rtu-device", path="/dev/ttyUSB0", id="ep",
                             rs485=elk.Rs485Options("off", set_rts=calls.append))):
                with self.assertRaises(ElkError) as caught:
                    ctx.check_endpoint(**bad)
                self.assertEqual(caught.exception.status, elk.Status.INVALID)
            with self.assertRaises(ElkError):
                ctx.check_endpoint(transport="rtu-device", path="/dev/ttyUSB0", id="ep",
                                 rs485=elk.Rs485Options("rts", set_rts="not callable"))

    @unittest.skipUnless(hasattr(os, "openpty"), "needs a PTY")
    @unittest.skipIf(sys.platform.startswith("freebsd"),
                     "a FreeBSD PTY accepts the modem-line ioctls (TIOCMBIS/TIOCMBIC), so RTS is not refused")
    def test_rs485_rts_without_callback_refused_by_a_pty(self):
        master, slave = os.openpty()
        self.addCleanup(os.close, master)
        self.addCleanup(os.close, slave)
        with elk.Context() as ctx:
            ctx.add_device(1).add_point("holding", 0)
            ctx.find_device(1).add_endpoint("ep")
            with self.assertRaisesRegex(ElkError, "RS-485 RTS") as caught:
                ctx.serve(transport="rtu-device", path=os.ttyname(slave), baud=19200, id="ep",
                          rs485=elk.Rs485Options("rts"))
            self.assertEqual(caught.exception.status, elk.Status.SERIAL)

    @unittest.skipUnless(hasattr(os, "openpty"), "needs a PTY")
    @unittest.skipUnless(sys.platform.startswith("linux"),
                         "the endpoint waits for the reply to drain before releasing RTS, and a macOS/BSD PTY "
                         "keeps it queued until the master reads, which this test does only inside the callback")
    def test_rs485_rts_callback_brackets_the_reply(self):
        import fcntl
        master, slave = os.openpty()
        self.addCleanup(os.close, master)
        self.addCleanup(os.close, slave)
        flags = fcntl.fcntl(master, fcntl.F_GETFL)
        fcntl.fcntl(master, fcntl.F_SETFL, flags | os.O_NONBLOCK)
        received = bytearray()
        events = []

        def set_rts(transmit):
            # Called inside the endpoint step: look at the bus from here.
            try:
                received.extend(os.read(master, 256))
            except BlockingIOError:
                pass
            events.append((transmit, time.monotonic(), len(received)))

        before_us, after_us = 4000, 3000
        with elk.Context() as ctx:
            ctx.add_device(1).add_point("holding", 0, "u16", 7)
            ctx.find_device(1).add_endpoint("ep")
            endpoint = ctx.serve(transport="rtu-device", path=os.ttyname(slave), baud=19200, id="ep",
                               rs485=elk.Rs485Options("rts", rts_delay_before_us=before_us,
                                                         rts_delay_after_us=after_us, set_rts=set_rts))
            self.assertEqual([e[0] for e in events], [False])  # open: receive state
            body = bytes([1, 3, 0, 0, 0, 1])
            crc = 0xFFFF
            for byte in body:
                crc ^= byte
                for _ in range(8):
                    crc = (crc >> 1) ^ 0xA001 if crc & 1 else crc >> 1
            os.write(master, body + struct.pack("<H", crc))
            deadline = time.monotonic() + 3
            while len(events) < 3 and time.monotonic() < deadline:
                endpoint.step(5)
            self.assertEqual([e[0] for e in events], [False, True, False])
            self.assertEqual(events[1][2], 0)  # nothing on the bus before RTS went up
            self.assertEqual(events[2][2], 7)  # the whole reply before it went down
            air = 7 * 10 / 19200
            self.assertGreaterEqual(events[2][1] - events[1][1], (before_us + after_us) / 1e6 + air - 0.0005)

    def test_check_endpoint_and_status(self):
        with elk.Context() as ctx:
            ctx.add_device(1).add_point("holding", 0)
            ctx.find_device(1).add_endpoint("ep")
            ctx.check_endpoint(transport="udp", port=0, id="ep")
            with self.assertRaises(ElkError):
                ctx.check_endpoint(transport="rtu-device", id="ep")  # needs a path
            blocker = socket.socket()
            blocker.bind(("127.0.0.1", 0))
            blocker.listen()
            self.addCleanup(blocker.close)
            with self.assertRaises(ElkError) as caught:
                ctx.serve(port=blocker.getsockname()[1], id="ep")
            self.assertEqual(caught.exception.status, elk.Status.LISTEN)

    def test_tui_interval_is_validated(self):
        with elk.Context() as ctx:
            for interval_ms in (0, 10, 60000):
                ctx.set_tui(interval_ms)
            with self.assertRaises(ElkError):
                ctx.set_tui(5)
            with self.assertRaises(ElkError):
                ctx.set_tui(60001)


class BuildTest(unittest.TestCase):
    def test_build_creates_devices_points_faults_and_endpoint(self):
        ctx = elk.Context.build(elk.BuildDesc(
            devices=[elk.BuildDevice(
                name="pump",
                ids=7,
                points=[
                    {"name": "level", "modbus": ("holding", 0), "value": 42, "readable": True},
                    {"modbus": ("input", 3), "value": 9},
                ],
                endpoints=["ep"],
                faults={"delay": {"percent": 100, "delay_ms": 10}},
            )],
            endpoints=[EndpointOptions(id="ep", port=0)],
        ))
        self.addCleanup(ctx.close)
        self.assertEqual(len(ctx.devices), 1)
        dev = ctx.devices[0]
        self.assertEqual(dev.get_value("holding", 0), 42)
        self.assertEqual(dev.get_value("input", 3), 9)
        self.assertEqual(dev.info().faults["delay"].delay_ms, 10)
        self.assertEqual(len(ctx.running_endpoints), 1)
        self.assertNotEqual(ctx.running_endpoints[0].port, 0)

    def test_build_sets_endpoint_faults(self):
        ctx = elk.Context.build(elk.BuildDesc(
            devices=[elk.BuildDevice(ids=1, endpoints=["ep"])],
            endpoints=[elk.BuildEndpoint(
                EndpointOptions(id="ep", port=0),
                faults={"delay": {"percent": 100, "delay_ms": 15}},
            )],
        ))
        self.addCleanup(ctx.close)
        self.assertEqual(ctx.endpoints[0].fault("delay"), {"percent": 100, "delay_ms": 15})

    def test_build_closes_a_half_built_context_on_failure(self):
        with self.assertRaises(ElkError):
            elk.Context.build(elk.BuildDesc(devices=[elk.BuildDevice(points=[
                {"modbus": ("holding", 0)},
                {"modbus": ("holding", 0)},
            ])]))

    def test_build_declares_remotes(self):
        ctx = elk.Context.build(elk.BuildDesc(
            remotes=[elk.BuildRemote("plc", {"port": 4242, "unit": 3})],
        ))
        self.addCleanup(ctx.close)
        self.assertEqual([r.name for r in ctx.remotes], ["plc"])
        self.assertEqual(ctx.remote("plc").unit_id, 3)

    def test_build_declares_gateway_devices(self):
        ctx = elk.Context.build(elk.BuildDesc(
            devices=[elk.BuildDevice(name="gw", gateway="plc", gateway_unit=2)],
            remotes=[elk.BuildRemote("plc", {"port": 4242, "unit": 1})],
        ))
        self.addCleanup(ctx.close)
        info = ctx.devices[0].info()
        self.assertEqual((info.gateway, info.gateway_unit), ("plc", 2))

    def test_build_declares_functions(self):
        ctx = elk.Context.build(elk.BuildDesc(
            devices=[elk.BuildDevice(ids=1, functions=[
                elk.BuildFunction("echo", lambda call: call.modbus.data, modbus=0x64)])],
        ))
        self.addCleanup(ctx.close)
        self.assertEqual(ctx.devices[0].info().functions, [elk.FunctionInfo("echo", 0x64)])

    def test_build_declares_tables_and_identity(self):
        ctx = elk.Context.build(elk.BuildDesc(devices=[elk.BuildDevice(
            name="d", ids=1,
            file_records=[(4, 7, [11, 12])],
            fifos=[(100, [1, 2, 3]), (101, [])],
            canopen_objects=[(1, 0x1000, 0, b"\x92\x01")],
            device_id_objects={elk.IdObject.VENDOR_NAME: "acme", 0x80: "extra"},
        )]))
        self.addCleanup(ctx.close)
        dev = ctx.devices[0]
        self.assertEqual(dev.read_file_records(4, 7, 2), [11, 12])
        self.assertEqual(dev.read_canopen(1, 0x1000, 0, 2), b"\x92\x01")
        with self.assertRaisesRegex(elk.ElkError, r"devices\[d\]\.device_id_objects\[0\]"):
            elk.Context.build(elk.BuildDesc(devices=[elk.BuildDevice(name="d", device_id_objects={9: "x"})]))

    def test_build_declares_custom_faults(self):
        def handler(dev, target, access, fired):
            return None
        ctx = elk.Context.build(elk.BuildDesc(
            devices=[elk.BuildDevice(ids=1, custom_faults=[{"name": "cf", "handler": handler}])],
        ))
        self.addCleanup(ctx.close)
        self.assertEqual([f.name for f in ctx.devices[0].custom_faults()], ["cf"])

    def test_build_names_a_failing_point_by_name(self):
        with self.assertRaises(ElkError) as cm:
            elk.Context.build(elk.BuildDesc(devices=[elk.BuildDevice(name="boiler", points=[
                {"name": "first", "modbus": ("holding", 0)},
                {"name": "second", "modbus": ("holding", 0)},
            ])]))
        self.assertIn("devices[boiler].points[second]", str(cm.exception))

    def test_build_rejects_unknown_fault_options(self):
        # A misspelt key must not silently install the fault with its defaults (here: drop everything).
        with self.assertRaisesRegex(ElkError, "fault 'delay': unknown option 'percentage'"):
            elk.Context.build(elk.BuildDesc(
                devices=[elk.BuildDevice(ids=1, faults={"delay": {"percentage": 1}})],
            ))
        with self.assertRaisesRegex(ElkError, "fault 'drop': unknown option 'percentage'"):
            elk.Context.build(elk.BuildDesc(
                devices=[elk.BuildDevice(ids=1, endpoints=["ep"])],
                endpoints=[elk.BuildEndpoint(EndpointOptions(id="ep", port=0),
                                             faults={"drop": {"percentage": 1}})],
            ))
        with self.assertRaisesRegex(ElkError, "fault 'delay': expected a dictionary"):
            elk.Context.build(elk.BuildDesc(devices=[elk.BuildDevice(ids=1, faults={"delay": 5})]))

    def test_build_rejects_unknown_endpoint_and_remote_options(self):
        with self.assertRaisesRegex(ElkError, "invalid endpoint option.*prot"):
            elk.Context.build(elk.BuildDesc(
                devices=[elk.BuildDevice(ids=1, endpoints=["ep"])],
                endpoints=[{"id": "ep", "prot": 0}],
            ))
        with self.assertRaisesRegex(ElkError, "remote 'plc': unknown option 'prot'.*add_remote") as raised:
            elk.Context.build(elk.BuildDesc(remotes=[elk.BuildRemote("plc", {"prot": 4242})]))
        self.assertNotIn("_client_options", str(raised.exception))

    def test_build_closes_a_half_built_context_on_a_bad_remote(self):
        with self.assertRaises(ElkError):
            elk.Context.build(elk.BuildDesc(
                remotes=[elk.BuildRemote("plc", {"port": 4242, "unit": 0})],
            ))


class EndpointTest(unittest.TestCase):
    def test_tcp_with_background_thread(self):
        with elk.Context() as ctx:
            dev = ctx.add_device(1)
            dev.add_point("holding", 0, "u16", 100)
            dev.add_point("holding", 1, "u16", 5)
            dev.add_endpoint("ep")
            endpoint = ctx.serve(port=0, id="ep").start()
            port = endpoint.port
            with socket.create_connection(("127.0.0.1", port), timeout=2) as sock:
                self.assertEqual(mbap_read(sock, 1, 0, 2), [100, 5])
                dev.set_value("holding", 0, 200)
                self.assertEqual(mbap_read(sock, 1, 0), [200])
                dev.write("holding", 1, [300])  # register 0 is host-owned after set_value
                self.assertEqual(mbap_read(sock, 1, 1), [300])
                self.assertEqual(mbap_read(sock, 1, 50), ("exception", 2))
                self.assertEqual(mbap_read(sock, 9, 0), ("exception", 11))
            text = endpoint.metrics()
            self.assertIn("elk_requests_total", text)
            self.assertIsNone(endpoint.pty_name)
            with self.assertRaisesRegex(ElkError, "already started"):
                endpoint.start()
            endpoint.close()
            endpoint.close()
            with self.assertRaisesRegex(ElkError, "closed"):
                endpoint.step()
            self.assertIsNone(endpoint._thread)

    def test_port_zero_reports_the_port_the_os_picked(self):
        with elk.Context() as ctx:
            ctx.add_device(1).add_point("holding", 0, "u16", 5)
            ctx.find_device(1).add_endpoint("ep")
            for transport in ("tcp", "rtu-tcp", "ascii-tcp", "udp", "rtu-udp", "ascii-udp"):
                with self.subTest(transport=transport):
                    with ctx.serve(transport=transport, port=0, id="ep",
                                   http_address="127.0.0.1", http_port=0).start() as endpoint:
                        self.assertGreater(endpoint.port, 0)
                        self.assertGreater(endpoint.http_port, 0)
                        self.assertNotEqual(endpoint.port, endpoint.http_port)
                        self.assertEqual(ctx.running_endpoints[0].port, endpoint.port)
                        self.assertTrue(elk.probe(EndpointOptions(transport=transport, port=endpoint.port), 1, 2000))

    def test_udp(self):
        with elk.Context() as ctx:
            ctx.add_device(1).add_point("holding", 0, "u16", 77)
            ctx.find_device(1).add_endpoint("ep")
            with ctx.serve(transport="udp", port=0, id="ep").start() as endpoint:
                port = endpoint.port
                with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as s:
                    s.settimeout(2)
                    s.sendto(struct.pack(">HHHBBHH", 1, 0, 6, 1, 3, 0, 1), ("127.0.0.1", port))
                    reply, _ = s.recvfrom(256)
                self.assertEqual(struct.unpack(">H", reply[9:11])[0], 77)

    def test_manual_step_and_run(self):
        with elk.Context() as ctx:
            ctx.add_device(1).add_point("holding", 0, "u16", 9)
            ctx.find_device(1).add_endpoint("ep")
            endpoint = ctx.serve(port=0, id="ep")
            port = endpoint.port
            self.assertEqual(endpoint.step(0), 0)
            runner = threading.Thread(target=endpoint.run)
            runner.start()
            with socket.create_connection(("127.0.0.1", port), timeout=2) as sock:
                self.assertEqual(mbap_read(sock, 1, 0), [9])
            endpoint.stop()
            runner.join(5)
            self.assertFalse(runner.is_alive())

    def test_probe(self):
        with elk.Context() as ctx:
            ctx.add_device(1).add_point("holding", 0)
            ctx.find_device(1).add_endpoint("ep")
            options = EndpointOptions(port=0, id="ep")
            with ctx.serve(options).start() as endpoint:
                options.port = endpoint.port
                self.assertTrue(elk.probe(options, 1, timeout_ms=2000))
                elk.probe_or_raise(options, 1)
        self.assertFalse(elk.probe(options, 1, timeout_ms=300))
        with self.assertRaises(ElkError):
            elk.probe_or_raise(options, 1, timeout_ms=300)

    def test_two_servers_with_ids(self):
        with elk.Context() as ctx:
            d1 = ctx.add_device(1)
            d1.add_point("holding", 0, "u16", 11)
            d1.add_endpoint("a")
            d2 = ctx.add_device(1)
            d2.add_point("holding", 0, "u16", 22)
            d2.add_endpoint("b")
            with self.assertRaisesRegex(ElkError, "unit id"):
                ctx.add_device(1).add_endpoint("a")
            with ctx.serve(EndpointOptions(port=0, id="a")).start() as a, \
                    ctx.serve(EndpointOptions(port=0, id="b")).start() as b:
                for port, value in ((a.port, 11), (b.port, 22)):
                    with socket.create_connection(("127.0.0.1", port), timeout=2) as sock:
                        self.assertEqual(mbap_read(sock, 1, 0), [value])

    def test_rtu_timing(self):
        t35, gap = elk.rtu_timing(9600)
        self.assertGreater(t35, 0)
        self.assertEqual(elk.rtu_timing(0), (0, 20))
        self.assertEqual(elk.rtu_timing(9600, 7).gap_ms, 7)
        self.assertGreater(gap, 0)

    def test_invalid_options(self):
        with elk.Context() as ctx:
            ctx.add_device(1).add_point("holding", 0)
            with self.assertRaisesRegex(ElkError, "invalid transport"):
                ctx.serve(transport="carrier-pigeon")
            with self.assertRaisesRegex(ElkError, "invalid endpoint option"):
                ctx.serve(nonsense=1)
            with self.assertRaises(ElkError):
                ctx.serve(port=70000)
            self.assertEqual(len(ctx), 1)

    def test_close_context_joins_threads(self):
        ctx = elk.Context()
        dev = ctx.add_device(1)
        dev.add_point("holding", 0)
        dev.add_endpoint("ep-1")
        dev.add_endpoint("ep-2")
        endpoints = [ctx.serve(port=0, id=ep_id).start() for ep_id in ("ep-1", "ep-2")]
        threads = [s._thread for s in endpoints]
        ctx.close()
        for t in threads:
            self.assertFalse(t.is_alive())
        self.assertTrue(all(s.closed for s in endpoints))


class LogTest(unittest.TestCase):
    def tearDown(self):
        elk.set_log_sink(None)
        elk.set_log_format("text")
        elk.set_log_level("info")

    def test_json_sink(self):
        lines = []
        elk.set_log_sink(lambda level, msg: lines.append((level, msg)))
        elk.set_log_format("json")
        elk.set_log_level("debug")
        with elk.Context() as ctx:
            ctx.add_device(1).add_point("holding", 0, "u16", 3)
            ctx.find_device(1).add_endpoint("ep")
            with ctx.serve(port=0, id="ep").start() as endpoint:
                port = endpoint.port
                with socket.create_connection(("127.0.0.1", port), timeout=2) as sock:
                    mbap_read(sock, 1, 0)
        self.assertTrue(lines)
        parsed = [json.loads(msg) for _, msg in lines]
        self.assertTrue(all("level" in p and "msg" in p for p in parsed))
        self.assertTrue(any(p.get("event") for p in parsed))
        with self.assertRaises(ElkError):
            elk.set_log_level("loud")


class ActionParamTest(unittest.TestCase):
    CONFIG = ('(endpoint "ep-9" (transport tcp) (port 15031))'
              '(define-action "gate" (param on #t) (param level 1.5) (set! self (if on level 0)))'
              '(device "dev-10" (id (modbus 1))'
              ' (point "reg" (id (modbus (holding 0))) readable (static 0) (on-read (gate)))'
              ' (point "bit" (id (modbus (coil 4))) readable writable (static #f) (on-write (set! self #f))))')

    def load(self, ctx, tmp):
        path = Path(tmp) / "actions.scm"
        path.write_text(self.CONFIG)
        ctx.load_config(path)
        return ctx.find_device(1)

    def test_actions_listing_and_param_roundtrip(self):
        with elk.Context() as ctx, tempfile.TemporaryDirectory() as tmp:
            dev = self.load(ctx, tmp)
            actions = dev.actions()
            self.assertEqual([(a.space, a.address, a.event, a.name) for a in actions],
                             [(elk.Space.COIL, 4, "write", ""), (elk.Space.HOLDING, 0, "read", "gate")])
            self.assertEqual(actions[0].params, {})
            self.assertEqual(actions[1].params, {"on": True, "level": 1.5})
            dev.set_action_param("holding", 0, "read", "level", 7)
            self.assertEqual(dev.get_action_param("holding", 0, "read", "level"), 7.0)
            dev.set_action_param(elk.Space.HOLDING, 0, "read", "on", False)
            self.assertIs(dev.get_action_param("holding", 0, "read", "on"), False)
            dev.set_action_param("holding", 0, "read", "on", 1)
            self.assertEqual(dev.actions()[1].params, {"on": True, "level": 7.0})

    def test_param_errors(self):
        with elk.Context() as ctx, tempfile.TemporaryDirectory() as tmp:
            dev = self.load(ctx, tmp)
            for args, text in ((("holding", 0, "read", "nope", 1), "no parameter 'nope'"),
                               (("holding", 0, "write", "on", 1), "no parameter 'on'"),
                               (("holding", 0, "read", "on", 2), "takes 0 or 1"),
                               (("holding", 0, "read", "level", float("nan")), "finite")):
                with self.assertRaisesRegex(ElkError, text) as caught:
                    dev.set_action_param(*args)
                self.assertEqual(caught.exception.status, elk.Status.INVALID)
            with self.assertRaises(ElkError):
                dev.set_action_param("holding", 0, "later", "on", 1)
            with self.assertRaisesRegex(ElkError, "no parameter"):
                dev.get_action_param("holding", 9, "read", "on")

    def test_http_actions(self):
        import urllib.request
        with elk.serve(config_text=self.CONFIG, port=0, http_address="127.0.0.1",
                          http_port=0, http_control=True) as srv:
            base = f"http://127.0.0.1:{srv.endpoint.http_port}/api/devices/1/actions"
            req = urllib.request.Request(base + "/holding/0/read", method="PUT",
                                         data=b'{"name":"level","value":3}',
                                         headers={"Content-Type": "application/json"})
            urllib.request.urlopen(req, timeout=5).close()
            self.assertEqual(srv.device(1).get_action_param("holding", 0, "read", "level"), 3.0)
            with urllib.request.urlopen(base, timeout=5) as r:
                listing = json.load(r)
            self.assertIsNone(listing["next"])
            self.assertEqual(listing["actions"][1]["params"][1], {"name": "level", "type": "number", "value": 3})


class ControlApiTest(unittest.TestCase):
    def test_http_control(self):
        import urllib.request
        with elk.serve(config_text=SERVED_DEVICES, port=0, http_address="127.0.0.1",
                          http_port=0, http_control=True) as srv:
            base = f"http://127.0.0.1:{srv.endpoint.http_port}/api/devices"
            with urllib.request.urlopen(base, timeout=5) as r:
                devices = json.load(r)
            self.assertEqual(devices[0]["unit"], 7)
            self.assertEqual(devices[0]["name"], "cfg")
            srv.device(7).set_value("holding", 0, 55)
            with urllib.request.urlopen(base + "/7/holding/0", timeout=5) as r:
                self.assertEqual(json.load(r), {"values": [55]})


    def test_http_ui(self):
        import urllib.error
        import urllib.request
        with elk.serve(config_text=SERVED_DEVICES, port=0, http_address="127.0.0.1",
                          http_port=0, http_ui=True,
                          http_allowed_hosts=["sim.lab", "elk"]) as srv:
            base = f"http://127.0.0.1:{srv.endpoint.http_port}"
            with urllib.request.urlopen(base + "/", timeout=5) as r:
                page = r.read().decode()
                self.assertTrue(r.headers["Content-Type"].startswith("text/html"))
                self.assertIn("frame-ancestors 'none'", r.headers["Content-Security-Policy"])
            self.assertTrue(page.startswith("<!doctype html>"))
            # http_ui implies the control API it uses.
            with urllib.request.urlopen(base + "/api/devices", timeout=5) as r:
                self.assertEqual(json.load(r)[0]["unit"], 7)
            for host, ok in (("sim.lab", True), ("ELK:80", True), ("evil.example", False)):
                req = urllib.request.Request(base + "/api/devices", headers={"Host": host})
                if ok:
                    urllib.request.urlopen(req, timeout=5).close()
                else:
                    with self.assertRaises(urllib.error.HTTPError) as cm:
                        urllib.request.urlopen(req, timeout=5)
                    self.assertEqual(cm.exception.code, 403)
        with self.assertRaisesRegex(ElkError, "allowed hosts"):
            with elk.serve(config_text=SERVED_DEVICES, port=0, http_address="127.0.0.1",
                              http_port=0, http_allowed_hosts="a b"):
                pass


class ServeHelperTest(unittest.TestCase):
    def test_point_notes(self):
        with elk.Context() as ctx:
            dev = ctx.add_device(1)
            dev.add_point("holding", 0, "u16", 5, note="Setpoint")
            dev.add_point("holding", 1, "u16", 6)
            self.assertEqual([p.note for p in dev.points()], ["Setpoint", ""])
            with self.assertRaisesRegex(ElkError, "note"):
                dev.add_point("holding", 2, "u16", 6, note="x" * 128)

    def test_units(self):
        with elk.Context() as ctx:
            dev = ctx.add_device(1)
            dev.add_point("holding", 0, "f32", 1.5, unit="m3/h")
            dev.add_point("holding", 2, "u16", 6)
            self.assertEqual([p.unit for p in dev.points()], ["m3/h", ""])
            with self.assertRaisesRegex(ElkError, "numeric"):
                dev.add_point("coil", 0, "bool", False, unit="bar")
            with self.assertRaisesRegex(ElkError, "15 bytes"):
                dev.add_point("holding", 5, "u16", 1, unit="x" * 16)

    def test_ranges(self):
        with elk.Context() as ctx:
            dev = ctx.add_device(1)
            dev.add_point("holding", 0, "u16", 37, range=(10, 90))
            dev.add_point("holding", 1, "u16", 6)
            dev.add_point("holding", 2, "f32", 2.25, range=(-1.5, 8.5))
            dev.add_point("holding", 4, "s16", ramp={"from": -5, "to": 5, "step": 1}, range=(-10, 10))
            self.assertEqual([p.range for p in dev.points()], [(10, 90), None, (-1.5, 8.5), (-10, 10)])
            self.assertEqual([p.type for p in dev.points()],
                             [elk.ValueType.U16, elk.ValueType.U16, elk.ValueType.F32, elk.ValueType.S16])
            self.assertEqual(dev.get_value("holding", 0), 37)
            with self.assertRaisesRegex(ElkError, "outside"):
                dev.set_value("holding", 0, 95)
            dev.set_value("holding", 0, 90)
            self.assertEqual(dev.get_value("holding", 0), 90)
            with self.assertRaisesRegex(ElkError, "start value is outside"):
                dev.add_point("holding", 8, "u16", 95, range=(10, 90))
            with self.assertRaisesRegex(ElkError, "min <= max"):
                dev.add_point("holding", 8, "u16", 5, range=(10, 3))
            with self.assertRaisesRegex(ElkError, "numeric"):
                dev.add_point("coil", 0, "bool", False, range=(0, 1))
            with self.assertRaisesRegex(ElkError, "range is"):
                dev.add_point("holding", 8, "u16", 5, range=10)

    def test_read_only_points(self):
        with elk.Context() as ctx:
            dev = ctx.add_device(1)
            dev.add_point("holding", 0, "u16", 5, read_only=True)
            dev.add_point("holding", 1, "u16", 6)
            dev.add_point("coil", 0, "bool", 1, read_only=True)
            dev.add_endpoint("ep")
            with self.assertRaisesRegex(ElkError, "read-only"):
                dev.add_point("input", 0, "u16", 1, read_only=True)
            dev.write("holding", 0, 9)  # the host may write read-only points
            dev.set_value("holding", 0, 10)
            self.assertEqual(dev.read("holding", 0, 1), [10])
            options = elk.EndpointOptions(transport="tcp", port=0, id="ep")
            with ctx.serve(options).start() as endpoint:
                with socket.create_connection(("127.0.0.1", endpoint.port), timeout=2) as sock:
                    def write(fc, *words):
                        sock.sendall(struct.pack(">HHHBB%dH" % len(words), 1, 0, 2 + 2 * len(words), 1, fc, *words))
                        reply = sock.recv(256)
                        return reply[8] if reply[7] & 0x80 else None

                    self.assertEqual(write(6, 0, 1), 2)
                    self.assertEqual(write(6, 1, 77), None)
                    self.assertEqual(write(5, 0, 0), 2)
                    self.assertEqual(mbap_read(sock, 1, 0, 2), [10, 77])
                self.assertEqual(dev.read("coil", 0, 1), [1])

    def test_serve_config_text(self):
        with elk.serve(config_text=SERVED_DEVICES, port=0) as srv:
            self.assertGreater(srv.port, 0)
            with socket.create_connection(("127.0.0.1", srv.port), timeout=2) as sock:
                self.assertEqual(mbap_read(sock, 7, 0), [42])
                srv.device(7).set_value("holding", 0, 43)
                self.assertEqual(mbap_read(sock, 7, 0), [43])
            thread = srv.endpoint._thread
            with self.assertRaises(ElkError):
                srv.device(99)
        self.assertFalse(thread.is_alive())
        self.assertTrue(srv.context.closed)

    def test_serve_config_file_udp(self):
        with tempfile.TemporaryDirectory() as tmp:	# not NamedTemporaryFile: Windows cannot reopen an open one
            path = os.path.join(tmp, "devices.scm")
            with open(path, "w") as f:
                f.write(SERVED_DEVICES)
            with elk.serve(config=path, transport="udp", port=0) as srv:
                self.assertTrue(elk.probe(EndpointOptions(transport="udp", port=srv.port), 7))

    def test_serve_uses_config_endpoint_section(self):
        port = free_port(socket.SOCK_DGRAM)
        text = "(endpoint \"ep-11\" (transport udp) (port %d))\n" % port + DEVICES
        with elk.serve(config_text=text) as srv:
            self.assertEqual(srv.port, port)
            self.assertTrue(elk.probe(EndpointOptions(transport="udp", port=port), 7))
        with elk.serve(config_text=text, port=0) as srv:
            self.assertNotEqual(srv.port, port)
            self.assertGreater(srv.port, 0)
            self.assertTrue(elk.probe(EndpointOptions(transport="udp", port=srv.port), 7))
        with elk.serve(config_text=text, transport="tcp", port=0) as srv:  # override wins
            with socket.create_connection(("127.0.0.1", srv.port), timeout=2) as sock:
                self.assertEqual(mbap_read(sock, 7, 0), [42])

    def test_serve_config_without_endpoint(self):
        # The binary only simulates such a config; the helper gives it an endpoint that serves every device.
        two = DEVICES + '(device "other" (id (modbus 8)) (point "q" (id (modbus (holding 0))) readable (static 5)))'
        with elk.serve(config_text=two, port=0) as srv:
            self.assertEqual(srv.context.running_endpoints[0].id, "default")
            with socket.create_connection(("127.0.0.1", srv.port), timeout=2) as sock:
                self.assertEqual(mbap_read(sock, 7, 0), [42])
                self.assertEqual(mbap_read(sock, 8, 0), [5])
        with elk.serve(config_text=DEVICES, port=0, id="mine") as srv:
            self.assertEqual(srv.context.running_endpoints[0].id, "mine")
            with socket.create_connection(("127.0.0.1", srv.port), timeout=2) as sock:
                self.assertEqual(mbap_read(sock, 7, 0), [42])

    def test_serve_errors(self):
        with self.assertRaisesRegex(ElkError, "config or config_text"):
            with elk.serve(id="ep"):  # no devices
                pass
        same_unit = DEVICES + '(device "twin" (id (modbus 7)) (point "q" (id (modbus (holding 0))) readable (static 5)))'
        with self.assertRaisesRegex(ElkError, "unit id 7"):
            with elk.serve(config_text=same_unit, port=0):
                pass
        with self.assertRaises(ElkError):
            with elk.serve(config_text="(device", ):
                pass


class AccessHookTest(unittest.TestCase):
    def raw_write(self, sock, unit, address, value):
        """FC 06; returns the echoed value or ("exception", code)."""
        sock.sendall(struct.pack(">HHHBBHH", 2, 0, 6, unit, 6, address, value))
        reply = sock.recv(256)
        if reply[7] & 0x80:
            return ("exception", reply[8])
        return struct.unpack(">H", reply[10:12])[0]

    def raw_write_multiple(self, sock, unit, address, values):
        """FC 16; returns (address, quantity) or ("exception", code)."""
        pdu = struct.pack(">BHHB", 16, address, len(values), 2 * len(values))
        pdu += struct.pack(">%dH" % len(values), *values)
        sock.sendall(struct.pack(">HHHB", 2, 0, len(pdu) + 1, unit) + pdu)
        reply = sock.recv(256)
        if reply[7] & 0x80:
            return ("exception", reply[8])
        return struct.unpack(">HH", reply[8:12])

    def test_hook_refreshes_values_and_calls_back_into_the_device(self):
        seen = []
        with elk.Context() as ctx:
            dev = ctx.add_device(1)
            dev.add_point("holding", 0, "u16", 1)
            dev.add_point("holding", 1, "u16", 2)
            dev.add_endpoint("ep")

            def hook(access):
                seen.append(access)
                if access.kind == elk.AccessKind.READ:
                    dev.set_value("holding", 0, 500 + len(seen))  # reentrant: the lock is an RLock
                    dev.get_value("holding", 1)

            dev.set_access_hook(hook)
            with ctx.serve(port=0, id="ep").start() as endpoint:
                port = endpoint.port
                with socket.create_connection(("127.0.0.1", port), timeout=2) as sock:
                    self.assertEqual(mbap_read(sock, 1, 0, 2), [501, 2])
                    self.assertEqual(mbap_read(sock, 1, 0), [502])
                    self.assertEqual(seen[0].kind, elk.AccessKind.READ)
                    self.assertEqual(
                        (seen[0].space, seen[0].address, seen[0].count, seen[0].values, seen[0].function_code),
                        (elk.Space.HOLDING, 0, 2, None, 3))
                    self.assertEqual(self.raw_write(sock, 1, 1, 77), 77)
                    self.assertEqual(seen[-1].kind, elk.AccessKind.WRITE)
                    self.assertEqual((seen[-1].values, seen[-1].function_code), ([77], 6))
                    dev.set_access_hook(None)
                    n = len(seen)
                    self.assertEqual(mbap_read(sock, 1, 0), [502])
                    self.assertEqual(len(seen), n)

    def test_written_hook_after_client_writes_only(self):
        seen = []
        with elk.Context() as ctx:
            dev = ctx.add_device(1)
            dev.add_point("holding", 0, "u16", 1)
            dev.add_point("holding", 1, "u16", 0)
            dev.add_endpoint("ep")
            mode = {"v": "ok"}

            def written(access):
                seen.append((access.kind, access.function_code, access.address, access.values))
                if mode["v"] == "raise":
                    raise RuntimeError("boom")
                dev.set_value("holding", 1, access.values[0] + 1)  # reentrant host write, no recursion

            def veto(access):
                return 6 if access.kind == elk.AccessKind.WRITE and access.values[0] == 99 else None

            dev.set_written_hook(written)
            dev.set_access_hook(veto)
            with ctx.serve(port=0, id="ep").start() as endpoint:
                port = endpoint.port
                with socket.create_connection(("127.0.0.1", port), timeout=2) as sock:
                    self.assertEqual(self.raw_write(sock, 1, 0, 7), 7)
                    self.assertEqual(seen, [(elk.AccessKind.WRITE, 6, 0, [7])])
                    self.assertEqual(dev.get_value("holding", 1), 8)
                    self.assertEqual(self.raw_write(sock, 1, 0, 99), ("exception", 6))
                    self.assertEqual(len(seen), 1)
                    dev.write("holding", 0, [5])  # host write: not reported
                    self.assertEqual(len(seen), 1)
                    mode["v"] = "raise"
                    self.assertEqual(self.raw_write(sock, 1, 0, 3), 3)  # raising hook: write stays
                    self.assertEqual(len(seen), 2)
                    dev.set_written_hook(None)
                    self.assertEqual(self.raw_write(sock, 1, 0, 4), 4)
                    self.assertEqual(len(seen), 2)

    def test_raising_hook_prints_and_the_request_succeeds(self):
        with elk.Context() as ctx:
            dev = ctx.add_device(1)

            def boom(access):
                raise RuntimeError("boom")

            dev.add_point("holding", 0, "u16", 1, on_read=boom, on_write=boom)
            dev.add_endpoint("ep")
            with ctx.serve(port=0, id="ep").start() as endpoint:
                port = endpoint.port
                with socket.create_connection(("127.0.0.1", port), timeout=2) as sock:
                    err = io.StringIO()
                    with contextlib.redirect_stderr(err):
                        self.assertEqual(mbap_read(sock, 1, 0), [1])
                        self.assertEqual(self.raw_write(sock, 1, 0, 9), 9)
                    self.assertIn("RuntimeError: boom", err.getvalue())
                    self.assertEqual(dev.read("holding", 0), [9])  # the write stays applied

    def test_config_action_and_callback_run_in_order(self):
        config = ('(endpoint "ep-9" (transport tcp) (port 15031))'
                  '(device "dev-10" (id (modbus 1))'
                  '  (point "counter" (id (modbus (holding 0))) readable (static 0) (on-read (set! self (+ self 100)))))')
        with elk.serve(config_text=config, port=0) as srv:
            dev = srv.device(1)
            seen = []

            def hook(access):
                # Runs before the point's (on-read ...) action: the value is not updated yet.
                seen.append(dev.get_value("holding", 0))

            from elk import _lib
            fn = dev._point_callback(hook)  # attach to the config-defined point through the C API
            self.assertEqual(_lib.lib.elk_point_on_read(dev._live(), int(elk.Space.HOLDING), 0, fn, None), 0)
            with socket.create_connection(("127.0.0.1", srv.port), timeout=2) as sock:
                self.assertEqual(mbap_read(sock, 1, 0), [100])
                self.assertEqual(mbap_read(sock, 1, 0), [200])
            self.assertEqual(seen, [0, 100])  # callback first, then the action

    def test_point_callbacks_attach_to_a_config_device(self):
        config = ('(endpoint "ep-9" (transport tcp) (port 15031))'
                  '(device "dev-11" (id (modbus 1))'
                  '  (point "h0" (id (modbus (holding 0))) readable writable (static 1))'
                  '  (point "i10" (id (modbus (input 10))) readable (static 5)))')
        with elk.serve(config_text=config, port=0) as srv:
            dev = srv.device(1)
            seen = []
            # The point comes from the config file; the callback is attached afterwards.
            dev.point_on_read("input", 10, lambda access: seen.append(("read", dev.get_value("input", 10))))
            dev.point_on_write("holding", 0, lambda access: seen.append(("write", dev.read("holding", 0))))
            with socket.create_connection(("127.0.0.1", srv.port), timeout=2) as sock:
                self.assertEqual(mbap_read(sock, 1, 10, fc=4), [5])
                self.assertEqual(self.raw_write(sock, 1, 0, 7), 7)
            self.assertEqual(seen, [("read", 5.0), ("write", [7])])

    def test_point_callback_replace_and_clear(self):
        with elk.Context() as ctx:
            dev = ctx.add_device(1)
            dev.add_point("holding", 0, "u16", 1)
            dev.add_endpoint("ep")
            seen = []
            dev.point_on_write("holding", 0, lambda access: seen.append("first"))
            dev.point_on_write("holding", 0, lambda access: seen.append("second"))  # replaces
            with ctx.serve(port=0, id="ep").start() as endpoint:
                with socket.create_connection(("127.0.0.1", endpoint.port), timeout=2) as sock:
                    self.assertEqual(self.raw_write(sock, 1, 0, 2), 2)
                    self.assertEqual(seen, ["second"])
                    seen.clear()
                    dev.point_on_write("holding", 0, None)  # clears
                    self.assertEqual(self.raw_write(sock, 1, 0, 3), 3)
                    self.assertEqual(seen, [])

    def test_point_callback_replace_and_clear_release_the_old_callbacks(self):
        with elk.Context() as ctx:
            dev = ctx.add_device(1)
            dev.add_point("holding", 0, "u16", 1)
            for _ in range(100):
                dev.point_on_read("holding", 0, lambda access: None)
                dev.point_on_read("holding", 0, lambda access: None)  # replaces
                dev.point_on_write("holding", 0, lambda access: None)
                dev.point_on_read("holding", 0, None)
                dev.point_on_write("holding", 0, None)
            self.assertEqual(len(dev._point_cb_refs), 0)
            dev.point_on_read("holding", 0, lambda access: None)
            self.assertEqual(len(dev._point_cb_refs), 1)

    def test_unmapped_points_are_reached_by_name(self):
        with elk.Context() as ctx:
            dev = ctx.add_device(1)
            dev.add_point("scratch", type="f32", value=1.5)
            dev.add_point("mapped", modbus=("holding", 4), value=9)
            self.assertEqual(dev.get_point_value("scratch"), 1.5)
            dev.set_point_value("scratch", -7.25)
            self.assertEqual(dev.get_point_value("scratch"), -7.25)
            dev.set_point_value("mapped", 12)
            self.assertEqual(dev.get_value("holding", 4), 12)
            with self.assertRaises(ElkError):
                dev.get_point_value("nosuch")
            with self.assertRaises(ElkError):  # no client can reach an unmapped point
                dev.add_point("hooked", on_read=lambda access: None)

    def test_point_callback_errors(self):
        with elk.Context() as ctx:
            dev = ctx.add_device(1)
            dev.add_point("holding", 0, "u16", 1)
            with self.assertRaises(ElkError):  # no point starts there
                dev.point_on_read("holding", 5, lambda access: None)
            with self.assertRaises(ElkError):
                dev.point_on_write("holding", 0, "not callable")

    def test_range_access_calls_each_point_once_in_address_order(self):
        seen = []
        with elk.Context() as ctx:
            dev = ctx.add_device(1)

            def cb(name):
                return lambda access: seen.append((name, "read" if access.kind == elk.AccessKind.READ
                                                   else "write"))

            dev.add_point("holding", 0, "u16", 1, on_read=cb("0"), on_write=cb("0"))
            dev.add_point("holding", 1, "u32", 0x00020003, on_read=cb("1"), on_write=cb("1"))
            dev.add_point("holding", 3, "u16", 4, on_read=cb("3"), on_write=cb("3"))
            dev.add_point("holding", 4, "u16", 5)  # no callback
            dev.add_endpoint("ep")
            with ctx.serve(port=0, id="ep").start() as endpoint:
                port = endpoint.port
                with socket.create_connection(("127.0.0.1", port), timeout=2) as sock:
                    self.assertEqual(mbap_read(sock, 1, 0, 5), [1, 2, 3, 4, 5])
                    self.assertEqual(seen, [("0", "read"), ("1", "read"), ("3", "read")])
                    seen.clear()
                    self.assertEqual(self.raw_write_multiple(sock, 1, 0, [7, 8, 9, 10, 11]), (0, 5))
                    self.assertEqual(seen, [("0", "write"), ("1", "write"), ("3", "write")])


    def test_frame_hook_sees_rewrites_and_drops_frames(self):
        seen = []
        rule = {"rx": None, "tx": None}
        with elk.Context() as ctx:
            dev = ctx.add_device(1)
            dev.add_point("holding", 0, "u16", 0x1111)
            dev.add_point("holding", 1, "u16", 0x2222)
            dev.add_endpoint("ep")

            def hook(frame):
                seen.append(frame)
                action = rule["rx" if frame.direction == elk.FrameDirection.RECEIVED else "tx"]
                return action(frame) if action else None

            with ctx.serve(port=0, id="ep") as endpoint:
                port = endpoint.port
                endpoint.start()
                endpoint.set_frame_hook(hook)
                with socket.create_connection(("127.0.0.1", port), timeout=0.5) as sock:
                    self.assertEqual(mbap_read(sock, 1, 0), [0x1111])
                    rx, tx = seen
                    self.assertEqual((rx.direction, tx.direction), (elk.FrameDirection.RECEIVED,
                                                                    elk.FrameDirection.SENT))
                    self.assertEqual((rx.transport, rx.capacity), (elk.Transport.TCP, 260))
                    self.assertTrue(rx.peer.startswith("127.0.0.1:"))
                    self.assertEqual(rx.data[7:], bytes([3, 0, 0, 0, 1]))
                    self.assertEqual(tx.data[7:], bytes([3, 2, 0x11, 0x11]))

                    rule["rx"] = lambda f: f.data[:9] + b"\x01" + f.data[10:]  # read address 1 instead
                    self.assertEqual(mbap_read(sock, 1, 0), [0x2222])
                    rule["rx"] = None
                    rule["tx"] = lambda f: f.data[:-1] + b"\x99"
                    self.assertEqual(mbap_read(sock, 1, 0), [0x1199])

                    # b"" drops, so does a replacement longer than the capacity; the connection survives.
                    for kind, action in (("rx", lambda f: b""), ("tx", lambda f: b""),
                                         ("rx", lambda f: bytes(f.capacity + 1)),
                                         ("tx", lambda f: bytes(f.capacity + 1))):
                        rule["rx"] = rule["tx"] = None
                        rule[kind] = action
                        with self.assertRaises(socket.timeout):
                            mbap_read(sock, 1, 0)
                    rule["rx"] = rule["tx"] = None

                    # A raising hook lets the frame through.
                    def boom(frame):
                        raise RuntimeError("boom")

                    rule["rx"] = boom
                    with contextlib.redirect_stderr(io.StringIO()):
                        self.assertEqual(mbap_read(sock, 1, 0), [0x1111])
                    rule["rx"] = None

                    endpoint.set_frame_hook(None)
                    n = len(seen)
                    self.assertEqual(mbap_read(sock, 1, 0), [0x1111])
                    self.assertEqual(len(seen), n)

    def test_connection_hook_reports_open_and_close(self):
        seen = []
        with elk.Context() as ctx:
            dev = ctx.add_device(1)
            dev.add_point("holding", 0, "u16", 0x1111)
            dev.add_endpoint("ep")
            with ctx.serve(port=0, id="ep") as endpoint:
                port = endpoint.port
                endpoint.start()
                endpoint.set_connection_hook(seen.append)
                with socket.create_connection(("127.0.0.1", port), timeout=0.5) as sock:
                    self.assertEqual(mbap_read(sock, 1, 0), [0x1111])
                    local = sock.getsockname()
                deadline = time.time() + 2
                while len(seen) < 2 and time.time() < deadline:
                    time.sleep(0.01)
                opened, closed = seen
                self.assertTrue(opened.connected)
                self.assertEqual((opened.transport, opened.reason), (elk.Transport.TCP, elk.CloseReason.NONE))
                self.assertEqual(opened.peer, f"127.0.0.1:{local[1]}")
                self.assertFalse(closed.connected)
                self.assertEqual((closed.id, closed.peer), (opened.id, opened.peer))
                self.assertEqual(closed.reason, elk.CloseReason.PEER)

                # A client still connected when the endpoint is closed gets a ENDPOINT_STOP close.
                with socket.create_connection(("127.0.0.1", port), timeout=0.5):
                    deadline = time.time() + 2
                    while len(seen) < 3 and time.time() < deadline:
                        time.sleep(0.01)
                    self.assertEqual(len(seen), 3)
                    self.assertNotEqual(seen[2].id, opened.id)
                    endpoint.close()
                self.assertEqual(len(seen), 4)
                self.assertEqual((seen[3].id, seen[3].reason), (seen[2].id, elk.CloseReason.ENDPOINT_STOP))

    def test_connection_hook_exception_is_printed(self):
        with elk.Context() as ctx:
            ctx.add_device(1).add_endpoint("ep")
            with ctx.serve(port=0, id="ep") as endpoint:
                port = endpoint.port
                endpoint.start()

                def boom(_event):
                    raise RuntimeError("boom")

                endpoint.set_connection_hook(boom)
                err = io.StringIO()
                with contextlib.redirect_stderr(err):
                    with socket.create_connection(("127.0.0.1", port), timeout=0.5):
                        deadline = time.time() + 2
                        while "boom" not in err.getvalue() and time.time() < deadline:
                            time.sleep(0.01)
                self.assertIn("RuntimeError: boom", err.getvalue())
                endpoint.set_connection_hook(None)

    def test_hook_veto_and_raising_hook(self):
        with elk.Context() as ctx:
            dev = ctx.add_device(1)
            dev.add_point("holding", 0, "u16", 1)
            dev.add_endpoint("ep")
            mode = {"v": "veto"}

            def hook(access):
                if mode["v"] == "raise":
                    raise RuntimeError("boom")
                return 6 if access.kind == elk.AccessKind.WRITE else None

            dev.set_access_hook(hook)
            with ctx.serve(port=0, id="ep").start() as endpoint:
                port = endpoint.port
                with socket.create_connection(("127.0.0.1", port), timeout=2) as sock:
                    self.assertEqual(self.raw_write(sock, 1, 0, 9), ("exception", 6))
                    self.assertEqual(dev.read("holding", 0), [1])
                    mode["v"] = "raise"
                    with contextlib.redirect_stderr(io.StringIO()):
                        self.assertEqual(mbap_read(sock, 1, 0), ("exception", 4))
                        self.assertEqual(self.raw_write(sock, 1, 0, 9), ("exception", 4))
                    self.assertEqual(dev.read("holding", 0), [1])


def mbap_pdu(sock, unit, pdu):
    """Sends one PDU over MBAP and returns the response PDU."""
    sock.sendall(struct.pack(">HHHB", 1, 0, len(pdu) + 1, unit) + pdu)
    reply = b""
    while len(reply) < 8:
        chunk = sock.recv(512)
        if not chunk:
            raise EOFError("connection closed")
        reply += chunk
    length = struct.unpack(">H", reply[4:6])[0]
    while len(reply) < 6 + length:
        reply += sock.recv(512)
    return reply[7:6 + length]


class FunctionTest(unittest.TestCase):
    def test_reply_exception_silence_and_errors(self):
        with elk.Context() as ctx:
            dev = ctx.add_device(1)
            dev.add_point("holding", 0, "u16", value=7)

            def status(call):
                request = call.modbus.data
                self.assertEqual((call.kind, call.function, call.modbus.function_code),
                                 (elk.CallKind.MODBUS, "status", 0x41))
                if request == b"\x00":
                    return None
                if request == b"\x01":
                    return 6
                if request == b"\x02":
                    raise RuntimeError("boom")
                if request == b"\x03":
                    return b"x" * 253
                return bytes(reversed(request)) + bytes([int(dev.get_value("holding", 0))])  # reentrant

            dev.add_function("status", status, modbus=0x41)
            self.assertEqual(dev.info().functions, [elk.FunctionInfo("status", 0x41)])
            with self.assertRaises(elk.ElkError):
                dev.add_function("other", status, modbus=0x41)  # code used
            with self.assertRaises(elk.ElkError):
                dev.add_function("status", status, modbus=0x42)  # name used
            with self.assertRaises(elk.ElkError):
                dev.add_function("builtin", status, modbus=0x03)
            with self.assertRaises(elk.ElkError):
                dev.add_function("none", status)  # needs a Modbus code
            with self.assertRaises(elk.ElkError):
                dev.add_function("Bad Name", status, modbus=0x43)
            dev.add_endpoint("ep")
            with ctx.serve(port=0, id="ep").start() as endpoint:
                port = endpoint.port
                with socket.create_connection(("127.0.0.1", port), timeout=2) as sock:
                    self.assertEqual(mbap_pdu(sock, 1, bytes([0x41, 1, 2])), bytes([0x41, 2, 1, 7]))
                    self.assertEqual(mbap_pdu(sock, 1, bytes([0x41, 1])), bytes([0xC1, 6]))
                    with contextlib.redirect_stderr(io.StringIO()):
                        self.assertEqual(mbap_pdu(sock, 1, bytes([0x41, 2])), bytes([0xC1, 4]))
                        self.assertEqual(mbap_pdu(sock, 1, bytes([0x41, 3])), bytes([0xC1, 4]))
                    sock.settimeout(0.3)
                    with self.assertRaises(socket.timeout):
                        mbap_pdu(sock, 1, bytes([0x41, 0]))   # no response


class AccessTargetsTest(unittest.TestCase):
    """The host API and the access hook for file records, FIFO queues and CANopen objects."""

    def device(self, ctx):
        dev = ctx.add_device(1)
        dev.add_file_record(1, 0, [10, 20, 30])
        dev.add_file_record(2, 5, [40])
        dev.add_fifo(0x100, [1, 2, 3])
        dev.add_canopen_object(5, 0x6041, 0, b"\x01\x02\x03\x04")
        dev.add_endpoint("ep")
        return dev

    def test_host_functions(self):
        with elk.Context() as ctx:
            dev = self.device(ctx)
            self.assertEqual(dev.read_file_records(1, 1, 2), [20, 30])
            dev.write_file_records(1, 0, [7, 8])
            dev.write_file_records(2, 5, 9)
            self.assertEqual(dev.read_file_records(1, 0, 3), [7, 8, 30])
            self.assertEqual(dev.read_file_records(2, 5), [9])
            with self.assertRaises(ElkError):
                dev.write_file_records(1, 2, [1, 2])  # record 3 is undefined
            self.assertEqual(dev.read_file_records(1, 2), [30])
            with self.assertRaises(ElkError):
                dev.add_file_record(1, 2, [5])  # overlaps
            dev.set_fifo(0x100, [5, 6])
            dev.set_fifo(0x100)
            with self.assertRaises(ElkError):
                dev.set_fifo(0x101, [1])
            with self.assertRaises(ElkError):
                dev.set_fifo(0x100, range(32))
            with self.assertRaises(ElkError):
                dev.add_fifo(0x100)
            dev.write_canopen(5, 0x6041, 0, b"\xAA\xBB", offset=1)
            self.assertEqual(dev.read_canopen(5, 0x6041, 0, 4), b"\x01\xAA\xBB\x04")
            with self.assertRaises(ElkError):
                dev.write_canopen(5, 0x6041, 0, b"\x00\x00", offset=3)
            with self.assertRaises(ElkError):
                dev.read_canopen(5, 0x6041, 1, 1)
            with self.assertRaises(ElkError):
                dev.add_canopen_object(5, 0x6041, 0, b"\x00")

    def serve_and_run(self, ctx, fn):
        with ctx.serve(port=0, id="ep").start() as endpoint:
            port = endpoint.port
            with socket.create_connection(("127.0.0.1", port), timeout=2) as sock:
                fn(sock)

    def test_file_record_hook(self):
        seen = []
        with elk.Context() as ctx:
            dev = self.device(ctx)

            def hook(access):
                seen.append(access)
                if access.target != elk.AccessTarget.FILE_RECORD:
                    return None
                if access.kind == elk.AccessKind.READ:
                    dev.write_file_records(access.file, access.address, 99)  # refresh
                elif access.address == 1:
                    return 6  # veto the second sub-request

            dev.set_access_hook(hook)

            def run(sock):
                read = bytes([0x14, 14, 6, 0, 1, 0, 1, 0, 1, 6, 0, 2, 0, 5, 0, 1])
                self.assertEqual(mbap_pdu(sock, 1, read),
                                 bytes([0x14, 8, 3, 6, 0, 99, 3, 6, 0, 99]))
                self.assertEqual([(a.kind, a.file, a.address, a.count, a.values) for a in seen],
                                 [(elk.AccessKind.READ, 1, 1, 1, None),
                                  (elk.AccessKind.READ, 2, 5, 1, None)])
                seen.clear()
                write = bytes([0x15, 18, 6, 0, 1, 0, 0, 0, 1, 0, 77, 6, 0, 1, 0, 1, 0, 1, 0, 88])
                self.assertEqual(mbap_pdu(sock, 1, write), bytes([0x95, 6]))
                self.assertEqual([(a.address, a.values) for a in seen], [(0, [77]), (1, [88])])
                self.assertEqual(dev.read_file_records(1, 0), [10])  # nothing written
            self.serve_and_run(ctx, run)

    def test_fifo_hook(self):
        with elk.Context() as ctx:
            dev = self.device(ctx)
            seen = []

            def hook(access):
                seen.append(access)
                if access.target == elk.AccessTarget.FIFO:
                    dev.set_fifo(access.address, [7, 8])

            dev.set_access_hook(hook)

            def run(sock):
                self.assertEqual(mbap_pdu(sock, 1, bytes([0x18, 1, 0])),
                                 bytes([0x18, 0, 6, 0, 2, 0, 7, 0, 8]))
                self.assertEqual((seen[0].target, seen[0].address, seen[0].function_code),
                                 (elk.AccessTarget.FIFO, 0x100, 0x18))
            self.serve_and_run(ctx, run)

    def test_canopen_hook(self):
        with elk.Context() as ctx:
            dev = self.device(ctx)
            seen = []
            veto = {"on": False}

            def hook(access):
                seen.append(access)
                if access.target != elk.AccessTarget.CANOPEN:
                    return None
                if access.kind == elk.AccessKind.READ:
                    dev.write_canopen(access.node, access.index, access.subindex, b"\xAB")
                elif veto["on"]:
                    return 2

            dev.set_access_hook(hook)

            def run(sock):
                read = bytes([0x2B, 0x0D, 0, 0, 5, 0x60, 0x41, 0, 0, 0, 0, 2])
                self.assertEqual(mbap_pdu(sock, 1, read), read + b"\xAB\x02")
                a = seen[0]
                self.assertEqual((a.target, a.kind, a.node, a.index, a.subindex, a.address, a.count, a.data),
                                 (elk.AccessTarget.CANOPEN, elk.AccessKind.READ, 5, 0x6041, 0, 0, 2, None))
                write = bytes([0x2B, 0x0D, 1, 0, 5, 0x60, 0x41, 0, 0, 2, 0, 2, 0x11, 0x22])
                veto["on"] = True
                self.assertEqual(mbap_pdu(sock, 1, write),
                                 bytes([0xAB, 0xFF, 0x00, 0x06, 0x0D, 0xCE, 0x20, 0x00, 0x00, 0x08]))
                self.assertEqual((seen[-1].kind, seen[-1].address, seen[-1].data),
                                 (elk.AccessKind.WRITE, 2, b"\x11\x22"))
                self.assertEqual(dev.read_canopen(5, 0x6041, 0, 4), b"\xAB\x02\x03\x04")
                veto["on"] = False
                self.assertEqual(mbap_pdu(sock, 1, write)[:2], bytes([0x2B, 0x0D]))
                self.assertEqual(dev.read_canopen(5, 0x6041, 0, 4), b"\xAB\x02\x11\x22")
            self.serve_and_run(ctx, run)

    def test_file_record_roundtrip(self):
        with elk.Context() as ctx:
            dev = self.device(ctx)

            def run(sock):
                read = bytes([0x14, 14, 6, 0, 1, 0, 1, 0, 1, 6, 0, 2, 0, 5, 0, 1])
                self.assertEqual(mbap_pdu(sock, 1, read),
                                 bytes([0x14, 8, 3, 6, 0, 20, 3, 6, 0, 40]))
                write = bytes([0x15, 18, 6, 0, 1, 0, 0, 0, 1, 0, 77, 6, 0, 1, 0, 1, 0, 1, 0, 88])
                self.assertEqual(mbap_pdu(sock, 1, write), write)  # the reply echoes the request
                self.assertEqual(dev.read_file_records(1, 0), [77])  # nothing else was written
                self.assertEqual(dev.read_file_records(1, 1), [88])
                self.assertEqual(dev.read_file_records(2, 5), [40])
            self.serve_and_run(ctx, run)

    def test_fifo_roundtrip(self):
        with elk.Context() as ctx:
            dev = self.device(ctx)

            def run(sock):
                self.assertEqual(mbap_pdu(sock, 1, bytes([0x18, 1, 0])),
                                 bytes([0x18, 0, 8, 0, 3, 0, 1, 0, 2, 0, 3]))
            self.serve_and_run(ctx, run)

    def test_canopen_roundtrip(self):
        with elk.Context() as ctx:
            dev = self.device(ctx)

            def run(sock):
                read = bytes([0x2B, 0x0D, 0, 0, 5, 0x60, 0x41, 0, 0, 0, 0, 2])
                self.assertEqual(mbap_pdu(sock, 1, read), read + b"\x01\x02")
                write = bytes([0x2B, 0x0D, 1, 0, 5, 0x60, 0x41, 0, 0, 2, 0, 2, 0x11, 0x22])
                self.assertEqual(mbap_pdu(sock, 1, write),
                                 bytes([0x2B, 0x0D, 1, 0, 5, 0x60, 0x41, 0, 0, 2, 0, 0]))
                self.assertEqual(dev.read_canopen(5, 0x6041, 0, 4), b"\x01\x02\x11\x22")
            self.serve_and_run(ctx, run)


class LockTest(unittest.TestCase):
    def test_concurrent_access_while_serving(self):
        with elk.serve(config_text=SERVED_DEVICES, port=0) as srv:
            dev = srv.device(7)
            errors = []

            def worker():
                try:
                    for i in range(200):
                        dev.set_value("holding", 0, i)
                        dev.get_value("holding", 0)
                except Exception as exc:  # pragma: no cover
                    errors.append(exc)

            threads = [threading.Thread(target=worker) for _ in range(3)]
            with socket.create_connection(("127.0.0.1", srv.port), timeout=2) as sock:
                for t in threads:
                    t.start()
                for _ in range(50):
                    self.assertEqual(len(mbap_read(sock, 7, 0)), 1)
            for t in threads:
                t.join(10)
                self.assertFalse(t.is_alive())
            self.assertEqual(errors, [])


if __name__ == "__main__":
    unittest.main()
