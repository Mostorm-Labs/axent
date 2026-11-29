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
    axent::AdapterMetadata metadata() const override { return {"meter", "Test meter", true, {}}; }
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
            device.adapter = "meter";
            device.endpoint_id = id;
            device.connection.online = true;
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
        if (request.params.contains("defer")) return deferred.operation();
        return axent::make_completed_control_operation(call(request.device_id, request.method, request.params));
    }
    axent::ControlOperationSource deferred;
    axent::ControlResult start_firmware_update(const std::string&, const std::string&) override
    {
        throw std::logic_error("unregistered firmware route");
    }
    std::atomic<unsigned> calls{0};
    std::atomic<bool> fail{false}, empty{false}, wait{false};
    std::promise<void> entered, release;
};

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
    std::string error;
    require(host.register_adapter(registration, error), "register external adapter");
    require(!host.register_adapter(registration, error) && !error.empty(), "duplicate registration");
    const auto catalog = host.registered_adapters();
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
    try { run(); }
    catch (const std::exception& error) { std::cerr << error.what() << '\n'; return 1; }
}
