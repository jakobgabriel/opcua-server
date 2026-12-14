// Node-RED settings of the laptop lab. The editor has no login: the compose file publishes it on
// 127.0.0.1 only. See docs/deployment/laptop-lab.md.
module.exports = {
    flowFile: "flows.json",
    flowFilePretty: true,
    credentialSecret: false,
    uiPort: process.env.PORT || 1880,
    // modbus-serial (ISC) gives the "Capper Modbus server" function its Modbus TCP server
    functionGlobalContext: {
        modbusSerial: require(require.resolve("modbus-serial", {paths: [process.cwd(), __dirname]})),
    },
    functionExternalModules: false,
    diagnostics: {enabled: false},
    telemetry: {enabled: false},
    editorTheme: {projects: {enabled: false}, tours: false},
    logging: {console: {level: "info", metrics: false, audit: false}},
};
