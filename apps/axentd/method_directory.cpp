#include "method_directory.hpp"

#include <algorithm>
#include <map>

#include "local_control_contract.hpp"
#include "method_contract.hpp"

namespace axent::daemon {
using Json = nlohmann::json;

const RegisteredAdapter* find_adapter(const std::vector<RegisteredAdapter>& adapters, const std::string& name)
{
    const auto it = std::find_if(adapters.begin(), adapters.end(),
                                 [&](const auto& item) { return item.metadata.name == name; });
    return it == adapters.end() ? nullptr : &*it;
}

namespace {
Json binding_row(const DeviceSnapshot& device, const RegisteredAdapter* adapter)
{
    return {{"endpointId", device.endpoint_id}, {"adapter", device.adapter}, {"deviceId", device.id},
            {"model", device.identity.model}, {"serialNumber", device.identity.serial_number},
            {"transport", device.connection.transport}, {"online", device.connection.online},
            {"version", adapter ? adapter->version : ""}, {"bindingSource", adapter ? adapter->binding_source : ""},
            {"scanStale", adapter && adapter->scan_stale}};
}

Json list_devices(const HostCatalogSnapshot& snapshot)
{
    Json rows = Json::array();
    for (const auto& device : snapshot.logical_devices()) {
        Json bindings = Json::array();
        bool online = false, usable = false, stale = false;
        for (const auto& binding : device.bindings) {
            const auto* adapter = find_adapter(snapshot.adapters, binding.adapter);
            online |= binding.connection.online;
            usable |= binding.connection.online && adapter && adapter->metadata.available;
            stale |= adapter && adapter->scan_stale;
            bindings.push_back(binding_row(binding, adapter));
        }
        // Preserve the v1 fields used by clients with a single binding.
        Json row = bindings.size() == 1 ? bindings.front() : Json::object();
        row["endpointId"] = device.endpoint_id;
        const bool configured = std::any_of(snapshot.groups.begin(), snapshot.groups.end(),
                                            [&](const auto& group) { return group.endpoint_id == device.endpoint_id; });
        row["groupingSource"] = configured ? "configuration" :
            (!device.bindings.empty() && !device.bindings.front().physical_endpoint_id.empty()
             ? "verified_physical_id" : "adapter_endpoint");
        row["online"] = online;
        row["addressable"] = usable && !device.endpoint_id.empty() && !device.conflict;
        row["scanStale"] = stale;
        row["bindings"] = std::move(bindings);
        rows.push_back(std::move(row));
    }
    return {{"devices", std::move(rows)}};
}

Json semantics(const Json& descriptor)
{
    Json result = Json::object();
    for (const auto* key : {"requestSchema", "responseSchema", "scope", "permission", "sideEffect",
                            "idempotent", "completion", "callable"}) {
        if (descriptor.contains(key)) result[key] = descriptor.at(key);
    }
    return result;
}

control::ControlResult global_description(const std::vector<RegisteredAdapter>& adapters,
                                          const std::string& method, bool allow_writes, const std::string& qualifier)
{
    Json descriptor;
    Json sources = Json::array();
    for (const auto& adapter : adapters) {
        if (!adapter.metadata.available || (!qualifier.empty() && qualifier != adapter.metadata.name)) continue;
        for (const auto& candidate : adapter.methods) {
            if (candidate.name != method) continue;
            auto detail = describe_method(adapter, candidate, allow_writes);
            if (descriptor.is_null()) {
                descriptor = detail;
            } else {
                if (semantics(descriptor) != semantics(detail)) return {control::ControlStatus::invalid_argument(), {}};
                // Keep only common fields at the top level. Per-module IDs and
                // provenance remain accessible in sources.
                for (auto field = descriptor.begin(); field != descriptor.end();) {
                    if (!detail.contains(field.key()) || detail.at(field.key()) != field.value())
                        field = descriptor.erase(field);
                    else ++field;
                }
            }
            Json source = {{"adapter", adapter.metadata.name}, {"version", adapter.version},
                           {"bindingSource", adapter.binding_source}};
            if (candidate.protocol_id) source["protocolId"] = *candidate.protocol_id;
            sources.push_back(std::move(source));
        }
    }
    if (sources.empty()) return {control::ControlStatus::not_supported(), {}};
    if (sources.size() > 1) {
        for (const auto* key : {"adapter", "version", "bindingSource"}) descriptor.erase(key);
    }
    descriptor["sources"] = std::move(sources);
    return {control::ControlStatus::success(), std::move(descriptor)};
}

bool has_name(const Json& object, const char* key)
{
    return object.contains(key) && object.at(key).is_string() &&
           !object.at(key).get_ref<const std::string&>().empty();
}
} // namespace

control::ControlResult query_directory(const AxentHost& host, const control::ControlRequest& request,
                                       bool allow_writes)
{
    const auto& params = request.params;
    if (!request.source_endpoint_id.empty() || !request.destination_endpoint_id.empty() || !params.is_object())
        return {control::ControlStatus::invalid_argument(), {}};
    const auto snapshot = host.catalog_snapshot();
    if (request.method == local_control::list_devices_method) {
        if (!params.empty()) return {control::ControlStatus::invalid_argument(), {}};
        return {control::ControlStatus::success(), list_devices(snapshot)};
    }
    const bool describe = request.method == local_control::describe_method;
    const bool has_target = params.contains("target");
    const bool qualified = params.contains("adapter");
    if ((!describe && !has_target) || (has_target && !has_name(params, "target")) ||
        (qualified && !has_name(params, "adapter")) || (describe && !has_name(params, "method")) ||
        params.size() != static_cast<unsigned>(has_target) + qualified + describe)
        return {control::ControlStatus::invalid_argument(), {}};
    const auto qualifier = params.value("adapter", std::string{});
    if (!has_target) return global_description(snapshot.adapters, params.at("method"), allow_writes, qualifier);

    const auto target = params.at("target").get<std::string>();
    const auto device = snapshot.locate_device(target);
    if (!device) return {control::ControlStatus::not_found(), {}};
    if (device->conflict) return {control::ControlStatus::unavailable(), {}};
    if (describe) {
        const auto name = params.at("method").get<std::string>();
        const auto route = snapshot.select_method(target, name, qualifier);
        if (route.ambiguous) {
            return {control::ControlStatus::success(), {{"target", target}, {"name", name}, {"callable", false},
                    {"ambiguous", true}, {"candidates", route.candidate_adapters}}};
        }
        if (!route.binding) {
            if (route.status == ControlStatus::NotSupported) return {control::ControlStatus::not_supported(), {}};
            if (route.status == ControlStatus::NotFound) return {control::ControlStatus::not_found(), {}};
            return {control::ControlStatus::unavailable(), {}};
        }
        const auto* adapter = find_adapter(snapshot.adapters, route.binding->adapter);
        if (!adapter) return {control::ControlStatus::unavailable(), {}};
        for (const auto& candidate : adapter->methods) {
            if (candidate.name == name)
                return {control::ControlStatus::success(), describe_method(*adapter, candidate, allow_writes)};
        }
        return {control::ControlStatus::not_supported(), {}};
    }

    Json result{{"target", target}, {"methods", Json::array()}};
    const RegisteredAdapter* single = nullptr;
    std::size_t available = 0;
    bool matched = false;
    for (const auto& binding : device->bindings) {
        if (qualified && binding.adapter != qualifier) continue;
        matched = true;
        const auto* adapter = find_adapter(snapshot.adapters, binding.adapter);
        if (!binding.connection.online || !adapter || !adapter->metadata.available) continue;
        ++available;
        single = adapter;
        for (const auto& candidate : adapter->methods) {
            const auto route = snapshot.select_method(target, candidate.name, qualifier);
            auto row = method_summary(*adapter, candidate, allow_writes);
            row["selected"] = route.binding && route.binding->adapter == binding.adapter &&
                              route.binding->id == binding.id;
            if (route.ambiguous) row["candidates"] = route.candidate_adapters;
            result.at("methods").push_back(std::move(row));
        }
    }
    if (!matched) return {control::ControlStatus::not_found(), {}};
    if (!available) return {control::ControlStatus::unavailable(), {}};
    if (available == 1) {
        result["adapter"] = single->metadata.name;
        result["version"] = single->version;
        result["bindingSource"] = single->binding_source;
    }
    return {control::ControlStatus::success(), std::move(result)};
}
} // namespace axent::daemon
