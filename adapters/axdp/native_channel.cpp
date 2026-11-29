#include "native_channel.hpp"
#include "sdk_codec.hpp"
#include "exchange.hpp"
#include "axent/core/control_operation_source.hpp"
#include <algorithm>
#include <condition_variable>

namespace axent::axdp {
namespace {
using Clock = std::chrono::steady_clock;
using Descriptor = transport::HidDeviceInfo;
constexpr std::size_t header_size = 14;
unsigned word(const Packet& p, std::size_t offset) { return (unsigned(p[offset]) << 8) | p[offset + 1]; }

ControlResult failure(const char* reason, bool attempted = false,
                      ControlStatus status = ControlStatus::Unavailable) {
    return {status,
            {{"error", reason}, {"delivery", attempted ? "unknown" : "not_sent"}, {"retryable", false}}};
}
struct Request {
    Method method;
    std::optional<std::int32_t> value;
    Clock::time_point deadline;
    nlohmann::json params;
    ControlOperationSource source;
    std::uint16_t wire_command = 0;
};
struct Lane {
    Lane(Descriptor descriptor, HidFactory factory, std::shared_ptr<AttachmentFence> guard)
        : device(std::move(descriptor)), make_hid(std::move(factory)), fence(std::move(guard)) {}
    Descriptor device;
    HidFactory make_hid;
    std::shared_ptr<AttachmentFence> fence;
    std::mutex mutex;
    std::condition_variable cv;
    std::optional<Request> next;
    bool occupied = false;
    std::atomic<bool> stopping{false};
    // Only the lane thread opens, writes, reads and destroys these objects.
    std::unique_ptr<transport::IHidBackend> hid;
    std::unique_ptr<SdkCodec> codec;
    transport::HidReportLengths lengths;

    bool open() {
        if (hid)
            return true;
        auto candidate = make_hid();
        transport::HidTransportOptions opts;
        opts.devicePath = device.path;
        opts.serialNumber = device.serialNumber;
        opts.vendorId = device.vendorId;
        opts.productId = device.productId;
        opts.usagePage = device.usagePage;
        opts.usage = device.usage;
        opts.reportId = static_cast<std::uint8_t>(codec->report_id());
        opts.sharedOpen = true;
        opts.requireExactInterface = true;
        opts.interfaceNumber = device.interfaceNumber;
        if (!candidate || !candidate->open(opts))
            return false;
        lengths = candidate->reportLengths();
        if (lengths.inputReportSize <= 1 || lengths.outputReportSize <= 1 ||
            lengths.inputReportSize > 65536 || lengths.outputReportSize > 65536) {
            candidate->close();
            return false;
        }
        hid = std::move(candidate);
        return true;
    }
    void close_carrier() {
        if (hid)
            hid->close();
        hid.reset();
        codec.reset();
    }
    bool expired(const Request& req) const {
        return stopping || req.source.cancellation_requested() || Clock::now() >= req.deadline;
    }
    ControlResult missing_reply(const Request& req) const {
        if (stopping || req.source.cancellation_requested())
            return failure("AXDP binding retired while awaiting reply", true);
        return failure("AXDP SDK callback deadline expired", true, ControlStatus::NotSupported);
    }
    ControlResult exchange(Request& req, bool& attempted) {
        if (expired(req))
            return failure("AXDP request expired before transmission");
        if (!codec) codec = make_codec(device);
        Packet request;
        try {
            request = codec->encode(req.method, req.value, req.params);
        } catch (const std::invalid_argument&) {
            return failure("invalid AXDP SDK arguments", false, ControlStatus::InvalidArgument);
        } catch (const std::exception&) {
            return failure("AXDP SDK request encoding failed", false, ControlStatus::NotSupported);
        }
        if (request.size() < header_size || request.size() > header_size + max_payload_bytes ||
            request.size() != header_size + word(request, 10))
            return failure("AXDP SDK could not encode one request", false, ControlStatus::NotSupported);
        req.wire_command = static_cast<std::uint16_t>(word(request, 8));
        {
            std::lock_guard<std::mutex> lock(fence->mutex);
            if (fence->unconfirmed.count(req.wire_command))
                return failure("prior AXDP reply is unconfirmed on this attachment", false,
                               ControlStatus::Busy);
        }
        if (!open())
            return failure("selected AXDP HID interface or report descriptor unavailable");
        req.deadline = std::min(req.deadline, Clock::now() + codec->response_timeout());
        Packet report(lengths.outputReportSize);
        report.front() = static_cast<std::uint8_t>(codec->report_id());
        for (std::size_t pos = 0; pos < request.size();) {
            if (expired(req))
                return failure("AXDP transmission interrupted", attempted);
            const auto n = std::min(report.size() - 1, request.size() - pos);
            std::fill(report.begin() + 1, report.end(), 0);
            std::copy_n(request.begin() + pos, n, report.begin() + 1);
            attempted = true;
            if (!hid->writeReport(report.data(), report.size())) {
                close_carrier();
                return failure("AXDP HID write failed", true);
            }
            pos += n;
        }
        Packet frame;
        // The native backend may need one byte of headroom to prepend ID 0.
        report.resize(lengths.inputReportSize + 1);
        const auto reply_code = static_cast<std::uint16_t>(req.wire_command + 0x80);
        while (!expired(req)) {
            const auto read = hid->readReport(report.data(), report.size(), 10);
            if (!read || *read > report.size()) {
                close_carrier();
                return failure("AXDP HID read failed", true);
            }
            if (*read <= 1 || report[0] != codec->report_id())
                continue;
            if (frame.empty() && report[1] != 0xff)
                continue;
            frame.insert(frame.end(), report.begin() + 1, report.begin() + *read);
            if (frame.size() < header_size)
                continue;
            const auto payload = word(frame, 10);
            if (word(frame, 0) != 0xffa5 || word(frame, 2) != 1 || payload > max_payload_bytes) {
                frame.clear();
                continue;
            }
            if (frame.size() < header_size + payload)
                continue;
            frame.resize(header_size + payload);
            // Beta device-info uses the broadcast destination and can reply
            // from a concrete address. The exact HID handle scopes this case.
            if (word(frame, 8) == reply_code && word(frame, 4) == word(request, 6) &&
                (word(request, 4) == 0xffff || word(frame, 6) == word(request, 4))) {
                std::optional<ControlResult> result;
                try {
                    result = codec->decode(frame);
                } catch (const std::exception&) {
                    return failure("AXDP SDK could not decode reply", true, ControlStatus::NotSupported);
                }
                if (result) {
                    if (expired(req))
                        return missing_reply(req);
                    attempted = false; // valid, correlated SDK completion
                    return std::move(*result);
                }
            }
            frame.clear();
        }
        return missing_reply(req);
    }

    void run() {
        for (;;) {
            std::optional<Request> req;
            {
                std::unique_lock<std::mutex> lock(mutex);
                cv.wait(lock, [&] { return stopping || next; });
                if (!next)
                    break;
                req = std::move(next);
                next.reset();
            }
            bool attempted = false;
            ControlResult result;
            try {
                result = exchange(*req, attempted);
            } catch (const std::exception&) {
                result = failure("AXDP channel error", attempted);
            }
            if (attempted) {
                std::lock_guard<std::mutex> lock(fence->mutex);
                fence->unconfirmed.insert(req->wire_command);
            }
            {
                std::lock_guard<std::mutex> lock(mutex);
                occupied = false;
            }
            req->source.complete(std::move(result));
        }
        close_carrier();
    }
};

class Channel final : public NativeChannel {
  public:
    explicit Channel(std::shared_ptr<Lane> lane)
        : lane_(std::move(lane)), worker_([lane = lane_] { lane->run(); }) {}
    ~Channel() override {
        stop();
        if (worker_.get_id() == std::this_thread::get_id())
            worker_.detach();
        else
            worker_.join();
    }
    void stop() override {
        {
            std::lock_guard<std::mutex> lock(lane_->mutex);
            lane_->stopping = true;
        }
        lane_->cv.notify_all();
    }
    ControlOperationPtr submit(Method method, std::optional<std::int32_t> value,
                               Clock::time_point deadline, const nlohmann::json& params) override {
        std::lock_guard<std::mutex> lock(lane_->mutex);
        if (lane_->stopping || lane_->occupied)
            return make_completed_control_operation(
                failure("AXDP interface is busy", false, ControlStatus::Busy));
        lane_->occupied = true;
        lane_->next.emplace(Request{method, value, deadline, params, ControlOperationSource{}});
        auto operation = lane_->next->source.operation();
        lane_->cv.notify_one();
        return operation;
    }

  private:
    std::shared_ptr<Lane> lane_;
    std::thread worker_;
};
} // namespace
std::shared_ptr<NativeChannel> make_channel(Descriptor device, HidFactory hid,
                                            std::shared_ptr<AttachmentFence> fence) {
    return std::make_shared<Channel>(
        std::make_shared<Lane>(std::move(device), std::move(hid), std::move(fence)));
}
} // namespace axent::axdp
