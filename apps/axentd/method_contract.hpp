#pragma once

#include "axent/control/control_contract.hpp"
#include "axent/core/adapter_registration.hpp"

namespace axent::daemon {

bool standard_method_contract(const AdapterMethod& method);
bool method_schema_supported(const AdapterMethod& method);
bool method_callable(const AdapterMethod& method, bool allow_writes = false);
bool valid_method_payload(const AdapterMethod& method, control::PayloadRole role, const nlohmann::json& value);
nlohmann::json method_summary(const RegisteredAdapter& adapter, const AdapterMethod& method, bool allow_writes = false);
nlohmann::json describe_method(const RegisteredAdapter& adapter, const AdapterMethod& method, bool allow_writes = false);

} // namespace axent::daemon
