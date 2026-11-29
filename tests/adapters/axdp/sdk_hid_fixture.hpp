#pragma once

#include "hidapi/hid_transport.hpp"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <deque>
#include <iostream>
#include <map>
#include <mutex>

namespace axent_test::axdp_hid {
using namespace std::chrono_literals;
using namespace axent::transport;
using Bytes = std::vector<std::uint8_t>;

inline void check(bool passed, const char* message) {
    if (!passed) {
        std::cerr << message << '\n';
        std::exit(1);
    }
}
inline unsigned word(const Bytes& bytes, std::size_t pos) {
    return (unsigned(bytes.at(pos)) << 8) | bytes.at(pos + 1);
}
inline unsigned crc(Bytes bytes) {
    unsigned value = 0;
    for (auto byte : bytes) {
        value ^= unsigned(byte) << 8;
        for (unsigned i = 0; i < 8; ++i)
            value = ((value << 1) ^ ((value & 0x8000) ? 0x1021 : 0)) & 0xffff;
    }
    return value;
}
struct Bus {
    std::mutex mutex;
    std::condition_variable cv;
    std::map<std::string, int> opens, closes, write_count;
    std::map<std::string, std::deque<Bytes>> writes, replies;
    Bytes request(const std::string& path, int opcode, Bytes payload, int report_id) {
        std::unique_lock<std::mutex> lock(mutex);
        Bytes data;
        do {
            check(cv.wait_for(lock, 2s, [&] { return !writes[path].empty(); }), "SDK did not send a report");
            auto report = std::move(writes[path].front());
            writes[path].pop_front();
            check(report.size() > 1 && report.front() == report_id, "Alpha/Beta report ID mismatch");
            data.insert(data.end(), report.begin() + 1, report.end());
            if (data.size() >= 14)
                check(word(data, 8) == unsigned(opcode) && word(data, 10) == payload.size(), "SDK opcode/length");
        } while (data.size() < 14 + payload.size());
        data.resize(14 + payload.size());
        check(std::equal(payload.begin(), payload.end(), data.begin() + 14), "SDK encoded payload");
        auto saved = word(data, 12);
        data[12] = data[13] = 0;
        check(saved == crc(data), "SDK request CRC");
        return data;
    }
    void reply(const std::string& path, Bytes request, Bytes payload, int report_id) {
        request.resize(14);
        std::swap(request[4], request[6]);
        std::swap(request[5], request[7]);
        auto code = word(request, 8) + 0x80;
        request[8] = code >> 8;
        request[9] = code & 255;
        request[10] = payload.size() >> 8;
        request[11] = payload.size() & 255;
        request.insert(request.end(), payload.begin(), payload.end());
        auto sum = crc(request);
        request[12] = sum >> 8;
        request[13] = sum & 255;
        std::lock_guard<std::mutex> lock(mutex);
        for (std::size_t pos = 0; pos < request.size(); pos += 32) {
            Bytes r(1, report_id);
            r.insert(r.end(), request.begin() + pos, request.begin() + std::min(request.size(), pos + 32));
            replies[path].push_back(std::move(r));
        }
        cv.notify_all();
    }
};
class FakeHid final : public IHidBackend {
    Bus& bus_;
    std::string path_;

  public:
    explicit FakeHid(Bus& bus) : bus_(bus) {}
    bool open(const HidTransportOptions& options) override {
        std::lock_guard<std::mutex> lock(bus_.mutex);
        check(!options.devicePath.empty(), "native SDK must open only a selected path");
        check(options.sharedOpen, "AXDP must allow a shared HID open on the selected interface");
        ++bus_.opens[path_ = options.devicePath];
        return true;
    }
    void close() override {
        std::lock_guard<std::mutex> lock(bus_.mutex);
        if (!path_.empty()) {
            ++bus_.closes[path_];
            path_.clear();
        }
    }
    bool writeReport(const Byte* data, std::size_t size) override {
        std::lock_guard<std::mutex> lock(bus_.mutex);
        ++bus_.write_count[path_];
        bus_.writes[path_].emplace_back(data, data + size);
        bus_.cv.notify_all();
        return true;
    }
    std::optional<std::size_t> readReport(Byte* data, std::size_t size, std::uint32_t timeout) override {
        std::unique_lock<std::mutex> lock(bus_.mutex);
        auto& q = bus_.replies[path_];
        if (!bus_.cv.wait_for(lock, std::chrono::milliseconds(timeout), [&] { return !q.empty(); }))
            return 0;
        auto r = std::move(q.front());
        q.pop_front();
        check(r.size() <= size, "read buffer capacity");
        std::copy(r.begin(), r.end(), data);
        return r.size();
    }
    HidReportLengths reportLengths() const override { return {33, 33, 0}; }
};
inline HidDeviceInfo descriptor(std::string path, unsigned vid, unsigned pid) {
    HidDeviceInfo d;
    d.path = path;
    d.serialNumber = path;
    d.busType = "usb";
    d.vendorId = vid;
    d.productId = pid;
    d.usagePage = 129;
    d.usage = 130;
    return d;
}
} // namespace axent_test::axdp_hid
