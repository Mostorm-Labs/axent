#include "usb_discovery_watcher.hpp"

#ifdef AXENTD_HAS_IOKIT_HOTPLUG
#include "discovery.hpp"

#include <IOKit/IOKitLib.h>
#include <IOKit/usb/IOUSBHostFamilyDefinitions.h>
#include <dispatch/dispatch.h>

namespace axent::daemon {
namespace {

bool drain(io_iterator_t devices)
{
    bool found = false;
    while (const auto device = IOIteratorNext(devices)) {
        IOObjectRelease(device);
        found = true;
    }
    return found;
}

class MacUsbWatcher final : public UsbDiscoveryWatcher {
public:
    explicit MacUsbWatcher(DiscoveryScheduler& scheduler) : scheduler_(scheduler) {}

    bool start()
    {
        queue_ = dispatch_queue_create("axentd.usb-discovery", DISPATCH_QUEUE_SERIAL);
        port_ = IONotificationPortCreate(MACH_PORT_NULL);
        if (!queue_ || !port_) return false;
        if (!subscribe(kIOFirstMatchNotification, added_) ||
            !subscribe(kIOTerminatedNotification, removed_)) return false;
        IONotificationPortSetDispatchQueue(port_, queue_);
        return true;
    }

    ~MacUsbWatcher() override
    {
        if (port_) IONotificationPortSetDispatchQueue(port_, nullptr);
        // Wait out an already-executing notification before releasing its
        // iterator and the callback's reference to the scheduler.
        if (queue_) dispatch_sync_f(queue_, nullptr, [](void*) {});
        if (added_) IOObjectRelease(added_);
        if (removed_) IOObjectRelease(removed_);
        if (port_) IONotificationPortDestroy(port_);
        if (queue_) dispatch_release(queue_);
    }

private:
    bool subscribe(const char* notification, io_iterator_t& iterator)
    {
        auto matching = IOServiceMatching(kIOUSBHostDeviceClassName);
        if (!matching) return false;
        // IOServiceAddMatchingNotification consumes matching. Draining the
        // initial iterator arms it without treating existing devices as new.
        if (IOServiceAddMatchingNotification(port_, notification, matching, on_change,
                                             this, &iterator) != KERN_SUCCESS) return false;
        drain(iterator);
        return true;
    }

    static void on_change(void* context, io_iterator_t iterator)
    {
        if (drain(iterator)) static_cast<MacUsbWatcher*>(context)->scheduler_.request_scan();
    }

    DiscoveryScheduler& scheduler_;
    dispatch_queue_t queue_ = nullptr;
    IONotificationPortRef port_ = nullptr;
    io_iterator_t added_ = IO_OBJECT_NULL;
    io_iterator_t removed_ = IO_OBJECT_NULL;
};

} // namespace

std::unique_ptr<UsbDiscoveryWatcher> watch_usb_changes(DiscoveryScheduler& scheduler)
{
    auto watcher = std::make_unique<MacUsbWatcher>(scheduler);
    if (!watcher->start()) return nullptr;
    return watcher;
}

} // namespace axent::daemon
#else
namespace axent::daemon {

std::unique_ptr<UsbDiscoveryWatcher> watch_usb_changes(DiscoveryScheduler&)
{
    return nullptr;
}

} // namespace axent::daemon
#endif
