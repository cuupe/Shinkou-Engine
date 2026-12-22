#ifdef SHINKOU_SPIRV
#define SLOT(n) [[vk::binding(n,0)]]
#else
#define SLOT(n)
#endif

// Each uint packs joint i in its low half and joint i+4 in its high half.
struct PackedVertex {
    float4 a; // position.xyz, u
    float4 b; // v, normal.xyz
    uint4 joints;
    float4 weights0;
    float4 weights1;
};
struct Joint {
    float4 row0;
    float4 row1;
    float4 row2;
};
struct Vertex {
    float4 a;
    float4 b;
};
SLOT(0) StructuredBuffer<PackedVertex> SkinSource : register(t0);
SLOT(1) StructuredBuffer<Joint> SkinPalette : register(t1);
#ifdef SHINKOU_DX11_RAW_VERTEX
// A D3D11 input-assembler vertex buffer cannot also be a structured buffer.
RWByteAddressBuffer SkinOutput : register(u2);
#else
SLOT(2) RWStructuredBuffer<Vertex> SkinOutput : register(u2);
#endif

// Match deform_pbr_vertex, including the handedness of mirrored transforms.
float3 deform_normal(float3 a, float3 b, float3 c, float3 srcNormal) {
    float3 largest = max(abs(a), max(abs(b), abs(c)));
    float scale = max(largest.x, max(largest.y, largest.z));
    if (scale > 0 && isfinite(scale)) {
        a /= scale;
        b /= scale;
        c /= scale;
        float3 cofactor = cross(b, c);
        float det = dot(a, cofactor);
        if (abs(det) > 1e-8 && isfinite(det)) {
            float3 n = float3(dot(cofactor, srcNormal), dot(cross(c, a), srcNormal),
                              dot(cross(a, b), srcNormal));
            float len2 = dot(n, n);
            if (len2 > 1e-20 && isfinite(len2))
                return n * ((det < 0 ? -1.0 : 1.0) * rsqrt(len2));
        }
    }
    float srcLen2 = dot(srcNormal, srcNormal);
    if (srcLen2 > 1e-20 && isfinite(srcLen2))
        return srcNormal * rsqrt(srcLen2);
    return float3(0, 1, 0);
}

[numthreads(64, 1, 1)]
void main(uint3 id : SV_DispatchThreadID) {
    uint count, stride;
    SkinSource.GetDimensions(count, stride);
    if (id.x >= count)
        return;
    PackedVertex src = SkinSource[id.x];
    Vertex result;
    result.a = src.a;
    result.b = src.b;
    if (any(src.weights0 > 0) || any(src.weights1 > 0)) {
        float4 row0 = 0, row1 = 0, row2 = 0;
        [unroll] for (uint i = 0; i < 8; ++i) {
            uint lane = i & 3u;
            float weight = i < 4 ? src.weights0[lane] : src.weights1[lane];
            if (weight > 0) {
                uint packedId = src.joints[lane];
                uint jointId = i < 4 ? (packedId & 0xffffu) : (packedId >> 16);
                Joint bone = SkinPalette[jointId];
                row0 += weight * bone.row0;
                row1 += weight * bone.row1;
                row2 += weight * bone.row2;
            }
        }
        float4 p = float4(src.a.xyz, 1);
        result.a.xyz = float3(dot(row0, p), dot(row1, p), dot(row2, p));
        result.b.yzw = deform_normal(row0.xyz, row1.xyz, row2.xyz, src.b.yzw);
    }
#ifdef SHINKOU_DX11_RAW_VERTEX
    SkinOutput.Store4(id.x * 32, asuint(result.a));
    SkinOutput.Store4(id.x * 32 + 16, asuint(result.b));
#else
    SkinOutput[id.x] = result;
#endif
}
