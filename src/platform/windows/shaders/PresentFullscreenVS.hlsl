// Vertex-buffer-free fullscreen triangle vertex shader for zero-copy video presentation.

struct VsOutput {
    float4 position : SV_POSITION;
    float2 uv : TEXCOORD0;
};

VsOutput VS_Fullscreen(uint vertexId : SV_VertexID) {
    VsOutput o;
    float2 uv = float2((vertexId << 1u) & 2u, vertexId & 2u);
    o.uv = uv;
    o.position = float4(uv.x * 2.0f - 1.0f, 1.0f - uv.y * 2.0f, 0.0f, 1.0f);
    return o;
}
