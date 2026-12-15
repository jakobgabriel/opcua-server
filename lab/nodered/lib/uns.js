// OPC UA client to the line's UNS on opcua-server, for Node-RED function nodes (global "uns").
//
//   const uns = global.get("uns");
//   const v = await uns.read(["acme/.../Puller/Act/Speed", ...]);  // {name: {value, good, status}}
//   await uns.write("acme/.../Puller/Set/Speed", 8.5);              // the node's own DataType
//
// The hub's tags are the variables nsu=urn:opcua-server:hub;s=<tag name>. One session, opened on
// first use and again after it broke; a failed call throws, so the caller sees the outage.
"use strict";
const opcua = require(require.resolve("node-opcua-client", { paths: [process.cwd(), __dirname] }));

const URL = process.env.OPCUA_URL || "opc.tcp://opcua-server:4840";
const HUB_NS = "urn:opcua-server:hub";
let client = null, session = null, ns = 0, opening = null;
const types = new Map(); // name -> DataType of the variable, for writes

async function open() {
    if (session) return session;
    if (opening) return opening;
    opening = (async () => {
        client = opcua.OPCUAClient.create({
            applicationName: process.env.OPCUA_APP_NAME || "lab-nodered",
            endpointMustExist: false,
            connectionStrategy: { maxRetry: 1, initialDelay: 500, maxDelay: 2000 },
            keepSessionAlive: true,
            requestedSessionTimeout: 60000,
        });
        client.on("connection_lost", reset);
        await client.connect(URL);
        const s = await client.createSession();
        const nsArray = await s.readNamespaceArray();
        ns = nsArray.indexOf(HUB_NS);
        if (ns < 0) throw new Error(`${URL} has no namespace ${HUB_NS}`);
        session = s;
        return s;
    })();
    try {
        return await opening;
    } catch (e) {
        await reset();
        throw e;
    } finally {
        opening = null;
    }
}

async function reset() {
    const c = client;
    session = null; client = null; types.clear();
    if (c) { try { await c.disconnect(); } catch (_) { /* gone already */ } }
}

const nodeId = (name) => `ns=${ns};s=${name}`;

async function call(fn) {
    const s = await open();
    try {
        return await fn(s);
    } catch (e) {
        await reset();
        throw e;
    }
}

async function read(names) {
    return call(async (s) => {
        const dvs = await s.read(names.map((n) => ({ nodeId: nodeId(n), attributeId: opcua.AttributeIds.Value })));
        const out = {};
        names.forEach((n, i) => {
            const dv = dvs[i];
            const good = dv.statusCode.isGood();
            const v = dv.value ? dv.value.value : null;
            out[n] = { value: typeof v === "bigint" ? Number(v) : v, good, status: dv.statusCode.name,
                       ts: dv.sourceTimestamp ? dv.sourceTimestamp.getTime() : null };
        });
        return out;
    });
}

async function dataType(s, name) {
    if (!types.has(name)) {
        const dv = await s.read({ nodeId: nodeId(name), attributeId: opcua.AttributeIds.DataType });
        if (!dv.statusCode.isGood()) throw new Error(`${name}: ${dv.statusCode.name}`);
        types.set(name, opcua.DataType[dv.value.value.value] !== undefined ? dv.value.value.value : opcua.DataType.Double);
    }
    return types.get(name);
}

async function write(name, value) {
    return call(async (s) => {
        const dt = await dataType(s, name);
        const v = dt === opcua.DataType.Boolean ? !!value
            : dt === opcua.DataType.String ? String(value)
            : [opcua.DataType.Float, opcua.DataType.Double].includes(dt) ? Number(value) : Math.round(Number(value));
        const st = await s.write({ nodeId: nodeId(name), attributeId: opcua.AttributeIds.Value,
                                   value: { value: { dataType: dt, value: v } } });
        if (!st.isGood()) throw new Error(`write ${name}: ${st.name}`);
        return st.name;
    });
}

module.exports = { read, write, url: URL, connected: () => !!session };
