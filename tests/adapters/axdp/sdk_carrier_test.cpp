#include "axdp_usb_internal.hpp"
#include "axent/adapters/axtp_adapter.hpp"
#include "sdk_hid_fixture.hpp"
#include "axent/control/control_contract.hpp"

#include <fstream>
#include <random>

using namespace std::chrono_literals;
using namespace axent;
using namespace axent_test::axdp_hid;

int main() {
    Bus bus;
    auto csv = std::filesystem::temp_directory_path() /
               ("sdk-carrier-" + std::to_string(std::random_device{}()) + ".csv");
    struct Cleanup {
        std::filesystem::path p;
        ~Cleanup() { std::filesystem::remove(p); }
    } cleanup{csv};
    std::ofstream(csv) << "vendorId,productId,model\n1317,42156,V20\n8137,33387,A20\n";
    std::vector<HidDeviceInfo> rows{descriptor("alpha", 1317, 42156), descriptor("beta", 8137, 33387)};
    auto reg = axent::axdp::make_sdk_registration(
        csv, [&] { return rows; }, [&] { return std::make_unique<FakeHid>(bus); });
    const auto devices = reg.adapter->discover();
    auto id = [&](const std::string& sn) {
        for (auto& d : devices)
            if (d.identity.serial_number == sn)
                return d.id;
        return std::string{};
    };
    check(devices.size() == 2 && bus.opens.empty() && reg.methods.size() == 6,
          "discover two unopened SDK bindings");
    auto info_method = std::find_if(reg.methods.begin(), reg.methods.end(),
        [](const auto& method) { return method.name == "device.getInfo"; });
    check(info_method != reg.methods.end() && info_method->contract &&
              info_method->contract->effect == MethodEffect::Read && info_method->contract->idempotent == true,
          "AXDP standard identity must publish the callable read contract");
    const auto& standards = axtp_device_methods();
    const auto standard = std::find_if(standards.begin(), standards.end(),
        [&](const auto& method) { return method.name == info_method->name; });
    check(standard != standards.end() && info_method->protocol_id == standard->protocol_id &&
              info_method->request_schema == standard->request_schema &&
              info_method->response_schema == standard->response_schema &&
              info_method->completion == standard->completion && info_method->contract == standard->contract,
          "AXTP and AXDP standard identity must have identical external routing contracts");
    auto empty = nlohmann::json::object();
    auto exchange = std::find_if(reg.methods.begin(), reg.methods.end(),
        [](const auto& method) { return method.name == "axdp.exchange"; });
    check(exchange != reg.methods.end() && exchange->contract->effect == MethodEffect::Write,
          "opaque exchange must require write access");
    for (const auto& invalid : std::vector<nlohmann::json>{
            {{"command", -1}, {"payloadHex", ""}}, {{"command", 65536}, {"payloadHex", ""}},
            {{"command", 1}, {"payloadHex", "xz"}}, {{"command", 1}, {"payloadHex", "a"}},
            {{"command", 1}, {"payloadHex", ""}, {"api", "other"}}, {{"api", "x"}, {"args", 42}}}) {
        check(!exchange->contract->validate_request(invalid), "reject malformed exchange");
    }
    auto raw = reg.adapter->call_async(id("beta"), "axdp.exchange",
        {{"command", 0x112}, {"payloadHex", "01fE"}, {"destination", 7}});
    auto command = bus.request("beta", 0x112, {1, 0xfe}, 5);
    check(word(command, 4) == 7, "preserve the requested device address");
    auto corrupt = command;
    corrupt[12] = 1;  // fixture CRC now covers a nonzero CRC field.
    bus.reply("beta", corrupt, {0xfa}, 5);
    bus.reply("beta", command, {0x0b, 0xfc}, 5);
    auto raw_result = raw->wait();
    check(raw_result.status == ControlStatus::Ok && raw_result.body.at("command") == 0x192 &&
              raw_result.body.at("payloadHex") == "0bfc",
          "exchange accepts only the matching reply with valid CRC");
    auto large = reg.adapter->call_async(id("beta"), "axdp.exchange",
        {{"command", 0x120}, {"payloadHex", std::string(150, 'a')}});
    auto fragments = bus.request("beta", 0x120, Bytes(75, 0xaa), 5);
    bus.reply("beta", fragments, Bytes(80, 0xbb), 5);
    auto large_result = large->wait();
    check(large_result.status == ControlStatus::Ok &&
              large_result.body.at("payloadHex") == std::string(160, 'b'),
          "long request and reply preserve bytes across multiple HID reports");
    auto a = reg.adapter->call_async(id("alpha"), "axdp.getPromptToneVolume", empty);
    auto b = reg.adapter->call_async(id("beta"), "axdp.getPromptToneVolume", empty);
    auto ar = bus.request("alpha", 0x217, {}, 0);
    auto br = bus.request("beta", 0x217, {}, 5);
    bus.reply("beta", br, {37, 0, 0, 0}, 5);
    bus.reply("alpha", ar, {0, 0, 0, 0}, 0);
    check(a->wait().body.at("volume") == 0 && b->wait().body.at("volume") == 37,
          "reverse order SDK callbacks on separate channels");
    auto w = reg.adapter->call_async(id("beta"), "axdp.setPromptToneVolume", {{"volume", 39}});
    auto wr = bus.request("beta", 0x216, {0, 0, 0, 39}, 5);
    bus.reply("beta", wr, {0, 0, 0, 0}, 5);
    check(w->wait().body.at("acknowledged") == true, "write requires SDK ACK");
    auto info = reg.adapter->call_async(id("beta"), "device.getInfo", empty);
    auto ir = bus.request("beta", 2, {}, 5);
    bus.reply("beta", ir, {0, 1, 0, 1, 0, 0, 0, 9, 3, 'A', '2', '0', 4, 'b', 'e', 't', 'a'}, 5);
    auto identity = info->wait();
    check(control::validate_payload("device.getInfo", control::PayloadRole::Response, identity.body),
          "Beta identity passes the installed standard response validator");
    check(identity.body.at("product").at("model") == "A20" &&
              identity.body.at("identity").at("serialNumber") == "beta",
          "actual SDK identity callback");
    auto bad_identity = reg.adapter->call_async(id("beta"), "device.getInfo", empty);
    auto ir2 = bus.request("beta", 2, {}, 5);
    bus.reply("beta", ir2, {0, 1, 0, 1, 0, 0, 0, 9, 3, 'A', '2', '0', 5, 'o', 't', 'h', 'e', 'r'}, 5);
    check(bad_identity->wait().status == ControlStatus::NotSupported,
          "unrelated cascade identity never identifies the selected device");

    auto alpha_info =
        reg.adapter->call_async(id("alpha"), "device.getInfo", {{"includeCapabilitySummary", false}});
    auto air = bus.request("alpha", 3, {}, 0);
    Bytes legacy(97);
    std::copy_n("V20", 3, legacy.begin());
    std::copy_n("1.2", 3, legacy.begin() + 32);
    std::copy_n("alpha", 5, legacy.begin() + 64);
    bus.reply("alpha", air, legacy, 0);
    const auto alpha_identity = alpha_info->wait();
    check(control::validate_payload("device.getInfo", control::PayloadRole::Response, alpha_identity.body),
          "Alpha identity passes the installed standard response validator");
    check(alpha_identity.body.at("product").at("model") == "V20" &&
              alpha_identity.body.at("identity").at("serialNumber") == "alpha",
          "multi-report Alpha SDK fixed-width identity");
    if (alpha_identity.body.contains("software"))
        check(alpha_identity.body.at("software").at("components").at(0).at("version") == "1.2",
              "published optional firmware version must come from the device");

    auto blind = reg.adapter->call_async(id("alpha"), "axdp.setHumanDetectionBlind", {{"enabled", false}});
    auto bsr = bus.request("alpha", 0x214, {0, 0, 0, 0}, 0);
    bus.reply("alpha", bsr, {0, 0, 0, 0}, 0);
    check(blind->wait().body.at("acknowledged") == true, "SDK accepted false setting");
    auto read_blind = reg.adapter->call_async(id("alpha"), "axdp.getHumanDetectionBlind", empty);
    auto bgr = bus.request("alpha", 0x215, {}, 0);
    auto wrong = bgr;
    wrong[9] -= 1;
    bus.reply("alpha", wrong, {0, 0, 0, 0}, 0);
    bus.reply("alpha", bgr, {1}, 0);
    check(read_blind->wait().body.at("enabled") == true, "only expected method feeds SDK callback");
    check(bus.opens["alpha"] == 1 && bus.opens["beta"] == 1, "one live handle per selected device");
    const auto started = std::chrono::steady_clock::now();
    auto unacked =
        reg.adapter->call_async(id("beta"), "axdp.setPromptToneVolume", {{"volume", 0}}, {5s, {}});
    auto delayed = bus.request("beta", 0x216, {0, 0, 0, 0}, 5);
    auto no_ack = unacked->wait();
    check(no_ack.status == ControlStatus::NotSupported && no_ack.body.at("delivery") == "unknown" &&
              no_ack.body.at("retryable") == false && std::chrono::steady_clock::now() - started < 4s,
          "SDK response timeout precedes the five-second caller deadline and preserves unknown delivery");

    reg.release_control_binding(id("beta"));
    check(bus.closes["beta"] == 1 && bus.closes["alpha"] == 0,
          "last binding lease closes only its selected channel");
    auto repeated = reg.adapter->call(id("beta"), "axdp.setPromptToneVolume", {{"volume", 1}});
    check(repeated.status != ControlStatus::Ok && repeated.body.at("delivery") == "not_sent" &&
              bus.writes["beta"].empty(),
          "late ACK cannot confirm a new write after lease reopen");
    auto alias = reg.adapter->call(id("beta"), "axdp.exchange",
        {{"command", 0x216}, {"payloadHex", "0000002a"}});
    check(alias.status == ControlStatus::Busy && alias.body.at("delivery") == "not_sent",
          "raw request cannot evade the unconfirmed wire command fence");
    bus.reply("beta", delayed, {0, 0, 0, 0}, 5);
    auto independent = reg.adapter->call_async(id("beta"), "axdp.getPromptToneVolume", empty);
    auto next_read = bus.request("beta", 0x217, {}, 5);
    bus.reply("beta", next_read, {21, 0, 0, 0}, 5);
    check(independent->wait().body.at("volume") == 21,
          "late write ACK cannot complete a different SDK operation");
    auto unplugged = reg.adapter->call_async(id("beta"), "axdp.getHumanDetectionBlind", empty);
    bus.request("beta", 0x215, {}, 5);
    rows.clear();
    reg.adapter->discover();
    check(unplugged->wait().body.at("delivery") == "unknown" && bus.closes["beta"] == 2,
          "unplug quiesces in-flight SDK request");
    rows.push_back(descriptor("beta", 8137, 33387));
    reg.adapter->discover();
    auto reattached = reg.adapter->call_async(id("beta"), "axdp.setPromptToneVolume", {{"volume", 50}});
    auto attached_write = bus.request("beta", 0x216, {0, 0, 0, 50}, 5);
    bus.reply("beta", attached_write, {0xfe, 0xff, 0xff, 0xff}, 5);
    auto rejected = reattached->wait();
    check(rejected.status != ControlStatus::Ok && rejected.body.at("delivery") == "completed",
          "reattached device receives explicit call; SDK device rejection is a confirmed failure");
    check(bus.closes["alpha"] == 1, "unplug closes remaining native carrier");
}
