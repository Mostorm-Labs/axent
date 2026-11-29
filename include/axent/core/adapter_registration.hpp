#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "axent/core/adapter.hpp"

namespace axent {

enum class MethodEffect { Unspecified, Read, Write, Maintenance };

// Provider-owned information for callers outside the Host. Standard AXTP
// methods use the pinned registry and codec. An extension supplies both JSON
// Schema documents and matching validators for its own payloads.
struct AdapterMethodContract {
    std::string description;
    MethodEffect effect = MethodEffect::Unspecified;
    std::optional<bool> idempotent;
    nlohmann::json request_definition;
    nlohmann::json response_definition;
    std::function<bool(const nlohmann::json&)> validate_request;
    std::function<bool(const nlohmann::json&)> validate_response;
};

// A candidate is implemented by the module. An individual device may still
// report NotSupported. Schema identifiers are interpreted in module/version scope.
struct AdapterMethod {
    std::string name;
    std::optional<std::uint16_t> protocol_id;
    std::string request_schema;
    std::string response_schema;
    std::string completion;
    std::shared_ptr<const AdapterMethodContract> contract{};
};

struct AdapterRegistration {
    std::shared_ptr<Adapter> adapter;
    std::string version;
    std::vector<AdapterMethod> methods;
    std::string binding_source = "adapter_report";
    // Final Host lease for this provider-local device was released or the Host
    // was stopped. The callback can close a cached native control handle.
    std::function<void(const std::string&)> release_control_binding{};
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
