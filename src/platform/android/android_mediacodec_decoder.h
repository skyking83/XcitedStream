#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>

#ifdef __ANDROID__
#include <android/native_window.h>
#include <media/NdkMediaCodec.h>
#endif

namespace xcited {

struct AndroidDecodedFrameInfo {
    uint32_t width = 0;
    uint32_t height = 0;
    uint64_t timestamp100ns = 0;
    double decodeTimeMs = 0.0;
    bool hardwareDecoded = true;
};

// Zero-copy Android NDK AMediaCodec H.264 hardware decoder rendering directly into
// an Android SurfaceTexture (ANativeWindow*) backed by GL_TEXTURE_EXTERNAL_OES.
class AndroidMediaCodecDecoder {
public:
    AndroidMediaCodecDecoder();
    ~AndroidMediaCodecDecoder();

    AndroidMediaCodecDecoder(const AndroidMediaCodecDecoder&) = delete;
    AndroidMediaCodecDecoder& operator=(const AndroidMediaCodecDecoder&) = delete;

#ifdef __ANDROID__
    bool init(ANativeWindow* outputWindow, uint32_t width = 1920, uint32_t height = 1080);
#endif
    bool decode(const uint8_t* annexB, size_t size, uint64_t ts100ns, AndroidDecodedFrameInfo& outInfo);
    void flush();
    void shutdown();

    bool isInitialized() const { return initialized_.load(); }
    bool isHardwareAccelerated() const { return hardwareAccel_.load(); }
    std::string shortBadgeName() const { return hardwareAccel_.load() ? "MEDIACODEC" : "SW"; }
    std::string lastError() const { return lastError_; }

private:
#ifdef __ANDROID__
    AMediaCodec* codec_ = nullptr;
    ANativeWindow* outputWindow_ = nullptr;
#endif
    std::mutex mutex_;
    std::atomic<bool> initialized_{false};
    std::atomic<bool> hardwareAccel_{true};
    uint32_t width_ = 1920;
    uint32_t height_ = 1080;
    std::string lastError_;
};

} // namespace xcited
