// Copyright 2026 Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the misc/licenses/gplv2.txt file included.

// A minimal UDP socket for the Etrian Deck link (Windows + Linux), no dependencies.

#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>

namespace Deckpad::Net {

/// IPv4 address + port, both in host byte order.
struct Endpoint {
    std::uint32_t address = 0;
    std::uint16_t port = 0;

    bool operator==(const Endpoint&) const = default;
    std::string ToString() const;
};

std::optional<std::uint32_t> ParseIPv4(const std::string& text);
constexpr std::uint32_t BroadcastAddress = 0xFFFFFFFF;

/// Microseconds on a monotonic clock.
std::uint64_t NowMicros();

/// The machine's host name, for beacons.
std::string HostName();

class UdpSocket {
public:
    UdpSocket();
    ~UdpSocket();
    UdpSocket(const UdpSocket&) = delete;
    UdpSocket& operator=(const UdpSocket&) = delete;

    /// Opens a socket bound to `port` on all interfaces (0 = any port), with broadcast and the
    /// OS's low-latency options. `shared` allows other sockets on the same port (only for passive
    /// beacon listening); otherwise the port is exclusive, so a second host fails loudly instead of
    /// silently splitting the Deck's input between two processes.
    bool Open(std::uint16_t port, bool shared = false);
    void Close();
    bool IsOpen() const;

    bool SendTo(const Endpoint& to, const void* data, std::size_t size);

    /// Waits up to `timeout_ms` for one datagram. Returns its size, 0 on timeout, -1 on error.
    int Receive(void* buffer, std::size_t capacity, Endpoint& from, int timeout_ms);

private:
#ifdef _WIN32
    std::uintptr_t handle;
#else
    int handle;
#endif
};

} // namespace Deckpad::Net
