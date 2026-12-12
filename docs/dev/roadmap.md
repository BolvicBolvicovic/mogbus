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
  - Native COM tests on `windows-latest`: install a com0com pair and run `tests/serial_pair.c` with
    `ELK_TEST_SERIAL_PAIR=COMx,COMy` (today COM ports are tested only under Wine, through a PTY pair).

## Documentation

Rework the user docs around Diátaxis and one writing voice. Why: pages currently mix modes, so a
reader who wants a working context in five minutes meets architecture, and a reader who wants an
exact signature meets a tutorial.

Four modes, never mixed on one page:

| Mode | Reader's question | Goal | Avoid |
| --- | --- | --- | --- |
| Getting started | "Does this work quickly?" | A first working result in under 5 minutes | Long architecture essays, heavy setup |
| Tutorial | "Show me how to build something." | Learn by doing one complete flow | Skipping steps, dumping API specs |
| How-to | "How do I solve this problem?" | A reliable recipe for the task | Teaching the basics again |
| Reference | "What are the exact parameters?" | Fast lookup and exact truth | Storytelling, tutorial filler |
| Explanation | "Why is it designed this way?" | A mental model | Step-by-step command checklists |

- Getting started: a minimal program that answers one Modbus request, copy-pasteable commands and
  the expected output.
- Tutorials: one small project from scratch (for example a simulated meter served over TCP and read
  with pymodbus), complete and runnable.
- How-to: one page per real task (TLS, a serial PTY, a config-driven simulation, Python asyncio,
  Docker deployment), assuming the basics.
- Reference and explanation: the generated API, config and CLI reference stays exact; the concept
  pages (architecture, transports, faults) keep the design rationale. The two stay separate.
- The home page (`README.md`, the site home in `docs/site.json`) and the Doxygen project brief must
  be realigned with what elk is aiming for: a simulation and verification framework that speaks
  several protocols, not a Modbus device emulator. Today `README.md` opens with "A Modbus device
  simulator." and the Doxygen brief repeats it, which undersells the endpoints, remotes, MQTT side
  and the library.

Writing style, on every page:

- Lead with code, then explain the two or three lines that matter.
- Second person and active verbs: "Create an endpoint", not "An endpoint should be created".
- Show the expected output after a command, and the one failure a reader is likely to hit next to
  the step that causes it.
- Paragraphs of two to four sentences; use tables, bullets and callouts so a page skims well.
- No "simply", "just" or "easily": if a step needs twenty lines, say so.
- No marketing or comparisons on technical pages.

## Long term: industrial simulation and verification framework

Next target once every item above is done. Goal: a C-native framework that simulates industrial
devices and verifies real systems (PLCs, gateways, HMIs, SCADA) against them. It does not compete on
protocol count (as ProtoForge does); it competes on the four points below. System-level test
execution is deliberately last, because it needs the deterministic time of step 3 to be usable.
Reference scenario: a system integrator has a real Siemens PLC, a simulated Modbus flow meter, a
simulated OPC UA pressure transmitter and an MQTT energy meter; one test run starts the simulated
devices, connects everything, applies a process scenario, injects a communication failure, checks
the PLC's alarm and recovery, checks that SCADA shows the right status, and writes a reproducible
report.

### 1. Protocol-independent device models

- Per-protocol mappings that expose the same signals: the Modbus register map and the MQTT topic
  mapping exist (Modbus tables and per-point `(mqtt ...)` below the device's `(id (mqtt "/prefix"))`
  prefix; a broker is a remote, and a device is published when a value changes). Still open: an
  endpoint that *serves* MQTT (subscriptions, writes from the broker side), serving one device over
  several protocols at once, and the `error` fault mapping of the MQTT side. A mapping never
  overrides the signal it exposes: its data type is checked against the point's type, it carries the
  access (`readable`, `writable`, off by default, stated explicitly) and conflicting options are an
  error, not a silent overwrite.
- Later, not before the second serving protocol is designed: OPC UA nodes as a mapping (a node id
  and browse name per point). It needs units and ranges first (an OPC UA analog item carries both)
  and a protocol that is not Modbus-shaped, so it comes after them.
- Functions: `(function "name" (id (modbus CODE)) (on (modbus "HEX") ACTION))` and `elk_device_add_function()`
  declare a device entry point once, with its address in each protocol and a selector per protocol in
  each case, and one C or Python handler dispatches on a tagged call. A case can run machine statements
  before it responds (`(on (modbus "01") (set! (coil 0) #t) (reply "69 96"))`). Only Modbus reaches a
  function today. Still open: an address and selector for each further protocol, such as an MQTT path
  below the device's prefix, once an endpoint serves it. The statements of a case are already
  protocol-independent (they belong to the case, not to its selector); the response forms
  (`reply`, `echo`, `registers`, `exception`, `no-response`) build Modbus PDUs, so a protocol with
  another reply shape, such as an MQTT payload or an OPC UA result, needs its own response form or a
  protocol-neutral one. Decide that when the second protocol is designed.
- Keep toolbox parity: config, C and Python describe the same model.

### 2. Protocol and transport separation

- Supervision: the context starts, stops, restarts and reports the health of each endpoint and
  remote on its own, so a test that pulls one link does not stop the rest. Today `elk_remove_*`
  and the endpoint restart fault exist; there is no per-object state or health call.
- Each protocol declares which media it runs on (TCP, UDP, serial, TLS) and reuses the media from
  the precondition; no protocol owns sockets.
- New protocols are added as adapters without touching media, devices or the endpoint facade.
- The client is application-protocol agnostic as well: one `elk_client_*` should read a Modbus
  register, an MQTT topic or whatever another supported protocol exposes, with the protocol taken
  from the client options instead of from the function name. Today the client is Modbus-shaped
  (`elk_client_read_holding_registers()`, `elk_client_write_coils()`, ...) with
  `elk_client_request()` as the generic escape hatch, so check whether it really is agnostic and
  settle a protocol-neutral request/response shape before freezing it.
  Review decisions: a value is one type, an `elk_value_t` (the point's `type` and `value` union,
  `elk_scalar_t`), shared by the device side and the client; a subscription is not a read, so MQTT
  gets an agnostic `elk_client_subscribe()` (every message of a topic over time) and its one-off
  read and write go through a protocol-specific call, like the per-function-code calls of Modbus.
  Open: the register codec functions (`elk_registers_to_value()`, `elk_registers_to_u64()`,
  `elk_registers_to_text()` and their inverses) still split a value three ways and should take an
  `elk_value_t`; a typed `elk_client_read()`/`elk_client_write()` over Modbus that takes an
  `elk_point_t` as its target (its `id`, `type`, orders and `length`) instead of a copy of them; the
  remotes on the same target and value; the MQTT subscribe and publish.
- Later, not designed yet: user-defined protocols (`(define-protocol "my-protocol" ...)` in
  [profiles/test.scm](https://github.com/BolvicBolvicovic/elk/blob/main/profiles/test.scm)) so a
  private protocol can be described in config; protocols land as internal adapters first, and this
  is revisited only once several of them exist.

### 3. Deterministic simulation and automation

- Simulation time under control: a virtual clock for behaviours, machines, faults and deadlines
  (the wasm runtime's stepped `os_wait` is a starting point), plus real-time mode for real devices.
- Scenarios: seeded randomness (`rng_t` already gives the same fault sequence for the same seed,
  seeded today per endpoint with `(seed ...)`), replayable scenario files, and one optional
  top-level seed for the whole run, set at the top of the config file, that every dice stream
  derives from.
- Recording: capture every frame and value change of a run and replay it against a new build.
- CI: a headless runner with exit status and reports, documented for GitHub Actions and GitLab CI.

### 4. System-level test execution (main differentiator; last item)

- Likely built on [Robot Framework](https://robotframework.org): elk ships Robot libraries for the
  simulated devices and for the real system under test, so a test file lists the simulated devices,
  the real endpoints (remotes generalised beyond Modbus), the steps and the expected results in
  Robot's keyword syntax instead of in a bespoke runner.
- It comes last because it depends on step 3: Robot's sleeps, timeouts and keyword scheduling have
  to run on simulation time, or a process scenario takes real minutes and a run stops being
  reproducible. The integration is therefore attempted only once the virtual clock covers
  behaviours, machines, faults and deadlines; until then an elk process or a Python harness driving
  the existing API is the test path.
- Steps: start devices, wait for connections, apply a process scenario, inject a failure (fault or
  link loss), and assert on what the system under test does (writes it makes, alarms it raises,
  values it reports upstream), with timeouts.
- Reports: Robot emits JUnit XML itself; add a JSON trace of every step and value change so two runs
  with the same inputs compare equal and a report is readable without the Robot log.
