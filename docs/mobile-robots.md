# Mobile robots and humanoids

How driverless transport vehicles (AGV), autonomous mobile robots (AMR) and humanoid robots exchange data, and what
of it the gateway can bring to OPC UA. Robots with a fixed base have [their own page](robots.md).

:::note Investigation, December 2026

Nothing on this page is built yet, except where it says *tried*. VDA 5050 3.0.1 was read in its published schemas and in
parts of its text, Unitree's message definitions in its repository. The other statements come from search excerpts of articles
and vendor pages, most of which could not be opened. Reports about humanoids are largely the makers' own.

:::

## Recommendation

| Step | What | Why | Effort |
|---|---|---|---|
| 1 | [Several values from one MQTT message](#what-works-today) (`fields`) in `mqtt-to-opcua` | Today a bridge takes one value from a JSON message. A VDA 5050 state has about twenty worth showing. Helps with every other JSON payload too | S |
| 2 | A [`vda5050-to-opcua` bridge](#a-vda5050-to-opcua-bridge) | One interface for vehicles of many makers; knows connection, errors and loads, and versions 2 and 3 | M |
| 3 | Fleet managers by their REST API, with a `rest-to-opcua` bridge | For fleets without VDA 5050, and for orders and missions, which VDA 5050 does not show as such | M |
| 4 | Humanoids: **nothing of their own**. The maker's fleet platform by REST or webhook, a robot with ROS 2 by a small node that publishes to MQTT | There is no common interface yet, and few robots | — |
| — | Being a fleet manager: orders, traffic, maps | A product of its own with responsibility for safety on the floor | not planned |

The proposal for step 1 is `openspec/changes/add-mqtt-bridge-fields`.

The gateway's part is to **watch and to report**, not to drive. An MES gives its transport order to the fleet manager.

## VDA 5050

The interface between a fleet manager ("master control") and vehicles of different makers: JSON over MQTT, published by the German
associations VDA and VDMA, with schemas under the MIT licence.

```text
vda5050/v3/<manufacturer>/<serialNumber>/<topic>        e.g. vda5050/v3/KIT/0001/state
```

| Topic | From | Content |
|---|---|---|
| `connection` | vehicle, retained, also as last will | `ONLINE`, `OFFLINE`, `HIBERNATING`, `CONNECTION_BROKEN` |
| `state` | vehicle | the useful part, see below |
| `visualization` | vehicle, optional | position and planned path, more often |
| `factsheet` | vehicle | type, size, speed, maximum load, supported actions |
| `responses` | fleet manager, optional | answers to requests, new in 3.0 |
| `order`, `instantActions`, `zoneSet` | fleet manager | the route as nodes and edges, actions at once, zones |

`state` always has: order and last node, `driving`, `operatingMode`, `powerSupply` (`stateOfCharge` in %, `charging`),
`errors` with a level, and `safetyState` (`activeEmergencyStop`, `fieldViolation`). Position with map, velocity, loads, battery
voltage, current and health are optional: a vehicle may leave them out.

| Version | |
|---|---|
| 2.0 (2021), 2.1 (2024) | what most fleets in operation speak, according to several articles |
| **3.0** (March 2026), 3.0.1 | zones and planned paths for freely driving vehicles, more operating modes and error levels. **Not compatible**: `batteryState` is now `powerSupply`, `batteryCharge` `stateOfCharge`, `positionInitialized` `localized`, and more |

So a bridge has to know both. The version is in the topic and in each message.

**No official list of supporting products exists.** Ask each maker which version its vehicle or adapter speaks, and which optional
fields it fills. KUKA says that its fleet manager steers foreign vehicles by VDA 5050; MiR has an adapter for its robots; OTTO published a
connector.

**Security is left to the broker.** Give the gateway a user of its own that may *subscribe* only. Then it cannot send a vehicle an
order, whatever its configuration says.

### What works today

*Tried in December 2026* with this server, a broker and three simulated vehicles sending 3.0.1 messages:

```json
{
  "id": "agv-soc",
  "type": "mqtt-to-opcua",
  "source": {
    "connector": "fleet",
    "topics": [{"filter": "vda5050/v3/+/+/state", "extract": "/powerSupply/stateOfCharge"}]
  },
  "target": {"root": "AGV-SoC"}
}
```

gives `AGV-SoC/vda5050/v3/KIT/0001/state` = 79.5, and new vehicles appear by themselves. The limits:

- **One value per bridge.** With two filters for the same topic only the first counts. Ten fields need ten bridges.
- **Doubled messages.** Several bridges with overlapping filters on one connector got each message more than once from
  the broker. Harmless for states, but wasted work.
- **The time is that of arrival**, not the vehicle's `timestamp`.
- Lists such as `errors` and `loads` come at best as a JSON text.
- A vehicle that is gone keeps its last values as good, unless `stale_after_s` is set.

For a trial with charge, mode and connection this is enough.

### Several values from one message

```json
{
  "filter": "vda5050/v3/+/+/state",
  "timestamp": "/timestamp",
  "fields": {
    "StateOfCharge": {"extract": "/powerSupply/stateOfCharge", "unit": "%"},
    "Mode": "/operatingMode",
    "Driving": "/driving",
    "X": {"extract": "/mobileRobotPosition/x", "optional": true}
  }
}
```

The message is parsed once and gives one tag per field. This is general: an energy meter, a camera or a robot that
sends one JSON object benefits the same way.

### A `vda5050-to-opcua` bridge

A [module](connector-modules.md) of its own that uses an existing `mqtt` connector and never publishes:

| In OPC UA, per vehicle | From |
|---|---|
| `Identification`: maker, serial number, type, sizes, maximum load | topic, `factsheet` |
| `Online`; all other values bad while it is not `ONLINE` | `connection` |
| `Mode`, `Driving`, `Paused`, `OrderId`, `LastNodeId`, `Position`, `Velocity` | `state` |
| `Battery`: charge, charging, voltage, current, health | `powerSupply` (3.x) or `batteryState` (2.x) |
| `Safety`: emergency stop, protective field. **For display only** | `safetyState` |
| `Errors`: count and worst level, plus an event when one comes or goes | `errors` |
| `Load`: number, first identifier, weight | `loads` |

- Values unknown to a version are left out, not guessed. A message that does not fit its schema is counted and dropped.
- Outside input: limits for message size, vehicles and list lengths, and a fuzz target.
- Position at 10 Hz from a hundred vehicles is a lot for OPC UA clients: `min_interval_ms` applies.

**No OPC UA companion specification for mobile robots was found**, neither by search nor as a folder among the OPC Foundation's nodesets. The
structure would thus be the gateway's own. OPC 40010 describes arms and axes and suits a vehicle badly.

## Other fleet interfaces

| Interface | What it is | Way to the gateway |
|---|---|---|
| **ISO 21423:2026** | new standard for vehicles, fleet managers and other parties on the same floor, with MQTT and JSON; grew out of the MassRobotics standard and VDA 5050. Sources disagree on the exact publication date | wait for products; it would be the same kind of bridge |
| MassRobotics 2021 | state sharing between makers, the predecessor | only on demand |
| **MiR** REST API v2.0.0 | `GET /status` with `battery_percentage`, `state_id`, mission and errors; the fleet manager has one too | [`rest` connector](connectors.md#rest) today, one route per value and robot |
| Other makers' fleet managers | REST or a database, documentation from the maker | `rest` |
| **Open-RMF** | open source, coordinates several fleets, lifts and doors; made for ROS 2. Adapters to VDA 5050 are experimental | not a target by itself |

## Humanoids

### Where they stand

Humanoid robots do single, chosen tasks in factories and warehouses: mostly moving boxes and feeding parts. Reported are Figure at BMW,
Agility's Digit at GXO and Toyota Canada, Apptronik at Mercedes-Benz and GXO. The numbers come from the makers. For an integration this means a handful of
robots per site, each project with the maker at the table.

### Which interfaces there are

| Maker | Interface | Basis |
|---|---|---|
| **Agility** Digit | the cloud platform *Arc*: interfaces to WMS and MES, webhooks, calls AMRs of other makers. Needs internet access. No public documentation found | maker's FAQ and press (excerpts) |
| **Boston Dynamics** | *Orbit*: REST with a token, and webhooks, documented publicly, for Spot. Whether it covers Atlas in the same way was not found | maker's documentation (excerpts) |
| **Unitree** G1, H1 | open SDK over DDS (CycloneDDS 0.10.2) and ROS 2: joints, IMU, battery. Made for developers, not for factories | message definitions (read) |
| Figure, Apptronik, Tesla, 1X, UBTECH, NEURA | no public documentation of a factory interface found | — |

**There is no common interface.** No maker of humanoids was found that commits itself to VDA 5050. It would fit for driving from A to B, but has no
words for grasping. The realistic way for the next years is the maker's platform:

```text
humanoid ─ maker's platform ─ REST / webhook ─ gateway (rest connector) ─ OPC UA ─ MES, SCADA
ROS 2 robot ─ small ROS 2 node ─ MQTT ─ gateway (mqtt-to-opcua) ─ OPC UA
```

**Why no DDS or ROS 2 in the server?** It would bring a large foreign library, or a very large protocol of our own, and message definitions
differ even between two robots of one maker. A ROS 2 node of some hundred lines on the robot's side picks the twenty values
that matter and sends them as JSON. Zenoh, which ROS 2 supports as a middleware too, does not change that.

What is worth having from a humanoid is little: available or not, task and its result, battery, fault, location. Joint angles 500 times a second
belong to the maker.

### What to clear up before one comes

- **Safety.** A standard for robots that must balance, ISO 25785-1, is a committee draft as far as could be found. Until it is
  published, pilots run behind fences or with special measures. An emergency stop that makes it fall is not a safe state.
- **Law in the EU.** The Machinery Regulation 2023/1230 applies from 20 January 2027. The Cyber Resilience Act has required
  makers to report exploited vulnerabilities since 11 September 2026; its main duties follow on 11 December 2027.
- **IT security.** Researchers showed in 2025 how to take over Unitree robots by Bluetooth, and reported that a G1 sent data to servers abroad
  every five minutes. Put such a robot into a network of its own, without a way to the machines, and let it reach the gateway or broker only.
- **Data.** Cameras and microphones record people. Involve the works council and data protection early.
- **Cloud.** Decide whether production may depend on a platform outside the plant.

## Open questions

1. Which vehicles and fleet manager are in use or planned, and which VDA 5050 version do they speak?
2. Who runs the broker, and may the gateway subscribe there?
3. What is the data for: utilisation, faults, energy, or material tracking in the MES?
4. Is a humanoid planned at all? From which maker, for which task?

## Sources

- VDA 5050: [specification and schemas](https://github.com/VDA5050/VDA5050) (read), [release 3.0.0](https://github.com/VDA5050/VDA5050/discussions/596) (read),
  [VDA press release](https://www.vda.de/en/press/press-releases/2026/260421_PM_VDA_5050_EN),
  [changes from 2.1](https://physicalailab.io/en/vda-5050-3-0-changes-migration-from-2-1/),
  [which makers support it](https://flywei.co.uk/news/article/which-agv-and-amr-manufacturers-support-vda-5050/),
  [MiR's adapter](https://mobile-industrial-robots.com/news-center/mir-expands-with-vda5050),
  [mixed fleets, OTTO](https://ottomotors.com/blog/mixed-vendor-fleet-management-flexibility/).
- ISO 21423: [MassRobotics](https://www.massrobotics.org/from-massrobotics-working-group-to-global-standard-iso-21423-and-amr-interoperability/),
  [comparison with VDA 5050](https://www.synaos.com/en/blog/iso-21423-and-vda-5050-differences-overlap).
- Fleets: [MiR status by REST](https://github.com/osrf/mir100-client/blob/master/docs/GetStatus.md),
  [Open-RMF adapter for VDA 5050](https://github.com/mrceki/vda5050_fleet_adapter),
  [nodesets of the OPC Foundation](https://github.com/OPCFoundation/UA-Nodeset) (read).
- Humanoids in use: [tracker of deployments](https://physicalailab.io/en/humanoid-robots-factories-warehouses-deployments-2026/),
  [guide, December 2026](https://www.smashingrobotics.com/are-humanoid-robots-actually-used-in-factories/),
  [fleet management and VDA 5050](https://www.physicalaijournal.org/post/humanoid-robot-fleet-management).
- Humanoid interfaces: [Agility FAQ](https://www.agilityrobotics.com/faq), [Arc](https://www.robotics247.com/article/modex_2024_agility_robotics_brings_operational_visibility_to_deployment_of_digit_fleets_with_launch_of_agility_arc),
  [Orbit](https://dev.bostondynamics.com/docs/concepts/about_orbit), [unitree_ros2](https://github.com/unitreerobotics/unitree_ros2) (read),
  [Zenoh in ROS 2](https://docs.ros.org/en/kilted/Installation/RMW-Implementations/Non-DDS-Implementations/Working-with-Zenoh.html).
- Safety, law, security: [ISO 25785-1](https://humanoidversus.com/policy/iso-25785-1),
  [Machinery Regulation](https://www.ul.com/resources/navigating-new-eu-machinery-regulation-eu-20231230),
  [Cyber Resilience Act](https://www.rockwellautomation.com/en-us/trust-center/eu-cyber-resilience-act-update.html),
  [Unitree G1, Help Net Security](https://www.helpnetsecurity.com/2025/10/16/unitree-g1-humanoid-robot-vulnerability/),
  [study of a G1](https://arxiv.org/pdf/2509.14139).
