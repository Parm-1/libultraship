#pragma once

namespace Fast::MetalCrt {
inline constexpr char VertexShader[] = R"METAL(
#include <metal_stdlib>
using namespace metal;
struct Output { float4 position [[position]]; float2 uv; };
vertex Output crtVertex(uint index [[vertex_id]]) {
    float2 uv = float2(float(index & 1u), float(index >> 1u));
    return {float4(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0, 0.0, 1.0), uv};
}
)METAL";

inline constexpr char ClassicShader[] = R"METAL(
fragment float4 crtFragment(Output in [[stage_in]],
                            texture2d<float> image [[texture(0)]],
                            constant float4& params [[buffer(0)]]) {
    constexpr sampler sampleImage(coord::normalized, address::clamp_to_edge, filter::linear);
    float2 p = in.uv * 2.0 - 1.0;
    float2 curved = p * (1.0 + params.x * p.yx * p.yx);
    float mask = 1.0 - smoothstep(0.994, 1.0, max(abs(curved.x), abs(curved.y)));
    float2 uv = curved * 0.5 + 0.5;
    float phase = uv.y * params.z * 6.2831853;
    float scanline = 1.0 - params.y * (0.5 + 0.5 * cos(phase));
    return float4(image.sample(sampleImage, uv).rgb * (mask * scanline), 1.0);
}
)METAL";

inline constexpr char EnhancedShader[] = R"METAL(
constexpr sampler linearClamp(coord::normalized, address::clamp_to_edge, filter::linear);
constant float3 lumaWeights = float3(0.2126, 0.7152, 0.0722);

// The game target is BGRA8Unorm. Approximate linear light for scattering.
// RGB carries only bright phosphors. Alpha carries all light passing through glass.
float4 emission(float3 rgb) {
    float3 light = rgb * rgb;
    float peak = max(light.r, max(light.g, light.b));
    return float4(light * smoothstep(0.25, 0.80, peak), dot(light, lumaWeights));
}

kernel void crtExtract(texture2d<float> image [[texture(0)]],
                       texture2d<float, access::write> signal [[texture(1)]],
                       uint2 pixel [[thread_position_in_grid]]) {
    uint2 size(signal.get_width(), signal.get_height());
    if (any(pixel >= size)) return;
    float2 uv = (float2(pixel) + 0.5) / float2(size);
    float2 d = 0.25 / float2(size);
    float4 light = emission(image.sample(linearClamp, uv + d, level(0.0)).rgb)
                 + emission(image.sample(linearClamp, uv - d, level(0.0)).rgb)
                 + emission(image.sample(linearClamp, uv + float2(d.x, -d.y), level(0.0)).rgb)
                 + emission(image.sample(linearClamp, uv + float2(-d.x, d.y), level(0.0)).rgb);
    signal.write(light * 0.25, pixel);
}

// Two normalized separable kernels share their bilinear reads. The glass scatter
// reaches much farther than the local bloom, including in the corners of the image.
kernel void crtBlur(texture2d<float> source [[texture(0)]],
                    texture2d<float, access::write> dest [[texture(1)]],
                    constant float2& axis [[buffer(0)]], uint2 pixel [[thread_position_in_grid]]) {
    uint2 size(dest.get_width(), dest.get_height());
    if (any(pixel >= size)) return;
    float2 uv = (float2(pixel) + 0.5) / float2(size);
    float4 sum = source.sample(linearClamp, uv, level(0.0)) * float4(0.356, 0.356, 0.356, 0.124);
    constexpr float offsets[] = { 1.25, 3.4, 5.37, 7.33 };
    constexpr float local[] = { 0.312, 0.010, 0.0, 0.0 };
    constexpr float glass[] = { 0.221, 0.139, 0.060, 0.018 };
    for (int i = 0; i < 4; ++i) {
        float2 d = axis * offsets[i];
        float4 pair = source.sample(linearClamp, uv - d, level(0.0))
                    + source.sample(linearClamp, uv + d, level(0.0));
        sum += pair * float4(local[i], local[i], local[i], glass[i]);
    }
    dest.write(sum, pixel);
}

struct CrtParams {
    float curvature, beam, lines, inverseWidth;
    float bloom, halation, mask, deconvergence, color;
};

fragment float4 crtEnhanced(Output in [[stage_in]],
                            texture2d<float> image [[texture(0)]],
                            texture2d<float> glow [[texture(1)]],
                            constant CrtParams& params [[buffer(0)]]) {
    float2 p = in.uv * 2.0 - 1.0;
    float2 curved = p * (1.0 + params.curvature * p.yx * p.yx);
    float2 uv = curved * 0.5 + 0.5;
    float edge = params.curvature > 0.0 ? 1.0 - smoothstep(0.994, 1.0, max(abs(curved.x), abs(curved.y))) : 1.0;

    // Separate the outer guns by a fraction of a display pixel, most at the edges.
    float2 offset = float2(params.deconvergence * params.inverseWidth * (0.6 + 0.2 * dot(p, p)), 0.0);
    float3 base = image.sample(linearClamp, uv).rgb;
    float3 rgb = float3(image.sample(linearClamp, uv + offset).r, base.g,
                        image.sample(linearClamp, uv - offset).b);
    float brightness = dot(base, lumaWeights);

    // Gently deepen midtone contrast, warm the white point and soften saturated colours.
    float3 vintage = mix(rgb, float3(dot(rgb, lumaWeights)), 0.065);
    vintage += 0.20 * vintage * (1.0 - vintage) * (2.0 * vintage - 1.0);
    rgb = mix(rgb, vintage * float3(1.015, 1.0, 0.962), params.color);

    // Keep the pitch locked to the curved picture. Bright beams fill more of a line.
    float wave = 0.5 - 0.5 * cos(uv.y * params.lines * 6.2831853);
    float profile = mix(wave * wave, wave * (2.0 - wave), smoothstep(0.08, 0.94, brightness));
    rgb *= 1.0 - params.beam * (1.0 - profile);

    // An aperture grille locked to physical display columns, with neutral average gain.
    uint stripe = uint(in.position.x) % 3u;
    float3 phosphor = float3(-0.5);
    phosphor[stripe] = 1.0;
    rgb *= 1.0 + params.mask * phosphor;

    // Scatter into darker neighbours. Flat fields keep their brightness and black stays black.
    float4 scattered = glow.sample(linearClamp, uv);
    float4 here = emission(base);
    float4 spill = max(scattered - here, 0.0);
    float3 light = params.bloom * spill.rgb
                 + params.halation * spill.a * float3(1.0, 0.90, 0.78);
    float3 picture = saturate(rgb * rgb);
    return float4(edge * sqrt(picture + (1.0 - picture) * light), 1.0);
}
)METAL";
} // namespace Fast::MetalCrt
