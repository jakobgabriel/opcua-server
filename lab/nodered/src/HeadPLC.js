// The head PLC's program: the line controller of a Beckhoff CX5140 (TwinCAT 3), simulated.
//
// Upwards it is the line's one interface: the Leitstand writes its commands and setpoints
// (GVL_Line.cmdStart, spLineSpeed, ...) through the UNS into this PLC, and reads the line's state
// from it. Downwards it runs the line: as an OPC UA client (TwinCAT TF6100 in a real line) it
// reads every machine's state from the UNS and writes their commands and setpoints into the UNS,
// and opcua-server carries them into each machine's PLC in its own protocol.
//
//   0 Stopped -> Start -> 1 Starting (cooling, vacuum, extruders heat) -> 2 Running (speed ramps
//   to the setpoint, every machine follows) -> Stop or order done -> 3 Stopping (ramp down) -> 0.
//   A machine alarm or a lost PLC connection in 1..3 -> 4 Fault (the line stops, cooling and
//   vacuum keep running, the extruders stay hot) -> Reset, once no alarm is left -> 0.
const plc = global.get("plc"), uns = global.get("uns"), LINE = plc.line, U = LINE.uns;
const MACHINES = Object.keys(LINE.plcs).filter((m) => m !== "Head");
const T = (m, v) => `${U}/${m}/${v}`;
const ALARMS = {
    101: "melt pressure high", 102: "heater zone 3 failure", 111: "motor overtemperature",
    201: "vacuum lost (seal leak)", 202: "water level low", 301: "pump overload", 401: "belt slip",
    501: "web break", 502: "foil roll empty", 601: "saw blade jam", 701: "strapping head error",
};
const STATE_NAMES = ["Stopped", "Starting", "Running", "Stopping", "Fault"];
const now = Date.now();
const dt = Math.min(2, (now - (context.get("t") || now)) / 1000);
context.set("t", now);

// the PLC's own memory (in TwinCAT: the GVL)
let me;
try {
    me = await plc.read("Head");
} catch (e) {
    node.status({ fill: "red", shape: "ring", text: `own memory: ${e.message}` });
    return null;
}
// the machines, over OPC UA from the UNS: state, alarms and the values the line needs
const WATCH = [];
for (const m of MACHINES) {
    for (const v of ["State", "Running", "AlarmCode", "Act/Throughput", "Act/Power", "Act/PumpPower",
                     "Act/PumpLoad", "Count/Pieces", "Count/Rejects"]) {
        if (LINE.plcs[m].vars[v]) WATCH.push(T(m, v));
    }
}
let ua = null, uaError = "";
try {
    ua = await uns.read(WATCH);
} catch (e) {
    uaError = e.message;
}
const val = (m, v) => (ua && ua[T(m, v)] ? ua[T(m, v)].value : null);
const good = (m) => !!ua && WATCH.filter((n) => n.startsWith(`${U}/${m}/`)).every((n) => ua[n].good);

const s = context.get("s") || { state: 0, speed: 0, t0: 0, sent: {}, sentAt: {}, base: null, order: null, beat: 0 };
context.set("s", s);
const own = {};   // commands are pulses: cleared once seen (only then, not to lose one written meanwhile)
for (const c of ["Cmd/Start", "Cmd/Stop", "Cmd/Reset"]) if (me[c]) own[c] = false;

// supervision: what is wrong right now
const active = [];
if (!ua) active.push([900, `UNS not reachable over OPC UA (${uaError})`]);
else {
    MACHINES.forEach((m, i) => {
        if (!good(m)) active.push([800 + i + 1, `${m}: no connection to its PLC (${LINE.plcs[m].vendor})`]);
        else if (val(m, "AlarmCode")) active.push([val(m, "AlarmCode"), `${m}: ${ALARMS[val(m, "AlarmCode")] || "alarm " + val(m, "AlarmCode")}`]);
    });
}
const waiting = () => [
    val("CoolingBath", "State") !== 2 && "cooling bath",
    val("VacuumTank", "State") !== 2 && "vacuum tank",
    val("Extruder1", "State") !== 2 && "main extruder heating",
    !val("Extruder2", "Running") && "co-extruder heating",
].filter(Boolean);

// commands from the Leitstand
if (me["Cmd/Start"] && s.state === 0) {
    if (active.length) s.refused = `Start refused: ${active[0][1]}`;
    else { s.state = 1; s.t0 = now; s.refused = ""; }
}
if (me["Cmd/Stop"] && (s.state === 1 || s.state === 2)) s.state = 3;
if (me["Cmd/Reset"] && s.state === 4) {
    if (active.length) s.refused = `Reset refused: ${active[0][1]}`;
    else { s.state = 0; s.alarm = null; s.refused = ""; }
}
if (s.state === 0 && me["Cmd/Start"] === false && s.refused && !active.length) s.refused = "";

// the sequence
if ([1, 2, 3].includes(s.state) && active.length) { s.state = 4; s.alarm = active[0]; s.speed = 0; }
let text = STATE_NAMES[s.state], target = 0;
const on = { Extruder1: false, Extruder2: false, VacuumTank: false, CoolingBath: false,
             Puller: false, Lamination: false, Cutter: false, Packaging: false };
if (s.state === 1) {
    Object.assign(on, { CoolingBath: true, VacuumTank: true, Extruder1: true, Extruder2: true });
    const w = waiting();
    text = w.length ? `Starting: waiting for ${w.join(", ")}` : "Starting";
    if (!w.length) s.state = 2;
    else if (now - s.t0 > 180000) { s.state = 4; s.alarm = [950, `Start-up timeout: ${w.join(", ")}`]; }
}
if (s.state === 2) {
    Object.keys(on).forEach((m) => { on[m] = true; });
    target = me["Set/LineSpeed"];
    text = s.speed < target - 0.05 ? "Running: ramping up" : s.speed > target + 0.05 ? "Running: slowing down" : "Running";
}
if (s.state === 3) {
    Object.keys(on).forEach((m) => { on[m] = true; });
    text = s.orderDone ? "Stopping: order complete" : "Stopping: ramping down";
    if (s.speed <= 0.05) { s.state = 0; text = "Stopped"; s.orderDone = false; }
}
if (s.state === 4) {
    Object.assign(on, { CoolingBath: true, VacuumTank: true, Extruder1: true, Extruder2: true });
    text = `Fault: ${s.alarm ? s.alarm[1] : "?"}`;
}
s.speed = s.state === 4 ? 0 : s.speed + Math.max(-1.0 * dt, Math.min(0.5 * dt, target - s.speed));
if (s.state === 0) s.speed = 0;
if (s.state === 0 && s.refused) text = s.refused;

// the machines' commands and setpoints, down through the UNS (only what changed, and every 10 s)
const rpm = s.speed * 7.5;
const cmd = {
    Extruder1: { "Cmd/Run": on.Extruder1, "Set/ScrewSpeed": rpm, "Set/MeltTemp": me["Set/MeltTemp"] },
    Extruder2: { "Cmd/Run": on.Extruder2, "Set/ScrewSpeed": rpm * (me["Set/CoexRatio"] || 0) / 100 * 2.5 },
    VacuumTank: { "Cmd/Run": on.VacuumTank, "Set/Vacuum": -350 },
    CoolingBath: { "Cmd/Run": on.CoolingBath, "Set/WaterTemp": 14 },
    Puller: { "Cmd/Run": on.Puller, "Set/Speed": s.speed },
    Lamination: { "Cmd/Run": on.Lamination, "Set/WebSpeed": s.speed, "Set/Tension": 120 },
    Cutter: { "Cmd/Run": on.Cutter, "Set/CutLength": me["Set/CutLength"], "Set/LineSpeed": s.speed },
    Packaging: { "Cmd/Run": on.Packaging, "Set/PiecesPerBundle": me["Set/PiecesPerBundle"] },
};
const writes = [];
if (ua) {
    for (const [m, vars] of Object.entries(cmd)) {
        for (const [v, x] of Object.entries(vars)) {
            const value = typeof x === "number" ? Math.round(x * 100) / 100 : x;
            const k = T(m, v);
            if (s.sent[k] === value && now - (s.sentAt[k] || 0) < 10000) continue;
            writes.push(uns.write(k, value).then(() => { s.sent[k] = value; s.sentAt[k] = now; },
                                                 () => { delete s.sent[k]; }));
        }
    }
}
await Promise.all(writes);

// what the line produces
const out = (val("Extruder1", "Act/Throughput") || 0) + (val("Extruder2", "Act/Throughput") || 0) / 1000;
const pieces = val("Packaging", "Count/Pieces") || 0, rejects = val("Packaging", "Count/Rejects") || 0;
const goodPcs = pieces - rejects;
if (s.order !== me["Order/Number"] || s.base === null || goodPcs < s.base) { s.order = me["Order/Number"]; s.base = goodPcs; }
const orderDone = goodPcs - s.base;
if (s.state === 2 && me["Order/Quantity"] > 0 && orderDone >= me["Order/Quantity"]) { s.state = 3; s.orderDone = true; }
s.beat = (s.beat + 1) % 1000000;
Object.assign(own, {
    "State/Code": s.state,
    "State/Text": text,
    "Act/LineSpeed": Math.round(s.speed * 100) / 100,
    "Act/Output": Math.round(out * 10) / 10,
    "Act/MeterWeight": s.speed > 0.2 ? Math.round(out * 1000 / (s.speed * 60) * 10) / 10 : 0,
    "Act/Power": Math.round(((val("Extruder1", "Act/Power") || 0) + (val("CoolingBath", "Act/PumpPower") || 0)
                             + (val("VacuumTank", "Act/PumpLoad") || 0) * 0.11 + (s.state ? 4 : 0.5)) * 10) / 10,
    "Count/Good": goodPcs,
    "Count/Scrap": rejects,
    "Order/Done": orderDone,
    "Alarm/Code": s.state === 4 && s.alarm ? s.alarm[0] : (active[0] || [0])[0],
    "Alarm/Text": s.state === 4 && s.alarm ? s.alarm[1] : (active[0] || [0, ""])[1],
    "Heartbeat": s.beat,
});
try {
    await plc.write("Head", own);
} catch (e) {
    node.status({ fill: "red", shape: "ring", text: `own memory: ${e.message}` });
    return null;
}
node.status({ fill: ["grey", "yellow", "green", "yellow", "red"][s.state], shape: "dot",
              text: `${text} · ${own["Act/LineSpeed"]} m/min · ${writes.length} writes` });
return { topic: "Head", payload: own };
