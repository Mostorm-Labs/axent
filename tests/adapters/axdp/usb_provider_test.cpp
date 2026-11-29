#include "axdp_usb_internal.hpp"

#include <chrono>
#include <algorithm>
#include "axent/core/control_operation_source.hpp"
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <random>
#include <thread>

namespace {
using namespace std::chrono_literals;
using axent::transport::HidDeviceInfo;
using namespace axent::axdp;
void require(bool condition, const char* message) {
    if (!condition) {
        std::cerr << message << '\n';
        std::exit(1);
    }
}
HidDeviceInfo hid(std::string path, std::string serial) {
    HidDeviceInfo item;
    item.path = std::move(path);
    item.serialNumber = std::move(serial);
    item.vendorId = 8137;
    item.productId = 33387;
    item.busType = "usb";
    item.usagePage = 129;
    item.usage = 130;
    return item;
}
const auto catalog_text = "\xef\xbb\xbf"
                          "brand,productId,model,vendorId\r\n"
                          "one,33387,\"A,20\",8137\r\ntwo,33387,A20,8137\r\nunknown,-1,Ignored,-1\r\n";
} // namespace

int main() {
    const auto path = std::filesystem::temp_directory_path() /
                      ("axent-axdp-catalog-" + std::to_string(std::random_device{}()) + ".csv");
    struct Cleanup {
        std::filesystem::path p;
        ~Cleanup() { std::filesystem::remove(p); }
    } cleanup{path};
    std::ofstream(path, std::ios::binary) << catalog_text;
    std::vector<HidDeviceInfo> rows{hid("port/1", "unique/serial"), hid("port/2", ""),
                                    hid("port/1", "unique/serial"), hid("wrong-usage", "X")};
    rows.back().usage = 1;
    rows.push_back(hid("wrong-pair", ""));
    rows.back().vendorId = 1;
    bool bus_error = false;
    int scans = 0, submits = 0;
    ReplyCallback callback;
    int submit_status = 0;
    Submit submit = [&](const HidDeviceInfo& target, std::optional<std::int32_t>, ReplyCallback cb) {
        require(target.path == "port/1", "selected HID interface");
        ++submits;
        callback = std::move(cb);
        return submit_status;
    };
    auto list = [&] {
        ++scans;
        if (bus_error)
            throw std::runtime_error("bus error");
        return rows;
    };
    {
        int native_scans = 0;
        axent::transport::HidDiscoveryRound round([&] {
            ++native_scans;
            return rows;
        });
        auto candidates = axent::transport::scanHidDevices(8137, 33387);
        axent::transport::HidDiscoveryRound nested;
        require(candidates.size() == 4 && axent::transport::scanHidDevices().size() == 5 && native_scans == 1,
                "one discovery round must share one complete bus scan between filtered enumerators");
    }
    {
        int native_scans = 0;
        axent::transport::HidDiscoveryRound round([&]() -> std::vector<HidDeviceInfo> {
            ++native_scans;
            throw std::runtime_error("HID unavailable");
        });
        for (int i = 0; i != 2; ++i) {
            try {
                axent::transport::scanHidDevices();
                require(false, "failed native scan must report stale");
            } catch (const std::runtime_error&) {
            }
        }
        require(native_scans == 1, "failed native scan must also be shared");
    }
    auto registration = make_registration(path, list,
                                          {{Method::GetPromptVolume, submit},
                                           {Method::SetPromptVolume, submit},
                                           {Method::GetHumanDetectionBlind, submit}});
    const auto write_method = std::find_if(registration.methods.begin(), registration.methods.end(),
                                    [](const auto& item) { return item.name == "axdp.setPromptToneVolume"; });
    require(write_method != registration.methods.end() && write_method->contract &&
            write_method->contract->effect == axent::MethodEffect::Write &&
            write_method->contract->validate_request({{"volume", 0}}) &&
            !write_method->contract->validate_request({{"volume", false}}),
            "AXDP must publish the same typed write contract it executes");
    require(registration.methods.size() == 3, "only bound SDK functions are advertised");
    require(axent::make_axdp_usb_registration(path).methods.size() == 6,
            "production module exposes five typed methods and the SDK exchange");
    auto& adapter = *registration.adapter;
    auto first = adapter.discover();
    require(scans == 1 && submits == 0 && first.size() == 2, "one enumeration, no SDK call, two devices");
    auto serial = first[0].identity.serial_number.empty() ? first[1] : first[0];
    auto anon = first[0].identity.serial_number.empty() ? first[0] : first[1];
    require(!serial.endpoint_id.empty() && anon.endpoint_id.empty(),
            "only serial evidence binds persistent endpoint");
    auto another = make_registration(path, list, {}).adapter->discover();
    for (const auto& d : another)
        require(d.identity.serial_number.empty() ? d.id != anon.id : d.endpoint_id == serial.endpoint_id,
                "serial ids persist across instances; anonymous ids do not");
    auto repeated = adapter.discover();
    require(std::any_of(repeated.begin(), repeated.end(), [&](const auto& d) { return d.id == anon.id; }),
            "anonymous ID lasts for this observed connection");
    std::ofstream(path) << "vendorId,productId\n-1,33387\n";
    try {
        adapter.discover();
        require(false, "bad catalog should fail");
    } catch (const std::runtime_error&) {
    }
    std::ofstream(path) << catalog_text;
    bus_error = true;
    try {
        adapter.discover();
        require(false, "bus error should fail");
    } catch (const std::runtime_error&) {
    }
    bus_error = false;
    auto check = adapter.discover();
    require(std::any_of(check.begin(), check.end(), [&](const auto& d) { return d.id == anon.id; }),
            "failed scans preserve connection identity");
    auto read = adapter.call_async(serial.id, "axdp.getPromptToneVolume", nlohmann::json::object());
    require(!read->ready(), "successful submission alone is not the asynchronous result");
    callback({true, 0});
    require(read->wait().body.at("volume") == 0, "zero volume is valid");
    auto blind = adapter.call_async(serial.id, "axdp.getHumanDetectionBlind", nlohmann::json::object());
    callback({true, 0});
    require(blind->wait().body.at("enabled") == false, "false is valid");
    submit_status = -13;
    auto failed = adapter.call(serial.id, "axdp.getPromptToneVolume", nlohmann::json::object());
    require(failed.status == axent::ControlStatus::NotSupported,
            "SDK submission failure maps to NotSupported");
    submit_status = 0;
    auto rejected = adapter.call_async(serial.id, "axdp.getPromptToneVolume", nlohmann::json::object());
    callback({false, -9});
    require(rejected->wait().status == axent::ControlStatus::NotSupported,
            "SDK callback error maps to NotSupported");
    auto confirmed = adapter.call_async(serial.id, "axdp.setPromptToneVolume", {{"volume", 0}});
    require(!confirmed->ready(), "SDK write waits for its acknowledgement");
    callback({true, 0});
    callback({false, -4});
    require(confirmed->wait().body.at("acknowledged") == true, "first valid acknowledgement completes write");
    axent::ControlCallOptions quick;
    quick.timeout = 20ms;
    auto write = adapter.call_async(serial.id, "axdp.setPromptToneVolume", {{"volume", 1}}, quick);
    auto timeout = write->wait_for(1s);
    require(timeout && timeout->status == axent::ControlStatus::NotSupported &&
                timeout->body.value("delivery", "") == "unknown" && !timeout->body.value("retryable", true),
            "unconfirmed write must retain unknown delivery");
    callback({true, 0});
    require(write->wait().status == axent::ControlStatus::NotSupported,
            "late callback cannot replace timeout");
    const auto sent = submits;
    require(adapter.call(serial.id, "axdp.setPromptToneVolume", {{"volume", false}}).status ==
                    axent::ControlStatus::InvalidArgument &&
                submits == sent,
            "bad parameters fail before SDK submission");
    auto retired = adapter.call_async(serial.id, "axdp.getPromptToneVolume", nlohmann::json::object());
    auto late = callback;
    rows.clear();
    require(adapter.discover().empty(), "successful empty scan retires instances");
    late({true, 77});
    require(retired->wait().status == axent::ControlStatus::Unavailable,
            "retired binding cannot return a late SDK value");
    rows = {hid("port/2", "")};
    require(adapter.discover().front().id != anon.id, "reused anonymous path gets a fresh ID");
    rows = {hid("port/1", "dup"), hid("port/2", "dup")};
    auto duplicate = adapter.discover();
    require(duplicate.size() == 2 && duplicate[0].id != duplicate[1].id && duplicate[0].endpoint_id.empty() &&
                duplicate[1].endpoint_id.empty(),
            "duplicate serial across paths cannot address one stable device");
    std::ofstream(path) << "productId,vendorId\n0,8137\n";
    rows = {hid("zero", "pid-zero"), hid("other", "pid-other")};
    rows.front().productId = 0;
    auto zero_pid = adapter.discover();
    require(zero_pid.size() == 1 && zero_pid.front().identity.serial_number == "pid-zero",
            "productId zero in the catalog is an exact USB ID, not a wildcard");
    std::ofstream(path) << catalog_text;
    rows = {hid("port/1", "serial")};
    auto solo = make_registration(path, list, {{Method::GetPromptVolume, submit}});
    auto only = solo.adapter->discover().front();
    auto pending =
        solo.adapter->call_async(only.id, "axdp.getPromptToneVolume", nlohmann::json::object(), quick);
    std::weak_ptr<axent::Adapter> released = solo.adapter;
    axent::ControlOperationSource::observe(pending, [last = std::move(solo.adapter)](const auto&) {});
    pending->wait();
    for (int i = 0; i < 100 && !released.expired(); ++i)
        std::this_thread::sleep_for(1ms);
    require(released.expired(), "timer completion may release the last adapter owner");
}
