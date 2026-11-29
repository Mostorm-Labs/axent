#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace axent::transport {

struct HidDeviceInfo {
    std::string path;
    std::uint16_t vendorId = 0;
    std::uint16_t productId = 0;
    std::uint16_t releaseNumber = 0;
    std::string serialNumber;
    std::string manufacturer;
    std::string product;
    std::uint16_t usagePage = 0;
    std::uint16_t usage = 0;
    int interfaceNumber = -1;
    std::string busType;
};

// A successful empty snapshot is distinct from an enumeration error.
std::vector<HidDeviceInfo> scanHidDevices(std::uint16_t vendorId = 0, std::uint16_t productId = 0);

// A lazy snapshot scoped to this thread. Nested default rounds reuse the
// outer observation, including errors. Outside a round each scan is fresh.
class HidDiscoveryRound {
public:
    using Enumerate = std::function<std::vector<HidDeviceInfo>()>;
    explicit HidDiscoveryRound(Enumerate enumerate = {});
    ~HidDiscoveryRound();
    HidDiscoveryRound(const HidDiscoveryRound&) = delete;
    HidDiscoveryRound& operator=(const HidDiscoveryRound&) = delete;

private:
    struct State;
    std::unique_ptr<State> state_;
    State* previous_;
    static thread_local State* current_;
    friend std::vector<HidDeviceInfo> scanHidDevices(std::uint16_t, std::uint16_t);
};

} // namespace axent::transport
