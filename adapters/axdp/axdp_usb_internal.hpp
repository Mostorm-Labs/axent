#pragma once

#include <functional>
#include <map>
#include <optional>
#include "axent/adapters/axdp_usb.hpp"
#include "hidapi/hid_transport.hpp"

namespace axent::axdp {

enum class Method { GetDeviceInfo, GetPromptVolume, SetPromptVolume, GetHumanDetectionBlind, SetHumanDetectionBlind, Exchange };
struct SdkReply {
    bool ok;
    std::int32_t value;
};
using ReplyCallback = std::function<void(SdkReply)>;
// A non-blocking SDK submission. Zero accepts the request; completion is
// delivered separately and is correlated by the backend to this submission.
using Submit =
    std::function<int(const transport::HidDeviceInfo&, std::optional<std::int32_t>, ReplyCallback)>;
using Enumerate = std::function<std::vector<transport::HidDeviceInfo>()>;
using HidFactory = std::function<std::unique_ptr<transport::IHidBackend>()>;
AdapterRegistration make_sdk_registration(std::filesystem::path csv, Enumerate enumerate, HidFactory hid);
using Diagnostics = std::function<void(const std::string&)>;
AdapterRegistration make_registration(std::filesystem::path csv, Enumerate enumerate,
                                      std::map<Method, Submit> methods, Diagnostics diagnostics = {});

} // namespace axent::axdp
