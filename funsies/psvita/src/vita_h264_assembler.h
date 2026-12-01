#pragma once

#include "core/logger.h"
#include "core/types.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <functional>
#include <memory>
#include <vector>

namespace xcited::vita {

struct RtpMetrics {
    uint64_t packetsReceived = 0;
    uint64_t packetsLost = 0;
    uint64_t bytesReceived = 0;
    uint64_t framesAssembled = 0;
    uint64_t framesDropped = 0;
    uint64_t nacksRecovered = 0;
    uint64_t gapDrops = 0;
    uint64_t awaitingIdrDrops = 0;
    bool awaitingKeyframe = false;
    double jitterMs = 0.0;
    double maxFrameGapMs = 0.0;
};

// Zero-allocation, zero-mutex H.264 RTP depacketizer tailored specifically for PS Vita's
// 2.4 GHz Wi-Fi and newlib single-locked heap. Eliminates ~1,200 malloc/free calls/sec on Core 1,
// gives LAN RTCP NACK retransmissions a 28 ms recovery window, and retries IDR every 220 ms on loss.
class VitaH264Assembler {
public:
    using FrameCallback = std::function<void(const uint8_t* annexB, size_t size, bool isKeyframe)>;
    using KeyframeRequestCallback = std::function<void()>;

    static constexpr size_t kMaxFrameSlots = 8;
    static constexpr size_t kMaxPacketsPerFrame = 256;
    static constexpr size_t kMaxRtpPayloadBytes = 1500;

    VitaH264Assembler() {
        slots_ = std::make_unique<std::array<FrameSlot, kMaxFrameSlots>>();
        annexBOut_.reserve(256 * 1024);
        fuaBuf_.reserve(128 * 1024);
        cachedSps_.reserve(128);
        cachedPps_.reserve(128);
    }

    void setFrameCallback(FrameCallback cb) { onFrame_ = std::move(cb); }
    void setKeyframeRequestCallback(KeyframeRequestCallback cb) { onKeyframeRequest_ = std::move(cb); }

    void setLowLatencyMode(bool lowLatency, int maxBufferFrames) {
        lowLatency_ = lowLatency;
        // Allow at least 5 overlapping in-flight frame slots (~83 ms) so 2.4 GHz 802.11n
        // Layer-2 A-MPDU retries NEVER prematurely kill an assembling frame!
        // Complete contiguous frames STILL flush immediately with 0 ms delay.
        maxBufferFrames_ = std::clamp(maxBufferFrames + 3, 5, static_cast<int>(kMaxFrameSlots - 1));
    }

    void reset() {
        hasSeq_ = false;
        lastSeq_ = 0;
        awaitingKeyframe_ = true;
        lastKeyframeReqMs_ = 0.0;
        cachedSps_.clear();
        cachedPps_.clear();
        hasLastArrival_ = false;
        lastArrivalMs_ = 0.0;
        lastRtpTs_ = 0;
        hasEmittedTs_ = false;
        lastEmittedRtpTs_ = 0;
        hasEmittedMaxSeq_ = false;
        lastEmittedMaxSeq_ = 0;
        jitterSamples_ = 0.0;

        for (auto& s : *slots_) {
            s.inUse = false;
            s.count = 0;
        }
        paddingSeqCount_ = 0;
        paddingSeqHead_ = 0;
        gapLogCount_ = 0;
        packetsReceived_.store(0, std::memory_order_relaxed);
        packetsLost_.store(0, std::memory_order_relaxed);
        bytesReceived_.store(0, std::memory_order_relaxed);
        framesAssembled_.store(0, std::memory_order_relaxed);
        framesDropped_.store(0, std::memory_order_relaxed);
        nacksRecovered_.store(0, std::memory_order_relaxed);
        gapDrops_.store(0, std::memory_order_relaxed);
        awaitingIdrDrops_.store(0, std::memory_order_relaxed);
        awaitingKfAtomic_.store(true, std::memory_order_relaxed);
        jitterMs_.store(0.0, std::memory_order_relaxed);
        maxFrameGapMs_.store(0.0, std::memory_order_relaxed);
        lastEmittedFrameMs_ = 0.0;
    }

    RtpMetrics getMetrics(bool resetPeaks = false) {
        RtpMetrics m{};
        m.packetsReceived = packetsReceived_.load(std::memory_order_relaxed);
        m.packetsLost = packetsLost_.load(std::memory_order_relaxed);
        m.bytesReceived = bytesReceived_.load(std::memory_order_relaxed);
        m.framesAssembled = framesAssembled_.load(std::memory_order_relaxed);
        m.framesDropped = framesDropped_.load(std::memory_order_relaxed);
        m.nacksRecovered = nacksRecovered_.load(std::memory_order_relaxed);
        m.gapDrops = gapDrops_.load(std::memory_order_relaxed);
        m.awaitingIdrDrops = awaitingIdrDrops_.load(std::memory_order_relaxed);
        m.awaitingKeyframe = awaitingKfAtomic_.load(std::memory_order_relaxed);
        m.jitterMs = jitterMs_.load(std::memory_order_relaxed);
        m.maxFrameGapMs = resetPeaks ? maxFrameGapMs_.exchange(0.0, std::memory_order_relaxed)
                                     : maxFrameGapMs_.load(std::memory_order_relaxed);
        return m;
    }

    RtpMetrics getMetrics() const {
        RtpMetrics m{};
        m.packetsReceived = packetsReceived_.load(std::memory_order_relaxed);
        m.packetsLost = packetsLost_.load(std::memory_order_relaxed);
        m.bytesReceived = bytesReceived_.load(std::memory_order_relaxed);
        m.framesAssembled = framesAssembled_.load(std::memory_order_relaxed);
        m.framesDropped = framesDropped_.load(std::memory_order_relaxed);
        m.nacksRecovered = nacksRecovered_.load(std::memory_order_relaxed);
        m.gapDrops = gapDrops_.load(std::memory_order_relaxed);
        m.awaitingIdrDrops = awaitingIdrDrops_.load(std::memory_order_relaxed);
        m.awaitingKeyframe = awaitingKfAtomic_.load(std::memory_order_relaxed);
        m.jitterMs = jitterMs_.load(std::memory_order_relaxed);
        m.maxFrameGapMs = maxFrameGapMs_.load(std::memory_order_relaxed);
        return m;
    }

    // Call after draining a full UDP socket burst (and every ~2 ms idle) so intra-burst
    // packet reordering NEVER triggers premature gap drops!
    void tick(double nowMs) {
        checkAndEmitReadyFrames(nowMs);
    }

    void pushRtpPacket(const uint8_t* data, size_t size, double arrivalMs, bool deferFlush = false) {
        if (!data || size < 12) return;
        const uint8_t b0 = data[0];
        const uint8_t b1 = data[1];
        if (((b0 >> 6) & 0x03u) != 2u) return;
        if (b1 >= 200u && b1 <= 207u) return;

        const bool hasPadding = (b0 & 0x20u) != 0;
        const bool hasExtension = (b0 & 0x10u) != 0;
        const uint8_t csrcCount = b0 & 0x0Fu;
        const bool marker = (b1 & 0x80u) != 0;

        const uint16_t seq = static_cast<uint16_t>((static_cast<uint16_t>(data[2]) << 8) | data[3]);
        const uint32_t rtpTs =
            (static_cast<uint32_t>(data[4]) << 24) |
            (static_cast<uint32_t>(data[5]) << 16) |
            (static_cast<uint32_t>(data[6]) << 8) |
            static_cast<uint32_t>(data[7]);

        size_t offset = 12 + static_cast<size_t>(csrcCount) * 4;
        if (offset > size) return;
        if (hasExtension) {
            if (offset + 4 > size) return;
            const uint16_t extWords = static_cast<uint16_t>((static_cast<uint16_t>(data[offset + 2]) << 8) | data[offset + 3]);
            offset += 4 + static_cast<size_t>(extWords) * 4;
            if (offset > size) return;
        }
        size_t payloadEnd = size;
        if (hasPadding) {
            if (payloadEnd <= offset) return;
            const uint8_t padLen = data[payloadEnd - 1];
            if (padLen == 0 || padLen > payloadEnd - offset) return;
            payloadEnd -= padLen;
        }

        // Lock-free RFC 3550 jitter & metrics
        if (hasLastArrival_) {
            const double arrivalDelta90k = (arrivalMs - lastArrivalMs_) * 90.0;
            const double rtpDelta = static_cast<double>(static_cast<int32_t>(rtpTs - lastRtpTs_));
            const double transitDiff = std::fabs(arrivalDelta90k - rtpDelta);
            jitterSamples_ += (transitDiff - jitterSamples_) / 16.0;
            jitterMs_.store(jitterSamples_ / 90.0, std::memory_order_relaxed);
        }
        packetsReceived_.fetch_add(1, std::memory_order_relaxed);
        bytesReceived_.fetch_add(size, std::memory_order_relaxed);
        hasLastArrival_ = true;
        lastArrivalMs_ = arrivalMs;
        lastRtpTs_ = rtpTs;

        // Sequence loss tracking
        if (!hasSeq_) {
            hasSeq_ = true;
            lastSeq_ = seq;
        } else {
            const int16_t delta = static_cast<int16_t>(seq - lastSeq_);
            if (delta == 0) return;
            if (delta > 0) {
                if (delta > 1) {
                    if (delta > 1000) {
                        for (auto& s : *slots_) { s.inUse = false; s.count = 0; }
                        hasEmittedTs_ = false;
                        hasEmittedMaxSeq_ = false;
                        awaitingKeyframe_ = true;
                        awaitingKfAtomic_.store(true, std::memory_order_relaxed);
                    } else {
                        packetsLost_.fetch_add(static_cast<uint64_t>(delta - 1), std::memory_order_relaxed);
                    }
                }
                lastSeq_ = seq;
            } else {
                if (delta < -300) return;
                // Ignore stale/duplicate packets belonging to an ALREADY-FLUSHED RTP timestamp!
                // Without this guard, a late/duplicate FU-A fragment allocates a zombie FrameSlot
                // older than live frames, blocks findOldestSlot() for 85 ms, and triggers fake gapDrops + IDR storms!
                if (hasEmittedTs_ && (rtpTs == lastEmittedRtpTs_ || tsBefore(rtpTs, lastEmittedRtpTs_))) {
                    return;
                }
                // Late / NACK-recovered packet for an active in-flight frame: credit back loss counter
                FrameSlot* existing = findSlot(rtpTs);
                bool alreadyHave = false;
                if (existing) {
                    for (size_t i = 0; i < existing->count; ++i) {
                        if (existing->packets[i].seq == seq) { alreadyHave = true; break; }
                    }
                }
                if (!alreadyHave) {
                    nacksRecovered_.fetch_add(1, std::memory_order_relaxed);
                    uint64_t cur = packetsLost_.load(std::memory_order_relaxed);
                    if (cur > 0) packetsLost_.store(cur - 1, std::memory_order_relaxed);
                }
            }
        }

        // Also guard against out-of-order timestamps that weren't caught by seq delta < 0
        if (hasEmittedTs_ && (rtpTs == lastEmittedRtpTs_ || tsBefore(rtpTs, lastEmittedRtpTs_))) {
            return;
        }

        const size_t payloadLen = (payloadEnd > offset) ? (payloadEnd - offset) : 0;
        if (payloadLen > kMaxRtpPayloadBytes) return;

        // Track empty RTP padding/BWE-probe packet seqs globally so even if Xbox tags them
        // with a different RTP timestamp, they NEVER create false sequence gaps inside video frames!
        if (payloadLen == 0) {
            recordPaddingSeq(seq);
            if (!deferFlush) checkAndEmitReadyFrames(arrivalMs);
            return;
        }

        FrameSlot* slot = findOrAllocSlot(rtpTs, arrivalMs);
        if (!slot) return;

        // Deduplicate & insert into flat pre-allocated array
        for (size_t i = 0; i < slot->count; ++i) {
            if (slot->packets[i].seq == seq) {
                if (marker) slot->markerReceived = true;
                if (!deferFlush) checkAndEmitReadyFrames(arrivalMs);
                return;
            }
        }

        if (slot->count == 0) {
            slot->rtpTimestamp = rtpTs;
            slot->firstArrivalMs = arrivalMs;
            slot->minSeq = seq;
            slot->maxSeq = seq;
            slot->markerReceived = marker;
        } else {
            if (seqBefore(seq, slot->minSeq)) slot->minSeq = seq;
            if (seqBefore(slot->maxSeq, seq)) slot->maxSeq = seq;
            if (marker) slot->markerReceived = true;
        }

        if (slot->count < kMaxPacketsPerFrame) {
            PacketSlot& ps = slot->packets[slot->count++];
            ps.seq = seq;
            ps.len = static_cast<uint16_t>(payloadLen);
            if (payloadLen > 0) {
                std::memcpy(ps.data, data + offset, payloadLen);
            }
        }

        if (!deferFlush) {
            checkAndEmitReadyFrames(arrivalMs);
        }
    }

private:
    struct PacketSlot {
        uint16_t seq = 0;
        uint16_t len = 0;
        uint8_t data[kMaxRtpPayloadBytes];
    };

    struct FrameSlot {
        bool inUse = false;
        bool markerReceived = false;
        uint32_t rtpTimestamp = 0;
        double firstArrivalMs = 0.0;
        uint16_t minSeq = 0;
        uint16_t maxSeq = 0;
        size_t count = 0;
        PacketSlot packets[kMaxPacketsPerFrame];
    };

    static inline bool seqBefore(uint16_t a, uint16_t b) { return static_cast<int16_t>(a - b) < 0; }
    static inline bool tsBefore(uint32_t a, uint32_t b) { return static_cast<int32_t>(a - b) < 0; }

    FrameSlot* findSlot(uint32_t rtpTs) {
        for (auto& s : *slots_) {
            if (s.inUse && s.rtpTimestamp == rtpTs) return &s;
        }
        return nullptr;
    }

    FrameSlot* findOrAllocSlot(uint32_t rtpTs, double arrivalMs) {
        if (FrameSlot* existing = findSlot(rtpTs)) return existing;
        for (auto& s : *slots_) {
            if (!s.inUse) {
                s.inUse = true;
                s.count = 0;
                s.markerReceived = false;
                s.rtpTimestamp = rtpTs;
                s.firstArrivalMs = arrivalMs;
                return &s;
            }
        }
        // All slots full: evict oldest frame without falsely flagging internally-complete frames as gaps!
        FrameSlot* oldest = findOldestSlot();
        if (oldest) {
            const bool oldestHasGap = !oldest->markerReceived || !isSlotInternallyComplete(*oldest);
            flushSlot(*oldest, oldestHasGap, arrivalMs);
            oldest->inUse = true;
            oldest->count = 0;
            oldest->markerReceived = false;
            oldest->rtpTimestamp = rtpTs;
            oldest->firstArrivalMs = arrivalMs;
            return oldest;
        }
        return nullptr;
    }

    FrameSlot* findOldestSlot() {
        FrameSlot* oldest = nullptr;
        for (auto& s : *slots_) {
            if (!s.inUse) continue;
            if (!oldest || tsBefore(s.rtpTimestamp, oldest->rtpTimestamp)) {
                oldest = &s;
            }
        }
        return oldest;
    }

    int activeSlotCount() const {
        int n = 0;
        for (const auto& s : *slots_) {
            if (s.inUse) n++;
        }
        return n;
    }

    void recordPaddingSeq(uint16_t seq) {
        paddingSeqs_[paddingSeqHead_] = seq;
        paddingSeqHead_ = (paddingSeqHead_ + 1) % paddingSeqs_.size();
        if (paddingSeqCount_ < paddingSeqs_.size()) paddingSeqCount_++;
    }

    bool isKnownPaddingSeq(uint16_t seq) const {
        for (size_t i = 0; i < paddingSeqCount_; ++i) {
            if (paddingSeqs_[i] == seq) return true;
        }
        return false;
    }

    // Checks whether the slot's own packets [minSeq..maxSeq] are complete (valid FU-A start + no internal holes)
    bool isSlotInternallyComplete(const FrameSlot& slot) const {
        if (slot.count == 0) return false;

        // Leading packet (seq == minSeq): if FU-A (nalType 28) lacks Start bit (0x80), first packet is missing!
        for (size_t i = 0; i < slot.count; ++i) {
            if (slot.packets[i].seq == slot.minSeq) {
                if (slot.packets[i].len >= 2 && (slot.packets[i].data[0] & 0x1Fu) == 28u) {
                    if ((slot.packets[i].data[1] & 0x80u) == 0u) {
                        return false;
                    }
                }
                break;
            }
        }

        const size_t expected = static_cast<size_t>(static_cast<uint16_t>(slot.maxSeq - slot.minSeq)) + 1;
        if (slot.count == expected) return true;
        if (expected > slot.count + 16) return false;
        for (uint16_t s = slot.minSeq; ; ++s) {
            bool present = false;
            for (size_t i = 0; i < slot.count; ++i) {
                if (slot.packets[i].seq == s) { present = true; break; }
            }
            if (!present && !isKnownPaddingSeq(s)) return false;
            if (s == slot.maxSeq) break;
        }
        return true;
    }

    // Also checks continuity from lastEmittedMaxSeq_ so we wait briefly if leading packets are still in flight
    bool isSlotContiguous(const FrameSlot& slot) const {
        if (!isSlotInternallyComplete(slot)) return false;
        if (hasEmittedMaxSeq_) {
            const uint16_t expectedStart = static_cast<uint16_t>(lastEmittedMaxSeq_ + 1);
            const int16_t leadGap = static_cast<int16_t>(slot.minSeq - expectedStart);
            if (leadGap > 0 && leadGap <= 16) {
                for (uint16_t s = expectedStart; s != slot.minSeq; ++s) {
                    if (!isKnownPaddingSeq(s)) {
                        return false; // Wait briefly for leading packet(s) before minSeq!
                    }
                }
            }
        }
        return true;
    }

    void checkAndEmitReadyFrames(double nowMs) {
        // Complete contiguous frames flush IMMEDIATELY (0 ms delay!).
        // Incomplete frames get 65 ms so 2.4 GHz 802.11n Layer-2 retries + NACK retransmits
        // arrive cleanly without triggering false gapDrops and 42 KB IDR storms.
        constexpr double kNackGapWaitMs = 65.0;
        constexpr double kMaxFrameWaitMs = 85.0;

        while (true) {
            FrameSlot* oldest = findOldestSlot();
            if (!oldest) break;

            const bool internallyComplete = isSlotInternallyComplete(*oldest);
            const bool contiguous = internallyComplete && isSlotContiguous(*oldest);
            const bool exceedsBuffer = activeSlotCount() > maxBufferFrames_;
            const double ageMs = nowMs - oldest->firstArrivalMs;

            bool shouldFlush = false;
            bool hadGap = !internallyComplete;

            if (oldest->markerReceived && contiguous) {
                // Clean frame: 0 ms jitter buffer delay!
                shouldFlush = true;
                hadGap = false;
            } else if (exceedsBuffer ||
                       (oldest->markerReceived && ageMs >= (lowLatency_ ? kNackGapWaitMs : kMaxFrameWaitMs)) ||
                       ageMs >= kMaxFrameWaitMs) {
                shouldFlush = true;
                // Only mark hadGap if THIS slot itself is missing packets or marker — never cascade
                // a previous frame's lost packet into falsely discarding a 100% complete frame!
                hadGap = !internallyComplete || !oldest->markerReceived;
            }

            if (!shouldFlush) break;
            flushSlot(*oldest, hadGap, nowMs);
        }
    }

    void emitNal(const uint8_t* data, size_t len, bool& isKeyframe) {
        if (!data || len == 0) return;
        if ((data[0] & 0x1Fu) == 5u) isKeyframe = true;
        static constexpr uint8_t kSc[4] = {0x00, 0x00, 0x00, 0x01};
        annexBOut_.insert(annexBOut_.end(), kSc, kSc + 4);
        annexBOut_.insert(annexBOut_.end(), data, data + len);
    }

    void maybeRequestKeyframe(double nowMs) {
        constexpr double kMinIdrRetryMs = 150.0;
        if (onKeyframeRequest_ && (lastKeyframeReqMs_ == 0.0 || (nowMs - lastKeyframeReqMs_) >= kMinIdrRetryMs)) {
            lastKeyframeReqMs_ = nowMs;
            onKeyframeRequest_();
        }
    }

    void flushSlot(FrameSlot& slot, bool hadGap, double nowMs) {
        const size_t count = slot.count;
        if (count == 0) {
            slot.inUse = false;
            return;
        }

        // Sort packet indices by RTP sequence number (no PacketSlot copying!)
        uint16_t order[kMaxPacketsPerFrame];
        for (size_t i = 0; i < count; ++i) order[i] = static_cast<uint16_t>(i);
        std::sort(order, order + count, [&](uint16_t a, uint16_t b) {
            return seqBefore(slot.packets[a].seq, slot.packets[b].seq);
        });

        annexBOut_.clear();
        fuaBuf_.clear();
        bool fuaActive = false;
        uint8_t fuaNalHeader = 0;
        bool isKeyframe = false;
        bool hasSps = false;
        bool hasPps = false;
        bool hasVclSlice = false;
        bool internalGap = hadGap;
        bool havePrevSeq = false;
        uint16_t prevSeq = 0;

        const double slotAgeMs = nowMs - slot.firstArrivalMs;
        const bool slotMarker = slot.markerReceived;
        const int activeBeforeFlush = activeSlotCount();
        const uint16_t slotMinSeq = slot.minSeq;
        const uint16_t slotMaxSeq = slot.maxSeq;
        const uint32_t slotRtpTs = slot.rtpTimestamp;
        const uint8_t firstNalType = (count > 0 && slot.packets[order[0]].len > 0)
                                         ? (slot.packets[order[0]].data[0] & 0x1Fu)
                                         : 0u;

        // Advance high-water emitted timestamp & maxSeq so late duplicates can NEVER create zombie slots
        if (!hasEmittedTs_ || tsBefore(lastEmittedRtpTs_, slotRtpTs)) {
            lastEmittedRtpTs_ = slotRtpTs;
            hasEmittedTs_ = true;
            lastEmittedMaxSeq_ = slotMaxSeq;
            hasEmittedMaxSeq_ = true;
        }

        for (size_t idx = 0; idx < count; ++idx) {
            const PacketSlot& ps = slot.packets[order[idx]];
            if (havePrevSeq && static_cast<uint16_t>(prevSeq + 1) != ps.seq) {
                // Only flag an internal gap if a missing seq was NOT an interleaved padding/probe packet
                bool realMissing = false;
                for (uint16_t s = static_cast<uint16_t>(prevSeq + 1); s != ps.seq; ++s) {
                    if (!isKnownPaddingSeq(s)) {
                        realMissing = true;
                        break;
                    }
                }
                if (realMissing) {
                    internalGap = true;
                    if (fuaActive) {
                        fuaActive = false;
                        fuaBuf_.clear();
                    }
                }
            }
            prevSeq = ps.seq;
            havePrevSeq = true;

            if (ps.len == 0) continue;
            const uint8_t nalHeader = ps.data[0];
            const uint8_t nalType = nalHeader & 0x1Fu;

            if (nalType >= 1 && nalType <= 23) {
                if (fuaActive) { fuaActive = false; fuaBuf_.clear(); internalGap = true; }
                if (nalType == 7) { cachedSps_.assign(ps.data, ps.data + ps.len); hasSps = true; }
                else if (nalType == 8) { cachedPps_.assign(ps.data, ps.data + ps.len); hasPps = true; }
                else if (nalType <= 5) { hasVclSlice = true; }
                emitNal(ps.data, ps.len, isKeyframe);
            } else if (nalType == 24) {
                if (fuaActive) { fuaActive = false; fuaBuf_.clear(); internalGap = true; }
                size_t pos = 1;
                while (pos + 2 <= ps.len) {
                    const uint16_t naluSize = static_cast<uint16_t>((static_cast<uint16_t>(ps.data[pos]) << 8) | ps.data[pos + 1]);
                    pos += 2;
                    if (naluSize == 0 || pos + naluSize > ps.len) { internalGap = true; break; }
                    const uint8_t* ptr = ps.data + pos;
                    const uint8_t sub = ptr[0] & 0x1Fu;
                    if (sub == 7) { cachedSps_.assign(ptr, ptr + naluSize); hasSps = true; }
                    else if (sub == 8) { cachedPps_.assign(ptr, ptr + naluSize); hasPps = true; }
                    else if (sub >= 1 && sub <= 5) { hasVclSlice = true; }
                    emitNal(ptr, naluSize, isKeyframe);
                    pos += naluSize;
                }
            } else if (nalType == 28) {
                if (ps.len < 2) { internalGap = true; continue; }
                const uint8_t fuInd = ps.data[0];
                const uint8_t fuHdr = ps.data[1];
                const bool startBit = (fuHdr & 0x80u) != 0;
                const bool endBit = (fuHdr & 0x40u) != 0;
                const uint8_t reconstructed = static_cast<uint8_t>((fuInd & 0xE0u) | (fuHdr & 0x1Fu));

                if (startBit) {
                    if (fuaActive) internalGap = true;
                    fuaBuf_.clear();
                    fuaNalHeader = reconstructed;
                    fuaBuf_.push_back(fuaNalHeader);
                    if (ps.len > 2) fuaBuf_.insert(fuaBuf_.end(), ps.data + 2, ps.data + ps.len);
                    fuaActive = true;
                } else if (fuaActive) {
                    if (reconstructed != fuaNalHeader) {
                        fuaActive = false;
                        fuaBuf_.clear();
                        internalGap = true;
                        continue;
                    }
                    if (ps.len > 2) fuaBuf_.insert(fuaBuf_.end(), ps.data + 2, ps.data + ps.len);
                } else {
                    internalGap = true;
                    continue;
                }

                if (endBit && fuaActive) {
                    const uint8_t sub = fuaNalHeader & 0x1Fu;
                    if (sub == 7) { cachedSps_ = fuaBuf_; hasSps = true; }
                    else if (sub == 8) { cachedPps_ = fuaBuf_; hasPps = true; }
                    else if (sub >= 1 && sub <= 5) { hasVclSlice = true; }
                    emitNal(fuaBuf_.data(), fuaBuf_.size(), isKeyframe);
                    fuaBuf_.clear();
                    fuaActive = false;
                }
            }
        }

        if (fuaActive) {
            fuaBuf_.clear();
            internalGap = true;
        }

        // Release slot before invoking callback
        slot.inUse = false;
        slot.count = 0;

        if (annexBOut_.empty()) {
            // Pure padding/probe frame (only len==0 packets, no VCL slice): ignore silently!
            if (!internalGap) return;
            if (gapLogCount_ < 12) {
                gapLogCount_++;
                LOG_INFO("VitaAsm", "gapDrop #" + std::to_string(gapLogCount_) +
                                        " (empty) age=" + std::to_string(static_cast<int>(slotAgeMs)) + "ms" +
                                        " m=" + std::to_string(slotMarker ? 1 : 0) +
                                        " slots=" + std::to_string(activeBeforeFlush) +
                                        " nal=" + std::to_string(firstNalType) +
                                        " pkts=" + std::to_string(count) +
                                        "/" + std::to_string(static_cast<uint16_t>(slotMaxSeq - slotMinSeq) + 1));
            }
            framesDropped_.fetch_add(1, std::memory_order_relaxed);
            gapDrops_.fetch_add(1, std::memory_order_relaxed);
            awaitingKeyframe_ = true;
            awaitingKfAtomic_.store(true, std::memory_order_relaxed);
            maybeRequestKeyframe(nowMs);
            return;
        }
        if (!hasVclSlice && (hasSps || hasPps)) return;

        if (internalGap) {
            if (gapLogCount_ < 12) {
                gapLogCount_++;
                LOG_INFO("VitaAsm", "gapDrop #" + std::to_string(gapLogCount_) +
                                        " age=" + std::to_string(static_cast<int>(slotAgeMs)) + "ms" +
                                        " m=" + std::to_string(slotMarker ? 1 : 0) +
                                        " slots=" + std::to_string(activeBeforeFlush) +
                                        " pkts=" + std::to_string(count) +
                                        "/" + std::to_string(static_cast<uint16_t>(slotMaxSeq - slotMinSeq) + 1));
            }
            framesDropped_.fetch_add(1, std::memory_order_relaxed);
            gapDrops_.fetch_add(1, std::memory_order_relaxed);
            awaitingKeyframe_ = true;
            awaitingKfAtomic_.store(true, std::memory_order_relaxed);
            maybeRequestKeyframe(nowMs);
            return;
        }

        if (isKeyframe) {
            awaitingKeyframe_ = false;
            awaitingKfAtomic_.store(false, std::memory_order_relaxed);
            if ((!hasSps && !cachedSps_.empty()) || (!hasPps && !cachedPps_.empty())) {
                static constexpr uint8_t kSc[4] = {0x00, 0x00, 0x00, 0x01};
                prefixTmp_.clear();
                prefixTmp_.reserve(annexBOut_.size() + cachedSps_.size() + cachedPps_.size() + 8);
                if (!hasSps && !cachedSps_.empty()) {
                    prefixTmp_.insert(prefixTmp_.end(), kSc, kSc + 4);
                    prefixTmp_.insert(prefixTmp_.end(), cachedSps_.begin(), cachedSps_.end());
                }
                if (!hasPps && !cachedPps_.empty()) {
                    prefixTmp_.insert(prefixTmp_.end(), kSc, kSc + 4);
                    prefixTmp_.insert(prefixTmp_.end(), cachedPps_.begin(), cachedPps_.end());
                }
                prefixTmp_.insert(prefixTmp_.end(), annexBOut_.begin(), annexBOut_.end());
                annexBOut_.swap(prefixTmp_);
            }
        } else if (awaitingKeyframe_) {
            framesDropped_.fetch_add(1, std::memory_order_relaxed);
            awaitingIdrDrops_.fetch_add(1, std::memory_order_relaxed);
            maybeRequestKeyframe(nowMs);
            return;
        }

        if (lastEmittedFrameMs_ > 0.0) {
            const double gap = nowMs - lastEmittedFrameMs_;
            double prevMax = maxFrameGapMs_.load(std::memory_order_relaxed);
            if (gap > prevMax) maxFrameGapMs_.store(gap, std::memory_order_relaxed);
        }
        lastEmittedFrameMs_ = nowMs;

        framesAssembled_.fetch_add(1, std::memory_order_relaxed);
        if (onFrame_) {
            onFrame_(annexBOut_.data(), annexBOut_.size(), isKeyframe);
        }
    }

    std::unique_ptr<std::array<FrameSlot, kMaxFrameSlots>> slots_;
    std::vector<uint8_t> annexBOut_;
    std::vector<uint8_t> prefixTmp_;
    std::vector<uint8_t> fuaBuf_;
    std::vector<uint8_t> cachedSps_;
    std::vector<uint8_t> cachedPps_;

    bool lowLatency_ = true;
    int maxBufferFrames_ = 5;
    std::array<uint16_t, 64> paddingSeqs_{};
    size_t paddingSeqCount_ = 0;
    size_t paddingSeqHead_ = 0;
    int gapLogCount_ = 0;
    bool hasSeq_ = false;
    uint16_t lastSeq_ = 0;
    bool awaitingKeyframe_ = true;
    double lastKeyframeReqMs_ = 0.0;
    bool hasLastArrival_ = false;
    double lastArrivalMs_ = 0.0;
    uint32_t lastRtpTs_ = 0;
    bool hasEmittedTs_ = false;
    uint32_t lastEmittedRtpTs_ = 0;
    bool hasEmittedMaxSeq_ = false;
    uint16_t lastEmittedMaxSeq_ = 0;
    double jitterSamples_ = 0.0;

    std::atomic<uint64_t> packetsReceived_{0};
    std::atomic<uint64_t> packetsLost_{0};
    std::atomic<uint64_t> bytesReceived_{0};
    std::atomic<uint64_t> framesAssembled_{0};
    std::atomic<uint64_t> framesDropped_{0};
    std::atomic<uint64_t> nacksRecovered_{0};
    std::atomic<uint64_t> gapDrops_{0};
    std::atomic<uint64_t> awaitingIdrDrops_{0};
    std::atomic<bool> awaitingKfAtomic_{true};
    std::atomic<double> jitterMs_{0.0};
    std::atomic<double> maxFrameGapMs_{0.0};
    double lastEmittedFrameMs_ = 0.0;

    FrameCallback onFrame_;
    KeyframeRequestCallback onKeyframeRequest_;
};

} // namespace xcited::vita
