# Tasks

## 1. Parsers
- [ ] 1.1 Collect real sample files; decide the first formats
- [ ] 1.2 CSV (separator, quotes, decimal comma, encoding, time column), JSON, XML without entities; unit tests and a fuzz target each

## 2. Connector kind `file`
- [ ] 2.1 `hub.files.roots`, paths and symbolic links
- [ ] 2.2 Scan, completeness, modes `append`, `whole`, `latest`; rotated and shortened files
- [ ] 2.3 Stored positions; `after` (keep, move, delete); error folder
- [ ] 2.4 Writing with a temporary name and rename

## 3. Bridge and tests
- [ ] 3.1 `file-to-opcua` with source timestamps and history of all rows
- [ ] 3.2 e2e: slow writer, restart in the middle, share that disappears, 100,000 rows
- [ ] 3.3 Chaos: truncated, huge, binary and locked files

## 4. Docs
- [ ] 4.1 Protocol page, schemas, examples with mounts for Compose and Kubernetes, CHANGELOG
