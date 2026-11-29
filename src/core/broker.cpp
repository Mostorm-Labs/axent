#include "axent/core/broker.hpp"

#include <algorithm>
#include <chrono>
#include <exception>
#include <mutex>
#include <set>
#include <utility>

#include "axent/core/json.hpp"
#include "control_operation_internal.hpp"

namespace axent {
namespace {

nlohmann::json device_list_body(const std::vector<DeviceSnapshot>& devices)
{
    nlohmann::json body = {{"devices", nlohmann::json::array()}};
    for (const auto& device : devices) {
        body["devices"].push_back(to_json(device));
    }
    return body;
}

AdapterControlRequest make_adapter_request(const ControlCommand& command,
                                           const RouteTarget& target)
{
    AdapterControlRequest request;
    request.device_id = target.device_id;
    request.source_endpoint_id = command.dst.empty() ? "" : command.src;
    request.destination_endpoint_id = command.dst.empty() ? "" : target.endpoint_id;
    request.endpoint_delivery_mode = target.endpoint_delivery_mode;
    request.method = command.method;
    request.params = command.params;
    return request;
}

} // namespace

struct Broker::AsyncState {
    std::mutex mutex;
    Middleware* middleware = nullptr;
    std::set<std::string> active_writes;
};

Broker::Broker(RouteManager& routes, Middleware& middleware, FlowControl& flow_control)
    : routes_(routes)
    , middleware_(middleware)
    , flow_control_(flow_control)
    , async_state_(std::make_shared<AsyncState>())
{
    async_state_->middleware = &middleware_;
}

Broker::~Broker()
{
    std::lock_guard<std::mutex> lock(async_state_->mutex);
    async_state_->middleware = nullptr;
}

void Broker::register_adapter(Adapter& adapter)
{
    const auto name = adapter.metadata().name;
    std::lock_guard<std::mutex> lock(adapters_mutex_);
    if (const auto existing = adapters_.find(name); existing != adapters_.end() && existing->second.restrict_methods) {
        throw std::logic_error("adapter name is owned by the Host");
    }
    adapters_[name] = {&adapter, {}, false};
}

void Broker::unregister_adapter(const std::string& name)
{
    std::lock_guard<std::mutex> lock(adapters_mutex_);
    const auto found = adapters_.find(name);
    if (found != adapters_.end() && found->second.restrict_methods) {
        throw std::logic_error("owned adapters are retired with their Host");
    }
    adapters_.erase(name);
}

bool Broker::register_owned_adapter(const std::string& name, std::shared_ptr<const AdapterRegistration> module,
                                    bool restrict_methods, bool available)
{
    std::lock_guard lock(adapters_mutex_);
    return adapters_.emplace(name, Binding{module->adapter.get(), std::move(module), restrict_methods, available}).second;
}

Broker::Binding Broker::binding(const std::string& name) const
{
    std::lock_guard lock(adapters_mutex_);
    const auto found = adapters_.find(name);
    return found == adapters_.end() ? Binding{} : found->second;
}

bool Broker::Binding::allows(const std::string& method) const
{
    return !restrict_methods || std::any_of(owner->methods.begin(), owner->methods.end(),
                                            [&](const auto& candidate) { return candidate.name == method; });
}

Broker::CommandRoute Broker::resolve_command_route(const ControlCommand& command, const std::string& adapter_hint,
                                                   const std::optional<RouteTarget>& pinned_legacy) const
{
    const auto state = routes_.binding_inventory();
    if (command.dst.empty()) {
        const auto target = pinned_legacy ? pinned_legacy : routes_.resolve_device(command.device_id, command.device_selector_kind);
        if (target) {
            for (const auto& d : state.devices) {
                if (d.adapter == target->adapter && d.id == target->device_id && d.connection.online) {
                    return {RouteTarget{d.adapter, d.id, d.endpoint_id, d.endpoint_delivery_mode, d.binding_generation},
                            ControlStatus::Ok, "", detail::physical_endpoint(state.groups, d)};
                }
            }
        }
        return {};
    }
    const auto logical = detail::locate_device(state.devices, state.groups, command.dst);
    if (!logical) return {};
    if (logical->conflict || logical->bindings.empty())
        return {{}, ControlStatus::Unavailable, "route unavailable"};
    const auto& first = logical->bindings.front();
    const auto group = detail::physical_endpoint(state.groups, first);
    if (logical->bindings.size() == 1 && adapter_hint.empty()) {
        if (!first.connection.online) return {{}, ControlStatus::Unavailable, "route unavailable"};
        // Legacy borrowed adapters can implement native commands without
        // declaring a method catalog. Preserve only the single-binding path.
        return {RouteTarget{first.adapter, first.id, first.endpoint_id, first.endpoint_delivery_mode, first.binding_generation},
                ControlStatus::Ok, "", group};
    }
    const auto choice = detail::select_method(state.devices, state.groups, command.dst, command.method, adapter_hint,
        [&](const auto& name, const auto& method) -> detail::ProviderMethod {
            const auto provider = binding(name);
            if (!provider.adapter) return {};
            if (!provider.owner) return {provider.available, {}};
            const auto& methods = provider.owner->methods;
            const auto found = std::find_if(methods.begin(), methods.end(), [&](const auto& m) { return m.name == method; });
            return {provider.available, found == methods.end() ? std::nullopt : std::optional<AdapterMethod>(*found)};
        });
    if (!choice.binding) {
        return {{}, choice.status, choice.ambiguous ? "ambiguous method binding" : "no matching method binding",
                group, choice.ambiguous ? choice.candidate_adapters : std::vector<std::string>{}};
    }
    const auto& d = *choice.binding;
    return {RouteTarget{d.adapter, d.id, d.endpoint_id, d.endpoint_delivery_mode, d.binding_generation}, ControlStatus::Ok, "", group};
}

bool Broker::admit_group_write(const std::string& group, const Binding& provider, const std::string& method,
                               std::shared_ptr<void>& guard) const
{
    if (group.empty()) return true;
    if (provider.owner) {
        const auto& methods = provider.owner->methods;
        const auto entry = std::find_if(methods.begin(), methods.end(), [&](const auto& m) { return m.name == method; });
        if (entry != methods.end() && entry->contract && entry->contract->effect == MethodEffect::Read) return true;
    }
    // Unknown side effects are serialized too. The token lasts through the
    // producer's terminal result, not merely through its submission callback.
    const auto state = async_state_;
    {
        std::lock_guard lock(state->mutex);
        if (!state->active_writes.insert(group).second) return false;
    }
    guard = std::shared_ptr<void>(nullptr, [state, group](void*) {
        std::lock_guard lock(state->mutex);
        state->active_writes.erase(group);
    });
    return true;
}

std::string Broker::route_key(const ControlCommand& command) const
{
    if (command.method == "devices.list") {
        return "control-plane";
    }
    const auto route = resolve_command_route(command);
    if (!route.group.empty()) return "group:" + route.group;
    if (route.target) return "physical:" + route.target->adapter + ":" + route.target->device_id;
    if (!command.dst.empty()) {
        return "endpoint:" + command.dst;
    }
    if (!command.device_id.empty()) {
        return "legacy-device:" + command.device_id;
    }
    return "control-plane";
}

ControlResult Broker::dispatch(const ControlCommand& command)
{
    // The synchronous control plane is also the lazy connection boundary for
    // daemon/WebSocket callers. In particular AxtpAdapter::call() may open the
    // destination's physical session, whereas call_async() intentionally
    // never blocks its submitting thread on a HID handshake. Host/session
    // callers continue to use dispatch_async() after lease acquisition.
    middleware_.before_dispatch(command);
    ControlResult result;
    try {
        if (flow_control_.snapshot().paused) {
            flow_control_.record_drop();
            result = {ControlStatus::Unavailable, {{"error", "flow paused"}}};
        } else if (command.source == ProtocolSource::JsonRpc &&
                   command.src.empty() != command.dst.empty()) {
            result = {ControlStatus::InvalidArgument,
                      {{"error", "JSON-RPC src and dst must be provided together"}}};
        } else if (command.method == "devices.list") {
            result = {ControlStatus::Ok, device_list_body(routes_.list_devices())};
        } else {
            const auto route = resolve_command_route(command);
            if (!route.target) {
                result = {route.failure_status, {{"error", route.failure_message}, {"delivery", "not_sent"}}};
                if (!route.ambiguous_adapters.empty()) {
                    result.body["code"] = "ambiguous_route";
                    result.body["candidates"] = route.ambiguous_adapters;
                }
            } else {
                const auto routed = make_adapter_request(command, *route.target);
                const auto selected = binding(route.target->adapter);
                std::shared_ptr<void> write_guard, activity;
                std::optional<ControlResult> refused;
                auto* adapter = selected.adapter;
                if (adapter == nullptr || !selected.available) {
                    result = {ControlStatus::Unavailable,
                              {{"error", "adapter unavailable"}}};
                } else if (!selected.allows(command.method)) {
                    result = {ControlStatus::NotSupported, {{"error", "method not registered for adapter"}}};
                } else if (reserve_activity_ && (refused = reserve_activity_(*route.target, route.group, activity))) {
                    result = std::move(*refused);
                } else if (!admit_group_write(route.group, selected, command.method, write_guard)) {
                    result = {ControlStatus::Busy, {{"error", "physical device write busy"}, {"delivery", "not_sent"}}};
                } else if (!selected.restrict_methods && command.method == "firmware.update") {
                    if (!command.params.is_object() ||
                        !command.params.contains("file") ||
                        !command.params.at("file").is_string()) {
                        result = {ControlStatus::InvalidArgument,
                                  {{"error", "invalid firmware file"}}};
                    } else {
                        result = adapter->start_firmware_update(
                            routed,
                            command.params.at("file").get<std::string>());
                    }
                } else {
                    result = adapter->call(routed);
                }
            }
        }
    } catch (const std::exception& error) {
        result = {ControlStatus::InternalError, {{"error", error.what()}}};
    } catch (...) {
        result = {ControlStatus::InternalError,
                  {{"error", "unknown error"}}};
    }
    middleware_.after_dispatch(command, result);
    return result;
}

ControlOperationPtr Broker::dispatch_async(
    const ControlCommand& command,
    ControlCallOptions options)
{
    return dispatch_async(command, options, std::nullopt);
}

ControlOperationPtr Broker::dispatch_async(const ControlCommand& command, ControlCallOptions options,
                                           const std::optional<RouteTarget>& expected_target, const std::string& adapter_hint)
{
    if (!options.deadline.has_value()) {
        const auto now = std::chrono::steady_clock::now();
        options.deadline = options.timeout <= std::chrono::milliseconds::zero()
            ? now
            : now + options.timeout;
    }
    middleware_.before_dispatch(command);

    auto reject = [&](ControlStatus status, const char* reason) {
        nlohmann::json body{{"error", reason}};
        if (expected_target) body["delivery"] = "not_sent";
        return make_completed_control_operation({status, std::move(body)});
    };
    ControlOperationPtr operation;
    Binding selected;
    std::shared_ptr<void> write_guard, activity;
    std::optional<ControlResult> refused;
    try {
        if (flow_control_.snapshot().paused) {
            flow_control_.record_drop();
            operation = reject(ControlStatus::Unavailable, "flow paused");
        } else if (command.source == ProtocolSource::JsonRpc &&
                   command.src.empty() != command.dst.empty()) {
            operation = make_completed_control_operation(
                {ControlStatus::InvalidArgument,
                 {{"error", "JSON-RPC src and dst must be provided together"}}});
        } else if (expected_target && command.method == "devices.list") {
            operation = reject(ControlStatus::InvalidArgument, "management method cannot target a device lease");
        } else if (command.method == "devices.list") {
            operation = make_completed_control_operation(
                {ControlStatus::Ok, device_list_body(routes_.list_devices())});
        } else {
            // `dst` is the logical endpoint contract for JSON-RPC.  Route it
            // before consulting the legacy physical selector kept in
            // device_id (which may contain a serial number).
            const auto route = resolve_command_route(command, adapter_hint, expected_target);
            if (!route.target) {
                if (route.ambiguous_adapters.empty()) operation = reject(route.failure_status, route.failure_message);
                else operation = make_completed_control_operation({route.failure_status, {
                    {"error", route.failure_message}, {"code", "ambiguous_route"}, {"delivery", "not_sent"},
                    {"candidates", route.ambiguous_adapters}}});
            } else if (expected_target && (expected_target->adapter != route.target->adapter ||
                                           expected_target->device_id != route.target->device_id ||
                                           (expected_target->binding_generation && expected_target->binding_generation != route.target->binding_generation))) {
                operation = reject(ControlStatus::Unavailable, "device binding changed");
            } else {
                const auto routed = make_adapter_request(command, *route.target);
                selected = binding(route.target->adapter);
                auto* adapter = selected.adapter;
                if (expected_target && std::chrono::steady_clock::now() >= *options.deadline) {
                    operation = reject(ControlStatus::Unavailable, "deadline expired before adapter submission");
                } else if (adapter == nullptr || !selected.available) {
                    operation = reject(ControlStatus::Unavailable, "adapter unavailable");
                } else if (!selected.allows(command.method)) {
                    operation = reject(ControlStatus::NotSupported, "method not registered for adapter");
                } else if (reserve_activity_ && (refused = reserve_activity_(*route.target, route.group, activity))) {
                    operation = make_completed_control_operation(std::move(*refused));
                } else if (!admit_group_write(route.group, selected, command.method, write_guard)) {
                    operation = reject(ControlStatus::Busy, "physical device write busy");
                } else if (!selected.restrict_methods && command.method == "firmware.update") {
                    if (!command.params.is_object() || !command.params.contains("file")
                        || !command.params.at("file").is_string()) {
                        operation = make_completed_control_operation(
                            {ControlStatus::InvalidArgument,
                             {{"error", "invalid firmware file"}}});
                    } else {
                        operation = make_completed_control_operation(
                            adapter->start_firmware_update(
                                routed,
                                command.params.at("file").get<std::string>()));
                    }
                } else {
                    operation = adapter->call_async(
                        routed,
                        options);
                }
            }
        }
    } catch (const std::exception& error) {
        operation = make_completed_control_operation(
            {ControlStatus::InternalError, {{"error", error.what()}}});
    } catch (...) {
        operation = make_completed_control_operation(
            {ControlStatus::InternalError, {{"error", "unknown error"}}});
    }

    if (!operation) {
        operation = make_completed_control_operation(
            {ControlStatus::InternalError,
             {{"error", "adapter returned no control operation"}}});
    }
    const auto async_state = async_state_;
    ControlOperationSource::observe(
        operation,
        [async_state, command, guard = std::move(write_guard), activity = std::move(activity),
         owner = std::move(selected.owner)](const ControlResult& result) {
            (void)owner; // Pin the registered module through asynchronous completion.
            std::lock_guard<std::mutex> lock(async_state->mutex);
            if (async_state->middleware != nullptr) {
                async_state->middleware->after_dispatch(command, result);
            }
        });
    return operation;
}

} // namespace axent
