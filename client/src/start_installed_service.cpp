#include "start_installed_service.hpp"

#include <utility>

#ifdef _WIN32
#include <windows.h>
#include <winsvc.h>
#else
#include <cerrno>
#include <csignal>
#include <cstring>
#include <fcntl.h>
#include <spawn.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

extern char** environ;
#endif

namespace axent::client::detail {
namespace {

Result manager_error(std::string message, bool forbidden = false)
{
    return {forbidden ? Failure::Forbidden : Failure::Connection, {},
            forbidden ? "forbidden" : "service_start_failed", "not_sent", std::move(message), false};
}

} // namespace

Result start_installed_service(std::chrono::steady_clock::time_point deadline)
{
    if (std::chrono::steady_clock::now() >= deadline) {
        return manager_error("service activation deadline expired");
    }
#ifdef _WIN32
    SC_HANDLE manager = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
    if (!manager) return manager_error("could not open Service Control Manager", GetLastError() == ERROR_ACCESS_DENIED);
    SC_HANDLE service = OpenServiceW(manager, L"axentd-control", SERVICE_START);
    DWORD error = service ? ERROR_SUCCESS : GetLastError();
    if (service) {
        if (!StartServiceW(service, 0, nullptr)) error = GetLastError();
        CloseServiceHandle(service);
    }
    CloseServiceHandle(manager);
    if (error == ERROR_SUCCESS || error == ERROR_SERVICE_ALREADY_RUNNING) return {};
    return manager_error("could not start the installed axentd-control service (Windows error " +
                         std::to_string(error) + ")", error == ERROR_ACCESS_DENIED);
#elif defined(__APPLE__) || defined(__linux__)
#if defined(__APPLE__)
    const char* argv[] = {"/bin/launchctl", "kickstart", "system/com.mostorm.axentd.control", nullptr};
#else
    const char* argv[] = {"/usr/bin/systemctl", "--system", "--no-ask-password", "--no-block",
                          "start", "axentd-control.service", nullptr};
#endif
    posix_spawn_file_actions_t actions;
    int error = posix_spawn_file_actions_init(&actions);
    if (error) return manager_error(std::strerror(error));
    // Keep axctl stdout available exclusively for its JSON response.
    error = posix_spawn_file_actions_addopen(&actions, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
    if (!error) error = posix_spawn_file_actions_adddup2(&actions, STDERR_FILENO, STDOUT_FILENO);
    pid_t child{};
    if (!error) error = posix_spawn(&child, argv[0], &actions, nullptr, const_cast<char**>(argv), environ);
    posix_spawn_file_actions_destroy(&actions);
    if (error) return manager_error(std::string("could not run service manager: ") + std::strerror(error));
    for (;;) {
        int status = 0;
        const pid_t result = waitpid(child, &status, WNOHANG);
        if (result == child) {
            if (WIFEXITED(status) && WEXITSTATUS(status) == 0) return {};
            return manager_error("service manager could not start the installed AXTP service" +
                (WIFEXITED(status) ? " (exit " + std::to_string(WEXITSTATUS(status)) + ")" : ""));
        }
        if (result < 0 && errno != EINTR) return manager_error(std::strerror(errno));
        if (std::chrono::steady_clock::now() >= deadline) {
            // Only retire our short-lived helper, never the service itself.
            kill(child, SIGKILL);
            while (waitpid(child, nullptr, 0) < 0 && errno == EINTR) {}
            return manager_error("service manager did not report completion before the deadline");
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
#else
    return manager_error("explicit system service activation is unavailable on this platform");
#endif
}

} // namespace axent::client::detail
