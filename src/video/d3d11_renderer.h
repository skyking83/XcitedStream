#pragma once

#include "core/types.h"
#include "video/mf_decoder.h"

#include <d3d11_4.h>
#include <dxgi1_6.h>
#include <wrl/client.h>
#include <atomic>
#include <mutex>
#include <string>
#include <functional>
#include <vector>

namespace xcited {

class D3D11Renderer {
public:
    D3D11Renderer();
    ~D3D11Renderer();

    // hwnd may be nullptr for headless unit tests (device + shader compile only)
    bool init(HWND hwnd, uint32_t width, uint32_t height, bool allowTearing = true);
    void shutdown();

    void resize(uint32_t width, uint32_t height);

    // Thread-safe: called from decode thread to submit latest zero-copy NV12 GPU frame
    void submitDecodedFrame(const DecodedFrame& frame);
    void clearFrame();

    // Sleeps efficiently until either a new decoded video frame arrives, a Win32 message arrives, or timeoutMs elapses.
    void waitForFrameOrInput(uint32_t timeoutMs);

    // Begin frame, render decoded video (with VideoProcessor/RTX VSR + HLSL Lanczos/CAS + aspect),
    // invoke optional ImGui draw callback, and Present with FlipModel / ALLOW_TEARING.
    void renderFrame(const VideoSettings& settings,
                     const std::function<void()>& overlayCallback,
                     StreamStats& inOutStats);

    // Copies the latest rendered RGB or video frame to a CPU BGRA buffer for PNG screenshot
    bool captureCurrentFrameBGRA(std::vector<uint8_t>& outBgra, uint32_t& outW, uint32_t& outH);

    ID3D11Device* device() const { return device_.Get(); }
    ID3D11DeviceContext* context() const { return context_.Get(); }
    bool tearingSupported() const { return tearingSupported_; }
    bool rtxVsrActive() const { return rtxVsrActive_; }
    uint32_t backbufferWidth() const { return backbufferW_; }
    uint32_t backbufferHeight() const { return backbufferH_; }
    std::string adapterName() const { return adapterName_; }

private:
    bool createRenderTarget();
    bool compileShaders();
    bool ensureRgbIntermediate(uint32_t w, uint32_t h);
    bool ensureStagingNv12(uint32_t w, uint32_t h);
    bool ensureVideoProcessor(uint32_t srcW, uint32_t srcH, uint32_t dstW, uint32_t dstH, const VideoSettings& settings);
    bool tryEnableNvidiaRtxVsr(int qualityLevel);
    void convertNv12ViaVideoProcessor(ID3D11Texture2D* srcTex, uint32_t subresource, uint32_t srcW, uint32_t srcH, const VideoSettings& settings);
    void drawPostProcessQuad(uint32_t srcW, uint32_t srcH, const VideoSettings& settings);

    HWND hwnd_ = nullptr;
    uint32_t backbufferW_ = 1280;
    uint32_t backbufferH_ = 720;
    bool tearingSupported_ = false;
    bool rtxVsrActive_ = false;
    bool vsrExtensionApplied_ = false;
    bool lastVsrWant_ = false;
    int lastVsrQuality_ = 0;
    HANDLE frameLatencyWaitable_ = nullptr;
    HANDLE newFrameEvent_ = nullptr;
    std::string adapterName_;

    Microsoft::WRL::ComPtr<IDXGIFactory6> factory_;
    Microsoft::WRL::ComPtr<ID3D11Device> device_;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> context_;
    Microsoft::WRL::ComPtr<IDXGISwapChain4> swapChain_;
    Microsoft::WRL::ComPtr<ID3D11RenderTargetView> backbufferRtv_;

    // D3D11 Video Processor (hardware NV12 -> BGRA + NVIDIA RTX VSR extension)
    Microsoft::WRL::ComPtr<ID3D11VideoDevice> videoDevice_;
    Microsoft::WRL::ComPtr<ID3D11VideoContext> videoContext_;
    Microsoft::WRL::ComPtr<ID3D11VideoProcessorEnumerator> vpEnum_;
    Microsoft::WRL::ComPtr<ID3D11VideoProcessor> videoProcessor_;
    uint32_t vpSrcW_ = 0, vpSrcH_ = 0, vpDstW_ = 0, vpDstH_ = 0;

    // Cache of (ID3D11Texture2D*, subresource) -> ID3D11VideoProcessorInputView
    // Eliminates 60+ COM driver view allocations/destructions per second on Media Foundation's DXVA surface ring.
    struct CachedVpInputView {
        ID3D11Texture2D* tex = nullptr;
        UINT subresource = 0;
        Microsoft::WRL::ComPtr<ID3D11VideoProcessorInputView> view;
    };
    std::vector<CachedVpInputView> vpInputViewCache_;
    std::atomic<bool> vpCacheResetPending_{false};

    // Intermediate RGBA texture (output of NV12->RGBA, input to Lanczos/CAS shader)
    Microsoft::WRL::ComPtr<ID3D11Texture2D> rgbIntermediate_;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> rgbIntermediateSrv_;
    Microsoft::WRL::ComPtr<ID3D11VideoProcessorOutputView> rgbIntermediateVpov_;
    uint32_t rgbW_ = 0, rgbH_ = 0;

    // Staging NV12 texture for CPU fallback frames
    Microsoft::WRL::ComPtr<ID3D11Texture2D> cpuUploadNv12_;
    uint32_t cpuUploadW_ = 0, cpuUploadH_ = 0;

    // HLSL Post-Processing pipeline
    Microsoft::WRL::ComPtr<ID3D11VertexShader> quadVs_;
    Microsoft::WRL::ComPtr<ID3D11PixelShader> psBilinear_;
    Microsoft::WRL::ComPtr<ID3D11PixelShader> psLanczos_;
    Microsoft::WRL::ComPtr<ID3D11PixelShader> psCas_;
    Microsoft::WRL::ComPtr<ID3D11SamplerState> linearSampler_;
    Microsoft::WRL::ComPtr<ID3D11Buffer> postParamsCb_;

    // Thread-safe latest decoded frame
    std::mutex frameMutex_;
    DecodedFrame latestFrame_;
    bool hasNewFrame_ = false;
    bool hasAnyFrame_ = false;
};

} // namespace xcited
