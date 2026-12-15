// Caterpillar puller, CompactLogix: the line speed. Its actual speed moves the profile through
// the line (phys.lineSpeed, used by the machines downstream). Faults: 401 belt slip.
const run = io["Cmd/Run"];
const state = !run ? 0 : fault ? 3 : 2;
s.speed = approach(s.speed || 0, state === 2 ? io["Set/Speed"] : 0, 1.5);
const speed = Math.max(0, s.speed + (fault === 401 ? noise(0.8) : 0));
phys.lineSpeed = speed;
s.len = (s.len || 0) + speed / 60 * dt;
return await done({
    "State": state,
    "Act/Speed": r(speed + (speed > 0.1 ? noise(0.02) : 0)),
    "Act/Force": r(speed > 0.1 ? 3.5 + speed * 0.25 + noise(0.1) - (fault === 401 ? 2 : 0) : 0),
    "Act/Length": r(s.len, 3),
    "AlarmCode": fault,
}, `${r(speed, 2)} m/min`);
