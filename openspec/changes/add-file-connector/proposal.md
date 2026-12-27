# File connector

## Why

Many older machines, test benches and measuring devices hand over their data only as files: a CSV log per shift, an XML or JSON file per part. Today a script has to carry them to the gateway. See `docs/files-and-euromap.md`.

## What Changes

- Connector kind `file`: watches a folder, reads growing, single and overwritten files as CSV, JSON, XML or text, and writes files for orders and recipes.
- Bridge `file-to-opcua`: declared points from columns and paths, with the row's time as source timestamp.
- `hub.files.roots`: the folders connectors may use.

Not part of it: an own SMB or NFS client (mount the share), FTP and SFTP (a later step), OPC UA `FileType`.

## Impact

- Affected specs: file-connector (new)
- Affected code: new modules `gw_file*.c`, `gw_kind_file.c`, `gw_bridge_file_in.c`, schemas, docs. No new library.
