// Vacuum calibration tank, Omron NX1P2: the pump pulls the vacuum to the setpoint (State 2 within
// 15 mbar). Faults: 201 vacuum lost (seal leak), 202 water level low.
const run = io["Cmd/Run"], sp = io["Set/Vacuum"] || -350;
s.vac = approach(s.vac || 0, run ? (fault === 201 ? -40 : sp) : 0, 60);
s.level = approach(s.level || 85, fault === 202 ? 18 : 85, 4);
const state = !run ? 0 : fault ? 3 : Math.abs(s.vac - sp) < 15 ? 2 : 1;
return await done({
    "State": state,
    "AlarmCode": fault,
    "Act/Vacuum": r(s.vac + (run ? noise(1.5) : 0)),
    "Act/WaterTemp": r(15 + (phys.lineSpeed || 0) * 0.3 + noise(0.1)),
    "Act/PumpLoad": r(run ? 35 + Math.abs(s.vac) * 0.1 + noise(1) : 0),
    "Act/WaterLevel": r(s.level + noise(0.3)),
}, `${r(s.vac, 0)} mbar`);
