// Vertex-buffer-free same-pass GPU hardware cursor sprite overlay.
// Renders normalized BGRA32 cursor textures directly into the active Flip-Model
// backbuffer with alpha blending and proper SDR-in-HDR10 PQ white-level scaling.

cbuffer CursorParams : register(b0) {
    float4 g_cursorRectPx;   // xy = top-left px on viewport, zw = width/height px on viewport
    float2 g_viewportSizePx; // swapchain width, height in physical pixels
    uint g_hdr10Active;      // 1 = convert sRGB cursor RGB -> BT.2020 PQ ST.2084
    float g_sdrWhiteNits;    // Reference SDR white nits in HDR10 (default 203.0)
};

Texture2D<float4> g_cursorTex : register(t0);
SamplerState g_cursorSampler : register(s0);

struct CursorVsOut {
    float4 position : SV_POSITION;
    float2 uv : TEXCOORD0;
};

CursorVsOut VS_CursorSprite(uint vertexId : SV_VertexID) {
    float2 corner = float2((vertexId & 1u) != 0u ? 1.0f : 0.0f,
                           (vertexId & 2u) != 0u ? 1.0f : 0.0f);
    float2 px = g_cursorRectPx.xy + corner * g_cursorRectPx.zw;
    float2 ndc = float2((px.x / max(g_viewportSizePx.x, 1.0f)) * 2.0f - 1.0f,
                        1.0f - (px.y / max(g_viewportSizePx.y, 1.0f)) * 2.0f);

    CursorVsOut o;
    o.position = float4(ndc, 0.0f, 1.0f);
    o.uv = corner;
    return o;
}

float3 srgbToLinear(float3 s) {
    float3 c = saturate(s);
    float3 lo = c / 12.92f;
    float3 hi = pow((c + 0.055f) / 1.055f, 2.4f);
    return (c <= 0.04045f) ? lo : hi;
}

float3 linearNitsToPq(float3 nits) {
    static const float m1 = 0.1593017578125f;
    static const float m2 = 78.84375f;
    static const float c1 = 0.8359375f;
    static const float c2 = 18.8515625f;
    static const float c3 = 18.6875f;

    float3 y = saturate(nits / 10000.0f);
    float3 ym1 = pow(y, m1);
    return pow((c1 + c2 * ym1) / (1.0f + c3 * ym1), m2);
}

float4 PS_CursorSprite(CursorVsOut input) : SV_TARGET {
    float4 texel = g_cursorTex.Sample(g_cursorSampler, input.uv);
    float3 rgb = texel.rgb;

    if (g_hdr10Active != 0u) {
        float3 lin709 = srgbToLinear(rgb);
        // ITU-R BT.709 linear -> BT.2020 linear
        float3 lin2020;
        lin2020.r = 0.6274040f * lin709.r + 0.3292820f * lin709.g + 0.0433136f * lin709.b;
        lin2020.g = 0.0690970f * lin709.r + 0.9195400f * lin709.g + 0.0113612f * lin709.b;
        lin2020.b = 0.0163916f * lin709.r + 0.0880132f * lin709.g + 0.8955950f * lin709.b;
        rgb = linearNitsToPq(max(lin2020, 0.0f) * max(g_sdrWhiteNits, 80.0f));
    }

    return float4(rgb, texel.a);
}
