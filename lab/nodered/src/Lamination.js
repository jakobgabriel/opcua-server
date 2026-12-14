// Online lamination, Modicon M241 (Modbus TCP, served by this Node-RED): laminates foil onto the
// profile at web speed and tension. The foil roll runs out. Faults: 501 web break, 502 foil roll
// empty (the "roll change" action puts a new roll in).
const run = io["Cmd/Run"];
if (s.foil === undefined || phys.rollChange) { s.foil = 2500; phys.rollChange = false; }
const empty = s.foil <= 0;
const code = fault || (run && empty ? 502 : 0);
const state = !run ? 0 : code ? 3 : 2;
s.web = approach(s.web || 0, state === 2 ? io["Set/WebSpeed"] : 0, 1.5);
s.tension = approach(s.tension || 0, state === 2 && s.web > 0.1 ? io["Set/Tension"] : 0, 40);
s.roller = approach(s.roller || 22, run ? 65 : 22, 1.5);
s.foil = Math.max(0, s.foil - s.web / 60 * dt);
return await done({
    "State": state,
    "Act/WebSpeed": r(s.web),
    "Act/Tension": r(s.tension + (s.tension > 1 ? noise(1.5) : 0), 1),
    "Act/RollerTemp": r(s.roller + noise(0.1), 1),
    "Act/FoilLeft": Math.round(s.foil),
    "AlarmCode": code,
}, `${Math.round(s.foil)} m foil left`);
