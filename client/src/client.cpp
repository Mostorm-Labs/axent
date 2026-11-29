#include "axent/client/client.hpp"

#include <algorithm>
#include <atomic>
#include <charconv>
#include <deque>
#include <mutex>
#include <stdexcept>
#include <string_view>
#include <thread>
#include <utility>

#include <ixwebsocket/IXNetSystem.h>
#include <ixwebsocket/IXUrlParser.h>
#include <ixwebsocket/IXUtf8Validator.h>
#include <ixwebsocket/IXWebSocket.h>

#include "axent/control/control_contract.hpp"
#include "sdk/axtp_client.hpp"
#include "rpc_session.hpp"
#include "local_activation.hpp"
#include "local_control_contract.hpp"
#include "start_installed_service.hpp"

namespace axent::client {
namespace {

using Error = axtp::ErrorCode;
using Milliseconds = std::chrono::milliseconds;

Result failure(Failure kind, std::string code, std::string message,
               std::string delivery = "not_sent", bool retryable = false)
{
    return {kind, {}, std::move(code), std::move(delivery), std::move(message), retryable};
}

bool supported_url(const std::string& url)
{
    std::string scheme, host, path, query;
    int port = 0;
    if (url.rfind("ws://", 0) != 0 ||
        !ix::UrlParser::parse(url, scheme, host, path, query, port) || host.empty()) {
        return false;
    }
    // IX silently substitutes port 80 for an invalid explicit port. Verify
    // the original authority before giving the selected destination to IX.
    std::string_view authority(url);
    authority.remove_prefix(5);
    authority = authority.substr(0, authority.find_first_of("/?#"));
    if (authority == host) return true;
    if (authority.substr(0, host.size()) != host || authority[host.size()] != ':') return false;
    auto digits = authority.substr(host.size() + 1);
    unsigned parsed = 0;
    auto end = digits.data() + digits.size();
    auto result = std::from_chars(digits.data(), end, parsed);
    return result.ec == std::errc{} && result.ptr == end && parsed > 0 && parsed <= 65535 &&
           static_cast<unsigned>(port) == parsed;
}

class OutboundSocket final : public axtp::ITransport {
public:
    OutboundSocket(const std::string& url, const std::shared_ptr<detail::RpcWake>& wake)
    {
        socket_.setUrl(url);
        socket_.disableAutomaticReconnection();
        socket_.disablePerMessageDeflate();
        socket_.setOnMessageCallback([this, wake](const ix::WebSocketMessagePtr& message) {
            if (message->type == ix::WebSocketMessageType::Error) {
                // The pinned IX handshake emits this prefix only when the
                // TCP connect syscall failed, before the HTTP exchange.
                dial_failed_.store(message->errorInfo.http_status == 0 &&
                    message->errorInfo.reason.rfind("Unable to connect to ", 0) == 0);
                http_status_.store(message->errorInfo.http_status);
                closed_.store(true);
            } else if (message->type == ix::WebSocketMessageType::Close) {
                idle_shutdown_.store(message->closeInfo.code == 1013 &&
                                     message->closeInfo.reason == "axentd idle shutdown");
                closed_.store(true);
            } else if (message->type == ix::WebSocketMessageType::Message && !closed()) {
                std::lock_guard<std::mutex> lock(mutex_);
                constexpr std::size_t max_bytes = 1024 * 1024;
                if (message->binary || incoming_.size() >= 256 ||
                    message->str.size() > max_bytes - queued_bytes_) {
                    closed_.store(true);
                    socket_.close(1008, "unexpected or excessive AXTP messages");
                    wake->notify();
                    return;
                }
                incoming_.push_back(message->str);
                queued_bytes_ += message->str.size();
            }
            wake->notify();
        });
    }

    ~OutboundSocket() override { close(); }
    void bind(axtp::IByteSink& sink) override { sink_ = &sink; }

    void open() override
    {
        net_initialized_ = ix::initNetSystem();
        if (net_initialized_) socket_.start();
        else closed_.store(true);
    }

    void close() override
    {
        closed_.store(true);
        if (net_initialized_) {
            socket_.stop();
            ix::uninitNetSystem();
            net_initialized_ = false;
        }
    }

    bool dial_failed() const { return dial_failed_.load(); }
    bool idle_shutdown() const { return idle_shutdown_.load(); }
    bool closed() const { return closed_.load(); }
    // IX delivers text and Close in order on its worker. A response may have
    // entered the queue between the SDK's last poll and its cancellation check.
    bool closed_and_drained() const
    {
        if (!closed()) return false;
        std::lock_guard<std::mutex> lock(mutex_);
        return incoming_.empty();
    }
    int http_status() const { return http_status_.load(); }
    std::size_t sends() const { return sends_; }

    void poll() override
    {
        std::deque<std::string> incoming;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            incoming.swap(incoming_);
            queued_bytes_ = 0;
        }
        for (const auto& message : incoming) {
            sink_->onBytes(reinterpret_cast<const axtp::Byte*>(message.data()), message.size());
        }
    }

    void sendBytes(const axtp::Byte* bytes, std::size_t size) override
    {
        if (closed()) throw std::runtime_error("WebSocket closed");
        ++sends_;
        if (!socket_.sendText(std::string(reinterpret_cast<const char*>(bytes), size)).success) {
            closed_.store(true);
            throw std::runtime_error("WebSocket send failed");
        }
    }

    axtp::TransportProfile profile() const override
    {
        axtp::TransportProfile profile;
        profile.kind = axtp::TransportKind::WebSocket;
        profile.wireMode = axtp::AxtpWireMode::WebSocketJsonRpc;
        profile.defaultRpcEncoding = axtp::RpcEncoding::Json;
        profile.messageOriented = true;
        profile.supportsTextMessage = true;
        profile.supportsBinaryMessage = false;
        return profile;
    }

private:
    ix::WebSocket socket_;
    axtp::IByteSink* sink_ = nullptr;
    std::atomic<bool> closed_{false};
    std::atomic<bool> dial_failed_{false};
    std::atomic<bool> idle_shutdown_{false};
    std::atomic<int> http_status_{0};
    bool net_initialized_ = false;
    std::size_t sends_ = 0;
    mutable std::mutex mutex_;
    std::deque<std::string> incoming_;
    std::size_t queued_bytes_ = 0;
};

bool unauthorized(Error code)
{
    return code == Error::PermissionDenied || code == Error::SecAuthRequired ||
           code == Error::SecAuthFailed;
}

bool valid_name(const std::string& name)
{
    return !name.empty() && ix::validateUtf8(name);
}

bool valid_timeout(Milliseconds timeout)
{
    using Clock = std::chrono::steady_clock;
    return timeout.count() > 0 &&
           timeout < std::chrono::duration_cast<Milliseconds>(Clock::time_point::max() - Clock::now());
}

Result disconnected()
{
    return failure(Failure::Connection, "not_connected", "AXTP connection is closed", "not_sent", true);
}

} // namespace

struct Client::Impl {
    axtp::sdk::AxtpClient runtime;
    OutboundSocket* socket = nullptr; // Owned by runtime after attachTransport.
    std::unique_ptr<detail::RpcSession> rpc;

    ~Impl() {
        // Stop the only poller and join IX while its bound runtime sink is
        // still alive, including after a rejected local-host identity check.
        if (rpc) rpc->stop();
        runtime.close();
    }
};

Client::Client() = default;
Client::~Client() { close(); }

void Client::close()
{
    std::lock_guard<std::mutex> lock(lifecycle_);
    close_locked();
}

void Client::close_locked()
{
    if (auto session = std::atomic_exchange(&impl_, std::shared_ptr<Impl>{})) {
        session->rpc->stop();
        session->runtime.close();
    }
}

Result Client::connect(const std::string& url, const std::string& source_endpoint, Milliseconds timeout)
{
    std::lock_guard<std::mutex> lock(lifecycle_);
    close_locked();
    bool dial_failed = false;
    std::shared_ptr<Impl> session;
    auto result = connect_session(url, source_endpoint, timeout, dial_failed, session);
    if (result.ok()) {
        std::atomic_store(&impl_, std::move(session));
    }
    return result;
}

Result Client::connect_session(const std::string& url, const std::string& source_endpoint, Milliseconds timeout,
                               bool& dial_failed, std::shared_ptr<Impl>& connected)
{
    if (!supported_url(url) || !valid_name(source_endpoint) || !valid_timeout(timeout)) {
        return failure(Failure::InvalidArgument, "invalid_argument",
                       "connect requires a ws:// URL, source endpoint and positive timeout");
    }
    auto session = std::make_shared<Impl>();
    auto wake = std::make_shared<detail::RpcWake>();
    auto socket = std::make_unique<OutboundSocket>(url, wake);
    session->socket = socket.get();
    try {
        session->runtime.attachTransport(std::move(socket));
    } catch (const std::exception&) {
        return failure(Failure::Connection, "connection_failed", "could not start WebSocket transport");
    }
    axtp::sdk::AppReadyOptions options;
    options.timeout = timeout;
    options.cancelled = [&] { return session->socket->closed_and_drained(); };
    const auto ready = session->runtime.ensureAppReady(std::move(options));
    if (!ready.ok) {
        dial_failed = session->socket->dial_failed();
        if (session->socket->idle_shutdown()) {
            return failure(Failure::Connection, "idle_shutdown", "axentd is stopping after idle", "not_sent", true);
        }
        const auto http = session->socket->http_status();
        if (http == 401 || http == 403 || unauthorized(ready.statusCode)) {
            return failure(Failure::Forbidden, "forbidden", "connection authorization failed");
        }
        return failure(Failure::Connection, "connection_failed", "AXTP handshake failed during " + ready.stage,
                       "not_sent", true);
    }
    try {
        // ensureAppReady consumed Hello and Identified. The SDK owns the
        // socket's lifetime but will do no more polling or allocating RPC
        // IDs. Its bound sink is replaced once by this session's sole owner.
        auto* wire = session->socket;
        session->rpc = std::make_unique<detail::RpcSession>(
            *wire, ready.sid, source_endpoint, std::move(wake),
            [wire] { return wire->closed_and_drained(); }, [wire] { return wire->sends(); });
    } catch (const std::exception&) {
        return failure(Failure::Connection, "connection_failed", "could not start AXTP request owner");
    }
    connected = std::move(session);
    return {};
}

Result Client::connect_local_host(const std::string& url, const std::string& source_endpoint,
                                  detail::Deadline deadline, bool system_service)
{
    const auto remaining = [&] {
        return std::chrono::duration_cast<Milliseconds>(deadline - std::chrono::steady_clock::now());
    };
    if (remaining().count() <= 0)
        return failure(Failure::Connection, "timeout", "local connection deadline expired");
    bool dial_failed = false;
    std::shared_ptr<Impl> session;
    auto result = connect_session(url, source_endpoint, remaining(), dial_failed, session);
    if (!result.ok()) {
        if (dial_failed)
            return failure(Failure::Connection, "dial_failed", "TCP connection was not established");
        if (result.failure == Failure::Forbidden || result.code == "idle_shutdown") return result;
        return failure(Failure::Connection, "incompatible_host", "listener did not complete the AXTP handshake");
    }
    result = session->rpc->request(detail::RpcRoute::HostInfo, {}, nlohmann::json::object(), deadline);
    const auto host = nlohmann::json::parse(result.result_json, nullptr, false);
    if (result.ok() && host.is_object() &&
        host.contains("service") && host["service"] == "axentd" && host.contains("apiVersion") &&
        host["apiVersion"].is_number_integer() && host["apiVersion"] == local_control::api_version &&
        host.contains("mode") && (host["mode"] == "service" || host["mode"] == "on_demand" ||
                                 host["mode"] == "foreground") &&
        host.contains("instanceId") && host["instanceId"].is_string() &&
        !host["instanceId"].get_ref<const std::string&>().empty()) {
        if (system_service && host["mode"] != "service") {
            return failure(Failure::Remote, "endpoint_in_use", "local endpoint belongs to a non-service axentd");
        }
        std::atomic_store(&impl_, std::move(session));
        return result;
    }
    const bool idle = session->socket->idle_shutdown();
    if (idle) return failure(Failure::Connection, "idle_shutdown", "axentd is stopping after idle", "not_sent", true);
    if (result.failure == Failure::Forbidden)
        return failure(Failure::Forbidden, "forbidden", "axentd host identity query denied");
    return failure(Failure::Connection, "incompatible_host", "local endpoint did not identify as compatible axentd");
}

Result Client::connect_local(const LocalOptions& options, const std::string& source_endpoint, Milliseconds timeout)
{
    using Clock = std::chrono::steady_clock;
    using detail::PortState;
    std::lock_guard<std::mutex> lock(lifecycle_);
    close_locked();
    if (options.port == 0 || !valid_timeout(timeout) || options.idle_timeout.count() <= 0 ||
        !valid_name(source_endpoint) || (!options.daemon_executable.empty() && !options.daemon_executable.is_absolute())) {
        return failure(Failure::InvalidArgument, "invalid_argument", "invalid local connection settings");
    }
    const auto deadline = Clock::now() + timeout;
    const std::string url = "ws://127.0.0.1:" + std::to_string(options.port);
    const auto remaining = [&] { return std::chrono::duration_cast<Milliseconds>(deadline - Clock::now()); };


    // Connecting once on the hot path avoids an empty TCP probe against an
    // already running host. Only pre-HTTP dial failure or the explicit idle
    // handoff may progress to the OS refusal check and startup gate.
    auto try_host = [&] { return connect_local_host(url, source_endpoint, deadline, options.system_service); };
    auto may_check_port = [](const Result& result) {
        return result.code == "dial_failed" || result.code == "idle_shutdown";
    };
    auto existing = try_host();
    if (!may_check_port(existing)) return existing;
    detail::ActivationLock activation;
    bool lock_held = false;
    bool started = false;
    while (remaining().count() > 0) {
        const auto state = detail::probe_loopback(options.port, deadline);
        if (state == PortState::Indeterminate)
            return failure(Failure::Connection, "connection_failed", "could not establish local listener state");
        if (state == PortState::Listening) {
            auto result = try_host();
            if (!may_check_port(result)) return result;
        } else if (!lock_held) {
            if (!activation.acquire(options.port, deadline))
                return failure(Failure::Connection, "activation_busy", "could not acquire local startup lock", "not_sent", true);
            lock_held = true;
            continue; // Probe again under the lock before starting any process.
        } else if (!started && !activation.launch_pending()) {
            if (options.system_service) {
                auto result = detail::start_installed_service(deadline);
                if (!result.ok()) return result;
            } else {
                auto error = activation.start_background_daemon(options);
                if (!error.empty()) return failure(Failure::Connection, "activation_failed", std::move(error));
            }
            started = true;
        }
        std::this_thread::sleep_for(std::min(remaining(), Milliseconds(20)));
    }
    return failure(Failure::Connection, "startup_timeout", "local axentd did not become ready in time", "not_sent", true);
}

Result Client::device_info(const std::string& target, Milliseconds timeout)
{
    if (!valid_name(target) || !valid_timeout(timeout)) {
        return failure(Failure::InvalidArgument, "invalid_argument", "expected an endpoint and positive timeout");
    }
    auto session = std::atomic_load(&impl_);
    if (!session) return disconnected();
    return session->rpc->request(detail::RpcRoute::DeviceInfo, target, nlohmann::json::object(),
                                 std::chrono::steady_clock::now() + timeout);
}

Result Client::devices(Milliseconds timeout)
{
    if (!valid_timeout(timeout)) return failure(Failure::InvalidArgument, "invalid_argument", "invalid timeout");
    auto session = std::atomic_load(&impl_);
    if (!session) return disconnected();
    return session->rpc->request(detail::RpcRoute::Devices, {}, nlohmann::json::object(),
                                 std::chrono::steady_clock::now() + timeout);
}

Result Client::device_info(const std::string& target, Milliseconds timeout,
                           const std::optional<std::string>& adapter)
{
    if (!adapter) return device_info(target, timeout);
    auto result = call(target, "device.getInfo", "{}", timeout, adapter);
    if (result.ok() && !control::validate_payload("device.getInfo", control::PayloadRole::Response,
                                                  nlohmann::json::parse(result.result_json))) {
        return failure(Failure::Remote, "invalid_response", "invalid device.getInfo result", "completed");
    }
    return result;
}

Result Client::methods(const std::string& target, Milliseconds timeout)
{
    return methods(target, timeout, std::nullopt);
}

Result Client::methods(const std::string& target, Milliseconds timeout,
                       const std::optional<std::string>& adapter)
{
    if (adapter && !valid_name(*adapter)) {
        return failure(Failure::InvalidArgument, "invalid_argument", "invalid adapter name");
    }
    if (!valid_name(target) || !valid_timeout(timeout)) {
        return failure(Failure::InvalidArgument, "invalid_argument", "expected a target and positive timeout");
    }
    auto session = std::atomic_load(&impl_);
    if (!session) return disconnected();
    nlohmann::json params{{"target", target}};
    if (adapter) params["adapter"] = *adapter;
    return session->rpc->request(detail::RpcRoute::Methods, {}, std::move(params),
                                 std::chrono::steady_clock::now() + timeout);
}

Result Client::describe(const std::string& method, Milliseconds timeout, const std::string& target)
{
    return describe(method, timeout, target, std::nullopt);
}

Result Client::describe(const std::string& method, Milliseconds timeout, const std::string& target,
                        const std::optional<std::string>& adapter)
{
    if (adapter && !valid_name(*adapter)) {
        return failure(Failure::InvalidArgument, "invalid_argument", "invalid adapter name");
    }
    if (!valid_name(method) || (!target.empty() && !valid_name(target)) || !valid_timeout(timeout)) {
        return failure(Failure::InvalidArgument, "invalid_argument", "expected a method and positive timeout");
    }
    auto session = std::atomic_load(&impl_);
    if (!session) return disconnected();
    nlohmann::json params{{"method", method}};
    if (!target.empty()) params["target"] = target;
    if (adapter) params["adapter"] = *adapter;
    return session->rpc->request(detail::RpcRoute::Describe, {}, std::move(params),
                                 std::chrono::steady_clock::now() + timeout);
}

Result Client::call(const std::string& target, const std::string& method, const std::string& params_json,
                    Milliseconds timeout)
{
    return call(target, method, params_json, timeout, std::nullopt);
}

Result Client::call(const std::string& target, const std::string& method, const std::string& params_json,
                    Milliseconds timeout, const std::optional<std::string>& adapter)
{
    if (adapter && !valid_name(*adapter)) {
        return failure(Failure::InvalidArgument, "invalid_argument", "invalid adapter name");
    }
    if (!valid_name(target) || !valid_name(method) || !valid_timeout(timeout) ||
        timeout.count() > local_control::max_call_timeout_ms) {
        return failure(Failure::InvalidArgument, "invalid_argument", "expected a target, method and valid timeout");
    }
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    auto session = std::atomic_load(&impl_);
    auto params = nlohmann::json::parse(params_json, nullptr, false);
    if (!params.is_object()) {
        return failure(Failure::InvalidArgument, "invalid_argument", "device call parameters must be a JSON object");
    }
    if (!session) return disconnected();
    nlohmann::json wrapper{{"method", method}, {"params", std::move(params)}};
    if (adapter) wrapper["adapter"] = *adapter;
    return session->rpc->request(detail::RpcRoute::Call, target, std::move(wrapper), deadline);
}

} // namespace axent::client
