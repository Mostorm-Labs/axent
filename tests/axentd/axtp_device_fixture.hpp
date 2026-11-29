#pragma once

#include "axent/core/types.hpp"
#include "core/protocol/wire/inbound_processor.hpp"
#include "core/protocol/wire/outbound_processor.hpp"
#include "core/protocol/wire/websocket_json_rpc/outbound/json_rpc_encoder.hpp"
#include "core/runtime/testing/mock_transport.hpp"

#include <atomic>
#include <chrono>
#include <future>

namespace axent_test::axtp_device {
using namespace std::chrono_literals;

struct Counters {
    std::atomic<unsigned> opens{0}, closes{0}, identifies{0}, reads{0};
    std::atomic<std::uint32_t> last_method_id{0};
    std::atomic<bool> hold_reply{false}, waiting_for_reply{false}, reject_info{false};
    std::promise<void> release_reply;
};

// Run the real adapter, SDK handshake and RPC codec, substituting only the
// physical carrier. A blocked open is gated explicitly, never simulated by
// delaying an already-connected business call.
class DeviceTransport final : public axtp::MockTransport, private axtp::IPayloadSink, private axtp::IByteWriter {
public:
    DeviceTransport(Counters& counts, std::string serial, std::shared_future<void> allow_open)
        : counts_(counts), serial_(std::move(serial)), allow_open_(std::move(allow_open)) {}

    void open() override
    {
        ++counts_.opens;
        if (allow_open_.valid()) allow_open_.wait_for(3s);
        MockTransport::open();
    }
    void close() override
    {
        if (isOpen()) ++counts_.closes;
        MockTransport::close();
    }
    void sendBytes(const axtp::Byte* data, std::size_t size) override
    {
        axtp::InboundProcessor inbound(*this);
        inbound.onBytes(data, size);
    }

private:
    void writeBytes(const axtp::Byte* data, std::size_t size) override
    {
        injectIncoming(axtp::Bytes(data, data + size));
    }
    void onControl(axtp::ControlPayload control) override
    {
        if (control.opcode == axtp::ControlOpcode::Open) {
            axtp::OutboundProcessor peer(*this);
            axtp::ControlPayload accept;
            accept.opcode = axtp::ControlOpcode::Accept;
            accept.controlId = control.controlId;
            accept.statusCode = axtp::ErrorCode::Success;
            peer.sendControl(accept);
            peer.sendRpc(axtp::JsonRpcEncoder::makeHello());
        }
    }
    void onRpc(axtp::RpcPayload rpc) override
    {
        axtp::OutboundProcessor peer(*this);
        if (rpc.op == axtp::RpcOp::Identify) {
            ++counts_.identifies;
            peer.sendRpc(axtp::JsonRpcEncoder::makeIdentified(serial_));
        } else if (rpc.op == axtp::RpcOp::Request) {
            ++counts_.reads;
            counts_.last_method_id = rpc.methodOrEventId;
            if (counts_.hold_reply.exchange(false)) {
                counts_.waiting_for_reply = true;
                counts_.release_reply.get_future().wait_for(3s);
            }
            const auto info = nlohmann::json{
                {"identity", {{"deviceId", serial_}}},
                {"product", {{"productType", "unknown"}, {"model", "fixture"}}}}.dump();
            rpc.op = axtp::RpcOp::RequestResponse;
            rpc.statusCode = counts_.reject_info ? axtp::ErrorCode::RpcMethodNotSupported
                                                 : axtp::ErrorCode::Success;
            rpc.body.assign(info.begin(), info.end());
            peer.sendRpc(std::move(rpc));
        }
    }
    void onStream(axtp::StreamPayload) override {}
    Counters& counts_;
    std::string serial_;
    std::shared_future<void> allow_open_;
};

inline axent::DeviceSnapshot snapshot(const std::string& serial)
{
    axent::DeviceSnapshot d;
    d.id = "hid:0581:2582:" + serial;
    d.adapter = "axtp";
    d.endpoint_id = "endpoint/" + serial;
    d.identity.serial_number = serial;
    d.connection.online = true;
    d.connection.transport = "hid";
    return d;
}

} // namespace axent_test::axtp_device
