// Copyright 2026 Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the misc/licenses/gplv2.txt file included.

// Etrian Deck partner app: runs on the Steam Deck, finds the emulator on the LAN by itself, shows
// the 3DS bottom screen full-screen and sends touch and buttons back.
//
//   deckpad-client [--host <ip>] [--windowed] [--stats] [--sharp]
//
// Desktop testing keys: arrows = D-pad, X = A, Z = B, S = X, A = Y, Q = L, W = R,
// Enter = Start, Backspace = Select, mouse = touch, F1 = stats in the title, Esc = quit.

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <vector>
#define SDL_MAIN_HANDLED
#include <SDL.h>
#include <zstd.h>
#include "deckpad/net.h"
#include "deckpad/protocol.h"

using namespace Deckpad;

namespace {

constexpr int ScreenW = 320;
constexpr int ScreenH = 240;
constexpr int MaxCirclePad = 0x9A;
constexpr float StickDeadzone = 0.15f;
constexpr std::uint64_t SpikeMicros = 20'000;

enum class LinkState { Discovering, Joining, Connected };

const char* StateName(LinkState s) {
    switch (s) {
    case LinkState::Discovering:
        return "looking for the Steam Machine";
    case LinkState::Joining:
        return "joining";
    case LinkState::Connected:
        return "connected";
    }
    return "?";
}

struct Options {
    std::optional<std::uint32_t> host;
    bool windowed = false;
    bool stats = false;
    bool sharp = false;
};

struct Stats {
    std::mutex mutex;
    std::uint64_t rtt_sum = 0;
    std::uint64_t rtt_count = 0;
    std::uint64_t rtt_max = 0;
    std::uint64_t rtt_last = 0;
    std::uint64_t spikes = 0;
    std::uint64_t frames = 0;
    std::uint64_t frames_dropped = 0;
    std::uint64_t bytes = 0;
};

class Link {
public:
    explicit Link(const Options& options) : options(options) {
        std::random_device rd;
        client_id = rd() | 1;
    }

    bool Start() {
        if (!session.Open(0)) {
            std::fprintf(stderr, "[deckpad] cannot open a UDP socket\n");
            return false;
        }
        // Passive discovery; failing to bind it is fine, active queries still work.
        discovery.Open(Proto::DiscoveryPort, /*shared=*/true);
        if (options.host) {
            std::scoped_lock lock{mutex};
            host = {*options.host, Proto::SessionPort};
            remembered = host;
        }
        running = true;
        thread = std::thread([this] { Loop(); });
        return true;
    }

    void Stop() {
        if (!running.exchange(false)) {
            return;
        }
        if (thread.joinable()) {
            thread.join();
        }
        std::scoped_lock lock{mutex};
        if (state == LinkState::Connected) {
            Proto::Bye bye;
            bye.id = client_id;
            session.SendTo(host, &bye, sizeof(bye));
        }
    }

    /// Sends the full input state now. Called from the main thread on every change and as a
    /// heartbeat; never blocks.
    void SendInput(std::uint32_t buttons, bool touch, int tx, int ty, bool circle, int cx, int cy,
                   bool ping) {
        Net::Endpoint to;
        {
            std::scoped_lock lock{mutex};
            if (state != LinkState::Connected) {
                return;
            }
            to = host;
        }
        Proto::Input input;
        input.client_id = client_id;
        input.seq = ++seq;
        input.client_time_us = Net::NowMicros();
        input.buttons = buttons;
        input.flags = static_cast<std::uint8_t>(
            (touch ? Proto::FlagTouch : 0) | (circle ? Proto::FlagCirclePad : 0) |
            (ping ? Proto::FlagPing : 0) |
            (WantKeyframe(input.client_time_us) ? Proto::FlagKeyframe : 0));
        input.touch_x = static_cast<std::uint16_t>(std::clamp(tx, 0, ScreenW - 1));
        input.touch_y = static_cast<std::uint16_t>(std::clamp(ty, 0, ScreenH - 1));
        input.circle_x = static_cast<std::int16_t>(std::clamp(cx, -MaxCirclePad, MaxCirclePad));
        input.circle_y = static_cast<std::int16_t>(std::clamp(cy, -MaxCirclePad, MaxCirclePad));
        if (ping) {
            ping_seq = input.seq;
        }
        session.SendTo(to, &input, sizeof(input));
    }

    /// Main thread only. Asks for a key frame at most every key_backoff (250 ms doubling to 1 s),
    /// and never while one is already arriving, so a lossy link is not flooded with key frames.
    bool WantKeyframe(std::uint64_t now) {
        if (!need_keyframe) {
            key_backoff_us = 250'000;
            next_key_request_us = 0;
            return false;
        }
        const std::uint64_t started = key_assembly_started_us.load();
        if (started != 0 && now - started < 300'000) {
            return false;
        }
        if (now < next_key_request_us) {
            return false;
        }
        next_key_request_us = now + key_backoff_us;
        key_backoff_us = std::min<std::uint64_t>(key_backoff_us * 2, 1'000'000);
        return true;
    }

    LinkState State() {
        std::scoped_lock lock{mutex};
        return state;
    }

    std::string HostDescription() {
        std::scoped_lock lock{mutex};
        return host_name.empty() ? host.ToString() : host_name + " (" + host.ToString() + ")";
    }

    /// Takes the newest decoded frame, if one arrived since the last call.
    bool TakeFrame(std::vector<std::uint16_t>& out) {
        std::scoped_lock lock{frame_mutex};
        if (!frame_new) {
            return false;
        }
        out.swap(frame_pixels);
        frame_new = false;
        return true;
    }

    Stats stats;

private:
    void SetState(LinkState next) {
        // Caller holds mutex.
        if (state != next) {
            std::fprintf(stderr, "[deckpad] %s\n", StateName(next));
            state = next;
        }
    }

    void Loop() {
        std::vector<std::uint8_t> buffer(2048);
        std::uint64_t next_query = 0;
        std::uint64_t next_hello = 0;

        while (running) {
            const std::uint64_t now = Net::NowMicros();
            {
                std::scoped_lock lock{mutex};
                if (state == LinkState::Discovering && now >= next_query) {
                    Proto::Query query;
                    session.SendTo({Net::BroadcastAddress, Proto::SessionPort}, &query,
                                   sizeof(query));
                    if (remembered.address != 0) {
                        session.SendTo(remembered, &query, sizeof(query));
                    }
                    next_query = now + 300'000;
                }
                if (state == LinkState::Joining && now >= next_hello) {
                    Proto::Hello hello;
                    hello.client_id = client_id;
                    session.SendTo(host, &hello, sizeof(hello));
                    next_hello = now + 200'000;
                    if (now - join_started > std::chrono::microseconds(Proto::Timeout).count()) {
                        SetState(LinkState::Discovering);
                    }
                }
                if (state == LinkState::Connected &&
                    now - last_heard > std::chrono::microseconds(Proto::Timeout).count()) {
                    std::fprintf(stderr, "[deckpad] host went quiet, reconnecting\n");
                    SetState(LinkState::Discovering);
                }
            }

            Net::Endpoint from;
            int size = session.Receive(buffer.data(), buffer.size(), from, 2);
            if (size > 0) {
                Handle(buffer.data(), static_cast<std::size_t>(size), from);
            }
            if (discovery.IsOpen()) {
                size = discovery.Receive(buffer.data(), buffer.size(), from, 0);
                if (size > 0) {
                    Handle(buffer.data(), static_cast<std::size_t>(size), from);
                }
            }
        }
    }

    void Handle(const std::uint8_t* data, std::size_t size, const Net::Endpoint& from) {
        const std::uint64_t now = Net::NowMicros();

        if (Proto::Is<Proto::Beacon>(data, size, Proto::Type::Beacon)) {
            Proto::Beacon beacon;
            std::memcpy(&beacon, data, sizeof(beacon));
            beacon.name[sizeof(beacon.name) - 1] = 0;
            const Net::Endpoint endpoint{from.address, beacon.session_port};
            std::scoped_lock lock{mutex};
            if (options.host && from.address != *options.host) {
                return;
            }
            const bool restarted =
                state == LinkState::Connected && endpoint == host && beacon.host_id != host_id;
            if (state == LinkState::Discovering || restarted) {
                if (restarted) {
                    std::fprintf(stderr, "[deckpad] emulator restarted, rejoining\n");
                }
                host = endpoint;
                remembered = endpoint;
                host_name = beacon.name;
                join_started = now;
                SetState(LinkState::Joining);
            }
            return;
        }

        if (Proto::Is<Proto::Welcome>(data, size, Proto::Type::Welcome)) {
            Proto::Welcome welcome;
            std::memcpy(&welcome, data, sizeof(welcome));
            std::scoped_lock lock{mutex};
            if (from == host && welcome.client_id == client_id) {
                host_id = welcome.host_id;
                last_heard = now;
                if (state != LinkState::Connected) {
                    std::fprintf(stderr, "[deckpad] connected to %s\n", host.ToString().c_str());
                    // A new session (or a restarted emulator numbering frames from 1 again): never
                    // apply a delta to a picture from before it.
                    // The host sends a key frame on Hello: don't ask for a second one.
                    assembling = false;
                    have_reference = false;
                    have_done = false;
                    key_assembly_started_us = 0;
                    need_keyframe = false;
                }
                SetState(LinkState::Connected);
            }
            return;
        }

        if (Proto::Is<Proto::Keepalive>(data, size, Proto::Type::Keepalive)) {
            Proto::Keepalive keepalive;
            std::memcpy(&keepalive, data, sizeof(keepalive));
            {
                std::scoped_lock lock{mutex};
                if (from != host || state != LinkState::Connected) {
                    return;
                }
                last_heard = now;
            }
            if (keepalive.echo_seq != 0 && keepalive.echo_seq == ping_seq.load()) {
                ping_seq = 0;
                RecordRtt(now - keepalive.echo_time_us);
            }
            return;
        }

        if (Proto::Is<Proto::FrameChunk>(data, size, Proto::Type::FrameChunk)) {
            {
                std::scoped_lock lock{mutex};
                if (from != host || state != LinkState::Connected) {
                    return;
                }
                last_heard = now;
            }
            OnChunk(data, size);
            return;
        }

        if (Proto::Is<Proto::Bye>(data, size, Proto::Type::Bye)) {
            std::scoped_lock lock{mutex};
            if (from == host) {
                std::fprintf(stderr, "[deckpad] host closed the session\n");
                SetState(LinkState::Discovering);
            }
            return;
        }
    }

    void RecordRtt(std::uint64_t rtt) {
        std::scoped_lock lock{stats.mutex};
        stats.rtt_last = rtt;
        stats.rtt_sum += rtt;
        stats.rtt_count++;
        stats.rtt_max = std::max(stats.rtt_max, rtt);
        if (rtt > SpikeMicros) {
            stats.spikes++;
            std::fprintf(stderr, "[deckpad] latency spike: %.1f ms round trip\n", rtt / 1000.0);
        }
    }

    void OnChunk(const std::uint8_t* data, std::size_t size) {
        Proto::FrameChunk chunk;
        std::memcpy(&chunk, data, sizeof(chunk));
        const std::uint8_t* payload = data + sizeof(chunk);
        const std::size_t payload_size = size - sizeof(chunk);
        if ((chunk.format != Proto::PixelFormat::Rgb565Zstd &&
             chunk.format != Proto::PixelFormat::Rgb565XorZstd) ||
            chunk.chunk_count == 0 || chunk.chunk_index >= chunk.chunk_count || chunk.width == 0 ||
            chunk.height == 0 || chunk.width > 1024 || chunk.height > 1024 ||
            chunk.total_size > ScreenW * ScreenH * 2 + 4096 ||
            chunk.total_size >
                static_cast<std::uint32_t>(chunk.chunk_count) * Proto::MaxChunkPayload) {
            return;
        }
        {
            std::scoped_lock lock{stats.mutex};
            stats.bytes += size;
        }

        if (assembling && static_cast<std::int32_t>(chunk.frame_id - assembly_id) < 0) {
            return; // older than the frame in progress
        }
        if (have_done && static_cast<std::int32_t>(chunk.frame_id - last_done_id) <= 0) {
            return; // a late or duplicated packet of a frame already finished: never rewind
        }
        if (!assembling || chunk.frame_id != assembly_id) {
            if (assembling && assembly_received < assembly_count) {
                std::scoped_lock lock{stats.mutex};
                stats.frames_dropped++;
            }
            assembling = true;
            assembly_id = chunk.frame_id;
            assembly_count = chunk.chunk_count;
            assembly_received = 0;
            assembly_size = chunk.total_size;
            assembly_width = chunk.width;
            assembly_height = chunk.height;
            assembly_format = chunk.format;
            key_assembly_started_us =
                chunk.format == Proto::PixelFormat::Rgb565Zstd ? Net::NowMicros() : 0;
            assembly.assign(assembly_size, 0);
            have_chunk.assign(assembly_count, false);
        }
        if (chunk.chunk_count != assembly_count || chunk.total_size != assembly_size ||
            chunk.format != assembly_format || have_chunk[chunk.chunk_index]) {
            return;
        }
        const std::size_t offset =
            static_cast<std::size_t>(chunk.chunk_index) * Proto::MaxChunkPayload;
        if (offset + payload_size > assembly_size) {
            return;
        }
        std::memcpy(assembly.data() + offset, payload, payload_size);
        have_chunk[chunk.chunk_index] = true;
        if (++assembly_received < assembly_count) {
            return;
        }

        // Complete.
        assembling = false;
        key_assembly_started_us = 0;
        last_done_id = assembly_id;
        have_done = true;
        decoded.resize(static_cast<std::size_t>(assembly_width) * assembly_height);
        const std::size_t out =
            ZSTD_decompress(decoded.data(), decoded.size() * 2, assembly.data(), assembly.size());
        if (ZSTD_isError(out) || out != decoded.size() * 2) {
            need_keyframe = true;
            have_reference = false;
            std::scoped_lock lock{stats.mutex};
            stats.frames_dropped++;
            return;
        }
        if (assembly_format == Proto::PixelFormat::Rgb565Zstd) {
            reference.swap(decoded);
            have_reference = true;
            need_keyframe = false;
        } else if (have_reference && assembly_id == reference_id + 1 &&
                   reference.size() == decoded.size()) {
            for (std::size_t i = 0; i < reference.size(); i++) {
                reference[i] ^= decoded[i];
            }
        } else {
            // The delta's base frame never arrived: ask for a key frame in the next input packet.
            need_keyframe = true;
            have_reference = false;
            std::scoped_lock lock{stats.mutex};
            stats.frames_dropped++;
            return;
        }
        reference_id = assembly_id;
        {
            std::scoped_lock lock{stats.mutex};
            stats.frames++;
        }
        std::scoped_lock lock{frame_mutex};
        frame_pixels = reference;
        frame_width = assembly_width;
        frame_height = assembly_height;
        frame_new = true;
    }

    Options options;
    std::uint32_t client_id = 0;
    std::atomic<std::uint32_t> seq{0};
    std::atomic<std::uint32_t> ping_seq{0};

    Net::UdpSocket session;
    Net::UdpSocket discovery;
    std::atomic<bool> running{false};
    std::thread thread;

    std::mutex mutex;
    LinkState state = LinkState::Discovering;
    Net::Endpoint host{};
    Net::Endpoint remembered{};
    std::string host_name;
    std::uint32_t host_id = 0;
    std::uint64_t last_heard = 0;
    std::uint64_t join_started = 0;

    // Reassembly (net thread only).
    bool assembling = false;
    std::uint32_t assembly_id = 0;
    std::uint16_t assembly_count = 0;
    std::uint16_t assembly_received = 0;
    std::uint32_t assembly_size = 0;
    std::uint16_t assembly_width = 0;
    std::uint16_t assembly_height = 0;
    Proto::PixelFormat assembly_format = Proto::PixelFormat::Rgb565Zstd;
    std::vector<std::uint8_t> assembly;
    // Delta decoding: the last complete frame, which the next delta (reference_id + 1) applies to.
    std::vector<std::uint16_t> reference;
    std::uint32_t reference_id = 0;
    bool have_reference = false;
    std::atomic<bool> need_keyframe{false};
    std::atomic<std::uint64_t> key_assembly_started_us{0}; ///< 0 = no key frame arriving
    std::uint32_t last_done_id = 0;                        ///< newest frame finished (net thread)
    bool have_done = false;
    std::uint64_t next_key_request_us = 0; ///< main thread
    std::uint64_t key_backoff_us = 250'000;
    std::vector<bool> have_chunk;
    std::vector<std::uint16_t> decoded;

    std::mutex frame_mutex;
    std::vector<std::uint16_t> frame_pixels;
    std::uint16_t frame_width = 0;
    std::uint16_t frame_height = 0;
    bool frame_new = false;
};

struct InputTracker {
    std::uint32_t buttons = 0;
    bool touch = false;
    int touch_x = 0;
    int touch_y = 0;
    SDL_FingerID finger = -1;
    bool mouse_down = false;
    float stick_x = 0.0f;
    float stick_y = 0.0f;
    std::uint32_t keyboard_buttons = 0;
    std::uint32_t pad_buttons = 0;

    bool CircleSet() const {
        return std::hypot(stick_x, stick_y) > StickDeadzone;
    }
    int CircleX() const {
        return static_cast<int>(std::lround(std::clamp(stick_x, -1.0f, 1.0f) * MaxCirclePad));
    }
    int CircleY() const {
        // SDL's Y axis points down; the 3DS circle pad's points up.
        return static_cast<int>(std::lround(std::clamp(-stick_y, -1.0f, 1.0f) * MaxCirclePad));
    }
};

std::uint32_t PadButton(Uint8 button) {
    // Positional mapping: the Deck's face buttons sit where the 3DS buttons do.
    switch (button) {
    case SDL_CONTROLLER_BUTTON_A: // bottom
        return Proto::ButtonB;
    case SDL_CONTROLLER_BUTTON_B: // right
        return Proto::ButtonA;
    case SDL_CONTROLLER_BUTTON_X: // left
        return Proto::ButtonY;
    case SDL_CONTROLLER_BUTTON_Y: // top
        return Proto::ButtonX;
    case SDL_CONTROLLER_BUTTON_LEFTSHOULDER:
        return Proto::ButtonL;
    case SDL_CONTROLLER_BUTTON_RIGHTSHOULDER:
        return Proto::ButtonR;
    case SDL_CONTROLLER_BUTTON_START:
        return Proto::ButtonStart;
    case SDL_CONTROLLER_BUTTON_BACK:
        return Proto::ButtonSelect;
    case SDL_CONTROLLER_BUTTON_DPAD_UP:
        return Proto::ButtonUp;
    case SDL_CONTROLLER_BUTTON_DPAD_DOWN:
        return Proto::ButtonDown;
    case SDL_CONTROLLER_BUTTON_DPAD_LEFT:
        return Proto::ButtonLeft;
    case SDL_CONTROLLER_BUTTON_DPAD_RIGHT:
        return Proto::ButtonRight;
    default:
        return 0;
    }
}

std::uint32_t KeyButton(SDL_Keycode key) {
    switch (key) {
    case SDLK_x:
        return Proto::ButtonA;
    case SDLK_z:
        return Proto::ButtonB;
    case SDLK_s:
        return Proto::ButtonX;
    case SDLK_a:
        return Proto::ButtonY;
    case SDLK_q:
        return Proto::ButtonL;
    case SDLK_w:
        return Proto::ButtonR;
    case SDLK_RETURN:
        return Proto::ButtonStart;
    case SDLK_BACKSPACE:
        return Proto::ButtonSelect;
    case SDLK_UP:
        return Proto::ButtonUp;
    case SDLK_DOWN:
        return Proto::ButtonDown;
    case SDLK_LEFT:
        return Proto::ButtonLeft;
    case SDLK_RIGHT:
        return Proto::ButtonRight;
    default:
        return 0;
    }
}

/// The 4:3 rectangle the bottom screen fills inside the window.
SDL_Rect ScreenRect(int window_w, int window_h) {
    int w = window_w;
    int h = window_w * ScreenH / ScreenW;
    if (h > window_h) {
        h = window_h;
        w = window_h * ScreenW / ScreenH;
    }
    return {(window_w - w) / 2, (window_h - h) / 2, w, h};
}

/// Window pixel -> bottom-screen pixel. Returns false when outside the screen.
bool ToScreen(const SDL_Rect& rect, float px, float py, int& sx, int& sy) {
    const float fx = (px - rect.x) / rect.w;
    const float fy = (py - rect.y) / rect.h;
    sx = std::clamp(static_cast<int>(fx * ScreenW), 0, ScreenW - 1);
    sy = std::clamp(static_cast<int>(fy * ScreenH), 0, ScreenH - 1);
    return fx >= 0.0f && fx < 1.0f && fy >= 0.0f && fy < 1.0f;
}

Options ParseArgs(int argc, char** argv) {
    Options options;
    for (int i = 1; i < argc; i++) {
        const std::string arg = argv[i];
        if (arg == "--host" && i + 1 < argc) {
            options.host = Net::ParseIPv4(argv[++i]);
            if (!options.host) {
                std::fprintf(stderr, "[deckpad] bad --host address\n");
            }
        } else if (arg == "--windowed") {
            options.windowed = true;
        } else if (arg == "--stats") {
            options.stats = true;
        } else if (arg == "--sharp") {
            options.sharp = true;
        }
    }
    return options;
}

} // namespace

int main(int argc, char** argv) {
    const Options options = ParseArgs(argc, argv);

    SDL_SetMainReady();
    SDL_SetHint(SDL_HINT_RENDER_SCALE_QUALITY, options.sharp ? "0" : "1");
    SDL_SetHint(SDL_HINT_TOUCH_MOUSE_EVENTS, "0"); // touch is handled as touch, not as a mouse
    SDL_SetHint(SDL_HINT_MOUSE_TOUCH_EVENTS, "0");
    SDL_SetHint(SDL_HINT_GAMECONTROLLER_USE_BUTTON_LABELS, "0"); // positions, not labels
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMECONTROLLER | SDL_INIT_EVENTS) != 0) {
        std::fprintf(stderr, "[deckpad] SDL_Init failed: %s\n", SDL_GetError());
        return 1;
    }

    Uint32 window_flags = SDL_WINDOW_ALLOW_HIGHDPI;
    if (!options.windowed) {
        window_flags |= SDL_WINDOW_FULLSCREEN_DESKTOP;
    } else {
        window_flags |= SDL_WINDOW_RESIZABLE;
    }
    SDL_Window* window = SDL_CreateWindow("Etrian Deck", SDL_WINDOWPOS_CENTERED,
                                          SDL_WINDOWPOS_CENTERED, 1067, 800, window_flags);
    if (!window) {
        std::fprintf(stderr, "[deckpad] window failed: %s\n", SDL_GetError());
        return 1;
    }
    // No vsync: input is read and sent every loop and must never wait for a display refresh.
    SDL_Renderer* renderer = SDL_CreateRenderer(window, -1, SDL_RENDERER_ACCELERATED);
    if (!renderer) {
        renderer = SDL_CreateRenderer(window, -1, 0);
    }
    if (!renderer) {
        // Without a renderer every draw call silently does nothing: a black screen.
        std::fprintf(stderr, "[deckpad] no renderer: %s\n", SDL_GetError());
        return 1;
    }
    SDL_Texture* texture = SDL_CreateTexture(renderer, SDL_PIXELFORMAT_RGB565,
                                             SDL_TEXTUREACCESS_STREAMING, ScreenW, ScreenH);
    if (!texture) {
        std::fprintf(stderr, "[deckpad] no texture: %s\n", SDL_GetError());
        return 1;
    }
    {
        SDL_RendererInfo info{};
        SDL_GetRendererInfo(renderer, &info);
        std::fprintf(stderr, "[deckpad] video %s, renderer %s\n", SDL_GetCurrentVideoDriver(),
                     info.name ? info.name : "?");
    }
    if (!options.windowed) {
        SDL_ShowCursor(SDL_DISABLE);
    }

    Link link(options);
    if (!link.Start()) {
        return 1;
    }

    InputTracker input;
    SDL_GameController* pad = nullptr;
    std::vector<std::uint16_t> frame;
    bool have_frame = false;
    bool show_stats = options.stats;
    bool redraw = true;
    std::uint64_t last_send = 0;
    std::uint64_t last_ping = 0;
    std::uint64_t last_stats = Net::NowMicros();
    LinkState last_state = LinkState::Discovering;
    bool quit = false;

    auto window_rect = [&] {
        int w = 0, h = 0;
        SDL_GetRendererOutputSize(renderer, &w, &h);
        return ScreenRect(w, h);
    };
    auto window_scale = [&](float& sx, float& sy) {
        int ww = 0, wh = 0, ow = 0, oh = 0;
        SDL_GetWindowSize(window, &ww, &wh);
        SDL_GetRendererOutputSize(renderer, &ow, &oh);
        sx = ww ? static_cast<float>(ow) / ww : 1.0f;
        sy = wh ? static_cast<float>(oh) / wh : 1.0f;
    };

    while (!quit) {
        bool changed = false;
        SDL_Event event;
        // Short wait: wakes at once on input, otherwise ~1 ms so heartbeats and frames flow.
        if (SDL_WaitEventTimeout(&event, 1)) {
            do {
                switch (event.type) {
                case SDL_QUIT:
                    quit = true;
                    break;
                case SDL_CONTROLLERDEVICEADDED:
                    if (!pad) {
                        pad = SDL_GameControllerOpen(event.cdevice.which);
                    }
                    break;
                case SDL_CONTROLLERDEVICEREMOVED:
                    if (pad && event.cdevice.which ==
                                   SDL_JoystickInstanceID(SDL_GameControllerGetJoystick(pad))) {
                        SDL_GameControllerClose(pad);
                        pad = nullptr;
                        input.pad_buttons = 0;
                        input.stick_x = input.stick_y = 0.0f;
                        changed = true;
                    }
                    break;
                case SDL_CONTROLLERBUTTONDOWN:
                case SDL_CONTROLLERBUTTONUP: {
                    const std::uint32_t bit = PadButton(event.cbutton.button);
                    if (bit) {
                        if (event.type == SDL_CONTROLLERBUTTONDOWN) {
                            input.pad_buttons |= bit;
                        } else {
                            input.pad_buttons &= ~bit;
                        }
                        changed = true;
                    }
                    break;
                }
                case SDL_CONTROLLERAXISMOTION: {
                    const float value = event.caxis.value / 32767.0f;
                    const bool was_set = input.CircleSet();
                    const int old_x = input.CircleX(), old_y = input.CircleY();
                    if (event.caxis.axis == SDL_CONTROLLER_AXIS_LEFTX) {
                        input.stick_x = value;
                    } else if (event.caxis.axis == SDL_CONTROLLER_AXIS_LEFTY) {
                        input.stick_y = value;
                    } else {
                        break;
                    }
                    if (input.CircleSet() != was_set ||
                        (input.CircleSet() &&
                         (input.CircleX() != old_x || input.CircleY() != old_y))) {
                        changed = true;
                    }
                    break;
                }
                case SDL_KEYDOWN:
                case SDL_KEYUP: {
                    if (event.type == SDL_KEYDOWN && event.key.keysym.sym == SDLK_ESCAPE) {
                        quit = true;
                        break;
                    }
                    if (event.type == SDL_KEYDOWN && event.key.keysym.sym == SDLK_F1 &&
                        !event.key.repeat) {
                        show_stats = !show_stats;
                        if (!show_stats) {
                            SDL_SetWindowTitle(window, "Etrian Deck");
                        }
                        break;
                    }
                    const std::uint32_t bit = KeyButton(event.key.keysym.sym);
                    if (bit && !event.key.repeat) {
                        if (event.type == SDL_KEYDOWN) {
                            input.keyboard_buttons |= bit;
                        } else {
                            input.keyboard_buttons &= ~bit;
                        }
                        changed = true;
                    }
                    break;
                }
                case SDL_FINGERDOWN:
                case SDL_FINGERMOTION:
                case SDL_FINGERUP: {
                    const SDL_Rect rect = window_rect();
                    int ow = 0, oh = 0;
                    SDL_GetRendererOutputSize(renderer, &ow, &oh);
                    int sx = 0, sy = 0;
                    const bool inside =
                        ToScreen(rect, event.tfinger.x * ow, event.tfinger.y * oh, sx, sy);
                    if (event.type == SDL_FINGERDOWN) {
                        if (!input.touch && inside) {
                            input.finger = event.tfinger.fingerId;
                            input.touch = true;
                            input.touch_x = sx;
                            input.touch_y = sy;
                            changed = true;
                        }
                    } else if (input.touch && event.tfinger.fingerId == input.finger) {
                        if (event.type == SDL_FINGERUP) {
                            input.touch = false;
                            input.finger = -1;
                        } else {
                            // Clamp at the edges so a stroke that slides off stays smooth.
                            input.touch_x = sx;
                            input.touch_y = sy;
                        }
                        changed = true;
                    }
                    break;
                }
                case SDL_MOUSEBUTTONDOWN:
                case SDL_MOUSEBUTTONUP:
                case SDL_MOUSEMOTION: {
                    if (event.type != SDL_MOUSEMOTION && event.button.button != SDL_BUTTON_LEFT) {
                        break;
                    }
                    const int mx = event.type == SDL_MOUSEMOTION ? event.motion.x : event.button.x;
                    const int my = event.type == SDL_MOUSEMOTION ? event.motion.y : event.button.y;
                    float scale_x = 1.0f, scale_y = 1.0f;
                    window_scale(scale_x, scale_y);
                    int sx = 0, sy = 0;
                    const bool inside = ToScreen(window_rect(), mx * scale_x, my * scale_y, sx, sy);
                    if (event.type == SDL_MOUSEBUTTONDOWN && inside && !input.touch) {
                        input.mouse_down = true;
                        input.touch = true;
                        input.touch_x = sx;
                        input.touch_y = sy;
                        changed = true;
                    } else if (event.type == SDL_MOUSEBUTTONUP && input.mouse_down) {
                        input.mouse_down = false;
                        input.touch = false;
                        changed = true;
                    } else if (event.type == SDL_MOUSEMOTION && input.mouse_down) {
                        input.touch_x = sx;
                        input.touch_y = sy;
                        changed = true;
                    }
                    break;
                }
                case SDL_WINDOWEVENT:
                    redraw = true;
                    break;
                default:
                    break;
                }
            } while (SDL_PollEvent(&event));
        }

        input.buttons = input.pad_buttons | input.keyboard_buttons;
        const std::uint64_t now = Net::NowMicros();
        const bool heartbeat =
            now - last_send >= std::chrono::microseconds(Proto::InputHeartbeat).count();
        if (changed || heartbeat) {
            const bool ping = now - last_ping >= 250'000;
            link.SendInput(input.buttons, input.touch, input.touch_x, input.touch_y,
                           input.CircleSet(), input.CircleX(), input.CircleY(), ping);
            if (ping) {
                last_ping = now;
            }
            last_send = now;
        }

        const LinkState state = link.State();
        if (state != last_state) {
            last_state = state;
            redraw = true;
        }

        if (link.TakeFrame(frame) && frame.size() == ScreenW * ScreenH) {
            SDL_UpdateTexture(texture, nullptr, frame.data(), ScreenW * 2);
            have_frame = true;
            redraw = true;
        }

        // Animate the waiting indicator while not connected.
        if (state != LinkState::Connected) {
            redraw = true;
        }

        if (redraw) {
            redraw = false;
            SDL_SetRenderDrawColor(renderer, 0, 0, 0, 255);
            SDL_RenderClear(renderer);
            const SDL_Rect rect = window_rect();
            if (have_frame) {
                SDL_RenderCopy(renderer, texture, nullptr, &rect);
            }
            if (state != LinkState::Connected) {
                // Dim whatever is showing and draw a pulsing bar: "looking for the host".
                SDL_SetRenderDrawBlendMode(renderer, SDL_BLENDMODE_BLEND);
                SDL_SetRenderDrawColor(renderer, 0, 0, 0, have_frame ? 160 : 255);
                SDL_RenderFillRect(renderer, &rect);
                const double t = (now % 1'500'000) / 1'500'000.0;
                const int bar_w = rect.w / 4;
                const SDL_Rect bar{rect.x + static_cast<int>((rect.w - bar_w) * t),
                                   rect.y + rect.h / 2 - 4, bar_w, 8};
                SDL_SetRenderDrawColor(renderer, 90, 160, 255, 255);
                SDL_RenderFillRect(renderer, &bar);
            }
            SDL_RenderPresent(renderer);
        }

        if (now - last_stats >= 2'000'000) {
            Stats& s = link.stats;
            char line[256];
            {
                std::scoped_lock lock{s.mutex};
                const double secs = (now - last_stats) / 1e6;
                std::snprintf(line, sizeof(line),
                              "%s | rtt %.1f ms avg %.1f max %.1f | spikes %llu | %.0f fps | "
                              "dropped %llu | %.0f kbit/s",
                              StateName(state), s.rtt_last / 1000.0,
                              s.rtt_count ? s.rtt_sum / 1000.0 / s.rtt_count : 0.0,
                              s.rtt_max / 1000.0, static_cast<unsigned long long>(s.spikes),
                              s.frames / secs, static_cast<unsigned long long>(s.frames_dropped),
                              s.bytes * 8 / 1000.0 / secs);
                s.rtt_sum = s.rtt_count = s.rtt_max = 0;
                s.frames = s.bytes = 0;
            }
            if (show_stats) {
                std::fprintf(stderr, "[deckpad] %s\n", line);
                SDL_SetWindowTitle(window, line);
            }
            last_stats = now;
        }
    }

    link.Stop();
    if (pad) {
        SDL_GameControllerClose(pad);
    }
    SDL_DestroyTexture(texture);
    SDL_DestroyRenderer(renderer);
    SDL_DestroyWindow(window);
    SDL_Quit();
    return 0;
}
