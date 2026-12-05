#include "video/d3d11_renderer.h"
#include "video/shaders.h"
#include "core/logger.h"

#include <d3dcompiler.h>
#include <d3d10.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <iomanip>
#include <iterator>
#include <sstream>

using Microsoft::WRL::ComPtr;

namespace xcited {

namespace {

struct alignas(16) PostProcessParams {
    float uvScaleX;
    float uvScaleY;
    float uvOffsetX;
    float uvOffsetY;
    float texWidth;
    float texHeight;
    float casSharpness;
    float reserved;
    float vibrance;
    float contrastBoost;
    float ambientGlow;
    float reserved2;
};
static_assert(sizeof(PostProcessParams) == 48, "PostProcessParams must be 48 bytes");

// Official NVIDIA RTX Video Super Resolution D3D11 VideoProcessor stream extension GUID
constexpr GUID kNvidiaRtxVsrGuid = {
    0xD43CE1B3, 0x1F4B, 0x48AC, { 0xBA, 0xEE, 0xC3, 0xC2, 0x53, 0x75, 0xE6, 0xF7 }
};

struct NvidiaRtxVsrExtension {
    UINT version; // 1
    UINT method;  // 2 = Super Resolution
    UINT enable;  // 1 = enable, 0 = disable
    UINT quality; // 1..4
};

std::string wideToUtf8(const wchar_t* wstr) {
    if (!wstr || !*wstr) {
        return {};
    }
    int len = WideCharToMultiByte(CP_UTF8, 0, wstr, -1, nullptr, 0, nullptr, nullptr);
    if (len <= 1) {
        return {};
    }
    std::string out(static_cast<size_t>(len - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, wstr, -1, out.data(), len, nullptr, nullptr);
    return out;
}

std::string hrToHex(HRESULT hr) {
    std::ostringstream oss;
    oss << "0x" << std::hex << std::uppercase << std::setw(8) << std::setfill('0')
        << static_cast<uint32_t>(hr);
    return oss.str();
}

bool compileHlsl(const char* source, const char* target, ComPtr<ID3DBlob>& outBlob, const char* label) {
    ComPtr<ID3DBlob> errBlob;
    UINT flags = D3DCOMPILE_ENABLE_STRICTNESS | D3DCOMPILE_OPTIMIZATION_LEVEL3;
    HRESULT hr = D3DCompile(source,
                            std::strlen(source),
                            label,
                            nullptr,
                            nullptr,
                            "main",
                            target,
                            flags,
                            0,
                            &outBlob,
                            &errBlob);
    if (FAILED(hr)) {
        std::string errMsg = errBlob
                                 ? std::string(static_cast<const char*>(errBlob->GetBufferPointer()),
                                               errBlob->GetBufferSize())
                                 : hrToHex(hr);
        LOG_ERROR("D3D11Renderer", std::string("HLSL compile failed [") + label + "]: " + errMsg);
        return false;
    }
    return true;
}

} // namespace

D3D11Renderer::D3D11Renderer() = default;

D3D11Renderer::~D3D11Renderer() {
    shutdown();
}

bool D3D11Renderer::init(HWND hwnd, uint32_t width, uint32_t height, bool allowTearing) {
    shutdown();

    hwnd_ = hwnd;
    backbufferW_ = std::max(width, 1u);
    backbufferH_ = std::max(height, 1u);

    HRESULT hr = CreateDXGIFactory2(0, IID_PPV_ARGS(&factory_));
    if (FAILED(hr) || !factory_) {
        ComPtr<IDXGIFactory1> factory1;
        hr = CreateDXGIFactory1(IID_PPV_ARGS(&factory1));
        if (FAILED(hr) || !factory1 || FAILED(factory1.As(&factory_))) {
            LOG_ERROR("D3D11Renderer", "CreateDXGIFactory failed: " + hrToHex(hr));
            return false;
        }
    }

    // Query Variable Refresh Rate / Independent Flip tearing support
    tearingSupported_ = false;
    ComPtr<IDXGIFactory5> factory5;
    if (SUCCEEDED(factory_.As(&factory5)) && factory5) {
        BOOL tearSupport = FALSE;
        if (SUCCEEDED(factory5->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING,
                                                    &tearSupport,
                                                    sizeof(tearSupport)))) {
            tearingSupported_ = (tearSupport == TRUE);
        }
    }

    // Select high-performance GPU adapter
    ComPtr<IDXGIAdapter1> adapter;
    if (FAILED(factory_->EnumAdapterByGpuPreference(0,
                                                    DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE,
                                                    IID_PPV_ARGS(&adapter)))) {
        factory_->EnumAdapters1(0, &adapter);
    }

    if (adapter) {
        DXGI_ADAPTER_DESC1 desc{};
        if (SUCCEEDED(adapter->GetDesc1(&desc))) {
            adapterName_ = wideToUtf8(desc.Description);
        }
    }

    const D3D_FEATURE_LEVEL featureLevels[] = {
        D3D_FEATURE_LEVEL_11_1,
        D3D_FEATURE_LEVEL_11_0,
    };
    D3D_FEATURE_LEVEL achievedLevel = D3D_FEATURE_LEVEL_11_0;

    UINT createFlags = D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT;

    if (adapter) {
        hr = D3D11CreateDevice(adapter.Get(),
                               D3D_DRIVER_TYPE_UNKNOWN,
                               nullptr,
                               createFlags,
                               featureLevels,
                               static_cast<UINT>(std::size(featureLevels)),
                               D3D11_SDK_VERSION,
                               &device_,
                               &achievedLevel,
                               &context_);
    } else {
        hr = E_FAIL;
    }

    if (FAILED(hr)) {
        // Fallback: try default hardware adapter without VIDEO_SUPPORT, then WARP for headless tests
        hr = D3D11CreateDevice(nullptr,
                               D3D_DRIVER_TYPE_HARDWARE,
                               nullptr,
                               D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                               featureLevels,
                               static_cast<UINT>(std::size(featureLevels)),
                               D3D11_SDK_VERSION,
                               &device_,
                               &achievedLevel,
                               &context_);
    }
    if (FAILED(hr)) {
        hr = D3D11CreateDevice(nullptr,
                               D3D_DRIVER_TYPE_WARP,
                               nullptr,
                               D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                               featureLevels,
                               static_cast<UINT>(std::size(featureLevels)),
                               D3D11_SDK_VERSION,
                               &device_,
                               &achievedLevel,
                               &context_);
        if (SUCCEEDED(hr) && adapterName_.empty()) {
            adapterName_ = "Microsoft Basic Render Driver (WARP)";
        }
    }

    if (FAILED(hr) || !device_ || !context_) {
        LOG_ERROR("D3D11Renderer", "D3D11CreateDevice failed: " + hrToHex(hr));
        shutdown();
        return false;
    }

    // Critical for zero-copy sharing with Media Foundation D3D11VA decode thread
    ComPtr<ID3D10Multithread> multithread;
    if (SUCCEEDED(device_.As(&multithread)) && multithread) {
        multithread->SetMultithreadProtected(TRUE);
    }

    device_.As(&videoDevice_);
    context_.As(&videoContext_);

    if (!compileShaders()) {
        shutdown();
        return false;
    }

    // Headless mode (hwnd == nullptr): skip swapchain creation so unit tests can validate device + shaders
    if (hwnd_ != nullptr) {
        newFrameEvent_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);

        const bool enableTearingFlag = allowTearing && tearingSupported_;
        tearingSupported_ = enableTearingFlag;

        DXGI_SWAP_CHAIN_DESC1 scDesc{};
        scDesc.Width = backbufferW_;
        scDesc.Height = backbufferH_;
        scDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        scDesc.Stereo = FALSE;
        scDesc.SampleDesc.Count = 1;
        scDesc.SampleDesc.Quality = 0;
        scDesc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        scDesc.BufferCount = 2;
        scDesc.Scaling = DXGI_SCALING_STRETCH;
        scDesc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        scDesc.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
        scDesc.Flags = DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT |
                       (enableTearingFlag ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0);

        ComPtr<IDXGISwapChain1> sc1;
        hr = factory_->CreateSwapChainForHwnd(device_.Get(), hwnd_, &scDesc, nullptr, nullptr, &sc1);
        if (FAILED(hr) || !sc1) {
            LOG_ERROR("D3D11Renderer", "CreateSwapChainForHwnd failed: " + hrToHex(hr));
            shutdown();
            return false;
        }

        factory_->MakeWindowAssociation(hwnd_, DXGI_MWA_NO_ALT_ENTER);

        hr = sc1.As(&swapChain_);
        if (FAILED(hr) || !swapChain_) {
            LOG_ERROR("D3D11Renderer", "QueryInterface(IDXGISwapChain4) failed: " + hrToHex(hr));
            shutdown();
            return false;
        }

        swapChain_->SetMaximumFrameLatency(1);
        frameLatencyWaitable_ = swapChain_->GetFrameLatencyWaitableObject();

        if (!createRenderTarget()) {
            shutdown();
            return false;
        }
    }

    LOG_INFO("D3D11Renderer",
             "Initialized D3D11 Flip Model renderer on '" + adapterName_ +
             "' (" + std::to_string(backbufferW_) + "x" + std::to_string(backbufferH_) +
             ", tearing=" + (tearingSupported_ ? "supported" : "unsupported") +
             ", headless=" + (hwnd_ == nullptr ? "true" : "false") + ")");
    return true;
}

void D3D11Renderer::shutdown() {
    {
        std::lock_guard<std::mutex> lock(frameMutex_);
        latestFrame_ = DecodedFrame{};
        hasNewFrame_ = false;
        hasAnyFrame_ = false;
    }

    if (context_) {
        context_->ClearState();
        context_->Flush();
    }

    postParamsCb_.Reset();
    linearSampler_.Reset();
    psCas_.Reset();
    psLanczos_.Reset();
    psBilinear_.Reset();
    quadVs_.Reset();

    vpInputViewCache_.clear();
    cpuUploadNv12_.Reset();
    cpuUploadW_ = 0;
    cpuUploadH_ = 0;

    rgbIntermediateVpov_.Reset();
    rgbIntermediateSrv_.Reset();
    rgbIntermediate_.Reset();
    rgbW_ = 0;
    rgbH_ = 0;

    vpInputViewCache_.clear();
    vpCacheResetPending_.store(false);
    videoProcessor_.Reset();
    vpEnum_.Reset();
    videoContext_.Reset();
    videoDevice_.Reset();
    vpSrcW_ = vpSrcH_ = vpDstW_ = vpDstH_ = 0;
    rtxVsrActive_ = false;
    vsrExtensionApplied_ = false;
    lastVsrWant_ = false;
    lastVsrQuality_ = 0;

    if (frameLatencyWaitable_) {
        CloseHandle(frameLatencyWaitable_);
        frameLatencyWaitable_ = nullptr;
    }
    if (newFrameEvent_) {
        CloseHandle(newFrameEvent_);
        newFrameEvent_ = nullptr;
    }

    backbufferRtv_.Reset();
    swapChain_.Reset();
    context_.Reset();
    device_.Reset();
    factory_.Reset();

    hwnd_ = nullptr;
    tearingSupported_ = false;
}

bool D3D11Renderer::createRenderTarget() {
    if (!swapChain_ || !device_) {
        return false;
    }

    ComPtr<ID3D11Texture2D> backbuffer;
    HRESULT hr = swapChain_->GetBuffer(0, IID_PPV_ARGS(&backbuffer));
    if (FAILED(hr) || !backbuffer) {
        LOG_ERROR("D3D11Renderer", "SwapChain::GetBuffer failed: " + hrToHex(hr));
        return false;
    }

    hr = device_->CreateRenderTargetView(backbuffer.Get(), nullptr, &backbufferRtv_);
    if (FAILED(hr) || !backbufferRtv_) {
        LOG_ERROR("D3D11Renderer", "CreateRenderTargetView failed: " + hrToHex(hr));
        return false;
    }
    return true;
}

void D3D11Renderer::resize(uint32_t width, uint32_t height) {
    if (!swapChain_ || width == 0 || height == 0) {
        return;
    }
    if (width == backbufferW_ && height == backbufferH_) {
        return;
    }

    context_->OMSetRenderTargets(0, nullptr, nullptr);
    backbufferRtv_.Reset();
    context_->Flush();

    DXGI_SWAP_CHAIN_DESC1 desc{};
    swapChain_->GetDesc1(&desc);

    HRESULT hr = swapChain_->ResizeBuffers(0, width, height, DXGI_FORMAT_UNKNOWN, desc.Flags);
    if (FAILED(hr)) {
        LOG_ERROR("D3D11Renderer", "ResizeBuffers failed: " + hrToHex(hr));
        return;
    }

    backbufferW_ = width;
    backbufferH_ = height;
    createRenderTarget();
}

bool D3D11Renderer::compileShaders() {
    ComPtr<ID3DBlob> vsBlob;
    ComPtr<ID3DBlob> psBilBlob;
    ComPtr<ID3DBlob> psLanBlob;
    ComPtr<ID3DBlob> psCasBlob;

    if (!compileHlsl(kQuadVertexShaderHlsl, "vs_5_0", vsBlob, "QuadVS") ||
        !compileHlsl(kBilinearPixelShaderHlsl, "ps_5_0", psBilBlob, "BilinearPS") ||
        !compileHlsl(kLanczosPixelShaderHlsl, "ps_5_0", psLanBlob, "Lanczos3PS") ||
        !compileHlsl(kCasPixelShaderHlsl, "ps_5_0", psCasBlob, "FidelityFXCasPS")) {
        return false;
    }

    if (FAILED(device_->CreateVertexShader(vsBlob->GetBufferPointer(), vsBlob->GetBufferSize(), nullptr, &quadVs_)) ||
        FAILED(device_->CreatePixelShader(psBilBlob->GetBufferPointer(), psBilBlob->GetBufferSize(), nullptr, &psBilinear_)) ||
        FAILED(device_->CreatePixelShader(psLanBlob->GetBufferPointer(), psLanBlob->GetBufferSize(), nullptr, &psLanczos_)) ||
        FAILED(device_->CreatePixelShader(psCasBlob->GetBufferPointer(), psCasBlob->GetBufferSize(), nullptr, &psCas_))) {
        LOG_ERROR("D3D11Renderer", "Failed to create D3D11 shader objects");
        return false;
    }

    D3D11_SAMPLER_DESC sampDesc{};
    sampDesc.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sampDesc.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
    sampDesc.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
    sampDesc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sampDesc.ComparisonFunc = D3D11_COMPARISON_NEVER;
    sampDesc.MaxLOD = D3D11_FLOAT32_MAX;
    if (FAILED(device_->CreateSamplerState(&sampDesc, &linearSampler_))) {
        LOG_ERROR("D3D11Renderer", "CreateSamplerState failed");
        return false;
    }

    D3D11_BUFFER_DESC cbDesc{};
    cbDesc.ByteWidth = sizeof(PostProcessParams);
    cbDesc.Usage = D3D11_USAGE_DYNAMIC;
    cbDesc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    cbDesc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    if (FAILED(device_->CreateBuffer(&cbDesc, nullptr, &postParamsCb_))) {
        LOG_ERROR("D3D11Renderer", "CreateBuffer (PostProcessParams) failed");
        return false;
    }

    return true;
}

bool D3D11Renderer::ensureRgbIntermediate(uint32_t w, uint32_t h) {
    if (w == 0 || h == 0 || !device_) {
        return false;
    }
    if (rgbIntermediate_ && rgbW_ == w && rgbH_ == h) {
        return true;
    }

    rgbIntermediateVpov_.Reset();
    rgbIntermediateSrv_.Reset();
    rgbIntermediate_.Reset();

    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = w;
    desc.Height = h;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;

    HRESULT hr = device_->CreateTexture2D(&desc, nullptr, &rgbIntermediate_);
    if (FAILED(hr) || !rgbIntermediate_) {
        LOG_ERROR("D3D11Renderer", "CreateTexture2D (rgbIntermediate) failed: " + hrToHex(hr));
        return false;
    }

    hr = device_->CreateShaderResourceView(rgbIntermediate_.Get(), nullptr, &rgbIntermediateSrv_);
    if (FAILED(hr) || !rgbIntermediateSrv_) {
        LOG_ERROR("D3D11Renderer", "CreateShaderResourceView (rgbIntermediate) failed: " + hrToHex(hr));
        rgbIntermediate_.Reset();
        return false;
    }

    if (videoDevice_ && vpEnum_) {
        D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC vpovDesc{};
        vpovDesc.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
        vpovDesc.Texture2D.MipSlice = 0;
        hr = videoDevice_->CreateVideoProcessorOutputView(rgbIntermediate_.Get(),
                                                          vpEnum_.Get(),
                                                          &vpovDesc,
                                                          &rgbIntermediateVpov_);
        if (FAILED(hr)) {
            LOG_WARN("D3D11Renderer", "CreateVideoProcessorOutputView failed: " + hrToHex(hr));
        }
    }

    rgbW_ = w;
    rgbH_ = h;
    return true;
}

bool D3D11Renderer::ensureStagingNv12(uint32_t w, uint32_t h) {
    if (w == 0 || h == 0 || !device_) {
        return false;
    }
    // NV12 requires even dimensions
    const uint32_t alignedW = (w + 1u) & ~1u;
    const uint32_t alignedH = (h + 1u) & ~1u;
    if (cpuUploadNv12_ && cpuUploadW_ == alignedW && cpuUploadH_ == alignedH) {
        return true;
    }

    vpInputViewCache_.clear();
    cpuUploadNv12_.Reset();

    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = alignedW;
    desc.Height = alignedH;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_NV12;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_DECODER;

    HRESULT hr = device_->CreateTexture2D(&desc, nullptr, &cpuUploadNv12_);
    if (FAILED(hr)) {
        // Retry with BindFlags = 0 if driver rejects D3D11_BIND_DECODER on non-decoder texture
        desc.BindFlags = 0;
        hr = device_->CreateTexture2D(&desc, nullptr, &cpuUploadNv12_);
    }
    if (FAILED(hr) || !cpuUploadNv12_) {
        LOG_ERROR("D3D11Renderer", "CreateTexture2D (cpuUploadNv12) failed: " + hrToHex(hr));
        return false;
    }

    cpuUploadW_ = alignedW;
    cpuUploadH_ = alignedH;
    return true;
}

bool D3D11Renderer::tryEnableNvidiaRtxVsr(int qualityLevel) {
    if (!videoContext_ || !videoProcessor_) {
        rtxVsrActive_ = false;
        return false;
    }

    NvidiaRtxVsrExtension ext{};
    ext.version = 1;
    ext.method = 2; // Super Resolution
    ext.enable = 1;
    ext.quality = static_cast<UINT>(std::clamp(qualityLevel, 1, 4));

    HRESULT hr = videoContext_->VideoProcessorSetStreamExtension(videoProcessor_.Get(),
                                                                 0,
                                                                 &kNvidiaRtxVsrGuid,
                                                                 sizeof(ext),
                                                                 &ext);
    if (SUCCEEDED(hr)) {
        if (!rtxVsrActive_) {
            LOG_INFO("D3D11Renderer", "NVIDIA RTX Video Super Resolution activated (quality=" +
                                          std::to_string(ext.quality) + ")");
        }
        rtxVsrActive_ = true;
        return true;
    }

    if (rtxVsrActive_) {
        LOG_WARN("D3D11Renderer", "NVIDIA RTX VSR extension rejected by driver: " + hrToHex(hr));
    }
    rtxVsrActive_ = false;
    return false;
}

bool D3D11Renderer::ensureVideoProcessor(uint32_t srcW,
                                         uint32_t srcH,
                                         uint32_t dstW,
                                         uint32_t dstH,
                                         const VideoSettings& settings) {
    if (!videoDevice_ || !videoContext_ || srcW == 0 || srcH == 0 || dstW == 0 || dstH == 0) {
        return false;
    }

    const bool needRecreate = !videoProcessor_ || !vpEnum_ ||
                              vpSrcW_ != srcW || vpSrcH_ != srcH ||
                              vpDstW_ != dstW || vpDstH_ != dstH;

    if (needRecreate) {
        vpInputViewCache_.clear();
        rgbIntermediateVpov_.Reset();
        videoProcessor_.Reset();
        vpEnum_.Reset();
        rtxVsrActive_ = false;

        D3D11_VIDEO_PROCESSOR_CONTENT_DESC contentDesc{};
        contentDesc.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
        contentDesc.InputFrameRate.Numerator = 60;
        contentDesc.InputFrameRate.Denominator = 1;
        contentDesc.InputWidth = srcW;
        contentDesc.InputHeight = srcH;
        contentDesc.OutputFrameRate.Numerator = 60;
        contentDesc.OutputFrameRate.Denominator = 1;
        contentDesc.OutputWidth = dstW;
        contentDesc.OutputHeight = dstH;
        contentDesc.Usage = D3D11_VIDEO_USAGE_PLAYBACK_NORMAL;

        HRESULT hr = videoDevice_->CreateVideoProcessorEnumerator(&contentDesc, &vpEnum_);
        if (FAILED(hr) || !vpEnum_) {
            LOG_ERROR("D3D11Renderer", "CreateVideoProcessorEnumerator failed: " + hrToHex(hr));
            return false;
        }

        hr = videoDevice_->CreateVideoProcessor(vpEnum_.Get(), 0, &videoProcessor_);
        if (FAILED(hr) || !videoProcessor_) {
            LOG_ERROR("D3D11Renderer", "CreateVideoProcessor failed: " + hrToHex(hr));
            vpEnum_.Reset();
            return false;
        }

        // Disable automatic driver post-processing interference
        videoContext_->VideoProcessorSetStreamAutoProcessingMode(videoProcessor_.Get(), 0, FALSE);
        videoContext_->VideoProcessorSetStreamFrameFormat(videoProcessor_.Get(),
                                                          0,
                                                          D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE);

        // Configure BT.709 limited-range NV12 -> full-range BGRA conversion
        D3D11_VIDEO_PROCESSOR_COLOR_SPACE inCs{};
        inCs.Usage = 0; // Playback
        inCs.RGB_Range = 0; // Full
        inCs.YCbCr_Matrix = 1; // BT.709
        inCs.YCbCr_xvYCC = 0;
        inCs.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_16_235;
        videoContext_->VideoProcessorSetStreamColorSpace(videoProcessor_.Get(), 0, &inCs);

        D3D11_VIDEO_PROCESSOR_COLOR_SPACE outCs{};
        outCs.Usage = 0;
        outCs.RGB_Range = 0; // Full 0..255
        outCs.YCbCr_Matrix = 1;
        outCs.YCbCr_xvYCC = 0;
        outCs.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_0_255;
        videoContext_->VideoProcessorSetOutputColorSpace(videoProcessor_.Get(), &outCs);

        vpSrcW_ = srcW;
        vpSrcH_ = srcH;
        vpDstW_ = dstW;
        vpDstH_ = dstH;
        vsrExtensionApplied_ = false;
    }

    // Only activate NVIDIA RTX VSR when actually upscaling (avoids wasted Tensor Core latency on 1:1 / downscaled frames)
    const bool wantVsr = (settings.upscaler == UpscalerMode::NvidiaRtxVSR || settings.enableRtxVsr) &&
                         (dstW > srcW || dstH > srcH);
    if (!vsrExtensionApplied_ || wantVsr != lastVsrWant_ || (wantVsr && settings.rtxVsrQuality != lastVsrQuality_)) {
        if (wantVsr) {
            tryEnableNvidiaRtxVsr(settings.rtxVsrQuality);
        } else if (rtxVsrActive_) {
            NvidiaRtxVsrExtension ext{};
            ext.version = 1;
            ext.method = 2;
            ext.enable = 0;
            ext.quality = 1;
            videoContext_->VideoProcessorSetStreamExtension(videoProcessor_.Get(),
                                                            0,
                                                            &kNvidiaRtxVsrGuid,
                                                            sizeof(ext),
                                                            &ext);
            rtxVsrActive_ = false;
        }
        vsrExtensionApplied_ = true;
        lastVsrWant_ = wantVsr;
        lastVsrQuality_ = settings.rtxVsrQuality;
    }

    if (!ensureRgbIntermediate(dstW, dstH)) {
        return false;
    }

    if (!rgbIntermediateVpov_) {
        D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC vpovDesc{};
        vpovDesc.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
        vpovDesc.Texture2D.MipSlice = 0;
        HRESULT hr = videoDevice_->CreateVideoProcessorOutputView(rgbIntermediate_.Get(),
                                                                  vpEnum_.Get(),
                                                                  &vpovDesc,
                                                                  &rgbIntermediateVpov_);
        if (FAILED(hr)) {
            LOG_ERROR("D3D11Renderer", "CreateVideoProcessorOutputView failed: " + hrToHex(hr));
            return false;
        }
    }

    return true;
}

void D3D11Renderer::convertNv12ViaVideoProcessor(ID3D11Texture2D* srcTex,
                                                 uint32_t subresource,
                                                 uint32_t srcW,
                                                 uint32_t srcH,
                                                 const VideoSettings& settings) {
    if (!srcTex || srcW == 0 || srcH == 0 || !videoDevice_ || !videoContext_) {
        return;
    }

    // Determine VideoProcessor target resolution:
    // If RTX VSR is requested and display is larger than source, upscale directly in VideoProcessor.
    // Otherwise convert 1:1 to BGRA and let HLSL Lanczos3/CAS upscale cleanly to the backbuffer.
    uint32_t dstW = srcW;
    uint32_t dstH = srcH;
    const bool wantVsr = (settings.upscaler == UpscalerMode::NvidiaRtxVSR || settings.enableRtxVsr);
    if (wantVsr && backbufferW_ > 0 && backbufferH_ > 0) {
        const float srcAspect = static_cast<float>(srcW) / static_cast<float>(srcH);
        const float dstAspect = static_cast<float>(backbufferW_) / static_cast<float>(backbufferH_);
        uint32_t fitW = backbufferW_;
        uint32_t fitH = backbufferH_;
        if (settings.aspectMode == AspectRatioMode::Pillarbox16x9) {
            if (dstAspect > srcAspect) {
                fitH = backbufferH_;
                fitW = static_cast<uint32_t>(std::lround(static_cast<float>(fitH) * srcAspect));
            } else {
                fitW = backbufferW_;
                fitH = static_cast<uint32_t>(std::lround(static_cast<float>(fitW) / srcAspect));
            }
        }
        if (fitW > srcW && fitH > srcH) {
            dstW = (fitW + 1u) & ~1u;
            dstH = (fitH + 1u) & ~1u;
        }
    }

    if (!ensureVideoProcessor(srcW, srcH, dstW, dstH, settings)) {
        return;
    }

    if (vpCacheResetPending_.exchange(false, std::memory_order_acq_rel)) {
        vpInputViewCache_.clear();
    }

    ID3D11VideoProcessorInputView* inputViewPtr = nullptr;
    for (const auto& entry : vpInputViewCache_) {
        if (entry.tex == srcTex && entry.subresource == subresource && entry.view) {
            inputViewPtr = entry.view.Get();
            break;
        }
    }

    if (!inputViewPtr) {
        D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC ivDesc{};
        ivDesc.FourCC = 0;
        ivDesc.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
        ivDesc.Texture2D.MipSlice = 0;
        ivDesc.Texture2D.ArraySlice = subresource;

        ComPtr<ID3D11VideoProcessorInputView> newView;
        HRESULT hr = videoDevice_->CreateVideoProcessorInputView(srcTex, vpEnum_.Get(), &ivDesc, &newView);
        if (FAILED(hr) || !newView) {
            LOG_WARN("D3D11Renderer", "CreateVideoProcessorInputView failed: " + hrToHex(hr));
            return;
        }
        inputViewPtr = newView.Get();
        if (vpInputViewCache_.size() >= 32) {
            vpInputViewCache_.clear();
        }
        vpInputViewCache_.push_back(CachedVpInputView{srcTex, subresource, std::move(newView)});
    }

    RECT srcRect{ 0, 0, static_cast<LONG>(srcW), static_cast<LONG>(srcH) };
    RECT dstRect{ 0, 0, static_cast<LONG>(dstW), static_cast<LONG>(dstH) };
    videoContext_->VideoProcessorSetStreamSourceRect(videoProcessor_.Get(), 0, TRUE, &srcRect);
    videoContext_->VideoProcessorSetStreamDestRect(videoProcessor_.Get(), 0, TRUE, &dstRect);
    videoContext_->VideoProcessorSetOutputTargetRect(videoProcessor_.Get(), TRUE, &dstRect);

    D3D11_VIDEO_PROCESSOR_STREAM stream{};
    stream.Enable = TRUE;
    stream.OutputIndex = 0;
    stream.InputFrameOrField = 0;
    stream.pInputSurface = inputViewPtr;

    HRESULT hr = videoContext_->VideoProcessorBlt(videoProcessor_.Get(), rgbIntermediateVpov_.Get(), 0, 1, &stream);
    if (FAILED(hr)) {
        LOG_WARN("D3D11Renderer", "VideoProcessorBlt failed: " + hrToHex(hr));
    }
}

void D3D11Renderer::drawPostProcessQuad(uint32_t srcW, uint32_t srcH, const VideoSettings& settings) {
    if (!context_ || !rgbIntermediateSrv_ || !quadVs_ || srcW == 0 || srcH == 0 ||
        backbufferW_ == 0 || backbufferH_ == 0) {
        return;
    }

    const float srcAspect = static_cast<float>(srcW) / static_cast<float>(srcH);
    const float dstAspect = static_cast<float>(backbufferW_) / static_cast<float>(backbufferH_);

    float uvScaleX = 1.0f;
    float uvScaleY = 1.0f;

    switch (settings.aspectMode) {
        case AspectRatioMode::Pillarbox16x9:
            if (dstAspect > srcAspect) {
                uvScaleX = dstAspect / srcAspect;
                uvScaleY = 1.0f;
            } else {
                uvScaleX = 1.0f;
                uvScaleY = srcAspect / dstAspect;
            }
            break;

        case AspectRatioMode::StretchFill:
            uvScaleX = 1.0f;
            uvScaleY = 1.0f;
            break;

        case AspectRatioMode::ZoomCrop:
            if (dstAspect > srcAspect) {
                uvScaleX = 1.0f;
                uvScaleY = srcAspect / dstAspect;
            } else {
                uvScaleX = dstAspect / srcAspect;
                uvScaleY = 1.0f;
            }
            break;

        case AspectRatioMode::CustomZoom: {
            if (dstAspect > srcAspect) {
                uvScaleX = dstAspect / srcAspect;
                uvScaleY = 1.0f;
            } else {
                uvScaleX = 1.0f;
                uvScaleY = srcAspect / dstAspect;
            }
            const float zoom = std::clamp(settings.customZoom, 0.5f, 3.0f);
            uvScaleX /= zoom;
            uvScaleY /= zoom;
            break;
        }
    }

    PostProcessParams params{};
    params.uvScaleX = uvScaleX;
    params.uvScaleY = uvScaleY;
    params.uvOffsetX = 0.5f - 0.5f * uvScaleX;
    params.uvOffsetY = 0.5f - 0.5f * uvScaleY;
    params.texWidth = static_cast<float>(srcW);
    params.texHeight = static_cast<float>(srcH);
    params.casSharpness = std::clamp(settings.casSharpness, 0.0f, 1.0f);
    params.reserved = 0.0f;
    params.vibrance = std::clamp(settings.vibrance, 0.0f, 0.50f);
    params.contrastBoost = std::clamp(settings.contrastBoost, 0.0f, 0.25f);
    params.ambientGlow = settings.theaterAmbientGlow ? 1.0f : 0.0f;
    params.reserved2 = 0.0f;

    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (SUCCEEDED(context_->Map(postParamsCb_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
        std::memcpy(mapped.pData, &params, sizeof(params));
        context_->Unmap(postParamsCb_.Get(), 0);
    }

    ID3D11PixelShader* ps = psBilinear_.Get();
    switch (settings.upscaler) {
        case UpscalerMode::Bilinear:
            ps = psBilinear_.Get();
            break;
        case UpscalerMode::Lanczos3:
            ps = psLanczos_.Get();
            break;
        case UpscalerMode::FidelityFXCAS:
            ps = psCas_.Get();
            break;
        case UpscalerMode::NvidiaRtxVSR:
            // After RTX VSR VideoProcessor upscale, use bilinear (or CAS if VSR inactive & user wants sharp fallback)
            ps = rtxVsrActive_ ? psBilinear_.Get() : psCas_.Get();
            break;
    }

    ID3D11Buffer* cb = postParamsCb_.Get();
    ID3D11ShaderResourceView* srv = rgbIntermediateSrv_.Get();
    ID3D11SamplerState* samp = linearSampler_.Get();

    context_->IASetInputLayout(nullptr);
    context_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    context_->VSSetShader(quadVs_.Get(), nullptr, 0);
    context_->VSSetConstantBuffers(0, 1, &cb);
    context_->PSSetShader(ps, nullptr, 0);
    context_->PSSetConstantBuffers(0, 1, &cb);
    context_->PSSetShaderResources(0, 1, &srv);
    context_->PSSetSamplers(0, 1, &samp);
    context_->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFF);
    context_->RSSetState(nullptr);

    // Draw fullscreen triangle (3 vertices generated from SV_VertexID)
    context_->Draw(3, 0);

    // Unbind SRV so VideoProcessor can write to rgbIntermediate_ on the next frame without hazard
    ID3D11ShaderResourceView* nullSrv = nullptr;
    context_->PSSetShaderResources(0, 1, &nullSrv);
}

void D3D11Renderer::submitDecodedFrame(const DecodedFrame& frame) {
    {
        std::lock_guard<std::mutex> lock(frameMutex_);
        latestFrame_ = frame;
        hasNewFrame_ = true;
        hasAnyFrame_ = true;
    }
    if (newFrameEvent_) {
        SetEvent(newFrameEvent_);
    }
}

void D3D11Renderer::clearFrame() {
    {
        std::lock_guard<std::mutex> lock(frameMutex_);
        latestFrame_ = DecodedFrame{};
        hasNewFrame_ = false;
        hasAnyFrame_ = false;
    }
    vpCacheResetPending_.store(true, std::memory_order_release);
}

void D3D11Renderer::waitForFrameOrInput(uint32_t timeoutMs) {
    if (newFrameEvent_) {
        MsgWaitForMultipleObjects(1, &newFrameEvent_, FALSE, timeoutMs, QS_ALLINPUT);
    } else if (timeoutMs > 0) {
        Sleep(timeoutMs);
    }
}

void D3D11Renderer::renderFrame(const VideoSettings& settings,
                                const std::function<void()>& overlayCallback,
                                StreamStats& inOutStats) {
    if (!swapChain_ || !backbufferRtv_ || !context_) {
        return;
    }

    if (frameLatencyWaitable_) {
        WaitForSingleObject(frameLatencyWaitable_, 100);
    }

    const auto startTime = std::chrono::steady_clock::now();

    DecodedFrame frameToProcess;
    bool processNew = false;
    bool haveAny = false;
    {
        std::lock_guard<std::mutex> lock(frameMutex_);
        if (hasNewFrame_) {
            frameToProcess = std::move(latestFrame_);
            latestFrame_ = DecodedFrame{};
            hasNewFrame_ = false;
            processNew = true;
        }
        haveAny = hasAnyFrame_;
    }

    if (processNew) {
        if (frameToProcess.texture) {
            convertNv12ViaVideoProcessor(frameToProcess.texture.Get(),
                                         frameToProcess.subresourceIndex,
                                         frameToProcess.width,
                                         frameToProcess.height,
                                         settings);
        } else if (!frameToProcess.cpuNv12.empty() && frameToProcess.width > 0 && frameToProcess.height > 0) {
            if (ensureStagingNv12(frameToProcess.width, frameToProcess.height)) {
                context_->UpdateSubresource(cpuUploadNv12_.Get(),
                                            0,
                                            nullptr,
                                            frameToProcess.cpuNv12.data(),
                                            frameToProcess.width,
                                            0);
                convertNv12ViaVideoProcessor(cpuUploadNv12_.Get(),
                                             0,
                                             frameToProcess.width,
                                             frameToProcess.height,
                                             settings);
            }
        }
        // Release Media Foundation IMFSample reference immediately after VideoProcessorBlt queues the copy
        frameToProcess = DecodedFrame{};
    }

    ID3D11RenderTargetView* rtv = backbufferRtv_.Get();
    context_->OMSetRenderTargets(1, &rtv, nullptr);

    const float clearColor[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
    context_->ClearRenderTargetView(rtv, clearColor);

    D3D11_VIEWPORT vp{};
    vp.TopLeftX = 0.0f;
    vp.TopLeftY = 0.0f;
    vp.Width = static_cast<float>(backbufferW_);
    vp.Height = static_cast<float>(backbufferH_);
    vp.MinDepth = 0.0f;
    vp.MaxDepth = 1.0f;
    context_->RSSetViewports(1, &vp);

    if (haveAny && rgbIntermediateSrv_) {
        drawPostProcessQuad(rgbW_, rgbH_, settings);
    }

    if (overlayCallback) {
        // Re-ensure backbuffer RTV is bound for ImGui overlay draw
        context_->OMSetRenderTargets(1, &rtv, nullptr);
        overlayCallback();
    }

    const UINT syncInterval = settings.vsync ? 1u : 0u;
    const bool useTearing = (!settings.vsync && settings.allowTearing && tearingSupported_);
    const UINT presentFlags = useTearing ? DXGI_PRESENT_ALLOW_TEARING : 0u;

    HRESULT hr = swapChain_->Present(syncInterval, presentFlags);
    if (FAILED(hr) && hr != DXGI_STATUS_OCCLUDED) {
        LOG_WARN("D3D11Renderer", "SwapChain::Present returned " + hrToHex(hr));
    }

    const auto endTime = std::chrono::steady_clock::now();
    inOutStats.renderTimeMs = std::chrono::duration<double, std::milli>(endTime - startTime).count();
    inOutStats.rtxVsrActive = rtxVsrActive_;
    inOutStats.tearingEnabled = useTearing;
}

bool D3D11Renderer::captureCurrentFrameBGRA(std::vector<uint8_t>& outBgra, uint32_t& outW, uint32_t& outH) {
    if (!device_ || !context_) {
        return false;
    }

    ComPtr<ID3D11Texture2D> srcTex;
    {
        std::lock_guard<std::mutex> lock(frameMutex_);
        if (hasAnyFrame_ && rgbIntermediate_) {
            srcTex = rgbIntermediate_;
        }
    }

    if (!srcTex && swapChain_) {
        swapChain_->GetBuffer(0, IID_PPV_ARGS(&srcTex));
    }

    if (!srcTex) {
        return false;
    }

    D3D11_TEXTURE2D_DESC srcDesc{};
    srcTex->GetDesc(&srcDesc);
    if (srcDesc.Width == 0 || srcDesc.Height == 0) {
        return false;
    }

    D3D11_TEXTURE2D_DESC stagingDesc{};
    stagingDesc.Width = srcDesc.Width;
    stagingDesc.Height = srcDesc.Height;
    stagingDesc.MipLevels = 1;
    stagingDesc.ArraySize = 1;
    stagingDesc.Format = srcDesc.Format;
    stagingDesc.SampleDesc.Count = 1;
    stagingDesc.Usage = D3D11_USAGE_STAGING;
    stagingDesc.BindFlags = 0;
    stagingDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;

    ComPtr<ID3D11Texture2D> stagingTex;
    HRESULT hr = device_->CreateTexture2D(&stagingDesc, nullptr, &stagingTex);
    if (FAILED(hr) || !stagingTex) {
        LOG_ERROR("D3D11Renderer", "CreateTexture2D (capture staging) failed: " + hrToHex(hr));
        return false;
    }

    context_->CopyResource(stagingTex.Get(), srcTex.Get());

    D3D11_MAPPED_SUBRESOURCE mapped{};
    hr = context_->Map(stagingTex.Get(), 0, D3D11_MAP_READ, 0, &mapped);
    if (FAILED(hr) || !mapped.pData) {
        LOG_ERROR("D3D11Renderer", "Map (capture staging) failed: " + hrToHex(hr));
        return false;
    }

    const size_t rowBytes = static_cast<size_t>(srcDesc.Width) * 4;
    outBgra.resize(rowBytes * srcDesc.Height);

    const uint8_t* srcBase = static_cast<const uint8_t*>(mapped.pData);
    for (uint32_t y = 0; y < srcDesc.Height; ++y) {
        uint8_t* dstRow = outBgra.data() + static_cast<size_t>(y) * rowBytes;
        const uint8_t* srcRow = srcBase + static_cast<size_t>(y) * mapped.RowPitch;
        std::memcpy(dstRow, srcRow, rowBytes);
        // Ensure opaque alpha for PNG / MP4 capture
        for (uint32_t x = 0; x < srcDesc.Width; ++x) {
            dstRow[x * 4 + 3] = 0xFF;
        }
    }

    context_->Unmap(stagingTex.Get(), 0);

    outW = srcDesc.Width;
    outH = srcDesc.Height;
    return true;
}

} // namespace xcited
