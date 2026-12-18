#include "CscCommon.hlsli"

RWTexture2D<float4> g_dstPacked : register(u0);

[numthreads(16, 16, 1)]
void CS_RgbToPacked444(uint3 tid : SV_DispatchThreadID) {
    if (tid.x >= g_dstWidth || tid.y >= g_dstHeight) {
        return;
    }

    float3 rgb = prepareTransferRgb(sampleSourceRgb(tid.xy));

    if (g_outputMode == 2u) {
        // RGB10A2 (HDR10 PQ / 10-bit RGB directly for NVENC ABGR10)
        g_dstPacked[tid.xy] = float4(rgb.r, rgb.g, rgb.b, 1.0f);
        return;
    }

    float3 yuv = rgbToYuv(rgb);
    if (g_outputMode == 1u) {
        // Y410 (DXGI_FORMAT_R10G10B10A2_UNORM): R=U(Cb), G=Y, B=V(Cr), A=1
        g_dstPacked[tid.xy] = float4(yuv.y, yuv.x, yuv.z, 1.0f);
    } else {
        // AYUV (DXGI_FORMAT_R8G8B8A8_UNORM): R=V(Cr), G=U(Cb), B=Y, A=1
        g_dstPacked[tid.xy] = float4(yuv.z, yuv.y, yuv.x, 1.0f);
    }
}
