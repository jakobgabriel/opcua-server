# Spec Delta

## Purpose

Every connector kind is compiled into the one binary.

## ADDED Requirements

### Requirement: Kinds chosen at build time
A connector kind or bridge disabled at build time SHALL not be compiled or listed, and a configuration that uses it SHALL fail validation naming the missing kind.

#### Scenario: A minimal image
- **WHEN** the image is built with only `s7`, `mqtt` and `opcua`
- **THEN** `/connector-kinds` lists those three, and a config with an `ads` connector is refused at start with `connector kind 'ads' is not in this build`
