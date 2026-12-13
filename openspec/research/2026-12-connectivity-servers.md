# Lessons from Kepware, Softing, Ignition and HighByte (December 2026)

How established connectivity servers are built, what went wrong for them, and what it means for
this gateway. The proposals `add-gateway-health-nodes`, `add-telemetry-store-and-forward`,
`add-address-quarantine`, `add-point-import-export`, `add-poll-rate-groups`,
`add-write-coalescing`, `add-simulated-connectors`, `add-opcua-aggregation-bridge`,
`add-plc-connection-budget`, `add-opcua-redundancy` and `add-connector-selection` come from it.

Sources are vendor help pages, datasheets, advisories and community posts (listed at the end).
Internals that no source documents are described by observable behaviour only.

## How they are built

**Kepware** (KEPServerEX, Kepware Server, Kepware Edge; sold by PTC to TPG, closed March 2026)

- One runtime with drivers as plug-ins, licensed per driver. Project tree Channel → Device →
  Tag group → Tag.
- One communication thread per channel; the devices of a channel are polled one after another.
  PTC advises one device per channel; an offline PLC delayed the others on its channel by 40 s
  in one support case.
- Scan modes: polling driven by client subscriptions by default ("respect client-specified scan
  rate"), with scan floors, fixed rates and per-tag rates to protect devices.
- Auto-demotion: after a number of timeouts a device is taken off scan for a period (default
  10 s), its tags are bad, and writes can be discarded. Off by default.
- Writes: "write only latest value" (not for Booleans) and a duty cycle of writes per read
  (default 10).
- Diagnostics as tags: `_System._Error`, `_Enabled`, `_AutoDemoted` and statistics tags per
  device, browsable by every client.
- Configuration API (REST) is configuration only; live values need the IoT Gateway plug-in,
  whose MQTT agent drops data when its buffer is full. Store-and-forward exists for ThingWorx.
- Siemens: S7comm (PUT/GET) and, since 6.11, the S7 Plus driver with symbolic access to
  optimized blocks and automatic tag generation. The TIA Portal Exporter ended at TIA V16.
- Security: critical CVEs in its OPC UA engine (2020: CVE-2020-27263/27265/27267; 2022:
  CVE-2022-2848, ZDI-22-1454; 2023: CVE-2023-3825), which also affected Rockwell KEPServer
  Enterprise, GE Industrial Gateway Server and TOP Server, built on the same engine.

**Softing**

- dataFEED OPC Suite (Windows): device connectors, processing, OPC UA tunnel, IT/cloud
  connectors (MQTT, REST), data logging; store-and-forward for OPC, MQTT and REST. The Siemens
  server reads optimized blocks symbolically without PLC program changes.
- Containers per protocol family (edgeConnector Siemens: up to 20 PLCs; end of support
  20 Sep 2026).
- edgeAggregator / Secure Integration Server: up to 100 OPC UA servers aggregated into up to 50
  virtual namespaces; 25 endpoints, each with its own certificate and users; filtering down to
  items; IP allow lists; DoS detection on authentication. A standardized address space since 2025.

**Ignition**: tag groups with leased mode (fast rate while a client watches) and driven mode
(fast rate while a condition holds). Polled or subscribed OPC data modes.

**HighByte Intelligence Hub**: a modelling layer (models, instances, flows) above a connectivity
layer such as Kepware; sold on Siemens Industrial Edge through a partnership.

## Where this gateway stands

| Topic | Them | Here |
|---|---|---|
| Fault isolation | thread per channel, shared channels block | one I/O thread per connector (one PLC per connector) |
| Unresponsive device | auto-demotion, off by default | reconnect backoff per connector, quality with `status_detail`, `source_loss` |
| API | config REST only, values via another plug-in | one REST/SSE/WebSocket API for config and values; live config keys |
| Siemens optimized blocks | separate licensed driver | `s7plus` in-house with TLS, online browse, structs, `expand` |
| Hostile input | critical engine CVEs | fuzzing, sanitizers and chaos runs in CI |
| Deployment | Windows first | one container, Helm, Kustomize, read-only root filesystem |

## Lessons

1. Isolate devices: one PLC per connector, never many PLCs behind one thread.
2. Client-driven polling saves PLC load but hands the rate to the clients; keep a floor.
3. Health must be visible where operators look: in the OPC UA address space.
4. Buffer telemetry, never commands: replay telemetry in order with source timestamps; never
   replay a setpoint late.
5. Do not depend on exporters tied to an engineering-tool version; read symbols online or from
   sources.
6. Third-party protocol libraries are attack surface (Kepware's engine CVEs; snap7's reply
   lengths, see `ci/snap7-bounds.patch`).
7. Products churn (edgeConnector end of support, Kepware's sale): stable NodeIds and config
   formats matter more than features.
8. Keep connectivity and modelling apart: bridges move and name data; business models belong
   to the layer above.

## Sources

- PTC blog, single communication channel: https://www.ptc.com/en/blogs/iiot/single-communication-channel-optimizations-and-differences
- PTC CS292754: https://www.ptc.com/en/support/article/CS292754
- Kepware write optimizations: https://support.ptc.com/help/kepware/drivers/en/kepware/drivers/channel-properties-write-optimizations_7.html
- TOP Server scan modes: https://softwaretoolbox.com/blog/differentiating-top-server-device-scan-modes
- PTC CS313389 (scan rate, floor): https://www.ptc.com/en/support/article/cs313389
- TOP Server auto-demotion: https://products.softwaretoolbox.com/top-server/auto-demotion
- Kepware tag management: https://support.ptc.com/help/kepware/kepware_server/en/kepware/server/tag-management.html
- Kepware Configuration API: https://support.ptc.com/help/kepware/kepware_server/en/kepware/server/config-api-service.html
- Kepware OPC UA project properties: https://support.ptc.com/help/kepware/features/en/kepware/server/project-properties-opc-ua.html
- Kepware IoT Gateway: https://ptc.com/en/store/kepware/advanced-plug-ins/iot-gateway
- Kepware S7 Plus Ethernet: https://www.ptc.com/en/store/kepware/drivers/siemens-s7-plus-ethernet
- TIA exporter and V17: https://community.ptc.com/kepware-396/tia-portal-exporter-does-not-support-tia-v17-124804
- Claroty CVE-2022-2848: https://claroty.com/team82/disclosure-dashboard/cve-2022-2848
- CISA ICSA-20-352-02: https://us-cert.cisa.gov/ics/advisories/icsa-20-352-02
- SecurityWeek on KEPServerEX flaws: https://www.securityweek.com/critical-kepserverex-flaws-can-put-attackers-powerful-position-ot-networks/amp/
- TPG acquisition: https://www.ptc.com/en/about/tpg-to-acquire-ptcs-industrial-connectivity-and-iot-businesses
- Softing edgeConnector Siemens: https://industrial.softing.com/products/docker/edgeconnector-siemens.html
- Softing edgeConnector datasheet: https://industrial.softing.com/uploads/softing_downloads/edgeConnector_D__EN_260415_120.pdf
- Softing dataFEED OPC Suite Extended: https://industrial.softing.com/uploads/softing_downloads/dataFEEDOpcSuiteExtended_D_EN_251022_300.pdf
- Softing edgeAggregator: https://industrial.softing.com/uploads/softing_downloads/edgeAggregator_D_EN_260415_150.pdf
- Softing Secure Integration Server: https://industrial.softing.com/uploads/softing_downloads/SIS_D_EN_260415_230.pdf
- Ignition tag groups: https://docs.inductiveautomation.com/docs/8.1/platform/tags/tag-groups
- Siemens and HighByte: https://press.siemens.com/global/en/pressrelease/siemens-and-highbyte-partner-industrial-data-operations-scale-industrial-ai
