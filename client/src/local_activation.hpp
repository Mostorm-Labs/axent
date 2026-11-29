#pragma once

#include "axent/client/client.hpp"

namespace axent::client::detail {

using Deadline = std::chrono::steady_clock::time_point;

enum class PortState { Listening, Refused, Indeterminate };
PortState probe_loopback(std::uint16_t port, Deadline deadline);

class ActivationLock {
public:
    ActivationLock();
    ~ActivationLock();
    ActivationLock(const ActivationLock&) = delete;
    ActivationLock& operator=(const ActivationLock&) = delete;
    bool acquire(std::uint16_t port, Deadline deadline);
    bool launch_pending() const;
    std::string start_background_daemon(const LocalOptions& options);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};


} // namespace axent::client::detail
