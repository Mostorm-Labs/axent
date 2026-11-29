#include "axent/client/client.hpp"

#include <atomic>
#include <charconv>
#include <deque>
#include <mutex>
#include <stdexcept>
#include <string_view>
#include <utility>

#include <ixwebsocket/IXNetSystem.h>
#include <ixwebsocket/IXUrlParser.h>
#include <ixwebsocket/IXWebSocket.h>

#include "axent/control/control_contract.hpp"
#include "sdk/axtp_client.hpp"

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
    explicit OutboundSocket(const std::string& url)
    {
        socket_.setUrl(url);
        socket_.disableAutomaticReconnection();
        socket_.disablePerMessageDeflate();
        socket_.setOnMessageCallback([this](const ix::WebSocketMessagePtr& message) {
            if (message->type == ix::WebSocketMessageType::Error) {
                http_status_.store(message->errorInfo.http_status);
                closed_.store(true);
            } else if (message->type == ix::WebSocketMessageType::Close) {
                closed_.store(true);
            } else if (message->type == ix::WebSocketMessageType::Message && !closed()) {
                std::lock_guard<std::mutex> lock(mutex_);
                constexpr std::size_t max_bytes = 1024 * 1024;
                if (message->binary || incoming_.size() >= 256 ||
                    message->str.size() > max_bytes - queued_bytes_) {
                    closed_.store(true);
                    socket_.close(1008, "unexpected or excessive AXTP messages");
                    return;
                }
                incoming_.push_back(message->str);
                queued_bytes_ += message->str.size();
            }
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

Result remote_error(Error status)
{
    if (unauthorized(status))
        return failure(Failure::Forbidden, "forbidden", "permission denied", "completed");
    std::string code;
    switch (status) {
        case Error::NotFound: code = "not_found"; break;
        case Error::Busy: code = "busy"; break;
        case Error::Unavailable: code = "unavailable"; break;
        case Error::NotSupported: code = "not_supported"; break;
        case Error::Timeout: code = "timeout"; break;
        default: code = "axtp_" + std::to_string(static_cast<unsigned>(status)); break;
    }
    return failure(Failure::Remote, code, "device.getInfo returned " + code, "completed",
                   status == Error::Busy || status == Error::Unavailable);
}

} // namespace

struct Client::Impl {
    axtp::sdk::AxtpClient runtime;
    OutboundSocket* socket = nullptr; // Owned by runtime after attachTransport.
    std::string source_endpoint;
};

Client::Client() = default;
Client::~Client() = default;

void Client::close()
{
    impl_.reset();
}

Result Client::connect(const std::string& url, const std::string& source_endpoint, Milliseconds timeout)
{
    close();
    if (!supported_url(url) || source_endpoint.empty() || timeout.count() <= 0) {
        return failure(Failure::InvalidArgument, "invalid_argument",
                       "connect requires a ws:// URL, source endpoint and positive timeout");
    }
    auto session = std::make_unique<Impl>();
    auto socket = std::make_unique<OutboundSocket>(url);
    session->socket = socket.get();
    session->source_endpoint = source_endpoint;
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
        const auto http = session->socket->http_status();
        if (http == 401 || http == 403 || unauthorized(ready.statusCode)) {
            return failure(Failure::Forbidden, "forbidden", "connection authorization failed");
        }
        return failure(Failure::Connection, "connection_failed", "AXTP handshake failed during " + ready.stage,
                       "not_sent", true);
    }
    impl_ = std::move(session);
    return {};
}

Result Client::device_info(const std::string& target_endpoint, Milliseconds timeout)
{
    if (target_endpoint.empty() || timeout.count() <= 0) {
        return failure(Failure::InvalidArgument, "invalid_argument", "expected an endpoint and positive timeout");
    }
    if (!impl_ || impl_->socket->closed()) {
        return failure(Failure::Connection, "not_connected", "AXTP connection is closed", "not_sent", true);
    }
    axtp::RpcPayload request;
    request.methodOrEventId = static_cast<std::uint32_t>(axtp::MethodId::DeviceGetInfo);
    request.encoding = axtp::RpcEncoding::Json;
    request.bodyEncoding = axtp::bodyEncodingForRpcEncoding(request.encoding);
    request.meta.sourceProtocol = axtp::SourceProtocol::JsonRpc;
    request.meta.jsonMethodOrEventName = "device.getInfo";
    request.meta.endpoint.src = impl_->source_endpoint;
    request.meta.endpoint.dst = target_endpoint;
    request.body = {'{', '}'};
    axtp::sdk::CallOptions options;
    options.timeout = timeout;
    options.cancelled = [&] { return impl_->socket->closed_and_drained(); };
    const auto previous_sends = impl_->socket->sends();
    const auto response = impl_->runtime.callRaw(std::move(request), std::move(options));
    if (previous_sends == impl_->socket->sends()) {
        return failure(Failure::Connection, "not_sent", "device request was not sent", "not_sent", true);
    }
    // The runtime synthesizes an empty-body error on cancellation or timeout.
    // Wire errors carry the AXTP status object and must remain distinguishable.
    if ((response.statusCode == Error::Success || !response.body.empty()) &&
        response.meta.jsonSid == impl_->runtime.sessionSid() &&
        response.meta.endpoint.src == target_endpoint && response.meta.endpoint.dst == impl_->source_endpoint) {
        if (response.statusCode != Error::Success) return remote_error(response.statusCode);
        const auto body = nlohmann::json::parse(response.body.begin(), response.body.end(), nullptr, false);
        if (!body.is_discarded() &&
            control::validate_payload("device.getInfo", control::PayloadRole::Response, body)) {
            Result result;
            result.result_json.assign(response.body.begin(), response.body.end());
            return result;
        }
        return failure(Failure::Remote, "invalid_response", "invalid device.getInfo result", "completed");
    }
    return failure(Failure::Unknown,
                   response.statusCode == Error::RpcResponseTimeout ? "timeout" : "unconfirmed_response",
                   "no confirmed reply from the requested endpoint", "unknown");
}

} // namespace axent::client
