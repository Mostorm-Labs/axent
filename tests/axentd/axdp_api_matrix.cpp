#include "../adapters/axdp/sdk_hid_fixture.hpp"
#include "axdp_usb_internal.hpp"
#include "axent/client/client.hpp"
#include "axent/host/axent_host.hpp"
#include "device_info_control.hpp"

#include <fstream>
#include <future>
#include <stdexcept>

std::map<std::string, std::vector<std::uint8_t>> reference_frames(bool alpha);

namespace {
using namespace std::chrono_literals;
using namespace axent_test::axdp_hid;
using Json = nlohmann::json;

void require(bool ok, const std::string& message) {
    if (!ok) throw std::runtime_error(message);
}

Bytes collect_frame(Bus& bus, const std::string& path, unsigned report_id, std::future<axent::client::Result>& call,
                    const std::string& label) {
    Bytes bytes;
    std::unique_lock lock(bus.mutex);
    const auto deadline = std::chrono::steady_clock::now() + 3s;
    for (;;) {
        auto& queue = bus.writes[path];
        if (queue.empty()) {
            if (call.wait_for(0ms) == std::future_status::ready) {
                auto result = call.get();
                throw std::runtime_error(label + " completed without a frame: " + result.code + " " + result.message);
            }
            require(std::chrono::steady_clock::now() < deadline, label + " incomplete HID frame");
            bus.cv.wait_for(lock, 20ms);
            continue;
        }
        auto report = std::move(queue.front());
        queue.pop_front();
        require(report.size() > 1 && report.front() == report_id, label + " wrong HID interface");
        bytes.insert(bytes.end(), report.begin() + 1, report.end());
        if (bytes.size() < 14 || bytes.size() < 14 + word(bytes, 10)) continue;
        bytes.resize(14 + word(bytes, 10));
        const auto sum = word(bytes, 12);
        auto checked = bytes;
        checked[12] = checked[13] = 0;
        require(sum == crc(checked), label + " request CRC");
        return bytes;
    }
}

void matrix(const char* catalog_path, const char* csv_path) {
    std::ifstream catalog(catalog_path);
    require(catalog.good(), "missing AXDP API catalog");
    auto apis = Json::parse(catalog).at("apis");
    Bus bus;
    const std::vector devices{descriptor("alpha", 1317, 42156), descriptor("beta", 8137, 33387)};
    std::ofstream(csv_path) << "vendorId,productId,model\n1317,42156,V20\n8137,33387,A20\n";
    axent::AxentHost host;
    axent::AxentHostOptions options;
    options.enable_mock_adapter = false;
    options.enable_axtp_adapter = false;
    require(host.start(std::move(options)), "host startup");
    auto adapter = axent::axdp::make_sdk_registration(csv_path, [&] { return devices; },
        [&] { return std::make_unique<FakeHid>(bus); });
    std::string why;
    require(host.register_adapter(std::move(adapter), why), "AXDP registration " + why);
    axent::daemon::DeviceInfoControl server(host, 30s, "foreground", true);
    require(server.start("127.0.0.1", 0), "mock server startup");
    axent::client::Client client;
    require(client.connect("ws://127.0.0.1:" + std::to_string(server.local_port()), "catalog-test", 3s).ok(),
            "WebSocket connection");
    for (const auto& device : devices) {
        const auto& family = device.path;
        const auto reference = reference_frames(family == "alpha");
        const auto report_id = family == "alpha" ? 0 : 5;
        const auto inventory = host.discover_devices();
        auto binding = std::find_if(inventory.begin(), inventory.end(), [&](const auto& entry) {
            return entry.adapter == "axdp" && entry.identity.serial_number == device.serialNumber;
        });
        require(binding != inventory.end(), "missing test binding " + family);
        const auto& target = binding->endpoint_id;
        unsigned accepted = 0, rejected = 0;
        for (const auto& api : apis) {
            const auto id = api.at("id").get<std::string>();
            const auto label = family + " " + id;
            const auto& support = api.at("families").at(family);
            const auto args = api.value("exampleArgs", Json::object());
            const auto params = Json{{"api", id}, {"args", args}}.dump();
            auto submit = [&] { return client.call(target, "axdp.exchange", params, 3s, "axdp"); };
            if (!support.at("callable").get<bool>()) {
                auto result = submit();
                require(!result.ok() && result.delivery == "not_sent", label + " should be rejected before HID");
                std::lock_guard lock(bus.mutex);
                require(bus.writes[family].empty(), label + " unexpected device write");
                ++rejected;
                continue;
            }
            auto query = std::async(std::launch::async, submit);
            auto frame = collect_frame(bus, family, report_id, query, label);
            require(frame == reference.at(id), label + " differs from direct public SDK invocation");
            const auto opcode = word(frame, 8);
            require(opcode == support.at("command").get<unsigned>(), label + " command mismatch");
            frame[12] = frame[13] = 0; // The simulated responder computes a fresh CRC.
            bus.reply(family, frame, {0x6a, 0x01}, report_id);
            auto reply = query.get();
            require(reply.ok(), label + " failed: " + reply.code + " " + reply.message);
            const auto data = Json::parse(reply.result_json);
            require(data.at("command") == opcode + 0x80 && data.at("payloadHex") == "6a01",
                    label + " correlated response mismatch");
            ++accepted;
        }
        require(accepted > 0 && accepted + rejected == apis.size(), family + " incomplete matrix");
        std::cout << family << ": " << accepted << " simulated SDK exchanges, " << rejected
                  << " interfaces rejected without transmission\n";
    }
}
} // namespace

int main(int argc, char** argv) {
    if (argc != 3) return 2;
    try { matrix(argv[1], argv[2]); }
    catch (const std::exception& e) { std::cerr << e.what() << '\n'; return 1; }
}
