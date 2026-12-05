#include "webrtc/h264_depacketizer.h"
#include "core/logger.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <iterator>

namespace xcited {

namespace {

inline bool seqBefore(uint16_t a, uint16_t b) {
    return static_cast<int16_t>(a - b) < 0;
}

inline int16_t seqDiff(uint16_t a, uint16_t b) {
    return static_cast<int16_t>(a - b);
}

inline bool tsBefore(uint32_t a, uint32_t b) {
    return static_cast<int32_t>(a - b) < 0;
}

inline uint64_t doubleToBits(double v) {
    uint64_t bits = 0;
    static_assert(sizeof(double) == sizeof(uint64_t));
    std::memcpy(&bits, &v, sizeof(bits));
    return bits;
}

inline double bitsToDouble(uint64_t bits) {
    double v = 0.0;
    std::memcpy(&v, &bits, sizeof(v));
    return v;
}

constexpr uint8_t kAnnexBStartCode[4] = {0x00, 0x00, 0x00, 0x01};
constexpr double kKeyframeRequestMinIntervalMs = 400.0;
constexpr double kLowLatencyGapWaitMs = 15.0; // Allows 1-2ms RTCP NACK retransmission to arrive over LAN
constexpr double kBufferedMaxFrameWaitMs = 50.0;
constexpr size_t kMaxPooledPendingFrames = 4;

} // namespace

void H264RtpDepacketizer::setLowLatencyMode(bool lowLatency, int maxBufferFrames) {
    lowLatency_ = lowLatency;
    maxBufferFrames_ = std::max(1, maxBufferFrames);
}

RtpMetrics H264RtpDepacketizer::getMetrics() const {
    RtpMetrics m{};
    m.packetsReceived = packetsReceived_.load(std::memory_order_relaxed);
    m.packetsLost = packetsLost_.load(std::memory_order_relaxed);
    m.bytesReceived = bytesReceived_.load(std::memory_order_relaxed);
    m.framesAssembled = framesAssembled_.load(std::memory_order_relaxed);
    m.framesDropped = framesDropped_.load(std::memory_order_relaxed);
    m.jitterMs = bitsToDouble(jitterMsBits_.load(std::memory_order_relaxed));
    return m;
}

H264RtpDepacketizer::PendingFrame H264RtpDepacketizer::acquirePendingFrame() {
    if (!framePool_.empty()) {
        PendingFrame pf = std::move(framePool_.back());
        framePool_.pop_back();
        pf.clearForReuse();
        return pf;
    }
    PendingFrame pf;
    pf.arena.reserve(65536);
    pf.slices.reserve(64);
    return pf;
}

void H264RtpDepacketizer::recyclePendingFrame(PendingFrame&& pf) {
    if (framePool_.size() < kMaxPooledPendingFrames) {
        // Cap arena retention at 512 KB so an outlier IDR doesn't permanently bloat pool RAM
        if (pf.arena.capacity() > 512u * 1024u) {
            std::vector<uint8_t>().swap(pf.arena);
            pf.arena.reserve(65536);
        }
        pf.clearForReuse();
        framePool_.push_back(std::move(pf));
    }
}

void H264RtpDepacketizer::reset() {
    hasSeq_ = false;
    lastSeq_ = 0;
    awaitingKeyframe_ = true;
    lastKeyframeReqMs_ = 0.0;

    cachedSps_.clear();
    cachedPps_.clear();

    hasLastArrival_ = false;
    lastArrivalMs_ = 0.0;
    lastRtpTs_ = 0;
    jitterSamples_ = 0.0;

    for (auto& pf : pendingFrames_) {
        recyclePendingFrame(std::move(pf));
    }
    pendingFrames_.clear();
    fuaBuffer_.clear();
    fuaBuffer_.reserve(65536);
    fuaActive_ = false;
    fuaNalHeader_ = 0;

    packetsReceived_.store(0, std::memory_order_relaxed);
    packetsLost_.store(0, std::memory_order_relaxed);
    bytesReceived_.store(0, std::memory_order_relaxed);
    framesAssembled_.store(0, std::memory_order_relaxed);
    framesDropped_.store(0, std::memory_order_relaxed);
    jitterMsBits_.store(doubleToBits(0.0), std::memory_order_relaxed);
}

double H264RtpDepacketizer::nowMs() const {
    return std::chrono::duration<double, std::milli>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

void H264RtpDepacketizer::pushRtpPacket(const uint8_t* data, size_t size) {
    if (!data || size < 12) {
        return;
    }

    const uint8_t b0 = data[0];
    const uint8_t b1 = data[1];

    const uint8_t version = (b0 >> 6) & 0x03;
    if (version != 2) {
        return;
    }

    // Ignore muxed RTCP packets (RFC 5761: SR=200..XR=207)
    if (b1 >= 200 && b1 <= 207) {
        return;
    }

    const bool hasPadding = (b0 & 0x20) != 0;
    const bool hasExtension = (b0 & 0x10) != 0;
    const uint8_t csrcCount = b0 & 0x0F;
    const bool marker = (b1 & 0x80) != 0;

    const uint16_t seq = static_cast<uint16_t>((static_cast<uint16_t>(data[2]) << 8) | data[3]);
    const uint32_t rtpTs =
        (static_cast<uint32_t>(data[4]) << 24) |
        (static_cast<uint32_t>(data[5]) << 16) |
        (static_cast<uint32_t>(data[6]) << 8) |
        static_cast<uint32_t>(data[7]);

    size_t offset = 12 + static_cast<size_t>(csrcCount) * 4;
    if (offset > size) {
        return;
    }

    if (hasExtension) {
        if (offset + 4 > size) {
            return;
        }
        const uint16_t extWords =
            static_cast<uint16_t>((static_cast<uint16_t>(data[offset + 2]) << 8) | data[offset + 3]);
        offset += 4 + static_cast<size_t>(extWords) * 4;
        if (offset > size) {
            return;
        }
    }

    size_t payloadEnd = size;
    if (hasPadding) {
        if (payloadEnd <= offset) {
            return;
        }
        const uint8_t padLen = data[payloadEnd - 1];
        if (padLen == 0 || padLen > payloadEnd - offset) {
            return;
        }
        payloadEnd -= padLen;
    }

    const double arrivalMs = nowMs();

    // Update lock-free RTP metrics & RFC 3550 interarrival jitter (90 kHz video clock)
    if (hasLastArrival_) {
        const double arrivalDelta90k = (arrivalMs - lastArrivalMs_) * 90.0;
        const double rtpDelta = static_cast<double>(static_cast<int32_t>(rtpTs - lastRtpTs_));
        const double transitDiff = std::fabs(arrivalDelta90k - rtpDelta);
        jitterSamples_ += (transitDiff - jitterSamples_) / 16.0;
        jitterMsBits_.store(doubleToBits(jitterSamples_ / 90.0), std::memory_order_relaxed);
    }
    packetsReceived_.fetch_add(1, std::memory_order_relaxed);
    bytesReceived_.fetch_add(size, std::memory_order_relaxed);
    hasLastArrival_ = true;
    lastArrivalMs_ = arrivalMs;
    lastRtpTs_ = rtpTs;

    // Locate existing PendingFrame for this RTP timestamp (vector has <= 3 elements; linear scan beats std::map)
    auto findPendingByTs = [this](uint32_t ts) -> PendingFrame* {
        for (auto& pf : pendingFrames_) {
            if (pf.rtpTimestamp == ts) {
                return &pf;
            }
        }
        return nullptr;
    };

    auto sliceExists = [](const PendingFrame& pf, uint16_t s) -> bool {
        for (const auto& sl : pf.slices) {
            if (sl.seq == s) {
                return true;
            }
        }
        return false;
    };

    // Sequence number & loss tracking with 16-bit wraparound handling
    if (!hasSeq_) {
        hasSeq_ = true;
        lastSeq_ = seq;
    } else {
        const int16_t delta = seqDiff(seq, lastSeq_);
        if (delta == 0) {
            return; // Exact duplicate of most recent packet
        } else if (delta > 0) {
            if (delta > 1) {
                if (delta > 1000) {
                    // Major discontinuity / stream reset
                    for (auto& old : pendingFrames_) {
                        recyclePendingFrame(std::move(old));
                    }
                    pendingFrames_.clear();
                    awaitingKeyframe_ = true;
                } else {
                    packetsLost_.fetch_add(static_cast<uint64_t>(delta - 1), std::memory_order_relaxed);
                }
            }
            lastSeq_ = seq;
        } else {
            // Out-of-order (late) packet
            if (delta < -300) {
                return; // Too stale to be useful
            }
            PendingFrame* existing = findPendingByTs(rtpTs);
            const bool alreadyStored = (existing != nullptr && sliceExists(*existing, seq));
            if (!alreadyStored) {
                uint64_t curLost = packetsLost_.load(std::memory_order_relaxed);
                if (curLost > 0) {
                    packetsLost_.store(curLost - 1, std::memory_order_relaxed);
                }
            }
        }
    }

    // Empty payload (e.g. pure padding / BWE probe packet)
    if (payloadEnd <= offset) {
        return;
    }

    PendingFrame* pf = findPendingByTs(rtpTs);
    if (!pf) {
        pendingFrames_.push_back(acquirePendingFrame());
        pf = &pendingFrames_.back();
        pf->rtpTimestamp = rtpTs;
        pf->firstArrivalMs = arrivalMs;
        pf->minSeq = seq;
        pf->maxSeq = seq;
        pf->lastAppendedSeq = seq;
        pf->inOrder = true;
    } else {
        if (sliceExists(*pf, seq)) {
            if (marker) {
                pf->markerReceived = true;
                checkAndEmitReadyFrames();
            }
            return;
        }
        if (seqBefore(seq, pf->lastAppendedSeq)) {
            pf->inOrder = false;
        }
        pf->lastAppendedSeq = seq;
        if (seqBefore(seq, pf->minSeq)) {
            pf->minSeq = seq;
        }
        if (seqBefore(pf->maxSeq, seq)) {
            pf->maxSeq = seq;
        }
    }

    // Append payload directly into contiguous arena (0 mallocs!)
    const uint32_t payloadLen = static_cast<uint32_t>(payloadEnd - offset);
    const uint32_t arenaOff = static_cast<uint32_t>(pf->arena.size());
    pf->arena.resize(arenaOff + payloadLen);
    std::memcpy(pf->arena.data() + arenaOff, data + offset, payloadLen);
    pf->slices.push_back(PacketSlice{seq, arenaOff, payloadLen});

    if (marker) {
        pf->markerReceived = true;
    }

    checkAndEmitReadyFrames();
}

void H264RtpDepacketizer::checkAndEmitReadyFrames() {
    while (!pendingFrames_.empty()) {
        // Locate earliest RTP timestamp under 32-bit wraparound arithmetic
        size_t oldestIdx = 0;
        for (size_t i = 1; i < pendingFrames_.size(); ++i) {
            if (tsBefore(pendingFrames_[i].rtpTimestamp, pendingFrames_[oldestIdx].rtpTimestamp)) {
                oldestIdx = i;
            }
        }

        const PendingFrame& pf = pendingFrames_[oldestIdx];
        const size_t expectedCount = static_cast<size_t>(static_cast<uint16_t>(pf.maxSeq - pf.minSeq)) + 1;
        const bool contiguous = (pf.slices.size() == expectedCount);
        const bool exceedsBuffer = static_cast<int>(pendingFrames_.size()) > maxBufferFrames_;
        const double ageMs = nowMs() - pf.firstArrivalMs;

        bool shouldFlush = false;
        bool hadGap = !contiguous;

        if (lowLatency_) {
            if (pf.markerReceived && contiguous) {
                // Clean LAN frame: flush immediately with 0ms jitter buffer delay
                shouldFlush = true;
            } else if (exceedsBuffer || (pf.markerReceived && ageMs >= kLowLatencyGapWaitMs) ||
                       ageMs >= kBufferedMaxFrameWaitMs) {
                // Allow brief window for slightly reordered / NACK-recovered UDP packets
                shouldFlush = true;
                hadGap = !contiguous || !pf.markerReceived;
            }
        } else {
            if (pf.markerReceived && contiguous) {
                shouldFlush = true;
            } else if (exceedsBuffer || ageMs >= kBufferedMaxFrameWaitMs) {
                shouldFlush = true;
                hadGap = !contiguous || !pf.markerReceived;
            }
        }

        if (!shouldFlush) {
            break;
        }

        PendingFrame readyFrame = std::move(pendingFrames_[oldestIdx]);
        pendingFrames_.erase(pendingFrames_.begin() + static_cast<ptrdiff_t>(oldestIdx));
        flushFrame(readyFrame, hadGap);
        recyclePendingFrame(std::move(readyFrame));
    }
}

void H264RtpDepacketizer::emitNal(std::vector<uint8_t>& out, const uint8_t* data, size_t size, bool& isKeyframe) {
    if (!data || size == 0) {
        return;
    }

    const uint8_t nalType = data[0] & 0x1F;
    if (nalType == 5) {
        isKeyframe = true;
    }

    const size_t oldSize = out.size();
    out.resize(oldSize + 4 + size);
    std::memcpy(out.data() + oldSize, kAnnexBStartCode, 4);
    std::memcpy(out.data() + oldSize + 4, data, size);
}

void H264RtpDepacketizer::flushFrame(PendingFrame& pf, bool hadGap) {
    if (pf.slices.empty()) {
        return;
    }

    // Fast path: skip std::sort on 99.9% of LAN frames that arrived in sequence order
    if (!pf.inOrder) {
        std::sort(pf.slices.begin(), pf.slices.end(),
                  [](const PacketSlice& a, const PacketSlice& b) {
                      return seqBefore(a.seq, b.seq);
                  });
    }

    // Reset per-access-unit FU-A state
    fuaActive_ = false;
    fuaBuffer_.clear();
    fuaNalHeader_ = 0;

    AssembledVideoFrame frame;
    frame.rtpTimestamp = pf.rtpTimestamp;
    frame.firstPacketArrivalMs = pf.firstArrivalMs;
    frame.isKeyframe = false;
    frame.hadPacketLoss = hadGap;
    // Pre-reserve exact needed capacity + headroom so zero reallocations happen during NAL assembly
    frame.annexBData.reserve(pf.arena.size() + cachedSps_.size() + cachedPps_.size() + 64);

    bool hasSps = false;
    bool hasPps = false;
    bool hasVclSlice = false;
    bool internalGap = hadGap;
    bool havePrevSeq = false;
    uint16_t prevSeq = 0;

    for (const PacketSlice& sl : pf.slices) {
        if (havePrevSeq && static_cast<uint16_t>(prevSeq + 1) != sl.seq) {
            internalGap = true;
            if (fuaActive_) {
                fuaActive_ = false;
                fuaBuffer_.clear();
            }
        }
        prevSeq = sl.seq;
        havePrevSeq = true;

        if (sl.length == 0) {
            continue;
        }
        const uint8_t* pktData = pf.arena.data() + sl.offset;
        const size_t pktSize = sl.length;

        const uint8_t nalHeader = pktData[0];
        const uint8_t nalType = nalHeader & 0x1F;

        if (nalType >= 1 && nalType <= 23) {
            // Single NAL Unit Packet (RFC 6184 Section 5.6)
            if (fuaActive_) {
                fuaActive_ = false;
                fuaBuffer_.clear();
                internalGap = true;
            }
            if (nalType == 7) {
                cachedSps_.assign(pktData, pktData + pktSize);
                hasSps = true;
            } else if (nalType == 8) {
                cachedPps_.assign(pktData, pktData + pktSize);
                hasPps = true;
            } else if (nalType >= 1 && nalType <= 5) {
                hasVclSlice = true;
            }
            emitNal(frame.annexBData, pktData, pktSize, frame.isKeyframe);
        } else if (nalType == 24) {
            // STAP-A: Single-Time Aggregation Packet (RFC 6184 Section 5.7.1)
            if (fuaActive_) {
                fuaActive_ = false;
                fuaBuffer_.clear();
                internalGap = true;
            }
            size_t pos = 1;
            while (pos + 2 <= pktSize) {
                const uint16_t naluSize =
                    static_cast<uint16_t>((static_cast<uint16_t>(pktData[pos]) << 8) | pktData[pos + 1]);
                pos += 2;
                if (naluSize == 0 || pos + naluSize > pktSize) {
                    internalGap = true;
                    break;
                }
                const uint8_t* naluPtr = pktData + pos;
                const uint8_t subType = naluPtr[0] & 0x1F;
                if (subType == 7) {
                    cachedSps_.assign(naluPtr, naluPtr + naluSize);
                    hasSps = true;
                } else if (subType == 8) {
                    cachedPps_.assign(naluPtr, naluPtr + naluSize);
                    hasPps = true;
                } else if (subType >= 1 && subType <= 5) {
                    hasVclSlice = true;
                }
                emitNal(frame.annexBData, naluPtr, naluSize, frame.isKeyframe);
                pos += naluSize;
            }
        } else if (nalType == 28) {
            // FU-A: Fragmentation Unit (RFC 6184 Section 5.8)
            if (pktSize < 2) {
                internalGap = true;
                continue;
            }
            const uint8_t fuIndicator = pktData[0];
            const uint8_t fuHeader = pktData[1];
            const bool startBit = (fuHeader & 0x80) != 0;
            const bool endBit = (fuHeader & 0x40) != 0;
            const uint8_t origNalType = fuHeader & 0x1F;
            const uint8_t reconstructedHeader = static_cast<uint8_t>((fuIndicator & 0xE0) | origNalType);

            if (startBit) {
                if (fuaActive_) {
                    internalGap = true;
                }
                fuaBuffer_.clear();
                fuaNalHeader_ = reconstructedHeader;
                const size_t fragBytes = pktSize - 2;
                fuaBuffer_.resize(1 + fragBytes);
                fuaBuffer_[0] = fuaNalHeader_;
                if (fragBytes > 0) {
                    std::memcpy(fuaBuffer_.data() + 1, pktData + 2, fragBytes);
                }
                fuaActive_ = true;
            } else if (fuaActive_) {
                if (reconstructedHeader != fuaNalHeader_) {
                    fuaActive_ = false;
                    fuaBuffer_.clear();
                    internalGap = true;
                    continue;
                }
                const size_t fragBytes = pktSize - 2;
                if (fragBytes > 0) {
                    const size_t oldSz = fuaBuffer_.size();
                    fuaBuffer_.resize(oldSz + fragBytes);
                    std::memcpy(fuaBuffer_.data() + oldSz, pktData + 2, fragBytes);
                }
            } else {
                internalGap = true;
                continue;
            }

            if (endBit && fuaActive_) {
                const uint8_t subType = fuaNalHeader_ & 0x1F;
                if (subType == 7) {
                    cachedSps_ = fuaBuffer_;
                    hasSps = true;
                } else if (subType == 8) {
                    cachedPps_ = fuaBuffer_;
                    hasPps = true;
                } else if (subType >= 1 && subType <= 5) {
                    hasVclSlice = true;
                }
                emitNal(frame.annexBData, fuaBuffer_.data(), fuaBuffer_.size(), frame.isKeyframe);
                fuaBuffer_.clear();
                fuaActive_ = false;
            }
        }
    }

    if (fuaActive_) {
        fuaActive_ = false;
        fuaBuffer_.clear();
        internalGap = true;
    }

    frame.hadPacketLoss = internalGap;

    // Prepend cached SPS + PPS (each with 00 00 00 01 start code) before IDR if missing from this access unit
    if (frame.isKeyframe && (!hasSps || !hasPps)) {
        std::vector<uint8_t> prefixed;
        prefixed.reserve(frame.annexBData.size() + cachedSps_.size() + cachedPps_.size() + 8);
        if (!hasSps && !cachedSps_.empty()) {
            prefixed.insert(prefixed.end(), std::begin(kAnnexBStartCode), std::end(kAnnexBStartCode));
            prefixed.insert(prefixed.end(), cachedSps_.begin(), cachedSps_.end());
        }
        if (!hasPps && !cachedPps_.empty()) {
            prefixed.insert(prefixed.end(), std::begin(kAnnexBStartCode), std::end(kAnnexBStartCode));
            prefixed.insert(prefixed.end(), cachedPps_.begin(), cachedPps_.end());
        }
        if (!prefixed.empty()) {
            prefixed.insert(prefixed.end(), frame.annexBData.begin(), frame.annexBData.end());
            frame.annexBData.swap(prefixed);
        }
    }

    auto maybeRequestKeyframe = [this]() {
        const double now = nowMs();
        if (onKeyframeRequest_ && (lastKeyframeReqMs_ == 0.0 || (now - lastKeyframeReqMs_) >= kKeyframeRequestMinIntervalMs)) {
            lastKeyframeReqMs_ = now;
            onKeyframeRequest_();
        }
    };

    if (frame.annexBData.empty()) {
        framesDropped_.fetch_add(1, std::memory_order_relaxed);
        awaitingKeyframe_ = true;
        maybeRequestKeyframe();
        return;
    }

    // Standalone parameter-set access unit (SPS/PPS without slice): already cached above
    if (!hasVclSlice && (hasSps || hasPps)) {
        return;
    }

    if (frame.hadPacketLoss) {
        framesDropped_.fetch_add(1, std::memory_order_relaxed);
        awaitingKeyframe_ = true;
        maybeRequestKeyframe();
        return;
    }

    if (frame.isKeyframe) {
        awaitingKeyframe_ = false;
    } else if (awaitingKeyframe_) {
        framesDropped_.fetch_add(1, std::memory_order_relaxed);
        maybeRequestKeyframe();
        return;
    }

    framesAssembled_.fetch_add(1, std::memory_order_relaxed);
    if (onFrame_) {
        onFrame_(std::move(frame));
    }
}

} // namespace xcited
