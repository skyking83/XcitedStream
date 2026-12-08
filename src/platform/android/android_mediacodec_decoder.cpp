#include "platform/android/android_mediacodec_decoder.h"
#include "core/logger.h"

#ifdef __ANDROID__

#include <media/NdkMediaFormat.h>

#include <algorithm>
#include <chrono>
#include <cstring>

namespace xcited {

AndroidMediaCodecDecoder::AndroidMediaCodecDecoder() = default;

AndroidMediaCodecDecoder::~AndroidMediaCodecDecoder() {
    shutdown();
}

bool AndroidMediaCodecDecoder::init(ANativeWindow* outputWindow, uint32_t width, uint32_t height) {
    shutdown();

    std::lock_guard<std::mutex> lock(mutex_);
    if (!outputWindow) {
        lastError_ = "Null output ANativeWindow for MediaCodec";
        LOG_ERROR("AndroidMediaCodec", lastError_);
        return false;
    }

    width_ = std::max(width, 320u);
    height_ = std::max(height, 240u);

    codec_ = AMediaCodec_createDecoderByType("video/avc");
    if (!codec_) {
        lastError_ = "AMediaCodec_createDecoderByType(video/avc) failed";
        LOG_ERROR("AndroidMediaCodec", lastError_);
        return false;
    }

    AMediaFormat* fmt = AMediaFormat_new();
    AMediaFormat_setString(fmt, AMEDIAFORMAT_KEY_MIME, "video/avc");
    AMediaFormat_setInt32(fmt, AMEDIAFORMAT_KEY_WIDTH, static_cast<int32_t>(width_));
    AMediaFormat_setInt32(fmt, AMEDIAFORMAT_KEY_HEIGHT, static_cast<int32_t>(height_));
    AMediaFormat_setInt32(fmt, AMEDIAFORMAT_KEY_MAX_WIDTH, 2560);
    AMediaFormat_setInt32(fmt, AMEDIAFORMAT_KEY_MAX_HEIGHT, 1440);
    // Low-latency VPU hints (API 30+ Android 11..16 including Tensor G4 & Snapdragon Adreno)
    AMediaFormat_setInt32(fmt, "low-latency", 1);
    AMediaFormat_setInt32(fmt, "priority", 0);        // 0 = realtime priority
    AMediaFormat_setInt32(fmt, "operating-rate", 120); // Hint VPU clock for minimal decode latency

    media_status_t status = AMediaCodec_configure(codec_, fmt, outputWindow, nullptr, 0);
    if (status != AMEDIA_OK) {
        // Retry without optional low-latency keys on stricter vendor codecs
        LOG_WARN("AndroidMediaCodec", "Configure with low-latency hints failed (" +
                                          std::to_string(status) + "); retrying baseline profile...");
        AMediaFormat_delete(fmt);
        fmt = AMediaFormat_new();
        AMediaFormat_setString(fmt, AMEDIAFORMAT_KEY_MIME, "video/avc");
        AMediaFormat_setInt32(fmt, AMEDIAFORMAT_KEY_WIDTH, static_cast<int32_t>(width_));
        AMediaFormat_setInt32(fmt, AMEDIAFORMAT_KEY_HEIGHT, static_cast<int32_t>(height_));
        status = AMediaCodec_configure(codec_, fmt, outputWindow, nullptr, 0);
    }
    AMediaFormat_delete(fmt);

    if (status != AMEDIA_OK) {
        lastError_ = "AMediaCodec_configure failed: " + std::to_string(status);
        LOG_ERROR("AndroidMediaCodec", lastError_);
        AMediaCodec_delete(codec_);
        codec_ = nullptr;
        return false;
    }

    status = AMediaCodec_start(codec_);
    if (status != AMEDIA_OK) {
        lastError_ = "AMediaCodec_start failed: " + std::to_string(status);
        LOG_ERROR("AndroidMediaCodec", lastError_);
        AMediaCodec_delete(codec_);
        codec_ = nullptr;
        return false;
    }

    ANativeWindow_acquire(outputWindow);
    outputWindow_ = outputWindow;
    hardwareAccel_.store(true);
    initialized_.store(true);

    LOG_INFO("AndroidMediaCodec", "Started zero-copy H.264 MediaCodec decoder (" +
                                      std::to_string(width_) + "x" + std::to_string(height_) + ")");
    return true;
}

bool AndroidMediaCodecDecoder::decode(const uint8_t* annexB,
                                      size_t size,
                                      uint64_t ts100ns,
                                      AndroidDecodedFrameInfo& outInfo) {
    if (!annexB || size == 0 || !initialized_.load()) {
        return false;
    }

    std::lock_guard<std::mutex> lock(mutex_);
    if (!codec_) {
        return false;
    }

    const auto t0 = std::chrono::steady_clock::now();

    // Dequeue an input buffer (brief 8ms timeout so we never stall the thread)
    ssize_t inIdx = AMediaCodec_dequeueInputBuffer(codec_, 8000);
    if (inIdx >= 0) {
        size_t bufCap = 0;
        uint8_t* inBuf = AMediaCodec_getInputBuffer(codec_, static_cast<size_t>(inIdx), &bufCap);
        if (inBuf && bufCap >= size) {
            std::memcpy(inBuf, annexB, size);
            const uint64_t ptsUs = ts100ns / 10ull;
            const media_status_t qErr = AMediaCodec_queueInputBuffer(
                codec_, static_cast<size_t>(inIdx), 0, size, ptsUs, 0);
            if (qErr != AMEDIA_OK) {
                lastError_ = "AMediaCodec_queueInputBuffer failed: " + std::to_string(qErr);
                LOG_WARN("AndroidMediaCodec", lastError_);
            }
        } else {
            // Return buffer unused if AU unexpectedly exceeds input buffer capacity
            AMediaCodec_queueInputBuffer(codec_, static_cast<size_t>(inIdx), 0, 0, 0, 0);
        }
    }

    // Drain available decoded output buffers — render only the newest frame for lowest latency
    bool gotFrame = false;
    ssize_t latestOutIdx = -1;
    int64_t latestPtsUs = 0;

    for (int attempt = 0; attempt < 8; ++attempt) {
        AMediaCodecBufferInfo info{};
        const int64_t waitUs = (attempt == 0) ? 4000 : 0;
        const ssize_t outIdx = AMediaCodec_dequeueOutputBuffer(codec_, &info, waitUs);

        if (outIdx >= 0) {
            // Drop superseded older output buffer without rendering so latency never accumulates
            if (latestOutIdx >= 0) {
                AMediaCodec_releaseOutputBuffer(codec_, static_cast<size_t>(latestOutIdx), false);
            }
            latestOutIdx = outIdx;
            latestPtsUs = info.presentationTimeUs;
            gotFrame = true;
        } else if (outIdx == AMEDIACODEC_INFO_OUTPUT_FORMAT_CHANGED) {
            AMediaFormat* outFmt = AMediaCodec_getOutputFormat(codec_);
            if (outFmt) {
                int32_t w = 0, h = 0;
                int32_t cropLeft = 0, cropRight = 0, cropTop = 0, cropBottom = 0;
                AMediaFormat_getInt32(outFmt, AMEDIAFORMAT_KEY_WIDTH, &w);
                AMediaFormat_getInt32(outFmt, AMEDIAFORMAT_KEY_HEIGHT, &h);
                if (AMediaFormat_getInt32(outFmt, "crop-left", &cropLeft) &&
                    AMediaFormat_getInt32(outFmt, "crop-right", &cropRight) &&
                    cropRight >= cropLeft) {
                    w = cropRight - cropLeft + 1;
                }
                if (AMediaFormat_getInt32(outFmt, "crop-top", &cropTop) &&
                    AMediaFormat_getInt32(outFmt, "crop-bottom", &cropBottom) &&
                    cropBottom >= cropTop) {
                    h = cropBottom - cropTop + 1;
                }
                if (w > 0 && h > 0) {
                    width_ = static_cast<uint32_t>(w);
                    height_ = static_cast<uint32_t>(h);
                    LOG_INFO("AndroidMediaCodec", "Output format changed: " +
                                                      std::to_string(width_) + "x" + std::to_string(height_));
                }
                AMediaFormat_delete(outFmt);
            }
        } else if (outIdx == AMEDIACODEC_INFO_TRY_AGAIN_LATER) {
            break;
        } else if (outIdx == AMEDIACODEC_INFO_OUTPUT_BUFFERS_CHANGED) {
            continue;
        } else {
            break;
        }
    }

    if (latestOutIdx >= 0) {
        // Render directly into the zero-copy SurfaceTexture (GPU hardware buffer!)
        AMediaCodec_releaseOutputBuffer(codec_, static_cast<size_t>(latestOutIdx), true);
        const auto t1 = std::chrono::steady_clock::now();
        outInfo.width = width_;
        outInfo.height = height_;
        outInfo.timestamp100ns = (latestPtsUs > 0) ? static_cast<uint64_t>(latestPtsUs) * 10ull : ts100ns;
        outInfo.decodeTimeMs = std::chrono::duration<double, std::milli>(t1 - t0).count();
        outInfo.hardwareDecoded = true;
    }

    return gotFrame;
}

void AndroidMediaCodecDecoder::flush() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (codec_ && initialized_.load()) {
        AMediaCodec_flush(codec_);
    }
}

void AndroidMediaCodecDecoder::shutdown() {
    std::lock_guard<std::mutex> lock(mutex_);
    initialized_.store(false);
    if (codec_) {
        AMediaCodec_stop(codec_);
        AMediaCodec_delete(codec_);
        codec_ = nullptr;
    }
    if (outputWindow_) {
        ANativeWindow_release(outputWindow_);
        outputWindow_ = nullptr;
    }
}

} // namespace xcited

#endif // __ANDROID__
