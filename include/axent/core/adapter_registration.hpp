#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "axent/core/adapter.hpp"

namespace axent {

// A candidate is implemented by the module. An individual device may still
// report NotSupported. Schema identifiers are interpreted in module/version scope.
struct AdapterMethod {
    std::string name;
    std::optional<std::uint16_t> protocol_id;
    std::string request_schema;
    std::string response_schema;
    std::string completion;
};

struct AdapterRegistration {
    std::shared_ptr<Adapter> adapter;
    std::string version;
    std::vector<AdapterMethod> methods;
    std::string binding_source = "adapter_report";
};

struct RegisteredAdapter {
    AdapterMetadata metadata;
    std::string version;
    std::vector<AdapterMethod> methods;
    bool scan_stale = false;
    std::string scan_error;
    std::string binding_source = "adapter_report";
};

} // namespace axent
