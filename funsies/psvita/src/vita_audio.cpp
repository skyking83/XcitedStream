#include "vita_audio.h"
#include "core/logger.h"

#include <psp2/audioout.h>
#include <psp2/kernel/threadmgr.h>
#include <opus/opus.h>

#include <algorithm>
#include <cmath>
#include <cstring>

namespace xcited::vita {

namespace {
constexpr int kSampleRate = 48000;
constexpr int kChannels = 2;
constexpr int kGrainFrames = 960;                     // Exact 20.0 ms match for Xbox 48kHz Opus frames (15 * 64)
constexpr int kGrainSamples = kGrainFrames * kChannels;
constexpr size_t kRingCapacity = 48000 * 2 / 2;       // 500 ms ring buffer
} // namespace

VitaAudio::~VitaAudio() {
    stop();
}

bool VitaAudio::start() {
    if (running_.load()) return true;

    int err = 0;
    decoder_ = opus_decoder_create(kSampleRate, kChannels, &err);
    if (!decoder_ || err != OPUS_OK) {
        LOG_ERROR("VitaAudio", "opus_decoder_create failed: " + std::to_string(err));
        return false;
    }

    port_ = sceAudioOutOpenPort(SCE_AUDIO_OUT_PORT_TYPE_BGM, kGrainFrames, kSampleRate, SCE_AUDIO_OUT_MODE_STEREO);
    if (port_ < 0) {
        LOG_ERROR("VitaAudio", "sceAudioOutOpenPort failed: " + std::to_string(port_));
        opus_decoder_destroy(decoder_);
        decoder_ = nullptr;
        return false;
    }

    int vols[2] = {SCE_AUDIO_VOLUME_0DB, SCE_AUDIO_VOLUME_0DB};
    sceAudioOutSetVolume(port_, static_cast<SceAudioOutChannelFlag>(SCE_AUDIO_VOLUME_FLAG_L_CH | SCE_AUDIO_VOLUME_FLAG_R_CH), vols);

    {
        std::lock_guard<std::mutex> lock(ringMutex_);
        ring_.assign(kRingCapacity, 0);
        readPos_ = 0;
        writePos_ = 0;
        available_ = 0;
    }
    bufferedMs_.store(0.0, std::memory_order_relaxed);
    underruns_.store(0, std::memory_order_relaxed);
    packetsDecoded_.store(0, std::memory_order_relaxed);

    running_.store(true);
    // Pin audio playback to Core 2 at high priority (0x60) so 20 ms grains never stutter!
    thread_.start("XcitedAudio", [this]() { audioLoop(); }, 256 * 1024, 0x60, SCE_KERNEL_CPU_MASK_USER_2);
    LOG_INFO("VitaAudio", "Opus 48kHz stereo (20ms/960-sample grain) -> SceAudioOut started");
    return true;
}

void VitaAudio::stop() {
    running_.store(false);
    if (thread_.joinable()) {
        thread_.join();
    }
    if (port_ >= 0) {
        sceAudioOutReleasePort(port_);
        port_ = -1;
    }
    if (decoder_) {
        opus_decoder_destroy(decoder_);
        decoder_ = nullptr;
    }
}

void VitaAudio::setVolume(float vol) {
    volume_.store(std::clamp(vol, 0.0f, 1.0f));
}

void VitaAudio::setMuted(bool muted) {
    muted_.store(muted);
}

void VitaAudio::pushOpusPacket(const uint8_t* data, size_t size) {
    if (!running_.load() || !decoder_ || !data || size == 0) return;

    int16_t pcm[2880 * kChannels]; // up to 60ms Opus frame
    const int frames = opus_decode(decoder_, data, static_cast<opus_int32>(size), pcm, 2880, 0);
    if (frames <= 0) return;

    const size_t numSamples = static_cast<size_t>(frames) * kChannels;
    std::lock_guard<std::mutex> lock(ringMutex_);
    if (ring_.empty()) return;

    // Drift guard: if ring builds > 140ms, trim gently back to 40ms (2 frames)
    constexpr size_t kMaxLowLatencySamples = (kSampleRate * 140 / 1000) * kChannels;
    if (available_ + numSamples > kMaxLowLatencySamples) {
        const size_t targetSamples = (kSampleRate * 40 / 1000) * kChannels;
        const size_t toDrop = (available_ + numSamples) - targetSamples;
        const size_t clampedDrop = std::min(toDrop, available_);
        readPos_ = (readPos_ + clampedDrop) % ring_.size();
        available_ -= clampedDrop;
    }

    for (size_t i = 0; i < numSamples; ++i) {
        if (available_ == ring_.size()) {
            readPos_ = (readPos_ + 1) % ring_.size();
            available_--;
        }
        ring_[writePos_] = pcm[i];
        writePos_ = (writePos_ + 1) % ring_.size();
        available_++;
    }
    packetsDecoded_.fetch_add(1, std::memory_order_relaxed);
    bufferedMs_.store(1000.0 * static_cast<double>(available_) / static_cast<double>(kSampleRate * kChannels),
                      std::memory_order_relaxed);
}

void VitaAudio::audioLoop() {
    std::vector<int16_t> out(kGrainSamples, 0);
    bool prebuffered = false;
    while (running_.load()) {
        {
            std::lock_guard<std::mutex> lock(ringMutex_);
            // Wait for 2 full 20ms frames (40ms jitter cushion) before initial audio start
            if (!prebuffered) {
                if (available_ >= static_cast<size_t>(kGrainSamples * 2)) {
                    prebuffered = true;
                }
            }
            if (prebuffered && available_ >= static_cast<size_t>(kGrainSamples)) {
                for (int i = 0; i < kGrainSamples; ++i) {
                    out[i] = ring_[readPos_];
                    readPos_ = (readPos_ + 1) % ring_.size();
                }
                available_ -= kGrainSamples;
                bufferedMs_.store(1000.0 * static_cast<double>(available_) / static_cast<double>(kSampleRate * kChannels),
                                  std::memory_order_relaxed);
            } else {
                // Clean silence on underrun and re-arm 1-frame cushion to prevent crackling
                std::memset(out.data(), 0, kGrainSamples * sizeof(int16_t));
                if (prebuffered) {
                    underruns_.fetch_add(1, std::memory_order_relaxed);
                }
                if (available_ == 0) {
                    prebuffered = false;
                    bufferedMs_.store(0.0, std::memory_order_relaxed);
                }
            }
        }

        const bool muted = muted_.load();
        const float vol = muted ? 0.0f : volume_.load();
        if (vol < 0.999f) {
            for (int i = 0; i < kGrainSamples; ++i) {
                out[i] = static_cast<int16_t>(out[i] * vol);
            }
        }

        if (port_ >= 0) {
            if (sceAudioOutOutput(port_, out.data()) < 0) {
                sceKernelDelayThread(10000);
            }
        } else {
            sceKernelDelayThread(10000);
        }
    }
}

} // namespace xcited::vita
