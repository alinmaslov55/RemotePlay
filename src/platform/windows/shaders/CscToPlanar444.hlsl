#include "CscCommon.hlsli"

RWTexture2D<float> g_dstY : register(u0);
RWTexture2D<float> g_dstU : register(u1);
RWTexture2D<float> g_dstV : register(u2);

[numthreads(16, 16, 1)]
void CS_RgbToPlanar444(uint3 tid : SV_DispatchThreadID) {
    if (tid.x >= g_dstWidth || tid.y >= g_dstHeight) {
        return;
    }

    float3 rgb = prepareTransferRgb(sampleSourceRgb(tid.xy));
    float3 yuv = rgbToYuv(rgb);

    if (g_outputMode == 1u) {
        // YUV444P10: 10-bit MSB-aligned in R16_UNORM planes
        g_dstY[tid.xy] = quantize10BitMsbUnorm(yuv.x);
        g_dstU[tid.xy] = quantize10BitMsbUnorm(yuv.y);
        g_dstV[tid.xy] = quantize10BitMsbUnorm(yuv.z);
    } else {
        // YUV444P8: 8-bit full-range in R8_UNORM planes
        g_dstY[tid.xy] = yuv.x;
        g_dstU[tid.xy] = yuv.y;
        g_dstV[tid.xy] = yuv.z;
    }
}
