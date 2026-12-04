#pragma once

#include "platform/linux/vaapi_decoder.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace xcited {

// Direct Linux V4L2 Stateful M2M Hardware H.264 Decoder (e.g., Qualcomm SM8650 qcom-iris on Steam Frame).
// Implements the Linux kernel V4L2 stateful decoder spec cleanly (OUTPUT streamon -> V4L2_EVENT_SOURCE_CHANGE
// -> dynamic CAPTURE allocation with V4L2_SEL_TGT_COMPOSE crop) without FFmpeg v4l2_m2m version quirks.
class V4l2M2mH264Decoder {
public:
    V4l2M2mH264Decoder();
    ~V4l2M2mH264Decoder();

    V4l2M2mH264Decoder(const V4l2M2mH264Decoder&) = delete;
    V4l2M2mH264Decoder& operator=(const V4l2M2mH264Decoder&) = delete;

    bool init(uint32_t initialWidth = 1920, uint32_t initialHeight = 1080);
    bool decode(const uint8_t* annexB, size_t size, uint64_t ts100ns, LinuxDecodedFrame& outFrame);
    void flush();
    void shutdown();

    bool isOpen() const { return fd_ >= 0; }
    std::string devicePath() const { return devicePath_; }
    std::string driverName() const { return driverName_; }
    std::string description() const;
    std::string lastError() const { return lastError_; }

private:
    struct MappedBuffer {
        static constexpr size_t kMaxPlanes = 2;
        void* ptr[kMaxPlanes]{};
        size_t length[kMaxPlanes]{};
        uint32_t numPlanes = 0;
        bool queued = false;
    };

    bool probeAndOpenDevice();
    bool setupOutputQueue(uint32_t width, uint32_t height);
    bool setupCaptureQueue();
    void teardownCaptureQueue();
    void teardownOutputQueue();
    void drainOutputCompletions();
    bool handleEvents();
    bool queueCaptureBuffer(uint32_t index);
    bool copyCaptureBufferToFrame(uint32_t index,
                                  uint32_t bytesUsed0,
                                  uint32_t bytesUsed1,
                                  uint64_t ts100ns,
                                  double decodeMs,
                                  LinuxDecodedFrame& outFrame);

    int fd_ = -1;
    std::string devicePath_;
    std::string driverName_;
    std::string cardName_;
    std::string lastError_;

    std::vector<MappedBuffer> outputBufs_;
    std::vector<MappedBuffer> captureBufs_;
    bool outputStreaming_ = false;
    bool captureStreaming_ = false;
    bool captureConfigured_ = false;

    uint32_t capturePixFmt_ = 0;
    uint32_t captureNumPlanes_ = 1;
    uint32_t captureFmtW_ = 0;
    uint32_t captureFmtH_ = 0;
    uint32_t captureStride0_ = 0;
    uint32_t captureStride1_ = 0;
    uint32_t visibleX_ = 0;
    uint32_t visibleY_ = 0;
    uint32_t visibleW_ = 0;
    uint32_t visibleH_ = 0;
};

} // namespace xcited
