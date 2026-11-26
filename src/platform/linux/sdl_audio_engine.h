#pragma once

#include "core/types.h"

#include <SDL2/SDL.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <vector>

struct OpusDecoder;
struct OpusEncoder;

namespace xcited {

class SdlAudioEngine {
public:
    using MicOpusCallback = std::function<void(const uint8_t* opusData, size_t size, uint32_t rtpTsDelta)>;
    using RecordedPcmCallback = std::function<void(const float* stereoInterleaved, size_t frameCount, uint32_t sampleRate)>;

    SdlAudioEngine();
    ~SdlAudioEngine();

    SdlAudioEngine(const SdlAudioEngine&) = delete;
    SdlAudioEngine& operator=(const SdlAudioEngine&) = delete;

    // Opens a 48 kHz stereo float32 SDL2 playback device (PipeWire/PulseAudio) with a 10ms (480-sample) buffer.
    bool startPlayback(const AudioSettings& settings);
    void stopPlayback();

    // Opens a 48 kHz mono float32 SDL2 capture device and encodes 20ms (960-sample) Opus VoIP packets.
    bool startMicrophone(const AudioSettings& settings, MicOpusCallback cb);
    void stopMicrophone();

    void updateSettings(const AudioSettings& settings);
    void setRecordedPcmCallback(RecordedPcmCallback cb);

    // Decodes incoming WebRTC Opus packet (48 kHz stereo) into a 120ms-capped low-latency ring buffer.
    void pushIncomingOpus(const uint8_t* opusData, size_t size);

    bool isPlaybackRunning() const { return playbackRunning_.load(); }
    bool isMicRunning() const { return micRunning_.load(); }

private:
    static void SDLCALL playbackCallback(void* userdata, Uint8* stream, int len);
    static void SDLCALL captureCallback(void* userdata, Uint8* stream, int len);

    void onPlaybackPull(float* outInterleaved, size_t totalSamples);
    void onCapturePush(const float* inMono, size_t sampleCount);

    bool ensureSdlAudioInit();

    bool sdlAudioOwned_ = false;
    SDL_AudioDeviceID playbackDev_ = 0;
    SDL_AudioDeviceID captureDev_ = 0;

    OpusDecoder* opusDec_ = nullptr;
    OpusEncoder* opusEnc_ = nullptr;

    std::atomic<bool> playbackRunning_{false};
    std::atomic<bool> micRunning_{false};
    std::atomic<float> volume_{1.0f};
    std::atomic<bool> muted_{false};
    std::atomic<bool> micMuted_{false};
    std::atomic<float> micGain_{1.0f};

    // Ring buffer of decoded float stereo PCM @ 48 kHz (capped at 120ms for tight A/V sync)
    std::mutex pcmMutex_;
    std::vector<float> pcmRing_;
    size_t pcmReadPos_ = 0;
    size_t pcmWritePos_ = 0;
    size_t pcmCount_ = 0;
    static constexpr size_t kPcmRingCapacitySamples = 48000u * 2u;       // 1s backing storage
    static constexpr size_t kMaxLowLatencySamples = (48000u * 2u * 120u) / 1000u; // 120ms cap

    // Microphone 20ms (960-sample) framing accumulator
    std::mutex micMutex_;
    std::vector<float> micAccum_;
    MicOpusCallback micCallback_;

    std::mutex recCbMutex_;
    RecordedPcmCallback recPcmCallback_;
};

} // namespace xcited
