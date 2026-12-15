// Every second: the whole line from the UNS over OPC UA, as one snapshot for the Leitstand and
// the dashboard, plus the chart points and the event log. The Leitstand reads only the UNS.
const uns = global.get("uns"), LINE = global.get("line"), U = LINE.uns;
const names = [];
for (const [m, p] of Object.entries(LINE.plcs)) for (const v of Object.keys(p.vars)) names.push(`${U}/${m}/${v}`);
const snap = { ts: Date.now(), ok: true, error: "", url: uns.url, uns: U, head: {}, m: {}, events: [] };
let vals = {};
try {
    vals = await uns.read(names);
} catch (e) {
    snap.ok = false; snap.error = e.message;
}
for (const [m, p] of Object.entries(LINE.plcs)) {
    const o = { _title: p.title, _vendor: p.vendor, _kind: p.kind, _good: snap.ok, _bad: [] };
    for (const v of Object.keys(p.vars)) {
        const x = vals[`${U}/${m}/${v}`];
        o[v] = x ? x.value : null;
        if (!x || !x.good) { o._good = false; o._bad.push(`${v}: ${x ? x.status : "no value"}`); }
    }
    if (m === "Head") snap.head = o; else snap.m[m] = o;
}
// the event log: state changes, alarms, connections
const prev = context.get("prev") || {};
const log = context.get("log") || [];
const ev = (level, text) => log.unshift({ t: snap.ts, level, text });
const h = snap.head;
if (snap.ok !== prev.ok) ev(snap.ok ? "info" : "alarm", snap.ok ? `UNS connected (${uns.url})` : `UNS not reachable: ${snap.error}`);
if (snap.ok) {
    if (h["State/Code"] !== prev.state && prev.state !== undefined) ev(h["State/Code"] === 4 ? "alarm" : "info", `Line: ${h["State/Text"]}`);
    if (h["Alarm/Code"] && h["Alarm/Code"] !== prev.alarm) ev("alarm", `Alarm ${h["Alarm/Code"]}: ${h["Alarm/Text"]}`);
    for (const [m, o] of Object.entries(snap.m)) {
        const was = (prev.m || {})[m];
        if (was && was.good !== o._good) ev(o._good ? "info" : "alarm", `${m}: ${o._good ? "PLC connection back" : "PLC connection lost (" + o._vendor + ")"}`);
        if (was && o.AlarmCode && o.AlarmCode !== was.alarm) ev("warn", `${m}: alarm ${o.AlarmCode}`);
    }
}
log.splice(60);
context.set("log", log);
context.set("prev", { ok: snap.ok, state: h["State/Code"], alarm: h["Alarm/Code"],
                      m: Object.fromEntries(Object.entries(snap.m).map(([k, o]) => [k, { good: o._good, alarm: o.AlarmCode }])) });
snap.events = log;
// KPIs: since the dashboard started (availability while not stopped, performance, quality)
const k = context.get("k") || { since: snap.ts, planned: 0, running: 0, perf: 0, energy: 0, mass: 0 };
const dt = (snap.ts - (k.last || snap.ts)) / 1000; k.last = snap.ts;
const state = h["State/Code"];
if (snap.ok && state !== 0 && state !== null) {
    k.planned += dt;
    if (state === 2) {
        k.running += dt;
        k.perf += dt * Math.min(1, (h["Act/LineSpeed"] || 0) / Math.max(0.1, h["Set/LineSpeed"] || 1));
    }
    k.energy += (h["Act/Power"] || 0) * dt / 3600;   // kWh
    k.mass += (h["Act/Output"] || 0) * dt / 3600;    // kg
}
context.set("k", k);
const good = h["Count/Good"] || 0, scrap = h["Count/Scrap"] || 0;
const A = k.planned ? k.running / k.planned : 0, P = k.running ? k.perf / k.running : 0;
const Q = good + scrap ? good / (good + scrap) : 1;
snap.kpi = { availability: A, performance: P, quality: Q, oee: A * P * Q, scrapRate: 1 - Q,
             specificEnergy: k.mass > 0.01 ? k.energy / k.mass : 0, energy: k.energy, mass: k.mass,
             since: k.since };
const sp = [
    { topic: "Line speed (m/min)", payload: h["Act/LineSpeed"] },
    { topic: "Line speed setpoint", payload: h["Set/LineSpeed"] },
    { topic: "Output (kg/h ÷ 10)", payload: (h["Act/Output"] || 0) / 10 },
];
const e1 = snap.m.Extruder1 || {};
const temps = ["Barrel/Zone1", "Barrel/Zone2", "Barrel/Zone3", "Barrel/Zone4", "Act/MeltTemp"]
    .map((v) => ({ topic: v.replace("Barrel/", "").replace("Act/", ""), payload: e1[v] }));
const proc = [
    { topic: "Vacuum (−mbar ÷ 10)", payload: -((snap.m.VacuumTank || {})["Act/Vacuum"] || 0) / 10 },
    { topic: "Cooling water (°C)", payload: (snap.m.CoolingBath || {})["Act/WaterTemp"] },
    { topic: "Profile exit (°C)", payload: (snap.m.CoolingBath || {})["Act/ProfileTemp"] },
    { topic: "Melt pressure (bar ÷ 10)", payload: (e1["Act/MeltPressure"] || 0) / 10 },
];
const ok = (a) => (snap.ok ? a.filter((x) => typeof x.payload === "number") : []);
node.status({ fill: snap.ok ? "green" : "red", shape: "dot", text: snap.ok ? `${names.length} UNS tags · ${h["State/Text"]}` : snap.error });
return [{ payload: snap }, ok(sp), ok(temps), ok(proc)];
