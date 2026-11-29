#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <iostream>
#include <string_view>
#include <thread>
#include <vector>

#include "device_info_control.hpp"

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

// Keep the existing management-mode parser and its defaults intact.
axent::CliParseResult<axent::AxentdCliOptions> parse_options(int argc, char** argv, bool& axtp_ws)
{
    std::vector<char*> arguments{argv[0]};
    bool explicit_bind = false;
    bool explicit_port = false;
    bool ephemeral_port = false;
    auto error = [](std::string message) {
        return axent::CliParseResult<axent::AxentdCliOptions>{
            axent::CliParseStatus::Error, {}, std::move(message)};
    };
    for (int i = 1; i < argc; ++i) {
        const std::string_view token = argv[i];
        if (token == "--control") {
            if (axtp_ws || i + 1 >= argc || std::string_view(argv[i + 1]) != "axtp-ws") {
                return error("expected --control axtp-ws exactly once");
            }
            axtp_ws = true;
            ++i;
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
    if (!axtp_ws) {
        return axent::parse_axentd_cli(argc, argv);
    }
    auto parsed = axent::parse_axentd_cli(static_cast<int>(arguments.size()), arguments.data());
    if (parsed.status == axent::CliParseStatus::Ok) {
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
        "  --control axtp-ws  Serve AXTP on loopback (default port 6061, 0 for automatic)\n";
}

} // namespace

int main(int argc, char** argv)
{
    bool axtp_ws = false;
    const auto parsed = parse_options(argc, argv, axtp_ws);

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
    logger.checkpoint("host starting",
                      {{"mock_adapter", host_options.enable_mock_adapter},
                       {"axtp_adapter", host_options.enable_axtp_adapter},
                       {"hid_vid", host_options.axtp.selector.vendor_id},
                       {"hid_pid", host_options.axtp.selector.product_id},
                       {"hid_usage_page", host_options.axtp.selector.usage_page},
                       {"hid_usage", host_options.axtp.selector.usage},
                       {"hid_report_id", host_options.axtp.selector.report_id}});
    if (!host.start(host_options)) {
        logger.write(axent::LogLevel::Error, axent::LogCategory::Daemon, "failed to start axent host");
        std::cerr << "failed to start axent host\n";
        return 2;
    }
    logger.checkpoint("host started");

    axent::ControlPlane control_plane(host.broker());
    axent::WebSocketServer server;
    std::unique_ptr<axent::daemon::DeviceInfoControl> device_control;
    const auto port = static_cast<std::uint16_t>(parsed.options.port);
    logger.checkpoint("websocket starting", {{"bind_host", parsed.options.bind_host}, {"port", parsed.options.port}});
    bool started = false;
    if (axtp_ws) {
        device_control = std::make_unique<axent::daemon::DeviceInfoControl>(host);
        started = device_control->start(parsed.options.bind_host, port);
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
    const auto listening_port = device_control ? device_control->local_port() : server.local_port();
    logger.checkpoint("websocket listening", {{"bind_host", parsed.options.bind_host}, {"port", listening_port}});

    std::cout << axent::product_name() << ' ' << axent::version()
              << " axentd listening on " << parsed.options.bind_host
              << ':' << listening_port << std::endl;

    if (!parsed.options.foreground) {
        std::cout << "service mode scaffold active\n";
    }

    while (running.load()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
    }

    logger.checkpoint("shutdown requested");
    device_control.reset();
    server.stop();
    logger.checkpoint("server stopped");
    host.stop();
    logger.checkpoint("host stopped");
    std::cout << "axentd stopped\n";
    return 0;
}
