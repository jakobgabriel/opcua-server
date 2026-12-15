// The simulation's own controls (not part of the line): POST /sim/action
//   {"machine": "Puller", "action": "fault", "code": 401} | {"machine": "Puller", "action": "clear"}
//   {"action": "rollchange"} (a new foil roll on the lamination) | {"action": "bladechange"} (cutter)
//   {"machine": "Cutter", "action": "power", "on": false}: the machine's PLC goes off the network
const plc = global.get("plc"), LINE = plc.line;
const b = msg.payload || {};
const faults = global.get("faults") || {};
const phys = global.get("phys") || {};
msg.statusCode = 200;
if (b.action === "fault" && LINE.plcs[b.machine] && b.machine !== "Head" && Number.isInteger(b.code)) faults[b.machine] = b.code;
else if (b.action === "clear" && LINE.plcs[b.machine]) delete faults[b.machine];
else if (b.action === "clearall") Object.keys(faults).forEach((k) => delete faults[k]);
else if (b.action === "power" && LINE.plcs[b.machine]) {
    try {
        await plc.power(b.machine, !!b.on);
    } catch (e) {
        msg.statusCode = 502; msg.payload = { error: e.message }; return msg;
    }
}
else if (b.action === "rollchange") phys.rollChange = true;
else if (b.action === "bladechange") phys.bladeChange = true;
else { msg.statusCode = 400; msg.payload = { error: "machine and action fault|clear|clearall|power|rollchange|bladechange" }; return msg; }
global.set("faults", faults);
global.set("phys", phys);
node.status({ text: Object.entries(faults).map(([m, c]) => `${m} ${c}`).join(", ") || "no faults" });
msg.payload = { faults, done: `${b.action} ${b.machine || ""}`.trim() };
return msg;
