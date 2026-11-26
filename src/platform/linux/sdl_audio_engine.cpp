#include "platform/linux/sdl_audio_engine.h"
#include "core/logger.h"

#if __has_include(<opus/opus.h>)
#include <opus/opus.h>
#else
#include <opus.h>
#endif

#include <algorithm>
#include <array>
#include <cstring>
#include <string>
#include <vector>

namespace xcited {

namespace {

constexpr uint32_t kOpusSampleRate = 48000;
constexpr uint32_t kOpusPlaybackChannels = 2;
constexpr uint16_t kPlaybackBufferFrames = 480; // 10ms @ 48 kHz
constexpr int kOpusMaxFrameSamples = 5760;      // 120ms @ 48 kHz
constexpr size_t kOpusMicFrameSamples = 960;    // 20ms @ 48 kHz mono

} // namespace

SdlAudioEngine::SdlAudioEngine() {
    pcmRing_.resize(kPcmRingCapacitySamples, 0.0f);
    micAccum_.reserve(kOpusMicFrameSamples * 4u);
}

SdlAudioEngine::~SdlAudioEngine() {
    stopMicrophone();
    stopPlayback();
    if (sdlAudioOwned_) {
        SDL_QuitSubSystem(SDL_INIT_AUDIO);
        sdlAudioOwned_ = false;
    }
}

bool SdlAudioEngine::ensureSdlAudioInit() {
    if ((SDL_WasInit(SDL_INIT_AUDIO) & SDL_INIT_AUDIO) != 0) {
        return true;
    }
    if (SDL_InitSubSystem(SDL_INIT_AUDIO) != 0) {
        LOG_ERROR("SdlAudio", std::string("SDL_InitSubSystem(AUDIO) failed: ") + SDL_GetError());
        return false;
    }
    sdlAudioOwned_ = true;
    return true;
}

bool SdlAudioEngine::startPlayback(const AudioSettings& settings) {
    stopPlayback();

    if (!ensureSdlAudioInit()) {
        return false;
    }

    volume_.store(std::clamp(settings.volume, 0.0f, 2.0f));
    muted_.store(!settings.enabled);

    {
        std::lock_guard<std::mutex> lock(pcmMutex_);
        int err = OPUS_OK;
        opusDec_ = opus_decoder_create(static_cast<opus_int32>(kOpusSampleRate),
                                       static_cast<int>(kOpusPlaybackChannels),
                                       &err);
        if (err != OPUS_OK || !opusDec_) {
            LOG_ERROR("SdlAudio", "Failed to create Opus decoder: err=" + std::to_string(err));
            opusDec_ = nullptr;
            return false;
        }
        pcmReadPos_ = 0;
        pcmWritePos_ = 0;
        pcmCount_ = 0;
    }

    SDL_AudioSpec desired{};
    SDL_AudioSpec obtained{};
    desired.freq = static_cast<int>(kOpusSampleRate);
    desired.format = AUDIO_F32SYS;
    desired.channels = static_cast<Uint8>(kOpusPlaybackChannels);
    desired.samples = kPlaybackBufferFrames;
    desired.callback = &SdlAudioEngine::playbackCallback;
    desired.userdata = this;

    const char* devName = settings.outputDeviceId.empty() ? nullptr : settings.outputDeviceId.c_str();
    playbackDev_ = SDL_OpenAudioDevice(devName, 0, &desired, &obtained, 0);
    if (playbackDev_ == 0 && devName != nullptr) {
        LOG_WARN("SdlAudio", "Configured output device unavailable; falling back to default SDL audio device.");
        playbackDev_ = SDL_OpenAudioDevice(nullptr, 0, &desired, &obtained, 0);
    }

    if (playbackDev_ == 0) {
        LOG_ERROR("SdlAudio", std::string("SDL_OpenAudioDevice(playback) failed: ") + SDL_GetError());
        std::lock_guard<std::mutex> lock(pcmMutex_);
        if (opusDec_) {
            opus_decoder_destroy(opusDec_);
            opusDec_ = nullptr;
        }
        return false;
    }

    playbackRunning_.store(true);
    SDL_PauseAudioDevice(playbackDev_, 0);

    const char* driverName = SDL_GetCurrentAudioDriver();
    LOG_INFO("SdlAudio",
             std::string("SDL2 audio playback started (driver=") +
             (driverName ? driverName : "unknown") +
             ", " + std::to_string(obtained.freq) + "Hz, " +
             std::to_string(obtained.channels) + "ch, buffer=" +
             std::to_string(obtained.samples) + " frames)");
    return true;
}

void SdlAudioEngine::stopPlayback() {
    playbackRunning_.store(false);

    if (playbackDev_ != 0) {
        SDL_PauseAudioDevice(playbackDev_, 1);
        SDL_CloseAudioDevice(playbackDev_);
        playbackDev_ = 0;
    }

    std::lock_guard<std::mutex> lock(pcmMutex_);
    if (opusDec_) {
        opus_decoder_destroy(opusDec_);
        opusDec_ = nullptr;
    }
    pcmReadPos_ = 0;
    pcmWritePos_ = 0;
    pcmCount_ = 0;
}

bool SdlAudioEngine::startMicrophone(const AudioSettings& settings, MicOpusCallback cb) {
    stopMicrophone();

    if (!ensureSdlAudioInit()) {
        return false;
    }

    micMuted_.store(settings.micMuted);
    micGain_.store(std::clamp(settings.micGain, 0.0f, 4.0f));

    {
        std::lock_guard<std::mutex> lock(micMutex_);
        int err = OPUS_OK;
        opusEnc_ = opus_encoder_create(static_cast<opus_int32>(kOpusSampleRate), 1, OPUS_APPLICATION_VOIP, &err);
        if (err != OPUS_OK || !opusEnc_) {
            LOG_ERROR("SdlAudio", "Failed to create Opus mic encoder: err=" + std::to_string(err));
            opusEnc_ = nullptr;
            return false;
        }
        opus_encoder_ctl(opusEnc_, OPUS_SET_BITRATE(32000));
        opus_encoder_ctl(opusEnc_, OPUS_SET_SIGNAL(OPUS_SIGNAL_VOICE));
        opus_encoder_ctl(opusEnc_, OPUS_SET_INBAND_FEC(1));
        opus_encoder_ctl(opusEnc_, OPUS_SET_COMPLEXITY(5));
        micAccum_.clear();
        micCallback_ = std::move(cb);
    }

    SDL_AudioSpec desired{};
    SDL_AudioSpec obtained{};
    desired.freq = static_cast<int>(kOpusSampleRate);
    desired.format = AUDIO_F32SYS;
    desired.channels = 1;
    desired.samples = static_cast<Uint16>(kOpusMicFrameSamples);
    desired.callback = &SdlAudioEngine::captureCallback;
    desired.userdata = this;

    const char* devName = settings.inputDeviceId.empty() ? nullptr : settings.inputDeviceId.c_str();
    captureDev_ = SDL_OpenAudioDevice(devName, 1, &desired, &obtained, 0);
    if (captureDev_ == 0 && devName != nullptr) {
        LOG_WARN("SdlAudio", "Configured input device unavailable; falling back to default SDL capture device.");
        captureDev_ = SDL_OpenAudioDevice(nullptr, 1, &desired, &obtained, 0);
    }

    if (captureDev_ == 0) {
        LOG_WARN("SdlAudio", std::string("SDL_OpenAudioDevice(capture) failed: ") + SDL_GetError());
        std::lock_guard<std::mutex> lock(micMutex_);
        if (opusEnc_) {
            opus_encoder_destroy(opusEnc_);
            opusEnc_ = nullptr;
        }
        micCallback_ = nullptr;
        return false;
    }

    micRunning_.store(true);
    SDL_PauseAudioDevice(captureDev_, 0);
    LOG_INFO("SdlAudio",
             "SDL2 microphone capture started (" + std::to_string(obtained.freq) +
             "Hz mono, frame=" + std::to_string(kOpusMicFrameSamples) + " samples)");
    return true;
}

void SdlAudioEngine::stopMicrophone() {
    micRunning_.store(false);

    if (captureDev_ != 0) {
        SDL_PauseAudioDevice(captureDev_, 1);
        SDL_CloseAudioDevice(captureDev_);
        captureDev_ = 0;
    }

    std::lock_guard<std::mutex> lock(micMutex_);
    if (opusEnc_) {
        opus_encoder_destroy(opusEnc_);
        opusEnc_ = nullptr;
    }
    micAccum_.clear();
    micCallback_ = nullptr;
}

void SdlAudioEngine::updateSettings(const AudioSettings& settings) {
    volume_.store(std::clamp(settings.volume, 0.0f, 2.0f));
    muted_.store(!settings.enabled);
    micMuted_.store(settings.micMuted);
    micGain_.store(std::clamp(settings.micGain, 0.0f, 4.0f));
}

void SdlAudioEngine::setRecordedPcmCallback(RecordedPcmCallback cb) {
    std::lock_guard<std::mutex> lock(recCbMutex_);
    recPcmCallback_ = std::move(cb);
}

void SdlAudioEngine::pushIncomingOpus(const uint8_t* opusData, size_t size) {
    if (!playbackRunning_.load() || !opusData || size == 0) {
        return;
    }

    std::vector<float> decoded(static_cast<size_t>(kOpusMaxFrameSamples) * kOpusPlaybackChannels);

    std::lock_guard<std::mutex> lock(pcmMutex_);
    if (!opusDec_) {
        return;
    }

    const int decodedFrames = opus_decode_float(
        opusDec_,
        opusData,
        static_cast<opus_int32>(size),
        decoded.data(),
        kOpusMaxFrameSamples,
        0);
    if (decodedFrames <= 0) {
        return;
    }

    const size_t samplesToWrite = static_cast<size_t>(decodedFrames) * kOpusPlaybackChannels;

    // Cap buffered playback audio at 120ms so live stream audio never drifts behind video
    if (pcmCount_ + samplesToWrite > kMaxLowLatencySamples) {
        size_t excess = (pcmCount_ + samplesToWrite) - kMaxLowLatencySamples;
        excess = (excess + 1u) & ~static_cast<size_t>(1u); // Preserve stereo L/R alignment
        if (excess >= pcmCount_) {
            pcmReadPos_ = pcmWritePos_;
            pcmCount_ = 0;
        } else {
            pcmReadPos_ = (pcmReadPos_ + excess) % kPcmRingCapacitySamples;
            pcmCount_ -= excess;
        }
    }

    const size_t copyCount = std::min(samplesToWrite, kPcmRingCapacitySamples);
    const size_t firstPart = std::min(copyCount, kPcmRingCapacitySamples - pcmWritePos_);
    std::memcpy(pcmRing_.data() + pcmWritePos_, decoded.data(), firstPart * sizeof(float));
    if (copyCount > firstPart) {
        std::memcpy(pcmRing_.data(), decoded.data() + firstPart, (copyCount - firstPart) * sizeof(float));
    }
    pcmWritePos_ = (pcmWritePos_ + copyCount) % kPcmRingCapacitySamples;
    pcmCount_ = std::min(kPcmRingCapacitySamples, pcmCount_ + copyCount);
}

void SDLCALL SdlAudioEngine::playbackCallback(void* userdata, Uint8* stream, int len) {
    if (!stream || len <= 0) {
        return;
    }
    auto* self = static_cast<SdlAudioEngine*>(userdata);
    if (!self) {
        std::memset(stream, 0, static_cast<size_t>(len));
        return;
    }
    const size_t totalSamples = static_cast<size_t>(len) / sizeof(float);
    self->onPlaybackPull(reinterpret_cast<float*>(stream), totalSamples);
}

void SdlAudioEngine::onPlaybackPull(float* outInterleaved, size_t totalSamples) {
    if (!outInterleaved || totalSamples == 0) {
        return;
    }

    size_t copied = 0;
    {
        std::lock_guard<std::mutex> lock(pcmMutex_);
        copied = std::min(totalSamples, pcmCount_);
        if (copied > 0) {
            const size_t firstPart = std::min(copied, kPcmRingCapacitySamples - pcmReadPos_);
            std::memcpy(outInterleaved, pcmRing_.data() + pcmReadPos_, firstPart * sizeof(float));
            if (copied > firstPart) {
                std::memcpy(outInterleaved + firstPart, pcmRing_.data(), (copied - firstPart) * sizeof(float));
            }
            pcmReadPos_ = (pcmReadPos_ + copied) % kPcmRingCapacitySamples;
            pcmCount_ -= copied;
        }
    }

    if (copied < totalSamples) {
        std::memset(outInterleaved + copied, 0, (totalSamples - copied) * sizeof(float));
    }

    const float gain = muted_.load() ? 0.0f : volume_.load();
    if (gain == 0.0f) {
        std::memset(outInterleaved, 0, totalSamples * sizeof(float));
    } else if (gain != 1.0f) {
        for (size_t i = 0; i < copied; ++i) {
            outInterleaved[i] = std::clamp(outInterleaved[i] * gain, -1.0f, 1.0f);
        }
    }

    RecordedPcmCallback recCb;
    {
        std::lock_guard<std::mutex> lock(recCbMutex_);
        recCb = recPcmCallback_;
    }
    if (recCb) {
        recCb(outInterleaved, totalSamples / kOpusPlaybackChannels, kOpusSampleRate);
    }
}

void SDLCALL SdlAudioEngine::captureCallback(void* userdata, Uint8* stream, int len) {
    if (!stream || len <= 0) {
        return;
    }
    auto* self = static_cast<SdlAudioEngine*>(userdata);
    if (!self) {
        return;
    }
    const size_t sampleCount = static_cast<size_t>(len) / sizeof(float);
    self->onCapturePush(reinterpret_cast<const float*>(stream), sampleCount);
}

void SdlAudioEngine::onCapturePush(const float* inMono, size_t sampleCount) {
    if (!micRunning_.load() || !inMono || sampleCount == 0) {
        return;
    }

    const bool isMuted = micMuted_.load();
    const float gain = isMuted ? 0.0f : micGain_.load();

    std::vector<std::vector<uint8_t>> readyPackets;
    MicOpusCallback cb;

    {
        std::lock_guard<std::mutex> lock(micMutex_);
        if (!opusEnc_ || !micCallback_) {
            return;
        }
        cb = micCallback_;

        const size_t oldSize = micAccum_.size();
        micAccum_.resize(oldSize + sampleCount);
        if (isMuted || gain <= 0.0f) {
            std::memset(micAccum_.data() + oldSize, 0, sampleCount * sizeof(float));
        } else if (gain == 1.0f) {
            std::memcpy(micAccum_.data() + oldSize, inMono, sampleCount * sizeof(float));
        } else {
            for (size_t i = 0; i < sampleCount; ++i) {
                micAccum_[oldSize + i] = std::clamp(inMono[i] * gain, -1.0f, 1.0f);
            }
        }

        std::array<uint8_t, 512> opusBuf{};
        while (micAccum_.size() >= kOpusMicFrameSamples) {
            const int encodedBytes = opus_encode_float(
                opusEnc_,
                micAccum_.data(),
                static_cast<int>(kOpusMicFrameSamples),
                opusBuf.data(),
                static_cast<opus_int32>(opusBuf.size()));
            micAccum_.erase(micAccum_.begin(), micAccum_.begin() + static_cast<std::ptrdiff_t>(kOpusMicFrameSamples));
            if (encodedBytes > 0) {
                readyPackets.emplace_back(opusBuf.data(), opusBuf.data() + encodedBytes);
            }
        }
    }

    if (cb) {
        for (const auto& pkt : readyPackets) {
            cb(pkt.data(), pkt.size(), static_cast<uint32_t>(kOpusMicFrameSamples));
        }
    }
}

} // namespace xcited
