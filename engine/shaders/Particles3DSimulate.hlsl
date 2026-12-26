#include "Particles3D.hlsli"
SLOT(0) StructuredBuffer<Particle> PreviousParticles : register(t0);
SLOT(1) RWStructuredBuffer<Particle> NextParticles : register(u1);
SLOT(2) Texture2D<float> SceneDepth : register(t2);

float random_signed(inout uint key) {
    key = key * 1664525u + 1013904223u;
    uint x = (key ^ (key >> 16u)) * 2246822519u;
    return float((x ^ (x >> 13u)) >> 8u) * (2.0 / 16777216.0) - 1;
}
float3 random_vector(inout uint key) {
    float x = random_signed(key);
    float y = random_signed(key);
    float z = random_signed(key);
    return float3(x,y,z);
}

void collide(inout float3 p, inout float3 v, float3 n, float distance) {
    float overlap = collision.x - distance;
    if (overlap <= 0) return;
    p += n * overlap;
    float approach = dot(v,n);
    if (approach < 0)
        v = (v - approach * n) * (1 - collision.z) - approach * collision.y * n;
}

// Use the frontmost depth layer. A particle already well behind that layer
// cannot be pulled through a wall. Reject normals at discontinuous silhouettes.
void collide_depth(float3 previous, inout float3 p, inout float3 v, float h) {
    float4 clipPosition = mul(vp, float4(p,1));
    if (clipPosition.w <= 0) return;
    float2 uv = clipPosition.xy / clipPosition.w * float2(.5,-.5) + .5;
    if (any(uv < 0) || any(uv >= 1)) return;
    int2 pixel = int2(uv * viewport.xy);
    float d = SceneDepth.Load(int3(pixel,0));
    if (d >= 1) return;
    float2 centerUV = (float2(pixel)+.5) * viewport.zw;
    float3 center = world_at(centerUV,d);
    float3 n = -forwardAxis.xyz;
    if (all(pixel + 1 < int2(viewport.xy))) {
        float dx = SceneDepth.Load(int3(pixel + int2(1,0),0));
        float dy = SceneDepth.Load(int3(pixel + int2(0,1),0));
        if (max(dx,dy) < 1) {
            float3 a = world_at(centerUV + float2(viewport.z,0),dx) - center;
            float3 b = world_at(centerUV + float2(0,viewport.w),dy) - center;
            float3 c = cross(a,b);
            float len = length(c);
            if (len > 0 && abs(dot(c,forwardAxis.xyz)) > .05 * len) {
                n = c / len;
                if (dot(n,forwardAxis.xyz)>0) n = -n;
            }
        }
    }
    if (dot(previous - center,n) < -collision.x) return;
    float gap = dot(p-center,n);
    if (collision.w > 0) {
        float fade = saturate(1 - (gap-collision.x)/collision.w);
        v -= n * min(dot(v,n),0) * (fade*fade*saturate(h*30));
    }
    collide(p,v,n,gap);
}

[numthreads(64,1,1)]
void main(uint3 id : SV_DispatchThreadID) {
    if (id.x >= counts.x) return;
    Particle item;
    float dt = timeData.x;
    if (id.x < counts.y) {
        item = PreviousParticles[id.x + counts.z];
        item.positionAge.xyz += rebase.xyz;
    } else {
        uint local = id.x - counts.y;
        uint key = settings.x + local;
        float t = 1;
        if (local >= counts.w) {
            dt = clamp(timeData.w - float(local-counts.w) * appearance.x, 0, dt);
            t = timeData.x > 0 ? 1 - dt / timeData.x : 1;
        }
        float3 base = lerp(prevOrigin.xyz, origin.xyz, t);
        item.positionAge = float4(base + random_vector(key)*positionSpread.xyz, 0);
        item.velocityRotation = float4(velocity.xyz + random_vector(key)*velocitySpread.xyz, 0);
        item.blade = float4(lerp(prevBlade.xyz,blade.xyz,t),0);
    }
    float3 p = item.positionAge.xyz;
    float3 v = item.velocityRotation.xyz;
    uint steps = max(1u,min(16u,uint(ceil(dt*60))));
    float h = dt / float(steps);
    [loop] for (uint i=0; i<steps && h>0; ++i) {
        float3 acceleration = accelerationDrag.xyz;
        float3 toField = fieldRadius.xyz - p;
        float r = length(toField);
        if (r>0 && r<fieldRadius.w) {
            float3 direction = toField/r;
            acceleration += (direction * axisAttraction.w +
                cross(direction,axisAttraction.xyz) * noiseSpin.x) * (1-r/fieldRadius.w);
        }
        if (noiseSpin.y>0) {
            float phase = timeData.z - dt + float(i)*h;
            acceleration += noiseSpin.y * sin(p.yzx * noiseSpin.z + float3(phase,phase*2,phase*3));
        }
        v = (v + acceleration*h) / (1 + h*accelerationDrag.w);
        float3 prev = p;
        p += v*h;
        if (any(plane.xyz != 0)) collide(p,v,plane.xyz,dot(p,plane.xyz)-plane.w);
        if (collision.w>=0) collide_depth(prev,p,v,h);
    }
    item.positionAge = float4(p,item.positionAge.w + dt);
    item.velocityRotation = float4(v,item.velocityRotation.w + dt*noiseSpin.w);
    NextParticles[id.x] = item;
}
