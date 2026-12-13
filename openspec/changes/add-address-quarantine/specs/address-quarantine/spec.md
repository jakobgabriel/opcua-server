# Spec Delta

## Purpose

When a PLC refuses part of a batched read, the `s7` connector reads that range address by address, on every poll.

## ADDED Requirements

### Requirement: Refused addresses leave the batch
An address the device refuses SHALL be left out of batched reads for a growing period (60 s up to 1 h), keep `bad` quality with the reason, and be logged once per period. A program change or config change SHALL end the period.

#### Scenario: One wrong address
- **WHEN** 1 of 1000 polled S7 addresses names a data block that does not exist
- **THEN** after the first poll, each poll sends no request for that address, and the other 999 values keep updating
