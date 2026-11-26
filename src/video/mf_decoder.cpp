#include "video/mf_decoder.h"
#include "core/logger.h"

#include <mfapi.h>
#include <mfidl.h>
#include <mftransform.h>
#include <mferror.h>
#include <codecapi.h>
#include <icodecapi.h>
#include <d3d10.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <iomanip>
#include <sstream>

using Microsoft::WRL::ComPtr;

namespace xcited {

namespace {

// CODECAPI_AVLowLatencyMode {9C27891A-ED7A-40E1-88E8-B22727A024EE}
// Defined locally to avoid requiring strmiids.lib.
constexpr GUID kCodecApiAvLowLatencyMode = {
    0x9c27891a, 0xed7a, 0x40e1, { 0x88, 0xe8, 0xb2, 0x27, 0x27, 0xa0, 0x24, 0xee }
};

double nowMs() {
    using namespace std::chrono;
    return duration<double, std::milli>(steady_clock::now().time_since_epoch()).count();
}

std::string hrToHex(HRESULT hr) {
    std::ostringstream oss;
    oss << "0x" << std::hex << std::uppercase << std::setw(8) << std::setfill('0')
        << static_cast<uint32_t>(hr);
    return oss.str();
}

void extractDimensionsFromType(IMFMediaType* mediaType, uint32_t& outW, uint32_t& outH) {
    if (!mediaType) {
        return;
    }

    MFVideoArea aperture{};
    UINT32 blobSize = 0;
    if (SUCCEEDED(mediaType->GetBlob(MF_MT_MINIMUM_DISPLAY_APERTURE,
                                     reinterpret_cast<UINT8*>(&aperture),
                                     sizeof(aperture),
                                     &blobSize)) &&
        blobSize == sizeof(aperture) && aperture.Area.cx > 0 && aperture.Area.cy > 0) {
        outW = static_cast<uint32_t>(aperture.Area.cx);
        outH = static_cast<uint32_t>(aperture.Area.cy);
        return;
    }

    if (SUCCEEDED(mediaType->GetBlob(MF_MT_GEOMETRIC_APERTURE,
                                     reinterpret_cast<UINT8*>(&aperture),
                                     sizeof(aperture),
                                     &blobSize)) &&
        blobSize == sizeof(aperture) && aperture.Area.cx > 0 && aperture.Area.cy > 0) {
        outW = static_cast<uint32_t>(aperture.Area.cx);
        outH = static_cast<uint32_t>(aperture.Area.cy);
        return;
    }

    UINT32 w = 0;
    UINT32 h = 0;
    if (SUCCEEDED(MFGetAttributeSize(mediaType, MF_MT_FRAME_SIZE, &w, &h)) && w > 0 && h > 0) {
        outW = w;
        outH = h;
    }
}

bool selectNv12OutputType(IMFTransform* decoder, uint32_t& width, uint32_t& height, std::string& lastError) {
    for (DWORD idx = 0;; ++idx) {
        ComPtr<IMFMediaType> availType;
        HRESULT hr = decoder->GetOutputAvailableType(0, idx, &availType);
        if (hr == MF_E_NO_MORE_TYPES) {
            break;
        }
        if (FAILED(hr) || !availType) {
            continue;
        }

        GUID subtype{};
        if (SUCCEEDED(availType->GetGUID(MF_MT_SUBTYPE, &subtype)) && subtype == MFVideoFormat_NV12) {
            hr = decoder->SetOutputType(0, availType.Get(), 0);
            if (SUCCEEDED(hr)) {
                extractDimensionsFromType(availType.Get(), width, height);
                return true;
            }
        }
    }

    lastError = "No compatible NV12 output media type found on H.264 MFT";
    return false;
}

} // namespace

MfH264Decoder::MfH264Decoder() = default;

MfH264Decoder::~MfH264Decoder() {
    shutdown();
}

bool MfH264Decoder::init(ID3D11Device* d3dDevice, uint32_t initialWidth, uint32_t initialHeight) {
    shutdown();

    width_ = (initialWidth > 0) ? initialWidth : 1920;
    height_ = (initialHeight > 0) ? initialHeight : 1080;
    lastError_.clear();

    HRESULT hr = MFStartup(MF_VERSION, MFSTARTUP_NOSOCKET);
    if (FAILED(hr)) {
        lastError_ = "MFStartup failed: " + hrToHex(hr);
        LOG_ERROR("MfDecoder", lastError_);
        return false;
    }
    mfStarted_ = true;

    if (d3dDevice != nullptr) {
        d3dDevice_ = d3dDevice;

        // Enable multithread protection on the shared D3D11 device for zero-copy DXVA decode
        ComPtr<ID3D10Multithread> multithread;
        if (SUCCEEDED(d3dDevice_->QueryInterface(IID_PPV_ARGS(&multithread))) && multithread) {
            multithread->SetMultithreadProtected(TRUE);
        }

        hr = MFCreateDXGIDeviceManager(&resetToken_, &dxgiManager_);
        if (SUCCEEDED(hr) && dxgiManager_) {
            hr = dxgiManager_->ResetDevice(d3dDevice_.Get(), resetToken_);
            if (FAILED(hr)) {
                LOG_WARN("MfDecoder", "IMFDXGIDeviceManager::ResetDevice failed (" + hrToHex(hr) + "), falling back to CPU decode");
                dxgiManager_.Reset();
            }
        } else {
            LOG_WARN("MfDecoder", "MFCreateDXGIDeviceManager failed (" + hrToHex(hr) + "), falling back to CPU decode");
            dxgiManager_.Reset();
        }
    }

    // Enumerate synchronous H.264 video decoder MFT (Microsoft inbox H.264 MFT supports D3D11VA/NVDEC)
    MFT_REGISTER_TYPE_INFO inputInfo{ MFMediaType_Video, MFVideoFormat_H264 };
    MFT_REGISTER_TYPE_INFO outputInfo{ MFMediaType_Video, MFVideoFormat_NV12 };

    IMFActivate** ppActivate = nullptr;
    UINT32 count = 0;
    hr = MFTEnumEx(MFT_CATEGORY_VIDEO_DECODER,
                   MFT_ENUM_FLAG_SYNCMFT | MFT_ENUM_FLAG_LOCALMFT | MFT_ENUM_FLAG_SORTANDFILTER,
                   &inputInfo,
                   &outputInfo,
                   &ppActivate,
                   &count);

    if (FAILED(hr) || count == 0 || !ppActivate) {
        // Retry without output type restriction
        if (ppActivate) {
            for (UINT32 i = 0; i < count; ++i) {
                if (ppActivate[i]) ppActivate[i]->Release();
            }
            CoTaskMemFree(ppActivate);
            ppActivate = nullptr;
            count = 0;
        }
        hr = MFTEnumEx(MFT_CATEGORY_VIDEO_DECODER,
                       MFT_ENUM_FLAG_SYNCMFT | MFT_ENUM_FLAG_LOCALMFT | MFT_ENUM_FLAG_SORTANDFILTER,
                       &inputInfo,
                       nullptr,
                       &ppActivate,
                       &count);
    }

    if (FAILED(hr) || count == 0 || !ppActivate) {
        lastError_ = "MFTEnumEx found no H.264 video decoder MFT: " + hrToHex(hr);
        LOG_ERROR("MfDecoder", lastError_);
        shutdown();
        return false;
    }

    // Prefer a D3D11-aware decoder MFT when DXGI device manager is available
    for (UINT32 i = 0; i < count; ++i) {
        if (!ppActivate[i]) {
            continue;
        }
        ComPtr<IMFTransform> candidate;
        if (FAILED(ppActivate[i]->ActivateObject(IID_PPV_ARGS(&candidate))) || !candidate) {
            continue;
        }

        ComPtr<IMFAttributes> attrs;
        UINT32 d3d11Aware = 0;
        if (SUCCEEDED(candidate->GetAttributes(&attrs)) && attrs) {
            attrs->GetUINT32(MF_SA_D3D11_AWARE, &d3d11Aware);
        }

        if (!decoder_) {
            decoder_ = candidate;
        }
        if (dxgiManager_ && d3d11Aware != 0) {
            decoder_ = candidate;
            break;
        }
    }

    for (UINT32 i = 0; i < count; ++i) {
        if (ppActivate[i]) {
            ppActivate[i]->Release();
        }
    }
    CoTaskMemFree(ppActivate);

    if (!decoder_) {
        lastError_ = "Failed to activate any H.264 decoder MFT";
        LOG_ERROR("MfDecoder", lastError_);
        shutdown();
        return false;
    }

    // Enable ultra-low-latency mode (0-frame decoder buffering)
    ComPtr<IMFAttributes> mftAttrs;
    if (SUCCEEDED(decoder_->GetAttributes(&mftAttrs)) && mftAttrs) {
        mftAttrs->SetUINT32(MF_LOW_LATENCY, TRUE);

        UINT32 d3d11Aware = 0;
        mftAttrs->GetUINT32(MF_SA_D3D11_AWARE, &d3d11Aware);
        if (dxgiManager_ && d3d11Aware != 0) {
            hr = decoder_->ProcessMessage(MFT_MESSAGE_SET_D3D_MANAGER,
                                          reinterpret_cast<ULONG_PTR>(dxgiManager_.Get()));
            if (SUCCEEDED(hr)) {
                hardwareAccel_ = true;
                LOG_INFO("MfDecoder", "D3D11VA/NVDEC zero-copy hardware H.264 decode enabled");
            } else {
                LOG_WARN("MfDecoder", "MFT_MESSAGE_SET_D3D_MANAGER failed (" + hrToHex(hr) + "), using software decode");
            }
        } else {
            LOG_INFO("MfDecoder", "H.264 MFT running without D3D11VA manager (software NV12 fallback)");
        }
    }

    ComPtr<ICodecAPI> codecApi;
    if (SUCCEEDED(decoder_.As(&codecApi)) && codecApi) {
        VARIANT varTrue{};
        varTrue.vt = VT_BOOL;
        varTrue.boolVal = VARIANT_TRUE;
        hr = codecApi->SetValue(&kCodecApiAvLowLatencyMode, &varTrue);
        if (SUCCEEDED(hr)) {
            LOG_DEBUG("MfDecoder", "CODECAPI_AVLowLatencyMode enabled");
        }
    }

    if (!configureTypes(width_, height_)) {
        LOG_ERROR("MfDecoder", lastError_);
        shutdown();
        return false;
    }

    decoder_->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
    decoder_->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);

    initialized_ = true;
    LOG_INFO("MfDecoder",
             "Initialized H.264 decoder (" + std::to_string(width_) + "x" + std::to_string(height_) +
             ", hw=" + (hardwareAccel_ ? "true" : "false") + ")");
    return true;
}

void MfH264Decoder::shutdown() {
    if (decoder_) {
        decoder_->ProcessMessage(MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0);
        decoder_->ProcessMessage(MFT_MESSAGE_NOTIFY_END_STREAMING, 0);
        if (hardwareAccel_) {
            decoder_->ProcessMessage(MFT_MESSAGE_SET_D3D_MANAGER, 0);
        }
        decoder_.Reset();
    }

    dxgiManager_.Reset();
    d3dDevice_.Reset();
    resetToken_ = 0;

    if (mfStarted_) {
        MFShutdown();
        mfStarted_ = false;
    }

    initialized_ = false;
    hardwareAccel_ = false;
}

bool MfH264Decoder::configureTypes(uint32_t w, uint32_t h) {
    if (!decoder_) {
        lastError_ = "Decoder MFT not initialized";
        return false;
    }

    ComPtr<IMFMediaType> inputType;
    HRESULT hr = MFCreateMediaType(&inputType);
    if (FAILED(hr)) {
        lastError_ = "MFCreateMediaType (input) failed: " + hrToHex(hr);
        return false;
    }

    inputType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    inputType->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264);
    inputType->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    MFSetAttributeSize(inputType.Get(), MF_MT_FRAME_SIZE, w, h);
    MFSetAttributeRatio(inputType.Get(), MF_MT_FRAME_RATE, 60, 1);

    hr = decoder_->SetInputType(0, inputType.Get(), 0);
    if (FAILED(hr)) {
        lastError_ = "SetInputType(H264) failed: " + hrToHex(hr);
        return false;
    }

    if (!selectNv12OutputType(decoder_.Get(), width_, height_, lastError_)) {
        return false;
    }

    return true;
}

bool MfH264Decoder::decode(const uint8_t* annexBData, size_t size, uint64_t timestamp100ns, DecodedFrame& outFrame) {
    if (!initialized_ || !decoder_ || !annexBData || size == 0) {
        return false;
    }

    const double startMs = nowMs();

    ComPtr<IMFMediaBuffer> inBuffer;
    HRESULT hr = MFCreateMemoryBuffer(static_cast<DWORD>(size), &inBuffer);
    if (FAILED(hr)) {
        lastError_ = "MFCreateMemoryBuffer failed: " + hrToHex(hr);
        return false;
    }

    BYTE* dstPtr = nullptr;
    hr = inBuffer->Lock(&dstPtr, nullptr, nullptr);
    if (FAILED(hr) || !dstPtr) {
        lastError_ = "IMFMediaBuffer::Lock failed: " + hrToHex(hr);
        return false;
    }
    std::memcpy(dstPtr, annexBData, size);
    inBuffer->Unlock();
    inBuffer->SetCurrentLength(static_cast<DWORD>(size));

    ComPtr<IMFSample> inSample;
    hr = MFCreateSample(&inSample);
    if (FAILED(hr)) {
        lastError_ = "MFCreateSample failed: " + hrToHex(hr);
        return false;
    }
    inSample->AddBuffer(inBuffer.Get());
    inSample->SetSampleTime(static_cast<LONGLONG>(timestamp100ns));
    inSample->SetSampleDuration(166667); // ~60fps nominal

    hr = decoder_->ProcessInput(0, inSample.Get(), 0);
    if (hr == MF_E_NOTACCEPTING) {
        // Drain pending output frame first, then resubmit input
        bool gotPending = drainOutput(outFrame, startMs);
        hr = decoder_->ProcessInput(0, inSample.Get(), 0);
        if (FAILED(hr)) {
            return gotPending;
        }
        DecodedFrame newerFrame;
        if (drainOutput(newerFrame, startMs)) {
            outFrame = std::move(newerFrame);
            return true;
        }
        return gotPending;
    }

    if (FAILED(hr)) {
        lastError_ = "ProcessInput failed: " + hrToHex(hr);
        LOG_WARN("MfDecoder", lastError_);
        return false;
    }

    return drainOutput(outFrame, startMs);
}

bool MfH264Decoder::drainOutput(DecodedFrame& outFrame, double decodeStartMs) {
    if (!decoder_) {
        return false;
    }

    for (int attempt = 0; attempt < 8; ++attempt) {
        MFT_OUTPUT_STREAM_INFO streamInfo{};
        HRESULT hr = decoder_->GetOutputStreamInfo(0, &streamInfo);
        if (FAILED(hr)) {
            lastError_ = "GetOutputStreamInfo failed: " + hrToHex(hr);
            return false;
        }

        const bool mftProvidesSamples =
            (streamInfo.dwFlags & (MFT_OUTPUT_STREAM_PROVIDES_SAMPLES | MFT_OUTPUT_STREAM_CAN_PROVIDE_SAMPLES)) != 0;

        ComPtr<IMFSample> localSample;
        MFT_OUTPUT_DATA_BUFFER outData{};
        outData.dwStreamID = 0;

        if (!mftProvidesSamples) {
            hr = MFCreateSample(&localSample);
            if (FAILED(hr)) {
                return false;
            }
            const DWORD bufBytes = (streamInfo.cbSize > 0)
                                       ? streamInfo.cbSize
                                       : static_cast<DWORD>(width_ * height_ * 3 / 2);
            ComPtr<IMFMediaBuffer> outBuf;
            hr = MFCreateMemoryBuffer(bufBytes, &outBuf);
            if (FAILED(hr)) {
                return false;
            }
            localSample->AddBuffer(outBuf.Get());
            outData.pSample = localSample.Get();
        }

        DWORD status = 0;
        hr = decoder_->ProcessOutput(0, 1, &outData, &status);
        if (outData.pEvents) {
            outData.pEvents->Release();
            outData.pEvents = nullptr;
        }

        if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT) {
            return false;
        }

        if (hr == MF_E_TRANSFORM_STREAM_CHANGE) {
            // Re-negotiate output format dynamically (e.g., 720p <-> 1080p <-> 1440p)
            const uint32_t oldW = width_;
            const uint32_t oldH = height_;
            if (!selectNv12OutputType(decoder_.Get(), width_, height_, lastError_)) {
                LOG_ERROR("MfDecoder", "Stream change renegotiation failed: " + lastError_);
                return false;
            }
            if (width_ != oldW || height_ != oldH) {
                LOG_INFO("MfDecoder",
                         "Stream resolution changed: " + std::to_string(oldW) + "x" + std::to_string(oldH) +
                         " -> " + std::to_string(width_) + "x" + std::to_string(height_));
            }
            continue;
        }

        if (FAILED(hr)) {
            if (mftProvidesSamples && outData.pSample) {
                outData.pSample->Release();
            }
            lastError_ = "ProcessOutput failed: " + hrToHex(hr);
            return false;
        }

        ComPtr<IMFSample> producedSample;
        if (mftProvidesSamples) {
            producedSample.Attach(outData.pSample);
        } else {
            producedSample = localSample;
        }

        if (!producedSample) {
            return false;
        }

        ComPtr<IMFMediaBuffer> mediaBuf;
        hr = producedSample->GetBufferByIndex(0, &mediaBuf);
        if (FAILED(hr) || !mediaBuf) {
            return false;
        }

        // Refresh active dimensions from current output type if available
        ComPtr<IMFMediaType> curOutType;
        if (SUCCEEDED(decoder_->GetOutputCurrentType(0, &curOutType)) && curOutType) {
            extractDimensionsFromType(curOutType.Get(), width_, height_);
        }

        // Fast path: Zero-copy GPU D3D11 NV12 surface via IMFDXGIBuffer
        ComPtr<IMFDXGIBuffer> dxgiBuf;
        if (SUCCEEDED(mediaBuf.As(&dxgiBuf)) && dxgiBuf) {
            ComPtr<ID3D11Texture2D> gpuTex;
            UINT subIdx = 0;
            if (SUCCEEDED(dxgiBuf->GetResource(IID_PPV_ARGS(&gpuTex))) &&
                SUCCEEDED(dxgiBuf->GetSubresourceIndex(&subIdx)) && gpuTex) {
                outFrame.texture = gpuTex;
                outFrame.sampleRef = producedSample;
                outFrame.subresourceIndex = subIdx;
                outFrame.width = width_;
                outFrame.height = height_;
                outFrame.decodeTimeMs = std::max(0.0, nowMs() - decodeStartMs);
                outFrame.hardwareDecoded = true;
                outFrame.cpuNv12.clear();
                return true;
            }
        }

        // Fallback path: CPU NV12 buffer copy
        const size_t ySize = static_cast<size_t>(width_) * height_;
        const size_t uvHeight = height_ / 2;
        const size_t totalNv12Bytes = ySize + static_cast<size_t>(width_) * uvHeight;
        outFrame.cpuNv12.resize(totalNv12Bytes);
        outFrame.texture.Reset();
        outFrame.sampleRef.Reset();
        outFrame.subresourceIndex = 0;
        outFrame.width = width_;
        outFrame.height = height_;
        outFrame.hardwareDecoded = false;

        ComPtr<IMF2DBuffer> buf2d;
        if (SUCCEEDED(mediaBuf.As(&buf2d)) && buf2d) {
            BYTE* scanline0 = nullptr;
            LONG pitch = 0;
            if (SUCCEEDED(buf2d->Lock2D(&scanline0, &pitch)) && scanline0) {
                const uint32_t absPitch = static_cast<uint32_t>(pitch >= 0 ? pitch : -pitch);
                // Copy Y plane
                for (uint32_t row = 0; row < height_; ++row) {
                    const BYTE* srcRow = (pitch >= 0) ? (scanline0 + static_cast<size_t>(row) * absPitch)
                                                      : (scanline0 - static_cast<size_t>(row) * absPitch);
                    std::memcpy(outFrame.cpuNv12.data() + static_cast<size_t>(row) * width_, srcRow, width_);
                }
                // Copy interleaved UV plane
                // Note: For coded heights (e.g. 1088 vs 1080), get contiguous plane height from media type if padded
                uint32_t codedH = height_;
                if (curOutType) {
                    UINT32 cw = 0, ch = 0;
                    if (SUCCEEDED(MFGetAttributeSize(curOutType.Get(), MF_MT_FRAME_SIZE, &cw, &ch)) && ch >= height_) {
                        codedH = ch;
                    }
                }
                const BYTE* uvBase = (pitch >= 0) ? (scanline0 + static_cast<size_t>(codedH) * absPitch)
                                                  : (scanline0 - static_cast<size_t>(codedH) * absPitch);
                for (uint32_t row = 0; row < uvHeight; ++row) {
                    const BYTE* srcRow = (pitch >= 0) ? (uvBase + static_cast<size_t>(row) * absPitch)
                                                      : (uvBase - static_cast<size_t>(row) * absPitch);
                    std::memcpy(outFrame.cpuNv12.data() + ySize + static_cast<size_t>(row) * width_, srcRow, width_);
                }
                buf2d->Unlock2D();
                outFrame.decodeTimeMs = std::max(0.0, nowMs() - decodeStartMs);
                return true;
            }
        }

        BYTE* rawPtr = nullptr;
        DWORD curLen = 0;
        if (SUCCEEDED(mediaBuf->Lock(&rawPtr, nullptr, &curLen)) && rawPtr) {
            const size_t copyBytes = std::min<size_t>(curLen, totalNv12Bytes);
            std::memcpy(outFrame.cpuNv12.data(), rawPtr, copyBytes);
            mediaBuf->Unlock();
            outFrame.decodeTimeMs = std::max(0.0, nowMs() - decodeStartMs);
            return true;
        }

        return false;
    }

    return false;
}

void MfH264Decoder::flush() {
    if (!decoder_) {
        return;
    }
    decoder_->ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH, 0);
    decoder_->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
}

} // namespace xcited
