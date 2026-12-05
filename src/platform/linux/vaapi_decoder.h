#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

struct AVBufferRef;
struct AVCodecContext;
struct AVFrame;
struct AVPacket;

namespace xcited {

class V4l2M2mH264Decoder;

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

    // Initializes FFmpeg H.264 decoder with hardware acceleration when available
    // (Apple VideoToolbox on macOS, V4L2 M2M / VA-API on Linux & SteamOS),
    // gracefully falling back to low-latency multi-threaded software H.264 decoding.
    bool init(uint32_t width = 1920, uint32_t height = 1080);

    // Decodes an Annex-B H.264 access unit and populates outFrame on success.
    bool decode(const uint8_t* annexB, size_t size, uint64_t ts100ns, LinuxDecodedFrame& outFrame);

    void flush();
    void shutdown();

    bool isHardwareAccelerated() const { return hwAccel_; }
    std::string lastError() const { return lastError_; }
    std::string decoderDescription() const;
    std::string shortBadgeName() const;

private:
    enum class HwBackend {
        None,
        VideoToolbox,
        Vaapi,
        V4l2Direct,
        V4l2M2m,
    };

    bool openCodecContext(HwBackend preferredBackend, uint32_t width, uint32_t height);
    bool openVideoToolboxOrVaapi(HwBackend backend, uint32_t width, uint32_t height);
    bool openV4l2Direct(uint32_t width, uint32_t height);
    bool openV4l2M2m(uint32_t width, uint32_t height);
    bool openSoftware(uint32_t width, uint32_t height);
    bool fallbackToSoftware();
    bool extractFramePlanes(const AVFrame* srcFrame,
                            uint64_t ts100ns,
                            double decodeMs,
                            bool hardwareDecoded,
                            LinuxDecodedFrame& outFrame);

    std::unique_ptr<V4l2M2mH264Decoder> v4l2Direct_;
    AVBufferRef* hwDeviceCtx_ = nullptr;
    AVCodecContext* ctx_ = nullptr;
    AVPacket* packet_ = nullptr;
    AVFrame* hwFrame_ = nullptr;
    AVFrame* swFrame_ = nullptr;
    AVFrame* recvFrame_ = nullptr;

    std::vector<uint8_t> paddedInput_;
    uint32_t initWidth_ = 1920;
    uint32_t initHeight_ = 1080;
    bool hwAccel_ = false;
    HwBackend hwBackend_ = HwBackend::None;
    bool hwFallbackAttempted_ = false;
    int consecutiveV4l2Errors_ = 0;
    std::string hwDeviceLabel_;
    std::string lastError_;
};

} // namespace xcited
