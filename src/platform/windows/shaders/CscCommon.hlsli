// Shared color-space conversion, HDR10 ST.2084 PQ OETF, and Lanczos/Bicubic scaling utilities.

cbuffer CscParams : register(b0) {
    uint g_srcWidth;
    uint g_srcHeight;
    uint g_dstWidth;
    uint g_dstHeight;
    uint g_inputIsScRgbLinear; // 1 when source is DXGI_FORMAT_R16G16B16A16_FLOAT (1.0 = 80 nits)
    uint g_useBt2020;          // 0 = BT.709, 1 = BT.2020
    uint g_fullRange;          // 1 = Full [0..255 / 0..1023], 0 = Limited [16..235 / 64..940]
    uint g_scalingMode;        // 0 = Native 1:1 Load, 1 = Bicubic, 2 = Lanczos3
    uint g_outputMode;         // Packed: 0=AYUV, 1=Y410, 2=RGB10A2; Planar/420: 0=8-bit, 1=10-bit
    uint g_pad0;
    uint g_pad1;
    uint g_pad2;
};

Texture2D<float4> g_srcTex : register(t0);

static const float kPi = 3.14159265358979323846f;

float sinc(float x) {
    float ax = abs(x);
    if (ax < 1e-5f) {
        return 1.0f;
    }
    float px = kPi * x;
    return sin(px) / px;
}

float lanczos3Weight(float x) {
    float ax = abs(x);
    if (ax >= 3.0f) {
        return 0.0f;
    }
    return sinc(x) * sinc(x / 3.0f);
}

float catmullRomWeight(float x) {
    float ax = abs(x);
    if (ax < 1.0f) {
        return ((1.5f * ax - 2.5f) * ax * ax) + 1.0f;
    }
    if (ax < 2.0f) {
        return ((-0.5f * ax + 2.5f) * ax - 4.0f) * ax + 2.0f;
    }
    return 0.0f;
}

float3 loadClampedRgb(int2 coord) {
    int2 clamped = clamp(coord, int2(0, 0), int2(int(g_srcWidth) - 1, int(g_srcHeight) - 1));
    return g_srcTex.Load(int3(clamped, 0)).rgb;
}

#ifndef RP_CSC_ENABLE_SCALING
#define RP_CSC_ENABLE_SCALING 0
#endif

float3 sampleSourceRgb(uint2 dstCoord) {
#if RP_CSC_ENABLE_SCALING == 0
    // Dedicated native 1:1 shader specialization: single texture load, minimal VGPR pressure.
    return g_srcTex.Load(int3(int2(dstCoord), 0)).rgb;
#else
    float3 result = float3(0.0f, 0.0f, 0.0f);

    if (g_scalingMode == 0u || (g_srcWidth == g_dstWidth && g_srcHeight == g_dstHeight)) {
        result = g_srcTex.Load(int3(int2(dstCoord), 0)).rgb;
    } else {
        float2 srcPos = (float2(dstCoord) + 0.5f) *
                            float2(float(g_srcWidth) / float(g_dstWidth),
                                   float(g_srcHeight) / float(g_dstHeight)) -
                        0.5f;
        int2 base = int2(floor(srcPos));
        float2 fracPos = srcPos - float2(base);

        float3 sum = float3(0.0f, 0.0f, 0.0f);
        float weightSum = 0.0f;

        if (g_scalingMode == 1u) {
            // 4x4 Catmull-Rom bicubic
            [unroll] for (int dy = -1; dy <= 2; ++dy) {
                float wy = catmullRomWeight(float(dy) - fracPos.y);
                [unroll] for (int dx = -1; dx <= 2; ++dx) {
                    float w = catmullRomWeight(float(dx) - fracPos.x) * wy;
                    sum += loadClampedRgb(base + int2(dx, dy)) * w;
                    weightSum += w;
                }
            }
        } else {
            // 6x6 Lanczos-3 high-fidelity filter
            [unroll] for (int dy = -2; dy <= 3; ++dy) {
                float wy = lanczos3Weight(float(dy) - fracPos.y);
                [unroll] for (int dx = -2; dx <= 3; ++dx) {
                    float w = lanczos3Weight(float(dx) - fracPos.x) * wy;
                    sum += loadClampedRgb(base + int2(dx, dy)) * w;
                    weightSum += w;
                }
            }
        }

        result = (weightSum > 1e-6f) ? (sum / weightSum) : loadClampedRgb(base);
    }

    return result;
#endif
}

// Converts Windows scRGB linear (BT.709 primaries, 1.0 = 80 nits) to BT.2020 SMPTE ST.2084 PQ.
float3 scRgbLinearToBt2020Pq(float3 scRgb) {
    float3 c = max(scRgb, 0.0f) * 0.008f; // 80 nits / 10000 nits

    // ITU-R BT.2087 linear BT.709 -> linear BT.2020 primaries
    float3 bt2020;
    bt2020.r = 0.6274040f * c.r + 0.3292820f * c.g + 0.0433136f * c.b;
    bt2020.g = 0.0690970f * c.r + 0.9195400f * c.g + 0.0113612f * c.b;
    bt2020.b = 0.0163916f * c.r + 0.0880132f * c.g + 0.8955950f * c.b;

    float3 L = saturate(bt2020);
    static const float m1 = 0.1593017578125f; // 2610 / 16384
    static const float m2 = 78.84375f;        // 2523 / 32
    static const float c1 = 0.8359375f;       // 3424 / 4096
    static const float c2 = 18.8515625f;      // 2413 / 128
    static const float c3 = 18.6875f;         // 2392 / 128

    float3 Lm1 = pow(L, m1);
    return saturate(pow((c1 + c2 * Lm1) / (1.0f + c3 * Lm1), m2));
}

float3 prepareTransferRgb(float3 rgb) {
    if (g_inputIsScRgbLinear != 0u) {
        return scRgbLinearToBt2020Pq(rgb);
    }
    return saturate(rgb);
}

// Converts non-linear RGB [0, 1] to normalized YCbCr [0, 1] (full-range or limited-range).
float3 rgbToYuv(float3 rgb) {
    float Kr = (g_useBt2020 != 0u) ? 0.2627f : 0.2126f;
    float Kb = (g_useBt2020 != 0u) ? 0.0593f : 0.0722f;
    float Kg = 1.0f - Kr - Kb;

    float y = Kr * rgb.r + Kg * rgb.g + Kb * rgb.b;
    float cb = (rgb.b - y) / (2.0f * (1.0f - Kb)); // [-0.5, +0.5]
    float cr = (rgb.r - y) / (2.0f * (1.0f - Kr)); // [-0.5, +0.5]

    if (g_fullRange != 0u) {
        return float3(saturate(y), saturate(cb + 0.5f), saturate(cr + 0.5f));
    }

    // Limited range: Y in [16..235]/255 (or [64..940]/1023), CbCr in [16..240]/255
    float yLim = (16.0f / 255.0f) + y * (219.0f / 255.0f);
    float cbLim = (128.0f / 255.0f) + cb * (224.0f / 255.0f);
    float crLim = (128.0f / 255.0f) + cr * (224.0f / 255.0f);
    return float3(saturate(yLim), saturate(cbLim), saturate(crLim));
}

// Quantizes normalized [0, 1] to exact 10-bit MSB-aligned R16_UNORM (v10 << 6) per P010 / YUV444P10.
float quantize10BitMsbUnorm(float v) {
    float q10 = round(saturate(v) * 1023.0f);
    return q10 * (64.0f / 65535.0f);
}
