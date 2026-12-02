// Copyright 2026 Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the misc/licenses/gplv2.txt file included.

// Etrian Deck: the in-process link between the emulator and the Deck partner server.
//
// The renderer publishes the bottom screen here when a partner wants it, HID merges the partner's
// input from here on every pad update, and the deckpad server (src/deckpad) sits on the other side.
// This header has no dependencies beyond common so core and video_core can use it freely.

#pragma once

#include <functional>
#include "common/common_types.h"

namespace Deckpad {

/// Partner input, in the same shape as HID's input override. `buttons` uses the HID PadState
/// bit layout (A=0, B=1, Select=2, Start=3, Right=4, Left=5, Up=6, Down=7, R=8, L=9, X=10, Y=11).
struct InputState {
    u32 buttons = 0;
    bool touch_pressed = false;
    u16 touch_x = 0; ///< 0..319, bottom-screen pixels
    u16 touch_y = 0; ///< 0..239
    bool circle_pad_set = false;
    s16 circle_pad_x = 0; ///< -0x9A..0x9A
    s16 circle_pad_y = 0;
};

void SetInput(const InputState& input);
InputState GetInput();

/// True while a partner is connected and wants frames. The renderer skips capture otherwise.
void SetCaptureWanted(bool wanted);
bool IsCaptureWanted();

/// Called with the captured bottom screen: tightly packed 32-bit pixels, upright landscape
/// (width 320, height 240 at native size). `bgra` is true for B,G,R,A byte order.
using FrameSink = std::function<void(const u8* pixels, u32 width, u32 height, bool bgra)>;
void SetFrameSink(FrameSink sink);
void PublishFrame(const u8* pixels, u32 width, u32 height, bool bgra);

} // namespace Deckpad
