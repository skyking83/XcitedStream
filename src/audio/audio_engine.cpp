#include "audio/audio_engine.h"
#include "core/logger.h"

#include <opus.h>

#include <windows.h>
#include <objbase.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <avrt.h>
#include <mmreg.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <string>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace xcited {

namespace {

// Standard WAVEFORMATEXTENSIBLE SubFormat GUIDs (defined locally to avoid ksguid link issues)
constexpr GUID kSubFormatPcm = {
    0x00000001, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71}
};
constexpr GUID kSubFormatIeeeFloat = {
    0x00000003, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71}
};

constexpr uint32_t kOpusSampleRate = 48000;
constexpr uint32_t kOpusPlaybackChannels = 2;
constexpr int kOpusMaxFrameSamples = 5760; // 120ms @ 48kHz
constexpr size_t kOpusMicFrameSamples = 960; // 20ms @ 48kHz mono
// Cap buffered playback audio to ~160ms to prevent drift behind live video
constexpr size_t kMaxLowLatencySamples = (kOpusSampleRate * kOpusPlaybackChannels * 160) / 1000;

struct ScopedComInit {
    HRESULT hr = E_FAIL;
    ScopedComInit() { hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED); }
    ~ScopedComInit() {
        if (SUCCEEDED(hr)) {
            CoUninitialize();
        }
    }
};

struct ScopedMmcss {
    HANDLE handle = nullptr;
    explicit ScopedMmcss(const wchar_t* taskName) {
        DWORD taskIndex = 0;
        handle = AvSetMmThreadCharacteristicsW(taskName, &taskIndex);
    }
    ~ScopedMmcss() {
        if (handle) {
            AvRevertMmThreadCharacteristics(handle);
        }
    }
};

std::wstring utf8ToWide(const std::string& utf8) {
    if (utf8.empty()) return {};
    int len = MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), static_cast<int>(utf8.size()), nullptr, 0);
    if (len <= 0) return {};
    std::wstring out(static_cast<size_t>(len), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), static_cast<int>(utf8.size()), out.data(), len);
    return out;
}

bool isFloatFormat(const WAVEFORMATEX* fmt) {
    if (!fmt) return false;
    if (fmt->wFormatTag == WAVE_FORMAT_IEEE_FLOAT) return true;
    if (fmt->wFormatTag == WAVE_FORMAT_EXTENSIBLE && fmt->cbSize >= 22) {
        const auto* ext = reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(fmt);
        return IsEqualGUID(ext->SubFormat, kSubFormatIeeeFloat) != 0;
    }
    return false;
}

bool isPcmFormat(const WAVEFORMATEX* fmt) {
    if (!fmt) return false;
    if (fmt->wFormatTag == WAVE_FORMAT_PCM) return true;
    if (fmt->wFormatTag == WAVE_FORMAT_EXTENSIBLE && fmt->cbSize >= 22) {
        const auto* ext = reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(fmt);
        return IsEqualGUID(ext->SubFormat, kSubFormatPcm) != 0;
    }
    return false;
}

WAVEFORMATEXTENSIBLE makeStereoFormat(uint32_t sampleRate, uint16_t bitsPerSample, bool asFloat) {
    WAVEFORMATEXTENSIBLE wfx{};
    wfx.Format.wFormatTag = WAVE_FORMAT_EXTENSIBLE;
    wfx.Format.nChannels = 2;
    wfx.Format.nSamplesPerSec = sampleRate;
    wfx.Format.wBitsPerSample = bitsPerSample;
    wfx.Format.nBlockAlign = static_cast<WORD>((wfx.Format.nChannels * bitsPerSample) / 8);
    wfx.Format.nAvgBytesPerSec = sampleRate * wfx.Format.nBlockAlign;
    wfx.Format.cbSize = sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX);
    wfx.Samples.wValidBitsPerSample = bitsPerSample;
    wfx.dwChannelMask = SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT;
    wfx.SubFormat = asFloat ? kSubFormatIeeeFloat : kSubFormatPcm;
    return wfx;
}

HRESULT openAudioEndpoint(EDataFlow flow, ERole role, const std::string& deviceId, ComPtr<IMMDevice>& outDevice) {
    ComPtr<IMMDeviceEnumerator> enumerator;
    HRESULT hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                  __uuidof(IMMDeviceEnumerator), reinterpret_cast<void**>(enumerator.GetAddressOf()));
    if (FAILED(hr)) return hr;

    if (!deviceId.empty()) {
        std::wstring wid = utf8ToWide(deviceId);
        if (SUCCEEDED(enumerator->GetDevice(wid.c_str(), outDevice.GetAddressOf())) && outDevice) {
            return S_OK;
        }
        LOG_WARN("Audio", "Configured audio device ID not found; falling back to default endpoint.");
    }
    return enumerator->GetDefaultAudioEndpoint(flow, role, outDevice.GetAddressOf());
}

void writeStereoFloatToEndpoint(uint8_t* dst,
                                const float* srcStereo,
                                uint32_t frames,
                                const WAVEFORMATEX* fmt) {
    const uint32_t ch = fmt->nChannels;
    if (isFloatFormat(fmt) && fmt->wBitsPerSample == 32) {
        auto* out = reinterpret_cast<float*>(dst);
        if (ch == 2) {
            std::memcpy(out, srcStereo, static_cast<size_t>(frames) * 2 * sizeof(float));
        } else if (ch == 1) {
            for (uint32_t i = 0; i < frames; ++i) {
                out[i] = 0.5f * (srcStereo[i * 2] + srcStereo[i * 2 + 1]);
            }
        } else {
            for (uint32_t i = 0; i < frames; ++i) {
                out[i * ch + 0] = srcStereo[i * 2];
                out[i * ch + 1] = srcStereo[i * 2 + 1];
                for (uint32_t c = 2; c < ch; ++c) {
                    out[i * ch + c] = 0.0f;
                }
            }
        }
    } else if (isPcmFormat(fmt) && fmt->wBitsPerSample == 16) {
        auto* out = reinterpret_cast<int16_t*>(dst);
        auto toInt16 = [](float s) -> int16_t {
            s = std::clamp(s, -1.0f, 1.0f);
            return static_cast<int16_t>(std::lrintf(s * 32767.0f));
        };
        if (ch == 2) {
            for (uint32_t i = 0; i < frames * 2; ++i) {
                out[i] = toInt16(srcStereo[i]);
            }
        } else if (ch == 1) {
            for (uint32_t i = 0; i < frames; ++i) {
                out[i] = toInt16(0.5f * (srcStereo[i * 2] + srcStereo[i * 2 + 1]));
            }
        } else {
            for (uint32_t i = 0; i < frames; ++i) {
                out[i * ch + 0] = toInt16(srcStereo[i * 2]);
                out[i * ch + 1] = toInt16(srcStereo[i * 2 + 1]);
                for (uint32_t c = 2; c < ch; ++c) {
                    out[i * ch + c] = 0;
                }
            }
        }
    } else if (isPcmFormat(fmt) && fmt->wBitsPerSample == 32) {
        auto* out = reinterpret_cast<int32_t*>(dst);
        auto toInt32 = [](float s) -> int32_t {
            s = std::clamp(s, -1.0f, 1.0f);
            return static_cast<int32_t>(std::llround(static_cast<double>(s) * 2147483647.0));
        };
        for (uint32_t i = 0; i < frames; ++i) {
            if (ch == 1) {
                out[i] = toInt32(0.5f * (srcStereo[i * 2] + srcStereo[i * 2 + 1]));
            } else {
                out[i * ch + 0] = toInt32(srcStereo[i * 2]);
                out[i * ch + 1] = toInt32(srcStereo[i * 2 + 1]);
                for (uint32_t c = 2; c < ch; ++c) {
                    out[i * ch + c] = 0;
                }
            }
        }
    } else {
        std::memset(dst, 0, static_cast<size_t>(frames) * fmt->nBlockAlign);
    }
}

void extractMonoFloatFromCapture(const uint8_t* src,
                                 uint32_t frames,
                                 const WAVEFORMATEX* fmt,
                                 bool silent,
                                 float gain,
                                 std::vector<float>& outMono) {
    outMono.resize(frames);
    if (silent || !src || gain <= 0.0f) {
        std::fill(outMono.begin(), outMono.end(), 0.0f);
        return;
    }

    const uint32_t ch = std::max<uint32_t>(1, fmt->nChannels);
    const float invCh = 1.0f / static_cast<float>(ch);

    if (isFloatFormat(fmt) && fmt->wBitsPerSample == 32) {
        const auto* in = reinterpret_cast<const float*>(src);
        for (uint32_t i = 0; i < frames; ++i) {
            float sum = 0.0f;
            for (uint32_t c = 0; c < ch; ++c) {
                sum += in[i * ch + c];
            }
            outMono[i] = std::clamp(sum * invCh * gain, -1.0f, 1.0f);
        }
    } else if (isPcmFormat(fmt) && fmt->wBitsPerSample == 16) {
        const auto* in = reinterpret_cast<const int16_t*>(src);
        constexpr float kInv32768 = 1.0f / 32768.0f;
        for (uint32_t i = 0; i < frames; ++i) {
            float sum = 0.0f;
            for (uint32_t c = 0; c < ch; ++c) {
                sum += static_cast<float>(in[i * ch + c]) * kInv32768;
            }
            outMono[i] = std::clamp(sum * invCh * gain, -1.0f, 1.0f);
        }
    } else if (isPcmFormat(fmt) && fmt->wBitsPerSample == 32) {
        const auto* in = reinterpret_cast<const int32_t*>(src);
        constexpr double kInvInt32 = 1.0 / 2147483648.0;
        for (uint32_t i = 0; i < frames; ++i) {
            double sum = 0.0;
            for (uint32_t c = 0; c < ch; ++c) {
                sum += static_cast<double>(in[i * ch + c]) * kInvInt32;
            }
            outMono[i] = std::clamp(static_cast<float>(sum * invCh) * gain, -1.0f, 1.0f);
        }
    } else {
        std::fill(outMono.begin(), outMono.end(), 0.0f);
    }
}

} // namespace

AudioEngine::AudioEngine() {
    pcmRing_.resize(kPcmRingCapacitySamples, 0.0f);
}

AudioEngine::~AudioEngine() {
    stopMicrophone();
    stopPlayback();
}

bool AudioEngine::startPlayback(const AudioSettings& settings) {
    stopPlayback();

    volume_.store(std::clamp(settings.volume, 0.0f, 2.0f));
    muted_.store(!settings.enabled);

    {
        std::lock_guard<std::mutex> lock(pcmMutex_);
        int err = OPUS_OK;
        opusDec_ = opus_decoder_create(kOpusSampleRate, kOpusPlaybackChannels, &err);
        if (err != OPUS_OK || !opusDec_) {
            LOG_ERROR("Audio", "Failed to create Opus decoder: err=" + std::to_string(err));
            opusDec_ = nullptr;
            return false;
        }
        pcmReadPos_ = 0;
        pcmWritePos_ = 0;
        pcmCount_ = 0;
    }

    playbackRunning_.store(true);
    playbackThread_ = std::thread(&AudioEngine::playbackThreadFunc, this, settings);
    LOG_INFO("Audio", std::string("Audio playback started (requested exclusive=") +
                          (settings.exclusiveMode ? "true" : "false") + ")");
    return true;
}

void AudioEngine::stopPlayback() {
    playbackRunning_.store(false);
    if (playbackThread_.joinable()) {
        playbackThread_.join();
    }
    exclusiveActive_.store(false);

    std::lock_guard<std::mutex> lock(pcmMutex_);
    if (opusDec_) {
        opus_decoder_destroy(opusDec_);
        opusDec_ = nullptr;
    }
    pcmReadPos_ = 0;
    pcmWritePos_ = 0;
    pcmCount_ = 0;
}

bool AudioEngine::startMicrophone(const AudioSettings& settings, MicOpusCallback cb) {
    stopMicrophone();

    micMuted_.store(settings.micMuted);
    micGain_.store(std::clamp(settings.micGain, 0.0f, 4.0f));
    micCallback_ = std::move(cb);

    int err = OPUS_OK;
    opusEnc_ = opus_encoder_create(kOpusSampleRate, 1, OPUS_APPLICATION_VOIP, &err);
    if (err != OPUS_OK || !opusEnc_) {
        LOG_ERROR("Audio", "Failed to create Opus mic encoder: err=" + std::to_string(err));
        opusEnc_ = nullptr;
        return false;
    }
    opus_encoder_ctl(opusEnc_, OPUS_SET_BITRATE(32000));
    opus_encoder_ctl(opusEnc_, OPUS_SET_SIGNAL(OPUS_SIGNAL_VOICE));
    opus_encoder_ctl(opusEnc_, OPUS_SET_INBAND_FEC(1));
    opus_encoder_ctl(opusEnc_, OPUS_SET_COMPLEXITY(5));

    micRunning_.store(true);
    micThread_ = std::thread(&AudioEngine::micCaptureThreadFunc, this, settings);
    LOG_INFO("Audio", "Microphone capture uplink started.");
    return true;
}

void AudioEngine::stopMicrophone() {
    micRunning_.store(false);
    if (micThread_.joinable()) {
        micThread_.join();
    }
    if (opusEnc_) {
        opus_encoder_destroy(opusEnc_);
        opusEnc_ = nullptr;
    }
    micCallback_ = nullptr;
}

void AudioEngine::updateSettings(const AudioSettings& settings) {
    volume_.store(std::clamp(settings.volume, 0.0f, 2.0f));
    muted_.store(!settings.enabled);
    micMuted_.store(settings.micMuted);
    micGain_.store(std::clamp(settings.micGain, 0.0f, 4.0f));
}

void AudioEngine::setRecordedPcmCallback(RecordedPcmCallback cb) {
    std::lock_guard<std::mutex> lock(recCbMutex_);
    recPcmCallback_ = std::move(cb);
}

void AudioEngine::pushIncomingOpus(const uint8_t* opusData, size_t size) {
    if (!playbackRunning_.load() || !opusData || size == 0) {
        return;
    }

    std::vector<float> decoded(static_cast<size_t>(kOpusMaxFrameSamples) * kOpusPlaybackChannels);

    std::lock_guard<std::mutex> lock(pcmMutex_);
    if (!opusDec_) {
        return;
    }

    int decodedFrames = opus_decode_float(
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
    // Trim excess buffered samples to keep live stream audio tightly synced
    if (pcmCount_ + samplesToWrite > kMaxLowLatencySamples) {
        size_t excess = (pcmCount_ + samplesToWrite) - kMaxLowLatencySamples;
        // Keep stereo pair alignment
        excess = (excess + 1) & ~static_cast<size_t>(1);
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

void AudioEngine::playbackThreadFunc(AudioSettings settings) {
    ScopedComInit comInit;
    ScopedMmcss mmcss(L"Pro Audio");

    ComPtr<IMMDevice> device;
    HRESULT hr = openAudioEndpoint(eRender, eConsole, settings.outputDeviceId, device);
    if (FAILED(hr) || !device) {
        LOG_ERROR("Audio", "Failed to open WASAPI render endpoint.");
        playbackRunning_.store(false);
        return;
    }

    HANDLE hEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!hEvent) {
        LOG_ERROR("Audio", "Failed to create WASAPI render event.");
        playbackRunning_.store(false);
        return;
    }

    ComPtr<IAudioClient> audioClient;
    ComPtr<IAudioClient3> audioClient3;
    WAVEFORMATEX* mixFmtOwned = nullptr;
    WAVEFORMATEXTENSIBLE exclusiveFmt{};
    const WAVEFORMATEX* activeFmt = nullptr;
    bool usingExclusive = false;

    auto initExclusive = [&]() -> bool {
        ComPtr<IAudioClient> client;
        if (FAILED(device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                                    reinterpret_cast<void**>(client.GetAddressOf())))) {
            return false;
        }

        const WAVEFORMATEXTENSIBLE candidates[2] = {
            makeStereoFormat(kOpusSampleRate, 32, true),
            makeStereoFormat(kOpusSampleRate, 16, false),
        };

        bool foundFormat = false;
        for (const auto& cand : candidates) {
            HRESULT sup = client->IsFormatSupported(AUDCLNT_SHAREMODE_EXCLUSIVE,
                                                    reinterpret_cast<const WAVEFORMATEX*>(&cand), nullptr);
            if (sup == S_OK) {
                exclusiveFmt = cand;
                foundFormat = true;
                break;
            }
        }
        if (!foundFormat) {
            return false;
        }

        REFERENCE_TIME defPeriod = 0, minPeriod = 0;
        if (FAILED(client->GetDevicePeriod(&defPeriod, &minPeriod)) || minPeriod <= 0) {
            minPeriod = 100000; // 10ms fallback
        }

        HRESULT initHr = client->Initialize(
            AUDCLNT_SHAREMODE_EXCLUSIVE,
            AUDCLNT_STREAMFLAGS_EVENTCALLBACK,
            minPeriod,
            minPeriod,
            reinterpret_cast<const WAVEFORMATEX*>(&exclusiveFmt),
            nullptr);

        if (initHr == AUDCLNT_E_BUFFER_SIZE_NOT_ALIGNED) {
            UINT32 alignedFrames = 0;
            if (SUCCEEDED(client->GetBufferSize(&alignedFrames)) && alignedFrames > 0) {
                REFERENCE_TIME alignedPeriod = static_cast<REFERENCE_TIME>(
                    (10000000.0 * static_cast<double>(alignedFrames) /
                     static_cast<double>(exclusiveFmt.Format.nSamplesPerSec)) + 0.5);
                client.Reset();
                if (SUCCEEDED(device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                                               reinterpret_cast<void**>(client.GetAddressOf())))) {
                    initHr = client->Initialize(
                        AUDCLNT_SHAREMODE_EXCLUSIVE,
                        AUDCLNT_STREAMFLAGS_EVENTCALLBACK,
                        alignedPeriod,
                        alignedPeriod,
                        reinterpret_cast<const WAVEFORMATEX*>(&exclusiveFmt),
                        nullptr);
                }
            }
        }

        if (FAILED(initHr)) {
            return false;
        }

        audioClient = client;
        activeFmt = reinterpret_cast<const WAVEFORMATEX*>(&exclusiveFmt);
        usingExclusive = true;
        return true;
    };

    if (settings.exclusiveMode) {
        if (initExclusive()) {
            exclusiveActive_.store(true);
            LOG_INFO("Audio", "WASAPI Exclusive Mode active (" +
                                  std::to_string(activeFmt->nSamplesPerSec) + "Hz, " +
                                  std::to_string(activeFmt->wBitsPerSample) + "-bit).");
        } else {
            LOG_WARN("Audio", "WASAPI Exclusive Mode unavailable on this endpoint; falling back to IAudioClient3 low-latency shared mode.");
        }
    }

    if (!usingExclusive) {
        exclusiveActive_.store(false);
        bool sharedInitialized = false;

        if (SUCCEEDED(device->Activate(__uuidof(IAudioClient3), CLSCTX_ALL, nullptr,
                                       reinterpret_cast<void**>(audioClient3.GetAddressOf()))) && audioClient3) {
            if (SUCCEEDED(audioClient3->GetMixFormat(&mixFmtOwned)) && mixFmtOwned) {
                UINT32 defaultPeriod = 0, fundamentalPeriod = 0, minPeriod = 0, maxPeriod = 0;
                if (SUCCEEDED(audioClient3->GetSharedModeEnginePeriod(
                        mixFmtOwned, &defaultPeriod, &fundamentalPeriod, &minPeriod, &maxPeriod)) &&
                    minPeriod > 0) {
                    HRESULT initHr = audioClient3->InitializeSharedAudioStream(
                        AUDCLNT_STREAMFLAGS_EVENTCALLBACK, minPeriod, mixFmtOwned, nullptr);
                    if (SUCCEEDED(initHr)) {
                        audioClient = audioClient3;
                        activeFmt = mixFmtOwned;
                        sharedInitialized = true;
                        double periodMs = (1000.0 * static_cast<double>(minPeriod)) /
                                          static_cast<double>(mixFmtOwned->nSamplesPerSec);
                        LOG_INFO("Audio", "WASAPI IAudioClient3 low-latency shared mode active (" +
                                              std::to_string(mixFmtOwned->nSamplesPerSec) + "Hz, period=" +
                                              std::to_string(periodMs).substr(0, 4) + "ms).");
                    }
                }
            }
        }

        if (!sharedInitialized) {
            audioClient3.Reset();
            audioClient.Reset();
            if (mixFmtOwned) {
                CoTaskMemFree(mixFmtOwned);
                mixFmtOwned = nullptr;
            }
            hr = device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                                  reinterpret_cast<void**>(audioClient.GetAddressOf()));
            if (FAILED(hr) || !audioClient) {
                LOG_ERROR("Audio", "Failed to activate IAudioClient for playback.");
                CloseHandle(hEvent);
                playbackRunning_.store(false);
                return;
            }
            hr = audioClient->GetMixFormat(&mixFmtOwned);
            if (FAILED(hr) || !mixFmtOwned) {
                LOG_ERROR("Audio", "Failed to query WASAPI mix format.");
                CloseHandle(hEvent);
                playbackRunning_.store(false);
                return;
            }
            hr = audioClient->Initialize(
                AUDCLNT_SHAREMODE_SHARED,
                AUDCLNT_STREAMFLAGS_EVENTCALLBACK,
                0,
                0,
                mixFmtOwned,
                nullptr);
            if (FAILED(hr)) {
                LOG_ERROR("Audio", "Failed to initialize WASAPI shared stream.");
                CoTaskMemFree(mixFmtOwned);
                CloseHandle(hEvent);
                playbackRunning_.store(false);
                return;
            }
            activeFmt = mixFmtOwned;
            LOG_INFO("Audio", "WASAPI standard shared mode active (" +
                                  std::to_string(mixFmtOwned->nSamplesPerSec) + "Hz).");
        }
    }

    UINT32 bufferFrames = 0;
    ComPtr<IAudioRenderClient> renderClient;
    if (FAILED(audioClient->SetEventHandle(hEvent)) ||
        FAILED(audioClient->GetBufferSize(&bufferFrames)) ||
        FAILED(audioClient->GetService(__uuidof(IAudioRenderClient),
                                       reinterpret_cast<void**>(renderClient.GetAddressOf())))) {
        LOG_ERROR("Audio", "Failed to bind WASAPI event or render client.");
        if (mixFmtOwned) CoTaskMemFree(mixFmtOwned);
        CloseHandle(hEvent);
        playbackRunning_.store(false);
        return;
    }

    // Prime buffer with silence before Start()
    BYTE* primeData = nullptr;
    if (SUCCEEDED(renderClient->GetBuffer(bufferFrames, &primeData)) && primeData) {
        std::memset(primeData, 0, static_cast<size_t>(bufferFrames) * activeFmt->nBlockAlign);
        renderClient->ReleaseBuffer(bufferFrames, AUDCLNT_BUFFERFLAGS_SILENT);
    }

    if (FAILED(audioClient->Start())) {
        LOG_ERROR("Audio", "Failed to start WASAPI playback stream.");
        if (mixFmtOwned) CoTaskMemFree(mixFmtOwned);
        CloseHandle(hEvent);
        playbackRunning_.store(false);
        return;
    }

    const uint32_t outSampleRate = activeFmt->nSamplesPerSec;
    const double resampleStep = static_cast<double>(kOpusSampleRate) / static_cast<double>(outSampleRate);
    double resamplePhase = 0.0;
    float prevL = 0.0f;
    float prevR = 0.0f;

    std::vector<float> pulled48k;
    std::vector<float> resampledStereo;

    auto popStereoFrames48k = [&](size_t frameCount, std::vector<float>& dst) {
        const size_t sampleCount = frameCount * 2;
        dst.assign(sampleCount, 0.0f);
        size_t copied = 0;
        {
            std::lock_guard<std::mutex> lock(pcmMutex_);
            copied = std::min(sampleCount, pcmCount_);
            if (copied > 0) {
                const size_t firstPart = std::min(copied, kPcmRingCapacitySamples - pcmReadPos_);
                std::memcpy(dst.data(), pcmRing_.data() + pcmReadPos_, firstPart * sizeof(float));
                if (copied > firstPart) {
                    std::memcpy(dst.data() + firstPart, pcmRing_.data(), (copied - firstPart) * sizeof(float));
                }
                pcmReadPos_ = (pcmReadPos_ + copied) % kPcmRingCapacitySamples;
                pcmCount_ -= copied;
            }
        }
        const float gain = muted_.load() ? 0.0f : volume_.load();
        if (gain == 0.0f) {
            std::fill(dst.begin(), dst.end(), 0.0f);
        } else if (gain != 1.0f) {
            for (size_t i = 0; i < copied; ++i) {
                dst[i] = std::clamp(dst[i] * gain, -1.0f, 1.0f);
            }
        }
    };

    while (playbackRunning_.load()) {
        DWORD waitRes = WaitForSingleObject(hEvent, 50);
        if (!playbackRunning_.load()) {
            break;
        }
        if (waitRes != WAIT_OBJECT_0 && waitRes != WAIT_TIMEOUT) {
            break;
        }

        UINT32 framesToWrite = 0;
        if (usingExclusive) {
            framesToWrite = bufferFrames;
        } else {
            UINT32 padding = 0;
            if (FAILED(audioClient->GetCurrentPadding(&padding))) {
                break;
            }
            framesToWrite = (bufferFrames > padding) ? (bufferFrames - padding) : 0;
        }
        if (framesToWrite == 0) {
            continue;
        }

        BYTE* outBuf = nullptr;
        hr = renderClient->GetBuffer(framesToWrite, &outBuf);
        if (FAILED(hr) || !outBuf) {
            if (hr == AUDCLNT_E_DEVICE_INVALIDATED) {
                LOG_WARN("Audio", "Audio output device invalidated.");
                break;
            }
            continue;
        }

        if (outSampleRate == kOpusSampleRate) {
            popStereoFrames48k(framesToWrite, pulled48k);
            writeStereoFloatToEndpoint(outBuf, pulled48k.data(), framesToWrite, activeFmt);

            RecordedPcmCallback recCb;
            {
                std::lock_guard<std::mutex> lock(recCbMutex_);
                recCb = recPcmCallback_;
            }
            if (recCb) {
                recCb(pulled48k.data(), framesToWrite, kOpusSampleRate);
            }
        } else {
            // Linear resampling from 48kHz stereo to endpoint sample rate
            const double endPos = resamplePhase + static_cast<double>(framesToWrite) * resampleStep;
            const size_t needed48k = static_cast<size_t>(std::floor(endPos));
            popStereoFrames48k(needed48k, pulled48k);

            RecordedPcmCallback recCb;
            {
                std::lock_guard<std::mutex> lock(recCbMutex_);
                recCb = recPcmCallback_;
            }
            if (recCb && needed48k > 0) {
                recCb(pulled48k.data(), needed48k, kOpusSampleRate);
            }

            resampledStereo.resize(static_cast<size_t>(framesToWrite) * 2);
            double pos = resamplePhase;
            for (uint32_t i = 0; i < framesToWrite; ++i) {
                const size_t idx = static_cast<size_t>(std::floor(pos));
                const float frac = static_cast<float>(pos - static_cast<double>(idx));
                float l0 = prevL, r0 = prevR, l1 = prevL, r1 = prevR;
                if (needed48k > 0) {
                    if (idx > 0) {
                        const size_t prevIdx = std::min(idx - 1, needed48k - 1);
                        l0 = pulled48k[prevIdx * 2 + 0];
                        r0 = pulled48k[prevIdx * 2 + 1];
                    }
                    const size_t curIdx = std::min(idx, needed48k - 1);
                    l1 = pulled48k[curIdx * 2 + 0];
                    r1 = pulled48k[curIdx * 2 + 1];
                }
                resampledStereo[i * 2 + 0] = l0 + (l1 - l0) * frac;
                resampledStereo[i * 2 + 1] = r0 + (r1 - r0) * frac;
                pos += resampleStep;
            }
            if (needed48k > 0) {
                prevL = pulled48k[(needed48k - 1) * 2 + 0];
                prevR = pulled48k[(needed48k - 1) * 2 + 1];
            }
            resamplePhase = std::clamp(pos - static_cast<double>(needed48k), 0.0, 1.0);
            writeStereoFloatToEndpoint(outBuf, resampledStereo.data(), framesToWrite, activeFmt);
        }

        renderClient->ReleaseBuffer(framesToWrite, 0);
    }

    audioClient->Stop();
    if (mixFmtOwned) {
        CoTaskMemFree(mixFmtOwned);
    }
    CloseHandle(hEvent);
    exclusiveActive_.store(false);
}

void AudioEngine::micCaptureThreadFunc(AudioSettings settings) {
    ScopedComInit comInit;
    ScopedMmcss mmcss(L"Pro Audio");

    ComPtr<IMMDevice> device;
    HRESULT hr = openAudioEndpoint(eCapture, eCommunications, settings.inputDeviceId, device);
    if (FAILED(hr) || !device) {
        LOG_WARN("Audio", "Failed to open WASAPI microphone endpoint.");
        micRunning_.store(false);
        return;
    }

    ComPtr<IAudioClient> audioClient;
    hr = device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                          reinterpret_cast<void**>(audioClient.GetAddressOf()));
    if (FAILED(hr) || !audioClient) {
        LOG_WARN("Audio", "Failed to activate WASAPI capture IAudioClient.");
        micRunning_.store(false);
        return;
    }

    WAVEFORMATEX* mixFmt = nullptr;
    hr = audioClient->GetMixFormat(&mixFmt);
    if (FAILED(hr) || !mixFmt) {
        LOG_WARN("Audio", "Failed to query WASAPI microphone mix format.");
        micRunning_.store(false);
        return;
    }

    HANDLE hEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!hEvent) {
        CoTaskMemFree(mixFmt);
        micRunning_.store(false);
        return;
    }

    hr = audioClient->Initialize(
        AUDCLNT_SHAREMODE_SHARED,
        AUDCLNT_STREAMFLAGS_EVENTCALLBACK,
        200000, // 20ms
        0,
        mixFmt,
        nullptr);
    if (FAILED(hr)) {
        hr = audioClient->Initialize(
            AUDCLNT_SHAREMODE_SHARED,
            AUDCLNT_STREAMFLAGS_EVENTCALLBACK,
            0,
            0,
            mixFmt,
            nullptr);
    }
    if (FAILED(hr)) {
        LOG_WARN("Audio", "Failed to initialize WASAPI microphone stream.");
        CoTaskMemFree(mixFmt);
        CloseHandle(hEvent);
        micRunning_.store(false);
        return;
    }

    ComPtr<IAudioCaptureClient> captureClient;
    if (FAILED(audioClient->SetEventHandle(hEvent)) ||
        FAILED(audioClient->GetService(__uuidof(IAudioCaptureClient),
                                       reinterpret_cast<void**>(captureClient.GetAddressOf())))) {
        LOG_WARN("Audio", "Failed to bind WASAPI capture client.");
        CoTaskMemFree(mixFmt);
        CloseHandle(hEvent);
        micRunning_.store(false);
        return;
    }

    if (FAILED(audioClient->Start())) {
        LOG_WARN("Audio", "Failed to start WASAPI microphone capture.");
        CoTaskMemFree(mixFmt);
        CloseHandle(hEvent);
        micRunning_.store(false);
        return;
    }

    const uint32_t inRate = mixFmt->nSamplesPerSec;
    const double stepInPerOut = static_cast<double>(inRate) / static_cast<double>(kOpusSampleRate);
    double resamplePos = 0.0;
    float prevSample = 0.0f;

    std::vector<float> capturedMono;
    std::vector<float> mono48kAccum;
    mono48kAccum.reserve(kOpusMicFrameSamples * 4);
    std::vector<uint8_t> opusOut(1275);

    while (micRunning_.load()) {
        DWORD waitRes = WaitForSingleObject(hEvent, 50);
        if (!micRunning_.load()) {
            break;
        }
        if (waitRes != WAIT_OBJECT_0 && waitRes != WAIT_TIMEOUT) {
            break;
        }

        UINT32 packetFrames = 0;
        while (micRunning_.load() && SUCCEEDED(captureClient->GetNextPacketSize(&packetFrames)) && packetFrames > 0) {
            BYTE* data = nullptr;
            UINT32 numFrames = 0;
            DWORD flags = 0;
            hr = captureClient->GetBuffer(&data, &numFrames, &flags, nullptr, nullptr);
            if (FAILED(hr)) {
                break;
            }

            const bool silent = (flags & AUDCLNT_BUFFERFLAGS_SILENT) != 0 || micMuted_.load();
            extractMonoFloatFromCapture(data, numFrames, mixFmt, silent, micGain_.load(), capturedMono);
            captureClient->ReleaseBuffer(numFrames);

            if (inRate == kOpusSampleRate) {
                mono48kAccum.insert(mono48kAccum.end(), capturedMono.begin(), capturedMono.end());
            } else if (!capturedMono.empty()) {
                while (resamplePos < static_cast<double>(capturedMono.size())) {
                    const int64_t idx = static_cast<int64_t>(std::floor(resamplePos));
                    const float frac = static_cast<float>(resamplePos - static_cast<double>(idx));
                    const float s0 = (idx <= 0) ? prevSample : capturedMono[static_cast<size_t>(idx - 1)];
                    const float s1 = capturedMono[std::min<size_t>(static_cast<size_t>(std::max<int64_t>(0, idx)),
                                                                   capturedMono.size() - 1)];
                    mono48kAccum.push_back(s0 + (s1 - s0) * frac);
                    resamplePos += stepInPerOut;
                }
                prevSample = capturedMono.back();
                resamplePos -= static_cast<double>(capturedMono.size());
            }

            while (mono48kAccum.size() >= kOpusMicFrameSamples && opusEnc_) {
                opus_int32 encodedBytes = opus_encode_float(
                    opusEnc_,
                    mono48kAccum.data(),
                    static_cast<int>(kOpusMicFrameSamples),
                    opusOut.data(),
                    static_cast<opus_int32>(opusOut.size()));
                if (encodedBytes > 0 && micCallback_) {
                    micCallback_(opusOut.data(), static_cast<size_t>(encodedBytes),
                                 static_cast<uint32_t>(kOpusMicFrameSamples));
                }
                mono48kAccum.erase(mono48kAccum.begin(),
                                   mono48kAccum.begin() + static_cast<std::ptrdiff_t>(kOpusMicFrameSamples));
            }
        }
    }

    audioClient->Stop();
    CoTaskMemFree(mixFmt);
    CloseHandle(hEvent);
}

} // namespace xcited
