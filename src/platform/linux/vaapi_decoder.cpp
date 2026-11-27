#include "platform/linux/vaapi_decoder.h"
#include "core/logger.h"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/avutil.h>
#include <libavutil/error.h>
#include <libavutil/hwcontext.h>
#include <libavutil/pixfmt.h>
}

#include <algorithm>
#include <chrono>
#include <cstring>
#include <string>

namespace xcited {

namespace {

std::string avErrToString(int errnum) {
    char buf[AV_ERROR_MAX_STRING_SIZE]{};
    av_strerror(errnum, buf, sizeof(buf));
    return std::string(buf);
}

#ifdef __APPLE__
constexpr AVHWDeviceType kTargetHwDeviceType = AV_HWDEVICE_TYPE_VIDEOTOOLBOX;
constexpr AVPixelFormat kTargetHwPixFmt = AV_PIX_FMT_VIDEOTOOLBOX;
#else
constexpr AVHWDeviceType kTargetHwDeviceType = AV_HWDEVICE_TYPE_VAAPI;
constexpr AVPixelFormat kTargetHwPixFmt = AV_PIX_FMT_VAAPI;
#endif

enum AVPixelFormat selectVaapiPixFmt(AVCodecContext* ctx, const enum AVPixelFormat* pixFmts) {
    if (!pixFmts) {
        return AV_PIX_FMT_NONE;
    }

    const bool hasHwDevice = (ctx && ctx->hw_device_ctx != nullptr);
    if (hasHwDevice) {
        for (const enum AVPixelFormat* p = pixFmts; *p != AV_PIX_FMT_NONE; ++p) {
            if (*p == kTargetHwPixFmt) {
                return kTargetHwPixFmt;
            }
        }
        LOG_WARN("VaapiDecoder", "Hardware pixel format not offered for stream; falling back to software pixel format.");
    }

    // Prefer NV12 or YUV420P if hardware decode isn't available
    for (const enum AVPixelFormat* p = pixFmts; *p != AV_PIX_FMT_NONE; ++p) {
        if (*p == AV_PIX_FMT_NV12 || *p == AV_PIX_FMT_YUV420P || *p == AV_PIX_FMT_YUVJ420P) {
            return *p;
        }
    }
    return pixFmts[0];
}

bool codecSupportsVaapi(const AVCodec* codec) {
    if (!codec) {
        return false;
    }
    for (int i = 0;; ++i) {
        const AVCodecHWConfig* cfg = avcodec_get_hw_config(codec, i);
        if (!cfg) {
            break;
        }
        if ((cfg->methods & AV_CODEC_HW_CONFIG_METHOD_HW_DEVICE_CTX) != 0 &&
            cfg->device_type == kTargetHwDeviceType) {
            return true;
        }
    }
    return false;
}

void copyPlaneRows(uint8_t* dst,
                   uint32_t dstStride,
                   const uint8_t* src,
                   int srcLinesize,
                   uint32_t rowBytes,
                   uint32_t rows) {
    if (!dst || !src || rowBytes == 0 || rows == 0) {
        return;
    }
    if (srcLinesize >= 0) {
        const auto stride = static_cast<size_t>(srcLinesize);
        for (uint32_t y = 0; y < rows; ++y) {
            std::memcpy(dst + static_cast<size_t>(y) * dstStride,
                        src + static_cast<size_t>(y) * stride,
                        rowBytes);
        }
    } else {
        // Negative linesize (bottom-up layout)
        const auto absStride = static_cast<size_t>(-srcLinesize);
        for (uint32_t y = 0; y < rows; ++y) {
            std::memcpy(dst + static_cast<size_t>(y) * dstStride,
                        src - static_cast<size_t>(y) * absStride,
                        rowBytes);
        }
    }
}

} // namespace

VaapiH264Decoder::VaapiH264Decoder() = default;

VaapiH264Decoder::~VaapiH264Decoder() {
    shutdown();
}

bool VaapiH264Decoder::openCodecContext(bool tryVaapi, uint32_t width, uint32_t height) {
    const AVCodec* codec = avcodec_find_decoder(AV_CODEC_ID_H264);
    if (!codec) {
        lastError_ = "FFmpeg H.264 decoder (AV_CODEC_ID_H264) not found.";
        LOG_ERROR("VaapiDecoder", lastError_);
        return false;
    }

    bool useVaapi = false;
    vaapiDevicePath_.clear();

    if (tryVaapi && codecSupportsVaapi(codec)) {
#ifdef __APPLE__
        int err = av_hwdevice_ctx_create(&hwDeviceCtx_, AV_HWDEVICE_TYPE_VIDEOTOOLBOX, nullptr, nullptr, 0);
        if (err >= 0 && hwDeviceCtx_) {
            useVaapi = true;
            vaapiDevicePath_ = "Apple VideoToolbox";
        } else {
            LOG_WARN("VaapiDecoder",
                     "Apple VideoToolbox hardware acceleration unavailable (" + avErrToString(err) +
                     "); falling back to multi-threaded software H.264 decode.");
            if (hwDeviceCtx_) {
                av_buffer_unref(&hwDeviceCtx_);
            }
        }
#else
        int err = av_hwdevice_ctx_create(&hwDeviceCtx_, AV_HWDEVICE_TYPE_VAAPI, "/dev/dri/renderD128", nullptr, 0);
        if (err >= 0 && hwDeviceCtx_) {
            useVaapi = true;
            vaapiDevicePath_ = "/dev/dri/renderD128";
        } else {
            LOG_INFO("VaapiDecoder",
                     "VA-API /dev/dri/renderD128 unavailable (" + avErrToString(err) +
                     "); trying default VA-API device...");
            if (hwDeviceCtx_) {
                av_buffer_unref(&hwDeviceCtx_);
            }
            err = av_hwdevice_ctx_create(&hwDeviceCtx_, AV_HWDEVICE_TYPE_VAAPI, nullptr, nullptr, 0);
            if (err >= 0 && hwDeviceCtx_) {
                useVaapi = true;
                vaapiDevicePath_ = "default";
            } else {
                LOG_WARN("VaapiDecoder",
                         "VA-API hardware acceleration unavailable (" + avErrToString(err) +
                         "); falling back to multi-threaded software H.264 decode.");
                if (hwDeviceCtx_) {
                    av_buffer_unref(&hwDeviceCtx_);
                }
            }
        }
#endif
    }

    ctx_ = avcodec_alloc_context3(codec);
    if (!ctx_) {
        lastError_ = "avcodec_alloc_context3 failed.";
        if (hwDeviceCtx_) {
            av_buffer_unref(&hwDeviceCtx_);
        }
        return false;
    }

    ctx_->width = static_cast<int>(std::max(width, 16u));
    ctx_->height = static_cast<int>(std::max(height, 16u));
    ctx_->flags |= AV_CODEC_FLAG_LOW_DELAY;
    ctx_->flags2 |= AV_CODEC_FLAG2_FAST;

    if (useVaapi && hwDeviceCtx_) {
        ctx_->hw_device_ctx = av_buffer_ref(hwDeviceCtx_);
        ctx_->get_format = &selectVaapiPixFmt;
        ctx_->thread_count = 1; // Single-threaded submission eliminates frame-threading latency with VA-API
        hwAccel_ = true;
    } else {
        ctx_->thread_count = 2;
        ctx_->thread_type = FF_THREAD_SLICE; // Slice threading keeps decode latency at 0 buffered frames
        hwAccel_ = false;
    }

    int openErr = avcodec_open2(ctx_, codec, nullptr);
    if (openErr < 0) {
        LOG_WARN("VaapiDecoder",
                 "avcodec_open2 failed (vaapi=" + std::string(useVaapi ? "true" : "false") +
                 "): " + avErrToString(openErr));
        avcodec_free_context(&ctx_);
        if (hwDeviceCtx_) {
            av_buffer_unref(&hwDeviceCtx_);
        }
        hwAccel_ = false;

        if (useVaapi) {
            // Retry cleanly in software mode
            return openCodecContext(false, width, height);
        }

        lastError_ = "avcodec_open2 failed: " + avErrToString(openErr);
        return false;
    }

    LOG_INFO("VaapiDecoder",
             "Initialized FFmpeg H.264 decoder: " + decoderDescription() +
             " (initial " + std::to_string(width) + "x" + std::to_string(height) + ")");
    return true;
}

bool VaapiH264Decoder::init(uint32_t width, uint32_t height) {
    shutdown();

    initWidth_ = std::max(width, 16u);
    initHeight_ = std::max(height, 16u);
    hwFallbackAttempted_ = false;
    lastError_.clear();

    if (!openCodecContext(true, initWidth_, initHeight_)) {
        return false;
    }

    packet_ = av_packet_alloc();
    hwFrame_ = av_frame_alloc();
    swFrame_ = av_frame_alloc();
    if (!packet_ || !hwFrame_ || !swFrame_) {
        lastError_ = "Failed to allocate FFmpeg AVPacket / AVFrame structures.";
        shutdown();
        return false;
    }

    return true;
}

bool VaapiH264Decoder::extractFramePlanes(const AVFrame* srcFrame,
                                          uint64_t ts100ns,
                                          double decodeMs,
                                          bool hardwareDecoded,
                                          LinuxDecodedFrame& outFrame) {
    if (!srcFrame || srcFrame->width <= 0 || srcFrame->height <= 0) {
        return false;
    }

    const uint32_t w = static_cast<uint32_t>(srcFrame->width);
    const uint32_t h = static_cast<uint32_t>(srcFrame->height);
    const uint32_t uvW = (w + 1u) / 2u;
    const uint32_t uvH = (h + 1u) / 2u;

    outFrame.width = w;
    outFrame.height = h;
    outFrame.timestamp100ns = ts100ns;
    outFrame.decodeTimeMs = decodeMs;
    outFrame.hardwareDecoded = hardwareDecoded;

    if (srcFrame->format == AV_PIX_FMT_NV12 || srcFrame->format == AV_PIX_FMT_NV21) {
        outFrame.isNv12 = true;
        outFrame.yStride = w;
        outFrame.uvStride = uvW * 2u;

        outFrame.yPlane.resize(static_cast<size_t>(outFrame.yStride) * h);
        outFrame.uvPlane.resize(static_cast<size_t>(outFrame.uvStride) * uvH);
        outFrame.uPlane.clear();
        outFrame.vPlane.clear();

        copyPlaneRows(outFrame.yPlane.data(), outFrame.yStride, srcFrame->data[0], srcFrame->linesize[0], w, h);
        copyPlaneRows(outFrame.uvPlane.data(), outFrame.uvStride, srcFrame->data[1], srcFrame->linesize[1], uvW * 2u, uvH);

        if (srcFrame->format == AV_PIX_FMT_NV21) {
            for (size_t i = 0; i + 1 < outFrame.uvPlane.size(); i += 2) {
                std::swap(outFrame.uvPlane[i], outFrame.uvPlane[i + 1]);
            }
        }
        return true;
    }

    if (srcFrame->format == AV_PIX_FMT_YUV420P || srcFrame->format == AV_PIX_FMT_YUVJ420P) {
        outFrame.isNv12 = false;
        outFrame.yStride = w;
        outFrame.uvStride = uvW;

        outFrame.yPlane.resize(static_cast<size_t>(outFrame.yStride) * h);
        outFrame.uPlane.resize(static_cast<size_t>(outFrame.uvStride) * uvH);
        outFrame.vPlane.resize(static_cast<size_t>(outFrame.uvStride) * uvH);
        outFrame.uvPlane.clear();

        copyPlaneRows(outFrame.yPlane.data(), outFrame.yStride, srcFrame->data[0], srcFrame->linesize[0], w, h);
        copyPlaneRows(outFrame.uPlane.data(), outFrame.uvStride, srcFrame->data[1], srcFrame->linesize[1], uvW, uvH);
        copyPlaneRows(outFrame.vPlane.data(), outFrame.uvStride, srcFrame->data[2], srcFrame->linesize[2], uvW, uvH);
        return true;
    }

    lastError_ = "Unsupported decoded pixel format: " + std::to_string(srcFrame->format);
    LOG_WARN("VaapiDecoder", lastError_);
    return false;
}

bool VaapiH264Decoder::decode(const uint8_t* annexB, size_t size, uint64_t ts100ns, LinuxDecodedFrame& outFrame) {
    if (!ctx_ || !packet_ || !hwFrame_ || !swFrame_ || !annexB || size == 0) {
        return false;
    }

    const auto startTp = std::chrono::steady_clock::now();

    // FFmpeg requires AV_INPUT_BUFFER_PADDING_SIZE zeroed bytes past packet payload
    const size_t requiredCap = size + AV_INPUT_BUFFER_PADDING_SIZE;
    if (paddedInput_.size() < requiredCap) {
        paddedInput_.resize(requiredCap);
    }
    std::memcpy(paddedInput_.data(), annexB, size);
    std::memset(paddedInput_.data() + size, 0, AV_INPUT_BUFFER_PADDING_SIZE);

    av_packet_unref(packet_);
    packet_->data = paddedInput_.data();
    packet_->size = static_cast<int>(size);
    packet_->pts = static_cast<int64_t>(ts100ns);
    packet_->dts = static_cast<int64_t>(ts100ns);

    int sendErr = avcodec_send_packet(ctx_, packet_);
    if (sendErr == AVERROR(EAGAIN)) {
        // Drain any pending frames before retrying send
        while (avcodec_receive_frame(ctx_, hwFrame_) == 0) {
            av_frame_unref(hwFrame_);
        }
        sendErr = avcodec_send_packet(ctx_, packet_);
    }

    if (sendErr < 0) {
        lastError_ = "avcodec_send_packet failed: " + avErrToString(sendErr);
        // If VA-API hardware decode fails mid-stream, fall back cleanly to software H.264
        if (hwAccel_ && !hwFallbackAttempted_) {
            hwFallbackAttempted_ = true;
            LOG_WARN("VaapiDecoder", lastError_ + " — switching to software H.264 decoder.");
            avcodec_free_context(&ctx_);
            if (hwDeviceCtx_) {
                av_buffer_unref(&hwDeviceCtx_);
            }
            hwAccel_ = false;
            if (openCodecContext(false, initWidth_, initHeight_)) {
                return decode(annexB, size, ts100ns, outFrame);
            }
        }
        return false;
    }

    bool gotAnyFrame = false;
    while (true) {
        AVFrame* tempFrame = av_frame_alloc();
        if (!tempFrame) {
            break;
        }
        const int recvErr = avcodec_receive_frame(ctx_, tempFrame);
        if (recvErr == 0) {
            av_frame_unref(hwFrame_);
            av_frame_move_ref(hwFrame_, tempFrame);
            av_frame_free(&tempFrame);
            gotAnyFrame = true;
        } else {
            av_frame_free(&tempFrame);
            if (recvErr != AVERROR(EAGAIN) && recvErr != AVERROR_EOF) {
                lastError_ = "avcodec_receive_frame failed: " + avErrToString(recvErr);
            }
            break;
        }
    }

    if (!gotAnyFrame) {
        return false;
    }

    const AVFrame* planeSrc = hwFrame_;
    bool decodedViaHw = false;

    if (hwFrame_->format == kTargetHwPixFmt) {
        av_frame_unref(swFrame_);
        swFrame_->format = AV_PIX_FMT_NV12;
        int xferErr = av_hwframe_transfer_data(swFrame_, hwFrame_, 0);
        if (xferErr < 0) {
            // Retry letting the hardware driver choose its preferred download format
            av_frame_unref(swFrame_);
            swFrame_->format = AV_PIX_FMT_NONE;
            xferErr = av_hwframe_transfer_data(swFrame_, hwFrame_, 0);
        }
        if (xferErr < 0) {
            lastError_ = "av_hwframe_transfer_data failed: " + avErrToString(xferErr);
            LOG_WARN("VaapiDecoder", lastError_);
            av_frame_unref(hwFrame_);
            return false;
        }
        planeSrc = swFrame_;
        decodedViaHw = true;
    }

    const auto endTp = std::chrono::steady_clock::now();
    const double decodeMs = std::chrono::duration<double, std::milli>(endTp - startTp).count();

    const bool ok = extractFramePlanes(planeSrc, ts100ns, decodeMs, decodedViaHw, outFrame);
    av_frame_unref(hwFrame_);
    av_frame_unref(swFrame_);
    return ok;
}

void VaapiH264Decoder::flush() {
    if (ctx_) {
        avcodec_flush_buffers(ctx_);
    }
}

void VaapiH264Decoder::shutdown() {
    if (swFrame_) {
        av_frame_free(&swFrame_);
    }
    if (hwFrame_) {
        av_frame_free(&hwFrame_);
    }
    if (packet_) {
        av_packet_free(&packet_);
    }
    if (ctx_) {
        avcodec_free_context(&ctx_);
    }
    if (hwDeviceCtx_) {
        av_buffer_unref(&hwDeviceCtx_);
    }
    paddedInput_.clear();
    hwAccel_ = false;
    vaapiDevicePath_.clear();
}

std::string VaapiH264Decoder::decoderDescription() const {
    if (hwAccel_) {
#ifdef __APPLE__
        return "FFmpeg H.264 VideoToolbox (Apple Hardware)";
#else
        return "FFmpeg H.264 VA-API (" + (vaapiDevicePath_.empty() ? "default" : vaapiDevicePath_) + ")";
#endif
    }
    return "FFmpeg H.264 Software (2-thread slice)";
}

} // namespace xcited
