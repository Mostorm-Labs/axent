#pragma once

#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace axent {
class AxentHost;
struct DeviceSnapshot;

namespace daemon {

class DeviceInfoControl {
public:
    explicit DeviceInfoControl(AxentHost& host,
                               std::chrono::milliseconds lease_idle = std::chrono::seconds(30),
                               std::string mode = "foreground", bool allow_device_writes = false);
    ~DeviceInfoControl();

    bool start(const std::string& bind_host, std::uint16_t port);
    std::uint16_t local_port() const;
    bool has_pending_work() const;
    void reconcile_devices(const std::vector<DeviceSnapshot>& devices);
    bool close_admission_if_idle(std::chrono::milliseconds grace);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace daemon
} // namespace axent
