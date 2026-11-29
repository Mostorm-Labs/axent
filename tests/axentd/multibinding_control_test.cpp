#include <atomic>
#include <chrono>
#include <future>
#include <iostream>
#include <stdexcept>

#include "axent/client/client.hpp"
#include "axent/core/control_operation_source.hpp"
#include "axent/host/axent_host.hpp"
#include "device_info_control.hpp"
#include "control_peer.hpp"

namespace {
using namespace axent;
using namespace std::chrono_literals;
using Json = nlohmann::json;

void require(bool ok, const char* message)
{
    if (!ok) throw std::runtime_error(message);
}

class FixtureAdapter final : public Adapter {
public:
    explicit FixtureAdapter(std::string name) : name(std::move(name)) {}
    AdapterMetadata metadata() const override { return {name, name, true, {}}; }
    std::vector<Capability> capabilities() const override { return {}; }
    std::vector<DeviceSnapshot> discover() override
    {
        if (!online) return {};
        DeviceSnapshot device;
        device.id = "shared-local-id";  // The adapter qualifies this ID.
        device.adapter = name;
        device.endpoint_id = "endpoint/" + name;
        device.connection.online = true;
        return {device};
    }
    ControlResult call(const std::string&, const std::string&, const Json&) override
    {
        throw std::logic_error("unexpected sync call");
    }
    ControlOperationPtr call_async(const AdapterControlRequest& request, ControlCallOptions) override
    {
        require(request.device_id == "shared-local-id", "wrong local address");
        ++calls;
        if (request.params.value("hold", false)) {
            entered.set_value();
            return pending.operation();
        }
        if (request.method == "device.getInfo")
            return make_completed_control_operation({ControlStatus::Ok, {{"identity", {{"deviceId", name}}},
                                                    {"product", {{"productType", "unknown"}, {"model", "fixture"}}}}});
        if (request.method == "volume.set") value = request.params.at("value").get<int>();
        return make_completed_control_operation({ControlStatus::Ok, {{"value", value.load()}, {"via", name}}});
    }
    ControlResult start_firmware_update(const std::string&, const std::string&) override
    {
        throw std::logic_error("unexpected maintenance call");
    }
    std::string name;
    std::atomic<bool> online{true};
    std::atomic<int> calls{0}, value{0};
    std::promise<void> entered;
    ControlOperationSource pending;
};

AdapterMethod method(const std::string& name, MethodEffect effect = MethodEffect::Read)
{
    auto contract = std::make_shared<AdapterMethodContract>();
    contract->effect = effect;
    contract->request_definition = {{"type", "object"}};
    contract->response_definition = {{"type", "object"}};
    contract->validate_request = contract->validate_response = [](const auto& value) { return value.is_object(); };
    return {name, {}, "Params", "Result", "reply", contract};
}

Json result(const client::Result& reply)
{
    if (!reply.ok()) throw std::runtime_error(reply.code + ": " + reply.message);
    return Json::parse(reply.result_json);
}

void run()
{
    AxentHost host;
    AxentHostOptions options;
    options.enable_mock_adapter = false;
    require(host.start(options), "start");
    auto one = std::make_shared<FixtureAdapter>("identity");
    auto two = std::make_shared<FixtureAdapter>("volume");
    const auto& standards = axtp_device_methods();
    const auto info = *std::find_if(standards.begin(), standards.end(),
                                    [](const auto& item) { return item.name == "device.getInfo"; });
    std::string error;
    require(host.register_adapter({one, "1", {info, method("overlap"), method("slow")}}, error), "register identity");
    require(host.register_adapter({two, "1", {info, method("overlap"), method("volume.get"),
                                             method("volume.set", MethodEffect::Write)}}, error), "register volume");
    const std::string target = "endpoint/physical";
    DeviceGroup group{target, {{"identity", "shared-local-id"}, {"volume", "shared-local-id"}},
                      {{"device.getInfo", "identity"}}};
    require(host.configure_device_groups({group}, error), "group");
    daemon::DeviceInfoControl server(host, 30s, "foreground", true);
    require(server.start("127.0.0.1", 0), "server start");
    client::Client client;
    require(client.connect("ws://127.0.0.1:" + std::to_string(server.local_port()), "nearsync-fixture", 3s).ok(),
            "shared client connect");
    auto devices = result(client.devices(2s)).at("devices");
    require(devices.size() == 1 && devices[0].at("bindings").size() == 2, "two rows for one device");
    require(result(client.device_info(target, 2s)).at("identity").at("deviceId") == "identity", "preferred raw info");
    auto before = one->calls.load() + two->calls.load();
    auto ambiguous = client.call(target, "overlap", "{}", 2s);
    require(ambiguous.code == "ambiguous_route" && ambiguous.delivery == "not_sent" &&
            one->calls + two->calls == before, "ambiguous route submitted");
    require(result(client.call(target, "overlap", "{}", 2s, "volume")).at("via") == "volume", "forced route");
    require(result(client.call(target, "volume.set", R"({"value":3})", 2s)).at("value") == 3, "set volume");
    require(result(client.call(target, "volume.get", "{}", 2s)).at("value") == 3, "read back");

    auto waiting = std::async(std::launch::async, [&] { return client.call(target, "slow", R"({"hold":true})", 2s); });
    require(one->entered.get_future().wait_for(1s) == std::future_status::ready, "slow operation did not start");
    // Observe the daemon's terminal report before releasing the slow operation.
    // A client-side timeout alone cannot prove that a queued write was never sent.
    testing::control::Peer waiter(server.local_port());
    waiter.submit(1, "endpoint/volume", "volume.set", {{"value", 4}}, 150);
    const auto blocked = waiter.result(1);
    one->pending.complete({ControlStatus::Ok, {{"value", 0}}});
    require(waiting.get().ok() && !blocked.at("ok") && blocked.at("error").at("delivery") == "not_sent" &&
            two->value == 3, "alias bypassed physical FIFO");

    two->online = false;
    server.reconcile_devices(host.refresh_devices());
    require(result(client.device_info(target, 2s)).at("identity").at("deviceId") == "identity", "sibling lost");
    require(!client.call(target, "volume.set", R"({"value":5})", 1s).ok() && two->value == 3, "offline dispatch");
    // A provider cancellation that blocks must not run on the scan/poll thread.
    two->online = true;
    server.reconcile_devices(host.refresh_devices());
    std::promise<void> cancel_started, release_cancel;
    auto unblock = release_cancel.get_future().share();
    two->pending.set_cancel_handler([&] {
        cancel_started.set_value();
        unblock.wait_for(3s);
    });
    auto removed = std::async(std::launch::async, [&] {
        return client.call(target, "volume.get", R"({"hold":true})", 3s);
    });
    require(two->entered.get_future().wait_for(1s) == std::future_status::ready, "await removal");
    two->online = false;
    auto scan = std::async(std::launch::async, [&] { server.reconcile_devices(host.refresh_devices()); });
    const bool cancelling = cancel_started.get_future().wait_for(1s) == std::future_status::ready;
    const bool responsive = scan.wait_for(200ms) == std::future_status::ready;
    release_cancel.set_value();
    scan.get();
    require(!removed.get().ok() && cancelling && responsive, "scan thread blocked inside provider cancellation");

}
} // namespace

int main()
{
    try { run(); }
    catch (const std::exception& e) { std::cerr << e.what() << '\n'; return 1; }
}
