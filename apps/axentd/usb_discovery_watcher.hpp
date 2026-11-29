#pragma once

#include <memory>

namespace axent::daemon {

class DiscoveryScheduler;

class UsbDiscoveryWatcher {
public:
    virtual ~UsbDiscoveryWatcher() = default;
};

// The returned subscription must be destroyed before the scheduler. A null
// result leaves device discovery on its normal periodic schedule.
std::unique_ptr<UsbDiscoveryWatcher> watch_usb_changes(DiscoveryScheduler& scheduler);

} // namespace axent::daemon
