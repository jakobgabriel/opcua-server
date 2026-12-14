# Tasks

## 1. Lab
- [x] 1.1 `$EMU_HOST` bind address for the ADS, CIP, FINS and S7CommPlus emulators; ADS `--symbols`, CIP `--tags`
- [x] 1.2 `lab/line.json`: the extrusion line, nine PLCs in six protocols, the UNS
- [x] 1.3 `lab/plcsim`: emulators plus python-snap7 S7 servers, `/vars`, `/poke`, `/power` API, image
- [x] 1.4 `lab/nodered`: a flow per machine, the Modbus PLCs, the head PLC's program, simulation actions, image (Node-RED 5)
- [x] 1.5 `lab/leitstand`: Leitstand, line dashboard and simulation pages (Dashboard 2.0), image (Node-RED 5)
- [x] 1.6 `lab/tools/gen_lab.py`: `config/gateway.json` and both `flows.json` from `line.json`, `--check`
- [x] 1.7 `lab/docker-compose.yml` (ports on 127.0.0.1, health checks)
- [x] 1.8 Verified natively and in Docker: the whole UNS good; start, setpoints, faults, reset; a machine
  PLC and the head PLC switched off and on; the Leitstand driven in a browser (the gateway ran from the
  native build in an Ubuntu image)
- [ ] 1.9 The lab with the gateway image built from `docker/Dockerfile` (needs the Alpine mirror)
- [x] 1.10 OPC UA Studio (web) as the optional `studio` profile, built from an opcua-studio checkout

## 2. Docs
- [x] 2.1 `docs/deployment/laptop-lab.md`, README, CHANGELOG
