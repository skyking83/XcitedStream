#pragma once

namespace xcited {

// Fullscreen triangle vertex shader using SV_VertexID (no vertex buffer needed).
// Constant buffer layout (48 bytes, 16-byte aligned):
//   uvScaleOffset   : xy = UV scale, zw = UV offset (for aspect ratio & zoom modes)
//   texSizeAndCas   : xy = source texture width/height, z = CAS sharpness (0..1), w = reserved
//   colorAndAmbient : x = vibrance (0..0.5), y = contrastBoost (0..0.25), z = ambientGlow (0|1), w = reserved
inline constexpr const char* kQuadVertexShaderHlsl = R"HLSL(
cbuffer PostParams : register(b0) {
    float4 uvScaleOffset;
    float4 texSizeAndCas;
    float4 colorAndAmbient;
};

struct VSOut {
    float4 pos : SV_Position;
    float2 uv  : TEXCOORD0;
};

VSOut main(uint vertexId : SV_VertexID) {
    VSOut o;
    float2 screenUv = float2((vertexId << 1) & 2, vertexId & 2);
    o.pos = float4(screenUv.x * 2.0f - 1.0f, 1.0f - screenUv.y * 2.0f, 0.0f, 1.0f);
    o.uv  = screenUv * uvScaleOffset.xy + uvScaleOffset.zw;
    return o;
}
)HLSL";

// Fast hardware bilinear sampler pixel shader (also used after NVIDIA RTX VSR upscale).
inline constexpr const char* kBilinearPixelShaderHlsl = R"HLSL(
Texture2D srcTex : register(t0);
SamplerState linearSampler : register(s0);

cbuffer PostParams : register(b0) {
    float4 uvScaleOffset;
    float4 texSizeAndCas;
    float4 colorAndAmbient;
};

struct PSIn {
    float4 pos : SV_Position;
    float2 uv  : TEXCOORD0;
};

float3 applyCinemaGrade(float3 rgb) {
    float vibrance = colorAndAmbient.x;
    float contrast = colorAndAmbient.y;
    if (contrast > 1e-4f) {
        float3 scurve = rgb * rgb * (3.0f - 2.0f * rgb);
        rgb = lerp(rgb, scurve, clamp(contrast * 2.2f, 0.0f, 0.65f));
    }
    if (vibrance > 1e-4f) {
        float luma = dot(rgb, float3(0.2126f, 0.7152f, 0.0722f));
        float maxC = max(rgb.r, max(rgb.g, rgb.b));
        float minC = min(rgb.r, min(rgb.g, rgb.b));
        float sat = maxC - minC;
        float boost = vibrance * (1.0f - sat);
        rgb = lerp(float3(luma, luma, luma), rgb, 1.0f + boost);
    }
    return saturate(rgb);
}

float4 sampleBorderColor(float2 uv) {
    if (colorAndAmbient.z < 0.5f) {
        return float4(0.0f, 0.0f, 0.0f, 1.0f);
    }
    float2 clamped = clamp(uv, float2(0.02f, 0.02f), float2(0.98f, 0.98f));
    float dist = length(uv - clamped);
    float2 spread = float2(0.045f, 0.045f);
    float3 c0 = srcTex.SampleLevel(linearSampler, clamp(clamped + float2(-spread.x, -spread.y), 0.01f, 0.99f), 0.0f).rgb;
    float3 c1 = srcTex.SampleLevel(linearSampler, clamp(clamped + float2( spread.x, -spread.y), 0.01f, 0.99f), 0.0f).rgb;
    float3 c2 = srcTex.SampleLevel(linearSampler, clamp(clamped + float2(-spread.x,  spread.y), 0.01f, 0.99f), 0.0f).rgb;
    float3 c3 = srcTex.SampleLevel(linearSampler, clamp(clamped + float2( spread.x,  spread.y), 0.01f, 0.99f), 0.0f).rgb;
    float3 avg = (c0 + c1 + c2 + c3) * 0.25f;
    float falloff = exp(-dist * 5.5f) * 0.34f;
    return float4(applyCinemaGrade(avg) * falloff, 1.0f);
}

float4 main(PSIn input) : SV_Target {
    if (input.uv.x < 0.0f || input.uv.x > 1.0f || input.uv.y < 0.0f || input.uv.y > 1.0f) {
        return sampleBorderColor(input.uv);
    }
    float3 color = srcTex.SampleLevel(linearSampler, input.uv, 0.0f).rgb;
    return float4(applyCinemaGrade(color), 1.0f);
}
)HLSL";

// High-quality 6x6 Lanczos3 GPU upscaler with subtle anti-ringing clamp for crisp text & HUDs
// (ideal for 1080p/1440p -> 3440x1440 ultrawide scaling).
inline constexpr const char* kLanczosPixelShaderHlsl = R"HLSL(
Texture2D srcTex : register(t0);
SamplerState linearSampler : register(s0);

cbuffer PostParams : register(b0) {
    float4 uvScaleOffset;
    float4 texSizeAndCas;
    float4 colorAndAmbient;
};

struct PSIn {
    float4 pos : SV_Position;
    float2 uv  : TEXCOORD0;
};

static const float kPi = 3.14159265359f;

float3 applyCinemaGrade(float3 rgb) {
    float vibrance = colorAndAmbient.x;
    float contrast = colorAndAmbient.y;
    if (contrast > 1e-4f) {
        float3 scurve = rgb * rgb * (3.0f - 2.0f * rgb);
        rgb = lerp(rgb, scurve, clamp(contrast * 2.2f, 0.0f, 0.65f));
    }
    if (vibrance > 1e-4f) {
        float luma = dot(rgb, float3(0.2126f, 0.7152f, 0.0722f));
        float maxC = max(rgb.r, max(rgb.g, rgb.b));
        float minC = min(rgb.r, min(rgb.g, rgb.b));
        float sat = maxC - minC;
        float boost = vibrance * (1.0f - sat);
        rgb = lerp(float3(luma, luma, luma), rgb, 1.0f + boost);
    }
    return saturate(rgb);
}

float4 sampleBorderColor(float2 uv) {
    if (colorAndAmbient.z < 0.5f) {
        return float4(0.0f, 0.0f, 0.0f, 1.0f);
    }
    float2 clamped = clamp(uv, float2(0.02f, 0.02f), float2(0.98f, 0.98f));
    float dist = length(uv - clamped);
    float2 spread = float2(0.045f, 0.045f);
    float3 c0 = srcTex.SampleLevel(linearSampler, clamp(clamped + float2(-spread.x, -spread.y), 0.01f, 0.99f), 0.0f).rgb;
    float3 c1 = srcTex.SampleLevel(linearSampler, clamp(clamped + float2( spread.x, -spread.y), 0.01f, 0.99f), 0.0f).rgb;
    float3 c2 = srcTex.SampleLevel(linearSampler, clamp(clamped + float2(-spread.x,  spread.y), 0.01f, 0.99f), 0.0f).rgb;
    float3 c3 = srcTex.SampleLevel(linearSampler, clamp(clamped + float2( spread.x,  spread.y), 0.01f, 0.99f), 0.0f).rgb;
    float3 avg = (c0 + c1 + c2 + c3) * 0.25f;
    float falloff = exp(-dist * 5.5f) * 0.34f;
    return float4(applyCinemaGrade(avg) * falloff, 1.0f);
}

float lanczos3Weight(float x) {
    float ax = abs(x);
    if (ax < 1e-5f) {
        return 1.0f;
    }
    if (ax >= 3.0f) {
        return 0.0f;
    }
    float pix = kPi * ax;
    return (sin(pix) / pix) * (sin(pix / 3.0f) / (pix / 3.0f));
}

float4 main(PSIn input) : SV_Target {
    if (input.uv.x < 0.0f || input.uv.x > 1.0f || input.uv.y < 0.0f || input.uv.y > 1.0f) {
        return sampleBorderColor(input.uv);
    }

    float2 texSize = max(texSizeAndCas.xy, float2(1.0f, 1.0f));
    float2 invTexSize = 1.0f / texSize;
    float2 halfTexel = 0.5f * invTexSize;

    float2 texPos = input.uv * texSize - 0.5f;
    float2 basePos = floor(texPos);
    float2 fracPos = texPos - basePos;

    float wx[6];
    float wy[6];
    [unroll]
    for (int i = 0; i < 6; ++i) {
        float offset = float(i - 2);
        wx[i] = lanczos3Weight(offset - fracPos.x);
        wy[i] = lanczos3Weight(offset - fracPos.y);
    }

    float3 accum = float3(0.0f, 0.0f, 0.0f);
    float weightSum = 0.0f;
    float3 minNeighbor = float3(1.0f, 1.0f, 1.0f);
    float3 maxNeighbor = float3(0.0f, 0.0f, 0.0f);

    [unroll]
    for (int y = 0; y < 6; ++y) {
        float wyCur = wy[y];
        float vCoord = clamp((basePos.y + float(y - 2) + 0.5f) * invTexSize.y, halfTexel.y, 1.0f - halfTexel.y);
        [unroll]
        for (int x = 0; x < 6; ++x) {
            float uCoord = clamp((basePos.x + float(x - 2) + 0.5f) * invTexSize.x, halfTexel.x, 1.0f - halfTexel.x);
            float3 sampleRgb = srcTex.SampleLevel(linearSampler, float2(uCoord, vCoord), 0.0f).rgb;
            float w = wx[x] * wyCur;
            accum += sampleRgb * w;
            weightSum += w;

            // Track central 2x2 neighborhood bounds for anti-ringing
            if ((x == 2 || x == 3) && (y == 2 || y == 3)) {
                minNeighbor = min(minNeighbor, sampleRgb);
                maxNeighbor = max(maxNeighbor, sampleRgb);
            }
        }
    }

    float3 result = accum / max(weightSum, 1e-5f);
    float3 clamped = clamp(result, minNeighbor, maxNeighbor);
    // Blend 70% toward local extrema to suppress ringing halos while retaining Lanczos sharpness
    result = saturate(lerp(result, clamped, 0.70f));
    return float4(applyCinemaGrade(result), 1.0f);
}
)HLSL";

// AMD FidelityFX CAS (Contrast Adaptive Sharpening) pixel shader.
// Uses texSizeAndCas.z as casSharpness in [0.0, 1.0].
inline constexpr const char* kCasPixelShaderHlsl = R"HLSL(
Texture2D srcTex : register(t0);
SamplerState linearSampler : register(s0);

cbuffer PostParams : register(b0) {
    float4 uvScaleOffset;
    float4 texSizeAndCas;
    float4 colorAndAmbient;
};

struct PSIn {
    float4 pos : SV_Position;
    float2 uv  : TEXCOORD0;
};

float3 applyCinemaGrade(float3 rgb) {
    float vibrance = colorAndAmbient.x;
    float contrast = colorAndAmbient.y;
    if (contrast > 1e-4f) {
        float3 scurve = rgb * rgb * (3.0f - 2.0f * rgb);
        rgb = lerp(rgb, scurve, clamp(contrast * 2.2f, 0.0f, 0.65f));
    }
    if (vibrance > 1e-4f) {
        float luma = dot(rgb, float3(0.2126f, 0.7152f, 0.0722f));
        float maxC = max(rgb.r, max(rgb.g, rgb.b));
        float minC = min(rgb.r, min(rgb.g, rgb.b));
        float sat = maxC - minC;
        float boost = vibrance * (1.0f - sat);
        rgb = lerp(float3(luma, luma, luma), rgb, 1.0f + boost);
    }
    return saturate(rgb);
}

float4 sampleBorderColor(float2 uv) {
    if (colorAndAmbient.z < 0.5f) {
        return float4(0.0f, 0.0f, 0.0f, 1.0f);
    }
    float2 clamped = clamp(uv, float2(0.02f, 0.02f), float2(0.98f, 0.98f));
    float dist = length(uv - clamped);
    float2 spread = float2(0.045f, 0.045f);
    float3 c0 = srcTex.SampleLevel(linearSampler, clamp(clamped + float2(-spread.x, -spread.y), 0.01f, 0.99f), 0.0f).rgb;
    float3 c1 = srcTex.SampleLevel(linearSampler, clamp(clamped + float2( spread.x, -spread.y), 0.01f, 0.99f), 0.0f).rgb;
    float3 c2 = srcTex.SampleLevel(linearSampler, clamp(clamped + float2(-spread.x,  spread.y), 0.01f, 0.99f), 0.0f).rgb;
    float3 c3 = srcTex.SampleLevel(linearSampler, clamp(clamped + float2( spread.x,  spread.y), 0.01f, 0.99f), 0.0f).rgb;
    float3 avg = (c0 + c1 + c2 + c3) * 0.25f;
    float falloff = exp(-dist * 5.5f) * 0.34f;
    return float4(applyCinemaGrade(avg) * falloff, 1.0f);
}

float3 sampleClamped(float2 uv, float2 halfTexel) {
    return srcTex.SampleLevel(linearSampler, clamp(uv, halfTexel, 1.0f - halfTexel), 0.0f).rgb;
}

float4 main(PSIn input) : SV_Target {
    if (input.uv.x < 0.0f || input.uv.x > 1.0f || input.uv.y < 0.0f || input.uv.y > 1.0f) {
        return sampleBorderColor(input.uv);
    }

    float2 texSize = max(texSizeAndCas.xy, float2(1.0f, 1.0f));
    float2 invTexSize = 1.0f / texSize;
    float2 halfTexel = 0.5f * invTexSize;
    float sharpness = saturate(texSizeAndCas.z);

    // 3x3 neighborhood layout:
    //   a b c
    //   d e f
    //   g h i
    float3 e = sampleClamped(input.uv, halfTexel);
    if (sharpness <= 1e-4f) {
        return float4(applyCinemaGrade(e), 1.0f);
    }

    float3 a = sampleClamped(input.uv + float2(-invTexSize.x, -invTexSize.y), halfTexel);
    float3 b = sampleClamped(input.uv + float2( 0.0f,         -invTexSize.y), halfTexel);
    float3 c = sampleClamped(input.uv + float2( invTexSize.x, -invTexSize.y), halfTexel);
    float3 d = sampleClamped(input.uv + float2(-invTexSize.x,  0.0f),         halfTexel);
    float3 f = sampleClamped(input.uv + float2( invTexSize.x,  0.0f),         halfTexel);
    float3 g = sampleClamped(input.uv + float2(-invTexSize.x,  invTexSize.y), halfTexel);
    float3 h = sampleClamped(input.uv + float2( 0.0f,          invTexSize.y), halfTexel);
    float3 i = sampleClamped(input.uv + float2( invTexSize.x,  invTexSize.y), halfTexel);

    // Soft min and max (cross + full 3x3 ring as in AMD FidelityFX CAS)
    float3 mnRGB  = min(min(min(d, e), min(f, b)), h);
    float3 mnRGB2 = min(min(min(mnRGB, a), min(g, c)), i);
    mnRGB += mnRGB2;

    float3 mxRGB  = max(max(max(d, e), max(f, b)), h);
    float3 mxRGB2 = max(max(max(mxRGB, a), max(g, c)), i);
    mxRGB += mxRGB2;

    // Smooth minimum distance to signal limit divided by smooth max
    float3 rcpMRGB = 1.0f / max(mxRGB, 1e-5f);
    float3 ampRGB = saturate(min(mnRGB, 2.0f - mxRGB) * rcpMRGB);
    ampRGB = sqrt(ampRGB);

    // Contrast-adaptive filter kernel weight (0 at sharpness=0, -1/5 at sharpness=1)
    float peak = -sharpness / lerp(8.0f, 5.0f, sharpness);
    float3 wRGB = ampRGB * peak;

    float3 rcpWeightRGB = 1.0f / (1.0f + 4.0f * wRGB);
    float3 outColor = saturate(((b + d + f + h) * wRGB + e) * rcpWeightRGB);
    return float4(applyCinemaGrade(outColor), 1.0f);
}
)HLSL";

} // namespace xcited
