#pragma once

#include <filesystem>
#include "axent/core/adapter_registration.hpp"

namespace axent {

// Discover AXDP candidates from the configured USB VID/PID catalog.
// The selected interface opens on the first call and uses the bundled AXDP SDK.
AdapterRegistration make_axdp_usb_registration(const std::filesystem::path& devices_csv);

} // namespace axent
