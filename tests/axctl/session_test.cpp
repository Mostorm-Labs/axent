#include "session.hpp"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <iostream>
#include <mutex>
#include <sstream>
#include <stdexcept>
#include <vector>

namespace {
using namespace std::chrono_literals;
using nlohmann::json;

void require(bool condition, const char* message)
{
    if (!condition) throw std::runtime_error(message);
}

// Signal the slow call when a different result has actually reached stdout.
struct Output : std::stringbuf {
    std::mutex mutex;
    std::condition_variable changed;
    bool flushed = false;
    int sync() override {
        std::lock_guard<std::mutex> lock(mutex);
        flushed = true;
        changed.notify_all();
        return std::stringbuf::sync();
    }
};

void replies_follow_completion()
{
    Output sink;
    std::ostream output(&sink);
    std::ostringstream errors;
    std::istringstream input(
        R"({"id":"first","target":"slow","method":"read","params":{},"adapter":"axdp"})" "\n"
        R"({"id":"second","target":"quick","method":"read","params":{}})" "\n"
        R"({"id":"third","target":"w","method":"write","params":{},"timeoutMs":60})" "\n");
    const auto call = [&](const std::string& target, const std::string& method,
                          const std::string&, std::chrono::milliseconds timeout,
                          const std::optional<std::string>& adapter) {
        axent::client::Result result;
        if (method == "write") {
            require(timeout <= 60ms && timeout > 0ms, "expected the per-row deadline");
            std::unique_lock<std::mutex> lock(sink.mutex);
            require(sink.changed.wait_for(lock, 2s, [&] { return sink.flushed; }), "replies blocked");
            result.failure = axent::client::Failure::Unknown;
            result.code = "unconfirmed_response";
            result.delivery = "unknown";
            return result;
        }
        if (target == "slow") {
            require(adapter && *adapter == "axdp", "expected explicit per-row adapter");
            std::unique_lock<std::mutex> lock(sink.mutex);
            require(sink.changed.wait_for(lock, 2s, [&] { return sink.flushed; }), "replies blocked");
        } else require(!adapter, "unqualified rows should have no adapter");
        result.result_json = json{{"target", target}}.dump();
        return result;
    };
    require(axent::cli::run_session(call, 5s, input, output, errors) == 0, "session should drain");
    std::istringstream lines(sink.str());
    std::vector<json> replies;
    for (std::string line; std::getline(lines, line);) replies.push_back(json::parse(line));
    require(replies.size() == 3 && replies.front().at("id") == "second",
            "the quick reply should flush before the slow one");
    for (const auto& reply : replies) {
        if (reply.at("id") == "first") require(reply.at("result").at("target") == "slow", "wrong id");
        if (reply.at("id") == "third") require(reply.at("error").at("delivery") == "unknown" &&
            reply.at("error").at("retryable") == false, "uncertain write should keep its delivery status");
    }
}

void bounded_calls()
{
    std::ostringstream rows;
    for (int i = 0; i < 48; ++i) {
        rows << json{{"id", std::to_string(i)}, {"target", "device"}, {"method", "read"},
                     {"params", json::object()}}.dump() << '\n';
    }
    std::istringstream input(rows.str());
    std::ostringstream output, errors;
    std::mutex mutex;
    std::condition_variable changed;
    unsigned active = 0, peak = 0, calls = 0;
    bool opened = false;
    const auto call = [&](const auto&, const auto&, const auto&, auto, const auto&) {
        std::unique_lock<std::mutex> lock(mutex);
        ++calls;
        peak = std::max(peak, ++active);
        if (active == 8) {
            opened = true;
            changed.notify_all();
        }
        const bool parallel = changed.wait_for(lock, 2s, [&] { return opened; });
        --active;
        require(parallel, "requests did not reach eight concurrent calls");
        axent::client::Result result;
        result.result_json = "{}";
        return result;
    };
    require(axent::cli::run_session(call, 5s, input, output, errors) == 0 && peak == 8 && calls == 48,
            "workers must bound admission and drain all requests");
    std::istringstream results(output.str());
    for (std::string line; std::getline(results, line);) {
        require(json::parse(line).at("ok"), "parallel call must succeed");
    }
}

void ambiguous_route()
{
    std::istringstream input(R"({"id":"choose","target":"device","method":"read","params":{}})");
    std::ostringstream output, errors;
    const auto call = [](const auto&, const auto&, const auto&, auto, const auto&) {
        axent::client::Result outcome;
        outcome.failure = axent::client::Failure::Remote;
        outcome.code = "ambiguous_route";
        outcome.delivery = "not_sent";
        outcome.result_json = R"({"candidates":["axdp","axtp"]})";
        return outcome;
    };
    require(axent::cli::run_session(call, 1s, input, output, errors) == 0,
            "a correlated route ambiguity should not end the session");
    const auto row = json::parse(output.str());
    require(!row.at("ok").get<bool>() && row.at("error").at("candidates") == json({"axdp", "axtp"}),
            "agent must receive candidate adapter names for an ambiguous route");
}
} // namespace

int main()
{
    try { replies_follow_completion(); bounded_calls(); ambiguous_route(); }
    catch (const std::exception& error) { std::cerr << error.what() << '\n'; return 1; }
}
