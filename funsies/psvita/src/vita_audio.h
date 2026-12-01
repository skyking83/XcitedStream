#pragma once

#include "vita_thread.h"

#include <atomic>
#include <cstdint>
#include <mutex>
#include <vector>

struct OpusDecoder;

namespace xcited::vita {

// Decodes 48 kHz stereo Opus RTP payloads and outputs to PS Vita SceAudioOut.
class VitaAudio {
public:
    VitaAudio() = default;
    ~VitaAudio();

    bool start();
    void stop();

    void setVolume(float vol); // 0.0 .. 1.0
    void setMuted(bool muted);

    void pushOpusPacket(const uint8_t* data, size_t size);

    double bufferedMs() const { return bufferedMs_.load(std::memory_order_relaxed); }
    uint64_t underruns() const { return underruns_.load(std::memory_order_relaxed); }
    uint64_t packetsDecoded() const { return packetsDecoded_.load(std::memory_order_relaxed); }

private:
    void audioLoop();

    OpusDecoder* decoder_ = nullptr;
    int port_ = -1;
    std::atomic<bool> running_{false};
    std::atomic<float> volume_{1.0f};
    std::atomic<bool> muted_{false};
    std::atomic<double> bufferedMs_{0.0};
    std::atomic<uint64_t> underruns_{0};
    std::atomic<uint64_t> packetsDecoded_{0};
    VitaThread thread_;

    std::mutex ringMutex_;
    std::vector<int16_t> ring_;
    size_t readPos_ = 0;
    size_t writePos_ = 0;
    size_t available_ = 0;
};

} // namespace xcited::vita
