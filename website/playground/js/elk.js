// The wasm library seen from JavaScript: one context, the public elk_* functions, and structs
// read with the offsets the module itself reports (wasm_layout in src/wasm/runtime.c).

// A file of the playground directory (next to index.html), as bytes.
export async function fetchBytes(name) {
	const url = new URL(`../${name}`, import.meta.url);
	if (url.protocol === 'file:') return new Uint8Array(await (await import('node:fs/promises')).readFile(url));
	const res = await fetch(url);
	if (!res.ok) throw new Error(`cannot load ${name}: ${res.status}`);
	return new Uint8Array(await res.arrayBuffer());
}

export class Elk {
	constructor(mod) {
		this.m = mod;
		this.L = JSON.parse(mod.UTF8ToString(mod._wasm_layout()));
		this.ctx = 0;
		this.valueType = { u16: 0, s16: 1, u32: 2, s32: 3, f32: 4, bool: 5, u64: 6, s64: 7, f64: 8, string: 9 };	// elk_value_type_t
	}

	// Runs fn(ptr) with `size` zeroed bytes of wasm memory, freed afterwards.
	scratch(size, fn) {
		const p = this.m._malloc(size);
		this.m.HEAPU8.fill(0, p, p + size);
		try { return fn(p); } finally { this.m._free(p); }
	}

	// Runs fn(ptr) with a NUL-terminated copy of a JS string.
	text(s, fn) {
		const n = this.m.lengthBytesUTF8(s) + 1;
		return this.scratch(n, (p) => { this.m.stringToUTF8(s, p, n); return fn(p); });
	}

	str(p) { return p ? this.m.UTF8ToString(p) : ''; }
	u8(p) { return this.m.HEAPU8[p]; }
	u16(p) { return this.m.HEAPU16[p >> 1]; }
	u32(p) { return this.m.HEAP32[p >> 2] >>> 0; }
	ptr(p) { return this.u32(p); }
	error() { return this.str(this.m._elk_last_error(this.ctx)); }

	create() {
		this.ctx = this.scratch(4, (out) => {
			if (this.m._elk_create(out) !== 0) throw new Error('cannot create a context');
			return this.ptr(out);
		});
		this.m._wasm_attach(this.ctx);
	}

	destroy() {
		if (!this.ctx) return;
		this.m._wasm_detach(this.ctx);
		this.m._elk_destroy(this.ctx);
		this.m._wasm_reset();
		this.ctx = 0;
	}

	// Loads Scheme config text and starts every (endpoint ...) it describes.
	// A config error about a form starts with "line N: ": the line goes to the node's editor.
	loadConfig(text) {
		if (this.text(text, (p) => this.m._elk_load_config_text(this.ctx, p)) !== 0) {
			const m = /^line (\d+): ([^]*)$/.exec(this.error());
			const err = new Error(m ? m[2] : this.error());
			err.line = m ? Number(m[1]) : null;
			throw err;
		}
		const count = this.m._elk_config_endpoint_count(this.ctx);
		for (let i = 0; i < count; i++) {
			const rc = this.scratch(4, (out) => this.m._elk_endpoint_create_from_config_at(this.ctx, i, out));
			if (rc !== 0) throw new Error(this.error());
		}
	}

	device(unit) {
		const dev = this.m._elk_find_device(this.ctx, unit);
		if (!dev) throw new Error(`no device with unit id ${unit}`);
		return dev;
	}

	setValue(unit, space, address, value) {
		const { m, L } = this;
		const dev = this.device(unit);
		this.scratch(L.value.size, (v) => {
			m.HEAP32[(v + L.value.type) >> 2] = this.valueType.f64;
			m.HEAPF64[(v + L.value.value) >> 3] = value;
			if (m._elk_device_set_value(dev, space, address, v) !== 0)
				throw new Error(this.error());
		});
	}

	// The number an elk_value_t at v holds, by its type (elk_value_type_t).
	valueNumber(v) {
		const { m, L } = this;
		const at = v + L.value.value;
		const view = new DataView(m.HEAPU8.buffer);
		switch (this.u32(v + L.value.type)) {
		case this.valueType.bool: return m.HEAPU8[at];
		case this.valueType.u16: return view.getUint16(at, true);
		case this.valueType.s16: return view.getInt16(at, true);
		case this.valueType.u32: return view.getUint32(at, true);
		case this.valueType.s32: return view.getInt32(at, true);
		case this.valueType.f32: return view.getFloat32(at, true);
		case this.valueType.u64: return Number(view.getBigUint64(at, true));
		case this.valueType.s64: return Number(view.getBigInt64(at, true));
		default: return view.getFloat64(at, true);
		}
	}

	// Only the fields given are written: elk_device_set_fault rejects fields the kind does not use.
	setFault(unit, kind, { percent, delay_ms, code, mode }) {
		const F = this.L.fault;
		const rc = this.scratch(F.size, (f) => {
			this.m._elk_fault_defaults(f, kind);
			if (percent !== undefined) this.m.HEAP32[(f + F.percent) >> 2] = percent;
			if (delay_ms !== undefined) this.m.HEAP32[(f + F.delay_ms) >> 2] = delay_ms;
			if (code !== undefined) this.m.HEAPU8[f + F.code] = code;
			if (mode !== undefined) this.m.HEAP32[(f + F.mode) >> 2] = mode;
			return this.m._elk_device_set_fault(this.device(unit), kind, f);
		});
		if (rc !== 0) throw new Error(this.error());
	}

	clearFault(unit, kind) {
		this.m._elk_device_clear_fault(this.device(unit), kind);
	}

	// Endpoint faults are the ones of the server, not of a device: delay, drop, disconnect,
	// corrupt (pdu only) and restart; only the fields given are written.
	endpointAt(index) {
		const endpoint = this.m._elk_endpoint_at(this.ctx, index);
		if (!endpoint) throw new Error(`no endpoint ${index}`);
		return endpoint;
	}

	setEndpointFault(index, kind, { percent, delay_ms }) {
		const F = this.L.fault;
		const rc = this.scratch(F.size, (f) => {
			this.m._elk_fault_defaults(f, kind);
			if (percent !== undefined) this.m.HEAP32[(f + F.percent) >> 2] = percent;
			if (delay_ms !== undefined) this.m.HEAP32[(f + F.delay_ms) >> 2] = delay_ms;
			return this.m._elk_endpoint_set_fault(this.endpointAt(index), kind, f);
		});
		if (rc !== 0) throw new Error(this.error());
	}

	clearEndpointFault(index, kind) {
		if (this.m._elk_endpoint_clear_fault(this.endpointAt(index), kind) !== 0)
			throw new Error(this.error());
	}

	// Everything the page draws: servers (with traffic counters), devices, points, faults, remotes.
	snapshot() {
		const { L, m } = this;
		const servers = [];
		for (let i = 0, s; (s = m._elk_endpoint_at(this.ctx, i)); i++) {
			servers.push(this.scratch(L.endpoint.size, (o) => {
				m._elk_endpoint_options(s, o);
				const faults = [];
				this.scratch(L.fault.size, (f) => {
					for (let k = 0; k < L.faults.length; k++) {
						this.m.HEAPU8.fill(0, f, f + L.fault.size);
						if (!m._elk_endpoint_fault(s, k, f)) continue;
						faults.push({ kind: k, name: L.faults[k], percent: this.u32(f + L.fault.percent),
							      scheduled: this.u32(f + L.fault.schedule_count) > 0,
							      delay_ms: this.u32(f + L.fault.delay_ms) });
					}
				});
				const metrics = this.scratch(32768, (b) => (m._elk_endpoint_metrics(s, b, 32768), this.str(b)));
				let requests = 0;
				for (const [, n] of metrics.matchAll(/^elk_responses_total\{[^}]*\} (\d+)/gm)) requests += Number(n);
				return {
					index: i,
					id: this.str(this.ptr(o + L.endpoint.id)),
					faults,
					transport: L.transports[this.u32(o + L.endpoint.transport)],
					address: this.str(this.ptr(o + L.endpoint.address)) || '127.0.0.1',
					port: this.u16(o + L.endpoint.port),
					requests,
					connections: Number((metrics.match(/^elk_connections_active (\d+)/m) || [0, 0])[1]),
				};
			}));
		}
		const devices = [];
		for (let i = 0, d; (d = m._elk_device_at(this.ctx, i)); i++)
			devices.push(this.describeDevice(d));
		const remotes = [];
		for (let i = 0; i < m._elk_remote_count(this.ctx); i++) {
			remotes.push(this.scratch(L.remote.size, (r) => {
				m._elk_remote_info_at(this.ctx, i, r);
				return {
					name: this.str(r + L.remote.name),
					endpoint: this.str(r + L.remote.endpoint),
					ok: this.u8(r + L.remote.ok) !== 0,
					error: this.str(r + L.remote.last_error),
				};
			}));
		}
		return { servers, devices, remotes };
	}

	describeDevice(d) {
		const { L, m } = this;
		const D = L.device;
		const info = this.scratch(D.size, (p) => {
			m._elk_device_info(d, p);
			const faults = [];
			for (let k = 0; k < L.faults.length; k++) {
				const f = p + D.faults + k * D.fault_size;
				if (this.u8(f + D.fault_present))
					faults.push({ kind: k, name: L.faults[k], percent: this.u32(f + D.fault_percent),
						      scheduled: Boolean(this.u8(f + D.fault_scheduled)),
						      delay_ms: this.u32(f + D.fault_delay_ms), code: this.u8(f + D.fault_code) });
			}
			return { name: this.str(this.ptr(p + D.name)), unit: this.u8(p + D.unit_id), faults };
		});
		info.servers = [];
		for (let i = 0, id; (id = m._elk_device_endpoint_at(d, i)); i++) info.servers.push(this.str(id));
		info.points = [];
		this.scratch(L.point.size, (p) => this.scratch(L.value.size, (v) => {
			for (let i = 0; m._elk_device_point_at(d, i, p); i++) {
				const space = this.u32(p + L.point.space);
				const address = this.u32(p + L.point.address);
				m.HEAPU8.fill(0, v, v + L.value.size);
				const got = m._elk_device_get_value(d, space, address, v) === 0;
				info.points.push({ space, spaceName: L.spaces[space], address,
						   note: this.str(this.ptr(p + L.point.note)),
						   readOnly: this.u8(p + L.point.read_only) !== 0,
						   value: got ? this.valueNumber(v) : 0 });
			}
		}));
		return info;
	}

	// The endpoint of the elk_client_options_t at o (as a C node passes it to elk_client_open).
	clientOptions(o) {
		const { L } = this;
		return { transport: L.transports[this.u32(o + L.client.transport)], host: this.str(this.ptr(o + L.client.address)) || '127.0.0.1',
			 port: this.u16(o + L.client.port) };
	}

	// One request from the page's own client: open, ask, close. Blocking is fine in the worker:
	// the runtime steps the servers while the call waits.
	request({ transport, host, port, unit, fc, address, count, value }) {
		const { L, m } = this;
		return this.text(host, (h) => this.scratch(L.client.size, (o) => this.scratch(4, (out) => {
			m._elk_client_options_defaults(o);
			m.HEAP32[(o + L.client.transport) >> 2] = L.transports.indexOf(transport);
			m.HEAP32[(o + L.client.address) >> 2] = h;
			m.HEAPU16[(o + L.client.port) >> 1] = port;
			m.HEAP32[(o + L.client.timeout_ms) >> 2] = 1000;
			if (m._elk_client_open(o, out) !== 0) throw new Error(this.str(m._elk_last_error(0)));
			const c = this.ptr(out);
			try {
				return this.scratch(2 * 125, (buf) => {
					const call = {
						1: () => m._elk_client_read_coils(c, unit, address, count, buf),
						2: () => m._elk_client_read_discrete_inputs(c, unit, address, count, buf),
						3: () => m._elk_client_read_holding_registers(c, unit, address, count, buf),
						4: () => m._elk_client_read_input_registers(c, unit, address, count, buf),
						5: () => m._elk_client_write_coil(c, unit, address, value ? 1 : 0),
						6: () => m._elk_client_write_register(c, unit, address, value),
					}[fc];
					if (call() !== 0) throw new Error(this.str(m._elk_client_last_error(c)));
					return fc <= 2 ? Array.from(m.HEAPU8.subarray(buf, buf + count))
						       : fc <= 4 ? Array.from(m.HEAPU16.subarray(buf >> 1, (buf >> 1) + count)) : [];
				});
			} finally {
				m._elk_client_close(c);
			}
		})));
	}
}
