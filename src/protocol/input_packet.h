#pragma once

#include "core/types.h"
#include <vector>
#include <cstdint>
#include <optional>

namespace xcited {

enum class InputReportType : uint16_t {
    None            = 0,
    Metadata        = 1,
    Gamepad         = 2,
    Pointer         = 4,
    ClientMetadata  = 8,
    ServerMetadata  = 16,
    Mouse           = 32,
    Keyboard        = 64,
    Vibration       = 128,
    Sensor          = 256,
};

struct ServerVideoMetadata {
    uint32_t width = 0;
    uint32_t height = 0;
};

class InputPacketBuilder {
public:
    static std::vector<uint8_t> buildClientMetadata(uint32_t sequence, double timestampMs, uint8_t maxTouchPoints = 1);

    static std::vector<uint8_t> buildInputReport(
        uint32_t sequence,
        double timestampMs,
        const std::vector<VideoFrameMetadata>& metadataFrames,
        const std::vector<GamepadState>& gamepadFrames,
        const std::vector<MouseInputEvent>& mouseFrames,
        const std::vector<KeyboardInputEvent>& keyboardFrames);

    static std::optional<RumbleCommand> parseVibrationReport(const uint8_t* data, size_t size);
    static std::optional<ServerVideoMetadata> parseServerMetadataReport(const uint8_t* data, size_t size);

    static int16_t normalizeAxis(float value);
    static uint16_t normalizeTrigger(float value);
};

} // namespace xcited
