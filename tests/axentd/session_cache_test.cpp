#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <future>
#include <iostream>
#include <mutex>
#include <stdexcept>
#include <thread>

#include "axtp_adapter_test_seam.hpp"
#include "axent/client/client.hpp"
#include "axent/adapters/mock_adapter.hpp"
#include "axent/host/axent_host.hpp"
#include "core/protocol/wire/inbound_processor.hpp"
#include "core/protocol/wire/outbound_processor.hpp"
#include "core/runtime/testing/mock_transport.hpp"
#include "device_info_control.hpp"

namespace {
using namespace std::chrono_literals;

void require(bool condition, const char* message)
{
    if (!condition) throw std::runtime_error(message);
}

struct Counters {
    std::atomic<unsigned> opens{0}, closes{0}, identifies{0}, reads{0};
    std::atomic<bool> hold_reply{false}, waiting_for_reply{false}, reject_info{false};
    std::promise<void> release_reply;
};

// Run the real adapter, SDK handshake and RPC codec, substituting only the
// physical carrier. A blocked open is gated explicitly, never simulated by
// delaying an already-connected business call.
class DeviceTransport final : public axtp::MockTransport, private axtp::IPayloadSink, private axtp::IByteWriter {
public:
    DeviceTransport(Counters& counts, std::string serial, std::shared_future<void> allow_open)
        : counts_(counts), serial_(std::move(serial)), allow_open_(std::move(allow_open)) {}

    void open() override
    {
        ++counts_.opens;
        if (allow_open_.valid()) allow_open_.wait_for(3s);
        MockTransport::open();
    }
    void close() override
    {
        if (isOpen()) ++counts_.closes;
        MockTransport::close();
    }
    void sendBytes(const axtp::Byte* data, std::size_t size) override
    {
        axtp::InboundProcessor inbound(*this);
        inbound.onBytes(data, size);
    }

private:
    void writeBytes(const axtp::Byte* data, std::size_t size) override
    {
        injectIncoming(axtp::Bytes(data, data + size));
    }
    void onControl(axtp::ControlPayload control) override
    {
        if (control.opcode == axtp::ControlOpcode::Open) {
            axtp::OutboundProcessor peer(*this);
            axtp::ControlPayload accept;
            accept.opcode = axtp::ControlOpcode::Accept;
            accept.controlId = control.controlId;
            accept.statusCode = axtp::ErrorCode::Success;
            peer.sendControl(accept);
            peer.sendRpc(axtp::JsonRpcEncoder::makeHello());
        }
    }
    void onRpc(axtp::RpcPayload rpc) override
    {
        axtp::OutboundProcessor peer(*this);
        if (rpc.op == axtp::RpcOp::Identify) {
            ++counts_.identifies;
            peer.sendRpc(axtp::JsonRpcEncoder::makeIdentified(serial_));
        } else if (rpc.op == axtp::RpcOp::Request) {
            ++counts_.reads;
            if (counts_.hold_reply.exchange(false)) {
                counts_.waiting_for_reply = true;
                counts_.release_reply.get_future().wait_for(3s);
            }
            const auto info = nlohmann::json{
                {"identity", {{"deviceId", serial_}}},
                {"product", {{"productType", "unknown"}, {"model", "fixture"}}}}.dump();
            rpc.op = axtp::RpcOp::RequestResponse;
            rpc.statusCode = counts_.reject_info ? axtp::ErrorCode::RpcMethodNotSupported
                                                 : axtp::ErrorCode::Success;
            rpc.body.assign(info.begin(), info.end());
            peer.sendRpc(std::move(rpc));
        }
    }
    void onStream(axtp::StreamPayload) override {}
    Counters& counts_;
    std::string serial_;
    std::shared_future<void> allow_open_;
};

axent::DeviceSnapshot snapshot(const std::string& serial)
{
    axent::DeviceSnapshot d;
    d.id = "hid:0581:2582:" + serial;
    d.adapter = "axtp";
    d.endpoint_id = "endpoint/" + serial;
    d.identity.serial_number = serial;
    d.connection.online = true;
    d.connection.transport = "hid";
    return d;
}

template<class Predicate> bool eventually(Predicate predicate)
{
    const auto until = std::chrono::steady_clock::now() + 1500ms;
    while (!predicate()) {
        if (std::chrono::steady_clock::now() >= until) return false;
        std::this_thread::sleep_for(2ms);
    }
    return true;
}

void run()
{
    Counters left, right, shared_id, withdrawn;
    std::promise<void> unblock_withdrawn;
    const auto withdrawal_gate = unblock_withdrawn.get_future().share();
    std::promise<void> unblock_left;
    const auto gate = unblock_left.get_future().share();
    axent::AxentHost host;
    axent::AxentHostOptions options;
    options.enable_mock_adapter = false;
    options.enable_axtp_adapter = true;
    options.axtp_adapter_factory = [&](axent::AxtpAdapterConfig config) {
        config.enable_media = false;
        config.enable_session_health_probe = false;
        return axent::testing::AxtpAdapterTestSeam::make(std::move(config), [&](const auto& selector) {
            const bool slow = selector.serialNumber == "LEFT";
            if (selector.serialNumber == "WITHDRAWN")
                return std::make_unique<DeviceTransport>(withdrawn, selector.serialNumber, withdrawal_gate);
            auto& counters = selector.serialNumber == "SHARED" ? shared_id : (slow ? left : right);
            return std::make_unique<DeviceTransport>(counters, selector.serialNumber,
                                                     slow ? gate : std::shared_future<void>{});
        });
    };
    require(host.start(std::move(options)), "host start");
    host.upsert_device(snapshot("LEFT"));
    host.upsert_device(snapshot("RIGHT"));
    axent::daemon::DeviceInfoControl server(host, 450ms);
    require(server.start("127.0.0.1", 0), "server start");
    const auto url = "ws://127.0.0.1:" + std::to_string(server.local_port());
    axent::client::Client left_a, left_b, right_client;
    for (auto* client : {&left_a, &left_b, &right_client}) {
        require(client->connect(url, "endpoint/test", 3s).ok(), "client connect");
    }
    auto first = std::async(std::launch::async, [&] { return left_a.device_info("endpoint/LEFT", 5s); });
    require(eventually([&] { return left.opens.load() == 1; }), "LEFT should enter cold open");
    require(server.has_pending_work(), "cold open must count as pending work");
    auto same = std::async(std::launch::async, [&] { return left_b.device_info("endpoint/LEFT", 5s); });
    const auto other = right_client.device_info("endpoint/RIGHT", 1200ms);
    const bool independent_close = other.ok() && eventually([&] { return right.closes == 1; });
    unblock_left.set_value();
    require(independent_close, "RIGHT TTL close must finish while LEFT is in cold open");
    require(other.ok(), "RIGHT must finish an independent cold open while LEFT remains blocked");
    require(first.get().ok() && same.get().ok(), "both concurrent LEFT calls should finish");
    require(left.opens == 1 && left.identifies == 1 && left.reads == 2, "duplicate LEFT open or handshake");
    for (unsigned n = 0; n < 100; ++n) {
        require(left_a.device_info("endpoint/LEFT", 2s).ok(), "warm device.getInfo");
    }
    require(left.opens == 1 && left.identifies == 1 && left.reads == 102, "warm calls reopened device");
    require(eventually([&] { return !server.has_pending_work(); }), "completed work must drain");
    require(eventually([&] { return left.closes == 1; }), "idle physical session must be closed");
    std::string reason;
    axent::firmware::MaintenanceLease maintenance;
    require(eventually([&] {
        maintenance = host.maintenance_lease_provider().try_acquire_maintenance(snapshot("LEFT").id, reason);
        return static_cast<bool>(maintenance);
    }), "idle cache must yield maintenance after physical teardown finishes");
    require(!left_a.device_info("endpoint/LEFT", 2s).ok(), "maintenance must exclude cold control open");
    maintenance.reset();
    require(left_a.device_info("endpoint/LEFT", 2s).ok(), "explicit read after idle expiry should reopen");
    require(left.opens == 2 && left.identifies == 2, "idle reopen needs exactly one new handshake");

    left.hold_reply = true;
    auto old = std::async(std::launch::async, [&] { return left_a.device_info("endpoint/LEFT", 5s); });
    require(eventually([&] { return left.waiting_for_reply.load(); }), "device should hold its old reply");
    auto removed = snapshot("LEFT");
    removed.connection.online = false;
    host.upsert_device(removed);
    // Discovery must retire the old generation even with no intervening client request.
    server.reconcile_devices(host.discover_devices());
    host.upsert_device(snapshot("LEFT"));
    left.release_reply.set_value();
    require(!old.get().ok(), "a late response from the observed offline binding must be retired");
    require(left_b.device_info("endpoint/LEFT", 2s).ok(), "reconnected binding must reopen");
    require(left.opens == 3 && left.identifies == 3, "reconnected binding reused a stale handle");

    // Both bindings inherit the same adapter catalog. One physical device can
    // independently decline a registered AXTP method without changing that catalog.
    auto offers_info = [&](const std::string& endpoint) {
        const auto methods = host.candidate_methods(endpoint);
        return std::any_of(methods.begin(), methods.end(),
                           [](const auto& value) { return value.name == "device.getInfo"; });
    };
    require(offers_info("endpoint/LEFT") && offers_info("endpoint/RIGHT"), "missing AXTP candidate");
    right.reject_info = true;
    const auto previous = right.reads.load();
    auto rejected = right_client.device_info("endpoint/RIGHT", 2s);
    require(rejected.code == "not_supported" && right.reads == previous + 1,
            "device refusal must be forwarded without retry");
    require(offers_info("endpoint/RIGHT") && left_a.device_info("endpoint/LEFT", 2s).ok(),
            "a device refusal must preserve candidates and the other binding");

    // Mock and AXTP now use the same provider-local ID for two independent
    // endpoints. Only the last lease of this real AXTP binding may close HID.
    std::string registration_error;
    require(host.register_adapter({std::make_shared<axent::MockAdapter>(), "1", {}}, registration_error),
            "register second owner of a local ID");
    auto native = snapshot("SHARED");
    host.upsert_device(native);
    auto external = native;
    external.adapter = "mock";
    external.endpoint_id = "endpoint/other-provider";
    host.upsert_device(external);
    auto native_lease = host.acquire_control_session("probe", "axtp", native.id);
    auto unrelated = host.acquire_control_session("probe", "mock", native.id);
    require(native_lease.acquired && unrelated.acquired && shared_id.opens == 1, "both scoped leases open");
    host.release_session(unrelated.session_id, "unrelated release");
    require(shared_id.closes == 0, "release of unrelated provider must not close AXTP");
    unrelated = host.acquire_control_session("probe", "mock", native.id);
    require(unrelated.acquired, "reopen unrelated binding");
    host.release_session(native_lease.session_id, "release physical transport");
    require(shared_id.closes == 1, "last AXTP lease must close its transport even while another provider holds the same local ID");
    host.release_session(unrelated.session_id, "done");

    auto disappearing = snapshot("WITHDRAWN");
    host.upsert_device(disappearing);
    auto opening = std::async(std::launch::async, [&] {
        return host.acquire_control_session("probe", "axtp", disappearing.id);
    });
    require(eventually([&] { return withdrawn.opens == 1; }), "native open entered before withdrawal");
    disappearing.connection.online = false;
    host.upsert_device(disappearing);
    unblock_withdrawn.set_value();
    require(!opening.get().acquired && withdrawn.closes == 1, "withdrawn cold open leaked its physical transport");

}
} // namespace

int main()
{
    try {
        run();
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
