#pragma once

#include <chrono>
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

// Single-owner synchronous session. Call methods serially. Only an explicit
// connect() opens a connection; each call submits at most one device request.
class Client {
public:
    Client();
    ~Client();
    Client(const Client&) = delete;
    Client& operator=(const Client&) = delete;

    Result connect(const std::string& url, const std::string& source_endpoint,
                   std::chrono::milliseconds timeout);
    Result device_info(const std::string& target_endpoint, std::chrono::milliseconds timeout);
    void close();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace axent::client
