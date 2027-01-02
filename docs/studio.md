# OPC UA Studio

**OPC UA Studio** is the graphical client for opcua-server. It is a separate
project ([jakobgabriel/opcua-studio](https://github.com/jakobgabriel/opcua-studio),
C# / .NET 10) with two front ends that share one core:

| Front end | Technology | Runs as | For |
|---|---|---|---|
| **Web** | ASP.NET Core Blazor Server | one container or `dotnet run`; the browser is the UI | the whole team, commissioning, operations, tests |
| **Desktop** | Avalonia | native app on Windows, macOS and Linux | one engineer at a desk |

Studio speaks to opcua-server over both of its interfaces:

- **OPC UA** (`opc.tcp://…:4840`): it works with *any* OPC UA server. Connect, browse, read,
  write, monitor, call methods, read history, subscribe to events, discover endpoints.
- **The hub API** (`http://…:8080/api/v1`, REST and WebSocket): the *Hub* sections of the web front end
  operate the gateway built into opcua-server. Tags, connectors of every protocol, routes,
  bridges, nodesets, method bindings, device writes, the edge fleet, a dashboard, live values and a raw
  request console.

Everything the REST and WebSocket API can do has a place in the UI, so you never have to write
`curl` commands to run the server.

![OPC UA Studio tour](media/studio-demo.gif)

▶ [The same tour as an MP4 video](media/studio-demo.mp4) (127 s): endpoints, browsing, finding a node, live
values, history as a chart, a method call, events; then the hub with its data flow, tags, a dashboard, device writes, connectors and the form for a new one; then a NodeSet2 model
loaded at runtime, one of its methods bound to tags, and that method called over OPC UA.

## Quick start

The quickest way to try Studio is the [laptop lab](deployment/laptop-lab.md#with-opc-ua-studio). It
starts Studio with the gateway and simulated PLCs of every protocol.

### Next to a running opcua-server

Start opcua-server with the gateway ([Getting started](getting-started.md), step 3):

```bash
HUB_ADMIN_TOKEN=change-me \
  docker compose -f compose/docker-compose.yml -f compose/compose.hub.yml up -d
```

Then start Studio from a checkout of the Studio repository:

```bash
cd opcua-studio/src/OpcUaStudio
docker compose -f compose.web.yaml up -d --build     # http://localhost:8080 …
```

The Studio container and the gateway both want port 8080 on the host. Publish Studio on another
port (`ports: ["8090:8080"]` in `compose.web.yaml`), or run it without a container:

```bash
cd opcua-studio/src/OpcUaStudio
OpcUaStudioWeb__DefaultEndpointUrl=opc.tcp://localhost:4840 \
OpcUaStudioWeb__Hub__DefaultUrl=http://localhost:8080 \
  dotnet run --project src/OpcUaStudio.Web           # http://localhost:5080
```

Open the page and:

1. **Address space**: click **Connect**. The endpoint is filled in from `DefaultEndpointUrl`.
2. **Connect to a hub**: enter the token (`change-me` above) and click **Connect hub**.

### Both in one Compose file

```yaml
services:
  opcua-server:
    image: ghcr.io/jakobgabriel/opcua-server:main
    ports: ["4840:4840", "8080:8080"]
    environment:
      HUB_ADMIN_TOKEN: ${HUB_ADMIN_TOKEN:?set HUB_ADMIN_TOKEN}
    volumes:
      - ./config/hub.json:/etc/opcua-server/config.json:ro
      - hub-state:/var/lib/opcua-server/hub

  studio:
    build:                                   # from a checkout of opcua-studio
      context: ../opcua-studio/src/OpcUaStudio
      dockerfile: src/OpcUaStudio.Web/Dockerfile
    ports: ["8090:8080"]
    environment:
      OpcUaStudioWeb__DefaultEndpointUrl: opc.tcp://opcua-server:4840
      OpcUaStudioWeb__Hub__DefaultUrl: http://opcua-server:8080
      OpcUaStudioWeb__AllowedEndpoints__0: opc.tcp://opcua-server:4840
      OpcUaStudioWeb__Hub__AllowedUrls__0: http://opcua-server:8080
    volumes:
      - studio-data:/data

volumes:
  hub-state:
  studio-data:
```

Studio is then at `http://localhost:8090`. The allow-lists limit it to this one server; see
[Configuration](#configuration).

## The address space

![The address space](media/studio-opcua.png)

The navigation on the left has the **Address space** (the OPC UA side) and, once a hub is connected, its
sections. A number beside a section counts its entries; it turns into a coloured badge when some of them need
attention. **Theme** switches between light and dark. Studio starts with the theme of your system and
remembers your choice in the browser.

Colour means something needs you: *good*, *running* and *connected* are grey, *uncertain* and
*reconnecting* are amber, *bad* and *failed* are red.

**Go to…** at the top of the navigation, or <kbd>Ctrl</kbd>+<kbd>K</kbd> (<kbd>⌘</kbd>+<kbd>K</kbd>), jumps anywhere: type a part of the name of a
page, connector, bridge or tag, choose with <kbd>↑</kbd> <kbd>↓</kbd> and press <kbd>Enter</kbd>.

![Jumping to a tag](media/studio-jump.png)

Before you connect, the page shows the connection form: endpoint URL, **Endpoints**, *Security and sign-in*
(mode, policy, user name, *Trust any certificate*) and **Connect**. **Recent servers** below lists the last six: click one
to connect again, or to fill in the form when it needs a user name. The list is kept in your browser, without user names,
passwords or tokens. Once connected, the page has four areas:

1. **The bar**: the endpoint, its security and **Disconnect**.
2. **The address space** (left): a search field and a lazily loaded tree.
3. **The selected node** (right): its current value and what you can do with it.
4. **Monitored / Events / Server** (bottom right).

On a phone the areas become three pages, **Browse**, **Node** and **Session**. Selecting a node
opens its page. The navigation becomes a menu behind the button at the top left, the data flow becomes a list,
wide tables become cards, and a detail replaces its list, with a link such as **All tags** back to it.

![Studio on a phone, light and dark](media/studio-phone.png)

Each browser tab has its own OPC UA session. The session is closed when the tab is closed or the
connection to the browser is lost.

### Connecting

![Endpoint discovery](media/studio-endpoints.png)

**Endpoints** asks the server what it offers before you connect: every endpoint with its security
mode, policy and the login types it accepts. **Use** copies one into the connection form.

| Option | Meaning |
|---|---|
| Security | `None`, `Sign` or `SignAndEncrypt`, with the policy (`Basic256Sha256`, `Aes128_Sha256_RsaOaep`, `Aes256_Sha256_RsaPss`, …) |
| Sign in as a user | username and password; without it the session is anonymous |
| Trust any certificate | accept the server certificate without checking the trust list (commissioning); can be turned off for the whole installation |

Studio creates its client certificate on the first connect. The web container keeps it in
`/data/pki`. Servers that check client certificates must trust it once. With opcua-server, copy
it into the server's `pki/trusted` directory ([Security](security.md)).

### Finding a node

![Finding a node by name](media/studio-search.png)

Type a part of a name into the field above the tree and press **Find**. Studio looks through the address space
below *Objects*, also in folders you have not opened yet, and lists what it finds with its path. Click a hit
to open it in the tree. **Stop** ends a long search and keeps what it has found; it also ends by itself after 100 hits
or 5,000 folders and objects. It does not look into variables or into the server's own diagnostics (*Server*).

Type a NodeId such as `ns=3;s=Line1/Speed` to go straight to that node.

### Browsing and attributes

A folder with many nodes shows the first 200; **Show 200 more** adds the next ones.

Click a node to see its class, names, description, data type, rank and access. **All attributes** has the rest.
Codes are shown with their meaning, e.g. `Double (i=11)` or `Read, Write (3)`. Above them stands the value of a variable: *live* when the variable is
monitored, otherwise *as last read*. The round arrow reads them again. **+** in the tree, or **Monitor** in the
node panel, adds a variable to the monitored list.

### Writing values

Variables you may write (according to their AccessLevel) get a write field. Studio converts the
text to the node's built-in type and refuses invalid input before anything is sent:

| Type | Input |
|---|---|
| Boolean | `true`, `false` |
| Integers, Float, Double | `42`, `-7`, `1.5` (always a dot) |
| String, LocalizedText | plain text |
| DateTime | ISO 8601, e.g. `2026-01-31T12:00:00Z` |
| Guid | `0f8fad5b-d9cb-469f-a165-70867728950e` |
| ByteString | `0x0A0B` or `base64:CgsM` |
| NodeId, QualifiedName | `ns=2;s=Pump1`, `2:Name` |
| Enumerations, StatusCode | the number or the name |
| Arrays | a JSON list: `[1, 2.5, 3]`, `["a", "b"]` |

### Calling methods

![A method call](media/studio-method.png)

Select a method. The **Call** tab reads its InputArguments and OutputArguments and builds a form:
one field per input, with the name, type and description from the server, typed like a write. A field for text
takes several lines and grows with them, enough for the JavaScript of [`ExecuteScript`](scripting.md).
The outputs are shown by name. The method is called on its parent object, shown above the
form.

### History

Variables that historize get a **History** tab: raw values between two times, with presets
(*5 min*, *1 h*, *24 h*) and a limit. Numbers and booleans are drawn as a chart above the table;
point at it, or use the arrow keys, to read single values. Values whose status is not good leave a gap
in the line. **Save as CSV** writes the table to a file. In opcua-server, turn on `historizing` for that.

### Monitored, Events and Server

- **Monitored**: the variables you monitor, with a trend of the last 60 values, value, status,
  source time and the number of updates. The sampling interval and the maximum count are set per installation.
- **Events**: subscribes to the events and alarms of a notifier (default `i=2253`, the Server
  object) and lists time, severity, source, message and event type, newest first.
- **Server**: product name and version, state, start time, current time and the namespace table.

![Events](media/studio-events.png)

### Scripts

![A script with its result and log](media/studio-scripts.png)

**Scripts** runs JavaScript on the server, with the method `ExecuteScript` that opcua-server has by default
([Scripts](scripting.md)). Sign in as a user for it: anonymous sessions may not run scripts unless the config allows it.

- Write the script, or start from one of the examples. <kbd>Ctrl</kbd>+<kbd>Enter</kbd> or **Run** runs it.
- **Arguments** is JSON; the script sees it as `args`.
- Below are the result, the log and the time the call took. When the script fails, the line of the error is marked.
- Give it a name and **Save** it to use it again. Scripts are saved in your browser, not on the server; do not
  write passwords into them.
- **What a script can use** lists the functions.

<kbd>Tab</kbd> leaves the editor, as in any form. <kbd>Enter</kbd> keeps the indentation of the line.

## The hub

![Hub overview](media/studio-hub-overview.png)

**Connect to a hub** connects to the gateway API of an opcua-server: enter the hub URL and a token and
click **Connect hub**. Each tab has its own hub connection. Error answers are shown with their
stable `code`, and for a 422 with every failing JSON pointer.

What you may do depends on the token's role, which the hub enforces
([REST API](rest-api.md#authentication-and-roles)):

| Role | In Studio |
|---|---|
| `viewer` | see everything, read values and history, live values |
| `operator` | as viewer, plus write tags and connector addresses, call methods, start and stop connectors |
| `admin` | as operator, plus create, edit and delete tags, connectors, routes, bridges, nodesets and method bindings |

The sections are grouped by what you do: look (*Hub*), *Set up* and *Operate*. They **follow the hub by
themselves**, every one to four seconds depending on the section. **Live** in the bar holds them still, for example to read a long list.
When the hub stops answering, the bar says since when, and the last values stay on the page.

Tags, connectors, bridges, nodesets and edges start as a list over the full width. Select an entry and its details open
beside it, with what you can do with it. **All tags**, **All connectors** and so on close them again.

### Creating and editing

![A new connector](media/studio-new-connector.png)

**New tag**, **New connector** and so on at the right of the bar, and **Edit** on an entry, open a form. It shows what
is usually needed; the rest is under **More settings**. The form of a connector is made from the config schema of
the chosen kind, with the defaults and examples as hints. **Edit as JSON** shows the same definition as the
JSON the API takes, and back. Anything that has no field is kept. When the server refuses it, the form stays
open and says why.

### Overview

The numbers at the top: whether the gateway is ready (`/readyz`), tags, connectors, routes and bridges.

**Needs attention** lists the connectors that do not run and the routes that fail, with their last error; click one
to open it. A route that fails because its connector is down is not listed again.

**Data flow** shows where values come from and where they go. On the left are the connectors that are read, in the
middle the tags by their top folder and the bridges, on the right the connectors that are written to. A line stands for
the routes between two boxes and is thicker when there are many; an amber dashed line has a route or bridge that fails.
Point at a box to see only its lines, click it to open the connector, the tags of the folder or the bridge. A column
shows up to 12 boxes and sums up the rest. Connectors that no route and no bridge uses are named below.

Further down: every connector with state and counters, and **Installed connector kinds** with their
capabilities and address syntax. **API docs** (the page icon in the bar) opens the server's interactive
OpenAPI documentation (`/api/v1/docs`).

### Dashboard

![Dashboard with pinned tags](media/studio-dashboard.png)

Pin the tags that matter here: type the name under **Add a tag**, or use **Pin** on a tag. A number shows its trend, or
where it is in its range when the tag has an `eu_range`; outside of it the bar turns amber and says so. A Boolean shows
*On* or *Off* and, when it can be written, a button to switch it. A tile with a red border has a bad value. Click
the name to open the tag. **Arrange** shows the buttons to move and remove tiles.

The pins (up to 48) are kept in your browser for each hub. All of them are read with one request.

### Tags

![Tags](media/studio-hub-tags.png)

Tags are the variables of the gateway: OPC UA variables under `Objects/Hub` that routes and
bridges feed.

- **Filter** by prefix, with **Load more** for long lists.
- Selecting a tag shows its value and unit, the **last hour** as a chart, and its definition.
- **Write** a value: JSON (`12.5`, `true`, `"text"`) or plain text. *Quality and time* adds a quality
  (`good`, `uncertain`, `bad`) and a source time (RFC 3339 or `now`).
- **History** between two times, as a table and in the chart; relative times such as `-15m` or `-2h` work.
  **Save as CSV** writes it to a file.
- **Edit** the definition (`PUT`): datatype, access, unit, description, display path, EU range.
- **Batch read / write** below the list: read several tags and write several values in one request
  (`POST /tags/values`), with one result per item.

### Connectors

![Connectors and the protocol console](media/studio-hub-connector.png)

The list shows every connector with its state and values in and out. Select one for its last error and
what you can do with it:

- **Start / Stop** at runtime; **Enable / Disable** persistently (`PATCH`).
- **Edit** the whole definition (`PUT`), or only some config keys (`PATCH`) with *Definition* → **Change single
  config keys**. Secrets are shown as `***`; leaving `***` in place keeps the stored value.
- **Delete**, with or without the routes that use the connector. Every delete button in Studio asks
  for a second press.
- **New connector**: choose the kind, then fill in its form. *Definition* on an existing connector lists every
  property of its kind (type, default, secret, description).

Below, the **protocol console** offers what the selected connector's kind can do, and
nothing else. *How addresses are written* explains the address syntax of the kind.

| Operation | Kinds | |
|---|---|---|
| Browse | OPC UA, Sparkplug B | with back and root; **Use** puts an address into the operation below |
| Read / Write | all that support it | write with quality, source time and kind options such as MQTT `qos` and `retain` |
| Call | OPC UA | arguments filled from the method's signature |
| History | OPC UA | of a remote node |
| Events | OPC UA | live event stream (SSE) |
| Watch | MQTT, Sparkplug B, WebSocket, Modbus, REST | follows an address that has no one-off read |
| Webhook tester | REST with `inbound` | sends what an external system would send |
| WebSocket peer | WebSocket in server mode | connects as a peer with the connector's token |

**Watch** creates a temporary route to a tag below `Studio/Watch/` (subscribed, or polled where
the kind cannot subscribe), shows that tag every second, and removes route and tag on stop, on
disconnect and when the tab is closed. Use it to see what arrives on an MQTT topic (`+` and `#`
allowed), a Sparkplug metric, a Modbus register or a REST path, without changing the
configuration for good.

The **webhook tester** posts to `/api/v1/connectors/{id}/inbound/{path}` with `X-Hub-Token`, the
way a REST client outside would. The **WebSocket peer** connects to `/api/v1/connectors/{id}/ws`:
frames you send are inbound values, and writes to the connector show up in its log.

### Routes and Bridges

- **Routes** (one address to one tag or back): source, target, mode, forwarded, dropped and last error;
  create, edit (`PUT`) and delete.
- **Bridges** (whole address spaces or topic trees, mapped item by item): state and warnings,
  the item mapping with a prefix filter and paging, **Resync**, edit, create and delete. See
  [Bridges](bridges.md).

### Nodesets

![Nodesets](media/studio-nodesets.png)

Load NodeSet2 information models (companion specifications or your own) **while the server
runs**: open **Load nodeset**, choose a file or paste the XML, give it an id, **Load**. The list shows each nodeset's
origin (`config` for `nodeset_files`, `api` for uploads), status, node and method count and
namespaces. The detail shows the methods with their bindings and offers:

- **Replace document**: load a new version. If it fails, the old one is loaded again.
- **Delete**: removes the nodes. Nodesets from the configuration file cannot be deleted here.

If the server was built without open62541's nodeset loader, Studio says so. The rules
(dependencies, conflicts, persistence) are in [Nodesets and method bindings](nodesets.md).

### Method bindings

![Method bindings](media/studio-bindings.png)

A method declared in a nodeset has no implementation until you bind it. Each method row in the
nodeset detail has one button per action, which opens the form of a new binding, filled in as far as possible:

| Action | The method call… |
|---|---|
| `connector_call` | calls a method through a connector (e.g. on another OPC UA server) and returns its outputs |
| `write` | writes the inputs to a connector address (MQTT topic, WebSocket channel, REST path, …) |
| `tags` | writes the inputs to tags and answers with the values of other tags |

The table shows the method with its signature (read from the server), the action and its target,
the state (`bound`, `unbound` while the method does not exist, `error`, `disabled`), calls,
failures and the last error. **Enable / Disable**, **Edit** (`PUT`) and delete work per
binding.

After that, every OPC UA client can call the method, Studio's *Address space* included:

![Calling a bound method](media/studio-call-bound.png)

### Device writes

![Device writes](media/studio-writes.png)

What is written to machines, and by whom ([Writing to PLCs](plc-writes.md)):

- **Freeze all writes** stops every write to a device until you allow it again. It needs a reason, which
  everybody sees on every section of the hub. Reading goes on. A restart of the server ends the freeze.
- **Waiting for a second person** lists the writes to addresses with `four_eyes`, until they expire. **Confirm** or **Reject**
  them; your own write needs somebody with another token. The navigation shows how many wait.
- **Who wrote what** is the audit of device writes with the value before, the value written, the origin and the result.
  Filter it by connector, origin and result, and save it as CSV. It needs an `admin` token.
- Connectors that can be written without a `write_policy` are named.

### Edge fleet

![Edge fleet](media/studio-fleet.png)

The edges of a central server ([Edge fleet](edge-fleet.md)): how many there are, how many are online and how many run the version
they should, and the state of the broker. Select an edge to see its place, its machine, the values it reads and the
**signed configuration** it gets. **New edge** and **Edit** open a form with the settings of the chosen PLC
protocol. When the server is set up to deploy to Kubernetes, **Start in cluster** and **Stop in cluster** run the edge there. *Key for new edges* has the public
key that an edge needs. A server without a fleet says how to turn it on.

### Live stream

![Live values](media/studio-hub-live.png)

Subscribes to tag globs (`*`, `Line1/*`) and, optionally, connector and bridge events over the
WebSocket API (`/api/v1/ws`). Values appear as they change, with quality and source time. Under
*Server-Sent Events and single requests* you can read, write and call over the same socket, unsubscribe globs
and ping (round-trip time). The
counter shows updates the server dropped because the tab was too slow. **Start SSE** uses
Server-Sent Events (`/api/v1/stream`) instead.

### API console

Any request below `/api/v1/`: method, path and a JSON body. The answer is shown in full, errors
included. Use it for what has no button yet, or to try a request before you script it.

## Accessibility

The web front end is built to WCAG 2.2, level AA:

- **Keyboard**: everything works without a mouse. *Skip to content* is the first stop. The tree is one
  tab stop: <kbd>↑</kbd> <kbd>↓</kbd> move, <kbd>→</kbd> <kbd>←</kbd> open and close, <kbd>Home</kbd>
  <kbd>End</kbd> jump, a letter goes to the next node that starts with it, <kbd>Enter</kbd> selects.
  In the quick jump the arrow keys move through the list while the focus stays in the field. <kbd>Tab</kbd> always leaves the script editor.
  Tabs switch with <kbd>←</kbd> <kbd>→</kbd>, <kbd>Esc</kbd> closes the menu of a phone. In a chart <kbd>←</kbd> <kbd>→</kbd> move value by value
  and <kbd>Page Up</kbd> <kbd>Page Down</kbd> by ten.
- **Screen readers**: landmarks, one main heading per page, named tables with header cells, a visible label
  for every field, and results and errors announced when they appear. A chart speaks the value under
  its cursor, and the table below it holds the same values. A box of the data flow says what it is connected to. Values that change by themselves are not
  announced, because they would never stop.
- **Seeing**: text has a contrast of at least 4.5:1 and fields, lines and focus at least 3:1, in both
  themes. States are written out, never colour alone. The layout works at 320 px width (400 % zoom), with
  a 200 % browser font, wide text spacing and Windows high contrast.
- **Dialogs**: a form takes the focus and gives it back when it closes; <kbd>Esc</kbd> closes it.
- **Time and motion**: **Live** stops the lists that refresh by themselves. Errors stay until you dismiss them, a delete button waits for its second press
  without a time limit, and animations are reduced when the system asks for it.

The rules are checked with [axe-core](https://github.com/dequelabs/axe-core) on every view in both
themes, on desktop and phone sizes, and with keyboard tests in Chromium. It has not been tried with
real screen readers (NVDA, JAWS, VoiceOver) yet. The interactive API docs and the desktop app are not
part of this.

## Typical tasks

**Commission a machine over MQTT.** In *Connectors*, click **New connector** and choose MQTT
(broker URL, credentials). Use **Watch** on `plant/line1/#` to see what the machine publishes.
In *Routes*, create a route from the topic you need to a tag. In the *Address space*, the tag is now
a variable under `Objects/Hub`. Monitor it.

**Bring in a companion specification and implement one of its methods.** In *Nodesets*, load
the dependencies first (e.g. DI), then the model. In its method list, click `connector_call`
next to the method, point it at the connector and remote method that does the work, **Create**.
Check in the *Address space*: select the method, **Call**.

**Find out why a bridge does not forward.** *Overview* lists under **Needs attention** what does not run, with
the last error. *Bridges* shows the bridge's warnings and the mapping of the item. *Live stream* with
connector/bridge events on shows what happens when you write the source.

**Work on a machine safely.** In *Device writes*, give a reason and click **Freeze writes**. Nobody and nothing
writes to a machine through this server until you click **Allow writes again**. The audit shows who tried.
This is no safety function: lock out the machine as usual.

## Configuration

The web app reads `appsettings.json` or environment variables (`__` separates sections, e.g.
`OpcUaStudioWeb__ReadOnly=true`).

| Setting (`OpcUaStudioWeb:`) | Default | Meaning |
|---|---|---|
| `DefaultEndpointUrl` | `opc.tcp://localhost:4840` | Prefilled endpoint |
| `AllowedEndpoints` | empty (any) | Endpoints users may connect to; `*` is a wildcard, e.g. `opc.tcp://plc-*:4840` |
| `ReadOnly` | `false` | Hide and refuse every write, call and change, everywhere |
| `AllowIgnoreCertificateErrors` | `true` | Offer *Trust any certificate* |
| `AccessPassword` | empty | Every visitor signs in with this password once (cookie, 12 h sliding) |
| `DataDirectory` | empty (`/data` in the container) | Client PKI and the sign-in cookie keys |
| `MaxMonitoredItems` | `200` | Per browser tab |
| `SamplingIntervalMs` | `500` | Of monitored items |
| `AllowMethodCalls` | `true` | Offer method calls |
| `DefaultEventNotifier` | `i=2253` | Prefilled notifier in *Events* |
| `MaxEvents` | `500` | Events kept per tab |
| `Hub:Enabled` | `true` | Offer the hub sections |
| `Hub:DefaultUrl` | `http://localhost:8080` | Prefilled hub URL |
| `Hub:DefaultToken` | empty | Used when the user leaves the token empty. It stays on the server, so you can give users e.g. a viewer token without telling them |
| `Hub:AllowedUrls` | empty (any) | Hub URLs users may connect to (`*` wildcards) |
| `Hub:MaxLiveMessages` | `500` | Live and connector events kept per tab |

The OPC UA client itself is configured under `OpcUaStudio:` (timeouts, application name and URI,
certificate subject, `AutoAcceptUntrustedCertificates`, `PkiBasePath`). The desktop app uses the
same section.

## Running it safely

The **web server** makes the OPC UA and hub connections, not the browser. Whoever can open the
page can reach everything the container can reach. When Studio is reachable by more than you:

- set `AllowedEndpoints` and `Hub:AllowedUrls`;
- use a `viewer` token as `Hub:DefaultToken` unless users should write;
- set `ReadOnly` if nobody should write;
- set `AccessPassword`, or put Studio behind an authenticating proxy (oauth2-proxy, ingress SSO);
- for hardened setups, set `OpcUaStudio__AutoAcceptUntrustedCertificates=false` and
  `OpcUaStudioWeb__AllowIgnoreCertificateErrors=false`, and put the server certificates into
  `/data/pki/trusted`.

Operational notes:

- Blazor Server keeps one WebSocket per tab: proxies must pass WebSockets. Run one replica or use
  sticky sessions.
- Behind a TLS-terminating proxy, set `ASPNETCORE_FORWARDEDHEADERS_ENABLED=true`.
- Keep `/data` on a volume. Otherwise every restart creates a new client certificate (servers
  must trust it again) and signs users out.
- The image runs as the non-root user `app` (UID 1654) on port 8080, with the health probe
  `GET /healthz`.

## The desktop app

```bash
cd opcua-studio/src/OpcUaStudio
dotnet run --project src/OpcUaStudio
```

It connects, browses, shows attributes and monitors values. Writing, method calls, history,
events, endpoint discovery and the hub sections are in the shared core but shown only by the web app
so far.
Self-contained single-file builds for `win-x64`, `win-arm64`, `osx-arm64`, `osx-x64` and
`linux-x64` come from `dotnet publish` (see the Studio README).

## Tests

Studio has about 390 automated tests. They include an end-to-end suite that starts the real
opcua-server binary and drives the hub API (uploading a nodeset, binding a method, calling it
over OPC UA), and an in-process OPC Foundation reference server for the OPC UA client. Run them
from the Studio repository:

```bash
OPCUA_SERVER_BIN=/path/to/opcua-server dotnet test --solution OpcUaStudio.slnx
```
