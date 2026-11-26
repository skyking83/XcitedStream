#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

struct AVBufferRef;
struct AVCodecContext;
struct AVFrame;
struct AVPacket;

namespace xcited {

struct LinuxDecodedFrame {
    uint32_t width = 0;
    uint32_t height = 0;
    bool isNv12 = false;
    std::vector<uint8_t> yPlane;
    std::vector<uint8_t> uvPlane;
    std::vector<uint8_t> uPlane;
    std::vector<uint8_t> vPlane;
    uint32_t yStride = 0;
    uint32_t uvStride = 0;
    uint64_t timestamp100ns = 0;
    double decodeTimeMs = 0.0;
    bool hardwareDecoded = false;
};

class VaapiH264Decoder {
public:
    VaapiH264Decoder();
    ~VaapiH264Decoder();

    VaapiH264Decoder(const VaapiH264Decoder&) = delete;
    VaapiH264Decoder& operator=(const VaapiH264Decoder&) = delete;

    // Initializes FFmpeg H.264 decoder with VA-API hardware acceleration when available,
    // gracefully falling back to low-latency multi-threaded software H.264 decoding.
    bool init(uint32_t width = 1920, uint32_t height = 1080);

    // Decodes an Annex-B H.264 access unit and populates outFrame on success.
    bool decode(const uint8_t* annexB, size_t size, uint64_t ts100ns, LinuxDecodedFrame& outFrame);

    void flush();
    void shutdown();

    bool isHardwareAccelerated() const { return hwAccel_; }
    std::string lastError() const { return lastError_; }
    std::string decoderDescription() const;

private:
    bool openCodecContext(bool tryVaapi, uint32_t width, uint32_t height);
    bool extractFramePlanes(const AVFrame* srcFrame,
                            uint64_t ts100ns,
                            double decodeMs,
                            bool hardwareDecoded,
                            LinuxDecodedFrame& outFrame);

    AVBufferRef* hwDeviceCtx_ = nullptr;
    AVCodecContext* ctx_ = nullptr;
    AVPacket* packet_ = nullptr;
    AVFrame* hwFrame_ = nullptr;
    AVFrame* swFrame_ = nullptr;

    std::vector<uint8_t> paddedInput_;
    uint32_t initWidth_ = 1920;
    uint32_t initHeight_ = 1080;
    bool hwAccel_ = false;
    bool hwFallbackAttempted_ = false;
    std::string vaapiDevicePath_;
    std::string lastError_;
};

} // namespace xcited
