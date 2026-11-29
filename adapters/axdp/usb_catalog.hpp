#pragma once

#include <cstdint>
#include <filesystem>
#include <map>
#include <set>
#include <string>

namespace axent::axdp {
using UsbPair = std::pair<std::uint16_t, std::uint16_t>;
using ModelIndex = std::map<UsbPair, std::set<std::string>>;

class UsbCatalog {
public:
    const ModelIndex& load(const std::filesystem::path& path);

private:
    std::string content_;
    ModelIndex models_;
};
} // namespace axent::axdp
