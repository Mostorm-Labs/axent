#include "local_activation.hpp"

#include <algorithm>
#include <climits>

#ifdef _WIN32
#include <winsock2.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

namespace axent::client::detail {
namespace {

#ifdef _WIN32
struct Winsock {
    WSADATA data{};
    bool ready = WSAStartup(MAKEWORD(2, 2), &data) == 0;
    ~Winsock() { if (ready) WSACleanup(); }
};
struct Socket {
    SOCKET fd = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    ~Socket() { if (fd != INVALID_SOCKET) closesocket(fd); }
};
constexpr int refused = WSAECONNREFUSED;
#else
struct Socket {
    int fd = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    ~Socket() { if (fd >= 0) close(fd); }
};
constexpr int refused = ECONNREFUSED;
#endif

} // namespace

PortState probe_loopback(std::uint16_t port, Deadline deadline)
{
    using namespace std::chrono;
#ifdef _WIN32
    Winsock runtime;
    if (!runtime.ready) return PortState::Indeterminate;
    Socket socket;
    u_long nonblocking = 1;
    if (socket.fd == INVALID_SOCKET || ioctlsocket(socket.fd, FIONBIO, &nonblocking) != 0)
        return PortState::Indeterminate;
#else
    Socket socket;
    if (socket.fd < 0 || fcntl(socket.fd, F_SETFD, FD_CLOEXEC) < 0 ||
        fcntl(socket.fd, F_SETFL, O_NONBLOCK) < 0) return PortState::Indeterminate;
#endif
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = htons(port);
    if (::connect(socket.fd, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) == 0)
        return PortState::Listening;
#ifdef _WIN32
    int error = WSAGetLastError();
    if (error == refused) return PortState::Refused;
    if (error != WSAEWOULDBLOCK && error != WSAEINPROGRESS) return PortState::Indeterminate;
#else
    int error = errno;
    if (error == refused) return PortState::Refused;
    if (error != EINPROGRESS && error != EINTR) return PortState::Indeterminate;
#endif
    const auto remaining = duration_cast<milliseconds>(deadline - steady_clock::now()).count();
    if (remaining <= 0) return PortState::Indeterminate;
#ifdef _WIN32
    fd_set write_set, except_set;
    FD_ZERO(&write_set);
    FD_ZERO(&except_set);
    FD_SET(socket.fd, &write_set);
    FD_SET(socket.fd, &except_set);
    timeval tv{static_cast<long>(std::min<long long>(remaining / 1000, LONG_MAX)),
               static_cast<long>((remaining % 1000) * 1000)};
    if (select(0, nullptr, &write_set, &except_set, &tv) <= 0) return PortState::Indeterminate;
    int size = sizeof(error);
    if (getsockopt(socket.fd, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&error), &size) != 0)
        return PortState::Indeterminate;
#else
    pollfd descriptor{socket.fd, POLLOUT, 0};
    if (poll(&descriptor, 1, static_cast<int>(std::min<long long>(remaining, INT_MAX))) <= 0)
        return PortState::Indeterminate;
    socklen_t size = sizeof(error);
    if (getsockopt(socket.fd, SOL_SOCKET, SO_ERROR, &error, &size) != 0)
        return PortState::Indeterminate;
#endif
    if (error == 0) return PortState::Listening;
    return error == refused ? PortState::Refused : PortState::Indeterminate;
}

} // namespace axent::client::detail
