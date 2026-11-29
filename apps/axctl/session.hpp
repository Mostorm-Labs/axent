#pragma once

#include <chrono>
#include <functional>
#include <iosfwd>
#include <optional>
#include <string>

#include <nlohmann/json.hpp>
#include "axent/client/client.hpp"

namespace axent::cli {

inline constexpr std::size_t max_input_bytes = 1024 * 1024;

nlohmann::json parse_input_json(const std::string& text);
nlohmann::json error_json(const client::Result& failure);
client::Result invalid_argument(std::string message);

using SessionCall = std::function<client::Result(const std::string&, const std::string&,
                                                  const std::string&, std::chrono::milliseconds,
                                                  const std::optional<std::string>&)>;
int run_session(const SessionCall& call, std::chrono::milliseconds timeout,
                std::istream& input, std::ostream& output, std::ostream& diagnostics);

} // namespace axent::cli
