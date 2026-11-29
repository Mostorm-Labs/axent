#include "device_info_control.hpp"
#include "controlled_call.hpp"
#include "method_directory.hpp"
#include "device_worker.hpp"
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
                it->second->reconcile(devices);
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
        std::string qualifier;
        if (generic) {
            const auto& wrapper = request.params;
            if (!wrapper.is_object() || wrapper.size() != (wrapper.contains("adapter") ? 4U : 3U) ||
                (wrapper.contains("adapter") && (!wrapper["adapter"].is_string() || wrapper["adapter"].get_ref<const std::string&>().empty())) ||
                !wrapper.contains("method") ||
                !wrapper["method"].is_string() || wrapper["method"].get_ref<const std::string&>().empty() ||
                !wrapper.contains("params") || !wrapper["params"].is_object() || !wrapper.contains("timeoutMs") ||
                !wrapper["timeoutMs"].is_number_integer() || wrapper["timeoutMs"] < 1 ||
                wrapper["timeoutMs"] > local_control::max_call_timeout_ms) {
                return rejected(ControlStatus::InvalidArgument);
            }
            deadline = admitted + std::chrono::milliseconds(wrapper["timeoutMs"].get<std::int32_t>());
            qualifier = wrapper.value("adapter", std::string{});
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
        const auto device = snapshot.locate_device(request.destination_endpoint_id);
        if (!device) return fail(ControlStatus::NotFound);
        if (device->conflict) return fail(ControlStatus::Unavailable);
        auto route = snapshot.select_method(request.destination_endpoint_id, request.method, qualifier);
        if (route.ambiguous) {
            if (!generic) return fail(ControlStatus::InvalidArgument);
            return make_completed_control_operation({ControlStatus::Ok, {{"ok", false}, {"error", {
                {"code", "ambiguous_route"}, {"delivery", "not_sent"}, {"retryable", false},
                {"candidates", std::move(route.candidate_adapters)}}}}});
        }
        // Older single-binding native info adapters may have no method metadata.
        if (!route.binding && route.status == ControlStatus::NotSupported && !generic && request.method == method &&
            device->bindings.size() == 1 && device->bindings.front().connection.online)
            route.binding = device->bindings.front();
        if (!route.binding) return fail(route.status);
        const auto* provider = find_adapter(snapshot.adapters, route.binding->adapter);
        if (!provider || !provider->metadata.available) return fail(ControlStatus::Unavailable);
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
        auto& worker = workers[device->endpoint_id];
        if (!worker) worker = std::make_unique<DeviceWorker>(host, lease_idle, activity);
        auto call = std::make_shared<ControlledCall>(std::move(request), std::move(descriptor), deadline);
        deadlines.watch(call);
        auto operation = worker->submit(call, *route.binding, std::move(qualifier));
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
    std::map<std::string, std::unique_ptr<DeviceWorker>> workers;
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
                     {"deviceRoutingVersion", local_control::device_routing_version},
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
