#include "axtp_device_fixture.hpp"
#include "../adapters/axdp/sdk_hid_fixture.hpp"

#include "axtp_adapter_test_seam.hpp"
#include "axdp_usb_internal.hpp"
#include "axent/client/client.hpp"
#include "axent/host/axent_host.hpp"
#include "core/protocol/generated/axtp_ids_generated.h"
#include "device_info_control.hpp"

#include <fstream>

namespace {
using namespace std::chrono_literals;
using axent_test::axdp_hid::check;
using Json = nlohmann::json;

Json body(const axent::client::Result& reply)
{
    if (!reply.ok()) throw std::runtime_error(reply.code + ": " + reply.message);
    return Json::parse(reply.result_json);
}

void verify(const std::filesystem::path& csv)
{
    const std::string path = "usb/dual-unit";
    const std::string serial = "DUAL-UNIT";
    auto physical = axent_test::axdp_hid::descriptor(path, 8137, 33387);
    physical.serialNumber = serial;
    std::ofstream(csv) << "vendorId,productId,model\n8137,33387,A20\n";
    axent_test::axtp_device::Counters axtp;
    axent_test::axdp_hid::Bus axdp;
    axent::AxentHost host;
    axent::AxentHostOptions options;
    options.enable_mock_adapter = false;
    options.enable_axtp_adapter = true;
    options.axtp.selector.vendor_id = physical.vendorId;
    options.axtp.selector.product_id = physical.productId;
    options.axtp.selector.shared_open = true;
    options.axtp.enable_media = false;
    options.axtp.enable_session_health_probe = false;
    options.axtp_adapter_factory = [&](axent::AxtpAdapterConfig config) {
        return axent::testing::AxtpAdapterTestSeam::make(std::move(config), [&](const auto& hid) {
            // AXTP uses the stable serial rather than retaining a stale HID
            // path across replug. Together these match our single interface.
            check(hid.sharedOpen && hid.serialNumber == serial && hid.vendorId == physical.vendorId &&
                  hid.productId == physical.productId && hid.usagePage == physical.usagePage &&
                  hid.usage == physical.usage, "AXTP must select the shared physical interface");
            return std::make_unique<axent_test::axtp_device::DeviceTransport>(
                axtp, serial, std::shared_future<void>{});
        }, {physical});
    };
    check(host.start(std::move(options)), "start AXTP host");
    auto module = axent::axdp::make_sdk_registration(csv,
        [&] { return std::vector<axent::transport::HidDeviceInfo>{physical}; },
        [&] { return std::make_unique<axent_test::axdp_hid::FakeHid>(axdp); });
    std::string error;
    check(host.register_adapter(std::move(module), error), "register the production AXDP SDK adapter");
    const std::string target = "endpoint/dual-unit";
    axent::DeviceGroup group{target, {}, {{"device.getInfo", "axtp"}}};
    for (const auto& binding : host.discover_devices()) group.bindings.push_back({binding.adapter, binding.id});
    check(group.bindings.size() == 2 && host.configure_device_groups({group}, error),
          "configure two discovered bindings as one logical device");
    {
        axent::daemon::DeviceInfoControl read_only(host, 30s, "foreground", false);
        check(read_only.start("127.0.0.1", 0), "start the default read-only endpoint");
        axent::client::Client observer;
        check(observer.connect("ws://127.0.0.1:" + std::to_string(read_only.local_port()), "observer", 2s).ok(),
              "connect to read-only host");
        auto rejected = observer.call(target, "axdp.exchange", R"({"command":535,"payloadHex":""})", 2s, "axdp");
        check(rejected.code == "forbidden" && rejected.delivery == "not_sent" && axdp.opens.empty(),
              "the read-only host rejects opaque frames before opening any device");
    }
    axent::daemon::DeviceInfoControl server(host, 30s, "foreground", true);
    check(server.start("127.0.0.1", 0), "start daemon control endpoint");
    axent::client::Client client;
    check(client.connect("ws://127.0.0.1:" + std::to_string(server.local_port()), "controller", 2s).ok(),
          "connect client");
    auto inventory = body(client.devices(2s)).at("devices");
    check(inventory.size() == 1 && inventory.at(0).at("endpointId") == target &&
          inventory.at(0).at("bindings").size() == 2, "publish one device with both protocol bindings");
    auto info = body(client.device_info(target, 2s));
    check(info.at("identity").at("deviceId") == serial && axtp.reads == 1 &&
          axtp.last_method_id == static_cast<unsigned>(::axtp::MethodId::DeviceGetInfo),
          "default info must traverse the AXTP wire codec exactly once");
    {
        std::lock_guard lock(axdp.mutex);
        check(axdp.opens.empty() && axdp.write_count.empty(), "identity must not probe the AXDP carrier");
    }
    const auto invalid_args = client.call(target, "axdp.exchange",
        R"json({"api":"DeviceAccessor.setPromptToneVolume(int32_t)","args":{"volume":"high"}})json", 2s, "axdp");
    check(invalid_args.code == "invalid_argument" && invalid_args.delivery == "not_sent" && axdp.opens.empty(),
          "SDK argument validation reaches the client before opening HID");
    const auto unknown_api = client.call(target, "axdp.exchange",
        R"json({"api":"DeviceAccessor.unknownForFixture()","args":{}})json", 2s, "axdp");
    check(unknown_api.code == "not_supported" && unknown_api.delivery == "not_sent" && axdp.opens.empty(),
          "unknown SDK signature is never sent");
    auto vendor_info = std::async(std::launch::async, [&] {
        return client.call(target, "device.getInfo", "{}", 3s, "axdp");
    });
    auto identity_frame = axdp.request(path, 2, {}, 5);
    axent_test::axdp_hid::Bytes identity{0, 1, 0, 1, 0, 0, 0, 9, 3, 'A', '2', '0',
                                         static_cast<std::uint8_t>(serial.size())};
    identity.insert(identity.end(), serial.begin(), serial.end());
    axdp.reply(path, identity_frame, identity, 5);
    const auto vendor = body(vendor_info.get());
    check(vendor.at("product").at("model") == "A20" && vendor.at("identity").at("serialNumber") == serial,
          "qualified device.getInfo must use the actual AXDP identity callback");

    auto issue = [&](const char* method, Json params) {
        return std::async(std::launch::async, [&, method, params = std::move(params)] {
            return client.call(target, method, params.dump(), 3s);
        });
    };
    auto named_query = issue("axdp.exchange",
        {{"api", "DeviceAccessor.getPromptToneVolume()"}, {"args", Json::object()}});
    auto named_frame = axdp.request(path, 0x217, {}, 5);
    axdp.reply(path, named_frame, {11, 0, 0, 0}, 5);
    check(body(named_query.get()).at("payloadHex") == "0b000000",
          "named exchange uses the SDK encoder and returns correlated device bytes through WS");
    std::uint8_t volume = 11;
    auto read_volume = [&] {
        auto query = issue("axdp.getPromptToneVolume", Json::object());
        auto frame = axdp.request(path, 0x217, {}, 5);
        axdp.reply(path, frame, {volume, 0, 0, 0}, 5);
        return body(query.get()).at("volume").get<int>();
    };
    check(read_volume() == 11, "decode initial AXDP volume via SDK callback");
    auto setting = issue("axdp.setPromptToneVolume", {{"volume", 39}});
    auto write = axdp.request(path, 0x216, {0, 0, 0, 39}, 5);
    volume = write.at(17);  // Simulated device applies the value it actually received.
    check(setting.wait_for(0ms) != std::future_status::ready, "write must wait for the device ACK");
    axdp.reply(path, write, {0, 0, 0, 0}, 5);
    check(body(setting.get()).at("acknowledged") == true && read_volume() == 39,
          "client must receive the SDK ACK and read back the value on the physical carrier");

    const auto start = std::chrono::steady_clock::now();
    auto unconfirmed = std::async(std::launch::async, [&] {
        return client.call(target, "axdp.setPromptToneVolume", R"({"volume":40})", 5s);
    });
    (void)axdp.request(path, 0x216, {0, 0, 0, 40}, 5);  // Device receives the write but sends no ACK.
    auto lost = unconfirmed.get();
    check(lost.failure == axent::client::Failure::Unknown && lost.code == "not_supported" &&
          lost.delivery == "unknown" && !lost.retryable && std::chrono::steady_clock::now() - start < 4s,
          "SDK response timeout must reach the client before its own deadline without replay");
    auto fenced = client.call(target, "axdp.setPromptToneVolume", R"({"volume":41})", 5s, "axdp");
    check(fenced.code == "busy" && fenced.delivery == "not_sent" && !fenced.retryable,
          "an unconfirmed SDK write must fence another submission of the same opcode");
    std::lock_guard lock(axdp.mutex);
    check(axdp.opens.at(path) == 1 && axdp.write_count.at(path) == 6 && axdp.writes[path].empty() &&
          axtp.identifies == 1 && axtp.reads == 1,
          "each operation must reach exactly its selected carrier with no duplicate submission");
}
} // namespace

int main(int argc, char** argv)
{
    if (argc != 2) return 2;
    try { verify(argv[1]); }
    catch (const std::exception& error) { std::cerr << error.what() << '\n'; return 1; }
}
