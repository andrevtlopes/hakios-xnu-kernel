// The shaders of tools/guest-metal-api.m, compiled by Xcode's Metal compiler into a .metallib as an app ships them
// (tools/guest-metal.sh). SPDX-License-Identifier: MIT
#include <metal_stdlib>
using namespace metal;

kernel void fill(device uint* out [[buffer(0)]], uint i [[thread_position_in_grid]]) {
    out[i] = i * 3 + 1;
}

struct Vertex {
    float4 position [[position]];
    float3 colour;
};

vertex Vertex triangle_vs(uint id [[vertex_id]], constant float2* positions [[buffer(0)]], constant float3* colours [[buffer(1)]]) {
    Vertex v;
    v.position = float4(positions[id], 0, 1);
    v.colour = colours[id];
    return v;
}

fragment float4 triangle_fs(Vertex in [[stage_in]]) {
    return float4(in.colour, 1);
}

// texture buffers: elements read and written by index (visionOS's window server makes one as it starts)
kernel void texbuf(texture_buffer<uint, access::read> in [[texture(0)]], texture_buffer<uint, access::write> out [[texture(1)]],
                   uint i [[thread_position_in_grid]]) {
    out.write(in.read(i) * 3 + 1, i);
}

// a cube a kernel writes, face by face, as RealityKit's environment maps are made (a 64 x 64 R16Float cube): each texel
// its face times 100 plus (x + y) mod 64, every value exact in half precision
kernel void cubewrite(texturecube<half, access::write> out [[texture(0)]], uint3 gid [[thread_position_in_grid]]) {
    out.write(half4(half(gid.z * 100 + (gid.x + gid.y) % 64)), gid.xy, gid.z);
}
