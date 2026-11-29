#include "axent/core/route_manager.hpp"

#include <algorithm>
#include <iterator>
#include <set>

namespace axent {

namespace detail {
namespace {
bool member(const DeviceGroup& group, const DeviceSnapshot& device)
{
    const DeviceBindingKey key{device.adapter, device.id};
    return std::find(group.bindings.begin(), group.bindings.end(), key) != group.bindings.end();
}
} // namespace

std::string physical_endpoint(const std::vector<DeviceGroup>& groups, const DeviceSnapshot& device)
{
    for (const auto& group : groups) {
        if (member(group, device)) return group.endpoint_id;
    }
    return device.physical_endpoint_id;
}

std::vector<LogicalDevice> logical_devices(const std::vector<DeviceSnapshot>& devices,
                                           const std::vector<DeviceGroup>& groups)
{
    std::vector<LogicalDevice> logical;
    std::set<DeviceBindingKey> configured;
    std::map<std::string, std::size_t> verified;
    std::map<DeviceBindingKey, const DeviceSnapshot*> by_key;
    if (!groups.empty()) {
        for (const auto& device : devices) by_key[{device.adapter, device.id}] = &device;
    }
    for (const auto& group : groups) {
        LogicalDevice item{group.endpoint_id, {}, false};
        for (const auto& key : group.bindings) {
            configured.insert(key);
            const auto current = by_key.find(key);
            if (current != by_key.end()) {
                item.bindings.push_back(*current->second);
            } else {
                DeviceSnapshot missing;
                missing.id = key.device_id;
                missing.adapter = key.adapter;
                missing.connection.last_change_reason = "configured-binding-absent";
                item.bindings.push_back(std::move(missing));
            }
        }
        logical.push_back(std::move(item));
    }
    for (const auto& device : devices) {
        if (configured.count({device.adapter, device.id})) continue;
        if (!device.physical_endpoint_id.empty()) {
            auto [pos, inserted] = verified.emplace(device.physical_endpoint_id, logical.size());
            if (inserted) logical.push_back({device.physical_endpoint_id, {}, false});
            logical[pos->second].bindings.push_back(device);
        } else {
            logical.push_back({device.endpoint_id, {device}, false});
        }
    }
    std::map<std::string, std::size_t> claims;
    std::map<std::string, std::set<std::size_t>> native_owners;
    for (std::size_t i = 0; i < logical.size(); ++i) {
        ++claims[logical[i].endpoint_id];
        for (const auto& binding : logical[i].bindings) {
            if (!binding.endpoint_id.empty()) native_owners[binding.endpoint_id].insert(i);
        }
    }
    for (std::size_t i = 0; i < logical.size(); ++i) {
        auto& item = logical[i];
        if (item.endpoint_id.empty()) continue;
        const auto owners = native_owners.find(item.endpoint_id);
        item.conflict = claims[item.endpoint_id] != 1 || (owners != native_owners.end() &&
            (owners->second.size() > 1 || !owners->second.count(i)));
    }
    return logical;
}

std::optional<LogicalDevice> locate_device(const std::vector<DeviceSnapshot>& devices,
                                           const std::vector<DeviceGroup>& groups, const std::string& endpoint)
{
    if (endpoint.empty()) return std::nullopt;
    const auto logical = logical_devices(devices, groups);
    for (const auto& item : logical) {
        if (item.endpoint_id == endpoint) return item;
    }
    std::optional<LogicalDevice> alias;
    for (const auto& item : logical) {
        for (const auto& binding : item.bindings) {
            if (binding.endpoint_id != endpoint) continue;
            if (!alias) alias = LogicalDevice{item.endpoint_id, {}, item.conflict};
            if (alias->endpoint_id != item.endpoint_id) alias->conflict = true;
            alias->bindings.push_back(binding);
        }
    }
    return alias;
}

MethodSelection select_method(const std::vector<DeviceSnapshot>& devices, const std::vector<DeviceGroup>& groups,
                              const std::string& endpoint, const std::string& method, const std::string& adapter,
                              const MethodLookup& lookup)
{
    MethodSelection result;
    if (endpoint.empty() || method.empty()) {
        result.status = ControlStatus::InvalidArgument;
        return result;
    }
    const auto logical = locate_device(devices, groups, endpoint);
    if (!logical) return result;
    if (logical->conflict) {
        result.status = ControlStatus::Unavailable;
        return result;
    }
    std::vector<DeviceSnapshot> candidates;
    std::map<std::string, AdapterMethod> declared;
    bool known = false, registered = false;
    std::set<std::string> protocols;
    for (const auto& binding : logical->bindings) {
        if (!adapter.empty() && binding.adapter != adapter) continue;
        known = true;
        const auto provider = lookup(binding.adapter, method);
        if (provider.descriptor) declared.emplace(binding.adapter, *provider.descriptor);
        if (!binding.connection.online || !provider.available) continue;
        registered = true;
        if (provider.descriptor) {
            candidates.push_back(binding);
            protocols.insert(binding.adapter);
        }
    }
    result.candidate_adapters.assign(protocols.begin(), protocols.end());
    if (candidates.empty()) {
        result.status = !known ? ControlStatus::NotFound :
            (registered ? ControlStatus::NotSupported : ControlStatus::Unavailable);
        return result;
    }
    bool configured_selection = false;
    if (adapter.empty()) {
        for (const auto& group : groups) {
            if (group.endpoint_id != endpoint) continue;
            const auto preferred = group.preferred_adapters.find(method);
            if (preferred != group.preferred_adapters.end() && protocols.count(preferred->second)) {
                configured_selection = true;
                candidates.erase(std::remove_if(candidates.begin(), candidates.end(), [&](const auto& d) {
                    return d.adapter != preferred->second;
                }), candidates.end());
            }
            break;
        }
    }
    // An offline provider can still publish its contract. A name shared
    // between incompatible operations is not an implicit fallback path.
    const auto equivalent = [](const AdapterMethod& a, const AdapterMethod& b) {
        if (a.completion != b.completion || bool(a.contract) != bool(b.contract)) return false;
        if (!a.contract) return a.request_schema == b.request_schema && a.response_schema == b.response_schema &&
                                a.protocol_id == b.protocol_id;
        const auto& x = *a.contract;
        const auto& y = *b.contract;
        if (x.effect != y.effect || x.idempotent != y.idempotent ||
            x.request_definition != y.request_definition || x.response_definition != y.response_definition) return false;
        if (!x.request_definition.empty() && !x.response_definition.empty()) return true;
        return a.request_schema == b.request_schema && a.response_schema == b.response_schema &&
               a.protocol_id == b.protocol_id;
    };
    const bool incompatible = adapter.empty() && !configured_selection && declared.size() > 1 &&
        std::any_of(std::next(declared.begin()), declared.end(), [&](const auto& entry) {
            return !equivalent(declared.begin()->second, entry.second);
        });
    if (candidates.size() != 1 || incompatible) {
        result.status = ControlStatus::InvalidArgument;
        result.ambiguous = true;
    } else {
        result.status = ControlStatus::Ok;
        result.binding = std::move(candidates.front());
    }
    return result;
}
} // namespace detail

RouteManager::RouteManager(const DeviceManager& devices)
    : devices_(devices)
{
}

std::optional<RouteTarget> RouteManager::resolve(const std::string& destination) const
{
    const auto endpoint = resolve_endpoint_route(destination);
    if (endpoint.status == RouteResolutionStatus::Found) {
        return endpoint.target;
    }
    if (endpoint.status != RouteResolutionStatus::NotFound) {
        return std::nullopt;
    }
    return resolve_device(destination);
}

RouteResolution RouteManager::resolve_endpoint_route(const std::string& endpoint_id) const
{
    if (endpoint_id.empty()) {
        return {RouteResolutionStatus::NotFound, std::nullopt};
    }
    const auto devices = devices_.list();
    auto found = devices.end();
    for (auto current = devices.begin(); current != devices.end(); ++current) {
        if (current->endpoint_id != endpoint_id) {
            continue;
        }
        // Endpoint IDs are routing identities.  Ambiguity must fail closed
        // instead of selecting an arbitrary physical device.
        if (found != devices.end()) {
            return {RouteResolutionStatus::Conflict, std::nullopt};
        }
        found = current;
    }
    if (found == devices.end()) {
        return {RouteResolutionStatus::NotFound, std::nullopt};
    }
    if (!found->connection.online) {
        return {RouteResolutionStatus::Unavailable, std::nullopt};
    }
    return {RouteResolutionStatus::Found,
            RouteTarget{found->adapter,
                        found->id,
                        found->endpoint_id,
                        found->endpoint_delivery_mode}};
}

std::optional<RouteTarget> RouteManager::resolve_endpoint(const std::string& endpoint_id) const
{
    const auto resolution = resolve_endpoint_route(endpoint_id);
    if (resolution.status != RouteResolutionStatus::Found) {
        return std::nullopt;
    }
    return resolution.target;
}

std::optional<RouteTarget> RouteManager::resolve_device(const std::string& device_id) const
{
    if (device_id.empty()) {
        return std::nullopt;
    }
    const auto devices = devices_.list();
    auto found = devices.end();
    for (auto current = devices.begin(); current != devices.end(); ++current) {
        if (current->id != device_id &&
            current->identity.serial_number != device_id) {
            continue;
        }
        if (found != devices.end()) {
            return std::nullopt;
        }
        found = current;
    }
    if (found == devices.end() || !found->connection.online) {
        return std::nullopt;
    }
    return RouteTarget{found->adapter,
                       found->id,
                       found->endpoint_id,
                       found->endpoint_delivery_mode};
}

std::optional<RouteTarget> RouteManager::resolve_device(
    const std::string& selector,
    DeviceSelectorKind selector_kind) const
{
    if (selector_kind == DeviceSelectorKind::Unspecified) {
        return resolve_device(selector);
    }
    const auto device = selector_kind == DeviceSelectorKind::ProviderLocalId
        ? devices_.get(selector)
        : devices_.find_by_serial_number(selector);
    if (!device || !device->connection.online) {
        return std::nullopt;
    }
    return RouteTarget{device->adapter,
                       device->id,
                       device->endpoint_id,
                       device->endpoint_delivery_mode};
}

std::vector<DeviceSnapshot> RouteManager::list_devices() const
{
    return devices_.list();
}

} // namespace axent
