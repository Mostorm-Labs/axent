#pragma once

#include <cstdint>

namespace axent::local_control {

// Private Axent management extension, available before selecting a device.
inline constexpr char host_info_method[] = "axent.getHostInfo";
inline constexpr std::uint16_t host_info_method_id = 0x7fa0;
inline constexpr char list_devices_method[] = "axent.listDevices";
inline constexpr std::uint16_t list_devices_method_id = 0x7fa1;
inline constexpr char list_methods_method[] = "axent.listMethods";
inline constexpr std::uint16_t list_methods_method_id = 0x7fa2;
inline constexpr char describe_method[] = "axent.describeMethod";
inline constexpr std::uint16_t describe_method_id = 0x7fa3;
inline constexpr char call_method[] = "axent.call";
inline constexpr std::uint16_t call_method_id = 0x7fa4;
inline constexpr std::int32_t max_call_timeout_ms = 60000;
inline constexpr unsigned api_version = 1;
inline constexpr unsigned device_routing_version = 1;

} // namespace axent::local_control
