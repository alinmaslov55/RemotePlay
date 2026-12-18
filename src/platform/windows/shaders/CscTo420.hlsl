#include "CscCommon.hlsli"

RWTexture2D<float> g_dstY : register(u0);
RWTexture2D<float2> g_dstUV : register(u1);

// Single-pass 2x2-block RGB -> NV12 / P010 conversion (Tier 3 legacy decoder fallback only).
[numthreads(16, 16, 1)]
void CS_RgbToSemiPlanar420(uint3 tid : SV_DispatchThreadID) {
    uint2 base = tid.xy * 2u;
    if (base.x >= g_dstWidth || base.y >= g_dstHeight) {
        return;
    }

    uint2 c00 = base;
    uint2 c10 = uint2(min(base.x + 1u, g_dstWidth - 1u), base.y);
    uint2 c01 = uint2(base.x, min(base.y + 1u, g_dstHeight - 1u));
    uint2 c11 = uint2(min(base.x + 1u, g_dstWidth - 1u), min(base.y + 1u, g_dstHeight - 1u));

    float3 yuv00 = rgbToYuv(prepareTransferRgb(sampleSourceRgb(c00)));
    float3 yuv10 = rgbToYuv(prepareTransferRgb(sampleSourceRgb(c10)));
    float3 yuv01 = rgbToYuv(prepareTransferRgb(sampleSourceRgb(c01)));
    float3 yuv11 = rgbToYuv(prepareTransferRgb(sampleSourceRgb(c11)));

    float2 uvAvg = 0.25f * (yuv00.yz + yuv10.yz + yuv01.yz + yuv11.yz);

    if (g_outputMode == 1u) {
        // P010: 10-bit MSB-aligned in R16_UNORM / R16G16_UNORM
        g_dstY[c00] = quantize10BitMsbUnorm(yuv00.x);
        if (base.x + 1u < g_dstWidth) {
            g_dstY[c10] = quantize10BitMsbUnorm(yuv10.x);
        }
        if (base.y + 1u < g_dstHeight) {
            g_dstY[c01] = quantize10BitMsbUnorm(yuv01.x);
        }
        if (base.x + 1u < g_dstWidth && base.y + 1u < g_dstHeight) {
            g_dstY[c11] = quantize10BitMsbUnorm(yuv11.x);
        }
        g_dstUV[tid.xy] = float2(quantize10BitMsbUnorm(uvAvg.x), quantize10BitMsbUnorm(uvAvg.y));
    } else {
        // NV12: 8-bit in R8_UNORM / R8G8_UNORM
        g_dstY[c00] = yuv00.x;
        if (base.x + 1u < g_dstWidth) {
            g_dstY[c10] = yuv10.x;
        }
        if (base.y + 1u < g_dstHeight) {
            g_dstY[c01] = yuv01.x;
        }
        if (base.x + 1u < g_dstWidth && base.y + 1u < g_dstHeight) {
            g_dstY[c11] = yuv11.x;
        }
        g_dstUV[tid.xy] = uvAvg;
    }
}
