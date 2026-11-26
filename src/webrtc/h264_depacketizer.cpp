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

constexpr uint8_t kAnnexBStartCode[4] = {0x00, 0x00, 0x00, 0x01};
constexpr double kKeyframeRequestMinIntervalMs = 500.0;
constexpr double kLowLatencyGapWaitMs = 18.0; // Allows 2ms RTCP NACK retransmission to arrive over LAN
constexpr double kBufferedMaxFrameWaitMs = 50.0;

} // namespace

void H264RtpDepacketizer::setLowLatencyMode(bool lowLatency, int maxBufferFrames) {
    lowLatency_ = lowLatency;
    maxBufferFrames_ = std::max(1, maxBufferFrames);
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

    pendingFrames_.clear();
    fuaBuffer_.clear();
    fuaActive_ = false;
    fuaNalHeader_ = 0;

    {
        std::lock_guard<std::mutex> lock(metricsMutex_);
        metrics_ = RtpMetrics{};
    }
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

    // Update basic RTP metrics & RFC 3550 interarrival jitter (90 kHz video clock)
    double updatedJitterMs = 0.0;
    if (hasLastArrival_) {
        const double arrivalDelta90k = (arrivalMs - lastArrivalMs_) * 90.0;
        const double rtpDelta = static_cast<double>(static_cast<int32_t>(rtpTs - lastRtpTs_));
        const double transitDiff = std::fabs(arrivalDelta90k - rtpDelta);
        jitterSamples_ += (transitDiff - jitterSamples_) / 16.0;
        updatedJitterMs = jitterSamples_ / 90.0;
    }
    {
        std::lock_guard<std::mutex> lock(metricsMutex_);
        metrics_.packetsReceived++;
        metrics_.bytesReceived += size;
        if (hasLastArrival_) {
            metrics_.jitterMs = updatedJitterMs;
        }
    }
    hasLastArrival_ = true;
    lastArrivalMs_ = arrivalMs;
    lastRtpTs_ = rtpTs;

    // Sequence number & loss tracking with 16-bit wraparound handling
    if (!hasSeq_) {
        hasSeq_ = true;
        lastSeq_ = seq;
    } else {
        const int16_t delta = seqDiff(seq, lastSeq_);
        if (delta == 0) {
            // Exact duplicate of most recent packet
            return;
        } else if (delta > 0) {
            if (delta > 1) {
                if (delta > 1000) {
                    // Major discontinuity / stream reset
                    pendingFrames_.clear();
                    awaitingKeyframe_ = true;
                } else {
                    std::lock_guard<std::mutex> lock(metricsMutex_);
                    metrics_.packetsLost += static_cast<uint64_t>(delta - 1);
                }
            }
            lastSeq_ = seq;
        } else {
            // Out-of-order (late) packet
            if (delta < -300) {
                // Too stale to be useful
                return;
            }
            auto itExisting = pendingFrames_.find(rtpTs);
            const bool alreadyStored =
                (itExisting != pendingFrames_.end() && itExisting->second.packets.find(seq) != itExisting->second.packets.end());
            if (!alreadyStored) {
                std::lock_guard<std::mutex> lock(metricsMutex_);
                if (metrics_.packetsLost > 0) {
                    metrics_.packetsLost--;
                }
            }
        }
    }

    // Empty payload (e.g. pure padding / BWE probe packet)
    if (payloadEnd <= offset) {
        return;
    }

    // Insert payload into PendingFrame keyed by RTP timestamp
    PendingFrame& pf = pendingFrames_[rtpTs];
    if (pf.packets.empty()) {
        pf.rtpTimestamp = rtpTs;
        pf.firstArrivalMs = arrivalMs;
        pf.minSeq = seq;
        pf.maxSeq = seq;
    } else {
        if (seqBefore(seq, pf.minSeq)) {
            pf.minSeq = seq;
        }
        if (seqBefore(pf.maxSeq, seq)) {
            pf.maxSeq = seq;
        }
    }

    if (pf.packets.find(seq) == pf.packets.end()) {
        pf.packets.emplace(seq, std::vector<uint8_t>(data + offset, data + payloadEnd));
    }

    if (marker) {
        pf.markerReceived = true;
    }

    checkAndEmitReadyFrames();
}

void H264RtpDepacketizer::checkAndEmitReadyFrames() {
    while (!pendingFrames_.empty()) {
        // Locate earliest RTP timestamp under 32-bit wraparound arithmetic
        auto oldestIt = pendingFrames_.begin();
        for (auto it = std::next(pendingFrames_.begin()); it != pendingFrames_.end(); ++it) {
            if (tsBefore(it->first, oldestIt->first)) {
                oldestIt = it;
            }
        }

        const PendingFrame& pf = oldestIt->second;
        const size_t expectedCount = static_cast<size_t>(static_cast<uint16_t>(pf.maxSeq - pf.minSeq)) + 1;
        const bool contiguous = (pf.packets.size() == expectedCount);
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
                // Allow brief window for slightly reordered UDP packets on large 1440p frames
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

        PendingFrame readyFrame = std::move(oldestIt->second);
        pendingFrames_.erase(oldestIt);
        flushFrame(readyFrame, hadGap);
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

    out.insert(out.end(), std::begin(kAnnexBStartCode), std::end(kAnnexBStartCode));
    out.insert(out.end(), data, data + size);
}

void H264RtpDepacketizer::flushFrame(PendingFrame& pf, bool hadGap) {
    if (pf.packets.empty()) {
        return;
    }

    // Order sequence numbers properly across 16-bit wraparound
    std::vector<uint16_t> orderedSeqs;
    orderedSeqs.reserve(pf.packets.size());
    for (const auto& kv : pf.packets) {
        orderedSeqs.push_back(kv.first);
    }
    std::sort(orderedSeqs.begin(), orderedSeqs.end(), seqBefore);

    // Reset per-access-unit FU-A state
    fuaActive_ = false;
    fuaBuffer_.clear();
    fuaNalHeader_ = 0;

    AssembledVideoFrame frame;
    frame.rtpTimestamp = pf.rtpTimestamp;
    frame.firstPacketArrivalMs = pf.firstArrivalMs;
    frame.isKeyframe = false;
    frame.hadPacketLoss = hadGap;

    bool hasSps = false;
    bool hasPps = false;
    bool hasVclSlice = false;
    bool internalGap = hadGap;
    bool havePrevSeq = false;
    uint16_t prevSeq = 0;

    for (uint16_t seq : orderedSeqs) {
        if (havePrevSeq && static_cast<uint16_t>(prevSeq + 1) != seq) {
            internalGap = true;
            if (fuaActive_) {
                fuaActive_ = false;
                fuaBuffer_.clear();
            }
        }
        prevSeq = seq;
        havePrevSeq = true;

        const auto& pkt = pf.packets[seq];
        if (pkt.empty()) {
            continue;
        }

        const uint8_t nalHeader = pkt[0];
        const uint8_t nalType = nalHeader & 0x1F;

        if (nalType >= 1 && nalType <= 23) {
            // Single NAL Unit Packet (RFC 6184 Section 5.6)
            if (fuaActive_) {
                fuaActive_ = false;
                fuaBuffer_.clear();
                internalGap = true;
            }
            if (nalType == 7) {
                cachedSps_.assign(pkt.begin(), pkt.end());
                hasSps = true;
            } else if (nalType == 8) {
                cachedPps_.assign(pkt.begin(), pkt.end());
                hasPps = true;
            } else if (nalType >= 1 && nalType <= 5) {
                hasVclSlice = true;
            }
            emitNal(frame.annexBData, pkt.data(), pkt.size(), frame.isKeyframe);
        } else if (nalType == 24) {
            // STAP-A: Single-Time Aggregation Packet (RFC 6184 Section 5.7.1)
            if (fuaActive_) {
                fuaActive_ = false;
                fuaBuffer_.clear();
                internalGap = true;
            }
            size_t pos = 1;
            while (pos + 2 <= pkt.size()) {
                const uint16_t naluSize =
                    static_cast<uint16_t>((static_cast<uint16_t>(pkt[pos]) << 8) | pkt[pos + 1]);
                pos += 2;
                if (naluSize == 0 || pos + naluSize > pkt.size()) {
                    internalGap = true;
                    break;
                }
                const uint8_t* naluPtr = pkt.data() + pos;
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
            if (pkt.size() < 2) {
                internalGap = true;
                continue;
            }
            const uint8_t fuIndicator = pkt[0];
            const uint8_t fuHeader = pkt[1];
            const bool startBit = (fuHeader & 0x80) != 0;
            const bool endBit = (fuHeader & 0x40) != 0;
            const uint8_t origNalType = fuHeader & 0x1F;
            const uint8_t reconstructedHeader = static_cast<uint8_t>((fuIndicator & 0xE0) | origNalType);

            if (startBit) {
                if (fuaActive_) {
                    // Previous FU-A never got an End bit
                    internalGap = true;
                }
                fuaBuffer_.clear();
                fuaNalHeader_ = reconstructedHeader;
                fuaBuffer_.push_back(fuaNalHeader_);
                if (pkt.size() > 2) {
                    fuaBuffer_.insert(fuaBuffer_.end(), pkt.begin() + 2, pkt.end());
                }
                fuaActive_ = true;
            } else if (fuaActive_) {
                if (reconstructedHeader != fuaNalHeader_) {
                    // Mismatched fragment header
                    fuaActive_ = false;
                    fuaBuffer_.clear();
                    internalGap = true;
                    continue;
                }
                if (pkt.size() > 2) {
                    fuaBuffer_.insert(fuaBuffer_.end(), pkt.begin() + 2, pkt.end());
                }
            } else {
                // Missing FU-A start fragment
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
        // Incomplete FU-A at end of access unit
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
        {
            std::lock_guard<std::mutex> lock(metricsMutex_);
            metrics_.framesDropped++;
        }
        awaitingKeyframe_ = true;
        maybeRequestKeyframe();
        return;
    }

    // Standalone parameter-set access unit (SPS/PPS without slice): already cached above
    if (!hasVclSlice && (hasSps || hasPps)) {
        return;
    }

    if (frame.hadPacketLoss) {
        {
            std::lock_guard<std::mutex> lock(metricsMutex_);
            metrics_.framesDropped++;
        }
        awaitingKeyframe_ = true;
        maybeRequestKeyframe();
        return;
    }

    if (frame.isKeyframe) {
        awaitingKeyframe_ = false;
    } else if (awaitingKeyframe_) {
        {
            std::lock_guard<std::mutex> lock(metricsMutex_);
            metrics_.framesDropped++;
        }
        maybeRequestKeyframe();
        return;
    }

    {
        std::lock_guard<std::mutex> lock(metricsMutex_);
        metrics_.framesAssembled++;
    }
    if (onFrame_) {
        onFrame_(std::move(frame));
    }
}

} // namespace xcited
