#include <charconv>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include "session.hpp"

namespace {

using namespace axent;
using Milliseconds = std::chrono::milliseconds;

void print_help()
{
    std::cout << "Usage: axctl [--connect <ws-url>] [--timeout-ms <1..60000>] <command>\n"
              << "  devices [--json]\n"
              << "  methods <endpoint> [--adapter <name>] [--json]\n"
              << "  describe <method> [--target <endpoint>] [--adapter <name>] [--json]\n"
              << "  info <endpoint> [--adapter <name>] [--json]\n"
              << "  call <endpoint> <method> [--adapter <name>] [--params-file <file>] [--json]\n"
              << "  session --jsonl\n"
              << "  service start [--json]\n"
              << "Local queries reuse a running host or start axentd on demand (127.0.0.1:6061).\n"
              << "--connect only connects to the given AXTP WebSocket endpoint.\n";
}

bool positive_integer(std::string_view text, int maximum, int& result)
{
    const auto end = text.data() + text.size();
    const auto parsed = std::from_chars(text.data(), end, result);
    return parsed.ec == std::errc{} && parsed.ptr == end && result > 0 && result <= maximum;
}

bool local_setting(const char* name, int maximum, int& value)
{
    const char* raw = std::getenv(name);
    return !raw || positive_integer(raw, maximum, value);
}

struct Options {
    std::vector<std::string> args;
    std::optional<std::string> url, params_file, target, adapter;
    Milliseconds timeout{5000};
    bool help = false;
    bool json = false;
    bool jsonl = false;
};

Options parse_options(int argc, char* argv[])
{
    Options options;
    bool timeout_set = false;
    for (int i = 1; i < argc; ++i) {
        const std::string token = argv[i];
        if (token == "--help" || token == "-h") { options.help = true; return options; }
        if (token == "--json") { options.json = true; continue; }
        if (token == "--jsonl") { options.jsonl = true; continue; }
        if (token == "--connect" || token == "--target" || token == "--adapter" ||
            token == "--params-file" || token == "--timeout-ms") {
            if (++i == argc || argv[i][0] == '\0' || argv[i][0] == '-') {
                throw std::invalid_argument("expected a value for " + token);
            }
            if (token == "--timeout-ms") {
                int ms;
                if (timeout_set || !positive_integer(argv[i], 60000, ms)) {
                    throw std::invalid_argument("--timeout-ms requires one integer from 1 to 60000");
                }
                options.timeout = Milliseconds(ms);
                timeout_set = true;
            } else {
                auto* value = &options.params_file;
                if (token == "--connect") value = &options.url;
                if (token == "--target") value = &options.target;
                if (token == "--adapter") value = &options.adapter;
                if (value->has_value()) throw std::invalid_argument("duplicate option " + token);
                *value = argv[i];
            }
        } else if (token.empty() || token.front() == '-') {
            throw std::invalid_argument("invalid argument: " + token);
        } else {
            options.args.push_back(token);
        }
    }

    if (options.args.empty()) throw std::invalid_argument("expected a command. See axctl --help");
    const auto& name = options.args[0];
    const auto size = options.args.size();
    if (name == "service") {
        if (size != 2 || options.args[1] != "start" || options.url) {
            throw std::invalid_argument("service start requires the local service");
        }
    } else if (name == "devices" || name == "session") {
        if (size != 1) throw std::invalid_argument(name + " takes no positional arguments");
    } else if (name == "info" || name == "methods" || name == "describe") {
        if (size != 2) throw std::invalid_argument(name + " requires one argument");
    } else if (name == "call") {
        if (size != 3) throw std::invalid_argument("expected call <endpoint> <method>");
    } else {
        throw std::invalid_argument("unknown command: " + name);
    }
    if (options.params_file && name != "call") throw std::invalid_argument("--params-file is only valid for call");
    if (options.target && name != "describe") throw std::invalid_argument("--target is only valid for describe");
    if (options.adapter && name != "methods" && name != "describe" && name != "info" && name != "call")
        throw std::invalid_argument("--adapter is only valid for methods, describe, info or call");
    if (options.jsonl != (name == "session") || (options.jsonl && options.json)) {
        throw std::invalid_argument("session requires --jsonl and emits JSON Lines");
    }
    return options;
}

std::string read_params(const std::optional<std::string>& file)
{
    if (!file) return "{}";
    std::ifstream input(std::filesystem::u8path(*file), std::ios::binary);
    if (!input) throw std::invalid_argument("cannot open params file " + *file);
    std::string text(cli::max_input_bytes + 1, '\0');
    input.read(text.data(), static_cast<std::streamsize>(text.size()));
    if (input.bad()) throw std::invalid_argument("could not read params file " + *file);
    text.resize(static_cast<std::size_t>(input.gcount()));
    if (text.size() > cli::max_input_bytes) throw std::invalid_argument("params file exceeds 1 MiB");
    auto body = cli::parse_input_json(text);
    if (!body.is_object()) throw std::invalid_argument("params file must contain a JSON object");
    return body.dump();
}

client::Result connect(client::Client& client, const Options& options)
{
    if (options.url) return client.connect(*options.url, "ep_axctl", options.timeout);
    client::LocalOptions local;
    int port = local.port;
    int idle_ms = static_cast<int>(local.idle_timeout.count());
    if (!local_setting("AXENT_LOCAL_PORT", 65535, port) ||
        !local_setting("AXENT_DAEMON_IDLE_MS", std::numeric_limits<int>::max(), idle_ms)) {
        throw std::invalid_argument("invalid AXENT_LOCAL_PORT or AXENT_DAEMON_IDLE_MS");
    }
    local.port = static_cast<std::uint16_t>(port);
    local.idle_timeout = Milliseconds(idle_ms);
    local.system_service = options.args.front() == "service";
    return client.connect_local(local, "ep_axctl", options.timeout);
}

int report(const client::Result& result, bool jsonl)
{
    if (result.ok()) {
        std::cout << result.result_json << '\n';
        return 0;
    }
    if (!jsonl) {
        const nlohmann::json error{{"ok", false}, {"error", cli::error_json(result)}};
        std::cout << error.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace) << '\n';
    }
    std::cerr << "axctl: " << result.message << '\n';
    using client::Failure;
    switch (result.failure) {
    case Failure::InvalidArgument: return 2;
    case Failure::Connection: return 3;
    case Failure::Forbidden: return 4;
    case Failure::Remote: return 5;
    case Failure::Unknown: return 6;
    case Failure::None: return 0;
    }
    return 6;
}
} // namespace

int main(int argc, char* argv[])
{
    bool jsonl = false;
    try {
        const auto options = parse_options(argc, argv);
        if (options.help) { print_help(); return 0; }
        jsonl = options.jsonl;
        const auto& args = options.args;
        const auto params = read_params(options.params_file);
        axent::client::Client client;
        const auto deadline = std::chrono::steady_clock::now() + options.timeout;
        auto result = connect(client, options);
        if (!result.ok() || args.front() == "service") return report(result, jsonl);
        if (jsonl) {
            return axent::cli::run_session([&](const auto& target, const auto& method,
                                                const auto& body, auto timeout, const auto& adapter) {
                return client.call(target, method, body, timeout, adapter);
            }, options.timeout, std::cin, std::cout, std::cerr);
        }
        const auto remaining = std::chrono::ceil<Milliseconds>(deadline - std::chrono::steady_clock::now());
        if (remaining.count() <= 0) {
            result.failure = axent::client::Failure::Connection;
            result.code = "timeout";
            result.delivery = "not_sent";
            result.retryable = true;
            result.message = "command deadline expired before submission";
        } else if (args[0] == "devices") result = client.devices(remaining);
        else if (args[0] == "methods") result = client.methods(args[1], remaining, options.adapter);
        else if (args[0] == "describe") result = client.describe(args[1], remaining, options.target.value_or(""), options.adapter);
        else if (args[0] == "info") result = client.device_info(args[1], remaining, options.adapter);
        else result = client.call(args[1], args[2], params, remaining, options.adapter);
        return report(result, false);
    } catch (const std::invalid_argument& e) {
        return report(axent::cli::invalid_argument(e.what()), jsonl);
    }
}
