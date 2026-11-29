#include "discovery.hpp"

#include <algorithm>
#include <charconv>
#include <cstdint>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

namespace axent::daemon {
namespace {

std::string_view trim(std::string_view text)
{
    const auto first = text.find_first_not_of(" \t\r");
    if (first == text.npos) return {};
    return text.substr(first, text.find_last_not_of(" \t\r") - first + 1);
}

std::string_view without_comment(std::string_view line)
{
    char quote = 0;
    for (std::size_t i = 0; i < line.size(); ++i) {
        const char ch = line[i];
        if (quote == '"' && ch == '\\') ++i;
        else if (quote != 0 && ch == quote) quote = 0;
        else if (!quote && (ch == '"' || ch == '\'')) quote = ch;
        else if (!quote && ch == '#') return line.substr(0, i);
    }
    return line;
}

std::chrono::milliseconds scan_interval(std::string_view value)
{
    if (!value.empty() && value.front() == '+') value.remove_prefix(1);
    std::string digits;
    for (std::size_t i = 0; i < value.size(); ++i) {
        const char ch = value[i];
        if (ch >= '0' && ch <= '9') digits += ch;
        else if (ch != '_' || !i || i + 1 == value.size() || value[i - 1] == '_')
            throw std::runtime_error("expected a positive decimal scan_interval_ms");
    }
    int milliseconds = 0;
    const auto parsed = std::from_chars(digits.data(), digits.data() + digits.size(), milliseconds);
    if (parsed.ec != std::errc{} || milliseconds < 1 || digits.front() == '0') {
        throw std::runtime_error("scan_interval_ms must be a positive decimal integer within int range");
    }
    return std::chrono::milliseconds(milliseconds);
}

std::filesystem::path config_path(std::string_view value)
{
    if (value.size() < 2 || (value.front() != '\'' && value.front() != '"') ||
        value.back() != value.front()) {
        throw std::runtime_error("setting requires a quoted path");
    }
    const auto quote = value.front();
    value = value.substr(1, value.size() - 2);
    std::string path;
    for (std::size_t i = 0; i < value.size(); ++i) {
        const char ch = value[i];
        if (ch == quote || (static_cast<unsigned char>(ch) < 32 && ch != '\t') || ch == 127)
            throw std::runtime_error("invalid character in configured path");
        if (quote == '\'' || ch != '\\') {
            path += ch;
            continue;
        }
        if (++i == value.size()) throw std::runtime_error("incomplete escape in configured path");
        switch (value[i]) {
        case '"': path += '"'; break;
        case '\\': path += '\\'; break;
        case 'b': path += '\b'; break;
        case 't': path += '\t'; break;
        case 'n': path += '\n'; break;
        case 'f': path += '\f'; break;
        case 'r': path += '\r'; break;
        case 'u':
        case 'U': {
            const std::size_t length = value[i] == 'u' ? 4 : 8;
            const auto hex = value.substr(i + 1, length);
            std::uint32_t scalar = 0;
            const auto end = hex.data() + hex.size();
            const auto parsed = std::from_chars(hex.data(), end, scalar, 16);
            if (hex.size() != length || parsed.ec != std::errc{} || parsed.ptr != end ||
                scalar == 0 || scalar > 0x10ffff || (scalar >= 0xd800 && scalar <= 0xdfff)) {
                throw std::runtime_error("invalid Unicode escape in configured path");
            }
            path += std::filesystem::path(std::u32string(1, static_cast<char32_t>(scalar))).u8string();
            i += length;
            break;
        }
        default: throw std::runtime_error("invalid escape in configured path");
        }
    }
    if (path.empty()) throw std::runtime_error("configured path must not be empty");
    return std::filesystem::u8path(path);
}

} // namespace

DiscoveryConfig load_discovery_config(const std::filesystem::path& path)
{
    std::ifstream input(path);
    if (!input) throw std::runtime_error("cannot open discovery config " + path.u8string());
    DiscoveryConfig config;
    bool interval_set = false;
    std::string section;
    std::string line;
    std::size_t number = 0;
    try {
        while (std::getline(input, line)) {
            ++number;
            if (number == 1 && line.compare(0, 3, "\xef\xbb\xbf") == 0) line.erase(0, 3);
            const auto text = trim(without_comment(line));
            if (text.empty()) continue;
            if (text.front() == '[') {
                if (text.back() != ']') throw std::runtime_error("unterminated table header");
                section = trim(text.substr(1, text.size() - 2));
                continue;
            }
            const auto assignment = text.find('=');
            if (section != "discovery" && section != "discovery.axdp" && section != "routing") continue;
            if (assignment == text.npos) throw std::runtime_error("expected key = value");
            const auto key = trim(text.substr(0, assignment));
            const auto value = trim(text.substr(assignment + 1));
            if (section == "discovery" && key == "scan_interval_ms") {
                if (interval_set) throw std::runtime_error("duplicate scan_interval_ms");
                config.scan_interval = scan_interval(value);
                interval_set = true;
            } else if ((section == "discovery.axdp" && key == "devices_csv") ||
                       (section == "routing" && key == "devices_file")) {
                auto& destination = section == "routing" ? config.device_groups_file : config.axdp_devices_csv;
                if (!destination.empty()) throw std::runtime_error("duplicate " + std::string(key));
                destination = (std::filesystem::absolute(path).parent_path() / config_path(value)).lexically_normal();
            } else {
                throw std::runtime_error("unknown discovery setting " + std::string(key));
            }
        }
    } catch (const std::runtime_error& error) {
        throw std::runtime_error(path.u8string() + ":" + std::to_string(number) + ": " + error.what());
    }
    if (input.bad()) throw std::runtime_error("failed to read discovery config " + path.u8string());
    return config;
}

DiscoveryScheduler::DiscoveryScheduler(std::chrono::milliseconds interval, std::function<void()> scan,
                                       InitialScan initial)
{
    if (interval.count() <= 0 || !scan) {
        throw std::invalid_argument("discovery requires a positive interval and a scan callback");
    }
    worker_ = std::thread([this, interval, scan = std::move(scan), initial] {
        using Clock = std::chrono::steady_clock;
        std::unique_lock<std::mutex> lock(mutex_);
        auto next = Clock::now();
        if (initial == InitialScan::AlreadyCompleted) next += interval;
        while (!stopping_) {
            const auto deadline = std::min(next, requested_scan_.value_or(next));
            if (Clock::now() < deadline) {
                changed_.wait_until(lock, deadline);
                continue;
            }
            requested_scan_.reset();
            lock.unlock();
            try {
                scan();
            } catch (const std::exception& error) {
                std::cerr << "axentd: discovery scan failed: " << error.what() << '\n';
            } catch (...) {
                std::cerr << "axentd: discovery scan failed\n";
            }
            lock.lock();
            next = Clock::now() + interval;
        }
    });
}

DiscoveryScheduler::~DiscoveryScheduler()
{
    stop();
}

void DiscoveryScheduler::request_scan()
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (stopping_ || requested_scan_) return;
    // Composite USB devices can publish multiple notifications at once. Use
    // a fixed window from the first signal, so continual churn cannot starve
    // discovery. Signals received during a scan survive until the next round.
    requested_scan_ = std::chrono::steady_clock::now() + std::chrono::milliseconds(30);
    changed_.notify_one();
}

void DiscoveryScheduler::stop()
{
    std::call_once(stop_once_, [this] {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            stopping_ = true;
        }
        changed_.notify_one();
        worker_.join();
    });
}

} // namespace axent::daemon
