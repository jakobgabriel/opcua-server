// Node-RED settings of the laptop lab's machine simulation (the extrusion line's machines and the
// head PLC's program). The editor has no login: the compose file publishes it on 127.0.0.1 only.
// See docs/deployment/laptop-lab.md.
module.exports = {
    flowFile: require("path").join(__dirname, "flows.json"),   // the lab's flows, not /data: a rebuild brings the repository's
    flowFilePretty: true,
    credentialSecret: false,
    uiPort: process.env.PORT || 1880,
    uiHost: process.env.HOST || "0.0.0.0",   // Node-RED 5 listens on localhost only by default; the container needs all
    functionGlobalContext: {
        plc: require("./lib/plc.js"),   // the machines' PLC I/O (plcsim, and the two Modbus servers)
        uns: require("./lib/uns.js"),   // OPC UA client to the UNS on opcua-server (the head PLC's program)
    },
    functionExternalModules: false,
    diagnostics: {enabled: false},
    telemetry: {enabled: false},
    editorTheme: {projects: {enabled: false}, tours: false},
    logging: {console: {level: "info", metrics: false, audit: false}},
};
