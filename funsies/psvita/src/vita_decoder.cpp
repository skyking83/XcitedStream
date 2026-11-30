#include "vita_decoder.h"
#include "core/logger.h"

#include <psp2/gxm.h>
#include <psp2/kernel/sysmem.h>
#include <psp2/sysmodule.h>
#include <psp2/videodec.h>
#include <vita2d.h>

#include <algorithm>
#include <chrono>
#include <cstring>

namespace xcited::vita {

namespace {
constexpr uint32_t kMaxEsBufferSize = 1024 * 1024; // 1 MB single Annex-B AU buffer

inline uint32_t alignUp(uint32_t val, uint32_t align) {
    return (val + (align - 1u)) & ~(align - 1u);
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
    initInfo.numOfRefFrames = 4;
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
    decInfo.numOfRefFrames = 4;

    SceAvcdecDecoderInfo outInfo{};
    const int qRet = sceAvcdecQueryDecoderMemSize(SCE_VIDEODEC_TYPE_HW_AVCDEC, &decInfo, &outInfo);
    if (qRet < 0) {
        LOG_ERROR("VitaDec", "sceAvcdecQueryDecoderMemSize failed: " + std::to_string(qRet));
        shutdown();
        return false;
    }

    // Sony's hardware VPU (SceAvcdec) strictly requires PHYCONT non-cached main RAM
    // (1 MB aligned) for reference frameBuf — CDRAM is rejected with 0x80620009!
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
    ctrl->frameBuf.size = outInfo.frameMemSize;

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

    // Create double-buffered RGBA8888 vita2d textures (linear stride = maxWidth_)
    for (int i = 0; i < 2; ++i) {
        textures_[i] = vita2d_create_empty_texture_format(maxWidth_, maxHeight_, SCE_GXM_TEXTURE_FORMAT_U8U8U8U8_ABGR);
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
    decodedWidth_.store(0);
    decodedHeight_.store(0);
    initialized_ = true;

    LOG_INFO("VitaDec", "PS Vita HW H.264 decoder ready (" + std::to_string(maxWidth_) + "x" +
                            std::to_string(maxHeight_) + ", refBuf=" + std::to_string(frameBufSize_ / 1024u) + " KB)");
    return true;
}

void VitaHardwareDecoder::shutdown() {
    initialized_ = false;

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

bool VitaHardwareDecoder::decodeAccessUnit(const uint8_t* annexBData, size_t size) {
    if (!initialized_ || !decoderCtrl_ || !esBufPtr_ || !annexBData || size == 0) {
        return false;
    }
    if (size > esBufSize_) {
        LOG_WARN("VitaDec", "Dropping oversized H.264 AU (" + std::to_string(size) + " bytes)");
        return false;
    }

    const auto t0 = std::chrono::steady_clock::now();
    std::memcpy(esBufPtr_, annexBData, size);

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
    pic.frame.framePitch = vita2d_texture_get_stride(backTex) / 4u;
    pic.frame.frameWidth = maxWidth_;
    pic.frame.frameHeight = maxHeight_;
    pic.frame.pPicture[0] = vita2d_texture_get_datap(backTex);

    SceAvcdecPicture* picList[1] = {&pic};
    SceAvcdecArrayPicture arrayPic{};
    arrayPic.numOfElm = 1;
    arrayPic.pPicture = picList;

    auto* ctrl = static_cast<SceAvcdecCtrl*>(decoderCtrl_);
    const int ret = sceAvcdecDecode(ctrl, &au, &arrayPic);
    if (ret < 0) {
        LOG_DEBUG("VitaDec", "sceAvcdecDecode returned " + std::to_string(ret));
        return false;
    }

    if (arrayPic.numOfOutput > 0) {
        const auto t1 = std::chrono::steady_clock::now();
        lastDecodeMs_.store(std::chrono::duration<double, std::milli>(t1 - t0).count());

        const uint32_t w = (pic.frame.frameWidth > 0 && pic.frame.frameWidth <= maxWidth_) ? pic.frame.frameWidth : maxWidth_;
        const uint32_t h = (pic.frame.frameHeight > 0 && pic.frame.frameHeight <= maxHeight_) ? pic.frame.frameHeight : maxHeight_;
        decodedWidth_.store(w);
        decodedHeight_.store(h);
        framesDecoded_.fetch_add(1);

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
    const uint32_t srcW = std::max<uint32_t>(decodedWidth_.load(), 1u);
    const uint32_t srcH = std::max<uint32_t>(decodedHeight_.load(), 1u);
    const float sx = dstW / static_cast<float>(srcW);
    const float sy = dstH / static_cast<float>(srcH);

    vita2d_draw_texture_part_scale(
        tex,
        dstX, dstY,
        0.0f, 0.0f,
        static_cast<float>(srcW), static_cast<float>(srcH),
        sx, sy);
    return true;
}

} // namespace xcited::vita
