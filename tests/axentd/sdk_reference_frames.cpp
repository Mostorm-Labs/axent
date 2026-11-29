#define axdp axent_bundled_axdp
#define FbfHelper AxentBundledAxdpFbfHelper
#include "device_accessor_impl.h"
#include "message_sender.h"
#undef FbfHelper
#undef axdp

#include <map>
#include <stdexcept>

namespace sdk = axent_bundled_axdp;
using Packet = std::vector<std::uint8_t>;

namespace {
class ReferenceSender final : public sdk::MessageSender {
  public:
    ReferenceSender() : MessageSender(nullptr) {}
    int send(const std::uint8_t* data, std::uint32_t size) override {
        if (!last.empty()) throw std::runtime_error("SDK sample sent multiple frames");
        last.assign(data, data + size);
        return static_cast<int>(size);
    }
    Packet last;
};
}

std::map<std::string, Packet> reference_frames(bool alpha) {
    std::map<std::string, Packet> frames;
    auto* sender = new ReferenceSender; // The vendor accessor takes ownership.
    std::unique_ptr<sdk::DeviceAccessorImpl> device;
    if (alpha) device = std::make_unique<sdk::AlphaDeviceAccessor>(nullptr, sender, nullptr);
    else device = std::make_unique<sdk::BetaDeviceAccessor>(nullptr, sender, nullptr);
    auto record = [&](const std::string& id, int status) {
        if (status != 0 || sender->last.empty())
            throw std::runtime_error(id + " public SDK did not encode the sample");
        frames[id].swap(sender->last);
    };
#include "sdk_reference_cases.inc"
    return frames;
}
