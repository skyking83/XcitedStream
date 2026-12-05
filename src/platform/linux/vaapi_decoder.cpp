#include "platform/linux/vaapi_decoder.h"
#include "platform/linux/v4l2_m2m_decoder.h"
#include "core/logger.h"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/avutil.h>
#include <libavutil/dict.h>
#include <libavutil/error.h>
#include <libavutil/hwcontext.h>
#include <libavutil/pixfmt.h>
}

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <string>

namespace xcited {

namespace {

std::string avErrToString(int errnum) {
    char buf[AV_ERROR_MAX_STRING_SIZE]{};
    av_strerror(errnum, buf, sizeof(buf));
    return std::string(buf);
}

std::string toLowerCopy(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return s;
}

#ifdef __APPLE__
constexpr AVHWDeviceType kTargetHwDeviceType = AV_HWDEVICE_TYPE_VIDEOTOOLBOX;
constexpr AVPixelFormat kTargetHwPixFmt = AV_PIX_FMT_VIDEOTOOLBOX;
#else
constexpr AVHWDeviceType kTargetHwDeviceType = AV_HWDEVICE_TYPE_VAAPI;
constexpr AVPixelFormat kTargetHwPixFmt = AV_PIX_FMT_VAAPI;
#endif

constexpr int kSwSliceThreads =
#if defined(__aarch64__) || defined(__arm64__)
    4;
#else
    2;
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
        // Contiguous fast path: single NEON/AVX2 bulk memcpy instead of 1080+ row calls
        if (stride == dstStride && dstStride == rowBytes) {
            std::memcpy(dst, src, static_cast<size_t>(rowBytes) * rows);
            return;
        }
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

bool VaapiH264Decoder::openVideoToolboxOrVaapi(HwBackend backend, uint32_t width, uint32_t height) {
    const AVCodec* codec = avcodec_find_decoder(AV_CODEC_ID_H264);
    if (!codec || !codecSupportsVaapi(codec)) {
        return false;
    }

    hwDeviceLabel_.clear();
#ifdef __APPLE__
    if (backend != HwBackend::VideoToolbox) {
        return false;
    }
    int err = av_hwdevice_ctx_create(&hwDeviceCtx_, AV_HWDEVICE_TYPE_VIDEOTOOLBOX, nullptr, nullptr, 0);
    if (err >= 0 && hwDeviceCtx_) {
        hwDeviceLabel_ = "Apple VideoToolbox";
    } else {
        LOG_WARN("VaapiDecoder",
                 "Apple VideoToolbox hardware acceleration unavailable (" + avErrToString(err) + ").");
        if (hwDeviceCtx_) {
            av_buffer_unref(&hwDeviceCtx_);
        }
        return false;
    }
#else
    if (backend != HwBackend::Vaapi) {
        return false;
    }
    int err = av_hwdevice_ctx_create(&hwDeviceCtx_, AV_HWDEVICE_TYPE_VAAPI, "/dev/dri/renderD128", nullptr, 0);
    if (err >= 0 && hwDeviceCtx_) {
        hwDeviceLabel_ = "/dev/dri/renderD128";
    } else {
        LOG_INFO("VaapiDecoder",
                 "VA-API /dev/dri/renderD128 unavailable (" + avErrToString(err) +
                 "); trying default VA-API device...");
        if (hwDeviceCtx_) {
            av_buffer_unref(&hwDeviceCtx_);
        }
        err = av_hwdevice_ctx_create(&hwDeviceCtx_, AV_HWDEVICE_TYPE_VAAPI, nullptr, nullptr, 0);
        if (err >= 0 && hwDeviceCtx_) {
            hwDeviceLabel_ = "default";
        } else {
            LOG_INFO("VaapiDecoder",
                     "VA-API hardware acceleration unavailable (" + avErrToString(err) + ").");
            if (hwDeviceCtx_) {
                av_buffer_unref(&hwDeviceCtx_);
            }
            return false;
        }
    }
#endif

    ctx_ = avcodec_alloc_context3(codec);
    if (!ctx_) {
        if (hwDeviceCtx_) {
            av_buffer_unref(&hwDeviceCtx_);
        }
        return false;
    }

    ctx_->width = static_cast<int>(std::max(width, 16u));
    ctx_->height = static_cast<int>(std::max(height, 16u));
    ctx_->flags |= AV_CODEC_FLAG_LOW_DELAY;
    ctx_->flags2 |= AV_CODEC_FLAG2_FAST;
    ctx_->hw_device_ctx = av_buffer_ref(hwDeviceCtx_);
    ctx_->get_format = &selectVaapiPixFmt;
    ctx_->thread_count = 1; // Single-threaded submission eliminates frame-threading latency

    int openErr = avcodec_open2(ctx_, codec, nullptr);
    if (openErr < 0) {
        LOG_WARN("VaapiDecoder",
                 "Hardware decoder avcodec_open2 failed: " + avErrToString(openErr));
        avcodec_free_context(&ctx_);
        if (hwDeviceCtx_) {
            av_buffer_unref(&hwDeviceCtx_);
        }
        hwDeviceLabel_.clear();
        return false;
    }

    hwAccel_ = true;
    hwBackend_ = backend;
    LOG_INFO("VaapiDecoder",
             "Initialized FFmpeg H.264 decoder: " + decoderDescription() +
             " (initial " + std::to_string(width) + "x" + std::to_string(height) + ")");
    return true;
}

bool VaapiH264Decoder::openV4l2Direct(uint32_t width, uint32_t height) {
#ifdef __APPLE__
    (void)width;
    (void)height;
    return false;
#else
    auto dec = std::make_unique<V4l2M2mH264Decoder>();
    if (!dec->init(width, height)) {
        LOG_INFO("VaapiDecoder", "Direct V4L2 M2M decoder unavailable: " + dec->lastError());
        return false;
    }
    hwDeviceLabel_ = dec->driverName().empty() ? dec->devicePath() : dec->driverName();
    v4l2Direct_ = std::move(dec);
    hwAccel_ = true;
    hwBackend_ = HwBackend::V4l2Direct;
    consecutiveV4l2Errors_ = 0;
    LOG_INFO("VaapiDecoder",
             "Initialized H.264 decoder: " + decoderDescription() +
             " (initial " + std::to_string(width) + "x" + std::to_string(height) + ")");
    return true;
#endif
}

bool VaapiH264Decoder::openV4l2M2m(uint32_t width, uint32_t height) {
#ifdef __APPLE__
    (void)width;
    (void)height;
    return false;
#else
    const AVCodec* codec = avcodec_find_decoder_by_name("h264_v4l2m2m");
    if (!codec) {
        LOG_INFO("VaapiDecoder", "FFmpeg h264_v4l2m2m codec not built into libavcodec.");
        return false;
    }

    ctx_ = avcodec_alloc_context3(codec);
    if (!ctx_) {
        return false;
    }

    ctx_->width = static_cast<int>(std::max(width, 16u));
    ctx_->height = static_cast<int>(std::max(height, 16u));
    ctx_->flags |= AV_CODEC_FLAG_LOW_DELAY;
    ctx_->flags2 |= AV_CODEC_FLAG2_FAST;
    ctx_->thread_count = 1;

    // Tune V4L2 M2M queue depths for low-latency streaming (Qualcomm Iris/Venus on Steam Frame & ARM64 SoCs)
    AVDictionary* opts = nullptr;
    av_dict_set(&opts, "num_output_buffers", "6", 0);
    av_dict_set(&opts, "num_capture_buffers", "8", 0);

    const int openErr = avcodec_open2(ctx_, codec, &opts);
    av_dict_free(&opts);
    if (openErr < 0) {
        LOG_INFO("VaapiDecoder",
                 "V4L2 M2M hardware H.264 decoder unavailable (" + avErrToString(openErr) + ").");
        avcodec_free_context(&ctx_);
        return false;
    }

    hwAccel_ = true;
    hwBackend_ = HwBackend::V4l2M2m;
    hwDeviceLabel_ = "V4L2 M2M";
    consecutiveV4l2Errors_ = 0;
    LOG_INFO("VaapiDecoder",
             "Initialized FFmpeg H.264 decoder: " + decoderDescription() +
             " (initial " + std::to_string(width) + "x" + std::to_string(height) + ")");
    return true;
#endif
}

bool VaapiH264Decoder::openSoftware(uint32_t width, uint32_t height) {
    const AVCodec* codec = avcodec_find_decoder(AV_CODEC_ID_H264);
    if (!codec) {
        lastError_ = "FFmpeg H.264 decoder (AV_CODEC_ID_H264) not found.";
        LOG_ERROR("VaapiDecoder", lastError_);
        return false;
    }

    ctx_ = avcodec_alloc_context3(codec);
    if (!ctx_) {
        lastError_ = "avcodec_alloc_context3 failed.";
        return false;
    }

    ctx_->width = static_cast<int>(std::max(width, 16u));
    ctx_->height = static_cast<int>(std::max(height, 16u));
    ctx_->flags |= AV_CODEC_FLAG_LOW_DELAY;
    ctx_->flags2 |= AV_CODEC_FLAG2_FAST;
    ctx_->thread_count = kSwSliceThreads;
    ctx_->thread_type = FF_THREAD_SLICE; // Slice threading keeps decode latency at 0 buffered frames

    const int openErr = avcodec_open2(ctx_, codec, nullptr);
    if (openErr < 0) {
        avcodec_free_context(&ctx_);
        lastError_ = "avcodec_open2 (software) failed: " + avErrToString(openErr);
        LOG_ERROR("VaapiDecoder", lastError_);
        return false;
    }

    hwAccel_ = false;
    hwBackend_ = HwBackend::None;
    hwDeviceLabel_.clear();
    LOG_INFO("VaapiDecoder",
             "Initialized FFmpeg H.264 decoder: " + decoderDescription() +
             " (initial " + std::to_string(width) + "x" + std::to_string(height) + ")");
    return true;
}

bool VaapiH264Decoder::openCodecContext(HwBackend preferredBackend, uint32_t width, uint32_t height) {
    if (preferredBackend == HwBackend::None) {
        return openSoftware(width, height);
    }

    // Optional debug override: XCITED_HWDEC=v4l2m2m|vaapi|videotoolbox|sw
    if (const char* envMode = std::getenv("XCITED_HWDEC"); envMode && *envMode) {
        const std::string mode = toLowerCopy(envMode);
        if (mode == "sw" || mode == "software" || mode == "none" || mode == "0") {
            LOG_INFO("VaapiDecoder", "XCITED_HWDEC=sw override active; using software H.264 decoder.");
            return openSoftware(width, height);
        }
        if (mode == "iris" || mode == "v4l2direct" || mode == "v4l2") {
            if (openV4l2Direct(width, height)) return true;
            if (openV4l2M2m(width, height)) return true;
            LOG_WARN("VaapiDecoder", "XCITED_HWDEC=v4l2 unavailable; falling back to software.");
            return openSoftware(width, height);
        }
        if (mode == "v4l2m2m") {
            if (openV4l2M2m(width, height)) return true;
            LOG_WARN("VaapiDecoder", "XCITED_HWDEC=v4l2m2m unavailable; falling back to software.");
            return openSoftware(width, height);
        }
        if (mode == "vaapi") {
            if (openVideoToolboxOrVaapi(HwBackend::Vaapi, width, height)) return true;
            LOG_WARN("VaapiDecoder", "XCITED_HWDEC=vaapi unavailable; falling back to software.");
            return openSoftware(width, height);
        }
    }

#ifdef __APPLE__
    if (openVideoToolboxOrVaapi(HwBackend::VideoToolbox, width, height)) {
        return true;
    }
#elif defined(__aarch64__) || defined(__arm64__)
    // ARM64 Linux (e.g. Steam Frame Snapdragon 8 Gen 3 qcom-iris):
    // prefer Direct V4L2 M2M (handles V4L2_EVENT_SOURCE_CHANGE cleanly on Linux 7.2 iris_driver),
    // then VA-API, then FFmpeg h264_v4l2m2m.
    if (preferredBackend == HwBackend::V4l2Direct || preferredBackend == HwBackend::V4l2M2m) {
        if (openV4l2Direct(width, height)) return true;
        if (openVideoToolboxOrVaapi(HwBackend::Vaapi, width, height)) return true;
        if (openV4l2M2m(width, height)) return true;
    } else {
        if (openVideoToolboxOrVaapi(HwBackend::Vaapi, width, height)) return true;
        if (openV4l2Direct(width, height)) return true;
        if (openV4l2M2m(width, height)) return true;
    }
#else
    // x86_64 Linux (Steam Deck, Bazzite, Desktop): prefer VA-API, then Direct V4L2 M2M
    if (openVideoToolboxOrVaapi(HwBackend::Vaapi, width, height)) {
        return true;
    }
    if (openV4l2Direct(width, height)) {
        return true;
    }
    if (openV4l2M2m(width, height)) {
        return true;
    }
#endif

    LOG_WARN("VaapiDecoder",
             "No hardware H.264 decoder available; falling back to multi-threaded software H.264 decode.");
    return openSoftware(width, height);
}

bool VaapiH264Decoder::fallbackToSoftware() {
    if (!hwAccel_ || hwFallbackAttempted_) {
        return false;
    }
    hwFallbackAttempted_ = true;
    LOG_WARN("VaapiDecoder", lastError_ + " — switching to software H.264 decoder.");
    if (v4l2Direct_) {
        v4l2Direct_->shutdown();
        v4l2Direct_.reset();
    }
    if (ctx_) {
        avcodec_free_context(&ctx_);
    }
    if (hwDeviceCtx_) {
        av_buffer_unref(&hwDeviceCtx_);
    }
    hwAccel_ = false;
    hwBackend_ = HwBackend::None;
    hwDeviceLabel_.clear();
    return openSoftware(initWidth_, initHeight_);
}

bool VaapiH264Decoder::init(uint32_t width, uint32_t height) {
    shutdown();

    initWidth_ = std::max(width, 16u);
    initHeight_ = std::max(height, 16u);
    hwFallbackAttempted_ = false;
    consecutiveV4l2Errors_ = 0;
    lastError_.clear();

#ifdef __APPLE__
    constexpr HwBackend kDefaultBackend = HwBackend::VideoToolbox;
#elif defined(__aarch64__) || defined(__arm64__)
    constexpr HwBackend kDefaultBackend = HwBackend::V4l2Direct;
#else
    constexpr HwBackend kDefaultBackend = HwBackend::Vaapi;
#endif

    if (!openCodecContext(kDefaultBackend, initWidth_, initHeight_)) {
        return false;
    }

    packet_ = av_packet_alloc();
    hwFrame_ = av_frame_alloc();
    swFrame_ = av_frame_alloc();
    recvFrame_ = av_frame_alloc();
    if (!packet_ || !hwFrame_ || !swFrame_ || !recvFrame_) {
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
    if (!srcFrame || srcFrame->width <= 0 || srcFrame->height <= 0 || !srcFrame->data[0]) {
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
    if (!annexB || size == 0) {
        return false;
    }

    if (hwBackend_ == HwBackend::V4l2Direct && v4l2Direct_) {
        if (v4l2Direct_->decode(annexB, size, ts100ns, outFrame)) {
            consecutiveV4l2Errors_ = 0;
            return true;
        }
        if (!v4l2Direct_->lastError().empty()) {
            lastError_ = v4l2Direct_->lastError();
            ++consecutiveV4l2Errors_;
            if (consecutiveV4l2Errors_ >= 15 && fallbackToSoftware()) {
                return decode(annexB, size, ts100ns, outFrame);
            }
        }
        return false;
    }

    if (!ctx_ || !packet_ || !hwFrame_ || !swFrame_) {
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
        // If hardware decode fails mid-stream, fall back cleanly to software H.264
        if (fallbackToSoftware()) {
            return decode(annexB, size, ts100ns, outFrame);
        }
        return false;
    }

    bool gotAnyFrame = false;
    bool receiveFatalErr = false;
    while (true) {
        av_frame_unref(recvFrame_);
        const int recvErr = avcodec_receive_frame(ctx_, recvFrame_);
        if (recvErr == 0) {
            // Guard against zero-byte / empty V4L2 M2M capture buffers on resolution change or reset
            if (recvFrame_->width > 0 && recvFrame_->height > 0 &&
                (recvFrame_->format == kTargetHwPixFmt || recvFrame_->data[0] != nullptr)) {
                av_frame_unref(hwFrame_);
                av_frame_move_ref(hwFrame_, recvFrame_);
                gotAnyFrame = true;
                consecutiveV4l2Errors_ = 0;
            }
        } else {
            if (recvErr != AVERROR(EAGAIN) && recvErr != AVERROR_EOF) {
                lastError_ = "avcodec_receive_frame failed: " + avErrToString(recvErr);
                receiveFatalErr = true;
            }
            break;
        }
    }

    if (!gotAnyFrame) {
        if (receiveFatalErr && hwBackend_ == HwBackend::V4l2M2m) {
            ++consecutiveV4l2Errors_;
            if (consecutiveV4l2Errors_ >= 5 && fallbackToSoftware()) {
                return decode(annexB, size, ts100ns, outFrame);
            }
        }
        return false;
    }

    const AVFrame* planeSrc = hwFrame_;
    bool decodedViaHw = (hwBackend_ == HwBackend::V4l2M2m);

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
    if (v4l2Direct_) {
        v4l2Direct_->flush();
    }
    if (ctx_) {
        avcodec_flush_buffers(ctx_);
    }
}

void VaapiH264Decoder::shutdown() {
    if (v4l2Direct_) {
        v4l2Direct_->shutdown();
        v4l2Direct_.reset();
    }
    if (recvFrame_) {
        av_frame_free(&recvFrame_);
    }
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
    hwBackend_ = HwBackend::None;
    consecutiveV4l2Errors_ = 0;
    hwDeviceLabel_.clear();
}

std::string VaapiH264Decoder::decoderDescription() const {
    if (hwAccel_) {
        switch (hwBackend_) {
            case HwBackend::VideoToolbox:
                return "FFmpeg H.264 VideoToolbox (Apple Hardware)";
            case HwBackend::V4l2Direct:
                return v4l2Direct_ ? v4l2Direct_->description() : "Direct V4L2 M2M (Hardware)";
            case HwBackend::V4l2M2m:
                return "FFmpeg H.264 V4L2 M2M (Hardware)";
            case HwBackend::Vaapi:
                return "FFmpeg H.264 VA-API (" + (hwDeviceLabel_.empty() ? "default" : hwDeviceLabel_) + ")";
            case HwBackend::None:
                break;
        }
    }
    return "FFmpeg H.264 Software (" + std::to_string(kSwSliceThreads) + "-thread slice)";
}

std::string VaapiH264Decoder::shortBadgeName() const {
    if (!hwAccel_) {
        return "SW";
    }
    switch (hwBackend_) {
        case HwBackend::VideoToolbox:
            return "VTB";
        case HwBackend::V4l2Direct:
            if (hwDeviceLabel_.find("iris") != std::string::npos) {
                return "IRIS V4L2";
            }
            return "V4L2 HW";
        case HwBackend::V4l2M2m:
            return "V4L2";
        case HwBackend::Vaapi:
            return "VA-API";
        case HwBackend::None:
            break;
    }
    return "SW";
}

} // namespace xcited
