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
    title: 'Every protocol in and out',
    to: '/docs/protocols',
    text: 'Bridges mirror whole trees between OPC UA and MQTT, Sparkplug B and WebSocket, in both directions, with write-back.',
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

const DIRECTIONS = [
  ['MQTT / UNS', 'mqtt-to-opcua', 'opcua-to-mqtt'],
  ['Sparkplug B', 'sparkplug-to-opcua', 'opcua-to-sparkplug'],
  ['WebSocket', 'websocket-to-opcua', 'opcua-to-websocket'],
  ['Modbus TCP / RTU', 'modbus-to-opcua', 'write-back of writable points'],
];

export default function Home() {
  return (
    <Layout
      title="OPC UA server and gateway"
      description="OPC UA server (open62541) with a built-in gateway to MQTT, Sparkplug B, WebSocket and REST">
      <header className="hero hero--opcua">
        <div className="container">
          <Heading as="h1" className="hero__title">
            opcua-server
          </Heading>
          <p className="hero__subtitle">
            An OPC UA server with a built-in gateway to MQTT, Sparkplug B, WebSocket and REST.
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
            Six bridge directions
          </Heading>
          <table>
            <thead>
              <tr>
                <th>Protocol</th>
                <th>Into OPC UA</th>
                <th>Out of OPC UA</th>
              </tr>
            </thead>
            <tbody>
              {DIRECTIONS.map(([name, into, out]) => (
                <tr key={name}>
                  <td>{name}</td>
                  <td>
                    <code>{into}</code>
                  </td>
                  <td>
                    <code>{out}</code>
                  </td>
                </tr>
              ))}
            </tbody>
          </table>
        </section>
      </main>
    </Layout>
  );
}
