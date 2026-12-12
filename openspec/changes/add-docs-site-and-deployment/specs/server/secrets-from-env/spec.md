# Spec Delta

## Purpose

Lets deployments keep OPC UA passwords out of the configuration file, and makes configuration
errors stop the server instead of opening it.

## ADDED Requirements

### Requirement: Passwords from environment variables
An entry of `auth.username_password` SHALL accept `password_env` instead of `password`: the name
of an environment variable that holds the password. Exactly one of the two SHALL be present.

#### Scenario: Login with a password from the environment
- **WHEN** the config has `{"user": "admin", "password_env": "OPCUA_ADMIN_PASSWORD"}` and the variable is set
- **THEN** a session with user `admin` and that password is activated, and a wrong password gets `BadUserAccessDenied`

#### Scenario: Both or neither
- **WHEN** an entry has both `password` and `password_env`, or neither
- **THEN** `--validate` reports the entry as invalid

### Requirement: Missing variables stop the server
When a `password_env` names a variable that is not set or empty, the server SHALL log the user
and the variable name and exit with status 1.

#### Scenario: Variable not set
- **WHEN** the server starts and `OPCUA_ADMIN_PASSWORD` is not set
- **THEN** it exits with status 1 and does not listen on its port

### Requirement: No fallback to defaults
When the configuration file passes the schema but cannot be loaded, the server SHALL exit with
status 1 instead of starting with built-in defaults.

#### Scenario: Load error
- **WHEN** loading the config fails
- **THEN** the server exits with status 1
