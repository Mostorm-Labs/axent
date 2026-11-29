#include <algorithm>
#include <iostream>
#include <stdexcept>

#include "axent/adapters/axtp_adapter.hpp"
#include "axent/host/axent_host.hpp"
#include "method_contract.hpp"
#include "controlled_call.hpp"

using namespace axent;
using namespace axent::daemon;

namespace {
void require(bool valid, const char* message)
{
    if (!valid) throw std::runtime_error(message);
}

const AdapterMethod& standard(const std::string& name)
{
    const auto& methods = axtp_device_methods();
    const auto item = std::find_if(methods.begin(), methods.end(), [&](const auto& m) { return m.name == name; });
    if (item == methods.end()) throw std::runtime_error("missing standard method " + name);
    return *item;
}

void run()
{
    const auto fenced = call_report({ControlStatus::Busy, {{"delivery", "not_sent"}, {"retryable", false}}}, true);
    require(!fenced.body.at("error").at("retryable").get<bool>(),
            "an unconfirmed native opcode fence must not invite another write");
    RegisteredAdapter adapter;
    adapter.metadata.name = "axtp";
    adapter.metadata.available = true;
    adapter.version = std::string(control::protocol_spec_version());
    adapter.binding_source = "axtp_hid_selector";
    const auto& info = standard("device.getInfo");
    const auto described = describe_method(adapter, info);
    require(described.at("callable") && described.at("idempotent") &&
            described.at("sideEffect") == "read", "wrong default info policy");
    require(described.at("responseSchema").at("definitions").contains("DeviceProduct"),
            "schema missing transitively referenced types");
    require(!described.at("description").get<std::string>().empty(), "missing method help");
    require(!method_summary(adapter, info).contains("responseSchema"), "list should contain schema names only");
    require(valid_method_payload(info, control::PayloadRole::Request, nlohmann::json::object()) &&
            !valid_method_payload(info, control::PayloadRole::Response, nlohmann::json::object()),
            "published method validators");
    const auto& interfaces = standard("network.getInterfaces");
    require(!control::validate_payload(interfaces.name, control::PayloadRole::Response,
                                       {{"interfaces", nlohmann::json::array()}}),
            "pinned codec changed; review its legacy array support");
    require(!method_callable(interfaces, true) &&
            method_summary(adapter, interfaces).at("unavailableReason") == "unsupported_schema",
            "catalog must not promise a method whose required result the pinned codec cannot validate");
    const auto& pairing = standard("device.getPairingCode");
    require(!method_callable(pairing) && method_callable(pairing, true),
            "refreshing a pairing code has a side effect");
    require(!method_callable(standard("firmware.beginUpdate"), true), "maintenance lease must be respected");

    AxentHost host;
    require(host.start(), "start mock");
    auto candidates = host.candidate_methods("endpoint/mock-primary");
    const auto status = std::find_if(candidates.begin(), candidates.end(),
                                     [](const auto& m) { return m.name == "status.get"; });
    require(status != candidates.end() && method_callable(*status) &&
            valid_method_payload(*status, control::PayloadRole::Response, {{"health", "ok"}}) &&
            !valid_method_payload(*status, control::PayloadRole::Response, {{"health", 0}}),
            "mock read must supply its own callable schema");
    AdapterMethod vendor{"meter.read", {}, "Query", "Reading", "reply"};
    require(!method_callable(vendor), "legacy method lacks a callable contract");
    auto contract = std::make_shared<AdapterMethodContract>();
    contract->effect = MethodEffect::Read;
    contract->request_definition = {{"type", "object"}, {"maxProperties", 0}};
    contract->response_definition = {{"type", "object"}, {"required", {"reading"}}};
    contract->validate_request = [](const auto& value) { return value.is_object() && value.empty(); };
    contract->validate_response = [](const auto& value) { return value.contains("reading"); };
    vendor.contract = contract;
    require(method_callable(vendor) && valid_method_payload(vendor, control::PayloadRole::Response, {{"reading", 0}}),
            "out-of-tree module owns schema and validates result");
    for (const auto* name : {"devices.list", "firmware.update", "axent.listDevices"}) {
        auto reserved = vendor;
        reserved.name = name;
        require(!method_callable(reserved, true), "reserved Host operations must not be tunneled");
    }
    contract->validate_response = {};
    require(!method_callable(vendor), "incomplete contract must not be publicly executable");
}
}

int main()
{
    try { run(); }
    catch (const std::exception& error) { std::cerr << error.what() << '\n'; return 1; }
}
