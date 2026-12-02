// Copyright 2026 Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the misc/licenses/gplv2.txt file included.

// Etrian Deck wire protocol (v2). Everything is UDP on the LAN, little-endian.
//
//  Discovery: the host sends a Beacon to the broadcast address on DiscoveryPort every 500 ms,
//             and answers a client's Query (broadcast to SessionPort) with a unicast Beacon.
//  Session:   the client sends Hello to the host's SessionPort; the host adopts the newest client
//             and answers Welcome. Input flows client -> host the instant it changes, plus a
//             heartbeat; frames and keepalives flow host -> client. Either side drops the other
//             after Timeout of silence and goes back to discovery (the client) or to waiting.
//
// Input is always the FULL state with a sequence number, so a lost packet never loses a press
// and a late packet never undoes a newer one. Frames are sent only when the screen changed, plus a
// periodic refresh, newest frame wins; a frame missing any chunk is simply dropped.
//
// v2: a changed frame is sent as a DELTA (XOR against the previous frame sent, frame_id - 1), which
// is mostly zeros and compresses to almost nothing. A full KEY frame goes out on join, every
// KeyframeInterval, and when the client asks (FlagKeyframe) because it missed the delta's base.

#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>

namespace Deckpad::Proto {

constexpr std::uint32_t Magic = 0x314B4445; // "EDK1"
constexpr std::uint8_t Version = 2;

constexpr std::uint16_t DiscoveryPort = 47830; // clients listen here for beacons
constexpr std::uint16_t SessionPort = 47831;   // the host listens here

constexpr auto BeaconInterval = std::chrono::milliseconds(500);
constexpr auto KeepaliveInterval = std::chrono::milliseconds(100);
constexpr auto InputHeartbeat = std::chrono::milliseconds(8); // ~120 Hz
constexpr auto FrameRefresh = std::chrono::milliseconds(250);
constexpr auto KeyframeInterval = std::chrono::milliseconds(2000);
constexpr auto KeyframeRequestGap =
    std::chrono::milliseconds(200); ///< host honours at most this often
constexpr auto Timeout = std::chrono::milliseconds(1500);

constexpr std::size_t MaxChunkPayload = 1200; // stays under a 1500-byte MTU with headers

enum class Type : std::uint8_t {
    Beacon = 1,
    Query = 2,
    Hello = 3,
    Welcome = 4,
    Input = 5,
    FrameChunk = 6,
    Keepalive = 7,
    Bye = 8,
};

enum class PixelFormat : std::uint8_t {
    Rgb565Zstd = 1,    ///< key frame: RGB565, row-major, zstd-compressed as one blob
    Rgb565XorZstd = 2, ///< delta: RGB565 XOR the frame with frame_id - 1, zstd-compressed
};

/// HID PadState bit positions, shared with Deckpad::InputState::buttons.
enum Button : std::uint32_t {
    ButtonA = 1u << 0,
    ButtonB = 1u << 1,
    ButtonSelect = 1u << 2,
    ButtonStart = 1u << 3,
    ButtonRight = 1u << 4,
    ButtonLeft = 1u << 5,
    ButtonUp = 1u << 6,
    ButtonDown = 1u << 7,
    ButtonR = 1u << 8,
    ButtonL = 1u << 9,
    ButtonX = 1u << 10,
    ButtonY = 1u << 11,
};
constexpr std::uint32_t ButtonMask = 0xFFF;

enum InputFlags : std::uint8_t {
    FlagTouch = 1 << 0,
    FlagCirclePad = 1 << 1,
    FlagPing = 1 << 2, ///< the host answers this packet at once with a Keepalive (latency probe)
    FlagKeyframe = 1 << 3, ///< the client lost a delta's base frame: send a key frame
};

#pragma pack(push, 1)

struct Header {
    std::uint32_t magic = Magic;
    std::uint8_t version = Version;
    Type type{};
};

struct Beacon {
    Header header{.type = Type::Beacon};
    std::uint16_t session_port = SessionPort;
    std::uint32_t host_id = 0; ///< random per host process; changes when the emulator restarts
    char name[32]{};           ///< host name, NUL-terminated
};

struct Query {
    Header header{.type = Type::Query};
};

struct Hello {
    Header header{.type = Type::Hello};
    std::uint32_t client_id = 0;
};

struct Welcome {
    Header header{.type = Type::Welcome};
    std::uint32_t host_id = 0;
    std::uint32_t client_id = 0;
};

struct Input {
    Header header{.type = Type::Input};
    std::uint32_t client_id = 0;
    std::uint32_t seq = 0;            ///< increases with every packet
    std::uint64_t client_time_us = 0; ///< echoed back by the host for round-trip timing
    std::uint32_t buttons = 0;        ///< Button bits
    std::uint8_t flags = 0;           ///< InputFlags
    std::uint16_t touch_x = 0;        ///< 0..319
    std::uint16_t touch_y = 0;        ///< 0..239
    std::int16_t circle_x = 0;        ///< -0x9A..0x9A
    std::int16_t circle_y = 0;
};

struct FrameChunk {
    Header header{.type = Type::FrameChunk};
    std::uint32_t frame_id = 0;
    std::uint16_t chunk_index = 0;
    std::uint16_t chunk_count = 0;
    std::uint32_t total_size = 0; ///< compressed size of the whole frame
    std::uint16_t width = 0;
    std::uint16_t height = 0;
    PixelFormat format = PixelFormat::Rgb565Zstd;
    std::uint64_t echo_time_us = 0; ///< latest Input::client_time_us the host had applied
    std::uint32_t echo_seq = 0;
    // followed by up to MaxChunkPayload bytes
};

struct Keepalive {
    Header header{.type = Type::Keepalive};
    std::uint32_t host_id = 0;
    std::uint64_t echo_time_us = 0;
    std::uint32_t echo_seq = 0;
};

struct Bye {
    Header header{.type = Type::Bye};
    std::uint32_t id = 0;
};

#pragma pack(pop)

static_assert(sizeof(Header) == 6);
static_assert(sizeof(Input) == 35);
static_assert(sizeof(FrameChunk) == 35);

template <typename T>
bool Is(const void* data, std::size_t size, Type type) {
    if (size < sizeof(T)) {
        return false;
    }
    const auto* header = static_cast<const Header*>(data);
    return header->magic == Magic && header->version == Version && header->type == type;
}

} // namespace Deckpad::Proto
