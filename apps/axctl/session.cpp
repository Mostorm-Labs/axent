#include "session.hpp"

#include <condition_variable>
#include <deque>
#include <iostream>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <unordered_set>
#include <utility>
#include <vector>

namespace axent::cli {

using Json = nlohmann::json;
using Clock = std::chrono::steady_clock;
using Milliseconds = std::chrono::milliseconds;

Json parse_input_json(const std::string& text)
{
    if (text.find('\0') != std::string::npos) throw std::invalid_argument("unexpected NUL in JSON");
    std::vector<std::unordered_set<std::string>> object_keys;
    auto result = Json::parse(text, [&](int depth, Json::parse_event_t event, Json& value) {
        if (depth > 128) throw std::invalid_argument("JSON exceeds nesting limit");
        if (event == Json::parse_event_t::object_start) object_keys.emplace_back();
        if (event == Json::parse_event_t::object_end) object_keys.pop_back();
        if (event == Json::parse_event_t::key &&
            !object_keys.back().insert(value.get_ref<const std::string&>()).second) {
            throw std::invalid_argument("duplicate JSON object member");
        }
        return true;
    }, false);
    if (result.is_discarded()) throw std::invalid_argument("invalid UTF-8 JSON");
    return result;
}

client::Result invalid_argument(std::string message)
{
    client::Result result;
    result.failure = client::Failure::InvalidArgument;
    result.code = "invalid_argument";
    result.delivery = "not_sent";
    result.message = std::move(message);
    return result;
}

Json error_json(const client::Result& failure)
{
    Json error{{"code", failure.code}, {"delivery", failure.delivery}, {"message", failure.message},
               {"retryable", failure.retryable}};
    if (failure.code == "ambiguous_route") {
        auto details = Json::parse(failure.result_json, nullptr, false);
        if (details.contains("candidates")) error["candidates"] = std::move(details["candidates"]);
    }
    return error;
}

namespace {

constexpr std::size_t concurrency = 8;
constexpr std::size_t max_ids = 65536;
constexpr std::size_t max_id_bytes = 8 * 1024 * 1024;

struct Request {
    std::string id;
    std::string target;
    std::string method;
    std::string params;
    Clock::time_point deadline;
    std::optional<std::string> adapter;
};

bool nonempty_string(const Json& row, const char* key)
{
    const auto field = row.find(key);
    return field != row.end() && field->is_string() && !field->get_ref<const std::string&>().empty();
}

Request request_from(const Json& row, const std::string& id, Milliseconds timeout, Clock::time_point received)
{
    if (!nonempty_string(row, "target") || !nonempty_string(row, "method") ||
        !row.contains("params") || !row.at("params").is_object()) {
        throw std::invalid_argument("expected nonempty target and method, and an object for params");
    }
    const auto duration = row.find("timeoutMs");
    if (duration != row.end()) {
        if (!duration->is_number_integer() || *duration < 1 || *duration > 60000) {
            throw std::invalid_argument("timeoutMs must be an integer from 1 to 60000");
        }
        timeout = Milliseconds(duration->get<int>());
    }
    std::optional<std::string> adapter;
    if (row.contains("adapter")) {
        if (!nonempty_string(row, "adapter")) throw std::invalid_argument("expected a nonempty adapter name");
        adapter = row.at("adapter").get<std::string>();
    }
    const auto expected = 4U + static_cast<unsigned>(duration != row.end()) +
                          static_cast<unsigned>(adapter.has_value());
    if (row.size() != expected) {
        throw std::invalid_argument("unexpected request field");
    }
    return {id, row.at("target"), row.at("method"), row.at("params").dump(), received + timeout,
            std::move(adapter)};
}

class SessionWorkers {
public:
    SessionWorkers(const SessionCall& call, std::ostream& output) : call_(call), output_(output)
    {
        try {
            for (std::size_t i = 0; i < concurrency; ++i) workers_.emplace_back([this] { run(); });
        } catch (...) {
            drain();
            throw;
        }
    }

    ~SessionWorkers() { drain(); }

    void wait_for_capacity()
    {
        std::unique_lock<std::mutex> lock(mutex_);
        capacity_.wait(lock, [&] { return admitted_ < concurrency; });
    }

    void submit(Request request)
    {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            pending_.push_back(std::move(request));
            ++admitted_;
        }
        available_.notify_one();
    }

    void emit(const std::string& id, const client::Result& result)
    {
        Json row{{"id", id}, {"ok", result.ok()}};
        if (result.ok()) row["result"] = Json::parse(result.result_json);
        else row["error"] = error_json(result);
        const auto text = row.dump(-1, ' ', false, Json::error_handler_t::replace);
        std::lock_guard<std::mutex> lock(output_mutex_);
        output_ << text << '\n' << std::flush;
    }

private:
    void drain()
    {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            input_ended_ = true;
        }
        available_.notify_all();
        for (auto& worker : workers_) worker.join();
    }

    void run()
    {
        for (;;) {
            Request request;
            {
                std::unique_lock<std::mutex> lock(mutex_);
                available_.wait(lock, [&] { return input_ended_ || !pending_.empty(); });
                if (pending_.empty()) return;
                request = std::move(pending_.front());
                pending_.pop_front();
            }
            try {
                const auto remaining = std::chrono::ceil<Milliseconds>(request.deadline - Clock::now());
                client::Result result;
                if (remaining.count() > 0) {
                    result = call_(request.target, request.method, request.params, remaining, request.adapter);
                } else {
                    result.failure = client::Failure::Remote;
                    result.code = "timeout";
                    result.delivery = "not_sent";
                    result.retryable = true;
                    result.message = "request expired before submission";
                }
                emit(request.id, result);
            } catch (const std::exception& e) {
                client::Result uncertain;
                uncertain.failure = client::Failure::Unknown;
                uncertain.code = "unconfirmed_response";
                uncertain.delivery = "unknown";
                uncertain.message = e.what();
                emit(request.id, uncertain);
            }
            {
                std::lock_guard<std::mutex> lock(mutex_);
                --admitted_;
            }
            capacity_.notify_one();
        }
    }

    const SessionCall& call_;
    std::ostream& output_;
    std::mutex output_mutex_;
    std::mutex mutex_;
    std::condition_variable available_, capacity_;
    std::deque<Request> pending_;
    std::size_t admitted_ = 0;
    bool input_ended_ = false;
    std::vector<std::thread> workers_;
};

} // namespace

int run_session(const SessionCall& call, Milliseconds timeout,
                std::istream& input, std::ostream& output, std::ostream& diagnostics)
{
    std::vector<char> buffer(max_input_bytes + 2);
    std::unordered_set<std::string> ids;
    std::size_t id_bytes = 0;
    SessionWorkers workers(call, output);
    for (std::size_t line = 1;; ++line) {
        workers.wait_for_capacity();
        input.getline(buffer.data(), static_cast<std::streamsize>(buffer.size()));
        if (input.eof() && !input.gcount()) return 0;
        const auto received = Clock::now();
        try {
            if (input.bad()) throw std::invalid_argument("stdin read failed");
            const auto length = static_cast<std::size_t>(input.gcount()) - (input.eof() || input.fail() ? 0 : 1);
            if (input.fail() || length > max_input_bytes) throw std::invalid_argument("JSONL line exceeds 1 MiB");
            const auto row = parse_input_json(std::string(buffer.data(), length));
            if (!row.is_object() || !nonempty_string(row, "id")) throw std::invalid_argument("expected a nonempty string id");
            const auto& id = row.at("id").get_ref<const std::string&>();
            if (ids.count(id)) throw std::invalid_argument("duplicate request id");
            if (ids.size() == max_ids || id.size() > max_id_bytes - id_bytes) {
                throw std::invalid_argument("session request ID history limit reached");
            }
            ids.insert(id);
            id_bytes += id.size();
            try {
                workers.submit(request_from(row, id, timeout, received));
            } catch (const std::invalid_argument& e) {
                workers.emit(id, invalid_argument(e.what()));
            }
        } catch (const std::invalid_argument& e) {
            diagnostics << "axctl: line " << line << ": " << e.what() << '\n';
            return 2;  // workers drain all previously admitted requests before returning.
        }
    }
}

} // namespace axent::cli
