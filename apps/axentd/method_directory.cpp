#include "method_directory.hpp"

#include <algorithm>
#include <map>

#include "local_control_contract.hpp"
#include "method_contract.hpp"

namespace axent::daemon {
namespace {
using Json = nlohmann::json;

const RegisteredAdapter* find_adapter(const std::vector<RegisteredAdapter>& adapters, const std::string& name)
{
    const auto it = std::find_if(adapters.begin(), adapters.end(),
                                 [&](const auto& item) { return item.metadata.name == name; });
    return it == adapters.end() ? nullptr : &*it;
}

Json list_devices(const std::vector<DeviceSnapshot>& devices, const std::vector<RegisteredAdapter>& adapters)
{
    std::map<std::string, unsigned> claims;
    for (const auto& device : devices) ++claims[device.endpoint_id];
    Json rows = Json::array();
    for (const auto& device : devices) {
        const auto* adapter = find_adapter(adapters, device.adapter);
        rows.push_back({
            {"endpointId", device.endpoint_id}, {"adapter", device.adapter}, {"deviceId", device.id},
            {"model", device.identity.model}, {"serialNumber", device.identity.serial_number},
            {"transport", device.connection.transport}, {"online", device.connection.online},
            {"addressable", device.connection.online && !device.endpoint_id.empty() && claims[device.endpoint_id] == 1
                                && adapter && adapter->metadata.available},
            {"version", adapter ? adapter->version : ""}, {"bindingSource", adapter ? adapter->binding_source : ""},
            {"scanStale", adapter && adapter->scan_stale}
        });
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
                                          const std::string& method, bool allow_writes)
{
    Json descriptor;
    Json sources = Json::array();
    for (const auto& adapter : adapters) {
        if (!adapter.metadata.available) continue;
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

DeviceTarget resolve_target(const std::vector<DeviceSnapshot>& devices, const std::string& endpoint)
{
    const DeviceSnapshot* match = nullptr;
    for (const auto& device : devices) {
        if (device.endpoint_id == endpoint) {
            if (match) return {ControlStatus::Unavailable, nullptr};
            match = &device;
        }
    }
    if (!match) return {ControlStatus::NotFound, nullptr};
    if (!match->connection.online) return {ControlStatus::Unavailable, nullptr};
    return {ControlStatus::Ok, match};
}

control::ControlResult query_directory(const AxentHost& host, const control::ControlRequest& request,
                                       bool allow_writes)
{
    const auto& params = request.params;
    if (!request.source_endpoint_id.empty() || !request.destination_endpoint_id.empty() || !params.is_object())
        return {control::ControlStatus::invalid_argument(), {}};
    const auto snapshot = host.catalog_snapshot();
    const auto& adapters = snapshot.adapters;
    if (request.method == local_control::list_devices_method) {
        if (!params.empty()) return {control::ControlStatus::invalid_argument(), {}};
        return {control::ControlStatus::success(), list_devices(snapshot.devices, adapters)};
    }
    const bool describe = request.method == local_control::describe_method;
    if (describe && (!has_name(params, "method") || params.size() != (params.contains("target") ? 2U : 1U)))
        return {control::ControlStatus::invalid_argument(), {}};
    if (describe && !params.contains("target")) return global_description(adapters, params.at("method"), allow_writes);
    if (!has_name(params, "target") || (!describe && params.size() != 1))
        return {control::ControlStatus::invalid_argument(), {}};

    const auto target = params.at("target").get<std::string>();
    const auto found = resolve_target(snapshot.devices, target);
    if (!found.device) return {found.status == ControlStatus::NotFound ? control::ControlStatus::not_found()
                                                                      : control::ControlStatus::unavailable(), {}};
    const auto* adapter = find_adapter(adapters, found.device->adapter);
    if (!adapter || !adapter->metadata.available) return {control::ControlStatus::unavailable(), {}};
    Json methods = Json::array();
    for (const auto& candidate : adapter->methods) {
        if (describe) {
            if (candidate.name == params.at("method")) {
                return {control::ControlStatus::success(), describe_method(*adapter, candidate, allow_writes)};
            }
        } else {
            methods.push_back(method_summary(*adapter, candidate, allow_writes));
        }
    }
    if (describe) return {control::ControlStatus::not_supported(), {}};
    return {control::ControlStatus::success(), {{"target", target}, {"adapter", adapter->metadata.name},
            {"version", adapter->version}, {"bindingSource", adapter->binding_source}, {"methods", std::move(methods)}}};
}
} // namespace axent::daemon
