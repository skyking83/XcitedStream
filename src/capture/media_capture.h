#pragma once

#include "core/types.h"
#include <d3d11.h>
#include <wrl/client.h>
#include <string>
#include <vector>
#include <mutex>
#include <atomic>
#include <cstdint>

struct IMFSinkWriter;

namespace xcited {

class MediaCapture {
public:
    MediaCapture();
    ~MediaCapture();

    // Saves BGRA buffer to PNG using Windows Imaging Component (WIC)
    static bool savePngFromBGRA(const std::string& filePath,
                                const uint8_t* bgraData,
                                uint32_t width,
                                uint32_t height);

    static std::string generateTimestampFilename(const std::string& dir,
                                                 const std::string& prefix,
                                                 const std::string& ext);

    // Hardware-accelerated MP4 clip recording via Media Foundation SinkWriter (H.264 + AAC)
    bool startRecording(const std::string& mp4Path,
                        uint32_t width,
                        uint32_t height,
                        uint32_t fps,
                        uint32_t bitrateMbps,
                        bool recordAudio);

    void pushVideoFrameBGRA(const uint8_t* bgraData, uint32_t width, uint32_t height);
    void pushAudioPcmFloat(const float* stereoInterleaved, size_t frameCount, uint32_t sampleRate);

    std::string stopRecording();
    bool isRecording() const { return recording_.load(); }
    double recordingDurationSec() const;

private:
    std::mutex mutex_;
    Microsoft::WRL::ComPtr<IMFSinkWriter> sinkWriter_;
    DWORD videoStreamIndex_ = 0;
    DWORD audioStreamIndex_ = 0;
    bool hasAudioStream_ = false;
    uint32_t width_ = 0;
    uint32_t height_ = 0;
    uint32_t fps_ = 60;
    int64_t startTimeUs_ = 0;
    int64_t audioSampleOffset_ = 0;
    std::string currentPath_;
    std::atomic<bool> recording_{false};
};

} // namespace xcited
