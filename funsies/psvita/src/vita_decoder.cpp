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

    uint8_t rbsp[256];
    size_t rbspLen = 0;
    for (size_t i = 1; i < nalLen && rbspLen < sizeof(rbsp); ++i) {
        if (i >= 2 && nal[i] == 0x03 && nal[i - 1] == 0x00 && nal[i - 2] == 0x00) continue;
        rbsp[rbspLen++] = nal[i];
    }
    if (rbspLen < 4) return s;

    BitReader br{rbsp, rbspLen, 0};
    s.profileIdc = static_cast<uint8_t>(br.readBits(8));
    br.readBits(8); // constraint flags
    s.levelIdc = static_cast<uint8_t>(br.readBits(8));
    br.readUE(); // seq_parameter_set_id

    if (s.profileIdc == 100 || s.profileIdc == 110 || s.profileIdc == 122 ||
        s.profileIdc == 244 || s.profileIdc == 44 || s.profileIdc == 83 ||
        s.profileIdc == 86 || s.profileIdc == 118 || s.profileIdc == 128) {
        const uint32_t chroma = br.readUE();
        if (chroma == 3) br.readBits(1);
        br.readUE();
        br.readUE();
        br.readBits(1);
        if (br.readBits(1)) {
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
    br.readBits(1);
    const uint32_t picW = br.readUE();
    const uint32_t picH = br.readUE();
    const uint32_t frameMbsOnly = br.readBits(1);
    if (!frameMbsOnly) br.readBits(1);
    br.readBits(1);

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

// Fast keyframe-only SPS inspector/level clamp: only scans the header prefix (<=512 bytes)
// and stops immediately at the first VCL slice NAL so we NEVER waste CPU scanning payload bytes!
SpsSummary inspectAndPatchSpsHeader(uint8_t* annexB, size_t size) {
    SpsSummary found{};
    const size_t scanLimit = std::min<size_t>(size, 512);
    size_t i = 0;
    while (i + 4 < scanLimit) {
        size_t scLen = 0;
        if (annexB[i] == 0 && annexB[i + 1] == 0 && annexB[i + 2] == 1) {
            scLen = 3;
        } else if (i + 5 < scanLimit && annexB[i] == 0 && annexB[i + 1] == 0 && annexB[i + 2] == 0 && annexB[i + 3] == 1) {
            scLen = 4;
        }
        if (scLen == 0) {
            ++i;
            continue;
        }
        const size_t nalStart = i + scLen;
        const uint8_t nalType = annexB[nalStart] & 0x1Fu;
        if (nalType >= 1 && nalType <= 5) {
            break; // Reached VCL video slice; SPS/PPS always precede slices
        }
        size_t nalEnd = scanLimit;
        for (size_t j = nalStart; j + 3 < scanLimit; ++j) {
            if (annexB[j] == 0 && annexB[j + 1] == 0 &&
                (annexB[j + 2] == 1 || (j + 4 < scanLimit && annexB[j + 2] == 0 && annexB[j + 3] == 1))) {
                nalEnd = j;
                break;
            }
        }
        if (nalType == 7 && nalStart + 4 <= nalEnd) {
            found = parseSpsNal(annexB + nalStart, nalEnd - nalStart);
            if (found.valid && found.width <= 1280 && found.height <= 720 && annexB[nalStart + 3] > 32) {
                annexB[nalStart + 3] = 32;
            }
            break;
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
    if (initialized_.load()) return true;

    maxWidth_ = alignUp(std::max<uint32_t>(maxWidth, 320u), 16u);
    maxHeight_ = alignUp(std::max<uint32_t>(maxHeight, 240u), 16u);

    const int modRet = sceSysmoduleLoadModule(SCE_SYSMODULE_AVCDEC);
    if (modRet < 0) {
        LOG_ERROR("VitaDec", "sceSysmoduleLoadModule(AVCDEC) failed: " + std::to_string(modRet));
        return false;
    }

    // Xbox Remote Play 720p uses refs=1 (zero B-frames); 2 ref frames halves DPB memory
    // and minimizes Sony SceAvcdec internal pipeline latency while staying 100% safe.
    SceVideodecQueryInitInfoHwAvcdec initInfo{};
    initInfo.size = sizeof(initInfo);
    initInfo.horizontal = maxWidth_;
    initInfo.vertical = maxHeight_;
    initInfo.numOfRefFrames = 2;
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

    frameBufSize_ = alignUp(outInfo.frameMemSize, 1024u * 1024u);
    frameBufUid_ = sceKernelAllocMemBlock("XcitedAvcFrame", SCE_KERNEL_MEMBLOCK_TYPE_USER_MAIN_PHYCONT_NC_RW, frameBufSize_, nullptr);
    if (frameBufUid_ < 0) {
        LOG_ERROR("VitaDec", "Failed to allocate PHYCONT AVC frame buffer (" + std::to_string(frameBufSize_) + " bytes, err=" + std::to_string(frameBufUid_) + ")");
        shutdown();
        return false;
    }
    sceKernelGetMemBlockBase(frameBufUid_, &frameBufPtr_);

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

    // Triple-buffered native 960x544 RGBA8888 textures with 1:1 POINT filtering (4x less GPU texels fetched!)
    for (int i = 0; i < kTexCount; ++i) {
        textures_[i] = vita2d_create_empty_texture_format(kOutTexW, kOutTexH, SCE_GXM_TEXTURE_FORMAT_U8U8U8U8_ABGR);
        if (!textures_[i]) {
            LOG_ERROR("VitaDec", "Failed to create vita2d video texture " + std::to_string(i));
            shutdown();
            return false;
        }
        vita2d_texture_set_filters(textures_[i], SCE_GXM_TEXTURE_FILTER_POINT, SCE_GXM_TEXTURE_FILTER_POINT);
    }

    // Pre-allocate AU ring buffers once so streaming does ZERO malloc/free on the global newlib heap!
    {
        std::lock_guard<std::mutex> lock(queueMutex_);
        for (auto& slot : ring_) {
            slot.data.clear();
            slot.data.reserve(65536);
            slot.isKeyframe = false;
        }
        decodeScratch_.clear();
        decodeScratch_.reserve(65536);
        ringHead_ = 0;
        ringTail_ = 0;
        ringCount_ = 0;
    }

    hasFrame_.store(false, std::memory_order_release);
    frontIndex_.store(0, std::memory_order_release);
    gpuInFlightIndex_.store(-1, std::memory_order_release);
    queueDepth_.store(0, std::memory_order_relaxed);
    framesDecoded_.store(0, std::memory_order_relaxed);
    framesPublished_.store(0, std::memory_order_relaxed);
    framesDroppedQueue_.store(0, std::memory_order_relaxed);
    lastDecodeMs_.store(0.0, std::memory_order_relaxed);
    avgDecodeMs_.store(0.0, std::memory_order_relaxed);
    maxDecodeMs_.store(0.0, std::memory_order_relaxed);
    decodedWidth_.store(0, std::memory_order_relaxed);
    decodedHeight_.store(0, std::memory_order_relaxed);
    initialized_.store(true, std::memory_order_release);

    // Pin hardware H.264 decode worker to Core 2 at high priority (0x62, right alongside Audio 0x60)
    queueSema_ = sceKernelCreateSema("XcitedDecQ", 0, 0, 32, nullptr);
    running_.store(true, std::memory_order_release);
    decodeThread_.start("XcitedDecode", [this]() { decodeThreadLoop(); }, 256 * 1024, 0x62, SCE_KERNEL_CPU_MASK_USER_2);

    LOG_INFO("VitaDec", "PS Vita triple-buffered HW H.264 decoder ready (" + std::to_string(maxWidth_) + "x" +
                            std::to_string(maxHeight_) + ", refs=2, refBuf=" + std::to_string(frameBufSize_ / 1024u) + " KB)");
    return true;
}

void VitaHardwareDecoder::shutdown() {
    running_.store(false, std::memory_order_release);
    initialized_.store(false, std::memory_order_release);
    hasFrame_.store(false, std::memory_order_release);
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
        ringHead_ = 0;
        ringTail_ = 0;
        ringCount_ = 0;
        for (auto& slot : ring_) slot.data.clear();
        decodeScratch_.clear();
    }
    queueDepth_.store(0, std::memory_order_relaxed);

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

    for (int i = 0; i < kTexCount; ++i) {
        if (textures_[i]) {
            vita2d_free_texture(textures_[i]);
            textures_[i] = nullptr;
        }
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
    if (!initialized_.load(std::memory_order_acquire) || !annexBData || size == 0) return;

    bool triggerIdr = false;
    {
        std::lock_guard<std::mutex> lock(queueMutex_);
        if (isKeyframe && ringCount_ > 0) {
            // Fresh IDR keyframe immediately snaps decode backlog back to 0 frames!
            framesDroppedQueue_.fetch_add(ringCount_, std::memory_order_relaxed);
            ringHead_ = 0;
            ringTail_ = 0;
            ringCount_ = 0;
        } else if (ringCount_ >= kRingCapacity) {
            // Backlog full: drop incoming P-frame and request fresh IDR to snap back to live!
            framesDroppedQueue_.fetch_add(1, std::memory_order_relaxed);
            triggerIdr = true;
        } else {
            if (ringCount_ >= 4) {
                triggerIdr = true;
            }
            QueuedAu& slot = ring_[ringTail_];
            slot.data.resize(size);
            std::memcpy(slot.data.data(), annexBData, size);
            slot.isKeyframe = isKeyframe;
            ringTail_ = (ringTail_ + 1) % kRingCapacity;
            ringCount_++;
            queueDepth_.store(static_cast<uint32_t>(ringCount_), std::memory_order_relaxed);
        }
    }

    if (triggerIdr && onBacklogKeyframe_) {
        onBacklogKeyframe_();
    }
    if (queueSema_ >= 0) {
        sceKernelSignalSema(queueSema_, 1);
    }
}

void VitaHardwareDecoder::decodeThreadLoop() {
    while (running_.load(std::memory_order_acquire)) {
        if (queueSema_ >= 0) {
            SceUInt timeout = 50000; // 50 ms
            sceKernelWaitSema(queueSema_, 1, &timeout);
        } else {
            sceKernelDelayThread(1000);
        }
        if (!running_.load(std::memory_order_acquire)) break;

        while (running_.load(std::memory_order_acquire)) {
            bool isKf = false;
            size_t remainingAfter = 0;
            {
                std::lock_guard<std::mutex> lock(queueMutex_);
                if (ringCount_ == 0) break;
                QueuedAu& head = ring_[ringHead_];
                decodeScratch_.swap(head.data); // O(1) zero-copy swap!
                isKf = head.isKeyframe;
                ringHead_ = (ringHead_ + 1) % kRingCapacity;
                ringCount_--;
                remainingAfter = ringCount_;
                queueDepth_.store(static_cast<uint32_t>(ringCount_), std::memory_order_relaxed);
            }
            // Catch-up burst drain: keep H.264 ref chain 100% intact, and only swap frontIndex_
            // when decoding the newest queued frame so display always shows the freshest frame!
            const bool publishNow = (remainingAfter == 0);
            decodeAccessUnitNow(decodeScratch_.data(), decodeScratch_.size(), isKf, publishNow);
        }
    }
}

bool VitaHardwareDecoder::decodeAccessUnitNow(const uint8_t* annexBData, size_t size, bool isKeyframe, bool publishToDisplay) {
    if (!initialized_.load(std::memory_order_relaxed) || !decoderCtrl_ || !esBufPtr_ || !annexBData || size == 0) {
        return false;
    }
    if (size + 64 > esBufSize_) {
        LOG_WARN("VitaDec", "Dropping oversized H.264 AU (" + std::to_string(size) + " bytes)");
        return false;
    }

    const auto t0 = std::chrono::steady_clock::now();
    std::memcpy(esBufPtr_, annexBData, size);
    std::memset(esBufPtr_ + size, 0, 64);

    // Only scan/clamp SPS on keyframes (saves ~1-2 ms CPU on every P-frame!)
    SpsSummary sps{};
    if (isKeyframe) {
        static uint32_t lastLoggedW = 0, lastLoggedH = 0, lastLoggedLvl = 0;
        sps = inspectAndPatchSpsHeader(esBufPtr_, size);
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
    }

    // Pick a triple-buffer texture slot that is NEITHER frontIndex_ NOR currently in-flight on SGX543 GPU!
    const int front = frontIndex_.load(std::memory_order_acquire);
    const int gpuBusy = gpuInFlightIndex_.load(std::memory_order_acquire);
    int backIdx = 0;
    for (int i = 0; i < kTexCount; ++i) {
        if (i != front && i != gpuBusy) {
            backIdx = i;
            break;
        }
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
        const double decMs = std::chrono::duration<double, std::milli>(t1 - t0).count();
        lastDecodeMs_.store(decMs, std::memory_order_relaxed);
        const double prevAvg = avgDecodeMs_.load(std::memory_order_relaxed);
        avgDecodeMs_.store((prevAvg > 0.0) ? (prevAvg * 0.85 + decMs * 0.15) : decMs, std::memory_order_relaxed);
        if (decMs > maxDecodeMs_.load(std::memory_order_relaxed)) {
            maxDecodeMs_.store(decMs, std::memory_order_relaxed);
        }

        if (sps.valid && sps.width > 0 && sps.height > 0) {
            decodedWidth_.store(sps.width, std::memory_order_relaxed);
            decodedHeight_.store(sps.height, std::memory_order_relaxed);
        } else if (decodedWidth_.load(std::memory_order_relaxed) == 0 && pic.frame.horizontalSize > 0) {
            decodedWidth_.store(pic.frame.horizontalSize, std::memory_order_relaxed);
            decodedHeight_.store(pic.frame.verticalSize, std::memory_order_relaxed);
        }

        const uint64_t count = framesDecoded_.fetch_add(1, std::memory_order_relaxed) + 1;
        if (count == 1) {
            LOG_INFO("VitaDec", "FIRST HARDWARE-DECODED XBOX FRAME RENDERED (" +
                                    std::to_string(decodedWidth_.load()) + "x" +
                                    std::to_string(decodedHeight_.load()) +
                                    ", dec=" + std::to_string(decMs) + " ms)!");
        }

        if (publishToDisplay || !hasFrame_.load(std::memory_order_relaxed)) {
            frontIndex_.store(backIdx, std::memory_order_release);
            hasFrame_.store(true, std::memory_order_release);
            framesPublished_.fetch_add(1, std::memory_order_relaxed);
        }
        return true;
    }
    return false;
}

bool VitaHardwareDecoder::drawLatestFrame(float dstX, float dstY, float dstW, float dstH) {
    if (!hasFrame_.load(std::memory_order_acquire)) {
        return false;
    }

    const int idx = frontIndex_.load(std::memory_order_acquire);
    vita2d_texture* tex = textures_[idx];
    if (!tex) return false;

    // Mark this slot as in-flight on the SGX543 GPU so VPU won't touch it until next VBlank
    gpuInFlightIndex_.store(idx, std::memory_order_release);

    if (dstX == 0.0f && dstY == 0.0f && dstW == static_cast<float>(kOutTexW) && dstH == static_cast<float>(kOutTexH)) {
        vita2d_draw_texture(tex, 0.0f, 0.0f);
    } else {
        const float sx = dstW / static_cast<float>(kOutTexW);
        const float sy = dstH / static_cast<float>(kOutTexH);
        vita2d_draw_texture_scale(tex, dstX, dstY, sx, sy);
    }
    return true;
}

} // namespace xcited::vita
