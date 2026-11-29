#pragma once

#include "axdp_usb_internal.hpp"

namespace axent::axdp {
using Packet = std::vector<std::uint8_t>;
class SdkCodec {
  public:
    virtual ~SdkCodec() = default;
    virtual unsigned report_id() const = 0;
    virtual std::chrono::milliseconds response_timeout() const = 0;
    virtual Packet encode(Method method, std::optional<std::int32_t> value, const nlohmann::json& params) = 0;
    // Only complete, bounded frames with the expected response command/address
    // reach this decoder. The vendor parser verifies the CRC before callbacks.
    virtual std::optional<ControlResult> decode(const Packet& frame) = 0;
};
std::unique_ptr<SdkCodec> make_codec(const transport::HidDeviceInfo& device);
} // namespace axent::axdp
