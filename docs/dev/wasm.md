# WebAssembly build

`make wasm` compiles the library with Emscripten into `build/wasm/elk.mjs` + `elk.wasm` for
the browser playground. `make wasm-test` (also `make tests WHAT=wasm`, part of `WHAT=all`) runs
`tests/wasm/smoke.c` under Node. Both need `emcc` on `PATH`; without it the wasm test scope is
skipped with a message.

## What is different from the native build

Only the OS layer, as for Windows:

| File | Role in the wasm build |
|---|---|
| [`os_socket_wasm.c`](https://github.com/BolvicBolvicovic/elk/blob/main/src/os/os_socket_wasm.c) | sockets and `os_wait()` over an in-instance virtual network (IPv4 only, host names resolve to `127.0.0.1`) |
| [`os_serial_wasm.c`](https://github.com/BolvicBolvicovic/elk/blob/main/src/os/os_serial_wasm.c) | the "serial not supported" stub (no serial port, PTY or `*_fd` mode) |
| `os_*_posix.c` | time, mutex, errors and console: Emscripten provides the POSIX calls they use |

TLS is off (`net_tls_stub.c`), the config loader is on. Every `ELK_API` function of
`include/elk.h` is exported, plus the `wasm_*` functions of
[`src/wasm/runtime.c`](https://github.com/BolvicBolvicovic/elk/blob/main/src/wasm/runtime.c), so
there is no export list to maintain.

## C nodes of the playground

`make playground` also builds the in-page C compiler: it downloads xcc at the `XCC_COMMIT` pinned in
the Makefile, applies [`tools/playground/xcc.patch`](https://github.com/BolvicBolvicovic/elk/blob/main/tools/playground/xcc.patch),
builds the native `wcc` and with it `cc.wasm` (xcc compiled by itself, a WASI program). The patch
adds three linker options: `--import-env` (import `env.memory` and `env.__indirect_function_table`),
`--global-base` and `--table-base`. With them, `website/playground/js/c.js` mallocs a region in the
library's memory, grows its function table, compiles the node for that region and table range, and
instantiates it with the library's memory, table and exports as `env`. The node calls the library
directly and the library calls the node's hooks through the shared table. The library is linked
with `-sALLOW_TABLE_GROWTH=1`, exports `wasmMemory`/`wasmTable`, and exports the libc functions of
`WASM_LIBC` for the nodes. [`tools/playground/headers.py`](https://github.com/BolvicBolvicovic/elk/blob/main/tools/playground/headers.py)
bundles xcc's libc headers and `include/elk.h` into `c-headers.json`, the compiler's
in-memory `/usr/include`. xcc asserts on a compound literal of `elk_value_t` (so the `ELK_BOOL()`,
`ELK_U16()`, ..., `ELK_F64()` and `ELK_TEXT()` macros do not compile in a C node): a node declares
the struct (`elk_value_t v = { .type = ELK_TYPE_F64, .value.as_f64 = 6 };`) and passes `&v`.

## Python nodes of the playground

`make playground` also builds `libelk.so`, the library as an Emscripten side module, linked
from the same objects as `elk.mjs` and the smoke test, and copies
`python/elk/*.py` next to the page. There is one object set in `build/wasm/`, compiled with
`WASM_EH_FLAGS` (`-fPIC -fwasm-exceptions -sSUPPORT_LONGJMP=wasm`, Pyodide's flavour) and linked
with the same flags, so the page needs wasm exception handling (every current browser, Node).
`website/playground/js/python.js` loads Pyodide (version
`PYODIDE_VERSION` there; the Makefile reads it to install the same one from npm for the runtime
test), writes the package and the side module into its file system and imports `elk` with
`ELK_LIB` pointing at it. The side module must be built by the Emscripten Pyodide was built
with: CI pins it in
[`tools/install_emsdk.sh`](https://github.com/BolvicBolvicovic/elk/blob/main/tools/install_emsdk.sh);
bump both together. A run with a Python node then uses Pyodide's instance for everything: the JS
`Elk` class takes the side module's exports from Pyodide's dynamic linker, C nodes link into
Pyodide's memory and table, and the context is created by Python.

## Editor of the playground

The editor is CodeMirror 6, bundled by esbuild from the versions locked in
[`tools/playground/package.json`](https://github.com/BolvicBolvicovic/elk/blob/main/tools/playground/package.json)
into `codemirror.js` (the entry `tools/playground/editor.js` re-exports only what the page uses).
[`tools/playground/completions.py`](https://github.com/BolvicBolvicovic/elk/blob/main/tools/playground/completions.py)
writes `completions.json` from the single sources: the declarations and briefs of
`include/elk.h`, the public API of `python/elk/core.py` (with return annotations, so the
page can follow `dev = ctx.add_device()`), and the config reference entries of `docs/site.json`
(title, summary, syntax, Valid in, and the rows of their Behaviour tables). A new function, method
or config key therefore completes once it is documented. `tests/wasm/editor.mjs` checks the
completion sources in Node.
User names come from the code itself: C and Python walk the Lezer tree (`syntaxTree`, exported by
the bundle) up from the cursor to collect the declarations of each enclosing scope; Scheme has no
tree (a `StreamLanguage`), so its scanner tracks the enclosing forms and reads the `(var ...)`,
`(param ...)` and `(state ...)` of the machine or action around the cursor.

## Blocking calls in a single thread

A browser page cannot sleep inside wasm. The page attaches its contexts with `wasm_attach()` and
calls `wasm_step()` from its own loop. When a blocking call (a client request, a probe) waits in
`os_wait()`, the wait runs the runtime's idle callback, which steps the attached contexts: the
server answers and the call returns, as it would with two processes. A blocking call made from
inside a step (a hook or callback) cannot step again and runs into its timeout.
`elk_run()`/`elk_endpoint_run()` never return in a page; use `wasm_step()` instead.

## Limits

- A fixed table of 128 sockets, 4 KiB buffered per TCP direction, 4 datagrams queued per UDP
  socket; `wasm_reset()` closes every socket after the contexts are destroyed.
- Serial and PTY modes, TLS and real files are unavailable.
