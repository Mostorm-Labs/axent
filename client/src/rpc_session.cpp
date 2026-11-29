#include "rpc_session.hpp"

#include "axent/control/control_contract.hpp"
#include "core/runtime/endpoint/axtp_endpoint.hpp"
#include "local_control_contract.hpp"

#include <algorithm>
#include <atomic>
#include <deque>
#include <future>
#include <map>
#include <set>
#include <stdexcept>
#include <thread>

namespace axent::client::detail {
namespace {
using Clock = std::chrono::steady_clock;
using Json = nlohmann::json;
using Error = axtp::ErrorCode;
constexpr std::size_t max_in_flight = 8;
constexpr std::size_t max_waiting = 64;

Result error(Failure failure, std::string code, std::string message, std::string delivery,
             bool retryable = false) {
    return {failure, {}, std::move(code), std::move(delivery), std::move(message), retryable};
}
Result not_connected() {
    return error(Failure::Connection, "not_connected", "AXTP connection is closed", "not_sent", true);
}
Result queue_timeout() {
    return error(Failure::Remote, "timeout", "request expired before submission", "not_sent", true);
}
Result unknown(std::string code, std::string message) {
    return error(Failure::Unknown, std::move(code), std::move(message), "unknown");
}

struct WireMethod {
    std::uint32_t id;
    const char* name;
};
WireMethod wire_method(RpcRoute route) {
    using namespace local_control;
    switch (route) {
    case RpcRoute::DeviceInfo:
        return {static_cast<std::uint32_t>(axtp::MethodId::DeviceGetInfo), "device.getInfo"};
    case RpcRoute::HostInfo:
        return {host_info_method_id, host_info_method};
    case RpcRoute::Devices:
        return {list_devices_method_id, list_devices_method};
    case RpcRoute::Methods:
        return {list_methods_method_id, list_methods_method};
    case RpcRoute::Describe:
        return {describe_method_id, describe_method};
    case RpcRoute::Call:
        return {call_method_id, call_method};
    }
    throw std::logic_error("invalid client route");
}

Result remote_error(Error status, RpcRoute route) {
    if (status == Error::PermissionDenied || status == Error::SecAuthFailed ||
        status == Error::SecAuthRequired)
        return error(Failure::Forbidden, "forbidden", "permission denied", "completed");
    if (status == Error::InvalidArgument && route != RpcRoute::DeviceInfo)
        return error(Failure::InvalidArgument, "invalid_argument", "host rejected arguments", "completed");
    std::string code;
    switch (status) {
    case Error::NotFound:
        code = "not_found";
        break;
    case Error::Busy:
        code = "busy";
        break;
    case Error::Unavailable:
        code = "unavailable";
        break;
    case Error::NotSupported:
        code = "not_supported";
        break;
    case Error::Timeout:
        code = "timeout";
        break;
    default:
        code = "axtp_" + std::to_string(static_cast<unsigned>(status));
        break;
    }
    return error(Failure::Remote, code, "AXTP returned " + code, "completed",
                 status == Error::Busy || status == Error::Unavailable);
}

Result unwrap(const Json& body) {
    if (body.is_object() && body.contains("ok") && body["ok"].is_boolean()) {
        if (body["ok"] == true && !body.contains("error") && body.contains("result") &&
            body["result"].is_object()) {
            Result result;
            result.result_json = body["result"].dump();
            return result;
        }
        if (body["ok"] == false && !body.contains("result") && body.contains("error") &&
            body["error"].is_object()) {
            const auto& e = body["error"];
            if (e.contains("code") && e["code"].is_string() &&
                !e["code"].get_ref<const std::string&>().empty() && e.contains("delivery") &&
                e["delivery"].is_string() && e.contains("retryable") && e["retryable"].is_boolean() &&
                (!e.contains("message") || e["message"].is_string())) {
                const auto code = e["code"].get<std::string>();
                const auto delivery = e["delivery"].get<std::string>();
                const auto message = e.value("message", code);
                if (delivery == "unknown" || delivery == "completed" || delivery == "not_sent") {
                    Failure kind = Failure::Remote;
                    if (delivery == "unknown")
                        kind = Failure::Unknown;
                    else if (code == "forbidden")
                        kind = Failure::Forbidden;
                    else if (code == "invalid_argument")
                        kind = Failure::InvalidArgument;
                    auto result = error(kind, code, message, delivery,
                                        delivery != "unknown" && e["retryable"].get<bool>());
                    if (code == "ambiguous_route") {
                        const auto candidates = e.find("candidates");
                        if (delivery != "not_sent" || result.retryable || candidates == e.end() ||
                            !candidates->is_array() || candidates->empty()) {
                            return unknown("invalid_response", "invalid ambiguous route outcome");
                        }
                        std::set<std::string> names;
                        for (const auto& name : *candidates) {
                            if (!name.is_string() || name.get_ref<const std::string&>().empty() ||
                                !names.insert(name.get_ref<const std::string&>()).second) {
                                return unknown("invalid_response", "invalid candidate adapter name");
                            }
                        }
                        result.result_json = Json{{"candidates", *candidates}}.dump();
                    }
                    if (e.contains("protocolCode")) {
                        const auto& raw = e["protocolCode"];
                        if (!raw.is_number_integer() || raw < 0 || raw > UINT16_MAX)
                            return unknown("invalid_response",
                                           "invalid protocol status in device operation outcome");
                        result.protocol_code = raw.get<std::uint16_t>();
                    }
                    return result;
                }
            }
        }
    }
    return unknown("invalid_response", "host returned an invalid device operation outcome");
}

struct Work {
    RpcRoute route;
    std::string target;
    Json params;
    Clock::time_point deadline;
    std::promise<Result> result;
};
using Task = std::shared_ptr<Work>;

Result decode(const Work& work, const axtp::RpcPayload& reply, const std::string& sid,
              const std::string& source) {
    const auto& metadata = reply.meta.endpoint;
    const bool matches = work.target.empty() ? !metadata.src && !metadata.dst
                                             : metadata.src == work.target && metadata.dst == source;
    if (!matches || reply.meta.jsonSid != sid) {
        return unknown("unconfirmed_response", "response session or endpoint did not match request");
    }
    if (reply.statusCode != Error::Success) {
        auto result = remote_error(reply.statusCode, work.route);
        result.protocol_code = static_cast<std::uint16_t>(reply.statusCode);
        return result;
    }
    auto body = Json::parse(reply.body.begin(), reply.body.end(), nullptr, false);
    if (work.route == RpcRoute::Call)
        return unwrap(body);
    bool valid = body.is_object();
    if (valid && work.route == RpcRoute::DeviceInfo)
        valid = control::validate_payload("device.getInfo", control::PayloadRole::Response, body);
    if (valid && work.route == RpcRoute::Devices)
        valid = body.contains("devices") && body["devices"].is_array();
    if (valid && work.route == RpcRoute::Methods)
        valid = body.contains("methods") && body["methods"].is_array() && body.contains("target") &&
                body["target"] == work.params["target"];
    if (valid && work.route == RpcRoute::Describe)
        valid = body.contains("name") && body["name"] == work.params["method"];
    if (valid && (work.route == RpcRoute::Methods || work.route == RpcRoute::Describe) &&
        work.params.contains("adapter"))
        valid = body.contains("adapter") && body["adapter"] == work.params.at("adapter");
    if (!valid)
        return error(Failure::Remote, "invalid_response", "response does not match the method result",
                     "completed");
    Result result;
    result.result_json.assign(reply.body.begin(), reply.body.end());
    return result;
}
} // namespace

void RpcWake::notify() {
    std::lock_guard<std::mutex> lock(mutex);
    signalled = true;
    cv.notify_one();
}

struct RpcSession::Impl {
    Impl(axtp::ITransport& transport, std::string negotiated_sid, std::string source_endpoint,
         std::shared_ptr<RpcWake> signal, std::function<bool()> closed_fn,
         std::function<std::size_t()> send_count)
        : sid(std::move(negotiated_sid)), source(std::move(source_endpoint)), wake(std::move(signal)),
          closed(std::move(closed_fn)), sends(std::move(send_count)), wire(transport), endpoint(broker) {
        endpoint.attachTransport(transport);
        worker = std::thread([this] { run(); });
    }

    void stop() {
        stopping.store(true);
        wake->notify();
        if (worker.joinable())
            worker.join();
    }

    Result request(RpcRoute route, std::string target, Json params, Clock::time_point deadline) {
        auto task = std::make_shared<Work>(Work{route, std::move(target), std::move(params), deadline, {}});
        auto result = task->result.get_future();
        {
            std::lock_guard<std::mutex> lock(wake->mutex);
            if (stopping)
                return not_connected();
            if (Clock::now() >= deadline)
                return queue_timeout();
            if (waiting.size() >= max_waiting)
                return error(Failure::Remote, "busy", "client request queue is full", "not_sent", true);
            waiting.push_back(std::move(task));
            wake->signalled = true;
            wake->cv.notify_one();
        }
        return result.get();
    }

    void send(Task task) {
        if (stopping || closed()) {
            task->result.set_value(not_connected());
            return;
        }
        const auto now = Clock::now();
        if (now >= task->deadline) {
            task->result.set_value(queue_timeout());
            return;
        }
        if (next_id > UINT32_MAX) {
            task->result.set_value(
                error(Failure::Connection, "ids_exhausted", "open a new session for fresh IDs", "not_sent"));
            return;
        }
        const auto id = static_cast<std::uint32_t>(next_id++);
        const auto before = sends();
        try {
            if (task->route == RpcRoute::Call) {
                const auto ms = std::chrono::ceil<std::chrono::milliseconds>(task->deadline - now).count();
                task->params["timeoutMs"] = std::min<std::int64_t>(ms, local_control::max_call_timeout_ms);
            }
            const auto method = wire_method(task->route);
            axtp::RpcPayload payload;
            payload.op = axtp::RpcOp::Request;
            payload.encoding = axtp::RpcEncoding::Json;
            payload.bodyEncoding = axtp::bodyEncodingForRpcEncoding(payload.encoding);
            payload.requestId = payload.meta.requestId = id;
            payload.methodOrEventId = method.id;
            payload.meta.sourceProtocol = axtp::SourceProtocol::JsonRpc;
            payload.meta.jsonSid = sid;
            payload.meta.jsonMethodOrEventName = method.name;
            if (!task->target.empty()) {
                payload.meta.endpoint.src = source;
                payload.meta.endpoint.dst = task->target;
            }
            const auto params = task->params.dump();
            payload.body.assign(params.begin(), params.end());
            if (Clock::now() >= task->deadline) {
                task->result.set_value(queue_timeout());
                return;
            }
            if (!endpoint.sendRpcRequest(std::move(payload)) || sends() == before)
                throw std::runtime_error("request not written");
            in_flight.emplace(id, task);
        } catch (...) {
            endpoint.abandonRpcResponse(id);
            task->result.set_value(sends() != before
                                       ? unknown("unconfirmed_response", "send did not complete")
                                       : not_connected());
        }
    }

    void run() {
        // Only this thread enters the runtime after attachTransport. The
        // socket thread merely queues messages and signals this same owner.
        try {
            while (!stopping) {
                {
                    std::unique_lock<std::mutex> lock(wake->mutex);
                    auto due = Clock::time_point::max();
                    for (const auto& pair : in_flight)
                        due = std::min(due, pair.second->deadline);
                    for (const auto& task : waiting)
                        due = std::min(due, task->deadline);
                    const auto ready = [&] {
                        return stopping || wake->signalled ||
                               (!waiting.empty() && in_flight.size() < max_in_flight);
                    };
                    if (due == Clock::time_point::max())
                        wake->cv.wait(lock, ready);
                    else
                        wake->cv.wait_until(lock, due, ready);
                    wake->signalled = false;
                    if (stopping)
                        break;
                    const auto now = Clock::now();
                    for (auto i = waiting.begin(); i != waiting.end();) {
                        if ((*i)->deadline <= now) {
                            (*i)->result.set_value(queue_timeout());
                            i = waiting.erase(i);
                        } else
                            ++i;
                    }
                }
                endpoint.poll();
                for (auto i = in_flight.begin(); i != in_flight.end();) {
                    auto& task = *i->second;
                    if (Clock::now() >= task.deadline) {
                        endpoint.abandonRpcResponse(i->first);
                        task.result.set_value(unknown("timeout", "no confirmed reply before the deadline"));
                    } else if (auto reply = endpoint.tryTakeRpcResponse(i->first)) {
                        task.result.set_value(decode(task, *reply, sid, source));
                    } else {
                        ++i;
                        continue;
                    }
                    i = in_flight.erase(i);
                }
                if (closed() || stopping)
                    break;
                const auto available = max_in_flight - in_flight.size();
                for (std::size_t slot = 0; slot < available; ++slot) {
                    Task task;
                    {
                        std::lock_guard<std::mutex> lock(wake->mutex);
                        if (waiting.empty() || stopping)
                            break;
                        task = std::move(waiting.front());
                        waiting.pop_front();
                    }
                    send(std::move(task));
                }
            }
        } catch (const std::exception&) {
            // The transport or a runtime callback failed. Sent work remains
            // uncertain; nobody may resend it on behalf of the caller.
        }
        {
            std::lock_guard<std::mutex> lock(wake->mutex);
            stopping.store(true);
            for (auto& pair : in_flight)
                pair.second->result.set_value(unknown("unconfirmed_response", "connection lost after submission"));
            in_flight.clear();
            for (auto& task : waiting)
                task->result.set_value(not_connected());
            waiting.clear();
        }
        // Release the peer's session even when a local protocol error ends
        // the worker and its Client stays alive. IX can call notify on close.
        wire.close();
    }

    const std::string sid, source;
    std::shared_ptr<RpcWake> wake;
    std::function<bool()> closed;
    std::function<std::size_t()> sends;
    axtp::ITransport& wire;
    axtp::BasicBroker<> broker;
    axtp::AxtpEndpoint<> endpoint;
    std::thread worker;
    std::deque<Task> waiting;
    std::map<std::uint32_t, Task> in_flight;
    std::uint64_t next_id = 1;
    std::atomic<bool> stopping{false};
};

RpcSession::RpcSession(axtp::ITransport& transport, std::string sid, std::string source,
                       std::shared_ptr<RpcWake> wake, std::function<bool()> closed,
                       std::function<std::size_t()> sends)
    : impl_(std::make_unique<Impl>(transport, std::move(sid), std::move(source), std::move(wake),
                                   std::move(closed), std::move(sends))) {}
RpcSession::~RpcSession() { stop(); }
void RpcSession::stop() { impl_->stop(); }
Result RpcSession::request(RpcRoute route, std::string target, Json params, Clock::time_point deadline) {
    return impl_->request(route, std::move(target), std::move(params), deadline);
}

} // namespace axent::client::detail
