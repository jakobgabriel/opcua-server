# Industrial robots: KUKA, ABB, FANUC, Yaskawa, UR and others

Which interfaces the controllers of industrial robots have, and how their data gets to OPC UA through the
gateway. Mobile robots and humanoids have [their own page](mobile-robots.md).

:::note Investigation, December 2026

No connector on this page is built yet. The websites of the robot makers and of the OPC Foundation could not be opened
during the investigation. What is said about products comes from search excerpts of manuals, product pages and
articles; the column *Basis* and the text say where sources contradict each other. The protocols of KUKAVARPROXY and
RTDE were read in published source code or its documentation. Nothing was tried on a real robot.

:::

## Recommendation

| Step | What | Why | Effort |
|---|---|---|---|
| 1 | Use the robot's **own OPC UA server** with the [`opcua` connector](connectors.md#opcua) wherever the option can be bought | Works today, is supported by the maker, and several makers offer the [Robotics model](#the-common-model-opc-40010). Nothing to build | — |
| 2 | A [`kuka` connector](#a-kuka-connector) for KR C4 and KR C5 without that option | Many older KUKA cells have no OPC UA licence; the protocol is small and known | S |
| 3 | A `rtde` connector for **Universal Robots** | The maker publishes the protocol and a client under a BSD licence, the robot pushes values by itself, and there is a simulator to test with | S |
| 4 | A `hses` connector for **Yaskawa** | One UDP protocol across several controller generations | S |
| 5 | FANUC, ABB, Denso, Kawasaki and others | Only for a concrete robot without OPC UA: first try Modbus TCP or REST | — |

Steps 2 to 4 are separate [modules](connector-modules.md). Read-only first; writing only through a
[write policy](plc-writes.md). The proposal for step 2 is `openspec/changes/add-kuka-connector`.

**Often no robot interface is needed at all.** The cell's PLC exchanges the program number, state and faults with the robot
already. If that is enough, read the PLC with one of the [PLC connectors](connectors.md).

## Interfaces by maker

| Maker | OPC UA server | Other ways | Basis |
|---|---|---|---|
| **KUKA** KR C4, KR C5 | option KUKA.DeviceConnector (OPC UA and MQTT), port 4840, or the older KUKA.OPC UA | [see below](#kuka) | KUKA manuals and product page (excerpts) |
| **ABB** OmniCore | embedded, from RobotWare 7.8 with option 3154-1 *IoT Data Gateway*; off by default. The manual's excerpt names port 4880 | Robot Web Services 2.0 (HTTPS, WebSocket subscriptions) | ABB manual (excerpts) |
| **ABB** IRC5 | the PC program *IoT Gateway* | Robot Web Services 1.0 with digest authentication, which the [`rest` connector](connectors.md#rest) does not have yet | ABB release notes, forum |
| **FANUC** R-30iB Plus | option; sources name different numbers (J997, R553, R558) and ports (4880 with the path `/FANUC/NanoUaServer`, or 4840). Ask for the option and look at the controller | Modbus TCP on port 502, EtherNet/IP, SNPX | third parties, contradictory |
| **Yaskawa** YRC1000 and others | paid option with the Robotics model, port 16448 | High Speed Ethernet Server (HSES): UDP 10040, files 10041 | Yaskawa manuals (excerpts) |
| **Universal Robots** | an add-on (URCap) from a third party | RTDE on 30004, Dashboard Server on 29999, Modbus TCP on 502; PolyScope X: a REST API in place of the Dashboard Server | RTDE: UR's source code; the rest UR guide excerpts and third parties |
| **Stäubli** CS9 | option | — | product page (excerpt) |
| **Denso** RC8, RC9 | option for RC8 | b-CAP on TCP 5007 | Denso manuals (excerpts) |
| **Kawasaki** F series | listed as an option by one third party | AS terminal over Telnet | not confirmed |
| **Mitsubishi** MELFA | nothing found | Modbus TCP according to a bulletin's title | not confirmed |
| **Doosan** | nothing found | Modbus TCP; the maker's documents disagree on whether the robot can be a server | not confirmed |
| **Epson**, **Techman** | nothing found | Modbus TCP according to an overview by a third party | not confirmed |

What does not belong into a gateway: the motion interfaces (KUKA RSI, ABB EGM, FANUC Stream Motion, UR's
`servoj`). They want an answer every few milliseconds, and a late one stops the robot. The same goes for
**safety signals**: emergency stop, protective stop and enabling are wired or go over a safety protocol, never
through a gateway. Their *state* may be shown.

## KUKA

| Interface | What it is | For the gateway |
|---|---|---|
| **KUKA.DeviceConnector** 2.1 | OPC UA server and MQTT for KSS 8.3 to 8.7. Up to 60 OPC UA connections. A KUKA presentation says that the data follow the Robotics model | **First choice**: `opcua` or `mqtt` connector |
| KUKA.OPC UA 2.0 | the predecessor, for KSS 8.5 and 8.6; shows KRL variables. Cannot be installed next to the DeviceConnector | `opcua` connector |
| **KUKAVARPROXY**, C3 Bridge | a program by third parties that runs in the controller's Windows and gives access to KRL variables on TCP 7000, without a KUKA option | the proposed connector |
| EthernetKRL | option: the robot program itself exchanges XML over TCP | no: needs code in every robot program |
| RSI | option: motion correction in real time over UDP | no |
| Fieldbuses (PROFINET, EtherCAT, EtherNet/IP) | signals to the cell's PLC | read the PLC |
| iiQKA.OS2 on KR C5 | the new operating system | no document about its OPC UA interface was found: ask KUKA |

### A `kuka` connector

**Kind `kuka`**, an own C module that speaks the KUKAVARPROXY protocol:

```text
request:  id (2)  length (2)  mode (1: 0 read, 1 write)  name length (2)  name  [value length (2)  value]
reply:    id (2)  length (2)  mode (1)  value length (2)  value  tail (3: 00 01 01 good, 00 00 00 error)
```

Numbers are big-endian, names and values are text. The tail is given as `011` and `000` in the source, which has to be
checked against the program. The C3 Bridge keeps this format and adds messages of its own.

| | |
|---|---|
| Config | `host`, `port` (7000), `timeout_ms`, `poll_interval_ms`, `reconnect` |
| Address | the KRL variable with an optional member and type: `$OV_PRO`, `$AXIS_ACT.A1`, `MYDATA[3].COUNT:int32`, `$MODE_OP:string` |
| Structures | the reply is text such as `{E6AXIS: A1 0.0, A2 -90.0, …}`. All points of the same variable are filled from one read |
| `read`, `subscribe` | polled, one variable per request; the message id matches reply and request |
| `write` | refused unless a [write policy](plc-writes.md) allows the address. Stricter than the other kinds, which accept every write without one |
| `browse` | not in the protocol; a short list of usual system variables, else declared points |
| Quality | tail says error: `bad` for that address. No connection: reconnect with back-off |

**Read this before using it:**

- **No login and no encryption.** Who reaches port 7000 can read and *write* every variable, also `$OV_PRO` or an output.
  The port must be reachable for the gateway only, by a firewall in front of the robot.
- **A foreign program on the controller.** Ask the cell's builder and KUKA about warranty and the safety acceptance first.
- **It is slow.** One variable per round trip, and the program shares the controller's PC. Tens of variables a
  second is a careful start; the real limit has to be measured.

## Universal Robots: RTDE

The client opens TCP 30004, agrees on a protocol version, sends the list of values it wants and a rate, and
the robot then pushes one package per period: up to 500 Hz on e-Series, 125 Hz on CB3. A gateway needs 1 to 10.

- Every package: length (2 bytes, big-endian, with the header) and type (1 byte): `V` version, `O` outputs, `I` inputs,
  `S` start, `P` pause, `U` data, `M` text.
- Useful outputs (names to be checked in UR's guide): `robot_mode`, `safety_status`, `runtime_state`, `actual_q`, `actual_TCP_pose`,
  `actual_current`, `joint_temperatures`, `speed_scaling` and the general registers a program can fill.
- RTDE has to be switched on in the robot's security settings.
- Inputs belong to one client at a time. The connector should not claim any unless writing is configured.

`subscribe` fits this as it is: one connection, one recipe with all points, no polling.

## Yaskawa: HSES

UDP 10040 answers requests for status, alarms, job, position, I/O and variables (commands 0x70 to 0x7E); the plural
commands (0x300 to 0x306) read several values at once. The same protocol starts jobs (0x86) and switches hold and servo
power (0x83). Those two **must not exist in a data connector**, not even with a write policy. The published clients
were tried by their authors on a YRC1000 and a YRC1000micro only; the layout of the header and each command has to be
taken from Yaskawa's manual.

## The common model: OPC 40010

*OPC UA for Robotics* gives robots of all makers the same shape: a `MotionDeviceSystem` with

- `MotionDevices`: maker, model, serial number, axes with position, power trains, load;
- `Controllers`: software, user, `TaskControls` with program name and execution mode;
- `SafetyStates`: operational mode, emergency stop, protective stop.

So an MES can read a KUKA and a Yaskawa alike, and the gateway can give a robot *without* such a server that shape.

| Version | Content | In this server |
|---|---|---|
| 1.01.2 (2021) | reading only, no methods | **tried: loads** through [`POST /nodesets`](nodesets.md) after the DI nodeset (248 nodes) |
| 1.02 (September 2025) | adds methods such as `LoadByName`, `Start`, `Stop` | not tried. It requires the base model 1.05.03 and the nodesets DI 1.04 and IA 1.01.4; the open62541 in use carries 1.05.02 |

A nodeset brings the types. The robot itself is a second, small nodeset with an instance, whose variables are
filled by routes to the built-in `local` connector. That way is available today, but it has not been tried with this model.
A connector's bridge could later create the instance by itself.

Starting a robot over OPC UA needs more than a method: remote mode, a released cell and a person responsible. The gateway
should not offer it before there is a concrete case with a risk assessment.

## Open questions

1. Which robots are there: maker, controller, software version, and which options are licensed?
2. Is the state from the cell's PLC enough, or are axis values, currents and temperatures wanted?
3. For KUKA: may a program be installed on the controller?
4. Is a robot or a maker's simulator available for a test?

## Sources

- KUKA: [DeviceConnector 2.1, product](https://my.kuka.com/s/product/kukadeviceconnector-21/01t1i000000AR0PAAW?language=en_US),
  [manual](http://alvarestech.com/temp/kuka/KUKA_DeviceConnector_21_en.pdf),
  [overview 2024](https://www.scribd.com/document/806582734/SW-PPT-KUKA-DeviceConnector-EN-external),
  [KUKA.OPC UA 2.0](https://www.opclabs.com/media/kunena/attachments/717/KST_OPC_UA_20_en.pdf),
  [KR C5 with iiQKA.OS2](https://www.kuka.com/en-de/products/robot-systems/robot-controllers/kr-c5_robot_controller).
- KUKAVARPROXY: [OpenKuka/KukavarProxy](https://github.com/OpenKuka/KukavarProxy) (read),
  [C3 Bridge protocol](http://c3.ulsu.tech/protocol/latest/),
  [comparison of KUKA interfaces, IFAC 2020](https://tomgra.folk.ntnu.no/papers/Arbo_IFAC_WC_2020.pdf).
- ABB: [Embedded OPC UA Server](https://search.abb.com/library/Download.aspx?DocumentID=3HAC085436-001&LanguageCode=en&DocumentPartId=&Action=Launch),
  [IoT Gateway release notes](https://www.scribd.com/document/618349414/Release-Notes-IoT-Gateway-1-2-1),
  [Robot Web Services](https://underautomation.com/abb/documentation/rws).
- FANUC: [MachineMetrics guide](https://docs.machinemetrics.com/docs/machine-connectivity/focas/robot/),
  [Cybertech R-30iB](https://doc.cybertech.swiss/runtime/Manuals/HumanOS.UHAL.OpcUaControl/FanucRobotR30iB/),
  [RoboVigil guide](https://robovigil.com/machine-guides/connecting-fanuc-robots-robovigil-opc-ua-guide/).
- Yaskawa: [OPC UA server](https://knowledge.motoman.com/hc/en-us/articles/24393065124114-OPCUA-Server-on-Yaskawa-Motoman-Controllers),
  [its installation manual](https://www.scribd.com/document/838700281/189623-1CD),
  [Ethernet functions](https://www.motoman.com/getmedia/05801eba-f31a-4360-b67b-a0d624f579df/175837-1CD),
  clients [yrcom](https://github.com/CMOSBK/yrcom) and [moto-hses](https://github.com/masayuki-kono/moto-hses) (read).
- Universal Robots: [RTDE guide](https://docs.universal-robots.com/tutorials/communication-protocol-tutorials/rtde-guide.html),
  [RTDE client](https://github.com/UniversalRobots/RTDE_Python_Client_Library) (read),
  [REST and other ports](https://underautomation.com/universal-robots/documentation/connect).
- Others: [Stäubli CS9](https://www.staubli.com/us/en/robotics/products/robot-controllers/cs9-robot-controller.html),
  [Denso b-CAP for RC9](http://eidtech.dyndns-at-work.com/support/RC9_Manual/img/010328/b-CAP_Guide_RC9_en.pdf),
  [Denso RC8 OPC UA option](https://github.com/DENSO-2DLab/RC8_Option-OPC_UA_Server),
  [Doosan Modbus manual](https://cobot-smx.jp/info/wp-content/uploads/2023/08/Doosan_Robotics_Modbus_Manual_ENG_v1_2_Final.pdf),
  [Mitsubishi MELFA bulletins](https://www.mitsubishielectric.com/fa/download/techinfo/search.page?mode=techinfo&kisyu=%2Frobot&c1=S%2FW+Update&c2=RT+ToolBox3&c3=&c4=2),
  [overview of makers and protocols](https://foundrynet.io/protocols/modbus-tcp.html).
- OPC Foundation: [OPC 40010-1](https://reference.opcfoundation.org/specs/OPC-40010-1/full),
  [Robotics nodeset](https://github.com/OPCFoundation/UA-Nodeset/tree/latest/Robotics) (read).
