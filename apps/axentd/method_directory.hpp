#pragma once

#include "axent/control/control_contract.hpp"
#include "axent/host/axent_host.hpp"

namespace axent::daemon {

struct DeviceTarget {
    ControlStatus status;
    const DeviceSnapshot* device;
};

DeviceTarget resolve_target(const std::vector<DeviceSnapshot>& devices, const std::string& endpoint);
control::ControlResult query_directory(const AxentHost& host, const control::ControlRequest& request,
                                       bool allow_writes);

} // namespace axent::daemon
