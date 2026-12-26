// Real-time, single-bounce DXR / Vulkan lighting. Outputs a linear HDR contribution
// and primary view depth for the renderer's depth-aware composite.
struct Vertex { float3 p; float2 uv; float3 n; };
struct Surface { float4 base; float3 glow; float roughness; float indirectScale; uint tile; float cutoff; float metal; };
struct Light { float4 position, direction, color, params; };
#ifdef SHINKOU_SPIRV
// Preserve the engine's 32-byte vertex and 12-byte triangle layouts without
// requiring scalarBlockLayout or relying on float3 array packing.
[[vk::binding(0,0)]] RaytracingAccelerationStructure world;
[[vk::binding(1,0)]] StructuredBuffer<float4> vertexWords;
[[vk::binding(2,0)]] StructuredBuffer<uint> indexWords;
[[vk::binding(3,0)]] StructuredBuffer<uint2> drawRanges;
[[vk::binding(4,0)]] StructuredBuffer<Surface> materials;
[[vk::binding(5,0)]] StructuredBuffer<uint> texels;
[[vk::binding(6,0)]] StructuredBuffer<Light> lights;
[[vk::binding(7,0)]] RWStructuredBuffer<uint2> output;
uint3 triangleIds(uint i) { return uint3(indexWords[i*3],indexWords[i*3+1],indexWords[i*3+2]); }
Vertex loadVertex(uint i) {
    float4 a=vertexWords[i*2], b=vertexWords[i*2+1];
    Vertex v={a.xyz, float2(a.w,b.x), b.yzw};
    return v;
}
struct Pass { uint build; };
[[vk::push_constant]] Pass lightingPass;
#define buildProbes lightingPass.build
[[vk::binding(8,0)]] cbuffer Camera {
#else
RaytracingAccelerationStructure world : register(t0);
StructuredBuffer<Vertex> vertices : register(t1);
StructuredBuffer<uint3> indices : register(t2);
StructuredBuffer<uint2> drawRanges : register(t3);
StructuredBuffer<Surface> materials : register(t4);
StructuredBuffer<uint> texels : register(t5);
StructuredBuffer<Light> lights : register(t6);
RWStructuredBuffer<uint2> output : register(u0);
uint3 triangleIds(uint i) { return indices[i]; }
Vertex loadVertex(uint i) { return vertices[i]; }
cbuffer LightingPass : register(b1) { uint buildProbes; };
cbuffer Camera : register(b0) {
#endif
    float4x4 inverseVP;
    float4x4 view;
    uint2 extent; uint samples; uint lightCount;
    float strength; float bias; float maxDistance; float farPlane;
    float3 sky; float visibilityStrength;
    float3 gridMin; float indirect;
    float3 invStep; uint probeOffset;
    uint materialMask, materialShift; uint2 reservedMaterial;
};
struct Hit { uint tri; float2 bary; float t; uint material; };
static const uint Miss = 0xffffffff;
float4 samplePaint(uint tri, float2 bary, Surface material) {
    if (material.tile == Miss) return material.base;
    uint3 ids = triangleIds(tri);
    float2 uv = loadVertex(ids.x).uv*(1-bary.x-bary.y) + loadVertex(ids.y).uv*bary.x + loadVertex(ids.z).uv*bary.y;
    uint2 ij = min(uint2(frac(uv)*256),255);
    uint rgba = texels[material.tile*65536 + ij.x + ij.y*256];
    float4 color = ((rgba >> uint4(0,8,16,24)) & 255) / 255.;
    return float4(color.rgb*color.rgb,color.a)*material.base;
}
// Each TLAS instance carries its geometry base, including for candidate
// alpha tests. The single-BLAS path has an instance ID of zero.
// Direct ranges use the global geometry index as material. Fragmented ranges append
// per-triangle run IDs at the uint2 offset encoded above the opacity bit.
uint materialIndex(uint geometry, uint2 range, uint tri) {
    uint base = range.y >> 1;
    [branch] if (base != 0)
        return (drawRanges[base + (tri >> 1)][tri & 1] >> materialShift) & materialMask;
    return geometry;
}
Hit trace(float3 p, float3 dir, float limit, bool anyHit) {
    // The scene contains only triangles. Vulkan's primitive culling flag
    // would require a separate optional device feature.
#ifdef SHINKOU_RAY_ALL_OPAQUE
#ifdef SHINKOU_SPIRV
    RayQuery<RAY_FLAG_FORCE_OPAQUE> q;
#else
    RayQuery<RAY_FLAG_FORCE_OPAQUE | RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES> q;
#endif
#elif defined(SHINKOU_SPIRV)
    RayQuery<RAY_FLAG_NONE> q;
#else
    RayQuery<RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES> q;
#endif
    RayDesc ray;
    ray.Origin=p; ray.Direction=dir; ray.TMin=0; ray.TMax=limit;
    q.TraceRayInline(world,anyHit ? RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH : 0,255,ray);
    #ifdef SHINKOU_RAY_ALL_OPAQUE
    // Only opaque triangles are submitted to this permutation. No
    // candidate can yield to the shader before traversal completes.
    q.Proceed();
#else
    while (q.Proceed()) {
        if (q.CandidateType() == CANDIDATE_NON_OPAQUE_TRIANGLE) {
            uint id = q.CandidateInstanceID() + q.CandidateGeometryIndex();
            uint2 range = drawRanges[id];
            uint tri = range.x + q.CandidatePrimitiveIndex();
            Surface mat = materials[materialIndex(id,range,tri)];
            if (mat.cutoff <= 0 || samplePaint(tri,q.CandidateTriangleBarycentrics(),mat).a >= mat.cutoff)
                q.CommitNonOpaqueTriangleHit();
        }
    }
#endif
    Hit hit = {Miss,float2(0,0),0,0};
    if (q.CommittedStatus() == COMMITTED_TRIANGLE_HIT) {
        // A visibility ray needs the hit bit only, after candidate alpha tests.
        if (anyHit) {
            hit.tri = 0;
            return hit;
        }
        uint id = q.CommittedInstanceID() + q.CommittedGeometryIndex();
        uint2 range = drawRanges[id];
        hit.tri = range.x + q.CommittedPrimitiveIndex();
        hit.material = materialIndex(id,range,hit.tri);
        hit.bary = q.CommittedTriangleBarycentrics();
        hit.t = q.CommittedRayT();
    }
    return hit;
}
float3 facing(Hit hit, float3 ray) {
    uint3 ids = triangleIds(hit.tri);
    float3 n = loadVertex(ids.x).n*(1-hit.bary.x-hit.bary.y)+
               loadVertex(ids.y).n*hit.bary.x+loadVertex(ids.z).n*hit.bary.y;
    [branch] if (dot(n,n)<1e-10) {
        float3 a = loadVertex(ids.x).p;
        n = cross(loadVertex(ids.y).p-a,loadVertex(ids.z).p-a);
    }
    n = normalize(n+1e-12);
    return dot(ray,n) > 0 ? -n : n;
}
float3 radiance(Light l, float3 p, out float3 L, out float distance) {
    L = -l.direction.xyz;
    distance = maxDistance;
    float attenuation = 1;
    if (l.position.w > .5) {
        float3 d = l.position.xyz-p;
        float d2 = max(.0001,dot(d,d));
        distance = sqrt(d2);
        L = d/distance;
        float ratio = saturate(d2*l.params.z); // inverse squared range
        float f = 1-ratio*ratio;
        attenuation = f*f/d2;
        if (l.position.w > 1.5) {
            attenuation *= smoothstep(l.direction.w,l.params.y,dot(-L,l.direction.xyz));
        }
    }
    return max(l.color.rgb*l.color.w*attenuation,0);
}
// The count is the unsuffixed light count. RayLightBins appends a tag and
// (for sparse distributions) three sets of 64 conservative world-space bins.
struct RayLightMask {
    uint4 low, high;
    uint remaining, base, bits;
};
RayLightMask ray_light_mask(float3 p) {
    RayLightMask mask = (RayLightMask)0;
    mask.remaining = ~0u;
    [branch] if (lightCount >= 32 && lightCount <= 256) {
        Light tag = lights[lightCount];
        [branch] if (tag.direction.x > 0) {
            uint3 cell = uint3(clamp((p-tag.position.xyz)*tag.direction.xyz,0.,63.));
            uint first = lightCount+1;
            Light x = lights[first+cell.x];
            Light y = lights[first+64+cell.y];
            Light z = lights[first+128+cell.z];
            mask.low = asuint(x.position) & asuint(y.position) & asuint(z.position);
            mask.high = asuint(x.direction) & asuint(y.direction) & asuint(z.direction);
            // Skip empty words without a divergent loop over all eight.
            mask.remaining = dot(uint4(mask.low!=0),uint4(1,2,4,8)) |
                             dot(uint4(mask.high!=0),uint4(16,32,64,128));
        }
    }
    return mask;
}
// Keep light accumulation and tie breaking in the original order.
uint next_ray_light(inout RayLightMask mask, uint cursor) {
    if (mask.remaining == ~0u) return cursor;
    if (!mask.bits) {
        if (!mask.remaining) return 256;
        uint word = firstbitlow(mask.remaining);
        mask.remaining &= mask.remaining-1;
        mask.base = word * 32;
        mask.bits = word < 4 ? mask.low[word&3] : mask.high[word&3];
    }
    uint index = mask.base + firstbitlow(mask.bits);
    mask.bits &= mask.bits-1;
    return index;
}
// A group has at most 64 primary hits, so its low byte cannot carry.
groupshared uint hitsAndReflections, visibilityRays;
float3 bounce(float3 origin, float3 dir, bool diffuseProbe) {
    Hit hit = trace(origin,dir,maxDistance,false);
    if (hit.tri == Miss) return sky;
    Surface m = materials[hit.material];
    if (any(m.glow>0)) return m.glow;
    float3 p = origin+hit.t*dir, n = facing(hit,dir);
    float3 albedo = samplePaint(hit.tri,hit.bary,m).rgb;
    float3 direct = diffuseProbe ? 0 : .08;
    RayLightMask candidates = ray_light_mask(p);
    [loop] for (uint i=next_ray_light(candidates,0);i<lightCount;i=next_ray_light(candidates,i+1)) {
        float3 L; float d;
        Light l = lights[i];
        if (l.position.w>.5) {
            float3 offset = l.position.xyz-p;
            if (dot(offset,offset)*l.params.z>=1 || dot(n,offset)<=0) continue;
        }
        float3 power = radiance(l,p,L,d);
        if (diffuseProbe) {
            float nl = saturate(dot(n,L));
            if (nl>0 && any(power>.001) && d>bias &&
                trace(p+n*bias,L,d-bias,true).tri==Miss)
                direct += power*nl*.31831;
            continue;
        }
        // The camera's shadow map cannot represent a reflected point outside
        // its frustum. Test visibility from that point to shadow-casting lights.
        float nl = dot(n,L);
        float weight = saturate(nl)*.31831;
        if (weight<=0 || !any(power>0)) continue;
        if (l.params.w>.5 && d>bias) {
            InterlockedAdd(visibilityRays,1);
            if (trace(p+n*bias,L,min(d-bias,maxDistance),true).tri!=Miss)
                continue;
        }
        direct += power*weight;
    }
    return albedo*direct*(1-m.metal);
}
// First-order spherical harmonics convolved with the Lambert kernel.
// A group samples one world-space point using a stable Fibonacci sphere.
// Four half-floats per channel store the mean and three directional terms.
groupshared float4 coeffR[64], coeffG[64], coeffB[64];
static const uint3 gridSize = uint3(12,8,12);
uint probeAddress(uint3 cell) {
    return probeOffset+3*(cell.x+gridSize.x*(cell.y+gridSize.y*cell.z));
}
uint2 packMoment(float4 m) {
    uint4 bits = f32tof16(clamp(m,-65504,65504));
    return bits.xy | (bits.zw<<16);
}
float4 unpackMoment(uint2 m) {
    return f16tof32(uint4(m & 65535,m>>16));
}
void updateProbe(uint3 cell,uint lane) {
    float z = 1-(lane+.5)/32.;
    float angle = lane*2.39996323;
    float3 dir = float3(sqrt(saturate(1-z*z))*float2(cos(angle),sin(angle)),z);
    float3 origin = gridMin+float3(cell)/invStep;
    float3 c = min(bounce(origin,dir,true),6);
    float4 basis = float4(1,2*dir)/64.;
    coeffR[lane] = c.r*basis;
    coeffG[lane] = c.g*basis;
    coeffB[lane] = c.b*basis;
    [unroll] for (uint stride=32;stride>0;stride>>=1) {
        GroupMemoryBarrierWithGroupSync();
        if (lane<stride) {
            coeffR[lane] += coeffR[lane+stride];
            coeffG[lane] += coeffG[lane+stride];
            coeffB[lane] += coeffB[lane+stride];
        }
    }
    if (!lane) {
        uint a = probeAddress(cell);
        output[a] = packMoment(coeffR[0]);
        output[a+1] = packMoment(coeffG[0]);
        output[a+2] = packMoment(coeffB[0]);
    }
}
float3 indirectLight(float3 p,float3 n) {
    float3 cell = clamp((p-gridMin)*invStep+.26*n,0,float3(gridSize-1));
    uint3 base = min(uint3(cell),gridSize-2);
    float3 f = cell-float3(base);
    float3 result = 0;
    float4 basis = float4(1,n);
    [unroll] for (uint i=0; i<8; ++i) {
        uint3 offset = (i>>uint3(0,1,2)) & 1;
        float3 w = lerp(1-f,f,float3(offset));
        uint a = probeAddress(base+offset);
        float3 v = float3(dot(unpackMoment(output[a]),basis),
                          dot(unpackMoment(output[a+1]),basis),
                          dot(unpackMoment(output[a+2]),basis));
        result += v*(w.x*w.y*w.z);
    }
    return max(result,0)*indirect;
}
float3 unproject(float2 uv,float z) {
    float4 p = mul(inverseVP,float4(uv*float2(2,-2)+float2(-1,1),z,1));
    return p.xyz/p.w;
}
float3 shadePrimary(Hit primary, float3 ray, float3 p, float depth) {
    Surface m = materials[primary.material];
    // Luminous and rough surfaces still occlude rays and contribute depth.
    // Skip fetching their normals if neither lighting term is active.
    bool glossy = m.roughness<.55 && strength>0;
    bool diffuse = indirect>0 && m.metal<1;
    bool emissive = any(m.glow>0);
    InterlockedAdd(hitsAndReflections, 1u + (glossy && !emissive ? samples << 8 : 0u));
    if (emissive || (!diffuse && !glossy && (m.roughness>=.8 || visibilityStrength<=0))) return 0;
    float3 color = 0;
    float3 n = facing(primary,ray);
    float3 origin = p+n*max(bias,depth*1.e-6);
    float nv = saturate(-dot(n,ray));
    float3 albedo = (diffuse || glossy) ? samplePaint(primary.tri,primary.bary,m).rgb : 0;
    if (diffuse) {
        color += indirectLight(p,n)*albedo*(1-m.metal)*m.indirectScale;
    }
    if (glossy) {
        float3 mirror = reflect(ray,n);
        float3 tangent = normalize(cross(mirror,abs(mirror.y)<.95 ? float3(0,1,0) : float3(1,0,0)));
        float3 bitangent = cross(mirror,tangent);
        float3 total=0;
        // Symmetric, frame-stable footprint avoids flickering on thin emitters.
        [loop] for (uint s=0;s<samples;s++) {
            float a = (float(s)+.125)*6.2831853/samples;
            float radius = samples>1 ? .16*m.roughness*m.roughness : 0;
            float3 dir = normalize(mirror+radius*(cos(a)*tangent+sin(a)*bitangent));
            total += bounce(origin,dir,false);
        }
        float3 f0 = lerp(.04.xxx,albedo,m.metal);
        float3 fresnel = lerp(f0,1.xxx,pow(1-nv,5));
        color += total*fresnel*(strength*(1-m.roughness)/samples);
    }
    // One visibility ray for the strongest local specular lobe.
    // The raster pass already accounts for unoccluded diffuse light.
    // A broad diffuse lobe has negligible coherent reflection. Skip
    // the specular visibility search there, preserving direct shading.
    float specularResponse = 1-smoothstep(.36,.8,m.roughness);
    if (visibilityStrength*specularResponse>0) {
        float peak = 0, distance = 0;
        float3 chosen = 0, tint = 0;
        float3 reflectedDir = reflect(ray,n);
        float edge = (1-nv)*(1-nv);
        RayLightMask candidates = ray_light_mask(p);
        [loop] for (uint i=next_ray_light(candidates,0);i<lightCount;i=next_ray_light(candidates,i+1)) {
            Light light = lights[i];
            if (light.position.w<.5) continue;
            float3 offset = light.position.xyz-p;
            if (dot(offset,offset)>=light.params.x*light.params.x || dot(n,offset)<=0) continue;
            float3 L; float d;
            float3 e = radiance(light,p,L,d);
            float gloss = pow(saturate(dot(reflectedDir,L)),28);
            float3 c = e*saturate(dot(n,L))*(edge*.58+gloss*.32)*specularResponse;
            float power = max(c.x,max(c.y,c.z));
            if (power>peak) { peak=power; chosen=L; tint=c; distance=d; }
        }
        if (peak>.008 && distance>bias && distance<=maxDistance) {
            InterlockedAdd(visibilityRays,1);
            Hit blocker = trace(origin,chosen,distance-bias,true);
            if (blocker.tri==Miss)
                color += visibilityStrength*tint/(1+peak);
        }
    }
    return color;
}
[numthreads(8,8,1)]
void main(uint3 tid : SV_DispatchThreadID,uint3 group : SV_GroupID,uint lane : SV_GroupIndex) {
    if (buildProbes) {
        updateProbe(group,lane);
        return;
    }
    if (!lane) hitsAndReflections=visibilityRays=0;
    GroupMemoryBarrierWithGroupSync();
    if (all(tid.xy < extent)) {
        float2 uv = (tid.xy+.5)/extent;
        float3 start = unproject(uv,0);
        float3 ray = normalize(unproject(uv,.5)-start);
        float dz = abs(mul((float3x3)view,ray).z);
        Hit primary = trace(start,ray,farPlane/max(1e-5,dz),false);
        float3 color=0;
        float depth=0;
        if (primary.tri != Miss) {
            float3 p = start + primary.t*ray;
            depth = abs(mul(view,float4(p,1)).z);
            color = shadePrimary(primary,ray,p,depth);
        }
        color = clamp(color,0,65504);
        uint pitch = (extent.x+31u)&~31u;
        output[tid.x+tid.y*pitch]=uint2(f32tof16(color.x)|(f32tof16(color.y)<<16),
                                           f32tof16(color.z)|(f32tof16(min(depth,65504))<<16));
    }
    GroupMemoryBarrierWithGroupSync();
    if (!lane) {
        uint pos = ((extent.x+31u)&~31u)*extent.y + 2*(group.x + group.y*((extent.x+7)/8));
        output[pos]=uint2(hitsAndReflections & 255u,hitsAndReflections >> 8);
        output[pos+1]=uint2(visibilityRays,0);
    }
}
