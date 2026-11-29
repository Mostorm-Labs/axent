#include <charconv>
#include <chrono>
#include <cstdlib>
#include <iostream>
#include <limits>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

#include "axent/client/client.hpp"

namespace {

constexpr auto request_timeout = std::chrono::seconds(5);

void print_help()
{
    std::cout << "Usage: axctl [--connect <ws-url>] info <endpoint> [--json]\n"
              << "       axctl service start [--json]\n"
              << "Local info reuses a running host or starts axentd on demand (127.0.0.1:6061).\n"
              << "--connect only connects to the given AXTP WebSocket endpoint.\n";
}

bool local_setting(const char* name, int maximum, int& value)
{
    const char* raw = std::getenv(name);
    if (!raw) return true;
    std::string_view text(raw);
    const auto end = text.data() + text.size();
    const auto parsed = std::from_chars(text.data(), end, value);
    return parsed.ec == std::errc{} && parsed.ptr == end && value > 0 && value <= maximum;
}

int report_error(int exit_code, const std::string& code, const std::string& delivery,
                 bool retryable, const std::string& message)
{
    const nlohmann::json error{
        {"code", code}, {"delivery", delivery}, {"retryable", retryable}, {"message", message}};
    std::cout << nlohmann::json{{"ok", false}, {"error", error}}.dump() << '\n';
    std::cerr << "axctl: " << message << '\n';
    return exit_code;
}

int usage_error(const std::string& message)
{
    return report_error(2, "invalid_argument", "not_sent", false, message);
}

int exit_code_for(axent::client::Failure failure)
{
    using axent::client::Failure;
    switch (failure) {
    case Failure::None: return 0;
    case Failure::InvalidArgument: return 2;
    case Failure::Connection: return 3;
    case Failure::Forbidden: return 4;
    case Failure::Remote: return 5;
    case Failure::Unknown: return 6;
    }
    return 6;
}

} // namespace

int main(int argc, char* argv[])
{
    std::string connect_url;
    std::vector<std::string> positional;
    for (int i = 1; i < argc; ++i) {
        const std::string argument = argv[i];
        if (argument == "--help" || argument == "-h") {
            print_help();
            return 0;
        }
        if (argument == "--connect") {
            if (!connect_url.empty() || i + 1 == argc || argv[i + 1][0] == '-' ||
                argv[i + 1][0] == '\0') {
                return usage_error("--connect requires one WebSocket URL");
            }
            connect_url = argv[++i];
        } else if (argument == "--json") {
            // Device info is emitted as JSON by default.
            continue;
        } else if (!argument.empty() && argument.front() == '-') {
            return usage_error("unknown option: " + argument);
        } else {
            positional.push_back(argument);
        }
    }

    const bool start_service = positional == std::vector<std::string>{"service", "start"};
    if (!start_service && (positional.size() != 2 || positional[0] != "info" || positional[1].empty())) {
        return usage_error("expected info <endpoint> or service start. See axctl --help");
    }
    if (start_service && !connect_url.empty()) {
        return usage_error("service start manages the local service and cannot take --connect");
    }
    axent::client::Client client;
    axent::client::Result result;
    if (!connect_url.empty()) {
        result = client.connect(connect_url, "ep_axctl", request_timeout);
    } else {
        axent::client::LocalOptions options;
        int port = options.port;
        int idle_ms = static_cast<int>(options.idle_timeout.count());
        if (!local_setting("AXENT_LOCAL_PORT", 65535, port) ||
            !local_setting("AXENT_DAEMON_IDLE_MS", std::numeric_limits<int>::max(), idle_ms)) {
            return usage_error("invalid AXENT_LOCAL_PORT or AXENT_DAEMON_IDLE_MS");
        }
        options.port = static_cast<std::uint16_t>(port);
        options.idle_timeout = std::chrono::milliseconds(idle_ms);
        options.system_service = start_service;
        result = client.connect_local(options, "ep_axctl", request_timeout);
    }
    if (result.ok() && !start_service) {
        result = client.device_info(positional[1], request_timeout);
    }
    if (!result.ok()) {
        return report_error(exit_code_for(result.failure), result.code, result.delivery,
                            result.retryable, result.message);
    }
    std::cout << result.result_json << '\n';
    return 0;
}
