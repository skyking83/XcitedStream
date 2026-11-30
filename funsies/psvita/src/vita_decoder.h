#pragma once

#include <atomic>
#include <cstdint>
#include <mutex>
#include <vector>

struct vita2d_texture;

namespace xcited::vita {

// Hardware H.264 (AVC) decoder using Sony SceVideodec / SceAvcdec.
// Decodes directly into double-buffered vita2d_texture (RGBA8888) for zero-copy 60 FPS rendering.
class VitaHardwareDecoder {
public:
    VitaHardwareDecoder() = default;
    ~VitaHardwareDecoder();

    bool init(uint32_t maxWidth = 1280, uint32_t maxHeight = 720);
    void shutdown();

    // Decodes one Annex-B H.264 access unit on the WebRTC/decoder thread.
    bool decodeAccessUnit(const uint8_t* annexBData, size_t size);

    // Draws the latest decoded frame on the vita2d main render thread (fullscreen 960x544).
    // Returns true if a frame has been decoded and drawn.
    bool drawLatestFrame(float dstX, float dstY, float dstW, float dstH);

    uint32_t decodedWidth() const { return decodedWidth_.load(); }
    uint32_t decodedHeight() const { return decodedHeight_.load(); }
    uint64_t framesDecoded() const { return framesDecoded_.load(); }
    double lastDecodeMs() const { return lastDecodeMs_.load(); }
    bool isReady() const { return initialized_.load(); }

private:
    std::atomic<bool> initialized_{false};
    bool videodecLibInitialized_ = false;
    uint32_t maxWidth_ = 1280;
    uint32_t maxHeight_ = 720;

    int frameBufUid_ = -1;
    void* frameBufPtr_ = nullptr;
    uint32_t frameBufSize_ = 0;

    int esBufUid_ = -1;
    uint8_t* esBufPtr_ = nullptr;
    uint32_t esBufSize_ = 0;

    void* decoderCtrl_ = nullptr; // opaque SceAvcdecCtrl*

    vita2d_texture* textures_[2] = {nullptr, nullptr};
    std::mutex swapMutex_;
    int frontIndex_ = 0;
    bool hasFrame_ = false;

    std::atomic<uint32_t> decodedWidth_{0};
    std::atomic<uint32_t> decodedHeight_{0};
    std::atomic<uint64_t> framesDecoded_{0};
    std::atomic<double> lastDecodeMs_{0.0};
};

} // namespace xcited::vita
