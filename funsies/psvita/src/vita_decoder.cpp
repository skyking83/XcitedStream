#include "vita_decoder.h"
#include "core/logger.h"

#include <psp2/gxm.h>
#include <psp2/kernel/sysmem.h>
#include <psp2/sysmodule.h>
#include <psp2/videodec.h>
#include <vita2d.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>

namespace xcited::vita {

namespace {
constexpr uint32_t kMaxEsBufferSize = 1024 * 1024; // 1 MB single Annex-B AU buffer
constexpr uint32_t kOutTexW = 960;
constexpr uint32_t kOutTexH = 544;

inline uint32_t alignUp(uint32_t val, uint32_t align) {
    return (val + (align - 1u)) & ~(align - 1u);
}

// Tiny Exp-Golomb bit reader to inspect Xbox H.264 SPS (width, height, profile, level, ref_frames)
struct BitReader {
    const uint8_t* data;
    size_t size;
    size_t bitPos = 0;

    uint32_t readBits(int n) {
        uint32_t v = 0;
        for (int i = 0; i < n; ++i) {
            if (bitPos >= size * 8) return v;
            const uint8_t b = (data[bitPos >> 3] >> (7 - (bitPos & 7))) & 1u;
            v = (v << 1) | b;
            bitPos++;
        }
        return v;
    }

    uint32_t readUE() {
        int zeros = 0;
        while (bitPos < size * 8 && readBits(1) == 0 && zeros < 32) zeros++;
        if (zeros == 0) return 0;
        return ((1u << zeros) - 1u) + readBits(zeros);
    }

    int32_t readSE() {
        const uint32_t v = readUE();
        return (v & 1u) ? static_cast<int32_t>((v + 1u) >> 1) : -static_cast<int32_t>(v >> 1);
    }
};

struct SpsSummary {
    bool valid = false;
    uint8_t profileIdc = 0;
    uint8_t levelIdc = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t maxNumRefFrames = 0;
};

SpsSummary parseSpsNal(const uint8_t* nal, size_t nalLen) {
    SpsSummary s{};
    if (nalLen < 5 || (nal[0] & 0x1Fu) != 7) return s;

    // Strip emulation prevention bytes (00 00 03 -> 00 00)
    std::vector<uint8_t> rbsp;
    rbsp.reserve(nalLen);
    for (size_t i = 1; i < nalLen; ++i) {
        if (i >= 2 && nal[i] == 0x03 && nal[i - 1] == 0x00 && nal[i - 2] == 0x00) {
            continue;
        }
        rbsp.push_back(nal[i]);
    }
    if (rbsp.size() < 4) return s;

    BitReader br{rbsp.data(), rbsp.size(), 0};
    s.profileIdc = static_cast<uint8_t>(br.readBits(8));
    br.readBits(8); // constraint flags
    s.levelIdc = static_cast<uint8_t>(br.readBits(8));
    br.readUE(); // seq_parameter_set_id

    if (s.profileIdc == 100 || s.profileIdc == 110 || s.profileIdc == 122 ||
        s.profileIdc == 244 || s.profileIdc == 44 || s.profileIdc == 83 ||
        s.profileIdc == 86 || s.profileIdc == 118 || s.profileIdc == 128) {
        const uint32_t chroma = br.readUE();
        if (chroma == 3) br.readBits(1);
        br.readUE(); // bit_depth_luma_minus8
        br.readUE(); // bit_depth_chroma_minus8
        br.readBits(1); // qpprime_y_zero_transform_bypass_flag
        if (br.readBits(1)) { // seq_scaling_matrix_present_flag
            const int cnt = (chroma != 3) ? 8 : 12;
            for (int i = 0; i < cnt; ++i) {
                if (br.readBits(1)) {
                    const int sz = (i < 6) ? 16 : 64;
                    int last = 8, next = 8;
                    for (int j = 0; j < sz; ++j) {
                        if (next != 0) next = (last + br.readSE() + 256) % 256;
                        last = (next == 0) ? last : next;
                    }
                }
            }
        }
    }

    br.readUE(); // log2_max_frame_num_minus4
    const uint32_t pocType = br.readUE();
    if (pocType == 0) {
        br.readUE();
    } else if (pocType == 1) {
        br.readBits(1);
        br.readSE();
        br.readSE();
        const uint32_t nRef = br.readUE();
        for (uint32_t i = 0; i < nRef && i < 256; ++i) br.readSE();
    }

    s.maxNumRefFrames = br.readUE();
    br.readBits(1); // gaps_in_frame_num_value_allowed_flag
    const uint32_t picW = br.readUE();
    const uint32_t picH = br.readUE();
    const uint32_t frameMbsOnly = br.readBits(1);
    if (!frameMbsOnly) br.readBits(1);
    br.readBits(1); // direct_8x8_inference_flag

    uint32_t cropL = 0, cropR = 0, cropT = 0, cropB = 0;
    if (br.readBits(1)) {
        cropL = br.readUE();
        cropR = br.readUE();
        cropT = br.readUE();
        cropB = br.readUE();
    }

    s.width = (picW + 1u) * 16u - (cropL + cropR) * 2u;
    s.height = (2u - frameMbsOnly) * (picH + 1u) * 16u - (cropT + cropB) * 2u;
    s.valid = true;
    return s;
}

// Clamps SPS level_idc > 32 down to 32 (Level 3.2) in-place inside Annex-B buffer so Sony's
// SceAvcdec doesn't reject 720p streams tagged Level 4.0/4.2/5.0 with SCE_AVCDEC_ERROR_OUT_OF_MEMORY!
SpsSummary inspectAndPatchSps(uint8_t* annexB, size_t size) {
    SpsSummary found{};
    size_t i = 0;
    while (i + 4 < size) {
        size_t scLen = 0;
        if (annexB[i] == 0 && annexB[i + 1] == 0 && annexB[i + 2] == 1) {
            scLen = 3;
        } else if (i + 5 < size && annexB[i] == 0 && annexB[i + 1] == 0 && annexB[i + 2] == 0 && annexB[i + 3] == 1) {
            scLen = 4;
        }
        if (scLen == 0) {
            ++i;
            continue;
        }
        const size_t nalStart = i + scLen;
        size_t nalEnd = size;
        for (size_t j = nalStart; j + 3 < size; ++j) {
            if (annexB[j] == 0 && annexB[j + 1] == 0 &&
                (annexB[j + 2] == 1 || (j + 4 < size && annexB[j + 2] == 0 && annexB[j + 3] == 1))) {
                nalEnd = j;
                break;
            }
        }
        if (nalStart + 4 <= nalEnd && (annexB[nalStart] & 0x1Fu) == 7) {
            found = parseSpsNal(annexB + nalStart, nalEnd - nalStart);
            // Clamp level_idc byte (offset +3 of SPS NAL) to Level 3.2 (32) for 720p Vita decoder
            if (found.valid && found.width <= 1280 && found.height <= 720 && annexB[nalStart + 3] > 32) {
                annexB[nalStart + 3] = 32;
            }
        }
        i = nalEnd;
    }
    return found;
}
} // namespace

VitaHardwareDecoder::~VitaHardwareDecoder() {
    shutdown();
}

bool VitaHardwareDecoder::init(uint32_t maxWidth, uint32_t maxHeight) {
    if (initialized_) return true;

    maxWidth_ = alignUp(std::max<uint32_t>(maxWidth, 320u), 16u);
    maxHeight_ = alignUp(std::max<uint32_t>(maxHeight, 240u), 16u);

    const int modRet = sceSysmoduleLoadModule(SCE_SYSMODULE_AVCDEC);
    if (modRet < 0) {
        LOG_ERROR("VitaDec", "sceSysmoduleLoadModule(AVCDEC) failed: " + std::to_string(modRet));
        return false;
    }

    SceVideodecQueryInitInfoHwAvcdec initInfo{};
    initInfo.size = sizeof(initInfo);
    initInfo.horizontal = maxWidth_;
    initInfo.vertical = maxHeight_;
    initInfo.numOfRefFrames = 5;
    initInfo.numOfStreams = 1;

    const int libRet = sceVideodecInitLibrary(SCE_VIDEODEC_TYPE_HW_AVCDEC, &initInfo);
    if (libRet < 0) {
        LOG_ERROR("VitaDec", "sceVideodecInitLibrary failed: " + std::to_string(libRet));
        return false;
    }
    videodecLibInitialized_ = true;

    SceAvcdecQueryDecoderInfo decInfo{};
    decInfo.horizontal = maxWidth_;
    decInfo.vertical = maxHeight_;
    decInfo.numOfRefFrames = initInfo.numOfRefFrames;

    SceAvcdecDecoderInfo outInfo{};
    const int qRet = sceAvcdecQueryDecoderMemSize(SCE_VIDEODEC_TYPE_HW_AVCDEC, &decInfo, &outInfo);
    if (qRet < 0) {
        LOG_ERROR("VitaDec", "sceAvcdecQueryDecoderMemSize failed: " + std::to_string(qRet));
        shutdown();
        return false;
    }

    // Sony's hardware VPU (SceAvcdec) strictly requires PHYCONT non-cached main RAM
    // (1 MB aligned) for reference frameBuf — pass the full 1 MB-aligned size just like vita-moonlight!
    frameBufSize_ = alignUp(outInfo.frameMemSize, 1024u * 1024u);
    frameBufUid_ = sceKernelAllocMemBlock("XcitedAvcFrame", SCE_KERNEL_MEMBLOCK_TYPE_USER_MAIN_PHYCONT_NC_RW, frameBufSize_, nullptr);
    if (frameBufUid_ < 0) {
        LOG_ERROR("VitaDec", "Failed to allocate PHYCONT AVC frame buffer (" + std::to_string(frameBufSize_) + " bytes, err=" + std::to_string(frameBufUid_) + ")");
        shutdown();
        return false;
    }
    sceKernelGetMemBlockBase(frameBufUid_, &frameBufPtr_);

    // Allocate aligned ES input buffer (4 KB aligned)
    esBufSize_ = alignUp(kMaxEsBufferSize, 4096u);
    esBufUid_ = sceKernelAllocMemBlock("XcitedAvcEs", SCE_KERNEL_MEMBLOCK_TYPE_USER_RW, esBufSize_, nullptr);
    if (esBufUid_ < 0) {
        LOG_ERROR("VitaDec", "Failed to allocate AVC ES buffer");
        shutdown();
        return false;
    }
    void* esBase = nullptr;
    sceKernelGetMemBlockBase(esBufUid_, &esBase);
    esBufPtr_ = static_cast<uint8_t*>(esBase);

    auto* ctrl = new SceAvcdecCtrl{};
    ctrl->frameBuf.pBuf = frameBufPtr_;
    ctrl->frameBuf.size = frameBufSize_;

    const int cRet = sceAvcdecCreateDecoder(SCE_VIDEODEC_TYPE_HW_AVCDEC, ctrl, &decInfo);
    if (cRet < 0) {
        LOG_ERROR("VitaDec", "sceAvcdecCreateDecoder failed: " + std::to_string(cRet) +
                                 " (queried=" + std::to_string(outInfo.frameMemSize) +
                                 ", alloc=" + std::to_string(frameBufSize_) + ")");
        delete ctrl;
        shutdown();
        return false;
    }
    decoderCtrl_ = ctrl;

    // Create double-buffered native 960x544 RGBA8888 vita2d textures — SceAvcdec hardware-scales
    // decoded 720p frames directly into 960x544 (just like vita-moonlight!).
    for (int i = 0; i < 2; ++i) {
        textures_[i] = vita2d_create_empty_texture_format(kOutTexW, kOutTexH, SCE_GXM_TEXTURE_FORMAT_U8U8U8U8_ABGR);
        if (!textures_[i]) {
            LOG_ERROR("VitaDec", "Failed to create vita2d video texture " + std::to_string(i));
            shutdown();
            return false;
        }
        vita2d_texture_set_filters(textures_[i], SCE_GXM_TEXTURE_FILTER_LINEAR, SCE_GXM_TEXTURE_FILTER_LINEAR);
    }

    hasFrame_ = false;
    frontIndex_ = 0;
    framesDecoded_.store(0);
    framesDroppedQueue_.store(0);
    decodedWidth_.store(0);
    decodedHeight_.store(0);
    initialized_.store(true);

    // Pin hardware H.264 decode worker to User CPU Core 2 (priority 0x70, below WebRTC & Audio)
    // so video decoding NEVER starves UDP packet reception or audio playback!
    queueSema_ = sceKernelCreateSema("XcitedDecQ", 0, 0, 32, nullptr);
    running_.store(true);
    decodeThread_.start("XcitedDecode", [this]() { decodeThreadLoop(); }, 256 * 1024, 0x70, SCE_KERNEL_CPU_MASK_USER_2);

    LOG_INFO("VitaDec", "PS Vita async HW H.264 decoder ready (" + std::to_string(maxWidth_) + "x" +
                            std::to_string(maxHeight_) + ", refBuf=" + std::to_string(frameBufSize_ / 1024u) + " KB)");
    return true;
}

void VitaHardwareDecoder::shutdown() {
    running_.store(false);
    initialized_.store(false);
    if (queueSema_ >= 0) {
        sceKernelSignalSema(queueSema_, 1);
    }
    decodeThread_.join();
    if (queueSema_ >= 0) {
        sceKernelDeleteSema(queueSema_);
        queueSema_ = -1;
    }
    {
        std::lock_guard<std::mutex> lock(queueMutex_);
        queue_.clear();
    }

    if (decoderCtrl_) {
        auto* ctrl = static_cast<SceAvcdecCtrl*>(decoderCtrl_);
        sceAvcdecDeleteDecoder(ctrl);
        delete ctrl;
        decoderCtrl_ = nullptr;
    }
    if (videodecLibInitialized_) {
        sceVideodecTermLibrary(SCE_VIDEODEC_TYPE_HW_AVCDEC);
        videodecLibInitialized_ = false;
    }

    {
        std::lock_guard<std::mutex> lock(swapMutex_);
        for (int i = 0; i < 2; ++i) {
            if (textures_[i]) {
                vita2d_free_texture(textures_[i]);
                textures_[i] = nullptr;
            }
        }
        hasFrame_ = false;
    }

    if (esBufUid_ >= 0) {
        sceKernelFreeMemBlock(esBufUid_);
        esBufUid_ = -1;
        esBufPtr_ = nullptr;
    }
    if (frameBufUid_ >= 0) {
        sceKernelFreeMemBlock(frameBufUid_);
        frameBufUid_ = -1;
        frameBufPtr_ = nullptr;
    }
}

void VitaHardwareDecoder::enqueueAccessUnit(const uint8_t* annexBData, size_t size, bool isKeyframe) {
    if (!initialized_.load() || !annexBData || size == 0) return;
    {
        std::lock_guard<std::mutex> lock(queueMutex_);
        // On a fresh IDR keyframe, flush any stale backlog cleanly.
        // NEVER drop a P-frame from the front of the queue (breaks H.264 ref chain!).
        if (isKeyframe && !queue_.empty()) {
            framesDroppedQueue_.fetch_add(queue_.size());
            queue_.clear();
        } else if (queue_.size() >= 12) {
            // Extreme backlog safeguard: only drop tail non-keyframes until next IDR arrives
            framesDroppedQueue_.fetch_add(1);
            return;
        }
        QueuedAu item;
        item.data.assign(annexBData, annexBData + size);
        item.isKeyframe = isKeyframe;
        queue_.push_back(std::move(item));
    }
    if (queueSema_ >= 0) {
        sceKernelSignalSema(queueSema_, 1);
    }
}

void VitaHardwareDecoder::decodeThreadLoop() {
    while (running_.load()) {
        if (queueSema_ >= 0) {
            SceUInt timeout = 50000; // 50 ms
            sceKernelWaitSema(queueSema_, 1, &timeout);
        } else {
            sceKernelDelayThread(2000);
        }
        if (!running_.load()) break;

        while (running_.load()) {
            QueuedAu item;
            {
                std::lock_guard<std::mutex> lock(queueMutex_);
                if (queue_.empty()) break;
                item = std::move(queue_.front());
                queue_.pop_front();
            }
            decodeAccessUnitNow(item.data.data(), item.data.size());
        }
    }
}

bool VitaHardwareDecoder::decodeAccessUnitNow(const uint8_t* annexBData, size_t size) {
    if (!initialized_ || !decoderCtrl_ || !esBufPtr_ || !annexBData || size == 0) {
        return false;
    }
    if (size + 64 > esBufSize_) {
        LOG_WARN("VitaDec", "Dropping oversized H.264 AU (" + std::to_string(size) + " bytes)");
        return false;
    }

    const auto t0 = std::chrono::steady_clock::now();
    std::memcpy(esBufPtr_, annexBData, size);
    std::memset(esBufPtr_ + size, 0, 64); // 64-byte trailing padding for SceAvcdec

    // Inspect Xbox SPS (log once per resolution/level change) and clamp level_idc > 32 -> 32 for 720p
    static uint32_t lastLoggedW = 0, lastLoggedH = 0, lastLoggedLvl = 0;
    const SpsSummary sps = inspectAndPatchSps(esBufPtr_, size);
    if (sps.valid && (sps.width != lastLoggedW || sps.height != lastLoggedH || sps.levelIdc != lastLoggedLvl)) {
        lastLoggedW = sps.width;
        lastLoggedH = sps.height;
        lastLoggedLvl = sps.levelIdc;
        LOG_INFO("VitaDec", "Xbox H.264 SPS: " + std::to_string(sps.width) + "x" + std::to_string(sps.height) +
                                " profile=" + std::to_string(sps.profileIdc) +
                                " level=" + std::to_string(sps.levelIdc) +
                                " refs=" + std::to_string(sps.maxNumRefFrames) +
                                " auBytes=" + std::to_string(size));
    }

    int backIdx = 0;
    {
        std::lock_guard<std::mutex> lock(swapMutex_);
        backIdx = 1 - frontIndex_;
    }
    vita2d_texture* backTex = textures_[backIdx];
    if (!backTex) return false;

    SceAvcdecAu au{};
    au.es.pBuf = esBufPtr_;
    au.es.size = static_cast<uint32_t>(size);
    au.dts.lower = 0xFFFFFFFFu;
    au.dts.upper = 0xFFFFFFFFu;
    au.pts.lower = 0xFFFFFFFFu;
    au.pts.upper = 0xFFFFFFFFu;

    SceAvcdecPicture pic{};
    pic.size = sizeof(pic);
    pic.frame.pixelType = SCE_AVCDEC_PIXELFORMAT_RGBA8888;
    pic.frame.framePitch = kOutTexW;
    pic.frame.frameWidth = kOutTexW;
    pic.frame.frameHeight = kOutTexH;
    pic.frame.opt.rgba.alpha = 0xFF;
    pic.frame.pPicture[0] = vita2d_texture_get_datap(backTex);

    SceAvcdecPicture* picList[1] = {&pic};
    SceAvcdecArrayPicture arrayPic{};
    arrayPic.numOfElm = 1;
    arrayPic.pPicture = picList;

    auto* ctrl = static_cast<SceAvcdecCtrl*>(decoderCtrl_);
    const int ret = sceAvcdecDecode(ctrl, &au, &arrayPic);
    if (ret < 0) {
        static int errLogCount = 0;
        if (errLogCount < 15) {
            errLogCount++;
            char hexErr[16];
            std::snprintf(hexErr, sizeof(hexErr), "0x%08X", static_cast<unsigned int>(ret));
            LOG_WARN("VitaDec", std::string("sceAvcdecDecode failed ") + hexErr +
                                    " (au=" + std::to_string(size) + "B, out=" + std::to_string(arrayPic.numOfOutput) + ")");
        }
        return false;
    }

    if (arrayPic.numOfOutput > 0) {
        const auto t1 = std::chrono::steady_clock::now();
        lastDecodeMs_.store(std::chrono::duration<double, std::milli>(t1 - t0).count());

        const uint32_t w = (sps.valid && sps.width > 0) ? sps.width : ((pic.frame.horizontalSize > 0) ? pic.frame.horizontalSize : maxWidth_);
        const uint32_t h = (sps.valid && sps.height > 0) ? sps.height : ((pic.frame.verticalSize > 0) ? pic.frame.verticalSize : maxHeight_);
        decodedWidth_.store(w);
        decodedHeight_.store(h);
        const uint64_t count = framesDecoded_.fetch_add(1) + 1;
        if (count == 1) {
            LOG_INFO("VitaDec", "FIRST HARDWARE-DECODED XBOX FRAME RENDERED (" +
                                    std::to_string(w) + "x" + std::to_string(h) +
                                    ", dec=" + std::to_string(lastDecodeMs_.load()) + " ms)!");
        }

        std::lock_guard<std::mutex> lock(swapMutex_);
        frontIndex_ = backIdx;
        hasFrame_ = true;
        return true;
    }
    return false;
}

bool VitaHardwareDecoder::drawLatestFrame(float dstX, float dstY, float dstW, float dstH) {
    std::lock_guard<std::mutex> lock(swapMutex_);
    if (!hasFrame_ || !textures_[frontIndex_]) {
        return false;
    }

    vita2d_texture* tex = textures_[frontIndex_];
    const float sx = dstW / static_cast<float>(kOutTexW);
    const float sy = dstH / static_cast<float>(kOutTexH);

    vita2d_draw_texture_part_scale(
        tex,
        dstX, dstY,
        0.0f, 0.0f,
        static_cast<float>(kOutTexW), static_cast<float>(kOutTexH),
        sx, sy);
    return true;
}

} // namespace xcited::vita
