#include "axent/adapters/axdp_usb.hpp"
#include "axent/host/axent_host.hpp"
#include "discovery.hpp"
#include "hidapi/hid_discovery_round.hpp"

#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <mutex>
#include <stdexcept>

namespace {

using namespace std::chrono_literals;
using axent::transport::HidDeviceInfo;
using axent::transport::HidDiscoveryRound;

void require(bool condition, const char* message)
{
    if (!condition) throw std::runtime_error(message);
}

enum class Bus { Empty, Both, Right, Failed };

HidDeviceInfo device(const std::string& serial)
{
    HidDeviceInfo descriptor;
    descriptor.path = "usb/" + serial;
    descriptor.serialNumber = serial;
    descriptor.vendorId = 8137;
    descriptor.productId = 33387;
    descriptor.usagePage = 129;
    descriptor.usage = 130;
    descriptor.busType = "usb";
    return descriptor;
}

std::vector<HidDeviceInfo> enumerate(Bus state)
{
    switch (state) {
    case Bus::Empty: return {};
    case Bus::Both: return {device("L"), device("R")};
    case Bus::Right: return {device("R")};
    case Bus::Failed: throw std::runtime_error("fixture HID bus unavailable");
    }
    throw std::logic_error("unexpected fixture state");
}

void run(const std::filesystem::path& catalog)
{
    std::ofstream(catalog) << "vendorId,productId\n8137,33387\n";
    axent::AxentHost host;
    axent::AxentHostOptions options;
    options.enable_mock_adapter = false;
    require(host.start(options), "Host should start");
    {
        HidDiscoveryRound initial([] { return enumerate(Bus::Empty); });
        std::string error;
        require(host.register_adapter(axent::make_axdp_usb_registration(catalog), error),
                "production AXDP discovery module should register");
    }
    require(host.discover_devices().empty(), "the initial bus should be empty");

    std::mutex mutex;
    std::condition_variable published;
    Bus physical = Bus::Empty;
    Bus scanned = Bus::Empty;
    axent::daemon::DiscoveryScheduler scheduler(10ms, [&] {
        Bus observation;
        {
            std::lock_guard<std::mutex> lock(mutex);
            observation = physical;
        }
        HidDiscoveryRound round([observation] { return enumerate(observation); });
        host.refresh_devices();
        std::lock_guard<std::mutex> lock(mutex);
        scanned = observation;
        published.notify_one();
    }, axent::daemon::InitialScan::AlreadyCompleted);

    // Change only the simulated USB bus. The coordinator's timer must publish
    // every transition without a control connection or a test-triggered refresh.
    auto change = [&](Bus next) {
        std::unique_lock<std::mutex> lock(mutex);
        physical = next;
        require(published.wait_for(lock, 2s, [&] { return scanned == next; }),
                "timed enumeration did not observe the next bus state");
    };
    auto cached = [&] {
        std::map<std::string, bool> states;
        for (const auto& entry : host.discover_devices()) {
            require(entry.adapter == "axdp", "unexpected adapter in fixture");
            require(states.emplace(entry.identity.serial_number, entry.connection.online).second,
                    "repeated scans must not duplicate an attached device");
        }
        return states;
    };
    change(Bus::Both);
    require(cached() == std::map<std::string, bool>{{"L", true}, {"R", true}},
            "two units of one model must each be online");
    change(Bus::Right);
    const std::map<std::string, bool> right_only{{"L", false}, {"R", true}};
    require(cached() == right_only, "unplugging L should keep R online");
    change(Bus::Failed);
    const auto modules = host.registered_adapters();
    require(modules.size() == 1 && modules.front().scan_stale &&
                modules.front().scan_error == "fixture HID bus unavailable" && cached() == right_only,
            "failed enumeration should mark the previous snapshot stale without dropping R");
    change(Bus::Empty);
    require(host.discovery_errors().empty() &&
                cached() == std::map<std::string, bool>{{"L", false}, {"R", false}},
            "successful empty enumeration should clear stale and mark both devices offline");
    scheduler.stop();
    host.stop();
}

void cross_protocol_identity(const std::filesystem::path& catalog)
{
    axent::AxentHost host;
    axent::AxentHostOptions options;
    options.enable_mock_adapter = false;
    options.enable_axtp_adapter = true;
    options.axtp.selector.vendor_id = 8137;
    options.axtp.selector.product_id = 33387;
    HidDiscoveryRound shared([] { return enumerate(Bus::Both); });
    require(host.start(options), "start dual-protocol discovery");
    std::string error;
    require(host.register_adapter(axent::make_axdp_usb_registration(catalog), error), "install AXDP");
    const auto logical = host.catalog_snapshot().logical_devices();
    require(logical.size() == 2, "one logical device per unique USB instance, not per protocol");
    for (const auto& item : logical) {
        require(item.bindings.size() == 2 && !item.conflict, "same interface requires two distinct protocol bindings");
        require(item.bindings[0].identity.serial_number == item.bindings[1].identity.serial_number,
                "mixed devices despite distinct serials");
    }
    auto a = device("DUP");
    auto b = a;
    b.path = "other-port/DUP";
    HidDiscoveryRound duplicate([&] { return std::vector<HidDeviceInfo>{a, b}; });
    (void)axent::transport::scanHidDevices();
    require(HidDiscoveryRound::physical_endpoint(a.vendorId, a.productId, a.serialNumber, a.path).empty(),
            "duplicated serial on distinct interfaces cannot prove shared identity");
}

} // namespace

int main(int argc, char** argv)
{
    if (argc != 2) return 2;
    try {
        run(argv[1]);
        cross_protocol_identity(argv[1]);
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
