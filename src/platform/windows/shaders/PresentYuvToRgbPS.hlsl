// High-precision zero-copy YUV -> RGB / HDR10 pixel shader for Guest flip-model presentation.
// Supports Planar 4:4:4 (Yuv444P8 / Yuv444P10 MSB Texture2DArray[3]), Semi-Planar 4:2:0
// (NV12 / P010), Packed 4:4:4 (AYUV / Y410), and direct RGB pass-through.
//
// - Exact integer Load() texel fetch for 1:1 Native Pixel Mode and Integer Scaling (0 blur).
// - Dedicated RP_PRESENT_LANCZOS=1 permutation implementing 4x4 Lanczos-2 scaling with
//   anti-ringing neighborhood clamping when non-1:1 high-quality scaling is active.

cbuffer PresentParams : register(b0) {
    uint g_inputFormatMode;    // 0=Planar444Array, 1=SemiPlanar420, 2=PackedAyuv, 3=PackedY410, 4=DirectRgb
    uint g_useBt2020;          // 0=BT.709, 1=BT.2020-NCL
    uint g_fullRange;          // 1=Full [0..255/0..1023], 0=Limited [16..235/64..940]
    uint g_is10BitMsb;         // 1=MSB-aligned 10-bit in R16_UNORM (scale by 65535/65472)
    uint g_toneMapHdrToSdr;    // 1=PQ BT.2020 -> sRGB BT.709 tone-map for SDR-only displays
    uint g_exactTexelFetch;    // 1=Exact integer Load() (1:1 Native / IntegerScale, 0 blur)
    float g_chromaCenter;      // 128/255 for 8-bit, 512/1023 for 10-bit
    float g_maxLuminanceNits;
    uint g_integerScaleFactor; // >= 1 for IntegerScale, 1 for 1:1 Native
    uint g_srcWidth;
    uint g_srcHeight;
    float g_viewportOriginX;
    float g_viewportOriginY;
    float g_pad0;
    float g_pad1;
    float g_pad2;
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
    float3 lin2020 = nits / 203.0f;

    float3 lin709;
    lin709.r =  1.6604910f * lin2020.r - 0.5876411f * lin2020.g - 0.0728499f * lin2020.b;
    lin709.g = -0.1245505f * lin2020.r + 1.1328999f * lin2020.g - 0.0083494f * lin2020.b;
    lin709.b = -0.0181508f * lin2020.r - 0.1005789f * lin2020.g + 1.1187297f * lin2020.b;
    lin709 = max(lin709, 0.0f);

    float whitePeak = max(g_maxLuminanceNits / 203.0f, 1.0f);
    float3 mapped = (lin709 * (1.0f + lin709 / (whitePeak * whitePeak))) / (1.0f + lin709);
    return linearToSrgb(mapped);
}

float3 convertYuvToRgb(float yVal, float uVal, float vVal) {
    if (g_is10BitMsb != 0u) {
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
            y = (yVal - (64.0f / 1023.0f)) * (1023.0f / 876.0f);
            cb = (uVal - (512.0f / 1023.0f)) * (1023.0f / 896.0f);
            cr = (vVal - (512.0f / 1023.0f)) * (1023.0f / 896.0f);
        } else {
            y = (yVal - (16.0f / 255.0f)) * (255.0f / 219.0f);
            cb = (uVal - (128.0f / 255.0f)) * (255.0f / 224.0f);
            cr = (vVal - (128.0f / 255.0f)) * (255.0f / 224.0f);
        }
    }

    float3 rgb;
    if (g_useBt2020 != 0u) {
        rgb.r = y + 1.4746000f * cr;
        rgb.g = y - 0.1645531f * cb - 0.5713531f * cr;
        rgb.b = y + 1.8814000f * cb;
    } else {
        rgb.r = y + 1.5748000f * cr;
        rgb.g = y - 0.1873243f * cb - 0.4681243f * cr;
        rgb.b = y + 1.8556000f * cb;
    }
    return saturate(rgb);
}

float3 fetchExactRgbAtTexel(int2 coord) {
    int maxX = max(int(g_srcWidth) - 1, 0);
    int maxY = max(int(g_srcHeight) - 1, 0);
    int2 c = clamp(coord, int2(0, 0), int2(maxX, maxY));

    float3 result = float3(0.0f, 0.0f, 0.0f);
    if (g_inputFormatMode == 4u) {
        result = g_texPlane0.Load(int4(c.x, c.y, 0, 0)).rgb;
    } else {
        float yVal = 0.0f;
        float uVal = 0.5f;
        float vVal = 0.5f;

        if (g_inputFormatMode == 0u) {
            yVal = g_texPlane0.Load(int4(c.x, c.y, 0, 0)).r;
            uVal = g_texPlane0.Load(int4(c.x, c.y, 1, 0)).r;
            vVal = g_texPlane0.Load(int4(c.x, c.y, 2, 0)).r;
        } else if (g_inputFormatMode == 1u) {
            yVal = g_texPlane0.Load(int4(c.x, c.y, 0, 0)).r;
            float2 uvCoord = (float2(c) + 0.5f) / float2(max(g_srcWidth, 1u), max(g_srcHeight, 1u));
            float2 uvSample = g_texPlane1.SampleLevel(g_linearSampler, float3(uvCoord, 0.0f), 0.0f).rg;
            uVal = uvSample.x;
            vVal = uvSample.y;
        } else if (g_inputFormatMode == 2u) {
            float4 s = g_texPlane0.Load(int4(c.x, c.y, 0, 0));
            yVal = s.b;
            uVal = s.g;
            vVal = s.r;
        } else {
            float4 s = g_texPlane0.Load(int4(c.x, c.y, 0, 0));
            yVal = s.g;
            uVal = s.r;
            vVal = s.b;
        }
        result = convertYuvToRgb(yVal, uVal, vVal);
    }
    return result;
}

#ifdef RP_PRESENT_LANCZOS
float lanczos2Weight(float x) {
    float ax = abs(x);
    if (ax < 1e-5f) {
        return 1.0f;
    }
    if (ax >= 2.0f) {
        return 0.0f;
    }
    static const float kPi = 3.14159265358979323846f;
    float px = kPi * ax;
    return (sin(px) / px) * (sin(px * 0.5f) / (px * 0.5f));
}

float3 sampleLanczos2Rgb(float2 uv) {
    float2 srcSize = float2(max(g_srcWidth, 1u), max(g_srcHeight, 1u));
    float2 pos = uv * srcSize - 0.5f;
    int2 base = int2(floor(pos));
    float2 f = pos - float2(base);

    float wx[4];
    float wy[4];
    wx[0] = lanczos2Weight(-1.0f - f.x);
    wx[1] = lanczos2Weight( 0.0f - f.x);
    wx[2] = lanczos2Weight( 1.0f - f.x);
    wx[3] = lanczos2Weight( 2.0f - f.x);

    wy[0] = lanczos2Weight(-1.0f - f.y);
    wy[1] = lanczos2Weight( 0.0f - f.y);
    wy[2] = lanczos2Weight( 1.0f - f.y);
    wy[3] = lanczos2Weight( 2.0f - f.y);

    float3 sum = float3(0.0f, 0.0f, 0.0f);
    float wSum = 0.0f;
    float3 minNeigh = float3(1e9f, 1e9f, 1e9f);
    float3 maxNeigh = float3(-1e9f, -1e9f, -1e9f);

    [unroll]
    for (int j = 0; j < 4; ++j) {
        [unroll]
        for (int i = 0; i < 4; ++i) {
            float3 tap = fetchExactRgbAtTexel(base + int2(i - 1, j - 1));
            float w = wx[i] * wy[j];
            sum += tap * w;
            wSum += w;
            if (i >= 1 && i <= 2 && j >= 1 && j <= 2) {
                minNeigh = min(minNeigh, tap);
                maxNeigh = max(maxNeigh, tap);
            }
        }
    }

    float3 filtered = (abs(wSum) > 1e-6f) ? (sum / wSum) : fetchExactRgbAtTexel(base);
    // Anti-ringing clamp to inner 2x2 neighborhood bounds prevents haloing on crisp text
    return saturate(clamp(filtered, minNeigh, maxNeigh));
}
#endif

float4 PS_YuvToRgb(PsInput input) : SV_TARGET {
    float3 rgb = float3(0.0f, 0.0f, 0.0f);

    if (g_exactTexelFetch != 0u) {
        // Exact unsigned integer texel addressing — zero floating-point UV drift or filtering blur!
        uint2 localPx = uint2(max(floor(input.position.xy - float2(g_viewportOriginX, g_viewportOriginY)),
                                  float2(0.0f, 0.0f)));
        uint scaleK = max(g_integerScaleFactor, 1u);
        rgb = fetchExactRgbAtTexel(int2(localPx / scaleK));
    }
#ifdef RP_PRESENT_LANCZOS
    else {
        rgb = sampleLanczos2Rgb(input.uv);
    }
#else
    else if (g_inputFormatMode == 4u) {
        rgb = g_texPlane0.Sample(g_linearSampler, float3(input.uv, 0.0f)).rgb;
    } else {
        float yVal = 0.0f;
        float uVal = 0.5f;
        float vVal = 0.5f;

        if (g_inputFormatMode == 0u) {
            yVal = g_texPlane0.Sample(g_linearSampler, float3(input.uv, 0.0f)).r;
            uVal = g_texPlane0.Sample(g_linearSampler, float3(input.uv, 1.0f)).r;
            vVal = g_texPlane0.Sample(g_linearSampler, float3(input.uv, 2.0f)).r;
        } else if (g_inputFormatMode == 1u) {
            yVal = g_texPlane0.Sample(g_linearSampler, float3(input.uv, 0.0f)).r;
            float2 uvSample = g_texPlane1.Sample(g_linearSampler, float3(input.uv, 0.0f)).rg;
            uVal = uvSample.x;
            vVal = uvSample.y;
        } else if (g_inputFormatMode == 2u) {
            float4 s = g_texPlane0.Sample(g_linearSampler, float3(input.uv, 0.0f));
            yVal = s.b;
            uVal = s.g;
            vVal = s.r;
        } else {
            float4 s = g_texPlane0.Sample(g_linearSampler, float3(input.uv, 0.0f));
            yVal = s.g;
            uVal = s.r;
            vVal = s.b;
        }
        rgb = convertYuvToRgb(yVal, uVal, vVal);
    }
#endif

    if (g_toneMapHdrToSdr != 0u) {
        rgb = toneMapHdr10ToSdrSrgb(rgb);
    }

    return float4(rgb, 1.0f);
}
