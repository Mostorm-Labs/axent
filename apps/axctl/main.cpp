#include <chrono>
#include <iostream>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "axent/client/client.hpp"

namespace {

constexpr char default_url[] = "ws://127.0.0.1:6061";
constexpr auto request_timeout = std::chrono::seconds(5);

void print_help()
{
    std::cout << "Usage: axctl [--connect <ws-url>] info <endpoint> [--json]\n"
              << "Read device information over AXTP WebSocket.\n"
              << "The default endpoint is " << default_url << ".\n";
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

    if (positional.size() != 2 || positional[0] != "info" || positional[1].empty()) {
        return usage_error("expected info <endpoint>. See axctl --help");
    }
    axent::client::Client client;
    auto result = client.connect(connect_url.empty() ? default_url : connect_url,
                                 "ep_axctl", request_timeout);
    if (result.ok()) {
        result = client.device_info(positional[1], request_timeout);
    }
    if (!result.ok()) {
        return report_error(exit_code_for(result.failure), result.code, result.delivery,
                            result.retryable, result.message);
    }
    std::cout << result.result_json << '\n';
    return 0;
}
