#pragma once

#include "core/types.h"
#include "platform/linux/vaapi_decoder.h"

#include <SDL2/SDL.h>

#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

namespace xcited {

class GlRenderer {
public:
    GlRenderer();
    ~GlRenderer();

    GlRenderer(const GlRenderer&) = delete;
    GlRenderer& operator=(const GlRenderer&) = delete;

    // Creates SDL2 OpenGL 3.3 Core window/context and compiles BT.709 Bilinear/Lanczos3/CAS shaders.
    bool init(uint32_t width, uint32_t height, bool startFullscreen = false, const std::string& title = "XcitedStream");
    void shutdown();

    void resize(uint32_t width, uint32_t height);
    void setFullscreen(bool fullscreen);
    void toggleFullscreen();
    bool isFullscreen() const { return isFullscreen_; }

    // Thread-safe: acquire a recycled frame buffer (zero per-frame heap churn on decode thread)
    LinuxDecodedFrame acquireFrameBuffer();
    void recycleFrameBuffer(LinuxDecodedFrame&& frame);

    // Thread-safe: called from video decode thread to submit latest decoded YUV frame.
    // Pushes a custom SDL wake event so waitForFrameOrInput() wakes in <0.1 ms.
    void submitDecodedFrame(LinuxDecodedFrame&& frame);
    void clearFrame();

    // Event-driven wait until a decoded video frame arrives, an SDL input/window event arrives, or timeoutMs elapses.
    void waitForFrameOrInput(uint32_t timeoutMs);
    void acknowledgeFrameEvent();

    // Uploads latest YUV planes to GPU, renders with Bilinear / Lanczos3 / FidelityFX CAS + aspect ratio,
    // invokes optional ImGui overlay callback, and swaps buffers.
    void renderFrame(const VideoSettings& settings,
                     const std::function<void()>& overlayCallback,
                     StreamStats& inOutStats);

    // Captures the current decoded video frame as top-down RGBA8 via offscreen FBO (zero UI overlay).
    bool captureCurrentFrameRGBA(std::vector<uint8_t>& outRgba, uint32_t& outW, uint32_t& outH);

    // Captures the current video frame and saves a standard RGBA8 PNG using zlib (zero libpng/stb needed).
    bool saveScreenshotPng(const std::string& path);

    // Static PNG encoder helper (top-down RGBA8 -> PNG file via zlib compress2).
    static bool saveRgbaPng(const std::string& path, const uint8_t* rgba, uint32_t width, uint32_t height);

    SDL_Window* window() const { return window_; }
    void* glContext() const { return glContext_; }
    uint32_t newFrameEventType() const { return newFrameEventType_; }

    std::string adapterName() const { return adapterName_; }
    void displaySize(uint32_t& outW, uint32_t& outH) const;
    uint32_t displayWidth() const;
    uint32_t displayHeight() const;
    uint32_t displayRefreshHz() const;

    uint32_t backbufferWidth() const { return backbufferW_; }
    uint32_t backbufferHeight() const { return backbufferH_; }
    bool tearingSupported() const { return tearingSupported_; }

private:
    bool loadGlFunctions();
    bool compileShaders();
    void uploadPendingFrame();
    void uploadPlaneTexture(uint32_t tex,
                            uint32_t pbo,
                            bool reallocTex,
                            uint32_t internalFmt,
                            uint32_t format,
                            uint32_t w,
                            uint32_t h,
                            const uint8_t* srcData,
                            size_t srcBytes);
    void drawVideoQuad(uint32_t targetW, uint32_t targetH, const VideoSettings& settings, bool flipVertical = false);
    void bindVideoTextures();

    struct ShaderProgram {
        uint32_t program = 0;
        int locUvScaleOffset = -1;
        int locTexSizeAndCas = -1;
        int locColorAndAmbient = -1;
        int locIsNv12 = -1;
        int locTexY = -1;
        int locTexUV = -1;
        int locTexV = -1;
    };

    bool buildProgram(const char* fragSrc, const char* label, ShaderProgram& outProg);
    void destroyProgram(ShaderProgram& prog);

    SDL_Window* window_ = nullptr;
    SDL_GLContext glContext_ = nullptr;
    bool sdlVideoInitialized_ = false;
    bool isFullscreen_ = false;
    bool tearingSupported_ = true;
    int lastSwapInterval_ = -999;

    uint32_t backbufferW_ = 1280;
    uint32_t backbufferH_ = 720;
    std::string adapterName_;

    uint32_t newFrameEventType_ = 0;
    std::atomic<bool> frameEventPending_{false};
    std::atomic<bool> hasNewFrameAtomic_{false};

    // GL objects
    uint32_t vao_ = 0;
    uint32_t texY_ = 0;
    uint32_t texUV_ = 0; // GL_RG8 for NV12, or GL_R8 U plane for I420
    uint32_t texV_ = 0;  // GL_R8 V plane for I420
    uint32_t texYWidth_ = 0;
    uint32_t texYHeight_ = 0;
    uint32_t texUvWidth_ = 0;
    uint32_t texUvHeight_ = 0;
    bool texIsNv12_ = true;

    // Double-buffered async Pixel Buffer Objects (PBOs) for non-stalling DMA plane uploads
    bool pboSupported_ = false;
    uint32_t pboY_[2] = {0, 0};
    uint32_t pboUV_[2] = {0, 0};
    uint32_t pboV_[2] = {0, 0};
    uint32_t pboIdx_ = 0;

    // Offscreen FBO for native-resolution screenshot capture
    uint32_t captureFbo_ = 0;
    uint32_t captureTex_ = 0;
    uint32_t captureW_ = 0;
    uint32_t captureH_ = 0;

    ShaderProgram progBilinear_;
    ShaderProgram progLanczos_;
    ShaderProgram progCas_;

    // Thread-safe latest decoded frame & recycled buffer pool
    std::mutex frameMutex_;
    LinuxDecodedFrame pendingFrame_;
    std::vector<LinuxDecodedFrame> framePool_;
    bool hasNewFrame_ = false;
    bool hasUploadedFrame_ = false;
    uint32_t videoW_ = 0;
    uint32_t videoH_ = 0;
};

} // namespace xcited
