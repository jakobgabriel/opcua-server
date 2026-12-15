// Spray cooling bath, WAGO PFC200 (Modbus TCP, served by this Node-RED): the pump brings the flow
// up, the chiller holds the water temperature; the profile leaves warmer the faster the line runs.
// Faults: 301 pump overload.
const run = io["Cmd/Run"], sp = io["Set/WaterTemp"] || 14;
s.flow = approach(s.flow || 0, run && fault !== 301 ? 12.5 : 0, 4);
const load = ((phys.ext1 || 0) + (phys.ext2 || 0)) * 0.012;
s.water = approach(s.water || 18, (run ? sp : 18) + load, 0.5);
const speed = phys.lineSpeed || 0;
const state = !run ? 0 : fault ? 3 : s.flow > 10 ? 2 : 1;
return await done({
    "State": state,
    "Act/WaterTemp": r(s.water + noise(0.05), 1),
    "Act/Flow": r(s.flow + (run ? noise(0.1) : 0), 1),
    "Act/ProfileTemp": r(speed > 0.2 ? 26 + speed * 2.4 + noise(0.3) : s.water, 1),
    "Act/PumpPower": r(s.flow * 0.35, 1),
    "AlarmCode": fault,
}, `${r(s.water, 1)} °C, ${r(s.flow, 1)} m³/h`);
