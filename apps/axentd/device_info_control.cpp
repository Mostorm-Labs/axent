#include "device_info_control.hpp"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <map>
#include <mutex>
#include <thread>
#include <utility>

#include "axent/control/axtp_control_endpoint.hpp"
#include "axent/host/axent_host.hpp"
#include "control_operation_internal.hpp"

namespace axent::daemon {
namespace {

constexpr char method[] = "device.getInfo";

ControlOperationPtr rejected(ControlStatus status)
{
    return make_completed_control_operation({status, nlohmann::json::object()});
}

// The poll thread only admits work. One worker owns each selected device's
// control lease, so a slow first HID open does not block unrelated WS peers.
class DeviceWorker {
public:
    DeviceWorker(AxentHost& host, std::string device_id)
        : host_(host), device_id_(std::move(device_id)), worker_([this] { run(); })
    {
    }

    ~DeviceWorker()
    {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            stopping_ = true;
        }
        changed_.notify_one();
        worker_.join();
        if (lease_.acquired) {
            host_.release_session(lease_.session_id, "control endpoint stopped");
        }
    }

    ControlOperationPtr submit(const control::ControlRequest& request)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (pending_.size() >= 32) {
            return rejected(ControlStatus::Busy);
        }
        pending_.push_back({request, ControlOperationSource{},
                            std::chrono::steady_clock::now() + std::chrono::seconds(5)});
        auto operation = pending_.back().source.operation();
        changed_.notify_one();
        return operation;
    }

private:
    struct Job {
        control::ControlRequest request;
        ControlOperationSource source;
        std::chrono::steady_clock::time_point deadline;
    };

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
        for (;;) {
            std::unique_lock<std::mutex> lock(mutex_);
            changed_.wait(lock, [this] { return stopping_ || !pending_.empty(); });
            if (stopping_) {
                // The endpoint has cancelled every pending operation before
                // worker destruction. No new calls enter after endpoint stop.
                return;
            }
            auto job = std::move(pending_.front());
            pending_.pop_front();
            lock.unlock();
            if (!job.source.cancellation_requested()) {
                try {
                    job.source.complete(execute(job));
                } catch (...) {
                    job.source.complete({ControlStatus::InternalError, {}});
                }
            }
        }
    }

    AxentHost& host_;
    std::string device_id_;
    SessionLease lease_;
    std::mutex mutex_;
    std::condition_variable changed_;
    std::deque<Job> pending_;
    bool stopping_ = false;
    std::thread worker_;
};

} // namespace

struct DeviceInfoControl::Impl {
    explicit Impl(AxentHost& host) : host(host) {}

    ControlOperationPtr dispatch(const control::ControlRequest& request)
    {
        if (request.source_endpoint_id.empty() || request.destination_endpoint_id.empty() ||
            request.params.contains("deviceId") || request.params.contains("serialNumber") ||
            !control::validate_payload(method, control::PayloadRole::Request, request.params)) {
            return rejected(ControlStatus::InvalidArgument);
        }
        const auto devices = host.discover_devices();
        const auto device = std::find_if(devices.begin(), devices.end(), [&](const auto& snapshot) {
            return snapshot.endpoint_id == request.destination_endpoint_id;
        });
        if (device == devices.end()) {
            return rejected(ControlStatus::NotFound);
        }
        if (!device->connection.online) {
            return rejected(ControlStatus::Unavailable);
        }
        auto& worker = workers[{device->adapter, device->id}];
        if (!worker) {
            worker = std::make_unique<DeviceWorker>(host, device->id);
        }
        return worker->submit(request);
    }

    AxentHost& host;
    std::map<std::pair<std::string, std::string>, std::unique_ptr<DeviceWorker>> workers;
    AxtpControlEndpoint endpoint;
    control::RegistrationToken registration;
};

DeviceInfoControl::DeviceInfoControl(AxentHost& host) : impl_(std::make_unique<Impl>(host))
{
    impl_->registration = impl_->endpoint.register_endpoint_handler(
        {std::nullopt, method, false}, [this](const auto& request) { return impl_->dispatch(request); });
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

} // namespace axent::daemon
