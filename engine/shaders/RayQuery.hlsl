struct RayInput { float3 origin; float tMin; float3 direction; float tMax; };
struct Hit { float t; float u; float v; uint primitiveId; };
#ifdef SHINKOU_SPIRV
[[vk::binding(0,0)]] RaytracingAccelerationStructure Scene;
[[vk::binding(1,0)]] StructuredBuffer<RayInput> Rays;
[[vk::binding(2,0)]] RWStructuredBuffer<Hit> Results;
struct Params { uint count; };
[[vk::push_constant]] Params constants;
#define rayCount constants.count
#else
RaytracingAccelerationStructure Scene : register(t0);
StructuredBuffer<RayInput> Rays : register(t1);
RWStructuredBuffer<Hit> Results : register(u0);
cbuffer Params : register(b0) { uint rayCount; };
#endif

[numthreads(64,1,1)]
void main(uint3 thread : SV_DispatchThreadID) {
    uint i = thread.x;
    if (i >= rayCount) return;
    RayInput r = Rays[i];
    RayDesc ray;
    ray.Origin=r.origin; ray.Direction=r.direction;
    ray.TMin=r.tMin; ray.TMax=r.tMax;
    RayQuery<RAY_FLAG_FORCE_OPAQUE> q;
    q.TraceRayInline(Scene, RAY_FLAG_NONE, 0xff, ray);
    while(q.Proceed()) {}
    Hit hit = { -1, 0, 0, 0xffffffffu };
    if (q.CommittedStatus() == COMMITTED_TRIANGLE_HIT) {
        float2 bary = q.CommittedTriangleBarycentrics();
        hit.t=q.CommittedRayT(); hit.u=bary.x; hit.v=bary.y;
        hit.primitiveId=q.CommittedPrimitiveIndex();
    }
    Results[i]=hit;
}
