#pragma once

#include "axent/control/control_contract.hpp"
#include "axent/host/axent_host.hpp"

namespace axent::daemon {

const RegisteredAdapter* find_adapter(const std::vector<RegisteredAdapter>& adapters, const std::string& name);
control::ControlResult query_directory(const AxentHost& host, const control::ControlRequest& request,
                                       bool allow_writes);

} // namespace axent::daemon
