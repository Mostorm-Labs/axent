#include "axent/client/client.hpp"

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <iostream>
#include <string>

#include <ixwebsocket/IXGetFreePort.h>
#include <ixwebsocket/IXNetSystem.h>
#include <ixwebsocket/IXWebSocketServer.h>
#include <nlohmann/json.hpp>

namespace {
using namespace std::chrono_literals;
using axent::client::Client;
using axent::client::Failure;
using Json = nlohmann::json;

void check(bool condition, const char* reason)
{
    if (!condition) {
        std::cerr << reason << '\n';
        std::exit(1);
    }
}

void run()
{
    std::atomic<unsigned> opens{0};
    std::atomic<unsigned> requests{0};
    const int port = ix::getFreePort();
    ix::WebSocketServer peer(port, "127.0.0.1");
    peer.disablePerMessageDeflate();
    peer.setOnClientMessageCallback([&](const auto&, ix::WebSocket& socket,
                                        const ix::WebSocketMessagePtr& event) {
        if (event->type == ix::WebSocketMessageType::Open) {
            ++opens;
            socket.sendText(R"({"op":0,"sid":"","d":{"axtpVersion":"1.0.0"}})");
            return;
        }
        if (event->type != ix::WebSocketMessageType::Message) return;
        const auto row = Json::parse(event->str);
        if (row.at("op") == 2) {
            check(row.at("d").contains("randomSeed"), "Identify must carry a random seed");
            socket.sendText(R"({"op":3,"sid":"fixture","d":{}})");
            return;
        }
        check(row.at("sid") == "fixture" && row.at("op") == 7, "request must use negotiated sid");
        check(row.at("m").at("src") == "ep_agent", "request must carry client source");
        check(row.at("d").at("method") == "device.getInfo", "standard method must be sent");
        check(row.at("d").at("params") == Json::object(), "request takes empty params");
        ++requests;
        const auto& target = row.at("m").at("dst");
        if (target == "drop") {
            socket.close(1000, "simulated response loss");
            return;
        }
        Json reply{{"sid","fixture"},{"op",8},{"m",{{"dst","ep_agent"},{"src",target}}},
                   {"d",{{"id",row.at("d").at("id")},{"status",{{"ok",false},{"code",12}}}}}};
        if (target == "silent") return;
        if (target == "last-reply") {
            reply["d"]["status"] = {{"ok",true},{"code",0}};
            reply["d"]["result"] = {
                {"identity",{{"deviceId","peer"}}},
                {"product",{{"productType","cameraDevice"},{"model","Peer Camera"}}}};
            socket.sendText(reply.dump());
            socket.close(1000, "end of session");
            return;
        }
        if (target == "no-result") reply["d"]["status"] = {{"ok",true},{"code",0}};
        if (target == "invalid-body") {
            reply["d"]["status"] = {{"ok",true},{"code",0}};
            reply["d"]["result"] = Json::object();
        }
        socket.sendText(reply.dump());
    });
    check(peer.listenAndStart(), "fixture must listen");
    Client client;
    check(client.device_info("ep_device", 100ms).failure == Failure::Connection,
          "unconnected client must fail before delivery");
    check(client.connect("ws://127.0.0.1:not-a-port", "ep_agent", 10ms).failure == Failure::InvalidArgument,
          "an invalid explicit port must never fall back to a different destination");
    auto connected = client.connect("ws://127.0.0.1:" + std::to_string(port), "ep_agent", 2s);
    check(connected.ok(), connected.message.c_str());
    auto bad_url = client.connect("http://127.0.0.1", "ep_agent", 2s);
    check(bad_url.failure == Failure::InvalidArgument, "must reject unsupported scheme");
    check(client.device_info("missing", 50ms).failure == Failure::Connection,
          "explicit failed connect must discard previous session");
    const auto url = "ws://127.0.0.1:" + std::to_string(port);
    check(client.connect(url, "ep_agent", 2s).ok(), "explicit reconnect must work");
    auto missing = client.device_info("missing", 2s);
    check(missing.failure == Failure::Remote && missing.code == "not_found" &&
          missing.delivery == "completed", "wire NotFound must be a confirmed remote error");
    auto invalid = client.device_info("invalid-body", 2s);
    check(invalid.code == "invalid_response", "empty object is not a valid DeviceInfo");
    auto absent = client.device_info("no-result", 2s);
    check(absent.code == "invalid_response" && absent.delivery == "completed",
          "confirmed success without a DeviceInfo result is a malformed peer response");
    auto timeout = client.device_info("silent", 50ms);
    check(timeout.failure == Failure::Unknown && timeout.code == "timeout" &&
          !timeout.retryable, "unanswered request must report timeout and unknown delivery");
    auto last = client.device_info("last-reply", 2s);
    check(last.ok() && Json::parse(last.result_json)["identity"]["deviceId"] == "peer",
          "a valid reply queued before Close must win over disconnect");
    check(client.connect(url, "ep_agent", 2s).ok(), "explicit reconnect after close must work");
    auto lost = client.device_info("drop", 2s);
    check(lost.failure == Failure::Unknown && lost.delivery == "unknown" && !lost.retryable,
          "disconnect after send must preserve unknown outcome");
    check(!client.device_info("missing", 50ms).ok(), "disconnected client must not reconnect implicitly");
    client.close();
    peer.stop();
    check(opens == 3 && requests == 6, "only explicit connections and exactly one send per request");
}
}

int main()
{
    ix::initNetSystem();
    run();
    ix::uninitNetSystem();
}
