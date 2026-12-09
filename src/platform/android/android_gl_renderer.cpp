#include "platform/android/android_gl_renderer.h"
#include "platform/android/android_bridge.h"
#include "core/logger.h"

#ifdef __ANDROID__

#include <GLES3/gl3.h>
#include <GLES2/gl2ext.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <string>

namespace xcited {

namespace {

constexpr const char* kQuadVertexShaderEs = R"GLSL(#version 300 es
precision highp float;
uniform vec4 uUvScaleOffset;
out vec2 vUv;

void main() {
    vec2 screenUv = vec2(float((gl_VertexID << 1) & 2), float(gl_VertexID & 2));
    gl_Position = vec4(screenUv.x * 2.0 - 1.0, 1.0 - screenUv.y * 2.0, 0.0, 1.0);
    vUv = screenUv * uUvScaleOffset.xy + uUvScaleOffset.zw;
}
)GLSL";

constexpr const char* kOesHelpersEs = R"GLSL(#version 300 es
#extension GL_OES_EGL_image_external_essl3 : require
precision highp float;

in vec2 vUv;
out vec4 FragColor;

uniform samplerExternalOES uTexVideo;
uniform mat4 uTexMatrix;
uniform vec4 uTexSizeAndCas;   // xy = video size, z = CAS sharpness [0..1]
uniform vec4 uColorAndAmbient; // x = vibrance [0..0.5], y = contrast [0..0.25], z = ambientGlow [0|1]

vec3 sampleVideoRgb(vec2 uv) {
    // Android SurfaceTexture uses bottom-left origin; flip Y before applying stMatrix
    vec4 stUv = uTexMatrix * vec4(uv.x, 1.0 - uv.y, 0.0, 1.0);
    return texture(uTexVideo, stUv.xy).rgb;
}

vec3 applyCinemaGrade(vec3 rgb) {
    float vibrance = uColorAndAmbient.x;
    float contrast = uColorAndAmbient.y;
    if (contrast > 1e-4) {
        vec3 scurve = rgb * rgb * (3.0 - 2.0 * rgb);
        rgb = mix(rgb, scurve, clamp(contrast * 2.2, 0.0, 0.65));
    }
    if (vibrance > 1e-4) {
        float luma = dot(rgb, vec3(0.2126, 0.7152, 0.0722));
        float maxC = max(rgb.r, max(rgb.g, rgb.b));
        float minC = min(rgb.r, min(rgb.g, rgb.b));
        float sat = maxC - minC;
        float boost = vibrance * (1.0 - sat);
        rgb = mix(vec3(luma), rgb, 1.0 + boost);
    }
    return clamp(rgb, 0.0, 1.0);
}

vec4 sampleBorderColor(vec2 uv) {
    if (uColorAndAmbient.z < 0.5) {
        return vec4(0.0, 0.0, 0.0, 1.0);
    }
    vec2 clamped = clamp(uv, vec2(0.02), vec2(0.98));
    float dist = length(uv - clamped);
    vec2 spread = vec2(0.045, 0.045);
    vec3 c0 = sampleVideoRgb(clamp(clamped + vec2(-spread.x, -spread.y), vec2(0.01), vec2(0.99)));
    vec3 c1 = sampleVideoRgb(clamp(clamped + vec2( spread.x, -spread.y), vec2(0.01), vec2(0.99)));
    vec3 c2 = sampleVideoRgb(clamp(clamped + vec2(-spread.x,  spread.y), vec2(0.01), vec2(0.99)));
    vec3 c3 = sampleVideoRgb(clamp(clamped + vec2( spread.x,  spread.y), vec2(0.01), vec2(0.99)));
    vec3 avg = (c0 + c1 + c2 + c3) * 0.25;
    float falloff = exp(-dist * 5.5) * 0.34;
    return vec4(applyCinemaGrade(avg) * falloff, 1.0);
}
)GLSL";

constexpr const char* kBilinearFragEs = R"GLSL(
void main() {
    if (vUv.x < 0.0 || vUv.x > 1.0 || vUv.y < 0.0 || vUv.y > 1.0) {
        FragColor = sampleBorderColor(vUv);
        return;
    }
    FragColor = vec4(applyCinemaGrade(sampleVideoRgb(vUv)), 1.0);
}
)GLSL";

constexpr const char* kLanczosFragEs = R"GLSL(
const float kPi = 3.14159265359;

float lanczos3Weight(float x) {
    float ax = abs(x);
    if (ax < 1e-5) return 1.0;
    if (ax >= 3.0) return 0.0;
    float pix = kPi * ax;
    return (sin(pix) / pix) * (sin(pix / 3.0) / (pix / 3.0));
}

void main() {
    if (vUv.x < 0.0 || vUv.x > 1.0 || vUv.y < 0.0 || vUv.y > 1.0) {
        FragColor = sampleBorderColor(vUv);
        return;
    }

    vec2 texSize = max(uTexSizeAndCas.xy, vec2(1.0, 1.0));
    vec2 invTexSize = 1.0 / texSize;
    vec2 halfTexel = 0.5 * invTexSize;

    vec2 texPos = vUv * texSize - 0.5;
    vec2 basePos = floor(texPos);
    vec2 fracPos = texPos - basePos;

    float wx[6];
    float wy[6];
    for (int i = 0; i < 6; ++i) {
        float offset = float(i - 2);
        wx[i] = lanczos3Weight(offset - fracPos.x);
        wy[i] = lanczos3Weight(offset - fracPos.y);
    }

    vec3 accum = vec3(0.0);
    float weightSum = 0.0;
    vec3 minNeighbor = vec3(1.0);
    vec3 maxNeighbor = vec3(0.0);

    for (int y = 0; y < 6; ++y) {
        float wyCur = wy[y];
        float vCoord = clamp((basePos.y + float(y - 2) + 0.5) * invTexSize.y, halfTexel.y, 1.0 - halfTexel.y);
        for (int x = 0; x < 6; ++x) {
            float uCoord = clamp((basePos.x + float(x - 2) + 0.5) * invTexSize.x, halfTexel.x, 1.0 - halfTexel.x);
            vec3 sampleRgb = sampleVideoRgb(vec2(uCoord, vCoord));
            float w = wx[x] * wyCur;
            accum += sampleRgb * w;
            weightSum += w;
            if ((x == 2 || x == 3) && (y == 2 || y == 3)) {
                minNeighbor = min(minNeighbor, sampleRgb);
                maxNeighbor = max(maxNeighbor, sampleRgb);
            }
        }
    }

    vec3 result = accum / max(weightSum, 1e-5);
    vec3 clamped = clamp(result, minNeighbor, maxNeighbor);
    result = clamp(mix(result, clamped, 0.70), 0.0, 1.0);
    FragColor = vec4(applyCinemaGrade(result), 1.0);
}
)GLSL";

constexpr const char* kCasFragEs = R"GLSL(
vec3 sampleClamped(vec2 uv, vec2 halfTexel) {
    return sampleVideoRgb(clamp(uv, halfTexel, vec2(1.0) - halfTexel));
}

void main() {
    if (vUv.x < 0.0 || vUv.x > 1.0 || vUv.y < 0.0 || vUv.y > 1.0) {
        FragColor = sampleBorderColor(vUv);
        return;
    }

    vec2 texSize = max(uTexSizeAndCas.xy, vec2(1.0, 1.0));
    vec2 invTexSize = 1.0 / texSize;
    vec2 halfTexel = 0.5 * invTexSize;
    float sharpness = clamp(uTexSizeAndCas.z, 0.0, 1.0);

    vec3 e = sampleClamped(vUv, halfTexel);
    if (sharpness <= 1e-4) {
        FragColor = vec4(applyCinemaGrade(e), 1.0);
        return;
    }

    vec3 a = sampleClamped(vUv + vec2(-invTexSize.x, -invTexSize.y), halfTexel);
    vec3 b = sampleClamped(vUv + vec2( 0.0,          -invTexSize.y), halfTexel);
    vec3 c = sampleClamped(vUv + vec2( invTexSize.x, -invTexSize.y), halfTexel);
    vec3 d = sampleClamped(vUv + vec2(-invTexSize.x,  0.0),          halfTexel);
    vec3 f = sampleClamped(vUv + vec2( invTexSize.x,  0.0),          halfTexel);
    vec3 g = sampleClamped(vUv + vec2(-invTexSize.x,  invTexSize.y), halfTexel);
    vec3 h = sampleClamped(vUv + vec2( 0.0,           invTexSize.y), halfTexel);
    vec3 i = sampleClamped(vUv + vec2( invTexSize.x,  invTexSize.y), halfTexel);

    vec3 mnRGB  = min(min(min(d, e), min(f, b)), h);
    vec3 mnRGB2 = min(min(min(mnRGB, a), min(g, c)), i);
    mnRGB += mnRGB2;

    vec3 mxRGB  = max(max(max(d, e), max(f, b)), h);
    vec3 mxRGB2 = max(max(max(mxRGB, a), max(g, c)), i);
    mxRGB += mxRGB2;

    vec3 rcpMRGB = 1.0 / max(mxRGB, vec3(1e-5));
    vec3 ampRGB = clamp(min(mnRGB, vec3(2.0) - mxRGB) * rcpMRGB, 0.0, 1.0);
    ampRGB = sqrt(ampRGB);

    float peak = -sharpness / mix(8.0, 5.0, sharpness);
    vec3 wRGB = ampRGB * peak;

    vec3 rcpWeightRGB = 1.0 / (vec3(1.0) + 4.0 * wRGB);
    vec3 outColor = clamp(((b + d + f + h) * wRGB + e) * rcpWeightRGB, 0.0, 1.0);
    FragColor = vec4(applyCinemaGrade(outColor), 1.0);
}
)GLSL";

GLuint compileStage(GLenum type, const char* src, const char* label) {
    GLuint sh = glCreateShader(type);
    if (!sh) return 0;
    glShaderSource(sh, 1, &src, nullptr);
    glCompileShader(sh);
    GLint ok = GL_FALSE;
    glGetShaderiv(sh, GL_COMPILE_STATUS, &ok);
    if (ok != GL_TRUE) {
        GLint logLen = 0;
        glGetShaderiv(sh, GL_INFO_LOG_LENGTH, &logLen);
        std::string info(static_cast<size_t>(std::max(logLen, 1)), '\0');
        glGetShaderInfoLog(sh, static_cast<GLsizei>(info.size()), nullptr, info.data());
        LOG_ERROR("AndroidGlRenderer", std::string("GLES shader compile failed [") + label + "]: " + info);
        glDeleteShader(sh);
        return 0;
    }
    return sh;
}

} // namespace

AndroidGlRenderer::AndroidGlRenderer() = default;

AndroidGlRenderer::~AndroidGlRenderer() {
    shutdown();
}

bool AndroidGlRenderer::buildProgram(const char* fragSrc, const char* label, ShaderProgram& outProg) {
    GLuint vs = compileStage(GL_VERTEX_SHADER, kQuadVertexShaderEs, "QuadVS");
    if (!vs) return false;
    const std::string fullFrag = std::string(kOesHelpersEs) + "\n" + fragSrc;
    GLuint fs = compileStage(GL_FRAGMENT_SHADER, fullFrag.c_str(), label);
    if (!fs) {
        glDeleteShader(vs);
        return false;
    }

    GLuint prog = glCreateProgram();
    glAttachShader(prog, vs);
    glAttachShader(prog, fs);
    glLinkProgram(prog);
    glDeleteShader(vs);
    glDeleteShader(fs);

    GLint linked = GL_FALSE;
    glGetProgramiv(prog, GL_LINK_STATUS, &linked);
    if (linked != GL_TRUE) {
        GLint logLen = 0;
        glGetProgramiv(prog, GL_INFO_LOG_LENGTH, &logLen);
        std::string info(static_cast<size_t>(std::max(logLen, 1)), '\0');
        glGetProgramInfoLog(prog, static_cast<GLsizei>(info.size()), nullptr, info.data());
        LOG_ERROR("AndroidGlRenderer", std::string("GLES program link failed [") + label + "]: " + info);
        glDeleteProgram(prog);
        return false;
    }

    outProg.program = prog;
    outProg.locUvScaleOffset = glGetUniformLocation(prog, "uUvScaleOffset");
    outProg.locTexSizeAndCas = glGetUniformLocation(prog, "uTexSizeAndCas");
    outProg.locColorAndAmbient = glGetUniformLocation(prog, "uColorAndAmbient");
    outProg.locTexMatrix = glGetUniformLocation(prog, "uTexMatrix");
    outProg.locTexVideo = glGetUniformLocation(prog, "uTexVideo");

    glUseProgram(prog);
    if (outProg.locTexVideo >= 0) {
        glUniform1i(outProg.locTexVideo, 0);
    }
    glUseProgram(0);
    return true;
}

void AndroidGlRenderer::destroyProgram(ShaderProgram& prog) {
    if (prog.program != 0) {
        glDeleteProgram(prog.program);
    }
    prog = ShaderProgram{};
}

bool AndroidGlRenderer::compileShaders() {
    return buildProgram(kBilinearFragEs, "BilinearOES", progBilinear_) &&
           buildProgram(kLanczosFragEs, "Lanczos3OES", progLanczos_) &&
           buildProgram(kCasFragEs, "FidelityFXCasOES", progCas_);
}

bool AndroidGlRenderer::init(ANativeWindow* window, uint32_t width, uint32_t height) {
    shutdown();

    display_ = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    if (display_ == EGL_NO_DISPLAY) {
        LOG_ERROR("AndroidGlRenderer", "eglGetDisplay failed");
        return false;
    }

    EGLint major = 0, minor = 0;
    if (!eglInitialize(display_, &major, &minor)) {
        LOG_ERROR("AndroidGlRenderer", "eglInitialize failed");
        shutdown();
        return false;
    }

    const EGLint cfgAttribs[] = {
        EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT,
        EGL_SURFACE_TYPE, EGL_WINDOW_BIT | EGL_PBUFFER_BIT,
        EGL_RED_SIZE, 8,
        EGL_GREEN_SIZE, 8,
        EGL_BLUE_SIZE, 8,
        EGL_ALPHA_SIZE, 8,
        EGL_NONE
    };
    EGLint numConfigs = 0;
    if (!eglChooseConfig(display_, cfgAttribs, &config_, 1, &numConfigs) || numConfigs < 1) {
        LOG_ERROR("AndroidGlRenderer", "eglChooseConfig(GLES3) failed");
        shutdown();
        return false;
    }

    const EGLint ctxAttribs[] = {
        EGL_CONTEXT_CLIENT_VERSION, 3,
        EGL_NONE
    };
    context_ = eglCreateContext(display_, config_, EGL_NO_CONTEXT, ctxAttribs);
    if (context_ == EGL_NO_CONTEXT) {
        LOG_ERROR("AndroidGlRenderer", "eglCreateContext(GLES3) failed");
        shutdown();
        return false;
    }

    const EGLint pbufAttribs[] = {
        EGL_WIDTH, 1,
        EGL_HEIGHT, 1,
        EGL_NONE
    };
    pbufferSurface_ = eglCreatePbufferSurface(display_, config_, pbufAttribs);
    if (pbufferSurface_ == EGL_NO_SURFACE) {
        LOG_ERROR("AndroidGlRenderer", "eglCreatePbufferSurface failed");
        shutdown();
        return false;
    }

    if (!attachSurface(window, width, height)) {
        shutdown();
        return false;
    }

    const GLubyte* rendererStr = glGetString(GL_RENDERER);
    adapterName_ = rendererStr ? reinterpret_cast<const char*>(rendererStr) : "Android GLES 3.0";

    glGenVertexArrays(1, &vao_);
    glGenTextures(1, &texVideoOes_);
    glBindTexture(GL_TEXTURE_EXTERNAL_OES, texVideoOes_);
    glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glBindTexture(GL_TEXTURE_EXTERNAL_OES, 0);

    if (!compileShaders()) {
        shutdown();
        return false;
    }

    videoSurfaceWindow_ = androidCreateVideoSurface(texVideoOes_);
    if (!videoSurfaceWindow_) {
        LOG_ERROR("AndroidGlRenderer", "Failed to create Android SurfaceTexture for zero-copy MediaCodec");
        shutdown();
        return false;
    }

    LOG_INFO("AndroidGlRenderer",
             "Initialized EGL/GLES 3.0 zero-copy renderer on '" + adapterName_ + "' (" +
             std::to_string(backbufferW_) + "x" + std::to_string(backbufferH_) + ")");
    return true;
}

bool AndroidGlRenderer::attachSurface(ANativeWindow* window, uint32_t width, uint32_t height) {
    if (display_ == EGL_NO_DISPLAY || context_ == EGL_NO_CONTEXT || !window) {
        return false;
    }

    if (windowSurface_ != EGL_NO_SURFACE) {
        eglMakeCurrent(display_, pbufferSurface_, pbufferSurface_, context_);
        eglDestroySurface(display_, windowSurface_);
        windowSurface_ = EGL_NO_SURFACE;
    }

    windowSurface_ = eglCreateWindowSurface(display_, config_, window, nullptr);
    if (windowSurface_ == EGL_NO_SURFACE) {
        LOG_ERROR("AndroidGlRenderer", "eglCreateWindowSurface failed");
        hasWindowSurface_ = false;
        return false;
    }

    if (!eglMakeCurrent(display_, windowSurface_, windowSurface_, context_)) {
        LOG_ERROR("AndroidGlRenderer", "eglMakeCurrent(windowSurface) failed");
        eglDestroySurface(display_, windowSurface_);
        windowSurface_ = EGL_NO_SURFACE;
        hasWindowSurface_ = false;
        return false;
    }

    eglSwapInterval(display_, 1);
    EGLint eglW = 0, eglH = 0;
    if (eglQuerySurface(display_, windowSurface_, EGL_WIDTH, &eglW) &&
        eglQuerySurface(display_, windowSurface_, EGL_HEIGHT, &eglH) &&
        eglW > 0 && eglH > 0) {
        backbufferW_ = static_cast<uint32_t>(eglW);
        backbufferH_ = static_cast<uint32_t>(eglH);
    } else {
        backbufferW_ = std::max(width, 1u);
        backbufferH_ = std::max(height, 1u);
    }
    hasWindowSurface_ = true;
    return true;
}

void AndroidGlRenderer::detachSurface() {
    if (display_ != EGL_NO_DISPLAY && context_ != EGL_NO_CONTEXT && pbufferSurface_ != EGL_NO_SURFACE) {
        eglMakeCurrent(display_, pbufferSurface_, pbufferSurface_, context_);
    }
    if (display_ != EGL_NO_DISPLAY && windowSurface_ != EGL_NO_SURFACE) {
        eglDestroySurface(display_, windowSurface_);
        windowSurface_ = EGL_NO_SURFACE;
    }
    hasWindowSurface_ = false;
}

void AndroidGlRenderer::resize(uint32_t width, uint32_t height) {
    if (width > 0 && height > 0) {
        backbufferW_ = width;
        backbufferH_ = height;
    }
}

void AndroidGlRenderer::shutdown() {
    if (videoSurfaceWindow_) {
        ANativeWindow_release(videoSurfaceWindow_);
        videoSurfaceWindow_ = nullptr;
    }
    androidDestroyVideoSurface();

    if (display_ != EGL_NO_DISPLAY && context_ != EGL_NO_CONTEXT) {
        if (pbufferSurface_ != EGL_NO_SURFACE) {
            eglMakeCurrent(display_, pbufferSurface_, pbufferSurface_, context_);
        }
        destroyProgram(progCas_);
        destroyProgram(progLanczos_);
        destroyProgram(progBilinear_);
        if (texVideoOes_ != 0) {
            glDeleteTextures(1, &texVideoOes_);
            texVideoOes_ = 0;
        }
        if (vao_ != 0) {
            glDeleteVertexArrays(1, &vao_);
            vao_ = 0;
        }
        eglMakeCurrent(display_, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    }

    if (display_ != EGL_NO_DISPLAY) {
        if (windowSurface_ != EGL_NO_SURFACE) {
            eglDestroySurface(display_, windowSurface_);
            windowSurface_ = EGL_NO_SURFACE;
        }
        if (pbufferSurface_ != EGL_NO_SURFACE) {
            eglDestroySurface(display_, pbufferSurface_);
            pbufferSurface_ = EGL_NO_SURFACE;
        }
        if (context_ != EGL_NO_CONTEXT) {
            eglDestroyContext(display_, context_);
            context_ = EGL_NO_CONTEXT;
        }
        eglTerminate(display_);
        display_ = EGL_NO_DISPLAY;
    }

    hasWindowSurface_ = false;
    hasVideoFrame_.store(false);
    videoFramePending_.store(false);
}

void AndroidGlRenderer::notifyVideoFrame(uint32_t videoW, uint32_t videoH) {
    if (videoW > 0 && videoH > 0) {
        videoW_.store(videoW, std::memory_order_relaxed);
        videoH_.store(videoH, std::memory_order_relaxed);
    }
    videoFramePending_.store(true, std::memory_order_release);
}

void AndroidGlRenderer::clearFrame() {
    videoFramePending_.store(false, std::memory_order_release);
    hasVideoFrame_.store(false, std::memory_order_release);
}

void AndroidGlRenderer::drawVideoQuad(const VideoSettings& settings) {
    const uint32_t vw = videoW_.load(std::memory_order_relaxed);
    const uint32_t vh = videoH_.load(std::memory_order_relaxed);
    if (!hasVideoFrame_.load(std::memory_order_acquire) || vw == 0 || vh == 0 ||
        backbufferW_ == 0 || backbufferH_ == 0) {
        return;
    }

    const uint32_t vpW = backbufferW_;
    const bool splitTop = (videoTopHalfPx_ >= 120u && videoTopHalfPx_ < backbufferH_ - 80u);
    const uint32_t vpH = splitTop ? videoTopHalfPx_ : backbufferH_;
    const GLint vpY = splitTop ? static_cast<GLint>(backbufferH_ - videoTopHalfPx_) : 0;

    const float srcAspect = static_cast<float>(vw) / static_cast<float>(vh);
    const float dstAspect = static_cast<float>(vpW) / static_cast<float>(vpH);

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

    const float uvOffsetX = 0.5f - 0.5f * uvScaleX;
    const float uvOffsetY = 0.5f - 0.5f * uvScaleY;

    const ShaderProgram* activeProg = &progBilinear_;
    if (settings.upscaler == UpscalerMode::Lanczos3 && progLanczos_.program != 0) {
        activeProg = &progLanczos_;
    } else if (settings.upscaler == UpscalerMode::FidelityFXCAS && progCas_.program != 0) {
        activeProg = &progCas_;
    }
    if (activeProg->program == 0) return;

    glDisable(GL_DEPTH_TEST);
    glDisable(GL_BLEND);
    glViewport(0, vpY, static_cast<GLsizei>(vpW), static_cast<GLsizei>(vpH));
    if (splitTop) {
        glEnable(GL_SCISSOR_TEST);
        glScissor(0, vpY, static_cast<GLsizei>(vpW), static_cast<GLsizei>(vpH));
    } else {
        glDisable(GL_SCISSOR_TEST);
    }

    glUseProgram(activeProg->program);
    if (activeProg->locUvScaleOffset >= 0) {
        glUniform4f(activeProg->locUvScaleOffset, uvScaleX, uvScaleY, uvOffsetX, uvOffsetY);
    }
    if (activeProg->locTexSizeAndCas >= 0) {
        glUniform4f(activeProg->locTexSizeAndCas,
                    static_cast<float>(vw),
                    static_cast<float>(vh),
                    std::clamp(settings.casSharpness, 0.0f, 1.0f),
                    0.0f);
    }
    if (activeProg->locColorAndAmbient >= 0) {
        glUniform4f(activeProg->locColorAndAmbient,
                    std::clamp(settings.vibrance, 0.0f, 0.50f),
                    std::clamp(settings.contrastBoost, 0.0f, 0.25f),
                    settings.theaterAmbientGlow ? 1.0f : 0.0f,
                    0.0f);
    }
    if (activeProg->locTexMatrix >= 0) {
        glUniformMatrix4fv(activeProg->locTexMatrix, 1, GL_FALSE, texMatrix_);
    }

    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_EXTERNAL_OES, texVideoOes_);
    glBindVertexArray(vao_);
    glDrawArrays(GL_TRIANGLES, 0, 3);

    glBindVertexArray(0);
    glBindTexture(GL_TEXTURE_EXTERNAL_OES, 0);
    glUseProgram(0);
    if (splitTop) {
        glDisable(GL_SCISSOR_TEST);
        glViewport(0, 0, static_cast<GLsizei>(backbufferW_), static_cast<GLsizei>(backbufferH_));
    }
}

void AndroidGlRenderer::renderFrame(const VideoSettings& settings,
                                    const std::function<void()>& overlayCallback,
                                    StreamStats& inOutStats) {
    if (!hasWindowSurface_ || display_ == EGL_NO_DISPLAY || windowSurface_ == EGL_NO_SURFACE) {
        return;
    }

    const auto t0 = std::chrono::steady_clock::now();

    EGLint eglW = 0, eglH = 0;
    if (eglQuerySurface(display_, windowSurface_, EGL_WIDTH, &eglW) &&
        eglQuerySurface(display_, windowSurface_, EGL_HEIGHT, &eglH) &&
        eglW > 0 && eglH > 0) {
        backbufferW_ = static_cast<uint32_t>(eglW);
        backbufferH_ = static_cast<uint32_t>(eglH);
    }

    if (videoFramePending_.exchange(false, std::memory_order_acq_rel)) {
        if (androidUpdateVideoTexImage(texMatrix_)) {
            hasVideoFrame_.store(true, std::memory_order_release);
        }
    }

    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glViewport(0, 0, static_cast<GLsizei>(backbufferW_), static_cast<GLsizei>(backbufferH_));
    glClearColor(0.0f, 0.0f, 0.0f, 1.0f); // Pure OLED black margins when Ambient Glow is off
    glClear(GL_COLOR_BUFFER_BIT);

    if (hasVideoFrame_.load(std::memory_order_acquire)) {
        drawVideoQuad(settings);
    }

    if (overlayCallback) {
        overlayCallback();
    }

    eglSwapBuffers(display_, windowSurface_);

    const auto t1 = std::chrono::steady_clock::now();
    inOutStats.renderTimeMs = std::chrono::duration<double, std::milli>(t1 - t0).count();
}

} // namespace xcited

#endif // __ANDROID__
