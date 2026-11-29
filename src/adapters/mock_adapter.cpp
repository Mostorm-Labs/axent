#include "axent/adapters/mock_adapter.hpp"

#include <sstream>

#include "axent/core/json.hpp"

namespace axent {

AdapterMethod MockAdapter::local_method(const std::string& name)
{
    using Json = nlohmann::json;
    AdapterMethod result{name, {}, {}, {}, "adapter_result"};
    auto contract = std::make_shared<AdapterMethodContract>();
    result.contract = contract;
    if (name == "firmware.update") {
        contract->effect = MethodEffect::Maintenance;
        return result;
    }
    Json fields;
    if (name == "status.get") {
        result.response_schema = "MockStatus";
        contract->description = "Read the simulated device health.";
        fields = {{"health", "string"}};
    } else if (name == "identity.get") {
        result.response_schema = "MockIdentity";
        contract->description = "Read the simulated device serial number and model.";
        fields = {{"serialNumber", "string"}, {"model", "string"}};
    } else if (name == "stream.flowControl.get") {
        result.response_schema = "MockFlowControl";
        contract->description = "Read the simulated stream's pause state and dropped-frame count.";
        fields = {{"paused", "boolean"}, {"dropped", "integer"}};
    } else {
        return result;
    }
    result.request_schema = "Empty";
    contract->effect = MethodEffect::Read;
    contract->idempotent = true;
    contract->request_definition = {{"type", "object"}, {"maxProperties", 0}};
    contract->validate_request = [](const Json& value) { return value.is_object() && value.empty(); };
    Json properties = Json::object(), required = Json::array();
    for (const auto& field : fields.items()) {
        properties[field.key()] = {{"type", field.value()}};
        required.push_back(field.key());
    }
    contract->response_definition = {{"type", "object"}, {"properties", properties}, {"required", required}};
    contract->validate_response = [fields](const Json& value) {
        if (!value.is_object()) return false;
        for (const auto& field : fields.items()) {
            const auto item = value.find(field.key());
            if (item == value.end() ||
                (field.value() == "string" && !item->is_string()) ||
                (field.value() == "boolean" && !item->is_boolean()) ||
                (field.value() == "integer" && !item->is_number_integer())) return false;
        }
        return true;
    };
    return result;
}

AdapterMetadata MockAdapter::metadata() const
{
    return {"mock", "Mock Adapter", true, ""};
}

std::vector<Capability> MockAdapter::capabilities() const
{
    return {
        {"mock.identity", "mock", true, "", {{"identity.get", RiskLevel::Safe, false, false}}, {"identity.changed"}},
        {"mock.status", "mock", true, "", {{"status.get", RiskLevel::Safe, false, false}}, {"status.changed"}},
        {"mock.firmware", "mock", true, "", {{"firmware.update", RiskLevel::Dangerous, true, true}}, {"firmware.progress"}},
        {"mock.stream",
         "mock",
         true,
         "",
         {{"stream.flowControl.get", RiskLevel::Safe, false, false}},
         {"stream.flowControl.changed"}},
        {"device.info", "mock", true, "", {{"device.getInfo", RiskLevel::Safe, false, false}}, {}},
    };
}

std::vector<DeviceSnapshot> MockAdapter::discover()
{
    DeviceSnapshot device;
    device.id = "mock-device-001";
    device.endpoint_id = "endpoint/mock-primary";
    device.adapter = "mock";
    device.identity.vendor = "Mostorm";
    device.identity.model = "MockCam";
    device.identity.serial_number = "MOCK001";
    device.identity.firmware_version = "mock-fw-1.0.0";
    device.identity.hardware_version = "mock-hw-revA";
    device.connection.online = true;
    device.connection.transport = "mock";
    device.connection.last_change_reason = "mock-discovered";
    device.status.health = "ok";
    return {device};
}

ControlResult MockAdapter::call(const std::string& device_id, const std::string& method, const nlohmann::json&)
{
    return call_async(device_id, method, {})->wait();
}

ControlOperationPtr MockAdapter::call_async(
    const std::string& device_id,
    const std::string& method,
    const nlohmann::json&,
    ControlCallOptions)
{
    if (device_id != "mock-device-001") {
        return make_completed_control_operation(
            {ControlStatus::NotFound, {{"error", "device not found"}}});
    }
    if (method == "status.get") {
        return make_completed_control_operation(
            {ControlStatus::Ok, {{"health", "ok"}}});
    }
    if (method == "identity.get") {
        return make_completed_control_operation(
            {ControlStatus::Ok,
             {{"serialNumber", "MOCK001"}, {"model", "MockCam"}}});
    }
    if (method == "device.info") {
        return make_completed_control_operation(
            {ControlStatus::Ok, to_json(discover().front())});
    }
    if (method == "device.getInfo") {
        const auto device = discover().front();
        return make_completed_control_operation(
            {ControlStatus::Ok,
             {{"identity", {{"deviceId", device.id}, {"serialNumber", device.identity.serial_number}}},
              {"product", {{"brand", device.identity.vendor}, {"productType", "cameraDevice"},
                           {"model", device.identity.model}}}}});
    }
    if (method == "stream.flowControl.get") {
        return make_completed_control_operation(
            {ControlStatus::Ok, {{"paused", false}, {"dropped", 0}}});
    }
    return make_completed_control_operation(
        {ControlStatus::NotFound, {{"error", "method not found"}}});
}

ControlResult MockAdapter::start_firmware_update(const std::string& device_id, const std::string& file_path)
{
    if (device_id != "mock-device-001") {
        return {ControlStatus::NotFound, {{"error", "device not found"}}};
    }

    std::ostringstream task_id;
    task_id << "fw-mock-" << next_task_id_++;
    return {ControlStatus::Accepted, {{"taskId", task_id.str()}, {"file", file_path}, {"state", "queued"}}};
}

} // namespace axent
