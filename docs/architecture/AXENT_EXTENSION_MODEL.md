# Axent Extension Model

Axent extensions are the approved way to add product differences, protocol
differences, external control ingress, and stream transports without modifying
Axent Core.

## Extension Types

### Device Adapter

Device Adapters connect device protocols to Axent's abstract device model.

Examples:

- AXTP device adapter
- AXDP device adapter
- TEA device adapter
- mock device adapter

Adapters own protocol mapping and protocol SDK usage. They must not add product
workflow policy to Core.

A deployment can link its own adapter module into a host. After `host.start()`,
register the adapter instance, the contract version and its implemented methods.
For example, a module whose `Adapter` implements `meter.read` can register it as follows:

```cpp
axent::AdapterRegistration module;
module.adapter = meter;
module.version = "1";
module.binding_source = "adapter_report";
module.methods.push_back({"meter.read", std::nullopt, "Empty", "Reading", "reply"});
std::string error;
if (!host.register_adapter(std::move(module), error)) {
    throw std::runtime_error(error);
}
```

The Host owns the registration and performs an initial discovery. The schema
names refer to definitions distributed with that module version. Each
`Adapter::discover()` returns the complete set of bindings that the module
observes. Returning an empty vector takes its previous bindings offline.
Throwing marks the previous snapshot stale until a scan succeeds.
`host.registered_adapters()` exposes discovery status and binding source.
`host.candidate_methods(endpoint)` selects the bound adapter's methods. A
device can decline a candidate at call time. The CLI reads this catalog through `devices`, `methods` and `describe`. To expose
a custom operation through the daemon, attach an `AdapterMethodContract` with
its effect, request and response JSON schemas, and matching validators. Writes
require the daemon's explicit grant. A method with only the legacy declaration
is listed with `callable: false`. [Registration contract](../../include/axent/core/adapter_registration.hpp)
· [Executable example](../../tests/adapter_registration_test.cpp)

For a composite device, publish a `DeviceSnapshot::physical_endpoint_id` only
when the adapter can vouch for the common physical identity. Deployment
mappings may instead bind stable `(adapter, device_id)` pairs to a logical
endpoint. `HostCatalogSnapshot::select_method` applies an optional adapter
selection and the deployment's per-method preferences. The Broker rechecks
the binding against the lease before dispatch. A registration can supply
`release_control_binding` to retire the selected native handle after the
last matching lease. [Routing and deployment example](../../README.md#route-one-device-through-multiple-adapters)

### Product Extension

Product Extensions register product-level methods and events with a host or
control surface. They bridge to the product's own command bus instead of
bypassing product state machines.

Examples:

- `nearcast.startCast`
- `nearcast.stopCast`
- `nearcast.status`

These methods belong in the product host or product extension, not in Axent
Core.

### Control Endpoint

Control Endpoints expose external ingress.

Examples:

- WebSocket endpoint
- local IPC endpoint
- CLI endpoint
- product remote-control endpoint

Endpoints normalize wire messages and then call the broker, product command
bus, or client boundary appropriate for their host role.

### Stream Provider

Stream Providers implement high-bandwidth stream transport.

Examples:

- shared memory
- local socket
- direct media
- in-process test stream

Normal JSON-RPC control paths must not be used as high-bandwidth media pipes.

### Capability Provider

Capability Providers declare additional capabilities, methods, events, and
requirements. In the Host catalog, a device binding selects an adapter and the adapter supplies candidate methods. AXTP imports its physical-device domains from the pinned protocol registry. The AXDP USB module exposes device identity, prompt tone volume and human detection blind mode through the bundled SDK. A device call can report `not_supported` for a listed method. See the [registration and dispatch design](../superpowers/specs/2026-11-29-unified-protocol-control-design.md).

Capability metadata is how hosts perform startup checks,
permission checks, conflict checks, and diagnostics.

## Manifest Shape

Every extension should have enough metadata for runtime validation:

```json
{
  "id": "axent.adapter.axtp",
  "type": "device-adapter",
  "version": "1.0.0",
  "apiVersion": "axent.extension.v1",
  "capabilities": ["device", "display", "audio", "stream", "system"],
  "requires": ["axent.core", "axent.stream"]
}
```

The first version may encode this manifest as static C++ metadata. A JSON file
or dynamic plugin descriptor can come later if deployment requires it.

## Version Policy

Extension APIs are public contracts. Changing them requires compatibility
review:

- additive fields and optional methods are preferred
- breaking changes require an API version bump
- product-only behavior must stay outside Core
- adapter-only behavior must stay in the adapter
