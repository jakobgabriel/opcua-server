# Contributing to opcua-server

Thank you for taking the time to contribute! Bug reports, documentation fixes, new connectors,
tests and reviews are all welcome. This guide explains how to get a working setup and what a
pull request needs to be merged.

By taking part you agree to follow the [Code of Conduct](CODE_OF_CONDUCT.md).

## Ways to contribute

- **Report a bug**: use the [bug report template](https://github.com/jakobgabriel/opcua-server/issues/new?template=bug_report.yml).
  Include the version or image tag, your configuration (secrets removed) and the log.
- **Suggest a feature**: use the [feature request template](https://github.com/jakobgabriel/opcua-server/issues/new?template=feature_request.yml).
  Describe the problem first, then the solution you have in mind.
- **Improve the documentation**: every page under [`docs/`](docs) has an *Edit this page* link
  on the [documentation site](https://jakobgabriel.github.io/opcua-server/).
- **Write code**: pick an issue labelled `good first issue` or `help wanted`, or open an issue
  first for anything larger than a small fix, so the design can be agreed before you invest
  the time.
- **Security problems** are never reported in public issues; see [SECURITY.md](SECURITY.md).

## Development setup

The server is C11 on top of [open62541](https://github.com/open62541/open62541) 1.4. The full
list of dependencies and the exact open62541 build options are in
[docs/development.md](docs/development.md#build). In short, on Debian/Ubuntu:

```bash
sudo apt-get install build-essential cmake ninja-build pkg-config git \
  libmbedtls-dev libxml2-dev libavahi-client-dev libwebsockets-dev libmosquitto-dev \
  libcurl4-openssl-dev libmodbus-dev mosquitto
# build and install open62541 v1.4.6 as described in docs/development.md, then:
cmake -S server -B server/build -G Ninja -DCMAKE_PREFIX_PATH=/opt/open62541
cmake --build server/build
./server/build/opcua-server --config config/default.json
```

If you only have Docker, the image's `test` stage builds everything and runs the tests:

```bash
docker build -f docker/Dockerfile --target test -t opcua-server:e2e-tests .
docker run --rm opcua-server:e2e-tests
```

## Tests

Run the tests before you open a pull request:

```bash
(cd server/build && ctest --output-on-failure)
```

- `test_gw_core`: unit tests, plus validation of every configuration in `config/` and
  `deploy/`, every bridge in `examples/bridges/` and every marked JSON example in `docs/`.
- `test_e2e`: end-to-end scenarios against a real Mosquitto broker and the real server
  (`E2E_ONLY=<name>` runs one scenario; it skips without Mosquitto).

CI also runs [`ci/e2e.sh`](ci/e2e.sh) (the container image), [`ci/pod-smoke.sh`](ci/pod-smoke.sh)
(the image run like the Kubernetes pod), [`ci/k8s-check.sh`](ci/k8s-check.sh) and
[`ci/kind-e2e.sh`](ci/kind-e2e.sh) (the Helm chart in a kind cluster).

New behaviour comes with a test that fails without it. A bug fix comes with a test that
reproduces the bug.

## Coding guidelines

- **C11**, compiled with `-Wall -Wextra`: a pull request adds no warnings.
- Follow the style of the file you are editing: 4 spaces, braces on the same line, `snake_case`,
  a module prefix (`gw_`, `srv_`) for everything that is not `static`.
- Everything that touches the open62541 server runs on the server thread (`gw_run_in_server`).
  Connectors do their I/O on their own thread.
- Errors that reach the API carry a stable `code`, an HTTP status and a message a user can act
  on.
- A connector is a module in `server/connectors/<kind>` that sees only `server/api`
  ([Connector modules](docs/connector-modules.md)); a new one starts from `examples/connector-memory`.
- Configuration changes go into the JSON Schema (`config/schema`) and the
  [configuration reference](docs/config-reference.md). API changes go into the OpenAPI document
  (`server/schema/openapi.json`) and [REST API](docs/rest-api.md).
- Memory: check with `valgrind` or the sanitizers when you touch ownership
  (`-DCMAKE_C_FLAGS="-fsanitize=address,undefined"`).

## Documentation

The docs are plain Markdown in [`docs/`](docs), built into the site by Docusaurus in
[`website/`](website):

```bash
cd website && npm ci && npm start     # http://localhost:3000/opcua-server/
npm run build                         # fails on broken links
```

New pages go into `website/sidebars.js`. A user-visible change updates the page that describes
it in the same pull request.

## Proposing larger changes

Larger features are planned with [OpenSpec](https://github.com/Fission-AI/OpenSpec) in
[`openspec/changes/`](openspec/changes): a proposal (why and what), spec deltas with scenarios,
and a task list. Open the proposal as a draft pull request or attach it to the issue. Tasks are
ticked only once they are implemented and covered by an automated test.

## Pull requests

1. Fork the repository and create a branch from `main`.
2. Make focused commits with messages that say what changed and why (imperative mood, a short
   first line, details in the body).
3. Run the tests and, if you changed the docs, `npm run build` in `website/`.
4. Open the pull request and fill in the template. Link the issue it resolves.
5. CI must be green. A maintainer reviews; please answer review comments in the thread.

Pull requests are merged into `main`. Every push to `main` publishes the `main` image and the
documentation site; release tags (`vX.Y.Z`) publish versioned images and the Helm chart.

## License

By contributing, you agree that your contributions are licensed under the
[Apache License 2.0](LICENSE), the license of this project.
