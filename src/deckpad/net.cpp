// Copyright 2026 Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the misc/licenses/gplv2.txt file included.

#include <chrono>
#include <cstdio>
#include "deckpad/net.h"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
using SocketHandle = SOCKET;
static const SocketHandle InvalidSocket = INVALID_SOCKET;
static void CloseSocket(SocketHandle s) {
    closesocket(s);
}
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/ip.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
using SocketHandle = int;
static const SocketHandle InvalidSocket = -1;
static void CloseSocket(SocketHandle s) {
    close(s);
}
#endif

namespace Deckpad::Net {

namespace {
#ifdef _WIN32
struct WinsockInit {
    WinsockInit() {
        WSADATA data;
        WSAStartup(MAKEWORD(2, 2), &data);
    }
    ~WinsockInit() {
        WSACleanup();
    }
};
void EnsureWinsock() {
    static WinsockInit init;
}
#else
void EnsureWinsock() {}
#endif

sockaddr_in ToSockaddr(const Endpoint& endpoint) {
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(endpoint.address);
    addr.sin_port = htons(endpoint.port);
    return addr;
}
} // namespace

std::string Endpoint::ToString() const {
    char text[32];
    std::snprintf(text, sizeof(text), "%u.%u.%u.%u:%u", (address >> 24) & 0xFF,
                  (address >> 16) & 0xFF, (address >> 8) & 0xFF, address & 0xFF, port);
    return text;
}

std::optional<std::uint32_t> ParseIPv4(const std::string& text) {
    EnsureWinsock();
    in_addr addr{};
    if (inet_pton(AF_INET, text.c_str(), &addr) != 1) {
        return std::nullopt;
    }
    return ntohl(addr.s_addr);
}

std::uint64_t NowMicros() {
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
                                          std::chrono::steady_clock::now().time_since_epoch())
                                          .count());
}

std::string HostName() {
    EnsureWinsock();
    char name[256]{};
    if (gethostname(name, sizeof(name) - 1) != 0) {
        return "host";
    }
    return name;
}

UdpSocket::UdpSocket() : handle(static_cast<decltype(handle)>(InvalidSocket)) {}

UdpSocket::~UdpSocket() {
    Close();
}

bool UdpSocket::IsOpen() const {
    return static_cast<SocketHandle>(handle) != InvalidSocket;
}

bool UdpSocket::Open(std::uint16_t port, bool shared) {
    EnsureWinsock();
    Close();
    SocketHandle s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == InvalidSocket) {
        return false;
    }
    int one = 1;
    if (shared) {
        setsockopt(s, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&one), sizeof(one));
#ifdef SO_REUSEPORT
        setsockopt(s, SOL_SOCKET, SO_REUSEPORT, reinterpret_cast<const char*>(&one), sizeof(one));
#endif
    } else {
#ifdef _WIN32
        setsockopt(s, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&one),
                   sizeof(one));
#endif
    }
    setsockopt(s, SOL_SOCKET, SO_BROADCAST, reinterpret_cast<const char*>(&one), sizeof(one));
#ifdef _WIN32
    // Without this, an ICMP "port unreachable" from a client that just went away makes the next
    // recvfrom fail with WSAECONNRESET.
    BOOL no_reset = FALSE;
    DWORD returned = 0;
    WSAIoctl(s, _WSAIOW(IOC_VENDOR, 12) /* SIO_UDP_CONNRESET */, &no_reset, sizeof(no_reset),
             nullptr, 0, &returned, nullptr, nullptr);
#else
    // Ask Wi-Fi for its low-latency (voice) queue. Harmless where unsupported.
    int tos = IPTOS_LOWDELAY;
    setsockopt(s, IPPROTO_IP, IP_TOS, &tos, sizeof(tos));
#ifdef SO_PRIORITY
    int priority = 6;
    setsockopt(s, SOL_SOCKET, SO_PRIORITY, &priority, sizeof(priority));
#endif
#endif
    int buffer = 1 << 20;
    setsockopt(s, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<const char*>(&buffer), sizeof(buffer));
    setsockopt(s, SOL_SOCKET, SO_SNDBUF, reinterpret_cast<const char*>(&buffer), sizeof(buffer));

    const sockaddr_in addr = ToSockaddr({0, port});
    if (bind(s, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) != 0) {
        CloseSocket(s);
        return false;
    }
    handle = static_cast<decltype(handle)>(s);
    return true;
}

void UdpSocket::Close() {
    if (IsOpen()) {
        CloseSocket(static_cast<SocketHandle>(handle));
        handle = static_cast<decltype(handle)>(InvalidSocket);
    }
}

bool UdpSocket::SendTo(const Endpoint& to, const void* data, std::size_t size) {
    if (!IsOpen()) {
        return false;
    }
    const sockaddr_in addr = ToSockaddr(to);
    const auto sent =
        sendto(static_cast<SocketHandle>(handle), static_cast<const char*>(data),
               static_cast<int>(size), 0, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr));
    return sent == static_cast<decltype(sent)>(size);
}

int UdpSocket::Receive(void* buffer, std::size_t capacity, Endpoint& from, int timeout_ms) {
    if (!IsOpen()) {
        return -1;
    }
    const SocketHandle s = static_cast<SocketHandle>(handle);
#ifdef _WIN32
    WSAPOLLFD pfd{s, POLLRDNORM, 0};
    const int ready = WSAPoll(&pfd, 1, timeout_ms);
#else
    pollfd pfd{s, POLLIN, 0};
    const int ready = poll(&pfd, 1, timeout_ms);
#endif
    if (ready < 0) {
        return -1;
    }
    if (ready == 0) {
        return 0;
    }
    sockaddr_in addr{};
#ifdef _WIN32
    int addr_len = sizeof(addr);
#else
    socklen_t addr_len = sizeof(addr);
#endif
    const auto received = recvfrom(s, static_cast<char*>(buffer), static_cast<int>(capacity), 0,
                                   reinterpret_cast<sockaddr*>(&addr), &addr_len);
    if (received < 0) {
#ifdef _WIN32
        const int error = WSAGetLastError();
        if (error == WSAEMSGSIZE || error == WSAECONNRESET) {
            return 0; // ignore oversized or ICMP-induced errors
        }
#endif
        return -1;
    }
    from.address = ntohl(addr.sin_addr.s_addr);
    from.port = ntohs(addr.sin_port);
    return static_cast<int>(received);
}

} // namespace Deckpad::Net
