"""Finds and loads libelk.so (libelk.dylib on macOS, elk.dll on Windows) and declares its C signatures."""
import ctypes
import ctypes.util
import os
import sys
from pathlib import Path

VERSION = "0.0.1"


class _FaultInfo(ctypes.Structure):
    _fields_ = [
        ("present", ctypes.c_bool),
        ("scheduled", ctypes.c_bool),
        ("percent", ctypes.c_uint32),
        ("delay_ms", ctypes.c_uint32),
        ("code", ctypes.c_uint8),
    ]


class FunctionIdsC(ctypes.Structure):
    _fields_ = [("modbus", ctypes.c_uint8)]


class _InfoFunction(ctypes.Structure):
    _fields_ = [("name", ctypes.c_char_p), ("id", FunctionIdsC)]


class DeviceInfoC(ctypes.Structure):
    _fields_ = [
        ("name", ctypes.c_char_p),
        ("unit_id", ctypes.c_uint8),
        ("any_unit", ctypes.c_bool),
        ("point_count", ctypes.c_uint32 * 4),
        ("faults", _FaultInfo * 7),
        ("function_count", ctypes.c_uint32),
        ("functions", _InfoFunction * 8),
        ("gateway", ctypes.c_char_p),
        ("gateway_unit", ctypes.c_uint8),
    ]


class _ActionParam(ctypes.Structure):
    _fields_ = [
        ("name", ctypes.c_char_p),
        ("is_bool", ctypes.c_bool),
        ("flag", ctypes.c_bool),
        ("number", ctypes.c_double),
    ]


class ActionC(ctypes.Structure):
    _fields_ = [
        ("space", ctypes.c_int),
        ("address", ctypes.c_uint32),
        ("on_write", ctypes.c_bool),
        ("name", ctypes.c_char_p),
        ("param_count", ctypes.c_uint32),
        ("params", _ActionParam * 16),
    ]


class _Ramp(ctypes.Structure):
    _fields_ = [
        ("from_", ctypes.c_double),
        ("to", ctypes.c_double),
        ("step", ctypes.c_double),
        ("every_ms", ctypes.c_uint32),
        ("mode", ctypes.c_int),
    ]


class _Sine(ctypes.Structure):
    _fields_ = [
        ("offset", ctypes.c_double),
        ("amplitude", ctypes.c_double),
        ("period_ms", ctypes.c_uint32),
        ("phase_deg", ctypes.c_double),
    ]


class _Lag(ctypes.Structure):
    _fields_ = [
        ("target_is_point", ctypes.c_bool),
        ("target", ctypes.c_double),
        ("target_space", ctypes.c_int),
        ("target_address", ctypes.c_uint32),
        ("tau_ms", ctypes.c_uint32),
        ("has_initial", ctypes.c_bool),
        ("initial", ctypes.c_double),
        ("gain", ctypes.c_double),
        ("offset", ctypes.c_double),
    ]


class _Noise(ctypes.Structure):
    _fields_ = [
        ("amplitude", ctypes.c_double),
        ("every_ms", ctypes.c_uint32),
        ("gaussian", ctypes.c_bool),
    ]


class _Degradation(ctypes.Structure):
    _fields_ = [
        ("after_ms", ctypes.c_uint32),
        ("drift_per_hour", ctypes.c_double),
        ("noise_growth_per_hour", ctypes.c_double),
        ("has_stuck", ctypes.c_bool),
        ("stuck_after_ms", ctypes.c_uint32),
        ("has_fail", ctypes.c_bool),
        ("fail_after_ms", ctypes.c_uint32),
    ]


class _FaultStep(ctypes.Structure):
    _fields_ = [("after_ms", ctypes.c_uint32), ("count", ctypes.c_uint32)]


class FaultC(ctypes.Structure):
    _fields_ = [
        ("percent", ctypes.c_uint32),
        ("delay_ms", ctypes.c_uint32),
        ("code", ctypes.c_uint8),
        ("mode", ctypes.c_int),
        ("schedule_count", ctypes.c_uint32),
        ("schedule", _FaultStep * 8),
    ]


class AccessC(ctypes.Structure):
    _fields_ = [
        ("kind", ctypes.c_int),
        ("space", ctypes.c_int),
        ("address", ctypes.c_uint32),
        ("count", ctypes.c_uint32),
        ("values", ctypes.POINTER(ctypes.c_uint16)),
        ("function_code", ctypes.c_uint8),
        ("target", ctypes.c_int),
        ("file", ctypes.c_uint16),
        ("node", ctypes.c_uint8),
        ("subindex", ctypes.c_uint8),
        ("index", ctypes.c_uint16),
        ("data", ctypes.POINTER(ctypes.c_uint8)),
        ("data_len", ctypes.c_uint32),
    ]


POINT_FN = ctypes.CFUNCTYPE(None, ctypes.c_void_p, ctypes.c_void_p, ctypes.POINTER(AccessC))


class ModbusIdC(ctypes.Structure):
    _fields_ = [("space", ctypes.c_int), ("address", ctypes.c_uint32)]


class ProtocolIdsC(ctypes.Structure):
    _fields_ = [("modbus", ModbusIdC), ("mqtt", ctypes.c_char_p)]


def _limits(ctype):
    """@brief A struct of min, max and start, the members of the `range` union of elk_point_t."""

    class Limits(ctypes.Structure):
        _fields_ = [("min", ctype), ("max", ctype), ("start", ctype)]

    return Limits


class _PointRange(ctypes.Union):
    """@brief elk_range_t, the `range` of elk_point_t: the limits and start value, by type."""

    _fields_ = [("as_u64", _limits(ctypes.c_uint64)), ("as_s64", _limits(ctypes.c_int64)),
                ("as_f64", _limits(ctypes.c_double)), ("as_u32", _limits(ctypes.c_uint32)),
                ("as_s32", _limits(ctypes.c_int32)), ("as_f32", _limits(ctypes.c_float)),
                ("as_u16", _limits(ctypes.c_uint16)), ("as_s16", _limits(ctypes.c_int16))]


class _PointValue(ctypes.Union):
    """@brief elk_scalar_t, the `value` of elk_point_t and of elk_value_t: the member that matches the type."""

    _fields_ = [("as_u64", ctypes.c_uint64), ("as_s64", ctypes.c_int64), ("as_f64", ctypes.c_double),
                ("as_u32", ctypes.c_uint32), ("as_s32", ctypes.c_int32), ("as_f32", ctypes.c_float),
                ("as_u16", ctypes.c_uint16), ("as_s16", ctypes.c_int16), ("as_bool", ctypes.c_bool)]


class PointC(ctypes.Structure):
    _fields_ = [
        ("id", ProtocolIdsC),
        ("type", ctypes.c_int),
        ("word_order", ctypes.c_int),
        ("kind", ctypes.c_int),
        ("value", _PointValue),
        ("range", _PointRange),
        ("ramp", _Ramp),
        ("byte_order", ctypes.c_int),
        ("length", ctypes.c_uint32),
        ("text", ctypes.c_char_p),
        ("read_only", ctypes.c_bool),
        ("clock_field", ctypes.c_int),
        ("clock_utc", ctypes.c_bool),
        ("note", ctypes.c_char_p),
        ("unit", ctypes.c_char_p),
        ("sine", _Sine),
        ("lag", _Lag),
        ("noise", _Noise),
        ("degradation", _Degradation),
        ("on_read", POINT_FN),
        ("on_read_user", ctypes.c_void_p),
        ("on_write", POINT_FN),
        ("on_write_user", ctypes.c_void_p),
        ("name", ctypes.c_char_p),
        ("readable", ctypes.c_bool),
    ]


RTS_FN = ctypes.CFUNCTYPE(None, ctypes.c_void_p, ctypes.c_bool)


class Rs485OptionsC(ctypes.Structure):
    _fields_ = [
        ("mode", ctypes.c_int),
        ("rts_active_low", ctypes.c_bool),
        ("rts_delay_before_us", ctypes.c_uint32),
        ("rts_delay_after_us", ctypes.c_uint32),
        ("set_rts", RTS_FN),
        ("set_rts_user", ctypes.c_void_p),
    ]


class EndpointOptionsC(ctypes.Structure):
    _fields_ = [
        ("transport", ctypes.c_int),
        ("address", ctypes.c_char_p),
        ("port", ctypes.c_uint16),
        ("path", ctypes.c_char_p),
        ("fd", ctypes.c_int),
        ("seed", ctypes.c_uint32),
        ("idle_timeout_ms", ctypes.c_uint32),
        ("frame_gap_ms", ctypes.c_uint32),
        ("baud", ctypes.c_uint32),
        ("strict_t15", ctypes.c_bool),
        ("broadcast_execute", ctypes.c_bool),
        ("data_bits", ctypes.c_uint32),
        ("parity", ctypes.c_int),
        ("stop_bits", ctypes.c_uint32),
        ("tls_enabled", ctypes.c_bool),
        ("tls_handshake_timeout_ms", ctypes.c_uint32),
        ("tls_certificate", ctypes.c_char_p),
        ("tls_private_key", ctypes.c_char_p),
        ("tls_ca_certificate", ctypes.c_char_p),
        ("tls_require_client_certificate", ctypes.c_bool),
        ("tls_min_version", ctypes.c_int),
        ("tls_ciphers_1_2", ctypes.c_char_p),
        ("tls_ciphersuites_1_3", ctypes.c_char_p),
        ("http_address", ctypes.c_char_p),
        ("http_port", ctypes.c_uint16),
        ("http_control", ctypes.c_bool),
        ("http_ui", ctypes.c_bool),
        ("http_allowed_hosts", ctypes.c_char_p),
        ("id", ctypes.c_char_p),
        ("char_timing", ctypes.c_bool),
        ("rs485", Rs485OptionsC),
        ("faults", ctypes.c_void_p),  # elk_build() only: the array of elk_fault_t pointers
    ]


class PollFdC(ctypes.Structure):
    _fields_ = [("fd", ctypes.c_uint64), ("events", ctypes.c_uint32)]


class ClientOptionsC(ctypes.Structure):
    _fields_ = [
        ("transport", ctypes.c_int),
        ("address", ctypes.c_char_p),
        ("port", ctypes.c_uint16),
        ("path", ctypes.c_char_p),
        ("baud", ctypes.c_uint32),
        ("data_bits", ctypes.c_uint32),
        ("parity", ctypes.c_int),
        ("stop_bits", ctypes.c_uint32),
        ("tls_enabled", ctypes.c_bool),
        ("timeout_ms", ctypes.c_uint32),
        ("retries", ctypes.c_uint32),
        ("byte_timeout_ms", ctypes.c_uint32),
        ("tls_ca_file", ctypes.c_char_p),
        ("tls_cert_file", ctypes.c_char_p),
        ("tls_key_file", ctypes.c_char_p),
        ("tls_server_name", ctypes.c_char_p),
        ("tls_verify", ctypes.c_bool),
        ("rs485", Rs485OptionsC),
    ]


class ValueC(ctypes.Structure):
    """@brief elk_value_t: one value of a point, tagged by `type` (an elk_value_type_t)."""

    _fields_ = [("type", ctypes.c_int), ("value", _PointValue), ("text", ctypes.c_char_p),
                ("text_size", ctypes.c_size_t)]


class RemoteInfoC(ctypes.Structure):
    _fields_ = [
        ("name", ctypes.c_char * 32),
        ("endpoint", ctypes.c_char * 96),
        ("unit_id", ctypes.c_uint8),
        ("ok", ctypes.c_bool),
        ("has_replied", ctypes.c_bool),
        ("age_ms", ctypes.c_uint64),
        ("sent", ctypes.c_uint64),
        ("replied", ctypes.c_uint64),
        ("failed", ctypes.c_uint64),
        ("dropped", ctypes.c_uint64),
        ("queued", ctypes.c_uint32),
        ("last_error", ctypes.c_char * 256),
    ]


class ClientFileRecordC(ctypes.Structure):
    _fields_ = [
        ("file", ctypes.c_uint16),
        ("record", ctypes.c_uint16),
        ("length", ctypes.c_uint16),
        ("values", ctypes.POINTER(ctypes.c_uint16)),
    ]


class RequestC(ctypes.Structure):
    _fields_ = [
        ("unit", ctypes.c_uint8),
        ("function_code", ctypes.c_uint8),
        ("data", ctypes.POINTER(ctypes.c_uint8)),
        ("data_len", ctypes.c_size_t),
        ("reply", ctypes.POINTER(ctypes.c_uint8)),
        ("reply_cap", ctypes.c_size_t),
        ("reply_len", ctypes.c_size_t),
    ]


class _FaultPointC(ctypes.Structure):
    _fields_ = [("space", ctypes.c_int), ("address", ctypes.c_uint32)]


class _FaultTargetUnionC(ctypes.Union):
    _fields_ = [("point", _FaultPointC)]


class FaultTargetC(ctypes.Structure):
    _anonymous_ = ("u",)
    _fields_ = [("kind", ctypes.c_int), ("u", _FaultTargetUnionC)]


FAULT_FN = ctypes.CFUNCTYPE(ctypes.c_int, ctypes.c_void_p, ctypes.c_void_p, ctypes.POINTER(FaultTargetC),
                            ctypes.POINTER(AccessC), ctypes.c_bool)


class CustomFaultC(ctypes.Structure):
    _fields_ = [
        ("name", ctypes.c_char * 32),
        ("percent", ctypes.c_uint32),
        ("every", ctypes.c_uint32),
        ("fire", ctypes.c_uint32),
        ("schedule_count", ctypes.c_uint32),
        ("schedule", _FaultStep * 8),
        ("fc_count", ctypes.c_uint32),
        ("fcs", ctypes.c_uint8 * 8),
        ("address_filter", ctypes.c_bool),
        ("address_first", ctypes.c_uint16),
        ("address_last", ctypes.c_uint16),
        ("target", FaultTargetC),
        ("fn", FAULT_FN),
        ("user", ctypes.c_void_p),
    ]


class FrameC(ctypes.Structure):
    _fields_ = [
        ("direction", ctypes.c_int),
        ("transport", ctypes.c_int),
        ("peer", ctypes.c_char_p),
        ("data", ctypes.POINTER(ctypes.c_uint8)),
        ("len", ctypes.c_size_t),
        ("capacity", ctypes.c_size_t),
    ]


class ConnectionC(ctypes.Structure):
    _fields_ = [
        ("connected", ctypes.c_bool),
        ("id", ctypes.c_uint64),
        ("transport", ctypes.c_int),
        ("peer", ctypes.c_char_p),
        ("reason", ctypes.c_int),
    ]


ACCESS_FN = ctypes.CFUNCTYPE(ctypes.c_uint8, ctypes.c_void_p, ctypes.c_void_p, ctypes.POINTER(AccessC))
FRAME_FN = ctypes.CFUNCTYPE(ctypes.c_size_t, ctypes.c_void_p, ctypes.c_void_p, ctypes.POINTER(FrameC))
CONNECTION_FN = ctypes.CFUNCTYPE(None, ctypes.c_void_p, ctypes.c_void_p, ctypes.POINTER(ConnectionC))
WRITTEN_FN = ctypes.CFUNCTYPE(None, ctypes.c_void_p, ctypes.c_void_p, ctypes.POINTER(AccessC))
class _ModbusCallC(ctypes.Structure):
    _fields_ = [("unit_id", ctypes.c_uint8), ("function_code", ctypes.c_uint8),
                ("data", ctypes.POINTER(ctypes.c_uint8)), ("len", ctypes.c_size_t)]


class _CallPayloadC(ctypes.Union):
    _fields_ = [("modbus", _ModbusCallC)]


class CallC(ctypes.Structure):
    _fields_ = [("kind", ctypes.c_int), ("function", ctypes.c_char_p), ("payload", _CallPayloadC)]


class ReplyC(ctypes.Structure):
    _fields_ = [("kind", ctypes.c_int), ("code", ctypes.c_uint8), ("data", ctypes.POINTER(ctypes.c_uint8)),
                ("cap", ctypes.c_size_t), ("len", ctypes.c_size_t)]


FUNCTION_FN = ctypes.CFUNCTYPE(None, ctypes.c_void_p, ctypes.c_void_p, ctypes.POINTER(CallC),
                               ctypes.POINTER(ReplyC))


class FunctionC(ctypes.Structure):
    _fields_ = [("name", ctypes.c_char_p), ("id", FunctionIdsC), ("fn", FUNCTION_FN), ("user", ctypes.c_void_p)]


class IdObjectC(ctypes.Structure):
    _fields_ = [("id", ctypes.c_uint8), ("value", ctypes.c_char_p)]


class FileRecordC(ctypes.Structure):
    _fields_ = [("file", ctypes.c_uint16), ("record", ctypes.c_uint16), ("count", ctypes.c_uint16),
                ("values", ctypes.POINTER(ctypes.c_uint16))]


class FifoC(ctypes.Structure):
    _fields_ = [("address", ctypes.c_uint16), ("count", ctypes.c_uint16),
                ("values", ctypes.POINTER(ctypes.c_uint16))]


class CanopenObjectC(ctypes.Structure):
    _fields_ = [("node", ctypes.c_uint8), ("subindex", ctypes.c_uint8), ("index", ctypes.c_uint16),
                ("length", ctypes.c_uint16), ("data", ctypes.POINTER(ctypes.c_uint8))]


class DeviceOptionsC(ctypes.Structure):
    _fields_ = [
        ("name", ctypes.c_char_p),
        ("id", ProtocolIdsC),
        ("points", ctypes.POINTER(PointC)),
        ("point_count", ctypes.c_uint32),
        ("endpoints", ctypes.POINTER(ctypes.c_char_p)),
        ("endpoint_count", ctypes.c_uint32),
        ("faults", ctypes.POINTER(ctypes.POINTER(FaultC))),
        ("any_unit", ctypes.c_bool),
        ("gateway", ctypes.c_char_p),
        ("gateway_unit", ctypes.c_uint8),
        ("functions", ctypes.POINTER(FunctionC)),
        ("function_count", ctypes.c_uint32),
        ("custom_faults", ctypes.POINTER(CustomFaultC)),
        ("custom_fault_count", ctypes.c_uint32),
        ("file_records", ctypes.POINTER(FileRecordC)),
        ("file_record_count", ctypes.c_uint32),
        ("fifos", ctypes.POINTER(FifoC)),
        ("fifo_count", ctypes.c_uint32),
        ("canopen_objects", ctypes.POINTER(CanopenObjectC)),
        ("canopen_object_count", ctypes.c_uint32),
        ("device_id_objects", ctypes.POINTER(IdObjectC)),
        ("device_id_object_count", ctypes.c_uint32),
        ("server_id_additional_data", ctypes.POINTER(ctypes.c_uint8)),
        ("server_id_additional_data_len", ctypes.c_uint32),
        ("com_event_log", ctypes.POINTER(ctypes.c_uint8)),
        ("com_event_log_count", ctypes.c_uint32),
        ("server_id", ctypes.c_uint8),
        ("has_run_indicator", ctypes.c_bool),
        ("run_indicator", ctypes.c_uint8),
        ("exception_status", ctypes.c_uint8),
        ("com_status", ctypes.c_uint16),
    ]


class RemoteOptionsC(ctypes.Structure):
    _fields_ = [("name", ctypes.c_char_p), ("options", ClientOptionsC), ("unit_id", ctypes.c_uint8)]


class OptionsC(ctypes.Structure):
    _fields_ = [
        ("devices", ctypes.POINTER(DeviceOptionsC)),
        ("device_count", ctypes.c_uint32),
        ("endpoints", ctypes.POINTER(EndpointOptionsC)),
        ("endpoint_count", ctypes.c_uint32),
        ("remotes", ctypes.POINTER(RemoteOptionsC)),
        ("remote_count", ctypes.c_uint32),
        ("tui_ms", ctypes.c_uint32),
    ]
LOG_FN = ctypes.CFUNCTYPE(None, ctypes.c_void_p, ctypes.c_int, ctypes.c_char_p)


def _candidates():
    env = os.environ.get("ELK_LIB")
    if env:
        # An explicit path never falls back silently.
        return [env], True
    here = Path(__file__).resolve().parent
    name = "elk.dll" if os.name == "nt" else "libelk.dylib" if sys.platform == "darwin" else "libelk.so"
    found = [str(here / name), str(here.parent.parent / name)]
    found.append(ctypes.util.find_library("elk"))
    return [c for c in found if c], False


def _load():
    candidates, explicit = _candidates()
    tried = []
    for cand in candidates:
        if os.sep in cand and not os.path.exists(cand):
            tried.append(f"{cand} (missing)")
            continue
        try:
            return ctypes.CDLL(cand)
        except OSError as exc:
            tried.append(f"{cand} ({exc})")
    where = "ELK_LIB" if explicit else "the package directory, the checkout root or the system"
    raise ImportError(
        "cannot load the elk library from " + where + "; tried: " + ", ".join(tried or ["nothing"]) +
        ". Build it with `make lib` and set ELK_LIB=/path/to/libelk.so (libelk.dylib on macOS, elk.dll on Windows), "
        "or run `make python` and install ./python.")


lib = _load()

_c = ctypes
_p = ctypes.POINTER
_ptr = _c.c_void_p


def _sig(name, restype, *argtypes):
    fn = getattr(lib, name)
    fn.restype = restype
    fn.argtypes = list(argtypes)


_sig("elk_version", _c.c_char_p)
_sig("elk_create", _c.c_int, _p(_ptr))
_sig("elk_destroy", None, _ptr)
_sig("elk_last_error", _c.c_char_p, _ptr)
_sig("elk_result_name", _c.c_char_p, _c.c_int)
_sig("elk_transport_name", _c.c_char_p, _c.c_int)
_sig("elk_load_config", _c.c_int, _ptr, _c.c_char_p)
_sig("elk_load_config_text", _c.c_int, _ptr, _c.c_char_p)
_sig("elk_add_device", _c.c_int, _ptr, _p(ProtocolIdsC), _c.c_char_p, _p(_ptr))
_sig("elk_remove_device", _c.c_int, _ptr)
_sig("elk_find_device", _ptr, _ptr, _c.c_uint8)
_sig("elk_device_count", _c.c_size_t, _ptr)
_sig("elk_device_at", _ptr, _ptr, _c.c_size_t)
_sig("elk_device_info", _c.c_bool, _ptr, _p(DeviceInfoC))
_sig("elk_device_point_at", _c.c_bool, _ptr, _c.c_uint32, _p(PointC))
_sig("elk_device_action_at", _c.c_bool, _ptr, _c.c_uint32, _p(ActionC))
_sig("elk_device_set_action_param", _c.c_int, _ptr, _c.c_int, _c.c_uint32, _c.c_bool, _c.c_char_p,
     _c.c_double)
_sig("elk_device_get_action_param", _c.c_int, _ptr, _c.c_int, _c.c_uint32, _c.c_bool, _c.c_char_p,
     _p(_c.c_double))
_sig("elk_device_add_point", _c.c_int, _ptr, _p(PointC))
_sig("elk_device_set_mqtt_prefix", _c.c_int, _ptr, _c.c_char_p)
_sig("elk_device_set_fault", _c.c_int, _ptr, _c.c_int, _p(FaultC))
_sig("elk_device_clear_fault", _c.c_int, _ptr, _c.c_int)
_sig("elk_endpoint_set_fault", _c.c_int, _ptr, _c.c_int, _p(FaultC))
_sig("elk_endpoint_clear_fault", _c.c_int, _ptr, _c.c_int)
_sig("elk_endpoint_fault", _c.c_bool, _ptr, _c.c_int, _p(FaultC))
_sig("elk_device_set_custom_fault", _c.c_int, _ptr, _p(CustomFaultC))
_sig("elk_device_clear_custom_fault", _c.c_int, _ptr, _c.c_char_p)
_sig("elk_device_custom_fault_count", _c.c_uint32, _ptr)
_sig("elk_device_custom_fault_at", _c.c_bool, _ptr, _c.c_uint32, _p(CustomFaultC))
_sig("elk_device_read", _c.c_int, _ptr, _c.c_int, _c.c_uint32, _c.c_uint32, _p(_c.c_uint16))
_sig("elk_device_write", _c.c_int, _ptr, _c.c_int, _c.c_uint32, _c.c_uint32, _p(_c.c_uint16))
_sig("elk_device_get_value", _c.c_int, _ptr, _c.c_int, _c.c_uint32, _p(ValueC))
_sig("elk_device_set_value", _c.c_int, _ptr, _c.c_int, _c.c_uint32, _p(ValueC))
_sig("elk_device_get_point_value", _c.c_int, _ptr, _c.c_char_p, _p(ValueC))
_sig("elk_device_set_point_value", _c.c_int, _ptr, _c.c_char_p, _p(ValueC))
_sig("elk_device_add_endpoint", _c.c_int, _ptr, _c.c_char_p)
_sig("elk_device_remove_endpoint", _c.c_int, _ptr, _c.c_char_p)
_sig("elk_device_endpoint_at", _c.c_char_p, _ptr, _c.c_size_t)
_sig("elk_endpoint_device_at", _ptr, _ptr, _c.c_size_t)
_sig("elk_device_set_any_unit", _c.c_int, _ptr, _c.c_bool)
_sig("elk_device_set_gateway", _c.c_int, _ptr, _c.c_char_p, _c.c_uint8)
_sig("elk_device_set_access_hook", _c.c_int, _ptr, ACCESS_FN, _ptr)
_sig("elk_device_set_written_hook", _c.c_int, _ptr, WRITTEN_FN, _ptr)
_sig("elk_point_on_read", _c.c_int, _ptr, _c.c_int, _c.c_uint32, POINT_FN, _ptr)
_sig("elk_point_on_write", _c.c_int, _ptr, _c.c_int, _c.c_uint32, POINT_FN, _ptr)
_sig("elk_device_add_function", _c.c_int, _ptr, _p(FunctionC))
_sig("elk_device_add_file_record", _c.c_int, _ptr, _c.c_uint16, _c.c_uint16, _c.c_uint16,
     _p(_c.c_uint16))
_sig("elk_device_read_file_records", _c.c_int, _ptr, _c.c_uint16, _c.c_uint16, _c.c_uint16,
     _p(_c.c_uint16))
_sig("elk_device_write_file_records", _c.c_int, _ptr, _c.c_uint16, _c.c_uint16, _c.c_uint16,
     _p(_c.c_uint16))
_sig("elk_device_add_fifo", _c.c_int, _ptr, _c.c_uint16, _c.c_uint16, _p(_c.c_uint16))
_sig("elk_device_set_fifo", _c.c_int, _ptr, _c.c_uint16, _c.c_uint16, _p(_c.c_uint16))
_sig("elk_device_add_canopen_object", _c.c_int, _ptr, _c.c_uint8, _c.c_uint16, _c.c_uint8,
     _c.c_uint16, _p(_c.c_uint8))
_sig("elk_device_read_canopen", _c.c_int, _ptr, _c.c_uint8, _c.c_uint16, _c.c_uint8,
     _c.c_uint16, _c.c_uint16, _p(_c.c_uint8))
_sig("elk_device_write_canopen", _c.c_int, _ptr, _c.c_uint8, _c.c_uint16, _c.c_uint8,
     _c.c_uint16, _c.c_uint16, _p(_c.c_uint8))
_sig("elk_endpoint_options_defaults", EndpointOptionsC)
_sig("elk_endpoint_create", _c.c_int, _ptr, _p(EndpointOptionsC), _p(_ptr))
_sig("elk_build", _c.c_int, _p(_ptr), _p(OptionsC))
_sig("elk_endpoint_create_from_config", _c.c_int, _ptr, _p(_ptr))
_sig("elk_config_endpoint_options", _c.c_int, _ptr, _p(EndpointOptionsC))
_sig("elk_config_endpoint_fault", _c.c_bool, _ptr, _c.c_size_t, _c.c_int, _p(FaultC))
_sig("elk_endpoint_check", _c.c_int, _ptr, _p(EndpointOptionsC))
_sig("elk_probe", _c.c_int, _p(EndpointOptionsC), _c.c_uint8, _c.c_uint32)
_sig("elk_client_options_defaults", ClientOptionsC)
_sig("elk_client_open", _c.c_int, _p(ClientOptionsC), _p(_ptr))
_sig("elk_context_add_remote", _c.c_int, _ptr, _c.c_char_p, _p(ClientOptionsC), _c.c_uint8)
_sig("elk_remove_remote", _c.c_int, _ptr, _c.c_char_p)
_sig("elk_remote_count", _c.c_size_t, _ptr)
_sig("elk_remote_info", _c.c_int, _ptr, _c.c_char_p, _p(RemoteInfoC))
_sig("elk_remote_info_at", _c.c_int, _ptr, _c.c_size_t, _p(RemoteInfoC))
_sig("elk_remote_write", _c.c_int, _ptr, _c.c_char_p, _c.c_uint8, _c.c_int, _c.c_uint32, _c.c_uint16)
_sig("elk_remote_read", _c.c_int, _ptr, _c.c_char_p, _c.c_uint8, _c.c_int, _c.c_uint32, _ptr, _c.c_int, _c.c_uint32)
_sig("elk_client_close", None, _ptr)
_sig("elk_client_last_error", _c.c_char_p, _ptr)
_sig("elk_client_last_exception", _c.c_uint8, _ptr)
_sig("elk_client_connect", _c.c_int, _ptr)
_sig("elk_client_request", _c.c_int, _ptr, _p(RequestC))
_sig("elk_client_read_coils", _c.c_int, _ptr, _c.c_uint8, _c.c_uint16, _c.c_uint16, _p(_c.c_uint8))
_sig("elk_client_read_discrete_inputs", _c.c_int, _ptr, _c.c_uint8, _c.c_uint16, _c.c_uint16,
     _p(_c.c_uint8))
_sig("elk_client_read_holding_registers", _c.c_int, _ptr, _c.c_uint8, _c.c_uint16, _c.c_uint16,
     _p(_c.c_uint16))
_sig("elk_client_read_input_registers", _c.c_int, _ptr, _c.c_uint8, _c.c_uint16, _c.c_uint16,
     _p(_c.c_uint16))
_sig("elk_client_write_coil", _c.c_int, _ptr, _c.c_uint8, _c.c_uint16, _c.c_bool)
_sig("elk_client_write_register", _c.c_int, _ptr, _c.c_uint8, _c.c_uint16, _c.c_uint16)
_sig("elk_client_write_coils", _c.c_int, _ptr, _c.c_uint8, _c.c_uint16, _c.c_uint16, _p(_c.c_uint8))
_sig("elk_client_write_registers", _c.c_int, _ptr, _c.c_uint8, _c.c_uint16, _c.c_uint16,
     _p(_c.c_uint16))
_sig("elk_client_mask_write_register", _c.c_int, _ptr, _c.c_uint8, _c.c_uint16, _c.c_uint16,
     _c.c_uint16)
_sig("elk_client_read_write_registers", _c.c_int, _ptr, _c.c_uint8, _c.c_uint16, _c.c_uint16,
     _p(_c.c_uint16), _c.c_uint16, _c.c_uint16, _p(_c.c_uint16))
_sig("elk_client_read_device_identification", _c.c_int, _ptr, _c.c_uint8, _c.c_uint8, _c.c_uint8,
     _p(_c.c_uint8), _c.c_size_t, _p(_c.c_size_t), _p(_c.c_uint8))
_sig("elk_client_read_exception_status", _c.c_int, _ptr, _c.c_uint8, _p(_c.c_uint8))
_sig("elk_client_diagnostics", _c.c_int, _ptr, _c.c_uint8, _c.c_uint16, _p(_c.c_uint8), _c.c_size_t,
     _p(_c.c_uint8), _c.c_size_t, _p(_c.c_size_t))
_sig("elk_client_get_comm_event_counter", _c.c_int, _ptr, _c.c_uint8, _p(_c.c_uint16),
     _p(_c.c_uint16))
_sig("elk_client_get_comm_event_log", _c.c_int, _ptr, _c.c_uint8, _p(_c.c_uint16), _p(_c.c_uint16),
     _p(_c.c_uint16), _p(_c.c_uint8), _c.c_size_t, _p(_c.c_size_t))
_sig("elk_client_report_server_id", _c.c_int, _ptr, _c.c_uint8, _p(_c.c_uint8), _c.c_size_t,
     _p(_c.c_size_t))
_sig("elk_client_read_file_records", _c.c_int, _ptr, _c.c_uint8, _p(ClientFileRecordC), _c.c_size_t)
_sig("elk_client_write_file_records", _c.c_int, _ptr, _c.c_uint8, _p(ClientFileRecordC), _c.c_size_t)
_sig("elk_client_read_fifo", _c.c_int, _ptr, _c.c_uint8, _c.c_uint16, _p(_c.c_uint16), _c.c_size_t,
     _p(_c.c_size_t))
_sig("elk_client_canopen_request", _c.c_int, _ptr, _c.c_uint8, _p(_c.c_uint8), _c.c_size_t,
     _p(_c.c_uint8), _c.c_size_t, _p(_c.c_size_t))
_sig("elk_decode_frame", _c.c_int, _c.c_char_p, _c.c_size_t, _c.c_int, _c.c_int, _c.c_bool, _c.c_char_p,
     _c.c_size_t, _p(_c.c_size_t))
_sig("elk_registers_to_value", _c.c_int, _p(_c.c_uint16), _c.c_int, _c.c_int, _c.c_int, _p(_c.c_double))
_sig("elk_value_to_registers", _c.c_int, _c.c_double, _c.c_int, _c.c_int, _c.c_int, _p(_c.c_uint16),
     _p(_c.c_size_t))
_sig("elk_registers_to_u64", _c.c_int, _p(_c.c_uint16), _c.c_int, _c.c_int, _p(_c.c_uint64))
_sig("elk_u64_to_registers", _c.c_int, _c.c_uint64, _c.c_int, _c.c_int, _p(_c.c_uint16))
_sig("elk_registers_to_text", _c.c_int, _p(_c.c_uint16), _c.c_size_t, _c.c_int, _c.c_char_p, _c.c_size_t)
_sig("elk_text_to_registers", _c.c_int, _c.c_char_p, _c.c_size_t, _c.c_int, _p(_c.c_uint16))
_sig("elk_rtu_timing", None, _c.c_uint32, _c.c_uint32, _p(_c.c_uint32), _p(_c.c_uint32))
_sig("elk_now_ms", _c.c_uint64)
_sig("elk_endpoint_step", _c.c_int, _ptr, _c.c_int)
_sig("elk_step", _c.c_int, _ptr, _c.c_int)
_sig("elk_set_tui", _c.c_int, _ptr, _c.c_uint32)
_sig("elk_endpoint_stop", None, _ptr)
_sig("elk_endpoint_poll_fds", _c.c_int, _ptr, _p(PollFdC), _c.c_size_t, _p(_c.c_size_t), _p(_c.c_int))
_sig("elk_poll_fds", _c.c_int, _ptr, _p(PollFdC), _c.c_size_t, _p(_c.c_size_t), _p(_c.c_int))
_sig("elk_endpoint_run", _c.c_int, _ptr)
_sig("elk_remove_endpoint", None, _ptr)
_sig("elk_endpoint_metrics", _c.c_size_t, _ptr, _c.c_char_p, _c.c_size_t)
_sig("elk_endpoint_pty_name", _c.c_char_p, _ptr)
_sig("elk_endpoint_at", _ptr, _ptr, _c.c_size_t)
_sig("elk_endpoint_options", _c.c_int, _ptr, _p(EndpointOptionsC))
_sig("elk_endpoint_set_frame_hook", _c.c_int, _ptr, FRAME_FN, _ptr)
_sig("elk_endpoint_set_connection_hook", _c.c_int, _ptr, CONNECTION_FN, _ptr)
_sig("elk_set_log_sink", None, LOG_FN, _ptr)
_sig("elk_set_log_level", None, _c.c_int)
_sig("elk_set_log_format", None, _c.c_int)

LIBRARY_VERSION = lib.elk_version().decode()
if LIBRARY_VERSION.split(".")[:2] != VERSION.split(".")[:2]:
    raise ImportError(
        f"libelk {LIBRARY_VERSION} does not match the Python package {VERSION}; "
        "use a library with the same major.minor version")
