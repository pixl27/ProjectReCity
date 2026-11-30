cbuffer Indices : register(b0) { uint textureIndex; uint samplerIndex; }

float4 vs_main(uint vertex : SV_VertexID) : SV_Position {
    return float4(vertex == 1 ? 0.5 : -0.5, vertex == 2 ? -0.5 : 0.5, 0, 1);
}

float4 main() : SV_Target0 {
    Texture2D<float4> tex = ResourceDescriptorHeap[textureIndex];
    SamplerState samp = SamplerDescriptorHeap[samplerIndex];
    return tex.Sample(samp, float2(1.25, 0.25));
}
