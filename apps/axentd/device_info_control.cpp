#include "device_info_control.hpp"
#include "controlled_call.hpp"
#include "method_directory.hpp"
#include "method_contract.hpp"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <map>
#include <mutex>
#include <set>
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
        std::shared_ptr<ControlledCall> active;
        {
            std::lock_guard lock(mutex_);
            ++generation_;
            retire_lease_ = true;
            active = active_;
        }
        if (active) active->interrupt(false);
        changed_.notify_one();
    }

    ControlOperationPtr submit(const std::shared_ptr<ControlledCall>& call)
    {
        std::lock_guard lock(mutex_);
        if (pending_.size() >= 32) {
            call->finish({ControlStatus::Busy, {}});
            return call->operation();
        }
        if (!running_) {
            if (worker_.joinable()) worker_.join();
            worker_ = std::thread([this] { run(); });
            running_ = true;
        }
        pending_.push_back({call, generation_});
        activity_.begin();
        changed_.notify_one();
        return call->operation();
    }

private:
    struct Job {
        std::shared_ptr<ControlledCall> call;
        std::uint64_t generation;
    };

    void release_lease()
    {
        if (lease_.acquired) {
            host_.release_session(lease_.session_id, "control cache retired");
            lease_ = {};
        }
    }

    ControlResult execute(ControlledCall& call)
    {
        // External providers may supply their own schema validator. Run it on
        // the device lane before any open, within the original request budget.
        if (call.descriptor &&
            !valid_method_payload(*call.descriptor, control::PayloadRole::Request, call.request.params)) {
            return {ControlStatus::InvalidArgument, {}};
        }
        if (call.operation()->ready() || Clock::now() >= call.deadline) {
            return {ControlStatus::Unavailable, {}};
        }
        if (!lease_.acquired) {
            lease_ = host_.acquire_control_session("axentd", adapter_, device_id_);
            if (!lease_.acquired) {
                return {lease_.status, {}};
            }
        }
        if (!call.begin_submission()) {
            return {ControlStatus::Unavailable, {}};
        }
        ControlCallOptions options;
        options.deadline = call.deadline;
        auto operation = host_.call_endpoint({call.request.source_endpoint_id,
                                              call.request.destination_endpoint_id,
                                              call.request.method, std::move(call.request.params)}, options, lease_.session_id);
        call.attach(operation);
        auto result = operation->wait_for(std::chrono::ceil<std::chrono::milliseconds>(
            call.deadline - std::chrono::steady_clock::now()));
        if (!result) {
            call.interrupt(true);
            operation->cancel();
            return {ControlStatus::Unavailable, {}};
        }
        if (result->status == ControlStatus::Accepted ||
            (result->status == ControlStatus::Ok &&
             !(call.descriptor ? valid_method_payload(*call.descriptor, control::PayloadRole::Response, result->body)
                              : control::validate_payload(call.request.method, control::PayloadRole::Response, result->body)))) {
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
            active_ = job.call;
            const bool current = job.generation == generation_;
            lock.unlock();
            ControlResult result{ControlStatus::Unavailable, {}};
            try {
                if (current && !job.call->operation()->ready() && matches(host_.discover_devices())) {
                    result = execute(*job.call);
                }
                if (!matches(host_.discover_devices())) result = {ControlStatus::Unavailable, {}};
            } catch (...) {
                result = {ControlStatus::InternalError, {}};
            }
            lock.lock();
            if (job.generation != generation_) {
                result = {ControlStatus::Unavailable, {}};
            } else if (!job.call->operation()->ready() && Clock::now() < job.call->deadline &&
                       (result.status == ControlStatus::Unavailable || result.status == ControlStatus::NotFound)) {
                // Discard queued requests from the failed binding. Only a new
                // explicit request can open a replacement session.
                ++generation_;
                retire_lease_ = true;
            }
            active_.reset();
            job.call->finish(std::move(result));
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
    std::shared_ptr<ControlledCall> active_;
    std::uint64_t generation_ = 0;
    bool stopping_ = false;
    bool running_ = false;
    bool retire_lease_ = false;
    std::thread worker_;
};

} // namespace

struct DeviceInfoControl::Impl {
    Impl(AxentHost& host, std::chrono::milliseconds lease_idle, std::string mode, bool allow_writes)
        : host(host), lease_idle(lease_idle), mode(std::move(mode)), allow_writes(allow_writes) {}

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

    ControlOperationPtr dispatch(std::uint64_t peer, control::ControlRequest request)
    {
        const auto admitted = Clock::now();
        const bool generic = request.method == local_control::call_method;
        if (request.source_endpoint_id.empty() || request.destination_endpoint_id.empty()) {
            return rejected(ControlStatus::InvalidArgument);
        }
        auto deadline = admitted + std::chrono::seconds(5);
        if (generic) {
            const auto& wrapper = request.params;
            if (!wrapper.is_object() || wrapper.size() != 3 || !wrapper.contains("method") ||
                !wrapper["method"].is_string() || wrapper["method"].get_ref<const std::string&>().empty() ||
                !wrapper.contains("params") || !wrapper["params"].is_object() || !wrapper.contains("timeoutMs") ||
                !wrapper["timeoutMs"].is_number_integer() || wrapper["timeoutMs"] < 1 ||
                wrapper["timeoutMs"] > local_control::max_call_timeout_ms) {
                return rejected(ControlStatus::InvalidArgument);
            }
            deadline = admitted + std::chrono::milliseconds(wrapper["timeoutMs"].get<std::int32_t>());
            request.method = wrapper["method"].get<std::string>();
            auto params = wrapper["params"];
            request.params = std::move(params);
        }
        const auto fail = [&](ControlStatus status) {
            ControlResult result{status, nlohmann::json::object()};
            return make_completed_control_operation(generic ? call_report(std::move(result), false)
                                                            : std::move(result));
        };
        if (!generic && request.method == method &&
            (request.params.contains("deviceId") || request.params.contains("serialNumber"))) {
            return fail(ControlStatus::InvalidArgument);
        }

        std::lock_guard lock(workers_mutex);
        if (peer == 0) return fail(ControlStatus::Unavailable);
        outstanding.erase(std::remove_if(outstanding.begin(), outstanding.end(), [](const auto& entry) {
            const auto operation = entry.operation.lock();
            return !operation || operation->ready();
        }), outstanding.end());
        constexpr std::size_t max_global = 64;
        constexpr auto max_per_connection = 8;
        if (outstanding.size() >= max_global ||
            std::count_if(outstanding.begin(), outstanding.end(), [peer](const auto& entry) {
                return entry.peer == peer;
            }) >= max_per_connection) {
            return fail(ControlStatus::Busy);
        }
        const auto snapshot = host.catalog_snapshot();
        reconcile_workers_locked(snapshot.devices);
        const auto target = resolve_target(snapshot.devices, request.destination_endpoint_id);
        if (!target.device) return fail(target.status);
        const auto provider = std::find_if(snapshot.adapters.begin(), snapshot.adapters.end(), [&](const auto& item) {
            return item.metadata.name == target.device->adapter;
        });
        if (provider == snapshot.adapters.end() || !provider->metadata.available) return fail(ControlStatus::Unavailable);
        const auto& candidates = provider->methods;
        const auto found = std::find_if(candidates.begin(), candidates.end(), [&](const auto& candidate) {
            return candidate.name == request.method;
        });
        const bool legacy_info = !generic && request.method == method &&
                                 (found == candidates.end() || !found->contract);
        std::optional<AdapterMethod> descriptor;
        if (!legacy_info) {
            if (found == candidates.end() || (!generic && !standard_method_contract(*found)))
                return fail(ControlStatus::NotSupported);
            if (standard_method_contract(*found) && !method_schema_supported(*found)) return fail(ControlStatus::NotSupported);
            if (!method_callable(*found, allow_writes)) return fail(ControlStatus::Forbidden);
            if (generic) descriptor = *found;
        }
        if (!generic && !control::validate_payload(request.method, control::PayloadRole::Request, request.params))
            return fail(ControlStatus::InvalidArgument);
        auto& worker = workers[{target.device->adapter, target.device->id}];
        if (!worker) worker = std::make_unique<DeviceWorker>(host, *target.device, lease_idle, activity);
        auto call = std::make_shared<ControlledCall>(std::move(request), std::move(descriptor), deadline);
        deadlines.watch(call);
        auto operation = worker->submit(call);
        if (!operation->ready()) outstanding.push_back({peer, operation});
        return operation;
    }

    AxentHost& host;
    const std::chrono::milliseconds lease_idle;
    const std::string mode;
    const bool allow_writes;
    CallDeadlines deadlines;
    WorkActivity activity;
    struct OutstandingCall {
        std::uint64_t peer;
        std::weak_ptr<ControlOperation> operation;
    };
    std::mutex workers_mutex;
    std::vector<OutstandingCall> outstanding;
    std::map<std::pair<std::string, std::string>, std::unique_ptr<DeviceWorker>> workers;
    AxtpControlEndpoint endpoint;
    control::RegistrationToken registration;
    control::RegistrationToken host_info_registration;
    std::vector<control::RegistrationToken> management;
};

DeviceInfoControl::DeviceInfoControl(AxentHost& host, std::chrono::milliseconds lease_idle,
                                     std::string mode, bool allow_device_writes)
    : impl_(std::make_unique<Impl>(host, lease_idle, std::move(mode), allow_device_writes))
{
    impl_->registration = impl_->endpoint.register_peer_endpoint_handler(
        {std::nullopt, method, false}, [this](std::uint64_t peer, const auto& request) { return impl_->dispatch(peer, request); });
    // AXTP fixes its route table before listening. Advertise native wire
    // routes once per standard method, then check each request's actual binding.
    std::set<std::string> native_routes{method};
    for (const auto& adapter : host.registered_adapters()) {
        if (!adapter.metadata.available) continue;
        for (const auto& candidate : adapter.methods) {
            if (standard_method_contract(candidate) && method_callable(candidate, true) &&
                native_routes.insert(candidate.name).second) {
                impl_->management.push_back(impl_->endpoint.register_peer_endpoint_handler(
                    {*candidate.protocol_id, candidate.name, false},
                    [this](std::uint64_t peer, const auto& request) { return impl_->dispatch(peer, request); }));
            }
        }
    }
    for (const auto& route : {control::ControlRoute{local_control::list_devices_method_id, local_control::list_devices_method, true},
                              control::ControlRoute{local_control::list_methods_method_id, local_control::list_methods_method, true},
                              control::ControlRoute{local_control::describe_method_id, local_control::describe_method, true}}) {
        impl_->management.push_back(impl_->endpoint.register_handler(route, [this](const auto& request) {
            return query_directory(impl_->host, request, impl_->allow_writes);
        }));
    }
    impl_->management.push_back(impl_->endpoint.register_peer_endpoint_handler(
        {local_control::call_method_id, local_control::call_method, true},
        [this](std::uint64_t peer, const auto& request) { return impl_->dispatch(peer, request); }));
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
    return impl_->endpoint.start_native_clients_only(options).ok();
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
