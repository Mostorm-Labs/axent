#include "axdp_usb_internal.hpp"
#include "axent/adapters/axtp_adapter.hpp"
#include "usb_catalog.hpp"
#include "native_channel.hpp"
#include "exchange.hpp"
#include "axent/core/control_operation_source.hpp"

#include <algorithm>
#include <condition_variable>
#include <iomanip>
#include <list>
#include <mutex>
#include <random>
#include <sstream>
#include <thread>

namespace axent::axdp {
namespace {
using Descriptor = transport::HidDeviceInfo;
using Clock = std::chrono::steady_clock;
using Json = nlohmann::json;

struct MethodDefinition {
    Method method;
    const char* name;
    bool write;
    bool boolean;
    const char* key;
    const char* callback;
};
constexpr MethodDefinition definitions[] = {
    {Method::GetDeviceInfo, "device.getInfo", false, false, "", "onGetDeviceInformation"},
    {Method::GetPromptVolume, "axdp.getPromptToneVolume", false, false, "volume", "onGetPromptToneVolume"},
    {Method::SetPromptVolume, "axdp.setPromptToneVolume", true, false, "volume", "onSetPromptToneVolume"},
    {Method::GetHumanDetectionBlind, "axdp.getHumanDetectionBlind", false, true, "enabled",
     "onGetHumanDetectionBlind"},
    {Method::SetHumanDetectionBlind, "axdp.setHumanDetectionBlind", true, true, "enabled",
     "onSetHumanDetectionBlind"},
};

std::optional<std::int32_t> input_value(const Json& params, const MethodDefinition& method) {
    if (!params.is_object() || params.size() != 1 || !params.contains(method.key))
        return {};
    const auto& value = params.at(method.key);
    if (method.boolean) {
        if (value.is_boolean())
            return value.get<bool>() ? 1 : 0;
    } else if (value.is_number_integer()) {
        if (value.is_number_unsigned() && value.get<std::uint64_t>() > INT32_MAX)
            return {};
        const auto number = value.get<std::int64_t>();
        if (number >= INT32_MIN && number <= INT32_MAX)
            return static_cast<std::int32_t>(number);
    }
    return {};
}

std::shared_ptr<const AdapterMethodContract> public_contract(const MethodDefinition& def)
{
    auto c = std::make_shared<AdapterMethodContract>();
    c->effect = def.write ? MethodEffect::Write : MethodEffect::Read;
    if (!def.write) c->idempotent = true;
    c->description = std::string(def.write ? "Set " : "Read ") +
                     (def.boolean ? "human detection blind mode." : "prompt tone volume.");
    Json scalar = def.boolean ? Json{{"type", "boolean"}} :
                                Json{{"type", "integer"}, {"minimum", INT32_MIN}, {"maximum", INT32_MAX}};
    Json value_schema{{"type", "object"}, {"required", {def.key}}, {"properties", {{def.key, scalar}}},
                      {"additionalProperties", false}};
    c->request_definition = def.write ? value_schema : Json{{"type", "object"}, {"maxProperties", 0}};
    c->response_definition = def.write ?
        Json{{"type", "object"}, {"required", {"acknowledged"}}, {"properties", {{"acknowledged", {{"const", true}}}}}} :
        value_schema;
    c->validate_request = [def](const Json& value) {
        return def.write ? input_value(value, def).has_value() : value.is_object() && value.empty();
    };
    c->validate_response = [def](const Json& value) {
        return def.write ? value.is_object() && value.contains("acknowledged") && value.at("acknowledged") == true
                         : input_value(value, def).has_value();
    };
    return c;
}

std::string serial_key(const Descriptor& d) {
    std::ostringstream out;
    out << std::hex << std::setfill('0') << std::setw(4) << d.vendorId << '-' << std::setw(4) << d.productId
        << '-';
    for (const unsigned char byte : d.serialNumber)
        out << std::setw(2) << static_cast<unsigned>(byte);
    return out.str();
}

std::string attachment_prefix() {
    std::random_device random;
    std::ostringstream out;
    out << "axdp-usb-attachment-" << std::hex << random() << '-' << random() << '-';
    return out.str();
}

struct Binding {
    DeviceSnapshot snapshot;
    Descriptor device;
    std::shared_ptr<NativeChannel> channel{};
    std::shared_ptr<AttachmentFence> fence{};
};

ControlResult unsupported(bool unknown_write = false) {
    Json body{{"error", "device does not support this operation"}};
    if (unknown_write) {
        body["delivery"] = "unknown";
        body["retryable"] = false;
    }
    return {ControlStatus::NotSupported, std::move(body)};
}

struct Pending {
    ControlOperationSource source;
    std::string device;
    Clock::time_point deadline;
    const MethodDefinition* method = nullptr;
    Diagnostics trace;
    std::mutex mutex;
    bool accepted = false;
    bool decided = false;
    std::optional<SdkReply> early_reply;

    void diagnose(const std::string& reason) const {
        if (trace) {
            try {
                trace(std::string(method->name) + ": " + reason);
            } catch (...) {
            }
        }
    }

    bool claim() {
        std::lock_guard<std::mutex> lock(mutex);
        if (decided)
            return false;
        decided = true;
        return true;
    }

    // The caller has claimed the sole terminal result.
    void finish(SdkReply reply) {
        if (Clock::now() >= deadline) {
            if (source.complete(unsupported(method->write)))
                diagnose("callback deadline expired");
        } else if (!reply.ok || (!method->write && method->boolean && reply.value != 0 && reply.value != 1)) {
            if (source.complete(unsupported()))
                diagnose("SDK callback error " + std::to_string(reply.value));
        } else {
            Json body;
            if (method->write)
                body = {{"acknowledged", true}};
            else if (method->boolean)
                body = {{method->key, reply.value != 0}};
            else
                body = {{method->key, reply.value}};
            source.complete({ControlStatus::Ok, std::move(body)});
        }
    }
    void reply(SdkReply value) {
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (decided || early_reply)
                return;
            if (!accepted) {
                early_reply = value;
                return;
            }
            decided = true;
        }
        finish(value);
    }
    void accept() {
        std::optional<SdkReply> reply;
        {
            std::lock_guard<std::mutex> lock(mutex);
            accepted = true;
            if (!early_reply || decided)
                return;
            decided = true;
            reply = early_reply;
        }
        finish(*reply);
    }
};

// The worker owns its queue while it publishes deadline completions. An
// observer may release the last adapter reference on the worker itself.
struct DeadlineQueue {
    std::mutex mutex;
    std::condition_variable cv;
    std::list<std::shared_ptr<Pending>> pending;
    bool stop = false;
};

class UsbAdapter final : public Adapter {
public:
    UsbAdapter(std::filesystem::path csv, Enumerate enumerate, std::map<Method, Submit> handlers,
               Diagnostics trace, HidFactory native)
        : csv_(std::move(csv)), enumerate_(std::move(enumerate)), handlers_(std::move(handlers)),
          trace_(std::move(trace)), native_(std::move(native)) {
        if (!handlers_.empty())
            timer_ = std::thread(run_timer, deadlines_);
    }
    ~UsbAdapter() override {
        {
            std::lock_guard<std::mutex> lock(deadlines_->mutex);
            deadlines_->stop = true;
        }
        deadlines_->cv.notify_all();
        if (timer_.joinable()) {
            if (timer_.get_id() == std::this_thread::get_id())
                timer_.detach();
            else
                timer_.join();
        }
    }

    AdapterMetadata metadata() const override { return {"axdp", "AXDP USB", true, ""}; }
    std::vector<Capability> capabilities() const override {
        Capability candidate{"axdp.usb", "axdp", true, "", {}, {}};
        for (const auto& def : definitions)
            if (native_ || handlers_.count(def.method))
                candidate.methods.push_back(
                    {def.name, def.write ? RiskLevel::Confirm : RiskLevel::Safe, true, def.write});
        if (native_)
            candidate.methods.push_back({"axdp.exchange", RiskLevel::Confirm, true, true});
        return {std::move(candidate)};
    }
    std::vector<DeviceSnapshot> discover() override;
    void release(const std::string& id) {
        std::shared_ptr<NativeChannel> channel;
        {
            std::lock_guard<std::mutex> lock(deadlines_->mutex);
            auto binding = bindings_.find(id);
            if (binding != bindings_.end()) channel = std::move(binding->second.channel);
            if (channel) channel->stop();
        }
        // Joining outside this lock lets completion observers re-enter the Host.
    }
    ControlResult call(const std::string& id, const std::string& method, const Json& params) override {
        return call_async(id, method, params, {})->wait();
    }
    ControlOperationPtr call_async(const std::string& id, const std::string& name, const Json& params,
                                   ControlCallOptions options) override;
    ControlResult start_firmware_update(const std::string&, const std::string&) override {
        return unsupported();
    }

private:
    ControlOperationPtr submit_native(const std::string& id, Method method, std::optional<std::int32_t> value,
                                      const Json& params, ControlCallOptions options);
    static void run_timer(std::shared_ptr<DeadlineQueue> queue);
    std::filesystem::path csv_;
    Enumerate enumerate_;
    std::map<Method, Submit> handlers_;
    Diagnostics trace_;
    HidFactory native_;
    UsbCatalog catalog_;
    const std::string attachment_prefix_ = attachment_prefix();
    std::uint64_t next_attachment_ = 0;
    std::mutex scan_mutex_;
    std::shared_ptr<DeadlineQueue> deadlines_ = std::make_shared<DeadlineQueue>();
    std::map<std::string, Binding> bindings_;
    std::map<std::string, std::string> anonymous_paths_;
    std::set<std::string> ambiguous_serials_;
    std::thread timer_;
};

std::vector<DeviceSnapshot> UsbAdapter::discover() {
    std::unique_lock<std::mutex> scan(scan_mutex_);
    const auto& models = catalog_.load(csv_);
    const auto descriptors = enumerate_();
    std::map<std::string, Descriptor> paths;
    std::map<std::string, unsigned> serial_counts;
    for (const auto& d : descriptors) {
        if (d.busType != "usb" || d.path.empty() || d.usagePage != 129 || d.usage != 130 ||
            !models.count({d.vendorId, d.productId}))
            continue;
        const auto [it, inserted] = paths.emplace(d.path, d);
        if (!inserted) {
            const auto& previous = it->second;
            if (d.vendorId != previous.vendorId || d.productId != previous.productId ||
                d.serialNumber != previous.serialNumber || d.interfaceNumber != previous.interfaceNumber)
                throw std::runtime_error("conflicting identities for one AXDP HID interface");
        } else if (!d.serialNumber.empty()) {
            ++serial_counts[serial_key(d)];
        }
    }
    std::map<std::string, Binding> next;
    std::map<std::string, std::string> anonymous;
    std::vector<DeviceSnapshot> snapshots;
    for (const auto& [path, d] : paths) {
        const auto serial = serial_key(d);
        if (!d.serialNumber.empty() && serial_counts[serial] > 1)
            ambiguous_serials_.insert(serial);
        DeviceSnapshot snapshot;
        snapshot.adapter = "axdp";
        snapshot.identity.serial_number = d.serialNumber;
        snapshot.identity.vendor = d.manufacturer;
        const auto& candidate_models = models.at({d.vendorId, d.productId});
        snapshot.identity.model = d.product;
        if (snapshot.identity.model.empty() && candidate_models.size() == 1)
            snapshot.identity.model = *candidate_models.begin();
        snapshot.connection = {true, "usb-hid", "discovery"};
        if (!d.serialNumber.empty() && !ambiguous_serials_.count(serial)) {
            snapshot.id = "axdp-usb-" + serial;
            snapshot.endpoint_id = "endpoint/axdp/usb/" + serial;
            snapshot.physical_endpoint_id = transport::HidDiscoveryRound::physical_endpoint(
                d.vendorId, d.productId, d.serialNumber, d.path);
        } else {
            const auto attachment = serial + "/" + path;
            const auto found = anonymous_paths_.find(attachment);
            snapshot.id = found == anonymous_paths_.end()
                              ? attachment_prefix_ + std::to_string(++next_attachment_)
                              : found->second;
            anonymous.emplace(attachment, snapshot.id);
        }
        next.emplace(snapshot.id, Binding{snapshot, d});
        snapshots.push_back(std::move(snapshot));
    }
    std::vector<std::shared_ptr<Pending>> retired;
    {
        std::lock_guard<std::mutex> lock(deadlines_->mutex);
        for (const auto& op : deadlines_->pending) {
            const auto old = bindings_.find(op->device);
            const auto now = next.find(op->device);
            const bool changed = old == bindings_.end() || now == next.end() ||
                                 old->second.device.path != now->second.device.path;
            if (changed && op->claim())
                retired.push_back(op);
        }
        for (auto& [id, previous] : bindings_) {
            auto current = next.find(id);
            if (current != next.end() && previous.device.path == current->second.device.path) {
                current->second.channel = std::move(previous.channel);
                current->second.fence = std::move(previous.fence);
            } else if (previous.channel) {
                previous.channel->stop();
            }
        }
        bindings_.swap(next);
        anonymous_paths_.swap(anonymous);
    }
    scan.unlock();
    for (const auto& op : retired)
        op->source.complete(
            {ControlStatus::Unavailable,
             {{"error", "AXDP binding retired"}, {"delivery", "unknown"}, {"retryable", false}}});
    deadlines_->cv.notify_all();
    return snapshots;
}

ControlOperationPtr UsbAdapter::submit_native(const std::string& id, Method method,
                                             std::optional<std::int32_t> value, const Json& params,
                                             ControlCallOptions options) {
    std::lock_guard<std::mutex> lock(deadlines_->mutex);
    auto binding = bindings_.find(id);
    if (binding == bindings_.end()) return make_completed_control_operation(
        {ControlStatus::NotFound, {{"error", "AXDP device not found"}, {"delivery", "not_sent"}}});
    auto& b = binding->second;
    if (!b.fence) b.fence = std::make_shared<AttachmentFence>();
    if (!b.channel) b.channel = make_channel(b.device, native_, b.fence);
    return b.channel->submit(method, value, options.deadline.value_or(Clock::now() + options.timeout), params);
}

ControlOperationPtr UsbAdapter::call_async(const std::string& id, const std::string& name, const Json& params,
                                           ControlCallOptions options) {
    if (native_ && name == "axdp.exchange") {
        if (!valid_exchange_request(params)) return make_completed_control_operation(
            {ControlStatus::InvalidArgument, {{"error", "invalid AXDP exchange parameters"}}});
        return submit_native(id, Method::Exchange, {}, params, options);
    }
    const auto it = std::find_if(std::begin(definitions), std::end(definitions),
                                 [&](const auto& method) { return name == method.name; });
    if (it == std::end(definitions))
        return make_completed_control_operation(unsupported());
    const auto handler = handlers_.find(it->method);
    if (!native_ && handler == handlers_.end())
        return make_completed_control_operation(
            {ControlStatus::Unavailable, {{"error", "AXDP SDK operation backend unavailable"}}});
    auto arg = input_value(params, *it);
    const bool info_params = it->method == Method::GetDeviceInfo && params.is_object() &&
        params.size() == 1 && params.contains("includeCapabilitySummary") && params["includeCapabilitySummary"].is_boolean();
    if (it->write ? !arg : (!params.is_object() || (!params.empty() && !info_params)))
        return make_completed_control_operation(
            {ControlStatus::InvalidArgument, {{"error", "invalid AXDP parameters"}}});
    if (native_) return submit_native(id, it->method, arg, params, options);
    auto op = std::make_shared<Pending>();
    op->device = id;
    op->deadline = options.deadline.value_or(Clock::now() + options.timeout);
    op->method = &*it;
    op->trace = trace_;
    op->source.on_complete([queue = std::weak_ptr<DeadlineQueue>(deadlines_)](const ControlResult&) {
        if (auto state = queue.lock()) {
            std::lock_guard<std::mutex> lock(state->mutex);
            state->cv.notify_one();
        }
    });
    int submission_status = 0;
    std::string exception_reason;
    bool submit_threw = false;
    {
        // Submit while this descriptor is still the active binding. The SDK
        // callback only reserves its value until the nonblocking submit returns.
        std::lock_guard<std::mutex> lock(deadlines_->mutex);
        const auto binding = bindings_.find(id);
        if (binding == bindings_.end())
            return make_completed_control_operation(
                {ControlStatus::NotFound, {{"error", "AXDP device not found"}}});
        if (Clock::now() >= op->deadline)
            return make_completed_control_operation(
                {ControlStatus::Unavailable,
                 {{"error", "expired before AXDP SDK submission"}, {"delivery", "not_sent"}}});
        deadlines_->pending.push_back(op);
        try {
            submission_status = handler->second(binding->second.device, arg,
                                                [weak = std::weak_ptr<Pending>(op)](SdkReply reply) {
                                                    if (auto operation = weak.lock())
                                                        operation->reply(reply);
                                                });
        } catch (const std::exception& e) {
            submit_threw = true;
            exception_reason = e.what();
        } catch (...) {
            submit_threw = true;
            exception_reason = "SDK submission threw";
        }
    }
    deadlines_->cv.notify_one();
    if (submit_threw || submission_status != 0) {
        if (op->claim() && op->source.complete(unsupported(submit_threw && it->write))) {
            op->diagnose(submit_threw ? exception_reason
                                      : "SDK submission error " + std::to_string(submission_status));
        }
    } else {
        op->accept();
    }
    return op->source.operation();
}

void UsbAdapter::run_timer(std::shared_ptr<DeadlineQueue> queue) {
    std::unique_lock<std::mutex> lock(queue->mutex);
    for (;;) {
        queue->pending.remove_if([](const auto& op) { return op->source.operation()->ready(); });
        if (queue->stop) {
            auto remaining = std::move(queue->pending);
            lock.unlock();
            for (auto& op : remaining)
                if (op->claim())
                    op->source.complete(
                        {ControlStatus::Unavailable,
                         {{"error", "AXDP backend stopped"}, {"delivery", "unknown"}, {"retryable", false}}});
            return;
        }
        if (queue->pending.empty()) {
            queue->cv.wait(lock);
            continue;
        }
        auto next = std::min_element(queue->pending.begin(), queue->pending.end(),
                                     [](const auto& a, const auto& b) { return a->deadline < b->deadline; });
        auto op = *next;
        if (Clock::now() < op->deadline) {
            queue->cv.wait_until(lock, op->deadline);
            continue;
        }
        queue->pending.erase(next);
        lock.unlock();
        if (op->claim() && op->source.complete(unsupported(op->method->write)))
            op->diagnose("SDK callback timeout");
        lock.lock();
    }
}
} // namespace

static AdapterRegistration registration_for(std::filesystem::path csv, Enumerate enumerate,
                                            std::map<Method, Submit> methods, Diagnostics trace, HidFactory native) {
    if (!enumerate)
        throw std::invalid_argument("AXDP USB enumeration source is required");
    AdapterRegistration registration;
    registration.version = "1";
    registration.binding_source = "usb_vid_pid_catalog";
    for (const auto& def : definitions) {
        auto handler = methods.find(def.method);
        if (!native && handler == methods.end())
            continue;
        if (!native && !handler->second)
            throw std::invalid_argument("empty AXDP SDK binding");
        if (def.method == Method::GetDeviceInfo) {
            const auto& standard = axtp_device_methods();
            const auto descriptor = std::find_if(standard.begin(), standard.end(), [&](const auto& entry) {
                return entry.name == def.name;
            });
            if (descriptor == standard.end()) throw std::logic_error("missing standard device.getInfo contract");
            registration.methods.push_back(*descriptor);
            continue;
        }
        const auto schema = def.boolean ? "HumanDetectionBlind" : "PromptToneVolume";
        registration.methods.push_back({def.name, std::nullopt, def.write ? schema : "Empty",
                                        def.write ? "Acknowledgement" : schema, def.callback, public_contract(def)});
    }
    if (native) registration.methods.push_back(exchange_method());
    auto adapter = std::make_shared<UsbAdapter>(std::move(csv), std::move(enumerate),
                                                std::move(methods), std::move(trace), native);
    registration.adapter = adapter;
    if (native) {
        registration.release_control_binding = [weak = std::weak_ptr<UsbAdapter>(adapter)](const std::string& id) {
            if (auto module = weak.lock()) module->release(id);
        };
    }
    return registration;
}
AdapterRegistration make_registration(std::filesystem::path csv, Enumerate list,
                                      std::map<Method, Submit> methods, Diagnostics trace) {
    return registration_for(std::move(csv), std::move(list), std::move(methods), std::move(trace), {});
}
AdapterRegistration make_sdk_registration(std::filesystem::path csv, Enumerate list, HidFactory hid) {
    if (!hid) throw std::invalid_argument("AXDP HID factory is required");
    return registration_for(std::move(csv), std::move(list), {}, {}, std::move(hid));
}
} // namespace axent::axdp

namespace axent {
AdapterRegistration make_axdp_usb_registration(const std::filesystem::path& csv) {
    return axdp::make_sdk_registration(csv, [] { return transport::scanHidDevices(); }, transport::makeHidApiBackend);
}
} // namespace axent
