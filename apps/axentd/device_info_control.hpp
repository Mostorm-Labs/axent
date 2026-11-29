#pragma once

#include <cstdint>
#include <memory>
#include <string>

namespace axent {
class AxentHost;

namespace daemon {

class DeviceInfoControl {
public:
    explicit DeviceInfoControl(AxentHost& host);
    ~DeviceInfoControl();

    bool start(const std::string& bind_host, std::uint16_t port);
    std::uint16_t local_port() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace daemon
} // namespace axent
