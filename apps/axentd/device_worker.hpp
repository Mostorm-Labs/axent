#pragma once

#include <atomic>
#include <condition_variable>
#include <deque>
#include <map>
#include <mutex>
#include <optional>
#include <thread>

#include "controlled_call.hpp"
#include "axent/host/axent_host.hpp"

namespace axent::daemon {

class WorkActivity {
public:
    void begin();
    void finish(std::size_t count = 1);
    bool busy(std::chrono::milliseconds grace = {}) const;
private:
    mutable std::mutex mutex_;
    std::size_t pending_ = 0;
    std::optional<std::chrono::steady_clock::time_point> last_finished_;
};

// One FIFO per logical device. Each concrete binding has its own generation
// and cached lease. Only the worker thread opens or releases its handles.
class DeviceWorker {
public:
    DeviceWorker(AxentHost& host, std::chrono::milliseconds lease_idle, WorkActivity& activity);
    ~DeviceWorker();
    bool dormant() const;
    void reconcile(const std::vector<DeviceSnapshot>& devices);
    ControlOperationPtr submit(std::shared_ptr<ControlledCall> call, const DeviceSnapshot& device,
                               std::string adapter_hint);
private:
    struct Binding {
        explicit Binding(const DeviceSnapshot& d)
            : key{d.adapter, d.id}, endpoint(d.endpoint_id), generation(d.binding_generation) {}
        bool online(const std::vector<DeviceSnapshot>& devices) const;
        DeviceBindingKey key;
        std::string endpoint;
        std::uint64_t generation;
        std::atomic<bool> retired{false};
        std::size_t queued = 0;
        SessionLease lease;
        std::chrono::steady_clock::time_point last_used = std::chrono::steady_clock::now();
    };
    struct Job {
        std::shared_ptr<ControlledCall> call;
        std::shared_ptr<Binding> binding;
        std::string adapter_hint;
    };

    void run();
    ControlResult execute(const Job& job);
    void release(Binding& binding);

    AxentHost& host_;
    std::chrono::milliseconds lease_idle_;
    WorkActivity& activity_;
    mutable std::mutex mutex_;
    std::condition_variable changed_;
    std::map<DeviceBindingKey, std::shared_ptr<Binding>> bindings_;
    std::vector<std::shared_ptr<Binding>> retired_;
    std::deque<Job> pending_;
    std::optional<Job> active_;
    bool stopping_ = false, running_ = false;
    std::thread worker_;
};

} // namespace axent::daemon
