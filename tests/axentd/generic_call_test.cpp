#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <future>
#include <iostream>
#include <mutex>
#include <set>
#include <stdexcept>
#include <thread>

#include <ixwebsocket/IXWebSocket.h>
#include "axent/core/control_operation_source.hpp"
#include "axent/host/axent_host.hpp"
#include "device_info_control.hpp"

namespace {
using namespace std::chrono_literals;
using Json = nlohmann::json;

void require(bool condition, const char* reason)
{
    if (!condition) throw std::runtime_error(reason);
}

class Peer {
public:
    explicit Peer(std::uint16_t port)
    {
        socket_.setUrl("ws://127.0.0.1:" + std::to_string(port));
        socket_.disableAutomaticReconnection();
        socket_.setOnMessageCallback([this](const ix::WebSocketMessagePtr& message) {
            if (message->type != ix::WebSocketMessageType::Message) return;
            std::lock_guard lock(mutex_);
            frames_.push_back(message->str);
            changed_.notify_one();
        });
        socket_.start();
        require(next().at("op") == 0, "Hello");
        socket_.sendText(R"({"op":2,"sid":"","d":{"randomSeed":43}})");
        sid_ = next().at("sid");
    }
    ~Peer() { socket_.stop(); }

    void submit(unsigned id, const std::string& target, const std::string& method, Json params, int timeout,
                const std::string& source = "controller")
    {
        Json frame{{"sid", sid_}, {"op", 7}, {"m", {{"src", source}, {"dst", target}}},
                   {"d", {{"id", id}, {"method", "axent.call"},
                          {"params", {{"method", method}, {"params", std::move(params)}, {"timeoutMs", timeout}}}}}};
        require(socket_.sendText(frame.dump()).success, "WS send");
    }

    Json standard(unsigned id, const std::string& name)
    {
        Json frame{{"sid", sid_}, {"op", 7}, {"m", {{"src", "controller"}, {"dst", "one"}}},
                   {"d", {{"id", id}, {"method", name}, {"params", Json::object()}}}};
        require(socket_.sendText(frame.dump()).success, "standard request send");
        auto packet = next();
        require(packet.at("d").at("id") == id, "standard request correlation");
        return packet.at("d");
    }

    Json describe(unsigned id, const std::string& method)
    {
        Json frame{{"sid", sid_}, {"op", 7}, {"d", {{"id", id}, {"method", "axent.describeMethod"},
                                                    {"params", {{"method", method}}}}}};
        require(socket_.sendText(frame.dump()).success, "describe send");
        auto packet = next();
        require(packet.at("d").at("id") == id, "describe correlation");
        return packet.at("d");
    }

    Json result(unsigned id)
    {
        auto packet = next();
        require(packet.at("op") == 8 && packet.at("sid") == sid_ && packet.at("d").at("id") == id, "correlation");
        require(packet.at("d").at("status").at("code") == 0, "expected axent.call report");
        return packet.at("d").at("result");
    }

    void expect_native_busy(unsigned id)
    {
        Json frame{{"sid", sid_}, {"op", 7}, {"m", {{"src", "different-app"}, {"dst", "spare"}}},
                   {"d", {{"id", id}, {"method", "device.getInfo"}, {"params", Json::object()}}}};
        require(socket_.sendText(frame.dump()).success, "native submit");
        auto packet = next();
        require(packet.at("d").at("id") == id && packet.at("d").at("status").at("code") == 5,
                "native request must preserve AXTP Busy");
    }

    void drain(std::set<unsigned> ids)
    {
        while (!ids.empty()) {
            auto packet = next();
            const auto& data = packet.at("d");
            if (!data.at("status").at("ok") || !data.at("result").at("ok") ||
                ids.erase(data.at("id").get<unsigned>()) != 1) {
                throw std::runtime_error("unexpected response while draining: " + data.dump());
            }
        }
    }

private:
    Json next()
    {
        std::unique_lock lock(mutex_);
        require(changed_.wait_for(lock, 3s, [&] { return !frames_.empty(); }), "no response");
        auto frame = std::move(frames_.front());
        frames_.pop_front();
        return Json::parse(frame);
    }
    std::mutex mutex_;
    std::condition_variable changed_;
    std::deque<std::string> frames_;
    std::string sid_;
    ix::WebSocket socket_;
};

class Meter final : public axent::Adapter {
public:
    explicit Meter(std::string name = "meter") : name_(std::move(name)) {}
    axent::AdapterMetadata metadata() const override { return {name_, "Meter", true, {}}; }
    std::vector<axent::Capability> capabilities() const override { return {}; }
    std::vector<axent::DeviceSnapshot> discover() override
    {
        std::vector<axent::DeviceSnapshot> devices;
        for (const auto* name : {"one", "two", "spare"}) {
            axent::DeviceSnapshot device;
            device.id = name_ == "meter" ? name : name_ + name;
            device.endpoint_id = device.id;
            device.adapter = name_;
            device.connection.online = true;
            devices.push_back(std::move(device));
        }
        return devices;
    }
    axent::ControlResult call(const std::string&, const std::string&, const Json&) override
    {
        throw std::logic_error("unexpected synchronous call");
    }
    axent::ControlOperationPtr call_async(const axent::AdapterControlRequest& request, axent::ControlCallOptions) override
    {
        if (request.method == "device.getEnrollmentState") {
            return axent::make_completed_control_operation({axent::ControlStatus::Ok, {{"state", "unmanaged"}}});
        }
        if (request.method == "meter.read") {
            ++reads;
            if (request.params.value("hold", false))
                return request.device_id == "one" ? held_one.operation() : held_two.operation();
        }
        if (request.method == "meter.write") {
            if (request.params.value("reject", false)) {
                return axent::make_completed_control_operation({axent::ControlStatus::NotSupported, {}});
            }
            ++writes;
            if (request.params.value("hold", false)) {
                // Simulate a device effect followed by a lost acknowledgement.
                entered.set_value();
                return unacknowledged.operation();
            }
        }
        return axent::make_completed_control_operation({axent::ControlStatus::Ok, {{"value", 0}}});
    }
    axent::ControlResult start_firmware_update(const std::string&, const std::string&) override
    {
        throw std::logic_error("unexpected maintenance operation");
    }
    std::atomic<unsigned> writes{0}, reads{0};
    axent::ControlOperationSource held_one, held_two;
    std::promise<void> entered;
    axent::ControlOperationSource unacknowledged;
private:
    std::string name_;
};

axent::AdapterMethod method(std::string name, axent::MethodEffect effect)
{
    auto c = std::make_shared<axent::AdapterMethodContract>();
    c->description = "Meter fixture";
    c->effect = effect;
    c->idempotent = effect == axent::MethodEffect::Read;
    c->request_definition = {{"type", "object"}, {"properties", {{"hold", {{"type", "boolean"}}}}}};
    c->response_definition = {{"type", "object"}, {"required", {"value"}}};
    c->validate_request = [](const Json& p) { return !p.contains("hold") || p.at("hold").is_boolean(); };
    c->validate_response = [](const Json& p) { return p.contains("value") && p.at("value").is_number(); };
    return {std::move(name), {}, "MeterParams", "Reading", "sdk_reply", c};
}

void run()
{
    axent::AxentHost host;
    require(host.start(), "Host start");
    auto meter = std::make_shared<Meter>();
    std::string error;
    const auto& standards = axent::axtp_device_methods();
    auto native = [&](const std::string& name) {
        return *std::find_if(standards.begin(), standards.end(), [&](const auto& m) { return m.name == name; });
    };
    require(host.register_adapter({meter, "1", {native("device.getEnrollmentState"), native("device.getPairingCode"), method("meter.read", axent::MethodEffect::Read),
                                               method("meter.write", axent::MethodEffect::Write)}}, error),
            "register meter");
    require(host.register_adapter({std::make_shared<Meter>("second"), "2",
                                   {method("meter.read", axent::MethodEffect::Read),
                                    method("meter.write", axent::MethodEffect::Read)}}, error),
            "register alternative contract source");
    {
        axent::daemon::DeviceInfoControl read_only(host);
        require(read_only.start("127.0.0.1", 0), "read-only server");
        Peer peer(read_only.local_port());
        const auto native_result = peer.standard(30, "device.getEnrollmentState");
        if (native_result.at("status").at("code") != 0 || native_result.at("result") != Json{{"state", "unmanaged"}})
            throw std::runtime_error("unexpected native AXTP response: " + native_result.dump());
        require(peer.standard(31, "device.getPairingCode").at("status").at("code") == 9,
                "a standard request cannot bypass the local write grant");
        const auto merged = peer.describe(20, "meter.read").at("result");
        require(merged.at("sources").size() == 2 && !merged.contains("adapter"), "unscoped shared contract provenance");
        require(peer.describe(21, "meter.write").at("status").at("code") == 0x000a,
                "conflicting permissions require an explicit target");
        peer.submit(1, "one", "meter.write", Json::object(), 2000);
        auto denied = peer.result(1);
        require(denied.at("error").at("code") == "forbidden" && denied.at("error").at("delivery") == "not_sent" &&
                meter->writes == 0, "write before permission");
    }
    axent::daemon::DeviceInfoControl server(host, 30s, "foreground", true);
    require(server.start("127.0.0.1", 0), "write-enabled server");
    Peer peer(server.local_port());
    peer.submit(2, "one", "meter.write", {{"hold", true}}, 650);
    require(meter->entered.get_future().wait_for(1s) == std::future_status::ready, "backend accepted write");
    peer.submit(3, "one", "meter.write", Json::object(), 160);
    peer.submit(4, "two", "meter.read", Json::object(), 2000);
    require(peer.result(4).at("result").at("value") == 0, "independent device read");
    const auto queued = peer.result(3).at("error");
    require(queued.at("code") == "timeout" && queued.at("delivery") == "not_sent", "queued write deadline");
    const auto lost = peer.result(2).at("error");
    require(lost.at("code") == "timeout" && lost.at("delivery") == "unknown" &&
            !lost.at("retryable").get<bool>(), "unacknowledged write delivery");
    // Private method parameters may use a deviceId field for business data;
    // the physical invocation still resolves exclusively via the AXTP route.
    peer.submit(5, "one", "meter.read", {{"deviceId", "inventory-label"}}, 2000);
    require(peer.result(5).at("ok") && meter->writes == 1, "timed-out writes replayed");
    peer.submit(6, "one", "meter.write", {{"reject", true}}, 2000);
    const auto refused = peer.result(6).at("error");
    require(refused.at("code") == "not_supported" && refused.at("delivery") == "completed" &&
            !refused.at("retryable").get<bool>(), "device rejection is a confirmed response");
}
void admission_limits()
{
    axent::AxentHost host;
    require(host.start(), "host for quota");
    auto meter = std::make_shared<Meter>();
    std::string error;
    require(host.register_adapter({meter, "1", {method("meter.read", axent::MethodEffect::Read)}}, error),
            "register quota device");
    axent::daemon::DeviceInfoControl server(host);
    require(server.start("127.0.0.1", 0), "quota server");
    std::vector<std::unique_ptr<Peer>> peers;
    for (unsigned i = 0; i < 9; ++i) peers.push_back(std::make_unique<Peer>(server.local_port()));
    std::vector<std::set<unsigned>> outstanding(8);
    auto busy = [](const Json& report) {
        return !report.at("ok") && report.at("error").at("code") == "busy" &&
               report.at("error").at("delivery") == "not_sent";
    };
    for (unsigned i = 0; i < 8; ++i) {
        for (unsigned n = 0; n < 8; ++n) {
            unsigned id = 1000 + i * 20 + n;
            // Each connection uses multiple claimed source identities. Neither
            // these names nor the shared SID may buy an extra admission slot.
            peers[i]->submit(id, i < 4 ? "one" : "two", "meter.read", {{"hold", true}}, 9000,
                             "claimed-source-" + std::to_string(n));
            outstanding[i].insert(id);
        }
        require(peers[i]->describe(1010 + i * 20, "meter.read").at("status").at("ok"),
                "inventory barrier after admitted requests");
        if (i == 0) {
            peers[0]->submit(1011, "spare", "meter.read", Json::object(), 1000, "extra-identity");
            require(busy(peers[0]->result(1011)), "ninth device request from one peer must be busy");
            peers[0]->expect_native_busy(1012);
            peers[8]->submit(10, "spare", "meter.read", Json::object(), 1000);
            require(peers[8]->result(10).at("ok"), "one saturated peer must not exclude another");
        }
    }
    peers[8]->submit(11, "spare", "meter.read", Json::object(), 1000);
    require(busy(peers[8]->result(11)), "65th unfinished call must be busy regardless of target");
    peers[8]->expect_native_busy(12);
    // Release the two device gates separately so the Host submission gate
    // cannot itself return Busy when the 64 deferred requests drain.
    meter->held_one.complete({axent::ControlStatus::Ok, {{"value", 0}}});
    for (unsigned i = 0; i < 4; ++i) peers[i]->drain(std::move(outstanding[i]));
    meter->held_two.complete({axent::ControlStatus::Ok, {{"value", 0}}});
    for (unsigned i = 4; i < 8; ++i) peers[i]->drain(std::move(outstanding[i]));
    peers[8]->submit(13, "spare", "meter.read", Json::object(), 2000);
    require(peers[8]->result(13).at("ok") && meter->reads == 66, "quota must release and rejected calls cannot dispatch");
}
} // namespace

int main(int argc, char** argv)
{
    try {
        if (argc == 2 && std::string(argv[1]) == "--admission") admission_limits();
        else run();
    }
    catch (const std::exception& e) { std::cerr << e.what() << '\n'; return 1; }
}
