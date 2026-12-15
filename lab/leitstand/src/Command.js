// The Leitstand's commands: only into the head PLC, only its writable variables, over OPC UA.
// msg.payload {"name": "Cmd/Start", "value": true} or {"writes": [{name, value}, ...]}
const uns = global.get("uns"), LINE = global.get("line");
const head = LINE.plcs.Head.vars;
const list = msg.payload && msg.payload.writes ? msg.payload.writes : [msg.payload || {}];
const done = [], failed = [];
for (const w of list) {
    if (!head[w.name] || !head[w.name].writable) { failed.push(`${w.name}: not a writable variable of the head PLC`); continue; }
    try {
        await uns.write(`${LINE.uns}/Head/${w.name}`, w.value);
        done.push(`${w.name} = ${w.value}`);
    } catch (e) {
        failed.push(`${w.name}: ${e.message}`);
    }
}
node.status({ fill: failed.length ? "red" : "green", shape: "dot", text: (failed[0] || done.join(", ")).slice(0, 60) });
return { payload: failed.length ? `Not sent: ${failed.join("; ")}` : `Sent to the head PLC: ${done.join(", ")}` };
