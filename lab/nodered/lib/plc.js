// The I/O of the line's PLCs for the machine simulations (global "plc"): variables by the names
// of line.json, whatever protocol the PLC speaks.
//
//   const plc = global.get("plc");
//   const io = await plc.read("Puller");          // {"Cmd/Run": true, "Set/Speed": 8, ...}
//   await plc.write("Puller", {"Act/Speed": 7.9});
//   await plc.power("Puller", false);           // the PLC goes off the network (memory cleared on)
//
// PLCs of kind "modbus" are Modbus TCP servers in this Node-RED (modbus-serial), on their port of
// line.json; the others live in plcsim and are reached over its HTTP API ($PLCSIM_URL).
"use strict";
const path = require("path");
const Modbus = require(require.resolve("modbus-serial", { paths: [process.cwd(), __dirname] }));

const LINE = require(process.env.LINE_FILE || path.join(__dirname, "..", "line.json"));
const PLCSIM = process.env.PLCSIM_URL || "http://plcsim:8090";
const SIZE = 64;
const servers = {}; // name -> {hr: Uint16Array, coils: Uint8Array, server}

function addr(a) {
    const m = /^(hr|coil)\/(\d+)$/.exec(a);
    if (!m || +m[2] >= SIZE) throw new Error(`unsupported modbus address ${a}`);
    return { area: m[1], i: +m[2] };
}

function startModbus(name, p) {
    const mem = { hr: new Uint16Array(SIZE), coils: new Uint8Array(SIZE) };
    const range = (i) => { if (i < 0 || i >= SIZE) { const e = new Error("illegal address"); e.modbusErrorCode = 2; throw e; } };
    const vector = {
        getHoldingRegister: (i) => { range(i); return mem.hr[i]; },
        getInputRegister: (i) => { range(i); return mem.hr[i]; },
        getCoil: (i) => { range(i); return !!mem.coils[i]; },
        getDiscreteInput: (i) => { range(i); return !!mem.coils[i]; },
        setRegister: (i, v) => { range(i); mem.hr[i] = v; },
        setCoil: (i, v) => { range(i); mem.coils[i] = v ? 1 : 0; },
    };
    const port = p.port + Number(process.env.MODBUS_PORT_OFFSET || 0);
    mem.server = new Modbus.ServerTCP(vector, { host: "0.0.0.0", port, unitID: 255 });
    mem.server.on("socketError", () => {});
    servers[name] = mem;
}

for (const [name, p] of Object.entries(LINE.plcs)) if (p.kind === "modbus") startModbus(name, p);

function modbusRead(name) {
    const mem = servers[name], out = {};
    for (const [v, spec] of Object.entries(LINE.plcs[name].vars)) {
        const a = addr(spec.address);
        out[v] = a.area === "coil" ? !!mem.coils[a.i] : +(mem.hr[a.i] * (spec.scale || 1)).toFixed(4);
    }
    return out;
}

function modbusWrite(name, values) {
    const mem = servers[name], vars = LINE.plcs[name].vars;
    for (const [v, value] of Object.entries(values)) {
        if (!vars[v]) throw new Error(`${name} has no variable ${v}`);
        const a = addr(vars[v].address);
        if (a.area === "coil") mem.coils[a.i] = value ? 1 : 0;
        else mem.hr[a.i] = Math.max(0, Math.min(65535, Math.round(Number(value) / (vars[v].scale || 1))));
    }
}

async function http(method, url, body) {
    const r = await fetch(url, { method, headers: { "Content-Type": "application/json" },
                                 body: body ? JSON.stringify(body) : undefined, signal: AbortSignal.timeout(2000) });
    const j = await r.json();
    if (!r.ok) throw new Error(j.error || `${method} ${url}: ${r.status}`);
    return j;
}

const off = new Set(); // Modbus PLCs switched off

async function power(name, on) {
    if (!LINE.plcs[name]) throw new Error(`no PLC ${name}`);
    if (LINE.plcs[name].kind !== "modbus") {
        const r = await fetch(`${PLCSIM}/power/${name}`, { method: "POST", body: on ? "on" : "off", signal: AbortSignal.timeout(5000) });
        if (!r.ok) throw new Error((await r.json()).error || `power ${name}: ${r.status}`);
        return;
    }
    if (!on && !off.has(name)) {
        off.add(name);
        await new Promise((res) => servers[name].server.close(() => res()));
    } else if (on && off.has(name)) {
        off.delete(name);
        startModbus(name, LINE.plcs[name]);
    }
}

async function read(name) {
    if (!LINE.plcs[name]) throw new Error(`no PLC ${name}`);
    if (off.has(name)) throw new Error(`${name} is switched off`);
    return servers[name] ? modbusRead(name) : http("GET", `${PLCSIM}/vars/${name}`);
}

async function write(name, values) {
    if (!Object.keys(values).length) return;
    if (off.has(name)) throw new Error(`${name} is switched off`);
    if (servers[name]) return modbusWrite(name, values);
    return http("POST", `${PLCSIM}/vars/${name}`, values);
}

module.exports = { read, write, power, line: LINE };
