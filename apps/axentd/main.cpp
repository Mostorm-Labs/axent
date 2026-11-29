#include <atomic>
#include <charconv>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <map>
#include <optional>
#include <iostream>
#include <stdexcept>
#include <string_view>
#include <thread>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

#include "device_info_control.hpp"
#include "discovery.hpp"
#include "device_groups_config.hpp"
#include "usb_discovery_watcher.hpp"
#ifdef AXENTD_HAS_AXDP_USB
#include "axent/adapters/axdp_usb.hpp"
#include "hidapi/hid_discovery_round.hpp"
#endif

#include "axent/cli/options.hpp"
#include "axent/control/control_plane.hpp"
#include "axent/control/websocket_server.hpp"
#include "axent/host/axent_host.hpp"
#include "axent/logging/logger.hpp"
#include "axent/version.hpp"

namespace {

std::atomic<bool> running{true};

void stop_signal(int)
{
    running.store(false);
}

void print_product_version(std::ostream& out)
{
    out << axent::product_name() << ' ' << axent::version() << '\n';
}

axent::LogConfig make_log_config(const axent::AxentdCliOptions& options)
{
    axent::LogConfig config;
    config.minimum_level = options.common.log_level;
    config.console_enabled = options.foreground;
    config.file_enabled = options.common.log_enabled;
    config.directory = options.common.log_dir;
    config.file_prefix = options.common.log_file;
    return config;
}

struct DeviceControlOptions {
    std::filesystem::path config_file;
    bool axtp_ws = false;
    bool on_demand = false;
    bool system_service = false;
    bool allow_device_writes = false;
    std::chrono::milliseconds idle_timeout{60000};
    std::chrono::milliseconds session_idle{30000};
};

#ifdef _WIN32
// IXWebSocket enables SO_REUSEADDR. Winsock can admit a second listener on
// that address, so cooperating services also keep an endpoint-scoped handle.
class EndpointInstance {
public:
    bool acquire(const std::string& address, int port)
    {
        const auto family = address == "::1" ? L"v6-" : L"v4-";
        const auto name = std::wstring(L"Global\\Axent-AXTP-") + family + std::to_wstring(port);
        handle_ = CreateMutexW(nullptr, FALSE, name.c_str());
        return handle_ != nullptr && GetLastError() != ERROR_ALREADY_EXISTS;
    }

    ~EndpointInstance()
    {
        if (handle_) CloseHandle(handle_);
    }

private:
    HANDLE handle_ = nullptr;
};
#endif

// Keep the existing management-mode parser and its defaults intact.
axent::CliParseResult<axent::AxentdCliOptions> parse_options(int argc, char** argv, DeviceControlOptions& control)
{
    std::vector<char*> arguments{argv[0]};
    bool explicit_bind = false;
    bool explicit_port = false;
    bool ephemeral_port = false;
    bool explicit_idle = false;
    bool explicit_session_idle = false;
    auto error = [](std::string message) {
        return axent::CliParseResult<axent::AxentdCliOptions>{
            axent::CliParseStatus::Error, {}, std::move(message)};
    };
    for (int i = 1; i < argc; ++i) {
        const std::string_view token = argv[i];
        if (token == "--config") {
            if (!control.config_file.empty() || ++i == argc || !argv[i][0]) {
                return error("expected one path for --config");
            }
            control.config_file = argv[i];
            continue;
        }
        if (token == "--control") {
            if (control.axtp_ws || i + 1 >= argc || std::string_view(argv[i + 1]) != "axtp-ws") {
                return error("expected --control axtp-ws exactly once");
            }
            control.axtp_ws = true;
            ++i;
            continue;
        }
        if (token == "--allow-device-writes") {
            control.allow_device_writes = true;
            continue;
        }
        if (token == "--on-demand" || token == "--system-service") {
            bool& enabled = token == "--on-demand" ? control.on_demand : control.system_service;
            if (enabled) return error("repeated " + std::string(token));
            enabled = true;
            continue;
        }
        if (token == "--idle-timeout-ms" || token == "--session-idle-ms") {
            const bool process_idle = token == "--idle-timeout-ms";
            bool& specified = process_idle ? explicit_idle : explicit_session_idle;
            if (specified || ++i == argc) return error("expected one value for " + std::string(token));
            specified = true;
            std::string_view value = argv[i];
            int ms = 0;
            const auto end = value.data() + value.size();
            const auto parsed = std::from_chars(value.data(), end, ms);
            if (parsed.ec != std::errc{} || parsed.ptr != end || ms <= 0) {
                return error("expected positive integer milliseconds for " + std::string(token));
            }
            (process_idle ? control.idle_timeout : control.session_idle) = std::chrono::milliseconds(ms);
            continue;
        }
        if (token == "--bind") {
            explicit_bind = true;
        } else if (token == "--port") {
            explicit_port = true;
            ephemeral_port = i + 1 < argc && std::string_view(argv[i + 1]) == "0";
            if (ephemeral_port) {
                // The shared legacy parser accepts positive ports only.
                ++i;
                continue;
            }
        }
        arguments.push_back(argv[i]);
    }
    if (!control.axtp_ws) {
        if (control.on_demand || control.system_service || control.allow_device_writes || explicit_idle || explicit_session_idle) {
            return error("device service options require --control axtp-ws");
        }
        return axent::parse_axentd_cli(static_cast<int>(arguments.size()), arguments.data());
    }
    auto parsed = axent::parse_axentd_cli(static_cast<int>(arguments.size()), arguments.data());
    if (parsed.status == axent::CliParseStatus::Ok) {
        if ((control.on_demand && control.system_service) ||
            (parsed.options.foreground && (control.on_demand || control.system_service))) {
            return error("select one of --on-demand, --system-service or --foreground");
        }
        if (!explicit_bind) {
            parsed.options.bind_host = "127.0.0.1";
        }
        if (parsed.options.bind_host != "127.0.0.1" && parsed.options.bind_host != "::1") {
            return error("axtp-ws requires a loopback bind address");
        }
        if (ephemeral_port) {
            parsed.options.port = 0;
        } else if (!explicit_port) {
            parsed.options.port = 6061;
        }
    }
    return parsed;
}

std::string usage()
{
    return axent::axentd_usage() +
        "  --config <file>          Load discovery and device routing settings (TOML)\n"
        "  --control axtp-ws        Serve AXTP on loopback (default port 6061, 0 for automatic)\n"
        "  --on-demand              Exit after all clients and work have been idle\n"
        "  --allow-device-writes    Enable registered local write methods for native WS clients\n"
        "  --system-service         Run until stopped by the service manager\n"
        "  --idle-timeout-ms <ms>   On-demand process idle grace (default 60000)\n"
        "  --session-idle-ms <ms>   Retain idle device sessions for this long (default 30000)\n";
}

axent::daemon::DiscoveryConfig discovery_config(std::filesystem::path file)
{
    if (file.empty()) {
        const char* configured = std::getenv("AXENT_DISCOVERY_CONFIG");
        if (!configured || !*configured) return {};
        file = configured;
        if (!file.is_absolute()) {
            throw std::runtime_error("AXENT_DISCOVERY_CONFIG requires an absolute path");
        }
    }
    return axent::daemon::load_discovery_config(file);
}

// When both protocols use HID, one discovery round supplies the same USB
// descriptor snapshot to both adapters. Other threads retain their own I/O.
class DeviceScan {
public:
    explicit DeviceScan(bool share_hid)
    {
#ifdef AXENTD_HAS_AXDP_USB
        if (share_hid) hid_round_.emplace();
#else
        (void)share_hid;
#endif
    }
private:
#ifdef AXENTD_HAS_AXDP_USB
    std::optional<axent::transport::HidDiscoveryRound> hid_round_;
#endif
};

// Report transitions so a persistently unavailable USB bus or catalog produces
// one actionable diagnostic, even on a service with no connected clients.
void log_discovery_errors(const std::map<std::string, std::string>& errors,
                          std::map<std::string, std::string>& previous, axent::Logger& logger)
{
    if (errors == previous) return;
    for (const auto& [name, error] : errors) {
        const auto old = previous.find(name);
        if (old == previous.end() || old->second != error) {
            logger.write(axent::LogLevel::Warn, axent::LogCategory::Adapter, "adapter discovery failed",
                         {{"adapter", name}, {"error", error}});
        }
    }
    for (const auto& entry : previous) {
        if (!errors.count(entry.first)) {
            logger.write(axent::LogLevel::Info, axent::LogCategory::Adapter, "adapter discovery recovered",
                         {{"adapter", entry.first}});
        }
    }
    previous = errors;
    logger.flush();
}

} // namespace

int main(int argc, char** argv)
{
    DeviceControlOptions control;
    const auto parsed = parse_options(argc, argv, control);

    if (parsed.status == axent::CliParseStatus::Error) {
        std::cerr << parsed.message << "\n" << usage();
        return 1;
    }
    if (parsed.status == axent::CliParseStatus::Help) {
        print_product_version(std::cout);
        std::cout << usage();
        return 0;
    }
    if (parsed.status == axent::CliParseStatus::Version) {
        print_product_version(std::cout);
        return 0;
    }
    axent::daemon::DiscoveryConfig discovery;
    try {
        discovery = discovery_config(control.config_file);
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
#ifdef _WIN32
    EndpointInstance endpoint_instance;
    if (control.axtp_ws && parsed.options.port != 0 &&
        !endpoint_instance.acquire(parsed.options.bind_host, parsed.options.port)) {
        std::cerr << "AXTP service endpoint is already in use or inaccessible\n";
        return 2;
    }
#endif

    axent::Logger logger(make_log_config(parsed.options));
    logger.checkpoint("process start");
    logger.checkpoint("options parsed",
                      {{"foreground", parsed.options.foreground},
                       {"bind_host", parsed.options.bind_host},
                       {"port", parsed.options.port},
                       {"mock_adapter", parsed.options.enable_mock_adapter},
                       {"axtp_adapter", parsed.options.enable_axtp_adapter},
                       {"log_enabled", parsed.options.common.log_enabled}});

    std::signal(SIGINT, stop_signal);
    std::signal(SIGTERM, stop_signal);

    axent::AxentHost host;
    axent::AxentHostOptions host_options;
    host_options.enable_mock_adapter = parsed.options.enable_mock_adapter;
    host_options.enable_axtp_adapter = parsed.options.enable_axtp_adapter;
    host_options.axtp = parsed.options.axtp;
    const bool share_hid = host_options.enable_axtp_adapter && !discovery.axdp_devices_csv.empty();
    host_options.axtp.selector.shared_open = share_hid;
    logger.checkpoint("host starting",
                      {{"mock_adapter", host_options.enable_mock_adapter},
                       {"axtp_adapter", host_options.enable_axtp_adapter},
                       {"hid_vid", host_options.axtp.selector.vendor_id},
                       {"hid_pid", host_options.axtp.selector.product_id},
                       {"hid_usage_page", host_options.axtp.selector.usage_page},
                       {"hid_usage", host_options.axtp.selector.usage},
                       {"hid_report_id", host_options.axtp.selector.report_id}});
    {
        DeviceScan scan(share_hid);
        if (!host.start(host_options)) {
            logger.write(axent::LogLevel::Error, axent::LogCategory::Daemon, "failed to start axent host");
            std::cerr << "failed to start axent host\n";
            return 2;
        }
        if (!discovery.axdp_devices_csv.empty()) {
#ifdef AXENTD_HAS_AXDP_USB
            std::string error;
            if (!host.register_adapter(axent::make_axdp_usb_registration(discovery.axdp_devices_csv), error)) {
                std::cerr << "failed to register AXDP adapter: " << error << '\n';
                return 2;
            }
#else
            std::cerr << "AXDP USB discovery requires the AXDP USB module in this daemon\n";
            return 1;
#endif
        }
    }
    if (!discovery.device_groups_file.empty()) {
        try {
            std::string error;
            if (!host.configure_device_groups(axent::daemon::load_device_groups(discovery.device_groups_file), error))
                throw std::runtime_error(error);
        } catch (const std::exception& error) {
            std::cerr << "invalid device routing configuration: " << error.what() << '\n';
            return 1;
        }
    }
    std::map<std::string, std::string> scan_errors;
    log_discovery_errors(host.discovery_errors(), scan_errors, logger);
    logger.checkpoint("host started");

    axent::ControlPlane control_plane(host.broker());
    axent::WebSocketServer server;
    std::unique_ptr<axent::daemon::DeviceInfoControl> device_control;
    const auto port = static_cast<std::uint16_t>(parsed.options.port);
    logger.checkpoint("websocket starting", {{"bind_host", parsed.options.bind_host}, {"port", parsed.options.port}});
    bool started = false;
    if (control.axtp_ws) {
        std::string mode = "foreground";
        if (control.on_demand) mode = "on_demand";
        if (control.system_service) mode = "service";
        device_control = std::make_unique<axent::daemon::DeviceInfoControl>(host, control.session_idle, mode, control.allow_device_writes);
        started = device_control->start(parsed.options.bind_host, port);
#ifdef _WIN32
        if (started && port == 0) {
            started = endpoint_instance.acquire(parsed.options.bind_host, device_control->local_port());
        }
#endif
    } else {
        started = server.start(control_plane, parsed.options.bind_host, port);
    }
    if (!started) {
        logger.write(axent::LogLevel::Error,
                     axent::LogCategory::Daemon,
                     "failed to start axentd websocket server",
                     {{"bind_host", parsed.options.bind_host}, {"port", parsed.options.port}});
        std::cerr << "failed to start axentd websocket server\n";
        device_control.reset();
        host.stop();
        logger.checkpoint("host stopped");
        return 2;
    }
    axent::daemon::DiscoveryScheduler scanner(discovery.scan_interval, [&] {
        DeviceScan scan(share_hid);
        const auto devices = host.refresh_devices();
        if (device_control) device_control->reconcile_devices(devices);
        log_discovery_errors(host.discovery_errors(), scan_errors, logger);
    }, axent::daemon::InitialScan::AlreadyCompleted);
    auto usb_watcher = host_options.enable_axtp_adapter || !discovery.axdp_devices_csv.empty()
        ? axent::daemon::watch_usb_changes(scanner) : nullptr;
    const auto listening_port = device_control ? device_control->local_port() : server.local_port();
    logger.checkpoint("websocket listening", {{"bind_host", parsed.options.bind_host}, {"port", listening_port}});

    std::cout << axent::product_name() << ' ' << axent::version()
              << " axentd listening on " << parsed.options.bind_host
              << ':' << listening_port << std::endl;

    if (!control.axtp_ws && !parsed.options.foreground) {
        std::cout << "service mode scaffold active\n";
    }

    while (running.load()) {
        if (control.on_demand && device_control->close_admission_if_idle(control.idle_timeout)) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(control.on_demand ? 25 : 200));
    }

    logger.checkpoint("shutdown requested");
    usb_watcher.reset();
    scanner.stop();
    device_control.reset();
    server.stop();
    logger.checkpoint("server stopped");
    host.stop();
    logger.checkpoint("host stopped");
    std::cout << "axentd stopped\n";
    return 0;
}
