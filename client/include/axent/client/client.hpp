#pragma once

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <string>

namespace axent::client {

enum class Failure { None, InvalidArgument, Connection, Forbidden, Remote, Unknown };

struct Result {
    Failure failure = Failure::None;
    // The successful result serialized according to the method schema. For an
    // ambiguous_route error this holds {"candidates":[...]} with adapter names.
    std::string result_json;
    std::string code;
    std::string delivery;
    std::string message;
    bool retryable = false;
    // Native status if supplied by the responding host/device. C++ consumers
    // returning Result by value should rebuild against the matching headers.
    std::optional<std::uint16_t> protocol_code = std::nullopt;
    bool ok() const noexcept { return failure == Failure::None; }
};

struct LocalOptions {
    std::uint16_t port = 6061;
    // An empty path selects axentd beside this process's executable.
    std::filesystem::path daemon_executable;
    std::chrono::milliseconds idle_timeout{60000};
    bool system_service = false;
};

// Requests from multiple callers share one identified connection and have
// independent deadlines. close() retires that connection and wakes its callers.
// Explicit URLs are connect-only. Device requests are never replayed.
class Client {
public:
    Client();
    ~Client();
    Client(const Client&) = delete;
    Client& operator=(const Client&) = delete;

    Result connect(const std::string& url, const std::string& source_endpoint,
                   std::chrono::milliseconds timeout);
    Result connect_local(const LocalOptions& options, const std::string& source_endpoint,
                         std::chrono::milliseconds timeout);
    Result device_info(const std::string& target_endpoint, std::chrono::milliseconds timeout);
    Result device_info(const std::string& target_endpoint, std::chrono::milliseconds timeout,
                       const std::optional<std::string>& adapter);
    Result devices(std::chrono::milliseconds timeout);
    Result methods(const std::string& target, std::chrono::milliseconds timeout);
    Result methods(const std::string& target, std::chrono::milliseconds timeout,
                   const std::optional<std::string>& adapter);
    Result describe(const std::string& method, std::chrono::milliseconds timeout,
                    const std::string& target = {});
    Result describe(const std::string& method, std::chrono::milliseconds timeout,
                    const std::string& target, const std::optional<std::string>& adapter);
    Result call(const std::string& target, const std::string& method, const std::string& params_json,
                std::chrono::milliseconds timeout);
    Result call(const std::string& target, const std::string& method, const std::string& params_json,
                std::chrono::milliseconds timeout, const std::optional<std::string>& adapter);
    void close();

private:
    struct Impl;
    void close_locked();
    Result connect_session(const std::string& url, const std::string& source_endpoint,
                           std::chrono::milliseconds timeout, bool& dial_failed, std::shared_ptr<Impl>& session);
    Result connect_local_host(const std::string& url, const std::string& source_endpoint,
                              std::chrono::steady_clock::time_point deadline, bool system_service);
    std::mutex lifecycle_;
    std::shared_ptr<Impl> impl_;
};

} // namespace axent::client
