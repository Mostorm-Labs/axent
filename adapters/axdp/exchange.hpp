#pragma once

#include "axdp_usb_internal.hpp"

namespace axent::axdp {
// Bounds apply to both sides of an HID exchange, before allocating an SDK message.
inline constexpr std::size_t max_payload_bytes = 16384;
bool valid_exchange_request(const nlohmann::json& request);
AdapterMethod exchange_method();
std::vector<std::uint8_t> unhex_payload(const std::string& hex);
std::string hex_payload(const std::uint8_t* bytes, std::size_t size);
} // namespace axent::axdp
