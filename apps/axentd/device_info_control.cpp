#include "device_info_control.hpp"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <map>
#include <mutex>
#include <thread>
#include <utility>

#include <ixwebsocket/IXUuid.h>
#include "local_control_contract.hpp"
#include "axent/control/axtp_control_endpoint.hpp"
#include "axent/host/axent_host.hpp"
#include "axent/core/control_operation_source.hpp"

namespace axent::daemon {
namespace {

constexpr char method[] = "device.getInfo";

ControlOperationPtr rejected(ControlStatus status)
{
    return make_completed_control_operation({status, nlohmann::json::object()});
}

using Clock = std::chrono::steady_clock;

class WorkActivity {
public:
    void begin()
    {
        std::lock_guard lock(mutex_);
        ++pending_;
    }

    void finish(std::size_t count = 1)
    {
        std::lock_guard lock(mutex_);
        pending_ -= count;
        last_finished_ = Clock::now();
    }

    bool busy(std::chrono::milliseconds grace = {}) const
    {
        std::lock_guard lock(mutex_);
        return pending_ != 0 || (last_finished_ && Clock::now() - *last_finished_ < grace);
    }

private:
    mutable std::mutex mutex_;
    std::size_t pending_ = 0;
    std::optional<Clock::time_point> last_finished_;
};

// The poll thread only admits work. One worker owns each selected device's
// control lease, so a slow first HID open does not block unrelated WS peers.
class DeviceWorker {
public:
    DeviceWorker(AxentHost& host, const DeviceSnapshot& binding, std::chrono::milliseconds lease_idle,
                 WorkActivity& activity)
        : host_(host), adapter_(binding.adapter), device_id_(binding.id), endpoint_(binding.endpoint_id),
          lease_idle_(lease_idle), activity_(activity)
    {
    }

    ~DeviceWorker()
    {
        {
            std::lock_guard lock(mutex_);
            stopping_ = true;
        }
        changed_.notify_one();
        if (worker_.joinable()) worker_.join();
        release_lease();
    }

    bool dormant() const
    {
        std::lock_guard lock(mutex_);
        return !running_;
    }

    bool matches(const std::vector<DeviceSnapshot>& devices) const
    {
        const DeviceSnapshot* match = nullptr;
        for (const auto& device : devices) {
            if (device.endpoint_id == endpoint_) {
                if (match) return false;
                match = &device;
            }
        }
        return match && match->connection.online && match->adapter == adapter_ && match->id == device_id_;
    }

    void invalidate()
    {
        ControlOperationPtr active;
        {
            std::lock_guard lock(mutex_);
            ++generation_;
            retire_lease_ = true;
            active = active_;
        }
        if (active) active->cancel();
        changed_.notify_one();
    }

    ControlOperationPtr submit(const control::ControlRequest& request)
    {
        std::lock_guard lock(mutex_);
        if (pending_.size() >= 32) {
            return rejected(ControlStatus::Busy);
        }
        if (!running_) {
            if (worker_.joinable()) worker_.join();
            worker_ = std::thread([this] { run(); });
            running_ = true;
        }
        pending_.push_back({request, ControlOperationSource{}, Clock::now() + std::chrono::seconds(5), generation_});
        activity_.begin();
        auto operation = pending_.back().source.operation();
        changed_.notify_one();
        return operation;
    }

private:
    struct Job {
        control::ControlRequest request;
        ControlOperationSource source;
        Clock::time_point deadline;
        std::uint64_t generation;
    };

    void release_lease()
    {
        if (lease_.acquired) {
            host_.release_session(lease_.session_id, "control cache retired");
            lease_ = {};
        }
    }

    ControlResult execute(Job& job)
    {
        if (std::chrono::steady_clock::now() >= job.deadline) {
            return {ControlStatus::Unavailable, {}};
        }
        if (!lease_.acquired) {
            lease_ = host_.acquire_session({"axentd", device_id_, false});
            if (!lease_.acquired) {
                return {lease_.status, {}};
            }
        }
        if (job.source.cancellation_requested() || std::chrono::steady_clock::now() >= job.deadline) {
            return {ControlStatus::Unavailable, {}};
        }
        ControlCallOptions options;
        options.deadline = job.deadline;
        auto operation = host_.call_endpoint({job.request.source_endpoint_id,
                                              job.request.destination_endpoint_id,
                                              method, std::move(job.request.params)}, options);
        job.source.set_cancel_handler([operation] { operation->cancel(); });
        auto result = operation->wait_for(std::chrono::duration_cast<std::chrono::milliseconds>(
            job.deadline - std::chrono::steady_clock::now()));
        if (!result) {
            operation->cancel();
            return {ControlStatus::Unavailable, {}};
        }
        if (result->status == ControlStatus::Accepted ||
            (result->status == ControlStatus::Ok &&
             !control::validate_payload(method, control::PayloadRole::Response, result->body))) {
            return {ControlStatus::InternalError, {}};
        }
        return std::move(*result);
    }

    void run()
    {
        std::unique_lock lock(mutex_);
        for (;;) {
            if (stopping_) {
                if (!pending_.empty()) activity_.finish(pending_.size());
                return;
            }
            if (retire_lease_ || pending_.empty()) {
                if (!retire_lease_) {
                    const auto ready = [this] { return stopping_ || retire_lease_ || !pending_.empty(); };
                    if (changed_.wait_for(lock, lease_idle_, ready)) continue;
                }
                retire_lease_ = false;
                lock.unlock();
                release_lease();
                lock.lock();
                if (pending_.empty()) {
                    running_ = false;
                    return;
                }
                continue;
            }
            auto job = std::move(pending_.front());
            pending_.pop_front();
            active_ = job.source.operation();
            const bool current = job.generation == generation_;
            lock.unlock();
            ControlResult result{ControlStatus::Unavailable, {}};
            try {
                if (current && !job.source.cancellation_requested() && matches(host_.discover_devices())) {
                    result = execute(job);
                }
                if (!matches(host_.discover_devices())) result = {ControlStatus::Unavailable, {}};
            } catch (...) {
                result = {ControlStatus::InternalError, {}};
            }
            lock.lock();
            if (job.generation != generation_) {
                result = {ControlStatus::Unavailable, {}};
            } else if (result.status == ControlStatus::Unavailable || result.status == ControlStatus::NotFound) {
                // Discard queued requests from the failed binding. Only a new
                // explicit request can open a replacement session.
                ++generation_;
                retire_lease_ = true;
            }
            active_.reset();
            job.source.complete(std::move(result));
            activity_.finish();
        }
    }

    AxentHost& host_;
    const std::string adapter_, device_id_, endpoint_;
    const std::chrono::milliseconds lease_idle_;
    WorkActivity& activity_;
    SessionLease lease_;
    mutable std::mutex mutex_;
    std::condition_variable changed_;
    std::deque<Job> pending_;
    ControlOperationPtr active_;
    std::uint64_t generation_ = 0;
    bool stopping_ = false;
    bool running_ = false;
    bool retire_lease_ = false;
    std::thread worker_;
};

} // namespace

struct DeviceInfoControl::Impl {
    Impl(AxentHost& host, std::chrono::milliseconds lease_idle, std::string mode)
        : host(host), lease_idle(lease_idle), mode(std::move(mode)) {}

    void reconcile_workers_locked(const std::vector<DeviceSnapshot>& devices)
    {
        for (auto it = workers.begin(); it != workers.end();) {
            if (it->second->dormant()) {
                it = workers.erase(it);
            } else {
                if (!it->second->matches(devices)) it->second->invalidate();
                ++it;
            }
        }
    }

    ControlOperationPtr dispatch(const control::ControlRequest& request)
    {
        if (request.source_endpoint_id.empty() || request.destination_endpoint_id.empty() ||
            request.params.contains("deviceId") || request.params.contains("serialNumber") ||
            !control::validate_payload(method, control::PayloadRole::Request, request.params)) {
            return rejected(ControlStatus::InvalidArgument);
        }
        std::lock_guard lock(workers_mutex);
        const auto devices = host.discover_devices();
        reconcile_workers_locked(devices);
        const auto device = std::find_if(devices.begin(), devices.end(), [&](const auto& snapshot) {
            return snapshot.endpoint_id == request.destination_endpoint_id;
        });
        if (device == devices.end()) {
            return rejected(ControlStatus::NotFound);
        }
        if (!device->connection.online || std::any_of(std::next(device), devices.end(), [&](const auto& other) {
                return other.endpoint_id == request.destination_endpoint_id;
            })) {
            return rejected(ControlStatus::Unavailable);
        }
        auto& worker = workers[{device->adapter, device->id}];
        if (!worker) {
            worker = std::make_unique<DeviceWorker>(host, *device, lease_idle, activity);
        }
        return worker->submit(request);
    }

    AxentHost& host;
    const std::chrono::milliseconds lease_idle;
    const std::string mode;
    WorkActivity activity;
    std::mutex workers_mutex;
    std::map<std::pair<std::string, std::string>, std::unique_ptr<DeviceWorker>> workers;
    AxtpControlEndpoint endpoint;
    control::RegistrationToken registration;
    control::RegistrationToken host_info_registration;
};

DeviceInfoControl::DeviceInfoControl(AxentHost& host, std::chrono::milliseconds lease_idle, std::string mode)
    : impl_(std::make_unique<Impl>(host, lease_idle, std::move(mode)))
{
    impl_->registration = impl_->endpoint.register_endpoint_handler(
        {std::nullopt, method, false}, [this](const auto& request) { return impl_->dispatch(request); });
    impl_->host_info_registration = impl_->endpoint.register_handler(
        {local_control::host_info_method_id, local_control::host_info_method, true},
        [this, instance_id = ix::uuid4()](const control::ControlRequest& request) -> control::ControlResult {
            if (!request.params.is_object() || !request.params.empty() ||
                !request.destination_endpoint_id.empty() || !request.source_endpoint_id.empty()) {
                return {control::ControlStatus::invalid_argument(), {}};
            }
            return {control::ControlStatus::success(),
                    {{"service", "axentd"}, {"apiVersion", local_control::api_version},
                     {"mode", impl_->mode}, {"instanceId", instance_id}}};
        });
}

DeviceInfoControl::~DeviceInfoControl()
{
    impl_->endpoint.stop();
}

bool DeviceInfoControl::start(const std::string& bind_host, std::uint16_t port)
{
    AxtpControlEndpointOptions options;
    options.bind_address = bind_host;
    options.port = port;
    return impl_->endpoint.start(options).ok();
}

std::uint16_t DeviceInfoControl::local_port() const
{
    return impl_->endpoint.local_port();
}

void DeviceInfoControl::reconcile_devices(const std::vector<DeviceSnapshot>& devices)
{
    std::lock_guard lock(impl_->workers_mutex);
    impl_->reconcile_workers_locked(devices);
}

bool DeviceInfoControl::has_pending_work() const
{
    return impl_->activity.busy();
}

bool DeviceInfoControl::close_admission_if_idle(std::chrono::milliseconds grace)
{
    return impl_->endpoint.close_admission_if_idle(grace, [this, grace] { return impl_->activity.busy(grace); });
}

} // namespace axent::daemon
