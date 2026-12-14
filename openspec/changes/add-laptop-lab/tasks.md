# Tasks

## 1. Lab
- [x] 1.1 `$EMU_HOST` bind address for the ADS, CIP, FINS and S7CommPlus emulators
- [x] 1.2 `lab/plcsim`: emulators plus a python-snap7 S7 server, `/poke` and `/state` API, image
- [x] 1.3 `lab/nodered`: line model, Modbus TCP server, Sparkplug edge, setpoint read-back, commands, image
- [x] 1.4 `lab/config/gateway.json` and `lab/docker-compose.yml` (ports on 127.0.0.1)
- [x] 1.5 Verified natively: every protocol live, writes from OPC UA, REST and Sparkplug, MQTT commands
- [x] 1.6 Verified in Docker: the plcsim and Node-RED images, the compose network, a plcsim restart and every
  command in the docs page (the gateway ran from the native build in an Ubuntu image)
- [ ] 1.7 The lab with the gateway image built from `docker/Dockerfile` (needs the Alpine mirror)

- [x] 1.8 OPC UA Studio (web) as the optional `studio` profile, built from an opcua-studio checkout;
  verified in a browser: browse and monitor over OPC UA, Hub view with the server-side token

## 2. Docs
- [x] 2.1 `docs/deployment/laptop-lab.md`, sidebar, CHANGELOG
