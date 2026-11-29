#include "discovery.hpp"
#include "usb_discovery_watcher.hpp"

#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <mutex>
#include <stdexcept>
#include <string>

namespace {

using namespace std::chrono_literals;
using axent::daemon::DiscoveryScheduler;
using axent::daemon::InitialScan;

void require(bool condition, const char* message)
{
    if (!condition) throw std::runtime_error(message);
}

void test_config(const std::filesystem::path& directory)
{
    const auto path = directory / "axent.toml";
    std::ofstream(path) << "[server]\nport = 6060\n[discovery] # timing\n"
                           "scan_interval_ms = 1_250\n[discovery.axdp]\n"
                           "devices_csv = 'catalogs/a # b=1.csv' # retain the literal hash\n";
    auto config = axent::daemon::load_discovery_config(path);
    require(config.scan_interval == 1250ms, "configured scan interval must be used");
    require(config.axdp_devices_csv == directory / "catalogs/a # b=1.csv",
            "relative CSV must resolve against the config's own directory");
    std::ofstream(path) << "[discovery.axdp]\ndevices_csv = \"catalogs/usb devices.csv\"\n";
    config = axent::daemon::load_discovery_config(path);
    require(config.scan_interval == 2000ms, "missing scan interval should use the default");
    require(config.axdp_devices_csv == directory / "catalogs/usb devices.csv",
            "basic quoted CSV paths must be accepted");
    std::ofstream(path, std::ios::binary) << "\xef\xbb\xbf" "[discovery]\r\nscan_interval_ms = 500\r\n";
    require(axent::daemon::load_discovery_config(path).scan_interval == 500ms,
            "a UTF-8 BOM must not hide the first discovery table");
    for (const char* malformed : {
             "[discovery]\nscan_interval_ms = 0\n",
             "[discovery]\nscan_interval_ms = 10x\n",
             "[discovery]\nscan_interval_ms = 2\nscan_interval_ms = 3\n",
             "[discovery.axdp]\ndevices_csv = \"unterminated\n"}) {
        std::ofstream(path) << malformed;
        bool failed = false;
        try {
            (void)axent::daemon::load_discovery_config(path);
        } catch (const std::runtime_error&) {
            failed = true;
        }
        require(failed, "invalid discovery configuration must not be used");
    }
}

void test_scheduler()
{
    std::mutex mutex;
    std::condition_variable changed;
    unsigned scans = 0;
    bool finish_first = false;
    auto scan = [&] {
        std::unique_lock<std::mutex> lock(mutex);
        ++scans;
        changed.notify_all();
        if (scans == 1) {
            require(changed.wait_for(lock, 3s, [&] { return finish_first; }), "scan was never released");
            throw std::runtime_error("transient enumeration failure");
        }
    };
    DiscoveryScheduler scanner(10ms, scan);
    {
        std::unique_lock<std::mutex> lock(mutex);
        require(changed.wait_for(lock, 2s, [&] { return scans == 1; }),
                "scanner should start without any client or timer tick");
        require(!changed.wait_for(lock, 40ms, [&] { return scans > 1; }),
                "a slow scan should not start overlapping scans");
        finish_first = true;
        changed.notify_all();
        require(changed.wait_for(lock, 2s, [&] { return scans > 1; }),
                "a failed scan must not prevent the next scan");
    }
    scanner.stop();
    scanner.stop();

    bool duplicate = false;
    const auto before = std::chrono::steady_clock::now();
    DiscoveryScheduler delayed(1h, [&] { duplicate = true; }, InitialScan::AlreadyCompleted);
    delayed.stop();
    require(!duplicate, "the Host's initial scan must not be repeated at startup");
    require(std::chrono::steady_clock::now() - before < 2s,
            "stop should wake a long scan interval immediately");
}

void test_watcher_lifetime()
{
    DiscoveryScheduler scanner(1h, [] {}, InitialScan::AlreadyCompleted);
    for (int i = 0; i < 4; ++i) {
        auto watcher = axent::daemon::watch_usb_changes(scanner);
        // The subscription is optional on machines without a notification
        // backend. Its destructor must drain callbacks before scanner.stop().
        watcher.reset();
    }
    scanner.stop();
}

void test_hotplug_wake()
{
    std::mutex mutex;
    std::condition_variable changed;
    unsigned scans = 0;
    bool release = false;
    DiscoveryScheduler scheduler(1h, [&] {
        std::unique_lock<std::mutex> lock(mutex);
        ++scans;
        changed.notify_all();
        if (scans == 1) changed.wait_for(lock, 3s, [&] { return release; });
    }, InitialScan::AlreadyCompleted);
    for (int i = 0; i < 20; ++i) scheduler.request_scan();
    std::unique_lock<std::mutex> lock(mutex);
    require(changed.wait_for(lock, 2s, [&] { return scans == 1; }),
            "plug notifications should wake an idle scanner");
    for (int i = 0; i < 20; ++i) scheduler.request_scan();
    release = true;
    changed.notify_all();
    require(changed.wait_for(lock, 2s, [&] { return scans == 2; }),
            "a change during an active scan must cause one followup scan");
    require(!changed.wait_for(lock, 100ms, [&] { return scans > 2; }),
            "bursts should be coalesced");
    lock.unlock();
    scheduler.stop();
    scheduler.request_scan();
}

} // namespace

int main(int argc, char** argv)
{
    if (argc != 2) return 2;
    try {
        const auto directory = std::filesystem::absolute(argv[1]);
        std::filesystem::create_directories(directory);
        test_config(directory);
        test_scheduler();
        test_hotplug_wake();
        test_watcher_lifetime();
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
