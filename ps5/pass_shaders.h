#pragma once
// the full screen passes of sdk/runtime/gpu/d3d12.cpp, taken from it unchanged
namespace gpu {

// uvrect, then opts: gamma, alpha, taps, colour scale; aa.x: FXAA
const char* kBlitHlsl = R"(
cbuffer B : register(b1) { float4 uvrect; float4 opts; float4 aa; };
Texture2D img : register(t0);
Texture2D lut : register(t1);
SamplerState ls : register(s0);
SamplerState ps : register(s1);
struct O { float4 p : SV_Position; float2 uv : TEXCOORD0; };
O vs(uint id : SV_VertexID) {
    O o;
    float2 t = float2((id << 1) & 2, id & 2);
    o.p = float4(t * float2(2, -2) + float2(-1, 1), 0, 1);
    o.uv = uvrect.xy + t * uvrect.zw;
    return o;
}
// one output pixel, box filtered when the game is rendered below the output size
float4 fetch(float2 uv, float2 px, int n) {
    float4 c = 0;
    for (int y = 0; y < n; y++)
        for (int x = 0; x < n; x++) c += img.SampleLevel(ls, uv + px * ((float2(x, y) + 0.5) / n - 0.5), 0);
    c /= n * n;
    c.rgb *= opts.w;
    if (opts.x > 0) c.rgb = float3(lut.Sample(ps, float2(c.r, 0.5)).r, lut.Sample(ps, float2(c.g, 0.5)).g, lut.Sample(ps, float2(c.b, 0.5)).b);
    return float4(c.rgb, opts.y > 0 ? c.a : 1);
}
float4 psmain(O i) : SV_Target {
    float2 px = fwidth(i.uv);
    int n = max((int)opts.z, 1);
    float4 c = fetch(i.uv, px, n);
    // FXAA 3.11 quality core, after gamma correction: the luma dot approximates perceptual luma on the LDR image
    if (aa.x > 0) {
        const float3 luma = float3(0.299, 0.587, 0.114);
        float4 nw = fetch(i.uv + float2(-1, -1) * px, px, n);
        float4 ne = fetch(i.uv + float2( 1, -1) * px, px, n);
        float4 sw = fetch(i.uv + float2(-1,  1) * px, px, n);
        float4 se = fetch(i.uv + float2( 1,  1) * px, px, n);
        float lm = dot(c.rgb, luma);
        float ln = dot(nw.rgb, luma);
        float le = dot(ne.rgb, luma);
        float lsw = dot(sw.rgb, luma);
        float lse = dot(se.rgb, luma);
        float lo = min(lm, min(min(ln, le), min(lsw, lse)));
        float hi = max(lm, max(max(ln, le), max(lsw, lse)));
        if (hi - lo >= max(1.0 / 12.0, hi * 0.125)) {
            float2 dir = float2(-((ln + le) - (lsw + lse)), ((ln + lsw) - (le + lse)));
            float reduce = max((ln + le + lsw + lse) * (0.25 * 0.125), 1.0 / 128.0);
            dir = clamp(dir / (min(abs(dir.x), abs(dir.y)) + reduce), -8.0, 8.0) * px;
            float3 a = 0.5 * (fetch(i.uv + dir * (1.0 / 3.0 - 0.5), px, n).rgb +
                              fetch(i.uv + dir * (2.0 / 3.0 - 0.5), px, n).rgb);
            float3 b = a * 0.5 + 0.25 * (fetch(i.uv - dir * 0.5, px, n).rgb +
                                         fetch(i.uv + dir * 0.5, px, n).rgb);
            float lb = dot(b, luma);
            c.rgb = lb < lo || lb > hi ? a : b;
        }
    }
    return c;
}
)";


// depth to depth
const char* kDepthHlsl = R"(
Texture2D<float> img : register(t0);
SamplerState ps : register(s1);
struct O { float4 p : SV_Position; float2 uv : TEXCOORD0; };
O vs(uint id : SV_VertexID) {
    O o;
    o.uv = float2((id << 1) & 2, id & 2);
    o.p = float4(o.uv * float2(2, -2) + float2(-1, 1), 0, 1);
    return o;
}
float psmain(O i) : SV_Depth { return img.SampleLevel(ps, i.uv, 0); }
)";


// a clear of some colour channels
const char* kClearHlsl = R"(
cbuffer B : register(b1) { float4 colour; };
float4 vs(uint id : SV_VertexID) : SV_Position {
    float2 t = float2((id << 1) & 2, id & 2);
    return float4(t * float2(2, -2) + float2(-1, 1), 0, 1);
}
float4 psmain() : SV_Target { return colour; }
)";


}  // namespace gpu
