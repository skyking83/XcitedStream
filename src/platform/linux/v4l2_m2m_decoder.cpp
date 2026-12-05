#include "platform/linux/v4l2_m2m_decoder.h"
#include "core/logger.h"

#ifdef __linux__

#include <errno.h>
#include <fcntl.h>
#include <linux/videodev2.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <string>
#include <vector>

namespace xcited {

namespace {

int xioctl(int fd, unsigned long request, void* arg) {
    int rc = 0;
    do {
        rc = ::ioctl(fd, request, arg);
    } while (rc == -1 && errno == EINTR);
    return rc;
}

std::string errnoString(int err) {
    return std::string(std::strerror(err)) + " (" + std::to_string(err) + ")";
}

bool deviceSupportsFmt(int fd, uint32_t bufType, uint32_t targetFourcc) {
    for (uint32_t i = 0; i < 64; ++i) {
        v4l2_fmtdesc desc{};
        desc.index = i;
        desc.type = bufType;
        if (xioctl(fd, VIDIOC_ENUM_FMT, &desc) != 0) {
            break;
        }
        if (desc.pixelformat == targetFourcc) {
            return true;
        }
    }
    return false;
}

void copyPlaneRows(uint8_t* dst,
                   uint32_t dstStride,
                   const uint8_t* src,
                   uint32_t srcStride,
                   uint32_t rowBytes,
                   uint32_t rows) {
    if (!dst || !src || rowBytes == 0 || rows == 0) {
        return;
    }
    // Single bulk SIMD memcpy when capture buffer stride matches tightly-packed plane width
    if (srcStride == dstStride && dstStride == rowBytes) {
        std::memcpy(dst, src, static_cast<size_t>(rowBytes) * rows);
        return;
    }
    for (uint32_t y = 0; y < rows; ++y) {
        std::memcpy(dst + static_cast<size_t>(y) * dstStride,
                    src + static_cast<size_t>(y) * srcStride,
                    rowBytes);
    }
}

} // namespace

V4l2M2mH264Decoder::V4l2M2mH264Decoder() = default;

V4l2M2mH264Decoder::~V4l2M2mH264Decoder() {
    shutdown();
}

bool V4l2M2mH264Decoder::probeAndOpenDevice() {
    std::vector<std::string> candidates;
    candidates.push_back("/dev/video-dec0");
    for (int i = 0; i < 64; ++i) {
        candidates.push_back("/dev/video" + std::to_string(i));
    }

    for (const auto& path : candidates) {
        int fd = ::open(path.c_str(), O_RDWR | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0) {
            continue;
        }

        v4l2_capability cap{};
        if (xioctl(fd, VIDIOC_QUERYCAP, &cap) != 0) {
            ::close(fd);
            continue;
        }

        const uint32_t caps = (cap.capabilities & V4L2_CAP_DEVICE_CAPS)
                                  ? cap.device_caps
                                  : cap.capabilities;
        const bool isM2mMplane = ((caps & V4L2_CAP_VIDEO_M2M_MPLANE) != 0) &&
                                 ((caps & V4L2_CAP_STREAMING) != 0);
        if (!isM2mMplane) {
            ::close(fd);
            continue;
        }

        if (!deviceSupportsFmt(fd, V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE, V4L2_PIX_FMT_H264)) {
            ::close(fd);
            continue;
        }

        const bool hasNv12 = deviceSupportsFmt(fd, V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE, V4L2_PIX_FMT_NV12);
        const bool hasNv12m = deviceSupportsFmt(fd, V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE, V4L2_PIX_FMT_NV12M);
        if (!hasNv12 && !hasNv12m) {
            ::close(fd);
            continue;
        }

        fd_ = fd;
        devicePath_ = path;
        driverName_ = reinterpret_cast<const char*>(cap.driver);
        cardName_ = reinterpret_cast<const char*>(cap.card);
        capturePixFmt_ = hasNv12 ? V4L2_PIX_FMT_NV12 : V4L2_PIX_FMT_NV12M;
        return true;
    }

    lastError_ = "No V4L2 M2M H.264 hardware decoder device found.";
    return false;
}

bool V4l2M2mH264Decoder::setupOutputQueue(uint32_t width, uint32_t height) {
    v4l2_format fmt{};
    fmt.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
    fmt.fmt.pix_mp.width = std::max(width, 320u);
    fmt.fmt.pix_mp.height = std::max(height, 240u);
    fmt.fmt.pix_mp.pixelformat = V4L2_PIX_FMT_H264;
    fmt.fmt.pix_mp.field = V4L2_FIELD_NONE;
    fmt.fmt.pix_mp.num_planes = 1;
    fmt.fmt.pix_mp.plane_fmt[0].sizeimage = 4u * 1024u * 1024u; // 4 MB max AU (plenty for 1440p/4K IDR)

    if (xioctl(fd_, VIDIOC_S_FMT, &fmt) != 0) {
        lastError_ = "VIDIOC_S_FMT(OUTPUT_MPLANE H264) failed: " + errnoString(errno);
        return false;
    }

    v4l2_requestbuffers req{};
    req.count = 6;
    req.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
    req.memory = V4L2_MEMORY_MMAP;
    if (xioctl(fd_, VIDIOC_REQBUFS, &req) != 0 || req.count == 0) {
        lastError_ = "VIDIOC_REQBUFS(OUTPUT_MPLANE) failed: " + errnoString(errno);
        return false;
    }

    outputBufs_.resize(req.count);
    for (uint32_t i = 0; i < req.count; ++i) {
        v4l2_buffer buf{};
        v4l2_plane planes[MappedBuffer::kMaxPlanes]{};
        buf.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
        buf.memory = V4L2_MEMORY_MMAP;
        buf.index = i;
        buf.length = 1;
        buf.m.planes = planes;

        if (xioctl(fd_, VIDIOC_QUERYBUF, &buf) != 0) {
            lastError_ = "VIDIOC_QUERYBUF(OUTPUT) failed: " + errnoString(errno);
            return false;
        }

        void* ptr = ::mmap(nullptr, planes[0].length, PROT_READ | PROT_WRITE, MAP_SHARED,
                           fd_, static_cast<off_t>(planes[0].m.mem_offset));
        if (ptr == MAP_FAILED) {
            lastError_ = "mmap(OUTPUT) failed: " + errnoString(errno);
            return false;
        }
        outputBufs_[i].ptr[0] = ptr;
        outputBufs_[i].length[0] = planes[0].length;
        outputBufs_[i].numPlanes = 1;
        outputBufs_[i].queued = false;
    }

    uint32_t type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
    if (xioctl(fd_, VIDIOC_STREAMON, &type) != 0) {
        lastError_ = "VIDIOC_STREAMON(OUTPUT_MPLANE) failed: " + errnoString(errno);
        return false;
    }
    outputStreaming_ = true;
    return true;
}

bool V4l2M2mH264Decoder::setupCaptureQueue() {
    teardownCaptureQueue();

    v4l2_format fmt{};
    fmt.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    if (xioctl(fd_, VIDIOC_G_FMT, &fmt) != 0) {
        lastError_ = "VIDIOC_G_FMT(CAPTURE_MPLANE) failed: " + errnoString(errno);
        return false;
    }

    if (fmt.fmt.pix_mp.pixelformat != V4L2_PIX_FMT_NV12 &&
        fmt.fmt.pix_mp.pixelformat != V4L2_PIX_FMT_NV12M) {
        fmt.fmt.pix_mp.pixelformat = capturePixFmt_;
        if (xioctl(fd_, VIDIOC_S_FMT, &fmt) != 0) {
            lastError_ = "VIDIOC_S_FMT(CAPTURE_MPLANE NV12) failed: " + errnoString(errno);
            return false;
        }
        if (xioctl(fd_, VIDIOC_G_FMT, &fmt) != 0) {
            lastError_ = "VIDIOC_G_FMT(CAPTURE_MPLANE verify) failed: " + errnoString(errno);
            return false;
        }
    }

    capturePixFmt_ = fmt.fmt.pix_mp.pixelformat;
    captureNumPlanes_ = std::clamp<uint32_t>(fmt.fmt.pix_mp.num_planes, 1u, static_cast<uint32_t>(MappedBuffer::kMaxPlanes));
    captureFmtW_ = fmt.fmt.pix_mp.width;
    captureFmtH_ = fmt.fmt.pix_mp.height;
    captureStride0_ = fmt.fmt.pix_mp.plane_fmt[0].bytesperline;
    if (captureStride0_ == 0) {
        captureStride0_ = captureFmtW_;
    }
    captureStride1_ = (captureNumPlanes_ >= 2 && fmt.fmt.pix_mp.plane_fmt[1].bytesperline > 0)
                          ? fmt.fmt.pix_mp.plane_fmt[1].bytesperline
                          : captureStride0_;

    visibleX_ = 0;
    visibleY_ = 0;
    visibleW_ = captureFmtW_;
    visibleH_ = captureFmtH_;

    v4l2_selection sel{};
    sel.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    sel.target = V4L2_SEL_TGT_COMPOSE;
    if (xioctl(fd_, VIDIOC_G_SELECTION, &sel) == 0 && sel.r.width > 0 && sel.r.height > 0) {
        visibleX_ = static_cast<uint32_t>(std::max(0, sel.r.left));
        visibleY_ = static_cast<uint32_t>(std::max(0, sel.r.top));
        visibleW_ = std::min(sel.r.width, captureFmtW_);
        visibleH_ = std::min(sel.r.height, captureFmtH_);
    }

    uint32_t minCaptureBufs = 8;
    v4l2_control ctrl{};
    ctrl.id = V4L2_CID_MIN_BUFFERS_FOR_CAPTURE;
    if (xioctl(fd_, VIDIOC_G_CTRL, &ctrl) == 0 && ctrl.value > 0) {
        minCaptureBufs = static_cast<uint32_t>(ctrl.value);
    }
    const uint32_t desiredCount = std::clamp(minCaptureBufs + 4u, 8u, 32u);

    v4l2_requestbuffers req{};
    req.count = desiredCount;
    req.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    req.memory = V4L2_MEMORY_MMAP;
    if (xioctl(fd_, VIDIOC_REQBUFS, &req) != 0 || req.count == 0) {
        lastError_ = "VIDIOC_REQBUFS(CAPTURE_MPLANE) failed: " + errnoString(errno);
        return false;
    }

    captureBufs_.resize(req.count);
    for (uint32_t i = 0; i < req.count; ++i) {
        v4l2_buffer buf{};
        v4l2_plane planes[MappedBuffer::kMaxPlanes]{};
        buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
        buf.memory = V4L2_MEMORY_MMAP;
        buf.index = i;
        buf.length = captureNumPlanes_;
        buf.m.planes = planes;

        if (xioctl(fd_, VIDIOC_QUERYBUF, &buf) != 0) {
            lastError_ = "VIDIOC_QUERYBUF(CAPTURE) failed: " + errnoString(errno);
            teardownCaptureQueue();
            return false;
        }

        captureBufs_[i].numPlanes = captureNumPlanes_;
        for (uint32_t p = 0; p < captureNumPlanes_; ++p) {
            void* ptr = ::mmap(nullptr, planes[p].length, PROT_READ | PROT_WRITE, MAP_SHARED,
                               fd_, static_cast<off_t>(planes[p].m.mem_offset));
            if (ptr == MAP_FAILED) {
                lastError_ = "mmap(CAPTURE) failed: " + errnoString(errno);
                teardownCaptureQueue();
                return false;
            }
            captureBufs_[i].ptr[p] = ptr;
            captureBufs_[i].length[p] = planes[p].length;
        }
        captureBufs_[i].queued = false;

        if (!queueCaptureBuffer(i)) {
            teardownCaptureQueue();
            return false;
        }
    }

    uint32_t type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    if (xioctl(fd_, VIDIOC_STREAMON, &type) != 0) {
        lastError_ = "VIDIOC_STREAMON(CAPTURE_MPLANE) failed: " + errnoString(errno);
        teardownCaptureQueue();
        return false;
    }

    captureStreaming_ = true;
    captureConfigured_ = true;
    LOG_INFO("V4l2M2mDecoder",
             "Configured " + driverName_ + " CAPTURE queue: " +
             std::to_string(visibleW_) + "x" + std::to_string(visibleH_) +
             " (coded " + std::to_string(captureFmtW_) + "x" + std::to_string(captureFmtH_) +
             ", stride=" + std::to_string(captureStride0_) +
             ", planes=" + std::to_string(captureNumPlanes_) +
             ", bufs=" + std::to_string(captureBufs_.size()) + ")");
    return true;
}

void V4l2M2mH264Decoder::teardownCaptureQueue() {
    if (fd_ >= 0 && captureStreaming_) {
        uint32_t type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
        xioctl(fd_, VIDIOC_STREAMOFF, &type);
        captureStreaming_ = false;
    }
    for (auto& b : captureBufs_) {
        for (uint32_t p = 0; p < b.numPlanes && p < MappedBuffer::kMaxPlanes; ++p) {
            if (b.ptr[p] && b.ptr[p] != MAP_FAILED && b.length[p] > 0) {
                ::munmap(b.ptr[p], b.length[p]);
            }
            b.ptr[p] = nullptr;
            b.length[p] = 0;
        }
        b.queued = false;
    }
    captureBufs_.clear();
    captureConfigured_ = false;

    if (fd_ >= 0) {
        v4l2_requestbuffers req{};
        req.count = 0;
        req.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
        req.memory = V4L2_MEMORY_MMAP;
        xioctl(fd_, VIDIOC_REQBUFS, &req);
    }
}

void V4l2M2mH264Decoder::teardownOutputQueue() {
    if (fd_ >= 0 && outputStreaming_) {
        uint32_t type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
        xioctl(fd_, VIDIOC_STREAMOFF, &type);
        outputStreaming_ = false;
    }
    for (auto& b : outputBufs_) {
        if (b.ptr[0] && b.ptr[0] != MAP_FAILED && b.length[0] > 0) {
            ::munmap(b.ptr[0], b.length[0]);
        }
        b.ptr[0] = nullptr;
        b.length[0] = 0;
        b.queued = false;
    }
    outputBufs_.clear();

    if (fd_ >= 0) {
        v4l2_requestbuffers req{};
        req.count = 0;
        req.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
        req.memory = V4L2_MEMORY_MMAP;
        xioctl(fd_, VIDIOC_REQBUFS, &req);
    }
}

bool V4l2M2mH264Decoder::init(uint32_t initialWidth, uint32_t initialHeight) {
    shutdown();

    if (!probeAndOpenDevice()) {
        return false;
    }

    // Subscribe to dynamic source-change & EOS events before streaming
    v4l2_event_subscription sub{};
    sub.type = V4L2_EVENT_SOURCE_CHANGE;
    if (xioctl(fd_, VIDIOC_SUBSCRIBE_EVENT, &sub) != 0) {
        lastError_ = "VIDIOC_SUBSCRIBE_EVENT(SOURCE_CHANGE) failed: " + errnoString(errno);
        shutdown();
        return false;
    }
    v4l2_event_subscription subEos{};
    subEos.type = V4L2_EVENT_EOS;
    xioctl(fd_, VIDIOC_SUBSCRIBE_EVENT, &subEos);

    if (!setupOutputQueue(initialWidth, initialHeight)) {
        shutdown();
        return false;
    }

    LOG_INFO("V4l2M2mDecoder",
             "Initialized direct V4L2 M2M H.264 decoder: " + description());
    return true;
}

void V4l2M2mH264Decoder::drainOutputCompletions() {
    while (outputStreaming_) {
        v4l2_buffer buf{};
        v4l2_plane planes[MappedBuffer::kMaxPlanes]{};
        buf.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
        buf.memory = V4L2_MEMORY_MMAP;
        buf.length = 1;
        buf.m.planes = planes;

        if (xioctl(fd_, VIDIOC_DQBUF, &buf) == 0) {
            if (buf.index < outputBufs_.size()) {
                outputBufs_[buf.index].queued = false;
            }
        } else {
            break;
        }
    }
}

bool V4l2M2mH264Decoder::queueCaptureBuffer(uint32_t index) {
    if (index >= captureBufs_.size()) {
        return false;
    }
    v4l2_buffer buf{};
    v4l2_plane planes[MappedBuffer::kMaxPlanes]{};
    buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    buf.memory = V4L2_MEMORY_MMAP;
    buf.index = index;
    buf.length = captureNumPlanes_;
    buf.m.planes = planes;

    if (xioctl(fd_, VIDIOC_QBUF, &buf) != 0) {
        lastError_ = "VIDIOC_QBUF(CAPTURE) failed: " + errnoString(errno);
        return false;
    }
    captureBufs_[index].queued = true;
    return true;
}

bool V4l2M2mH264Decoder::handleEvents() {
    bool reconfigured = false;
    while (true) {
        v4l2_event ev{};
        if (xioctl(fd_, VIDIOC_DQEVENT, &ev) != 0) {
            break;
        }
        if (ev.type == V4L2_EVENT_SOURCE_CHANGE &&
            (ev.u.src_change.changes & V4L2_EVENT_SRC_CH_RESOLUTION) != 0) {
            LOG_INFO("V4l2M2mDecoder", "Received V4L2_EVENT_SOURCE_CHANGE — configuring CAPTURE queue...");
            if (setupCaptureQueue()) {
                reconfigured = true;
            } else {
                LOG_WARN("V4l2M2mDecoder", "setupCaptureQueue failed: " + lastError_);
            }
        }
    }
    return reconfigured;
}

bool V4l2M2mH264Decoder::copyCaptureBufferToFrame(uint32_t index,
                                                  uint32_t bytesUsed0,
                                                  uint32_t bytesUsed1,
                                                  uint64_t ts100ns,
                                                  double decodeMs,
                                                  LinuxDecodedFrame& outFrame) {
    if (index >= captureBufs_.size() || bytesUsed0 == 0 || visibleW_ == 0 || visibleH_ == 0) {
        return false;
    }

    const auto& buf = captureBufs_[index];
    const uint8_t* plane0 = static_cast<const uint8_t*>(buf.ptr[0]);
    if (!plane0) {
        return false;
    }

    const uint32_t w = visibleW_;
    const uint32_t h = visibleH_;
    const uint32_t uvW = (w + 1u) / 2u;
    const uint32_t uvH = (h + 1u) / 2u;

    const uint8_t* ySrc = plane0 + static_cast<size_t>(visibleY_) * captureStride0_ + visibleX_;
    const uint8_t* uvSrc = nullptr;
    uint32_t uvSrcStride = captureStride0_;

    if (captureNumPlanes_ >= 2 && buf.ptr[1] && bytesUsed1 > 0) {
        uvSrcStride = captureStride1_;
        uvSrc = static_cast<const uint8_t*>(buf.ptr[1]) +
                static_cast<size_t>(visibleY_ / 2u) * uvSrcStride + (visibleX_ & ~1u);
    } else {
        // Single-plane contiguous NV12: UV plane starts right after coded height * stride0
        const size_t uvBaseOffset = static_cast<size_t>(captureStride0_) * captureFmtH_;
        const size_t uvNeeded = uvBaseOffset + static_cast<size_t>(visibleY_ / 2u + uvH) * captureStride0_;
        if (uvNeeded > buf.length[0]) {
            return false;
        }
        uvSrc = plane0 + uvBaseOffset +
                static_cast<size_t>(visibleY_ / 2u) * captureStride0_ + (visibleX_ & ~1u);
    }

    outFrame.width = w;
    outFrame.height = h;
    outFrame.isNv12 = true;
    outFrame.yStride = w;
    outFrame.uvStride = uvW * 2u;
    outFrame.timestamp100ns = ts100ns;
    outFrame.decodeTimeMs = decodeMs;
    outFrame.hardwareDecoded = true;

    outFrame.yPlane.resize(static_cast<size_t>(outFrame.yStride) * h);
    outFrame.uvPlane.resize(static_cast<size_t>(outFrame.uvStride) * uvH);
    outFrame.uPlane.clear();
    outFrame.vPlane.clear();

    copyPlaneRows(outFrame.yPlane.data(), outFrame.yStride, ySrc, captureStride0_, w, h);
    copyPlaneRows(outFrame.uvPlane.data(), outFrame.uvStride, uvSrc, uvSrcStride, uvW * 2u, uvH);
    return true;
}

bool V4l2M2mH264Decoder::decode(const uint8_t* annexB, size_t size, uint64_t ts100ns, LinuxDecodedFrame& outFrame) {
    lastError_.clear();
    if (fd_ < 0 || !outputStreaming_ || !annexB || size == 0) {
        return false;
    }

    const auto startTp = std::chrono::steady_clock::now();

    drainOutputCompletions();

    // Find a free OUTPUT buffer
    int freeIdx = -1;
    for (size_t i = 0; i < outputBufs_.size(); ++i) {
        if (!outputBufs_[i].queued) {
            freeIdx = static_cast<int>(i);
            break;
        }
    }
    if (freeIdx < 0) {
        pollfd pfd{};
        pfd.fd = fd_;
        pfd.events = POLLOUT | POLLPRI;
        if (::poll(&pfd, 1, 25) > 0) {
            if (pfd.revents & POLLPRI) {
                handleEvents();
            }
            drainOutputCompletions();
            for (size_t i = 0; i < outputBufs_.size(); ++i) {
                if (!outputBufs_[i].queued) {
                    freeIdx = static_cast<int>(i);
                    break;
                }
            }
        }
    }
    if (freeIdx < 0) {
        lastError_ = "No free V4L2 OUTPUT buffers available.";
        return false;
    }

    auto& outBuf = outputBufs_[static_cast<size_t>(freeIdx)];
    if (size > outBuf.length[0]) {
        lastError_ = "H.264 access unit (" + std::to_string(size) +
                     " bytes) exceeds V4L2 OUTPUT buffer (" + std::to_string(outBuf.length[0]) + " bytes).";
        return false;
    }
    std::memcpy(outBuf.ptr[0], annexB, size);

    v4l2_buffer qbuf{};
    v4l2_plane qplanes[MappedBuffer::kMaxPlanes]{};
    qbuf.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
    qbuf.memory = V4L2_MEMORY_MMAP;
    qbuf.index = static_cast<uint32_t>(freeIdx);
    qbuf.length = 1;
    qbuf.m.planes = qplanes;
    qplanes[0].bytesused = static_cast<uint32_t>(size);
    qplanes[0].length = static_cast<uint32_t>(outBuf.length[0]);
    const uint64_t tsUsec = ts100ns / 10ull;
    qbuf.timestamp.tv_sec = static_cast<time_t>(tsUsec / 1000000ull);
    qbuf.timestamp.tv_usec = static_cast<suseconds_t>(tsUsec % 1000000ull);

    if (xioctl(fd_, VIDIOC_QBUF, &qbuf) != 0) {
        lastError_ = "VIDIOC_QBUF(OUTPUT_MPLANE) failed: " + errnoString(errno);
        return false;
    }
    outBuf.queued = true;

    // Wait briefly for SOURCE_CHANGE (on first keyframe) and/or decoded CAPTURE frame
    const int maxWaitMs = captureConfigured_ ? 12 : 80;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(maxWaitMs);
    bool gotFrame = false;

    while (true) {
        // First try non-blocking dequeue of any ready capture frames (keep newest for lowest latency)
        if (captureStreaming_) {
            while (true) {
                v4l2_buffer cbuf{};
                v4l2_plane cplanes[MappedBuffer::kMaxPlanes]{};
                cbuf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
                cbuf.memory = V4L2_MEMORY_MMAP;
                cbuf.length = captureNumPlanes_;
                cbuf.m.planes = cplanes;

                if (xioctl(fd_, VIDIOC_DQBUF, &cbuf) == 0) {
                    const uint32_t idx = cbuf.index;
                    if (idx < captureBufs_.size()) {
                        captureBufs_[idx].queued = false;
                        const bool isLast = (cbuf.flags & V4L2_BUF_FLAG_LAST) != 0;
                        const bool isErr = (cbuf.flags & V4L2_BUF_FLAG_ERROR) != 0;
                        const uint32_t bytes0 = cplanes[0].bytesused;
                        const uint32_t bytes1 = (captureNumPlanes_ >= 2) ? cplanes[1].bytesused : 0u;

                        if (!isErr && bytes0 > 0) {
                            const auto endTp = std::chrono::steady_clock::now();
                            const double decMs = std::chrono::duration<double, std::milli>(endTp - startTp).count();
                            const uint64_t outTs100ns =
                                (static_cast<uint64_t>(cbuf.timestamp.tv_sec) * 1000000ull +
                                 static_cast<uint64_t>(cbuf.timestamp.tv_usec)) * 10ull;
                            if (copyCaptureBufferToFrame(idx, bytes0, bytes1,
                                                         outTs100ns > 0 ? outTs100ns : ts100ns,
                                                         decMs, outFrame)) {
                                gotFrame = true;
                            }
                        }
                        if (isLast) {
                            handleEvents();
                            break;
                        } else {
                            queueCaptureBuffer(idx);
                        }
                    }
                } else {
                    break;
                }
            }
        }

        if (gotFrame) {
            break;
        }

        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline) {
            break;
        }
        const int remMs = static_cast<int>(
            std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count());
        pollfd pfd{};
        pfd.fd = fd_;
        pfd.events = POLLPRI | (captureStreaming_ ? POLLIN : 0);
        const int prc = ::poll(&pfd, 1, std::max(1, remMs));
        if (prc <= 0) {
            break;
        }
        if (pfd.revents & POLLPRI) {
            handleEvents();
        }
        if ((pfd.revents & POLLERR) != 0 && !captureStreaming_) {
            // Re-check events on POLLERR before capture is up
            handleEvents();
        }
    }

    drainOutputCompletions();
    return gotFrame;
}

void V4l2M2mH264Decoder::flush() {
    if (fd_ < 0) {
        return;
    }
    if (outputStreaming_) {
        uint32_t type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
        xioctl(fd_, VIDIOC_STREAMOFF, &type);
        for (auto& b : outputBufs_) b.queued = false;
        if (xioctl(fd_, VIDIOC_STREAMON, &type) != 0) {
            outputStreaming_ = false;
        }
    }
    if (captureStreaming_) {
        uint32_t type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
        xioctl(fd_, VIDIOC_STREAMOFF, &type);
        for (uint32_t i = 0; i < captureBufs_.size(); ++i) {
            captureBufs_[i].queued = false;
            queueCaptureBuffer(i);
        }
        if (xioctl(fd_, VIDIOC_STREAMON, &type) != 0) {
            captureStreaming_ = false;
        }
    }
}

void V4l2M2mH264Decoder::shutdown() {
    teardownCaptureQueue();
    teardownOutputQueue();
    if (fd_ >= 0) {
        ::close(fd_);
        fd_ = -1;
    }
    devicePath_.clear();
    driverName_.clear();
    cardName_.clear();
    captureFmtW_ = captureFmtH_ = 0;
    visibleX_ = visibleY_ = visibleW_ = visibleH_ = 0;
}

std::string V4l2M2mH264Decoder::description() const {
    if (fd_ < 0) {
        return "V4L2 M2M (closed)";
    }
    return "Direct V4L2 M2M (" + (driverName_.empty() ? "v4l2" : driverName_) +
           " " + devicePath_ + ")";
}

} // namespace xcited

#else

namespace xcited {
V4l2M2mH264Decoder::V4l2M2mH264Decoder() = default;
V4l2M2mH264Decoder::~V4l2M2mH264Decoder() = default;
bool V4l2M2mH264Decoder::init(uint32_t, uint32_t) { return false; }
bool V4l2M2mH264Decoder::decode(const uint8_t*, size_t, uint64_t, LinuxDecodedFrame&) { return false; }
void V4l2M2mH264Decoder::flush() {}
void V4l2M2mH264Decoder::shutdown() {}
std::string V4l2M2mH264Decoder::description() const { return "V4L2 M2M (unsupported)"; }
} // namespace xcited

#endif
