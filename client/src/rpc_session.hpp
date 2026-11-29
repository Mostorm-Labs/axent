#pragma once

#include "axent/client/client.hpp"
#include "core/runtime/transport/transport.hpp"
#include <condition_variable>
#include <functional>
#include <mutex>
#include <nlohmann/json.hpp>

namespace axent::client::detail {

enum class RpcRoute { HostInfo, DeviceInfo, Devices, Methods, Describe, Call };

struct RpcWake {
    std::mutex mutex;
    std::condition_variable cv;
    bool signalled = false;
    void notify();
};

// The SDK establishes the session. This owner drives independent requests on
// its identified transport using the runtime endpoint's asynchronous primitives.
class RpcSession {
public:
    RpcSession(axtp::ITransport& transport, std::string sid, std::string source,
               std::shared_ptr<RpcWake> wake, std::function<bool()> closed_and_drained,
               std::function<std::size_t()> sends);
    ~RpcSession();
    Result request(RpcRoute route, std::string target, nlohmann::json params,
                   std::chrono::steady_clock::time_point deadline);
    void stop();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace axent::client::detail
