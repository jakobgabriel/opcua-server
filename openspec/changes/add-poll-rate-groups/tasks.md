# Tasks

## 1. Implementation
- [x] 1.1 Rate groups in all polled bridges (`gw_bridge_poll.c`) and as notification cycles in `ads-to-opcua`; slower groups in parts
- [ ] 1.2 Monitored item tracking in the server for `on_demand`
- [x] 1.3 Overrun counters, points and duration per group in the bridge status
- [x] 1.4 e2e: fast and slow groups poll at their rates, the fast one also while the slow one is read; read-back after a write; docs
- [ ] 1.5 e2e and docs: an unwatched on-demand group stops polling
