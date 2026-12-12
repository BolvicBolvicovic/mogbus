// Drives the playground runtime (website/playground/js/runtime.js) the way the page does, in a
// Node worker: runs every example, checks the state it reports, talks to the servers with the
// page's client, sets a value and a fault, and checks a config error names its line.
// Run by `make playground` after the module is copied next to the page.

import { Worker } from 'node:worker_threads';
import { fileURLToPath } from 'node:url';
import { examples } from '../../website/playground/js/examples.js';

const runtime = fileURLToPath(new URL('../../website/playground/js/runtime.js', import.meta.url));

// The browser worker globals (postMessage, onmessage) over node's parentPort.
const bootstrap = `
const { parentPort, workerData } = require('node:worker_threads');
if (process.env.PYODIDE_DIR) globalThis.PYODIDE_URL = process.env.PYODIDE_DIR + '/pyodide.mjs';
globalThis.postMessage = (m) => parentPort.postMessage(m);
parentPort.on('message', (data) => globalThis.onmessage?.({ data }));
import(workerData);
`;

function start() {
	const w = new Worker(bootstrap, { eval: true, workerData: runtime });
	const waiters = [];
	const logs = [];
	w.on('message', (m) => {
		if (m.type === 'log') logs.push(m.text);
		const i = waiters.findIndex((x) => x.match(m));
		if (i >= 0) waiters.splice(i, 1)[0].resolve(m);
	});
	w.on('error', (e) => { console.error(e); process.exit(1); });
	// Resolves with the next message that matches; register it before the action that causes it.
	const next = (match, ms = 30000) => new Promise((resolve, reject) => {
		const timer = setTimeout(() => reject(new Error(`timeout waiting; log: ${logs.join(' | ')}`)), ms);
		waiters.push({ match, resolve: (m) => { clearTimeout(timer); resolve(m); } });
	});
	return { w, next, logs, send: (m) => w.postMessage(m) };
}

function check(ok, what) {
	console.log(`${ok ? 'ok  ' : 'FAIL'} ${what}`);
	if (!ok) process.exit(1);
}

let id = 0;
const request = async (rt, req) => {
	rt.send({ type: 'request', id: ++id, host: '127.0.0.1', unit: 1, count: 1, value: 0, ...req });
	return rt.next((m) => m.type === 'reply' && m.id === id);
};

// Python needs Pyodide: `make playground` installs it and sets PYODIDE_DIR.
const python = Boolean(process.env.PYODIDE_DIR);
if (!python) console.log('skip Python nodes (PYODIDE_DIR is not set; run through make playground)');

for (const ex of examples.filter((e) => python || e.nodes.every((n) => n.lang !== 'python'))) {
	const rt = start();
	await rt.next((m) => m.type === 'ready');
	rt.send({ type: 'run', nodes: ex.nodes.map((n, i) => ({ id: i, ...n })) });
	const first = await rt.next((m) => m.type === 'state' || m.type === 'error');
	const state = first.state;
	check(state && state.servers.length > 0 && state.devices.length > 0, `${ex.title}: servers and devices run${first.text ? ` (${first.text})` : ''}`);
	const server = state.servers[0];
	const dev = state.devices.find((d) => server.id === '' ? d.servers.length === 0 : d.servers.includes(server.id));
	const point = dev.points.find((p) => p.spaceName === 'holding');
	const reply = await request(rt, { transport: server.transport, port: server.port, unit: dev.unit, fc: 3, address: point.address });
	check(!reply.error && reply.values.length === 1, `${ex.title}: the page client reads ${server.transport} :${server.port} (${reply.error ?? reply.values})`);
	await rt.w.terminate();
}

{
	const rt = start();
	await rt.next((m) => m.type === 'ready');
	rt.send({ type: 'run', nodes: examples.find((e) => e.title === 'C device and client').nodes.map((n, i) => ({ id: i, ...n })) });
	await rt.next((m) => m.type === 'log' && /^setpoint 42, level \d+/.test(m.text), 4000);
	check(true, 'a C client node reads a C device node every second (tick)');
	const { state: owned } = await rt.next((m) => m.type === 'state');
	check(owned.owners[2] === 0, 'the state names the node that added each device');
	rt.send({ type: 'run', nodes: [{ id: 7, lang: 'c', source: '#include <elk.h>\nvoid setup(elk_t* ctx)\n{\n\telk_nothing(ctx);\n}\n' }] });
	const err = await rt.next((m) => m.type === 'error');
	check(err.node === 7 && err.line === 4 && /elk_nothing/.test(err.text), `a C compile error names its node and line (${err.text})`);
	await rt.w.terminate();
}

if (python) {
	const rt = start();
	await rt.next((m) => m.type === 'ready');
	rt.send({ type: 'run', nodes: examples.find((e) => e.title === 'Python device and client').nodes.map((n, i) => ({ id: i, ...n })) });
	await rt.next((m) => m.type === 'log' && /^setpoint 7, temperature \d+/.test(m.text));
	check(true, 'a Python client node reads a Python device node every second (tick)');
	const hooked = rt.next((m) => m.type === 'log' && m.text === 'a client wrote [11] to holding 0');
	const reply = await request(rt, { transport: 'tcp', port: 1520, unit: 3, fc: 6, address: 0, value: 11 });
	await hooked;
	check(!reply.error, 'a Python written hook runs on a client write');
	rt.send({ type: 'run', nodes: [
		{ id: 8, lang: 'scheme', source: '(endpoint "s" (port 1530))\n(device "dev-4" (id (modbus 4)) (endpoints "s") (point "h" (id (modbus (holding 0))) readable writable (static 5)))' },
		{ id: 9, lang: 'c', source: '#include <elk.h>\nvoid setup(elk_t* ctx)\n{\n\telk_value_t v = { .type = ELK_TYPE_F64, .value.as_f64 = 6 };\n\telk_device_set_value(elk_find_device(ctx, 4), ELK_HOLDING, 0, &v);\n}\n' },
		{ id: 10, lang: 'python', source: 'def setup(ctx):\n    print("unit 4 holds", ctx.find_device(4).get_value("holding", 0))\n' },
	] });
	await rt.next((m) => m.type === 'log' && m.text === 'unit 4 holds 6');
	check(true, 'Scheme, C and Python nodes share one context in the Python instance');
	rt.send({ type: 'run', nodes: [{ id: 11, lang: 'python', source: 'import elk\n\ndef setup(ctx):\n    ctx.add_devise(1)\n' }] });
	const err = await rt.next((m) => m.type === 'error');
	check(err.node === 11 && err.line === 4 && /add_devise/.test(err.text), `a Python error names its node and line (${err.text})`);
	await rt.w.terminate();
}

{
	const rt = start();
	await rt.next((m) => m.type === 'ready');
	rt.send({ type: 'run', nodes: [{ id: 1, lang: 'scheme', source: '(endpoint "x" (transport tcp) (port 1502))\n(device "dev-1" (id (modbus 1))\n  (point "h" (id (modbus (holding 0))) (statik 1)))\n' }] });
	const err = await rt.next((m) => m.type === 'error');
	check(err.node === 1 && err.line === 3 && err.text.includes("'statik'"), `a config error names its node, line and the mistake (${err.text})`);

	rt.send({ type: 'run', nodes: [{ id: 2, lang: 'scheme', source: examples.find((e) => e.title === 'Pump station').nodes[0].source }] });
	await rt.next((m) => m.type === 'state');
	rt.send({ type: 'value', unit: 1, space: 3, address: 0, value: 7 });
	let reply = await request(rt, { transport: 'tcp', port: 1502, fc: 3, address: 0 });
	check(reply.values?.[0] === 7, 'a value set from the page is served');
	reply = await request(rt, { transport: 'tcp', port: 1502, fc: 6, address: 0, value: 9 });
	check(/exception 0x02/.test(reply.error), 'a point set from the host is host-owned: client writes are refused');
	reply = await request(rt, { transport: 'tcp', port: 1502, fc: 6, address: 1, value: 9 });
	const { state } = await rt.next((m) => m.type === 'state' && m.state.devices[0].points.find((p) => p.spaceName === 'holding' && p.address === 1)?.value === 9);
	check(!reply.error && state.servers[0].requests >= 3, 'a client write reaches the device and counts as traffic');
	// The page sends only the fields of the kind (FAULT_FIELDS in main.js).
	rt.send({ type: 'fault', unit: 1, kind: 1, params: { percent: 100 } });
	reply = await request(rt, { transport: 'tcp', port: 1502, fc: 3, address: 0 });
	check(Boolean(reply.error), `a drop fault set from the page drops the reply (${reply.error})`);
	rt.send({ type: 'fault', unit: 1, kind: 1 });
	reply = await request(rt, { transport: 'tcp', port: 1502, fc: 3, address: 0 });
	check(!reply.error, 'clearing the fault restores replies');
	rt.send({ type: 'fault', unit: 1, kind: 3, params: { percent: 100, mode: 1 } });
	reply = await request(rt, { transport: 'tcp', port: 1502, fc: 3, address: 0 });
	check(!reply.error && reply.values?.[0] !== 7, `a corrupt fault keeps its mode: register flips the value (${reply.error ?? reply.values})`);
	rt.send({ type: 'fault', unit: 1, kind: 3 });
	rt.send({ type: 'fault', unit: 1, kind: 4, params: { percent: 100 } });
	reply = await request(rt, { transport: 'tcp', port: 1502, fc: 3, address: 0 });
	check(Boolean(reply.error), `a disconnect fault set from the page closes the connection (${reply.error})`);
	rt.send({ type: 'fault', unit: 1, kind: 4 });
	// An endpoint fault belongs to the server, not to one of its devices.
	rt.send({ type: 'endpoint-fault', index: 0, kind: 1, params: { percent: 100 } });
	const { state: faulted } = await rt.next((m) => m.type === 'state' && m.state.servers[0].faults?.some((f) => f.name === 'drop'));
	check(faulted.servers[0].faults.length === 1 && faulted.servers[0].faults[0].percent === 100,
	      'an endpoint fault set from the page is listed on the server');
	reply = await request(rt, { transport: 'tcp', port: 1502, fc: 3, address: 0 });
	check(Boolean(reply.error), `an endpoint drop fault drops the reply (${reply.error})`);
	rt.send({ type: 'endpoint-fault', index: 0, kind: 1 });
	reply = await request(rt, { transport: 'tcp', port: 1502, fc: 3, address: 0 });
	check(!reply.error && reply.values?.[0] === 7, 'clearing the endpoint fault restores replies');
	// A scheduled fault has no percent: the chips say "scheduled", as the web UI's do.
	rt.send({ type: 'run', nodes: [{ id: 3, lang: 'scheme', source: '(endpoint "s" (port 1531) (fault (kind drop) (schedule (step (after-ms 60000) (count 1)))))\n(device "dev-1" (id (modbus 1)) (endpoints "s") (fault (kind delay) (delay-ms 5) (schedule (step (after-ms 60000) (count 1))))\n  (point "h" (id (modbus (holding 0))) readable writable))\n' }] });
	const { state: sched } = await rt.next((m) => m.type === 'state' && m.state.servers[0]?.port === 1531);
	const ef = sched.servers[0].faults.find((f) => f.name === 'drop');
	check(ef?.scheduled === true && ef.percent === 0, 'a scheduled endpoint fault is listed as scheduled');
	const df = sched.devices[0].faults.find((f) => f.name === 'delay');
	check(df?.scheduled === true, 'a scheduled device fault is listed as scheduled');
	await rt.w.terminate();
}
console.log('playground runtime test passed');
