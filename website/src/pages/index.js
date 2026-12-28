import React from 'react';
import Link from '@docusaurus/Link';
import Layout from '@theme/Layout';
import Heading from '@theme/Heading';

const FEATURES = [
  {
    title: 'OPC UA server',
    to: '/docs/features#opc-ua-server',
    text: 'open62541 v1.4.6: subscriptions, methods, events, history, all security policies, username/password and X.509, NodeSet2 loading, PubSub, simulators.',
  },
  {
    title: 'PLCs and every protocol',
    to: '/docs/protocols',
    text: 'Own clients for Siemens S7, Beckhoff ADS, Allen-Bradley, Omron and Modbus PLCs. Bridges mirror whole trees between OPC UA and MQTT, Sparkplug B and WebSocket, with write-back.',
  },
  {
    title: 'Methods across protocols',
    to: '/docs/methods',
    text: 'MQTT, WebSocket and Sparkplug call OPC UA methods; MQTT and WebSocket commands become OPC UA methods.',
  },
  {
    title: 'REST and WebSocket API',
    to: '/docs/rest-api',
    text: 'Tags, connectors, routes and bridges over HTTP; live data over SSE and WebSocket; roles and tokens; OpenAPI.',
  },
  {
    title: 'One C binary',
    to: '/docs/architecture',
    text: 'Server and gateway in one process, one JSON config checked against a schema, a small non-root Alpine image.',
  },
  {
    title: 'Docker, Kubernetes, Helm',
    to: '/docs/deployment/kubernetes',
    text: 'Compose profiles, hardened Kustomize overlays and a Helm chart, secrets from the environment, tested in CI.',
  },
];

// The connector kinds (docs/connectors.md#built-in-kinds) and the bridges of each.
const CONNECTORS = [
  {
    group: 'PLCs and fieldbus',
    kinds: [
      ['s7', 'Siemens S7-300/400/1200/1500, LOGO! (S7comm, PUT/GET)', '/docs/siemens-s7#the-s7-connector', 's7-to-opcua'],
      ['s7plus', 'Siemens S7-1200/1500, optimized data blocks (S7CommPlus)', '/docs/siemens-s7#the-s7plus-connector', 's7plus-to-opcua'],
      ['ads', 'Beckhoff TwinCAT 2/3 (ADS)', '/docs/beckhoff-ads', 'ads-to-opcua'],
      ['cip', 'Allen-Bradley ControlLogix, CompactLogix, Micro800 (EtherNet/IP)', '/docs/allen-bradley-cip', 'cip-to-opcua'],
      ['pccc', 'Allen-Bradley SLC 500, MicroLogix (PCCC)', '/docs/allen-bradley-pccc', 'pccc-to-opcua'],
      ['fins', 'Omron CS/CJ/CP, NJ/NX (FINS)', '/docs/omron-fins', 'fins-to-opcua'],
      ['melsec', 'Mitsubishi iQ-R, iQ-F, Q, L (MC protocol)', '/docs/mitsubishi-melsec', 'melsec-to-opcua'],
      ['keyence', 'Keyence KV (Host Link)', '/docs/keyence-kv', 'keyence-to-opcua'],
      ['panasonic', 'Panasonic FP (MEWTOCOL-COM)', '/docs/panasonic-fp', 'panasonic-to-opcua'],
      ['saia', 'Saia PCD (Ether-S-Bus)', '/docs/saia-pcd', 'saia-to-opcua'],
      ['unitronics', 'Unitronics Vision, Samba (PCOM/TCP)', '/docs/unitronics', 'unitronics-to-opcua'],
      ['bacnet', 'BACnet/IP building automation, also via routers', '/docs/bacnet', 'bacnet-to-opcua'],
      ['modbus', 'Modbus TCP and RTU devices', '/docs/connectors#modbus', 'modbus-to-opcua'],
    ],
    out: 'write-back of writable points',
  },
  {
    group: 'OPC UA',
    kinds: [['opcua', 'Other OPC UA servers: methods, events, history', '/docs/connectors#opcua', 'routes', 'routes; any bridge reads a remote server']],
  },
  {
    group: 'IT and messaging',
    kinds: [
      ['mqtt', 'MQTT 3.1.1 and 5 brokers, a UNS', '/docs/connectors#mqtt', 'mqtt-to-opcua', 'opcua-to-mqtt'],
      ['sparkplug', 'Sparkplug B 3.0, host and edge roles', '/docs/sparkplug', 'sparkplug-to-opcua', 'opcua-to-sparkplug'],
      ['websocket', 'WebSocket peers, client or server', '/docs/connectors#websocket', 'websocket-to-opcua', 'opcua-to-websocket'],
      ['rest', 'HTTP/JSON APIs: polling, webhooks, push', '/docs/connectors#rest', 'routes', 'routes'],
    ],
  },
];

export default function Home() {
  return (
    <Layout
      title="OPC UA server and gateway"
      description="OPC UA server (open62541) with a built-in gateway to Siemens S7, Beckhoff ADS, Allen-Bradley, Omron and Modbus PLCs, MQTT, Sparkplug B, WebSocket and REST">
      <header className="hero hero--opcua">
        <div className="container">
          <Heading as="h1" className="hero__title">
            opcua-server
          </Heading>
          <p className="hero__subtitle">
            An OPC UA server with a built-in gateway to PLCs (Siemens, Beckhoff, Allen-Bradley,
            Omron, Modbus), MQTT, Sparkplug B, WebSocket and REST.
            <br />
            One C binary, one config file, every direction.
          </p>
          <div className="buttons">
            <Link className="button button--primary button--lg" to="/docs">
              Get started
            </Link>
            <Link className="button button--secondary button--lg" to="/docs/deployment/kubernetes">
              Deploy
            </Link>
          </div>
          <pre className="margin-top--lg" style={{display: 'inline-block', textAlign: 'left', maxWidth: '100%', overflowX: 'auto'}}>
            <code>docker run -p 4840:4840 ghcr.io/jakobgabriel/opcua-server:main</code>
          </pre>
        </div>
      </header>
      <main>
        <section className="features">
          <div className="container">
            <div className="row">
              {FEATURES.map((f) => (
                <div key={f.title} className="col col--4 feature">
                  <Heading as="h3">
                    <Link to={f.to}>{f.title}</Link>
                  </Heading>
                  <p>{f.text}</p>
                </div>
              ))}
            </div>
          </div>
        </section>
        <section className="directions">
          <Heading as="h2" className="text--center">
            Connector types
          </Heading>
          <p className="text--center">
            A connector talks to one system; a bridge mirrors it into the OPC UA address space and
            back. <Link to="/docs/connectors">All settings of every kind</Link>
          </p>
          <div className="table-scroll">
            <table>
              <thead>
                <tr>
                  <th>Kind</th>
                  <th>For</th>
                  <th>Into OPC UA</th>
                  <th>Out of OPC UA</th>
                </tr>
              </thead>
              {CONNECTORS.map((g) => (
                <tbody key={g.group}>
                  <tr>
                    <th colSpan={4}>{g.group}</th>
                  </tr>
                  {g.kinds.map(([kind, what, to, into, out]) => (
                    <tr key={kind}>
                      <td className="kind">
                        <Link to={to}>
                          <code>{kind}</code>
                        </Link>
                      </td>
                      <td className="what">{what}</td>
                      <td className="into" data-label="Into OPC UA">
                        <code>{into}</code>
                      </td>
                      <td className="out" data-label="Out of OPC UA">
                        {/-to-/.test(out || '') ? <code>{out}</code> : out || g.out}
                      </td>
                    </tr>
                  ))}
                </tbody>
              ))}
            </table>
          </div>
        </section>
      </main>
    </Layout>
  );
}
