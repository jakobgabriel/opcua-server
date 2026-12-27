# Old EUROMAP interfaces and files: how to bring them to OPC UA

This page looks at two ways in which older machines hand over data, and how the gateway could turn them
into OPC UA: the **EUROMAP interfaces from before OPC UA**, above all the file-based EUROMAP 63, and
**files in general** (CSV, JSON and XML exports, recipes, quality reports).

:::note Investigation, December 2026

Nothing on this page is built yet. The euromap.org and OPC Foundation sites could not be opened during the
investigation, so statements about EUROMAP 63 come from search excerpts of the specification, vendor manuals
and articles listed under [Sources](#sources). Statements about EUROMAP 77 and 83 were checked in the OPC
Foundation's nodesets. Read the specification and a real machine's files before building.

:::

## Recommendation

| Step | What | Why | Effort |
|---|---|---|---|
| 1 | A [`file` connector](#a-file-connector) that reads files from a folder into tags | Covers the largest number of machines, test benches and scales; needs no licence or specification | M |
| 2 | A [`euromap63` connector](#a-euromap-63-connector) with the bridge `euromap63-to-opcua` | One standard for injection moulding machines of many makers; needs a machine or its sample files for a test | M |
| 3 | The values of step 2 also as an [EUROMAP 77 machine](#as-euromap-77) | An MES that speaks EUROMAP 77 sees old and new machines alike | M |
| 4 | [Files themselves over OPC UA](#files-over-opc-ua) (`FileType`) for recipes and machine datasets | Only when somebody asks for it | L |
| — | EUROMAP 12, 67 and other electrical interfaces | Not a job for a data gateway: read the PLC or an I/O module that sees the signals | — |

Steps 1 and 2 are separate modules, as every connector kind is. The proposals are
`openspec/changes/add-file-connector` and `openspec/changes/add-euromap63-connector`.

For **extrusion** neither old standard helps much: EUROMAP 63 is about injection moulding machines. An older
extrusion line is best read from its PLC with one of the [PLC connectors](connectors.md), or from the files its
control exports (step 1).

## The old EUROMAP interfaces

| Recommendation | What it is | Medium | Way to OPC UA |
|---|---|---|---|
| EUROMAP 12, 67, 67.1 | Injection moulding machine and robot or handling device | contacts and voltages on a plug | Not directly. The signals exist in the machine's PLC or the robot; otherwise wire copies to a remote I/O and read it with [`modbus`](connectors.md#modbus). Successor for data: EUROMAP 79 (OPC UA) |
| EUROMAP 81 | Safety signals between machine and robot | electrical | Never through a gateway |
| EUROMAP 15 (1992) | Injection moulding machine and central computer | serial protocol | Withdrawn; "may be applied on special agreement". Not worth building without a concrete machine |
| EUROMAP 17 (2007), 66 (2002) | Processing machine or central computer and peripheral equipment, such as temperature control devices | not checked; serial as far as known | Read the device by Modbus if it has it. Successor: OPC 40082 (OPC UA) |
| **EUROMAP 63 (2000)** | Injection moulding machine and central computer or MES | **text files in a shared folder** | **A connector, see below.** Successor: EUROMAP 77 |
| EUROMAP 77, 79, 82, 83, 84 | Machine to MES, robots, peripherals, general types, extrusion | OPC UA | Already reachable with the [`opcua` connector](connectors.md#opcua) |

## EUROMAP 63 in short

The central computer and the machine exchange text files in a **session folder** that belongs to one machine:

1. The computer writes a job file. It names the file for the response and holds one or more commands.
2. It writes a session request, `SESSnnnn.REQ`, that says which job to execute.
3. The machine finds the request, deletes it and writes `SESSnnnn.RSP`, the response to the job and the
   application's files.
4. The computer reads the answer and deletes the files.

An outline, put together from the vendors' examples; the exact syntax has to be taken from the specification:

```text
SESS0001.REQ:   00000000 CONNECT;
                00000001 EXECUTE "status.job";

status.job:     JOB status RESPONSE "status.log";
                REPORT status REWRITE "status.dat" CYCLIC TIME 00:00:10
                  PARAMETERS ActStsMach, ActCntCyc;

status.log:     COMMAND 1 PROCESSED "..."
status.dat:     DATE,TIME,COUNT,ActStsMach,ActCntCyc
                20261227,20:15:10,1,...
```

`GETID` lists the parameters a machine has, `REPORT` delivers values once or cyclically, and `ABORT` ends a job.
Names such as `ActCntCyc` (shots done) and `SetCntCyc` (shots wanted) are standardized; names that begin with `@`
belong to the machine's maker.

What makes it difficult is less the format than how machines behave:

- **Slow answers.** Many machines answer only at the end of a cycle, so a timeout must be longer than the
  longest cycle. A value can be a minute old and still be right.
- **No events, no security.** The gateway finds out about new files by looking. The standard has neither
  authentication nor encryption: access to the folder is the only protection.
- **Few sessions.** A machine runs a limited number at a time (ten, in one vendor's example), and one
  computer per folder. A gateway next to an MES that already uses the interface needs its own folder, if the
  machine offers that.
- **Leftover files** of an aborted exchange must be cleaned up at the start, and only the gateway's own.
- **Dialects.** Vendors of drivers document exceptions for single controls: answers only in every other cycle,
  response files their parser does not understand. Expect one round of adjustment per control type.
- **An option.** The interface is usually an option of the machine's control, to be asked for at its maker.

## A EUROMAP 63 connector

**Kind `euromap63`**, a module of its own in plain C.

| | |
|---|---|
| Config | `path` (the session folder), `sessions` (range, e.g. `[1, 4]`), `response_timeout_ms` (default two minutes), `scan_interval_ms`, `report_interval_s`, `encoding`, `stale_after_s` |
| Address | the parameter's name with an optional type: `ActCntCyc`, `ActStsMach:string`, `@MakersOwnName` |
| `browse` | `GETID`, once per connect and kept in memory: name, type, unit and description |
| `subscribe` | one cyclic `REPORT` for all parameters asked for, instead of a session per poll. A change of the list ends the job and starts a new one |
| `read` | a report that runs once; answered from the last report when it is new enough |
| `write` | `SET`, only for parameters allowed by a [write policy](plc-writes.md); off unless one is configured |
| Time | the machine's own `DATE` and `TIME` as source timestamp, with a configured time zone |
| Quality | a response with an error: `bad` for that parameter. No new row for `stale_after_s`: `uncertain`. Folder gone: connection lost, reconnect with back-off |

The bridge `euromap63-to-opcua` turns declared points, or everything `GETID` lists, into variables.

### As EUROMAP 77

EUROMAP 77 (OPC 40077) with its general types (OPC 40083) is the information model an MES expects today. The
gateway loads [nodesets](nodesets.md) already, so the machine can appear as an instance of
`IMM_MES_InterfaceType`, filled from EUROMAP 63 parameters:

| EUROMAP 77 / 83 | From EUROMAP 63 |
|---|---|
| `MachineInformation` | configured in the gateway; the old interface knows little about it |
| `MachineStatus` | `ActStsMach`, through a table per maker |
| `Jobs` / `ActiveJobValues`, job counters | shot and part counters such as `ActCntCyc`, `SetCntCyc` |
| `CycleParametersEventType` (cycle time, counters, quality, part id) | one event per new row of a report by cycle |
| `InjectionUnits`, `Moulds` with their temperature zones | temperatures and settings per zone |
| `StartJob`, `InterruptJob`, `FinishJob`, `SetCyclicJobData` | refused at first; writes only after a test at the machine |
| `ProductionDatasetManagement` (`TemporaryFileTransferType`) | upload and download of datasets; needs [files over OPC UA](#files-over-opc-ua) |

Not everything has a counterpart, so this will not be a complete EUROMAP 77 server, and the page about it must
say which parts are there.

## Files in general

Typical sources: a CSV log per shift or batch, one XML or JSON file per part from a test bench or measuring
machine, a report per order, and recipes in the other direction.

### A `file` connector

**Kind `file`** watches one folder and turns files into messages, like an MQTT topic does:

| | |
|---|---|
| Config | `path`, `include` (`*.csv`), `mode`, `format`, `scan_interval_ms`, `stable_ms`, `after` (`keep`, `move`, `delete`), `max_file_bytes` |
| `mode: "append"` | a log that grows: only complete new lines are read, from a remembered position; a new or shorter file starts from the beginning |
| `mode: "whole"` | one file per part or order: read once when it is complete |
| `mode: "latest"` | a file that is overwritten: read when it has changed |
| Formats | `csv` (separator, header, decimal comma, text encoding, time column and time zone), `json`, `xml` (elements and attributes by path), `text`, `binary` (name, size and time only) |
| Address | `<file pattern>#<column, JSON pointer or path>`: `press*.csv#Temperature`, `report.json#/result/ok` |
| Write | a file from a template or a JSON object, for orders and recipes: written under a temporary name, then renamed |
| Bridge | `file-to-opcua`: declared points; the newest row becomes the value, with the row's time as source timestamp |

What it has to get right:

- **Half-written files.** A file counts as complete when size and time have not changed for `stable_ms`, or when
  a marker file (`x.csv.done`) appears. Writers under our control should write to a temporary name and rename.
- **Network shares give no notice.** Linux' file notification does not see what another computer writes to a
  share, so the folder is scanned; notification can only make local folders faster.
- **Exactly once.** Position and identity of each file are stored next to the state file. After a restart nothing
  is read twice and nothing is left out. A file that cannot be read goes to an error folder with the reason, and
  does not stop the others.
- **Many rows at once.** When a shift's log arrives in one piece, only the last row is the current value. The
  others belong into the [history](config-reference.md#historizing) and, when buffered telemetry is built,
  to the broker with their own times.
- **Untrusted content.** Files are outside input: limits for file, line and column sizes, no path leaves the
  configured folder (no `..`, no symbolic links), XML without entities or external references, and a fuzz target
  per format.
- **Rights.** Folders that the API may use have to be listed in the server's config (`hub.files.roots`).
  Otherwise an admin token could read any file of the server.

### Where the files are

| Source | Way | |
|---|---|---|
| Windows share (SMB), NFS | mount on the host, as a Compose volume, or with a CSI driver on Kubernetes | recommended: the connector sees an ordinary folder, and passwords stay out of the gateway |
| The gateway as target | a volume shared with a small SFTP container | for machines that can only push files |
| FTP, FTPS, SFTP server at the machine | the server is linked with libcurl, which can do these when built with them | a later step; the image's libcurl has to be checked. FTP has no encryption |
| USB stick | — | no: use a USB-to-network adapter that offers a share |

No own SMB client: it is large and critical for security, and the operating system has one.

### What works today

A small script or Node-RED flow next to the files can send each new row to the gateway: as JSON to an MQTT topic
(with [`mqtt-to-opcua`](bridges.md)), or to a tag with the [REST API](rest-api.md). That is a good trial, and enough
for one or two machines. It lacks what the list above is about, in particular complete files and exactly once.

## Files over OPC UA

OPC UA can carry files itself (Part 20): a `FileType` object with `Open`, `Read`, `Write` and `Close`, folders of
them, and `TemporaryFileTransferType` for a file that is made for one transfer. EUROMAP 77 uses the latter for
production datasets. This suits recipes, machine datasets and PDF reports, which a client wants as a whole. It does
not suit measured values: a client would have to parse files again.

The open62541 version in use (1.4.6) has no ready support for it. The methods would be the gateway's own, with
limits for open files, sizes and idle handles, and the server's write rights. That is a separate step, worth it when a
client that uses it is known: many simple clients do not.

## Open questions

1. Which machines are concerned: maker, control, year, and do they have the EUROMAP 63 option?
2. Is an MES already using their session folder?
3. Which files do other machines write? Two or three real examples decide which formats come first.
4. Is reading enough, or are recipes and orders to be sent as well?

## Sources

- EUROMAP: [technical recommendations](https://www.euromap.org/technical-issues/technical-recommendations),
  [EUROMAP 63, version 1.05](https://www.euromap.org/media/recommendations/63/2000/eu63.pdf).
- ENGEL: [EUROMAP 63 job description](https://a.storyblok.com/f/136567/x/d586d89352/digital-solutions-e63-job-description-en.pdf),
  [E63 file interface](http://www.clarksoftware.com/OtherDocs/EMS_Euromap63.pdf).
- PTC/Kepware: [EUROMAP 63 driver manual](https://downloads.softwaretoolbox.com/demodnld/prod_docs/topserver_help_pdf/Common/euromap63-manual.pdf),
  [optimizing communications](https://support.ptc.com/help/kepware/drivers/en/kepware/drivers/EUROMAP63/Optimizing_Communications.html),
  machine-specific cases [CS397970](https://www.ptc.com/en/support/article/CS397970) and
  [CS357135](https://www.ptc.com/en/support/article/CS357135).
- OPC Foundation: [OPC 40077](https://reference.opcfoundation.org/specs/OPC-40077/full),
  [OPC 40083, production datasets](https://reference.opcfoundation.org/specs/OPC-40083/20),
  [OPC 10000-20, file transfer](https://reference.opcfoundation.org/specs/OPC-10000-20/4),
  [plastics and rubber machinery](https://opcfoundation.org/markets-collaboration/plastics-and-rubber-machinery/).
- Others on the same way: [OPC Router with EUROMAP 63](https://www.opc-router.com/euromap-63-opc-router-connection_en),
  [Softing](https://data-intelligence.softing.com/about-us/news/press-releases/opc-ua-extension-for-existing-injection-molding-machines/),
  [legacy injection moulding machines over their USB files to OPC UA](https://www.researchgate.net/publication/357534674_An_approach_to_integrating_manufacturing_data_from_legacy_Injection_Moulding_Machines_using_OPC_UA).
