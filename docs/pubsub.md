# OPC UA PubSub

The shipped build enables `UA_ENABLE_PUBSUB`, `UA_ENABLE_PUBSUB_MQTT`, and
`UA_ENABLE_PUBSUB_ETH_UADP`, so the server can publish via UDP multicast,
MQTT, or Ethernet (Layer 2) without rebuilding.

## MQTT (Mosquitto)

```bash
docker compose -f compose/docker-compose.yml \
               -f compose/compose.pubsub-mqtt.yml \
               up -d

mosquitto_sub -h localhost -t 'opcua/server/#' -v
```

Routing is controlled by `pubsub.topics[]` in the config:

```json
"pubsub": {
  "enabled": true,
  "transport": "mqtt",
  "broker_url": "opc.mqtt://mosquitto:1883",
  "publisher_id": 2234,
  "topics": [
    {"name": "Sine", "node_id": "ns=2;s=Sine", "interval_ms": 500}
  ]
}
```

## UDP multicast

```json
"pubsub": {"enabled": true, "transport": "udp", "publisher_id": 2234}
```

The default UDP destination is `opc.udp://224.0.0.22:4840/`, which matches
the OPC UA multicast convention.

## Notes

- The current PubSub bootstrap publishes one `PublishedDataSet` containing
  all configured `topics`, fronted by a single `WriterGroup`.
- The publishing interval is taken from the first topic's `interval_ms`.
- Subscriber-side PubSub is **not** wired in this build (the server is a
  publisher only). Patches welcome.
