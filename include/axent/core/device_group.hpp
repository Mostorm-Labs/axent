#pragma once

#include <functional>
#include <map>
#include <optional>
#include <string>
#include <tuple>
#include <vector>

#include "axent/core/adapter_registration.hpp"

namespace axent {

struct DeviceBindingKey {
    std::string adapter;
    std::string device_id;
    bool operator==(const DeviceBindingKey& rhs) const { return adapter == rhs.adapter && device_id == rhs.device_id; }
    bool operator<(const DeviceBindingKey& rhs) const
    {
        return std::tie(adapter, device_id) < std::tie(rhs.adapter, rhs.device_id);
    }
};

// Deployment-vouched identity. Each member is scoped to a provider. A
// preference names the provider for one method on this logical Endpoint.
struct DeviceGroup {
    std::string endpoint_id;
    std::vector<DeviceBindingKey> bindings;
    std::map<std::string, std::string> preferred_adapters;
};

// A native member alias narrows bindings while retaining the logical
// endpoint_id shared by the group's maintenance and scheduling lanes.
struct LogicalDevice {
    std::string endpoint_id;
    std::vector<DeviceSnapshot> bindings;
    bool conflict = false;
};

struct MethodSelection {
    ControlStatus status = ControlStatus::NotFound;
    bool ambiguous = false;
    std::optional<DeviceSnapshot> binding;
    std::vector<std::string> candidate_adapters;
};

struct BindingInventory {
    std::vector<DeviceSnapshot> devices;
    std::vector<DeviceGroup> groups;
};

namespace detail {
struct ProviderMethod {
    bool available = false;
    std::optional<AdapterMethod> descriptor;
};
using MethodLookup = std::function<ProviderMethod(const std::string&, const std::string&)>;
std::string physical_endpoint(const std::vector<DeviceGroup>& groups, const DeviceSnapshot& device);
std::vector<LogicalDevice> logical_devices(const std::vector<DeviceSnapshot>& devices,
                                           const std::vector<DeviceGroup>& groups);
std::optional<LogicalDevice> locate_device(const std::vector<DeviceSnapshot>& devices,
                                           const std::vector<DeviceGroup>& groups, const std::string& endpoint);
MethodSelection select_method(const std::vector<DeviceSnapshot>& devices,
                              const std::vector<DeviceGroup>& groups, const std::string& endpoint,
                              const std::string& method, const std::string& adapter,
                              const MethodLookup& lookup);
} // namespace detail
} // namespace axent
