// Co-extruder, Siemens S7-1200 G2 over S7CommPlus: a small extruder for the colour stripe. It has
// no state word, only Running and AlarmCode. Faults: 111 motor overtemperature.
const run = io["Cmd/Run"];
s.melt = approach(s.melt || 22, run ? 205 : 22, run ? 6 : 1.5);
const running = !!run && !fault && s.melt > 195;
s.rpm = approach(s.rpm || 0, running ? io["Set/ScrewSpeed"] : 0, 5);
const thr = s.rpm > 0.1 ? Math.round(s.rpm * 600 * (1 + noise(0.02))) : 0;   // g/h
phys.ext2 = thr / 1000;
return await done({
    "Running": running,
    "Act/ScrewSpeed": r(s.rpm),
    "Act/MeltTemp": r(s.melt + noise(0.2)),
    "Act/Throughput": thr,
    "AlarmCode": fault,
}, `${r(s.rpm, 1)} rpm`);
