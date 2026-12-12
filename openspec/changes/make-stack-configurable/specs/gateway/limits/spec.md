# Spec Delta

## Purpose

Turns the gateway's compiled-in sizes and delays into configuration.

## ADDED Requirements

### Requirement: Gateway limits
`hub.limits` SHALL set:

| Key | What it limits | Default |
|---|---|---|
| `http_max_body_bytes` | request body size | 8388608 |
| `ws_max_message_bytes` | WebSocket message size, for both the API and the `websocket` connector | 8388608 |
| `ws_client_queue` | messages queued per WebSocket API client | 1000 |
| `route_queue` | values queued per route | 1000 |
| `bridge_max_inflight` | writes in flight per bridge | 10000 |
| `state_save_delay_ms` | delay before persisting state after a change | 1000 |

A request body over the limit SHALL get 413.

#### Scenario: Small body limit
- **WHEN** `hub.limits.http_max_body_bytes` is 1024 and a client posts 2048 bytes
- **THEN** the gateway answers 413 and stays up

#### Scenario: Defaults unchanged
- **WHEN** `hub.limits` is absent
- **THEN** the gateway behaves as before (same limits)
