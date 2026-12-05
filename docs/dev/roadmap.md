# Roadmap

Implemented behaviour is documented in [Architecture](architecture.md) and the user docs; only
outstanding work is listed here. When an item is done, document it there and remove it here.

## Protocol validation and compatibility

- Conformance and interoperability runs against commercial PLC/SCADA products, following the method
  of `examples/interop/` (which already checks every FC against pymodbus). Why: supporting an FC does
  not prove interoperability.

## Adoption (gaps compared with pymodbus as a server/simulator)

- Windows (see [Windows build](architecture.md#windows-build) for what exists). Why: many PLC and SCADA engineers
  work on Windows. Remaining:
  - COM port tests: a suite with a server and a client on the two ends of a null-modem pair, run in
    CI under Wine (two bridged PTYs linked as COM ports) and natively with a com0com pair on
    `windows-latest`; there is no PTY on Windows.
  - TLS in the Windows release zip: `make dist` for `PLATFORM=win32` still requires `WITH_TLS=0`;
    shipping a static OpenSSL needs it in the SBOM (it is not a PE import) and its licence in the zip.
- Transparent gateway: a device whose tables are served by a real remote Modbus device for every
  function code, without a statement per point (remotes forward single coils and registers from
  actions and machines only). Why: pymodbus has `RemoteDeviceContext` for TCP-to-serial gateways.

## Fault injection

- Custom user-defined faults: a fault kind whose trigger and effect the user defines (for example
  "answer with stale values", "swap two registers", "reply to every third request only"), declared
  in config next to the built-in kinds of [Faults](../user/config/faults/index.md) (`delay`, `drop`,
  `exception`, `corrupt`, `disconnect`, `restart`, `sensor-disconnect`) and buildable from C and
  Python (toolbox parity: a `mogbus_fault_t` kind plus its Python counterpart). It must keep the
  fault rules: shared `fault_set_install()`/`fault_check()` path, works with `percent` and
  `schedule`, settable at runtime (C, Python, HTTP control API), never changes request processing
  and never allocates on the request path. Why: the built-in kinds cover the communication layer,
  but plant-specific misbehaviour today needs a machine or an action per point.

## Platforms and integration (gaps compared with libmodbus)

- RS-485 line control: `TIOCSRS485` and manual RTS toggling with a delay. Why: half-duplex
  adapters need it, and libmodbus has `modbus_rtu_set_serial_mode` and RTS callbacks.
- macOS and the BSDs. Why: libmodbus builds there natively. Needs a vlib arena backend check and
  `os_serial`/PTY differences.

## Website

- Line numbers in config errors. Why: the [playground](../user/playground.md) marks C and Python
  errors on their line but a config error only names the key, and `mogbus --check` has the same
  gap. The s7 reader knows the position of each form; the loader drops it.

## Long term: industrial simulation and verification framework

Next target once every item above is done. Goal: a C-native framework that simulates industrial
devices and verifies real systems (PLCs, gateways, HMIs, SCADA) against them. It does not compete on
protocol count (as ProtoForge does); it competes on the four points below, in order of priority.
Reference scenario: a system integrator has a real Siemens PLC, a simulated Modbus flow meter, a
simulated OPC UA pressure transmitter and an MQTT energy meter; one test run starts the simulated
devices, connects everything, applies a process scenario, injects a communication failure, checks
the PLC's alarm and recovery, checks that SCADA shows the right status, and writes a reproducible
report.

### Precondition: transports independent of Modbus

Today `src/net` is Modbus-specific end to end. The layer order is `server -> net -> modbus`, so
transports sit on top of the protocol instead of under it:

- Every server file is one framing times one medium (`tcp`, `rtu`, `ascii`, `rtu-tcp`, `ascii-tcp`,
  `udp`, `rtu-udp`, `ascii-udp`), and `mogbus_mode_t` enumerates that product. MBAP parsing
  (`net_mbap_respond`), the RTU framer (`rtu_framer.c`, t3.5 gaps) and ASCII scanning live inside
  the transports.
- `net_common.h` includes `modbus/mbap.h` and `modbus/ascii.h`; `pending_response_t` is sized by
  `MODBUS_ASCII_MAX_FRAME`; `net_handle_pdu()` calls the PDU dispatcher and the fault decision;
  `net_find_device()` routes by Modbus unit id.
- `net_obs` counts requests by unit and function code and knows exception codes; the HTTP control
  API addresses Modbus tables (`coil`, `holding`, ...).
- Devices store points by Modbus space and address, so a device model is a Modbus register map.

What already helps: `net_tcp_pool`, `net_udp`, `net_tls`, `net_poll()` and the `os/` layer carry no
protocol logic, and `device_tick`, behaviours, machines, actions and faults are mostly
protocol-neutral.

Steps:

1. Split `src/net` into media (TCP listener and pool, UDP, serial/PTY/fd, TLS) that move bytes and
   report peers, and protocol adapters (Modbus TCP/MBAP, RTU, ASCII) that frame bytes and call the
   device. A server becomes medium + protocol instead of one of eight modes; keep the config mode
   names as aliases.
2. Define the adapter interface: feed bytes or a datagram, get frames out, answer through the
   medium with the existing deferred-response path (`pending_response_t` sized by the adapter);
   timing rules such as the RTU inter-frame gap stay inside the adapter but are driven by the
   medium's clock and wait.
3. Move unit-id routing, FC counters and exception statistics out of `net_obs` into the Modbus
   adapter; `net_obs` keeps protocol-neutral counters (connections, frames, bytes, errors) plus a
   per-protocol section.
4. Move faults to the adapter boundary: protocol-neutral kinds (delay, drop, disconnect, corrupt
   bytes, restart) apply to any protocol; `exception` becomes a per-protocol mapping.
5. Invert the layering to `server -> protocol adapters -> net (media)` and teach
   `tools/check_deps.sh` that `src/net` must not include `modbus/`.
6. Prove it with a second protocol on the same media (for example a minimal MQTT publisher or
   OPC UA server) before going further.

### 1. Protocol-independent device models

- A device defined once as signals (typed values with units and ranges), behaviour, machines and
  faults, with no protocol addresses.
- Per-protocol mappings that expose the same signals: Modbus register map (today's points), OPC UA
  nodes, MQTT topics; one device may be served by several protocols at once, all seeing the same
  values.
- Keep toolbox parity: config, C and Python describe the same model.

### 2. Protocol and transport separation

- Each protocol declares which media it runs on (TCP, UDP, serial, TLS) and reuses the media from
  the precondition; no protocol owns sockets.
- New protocols are added as adapters without touching media, devices or the server facade.

### 3. System-level test execution (main differentiator)

- Test runs against real PLCs, gateways, HMIs and SCADA: a test file lists the simulated devices,
  the real endpoints (remotes generalised beyond Modbus), the steps and the expected results.
- Steps: start devices, wait for connections, apply a process scenario, inject a failure (fault or
  link loss), and assert on what the system under test does (writes it makes, alarms it raises,
  values it reports upstream), with timeouts.
- Reports: a deterministic, machine-readable result (JUnit XML and JSON) plus a readable summary
  with the trace of every step, the same for the same inputs.

### 4. Deterministic simulation and automation

- Simulation time under control: a virtual clock for behaviours, machines, faults and deadlines
  (the wasm runtime's stepped `os_wait` is a starting point), plus real-time mode for real devices.
- Scenarios: seeded randomness (`rng_t` already gives the same fault sequence for the same seed), replayable scenario files.
- Recording: capture every frame and value change of a run and replay it against a new build.
- CI: a headless runner with exit status and reports, documented for GitHub Actions and GitLab CI.
