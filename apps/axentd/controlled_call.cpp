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
    const bool adapter_veto = result.body.is_object() && result.body.contains("retryable") &&
                              result.body.at("retryable") == false;
    const bool retryable = !adapter_veto && delivery == "not_sent" &&
                           (timeout || result.status == ControlStatus::Busy || result.status == ControlStatus::Unavailable);
    const std::string code = timeout ? "timeout" : control_status_name(result.status);
    nlohmann::json error{{"code", code}, {"delivery", delivery}, {"retryable", retryable}};
    if (!timeout && delivery == "not_sent" && result.body.is_object() &&
        result.body.value("code", std::string{}) == "ambiguous_route" && result.body.contains("candidates")) {
        error["code"] = "ambiguous_route";
        error["candidates"] = result.body.at("candidates");
        error["retryable"] = false;
    }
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

std::optional<ControlResult> ControlledCall::wait_for_device(const ControlOperationPtr& inner)
{
    // Either the device result or the caller's retirement wakes the owning
    // device worker. Only that worker can synchronously cancel the provider.
    ControlOperationSource wake;
    auto signal = [wake](const ControlResult&) { wake.complete({ControlStatus::Ok, {}}); };
    ControlOperationSource::observe(inner, signal);
    ControlOperationSource::observe(source_.operation(), signal);
    wake.operation()->wait_for(std::chrono::ceil<std::chrono::milliseconds>(deadline - Clock::now()));
    if (auto result = inner->try_result()) return result;
    interrupt(Clock::now() >= deadline);
    inner->cancel();
    return std::nullopt;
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
}

void ControlledCall::interrupt(bool timeout)
{
    std::lock_guard lock(mutex_);
    if (!source_.operation()->ready()) complete_locked({ControlStatus::Unavailable, {}}, timeout);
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
