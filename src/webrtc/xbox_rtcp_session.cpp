#include "webrtc/xbox_rtcp_session.h"
#include "core/logger.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>

namespace xcited {

namespace {

inline bool seqBefore(uint16_t a, uint16_t b) {
    return static_cast<int16_t>(a - b) < 0;
}

inline int16_t seqDiff(uint16_t a, uint16_t b) {
    return static_cast<int16_t>(a - b);
}

constexpr double kPeriodicFeedbackIntervalMs = 1000.0;
constexpr double kStartupRembBurstDurationMs = 3000.0; // Ramp Xbox encoder to full bitrate in <1s
constexpr double kStartupFeedbackIntervalMs = 300.0;   // Frequent REMB nudges during first 3s
constexpr double kNackInitialDelayMs = 1.2;            // Sub-2ms LAN recovery while avoiding micro-reordering
constexpr double kNackRetransmitGapMs = 9.0;           // Fast retry well inside 16.6ms 60fps frame window
constexpr double kNackMaxAgeMs = 100.0;                // Stop NACKing stale frames
constexpr uint8_t kNackMaxRetries = 3;
constexpr size_t kMaxMissingTracked = 128;
constexpr size_t kMaxNackSeqsPerPacket = 32;

} // namespace

XboxRtcpSession::XboxRtcpSession(uint32_t initialTargetBitrateBps, bool enableNack) {
    mRequestedBitrate.store(initialTargetBitrateBps);
    nackEnabled_.store(enableNack);
}

double XboxRtcpSession::steadyNowMs() {
    return std::chrono::duration<double, std::milli>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

void XboxRtcpSession::setTargetBitrateBps(uint32_t bps) {
    mRequestedBitrate.store(bps);
}

void XboxRtcpSession::reset() {
    std::lock_guard<std::mutex> lock(mutex_);
    mSsrc = 0;
    mGreatestSeqNo = 0;
    mSyncRTPTS = 0;
    mSyncNTPTS = 0;
    hasSeq_ = false;
    baseSeq_ = 0;
    highestSeq_ = 0;
    seqCycles_ = 0;
    totalReceived_ = 0;
    lastRrExpected_ = 0;
    lastRrReceived_ = 0;
    hasLastArrival_ = false;
    lastArrivalMs_ = 0.0;
    lastRtpTs_ = 0;
    jitter90k_ = 0.0;
    hasSr_ = false;
    lastSrRecvMs_ = 0.0;
    firstPacketMs_ = 0.0;
    lastPeriodicFeedbackMs_ = 0.0;
    initialRembSent_ = false;
    rembScale_ = 1.0;
    cleanIntervals_ = 0;
    missingSeqs_.clear();
    nacksSent_ = 0;
    packetsRecovered_ = 0;
    rrSent_ = 0;
    rembSent_ = 0;
    pliSent_ = 0;
}

RtcpSessionMetrics XboxRtcpSession::getMetrics() const {
    std::lock_guard<std::mutex> lock(mutex_);
    RtcpSessionMetrics m{};
    m.nacksSent = nacksSent_;
    m.packetsRecovered = packetsRecovered_;
    m.rrSent = rrSent_;
    m.rembSent = rembSent_;
    m.pliSent = pliSent_;
    m.targetBitrateBps = mRequestedBitrate.load();
    return m;
}

std::vector<std::pair<uint16_t, uint16_t>> XboxRtcpSession::packNackFcis(
    const std::vector<uint16_t>& missingSeqs) {
    std::vector<std::pair<uint16_t, uint16_t>> fcis;
    if (missingSeqs.empty()) {
        return fcis;
    }

    std::vector<uint16_t> sorted = missingSeqs;
    std::sort(sorted.begin(), sorted.end(), seqBefore);
    sorted.erase(std::unique(sorted.begin(), sorted.end()), sorted.end());

    uint16_t curPid = sorted[0];
    uint16_t curBlp = 0;

    for (size_t i = 1; i < sorted.size(); ++i) {
        const uint16_t seq = sorted[i];
        const uint16_t dist = static_cast<uint16_t>(seq - curPid);
        if (dist >= 1 && dist <= 16) {
            curBlp = static_cast<uint16_t>(curBlp | (1u << (dist - 1u)));
        } else {
            fcis.emplace_back(curPid, curBlp);
            curPid = seq;
            curBlp = 0;
        }
    }
    fcis.emplace_back(curPid, curBlp);
    return fcis;
}

void XboxRtcpSession::incoming(rtc::message_vector& messages, const rtc::message_callback& send) {
    rtc::message_vector result;
    result.reserve(messages.size());

    const double nowMs = steadyNowMs();
    std::lock_guard<std::mutex> lock(mutex_);

    for (auto& message : messages) {
        if (!message) continue;

        if (message->type == rtc::Message::Binary) {
            if (message->size() < sizeof(rtc::RtpHeader)) {
                continue;
            }
            const auto* rtp = reinterpret_cast<const rtc::RtpHeader*>(message->data());
            if (rtp->version() != 2) {
                continue;
            }
            const uint8_t pt = rtp->payloadType();
            if (pt == 200 || pt == 201) {
                continue;
            }

            const uint32_t ssrc = rtp->ssrc();
            const uint16_t seq = rtp->seqNumber();
            const uint32_t rtpTs = rtp->timestamp();

            if (mSsrc != ssrc) {
                mSsrc = ssrc;
                initialRembSent_ = false;
                firstPacketMs_ = nowMs;
                rembScale_ = 1.0;
                cleanIntervals_ = 0;
            }
            if (firstPacketMs_ == 0.0) {
                firstPacketMs_ = nowMs;
            }

            // RFC 3550 interarrival jitter
            if (hasLastArrival_) {
                const double arrivalDelta90k = (nowMs - lastArrivalMs_) * 90.0;
                const double rtpDelta = static_cast<double>(static_cast<int32_t>(rtpTs - lastRtpTs_));
                const double d = std::fabs(arrivalDelta90k - rtpDelta);
                jitter90k_ += (d - jitter90k_) / 16.0;
            }
            hasLastArrival_ = true;
            lastArrivalMs_ = nowMs;
            lastRtpTs_ = rtpTs;

            // Sequence & missing-packet tracking
            totalReceived_++;
            if (!hasSeq_) {
                hasSeq_ = true;
                baseSeq_ = seq;
                highestSeq_ = seq;
                seqCycles_ = 0;
                mGreatestSeqNo = seq;
            } else {
                const int16_t delta = seqDiff(seq, highestSeq_);
                if (delta > 0) {
                    if (seq < highestSeq_) {
                        // 16-bit wraparound
                        seqCycles_++;
                    }
                    if (delta > 1 && delta <= 64) {
                        for (int16_t step = 1; step < delta; ++step) {
                            const uint16_t missingSeq = static_cast<uint16_t>(highestSeq_ + static_cast<uint16_t>(step));
                            if (missingSeqs_.size() < kMaxMissingTracked) {
                                missingSeqs_.try_emplace(missingSeq, MissingPacket{nowMs, 0.0, 0});
                            }
                        }
                    } else if (delta > 64) {
                        // Stream discontinuity
                        missingSeqs_.clear();
                    }
                    highestSeq_ = seq;
                    mGreatestSeqNo = (static_cast<uint32_t>(seqCycles_) << 16u) | highestSeq_;
                } else if (delta < 0) {
                    // Late or NACK-retransmitted packet arrived!
                    auto it = missingSeqs_.find(seq);
                    if (it != missingSeqs_.end()) {
                        if (it->second.nackCount > 0) {
                            packetsRecovered_++;
                        }
                        missingSeqs_.erase(it);
                    }
                }
            }

            // Send initial REMB as soon as we learn the Xbox video SSRC
            if (!initialRembSent_ && mSsrc != 0) {
                const uint32_t br = mRequestedBitrate.load();
                if (br > 0) {
                    sendRembNow(send, br);
                    initialRembSent_ = true;
                    lastPeriodicFeedbackMs_ = nowMs;
                }
            }

            result.push_back(std::move(message));
        } else if (message->type == rtc::Message::Control) {
            if (message->size() < sizeof(rtc::RtcpHeader)) {
                continue;
            }
            const auto* hdr = reinterpret_cast<const rtc::RtcpHeader*>(message->data());
            if (hdr->payloadType() == 200 && message->size() >= sizeof(rtc::RtcpSr) - sizeof(rtc::RtcpReportBlock)) {
                const auto* sr = reinterpret_cast<const rtc::RtcpSr*>(message->data());
                mSsrc = sr->senderSSRC();
                mSyncRTPTS = sr->rtpTimestamp();
                mSyncNTPTS = sr->ntpTimestamp();
                hasSr_ = true;
                lastSrRecvMs_ = nowMs;

                sendAccurateRr(send, nowMs);
                const uint32_t br = mRequestedBitrate.load();
                if (br > 0) {
                    sendRembNow(send, br);
                    initialRembSent_ = true;
                }
                lastPeriodicFeedbackMs_ = nowMs;
            }
        }
    }

    // Turbo startup REMB ramp (every 300ms for first 3s) -> steady-state 1.0s RR + REMB heartbeat
    const bool inStartupRamp = (firstPacketMs_ > 0.0) && ((nowMs - firstPacketMs_) < kStartupRembBurstDurationMs);
    const double feedbackInterval = inStartupRamp ? kStartupFeedbackIntervalMs : kPeriodicFeedbackIntervalMs;
    if (mSsrc != 0 && hasSeq_ && (nowMs - lastPeriodicFeedbackMs_) >= feedbackInterval) {
        if (!inStartupRamp) {
            sendAccurateRr(send, nowMs);
        }
        const uint32_t baseBr = mRequestedBitrate.load();
        if (baseBr > 0) {
            const uint32_t effBr = static_cast<uint32_t>(std::max(2'000'000.0, static_cast<double>(baseBr) * rembScale_));
            sendRembNow(send, effBr);
            initialRembSent_ = true;
        }
        lastPeriodicFeedbackMs_ = nowMs;
    }

    // Fast RFC 4585 NACK recovery for any missing LAN video packets
    if (nackEnabled_.load() && mSsrc != 0 && !missingSeqs_.empty()) {
        processAndSendNacks(send, nowMs);
    }

    messages.swap(result);
}

bool XboxRtcpSession::requestKeyframe(const rtc::message_callback& send) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (mSsrc == 0) {
        return false;
    }
    pushPLI(send);
    pliSent_++;
    return true;
}

bool XboxRtcpSession::requestBitrate(unsigned int bitrate, const rtc::message_callback& send) {
    std::lock_guard<std::mutex> lock(mutex_);
    mRequestedBitrate.store(bitrate);
    if (mSsrc == 0 || bitrate == 0) {
        return false;
    }
    sendRembNow(send, bitrate);
    initialRembSent_ = true;
    return true;
}

void XboxRtcpSession::sendAccurateRr(const rtc::message_callback& send, double nowMs) {
    if (mSsrc == 0 || !hasSeq_) {
        return;
    }

    const uint64_t extHighest = (static_cast<uint64_t>(seqCycles_) << 16u) | highestSeq_;
    const uint64_t expectedTotal = (extHighest >= baseSeq_) ? (extHighest - baseSeq_ + 1u) : totalReceived_;
    const uint64_t cumLost = (expectedTotal > totalReceived_) ? (expectedTotal - totalReceived_) : 0u;

    const uint64_t expectedInterval = (expectedTotal >= lastRrExpected_) ? (expectedTotal - lastRrExpected_) : 0u;
    const uint64_t receivedInterval = (totalReceived_ >= lastRrReceived_) ? (totalReceived_ - lastRrReceived_) : 0u;
    const uint64_t lostInterval = (expectedInterval > receivedInterval) ? (expectedInterval - receivedInterval) : 0u;
    uint8_t fractionLost = 0;
    if (expectedInterval > 0 && lostInterval > 0) {
        fractionLost = static_cast<uint8_t>(std::min<uint64_t>(255u, (lostInterval * 256u) / expectedInterval));
    }
    // Dynamic loss-aware REMB guard: temporarily trim bitrate on Wi-Fi congestion spikes (>4% loss)
    // and smoothly ramp right back to 100% ceiling on clean intervals.
    if (expectedInterval >= 20) {
        if (fractionLost >= 11) { // >= ~4.3% interval loss
            rembScale_ = std::max(0.50, rembScale_ * 0.85);
            cleanIntervals_ = 0;
        } else if (fractionLost <= 2) { // <= ~0.8% loss
            ++cleanIntervals_;
            if (rembScale_ < 1.0 && cleanIntervals_ >= 2) {
                rembScale_ = std::min(1.0, rembScale_ + 0.10);
                cleanIntervals_ = 0;
            }
        } else {
            cleanIntervals_ = 0;
        }
    }
    lastRrExpected_ = expectedTotal;
    lastRrReceived_ = totalReceived_;

    uint32_t dlsr = 0;
    if (hasSr_ && nowMs >= lastSrRecvMs_) {
        const double delaySec = (nowMs - lastSrRecvMs_) / 1000.0;
        dlsr = static_cast<uint32_t>(std::min<double>(delaySec * 65536.0, 4294967295.0));
    }

    auto message = rtc::make_message(rtc::RtcpRr::SizeWithReportBlocks(1), rtc::Message::Control);
    auto* rr = reinterpret_cast<rtc::RtcpRr*>(message->data());
    rr->preparePacket(mSsrc, 1);
    auto* block = rr->getReportBlock(0);
    block->setSSRC(mSsrc);
    block->setPacketsLost(fractionLost, static_cast<unsigned int>(std::min<uint64_t>(cumLost, 0x00FFFFFFu)));
    block->setSeqNo(highestSeq_, seqCycles_);
    block->setJitter(static_cast<uint32_t>(std::max(0.0, jitter90k_)));
    block->setNTPOfSR(hasSr_ ? mSyncNTPTS : 0u);
    block->setDelaySinceSR(dlsr);

    send(message);
    rrSent_++;
}

void XboxRtcpSession::sendRembNow(const rtc::message_callback& send, uint32_t bitrateBps) {
    if (mSsrc == 0 || bitrateBps == 0) {
        return;
    }
    pushREMB(send, bitrateBps);
    rembSent_++;
}

void XboxRtcpSession::processAndSendNacks(const rtc::message_callback& send, double nowMs) {
    std::vector<uint16_t> toNack;
    toNack.reserve(kMaxNackSeqsPerPacket);

    for (auto it = missingSeqs_.begin(); it != missingSeqs_.end();) {
        const double ageMs = nowMs - it->second.firstSeenMs;
        if (ageMs >= kNackMaxAgeMs || it->second.nackCount >= kNackMaxRetries) {
            it = missingSeqs_.erase(it);
            continue;
        }

        const bool firstDue = (it->second.nackCount == 0 && ageMs >= kNackInitialDelayMs);
        const bool retryDue = (it->second.nackCount > 0 && (nowMs - it->second.lastNackMs) >= kNackRetransmitGapMs);
        if ((firstDue || retryDue) && toNack.size() < kMaxNackSeqsPerPacket) {
            toNack.push_back(it->first);
            it->second.nackCount++;
            it->second.lastNackMs = nowMs;
        }
        ++it;
    }

    if (toNack.empty()) {
        return;
    }

    const auto fcis = packNackFcis(toNack);
    if (fcis.empty()) {
        return;
    }

    auto message = rtc::make_message(rtc::RtcpNack::Size(static_cast<unsigned int>(fcis.size())), rtc::Message::Control);
    auto* nack = reinterpret_cast<rtc::RtcpNack*>(message->data());
    nack->preparePacket(mSsrc, static_cast<unsigned int>(fcis.size()));
    for (size_t i = 0; i < fcis.size(); ++i) {
        nack->parts[i].setPid(fcis[i].first);
        nack->parts[i].setBlp(fcis[i].second);
    }

    send(message);
    nacksSent_++;
}

} // namespace xcited
