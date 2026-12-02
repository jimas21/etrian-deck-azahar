// Copyright 2026 Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the misc/licenses/gplv2.txt file included.

// Etrian Deck test host: the real deckpad server with a synthetic "bottom screen" instead of the
// emulator. Strokes drawn on the Deck stay on screen (like drawing a map), pressed buttons light
// up, and the circle pad moves a dot. Use it to test discovery, reconnects, latency and the Deck
// app without a game.
//
//   deckpad-fakehost [--seconds N]

#include <algorithm>
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>
#include <vector>
#include "common/deckpad_link.h"
#include "deckpad/protocol.h"
#include "deckpad/server.h"

namespace {
constexpr int W = 320;
constexpr int H = 240;
std::atomic<bool> stop{false};

void OnSignal(int) {
    stop = true;
}

struct Canvas {
    std::vector<std::uint8_t> bgra = std::vector<std::uint8_t>(W * H * 4);

    void Put(int x, int y, std::uint8_t r, std::uint8_t g, std::uint8_t b) {
        if (x < 0 || y < 0 || x >= W || y >= H) {
            return;
        }
        std::uint8_t* p = &bgra[(y * W + x) * 4];
        p[0] = b;
        p[1] = g;
        p[2] = r;
        p[3] = 255;
    }
    void Fill(int x0, int y0, int w, int h, std::uint8_t r, std::uint8_t g, std::uint8_t b) {
        for (int y = y0; y < y0 + h; y++) {
            for (int x = x0; x < x0 + w; x++) {
                Put(x, y, r, g, b);
            }
        }
    }
    void Line(int x0, int y0, int x1, int y1) {
        const int steps = std::max(std::abs(x1 - x0), std::abs(y1 - y0)) + 1;
        for (int i = 0; i <= steps; i++) {
            const int x = x0 + (x1 - x0) * i / steps;
            const int y = y0 + (y1 - y0) * i / steps;
            Fill(x - 1, y - 1, 3, 3, 250, 230, 120);
        }
    }
};

void DrawBackground(Canvas& c) {
    for (int y = 0; y < H; y++) {
        for (int x = 0; x < W; x++) {
            const bool grid = (x % 16 == 0) || (y % 16 == 0);
            c.Put(x, y, grid ? 40 : 18, grid ? 60 : 26, grid ? 90 : 40);
        }
    }
}
} // namespace

int main(int argc, char** argv) {
    int seconds = 0;
    for (int i = 1; i < argc; i++) {
        if (std::string(argv[i]) == "--seconds" && i + 1 < argc) {
            seconds = std::atoi(argv[++i]);
        }
    }
    std::signal(SIGINT, OnSignal);

    Deckpad::Server server;
    if (!server.Start()) {
        return 1;
    }

    Canvas strokes; // persistent drawing layer, black = empty
    std::fill(strokes.bgra.begin(), strokes.bgra.end(), 0);
    Canvas frame;
    Deckpad::InputState last{};
    bool was_touching = false;
    int last_x = 0, last_y = 0;
    int tick = 0;
    const auto start = std::chrono::steady_clock::now();
    auto next = start;

    std::fprintf(stderr, "[fakehost] running; draw on the Deck, press buttons. Ctrl+C to stop.\n");
    while (!stop) {
        if (seconds > 0 &&
            std::chrono::steady_clock::now() - start > std::chrono::seconds(seconds)) {
            break;
        }
        const Deckpad::InputState in = Deckpad::GetInput();
        if (in.buttons != last.buttons || in.touch_pressed != last.touch_pressed) {
            std::fprintf(stderr, "[fakehost] buttons %03x touch %d (%u,%u)\n", in.buttons,
                         in.touch_pressed, in.touch_x, in.touch_y);
        }
        // Select + Start together clears the drawing.
        if ((in.buttons & (Deckpad::Proto::ButtonSelect | Deckpad::Proto::ButtonStart)) ==
            (Deckpad::Proto::ButtonSelect | Deckpad::Proto::ButtonStart)) {
            std::fill(strokes.bgra.begin(), strokes.bgra.end(), 0);
        }
        if (in.touch_pressed) {
            const int x = in.touch_x, y = in.touch_y;
            if (was_touching) {
                strokes.Line(last_x, last_y, x, y);
            } else {
                strokes.Line(x, y, x, y);
            }
            last_x = x;
            last_y = y;
        }
        was_touching = in.touch_pressed;
        last = in;

        DrawBackground(frame);
        for (std::size_t i = 0; i < frame.bgra.size(); i += 4) {
            if (strokes.bgra[i + 3]) {
                std::copy_n(&strokes.bgra[i], 4, &frame.bgra[i]);
            }
        }
        // 12 button lamps along the top, in HID bit order.
        for (int b = 0; b < 12; b++) {
            const bool on = (in.buttons >> b) & 1;
            frame.Fill(4 + b * 26, 4, 22, 10, on ? 90 : 35, on ? 230 : 45, on ? 120 : 55);
        }
        // Circle pad dot.
        const int cx = 290 + (in.circle_pad_set ? in.circle_pad_x * 20 / 0x9A : 0);
        const int cy = 210 - (in.circle_pad_set ? in.circle_pad_y * 20 / 0x9A : 0);
        frame.Fill(270, 190, 41, 41, 30, 30, 30);
        frame.Fill(cx - 3, cy - 3, 7, 7, 230, 120, 90);
        // A sweeping line shows frames are flowing.
        frame.Fill(tick % W, H - 4, 8, 4, 200, 200, 200);
        tick++;

        if (Deckpad::IsCaptureWanted()) {
            Deckpad::PublishFrame(frame.bgra.data(), W, H, true);
        }

        next += std::chrono::microseconds(16'667);
        std::this_thread::sleep_until(next);
    }
    server.Stop();
    return 0;
}
