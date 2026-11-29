#pragma once

#include <filesystem>
#include <vector>
#include "axent/core/device_group.hpp"

namespace axent::daemon {

std::vector<DeviceGroup> load_device_groups(const std::filesystem::path& file);

} // namespace axent::daemon
