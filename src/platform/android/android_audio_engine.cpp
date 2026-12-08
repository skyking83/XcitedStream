#include "platform/android/android_audio_engine.h"
#include "core/logger.h"

#ifdef __ANDROID__

#include <opus.h>

#include <algorithm>
#include <cmath>
#include <cstring>

namespace xcited {

namespace {
constexpr int kSampleRate = 48000;
constexpr int kChannels = 2;
constexpr int kMaxOpusFrameSamples = 960 * 6; // up to 120ms frame
} // namespace

AndroidAudioEngine::AndroidAudioEngine()
    : decodeScratch_(static_cast<size_t>(kMaxOpusFrameSamples * kChannels), 0.0f),
      ringBuf_(kRingSamples, 0.0f) {}

AndroidAudioEngine::~AndroidAudioEngine() {
    shutdown();
}

void AndroidAudioEngine::updateSettings(const AudioSettings& settings) {
    enabled_.store(settings.enabled, std::memory_order_relaxed);
    volume_.store(std::clamp(settings.volume, 0.0f, 1.5f), std::memory_order_relaxed);
}

bool AndroidAudioEngine::startPlayback(const AudioSettings& settings) {
    stopPlayback();
    updateSettings(settings);

    if (!settings.enabled) {
        return true;
    }

    int opusErr = OPUS_OK;
    opusDec_ = opus_decoder_create(kSampleRate, kChannels, &opusErr);
    if (!opusDec_ || opusErr != OPUS_OK) {
        LOG_ERROR("AndroidAudio", "opus_decoder_create failed: " + std::to_string(opusErr));
        opusDec_ = nullptr;
        return false;
    }

    ringRead_.store(0, std::memory_order_relaxed);
    ringWrite_.store(0, std::memory_order_relaxed);

    AAudioStreamBuilder* builder = nullptr;
    aaudio_result_t rc = AAudio_createStreamBuilder(&builder);
    if (rc != AAUDIO_OK || !builder) {
        LOG_ERROR("AndroidAudio", "AAudio_createStreamBuilder failed: " + std::to_string(rc));
        stopPlayback();
        return false;
    }

    AAudioStreamBuilder_setDirection(builder, AAUDIO_DIRECTION_OUTPUT);
    AAudioStreamBuilder_setSharingMode(builder, AAUDIO_SHARING_MODE_EXCLUSIVE);
    AAudioStreamBuilder_setPerformanceMode(builder, AAUDIO_PERFORMANCE_MODE_LOW_LATENCY);
    AAudioStreamBuilder_setFormat(builder, AAUDIO_FORMAT_PCM_FLOAT);
    AAudioStreamBuilder_setSampleRate(builder, kSampleRate);
    AAudioStreamBuilder_setChannelCount(builder, kChannels);
    AAudioStreamBuilder_setDataCallback(builder, &AndroidAudioEngine::onAudioDataCallback, this);
    AAudioStreamBuilder_setErrorCallback(builder, &AndroidAudioEngine::onAudioErrorCallback, this);

    rc = AAudioStreamBuilder_openStream(builder, &playStream_);
    if (rc != AAUDIO_OK || !playStream_) {
        // Fallback to SHARED mode if exclusive is unavailable (e.g. Bluetooth SCO / busy HAL)
        AAudioStreamBuilder_setSharingMode(builder, AAUDIO_SHARING_MODE_SHARED);
        rc = AAudioStreamBuilder_openStream(builder, &playStream_);
    }
    AAudioStreamBuilder_delete(builder);

    if (rc != AAUDIO_OK || !playStream_) {
        LOG_ERROR("AndroidAudio", "AAudio openStream failed: " + std::to_string(rc));
        stopPlayback();
        return false;
    }

    // Keep output buffer tight (~2 bursts) for low latency without crackling
    const int32_t framesPerBurst = AAudioStream_getFramesPerBurst(playStream_);
    if (framesPerBurst > 0) {
        AAudioStream_setBufferSizeInFrames(playStream_, framesPerBurst * 2);
    }

    rc = AAudioStream_requestStart(playStream_);
    if (rc != AAUDIO_OK) {
        LOG_ERROR("AndroidAudio", "AAudio requestStart failed: " + std::to_string(rc));
        stopPlayback();
        return false;
    }

    playing_.store(true, std::memory_order_release);
    LOG_INFO("AndroidAudio", "AAudio playback started (48kHz stereo, burst=" +
                                 std::to_string(framesPerBurst) + " frames, sharing=" +
                                 (AAudioStream_getSharingMode(playStream_) == AAUDIO_SHARING_MODE_EXCLUSIVE
                                      ? "exclusive"
                                      : "shared") +
                                 ")");
    return true;
}

void AndroidAudioEngine::stopPlayback() {
    playing_.store(false, std::memory_order_release);
    if (playStream_) {
        AAudioStream_requestStop(playStream_);
        AAudioStream_close(playStream_);
        playStream_ = nullptr;
    }
    std::lock_guard<std::mutex> lock(decMutex_);
    if (opusDec_) {
        opus_decoder_destroy(opusDec_);
        opusDec_ = nullptr;
    }
    ringRead_.store(0, std::memory_order_relaxed);
    ringWrite_.store(0, std::memory_order_relaxed);
}

void AndroidAudioEngine::shutdown() {
    stopPlayback();
}

void AndroidAudioEngine::pushIncomingOpus(const uint8_t* opusData, size_t size) {
    if (!playing_.load(std::memory_order_acquire) || !opusData || size == 0) {
        return;
    }

    std::lock_guard<std::mutex> lock(decMutex_);
    if (!opusDec_) return;

    const int decodedFrames = opus_decode_float(
        opusDec_, opusData, static_cast<opus_int32>(size), decodeScratch_.data(), kMaxOpusFrameSamples, 0);
    if (decodedFrames <= 0) {
        return;
    }

    const size_t sampleCount = static_cast<size_t>(decodedFrames) * kChannels;
    size_t writePos = ringWrite_.load(std::memory_order_relaxed);
    const size_t readPos = ringRead_.load(std::memory_order_acquire);

    // If audio queue drifts above ~80ms (7680 samples), skip ahead to keep audio lipsynced to video
    const size_t queued = (writePos >= readPos)
                              ? (writePos - readPos)
                              : (kRingSamples - readPos + writePos);
    if (queued + sampleCount >= kRingSamples - kChannels) {
        const size_t dropTo = (writePos + kRingSamples - 1920u) % kRingSamples;
        ringRead_.store(dropTo, std::memory_order_release);
    }

    for (size_t i = 0; i < sampleCount; ++i) {
        ringBuf_[writePos] = decodeScratch_[i];
        writePos = (writePos + 1u) % kRingSamples;
    }
    ringWrite_.store(writePos, std::memory_order_release);
}

aaudio_data_callback_result_t AndroidAudioEngine::onAudioDataCallback(
    AAudioStream* /*stream*/, void* userData, void* audioData, int32_t numFrames) {
    auto* self = static_cast<AndroidAudioEngine*>(userData);
    if (!self || !audioData || numFrames <= 0) {
        return AAUDIO_CALLBACK_RESULT_CONTINUE;
    }
    return self->fillAudioBuffer(static_cast<float*>(audioData), numFrames);
}

void AndroidAudioEngine::onAudioErrorCallback(AAudioStream* /*stream*/, void* /*userData*/, aaudio_result_t error) {
    LOG_WARN("AndroidAudio", "AAudio stream error callback: " + std::to_string(error));
}

aaudio_data_callback_result_t AndroidAudioEngine::fillAudioBuffer(float* outInterleaved, int32_t numFrames) {
    const size_t needed = static_cast<size_t>(numFrames) * kChannels;
    const bool en = enabled_.load(std::memory_order_relaxed);
    const float vol = en ? volume_.load(std::memory_order_relaxed) : 0.0f;

    size_t readPos = ringRead_.load(std::memory_order_relaxed);
    const size_t writePos = ringWrite_.load(std::memory_order_acquire);

    size_t avail = (writePos >= readPos)
                       ? (writePos - readPos)
                       : (kRingSamples - readPos + writePos);
    const size_t toCopy = std::min(needed, avail);

    for (size_t i = 0; i < toCopy; ++i) {
        outInterleaved[i] = std::clamp(ringBuf_[readPos] * vol, -1.0f, 1.0f);
        readPos = (readPos + 1u) % kRingSamples;
    }
    for (size_t i = toCopy; i < needed; ++i) {
        outInterleaved[i] = 0.0f;
    }

    ringRead_.store(readPos, std::memory_order_release);
    return AAUDIO_CALLBACK_RESULT_CONTINUE;
}

} // namespace xcited

#endif // __ANDROID__
