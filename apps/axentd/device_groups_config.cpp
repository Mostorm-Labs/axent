#include "device_groups_config.hpp"

#include <algorithm>
#include <fstream>
#include <set>
#include <stdexcept>
#include <string_view>
#include <nlohmann/json.hpp>

namespace axent::daemon {
namespace {

using Json = nlohmann::json;

void check_keys(const Json& object, std::initializer_list<std::string_view> allowed)
{
    if (!object.is_object()) throw std::runtime_error("expected an object");
    for (const auto& [key, unused] : object.items()) {
        if (std::find(allowed.begin(), allowed.end(), key) == allowed.end()) {
            throw std::runtime_error("unknown routing field " + key);
        }
    }
}

} // namespace

std::vector<DeviceGroup> load_device_groups(const std::filesystem::path& file)
{
    std::ifstream input(file, std::ios::binary);
    if (!input) throw std::runtime_error("cannot open device routing file " + file.u8string());
    try {
        std::vector<std::set<std::string>> keys;
        const auto config = Json::parse(input, [&](int, Json::parse_event_t event, Json& value) {
            if (event == Json::parse_event_t::object_start) keys.emplace_back();
            if (event == Json::parse_event_t::key && !keys.back().insert(value.get<std::string>()).second)
                throw std::runtime_error("duplicate routing field " + value.get<std::string>());
            if (event == Json::parse_event_t::object_end) keys.pop_back();
            return true;
        });
        check_keys(config, {"devices"});
        const auto& devices = config.at("devices");
        if (!devices.is_array()) throw std::runtime_error("devices must be an array");
        std::vector<DeviceGroup> groups;
        for (const auto& item : devices) {
            check_keys(item, {"endpointId", "bindings", "preferredAdapters"});
            DeviceGroup group;
            group.endpoint_id = item.at("endpointId").get<std::string>();
            const auto& bindings = item.at("bindings");
            if (!bindings.is_array()) throw std::runtime_error("bindings must be an array");
            for (const auto& binding : bindings) {
                check_keys(binding, {"adapter", "deviceId"});
                group.bindings.push_back({binding.at("adapter").get<std::string>(),
                                          binding.at("deviceId").get<std::string>()});
            }
            if (item.contains("preferredAdapters")) {
                const auto& preferences = item.at("preferredAdapters");
                if (!preferences.is_object()) throw std::runtime_error("preferredAdapters must be an object");
                group.preferred_adapters = preferences.get<std::map<std::string, std::string>>();
            }
            groups.push_back(std::move(group));
        }
        return groups;
    } catch (const std::exception& error) {
        throw std::runtime_error(file.u8string() + ": " + error.what());
    }
}

} // namespace axent::daemon
