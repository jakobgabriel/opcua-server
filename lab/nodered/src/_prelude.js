// ---- common part of every machine simulation (lab/tools/gen_lab.py puts it in front) ----
const plc = global.get("plc");
const now = Date.now();
const dt = Math.min(2, (now - (context.get("t") || now)) / 1000);
context.set("t", now);
const faults = global.get("faults") || {};
const fault = faults[M] || 0;
const phys = global.get("phys") || {};
global.set("phys", phys);
const approach = (x, target, rate) => x + Math.max(-rate * dt, Math.min(rate * dt, target - x));
const noise = (a) => (Math.random() * 2 - 1) * a;
const r = (x, n = 2) => Math.round(x * 10 ** n) / 10 ** n;
let io;
try {
    io = await plc.read(M);            // the PLC's memory: what the line commands
} catch (e) {
    node.status({ fill: "red", shape: "ring", text: e.message });
    return null;
}
const s = context.get("s") || {};
context.set("s", s);
const STATES = ["off", "starting", "running", "FAULT"];
const done = async (out, text) => {
    await plc.write(M, out);           // what the machine does, into the PLC's memory
    const st = out.State !== undefined ? out.State : (out.AlarmCode ? 3 : out.Running ? 2 : io["Cmd/Run"] ? 1 : 0);
    node.status({ fill: ["grey", "yellow", "green", "red"][st], shape: "dot", text: `${STATES[st]}${text ? " · " + text : ""}` });
    return { topic: M, payload: out };
};
// ---- the machine ----
