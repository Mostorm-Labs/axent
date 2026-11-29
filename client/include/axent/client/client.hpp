#pragma once

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>

namespace axent::client {

enum class Failure { None, InvalidArgument, Connection, Forbidden, Remote, Unknown };

struct Result {
    Failure failure = Failure::None;
    // The successful device result serialized according to the method's schema.
    std::string result_json;
    std::string code;
    std::string delivery;
    std::string message;
    bool retryable = false;
    bool ok() const noexcept { return failure == Failure::None; }
};

struct LocalOptions {
    std::uint16_t port = 6061;
    // An empty path selects axentd beside this process's executable.
    std::filesystem::path daemon_executable;
    std::chrono::milliseconds idle_timeout{60000};
    bool system_service = false;
};

// Single-owner synchronous session. Explicit URLs are connect-only. Local
// activation is confined to loopback. Device requests are never replayed.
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
    void close();

private:
    Result connect_session(const std::string& url, const std::string& source_endpoint,
                           std::chrono::milliseconds timeout, bool& dial_failed);
    Result connect_local_host(const std::string& url, const std::string& source_endpoint,
                              std::chrono::steady_clock::time_point deadline, bool system_service);
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace axent::client
