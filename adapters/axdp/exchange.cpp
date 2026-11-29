#include "exchange.hpp"
#include <algorithm>
#include <stdexcept>

namespace axent::axdp {
namespace {
using Json = nlohmann::json;
int nibble(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}
bool word_field(const Json& obj, const char* name) {
    auto it = obj.find(name);
    return it != obj.end() && it->is_number_integer() && *it >= 0 && *it <= 65535;
}
bool valid_hex(const std::string& hex) {
    return hex.size() <= 2 * max_payload_bytes && hex.size() % 2 == 0 &&
           std::all_of(hex.begin(), hex.end(), [](char c) { return nibble(c) >= 0; });
}
bool has_wire_fields(const Json& obj) {
    if (!word_field(obj, "command")) return false;
    auto field = obj.find("payloadHex");
    if (field == obj.end() || !field->is_string()) return false;
    return valid_hex(field->get_ref<const std::string&>());
}
} // namespace

std::vector<std::uint8_t> unhex_payload(const std::string& hex) {
    if (!valid_hex(hex)) throw std::invalid_argument("invalid AXDP hex payload");
    std::vector<std::uint8_t> bytes;
    bytes.reserve(hex.size() / 2);
    for (std::size_t i = 0; i < hex.size(); i += 2)
        bytes.push_back(static_cast<std::uint8_t>((nibble(hex[i]) << 4) | nibble(hex[i + 1])));
    return bytes;
}
std::string hex_payload(const std::uint8_t* bytes, std::size_t size) {
    static constexpr char digits[] = "0123456789abcdef";
    std::string hex(size * 2, '0');
    for (std::size_t i = 0; i < size; ++i) {
        hex[2 * i] = digits[bytes[i] >> 4];
        hex[2 * i + 1] = digits[bytes[i] & 15];
    }
    return hex;
}
bool valid_exchange_request(const Json& request) {
    if (!request.is_object()) return false;
    if (request.contains("api")) {
        if (request.size() != 2 || !request["api"].is_string() || !request.contains("args") ||
            !request["args"].is_object()) return false;
        const auto size = request["api"].get_ref<const std::string&>().size();
        return size > 0 && size <= 512;
    }
    const bool addressed = request.contains("destination");
    return request.size() == (addressed ? 3U : 2U) && has_wire_fields(request) &&
           (!addressed || word_field(request, "destination"));
}
AdapterMethod exchange_method() {
    auto c = std::make_shared<AdapterMethodContract>();
    c->effect = MethodEffect::Write;
    c->idempotent = false;
    c->description = "Exchange one AXDP request for its matching response. Use a wire command and hex "
                     "payload, or a supported SDK API signature and its named arguments.";
    Json word{{"type", "integer"}, {"minimum", 0}, {"maximum", 65535}};
    Json hex{{"type", "string"}, {"maxLength", 2 * max_payload_bytes}, {"pattern", "^([0-9A-Fa-f]{2})*$"}};
    Json wire{{"type", "object"}, {"required", {"command", "payloadHex"}}, {"additionalProperties", false},
              {"properties", {{"command", word}, {"payloadHex", hex}}}};
    c->response_definition = wire;
    wire["properties"]["destination"] = word;
    Json named{{"type", "object"}, {"required", {"api", "args"}}, {"additionalProperties", false},
               {"properties", {{"api", {{"type", "string"}, {"minLength", 1}, {"maxLength", 512}}},
                               {"args", {{"type", "object"}}}}}};
    c->request_definition = {{"type", "object"}, {"oneOf", {std::move(wire), std::move(named)}}};
    c->validate_request = valid_exchange_request;
    c->validate_response = [](const Json& obj) {
        return obj.is_object() && obj.size() == 2 && has_wire_fields(obj);
    };
    return {"axdp.exchange", {}, "AxdpExchange", "AxdpReply", "axdp_reply", std::move(c)};
}
} // namespace axent::axdp
