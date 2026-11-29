#include "controlled_call.hpp"

#include <algorithm>

namespace axent::daemon {

ControlResult call_report(ControlResult result, bool submitted, bool timeout)
{
    if (!timeout && result.status == ControlStatus::Ok) {
        return {ControlStatus::Ok, {{"ok", true}, {"result", std::move(result.body)}}};
    }
    std::string delivery = "not_sent";
    if (submitted) {
        delivery = timeout || result.status == ControlStatus::Unavailable ||
                   result.status == ControlStatus::InternalError ? "unknown" : "completed";
        if (result.body.contains("delivery") && result.body["delivery"].is_string()) {
            const auto& hint = result.body["delivery"].get_ref<const std::string&>();
            if (hint == "unknown" || hint == "completed" || hint == "not_sent") delivery = hint;
        }
    }
    const bool retryable = delivery == "not_sent" && (timeout || result.status == ControlStatus::Busy ||
                                                       result.status == ControlStatus::Unavailable);
    const std::string code = timeout ? "timeout" : control_status_name(result.status);
    nlohmann::json error{{"code", code}, {"delivery", delivery}, {"retryable", retryable}};
    if (result.status == ControlStatus::NotSupported) error["protocolCode"] = control::ControlStatus::not_supported().code;
    return {ControlStatus::Ok, {{"ok", false}, {"error", std::move(error)}}};
}

ControlledCall::ControlledCall(control::ControlRequest r, std::optional<AdapterMethod> desc, Clock::time_point end)
    : request(std::move(r)), descriptor(std::move(desc)), deadline(end)
{
}

bool ControlledCall::begin_submission()
{
    std::lock_guard lock(mutex_);
    if (source_.operation()->ready() || Clock::now() >= deadline) return false;
    submitted_ = true;
    return true;
}

void ControlledCall::attach(ControlOperationPtr inner)
{
    bool retired;
    {
        std::lock_guard lock(mutex_);
        inner_ = inner;
        retired = source_.operation()->ready();
    }
    source_.set_cancel_handler([inner] { inner->cancel(); });
    if (retired) inner->cancel();
}

void ControlledCall::complete_locked(ControlResult result, bool timeout)
{
    if (descriptor) {
        result = call_report(std::move(result), submitted_, timeout);
    }
    source_.complete(std::move(result));
}

void ControlledCall::finish(ControlResult result)
{
    std::lock_guard lock(mutex_);
    if (!source_.operation()->ready()) {
        const bool timeout = Clock::now() >= deadline;
        if (timeout) result = {ControlStatus::Unavailable, {}};
        complete_locked(std::move(result), timeout);
    }
    inner_.reset();
}

void ControlledCall::interrupt(bool timeout)
{
    ControlOperationPtr inner;
    {
        std::lock_guard lock(mutex_);
        if (source_.operation()->ready()) return;
        complete_locked({ControlStatus::Unavailable, {}}, timeout);
        inner = inner_;
    }
    // Interrupting a native provider can block. The device worker has the
    // same absolute deadline and owns timeout cancellation of that provider.
    if (inner && !timeout) inner->cancel();
}

CallDeadlines::CallDeadlines() : timer_([this] { run(); }) {}

CallDeadlines::~CallDeadlines()
{
    {
        std::lock_guard lock(mutex_);
        stopping_ = true;
    }
    changed_.notify_one();
    timer_.join();
}

void CallDeadlines::watch(const std::shared_ptr<ControlledCall>& call)
{
    std::lock_guard lock(mutex_);
    pending_.push_back(call);
    changed_.notify_one();
}

void CallDeadlines::run()
{
    std::unique_lock lock(mutex_);
    while (!stopping_) {
        const auto now = ControlledCall::Clock::now();
        auto earliest = ControlledCall::Clock::time_point::max();
        std::vector<std::shared_ptr<ControlledCall>> expired;
        pending_.erase(std::remove_if(pending_.begin(), pending_.end(), [&](const auto& weak) {
            auto call = weak.lock();
            if (!call || call->operation()->ready()) return true;
            if (call->deadline <= now) {
                expired.push_back(std::move(call));
                return true;
            }
            earliest = std::min(earliest, call->deadline);
            return false;
        }), pending_.end());
        if (!expired.empty()) {
            lock.unlock();
            for (auto& call : expired) call->interrupt(true);
            lock.lock();
        } else if (pending_.empty()) {
            changed_.wait(lock);
        } else {
            changed_.wait_until(lock, earliest);
        }
    }
}

} // namespace axent::daemon
