#pragma once
#include <chrono>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <stdexcept>
#include <string>
#include <utility>
#include <ixwebsocket/IXWebSocket.h>
#include <nlohmann/json.hpp>

namespace axent::testing::control {
using namespace std::chrono_literals;
using Json = nlohmann::json;
inline void check(bool condition, const char* reason)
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
        check(next().at("op") == 0, "Hello");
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
        check(socket_.sendText(frame.dump()).success, "WS send");
    }

    Json standard(unsigned id, const std::string& name)
    {
        Json frame{{"sid", sid_}, {"op", 7}, {"m", {{"src", "controller"}, {"dst", "one"}}},
                   {"d", {{"id", id}, {"method", name}, {"params", Json::object()}}}};
        check(socket_.sendText(frame.dump()).success, "standard request send");
        auto packet = next();
        check(packet.at("d").at("id") == id, "standard request correlation");
        return packet.at("d");
    }

    Json describe(unsigned id, const std::string& method)
    {
        Json frame{{"sid", sid_}, {"op", 7}, {"d", {{"id", id}, {"method", "axent.describeMethod"},
                                                    {"params", {{"method", method}}}}}};
        check(socket_.sendText(frame.dump()).success, "describe send");
        auto packet = next();
        check(packet.at("d").at("id") == id, "describe correlation");
        return packet.at("d");
    }

    Json result(unsigned id)
    {
        auto packet = next();
        check(packet.at("op") == 8 && packet.at("sid") == sid_ && packet.at("d").at("id") == id, "correlation");
        check(packet.at("d").at("status").at("code") == 0, "expected axent.call report");
        return packet.at("d").at("result");
    }

    void expect_native_busy(unsigned id)
    {
        Json frame{{"sid", sid_}, {"op", 7}, {"m", {{"src", "different-app"}, {"dst", "spare"}}},
                   {"d", {{"id", id}, {"method", "device.getInfo"}, {"params", Json::object()}}}};
        check(socket_.sendText(frame.dump()).success, "native submit");
        auto packet = next();
        check(packet.at("d").at("id") == id && packet.at("d").at("status").at("code") == 5,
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
        check(changed_.wait_for(lock, 3s, [&] { return !frames_.empty(); }), "no response");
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

} // namespace axent::testing::control
