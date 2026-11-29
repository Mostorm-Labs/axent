#include <algorithm>
#include <charconv>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <future>
#include <iostream>
#include <limits>
#include <mutex>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

#include <nlohmann/json.hpp>

#include "axent/client/client.hpp"

namespace {
using Json = nlohmann::json;
using axent::client::Client;
using axent::client::Result;
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;

Json error(std::string code, std::string delivery, bool retryable, std::string message)
{
    return {{"code", std::move(code)}, {"retryable", retryable && delivery != "unknown"},
            {"delivery", std::move(delivery)}, {"message", std::move(message)}};
}

Json client_error(const Result& result)
{
    Json value = error(result.code, result.delivery, result.retryable, result.message);
    if (result.protocol_code) value["protocolCode"] = *result.protocol_code;
    if (result.code == "ambiguous_route") {
        auto details = Json::parse(result.result_json, nullptr, false);
        if (details.contains("candidates")) value["candidates"] = std::move(details.at("candidates"));
    }
    return value;
}

class Output {
public:
    void write(const Json& row)
    {
        const auto text = row.dump(-1, ' ', false, Json::error_handler_t::replace);
        std::lock_guard lock(mutex_);
        std::cout << text << '\n' << std::flush;
    }
private:
    std::mutex mutex_;
};

struct Connection {
    std::string url;
    axent::client::LocalOptions local;
};

int local_setting(const char* name, int fallback, int maximum)
{
    const char* raw = std::getenv(name);
    if (!raw) return fallback;
    const std::string_view text(raw);
    const auto end = text.data() + text.size();
    int value = 0;
    const auto parsed = std::from_chars(text.data(), end, value);
    if (parsed.ec != std::errc{} || parsed.ptr != end || value <= 0 || value > maximum)
        throw std::invalid_argument(std::string("invalid ") + name);
    return value;
}

Connection options(const std::vector<std::string>& arguments)
{
    Connection result;
    if (arguments.size() == 2 && arguments[0] == "--connect" && !arguments[1].empty()) {
        result.url = arguments[1];
        return result;
    }
    if (arguments.size() == 3 && arguments[0] == "--local" && arguments[1] == "--daemon") {
        result.local.daemon_executable = std::filesystem::u8path(arguments[2]);
        if (!result.local.daemon_executable.is_absolute()) throw std::invalid_argument("--daemon requires an absolute path");
    } else if (arguments != std::vector<std::string>{"--local"}) {
        throw std::invalid_argument("expected --local [--daemon ABSOLUTE_PATH] or --connect WS_URL");
    }
    result.local.port = static_cast<std::uint16_t>(local_setting("AXENT_LOCAL_PORT", result.local.port, 65535));
    result.local.idle_timeout = std::chrono::milliseconds(local_setting(
        "AXENT_DAEMON_IDLE_MS", static_cast<int>(result.local.idle_timeout.count()), std::numeric_limits<int>::max()));
    return result;
}

bool read_line(std::string& line)
{
    line.clear();
    for (char ch; std::cin.get(ch);) {
        if (ch == '\n') return true;
        if (line.size() == 1024 * 1024) throw std::invalid_argument("request line exceeds 1 MiB");
        line.push_back(ch);
    }
    return !line.empty();
}

Json parse_line(const std::string& text)
{
    if (text.find('\0') != std::string::npos) throw std::invalid_argument("NUL in request");
    std::vector<std::set<std::string>> keys;
    auto row = Json::parse(text, [&](int depth, Json::parse_event_t event, Json& value) {
        if (depth > 128) throw std::invalid_argument("request nesting exceeds 128");
        if (event == Json::parse_event_t::object_start) keys.emplace_back();
        if (event == Json::parse_event_t::object_end) keys.pop_back();
        if (event == Json::parse_event_t::key && !keys.back().insert(value.get<std::string>()).second)
            throw std::invalid_argument("duplicate JSON object key");
        return true;
    });
    if (!row.is_object() || !row.contains("id") || !row.at("id").is_number_integer())
        throw std::invalid_argument("request needs an integer id");
    return row;
}

std::string name(const Json& row, const char* key)
{
    const auto it = row.find(key);
    if (it == row.end() || !it->is_string() || it->get_ref<const std::string&>().empty())
        throw std::invalid_argument(std::string(key) + " must be a nonempty string");
    return it->get<std::string>();
}

struct Request {
    std::string op, target, method;
    std::optional<std::string> adapter;
    Json params = Json::object();
    Clock::time_point deadline;
};

Request decode(const Json& row)
{
    Request r;
    r.op = name(row, "op");
    const bool call = r.op == "call", describe = r.op == "describe", methods = r.op == "methods";
    if (!call && !describe && !methods && r.op != "devices") throw std::invalid_argument("unknown op");
    for (const auto& field : row.items()) {
        const auto& k = field.key();
        if (k == "id" || k == "op" || k == "timeoutMs") continue;
        if (k == "target" && (call || describe || methods)) continue;
        if (k == "method" && (call || describe)) continue;
        if (k == "adapter" && (call || describe || methods)) continue;
        if (k == "params" && call) continue;
        throw std::invalid_argument("unexpected field for " + r.op + ": " + k);
    }
    if (methods || call || row.contains("target")) r.target = name(row, "target");
    if (describe || call) r.method = name(row, "method");
    if (row.contains("adapter")) r.adapter = name(row, "adapter");
    if (row.contains("params")) {
        if (!row.at("params").is_object()) throw std::invalid_argument("params must be an object");
        r.params = row.at("params");
    }
    int timeout = 5000;
    if (const auto it = row.find("timeoutMs"); it != row.end()) {
        if (!it->is_number_integer() || *it < 1 || *it > 60000)
            throw std::invalid_argument("timeoutMs must be an integer from 1 to 60000");
        timeout = it->get<int>();
    }
    r.deadline = Clock::now() + std::chrono::milliseconds(timeout);
    return r;
}

Json reply(Client& client, const Json& id, const Request& request)
{
    const auto remaining = std::chrono::ceil<std::chrono::milliseconds>(request.deadline - Clock::now());
    if (remaining <= 0ms) {
        return {{"id", id}, {"ok", false},
                {"error", error("timeout", "not_sent", true, "deadline expired before submission")}};
    }
    Result result;
    if (request.op == "devices") result = client.devices(remaining);
    else if (request.op == "methods") result = client.methods(request.target, remaining, request.adapter);
    else if (request.op == "describe") result = client.describe(request.method, remaining, request.target, request.adapter);
    else result = client.call(request.target, request.method, request.params.dump(), remaining, request.adapter);

    if (!result.ok()) return {{"id", id}, {"ok", false}, {"error", client_error(result)}};
    auto body = Json::parse(result.result_json, nullptr, false);
    if (!body.is_object()) {
        return {{"id", id}, {"ok", false}, {"error", error("invalid_response", "unknown", false, "invalid result object")}};
    }
    return {{"id", id}, {"ok", true}, {"result", std::move(body)}};
}

class Session {
public:
    Session(Client& client, Output& output) : client_(client), output_(output) { workers_.reserve(8); }
    ~Session()
    {
        // A piped batch can finish its replies. A disappearing desktop must
        // not keep the sidecar waiting for an unresponsive device's timeout.
        const auto cutoff = Clock::now() + 250ms;
        for (auto& w : workers_) {
            if (w.work.wait_until(cutoff) != std::future_status::ready) break;
        }
        client_.close();
        for (auto& w : workers_) w.work.wait();
    }

    void accept(const Json& row)
    {
        workers_.erase(std::remove_if(workers_.begin(), workers_.end(), [](auto& w) {
            return w.work.wait_for(0ms) == std::future_status::ready;
        }), workers_.end());
        const auto& id = row.at("id");
        if (std::any_of(workers_.begin(), workers_.end(), [&](const auto& w) { return w.id == id; }))
            throw std::invalid_argument("duplicate outstanding request id");
        Request request;
        try {
            request = decode(row);
        } catch (const std::invalid_argument& e) {
            output_.write({{"id", id}, {"ok", false}, {"error", error("invalid_argument", "not_sent", false, e.what())}});
            return;
        }
        if (workers_.size() >= 8) {
            output_.write({{"id", id}, {"ok", false},
                           {"error", error("busy", "not_sent", true, "eight requests are already active")}});
            return;
        }
        try {
            auto work = std::async(std::launch::async, [this, id, request = std::move(request)] {
                try {
                    output_.write(reply(client_, id, request));
                } catch (const std::exception& e) {
                    output_.write({{"id", id}, {"ok", false}, {"error", error("internal_error", "unknown", false, e.what())}});
                }
            });
            workers_.push_back({id, std::move(work)});
        } catch (const std::system_error& e) {
            output_.write({{"id", id}, {"ok", false}, {"error", error("busy", "not_sent", true, e.what())}});
        }
    }
private:
    struct Worker { Json id; std::future<void> work; };
    Client& client_;
    Output& output_;
    std::vector<Worker> workers_;
};

int run(const std::vector<std::string>& arguments)
{
    std::ios::sync_with_stdio(false);
    std::cin.tie(nullptr);
    Output output;
    Client client;
    try {
        const auto config = options(arguments);
        auto result = config.url.empty() ? client.connect_local(config.local, "ep_workbench", 5s)
                                         : client.connect(config.url, "ep_workbench", 5s);
        if (!result.ok()) {
            output.write({{"ready", false}, {"error", client_error(result)}});
            return 1;
        }
        Json ready{{"ready", true}};
        if (config.url.empty()) {
            auto host = Json::parse(result.result_json, nullptr, false);
            if (host.is_object()) ready["hostInfo"] = std::move(host);
        }
        output.write(ready);
    } catch (const std::invalid_argument& e) {
        output.write({{"ready", false}, {"error", error("invalid_argument", "not_sent", false, e.what())}});
        return 2;
    } catch (const std::exception& e) {
        output.write({{"ready", false}, {"error", error("connection_failed", "not_sent", false, e.what())}});
        return 1;
    }
    try {
        Session session(client, output);
        std::string line;
        while (read_line(line)) session.accept(parse_line(line));
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "Workbench input closed: " << e.what() << '\n';
        return 2;
    }
}
} // namespace

#ifdef _WIN32
int wmain(int argc, wchar_t** argv)
{
    std::vector<std::string> arguments;
    for (int i = 1; i < argc; ++i) {
        const int bytes = WideCharToMultiByte(CP_UTF8, 0, argv[i], -1, nullptr, 0, nullptr, nullptr);
        if (bytes <= 0) return run({});
        std::string value(bytes, '\0');
        if (!WideCharToMultiByte(CP_UTF8, 0, argv[i], -1, value.data(), bytes, nullptr, nullptr)) return run({});
        value.pop_back(); // WideCharToMultiByte includes the trailing terminator.
        arguments.push_back(std::move(value));
    }
    return run(arguments);
}
#else
int main(int argc, char** argv)
{
    return run({argv + 1, argv + argc});
}
#endif
