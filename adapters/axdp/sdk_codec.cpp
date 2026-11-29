#include "sdk_codec.hpp"
#include "exchange.hpp"
#include "axent/control/control_contract.hpp"
// Match the private namespace of the linked vendor archive. No SDK type
// crosses sdk_codec.hpp or the adapter's installed header.
#define axdp axent_bundled_axdp
#define FbfHelper AxentBundledAxdpFbfHelper
#include "device_accessor_impl.h"
#include "message_sender.h"
#undef FbfHelper
#undef axdp
#include "sdk_api_dispatch.hpp"
#include <algorithm>

namespace axent::axdp {
namespace {
namespace sdk = ::axent_bundled_axdp;
using Json = nlohmann::json;

ControlResult rejected(const char* reason) {
    return {ControlStatus::NotSupported, {{"error", reason}, {"delivery", "completed"}}};
}

class PacketSender final : public sdk::MessageSender {
  public:
    PacketSender() : MessageSender(nullptr) {}
    int send(const std::uint8_t* bytes, std::uint32_t size) override {
        if (++count != 1 || size > sdk::kHeaderSize + max_payload_bytes)
            return -1;
        packet.assign(bytes, bytes + size);
        return static_cast<int>(size);
    }
    unsigned count = 0;
    Packet packet;
};

template <class Accessor> class SelectedAccessor final : public Accessor {
  public:
    explicit SelectedAccessor(PacketSender* sender) : Accessor(nullptr, sender, nullptr) {}
    using Accessor::onRxData;
    std::chrono::milliseconds response_timeout() const {
        return std::chrono::milliseconds(this->default_timeout_ms_);
    }
};

// Validate the Beta SDK's count/length-prefixed callback storage before
// passing a device-provided packet to its fixed-size DeviceInfo buffers.
bool valid_beta_info(const std::uint8_t* p, std::size_t size) {
    if (size < 2)
        return false;
    const unsigned count = (unsigned(p[0]) << 8) | p[1];
    if (count == 0 || count > MAX_CASCADE_DEVS)
        return false;
    std::size_t at = 2;
    for (unsigned i = 0; i < count; ++i) {
        if (size - at < 6)
            return false;
        std::uint32_t flags = 0;
        for (unsigned j = 2; j < 6; ++j)
            flags = (flags << 8) | p[at + j];
        at += 6;
        for (unsigned field = 0; flags; ++field, flags >>= 1) {
            if (!(flags & 1))
                continue;
            if (at == size)
                return false;
            const auto n = p[at++];
            if (n > size - at || (field < 5 && n >= sizeof(sdk::DeviceInfo::product_name)) ||
                (field == 5 && n != sizeof(sdk::DeviceInfo::index_id)))
                return false;
            at += n;
        }
    }
    return at == size;
}
std::string field(const char* value, std::size_t size) {
    return std::string(value, std::find(value, value + size, '\0'));
}

template <class Accessor, unsigned ReportId>
class Codec final : public SdkCodec, private sdk::EventCallbackDelegate {
  public:
    explicit Codec(transport::HidDeviceInfo descriptor)
        : descriptor_(std::move(descriptor)), sender_(new PacketSender), engine_(sender_) {
        engine_.registerCbDelegate(this);
    }
    ~Codec() override { engine_.unregisterCbDelegate(this); }
    unsigned report_id() const override { return ReportId; }
    std::chrono::milliseconds response_timeout() const override { return engine_.response_timeout(); }
    Packet encode(Method method, std::optional<std::int32_t> value, const Json& params) override {
        method_ = method;
        value_ = value;
        sender_->packet.clear();
        sender_->count = 0;
        int status = -1;
        switch (method) {
        case Method::Exchange:
            if (params.contains("api")) {
                status = dispatch_sdk_api(engine_, ReportId == 0, params.at("api").get<std::string>(),
                                          params.at("args"));
                break;
            } else {
                auto bytes = unhex_payload(params.at("payloadHex").get_ref<const std::string&>());
                sdk::ProtocolMessage frame(params.at("command").get<std::uint16_t>(), bytes.data(),
                    static_cast<std::uint16_t>(bytes.size()), params.value("destination", 2));
                return Packet(frame.data(), frame.data() + frame.length());
            }
        case Method::GetDeviceInfo:
            status = engine_.getDeviceInfo();
            break;
        case Method::GetPromptVolume:
            status = engine_.getPromptToneVolume();
            break;
        case Method::SetPromptVolume:
            status = engine_.setPromptToneVolume(value.value());
            break;
        case Method::GetHumanDetectionBlind:
            status = engine_.getHumanDetectionBlind();
            break;
        case Method::SetHumanDetectionBlind:
            status = engine_.setHumanDetectionBlind(static_cast<sdk::EnableState>(value.value()));
            break;
        }
        return status == 0 && sender_->count == 1 ? std::move(sender_->packet) : Packet{};
    }
    std::optional<ControlResult> decode(const Packet& frame) override {
        const auto n = frame.size() - sdk::kHeaderSize;
        if (method_ == Method::Exchange) {
            // The generic SDK parser checks the CRC without running a typed callback
            // that may assume a particular payload layout or require extra state.
            sdk::MessageParser parser;
            if (parser.parse(frame.data(), static_cast<std::uint16_t>(frame.size())) !=
                sdk::MessageParser::ParseState::Done)
                return {};
            auto message = parser.message();
            return ControlResult{ControlStatus::Ok, {{"command", message->header().cmd()},
                {"payloadHex", hex_payload(message->payload().data(), message->header().len())}}};
        }
        if (method_ == Method::GetDeviceInfo) {
            if (ReportId == 0 ? n != sizeof(sdk::DevInfoSt)
                              : !valid_beta_info(frame.data() + sdk::kHeaderSize, n))
                return {};
        } else if (method_ == Method::GetHumanDetectionBlind || method_ == Method::SetHumanDetectionBlind) {
            // Vendor convert() accepts one-, two- and four-byte state fields.
            if (n != 1 && n != 2 && n != 4) return {};
        } else if (n != 4) {
            return {};
        }
        Packet report(1, ReportId);
        report.insert(report.end(), frame.begin(), frame.end());
        result_.reset();
        engine_.onRxData(report.data(), static_cast<std::uint16_t>(report.size()));
        return std::move(result_);
    }

  private:
    void onGetPromptToneVolume(std::int32_t volume) override {
        result_ = ControlResult{ControlStatus::Ok, {{"volume", volume}}};
    }
    void onSetPromptToneVolume(std::int32_t status) override { acknowledge(status == 0); }
    void onGetHumanDetectionBlind(int enabled) override {
        result_ = (enabled == 0 || enabled == 1)
                      ? ControlResult{ControlStatus::Ok, {{"enabled", enabled == 1}}}
                      : rejected("invalid AXDP blind mode");
    }
    void onSetHumanDetectionBlind(sdk::EnableState enabled) override {
        acknowledge(value_ && static_cast<int>(enabled) == *value_);
    }
    void acknowledge(bool ok) {
        result_ = ok ? ControlResult{ControlStatus::Ok, {{"acknowledged", true}}}
                     : rejected("device rejected AXDP setting");
    }
    void onGetDeviceInformation(const sdk::DeviceInfo* infos, std::uint16_t count) override {
        result_ = rejected("AXDP identity missing or ambiguous");
        const std::size_t width = ReportId == 0 ? 32 : sizeof(sdk::DeviceInfo::product_name);
        const sdk::DeviceInfo* selected = nullptr;
        for (unsigned i = 0; i < count; ++i) {
            const auto serial = field(infos[i].serial_number, width);
            if (!descriptor_.serialNumber.empty() && !serial.empty() && serial != descriptor_.serialNumber)
                continue;
            if (count > 1 && (serial.empty() || serial != descriptor_.serialNumber))
                continue;
            if (selected)
                return;
            selected = &infos[i];
        }
        if (!selected)
            return;
        const auto serial = field(selected->serial_number, width);
        const auto unique = ReportId == 0 ? std::string{} : field(selected->unique_id, width);
        const auto model = field(selected->product_name, width);
        const auto device_id = !unique.empty() ? unique : serial;
        if (model.empty() || device_id.empty())
            return;
        Json identity{{"deviceId", device_id},
                      {"vendorId", std::to_string(descriptor_.vendorId)},
                      {"productId", std::to_string(descriptor_.productId)}};
        if (!serial.empty())
            identity["serialNumber"] = serial;
        Json info{{"identity", std::move(identity)},
                  {"product", {{"model", model}, {"productType", "unknown"}}}};
        const auto revision = ReportId == 0 ? std::string{} : field(selected->phy_version, width);
        if (!revision.empty() && revision.size() <= 32)
            info["hardware"] = {{"revision", revision}};
        const auto version = field(selected->soft_version, width);
        if (!version.empty()) {
            Json software{{"components", Json::array({{{"id", "firmware"}, {"version", version}}})}};
            // Older pinned schemas omit array metadata for this optional field.
            if (control::validate_object("DeviceSoftware", software)) info["software"] = std::move(software);
        }
        // JSON requires UTF-8. A device may send arbitrary legacy text.
        try {
            (void)info.dump();
        } catch (const Json::type_error&) {
            return;
        }
        result_ = ControlResult{ControlStatus::Ok, std::move(info)};
    }
    transport::HidDeviceInfo descriptor_;
    PacketSender* sender_; // owned by MessageEngine
    SelectedAccessor<Accessor> engine_;
    Method method_ = Method::GetDeviceInfo;
    std::optional<std::int32_t> value_;
    std::optional<ControlResult> result_;
};
} // namespace

std::unique_ptr<SdkCodec> make_codec(const transport::HidDeviceInfo& d) {
    // Initialize both legacy process-wide lookup tables before any lane uses
    // them concurrently. Subsequent vendor calls only read the tables.
    static std::once_flag ready;
    std::call_once(ready, [] { sdk::ProtocolMessage initialize(0, nullptr, 0, 2, 1); });
    // The three Alpha USB pairs and default Beta selection come from the
    // pinned SDK's file-local FindDeviceProtocol() in src/axdp_api.cpp.
    if ((d.vendorId == 1317 && d.productId == 42156) || (d.vendorId == 1574 && d.productId == 42699) ||
        (d.vendorId == 1575 && d.productId == 42670))
        return std::make_unique<Codec<sdk::AlphaDeviceAccessor, 0>>(d);
    return std::make_unique<Codec<sdk::BetaDeviceAccessor, 5>>(d);
}
} // namespace axent::axdp
