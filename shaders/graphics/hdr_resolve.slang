// HDR resolve: linear scene colour -> tonemapped swapchain pixel.
// Adapted from Claude's hdr/tonemap.slang to the project's TextureEffect
// descriptor layout (0 = input image, 1 = sampler, 2 = second image,
// 3 = sampler). The second image is the bloom source; it is currently bound
// to the scene image (bloom strength 0) until the bloom chain lands.
//
// The swapchain is an *_SRGB format, so the hardware applies the sRGB
// transfer function on write: this shader outputs LINEAR values and must not
// apply gamma itself. The only exception is the dither, done in an
// approximate gamma space on purpose (one 8-bit code step near black is much
// larger in gamma space than in linear light).
//
// Push: 32 bytes.

struct PushConstants
{
    float exposure;       // linear multiplier before tonemapping (1.0 neutral)
    float bloomStrength;  // 0 disables the bloom contribution
    float vignette;       // 0..~0.5 corner darkening
    uint  mode;           // 0 = ACES (Narkowicz), 1 = Khronos PBR Neutral
    uint  frame;          // animates the dither pattern
    float aaStrength;     // FXAA blend: 0 disables, 1 = full
    float gradeStrength;  // colour-grade blend: 0 disables, 1 = full
    float streakStrength; // anamorphic bloom streak: 0 disables
};
[[vk::push_constant]] PushConstants pc;

[[vk::binding(0, 0)]] Texture2D<float4> sceneTex;
[[vk::binding(1, 0)]] SamplerState sceneSampler;
[[vk::binding(2, 0)]] Texture2D<float4> bloomTex;
[[vk::binding(3, 0)]] SamplerState bloomSampler;

struct VSOutput { float4 position : SV_Position; float2 uv : TEXCOORD0; };

[shader("vertex")]
VSOutput vertexMain(uint vertexIndex : SV_VertexID)
{
    float2 positions[3] = { float2(-1.0, -1.0), float2(3.0, -1.0), float2(-1.0, 3.0) };
    VSOutput out;
    float2 p = positions[vertexIndex];
    out.position = float4(p, 0.0, 1.0);
    // Both scene and resolve passes use Vulkan's flipped-Y viewport (height
    // < 0), so the offscreen image is stored top-down in framebuffer rows.
    // Sampling with the usual p*0.5+0.5 would flip it vertically: the ship
    // appeared upside down and the sky mirrored. Flip V to compensate.
    out.uv = float2(p.x * 0.5 + 0.5, 0.5 - p.y * 0.5);
    return out;
}

float3 tonemapACES(float3 x)
{
    const float a = 2.51, b = 0.03, c = 2.43, d = 0.59, e = 0.14;
    return saturate((x * (a * x + b)) / (x * (c * x + d) + e));
}

float3 tonemapPBRNeutral(float3 color)
{
    // Khronos PBR Neutral: leaves colours below ~0.8 untouched, preserving
    // the stylized palette; only highlights compress toward white.
    const float startCompression = 0.8 - 0.04;
    const float desaturation = 0.15;

    float x = min(color.r, min(color.g, color.b));
    float offset = x < 0.08 ? x - 6.25f * x * x : 0.04f;
    color -= offset;

    float peak = max(color.r, max(color.g, color.b));
    if (peak < startCompression) return color;

    const float d = 1.0f - startCompression;
    float newPeak = 1.0f - d * d / (peak + d - startCompression);
    color *= newPeak / peak;

    float g = 1.0f - 1.0f / (desaturation * (peak - newPeak) + 1.0f);
    return lerp(color, newPeak * float3(1.0f, 1.0f, 1.0f), g);
}

// Interleaved gradient noise (Jimenez 2014): cheap, temporally stable.
float ign(float2 pixel, uint frame)
{
    pixel += 5.588238f * float(frame & 63u);
    return frac(52.9829189f * frac(dot(pixel, float2(0.06711056f, 0.00583715f))));
}

float lumaOf(float3 c)
{
    return dot(c, float3(0.299f, 0.587f, 0.114f));
}

// One resolved sample: scene + bloom, exposure, vignette and tonemapping.
// FXAA needs to compare final (perceptual) colours, so every tap runs this.
float3 shade(float2 uv)
{
    float3 hdr = sceneTex.SampleLevel(sceneSampler, uv, 0).rgb;
    // Bloom passes use the same flipped-viewport V convention as scene/resolve,
    // so bloom is already orientation-matched to the scene.
    float3 bloom = bloomTex.SampleLevel(bloomSampler, uv, 0).rgb;
    float3 color = (hdr + bloom * pc.bloomStrength) * pc.exposure;

    float2 centered = uv * 2.0 - 1.0;
    float vig = 1.0 - pc.vignette * dot(centered, centered) * 0.5;
    color *= saturate(vig);

    return (pc.mode == 0u) ? tonemapACES(color) : tonemapPBRNeutral(color);
}

// FXAA (Lottes, console variant): detect edges on luma, then blend along the
// locally dominant edge direction. Runs before the UI, so HUD text and panels
// stay crisp while geometry silhouette steps are smoothed.
float3 fxaa(float2 uv, float2 texel, float3 center)
{
    float3 nw = shade(uv + float2(-1.0f, -1.0f) * texel);
    float3 ne = shade(uv + float2( 1.0f, -1.0f) * texel);
    float3 sw = shade(uv + float2(-1.0f,  1.0f) * texel);
    float3 se = shade(uv + float2( 1.0f,  1.0f) * texel);
    float3 n  = shade(uv + float2( 0.0f, -1.0f) * texel);
    float3 s  = shade(uv + float2( 0.0f,  1.0f) * texel);
    float3 w  = shade(uv + float2(-1.0f,  0.0f) * texel);
    float3 e  = shade(uv + float2( 1.0f,  0.0f) * texel);

    float lM  = lumaOf(center);
    float lN  = lumaOf(n),  lS  = lumaOf(s),  lW  = lumaOf(w),  lE  = lumaOf(e);
    float lNW = lumaOf(nw), lNE = lumaOf(ne), lSW = lumaOf(sw), lSE = lumaOf(se);

    float lMin = min(lM, min(min(lNW, lNE), min(lSW, lSE)));
    float lMax = max(lM, max(max(lNW, lNE), max(lSW, lSE)));
    if (lMax - lMin < max(0.0312f, lMax * 0.125f))
        return center; // flat area: no blending

    float2 dir;
    dir.x = -((lNW + lNE) - (lSW + lSE));
    dir.y =  ((lNW + lSW) - (lNE + lSE));
    float dirReduce = max((lNW + lNE + lSW + lSE) * (0.25f / 8.0f), 1.0f / 128.0f);
    float rcpDirMin = 1.0f / (min(abs(dir.x), abs(dir.y)) + dirReduce);
    dir = clamp(dir * rcpDirMin, float2(-8.0f, -8.0f), float2(8.0f, 8.0f)) * texel;

    float3 a = 0.5f * (shade(uv + dir * (1.0f / 3.0f - 0.5f)) +
                      shade(uv + dir * (2.0f / 3.0f - 0.5f)));
    float3 b = a * 0.5f + 0.25f * (shade(uv + dir * -0.5f) + shade(uv + dir * 0.5f));
    float lB = lumaOf(b);
    return (lB < lMin || lB > lMax) ? a : b;
}

// Horizontal anamorphic smear of the bloom buffer: a cheap 9-tap triangle
// kernel. Bright engines, bolts and the sun get the classic sci-fi streak.
float3 streakColor(float2 uv, float2 texel)
{
    float3 acc = float3(0.0f, 0.0f, 0.0f);
    float weightSum = 0.0f;
    [unroll]
    for (int i = -4; i <= 4; ++i)
    {
        const float w = 1.0f - abs(float(i)) / 5.0f;
        acc += bloomTex.SampleLevel(bloomSampler,
                                   uv + float2(float(i) * 24.0f * texel.x, 0.0f), 0).rgb * w;
        weightSum += w;
    }
    // Cool tint so the smear reads as lens dispersion, not fog.
    return (acc / max(weightSum, 1e-4f)) * float3(0.55f, 0.75f, 1.0f);
}

// Display-space grade applied after tonemapping: a mild S-curve, a
// saturation lift and a cool-shadow / warm-highlight split tone. Tuned to
// the concept-art palette; kept gentle so the toon bands stay flat.
float3 gradeColor(float3 color)
{
    float3 x = saturate(color);
    color = lerp(color, x * x * (3.0f - 2.0f * x), 0.15f);

    float luma = lumaOf(color);
    color = lerp(float3(luma, luma, luma), color, 1.12f);

    float t = saturate(luma);
    color *= lerp(float3(0.93f, 0.97f, 1.07f), float3(1.05f, 1.01f, 0.95f), t);
    return saturate(color);
}

[shader("fragment")]
float4 fragmentMain(VSOutput input) : SV_Target
{
    // One texel in UV space, straight from the fullscreen-triangle derivatives.
    float2 texel = abs(ddx(input.uv)) + abs(ddy(input.uv));

    float3 color = shade(input.uv);
    if (pc.aaStrength > 0.0f)
        color = lerp(color, fxaa(input.uv, texel, color), saturate(pc.aaStrength));

    // Screen blend keeps the streak glowing without clipping to flat white.
    if (pc.streakStrength > 0.0f)
    {
        float3 streak = saturate(streakColor(input.uv, texel) * pc.streakStrength);
        color = 1.0f - (1.0f - color) * (1.0f - streak);
    }

    // Grade last and after AA: it is low frequency and must not bias the
    // edge detector.
    if (pc.gradeStrength > 0.0f)
        color = lerp(color, gradeColor(color), saturate(pc.gradeStrength));

    float3 g = pow(max(color, 0.0), 1.0 / 2.2);
    g += (ign(input.position.xy, pc.frame) - 0.5) / 255.0;
    color = pow(max(g, 0.0), 2.2);
    return float4(color, 1.0);
}
