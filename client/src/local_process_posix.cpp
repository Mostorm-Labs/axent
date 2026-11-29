#include "local_activation.hpp"

#include <cerrno>
#include <cstring>
#include <fstream>
#include <sstream>
#include <signal.h>
#include <fcntl.h>
#include <limits.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#ifdef __APPLE__
#include <mach-o/dyld.h>
#include <libproc.h>
#include <sys/proc.h>
#elif defined(__linux__)
#include <sys/syscall.h>
#endif

namespace axent::client::detail {
namespace {
namespace fs = std::filesystem;

struct PendingProcess {
    pid_t pid;
    std::uint64_t birth;
};

// Kernel creation time disambiguates recycled PIDs. A dead or zombie process
// cannot become a listener, so a later caller may recover the startup.
std::uint64_t creation_time(pid_t pid)
{
#ifdef __APPLE__
    struct proc_bsdinfo info{};
    if (proc_pidinfo(pid, PROC_PIDTBSDINFO, 0, &info, sizeof(info)) != sizeof(info) ||
        info.pbi_status == SZOMB) return 0;
    return info.pbi_start_tvsec * 1000000ULL + info.pbi_start_tvusec;
#else
    std::ifstream file("/proc/" + std::to_string(pid) + "/stat");
    std::string stat;
    std::getline(file, stat);
    const auto end = stat.rfind(')');
    if (end == std::string::npos) return 0;
    std::istringstream fields(stat.substr(end + 1));
    char state;
    if (!(fields >> state) || state == 'Z' || state == 'X') return 0;
    std::string ignored;
    for (int field = 4; field < 22; ++field) fields >> ignored;
    std::uint64_t birth = 0;
    fields >> birth;
    return birth;
#endif
}

fs::path sibling_daemon()
{
    std::error_code ec;
#ifdef __APPLE__
    std::uint32_t size = 0;
    _NSGetExecutablePath(nullptr, &size);
    std::string name(size, '\0');
    if (_NSGetExecutablePath(name.data(), &size) != 0) return {};
    auto image = fs::canonical(name.c_str(), ec);
#else
    auto image = fs::canonical("/proc/self/exe", ec);
#endif
    return ec ? fs::path{} : image.parent_path() / "axentd";
}

[[noreturn]] void report_child_error(int fd)
{
    int error = errno;
    while (::write(fd, &error, sizeof(error)) < 0 && errno == EINTR) {}
    _exit(127);
}

// Only async-signal-safe operations between fork and exec. The temporary
// child is reaped by this process, and the detached grandchild is reparented.
[[noreturn]] void spawn_child(const char* executable, char* const argv[], int error_fd, int lock_fd, long max_fd)
{
    if (setsid() < 0) report_child_error(error_fd);
    pid_t pid = fork();
    if (pid < 0) report_child_error(error_fd);
    if (pid > 0) _exit(0);

    // Publish our PID under the inherited lock before exec. The initiating
    // client fills in birth after the close-on-exec acknowledgement.
    const PendingProcess pending{getpid(), 0};
    if (pwrite(lock_fd, &pending, sizeof(pending), 0) != sizeof(pending)) report_child_error(error_fd);
    if (dup2(error_fd, 3) < 0) report_child_error(error_fd);
    if (fcntl(3, F_SETFD, FD_CLOEXEC) < 0) report_child_error(3);
    int null_fd = open("/dev/null", O_RDWR);
    if (null_fd < 0) report_child_error(3);
    for (int fd = 0; fd <= 2; ++fd) {
        if (dup2(null_fd, fd) < 0) report_child_error(3);
    }
#if defined(__linux__) && defined(SYS_close_range)
    if (syscall(SYS_close_range, 4u, ~0u, 0u) != 0)
#endif
    {
        for (int fd = 4; fd < max_fd; ++fd) close(fd);
    }
    sigset_t mask;
    sigemptyset(&mask);
    if (sigprocmask(SIG_SETMASK, &mask, nullptr) < 0) report_child_error(3);
    if (chdir("/") < 0) report_child_error(3);
    execv(executable, argv);
    report_child_error(3);
}

} // namespace

struct ActivationLock::Impl {
    int fd = -1;
    ~Impl() { if (fd >= 0) close(fd); }
};

ActivationLock::ActivationLock() : impl_(std::make_unique<Impl>()) {}
ActivationLock::~ActivationLock() = default;

bool ActivationLock::acquire(std::uint16_t port, Deadline deadline)
{
    const auto path = "/tmp/axent-activate-" + std::to_string(geteuid()) + "-" + std::to_string(port) + ".lock";
    impl_->fd = open(path.c_str(), O_CREAT | O_RDWR | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK, 0600);
    struct stat file{};
    if (impl_->fd < 0 || fstat(impl_->fd, &file) != 0 || !S_ISREG(file.st_mode) ||
        file.st_uid != geteuid() || file.st_nlink != 1 || (file.st_mode & 077) != 0) return false;
    // Retain the lock inode between invocations. Removing it could split two
    // waiters across different inodes. Closing the descriptor releases flock.
    while (std::chrono::steady_clock::now() < deadline) {
        if (flock(impl_->fd, LOCK_EX | LOCK_NB) == 0) return true;
        if (errno != EWOULDBLOCK && errno != EINTR) return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return false;
}

bool ActivationLock::launch_pending() const
{
    PendingProcess pending{};
    if (pread(impl_->fd, &pending, sizeof(pending), 0) != sizeof(pending) || pending.pid <= 0)
        return false;
    const auto birth = creation_time(pending.pid);
    return birth != 0 && (pending.birth == 0 || pending.birth == birth);
}

std::string ActivationLock::start_background_daemon(const LocalOptions& options)
{
    const auto executable = options.daemon_executable.empty() ? sibling_daemon() : options.daemon_executable;
    if (!executable.is_absolute()) return "expected an absolute path to the installed axentd";
    std::string program = executable.string();
    std::string port = std::to_string(options.port);
    std::string idle = std::to_string(options.idle_timeout.count());
    const char* args[] = {program.c_str(), "--control", "axtp-ws", "--on-demand", "--axtp-real", "--port", port.c_str(),
                          "--idle-timeout-ms", idle.c_str(), nullptr};
    const long max_fd = sysconf(_SC_OPEN_MAX);
    if (max_fd <= 0 || max_fd > INT_MAX) return "could not determine descriptor limit";
    int pipe_fds[2];
    if (pipe(pipe_fds) != 0) return "could not create axentd startup pipe";
    // Both ends must survive redirection even if the caller has closed stdio.
    int writer = fcntl(pipe_fds[1], F_DUPFD_CLOEXEC, 4);
    close(pipe_fds[1]);
    if (writer < 0) {
        close(pipe_fds[0]);
        return "could not prepare axentd startup pipe";
    }
    fcntl(pipe_fds[0], F_SETFD, FD_CLOEXEC);
    pid_t pid = fork();
    if (pid == 0) {
        close(pipe_fds[0]);
        spawn_child(program.c_str(), const_cast<char* const*>(args), writer, impl_->fd, max_fd);
    }
    close(writer);
    int child_error = 0;
    ssize_t bytes = -1;
    if (pid > 0) {
        do { bytes = read(pipe_fds[0], &child_error, sizeof(child_error)); }
        while (bytes < 0 && errno == EINTR);
        while (waitpid(pid, nullptr, 0) < 0 && errno == EINTR) {}
    }
    close(pipe_fds[0]);
    if (bytes == 0) {
        PendingProcess pending{};
        if (pread(impl_->fd, &pending, sizeof(pending), 0) == sizeof(pending) && pending.pid > 0) {
            pending.birth = creation_time(pending.pid);
            if (pwrite(impl_->fd, &pending, sizeof(pending), 0) != sizeof(pending))
                return "could not record axentd startup";
        }
        return {};
    }
    return bytes == sizeof(child_error) ? "could not launch axentd: " + std::string(std::strerror(child_error))
                                        : "could not start detached axentd";
}

} // namespace axent::client::detail
