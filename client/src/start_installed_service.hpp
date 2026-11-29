#pragma once

#include <chrono>

#include "axent/client/client.hpp"

namespace axent::client::detail {

// Ask the platform manager to start the already-installed AXTP service.
// Endpoint readiness is checked by the same caller that owns the activation lock.
Result start_installed_service(std::chrono::steady_clock::time_point deadline);

} // namespace axent::client::detail
