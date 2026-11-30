#pragma once

#include "vita_thread.h"

#include <atomic>
#include <cstdint>
#include <deque>
#include <mutex>
#include <vector>

struct vita2d_texture;

namespace xcited::vita {

// Hardware H.264 (AVC) decoder using Sony SceVideodec / SceAvcdec on a dedicated async thread.
// Decodes directly into double-buffered 960x544 vita2d_texture (RGBA8888) so the WebRTC UDP
// receiver NEVER stalls waiting on hardware video decode!
class VitaHardwareDecoder {
public:
    VitaHardwareDecoder() = default;
    ~VitaHardwareDecoder();

    bool init(uint32_t maxWidth = 1280, uint32_t maxHeight = 720);
    void shutdown();

    // Non-blocking (<0.05 ms): queues one Annex-B H.264 access unit for the dedicated decode thread.
    void enqueueAccessUnit(const uint8_t* annexBData, size_t size, bool isKeyframe);

    // Draws the latest decoded frame on the vita2d main render thread (fullscreen 960x544).
    bool drawLatestFrame(float dstX, float dstY, float dstW, float dstH);

    uint32_t decodedWidth() const { return decodedWidth_.load(); }
    uint32_t decodedHeight() const { return decodedHeight_.load(); }
    uint64_t framesDecoded() const { return framesDecoded_.load(); }
    uint64_t framesDroppedQueue() const { return framesDroppedQueue_.load(); }
    double lastDecodeMs() const { return lastDecodeMs_.load(); }
    bool isReady() const { return initialized_.load(); }

private:
    struct QueuedAu {
        std::vector<uint8_t> data;
        bool isKeyframe = false;
    };

    void decodeThreadLoop();
    bool decodeAccessUnitNow(const uint8_t* annexBData, size_t size);

    std::atomic<bool> initialized_{false};
    std::atomic<bool> running_{false};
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

    std::mutex queueMutex_;
    std::deque<QueuedAu> queue_;
    SceUID queueSema_ = -1;
    VitaThread decodeThread_;

    std::atomic<uint32_t> decodedWidth_{0};
    std::atomic<uint32_t> decodedHeight_{0};
    std::atomic<uint64_t> framesDecoded_{0};
    std::atomic<uint64_t> framesDroppedQueue_{0};
    std::atomic<double> lastDecodeMs_{0.0};
};

} // namespace xcited::vita
