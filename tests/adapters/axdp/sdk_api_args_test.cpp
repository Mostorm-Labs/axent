// Exercise the checked input conversion through the real SDK packet builder, without HID.
#include "sdk_codec.hpp"

#include <algorithm>
#include <iostream>
#include <stdexcept>
#include <string>

namespace {
using namespace axent::axdp;
using Json = nlohmann::json;

void verify() {
    auto codec = make_codec({});
    auto encode = [&](const std::string& api, Json args) {
        return codec->encode(Method::Exchange, {}, {{"api", api}, {"args", std::move(args)}});
    };
    auto invalid = [&](const std::string& api, Json args) {
        try { encode(api, std::move(args)); }
        catch (const std::invalid_argument&) { return; }
        throw std::runtime_error("invalid input accepted for " + api);
    };
    const std::string set_cfg = "DeviceAccessor.setConfigJsonSubIndex(const char*,size_t,const uint8_t*,size_t)";
    const auto cfg = Json{{"cfg", u8"\u53c2\u6570"}, {"sub_idx", "00fF"}};
    auto packet = encode(set_cfg, cfg);
    // 14-byte SDK frame header, 6-byte subindex header and a 32-byte padded index.
    Packet payload{0, 0, 0, 16, 0, 32, 0, 255};
    payload.resize(38, 0);
    const std::string text = u8"\u53c2\u6570";
    payload.insert(payload.end(), text.begin(), text.end());
    if (packet.size() != 14 + payload.size() || !std::equal(payload.begin(), payload.end(), packet.begin() + 14))
        throw std::runtime_error("incorrect byte lengths or argument order in subindexed configuration");
    auto args = cfg;
    args["len"] = 5;
    invalid(set_cfg, args);
    for (const auto& index : {std::string("0"), std::string("gg"), std::string(66, '0')}) {
        args = cfg;
        args["sub_idx"] = index;
        invalid(set_cfg, args);
    }
    args = cfg;
    args["cfg"] = std::string(16384 - 38 + 1, 'a');
    invalid(set_cfg, args);
    invalid("DeviceAccessorEx.setEncryptedInfoHardwareId(const char*,uint32_t)", {{"hwid", std::string(130, '0')}});
    invalid("DeviceAccessor.setNetmask(uint8_t,uint32_t)", {{"idx", -1}, {"netmask", 3}});
    invalid("DeviceAccessor.setNetmask(uint8_t,uint32_t)", {{"idx", 256}, {"netmask", 3}});
    invalid("DeviceAccessor.setUsbSpeedMode(int32_t)", {{"val", 256}});
    invalid("DeviceAccessor.setAudioMuteState(bool,uint16_t)", {{"mute", 1}, {"dst", 2}});
    invalid("DeviceAccessor.setPowerLineFreq(PowerlineFreqType)", {{"freq", 42}});
    const std::string set_mac = "DeviceAccessor.setMacAddress(uint8_t,uint64_t)";
    for (const auto& mac : {"281474976710656", "3x", "-1", "0003"}) invalid(set_mac, {{"idx", 2}, {"mac_addr", mac}});
    invalid(set_mac, {{"idx", 2}, {"mac_addr", 3}});
    invalid("DeviceAccessor.setPromptToneVolume(int32_t)", {{"volume", 1.5}});
    invalid("DeviceAccessor.setPromptToneVolume(int32_t)", {{"volume", 1ULL << 63}});
    packet = encode(set_mac, {{"idx", 2}, {"mac_addr", "73588229205"}}); // 00:11:22:33:44:55
    payload = {2, 0x00, 0x11, 0x22, 0x33, 0x44, 0x55};
    if (packet.size() != 14 + payload.size() || !std::equal(payload.begin(), payload.end(), packet.begin() + 14))
        throw std::runtime_error("incorrect decimal MAC conversion");
}
} // namespace

int main() {
    try { verify(); }
    catch (const std::exception& e) { std::cerr << e.what() << '\n'; return 1; }
}
