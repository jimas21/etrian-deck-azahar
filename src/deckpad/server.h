// Copyright 2026 Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the misc/licenses/gplv2.txt file included.

// Etrian Deck host side: announces this emulator on the LAN, adopts a Deck partner, applies its
// input through Deckpad::SetInput and streams the bottom screen published by the renderer.

#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <thread>
#include <vector>
#include "deckpad/net.h"

namespace Deckpad {

class Server {
public:
    Server();
    ~Server();

    /// Starts the network threads. Safe to call again; returns false if the port is taken.
    bool Start();
    void Stop();

    bool HasClient() const {
        return client_connected.load(std::memory_order_acquire);
    }

private:
    void NetLoop();
    void SendLoop();
    void OnFrame(const std::uint8_t* pixels, std::uint32_t width, std::uint32_t height, bool bgra);
    void DropClient(const char* reason);
    void RequestResend();

    Net::UdpSocket socket;
    std::uint32_t host_id = 0;
    std::atomic<bool> running{false};
    std::thread net_thread;
    std::thread send_thread;

    // Client state; written by the net thread, read by the send thread.
    std::mutex client_mutex;
    Net::Endpoint client{};
    std::uint32_t client_id = 0;
    std::uint32_t last_seq = 0;
    std::uint64_t echo_time_us = 0;
    std::uint64_t last_heard_us = 0;
    std::uint64_t last_input_us = 0;
    std::uint64_t last_keyframe_request_us = 0;
    bool input_live = false; ///< the partner's input is currently applied
    std::atomic<bool> client_connected{false};
    std::atomic<bool> force_resend{false};

    // Latest captured frame, raw 32-bit pixels from the renderer.
    std::mutex frame_mutex;
    std::condition_variable frame_cv;
    std::vector<std::uint8_t> latest_pixels;
    std::uint32_t latest_width = 0;
    std::uint32_t latest_height = 0;
    bool latest_bgra = true;
    bool latest_new = false;
};

} // namespace Deckpad
