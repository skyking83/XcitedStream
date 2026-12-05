#include "platform/linux/gl_renderer.h"
#include "core/logger.h"

#ifdef __APPLE__
#ifndef GL_SILENCE_DEPRECATION
#define GL_SILENCE_DEPRECATION
#endif
#include <OpenGL/gl3.h>
#else
#include <SDL2/SDL_opengl.h>
#endif
#include <zlib.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace xcited {

namespace {

// Minimal OpenGL 3.3 Core function pointer table (direct gl3.h binding on macOS, SDL_GL_GetProcAddress on Linux)
#ifdef __APPLE__
struct GlProcs {
    decltype(&::glActiveTexture) ActiveTexture = nullptr;
    decltype(&::glCreateShader) CreateShader = nullptr;
    decltype(&::glShaderSource) ShaderSource = nullptr;
    decltype(&::glCompileShader) CompileShader = nullptr;
    decltype(&::glGetShaderiv) GetShaderiv = nullptr;
    decltype(&::glGetShaderInfoLog) GetShaderInfoLog = nullptr;
    decltype(&::glDeleteShader) DeleteShader = nullptr;
    decltype(&::glCreateProgram) CreateProgram = nullptr;
    decltype(&::glAttachShader) AttachShader = nullptr;
    decltype(&::glLinkProgram) LinkProgram = nullptr;
    decltype(&::glGetProgramiv) GetProgramiv = nullptr;
    decltype(&::glGetProgramInfoLog) GetProgramInfoLog = nullptr;
    decltype(&::glDeleteProgram) DeleteProgram = nullptr;
    decltype(&::glUseProgram) UseProgram = nullptr;
    decltype(&::glGetUniformLocation) GetUniformLocation = nullptr;
    decltype(&::glUniform1i) Uniform1i = nullptr;
    decltype(&::glUniform4f) Uniform4f = nullptr;
    decltype(&::glGenVertexArrays) GenVertexArrays = nullptr;
    decltype(&::glBindVertexArray) BindVertexArray = nullptr;
    decltype(&::glDeleteVertexArrays) DeleteVertexArrays = nullptr;
    decltype(&::glGenFramebuffers) GenFramebuffers = nullptr;
    decltype(&::glBindFramebuffer) BindFramebuffer = nullptr;
    decltype(&::glFramebufferTexture2D) FramebufferTexture2D = nullptr;
    decltype(&::glCheckFramebufferStatus) CheckFramebufferStatus = nullptr;
    decltype(&::glDeleteFramebuffers) DeleteFramebuffers = nullptr;
    decltype(&::glGenBuffers) GenBuffers = nullptr;
    decltype(&::glDeleteBuffers) DeleteBuffers = nullptr;
    decltype(&::glBindBuffer) BindBuffer = nullptr;
    decltype(&::glBufferData) BufferData = nullptr;
    decltype(&::glMapBufferRange) MapBufferRange = nullptr;
    decltype(&::glUnmapBuffer) UnmapBuffer = nullptr;
};
#else
struct GlProcs {
    PFNGLACTIVETEXTUREPROC ActiveTexture = nullptr;
    PFNGLCREATESHADERPROC CreateShader = nullptr;
    PFNGLSHADERSOURCEPROC ShaderSource = nullptr;
    PFNGLCOMPILESHADERPROC CompileShader = nullptr;
    PFNGLGETSHADERIVPROC GetShaderiv = nullptr;
    PFNGLGETSHADERINFOLOGPROC GetShaderInfoLog = nullptr;
    PFNGLDELETESHADERPROC DeleteShader = nullptr;
    PFNGLCREATEPROGRAMPROC CreateProgram = nullptr;
    PFNGLATTACHSHADERPROC AttachShader = nullptr;
    PFNGLLINKPROGRAMPROC LinkProgram = nullptr;
    PFNGLGETPROGRAMIVPROC GetProgramiv = nullptr;
    PFNGLGETPROGRAMINFOLOGPROC GetProgramInfoLog = nullptr;
    PFNGLDELETEPROGRAMPROC DeleteProgram = nullptr;
    PFNGLUSEPROGRAMPROC UseProgram = nullptr;
    PFNGLGETUNIFORMLOCATIONPROC GetUniformLocation = nullptr;
    PFNGLUNIFORM1IPROC Uniform1i = nullptr;
    PFNGLUNIFORM4FPROC Uniform4f = nullptr;
    PFNGLGENVERTEXARRAYSPROC GenVertexArrays = nullptr;
    PFNGLBINDVERTEXARRAYPROC BindVertexArray = nullptr;
    PFNGLDELETEVERTEXARRAYSPROC DeleteVertexArrays = nullptr;
    PFNGLGENFRAMEBUFFERSPROC GenFramebuffers = nullptr;
    PFNGLBINDFRAMEBUFFERPROC BindFramebuffer = nullptr;
    PFNGLFRAMEBUFFERTEXTURE2DPROC FramebufferTexture2D = nullptr;
    PFNGLCHECKFRAMEBUFFERSTATUSPROC CheckFramebufferStatus = nullptr;
    PFNGLDELETEFRAMEBUFFERSPROC DeleteFramebuffers = nullptr;
    PFNGLGENBUFFERSPROC GenBuffers = nullptr;
    PFNGLDELETEBUFFERSPROC DeleteBuffers = nullptr;
    PFNGLBINDBUFFERPROC BindBuffer = nullptr;
    PFNGLBUFFERDATAPROC BufferData = nullptr;
    PFNGLMAPBUFFERRANGEPROC MapBufferRange = nullptr;
    PFNGLUNMAPBUFFERPROC UnmapBuffer = nullptr;
};
#endif

GlProcs g_gl{};

#ifndef __APPLE__
template <typename Fn>
bool loadGlSym(Fn& outFn, const char* name) {
    outFn = reinterpret_cast<Fn>(SDL_GL_GetProcAddress(name));
    if (!outFn) {
        LOG_ERROR("GlRenderer", std::string("Missing OpenGL 3.3 symbol: ") + name);
        return false;
    }
    return true;
}

template <typename Fn>
bool loadOptionalGlSym(Fn& outFn, const char* name) {
    outFn = reinterpret_cast<Fn>(SDL_GL_GetProcAddress(name));
    return outFn != nullptr;
}
#endif

// Fullscreen triangle vertex shader using gl_VertexID (matches src/video/shaders.h)
constexpr const char* kQuadVertexShaderGlsl = R"GLSL(#version 330 core
uniform vec4 uUvScaleOffset;
out vec2 vUv;

void main() {
    vec2 screenUv = vec2(float((gl_VertexID << 1) & 2), float(gl_VertexID & 2));
    gl_Position = vec4(screenUv.x * 2.0 - 1.0, 1.0 - screenUv.y * 2.0, 0.0, 1.0);
    vUv = screenUv * uUvScaleOffset.xy + uUvScaleOffset.zw;
}
)GLSL";

// Shared BT.709 limited-range NV12 / I420 -> RGB GPU sampling block
constexpr const char* kYuvHelpersGlsl = R"GLSL(#version 330 core
in vec2 vUv;
out vec4 FragColor;

uniform sampler2D uTexY;
uniform sampler2D uTexUV;
uniform sampler2D uTexV;
uniform vec4 uTexSizeAndCas;     // xy = video size, z = CAS sharpness [0..1]
uniform vec4 uColorAndAmbient;   // x = vibrance [0..0.5], y = contrast [0..0.25], z = ambientGlow [0|1]
uniform int uIsNv12;

vec3 sampleYuvRgb(vec2 uv) {
    float yRaw = texture(uTexY, uv).r;
    float uRaw;
    float vRaw;
    if (uIsNv12 != 0) {
        vec2 uvSample = texture(uTexUV, uv).rg;
        uRaw = uvSample.x;
        vRaw = uvSample.y;
    } else {
        uRaw = texture(uTexUV, uv).r;
        vRaw = texture(uTexV, uv).r;
    }

    // BT.709 limited range (Y: 16..235, Cb/Cr: 16..240) -> full-range RGB
    float y  = (yRaw - (16.0  / 255.0)) * (255.0 / 219.0);
    float cb = (uRaw - (128.0 / 255.0)) * (255.0 / 224.0);
    float cr = (vRaw - (128.0 / 255.0)) * (255.0 / 224.0);

    vec3 rgb = vec3(
        y + 1.5748 * cr,
        y - 0.187324 * cb - 0.468124 * cr,
        y + 1.8556 * cb
    );
    return clamp(rgb, 0.0, 1.0);
}

// Cinema Picture Grade: non-clipping smart vibrance + smooth S-curve contrast punch (great for VR LCD pancake optics)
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

// GPU Theater Ambient Glow (Ambilight): ultra-low-cost soft edge-color glow in letterbox/pillarbox margins
vec4 sampleBorderColor(vec2 uv) {
    if (uColorAndAmbient.z < 0.5) {
        return vec4(0.0, 0.0, 0.0, 1.0);
    }
    vec2 clamped = clamp(uv, vec2(0.02), vec2(0.98));
    float dist = length(uv - clamped);
    vec2 spread = vec2(0.045, 0.045);
    vec3 c0 = sampleYuvRgb(clamp(clamped + vec2(-spread.x, -spread.y), vec2(0.01), vec2(0.99)));
    vec3 c1 = sampleYuvRgb(clamp(clamped + vec2( spread.x, -spread.y), vec2(0.01), vec2(0.99)));
    vec3 c2 = sampleYuvRgb(clamp(clamped + vec2(-spread.x,  spread.y), vec2(0.01), vec2(0.99)));
    vec3 c3 = sampleYuvRgb(clamp(clamped + vec2( spread.x,  spread.y), vec2(0.01), vec2(0.99)));
    vec3 avg = (c0 + c1 + c2 + c3) * 0.25;
    float falloff = exp(-dist * 5.5) * 0.34;
    return vec4(applyCinemaGrade(avg) * falloff, 1.0);
}
)GLSL";

constexpr const char* kBilinearFragmentShaderGlsl = R"GLSL(
void main() {
    if (vUv.x < 0.0 || vUv.x > 1.0 || vUv.y < 0.0 || vUv.y > 1.0) {
        FragColor = sampleBorderColor(vUv);
        return;
    }
    FragColor = vec4(applyCinemaGrade(sampleYuvRgb(vUv)), 1.0);
}
)GLSL";

// 6x6 Lanczos3 GPU upscaler with central 2x2 anti-ringing clamp (matches src/video/shaders.h)
constexpr const char* kLanczosFragmentShaderGlsl = R"GLSL(
const float kPi = 3.14159265359;

float lanczos3Weight(float x) {
    float ax = abs(x);
    if (ax < 1e-5) {
        return 1.0;
    }
    if (ax >= 3.0) {
        return 0.0;
    }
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
            vec3 sampleRgb = sampleYuvRgb(vec2(uCoord, vCoord));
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

// AMD FidelityFX CAS (Contrast Adaptive Sharpening) fragment shader (matches src/video/shaders.h)
constexpr const char* kCasFragmentShaderGlsl = R"GLSL(
vec3 sampleClamped(vec2 uv, vec2 halfTexel) {
    return sampleYuvRgb(clamp(uv, halfTexel, vec2(1.0) - halfTexel));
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

GLuint compileShaderStage(GLenum type, const char* source, const char* label) {
    GLuint shader = g_gl.CreateShader(type);
    if (!shader) {
        return 0;
    }
    g_gl.ShaderSource(shader, 1, &source, nullptr);
    g_gl.CompileShader(shader);

    GLint status = GL_FALSE;
    g_gl.GetShaderiv(shader, GL_COMPILE_STATUS, &status);
    if (status != GL_TRUE) {
        GLint logLen = 0;
        g_gl.GetShaderiv(shader, GL_INFO_LOG_LENGTH, &logLen);
        std::string info(static_cast<size_t>(std::max(logLen, 1)), '\0');
        g_gl.GetShaderInfoLog(shader, static_cast<GLsizei>(info.size()), nullptr, info.data());
        LOG_ERROR("GlRenderer", std::string("GLSL compile failed [") + label + "]: " + info);
        g_gl.DeleteShader(shader);
        return 0;
    }
    return shader;
}

void writeBe32(std::vector<uint8_t>& out, uint32_t v) {
    out.push_back(static_cast<uint8_t>((v >> 24) & 0xFFu));
    out.push_back(static_cast<uint8_t>((v >> 16) & 0xFFu));
    out.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
    out.push_back(static_cast<uint8_t>(v & 0xFFu));
}

void appendPngChunk(std::vector<uint8_t>& out, const char type[4], const uint8_t* data, uint32_t len) {
    writeBe32(out, len);
    const size_t typeStart = out.size();
    out.insert(out.end(), type, type + 4);
    if (data && len > 0) {
        out.insert(out.end(), data, data + len);
    }
    uLong crc = crc32(0L, Z_NULL, 0);
    crc = crc32(crc, out.data() + typeStart, 4u + len);
    writeBe32(out, static_cast<uint32_t>(crc));
}

} // namespace

GlRenderer::GlRenderer() = default;

GlRenderer::~GlRenderer() {
    shutdown();
}

bool GlRenderer::loadGlFunctions() {
#ifdef __APPLE__
    g_gl.ActiveTexture = &::glActiveTexture;
    g_gl.CreateShader = &::glCreateShader;
    g_gl.ShaderSource = &::glShaderSource;
    g_gl.CompileShader = &::glCompileShader;
    g_gl.GetShaderiv = &::glGetShaderiv;
    g_gl.GetShaderInfoLog = &::glGetShaderInfoLog;
    g_gl.DeleteShader = &::glDeleteShader;
    g_gl.CreateProgram = &::glCreateProgram;
    g_gl.AttachShader = &::glAttachShader;
    g_gl.LinkProgram = &::glLinkProgram;
    g_gl.GetProgramiv = &::glGetProgramiv;
    g_gl.GetProgramInfoLog = &::glGetProgramInfoLog;
    g_gl.DeleteProgram = &::glDeleteProgram;
    g_gl.UseProgram = &::glUseProgram;
    g_gl.GetUniformLocation = &::glGetUniformLocation;
    g_gl.Uniform1i = &::glUniform1i;
    g_gl.Uniform4f = &::glUniform4f;
    g_gl.GenVertexArrays = &::glGenVertexArrays;
    g_gl.BindVertexArray = &::glBindVertexArray;
    g_gl.DeleteVertexArrays = &::glDeleteVertexArrays;
    g_gl.GenFramebuffers = &::glGenFramebuffers;
    g_gl.BindFramebuffer = &::glBindFramebuffer;
    g_gl.FramebufferTexture2D = &::glFramebufferTexture2D;
    g_gl.CheckFramebufferStatus = &::glCheckFramebufferStatus;
    g_gl.DeleteFramebuffers = &::glDeleteFramebuffers;
    g_gl.GenBuffers = &::glGenBuffers;
    g_gl.DeleteBuffers = &::glDeleteBuffers;
    g_gl.BindBuffer = &::glBindBuffer;
    g_gl.BufferData = &::glBufferData;
    g_gl.MapBufferRange = &::glMapBufferRange;
    g_gl.UnmapBuffer = &::glUnmapBuffer;
    pboSupported_ = true;
    return true;
#else
    const bool coreOk =
        loadGlSym(g_gl.ActiveTexture, "glActiveTexture") &&
        loadGlSym(g_gl.CreateShader, "glCreateShader") &&
        loadGlSym(g_gl.ShaderSource, "glShaderSource") &&
        loadGlSym(g_gl.CompileShader, "glCompileShader") &&
        loadGlSym(g_gl.GetShaderiv, "glGetShaderiv") &&
        loadGlSym(g_gl.GetShaderInfoLog, "glGetShaderInfoLog") &&
        loadGlSym(g_gl.DeleteShader, "glDeleteShader") &&
        loadGlSym(g_gl.CreateProgram, "glCreateProgram") &&
        loadGlSym(g_gl.AttachShader, "glAttachShader") &&
        loadGlSym(g_gl.LinkProgram, "glLinkProgram") &&
        loadGlSym(g_gl.GetProgramiv, "glGetProgramiv") &&
        loadGlSym(g_gl.GetProgramInfoLog, "glGetProgramInfoLog") &&
        loadGlSym(g_gl.DeleteProgram, "glDeleteProgram") &&
        loadGlSym(g_gl.UseProgram, "glUseProgram") &&
        loadGlSym(g_gl.GetUniformLocation, "glGetUniformLocation") &&
        loadGlSym(g_gl.Uniform1i, "glUniform1i") &&
        loadGlSym(g_gl.Uniform4f, "glUniform4f") &&
        loadGlSym(g_gl.GenVertexArrays, "glGenVertexArrays") &&
        loadGlSym(g_gl.BindVertexArray, "glBindVertexArray") &&
        loadGlSym(g_gl.DeleteVertexArrays, "glDeleteVertexArrays") &&
        loadGlSym(g_gl.GenFramebuffers, "glGenFramebuffers") &&
        loadGlSym(g_gl.BindFramebuffer, "glBindFramebuffer") &&
        loadGlSym(g_gl.FramebufferTexture2D, "glFramebufferTexture2D") &&
        loadGlSym(g_gl.CheckFramebufferStatus, "glCheckFramebufferStatus") &&
        loadGlSym(g_gl.DeleteFramebuffers, "glDeleteFramebuffers");
    if (!coreOk) {
        return false;
    }
    pboSupported_ =
        loadOptionalGlSym(g_gl.GenBuffers, "glGenBuffers") &&
        loadOptionalGlSym(g_gl.DeleteBuffers, "glDeleteBuffers") &&
        loadOptionalGlSym(g_gl.BindBuffer, "glBindBuffer") &&
        loadOptionalGlSym(g_gl.BufferData, "glBufferData") &&
        loadOptionalGlSym(g_gl.MapBufferRange, "glMapBufferRange") &&
        loadOptionalGlSym(g_gl.UnmapBuffer, "glUnmapBuffer");
    return true;
#endif
}

bool GlRenderer::buildProgram(const char* fragSrc, const char* label, ShaderProgram& outProg) {
    GLuint vs = compileShaderStage(GL_VERTEX_SHADER, kQuadVertexShaderGlsl, "QuadVS");
    if (!vs) {
        return false;
    }
    const std::string fullFrag = std::string(kYuvHelpersGlsl) + "\n" + fragSrc;
    GLuint fs = compileShaderStage(GL_FRAGMENT_SHADER, fullFrag.c_str(), label);
    if (!fs) {
        g_gl.DeleteShader(vs);
        return false;
    }

    GLuint prog = g_gl.CreateProgram();
    g_gl.AttachShader(prog, vs);
    g_gl.AttachShader(prog, fs);
    g_gl.LinkProgram(prog);

    g_gl.DeleteShader(vs);
    g_gl.DeleteShader(fs);

    GLint linked = GL_FALSE;
    g_gl.GetProgramiv(prog, GL_LINK_STATUS, &linked);
    if (linked != GL_TRUE) {
        GLint logLen = 0;
        g_gl.GetProgramiv(prog, GL_INFO_LOG_LENGTH, &logLen);
        std::string info(static_cast<size_t>(std::max(logLen, 1)), '\0');
        g_gl.GetProgramInfoLog(prog, static_cast<GLsizei>(info.size()), nullptr, info.data());
        LOG_ERROR("GlRenderer", std::string("GLSL link failed [") + label + "]: " + info);
        g_gl.DeleteProgram(prog);
        return false;
    }

    outProg.program = prog;
    outProg.locUvScaleOffset = g_gl.GetUniformLocation(prog, "uUvScaleOffset");
    outProg.locTexSizeAndCas = g_gl.GetUniformLocation(prog, "uTexSizeAndCas");
    outProg.locColorAndAmbient = g_gl.GetUniformLocation(prog, "uColorAndAmbient");
    outProg.locIsNv12 = g_gl.GetUniformLocation(prog, "uIsNv12");
    outProg.locTexY = g_gl.GetUniformLocation(prog, "uTexY");
    outProg.locTexUV = g_gl.GetUniformLocation(prog, "uTexUV");
    outProg.locTexV = g_gl.GetUniformLocation(prog, "uTexV");

    g_gl.UseProgram(prog);
    if (outProg.locTexY >= 0) g_gl.Uniform1i(outProg.locTexY, 0);
    if (outProg.locTexUV >= 0) g_gl.Uniform1i(outProg.locTexUV, 1);
    if (outProg.locTexV >= 0) g_gl.Uniform1i(outProg.locTexV, 2);
    g_gl.UseProgram(0);
    return true;
}

void GlRenderer::destroyProgram(ShaderProgram& prog) {
    if (prog.program != 0 && g_gl.DeleteProgram) {
        g_gl.DeleteProgram(prog.program);
    }
    prog = ShaderProgram{};
}

bool GlRenderer::compileShaders() {
    return buildProgram(kBilinearFragmentShaderGlsl, "BilinearFS", progBilinear_) &&
           buildProgram(kLanczosFragmentShaderGlsl, "Lanczos3FS", progLanczos_) &&
           buildProgram(kCasFragmentShaderGlsl, "FidelityFXCasFS", progCas_);
}

bool GlRenderer::init(uint32_t width, uint32_t height, bool startFullscreen, const std::string& title) {
    shutdown();

    if ((SDL_WasInit(SDL_INIT_VIDEO) & SDL_INIT_VIDEO) == 0) {
        if (SDL_InitSubSystem(SDL_INIT_VIDEO) != 0) {
            LOG_ERROR("GlRenderer", std::string("SDL_InitSubSystem(VIDEO) failed: ") + SDL_GetError());
            return false;
        }
        sdlVideoInitialized_ = true;
    }

#ifdef __APPLE__
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_FLAGS, SDL_GL_CONTEXT_FORWARD_COMPATIBLE_FLAG);
#else
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_FLAGS, 0);
#endif
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_CORE);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 3);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 3);
    SDL_GL_SetAttribute(SDL_GL_DOUBLEBUFFER, 1);
    SDL_GL_SetAttribute(SDL_GL_RED_SIZE, 8);
    SDL_GL_SetAttribute(SDL_GL_GREEN_SIZE, 8);
    SDL_GL_SetAttribute(SDL_GL_BLUE_SIZE, 8);
    SDL_GL_SetAttribute(SDL_GL_ALPHA_SIZE, 8);
    SDL_GL_SetAttribute(SDL_GL_DEPTH_SIZE, 0);
    SDL_GL_SetAttribute(SDL_GL_STENCIL_SIZE, 0);

    Uint32 winFlags = SDL_WINDOW_OPENGL | SDL_WINDOW_RESIZABLE | SDL_WINDOW_ALLOW_HIGHDPI;
    if (startFullscreen) {
        winFlags |= SDL_WINDOW_FULLSCREEN_DESKTOP;
    }

    window_ = SDL_CreateWindow(title.c_str(),
                               SDL_WINDOWPOS_CENTERED,
                               SDL_WINDOWPOS_CENTERED,
                               static_cast<int>(std::max(width, 320u)),
                               static_cast<int>(std::max(height, 240u)),
                               winFlags);
    if (!window_) {
        LOG_ERROR("GlRenderer", std::string("SDL_CreateWindow failed: ") + SDL_GetError());
        shutdown();
        return false;
    }

    isFullscreen_ = startFullscreen;

    glContext_ = SDL_GL_CreateContext(window_);
    if (!glContext_) {
        LOG_ERROR("GlRenderer", std::string("SDL_GL_CreateContext(3.3 Core) failed: ") + SDL_GetError());
        shutdown();
        return false;
    }

    if (SDL_GL_MakeCurrent(window_, glContext_) != 0) {
        LOG_ERROR("GlRenderer", std::string("SDL_GL_MakeCurrent failed: ") + SDL_GetError());
        shutdown();
        return false;
    }

    if (!loadGlFunctions()) {
        shutdown();
        return false;
    }

    const GLubyte* rendererStr = glGetString(GL_RENDERER);
    adapterName_ = rendererStr ? reinterpret_cast<const char*>(rendererStr) : "OpenGL 3.3 Core";

    int drawW = 0;
    int drawH = 0;
    SDL_GL_GetDrawableSize(window_, &drawW, &drawH);
    backbufferW_ = static_cast<uint32_t>(std::max(drawW, 1));
    backbufferH_ = static_cast<uint32_t>(std::max(drawH, 1));

    // Check immediate present (swap interval 0) support
    tearingSupported_ = (SDL_GL_SetSwapInterval(0) == 0);
    lastSwapInterval_ = tearingSupported_ ? 0 : 1;

    // Empty VAO required by OpenGL 3.3 Core for gl_VertexID fullscreen triangle
    g_gl.GenVertexArrays(1, &vao_);
    g_gl.BindVertexArray(vao_);

    // Create GPU textures for Y, UV (or U), and V planes
    auto createPlaneTex = [](GLuint& tex) {
        glGenTextures(1, &tex);
        glBindTexture(GL_TEXTURE_2D, tex);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    };
    createPlaneTex(texY_);
    createPlaneTex(texUV_);
    createPlaneTex(texV_);
    glBindTexture(GL_TEXTURE_2D, 0);

    if (pboSupported_) {
        g_gl.GenBuffers(2, pboY_);
        g_gl.GenBuffers(2, pboUV_);
        g_gl.GenBuffers(2, pboV_);
        pboIdx_ = 0;
    }

    if (!compileShaders()) {
        shutdown();
        return false;
    }

    newFrameEventType_ = SDL_RegisterEvents(1);
    if (newFrameEventType_ == static_cast<uint32_t>(-1)) {
        newFrameEventType_ = 0;
    }

    LOG_INFO("GlRenderer",
             "Initialized OpenGL 3.3 Core renderer on '" + adapterName_ +
             "' (" + std::to_string(backbufferW_) + "x" + std::to_string(backbufferH_) +
             " @ " + std::to_string(displayRefreshHz()) + " Hz, immediate=" +
             (tearingSupported_ ? "true" : "false") +
             ", pbo=" + (pboSupported_ ? "async-2x" : "direct") + ")");
    return true;
}

void GlRenderer::shutdown() {
    {
        std::lock_guard<std::mutex> lock(frameMutex_);
        pendingFrame_ = LinuxDecodedFrame{};
        framePool_.clear();
        hasNewFrame_ = false;
        hasUploadedFrame_ = false;
        videoW_ = 0;
        videoH_ = 0;
    }
    hasNewFrameAtomic_.store(false);
    frameEventPending_.store(false);

    if (glContext_ && window_) {
        SDL_GL_MakeCurrent(window_, glContext_);

        destroyProgram(progCas_);
        destroyProgram(progLanczos_);
        destroyProgram(progBilinear_);

        if (g_gl.DeleteBuffers) {
            if (pboY_[0] || pboY_[1]) { g_gl.DeleteBuffers(2, pboY_); pboY_[0] = pboY_[1] = 0; }
            if (pboUV_[0] || pboUV_[1]) { g_gl.DeleteBuffers(2, pboUV_); pboUV_[0] = pboUV_[1] = 0; }
            if (pboV_[0] || pboV_[1]) { g_gl.DeleteBuffers(2, pboV_); pboV_[0] = pboV_[1] = 0; }
        }
        pboSupported_ = false;
        pboIdx_ = 0;

        if (captureFbo_ != 0 && g_gl.DeleteFramebuffers) {
            g_gl.DeleteFramebuffers(1, &captureFbo_);
            captureFbo_ = 0;
        }
        if (captureTex_ != 0) {
            glDeleteTextures(1, &captureTex_);
            captureTex_ = 0;
        }
        captureW_ = 0;
        captureH_ = 0;

        if (texV_ != 0) { glDeleteTextures(1, &texV_); texV_ = 0; }
        if (texUV_ != 0) { glDeleteTextures(1, &texUV_); texUV_ = 0; }
        if (texY_ != 0) { glDeleteTextures(1, &texY_); texY_ = 0; }
        texYWidth_ = texYHeight_ = texUvWidth_ = texUvHeight_ = 0;

        if (vao_ != 0 && g_gl.DeleteVertexArrays) {
            g_gl.DeleteVertexArrays(1, &vao_);
            vao_ = 0;
        }

        SDL_GL_DeleteContext(glContext_);
        glContext_ = nullptr;
    }

    if (window_) {
        SDL_DestroyWindow(window_);
        window_ = nullptr;
    }

    if (sdlVideoInitialized_) {
        SDL_QuitSubSystem(SDL_INIT_VIDEO);
        sdlVideoInitialized_ = false;
    }

    isFullscreen_ = false;
    lastSwapInterval_ = -999;
}

void GlRenderer::resize(uint32_t width, uint32_t height) {
    if (window_) {
        int drawW = 0;
        int drawH = 0;
        SDL_GL_GetDrawableSize(window_, &drawW, &drawH);
        if (drawW > 0 && drawH > 0) {
            backbufferW_ = static_cast<uint32_t>(drawW);
            backbufferH_ = static_cast<uint32_t>(drawH);
            return;
        }
    }
    if (width > 0 && height > 0) {
        backbufferW_ = width;
        backbufferH_ = height;
    }
}

void GlRenderer::setFullscreen(bool fullscreen) {
    if (!window_ || fullscreen == isFullscreen_) {
        return;
    }
    if (SDL_SetWindowFullscreen(window_, fullscreen ? SDL_WINDOW_FULLSCREEN_DESKTOP : 0) == 0) {
        isFullscreen_ = fullscreen;
        resize(backbufferW_, backbufferH_);
    }
}

void GlRenderer::toggleFullscreen() {
    setFullscreen(!isFullscreen_);
}

LinuxDecodedFrame GlRenderer::acquireFrameBuffer() {
    std::lock_guard<std::mutex> lock(frameMutex_);
    if (!framePool_.empty()) {
        LinuxDecodedFrame recycled = std::move(framePool_.back());
        framePool_.pop_back();
        return recycled;
    }
    return LinuxDecodedFrame{};
}

void GlRenderer::recycleFrameBuffer(LinuxDecodedFrame&& frame) {
    if (frame.yPlane.capacity() == 0) {
        return;
    }
    frame.width = 0;
    frame.height = 0;
    std::lock_guard<std::mutex> lock(frameMutex_);
    if (framePool_.size() < 3) {
        framePool_.push_back(std::move(frame));
    }
}

void GlRenderer::submitDecodedFrame(LinuxDecodedFrame&& frame) {
    if (frame.width == 0 || frame.height == 0 || frame.yPlane.empty()) {
        recycleFrameBuffer(std::move(frame));
        return;
    }
    {
        std::lock_guard<std::mutex> lock(frameMutex_);
        if (hasNewFrame_ && pendingFrame_.yPlane.capacity() > 0 && framePool_.size() < 3) {
            pendingFrame_.width = 0;
            pendingFrame_.height = 0;
            framePool_.push_back(std::move(pendingFrame_));
        }
        pendingFrame_ = std::move(frame);
        hasNewFrame_ = true;
    }
    hasNewFrameAtomic_.store(true, std::memory_order_release);

    if (newFrameEventType_ != 0 && !frameEventPending_.exchange(true, std::memory_order_acq_rel)) {
        SDL_Event ev{};
        ev.type = newFrameEventType_;
        SDL_PushEvent(&ev);
    }
}

void GlRenderer::clearFrame() {
    std::lock_guard<std::mutex> lock(frameMutex_);
    pendingFrame_ = LinuxDecodedFrame{};
    hasNewFrame_ = false;
    hasUploadedFrame_ = false;
    videoW_ = 0;
    videoH_ = 0;
    hasNewFrameAtomic_.store(false, std::memory_order_release);
}

void GlRenderer::acknowledgeFrameEvent() {
    frameEventPending_.store(false, std::memory_order_release);
}

void GlRenderer::waitForFrameOrInput(uint32_t timeoutMs) {
    if (hasNewFrameAtomic_.load(std::memory_order_acquire)) {
        return;
    }
    SDL_Event ev{};
    if (SDL_WaitEventTimeout(&ev, static_cast<int>(timeoutMs)) == 1) {
        if (newFrameEventType_ != 0 && ev.type == newFrameEventType_) {
            frameEventPending_.store(false, std::memory_order_release);
        } else {
            // Re-queue non-wake events so the main SDL_PollEvent loop processes every input/window event
            SDL_PushEvent(&ev);
        }
    }
}

void GlRenderer::uploadPlaneTexture(uint32_t tex,
                                    uint32_t pbo,
                                    bool reallocTex,
                                    uint32_t internalFmt,
                                    uint32_t format,
                                    uint32_t w,
                                    uint32_t h,
                                    const uint8_t* srcData,
                                    size_t srcBytes) {
    glBindTexture(GL_TEXTURE_2D, tex);
    if (reallocTex) {
        if (pboSupported_) {
            g_gl.BindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
        }
        glTexImage2D(GL_TEXTURE_2D, 0, static_cast<GLint>(internalFmt),
                     static_cast<GLsizei>(w), static_cast<GLsizei>(h),
                     0, format, GL_UNSIGNED_BYTE, srcData);
        return;
    }

    if (pboSupported_ && pbo != 0 && srcBytes > 0) {
        g_gl.BindBuffer(GL_PIXEL_UNPACK_BUFFER, pbo);
        // Orphan the staging PBO so the GPU driver never stalls waiting on the previous frame's DMA transfer.
        g_gl.BufferData(GL_PIXEL_UNPACK_BUFFER, static_cast<GLsizeiptr>(srcBytes), nullptr, GL_STREAM_DRAW);
        void* mapped = g_gl.MapBufferRange(
            GL_PIXEL_UNPACK_BUFFER,
            0,
            static_cast<GLsizeiptr>(srcBytes),
            GL_MAP_WRITE_BIT | GL_MAP_INVALIDATE_BUFFER_BIT | GL_MAP_UNSYNCHRONIZED_BIT);
        if (mapped) {
            std::memcpy(mapped, srcData, srcBytes);
            g_gl.UnmapBuffer(GL_PIXEL_UNPACK_BUFFER);
            glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0,
                            static_cast<GLsizei>(w), static_cast<GLsizei>(h),
                            format, GL_UNSIGNED_BYTE, nullptr);
            g_gl.BindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
            return;
        }
        g_gl.BindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
    }

    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0,
                    static_cast<GLsizei>(w), static_cast<GLsizei>(h),
                    format, GL_UNSIGNED_BYTE, srcData);
}

void GlRenderer::uploadPendingFrame() {
    LinuxDecodedFrame frame;
    {
        std::lock_guard<std::mutex> lock(frameMutex_);
        if (!hasNewFrame_) {
            return;
        }
        frame = std::move(pendingFrame_);
        hasNewFrame_ = false;
    }
    hasNewFrameAtomic_.store(false, std::memory_order_release);

    if (frame.width == 0 || frame.height == 0 || frame.yPlane.empty()) {
        recycleFrameBuffer(std::move(frame));
        return;
    }

    const uint32_t w = frame.width;
    const uint32_t h = frame.height;
    const uint32_t uvW = (w + 1u) / 2u;
    const uint32_t uvH = (h + 1u) / 2u;
    const uint32_t slot = pboIdx_ & 1u;

    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);

    // Upload Y plane (GL_R8) via double-buffered async PBO
    glPixelStorei(GL_UNPACK_ROW_LENGTH, static_cast<GLint>(frame.yStride));
    const bool reallocY = (texYWidth_ != w || texYHeight_ != h);
    const size_t yBytes = std::min(frame.yPlane.size(), static_cast<size_t>(frame.yStride) * h);
    uploadPlaneTexture(texY_, pboY_[slot], reallocY, GL_R8, GL_RED, w, h, frame.yPlane.data(), yBytes);
    if (reallocY) {
        texYWidth_ = w;
        texYHeight_ = h;
    }

    if (frame.isNv12 && !frame.uvPlane.empty()) {
        // Upload interleaved UV plane (GL_RG8)
        const uint32_t uvRowPixels = frame.uvStride / 2u;
        glPixelStorei(GL_UNPACK_ROW_LENGTH, static_cast<GLint>(uvRowPixels));
        const bool reallocUv = (!texIsNv12_ || texUvWidth_ != uvW || texUvHeight_ != uvH);
        const size_t uvBytes = std::min(frame.uvPlane.size(), static_cast<size_t>(frame.uvStride) * uvH);
        uploadPlaneTexture(texUV_, pboUV_[slot], reallocUv, GL_RG8, GL_RG, uvW, uvH, frame.uvPlane.data(), uvBytes);
        if (reallocUv) {
            texUvWidth_ = uvW;
            texUvHeight_ = uvH;
            texIsNv12_ = true;
        }
    } else if (!frame.isNv12 && !frame.uPlane.empty() && !frame.vPlane.empty()) {
        // Upload planar U (texUV_) and V (texV_) as GL_R8
        glPixelStorei(GL_UNPACK_ROW_LENGTH, static_cast<GLint>(frame.uvStride));
        const bool reallocChroma = texIsNv12_ || texUvWidth_ != uvW || texUvHeight_ != uvH;
        const size_t uBytes = std::min(frame.uPlane.size(), static_cast<size_t>(frame.uvStride) * uvH);
        const size_t vBytes = std::min(frame.vPlane.size(), static_cast<size_t>(frame.uvStride) * uvH);

        uploadPlaneTexture(texUV_, pboUV_[slot], reallocChroma, GL_R8, GL_RED, uvW, uvH, frame.uPlane.data(), uBytes);
        uploadPlaneTexture(texV_, pboV_[slot], reallocChroma, GL_R8, GL_RED, uvW, uvH, frame.vPlane.data(), vBytes);
        if (reallocChroma) {
            texUvWidth_ = uvW;
            texUvHeight_ = uvH;
            texIsNv12_ = false;
        }
    }

    glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
    glBindTexture(GL_TEXTURE_2D, 0);
    pboIdx_ ^= 1u;

    videoW_ = w;
    videoH_ = h;
    hasUploadedFrame_ = true;

    // Return backing YUV plane memory to the pool for the decode thread (zero per-frame malloc/free)
    recycleFrameBuffer(std::move(frame));
}

void GlRenderer::bindVideoTextures() {
    g_gl.ActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, texY_);
    g_gl.ActiveTexture(GL_TEXTURE1);
    glBindTexture(GL_TEXTURE_2D, texUV_);
    g_gl.ActiveTexture(GL_TEXTURE2);
    glBindTexture(GL_TEXTURE_2D, texIsNv12_ ? texUV_ : texV_);
}

void GlRenderer::drawVideoQuad(uint32_t targetW,
                               uint32_t targetH,
                               const VideoSettings& settings,
                               bool flipVertical) {
    if (!hasUploadedFrame_ || videoW_ == 0 || videoH_ == 0 || targetW == 0 || targetH == 0) {
        return;
    }

    const float srcAspect = static_cast<float>(videoW_) / static_cast<float>(videoH_);
    const float dstAspect = static_cast<float>(targetW) / static_cast<float>(targetH);

    float uvScaleX = 1.0f;
    float uvScaleY = 1.0f;

    if (!flipVertical) {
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
    }

    float uvOffsetX = 0.5f - 0.5f * uvScaleX;
    float uvOffsetY = 0.5f - 0.5f * uvScaleY;
    if (flipVertical) {
        // Flip Y so OpenGL bottom-up glReadPixels returns standard top-down image rows
        uvScaleY = -uvScaleY;
        uvOffsetY = 1.0f;
    }

    const ShaderProgram* activeProg = &progBilinear_;
    if (!flipVertical) {
        if (settings.upscaler == UpscalerMode::Lanczos3 && progLanczos_.program != 0) {
            activeProg = &progLanczos_;
        } else if (settings.upscaler == UpscalerMode::FidelityFXCAS && progCas_.program != 0) {
            activeProg = &progCas_;
        }
    }

    if (activeProg->program == 0) {
        return;
    }

    glDisable(GL_DEPTH_TEST);
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_BLEND);
    glViewport(0, 0, static_cast<GLsizei>(targetW), static_cast<GLsizei>(targetH));

    g_gl.UseProgram(activeProg->program);
    if (activeProg->locUvScaleOffset >= 0) {
        g_gl.Uniform4f(activeProg->locUvScaleOffset, uvScaleX, uvScaleY, uvOffsetX, uvOffsetY);
    }
    if (activeProg->locTexSizeAndCas >= 0) {
        g_gl.Uniform4f(activeProg->locTexSizeAndCas,
                       static_cast<float>(videoW_),
                       static_cast<float>(videoH_),
                       std::clamp(settings.casSharpness, 0.0f, 1.0f),
                       0.0f);
    }
    if (activeProg->locColorAndAmbient >= 0) {
        g_gl.Uniform4f(activeProg->locColorAndAmbient,
                       flipVertical ? 0.0f : std::clamp(settings.vibrance, 0.0f, 0.50f),
                       flipVertical ? 0.0f : std::clamp(settings.contrastBoost, 0.0f, 0.25f),
                       (!flipVertical && settings.theaterAmbientGlow) ? 1.0f : 0.0f,
                       0.0f);
    }
    if (activeProg->locIsNv12 >= 0) {
        g_gl.Uniform1i(activeProg->locIsNv12, texIsNv12_ ? 1 : 0);
    }

    bindVideoTextures();
    g_gl.BindVertexArray(vao_);
    glDrawArrays(GL_TRIANGLES, 0, 3);

    g_gl.BindVertexArray(0);
    g_gl.ActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, 0);
    g_gl.UseProgram(0);
}

void GlRenderer::renderFrame(const VideoSettings& settings,
                             const std::function<void()>& overlayCallback,
                             StreamStats& inOutStats) {
    if (!window_ || !glContext_) {
        return;
    }

    const auto startTp = std::chrono::steady_clock::now();

    const int desiredSwap = settings.vsync ? 1 : 0;
    if (desiredSwap != lastSwapInterval_) {
        if (SDL_GL_SetSwapInterval(desiredSwap) == 0) {
            lastSwapInterval_ = desiredSwap;
        }
    }

    uploadPendingFrame();

    g_gl.BindFramebuffer(GL_FRAMEBUFFER, 0);
    glViewport(0, 0, static_cast<GLsizei>(backbufferW_), static_cast<GLsizei>(backbufferH_));
    glClearColor(0.043f, 0.055f, 0.071f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);

    if (hasUploadedFrame_) {
        drawVideoQuad(backbufferW_, backbufferH_, settings, false);
    }

    if (overlayCallback) {
        overlayCallback();
    }

    SDL_GL_SwapWindow(window_);

    const auto endTp = std::chrono::steady_clock::now();
    inOutStats.renderTimeMs = std::chrono::duration<double, std::milli>(endTp - startTp).count();
}

bool GlRenderer::captureCurrentFrameRGBA(std::vector<uint8_t>& outRgba, uint32_t& outW, uint32_t& outH) {
    outRgba.clear();
    outW = 0;
    outH = 0;

    if (!window_ || !glContext_ || !hasUploadedFrame_ || videoW_ == 0 || videoH_ == 0) {
        return false;
    }

    if (captureFbo_ == 0) {
        g_gl.GenFramebuffers(1, &captureFbo_);
    }
    if (captureTex_ == 0) {
        glGenTextures(1, &captureTex_);
    }

    if (captureW_ != videoW_ || captureH_ != videoH_) {
        glBindTexture(GL_TEXTURE_2D, captureTex_);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, static_cast<GLsizei>(videoW_), static_cast<GLsizei>(videoH_),
                     0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
        glBindTexture(GL_TEXTURE_2D, 0);

        g_gl.BindFramebuffer(GL_FRAMEBUFFER, captureFbo_);
        g_gl.FramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, captureTex_, 0);
        if (g_gl.CheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
            LOG_ERROR("GlRenderer", "Offscreen screenshot FBO incomplete.");
            g_gl.BindFramebuffer(GL_FRAMEBUFFER, 0);
            return false;
        }
        captureW_ = videoW_;
        captureH_ = videoH_;
    } else {
        g_gl.BindFramebuffer(GL_FRAMEBUFFER, captureFbo_);
    }

    VideoSettings neutral{};
    neutral.upscaler = UpscalerMode::Bilinear;
    neutral.aspectMode = AspectRatioMode::StretchFill;
    drawVideoQuad(captureW_, captureH_, neutral, true);

    outRgba.resize(static_cast<size_t>(captureW_) * captureH_ * 4u);
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    glReadPixels(0, 0, static_cast<GLsizei>(captureW_), static_cast<GLsizei>(captureH_),
                 GL_RGBA, GL_UNSIGNED_BYTE, outRgba.data());

    g_gl.BindFramebuffer(GL_FRAMEBUFFER, 0);
    glViewport(0, 0, static_cast<GLsizei>(backbufferW_), static_cast<GLsizei>(backbufferH_));

    outW = captureW_;
    outH = captureH_;
    return true;
}

bool GlRenderer::saveRgbaPng(const std::string& path, const uint8_t* rgba, uint32_t width, uint32_t height) {
    if (path.empty() || !rgba || width == 0 || height == 0) {
        return false;
    }

    std::error_code ec;
    const std::filesystem::path fsPath(path);
    if (fsPath.has_parent_path()) {
        std::filesystem::create_directories(fsPath.parent_path(), ec);
    }

    // Build uncompressed PNG scanlines (filter byte 0x00 + RGBA pixels per row)
    const size_t rowBytes = static_cast<size_t>(width) * 4u;
    std::vector<uint8_t> raw((rowBytes + 1u) * height);
    for (uint32_t y = 0; y < height; ++y) {
        uint8_t* dstRow = raw.data() + static_cast<size_t>(y) * (rowBytes + 1u);
        dstRow[0] = 0u; // PNG filter type 0 (None)
        std::memcpy(dstRow + 1u, rgba + static_cast<size_t>(y) * rowBytes, rowBytes);
    }

    uLongf compSize = compressBound(static_cast<uLong>(raw.size()));
    std::vector<uint8_t> compressed(compSize);
    if (compress2(compressed.data(), &compSize, raw.data(), static_cast<uLong>(raw.size()), Z_BEST_SPEED) != Z_OK) {
        LOG_ERROR("GlRenderer", "zlib compress2 failed while encoding PNG screenshot.");
        return false;
    }
    compressed.resize(compSize);

    std::vector<uint8_t> png;
    png.reserve(64u + compressed.size());

    static constexpr uint8_t kPngSig[8] = {0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A};
    png.insert(png.end(), kPngSig, kPngSig + 8);

    std::vector<uint8_t> ihdr;
    ihdr.reserve(13);
    writeBe32(ihdr, width);
    writeBe32(ihdr, height);
    ihdr.push_back(8u); // Bit depth
    ihdr.push_back(6u); // Color type 6 = RGBA
    ihdr.push_back(0u); // Compression = deflate
    ihdr.push_back(0u); // Filter = adaptive
    ihdr.push_back(0u); // Interlace = none
    appendPngChunk(png, "IHDR", ihdr.data(), static_cast<uint32_t>(ihdr.size()));
    appendPngChunk(png, "IDAT", compressed.data(), static_cast<uint32_t>(compressed.size()));
    appendPngChunk(png, "IEND", nullptr, 0u);

    std::ofstream ofs(fsPath, std::ios::binary | std::ios::trunc);
    if (!ofs.is_open()) {
        LOG_ERROR("GlRenderer", "Failed to open screenshot file for writing: " + path);
        return false;
    }
    ofs.write(reinterpret_cast<const char*>(png.data()), static_cast<std::streamsize>(png.size()));
    return ofs.good();
}

bool GlRenderer::saveScreenshotPng(const std::string& path) {
    std::vector<uint8_t> rgba;
    uint32_t w = 0;
    uint32_t h = 0;
    if (!captureCurrentFrameRGBA(rgba, w, h) || rgba.empty()) {
        return false;
    }
    return saveRgbaPng(path, rgba.data(), w, h);
}

void GlRenderer::displaySize(uint32_t& outW, uint32_t& outH) const {
    outW = backbufferW_;
    outH = backbufferH_;
    if (!window_) {
        return;
    }
    const int displayIdx = SDL_GetWindowDisplayIndex(window_);
    if (displayIdx >= 0) {
        SDL_DisplayMode mode{};
        if (SDL_GetCurrentDisplayMode(displayIdx, &mode) == 0 && mode.w > 0 && mode.h > 0) {
            outW = static_cast<uint32_t>(mode.w);
            outH = static_cast<uint32_t>(mode.h);
        }
    }
}

uint32_t GlRenderer::displayWidth() const {
    uint32_t w = backbufferW_;
    uint32_t h = backbufferH_;
    displaySize(w, h);
    return w;
}

uint32_t GlRenderer::displayHeight() const {
    uint32_t w = backbufferW_;
    uint32_t h = backbufferH_;
    displaySize(w, h);
    return h;
}

uint32_t GlRenderer::displayRefreshHz() const {
    if (!window_) {
        return 60u;
    }
    const int displayIdx = SDL_GetWindowDisplayIndex(window_);
    if (displayIdx >= 0) {
        SDL_DisplayMode mode{};
        if (SDL_GetCurrentDisplayMode(displayIdx, &mode) == 0 && mode.refresh_rate > 0) {
            return static_cast<uint32_t>(mode.refresh_rate);
        }
    }
    return 60u;
}

} // namespace xcited
