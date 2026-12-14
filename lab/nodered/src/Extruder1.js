// Main extruder, Siemens S7-1500: four barrel zones heat to the melt temperature setpoint; the
// screw turns only when all zones are within 6 °C (State 2). Throughput follows screw speed.
// Faults: 101 melt pressure high, 102 heater zone 3 failure.
const run = io["Cmd/Run"], melt = io["Set/MeltTemp"] || 200;
const zsp = [melt - 25, melt - 15, melt - 5, melt];
s.z = s.z || [22, 22, 22, 22];
s.z = s.z.map((z, i) => approach(z, run && !(fault === 102 && i === 2) ? zsp[i] : 22, run ? 6 : 1.5) + noise(0.1));
const hot = s.z.every((z, i) => Math.abs(z - zsp[i]) < 6);
const state = !run ? 0 : fault ? 3 : hot ? 2 : 1;
s.rpm = approach(s.rpm || 0, state === 2 ? io["Set/ScrewSpeed"] : 0, 10);
s.melt = approach(s.melt || 22, s.z[3] + s.rpm * 0.08, 5);
const thr = s.rpm > 0.2 ? s.rpm * 2.2 * (1 + noise(0.01)) : 0;
phys.ext1 = thr;
const heat = s.z.reduce((p, z, i) => p + (run && z < zsp[i] - 2 ? 9 : run ? 3 : 0), 0);
return await done({
    "State": state,
    "Act/ScrewSpeed": r(s.rpm + (s.rpm > 0.2 ? noise(0.1) : 0)),
    "Act/MeltTemp": r(s.melt + noise(0.2)),
    "Act/MeltPressure": r(s.rpm > 0.2 ? 90 + s.rpm * 2.1 + noise(1.5) + (fault === 101 ? 150 : 0) : 0),
    "Barrel/Zone1": r(s.z[0]), "Barrel/Zone2": r(s.z[1]), "Barrel/Zone3": r(s.z[2]), "Barrel/Zone4": r(s.z[3]),
    "Act/MotorLoad": r(s.rpm > 0.2 ? 18 + s.rpm * 0.9 + noise(0.8) : 0),
    "Act/Throughput": r(thr),
    "Act/Power": r(heat + s.rpm * 0.55),
    "AlarmCode": fault,
}, `${r(s.rpm, 1)} rpm, ${r(s.melt, 1)} °C`);
