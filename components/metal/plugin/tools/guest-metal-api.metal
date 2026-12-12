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

// RealityKit's occlusion query, as visionOS 27's vsOcclusionQuery + fsFragmentQuery do it: each instance a box whose
// fragments, after the depth test (early_fragment_tests), store 1 into a byte of a buffer at the instance's index
struct QueryBox {
    float2 centre;
    float depth;
    uint queryIndex;
};

struct QueryVertex {
    float4 position [[position]];
    uint queryIndex [[flat]];
};

vertex QueryVertex query_vs(uint id [[vertex_id]], uint instance [[instance_id]], constant float2* corners [[buffer(0)]],
                            constant QueryBox* boxes [[buffer(1)]]) {
    QueryVertex v;
    v.position = float4(boxes[instance].centre + corners[id], boxes[instance].depth, 1);
    v.queryIndex = boxes[instance].queryIndex;
    return v;
}

[[early_fragment_tests]] fragment void query_fs(QueryVertex in [[stage_in]], device uchar* result [[buffer(0)]]) {
    result[in.queryIndex] = 1;
}
