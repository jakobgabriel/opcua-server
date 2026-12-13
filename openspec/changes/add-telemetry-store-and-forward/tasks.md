# Tasks

## 1. Implementation
- [ ] 1.1 Segment-file buffer with CRC per record, size and age limits, recovery of a torn tail
- [ ] 1.2 MQTT and Sparkplug connectors: buffer while down, replay in order
- [ ] 1.3 Sparkplug historical flag on replay
- [ ] 1.4 Fuzz the record reader; chaos: kill the broker and the server during replay
- [ ] 1.5 e2e: broker down for 30 s, server restarted, every message arrives once and in order; docs and Helm volume
