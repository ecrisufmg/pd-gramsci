/**
 * @file gr_net.h
 * @brief Minimal UDP for the OSC objects (POSIX sockets; Winsock on Windows).
 *
 * No threads here: the hub (gr_osc_hub.h) owns a thread per port and calls receive() with a timeout, so it can stop.
 */
#ifndef GR_NET_H
#define GR_NET_H

#include <cstdint>
#include <cstring>
#include <string>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#else
#include <arpa/inet.h>
#include <netdb.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <fcntl.h>
#include <unistd.h>
#endif

namespace gramsci {
namespace net {

#ifdef _WIN32
using Socket = SOCKET;
constexpr Socket kInvalid = INVALID_SOCKET;
inline void startup() {
    static bool done = false;
    if (!done) { WSADATA w; WSAStartup(MAKEWORD(2, 2), &w); done = true; }
}
inline void shutdownSocket() {}
inline int lastError() { return WSAGetLastError(); }
inline void closeSocket(Socket s) { if (s != kInvalid) closesocket(s); }
#else
using Socket = int;
constexpr Socket kInvalid = -1;
inline void startup() {}
inline void shutdownSocket() {}
inline int lastError() { return errno; }
inline void closeSocket(Socket s) { if (s != kInvalid) ::close(s); }
#endif

// Binds 0.0.0.0:port. `err` gets the system message on failure.
inline Socket openUdp(int port, std::string& err) {
    startup();
    Socket s = ::socket(AF_INET, SOCK_DGRAM, 0);
    if (s == kInvalid) { err = "socket() failed"; return kInvalid; }
#ifdef _WIN32
    DWORD timeout = 200;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeout), sizeof timeout);
#else
    timeval tv{};
    tv.tv_sec = 0;
    tv.tv_usec = 200000;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
#endif
#ifndef _WIN32
    fcntl(s, F_SETFD, FD_CLOEXEC);      // a child process (watchdog, helpers) must not keep the port open
#endif
    int one = 1;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&one), sizeof one);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_ANY);
    a.sin_port = htons(static_cast<uint16_t>(port));
    if (::bind(s, reinterpret_cast<sockaddr*>(&a), sizeof a) != 0) {
#ifdef _WIN32
        err = "port " + std::to_string(port) + " is already in use";
#else
        err = std::string("port ") + std::to_string(port) + ": " + std::strerror(errno);
#endif
        closeSocket(s);
        return kInvalid;
    }
    return s;
}

// A socket for sending only (ephemeral port), with broadcast enabled when asked.
inline Socket openSend(bool broadcast, std::string& err) {
    startup();
    Socket s = ::socket(AF_INET, SOCK_DGRAM, 0);
    if (s == kInvalid) { err = "socket() failed"; return kInvalid; }
    int one = 1;
    setsockopt(s, SOL_SOCKET, SO_BROADCAST, reinterpret_cast<const char*>(&one), sizeof one);
    (void)broadcast;
    return s;
}

inline bool sendTo(Socket s, const std::string& host, int port, const uint8_t* data, size_t n, std::string& err) {
    if (s == kInvalid) { err = "socket closed"; return false; }
    addrinfo hints{};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_DGRAM;
    addrinfo* res = nullptr;
    const std::string portText = std::to_string(port);
    if (getaddrinfo(host.c_str(), portText.c_str(), &hints, &res) != 0 || !res) {
        err = "unknown host " + host;
        return false;
    }
    const int r = static_cast<int>(::sendto(s, reinterpret_cast<const char*>(data), static_cast<int>(n), 0, res->ai_addr,
                                            static_cast<int>(res->ai_addrlen)));
    freeaddrinfo(res);
    if (r < 0) { err = "sendto failed"; return false; }
    return true;
}

// Waits up to ~200 ms. Returns the size, 0 on timeout, -1 on error. `fromOut` (optional) gets the sender address.
inline int receive(Socket s, uint8_t* buf, size_t cap, sockaddr_in* fromOut = nullptr) {
    if (s == kInvalid) return -1;
    sockaddr_in from{};
#ifdef _WIN32
    int len = sizeof from;
    const int r = ::recvfrom(s, reinterpret_cast<char*>(buf), static_cast<int>(cap), 0, reinterpret_cast<sockaddr*>(&from), &len);
#else
    socklen_t len = sizeof from;
    const int r = static_cast<int>(::recvfrom(s, buf, cap, 0, reinterpret_cast<sockaddr*>(&from), &len));
#endif
    if (r < 0) {
#ifdef _WIN32
        if (WSAGetLastError() == WSAETIMEDOUT) return 0;
#else
        if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) return 0;
#endif
        return -1;
    }
    if (fromOut) *fromOut = from;
    return r;
}

}  // namespace net
}  // namespace gramsci

#endif
