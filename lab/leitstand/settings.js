// Node-RED settings of the laptop lab's Leitstand: the control room and the line dashboard
// (FlowFuse Dashboard 2.0 at /dashboard). It reaches the line only through the UNS on opcua-server,
// over OPC UA. The editor has no login: the compose file publishes it on 127.0.0.1 only.
module.exports = {
    flowFile: require("path").join(__dirname, "flows.json"),   // the lab's flows, not /data: a rebuild brings the repository's
    flowFilePretty: true,
    credentialSecret: false,
    uiPort: process.env.PORT || 1880,
    uiHost: process.env.HOST || "0.0.0.0",   // Node-RED 5 listens on localhost only by default; the container needs all
    functionGlobalContext: {
        uns: require("./lib/uns.js"),   // OPC UA client to the UNS
        line: require("./line.json"),   // the line model: machines, PLCs, variables
    },
    functionExternalModules: false,
    diagnostics: {enabled: false},
    telemetry: {enabled: false},
    editorTheme: {projects: {enabled: false}, tours: false},
    logging: {console: {level: "info", metrics: false, audit: false}},
};
