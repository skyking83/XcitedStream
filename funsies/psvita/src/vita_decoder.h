#pragma once

#include "vita_thread.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <vector>

struct vita2d_texture;

namespace xcited::vita {

// Hardware H.264 (AVC) decoder using Sony SceVideodec / SceAvcdec on a dedicated Core 2 thread.
// Uses triple-buffered native 960x544 vita2d textures (zero GPU/VPU bus clash!), lock-free atomic
// front-buffer handoff, and a zero-allocation pre-allocated AU ring buffer with catch-up burst drain.
class VitaHardwareDecoder {
public:
    VitaHardwareDecoder() = default;
    ~VitaHardwareDecoder();

    bool init(uint32_t maxWidth = 1280, uint32_t maxHeight = 720);
    void shutdown();

    // Optional callback fired when decode backlog grows too deep so Xbox sends a fresh IDR.
    void setBacklogKeyframeCallback(std::function<void()> cb) { onBacklogKeyframe_ = std::move(cb); }

    // Non-blocking, zero-allocation: queues one Annex-B H.264 access unit for Core 2 decode.
    void enqueueAccessUnit(const uint8_t* annexBData, size_t size, bool isKeyframe);

    // Lock-free draw of the latest decoded frame on the Core 0 vita2d render thread.
    bool drawLatestFrame(float dstX, float dstY, float dstW, float dstH);
    bool hasFrame() const { return hasFrame_.load(std::memory_order_acquire); }

    uint32_t decodedWidth() const { return decodedWidth_.load(std::memory_order_relaxed); }
    uint32_t decodedHeight() const { return decodedHeight_.load(std::memory_order_relaxed); }
    uint64_t framesDecoded() const { return framesDecoded_.load(std::memory_order_relaxed); }
    uint64_t framesPublished() const { return framesPublished_.load(std::memory_order_relaxed); }
    uint64_t framesDroppedQueue() const { return framesDroppedQueue_.load(std::memory_order_relaxed); }
    uint32_t queueDepth() const { return queueDepth_.load(std::memory_order_relaxed); }
    double lastDecodeMs() const { return lastDecodeMs_.load(std::memory_order_relaxed); }
    double avgDecodeMs() const { return avgDecodeMs_.load(std::memory_order_relaxed); }
    double takeMaxDecodeMs() { return maxDecodeMs_.exchange(0.0, std::memory_order_relaxed); }
    bool isReady() const { return initialized_.load(std::memory_order_relaxed); }

private:
    static constexpr size_t kRingCapacity = 6;
    static constexpr int kTexCount = 3;

    struct QueuedAu {
        std::vector<uint8_t> data;
        bool isKeyframe = false;
    };

    void decodeThreadLoop();
    bool decodeAccessUnitNow(const uint8_t* annexBData, size_t size, bool isKeyframe, bool publishToDisplay);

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

    // Triple-buffered 960x544 textures: VPU decodes into slot != front && != gpuInFlight
    vita2d_texture* textures_[kTexCount] = {nullptr, nullptr, nullptr};
    std::atomic<int> frontIndex_{0};
    std::atomic<int> gpuInFlightIndex_{-1};
    std::atomic<bool> hasFrame_{false};

    // Pre-allocated zero-malloc AU ring buffer
    std::mutex queueMutex_;
    std::array<QueuedAu, kRingCapacity> ring_{};
    size_t ringHead_ = 0;
    size_t ringTail_ = 0;
    size_t ringCount_ = 0;
    std::vector<uint8_t> decodeScratch_;
    SceUID queueSema_ = -1;
    VitaThread decodeThread_;
    std::function<void()> onBacklogKeyframe_;

    std::atomic<uint32_t> decodedWidth_{0};
    std::atomic<uint32_t> decodedHeight_{0};
    std::atomic<uint32_t> queueDepth_{0};
    std::atomic<uint64_t> framesDecoded_{0};
    std::atomic<uint64_t> framesPublished_{0};
    std::atomic<uint64_t> framesDroppedQueue_{0};
    std::atomic<double> lastDecodeMs_{0.0};
    std::atomic<double> avgDecodeMs_{0.0};
    std::atomic<double> maxDecodeMs_{0.0};
};

} // namespace xcited::vita
