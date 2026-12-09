#pragma once

#include "core/types.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <string>

#ifdef __ANDROID__
#include <EGL/egl.h>
#include <android/native_window.h>
#endif

namespace xcited {

// Pure EGL 1.4 + OpenGL ES 3.0 renderer for Android phones, tablets & foldables.
// Keeps the EGL context & zero-copy MediaCodec SurfaceTexture alive across surface recreation
// (folding/unfolding Pixel 9 Pro Fold or rotating without dropping the Xbox stream!).
class AndroidGlRenderer {
public:
    AndroidGlRenderer();
    ~AndroidGlRenderer();

    AndroidGlRenderer(const AndroidGlRenderer&) = delete;
    AndroidGlRenderer& operator=(const AndroidGlRenderer&) = delete;

#ifdef __ANDROID__
    bool init(ANativeWindow* window, uint32_t width, uint32_t height);
    bool attachSurface(ANativeWindow* window, uint32_t width, uint32_t height);
    void detachSurface();
    ANativeWindow* videoCodecSurface() const { return videoSurfaceWindow_; }
#endif
    void resize(uint32_t width, uint32_t height);
    void shutdown();

    void notifyVideoFrame(uint32_t videoW, uint32_t videoH);
    void clearFrame();
    // When > 0 (e.g. Pixel Fold Tabletop mode), restricts Xbox video rendering strictly
    // to the upper display half [0 .. topHeightPx) above the physical hinge.
    void setVideoTopHalfHeight(uint32_t topHeightPx) { videoTopHalfPx_ = topHeightPx; }

    void renderFrame(const VideoSettings& settings,
                     const std::function<void()>& overlayCallback,
                     StreamStats& inOutStats);

    bool hasWindowSurface() const { return hasWindowSurface_; }
    uint32_t backbufferWidth() const { return backbufferW_; }
    uint32_t backbufferHeight() const { return backbufferH_; }
    std::string adapterName() const { return adapterName_; }

private:
    struct ShaderProgram {
        uint32_t program = 0;
        int locUvScaleOffset = -1;
        int locTexSizeAndCas = -1;
        int locColorAndAmbient = -1;
        int locTexMatrix = -1;
        int locTexVideo = -1;
    };

    bool compileShaders();
    bool buildProgram(const char* fragSrc, const char* label, ShaderProgram& outProg);
    void destroyProgram(ShaderProgram& prog);
    void drawVideoQuad(const VideoSettings& settings);

#ifdef __ANDROID__
    EGLDisplay display_ = EGL_NO_DISPLAY;
    EGLConfig config_ = nullptr;
    EGLContext context_ = EGL_NO_CONTEXT;
    EGLSurface windowSurface_ = EGL_NO_SURFACE;
    EGLSurface pbufferSurface_ = EGL_NO_SURFACE;
    ANativeWindow* videoSurfaceWindow_ = nullptr;
#endif
    bool hasWindowSurface_ = false;
    uint32_t backbufferW_ = 1280;
    uint32_t backbufferH_ = 720;
    uint32_t videoTopHalfPx_ = 0;
    std::string adapterName_;

    uint32_t vao_ = 0;
    uint32_t texVideoOes_ = 0;
    float texMatrix_[16] = {
        1, 0, 0, 0,
        0, 1, 0, 0,
        0, 0, 1, 0,
        0, 0, 0, 1
    };

    ShaderProgram progBilinear_;
    ShaderProgram progLanczos_;
    ShaderProgram progCas_;

    std::atomic<bool> videoFramePending_{false};
    std::atomic<bool> hasVideoFrame_{false};
    std::atomic<uint32_t> videoW_{0};
    std::atomic<uint32_t> videoH_{0};
};

} // namespace xcited
