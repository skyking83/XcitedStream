#pragma once

#include "core/types.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <vector>

#ifdef __ANDROID__
#include <aaudio/AAudio.h>
#endif

struct OpusDecoder;

namespace xcited {

// Low-latency Android AAudio + Opus stereo 48 kHz playback engine.
class AndroidAudioEngine {
public:
    AndroidAudioEngine();
    ~AndroidAudioEngine();

    AndroidAudioEngine(const AndroidAudioEngine&) = delete;
    AndroidAudioEngine& operator=(const AndroidAudioEngine&) = delete;

    bool startPlayback(const AudioSettings& settings);
    void stopPlayback();
    void updateSettings(const AudioSettings& settings);

    // Called from WebRTC audio track receive thread
    void pushIncomingOpus(const uint8_t* opusData, size_t size);

    void shutdown();

private:
#ifdef __ANDROID__
    static aaudio_data_callback_result_t onAudioDataCallback(
        AAudioStream* stream, void* userData, void* audioData, int32_t numFrames);
    static void onAudioErrorCallback(AAudioStream* stream, void* userData, aaudio_result_t error);
    aaudio_data_callback_result_t fillAudioBuffer(float* outInterleaved, int32_t numFrames);

    AAudioStream* playStream_ = nullptr;
#endif
    OpusDecoder* opusDec_ = nullptr;
    std::mutex decMutex_;
    std::vector<float> decodeScratch_;

    // Lock-free SPSC ring buffer (stereo float samples @ 48 kHz, ~170 ms capacity)
    static constexpr size_t kRingSamples = 16384; // 8192 stereo frames (~170ms)
    std::vector<float> ringBuf_;
    std::atomic<size_t> ringRead_{0};
    std::atomic<size_t> ringWrite_{0};

    std::atomic<bool> playing_{false};
    std::atomic<float> volume_{1.0f};
    std::atomic<bool> enabled_{true};
};

} // namespace xcited
