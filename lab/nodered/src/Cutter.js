// Flying saw, Micro850: cuts the profile to length while it moves at the line speed. The cut is
// as exact as the saw's speed sync (Set/LineSpeed from the head PLC against the real speed) and the
// blade allow: out of ±3 mm is a reject. Faults: 601 saw blade jam (the "blade change" action
// renews the blade).
const run = io["Cmd/Run"], len = Math.max(500, io["Set/CutLength"] || 6000);
const speed = phys.lineSpeed || 0;
const state = !run ? 0 : fault ? 3 : 2;
s.cuts = s.cuts || 0; s.oot = s.oot || 0; s.wear = s.wear || 0; s.acc = s.acc || 0; s.last = s.last || 0;
if (phys.bladeChange) { s.wear = 0; phys.bladeChange = false; }
if (state === 2) {
    s.acc += speed * 1000 / 60 * dt;
    while (s.acc >= len) {
        s.acc -= len;
        const sync = Math.abs((io["Set/LineSpeed"] || 0) - speed) * 4;
        const dev = noise(0.8 + s.wear * 0.05 + sync);
        s.last = len + dev;
        s.cuts++;
        phys.cuts = (phys.cuts || 0) + 1;
        if (Math.abs(dev) > 3) { s.oot++; phys.oot = (phys.oot || 0) + 1; }
        s.wear = Math.min(100, s.wear + 0.15);
    }
}
return await done({
    "State": state,
    "Count/Cuts": s.cuts,
    "Count/OutOfTol": s.oot,
    "Act/LastLength": r(s.last, 1),
    "Act/BladeWear": r(s.wear, 1),
    "AlarmCode": fault,
}, `${s.cuts} cuts`);
