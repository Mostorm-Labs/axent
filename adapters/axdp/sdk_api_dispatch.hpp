#pragma once

#include <algorithm>
#include <charconv>
#include <cstdint>
#include <initializer_list>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>

#include <nlohmann/json.hpp>

#define axdp axent_bundled_axdp
#define FbfHelper AxentBundledAxdpFbfHelper
#include "device_accessor_impl.h"
#undef FbfHelper
#undef axdp

namespace axent::axdp::sdk_inputs {
using Json = nlohmann::json;

inline void fields(const Json& args, std::initializer_list<const char*> required) {
    if (!args.is_object() || args.size() != required.size() ||
        !std::all_of(required.begin(), required.end(), [&](const char* key) { return args.contains(key); })) {
        throw std::invalid_argument("args must contain exactly the declared SDK input fields");
    }
}

inline std::int64_t integer(const Json& value, const char* key, std::int64_t low, std::int64_t high) {
    if (value.is_number_unsigned()) {
        const auto n = value.get<std::uint64_t>();
        if (n <= static_cast<std::uint64_t>(high) && (low <= 0 || n >= static_cast<std::uint64_t>(low)))
            return static_cast<std::int64_t>(n);
    } else if (value.is_number_integer()) {
        const auto n = value.get<std::int64_t>();
        if (low <= n && n <= high) return n;
    }
    throw std::invalid_argument(std::string(key) + ": expected an integer in the declared range");
}

inline std::uint64_t decimal(const Json& value, const char* key, std::uint64_t maximum) {
    if (value.is_string()) {
        const auto& text = value.get_ref<const std::string&>();
        std::uint64_t n = 0;
        const auto end = text.data() + text.size();
        const auto parsed = std::from_chars(text.data(), end, n);
        if (parsed.ec == std::errc{} && parsed.ptr == end && n <= maximum &&
            (text.size() == 1 || text[0] != '0')) return n;
    }
    throw std::invalid_argument(std::string(key) + ": expected a decimal string in the declared range");
}

inline std::int64_t enumeration(const Json& value, const char* key, std::initializer_list<std::int64_t> permitted) {
    auto bounds = std::minmax_element(permitted.begin(), permitted.end());
    auto n = integer(value, key, *bounds.first, *bounds.second);
    if (std::find(permitted.begin(), permitted.end(), n) == permitted.end())
        throw std::invalid_argument(std::string(key) + ": unknown SDK enum value");
    return n;
}

inline bool boolean(const Json& value, const char* key) {
    if (!value.is_boolean()) throw std::invalid_argument(std::string(key) + ": expected a boolean");
    return value.get<bool>();
}

inline const std::string& text(const Json& value, const char* key, std::size_t maximum) {
    if (!value.is_string() || value.get_ref<const std::string&>().size() > maximum)
        throw std::invalid_argument(std::string(key) + ": expected a string within the SDK byte limit");
    return value.get_ref<const std::string&>();
}

inline unsigned nibble(char digit, const char* key) {
    if (digit >= '0' && digit <= '9') return digit - '0';
    if (digit >= 'a' && digit <= 'f') return digit - 'a' + 10;
    if (digit >= 'A' && digit <= 'F') return digit - 'A' + 10;
    throw std::invalid_argument(std::string(key) + ": expected hexadecimal byte pairs");
}

inline std::string bytes(const Json& value, const char* key, std::size_t maximum) {
    const auto& hex = text(value, key, maximum * 2);
    if (hex.size() % 2) throw std::invalid_argument(std::string(key) + ": incomplete hexadecimal byte");
    std::string decoded;
    decoded.reserve(hex.size() / 2);
    for (std::size_t i = 0; i < hex.size(); i += 2)
        decoded.push_back(static_cast<char>((nibble(hex[i], key) << 4) | nibble(hex[i + 1], key)));
    return decoded;
}
} // namespace axent::axdp::sdk_inputs

namespace axent::axdp {
inline int dispatch_sdk_api(::axent_bundled_axdp::DeviceAccessorImpl& engine, bool alpha,
                            const std::string& api, const nlohmann::json& args) {
    namespace sdk = ::axent_bundled_axdp;
#include "sdk_api_calls.inc"
    throw std::domain_error("AXDP SDK API unavailable for this device family or exchange mode");
}
} // namespace axent::axdp
