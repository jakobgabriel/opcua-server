// Bundling and packaging, S7-1200: takes the cut pieces, rejects the ones out of tolerance and
// straps a bundle every Set/PiecesPerBundle. Faults: 701 strapping head error.
const run = io["Cmd/Run"], per = Math.max(1, io["Set/PiecesPerBundle"] || 12);
const state = !run ? 0 : fault ? 3 : 2;
s.seenCuts = s.seenCuts === undefined ? (phys.cuts || 0) : s.seenCuts;
s.seenOot = s.seenOot === undefined ? (phys.oot || 0) : s.seenOot;
s.bundles = s.bundles || 0; s.inBundle = s.inBundle || 0; s.pieces = s.pieces || 0; s.rejects = s.rejects || 0;
const pieces = (phys.cuts || 0) - s.seenCuts, bad = (phys.oot || 0) - s.seenOot;
if (state === 2 || !run) {   // stopped by a fault: the pieces wait on the table
    s.seenCuts += pieces; s.seenOot += bad;
    s.pieces += pieces; s.rejects += bad;
    s.inBundle += pieces - bad;
    while (s.inBundle >= per) { s.inBundle -= per; s.bundles++; }
}
return await done({
    "State": state,
    "Count/Bundles": s.bundles,
    "Count/InBundle": s.inBundle,
    "Count/Pieces": s.pieces,
    "Count/Rejects": s.rejects,
    "AlarmCode": fault,
}, `${s.bundles} bundles`);
