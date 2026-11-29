#include "local_activation.hpp"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <algorithm>
#include <vector>

namespace axent::client::detail {
namespace {

struct PendingProcess {
    DWORD pid;
    FILETIME birth;
};

std::filesystem::path sibling_daemon()
{
    std::vector<wchar_t> buffer(512);
    while (buffer.size() <= 32768) {
        const auto length = GetModuleFileNameW(nullptr, buffer.data(), static_cast<DWORD>(buffer.size()));
        if (length == 0) return {};
        if (length < buffer.size()) {
            return std::filesystem::path(std::wstring(buffer.data(), length)).parent_path() / L"axentd.exe";
        }
        buffer.resize(buffer.size() * 2);
    }
    return {};
}

std::string background_creation_flags(DWORD& flags)
{
    flags = DETACHED_PROCESS | CREATE_NEW_PROCESS_GROUP;
    BOOL in_job = FALSE;
    if (!IsProcessInJob(GetCurrentProcess(), nullptr, &in_job)) {
        return "could not determine Windows job membership (Win32 error " +
               std::to_string(GetLastError()) + ")";
    }
    if (!in_job) return {};

    JOBOBJECT_EXTENDED_LIMIT_INFORMATION info{};
    if (!QueryInformationJobObject(nullptr, JobObjectExtendedLimitInformation, &info,
                                   sizeof(info), nullptr)) {
        return "could not query Windows job limits (Win32 error " +
               std::to_string(GetLastError()) + ")";
    }
    // A null job handle queries the caller's immediate job. Ordinary jobs
    // retain their accounting and limits. Windows enforces ancestor policies
    // when it applies an authorized breakaway in a nested hierarchy.
    const DWORD limits = info.BasicLimitInformation.LimitFlags;
    if (!(limits & JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE) ||
        (limits & JOB_OBJECT_LIMIT_SILENT_BREAKAWAY_OK)) return {};
    if (limits & JOB_OBJECT_LIMIT_BREAKAWAY_OK) {
        flags |= CREATE_BREAKAWAY_FROM_JOB;
        return {};
    }
    return "Windows job terminates its processes on close and prohibits independent axentd startup";
}

} // namespace

struct ActivationLock::Impl {
    HANDLE handle = nullptr;
    HANDLE marker = INVALID_HANDLE_VALUE;
    bool owned = false;
    ~Impl() {
        if (marker != INVALID_HANDLE_VALUE) CloseHandle(marker);
        if (owned) ReleaseMutex(handle);
        if (handle) CloseHandle(handle);
    }
};

ActivationLock::ActivationLock() : impl_(std::make_unique<Impl>()) {}
ActivationLock::~ActivationLock() = default;

bool ActivationLock::acquire(std::uint16_t port, Deadline deadline)
{
    const auto name = L"Global\\Axent.Local.Activate." + std::to_wstring(port);
    impl_->handle = CreateMutexW(nullptr, FALSE, name.c_str());
    if (!impl_->handle) return false;
    const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
        deadline - std::chrono::steady_clock::now()).count();
    const auto wait_ms = std::clamp<long long>(remaining, 0, INFINITE - 1);
    const auto result = WaitForSingleObject(impl_->handle, static_cast<DWORD>(wait_ms));
    impl_->owned = result == WAIT_OBJECT_0 || result == WAIT_ABANDONED;
    if (!impl_->owned) return false;
    std::error_code ec;
    const auto temp = std::filesystem::temp_directory_path(ec);
    if (ec) return false;
    const auto path = temp / (L"Axent.Activate." + std::to_wstring(port) + L".pid");
    impl_->marker = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr,
                                OPEN_ALWAYS, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    BY_HANDLE_FILE_INFORMATION info{};
    return impl_->marker != INVALID_HANDLE_VALUE && GetFileInformationByHandle(impl_->marker, &info) &&
           !(info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT));
}

bool ActivationLock::launch_pending() const
{
    PendingProcess saved{};
    DWORD bytes = 0;
    SetFilePointer(impl_->marker, 0, nullptr, FILE_BEGIN);
    if (!ReadFile(impl_->marker, &saved, sizeof(saved), &bytes, nullptr) || bytes != sizeof(saved)) return false;
    HANDLE process = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, saved.pid);
    if (!process) return false;
    FILETIME birth{}, exit{}, kernel{}, user{};
    const bool same = WaitForSingleObject(process, 0) == WAIT_TIMEOUT &&
        GetProcessTimes(process, &birth, &exit, &kernel, &user) &&
        CompareFileTime(&birth, &saved.birth) == 0;
    CloseHandle(process);
    return same;
}

std::string ActivationLock::start_background_daemon(const LocalOptions& options)
{
    const auto executable = options.daemon_executable.empty() ? sibling_daemon() : options.daemon_executable;
    if (!executable.is_absolute()) return "expected an absolute path to the installed axentd";
    std::wstring args = L"\"" + executable.wstring() + L"\" --control axtp-ws --on-demand --axtp-real --port " +
                        std::to_wstring(options.port) + L" --idle-timeout-ms " +
                        std::to_wstring(options.idle_timeout.count());
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION child{};
    DWORD flags = 0;
    auto job_error = background_creation_flags(flags);
    if (!job_error.empty()) return job_error;
    if (!CreateProcessW(executable.c_str(), args.data(), nullptr, nullptr, FALSE, flags, nullptr,
                        executable.parent_path().c_str(), &startup, &child)) {
        return "could not launch axentd (Win32 error " + std::to_string(GetLastError()) + ")";
    }
    PendingProcess saved{child.dwProcessId, {}};
    FILETIME exit{}, kernel{}, user{};
    DWORD bytes = 0;
    SetFilePointer(impl_->marker, 0, nullptr, FILE_BEGIN);
    const bool recorded = GetProcessTimes(child.hProcess, &saved.birth, &exit, &kernel, &user) &&
        WriteFile(impl_->marker, &saved, sizeof(saved), &bytes, nullptr) && bytes == sizeof(saved);
    CloseHandle(child.hThread);
    CloseHandle(child.hProcess);
    return recorded ? std::string{} : "could not record axentd startup";
}

} // namespace axent::client::detail
