#include <algorithm>
#include <atomic>
#include <chrono>
#include <future>
#include <iostream>
#include <stdexcept>

#include "axent/host/axent_host.hpp"
#include "axent/core/broker.hpp"
#include "axent/core/control_operation_source.hpp"

namespace {
using namespace std::chrono_literals;

void require(bool condition, const char* reason)
{
    if (!condition) throw std::runtime_error(reason);
}

class Meter final : public axent::Adapter {
public:
    explicit Meter(std::string provider = "meter") : provider_(std::move(provider)) {}
    axent::AdapterMetadata metadata() const override { return {provider_, "Test meter", true, {}}; }
    std::vector<axent::Capability> capabilities() const override { return {}; }
    std::vector<axent::DeviceSnapshot> discover() override
    {
        if (fail) throw std::runtime_error("descriptor read failed");
        if (wait.exchange(false)) {
            entered.set_value();
            release.get_future().wait_for(3s);
        }
        if (empty) return {};
        std::vector<axent::DeviceSnapshot> devices;
        for (const auto* id : {"first", "second"}) {
            axent::DeviceSnapshot device;
            device.id = id;
            device.adapter = provider_;
            device.endpoint_id = provider_ == "meter" ? id : provider_ + "/" + id;
            device.connection.online = true;
            if (device.id == "first") device.physical_endpoint_id = verified_endpoint;
            devices.push_back(std::move(device));
        }
        return devices;
    }
    axent::ControlResult call(const std::string& device, const std::string&, const nlohmann::json&) override
    {
        ++calls;
        return device == "first" ? axent::ControlResult{axent::ControlStatus::Ok, {{"reading", 0}}}
                                 : axent::ControlResult{axent::ControlStatus::NotSupported, {}};
    }
    axent::ControlOperationPtr call_async(const axent::AdapterControlRequest& request,
                                          axent::ControlCallOptions) override
    {
        if (request.params.contains("holdSubmission")) {
            entered.set_value();
            release.get_future().wait_for(3s);
        }
        if (request.params.contains("defer")) return deferred.operation();
        if (request.params.contains("captureAddress")) return axent::make_completed_control_operation({
            axent::ControlStatus::Ok, {{"dst", request.destination_endpoint_id}, {"id", request.device_id}}});
        return axent::make_completed_control_operation(call(request.device_id, request.method, request.params));
    }
    axent::ControlOperationSource deferred;
    axent::ControlResult start_firmware_update(const std::string&, const std::string&) override
    {
        throw std::logic_error("unregistered firmware route");
    }
    std::string verified_endpoint;
    const std::string provider_;
    std::atomic<unsigned> calls{0};
    std::atomic<bool> fail{false}, empty{false}, wait{false};
    std::promise<void> entered, release;
};

void scoped_control_leases()
{
    axent::AxentHost host;
    require(host.start(), "start scoped control host");
    auto left = std::make_shared<Meter>("left");
    auto right = std::make_shared<Meter>("right");
    std::string error;
    for (const auto& provider : {left, right}) {
        require(host.register_adapter({provider, "1", {{"meter.read", {}, "Empty", "Reading", "reply"}}}, error),
                "register overlapping provider-local addresses");
    }
    require(!host.acquire_session({"probe", "first", false}).acquired, "unqualified ambiguous ID must stay closed");
    auto a = host.acquire_control_session("probe", "left", "first");
    std::string maintenance_reason;
    auto unrelated = host.maintenance_lease_provider().try_acquire_maintenance("right/first", maintenance_reason);
    require(a.acquired && static_cast<bool>(unrelated), "unrelated bindings sharing one local ID need independent maintenance");
    unrelated.reset();
    auto b = host.acquire_control_session("probe", "right", "first");
    require(a.acquired && b.acquired && a.session_id != b.session_id, "both qualified bindings need distinct leases");
    require(host.call_endpoint({"src","right/first","meter.read",{}}, {}, a.session_id)->wait().body
                 .value("delivery", "") == "not_sent", "cross-adapter lease must fail before sending");
    auto submitted = left->entered.get_future();
    auto blocked = std::async(std::launch::async, [&] {
        return host.call_endpoint({"src","left/first","meter.read",{{"holdSubmission",true}}}, {}, a.session_id)->wait();
    });
    require(submitted.wait_for(1s) == std::future_status::ready, "left adapter admitted");
    auto other = host.call_endpoint({"src","right/first","meter.read",{}}, {}, b.session_id)->wait();
    left->release.set_value();
    require(other.status == axent::ControlStatus::Ok && blocked.get().status == axent::ControlStatus::Ok &&
            left->calls == 1 && right->calls == 1, "provider-local ID collision must not block or redirect either module");
    host.release_session(a.session_id, "complete left");
    require(host.call_endpoint({"src","right/first","meter.read",{}}, {}, b.session_id)->wait().status ==
                axent::ControlStatus::Ok, "releasing left must preserve right binding");
    host.release_session(b.session_id, "complete right");
}

void grouped_control()
{
    using namespace axent;
    std::map<DeviceBindingKey, unsigned> closes;
    AxentHost host;
    require(host.start(), "start grouped host");
    auto left = std::make_shared<Meter>("left");
    auto right = std::make_shared<Meter>("right");
    std::string error;
    for (const auto& module : {left, right}) {
        AdapterRegistration registration{module, "1", {}};
        for (const auto& name : {std::string("read"), std::string("preferred"), std::string("write"), std::string("different"), module->provider_}) {
            auto contract = std::make_shared<AdapterMethodContract>();
            contract->effect = name == "write" || (name == "different" && module == left) ? MethodEffect::Write : MethodEffect::Read;
            registration.methods.push_back({name, {}, "Params", "Result", "reply", contract});
        }
        registration.release_control_binding = [&, provider = module->provider_](const auto& id) {
            ++closes[{provider, id}];
        };
        require(host.register_adapter(std::move(registration), error), "register group module");
    }
    const DeviceGroup room{"room", {{"left","first"},{"right","first"}}, {{"preferred","right"},{"different","left"}}};
    require(host.configure_device_groups({room}, error), "install group");
    auto catalog = host.catalog_snapshot();
    require(catalog.locate_device("room")->bindings.size() == 2 &&
            catalog.locate_device("left/first")->endpoint_id == "room" &&
            catalog.locate_device("left/first")->bindings.size() == 1, "group and native aliases");
    require(catalog.select_method("room", "preferred").binding->adapter == "right" &&
            catalog.select_method("room", "left").binding->adapter == "left" &&
            catalog.select_method("room", "read", "right").binding->adapter == "right" &&
            catalog.select_method("room", "read", "unknown").status == ControlStatus::NotFound, "method selection");
    auto l = host.acquire_control_session("probe", "left", "first");
    auto l2 = host.acquire_control_session("probe2", "left", "first");
    auto r = host.acquire_control_session("probe", "right", "first");
    require(l.acquired && l2.acquired && r.acquired && !host.configure_device_groups({}, error), "group pinned while active");
    auto submit = [&](const std::string& endpoint, const std::string& method, const std::string& lease = {},
                      const std::string& hint = {}, nlohmann::json params = nlohmann::json::object()) {
        return host.call_endpoint({"src", endpoint, method, std::move(params)}, {}, lease, hint);
    };
    const auto ambiguous = submit("room", "read", l.session_id)->wait();
    require(ambiguous.status == ControlStatus::InvalidArgument && ambiguous.body.value("code","") == "ambiguous_route" &&
            ambiguous.body.at("candidates") == nlohmann::json({"left","right"}) && left->calls == 0 && right->calls == 0,
            "ambiguous request never reaches either provider even with a pinned lease");
    require(submit("room","preferred",l.session_id)->wait().body.value("delivery","") == "not_sent" &&
            submit("room","preferred",r.session_id)->wait().status == ControlStatus::Ok && right->calls == 1,
            "pinned lease must match preferred physical binding");
    const auto address = submit("room","read",r.session_id,"right",{{"captureAddress",true}})->wait();
    require(address.body.at("dst") == "right/first" && address.body.at("id") == "first",
            "SDK receives its native Endpoint and scoped ID");
    require(host.call(l.session_id,"read",{}).status == ControlStatus::Ok && left->calls == 1,
            "legacy session calls keep the provider-local identity of their lease");
    auto pending = submit("room","write",l.session_id,"left",{{"defer",true}});
    require(!pending->ready() && submit("right/first","write",r.session_id)->wait().status == ControlStatus::Busy &&
            right->calls == 1, "in-flight write locks grouped physical device across native aliases");
    left->deferred.complete({ControlStatus::Ok, {}});
    require(submit("room","write",r.session_id,"right")->wait().status == ControlStatus::Ok, "completed write releases group");
    auto& maintenance = host.maintenance_lease_provider();
    require(!maintenance.try_acquire_maintenance("room",error), "maintenance excludes grouped activity");
    host.release_session(l.session_id,"done");
    require(closes.empty(), "partial release must preserve active module handle");
    host.release_session(l2.session_id,"done");
    require(closes[{"left","first"}] == 1 && !maintenance.try_acquire_maintenance("left/first",error),
            "native alias shares maintenance while final close scopes to one binding");
    host.release_session(r.session_id,"done");
    auto legacy_lock = maintenance.try_acquire_maintenance("first",error);
    require(static_cast<bool>(legacy_lock) && !host.acquire_control_session("other","left","first").acquired,
            "local maintenance ID resolves when every claimant shares one verified group");
    legacy_lock.reset();
    auto lock = maintenance.try_acquire_maintenance("right/first",error);
    require(static_cast<bool>(lock) && !host.acquire_control_session("other","left","first").acquired &&
            submit("room","left")->wait().status == ControlStatus::Busy,
            "group maintenance excludes leased and direct endpoint calls");
    ControlCommand raw;
    raw.src = "legacy-client";
    raw.dst = "room";
    raw.method = "left";
    require(host.broker().dispatch(raw).status == ControlStatus::Busy &&
            host.broker().dispatch_async(raw)->wait().status == ControlStatus::Busy,
            "embedded Broker dispatch must honor the same maintenance reservation");
    lock.reset();
    left->empty = true;
    host.refresh_devices();
    require(host.catalog_snapshot().select_method("room","read").binding->adapter == "right" &&
            submit("room","read",{},"left")->wait().status == ControlStatus::Unavailable, "offline binding retires alone");
    require(host.catalog_snapshot().select_method("room","different").ambiguous &&
            submit("room","different")->wait().body.value("code","") == "ambiguous_route" &&
            submit("room","different",{},"right")->wait().status == ControlStatus::Ok,
            "an offline preferred write cannot implicitly fall back to an incompatible read");
    require(host.acquire_control_session("final","right","first").acquired,"last binding remains available");
    host.stop();
    require(closes[{"right","first"}] == 2, "Host teardown closes remaining binding exactly once");

    AxentHost evidence;
    require(evidence.start(), "start verified identity host");
    for (auto provider : {"a","b"}) {
        auto meter = std::make_shared<Meter>(provider);
        meter->verified_endpoint = "verified";
        require(evidence.register_adapter({meter,"1",{{"read", {}, "Params", "Result", "reply"}}},error), "register verified identity");
    }
    const auto verified = evidence.catalog_snapshot();
    require(verified.locate_device("verified")->bindings.size() == 2 &&
            verified.select_method("verified","read").ambiguous &&
            verified.locate_device("a/second")->bindings.size() == 1,
            "only provider-vouched shared identities group bindings");

    // A new online observation after unplug must bring its own identity
    // evidence, even if the provider recycled its previous local address.
    auto unplugged = verified.locate_device("a/first")->bindings.front();
    auto old_lease = evidence.acquire_control_session("probe", "a", "first");
    auto neighbor = evidence.acquire_control_session("probe", "b", "first");
    unplugged.connection.online = false;
    evidence.upsert_device(unplugged);
    unplugged.connection.online = true;
    unplugged.physical_endpoint_id.clear();
    evidence.upsert_device(unplugged);
    require(evidence.catalog_snapshot().locate_device("verified")->bindings.size() == 1 &&
            evidence.catalog_snapshot().locate_device("a/first")->endpoint_id == "a/first",
            "a replacement cannot inherit an absent verified identity");
    const auto old = evidence.call_endpoint({"src","a/first","read",{}},{},old_lease.session_id)->wait();
    require(old.status == ControlStatus::Unavailable && old.body.value("delivery","") == "not_sent" &&
            evidence.call_endpoint({"src","b/first","read",{}},{},neighbor.session_id)->wait().status == ControlStatus::Ok,
            "replugged physical handle invalidates only the retired lease");
}

void run()
{
    axent::AxentHost host;
    require(host.start(), "default start");
    const auto mock_methods = host.candidate_methods("endpoint/mock-primary");
    const auto info = std::find_if(mock_methods.begin(), mock_methods.end(),
                                   [](const auto& method) { return method.name == "device.getInfo"; });
    require(info != mock_methods.end() && info->protocol_id == 0x0101 &&
            info->request_schema == "GetDeviceInfoParams" && info->response_schema == "DeviceInfo",
            "mock device.getInfo must use the pinned AXTP schema and ID");
    auto module = std::make_shared<Meter>();
    axent::AdapterRegistration registration{module, "test/v1", {{"meter.read", {}, "Empty", "Reading", "reply"}}};
    auto policy = std::make_shared<axent::AdapterMethodContract>();
    policy->effect = axent::MethodEffect::Read;
    registration.methods.front().contract = policy;
    std::string error;
    require(host.register_adapter(registration, error), "register external adapter");
    require(!host.register_adapter(registration, error) && !error.empty(), "duplicate registration");
    policy->effect = axent::MethodEffect::Write;
    require(host.candidate_methods("first").at(0).contract->effect == axent::MethodEffect::Read,
            "caller-owned metadata changed a published permission");
    const auto snapshot = host.catalog_snapshot();
    require(snapshot.devices.size() == 3, "catalog includes both module devices and mock");
    const auto& catalog = snapshot.adapters;
    require(std::any_of(catalog.begin(), catalog.end(), [](const auto& record) {
        return record.metadata.name == "mock" && record.binding_source == "mock_fixture";
    }), "built-in binding source");
    require(std::any_of(catalog.begin(), catalog.end(), [](const auto& record) {
        return record.metadata.name == "meter" && record.binding_source == "adapter_report";
    }), "external binding source");
    auto call = [&](const std::string& id, const std::string& method) {
        return host.call_endpoint({"controller", id, method, {}})->wait();
    };
    require(host.candidate_methods("first").at(0).name == "meter.read" &&
            host.candidate_methods("second").at(0).response_schema == "Reading", "adapter-sourced catalog");
    require(call("first", "meter.read").body.at("reading") == 0, "valid zero");
    require(call("second", "meter.read").status == axent::ControlStatus::NotSupported &&
            host.candidate_methods("second").size() == 1, "one device refusal must preserve candidates");
    require(call("first", "other.method").status == axent::ControlStatus::NotSupported, "method admission");
    require(call("first", "firmware.update").status == axent::ControlStatus::NotSupported, "firmware admission");
    require(module->calls == 2, "unregistered method reached SDK");
    const auto lease = host.acquire_session({"controller", "first", false});
    require(lease.acquired, "open first physical device");
    auto refused = host.call_endpoint({"controller", "second", "meter.read", {}}, {}, lease.session_id)->wait();
    require(refused.body.value("delivery", "") == "not_sent" && module->calls == 2,
            "an addressed call must never move to a different physical device than its lease");
    require(host.call_endpoint({"controller", "first", "meter.read", {}}, {}, lease.session_id)->wait().status ==
            axent::ControlStatus::Ok, "leased addressed call");
    auto missing_method = host.call_endpoint({"controller", "first", "unregistered", {}}, {}, lease.session_id)->wait();
    require(missing_method.body.value("delivery", "") == "not_sent", "a Broker rejection precedes SDK dispatch");
    auto admin = host.call_endpoint({"controller", "first", "devices.list", {}}, {}, lease.session_id)->wait();
    require(admin.status != axent::ControlStatus::Ok && admin.body.value("delivery", "") == "not_sent",
            "a device lease cannot select management commands");
    axent::ControlCallOptions expired;
    expired.deadline = std::chrono::steady_clock::now();
    auto late = host.call_endpoint({"controller", "first", "meter.read", {}}, expired, lease.session_id)->wait();
    require(late.body.value("delivery", "") == "not_sent" && module->calls == 3, "expired lease call reached adapter");
    host.release_session(lease.session_id, "done");
    require(host.call_endpoint({"controller", "first", "meter.read", {}}, {}, lease.session_id)->wait().status ==
            axent::ControlStatus::NotFound, "released lease accepted a request");
    module->fail = true;
    host.refresh_devices();
    require(host.discovery_errors().at("meter") == "descriptor read failed" &&
            host.candidate_methods("first").size() == 1, "failed scan preserves binding and reason");
    module->fail = false;
    module->empty = true;
    host.refresh_devices();
    require(host.discovery_errors().empty() && host.candidate_methods("first").empty(),
            "successful empty scan must mark only that adapter offline");
    require(!host.candidate_methods("endpoint/mock-primary").empty(), "unrelated adapter must survive");
    host.broker().unregister_adapter("mock");
    require(host.candidate_methods("endpoint/mock-primary").empty(), "retired legacy binding advertised");
    module->empty = false;
    host.refresh_devices();
    const auto pending = host.call_endpoint({"controller", "first", "meter.read", {{"defer", true}}});
    require(!pending->ready(), "external async operation initially pending");
    registration.adapter.reset();
    std::weak_ptr<Meter> registered_instance = module;
    module->wait = true;
    auto scan = std::async(std::launch::async, [&] { return host.refresh_devices(); });
    require(module->entered.get_future().wait_for(1s) == std::future_status::ready, "slow scan entered");
    auto concurrent = call("first", "meter.read");
    auto stopped = std::async(std::launch::async, [&] { host.stop(); });
    require(stopped.wait_for(50ms) == std::future_status::timeout, "stop must wait for active discovery");
    module->release.set_value();
    (void)scan.get();
    stopped.get();
    require(concurrent.status == axent::ControlStatus::Ok, "slow inventory scan blocked control");
    require(module->deferred.cancellation_requested() && pending->wait().status == axent::ControlStatus::Unavailable,
            "stop must retire the current adapter's outstanding operations");
    module.reset();
    require(registered_instance.expired(), "completed work must release the external module");
    require(host.discover_devices().empty() && host.registered_adapters().empty(), "stopped snapshot");
}
}

int main()
{
    try { scoped_control_leases(); grouped_control(); run(); }
    catch (const std::exception& error) { std::cerr << error.what() << '\n'; return 1; }
}
