#pragma once

#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <functional>
#include <mutex>
#include <optional>
#include <thread>

namespace axent::daemon {

struct DiscoveryConfig {
    std::chrono::milliseconds scan_interval{2000};
    std::filesystem::path axdp_devices_csv;
    std::filesystem::path device_groups_file;
};

// Reads the discovery settings from the daemon's config file. Relative CSV
// paths are relative to this file. Throws on unreadable or invalid settings.
DiscoveryConfig load_discovery_config(const std::filesystem::path& path);

enum class InitialScan { Immediate, AlreadyCompleted };

class DiscoveryScheduler {
public:
    // The worker calls scan serially. Stop wakes a timer immediately and waits
    // for an active scan before any captured sources can be destroyed.
    DiscoveryScheduler(std::chrono::milliseconds interval, std::function<void()> scan,
                       InitialScan initial = InitialScan::Immediate);
    ~DiscoveryScheduler();
    void request_scan();
    void stop();

    DiscoveryScheduler(const DiscoveryScheduler&) = delete;
    DiscoveryScheduler& operator=(const DiscoveryScheduler&) = delete;

private:
    std::mutex mutex_;
    std::condition_variable changed_;
    bool stopping_ = false;
    std::optional<std::chrono::steady_clock::time_point> requested_scan_;
    std::once_flag stop_once_;
    std::thread worker_;
};

} // namespace axent::daemon
