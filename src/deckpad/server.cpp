// Copyright 2026 Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the misc/licenses/gplv2.txt file included.

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <random>
#include <zstd.h>
#include "common/deckpad_link.h"
#include "deckpad/protocol.h"
#include "deckpad/server.h"

namespace Deckpad {

namespace {
constexpr int MaxCirclePad = 0x9A;
constexpr std::uint64_t StaleInputMicros = 250'000;

void Log(const char* fmt, auto... args) {
    std::fprintf(stderr, "[deckpad] ");
    std::fprintf(stderr, fmt, args...);
    std::fprintf(stderr, "\n");
}

InputState ToInputState(const Proto::Input& in) {
    InputState state;
    state.buttons = in.buttons & Proto::ButtonMask;
    state.touch_pressed = (in.flags & Proto::FlagTouch) != 0;
    state.touch_x = std::min<std::uint16_t>(in.touch_x, 319);
    state.touch_y = std::min<std::uint16_t>(in.touch_y, 239);
    state.circle_pad_set = (in.flags & Proto::FlagCirclePad) != 0;
    state.circle_pad_x =
        static_cast<s16>(std::clamp<int>(in.circle_x, -MaxCirclePad, MaxCirclePad));
    state.circle_pad_y =
        static_cast<s16>(std::clamp<int>(in.circle_y, -MaxCirclePad, MaxCirclePad));
    return state;
}

/// Converts 32-bit pixels to RGB565.
void ToRgb565(const std::uint8_t* src, std::size_t count, bool bgra, std::uint16_t* dst) {
    const int r_index = bgra ? 2 : 0;
    const int b_index = bgra ? 0 : 2;
    for (std::size_t i = 0; i < count; i++) {
        const std::uint8_t* p = src + i * 4;
        dst[i] = static_cast<std::uint16_t>(((p[r_index] >> 3) << 11) | ((p[1] >> 2) << 5) |
                                            (p[b_index] >> 3));
    }
}
} // namespace

Server::Server() {
    std::random_device rd;
    host_id = rd() | 1;
}

Server::~Server() {
    Stop();
}

bool Server::Start() {
    if (running.load()) {
        return true;
    }
    if (!socket.Open(Proto::SessionPort)) {
        Log("could not open UDP port %u; the Deck partner will not find this host",
            Proto::SessionPort);
        return false;
    }
    running = true;
    SetFrameSink([this](const u8* pixels, u32 width, u32 height, bool bgra) {
        OnFrame(pixels, width, height, bgra);
    });
    net_thread = std::thread([this] { NetLoop(); });
    send_thread = std::thread([this] { SendLoop(); });
    Log("listening on UDP %u (host id %08x)", Proto::SessionPort, host_id);
    return true;
}

void Server::Stop() {
    if (!running.exchange(false)) {
        return;
    }
    SetFrameSink(nullptr);
    {
        std::scoped_lock lock{client_mutex};
        if (client_connected) {
            Proto::Bye bye;
            bye.id = host_id;
            socket.SendTo(client, &bye, sizeof(bye));
        }
    }
    frame_cv.notify_all();
    if (net_thread.joinable()) {
        net_thread.join();
    }
    if (send_thread.joinable()) {
        send_thread.join();
    }
    socket.Close();
    SetInput({});
    SetCaptureWanted(false);
    client_connected = false;
}

void Server::DropClient(const char* reason) {
    // Caller holds client_mutex.
    if (!client_connected) {
        return;
    }
    Log("partner %s dropped (%s)", client.ToString().c_str(), reason);
    client_connected = false;
    client = {};
    client_id = 0;
    input_live = false;
    // Release everything so nothing stays held while the Deck is gone.
    SetInput({});
    SetCaptureWanted(false);
}

void Server::NetLoop() {
    std::vector<std::uint8_t> buffer(2048);
    std::uint64_t next_beacon = 0;
    std::uint64_t next_keepalive = 0;
    const std::string name = Net::HostName();

    Proto::Beacon beacon;
    beacon.host_id = host_id;
    std::snprintf(beacon.name, sizeof(beacon.name), "%s", name.c_str());

    while (running) {
        const std::uint64_t now = Net::NowMicros();

        if (now >= next_beacon) {
            socket.SendTo({Net::BroadcastAddress, Proto::DiscoveryPort}, &beacon, sizeof(beacon));
            next_beacon = now + std::chrono::microseconds(Proto::BeaconInterval).count();
        }

        {
            std::scoped_lock lock{client_mutex};
            if (client_connected) {
                if (now - last_heard_us > std::chrono::microseconds(Proto::Timeout).count()) {
                    DropClient("silent");
                } else if (input_live && now - last_input_us > StaleInputMicros) {
                    // The Deck sends its full state every 8 ms. Silence this long means Wi-Fi or
                    // the Deck stalled: release everything now instead of at the session timeout,
                    // so a held direction never keeps walking. The next packet restores it.
                    SetInput({});
                    input_live = false;
                } else if (now >= next_keepalive) {
                    Proto::Keepalive keepalive;
                    keepalive.host_id = host_id;
                    keepalive.echo_time_us = echo_time_us;
                    keepalive.echo_seq = last_seq;
                    socket.SendTo(client, &keepalive, sizeof(keepalive));
                    next_keepalive =
                        now + std::chrono::microseconds(Proto::KeepaliveInterval).count();
                }
            }
        }

        Net::Endpoint from;
        const int size = socket.Receive(buffer.data(), buffer.size(), from, 5);
        if (size < 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10)); // don't spin on errors
            continue;
        }
        if (size == 0) {
            continue;
        }
        const void* data = buffer.data();

        if (Proto::Is<Proto::Query>(data, size, Proto::Type::Query)) {
            socket.SendTo(from, &beacon, sizeof(beacon));
            continue;
        }

        if (Proto::Is<Proto::Hello>(data, size, Proto::Type::Hello)) {
            Proto::Hello hello;
            std::memcpy(&hello, data, sizeof(hello));
            std::scoped_lock lock{client_mutex};
            if (!client_connected || client != from || client_id != hello.client_id) {
                // The newest partner always wins: a Deck that rejoins replaces its old session.
                Log("partner %s joined (client %08x)", from.ToString().c_str(), hello.client_id);
                SetInput({});
                client = from;
                client_id = hello.client_id;
                last_seq = 0;
                echo_time_us = 0;
                client_connected = true;
                SetCaptureWanted(true);
            }
            last_heard_us = Net::NowMicros();
            RequestResend();
            Proto::Welcome welcome;
            welcome.host_id = host_id;
            welcome.client_id = hello.client_id;
            socket.SendTo(from, &welcome, sizeof(welcome));
            continue;
        }

        if (Proto::Is<Proto::Input>(data, size, Proto::Type::Input)) {
            Proto::Input input;
            std::memcpy(&input, data, sizeof(input));
            std::scoped_lock lock{client_mutex};
            if (!client_connected || from != client || input.client_id != client_id) {
                continue; // a stale partner; it will send Hello again
            }
            last_heard_us = Net::NowMicros();
            // Full state with a sequence number: apply only if newer (wrap-safe).
            if (last_seq != 0 && static_cast<std::int32_t>(input.seq - last_seq) <= 0) {
                continue;
            }
            last_seq = input.seq;
            echo_time_us = input.client_time_us;
            SetInput(ToInputState(input));
            last_input_us = last_heard_us;
            input_live = true;
            if ((input.flags & Proto::FlagKeyframe) &&
                last_heard_us - last_keyframe_request_us >=
                    static_cast<std::uint64_t>(
                        std::chrono::microseconds(Proto::KeyframeRequestGap).count())) {
                last_keyframe_request_us = last_heard_us;
                RequestResend();
            }
            if (input.flags & Proto::FlagPing) {
                Proto::Keepalive pong;
                pong.host_id = host_id;
                pong.echo_time_us = input.client_time_us;
                pong.echo_seq = input.seq;
                socket.SendTo(from, &pong, sizeof(pong));
            }
            continue;
        }

        if (Proto::Is<Proto::Bye>(data, size, Proto::Type::Bye)) {
            Proto::Bye bye;
            std::memcpy(&bye, data, sizeof(bye));
            std::scoped_lock lock{client_mutex};
            if (client_connected && from == client && bye.id == client_id) {
                DropClient("said bye");
            }
            continue;
        }
    }
}

void Server::RequestResend() {
    {
        std::scoped_lock lock{frame_mutex};
        force_resend = true;
    }
    frame_cv.notify_all();
}

void Server::OnFrame(const std::uint8_t* pixels, std::uint32_t width, std::uint32_t height,
                     bool bgra) {
    {
        std::scoped_lock lock{frame_mutex};
        latest_pixels.assign(pixels, pixels + static_cast<std::size_t>(width) * height * 4);
        latest_width = width;
        latest_height = height;
        latest_bgra = bgra;
        latest_new = true;
    }
    frame_cv.notify_one();
}

void Server::SendLoop() {
    ZSTD_CCtx* cctx = ZSTD_createCCtx();
    std::vector<std::uint8_t> raw;
    std::vector<std::uint16_t> rgb565;
    std::vector<std::uint16_t> last_sent;
    std::vector<std::uint16_t> payload;
    std::vector<std::uint8_t> compressed;
    std::vector<std::uint8_t> packet(sizeof(Proto::FrameChunk) + Proto::MaxChunkPayload);
    std::uint32_t width = 0, height = 0;
    std::uint32_t frame_id = 0;
    std::uint64_t last_send_us = 0;
    std::uint64_t last_key_us = 0;

    while (running) {
        bool have_new = false;
        bool bgra = true;
        {
            std::unique_lock lock{frame_mutex};
            frame_cv.wait_for(lock, Proto::FrameRefresh,
                              [this] { return !running || latest_new || force_resend.load(); });
            if (!running) {
                break;
            }
            if (latest_new) {
                raw.swap(latest_pixels);
                width = latest_width;
                height = latest_height;
                bgra = latest_bgra;
                latest_new = false;
                have_new = true;
            }
        }

        if (!client_connected) {
            // Keep last_sent: a Deck that (re)joins while the game is paused or not yet drawing
            // still gets the last picture at once.
            if (have_new) {
                rgb565.resize(static_cast<std::size_t>(width) * height);
                ToRgb565(raw.data(), rgb565.size(), bgra, rgb565.data());
                last_sent = rgb565;
            }
            continue;
        }

        bool changed = false;
        if (have_new) {
            rgb565.resize(static_cast<std::size_t>(width) * height);
            ToRgb565(raw.data(), rgb565.size(), bgra, rgb565.data());
            changed = rgb565 != last_sent;
        }
        const std::uint64_t now = Net::NowMicros();
        const bool refresh_due =
            !last_sent.empty() &&
            now - last_send_us >= std::chrono::microseconds(Proto::FrameRefresh).count();
        const bool forced = force_resend.exchange(false);
        if (!changed && !refresh_due && !forced) {
            continue;
        }
        if (changed && last_sent.size() != rgb565.size()) {
            last_sent.clear(); // size changed: no valid base for a delta
        }
        if (last_sent.empty() && !changed) {
            continue; // nothing captured yet
        }

        // Key frame on join/request, periodically, or with no base; otherwise a delta against
        // the previous frame sent (all zeros when only refreshing, so a client that lost the last
        // delta notices the gap within FrameRefresh and asks for a key frame).
        const bool key = forced || last_sent.empty() ||
                         now - last_key_us >=
                             std::chrono::microseconds(Proto::KeyframeInterval).count();
        if (key) {
            if (changed) {
                last_sent = rgb565;
            }
            payload = last_sent;
        } else {
            payload.resize(last_sent.size());
            const std::vector<std::uint16_t>& next = changed ? rgb565 : last_sent;
            for (std::size_t i = 0; i < payload.size(); i++) {
                payload[i] = static_cast<std::uint16_t>(next[i] ^ last_sent[i]);
            }
            if (changed) {
                last_sent = rgb565;
            }
        }

        const std::size_t src_size = payload.size() * sizeof(std::uint16_t);
        compressed.resize(ZSTD_compressBound(src_size));
        const std::size_t csize = ZSTD_compressCCtx(cctx, compressed.data(), compressed.size(),
                                                    payload.data(), src_size, 1);
        if (ZSTD_isError(csize)) {
            continue;
        }

        Proto::FrameChunk chunk;
        {
            std::scoped_lock lock{client_mutex};
            if (!client_connected) {
                continue;
            }
            chunk.echo_time_us = echo_time_us;
            chunk.echo_seq = last_seq;
        }
        chunk.frame_id = ++frame_id;
        chunk.format = key ? Proto::PixelFormat::Rgb565Zstd : Proto::PixelFormat::Rgb565XorZstd;
        chunk.total_size = static_cast<std::uint32_t>(csize);
        chunk.width = static_cast<std::uint16_t>(width);
        chunk.height = static_cast<std::uint16_t>(height);
        chunk.chunk_count = static_cast<std::uint16_t>((csize + Proto::MaxChunkPayload - 1) /
                                                       Proto::MaxChunkPayload);

        Net::Endpoint to;
        {
            std::scoped_lock lock{client_mutex};
            to = client;
        }
        for (std::uint16_t i = 0; i < chunk.chunk_count; i++) {
            chunk.chunk_index = i;
            const std::size_t offset = static_cast<std::size_t>(i) * Proto::MaxChunkPayload;
            const std::size_t len = std::min(Proto::MaxChunkPayload, csize - offset);
            std::memcpy(packet.data(), &chunk, sizeof(chunk));
            std::memcpy(packet.data() + sizeof(chunk), compressed.data() + offset, len);
            socket.SendTo(to, packet.data(), sizeof(chunk) + len);
        }
        last_send_us = now;
        if (key) {
            last_key_us = now;
        }
    }
    ZSTD_freeCCtx(cctx);
}

} // namespace Deckpad
