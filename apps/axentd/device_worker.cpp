#include "device_worker.hpp"
#include "method_contract.hpp"

#include <algorithm>

namespace axent::daemon {
using Clock = std::chrono::steady_clock;

void WorkActivity::begin()
{
    std::lock_guard lock(mutex_);
    ++pending_;
}

void WorkActivity::finish(std::size_t count)
{
    std::lock_guard lock(mutex_);
    pending_ -= count;
    last_finished_ = Clock::now();
}

bool WorkActivity::busy(std::chrono::milliseconds grace) const
{
    std::lock_guard lock(mutex_);
    return pending_ != 0 || (last_finished_ && Clock::now() - *last_finished_ < grace);
}

DeviceWorker::DeviceWorker(AxentHost& host, std::chrono::milliseconds lease_idle, WorkActivity& activity)
    : host_(host), lease_idle_(lease_idle), activity_(activity) {}

DeviceWorker::~DeviceWorker()
{
    {
        std::lock_guard lock(mutex_);
        stopping_ = true;
    }
    changed_.notify_one();
    if (worker_.joinable()) worker_.join();
}

bool DeviceWorker::dormant() const
{
    std::lock_guard lock(mutex_);
    return !running_;
}

bool DeviceWorker::Binding::online(const std::vector<DeviceSnapshot>& devices) const
{
    return std::any_of(devices.begin(), devices.end(), [&](const auto& d) {
        return d.id == key.device_id && d.adapter == key.adapter && d.endpoint_id == endpoint &&
               d.binding_generation == generation && d.connection.online;
    });
}

void DeviceWorker::reconcile(const std::vector<DeviceSnapshot>& devices)
{
    std::shared_ptr<ControlledCall> interrupt;
    {
        std::lock_guard lock(mutex_);
        for (auto it = bindings_.begin(); it != bindings_.end();) {
            auto binding = it->second;
            if (binding->online(devices)) {
                ++it;
                continue;
            }
            binding->retired = true;
            if (active_ && active_->binding == binding) interrupt = active_->call;
            retired_.push_back(std::move(binding));
            it = bindings_.erase(it);
        }
    }
    if (interrupt) interrupt->interrupt(false);
    changed_.notify_one();
}

ControlOperationPtr DeviceWorker::submit(std::shared_ptr<ControlledCall> call, const DeviceSnapshot& device,
                                         std::string adapter_hint)
{
    std::lock_guard lock(mutex_);
    if (pending_.size() >= 32) {
        call->finish({ControlStatus::Busy, {}});
        return call->operation();
    }
    if (!running_) {
        if (worker_.joinable()) worker_.join();
        worker_ = std::thread([this] { run(); });
        running_ = true;
    }
    auto& binding = bindings_[{device.adapter, device.id}];
    if (!binding) binding = std::make_shared<Binding>(device);
    auto operation = call->operation();
    pending_.push_back({std::move(call), binding, std::move(adapter_hint)});
    ++binding->queued;
    activity_.begin();
    changed_.notify_one();
    return operation;
}

void DeviceWorker::release(Binding& binding)
{
    if (binding.lease.acquired) {
        host_.release_session(binding.lease.session_id, "control cache retired");
        binding.lease = {};
    }
}

ControlResult DeviceWorker::execute(const Job& job)
{
    auto& call = *job.call;
    auto& binding = *job.binding;
    if (call.descriptor && !valid_method_payload(*call.descriptor, control::PayloadRole::Request, call.request.params))
        return {ControlStatus::InvalidArgument, {}};
    if (binding.retired || call.operation()->ready() || Clock::now() >= call.deadline)
        return {ControlStatus::Unavailable, {}};
    if (!binding.lease.acquired) {
        binding.lease = host_.acquire_control_session("axentd", binding.key.adapter, binding.key.device_id);
        if (!binding.lease.acquired) return {binding.lease.status, {}};
    }
    if (binding.retired || !call.begin_submission()) return {ControlStatus::Unavailable, {}};

    ControlCallOptions options;
    options.deadline = call.deadline;
    auto operation = host_.call_endpoint({call.request.source_endpoint_id, call.request.destination_endpoint_id,
                                          call.request.method, std::move(call.request.params)},
                                         options, binding.lease.session_id, job.adapter_hint);
    auto result = call.wait_for_device(operation);
    if (!result) return {ControlStatus::Unavailable, {}};
    if (result->status == ControlStatus::Accepted ||
        (result->status == ControlStatus::Ok &&
         !(call.descriptor ? valid_method_payload(*call.descriptor, control::PayloadRole::Response, result->body) :
           control::validate_payload(call.request.method, control::PayloadRole::Response, result->body)))) {
        return {ControlStatus::InternalError, {}};
    }
    return std::move(*result);
}

void DeviceWorker::run()
{
    std::unique_lock lock(mutex_);
    for (;;) {
        const auto now = Clock::now();
        auto next_expiry = Clock::time_point::max();
        for (auto it = bindings_.begin(); it != bindings_.end();) {
            auto& binding = *it->second;
            // A queued job still owns this generation even if the last SDK
            // call finished long ago. Expire only cache-owned idle leases.
            if (stopping_ || (binding.queued == 0 && binding.last_used + lease_idle_ <= now)) {
                retired_.push_back(std::move(it->second));
                it = bindings_.erase(it);
            } else {
                if (binding.queued == 0) next_expiry = std::min(next_expiry, binding.last_used + lease_idle_);
                ++it;
            }
        }
        if (!retired_.empty()) {
            std::vector<std::shared_ptr<Binding>> retired;
            retired.swap(retired_);
            lock.unlock();
            for (auto& binding : retired) release(*binding);
            lock.lock();
            continue;
        }
        if (stopping_ || (pending_.empty() && bindings_.empty())) {
            if (!pending_.empty()) activity_.finish(pending_.size());
            running_ = false;
            return;
        }
        if (pending_.empty()) {
            changed_.wait_until(lock, next_expiry);
            continue;
        }
        Job job = std::move(pending_.front());
        pending_.pop_front();
        --job.binding->queued;
        active_ = job;
        lock.unlock();
        ControlResult result{ControlStatus::Unavailable, {}};
        try {
            if (!job.binding->retired && job.binding->online(host_.discover_devices()) && !job.call->operation()->ready())
                result = execute(job);
            if (!job.binding->online(host_.discover_devices())) result = {ControlStatus::Unavailable, {}};
        } catch (...) {
            result = {ControlStatus::InternalError, {}};
        }
        lock.lock();
        if (job.binding->retired) {
            result = {ControlStatus::Unavailable, {}};
        } else if (!job.call->operation()->ready() && Clock::now() < job.call->deadline &&
                   (result.status == ControlStatus::Unavailable || result.status == ControlStatus::NotFound)) {
            job.binding->retired = true;
            retired_.push_back(job.binding);
            bindings_.erase(job.binding->key);
        }
        active_.reset();
        job.binding->last_used = Clock::now();
        job.call->finish(std::move(result));
        activity_.finish();
    }
}

} // namespace axent::daemon
