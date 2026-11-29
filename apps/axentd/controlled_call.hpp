#pragma once

#include <chrono>
#include <condition_variable>
#include <mutex>
#include <optional>
#include <thread>
#include <vector>

#include "axent/control/control_contract.hpp"
#include "axent/core/adapter_registration.hpp"
#include "axent/core/control_operation_source.hpp"

namespace axent::daemon {

// One device invocation. All terminal paths distinguish work that was still
// queued from work handed to Host, including timeout while an SDK open blocks.
class ControlledCall final {
public:
    using Clock = std::chrono::steady_clock;
    ControlledCall(control::ControlRequest request, std::optional<AdapterMethod> descriptor,
                   Clock::time_point deadline);
    ControlOperationPtr operation() const { return source_.operation(); }
    bool begin_submission();
    std::optional<ControlResult> wait_for_device(const ControlOperationPtr& inner);
    void finish(ControlResult result);
    void interrupt(bool timeout);

    control::ControlRequest request;
    const std::optional<AdapterMethod> descriptor;
    const Clock::time_point deadline;

private:
    void complete_locked(ControlResult result, bool timeout);
    std::mutex mutex_;
    bool submitted_ = false;
    ControlOperationSource source_;
};

// A single timer for the service bounds queue time even when a device worker
// is blocked in a native open. It never retries or performs device I/O.
class CallDeadlines final {
public:
    CallDeadlines();
    ~CallDeadlines();
    void watch(const std::shared_ptr<ControlledCall>& call);

private:
    void run();
    std::mutex mutex_;
    std::condition_variable changed_;
    std::vector<std::weak_ptr<ControlledCall>> pending_;
    bool stopping_ = false;
    std::thread timer_;
};

ControlResult call_report(ControlResult result, bool submitted, bool timeout = false);
} // namespace axent::daemon
