# Spec Delta

## Purpose

Data that machines hand over as files, as tags and OPC UA variables.

## ADDED Requirements

### Requirement: Complete files only
A file SHALL be read only when its size and time have not changed for `stable_ms` or its marker file exists. In `append` mode only complete lines SHALL be read.

#### Scenario: A slow writer
- **WHEN** a machine writes a file in three parts with pauses shorter than `stable_ms`
- **THEN** the file is read once, as a whole

### Requirement: Exactly once
Every row SHALL be delivered once and in order, also across a restart of the server.

#### Scenario: Restart
- **WHEN** the server restarts after half of a log was read
- **THEN** it goes on with the next row

### Requirement: Source time
With a time column configured, a value's source timestamp SHALL be the row's time in the configured time zone.

#### Scenario: A shift's log in one piece
- **WHEN** a file with 100 rows arrives
- **THEN** the variable holds the newest row and the history holds all 100 with their times

### Requirement: Untrusted files
The connector SHALL NOT read or write outside its folder, follow symbolic links, or resolve XML entities. Folders outside `hub.files.roots` SHALL be refused. A file over a limit or that cannot be parsed SHALL be set aside with the reason and SHALL NOT stop others.

#### Scenario: A path that leaves the folder
- **WHEN** an address or template contains `../`
- **THEN** it is refused with 422

### Requirement: Whole files written
A file SHALL be written under a temporary name in the same folder and then renamed.

#### Scenario: Reader during a write
- **WHEN** another program looks for `*.csv` while an order is written
- **THEN** it finds the complete file or none
