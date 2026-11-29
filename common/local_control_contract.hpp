#pragma once

#include <cstdint>

namespace axent::local_control {

// Private Axent management extension, available before selecting a device.
inline constexpr char host_info_method[] = "axent.getHostInfo";
inline constexpr std::uint16_t host_info_method_id = 0x7fa0;
inline constexpr unsigned api_version = 1;

} // namespace axent::local_control
