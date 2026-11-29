#include "axent/client/client.hpp"
#include <ixwebsocket/IXGetFreePort.h>
#include <ixwebsocket/IXNetSystem.h>
#include <ixwebsocket/IXWebSocketServer.h>
#include <nlohmann/json.hpp>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <future>
#include <iostream>
#include <set>
#include <thread>

namespace {
using namespace std::chrono_literals;
using Json = nlohmann::json;
using axent::client::Client;
using axent::client::Failure;

void check(bool ok, const char* message) {
    if (!ok) {
        std::cerr << message << '\n';
        std::exit(1);
    }
}

Json response(const Json& req, Json result) {
    Json reply{{"sid", req.at("sid")},
               {"op", 8},
               {"d",
                {{"id", req.at("d").at("id")},
                 {"status", {{"ok", true}, {"code", 0}}},
                 {"result", std::move(result)}}}};
    if (req.contains("m"))
        reply["m"] = {{"src", req.at("m").at("dst")}, {"dst", req.at("m").at("src")}};
    return reply;
}

void run() {
    std::atomic<unsigned> opens{0}, writes{0}, silent{0}, qualified{0};
    std::promise<void> first_seen, all_slots_occupied;
    unsigned held = 0;
    auto first_wait = first_seen.get_future();
    auto full_wait = all_slots_occupied.get_future();
    Json first, timed_out;
    std::mutex peer_mutex;
    std::set<unsigned> ids;
    const int port = ix::getFreePort();
    ix::WebSocketServer peer(port, "127.0.0.1");
    peer.disablePerMessageDeflate();
    peer.setOnClientMessageCallback([&](const auto&, ix::WebSocket& socket,
                                        const ix::WebSocketMessagePtr& msg) {
        std::lock_guard<std::mutex> lock(peer_mutex);
        if (msg->type == ix::WebSocketMessageType::Open) {
            ++opens;
            ids.clear();
            socket.sendText(R"({"op":0,"sid":"","d":{"axtpVersion":"1"}})");
            return;
        }
        if (msg->type != ix::WebSocketMessageType::Message)
            return;
        auto req = Json::parse(msg->str);
        if (req.at("op") == 2) {
            socket.sendText(R"({"op":3,"sid":"session","d":{}})");
            return;
        }
        const auto& d = req.at("d");
        check(req.at("sid") == "session" && req.at("op") == 7 &&
                  ids.insert(d.at("id").get<unsigned>()).second,
              "all submissions use the negotiated session and fresh wire IDs");
        if (d.at("method") == "axent.listDevices") {
            check(!req.contains("m") && d.at("params").empty(), "unaddressed listDevices");
            socket.sendText(response(req, {{"devices", Json::array()}}).dump());
        } else if (d.at("method") == "axent.listMethods") {
            check(!req.contains("m") && d.at("params").at("target") == "A", "unaddressed listMethods");
            if (d.at("params").contains("adapter")) {
                const auto& filter = d.at("params").at("adapter");
                check(filter == "external" || filter == "other", "listMethods filters by adapter");
                ++qualified;
            } else check(d.at("params").size() == 1, "legacy listMethods shape");
            socket.sendText(response(req, {{"methods", Json::array()},
                                           {"target", "A"},
                                           {"adapter", "external"},
                                           {"version", "1"},
                                           {"bindingSource", "test"}})
                                .dump());
        } else if (d.at("method") == "axent.describeMethod") {
            check(!req.contains("m") &&
                      (!d.at("params").contains("target") || d.at("params").at("target") == "A") &&
                      d.at("params").at("method") == "read",
                  "scoped or unscoped describe");
            if (d.at("params").contains("adapter")) {
                check(d.at("params").at("adapter") == "external", "describe filters by adapter");
                ++qualified;
            }
            socket.sendText(response(req, {{"name", "read"},
                                           {"adapter", "external"},
                                           {"version", "1"},
                                           {"callable", true},
                                           {"requestSchema", "Empty"},
                                           {"responseSchema", "State"}})
                                .dump());
        } else {
            check(d.at("method") == "axent.call" && req.at("m").at("src") == "agent", "routed axent.call");
            const auto& p = d.at("params");
            check(p.at("timeoutMs") > 0 && p.at("params").is_object(),
                  "generic request includes remaining deadline");
            const auto& method = p.at("method");
            if (method != "qualified" && method != "device.getInfo")
                check(!p.contains("adapter"), "legacy call must omit adapter");
            if (method == "first") {
                first = req;
                first_seen.set_value();
            } else if (method == "second") {
                socket.sendText(response(req, {{"ok", true}, {"result", {{"value", 2}}}}).dump());
                socket.sendText(response(first, {{"ok", true}, {"result", {{"value", 1}}}}).dump());
            } else if (method == "silent") {
                ++silent;
                timed_out = req;
            } else if (method == "echo") {
                socket.sendText(response(req, {{"ok", true}, {"result", p.at("params")}}).dump());
            } else if (method == "qualified") {
                check(p.at("adapter") == "external" && p.at("params") == Json{{"adapter", "business"}},
                      "selection must not overwrite the device method's business params");
                ++qualified;
                socket.sendText(response(req, {{"ok", true}, {"result", p.at("params")}}).dump());
            } else if (method == "device.getInfo") {
                check(p.at("adapter") == "external" && p.at("params").empty(),
                      "qualified device_info selects its binding through axent.call");
                socket.sendText(response(req, {{"ok", true}, {"result", {{"wrong", "shape"}}}}).dump());
            } else if (method == "requires-route") {
                const Json alternatives = {"axdp", "axtp"};
                socket.sendText(response(req, {{"ok", false}, {"error", {
                    {"code", "ambiguous_route"}, {"delivery", "not_sent"}, {"retryable", false},
                    {"candidates", alternatives}}}}).dump());
            } else if (method == "denied") {
                socket.sendText(response(timed_out, {{"ok", true}, {"result", Json::object()}}).dump());
                socket.sendText(
                    response(req, {{"ok", false},
                                   {"error",
                                    {{"code", "forbidden"}, {"delivery", "not_sent"}, {"retryable", false}}}})
                        .dump());
            } else if (method == "held") {
                if (++held == 8)
                    all_slots_occupied.set_value();
            } else if (method == "bad-result") {
                socket.sendText(
                    response(req,
                             {{"ok", true}, {"result", Json::object()}, {"error", {{"code", "conflicting"}}}})
                        .dump());
            } else if (method == "unsupported") {
                socket.sendText(response(req, {{"ok", false},
                                               {"error",
                                                {{"code", "not_supported"},
                                                 {"protocolCode", 3},
                                                 {"delivery", "completed"},
                                                 {"retryable", false}}}})
                                    .dump());
            } else if (method == "write") {
                ++writes;
                socket.close(1000, "lost acknowledgement");
            } else
                check(false, "unexpected fixture operation");
        }
    });
    check(peer.listenAndStart(), "peer must listen");
    const auto url = "ws://127.0.0.1:" + std::to_string(port);
    Client client;
    check(client.connect(url, "agent", 2s).ok(), "client must handshake");
    check(client.devices(2s).ok() && client.methods("A", 2s).ok() && client.describe("read", 2s, "A").ok() &&
              client.describe("read", 2s).ok(),
          "directory and schema share one connection");
    check(client.methods("A", 2s, "external").ok() && client.describe("read", 2s, "", "external").ok() &&
              client.call("A", "qualified", R"({"adapter":"business"})", 2s, "external").ok() && qualified == 3,
          "explicit adapter reaches only the selected calls on the same connection");
    const auto empty_adapter = client.call("A", "qualified", "{}", 2s, std::string{});
    check(empty_adapter.failure == axent::client::Failure::InvalidArgument &&
              empty_adapter.delivery == "not_sent" && qualified == 3, "an explicitly empty adapter is invalid");
    check(client.methods("A", 2s, "other").code == "invalid_response",
          "adapter-filtered methods must reject a different adapter in the reply");
    check(client.device_info("A", 2s, "external").code == "invalid_response",
          "qualified info must still validate the DeviceInfo schema");
    const auto ambiguous = client.call("A", "requires-route", "{}", 2s);
    const auto details = Json::parse(ambiguous.result_json, nullptr, false);
    check(ambiguous.code == "ambiguous_route" && ambiguous.delivery == "not_sent" && !ambiguous.retryable &&
              details.is_object() && details.at("candidates") == Json({"axdp", "axtp"}),
          "ambiguous routes must retain structured adapter candidates");
    auto slow = std::async(std::launch::async, [&] { return client.call("A", "silent", "{}", 200ms); });
    auto a = std::async(std::launch::async, [&] { return client.call("A", "first", "{}", 2s); });
    check(first_wait.wait_for(1s) == std::future_status::ready, "first request must be on the wire");
    auto b = client.call("B", "second", "{}", 2s);
    auto ar = a.get();
    check(ar.ok() && b.ok() && Json::parse(ar.result_json).at("value") == 1 &&
              Json::parse(b.result_json).at("value") == 2,
          "out-of-order replies must correlate by ID and target");
    auto expired = slow.get();
    check(expired.failure == Failure::Unknown && expired.delivery == "unknown" && !expired.retryable,
          "independent deadline for one inflight request");
    auto e = client.call("A", "denied", "{}", 1s);
    check(e.failure == Failure::Forbidden && e.delivery == "not_sent", "preserve server delivery facts");
    auto malformed = client.call("A", "bad-result", "{}", 1s);
    check(malformed.failure == Failure::Unknown && !malformed.retryable,
          "contradictory reply is not a confirmed operation outcome");
    auto unsupported = client.call("A", "unsupported", "{}", 1s);
    check(unsupported.failure == Failure::Remote && unsupported.protocol_code == 3,
          "preserve an inner AXTP protocol status for diagnostics");
    check(client.call("A", "echo", "{}", 60000ms).ok(), "generic request maximum deadline is inclusive");
    auto too_long = client.call("A", "echo", "{}", 60001ms);
    check(too_long.failure == Failure::InvalidArgument && too_long.delivery == "not_sent",
          "generic call must enforce the daemon timeout limit before submission");
    auto bad = client.call(std::string(1, static_cast<char>(0xff)), "echo", "{}", 500ms);
    check(bad.failure == Failure::InvalidArgument && bad.delivery == "not_sent",
          "unencodable endpoint must fail locally without disrupting the session");
    std::vector<std::future<void>> senders;
    for (int lane = 0; lane < 4; ++lane) {
        senders.push_back(std::async(std::launch::async, [&, lane] {
            for (int n = 0; n < 25; ++n) {
                Json payload{{"value", lane * 25 + n}};
                auto echoed = client.call("A", "echo", payload.dump(), 2s);
                check(echoed.ok() && Json::parse(echoed.result_json) == payload,
                      "persistent request lost correlation");
            }
        }));
    }
    for (auto& sender : senders)
        sender.get();
    check(opens == 1, "100 device calls must reuse the existing physical session");
    auto lost = client.call("A", "write", "{}", 2s);
    check(lost.failure == Failure::Unknown && !lost.retryable && writes == 1 && opens == 1,
          "write is never replayed when reply is lost");
    auto after = client.call("A", "write", "{}", 100ms);
    check(after.delivery == "not_sent" && writes == 1 && opens == 1,
          "closed session never reconnects implicitly");
    // A new physical session has its own wire ID namespace.
    check(client.connect(url, "agent", 2s).ok(), "explicit reconnect");
    std::vector<std::future<axent::client::Result>> blockers;
    for (int n = 0; n < 8; ++n) {
        blockers.push_back(
            std::async(std::launch::async, [&] { return client.call("A", "held", "{}", 10s); }));
    }
    check(full_wait.wait_for(2s) == std::future_status::ready, "concurrent requests occupy all slots");
    auto unsent = client.call("A", "must-never-arrive", "{}", 40ms);
    check(unsent.delivery == "not_sent" && unsent.code == "timeout",
          "queued deadline expires with zero sends");
    std::promise<void> pressure;
    auto pressure_seen = pressure.get_future();
    std::vector<std::future<axent::client::Result>> backlog;
    for (int n = 0; n < 65; ++n) {
        backlog.push_back(std::async(std::launch::async, [&] {
            auto pending = client.call("A", "must-never-arrive", "{}", 10s);
            if (pending.code == "busy")
                pressure.set_value();
            return pending;
        }));
    }
    check(pressure_seen.wait_for(4s) == std::future_status::ready, "bounded queue must reject excess demand");
    client.close();
    for (auto& waiter : backlog)
        check(waiter.get().delivery == "not_sent", "queued work must remain unsent on close");
    for (auto& waiter : blockers)
        check(waiter.get().delivery == "unknown", "concurrent close wakes each sent request");
    peer.stop();
}
} // namespace
int main() {
    ix::initNetSystem();
    run();
    ix::uninitNetSystem();
}
