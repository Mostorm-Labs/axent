#include "axent/client/client.hpp"

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <fstream>
#include <thread>

#include <ixwebsocket/IXGetFreePort.h>
#include <ixwebsocket/IXNetSystem.h>
#include <ixwebsocket/IXWebSocketServer.h>
#include <nlohmann/json.hpp>

namespace {
using Json = nlohmann::json;
using namespace std::chrono_literals;

void check(bool ok, const char* why)
{
    if (!ok) {
        std::cerr << why << '\n';
        std::exit(1);
    }
}
}

int main(int argc, char** argv)
{
    if (argc > 1 && std::string(argv[1]) == "--control") {
        for (int i = 1; i + 1 < argc; ++i) {
            if (std::string(argv[i]) == "--port") {
                const auto marker = std::filesystem::temp_directory_path() / ("axent-slow-launch-" + std::string(argv[i + 1]));
                std::ofstream(marker, std::ios::app) << "start\n";
                std::this_thread::sleep_for(900ms);
                std::ofstream(marker, std::ios::app) << "finished\n";
                return 0;
            }
        }
        return 1;
    }
    ix::initNetSystem();
    const int port = ix::getFreePort();
    ix::WebSocketServer peer(port, "127.0.0.1");
    std::atomic<int> host_version{2};
    std::atomic<int> requests{0};
    peer.setOnClientMessageCallback([&](const auto&, ix::WebSocket& socket,
                                         const ix::WebSocketMessagePtr& event) {
        if (event->type == ix::WebSocketMessageType::Open) {
            if (host_version == -2) {
                socket.close(1000, "ordinary WebSocket endpoint");
                return;
            }
            socket.sendText(R"({"op":0,"sid":"","d":{"axtpVersion":"1.0.0"}})");
        } else if (event->type == ix::WebSocketMessageType::Message) {
            auto row = Json::parse(event->str);
            if (row.at("op") == 2) {
                socket.sendText(R"({"op":3,"sid":"fixture","d":{}})");
                return;
            }
            check(row.at("op") == 7 && row.at("d").at("method") == "axent.getHostInfo",
                  "local discovery must only request axent.getHostInfo");
            check(!row.contains("m") && row.at("d").at("params") == Json::object(),
                  "host discovery must not address a device");
            ++requests;
            const Json result{{"service","axentd"},{"apiVersion",host_version.load()},{"instanceId","fixture"},{"mode","foreground"}};
            Json d{{"id",row.at("d").at("id")},{"status",{{"ok",true},{"code",0}}},{"result",result}};
            if (host_version == -1) {
                d.erase("result");
                d["status"] = {{"ok",false},{"code",9}};
            }
            socket.sendText(Json{{"op",8},{"sid","fixture"},{"d",d}}.dump());
        }
    });
    check(peer.listenAndStart(), "peer must be listening");
    axent::client::LocalOptions options;
    options.port = static_cast<std::uint16_t>(port);
    options.daemon_executable = std::filesystem::temp_directory_path() / "missing-axentd-test";
    axent::client::Client client;
    auto incompatible = client.connect_local(options, "agent", 2s);
    check(incompatible.code == "incompatible_host", "incompatible peer must not trigger activation");
    check(client.device_info("target", 1s).code == "not_connected", "wrong host must be discarded");
    host_version.store(-1);
    check(client.connect_local(options, "agent", 2s).failure == axent::client::Failure::Forbidden,
          "denied host identity must not trigger activation");
    host_version.store(-2);
    check(client.connect_local(options, "agent", 2s).code == "incompatible_host",
          "an ordinary WebSocket listener must not trigger activation");
    host_version.store(1);
    check(client.connect_local(options, "agent", 2s).ok(), "compatible host must be reused even without executable");
    client.close();
    options.system_service = true;
    auto occupied = client.connect_local(options, "agent", 2s);
    check(occupied.failure == axent::client::Failure::Remote && occupied.code == "endpoint_in_use",
          "explicit service activation must not take over an ordinary host");
    options.system_service = false;
    check(requests == 4, "check host identity on each local connection");
    peer.stop();
    auto absent = client.connect_local(options, "agent", 1s);
    check(absent.code == "activation_failed", "closed port with missing executable must report startup failure");
    options.daemon_executable = std::filesystem::absolute(argv[0]);
    const auto marker = std::filesystem::temp_directory_path() / ("axent-slow-launch-" + std::to_string(port));
    std::filesystem::remove(marker);
    check(client.connect_local(options, "agent", 150ms).code == "startup_timeout", "slow launch must respect deadline");
    check(client.connect_local(options, "agent", 150ms).code == "startup_timeout", "second caller has its own deadline");
    std::ifstream starts(marker);
    std::string line;
    check(bool(std::getline(starts, line)) && !std::getline(starts, line),
          "later callers must not launch a second daemon while the first is still starting");
    starts.close();
    options.daemon_executable = std::filesystem::temp_directory_path() / "missing-axentd-test";
    check(client.connect_local(options, "agent", 3s).code == "activation_failed",
          "a failed startup that exited must release its claim for the next attempt");
    std::ifstream ended(marker);
    check(bool(std::getline(ended, line)) && std::getline(ended, line) && line == "finished",
          "the detached slow-start fixture must have finished");
    ended.close();
    std::filesystem::remove(marker);
    ix::uninitNetSystem();
}
