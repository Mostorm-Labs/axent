#pragma once

#include "axdp_usb_internal.hpp"
#include <set>

namespace axent::axdp {
// AXDP acknowledges an opcode without an invocation ID. An outstanding
// unconfirmed opcode belongs to the attachment, including across idle closes.
struct AttachmentFence {
    std::mutex mutex;
    std::set<std::uint16_t> unconfirmed;
};
class NativeChannel {
  public:
    virtual ~NativeChannel() = default;
    virtual ControlOperationPtr submit(Method method, std::optional<std::int32_t> value,
                                       std::chrono::steady_clock::time_point deadline, const nlohmann::json& params) = 0;
    virtual void stop() = 0;
};
std::shared_ptr<NativeChannel> make_channel(transport::HidDeviceInfo device, HidFactory hid,
                                            std::shared_ptr<AttachmentFence> fence);
} // namespace axent::axdp
