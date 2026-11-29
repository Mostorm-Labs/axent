#include <atomic>
#include <chrono>
#include <future>
#include <iostream>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "axent/client/client.hpp"
#include "axent/core/adapter.hpp"
#include "axent/host/axent_host.hpp"
#include "device_info_control.hpp"

namespace {
using namespace std::chrono_literals;

void require(bool condition, const std::string& reason)
{
    if (!condition) throw std::runtime_error(reason);
}

// A scripted device boundary lets the test count actual adapter invocations,
// independently of the number of frames written to the upstream connection.
class InfoDevices final : public axent::Adapter {
public:
    axent::AdapterMetadata metadata() const override { return {"fixture", "Info devices", true, {}}; }
    std::vector<axent::Capability> capabilities() const override { return {}; }

    std::vector<axent::DeviceSnapshot> discover() override
    {
        std::vector<axent::DeviceSnapshot> devices;
        for (const auto* id : {"left", "right"}) {
            axent::DeviceSnapshot device;
            device.adapter = "fixture";
            device.id = id;
            device.endpoint_id = "endpoint/" + device.id;
            device.connection.online = true;
            devices.push_back(std::move(device));
        }
        return devices;
    }

    axent::ControlResult call(const std::string&, const std::string&, const nlohmann::json&) override
    {
        throw std::logic_error("expected addressed asynchronous dispatch");
    }

    axent::ControlOperationPtr call_async(const axent::AdapterControlRequest& request,
                                          axent::ControlCallOptions) override
    {
        require(request.method == "device.getInfo", "wrong method");
        require(request.source_endpoint_id == "endpoint/test", "wrong source");
        require(request.destination_endpoint_id == "endpoint/" + request.device_id, "wrong physical binding");
        if (hold_submission.exchange(false)) {
            admitted.set_value();
            release.get_future().wait_for(2s);
        }
        std::lock_guard<std::mutex> lock(mutex_);
        calls_.push_back(request.device_id);
        return axent::make_completed_control_operation(
            {axent::ControlStatus::Ok,
             {{"identity", {{"deviceId", request.device_id}}},
              {"product", {{"model", "fixture"}, {"productType", "unknown"}}}}});
    }

    axent::ControlResult start_firmware_update(const std::string&, const std::string&) override
    {
        throw std::logic_error("unexpected firmware operation");
    }

    std::vector<std::string> calls() const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return calls_;
    }

    std::atomic<bool> hold_submission{false};
    std::promise<void> admitted, release;

private:
    mutable std::mutex mutex_;
    std::vector<std::string> calls_;
};

void run()
{
    axent::AxentHost host;
    axent::AxentHostOptions options;
    options.enable_mock_adapter = false;
    options.enable_axtp_adapter = true;
    InfoDevices* physical = nullptr;
    options.axtp_adapter_factory = [&](axent::AxtpAdapterConfig) {
        auto adapter = std::make_unique<InfoDevices>();
        physical = adapter.get();
        return adapter;
    };
    require(host.start(std::move(options)), "fixture host failed to start");
    axent::daemon::DeviceInfoControl server(host);
    require(server.start("127.0.0.1", 0), "AXTP endpoint failed to start");
    axent::client::Client client;
    auto connected = client.connect("ws://127.0.0.1:" + std::to_string(server.local_port()),
                                    "endpoint/test", 3s);
    require(connected.ok(), connected.message);
    for (const auto* id : {"right", "left", "right"}) {
        auto response = client.device_info(std::string("endpoint/") + id, 3s);
        require(response.ok(), response.message);
        const auto info = nlohmann::json::parse(response.result_json);
        require(info.at("identity").at("deviceId") == id, "response came from the wrong device");
    }
    require(!client.device_info("endpoint/absent", 3s).ok(), "unknown device accepted");
    require(physical->calls() == std::vector<std::string>{"right", "left", "right"},
            "each successful request must reach exactly one selected adapter binding");

    // Existing embedded callers may implement a non-thread-safe adapter
    // submission hook. Different cold opens can overlap, but a concurrent
    // entry to the hook still returns Busy immediately.
    physical->hold_submission = true;
    auto submitting = std::async(std::launch::async, [&] {
        return host.call_endpoint({"endpoint/test", "endpoint/left", "device.getInfo", {}})->wait();
    });
    require(physical->admitted.get_future().wait_for(1s) == std::future_status::ready, "blocked submission");
    const auto concurrent = host.call_endpoint({"endpoint/test", "endpoint/right", "device.getInfo", {}});
    const auto immediate = concurrent->try_result();
    physical->release.set_value();
    require(submitting.get().status == axent::ControlStatus::Ok, "first submission should succeed");
    require(immediate && immediate->status == axent::ControlStatus::Busy,
            "concurrent submission must fail fast before entering the adapter");
}
} // namespace

int main()
{
    try {
        run();
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
