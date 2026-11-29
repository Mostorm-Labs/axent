# Axent

The [Typed Input v1 contract](docs/dev/TYPED_INPUT_V1.md) provides JSON-free
Touch/Mouse samples and private AXTP framing adapters for product hosts.

Axent is a device-control runtime core with a stable extension and host model.
It exposes AXTP-oriented control surfaces, manages device sessions, and routes
device commands through adapters. The current host supports mock devices and a
real AXTP HID path. The daemon discovers AXDP USB devices from a deployment
catalog and uses the bundled Alpha/Beta SDK for device identity, prompt tone
volume and human detection blind mode. TEA integration is planned.

Architecture guardrails:

- [Protocol-Bus Layer Boundaries](docs/architecture/LAYER_BOUNDARIES.md) — read before changing code
- [Axent Roadmap](docs/ROADMAP.md)
- [Axent Architecture](docs/architecture/AXENT_ARCHITECTURE.md)
- [Axent Host Model](docs/architecture/AXENT_HOST_MODEL.md)
- [Axent Extension Model](docs/architecture/AXENT_EXTENSION_MODEL.md)
- [Codex Guardrails](docs/dev/CODEX_GUARDRAILS.md)

## Client, daemon and embedded host

Axent has two entry points into the device runtime. The standalone client discovers devices and method contracts, and multiplexes
addressed calls on a single AXTP WebSocket connection.

```text
Client path (NearSync integration planned)
  axctl / new NearSync → axent::client → AXTP over WebSocket → axentd
    → AxentHost → Broker → selected adapter → device SDK → device

Existing embedded path
  NearCast → axent::libaxent (in process)
    → AxentHost → Broker → selected adapter → device SDK → device
```

- **`axent::client`** discovers the local daemon, starts an ordinary background
  process on demand, or connects to an explicit `ws://` endpoint. It performs the
  AXTP handshake and matches replies on a reusable connection. `axctl` uses this
  library today. NearSync can use the same C++ API.
- **`axentd`** is the background process on the computer connected to the devices.
  It runs an `AxentHost` and owns the handles for its callers. It serves the
  existing management WebSocket API by default. Select `--control axtp-ws` to
  serve the AXTP device-control profile on loopback.
- **`axent::libaxent`** provides the device-side runtime. `AxentHost` manages devices,
  sessions and leases. Its `Broker` uses the route manager to select an adapter and
  dispatch a request. The adapter calls the underlying SDK.
- **NearCast** links `axent::libaxent` directly and manages its own `AxentHost`.
  Its embedded path runs independently of the daemon and client library. Each host
  manages its own sessions. An embedded host and the daemon may open the same device
  when the driver or SDK supports concurrent access. Rendering and product policy stay in NearCast.

For wire examples, module boundaries and delivery milestones, see the
[unified control design](docs/superpowers/specs/2026-11-29-unified-protocol-control-design.md),
[implementation plan](docs/superpowers/plans/2026-11-29-axctl-device-control.md) and
[axctl agent guide](docs/dev/AXCTL_AGENT_GUIDE.md).

### Configure background device discovery

A running daemon scans enabled adapters at startup and every two seconds by
default, including when there are no connected clients. On macOS, USB attach
and removal notifications also wake the scanner. Windows and Linux use the
configured interval. Set the interval and
enable the AXDP USB adapter in a deployment file:

```toml
[discovery]
scan_interval_ms = 2000

[discovery.axdp]
devices_csv = "catalogs/axdp/devices.csv"
```

Start the daemon with `axentd --foreground --control axtp-ws --axtp-real --config <file>`.
The CSV path is relative to the config file. For an on-demand deployment, set
`AXENT_DISCOVERY_CONFIG` to the absolute config path in the calling process's
environment. An explicit `--config` takes precedence. Restart the daemon to
apply a new interval or catalog path. Replacing the CSV contents at that path
takes effect on the next successful scan.

The optional daemon module is built when HID and the bundled AXDP sources
are available. `AXENT_BUILD_AXDP_USB=OFF` disables it for an embedding build.
Supply a supported-device CSV with decimal `vendorId` and `productId` columns.
Additional columns and duplicate ID pairs are accepted. The pair `-1,-1` is a
placeholder. A matching HID descriptor identifies an AXDP candidate. Device
calls require a registered SDK binding. Scanning does not acquire a device
control session or extend an on-demand daemon's idle grace. A failed scan keeps
the last successful inventory and logs the affected adapter and its recovery.

### Route one device through multiple adapters

`axctl devices --json` reports one logical Endpoint with a `bindings` array.
A complete USB discovery round can identify a shared HID interface when its
VID, PID and nonempty serial resolve to one exact USB path. A deployment can
map additional interfaces of a known device in a routing file. Add this to the
daemon TOML and supply the JSON alongside it:

```toml
[routing]
devices_file = "device-bindings.json"
```

```json
{"devices":[{"endpointId":"endpoint/room-a","bindings":[
  {"adapter":"axtp","deviceId":"<observed AXTP deviceId>"},
  {"adapter":"axdp","deviceId":"<observed AXDP deviceId>"}
],"preferredAdapters":{"device.getInfo":"axtp"}}]}
```

Copy each `deviceId` from its binding. Then run:

```sh
axctl info endpoint/room-a --json
axctl call endpoint/room-a axdp.getPromptToneVolume --json
axctl describe device.getInfo --target endpoint/room-a --adapter axdp --json
```

When candidates overlap, specify a method preference in the deployment or pass
`--adapter`. An ambiguous device call returns `ambiguous_route` with the candidate
adapter names before any device operation. Separate calls can reuse the same
Host and individual adapter handles. On a tested simulated carrier both the AXTP
and AXDP SDKs ran their device protocols. Physical hardware qualification remains
a separate step. [Deployment and client guide](docs/dev/AXCTL_AGENT_GUIDE.md)

### Discover methods and use a long-lived session

```sh
build/axctl devices --json
build/axctl methods endpoint/mock-primary --json
build/axctl describe status.get --target endpoint/mock-primary --json
build/axctl call endpoint/mock-primary status.get --json
build/axctl session --jsonl < packaging/axctl/examples/mock.requests.jsonl
```

The JSONL command keeps one connection open. Responses carry the input ID and
can arrive out of order. The local daemon permits reads by default. Start it
with `--allow-device-writes --control axtp-ws` to enable registered writes for
native clients on its loopback endpoint. Inspect `callable`, `sideEffect` and the
payload schemas before submission. The embedded Host retains its own policy.

A standalone build can install both tools and their offline reference with
`cmake --install build --component AxentControl --prefix <directory>`.
The guide, pinned AXTP registries, release manifest and replayable mock session
are under `share/axctl`. [CLI and wire guide](docs/dev/AXCTL_AGENT_GUIDE.md)

For visual debugging, the Tauri desktop workbench lists devices and adapter
bindings, shows method contracts, and lets you send a request and inspect the
reply. It reuses the CLI's `axent::client` library and builds
independently from the embedded library. Its offline AXDP catalog lists each SDK
signature, parameters, callbacks and Alpha/Beta support. The Workbench submits
SDK calls through one `axdp.exchange` adapter method. [Run the workbench](demos/protocol-workbench/README.md)

### Try the read-only client

With the default standalone build, run the following command. It looks for an
AXTP daemon at `127.0.0.1:6061`. If the port is free, it starts the `axentd`
executable next to `axctl` as a detached background process. The built-in mock
works without hardware.

```sh
build/axctl info endpoint/mock-primary --json
```

To run a persistent foreground instance and explicitly select its address, use
two terminals:

```sh
build/axentd --foreground --control axtp-ws --bind 127.0.0.1 --port 6061
```

```sh
build/axctl --connect ws://127.0.0.1:6061 info endpoint/mock-primary --json
```

The result contains `identity.deviceId` equal to `mock-device-001` and
`product.model` equal to `MockCam`. Each invocation opens a client connection.
Repeated reads reuse the daemon's device handle. An unused control lease expires
after 30 seconds by default. The on-demand process exits after all connections
and outstanding work have been idle for 60 seconds. Foreground and system-service
instances keep listening. A concurrent first read shares the device open with
other reads for that device. An explicitly selected address is connect-only.

For local activation, `AXENT_LOCAL_PORT` overrides port 6061 and
`AXENT_DAEMON_IDLE_MS` sets the idle grace for a newly launched process. Both
take positive decimal integers. Existing processes keep their own settings.
The daemon accepts `--session-idle-ms` for the device lease timeout. An
on-demand invocation can also specify `--idle-timeout-ms` for process retirement.

`axctl service start` explicitly asks the OS manager to start an **already
installed** AXTP system service and verifies that it is ready. A normal local
query also reuses a running service. If an ordinary daemon already owns the
selected endpoint, the service command reports `endpoint_in_use`. Service
definitions are supplied for [launchd](packaging/macos/com.mostorm.axentd.control.plist),
[systemd](packaging/linux/axentd-control.service) and
[WinSW](packaging/windows/axentd-control-service.xml). Choose the installed binary
path and device access permissions at deployment. These definitions use
`--system-service`, independently of the legacy management service templates.

A C++ consumer can set `AXENT_BUILD_CLIENT=ON`, use `add_subdirectory` and link
`axent::client` without building the CLI. Include `<axent/client/client.hpp>`,
use `Client::connect_local` for local activation or `Client::connect` for
connect-only mode, then call `Client::device_info` serially for each target.
If the product installs its daemon in a different directory, provide its absolute
path in `LocalOptions::daemon_executable`.
See the [public client API](client/include/axent/client/client.hpp).

## New Axent Mainline

The legacy implementation remains under `agent/` and is not used as the
architecture base for the new core.

New targets:

- `libaxent`: first-stage library target
- `axent::axtp_tooling`: shared AXTP control and diagnostic command runner
- `axtpctl`: canonical AXTP control and diagnostic CLI
- `axentd`: daemon and WebSocket control plane
- `axent`: local management CLI and future host launcher

Target host command model:

```bash
axent daemon
axentd
axent run nearcast
axent up --with daemon,nearcast
axent extension list
axent host list
axent doctor
```

Do not add ambiguous mixed-role commands such as `axent --daemon --nearcast`.

Developer smoke:

```bash
git submodule update --init --recursive
cmake -S . -B build -DBUILD_TESTING=ON
cmake --build build
ctest --test-dir build --output-on-failure
build/axtpctl -t mock ping
build/axent status --offline
build/axentd --foreground
```

## AXTP Control Tool

`axtpctl` is the canonical AXTP control and diagnostic CLI maintained by Axent:

```bash
build/axtpctl -t mock ping
build/axtpctl list-methods
build/axtpctl -c network.getApConfig
build/axtpctl -t mock -o json firmware update --file firmware.bin --chunk-size 1024
```

`axent axtp` remains a compatibility alias and delegates to the same
`axent::axtp_tooling` implementation:

```bash
build/axent axtp -t mock ping
build/axent axtp -c network.getApConfig
```

The shared tooling defaults target the current NA20 development device:

```text
transport: hid
VID/PID: 0x0581:0x2582
usage page/usage: 0x81:0x82
timeout: 5000 ms
output: json
```

Use `-t mock` explicitly for offline examples and tests. No serial number is
configured by default; when multiple NA20 devices are attached, select one with
`--hid-serial <serial>` or `--hid-path <path>`.

JSON RPC calls preserve the AXTP `sid` / `op` / `d` response envelope. The `d`
object contains the request `id`, mandatory `status`, and a `result` only for a
successful response. Tool-only commands such as `ping`, `list-hid`, and
`firmware update` use their own diagnostic output schemas.

The tooling target does not link `libaxent` or Axent Core. Its firmware command
uses the JSON-free `axent::firmware` service and an Axent-owned private AXTP
transaction backend; it does not consume the cpp-runtime firmware profile.
Axent now owns its native TCP and IX WebSocket providers. Runtime SDK/wire, the
HID wrapper, and the compatibility TCP/WebSocket wrappers remain private
transitional dependencies while the ordered transport-provider migration continues.

## Firmware Update V1

`FirmwareUpdateService::run()` is the synchronous local firmware entry point.
It owns file validation and reading, MD5 calculation, maintenance leasing,
`beginUpdate -> STREAM -> finishUpdate`, typed results, and staged progress.
The public contract contains no JSON or cpp-runtime types.

An embedded host supplies the composed provider returned by
`AxentHost::maintenance_lease_provider()`. A maintenance lease fails fast with
Busy while the same device has a control, media, or maintenance lease, and it
releases automatically on every return or exception path. `axtpctl` and
`axent axtp` use the same service while preserving their command and output
contract.

V1 deliberately has no retry, resume, cancellation, or cross-process lock.
The real `axentd` firmware route remains unavailable; V1 does not expose remote
flashing.

## Logging And CLI

`axent` and `axentd` share Axent-native logging options:

```bash
build/axent --version
build/axent status --offline --log --debug
build/axentd --foreground --bind 127.0.0.1 --port 6060 --log --log-level debug
```

`--log` enables file logging, `--debug` maps to `--log-level debug`, and
`--log-dir` selects the log directory. The logger supports level filtering,
structured in-memory diagnostics, checkpoints, bounded memory records, and
rotating file segments without adding a third-party logging dependency.

## Real AXTP Adapter And Daemon Mode

`axentd` can host the first real AXTP HID adapter path with NA20-style defaults:

```bash
build/axentd --foreground --axtp-real --bind 127.0.0.1 --port 6060
```

Default NA20 HID selector values are VID `0x0581`, PID `0x2582`, usage page
`0x0081`, report id `0x05`, and automatic input/output report sizes. Override
them with `--hid-vid`, `--hid-pid`, `--hid-usage-page`, `--hid-usage`,
`--hid-report-id`, `--hid-input-report-size`, `--hid-output-report-size`,
`--hid-path`, and `--hid-serial`.

When no matching HID device is present, the real adapter simply discovers zero
devices and daemon startup continues. When a discovered AXTP device is selected,
the adapter lazily opens the HID transport, runs the AXTP app-ready handshake,
and forwards JSON control calls through the runtime SDK. Clients of that daemon
share its device sessions. NearCast's embedded host manages its own sessions
and retains its media and rendering policy.

The development profile binds WebSocket to LAN by default and has no
authentication. Use only on trusted networks until the hardening stage adds
authentication and authorization.
