# Spec Delta

## Purpose

Integrators build tag lists in spreadsheets: Kepware projects are edited as CSV far more than in the GUI.

## ADDED Requirements

### Requirement: Points as CSV
A bridge's points SHALL be exported and imported as CSV with one row per point. An import with any invalid row SHALL change nothing and SHALL name each invalid row and column.

#### Scenario: A typo in row 812
- **WHEN** a CSV with 5,000 points has an invalid address in row 812
- **THEN** the import is refused with an error naming row 812 and column `address`, and the bridge is unchanged
