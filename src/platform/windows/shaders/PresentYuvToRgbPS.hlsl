// High-precision zero-copy YUV -> RGB / HDR10 pixel shader for Guest flip-model presentation.
// Supports Planar 4:4:4 (Yuv444P8 / Yuv444P10 MSB Texture2DArray[3]), Semi-Planar 4:2:0
// (NV12 / P010), Packed 4:4:4 (AYUV / Y410), and direct RGB pass-through.

cbuffer PresentParams : register(b0) {
    uint g_inputFormatMode;  // 0=Planar444Array, 1=SemiPlanar420, 2=PackedAyuv, 3=PackedY410, 4=DirectRgb
    uint g_useBt2020;        // 0=BT.709, 1=BT.2020-NCL
    uint g_fullRange;        // 1=Full [0..255/0..1023], 0=Limited [16..235/64..940]
    uint g_is10BitMsb;       // 1=MSB-aligned 10-bit in R16_UNORM (scale by 65535/65472)
    uint g_toneMapHdrToSdr;  // 1=PQ BT.2020 -> sRGB BT.709 tone-map for SDR-only displays
    uint g_usePointSampling; // 1=Point sampler (1:1 native pixel exactness), 0=Linear
    float g_chromaCenter;    // 128/255 for 8-bit, 512/1023 for 10-bit
    float g_maxLuminanceNits;
};

Texture2DArray<float4> g_texPlane0 : register(t0);
Texture2DArray<float4> g_texPlane1 : register(t1);

SamplerState g_pointSampler : register(s0);
SamplerState g_linearSampler : register(s1);

struct PsInput {
    float4 position : SV_POSITION;
    float2 uv : TEXCOORD0;
};

float3 pqEotfToLinearNits(float3 pq) {
    static const float m1 = 0.1593017578125f;
    static const float m2 = 78.84375f;
    static const float c1 = 0.8359375f;
    static const float c2 = 18.8515625f;
    static const float c3 = 18.6875f;

    float3 p = pow(saturate(pq), 1.0f / m2);
    float3 num = max(p - c1, 0.0f);
    float3 den = max(c2 - c3 * p, 1e-6f);
    return pow(num / den, 1.0f / m1) * 10000.0f;
}

float3 linearToSrgb(float3 lin) {
    float3 c = saturate(lin);
    float3 lo = c * 12.92f;
    float3 hi = 1.055f * pow(max(c, 1e-6f), 1.0f / 2.4f) - 0.055f;
    return (c <= 0.0031308f) ? lo : hi;
}

float3 toneMapHdr10ToSdrSrgb(float3 pqBt2020) {
    float3 nits = pqEotfToLinearNits(pqBt2020);
    // Normalize relative to reference SDR white (~203 nits per ITU-R BT.2408)
    float3 lin2020 = nits / 203.0f;

    // ITU-R BT.2020 linear -> BT.709 linear
    float3 lin709;
    lin709.r =  1.6604910f * lin2020.r - 0.5876411f * lin2020.g - 0.0728499f * lin2020.b;
    lin709.g = -0.1245505f * lin2020.r + 1.1328999f * lin2020.g - 0.0083494f * lin2020.b;
    lin709.b = -0.0181508f * lin2020.r - 0.1005789f * lin2020.g + 1.1187297f * lin2020.b;
    lin709 = max(lin709, 0.0f);

    // Smooth extended Reinhard roll-off preserving SDR mid-tones
    float whitePeak = max(g_maxLuminanceNits / 203.0f, 1.0f);
    float3 mapped = (lin709 * (1.0f + lin709 / (whitePeak * whitePeak))) / (1.0f + lin709);
    return linearToSrgb(mapped);
}

float4 PS_YuvToRgb(PsInput input) : SV_TARGET {
    float3 rgb = float3(0.0f, 0.0f, 0.0f);

    if (g_inputFormatMode == 4u) {
        if (g_usePointSampling != 0u) {
            rgb = g_texPlane0.Sample(g_pointSampler, float3(input.uv, 0.0f)).rgb;
        } else {
            rgb = g_texPlane0.Sample(g_linearSampler, float3(input.uv, 0.0f)).rgb;
        }
    } else {
        float yVal = 0.0f;
        float uVal = 0.5f;
        float vVal = 0.5f;

        if (g_inputFormatMode == 0u) {
            // Planar 4:4:4 Texture2DArray (slice 0=Y, 1=U, 2=V)
            if (g_usePointSampling != 0u) {
                yVal = g_texPlane0.Sample(g_pointSampler, float3(input.uv, 0.0f)).r;
                uVal = g_texPlane0.Sample(g_pointSampler, float3(input.uv, 1.0f)).r;
                vVal = g_texPlane0.Sample(g_pointSampler, float3(input.uv, 2.0f)).r;
            } else {
                yVal = g_texPlane0.Sample(g_linearSampler, float3(input.uv, 0.0f)).r;
                uVal = g_texPlane0.Sample(g_linearSampler, float3(input.uv, 1.0f)).r;
                vVal = g_texPlane0.Sample(g_linearSampler, float3(input.uv, 2.0f)).r;
            }
        } else if (g_inputFormatMode == 1u) {
            // Semi-Planar 4:2:0 (NV12 / P010 — works on both single textures and D3D11VA arrays)
            if (g_usePointSampling != 0u) {
                yVal = g_texPlane0.Sample(g_pointSampler, float3(input.uv, 0.0f)).r;
            } else {
                yVal = g_texPlane0.Sample(g_linearSampler, float3(input.uv, 0.0f)).r;
            }
            float2 uvSample = g_texPlane1.Sample(g_linearSampler, float3(input.uv, 0.0f)).rg;
            uVal = uvSample.x;
            vVal = uvSample.y;
        } else if (g_inputFormatMode == 2u) {
            // Packed AYUV (memory [V, U, Y, A] -> .r=V, .g=U, .b=Y)
            float4 s = (g_usePointSampling != 0u)
                           ? g_texPlane0.Sample(g_pointSampler, float3(input.uv, 0.0f))
                           : g_texPlane0.Sample(g_linearSampler, float3(input.uv, 0.0f));
            yVal = s.b;
            uVal = s.g;
            vVal = s.r;
        } else {
            // Packed Y410 (R10G10B10A2: .r=U, .g=Y, .b=V)
            float4 s = (g_usePointSampling != 0u)
                           ? g_texPlane0.Sample(g_pointSampler, float3(input.uv, 0.0f))
                           : g_texPlane0.Sample(g_linearSampler, float3(input.uv, 0.0f));
            yVal = s.g;
            uVal = s.r;
            vVal = s.b;
        }

        if (g_is10BitMsb != 0u) {
            // Exact MSB-aligned 10-bit normalization (1023 << 6 = 65472 -> 1.0)
            static const float kMsb10Scale = 65535.0f / 65472.0f;
            yVal = saturate(yVal * kMsb10Scale);
            uVal = saturate(uVal * kMsb10Scale);
            vVal = saturate(vVal * kMsb10Scale);
        }

        float y = yVal;
        float cb = uVal - g_chromaCenter;
        float cr = vVal - g_chromaCenter;

        if (g_fullRange == 0u) {
            if (g_is10BitMsb != 0u || g_inputFormatMode == 3u) {
                // 10-bit Limited Range: Y [64..940]/1023, Cb/Cr [64..960]/1023
                y = (yVal - (64.0f / 1023.0f)) * (1023.0f / 876.0f);
                cb = (uVal - (512.0f / 1023.0f)) * (1023.0f / 896.0f);
                cr = (vVal - (512.0f / 1023.0f)) * (1023.0f / 896.0f);
            } else {
                // 8-bit Limited Range: Y [16..235]/255, Cb/Cr [16..240]/255
                y = (yVal - (16.0f / 255.0f)) * (255.0f / 219.0f);
                cb = (uVal - (128.0f / 255.0f)) * (255.0f / 224.0f);
                cr = (vVal - (128.0f / 255.0f)) * (255.0f / 224.0f);
            }
        }

        if (g_useBt2020 != 0u) {
            // ITU-R BT.2020-NCL inverse matrix
            rgb.r = y + 1.4746000f * cr;
            rgb.g = y - 0.1645531f * cb - 0.5713531f * cr;
            rgb.b = y + 1.8814000f * cb;
        } else {
            // ITU-R BT.709 inverse matrix
            rgb.r = y + 1.5748000f * cr;
            rgb.g = y - 0.1873243f * cb - 0.4681243f * cr;
            rgb.b = y + 1.8556000f * cb;
        }
        rgb = saturate(rgb);
    }

    if (g_toneMapHdrToSdr != 0u) {
        rgb = toneMapHdr10ToSdrSrgb(rgb);
    }

    return float4(rgb, 1.0f);
}
