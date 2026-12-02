// Copyright 2026 Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the misc/licenses/gplv2.txt file included.

#include <atomic>
#include <mutex>
#include "common/deckpad_link.h"

namespace Deckpad {

namespace {
std::mutex input_mutex;
InputState input_state;

std::atomic<bool> capture_wanted{false};

std::mutex sink_mutex;
FrameSink frame_sink;
} // namespace

void SetInput(const InputState& input) {
    std::scoped_lock lock{input_mutex};
    input_state = input;
}

InputState GetInput() {
    std::scoped_lock lock{input_mutex};
    return input_state;
}

void SetCaptureWanted(bool wanted) {
    capture_wanted.store(wanted, std::memory_order_release);
}

bool IsCaptureWanted() {
    return capture_wanted.load(std::memory_order_acquire);
}

void SetFrameSink(FrameSink sink) {
    std::scoped_lock lock{sink_mutex};
    frame_sink = std::move(sink);
}

void PublishFrame(const u8* pixels, u32 width, u32 height, bool bgra) {
    std::scoped_lock lock{sink_mutex};
    if (frame_sink) {
        frame_sink(pixels, width, height, bgra);
    }
}

} // namespace Deckpad
