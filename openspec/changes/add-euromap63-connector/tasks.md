# Tasks

## 1. Before the start
- [ ] 1.1 The specification and real session, job, log and report files of at least one control
- [ ] 1.2 Check syntax, error codes and the parameter names in `docs/files-and-euromap.md` against them

## 2. Codec
- [ ] 2.1 Requests, jobs, responses, logs, report rows, parameter lists; unit tests and a fuzz target

## 3. Connector kind `euromap63`
- [ ] 3.1 Sessions, timeouts, leftover files, a folder that disappears
- [ ] 3.2 Cyclic report, changes of the parameter list, reads, browse
- [ ] 3.3 Writes behind a write policy

## 4. Bridge and tests
- [ ] 4.1 `euromap63-to-opcua`
- [ ] 4.2 Emulator of a machine; e2e, chaos run
- [ ] 4.3 Optional: EUROMAP 77 instance with cycle events
- [ ] 4.4 A test at a real machine

## 5. Docs
- [ ] 5.1 Protocol page, schemas, CHANGELOG
