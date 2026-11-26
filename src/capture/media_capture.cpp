#include "capture/media_capture.h"
#include "core/logger.h"

#include <wincodec.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <codecapi.h>
#include <mferror.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <iomanip>
#include <sstream>

using Microsoft::WRL::ComPtr;

namespace xcited {

namespace {

class ScopedComInit {
public:
    ScopedComInit() {
        HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        shouldUninit_ = (hr == S_OK || hr == S_FALSE);
    }
    ~ScopedComInit() {
        if (shouldUninit_) {
            CoUninitialize();
        }
    }

private:
    bool shouldUninit_ = false;
};

std::wstring utf8ToWide(const std::string& str) {
    if (str.empty()) {
        return {};
    }
    int len = MultiByteToWideChar(CP_UTF8, 0, str.c_str(), static_cast<int>(str.size()), nullptr, 0);
    if (len <= 0) {
        return {};
    }
    std::wstring out(static_cast<size_t>(len), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, str.c_str(), static_cast<int>(str.size()), out.data(), len);
    return out;
}

std::string hrToHex(HRESULT hr) {
    std::ostringstream oss;
    oss << "0x" << std::hex << std::uppercase << std::setw(8) << std::setfill('0')
        << static_cast<uint32_t>(hr);
    return oss.str();
}

int64_t steadyNowUs() {
    using namespace std::chrono;
    return duration_cast<microseconds>(steady_clock::now().time_since_epoch()).count();
}

} // namespace

MediaCapture::MediaCapture() = default;

MediaCapture::~MediaCapture() {
    if (recording_.load()) {
        stopRecording();
    }
}

bool MediaCapture::savePngFromBGRA(const std::string& filePath,
                                   const uint8_t* bgraData,
                                   uint32_t width,
                                   uint32_t height) {
    if (filePath.empty() || !bgraData || width == 0 || height == 0) {
        return false;
    }

    const std::wstring wPath = utf8ToWide(filePath);
    if (wPath.empty()) {
        return false;
    }

    std::error_code ec;
    std::filesystem::path fsPath(wPath);
    if (fsPath.has_parent_path()) {
        std::filesystem::create_directories(fsPath.parent_path(), ec);
    }

    ScopedComInit comInit;

    ComPtr<IWICImagingFactory> factory;
    HRESULT hr = CoCreateInstance(CLSID_WICImagingFactory,
                                  nullptr,
                                  CLSCTX_INPROC_SERVER,
                                  IID_PPV_ARGS(&factory));
    if (FAILED(hr) || !factory) {
        LOG_ERROR("MediaCapture", "Failed to create WICImagingFactory: " + hrToHex(hr));
        return false;
    }

    ComPtr<IWICStream> stream;
    hr = factory->CreateStream(&stream);
    if (FAILED(hr) || !stream) {
        LOG_ERROR("MediaCapture", "WIC CreateStream failed: " + hrToHex(hr));
        return false;
    }

    hr = stream->InitializeFromFilename(wPath.c_str(), GENERIC_WRITE);
    if (FAILED(hr)) {
        LOG_ERROR("MediaCapture", "WIC InitializeFromFilename failed for '" + filePath + "': " + hrToHex(hr));
        return false;
    }

    ComPtr<IWICBitmapEncoder> encoder;
    hr = factory->CreateEncoder(GUID_ContainerFormatPng, nullptr, &encoder);
    if (FAILED(hr) || !encoder) {
        LOG_ERROR("MediaCapture", "WIC CreateEncoder(PNG) failed: " + hrToHex(hr));
        return false;
    }

    hr = encoder->Initialize(stream.Get(), WICBitmapEncoderNoCache);
    if (FAILED(hr)) {
        LOG_ERROR("MediaCapture", "WIC encoder Initialize failed: " + hrToHex(hr));
        return false;
    }

    ComPtr<IWICBitmapFrameEncode> frame;
    hr = encoder->CreateNewFrame(&frame, nullptr);
    if (FAILED(hr) || !frame) {
        LOG_ERROR("MediaCapture", "WIC CreateNewFrame failed: " + hrToHex(hr));
        return false;
    }

    hr = frame->Initialize(nullptr);
    if (FAILED(hr)) {
        LOG_ERROR("MediaCapture", "WIC frame Initialize failed: " + hrToHex(hr));
        return false;
    }

    hr = frame->SetSize(width, height);
    if (FAILED(hr)) {
        LOG_ERROR("MediaCapture", "WIC frame SetSize failed: " + hrToHex(hr));
        return false;
    }

    WICPixelFormatGUID pixelFormat = GUID_WICPixelFormat32bppBGRA;
    hr = frame->SetPixelFormat(&pixelFormat);
    if (FAILED(hr)) {
        LOG_ERROR("MediaCapture", "WIC frame SetPixelFormat failed: " + hrToHex(hr));
        return false;
    }

    const UINT stride = width * 4u;
    const UINT bufSize = stride * height;
    hr = frame->WritePixels(height, stride, bufSize, const_cast<BYTE*>(bgraData));
    if (FAILED(hr)) {
        LOG_ERROR("MediaCapture", "WIC WritePixels failed: " + hrToHex(hr));
        return false;
    }

    hr = frame->Commit();
    if (FAILED(hr)) {
        LOG_ERROR("MediaCapture", "WIC frame Commit failed: " + hrToHex(hr));
        return false;
    }

    hr = encoder->Commit();
    if (FAILED(hr)) {
        LOG_ERROR("MediaCapture", "WIC encoder Commit failed: " + hrToHex(hr));
        return false;
    }

    LOG_INFO("MediaCapture", "Saved PNG screenshot (" + std::to_string(width) + "x" +
                                 std::to_string(height) + "): " + filePath);
    return true;
}

std::string MediaCapture::generateTimestampFilename(const std::string& dir,
                                                    const std::string& prefix,
                                                    const std::string& ext) {
    const std::time_t now = std::time(nullptr);
    std::tm localTm{};
    localtime_s(&localTm, &now);

    std::string cleanExt = ext;
    if (!cleanExt.empty() && cleanExt.front() == '.') {
        cleanExt.erase(cleanExt.begin());
    }

    std::ostringstream name;
    name << prefix << "_"
         << std::put_time(&localTm, "%Y%m%d_%H%M%S")
         << "." << cleanExt;

    if (dir.empty()) {
        return name.str();
    }

    std::string base = dir;
    while (!base.empty() && (base.back() == '\\' || base.back() == '/')) {
        base.pop_back();
    }
    return base + "\\" + name.str();
}

bool MediaCapture::startRecording(const std::string& mp4Path,
                                  uint32_t width,
                                  uint32_t height,
                                  uint32_t fps,
                                  uint32_t bitrateMbps,
                                  bool recordAudio) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (recording_.load()) {
        return false;
    }

    // H.264 requires even width/height
    const uint32_t encW = width & ~1u;
    const uint32_t encH = height & ~1u;
    if (mp4Path.empty() || encW == 0 || encH == 0) {
        LOG_ERROR("MediaCapture", "Invalid MP4 recording parameters");
        return false;
    }

    const std::wstring wPath = utf8ToWide(mp4Path);
    if (wPath.empty()) {
        return false;
    }

    std::error_code ec;
    std::filesystem::path fsPath(wPath);
    if (fsPath.has_parent_path()) {
        std::filesystem::create_directories(fsPath.parent_path(), ec);
    }

    HRESULT hr = MFStartup(MF_VERSION, MFSTARTUP_NOSOCKET);
    if (FAILED(hr)) {
        LOG_ERROR("MediaCapture", "MFStartup failed for recording: " + hrToHex(hr));
        return false;
    }

    auto cleanupOnFail = [&]() {
        sinkWriter_.Reset();
        hasAudioStream_ = false;
        MFShutdown();
    };

    ComPtr<IMFAttributes> writerAttrs;
    hr = MFCreateAttributes(&writerAttrs, 4);
    if (FAILED(hr) || !writerAttrs) {
        cleanupOnFail();
        return false;
    }

    // Enable hardware H.264 encoder MFT (e.g., NVENC on NVIDIA RTX GPUs)
    writerAttrs->SetUINT32(MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, TRUE);
    writerAttrs->SetUINT32(MF_SINK_WRITER_DISABLE_THROTTLING, TRUE);
    writerAttrs->SetGUID(MF_TRANSCODE_CONTAINERTYPE, MFTranscodeContainerType_MPEG4);

    hr = MFCreateSinkWriterFromURL(wPath.c_str(), nullptr, writerAttrs.Get(), &sinkWriter_);
    if (FAILED(hr) || !sinkWriter_) {
        LOG_ERROR("MediaCapture", "MFCreateSinkWriterFromURL failed: " + hrToHex(hr));
        cleanupOnFail();
        return false;
    }

    width_ = encW;
    height_ = encH;
    fps_ = std::clamp(fps, 15u, 120u);
    const uint32_t bitrateBps = std::clamp(bitrateMbps, 1u, 100u) * 1000000u;

    // 1. Configure H.264 output video stream
    ComPtr<IMFMediaType> videoOutType;
    hr = MFCreateMediaType(&videoOutType);
    if (FAILED(hr)) {
        cleanupOnFail();
        return false;
    }
    videoOutType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    videoOutType->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264);
    videoOutType->SetUINT32(MF_MT_AVG_BITRATE, bitrateBps);
    videoOutType->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    videoOutType->SetUINT32(MF_MT_MPEG2_PROFILE, eAVEncH264VProfile_High);
    MFSetAttributeSize(videoOutType.Get(), MF_MT_FRAME_SIZE, width_, height_);
    MFSetAttributeRatio(videoOutType.Get(), MF_MT_FRAME_RATE, fps_, 1);
    MFSetAttributeRatio(videoOutType.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);

    hr = sinkWriter_->AddStream(videoOutType.Get(), &videoStreamIndex_);
    if (FAILED(hr)) {
        // Retry with Main profile if High profile is rejected
        videoOutType->SetUINT32(MF_MT_MPEG2_PROFILE, eAVEncH264VProfile_Main);
        hr = sinkWriter_->AddStream(videoOutType.Get(), &videoStreamIndex_);
    }
    if (FAILED(hr)) {
        LOG_ERROR("MediaCapture", "SinkWriter AddStream(H264) failed: " + hrToHex(hr));
        cleanupOnFail();
        return false;
    }

    // 2. Configure RGB32 (BGRA) input video type with positive top-down stride
    ComPtr<IMFMediaType> videoInType;
    hr = MFCreateMediaType(&videoInType);
    if (FAILED(hr)) {
        cleanupOnFail();
        return false;
    }
    videoInType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    videoInType->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_RGB32);
    videoInType->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    videoInType->SetUINT32(MF_MT_DEFAULT_STRIDE, width_ * 4u);
    MFSetAttributeSize(videoInType.Get(), MF_MT_FRAME_SIZE, width_, height_);
    MFSetAttributeRatio(videoInType.Get(), MF_MT_FRAME_RATE, fps_, 1);
    MFSetAttributeRatio(videoInType.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);

    hr = sinkWriter_->SetInputMediaType(videoStreamIndex_, videoInType.Get(), nullptr);
    if (FAILED(hr)) {
        LOG_ERROR("MediaCapture", "SinkWriter SetInputMediaType(RGB32) failed: " + hrToHex(hr));
        cleanupOnFail();
        return false;
    }

    // 3. Optional AAC stereo 48kHz audio stream
    hasAudioStream_ = false;
    if (recordAudio) {
        constexpr uint32_t kAudioSampleRate = 48000;
        constexpr uint32_t kAudioChannels = 2;
        constexpr uint32_t kAudioBitsPerSample = 16;

        ComPtr<IMFMediaType> audioOutType;
        ComPtr<IMFMediaType> audioInType;
        if (SUCCEEDED(MFCreateMediaType(&audioOutType)) && SUCCEEDED(MFCreateMediaType(&audioInType))) {
            audioOutType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
            audioOutType->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_AAC);
            audioOutType->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, kAudioBitsPerSample);
            audioOutType->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, kAudioSampleRate);
            audioOutType->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, kAudioChannels);
            audioOutType->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, 24000); // 192 kbps
            audioOutType->SetUINT32(MF_MT_AAC_PAYLOAD_TYPE, 0);

            audioInType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
            audioInType->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_PCM);
            audioInType->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, kAudioBitsPerSample);
            audioInType->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, kAudioSampleRate);
            audioInType->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, kAudioChannels);
            audioInType->SetUINT32(MF_MT_AUDIO_BLOCK_ALIGNMENT, kAudioChannels * (kAudioBitsPerSample / 8));
            audioInType->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND,
                                   kAudioSampleRate * kAudioChannels * (kAudioBitsPerSample / 8));

            if (SUCCEEDED(sinkWriter_->AddStream(audioOutType.Get(), &audioStreamIndex_)) &&
                SUCCEEDED(sinkWriter_->SetInputMediaType(audioStreamIndex_, audioInType.Get(), nullptr))) {
                hasAudioStream_ = true;
            } else {
                LOG_WARN("MediaCapture", "Failed to add AAC audio stream to MP4; continuing video-only");
            }
        }
    }

    hr = sinkWriter_->BeginWriting();
    if (FAILED(hr)) {
        LOG_ERROR("MediaCapture", "SinkWriter BeginWriting failed: " + hrToHex(hr));
        cleanupOnFail();
        return false;
    }

    startTimeUs_ = steadyNowUs();
    audioSampleOffset_ = 0;
    currentPath_ = mp4Path;
    recording_.store(true, std::memory_order_release);

    LOG_INFO("MediaCapture",
             "Started hardware MP4 recording (" + std::to_string(width_) + "x" + std::to_string(height_) +
             " @" + std::to_string(fps_) + "fps, " + std::to_string(bitrateMbps) + " Mbps, audio=" +
             (hasAudioStream_ ? "AAC" : "off") + "): " + mp4Path);
    return true;
}

void MediaCapture::pushVideoFrameBGRA(const uint8_t* bgraData, uint32_t width, uint32_t height) {
    if (!recording_.load(std::memory_order_acquire) || !bgraData || width == 0 || height == 0) {
        return;
    }

    std::lock_guard<std::mutex> lock(mutex_);
    if (!recording_.load(std::memory_order_relaxed) || !sinkWriter_) {
        return;
    }

    const DWORD dstStride = width_ * 4u;
    const DWORD bufferSize = dstStride * height_;

    ComPtr<IMFMediaBuffer> mediaBuf;
    if (FAILED(MFCreateMemoryBuffer(bufferSize, &mediaBuf)) || !mediaBuf) {
        return;
    }

    BYTE* dstPtr = nullptr;
    if (FAILED(mediaBuf->Lock(&dstPtr, nullptr, nullptr)) || !dstPtr) {
        return;
    }

    // Copy top-down BGRA rows (matching positive MF_MT_DEFAULT_STRIDE = width_ * 4 so MP4 is right-side up)
    const uint32_t copyW = std::min(width, width_);
    const uint32_t copyH = std::min(height, height_);
    const size_t srcStride = static_cast<size_t>(width) * 4u;
    const size_t copyBytes = static_cast<size_t>(copyW) * 4u;

    if (copyW == width_ && copyH == height_ && width == width_) {
        std::memcpy(dstPtr, bgraData, bufferSize);
    } else {
        std::memset(dstPtr, 0, bufferSize);
        for (uint32_t y = 0; y < copyH; ++y) {
            std::memcpy(dstPtr + static_cast<size_t>(y) * dstStride,
                        bgraData + static_cast<size_t>(y) * srcStride,
                        copyBytes);
        }
    }

    mediaBuf->Unlock();
    mediaBuf->SetCurrentLength(bufferSize);

    ComPtr<IMFSample> sample;
    if (FAILED(MFCreateSample(&sample)) || !sample) {
        return;
    }
    sample->AddBuffer(mediaBuf.Get());

    const int64_t elapsedUs = std::max<int64_t>(0, steadyNowUs() - startTimeUs_);
    const LONGLONG sampleTime100ns = elapsedUs * 10LL;
    const LONGLONG sampleDuration100ns = 10000000LL / static_cast<LONGLONG>(std::max(fps_, 1u));
    sample->SetSampleTime(sampleTime100ns);
    sample->SetSampleDuration(sampleDuration100ns);

    HRESULT hr = sinkWriter_->WriteSample(videoStreamIndex_, sample.Get());
    if (FAILED(hr)) {
        LOG_WARN("MediaCapture", "WriteSample (video) failed: " + hrToHex(hr));
    }
}

void MediaCapture::pushAudioPcmFloat(const float* stereoInterleaved, size_t frameCount, uint32_t sampleRate) {
    if (!recording_.load(std::memory_order_acquire) || !stereoInterleaved || frameCount == 0) {
        return;
    }

    std::lock_guard<std::mutex> lock(mutex_);
    if (!recording_.load(std::memory_order_relaxed) || !sinkWriter_ || !hasAudioStream_) {
        return;
    }

    const uint32_t sr = (sampleRate > 0) ? sampleRate : 48000u;
    const size_t totalSamples = frameCount * 2;
    const DWORD byteCount = static_cast<DWORD>(totalSamples * sizeof(int16_t));

    ComPtr<IMFMediaBuffer> mediaBuf;
    if (FAILED(MFCreateMemoryBuffer(byteCount, &mediaBuf)) || !mediaBuf) {
        return;
    }

    BYTE* dstPtr = nullptr;
    if (FAILED(mediaBuf->Lock(&dstPtr, nullptr, nullptr)) || !dstPtr) {
        return;
    }

    auto* pcmOut = reinterpret_cast<int16_t*>(dstPtr);
    for (size_t i = 0; i < totalSamples; ++i) {
        const float clamped = std::clamp(stereoInterleaved[i], -1.0f, 1.0f);
        pcmOut[i] = static_cast<int16_t>(std::lrintf(clamped * 32767.0f));
    }

    mediaBuf->Unlock();
    mediaBuf->SetCurrentLength(byteCount);

    ComPtr<IMFSample> sample;
    if (FAILED(MFCreateSample(&sample)) || !sample) {
        return;
    }
    sample->AddBuffer(mediaBuf.Get());

    const LONGLONG sampleTime100ns = (audioSampleOffset_ * 10000000LL) / static_cast<LONGLONG>(sr);
    const LONGLONG sampleDuration100ns = (static_cast<LONGLONG>(frameCount) * 10000000LL) / static_cast<LONGLONG>(sr);
    sample->SetSampleTime(sampleTime100ns);
    sample->SetSampleDuration(sampleDuration100ns);

    audioSampleOffset_ += static_cast<int64_t>(frameCount);

    HRESULT hr = sinkWriter_->WriteSample(audioStreamIndex_, sample.Get());
    if (FAILED(hr)) {
        LOG_WARN("MediaCapture", "WriteSample (audio) failed: " + hrToHex(hr));
    }
}

std::string MediaCapture::stopRecording() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!recording_.load(std::memory_order_acquire)) {
        return {};
    }

    recording_.store(false, std::memory_order_release);

    std::string savedPath = currentPath_;
    if (sinkWriter_) {
        HRESULT hr = sinkWriter_->Finalize();
        if (FAILED(hr)) {
            LOG_WARN("MediaCapture", "SinkWriter Finalize failed: " + hrToHex(hr));
        }
        sinkWriter_.Reset();
    }

    hasAudioStream_ = false;
    currentPath_.clear();
    MFShutdown();

    LOG_INFO("MediaCapture", "Stopped MP4 recording: " + savedPath);
    return savedPath;
}

double MediaCapture::recordingDurationSec() const {
    if (!recording_.load(std::memory_order_acquire)) {
        return 0.0;
    }
    const int64_t elapsedUs = std::max<int64_t>(0, steadyNowUs() - startTimeUs_);
    return static_cast<double>(elapsedUs) / 1000000.0;
}

} // namespace xcited
