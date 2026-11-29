#include "method_contract.hpp"

#include <algorithm>
#include <set>
#include <string_view>

#include "core/protocol/generated/axtp_method_registry_generated.h"
#include "core/protocol/generated/schema_json_facts.hpp"

namespace axent::daemon {
namespace {

using Json = nlohmann::json;

// The pinned SchemaObjectCodec accepts arrays with an "array" item descriptor.
// Some generated fields still specify the item as "schema" alone. Preserve
// the wire facts and expose the validation limit in the directory.
bool unsupported_array(const Json& field)
{
    return field.at("type") == "array" && !field.contains("array");
}

bool usable_schema(const std::string& name)
{
    static const auto unusable = [] {
        std::set<std::string> result;
        const auto& facts = axtp::generated::schemaJsonFacts();
        std::size_t previous;
        do {
            previous = result.size();
            for (const auto& schema : facts.items()) {
                for (const auto& field : schema.value().at("fields")) {
                    if (!field.value("required", false)) continue;
                    const auto type = field.at("type").get<std::string>();
                    if (unsupported_array(field) || result.count(type) ||
                        (type == "object" && result.count(field.value("schema", "")))) {
                        result.insert(schema.key());
                        break;
                    }
                }
            }
        } while (result.size() != previous);
        return result;
    }();
    return axtp::generated::schemaJsonFacts().contains(name) && !unusable.count(name);
}

void collect_definition(const std::string& name, const Json& facts, Json& definitions)
{
    if (definitions.contains(name) || !facts.contains(name)) return;
    const auto& definition = facts.at(name);
    definitions[name] = definition;
    for (auto& field : definitions.at(name).at("fields")) {
        if (unsupported_array(field)) field["codecSupported"] = false;
    }
    for (const auto& field : definition.at("fields")) {
        collect_definition(field.at("type"), facts, definitions);
        if (field.contains("schema")) collect_definition(field.at("schema"), facts, definitions);
        if (field.contains("array")) {
            const auto& item = field.at("array");
            collect_definition(item.value("itemSchema", item.value("itemType", "")), facts, definitions);
        }
        if (field.contains("variants")) {
            for (const auto& value : field.at("variants").at("mapping")) collect_definition(value, facts, definitions);
        }
    }
}

Json protocol_definition(const std::string& name)
{
    Json definitions = Json::object();
    collect_definition(name, axtp::generated::schemaJsonFacts(), definitions);
    return {{"name", name}, {"definitions", std::move(definitions)}};
}

const char* effect_name(MethodEffect effect)
{
    switch (effect) {
    case MethodEffect::Read: return "read";
    case MethodEffect::Write: return "write";
    case MethodEffect::Maintenance: return "maintenance";
    case MethodEffect::Unspecified: return "unspecified";
    }
    return "unspecified";
}

std::string protocol_description(const std::string& name)
{
    static constexpr std::pair<std::string_view, std::string_view> descriptions[] = {
#include "axent_method_descriptions.inc"
    };
    const auto found = std::find_if(std::begin(descriptions), std::end(descriptions),
                                    [&](const auto& row) { return row.first == name; });
    return found == std::end(descriptions) ? std::string{} : std::string(found->second);
}

bool has_payload_contract(const AdapterMethod& method)
{
    const auto& c = method.contract;
    return standard_method_contract(method) || (c && c->request_definition.is_object() && c->response_definition.is_object() &&
                                        c->validate_request && c->validate_response);
}

} // namespace

bool standard_method_contract(const AdapterMethod& method)
{
    if (!method.protocol_id) return false;
    return std::any_of(std::begin(axtp::kMethodRegistry), std::end(axtp::kMethodRegistry), [&](const auto& row) {
        return method.protocol_id == row.id && method.name == row.name &&
               method.request_schema == row.request_schema && method.response_schema == row.response_schema;
    });
}

bool method_schema_supported(const AdapterMethod& method)
{
    if (standard_method_contract(method)) return usable_schema(method.request_schema) && usable_schema(method.response_schema);
    return has_payload_contract(method);
}

bool method_callable(const AdapterMethod& method, bool allow_writes)
{
    if (method.name.rfind("axent.", 0) == 0 || method.name == "devices.list" ||
        method.name == "firmware.update" || method.name == "firmware.beginUpdate" ||
        method.name == "firmware.finishUpdate") return false;
    if (!method.contract || !method_schema_supported(method)) return false;
    return method.contract->effect == MethodEffect::Read ||
           (allow_writes && method.contract->effect == MethodEffect::Write);
}

bool valid_method_payload(const AdapterMethod& method, control::PayloadRole role, const Json& value)
{
    if (!value.is_object() || role == control::PayloadRole::Event) return false;
    if (standard_method_contract(method)) return control::validate_payload(method.name, role, value);
    if (!method.contract) return false;
    const auto& validate = role == control::PayloadRole::Request ? method.contract->validate_request
                                                                : method.contract->validate_response;
    return validate && validate(value);
}

Json method_summary(const RegisteredAdapter& adapter, const AdapterMethod& method, bool allow_writes)
{
    const auto& c = method.contract;
    const auto effect = c ? c->effect : MethodEffect::Unspecified;
    std::string permission = "unavailable";
    if (effect == MethodEffect::Read) permission = "device.read";
    if (effect == MethodEffect::Write) permission = "device.write";
    if (effect == MethodEffect::Maintenance) permission = "device.maintenance";
    Json summary{{"adapter", adapter.metadata.name}, {"version", adapter.version}, {"bindingSource", adapter.binding_source},
            {"name", method.name}, {"protocolId", method.protocol_id ? Json(*method.protocol_id) : Json(nullptr)},
            {"completion", method.completion}, {"scope", "device"}, {"permission", permission},
            {"callable", adapter.metadata.available && method_callable(method, allow_writes)},
            {"sideEffect", effect_name(effect)}, {"idempotent", c && c->idempotent ? Json(*c->idempotent) : Json(nullptr)},
            {"requestSchemaName", method.request_schema}, {"responseSchemaName", method.response_schema}};
    if (standard_method_contract(method) && !method_schema_supported(method))
        summary["unavailableReason"] = "unsupported_schema";
    return summary;
}

Json describe_method(const RegisteredAdapter& adapter, const AdapterMethod& method, bool allow_writes)
{
    auto result = method_summary(adapter, method, allow_writes);
    const auto& c = method.contract;
    if (standard_method_contract(method)) {
        result["schemaFormat"] = "axtp-object-v1";
        result["description"] = protocol_description(method.name);
        result["requestSchema"] = protocol_definition(method.request_schema);
        result["responseSchema"] = protocol_definition(method.response_schema);
    } else {
        result["schemaFormat"] = has_payload_contract(method) ? Json("json-schema") : Json(nullptr);
        result["description"] = c ? c->description : "";
        result["requestSchema"] = c ? c->request_definition : Json(nullptr);
        result["responseSchema"] = c ? c->response_definition : Json(nullptr);
    }
    return result;
}

} // namespace axent::daemon
