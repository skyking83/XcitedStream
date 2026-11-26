#include "protocol/input_packet.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace xcited {
namespace {

inline void writeU8(std::vector<uint8_t>& buf, uint8_t v) {
    buf.push_back(v);
}

inline void writeU16LE(std::vector<uint8_t>& buf, uint16_t v) {
    buf.push_back(static_cast<uint8_t>(v & 0xFFu));
    buf.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
}

inline void writeI16LE(std::vector<uint8_t>& buf, int16_t v) {
    writeU16LE(buf, static_cast<uint16_t>(v));
}

inline void writeU32LE(std::vector<uint8_t>& buf, uint32_t v) {
    buf.push_back(static_cast<uint8_t>(v & 0xFFu));
    buf.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
    buf.push_back(static_cast<uint8_t>((v >> 16) & 0xFFu));
    buf.push_back(static_cast<uint8_t>((v >> 24) & 0xFFu));
}

inline void writeI32LE(std::vector<uint8_t>& buf, int32_t v) {
    writeU32LE(buf, static_cast<uint32_t>(v));
}

inline void writeU32BE(std::vector<uint8_t>& buf, uint32_t v) {
    buf.push_back(static_cast<uint8_t>((v >> 24) & 0xFFu));
    buf.push_back(static_cast<uint8_t>((v >> 16) & 0xFFu));
    buf.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
    buf.push_back(static_cast<uint8_t>(v & 0xFFu));
}

inline void writeF64LE(std::vector<uint8_t>& buf, double v) {
    uint64_t bits = 0;
    static_assert(sizeof(bits) == sizeof(v));
    std::memcpy(&bits, &v, sizeof(bits));
    for (int i = 0; i < 8; ++i) {
        buf.push_back(static_cast<uint8_t>((bits >> (i * 8)) & 0xFFu));
    }
}

inline uint16_t readU16LE(const uint8_t* p) {
    return static_cast<uint16_t>(p[0]) |
           static_cast<uint16_t>(static_cast<uint16_t>(p[1]) << 8);
}

inline uint32_t readU32LE(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

uint16_t packGamepadButtons(const GamepadState& gp) {
    uint16_t mask = 0;
    if (gp.nexus)         mask |= 2u;
    if (gp.menu)          mask |= 4u;
    if (gp.view)          mask |= 8u;
    if (gp.a)             mask |= 16u;
    if (gp.b)             mask |= 32u;
    if (gp.x)             mask |= 64u;
    if (gp.y)             mask |= 128u;
    if (gp.dpadUp)        mask |= 256u;
    if (gp.dpadDown)      mask |= 512u;
    if (gp.dpadLeft)      mask |= 1024u;
    if (gp.dpadRight)     mask |= 2048u;
    if (gp.leftShoulder)  mask |= 4096u;
    if (gp.rightShoulder) mask |= 8192u;
    if (gp.leftThumb)     mask |= 16384u;
    if (gp.rightThumb)    mask |= 32768u;
    return mask;
}

} // namespace

int16_t InputPacketBuilder::normalizeAxis(float value) {
    const float clamped = std::clamp(value, -1.0f, 1.0f);
    const long scaled = std::lround(clamped * 32767.0f);
    return static_cast<int16_t>(std::clamp(scaled, -32768L, 32767L));
}

uint16_t InputPacketBuilder::normalizeTrigger(float value) {
    const float clamped = std::clamp(value, 0.0f, 1.0f);
    const long scaled = std::lround(clamped * 65535.0f);
    return static_cast<uint16_t>(std::clamp(scaled, 0L, 65535L));
}

std::vector<uint8_t> InputPacketBuilder::buildClientMetadata(uint32_t sequence,
                                                             double timestampMs,
                                                             uint8_t maxTouchPoints) {
    std::vector<uint8_t> buf;
    buf.reserve(15);

    writeU16LE(buf, static_cast<uint16_t>(InputReportType::ClientMetadata));
    writeU32LE(buf, sequence);
    writeF64LE(buf, timestampMs);
    writeU8(buf, maxTouchPoints);
    return buf;
}

std::vector<uint8_t> InputPacketBuilder::buildInputReport(
    uint32_t sequence,
    double timestampMs,
    const std::vector<VideoFrameMetadata>& metadataFrames,
    const std::vector<GamepadState>& gamepadFrames,
    const std::vector<MouseInputEvent>& mouseFrames,
    const std::vector<KeyboardInputEvent>& keyboardFrames) {
    uint16_t reportType = static_cast<uint16_t>(InputReportType::None);
    if (!metadataFrames.empty()) {
        reportType |= static_cast<uint16_t>(InputReportType::Metadata);
    }
    if (!gamepadFrames.empty()) {
        reportType |= static_cast<uint16_t>(InputReportType::Gamepad);
    }
    if (!mouseFrames.empty()) {
        reportType |= static_cast<uint16_t>(InputReportType::Mouse);
    }
    if (!keyboardFrames.empty()) {
        reportType |= static_cast<uint16_t>(InputReportType::Keyboard);
    }

    const size_t metaCount = std::min<size_t>(metadataFrames.size(), 255);
    const size_t gpCount = std::min<size_t>(gamepadFrames.size(), 255);
    const size_t mouseCount = std::min<size_t>(mouseFrames.size(), 255);
    const size_t kbCount = std::min<size_t>(keyboardFrames.size(), 255);

    const size_t totalSize =
        14 +
        (metaCount > 0 ? (1 + metaCount * 28) : 0) +
        (gpCount > 0 ? (1 + gpCount * 23) : 0) +
        (mouseCount > 0 ? (1 + mouseCount * 18) : 0) +
        (kbCount > 0 ? (1 + kbCount * 3) : 0);

    std::vector<uint8_t> buf;
    buf.reserve(totalSize);

    // 14-byte header
    writeU16LE(buf, reportType);
    writeU32LE(buf, sequence);
    writeF64LE(buf, timestampMs);

    // Metadata frames (28 bytes each: 7 x uint32 LE)
    if (metaCount > 0) {
        const uint32_t nowMs = timestampMs > 0.0 ? static_cast<uint32_t>(timestampMs) : 0u;
        writeU8(buf, static_cast<uint8_t>(metaCount));
        for (size_t i = 0; i < metaCount; ++i) {
            const auto& m = metadataFrames[i];
            writeU32LE(buf, m.serverDataKey);
            writeU32LE(buf, m.firstPacketArrivalMs);
            writeU32LE(buf, m.submittedTimeMs);
            writeU32LE(buf, m.decodedTimeMs);
            writeU32LE(buf, m.renderedTimeMs);
            writeU32LE(buf, nowMs); // packetTimeMs
            writeU32LE(buf, nowMs); // dateNowMs
        }
    }

    // Gamepad frames (23 bytes each)
    if (gpCount > 0) {
        writeU8(buf, static_cast<uint8_t>(gpCount));
        for (size_t i = 0; i < gpCount; ++i) {
            const auto& gp = gamepadFrames[i];
            writeU8(buf, gp.index);
            writeU16LE(buf, packGamepadButtons(gp));
            writeI16LE(buf, normalizeAxis(gp.leftThumbX));
            writeI16LE(buf, normalizeAxis(gp.leftThumbY));
            writeI16LE(buf, normalizeAxis(gp.rightThumbX));
            writeI16LE(buf, normalizeAxis(gp.rightThumbY));
            writeU16LE(buf, normalizeTrigger(gp.leftTrigger));
            writeU16LE(buf, normalizeTrigger(gp.rightTrigger));
            writeU32LE(buf, 1u); // PhysicalPhysicality (LE)
            writeU32BE(buf, 1u); // VirtualPhysicality (BE per Xbox protocol)
        }
    }

    // Mouse frames (18 bytes each)
    if (mouseCount > 0) {
        writeU8(buf, static_cast<uint8_t>(mouseCount));
        for (size_t i = 0; i < mouseCount; ++i) {
            const auto& m = mouseFrames[i];
            writeI32LE(buf, m.x);
            writeI32LE(buf, m.y);
            writeI32LE(buf, m.wheelX);
            writeI32LE(buf, m.wheelY);
            writeU8(buf, m.buttons);
            writeU8(buf, m.relative);
        }
    }

    // Keyboard frames (3 bytes each)
    if (kbCount > 0) {
        writeU8(buf, static_cast<uint8_t>(kbCount));
        for (size_t i = 0; i < kbCount; ++i) {
            const auto& k = keyboardFrames[i];
            writeU8(buf, 2u); // KeyType::VKey
            writeU8(buf, k.pressed ? 1u : 0u);
            writeU8(buf, k.vkey);
        }
    }

    return buf;
}

std::optional<RumbleCommand> InputPacketBuilder::parseVibrationReport(const uint8_t* data, size_t size) {
    if (data == nullptr || size < 13) {
        return std::nullopt;
    }
    if (data[0] != static_cast<uint8_t>(InputReportType::Vibration)) {
        return std::nullopt;
    }

    RumbleCommand cmd;
    cmd.gamepadIndex = data[3];
    cmd.leftMotor = std::clamp(static_cast<float>(data[4]) / 100.0f, 0.0f, 1.0f);
    cmd.rightMotor = std::clamp(static_cast<float>(data[5]) / 100.0f, 0.0f, 1.0f);
    cmd.leftTrigger = std::clamp(static_cast<float>(data[6]) / 100.0f, 0.0f, 1.0f);
    cmd.rightTrigger = std::clamp(static_cast<float>(data[7]) / 100.0f, 0.0f, 1.0f);
    cmd.durationMs = readU16LE(data + 8);
    cmd.delayMs = readU16LE(data + 10);
    cmd.repeat = data[12];
    return cmd;
}

std::optional<ServerVideoMetadata> InputPacketBuilder::parseServerMetadataReport(const uint8_t* data, size_t size) {
    if (data == nullptr || size < 10) {
        return std::nullopt;
    }
    if (data[0] != static_cast<uint8_t>(InputReportType::ServerMetadata)) {
        return std::nullopt;
    }

    ServerVideoMetadata meta;
    meta.height = readU32LE(data + 2);
    meta.width = readU32LE(data + 6);
    return meta;
}

} // namespace xcited
