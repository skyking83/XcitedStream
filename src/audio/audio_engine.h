#pragma once

#include "core/types.h"
#include <functional>
#include <thread>
#include <atomic>
#include <mutex>
#include <vector>
#include <cstdint>

struct OpusDecoder;
struct OpusEncoder;

namespace xcited {

class AudioEngine {
public:
    using MicOpusCallback = std::function<void(const uint8_t* opusData, size_t size, uint32_t rtpTsDelta)>;
    using RecordedPcmCallback = std::function<void(const float* stereoInterleaved, size_t frameCount, uint32_t sampleRate)>;

    AudioEngine();
    ~AudioEngine();

    bool startPlayback(const AudioSettings& settings);
    void stopPlayback();

    bool startMicrophone(const AudioSettings& settings, MicOpusCallback cb);
    void stopMicrophone();

    void updateSettings(const AudioSettings& settings);
    void setRecordedPcmCallback(RecordedPcmCallback cb);

    // Feed incoming Opus packet from WebRTC audio track (48kHz stereo)
    void pushIncomingOpus(const uint8_t* opusData, size_t size);

    bool isPlaybackRunning() const { return playbackRunning_.load(); }
    bool isMicRunning() const { return micRunning_.load(); }
    bool isExclusiveActive() const { return exclusiveActive_.load(); }

private:
    void playbackThreadFunc(AudioSettings settings);
    void micCaptureThreadFunc(AudioSettings settings);

    OpusDecoder* opusDec_ = nullptr;
    OpusEncoder* opusEnc_ = nullptr;

    std::atomic<bool> playbackRunning_{false};
    std::atomic<bool> micRunning_{false};
    std::atomic<bool> exclusiveActive_{false};
    std::atomic<float> volume_{1.0f};
    std::atomic<bool> muted_{false};
    std::atomic<bool> micMuted_{false};
    std::atomic<float> micGain_{1.0f};

    std::thread playbackThread_;
    std::thread micThread_;

    // Lock-friendly ring buffer of decoded float stereo PCM @ 48kHz
    std::mutex pcmMutex_;
    std::vector<float> pcmRing_;
    size_t pcmReadPos_ = 0;
    size_t pcmWritePos_ = 0;
    size_t pcmCount_ = 0;
    static constexpr size_t kPcmRingCapacitySamples = 48000 * 2; // 1 sec stereo max

    MicOpusCallback micCallback_;
    std::mutex recCbMutex_;
    RecordedPcmCallback recPcmCallback_;
};

} // namespace xcited
