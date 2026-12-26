// Shared vertex, depth, fog and opaque input contract. A forward fragment
// program defines shade_forward and may append float4 material constants.
#if defined(SHINKOU_PBR_LINEAR_COVERAGE)
#define SHINKOU_PBR_COVERAGE 1
#endif
#if defined(SHINKOU_PBR_LINEAR_FRAGMENT) || defined(SHINKOU_PBR_LINEAR_COVERAGE) || defined(SHINKOU_ANIME_LINEAR)
#define SHINKOU_LINEAR_LIGHTS 1
#endif
#ifdef SHINKOU_SPIRV
#include "Pbr.hlsli"
#define SLOT(n) [[vk::binding(n,0)]]
#else
#define SLOT(n)
#endif
SLOT(2) cbuffer SceneFrame : register(b2) {
    float4x4 viewProjection;
    float4 cameraPositionAndFlags;
    float4 lightingParameters;
};
#ifdef SHINKOU_PBR_FOG
SLOT(3) cbuffer FogCamera : register(b3) {
    float4x4 inverseViewProjection;
    float4 fogGrid; // x = depth sample stride (1 or 2)
};
SLOT(6) Texture2D FogColor : register(t6);
#elif defined(SHINKOU_PBR_TRANSLATION_VERTEX)
#ifdef SHINKOU_SPIRV
SLOT(15) StructuredBuffer<float4> pbrInstances;
#endif
#elif defined(SHINKOU_PBR_INSTANCED_VERTEX)
#ifdef SHINKOU_SPIRV
SLOT(15) StructuredBuffer<float4x4> pbrInstances;
#endif
#else
SLOT(3) cbuffer ObjectFrame : register(b3) { float4x4 model; };
#endif
struct PbrVertex { float4 position:SV_Position; centroid float2 uv:TEXCOORD0; centroid float3 worldPosition:TEXCOORD1; centroid float3 normal:TEXCOORD2; };
#if defined(SHINKOU_PBR_TRANSLATION_VERTEX)
PbrVertex main(float3 position:POSITION,float2 uv:TEXCOORD0,float3 normal:NORMAL,
               uint instance:SV_InstanceID) {
    PbrVertex output;
    output.worldPosition=position+pbrInstances[instance].xyz;
    output.position=mul(viewProjection,float4(output.worldPosition,1));
    output.uv=uv;
    output.normal=normal;
    return output;
}
#elif defined(SHINKOU_PBR_VERTEX) || defined(SHINKOU_PBR_INSTANCED_VERTEX)
#ifdef SHINKOU_PBR_INSTANCED_VERTEX
PbrVertex main(float3 position:POSITION,float2 uv:TEXCOORD0,float3 normal:NORMAL,
               uint instance:SV_InstanceID) {
    float4x4 model=pbrInstances[instance];
#else
PbrVertex main(float3 position:POSITION,float2 uv:TEXCOORD0,float3 normal:NORMAL) {
#endif
    PbrVertex output;
    output.worldPosition=mul(model,float4(position,1)).xyz;
    output.position=mul(viewProjection,float4(output.worldPosition,1)); output.uv=uv;
    // Cofactor transform is proportional to inverse-transpose, including
    // non-uniform scaling; determinant sign preserves mirrored transforms.
    float3 a=float3(model[0][0],model[1][0],model[2][0]);
    float3 b=float3(model[0][1],model[1][1],model[2][1]);
    float3 c=float3(model[0][2],model[1][2],model[2][2]);
    float determinant=dot(a,cross(b,c));
    output.normal=(cross(b,c)*normal.x+cross(c,a)*normal.y+cross(a,b)*normal.z)*sign(determinant);
    return output;
}
#elif defined(SHINKOU_SHADOW_FRAGMENT)
void main() {}
#else
SLOT(0) Texture2D BaseColor : register(t0);
SLOT(1) SamplerState MaterialSampler : register(s1);
SLOT(4) cbuffer MaterialParameters : register(b4) {
    float4 baseColorFactor;
    float4 emissiveMetallic;
    float4 surface;
    float4 ibl;
    float4 flags;
#ifdef SHINKOU_FORWARD_PARAMETERS
    SHINKOU_FORWARD_PARAMETERS
#endif
};
float4 sample_base_color(float2 uv) {
#ifdef SHINKOU_PBR_LAYERED_OPAQUE
    [branch] if (flags.y < 0) return float4(1,1,1,baseColorFactor.a);
#endif
    float4 sampled=BaseColor.SampleBias(MaterialSampler,uv,lightingParameters.y);
    sampled.a*=baseColorFactor.a;
#if !defined(SHINKOU_PBR_COVERAGE) && !defined(SHINKOU_PBR_LAYERED_OPAQUE)
    if (flags.y>0.5) clip(sampled.a-surface.w);
#endif
    return sampled;
}
#ifdef SHINKOU_PBR_MASK_FRAGMENT
void main(PbrVertex input) {
    sample_base_color(input.uv);
}
#else
struct LightData { float4 position; float4 direction; float4 colorIntensity; float4 parameters; };
SLOT(5) StructuredBuffer<LightData> lights : register(t5);
// Mirrors ForwardLightTiles. The first 256 entries are reserved for the
// untouched light array, followed by a tag, angular tiles and optionally
// 64 logarithmic depth masks. Fog needs every depth up to the surface.
struct LightMask {
    uint4 low, high;
    uint remaining, base, bits;
};
uint4 fog_prefix_words(LightData bin) {
    return uint4(frac(bin.position)*256) | (uint4(frac(bin.direction)*256)<<8) |
           (uint4(frac(bin.colorIntensity)*256)<<16) | (uint4(frac(bin.parameters)*256)<<24);
}
LightMask forward_light_mask(float3 world, uint count, bool atSurface) {
    LightMask mask = (LightMask)0;
    mask.remaining = ~0u; // Linear scan for ordinary buffers, including old assets.
    [branch] if (count >= 32 && count <= 256) {
        uint capacity, stride;
        lights.GetDimensions(capacity,stride);
        const uint depthBase = 257+16*9;
        [branch] if (capacity == depthBase || capacity == depthBase+64) {
            LightData tag = lights[256];
            // Use a direction, not raster coordinates. This covers jitter,
            // MSAA centroid interpolation and the half-resolution fog pass.
            float4 clip = mul(viewProjection,float4(world-cameraPositionAndFlags.xyz,0));
            [branch] if (all(tag.position == float4(16,9,count,-1)) && clip.w > 1e-5 &&
                         all(abs(clip.xy) <= clip.w)) {
                uint2 cell = min(uint2((clip.xy/clip.w*.5+.5)*float2(16,9)),uint2(15,8));
                LightData tile = lights[257+cell.y*16+cell.x];
                mask.low = uint4(tile.position) | (uint4(tile.direction)<<16);
                mask.high = uint4(tile.colorIntensity) | (uint4(tile.parameters)<<16);
                [branch] if (capacity == depthBase+64 &&
                             all(tag.direction.zw == float2(64,1)) &&
                             tag.direction.x > 0 && tag.direction.x <= 64 && abs(tag.direction.y) < 4096) {
                    // Match the CPU's projection of each sphere onto row 3.
                    float z = log2(clip.w)*tag.direction.x + tag.direction.y;
                    uint layer = uint(clamp(z,0.,63.));
                    if (atSurface) {
                        LightData bin = lights[depthBase + layer];
                        mask.low &= uint4(bin.position) | (uint4(bin.direction)<<16);
                        mask.high &= uint4(bin.colorIntensity) | (uint4(bin.parameters)<<16);
                    } else if (tag.colorIntensity.y == 32 && layer < tag.colorIntensity.x) {
                        // All layers through this pair, including nearby
                        // emitters that do not touch the visible fragment.
                        uint pair = depthBase + (layer & ~1u);
                        mask.low &= fog_prefix_words(lights[pair]);
                        mask.high &= fog_prefix_words(lights[pair+1]);
                    }
                }
                mask.remaining = dot(uint4(mask.low!=0),uint4(1,2,4,8)) |
                                 dot(uint4(mask.high!=0),uint4(16,32,64,128));
            }
        }
    }
    return mask;
}
LightMask light_mask(float3 world, uint count) {
    return forward_light_mask(world, count, false);
}
LightMask surface_light_mask(float3 world, uint count) {
    return forward_light_mask(world, count, true);
}
// Visit original indices in order, preserving both floating-point accumulation
// order and the directional/spot shadow slot lookup.
uint next_light(inout LightMask mask, uint cursor) {
    if (mask.remaining == ~0u) return cursor;
    if (!mask.bits) {
        if (!mask.remaining) return 256;
        uint i = firstbitlow(mask.remaining);
        mask.remaining &= mask.remaining-1;
        mask.base = i*32;
        mask.bits = i < 4 ? mask.low[i&3] : mask.high[i&3];
    }
    uint index = mask.base + firstbitlow(mask.bits);
    mask.bits &= mask.bits-1;
    return index;
}
#ifndef SHINKOU_PBR_FOG
SLOT(6) Texture2D NormalMap : register(t6);
#endif
SLOT(7) Texture2D MetallicRoughness : register(t7);
SLOT(8) Texture2D Occlusion : register(t8);
SLOT(9) Texture2D Emissive : register(t9);
SLOT(10) Texture2D Irradiance : register(t10);
SLOT(11) Texture2D PrefilteredEnvironment : register(t11);
SLOT(12) Texture2D BrdfLut : register(t12);
SLOT(14) Texture2D ShadowAtlas : register(t14);
#define SHINKOU_SHADOW_TILES 24
SLOT(13) cbuffer ShadowFrame : register(b13) {
    float4x4 shadowViewProjection[SHINKOU_SHADOW_TILES];
    float4 shadowAtlasRect[SHINKOU_SHADOW_TILES];
    float4 shadowDistances[SHINKOU_SHADOW_TILES];
    float4 shadowCameraPosition;
    float4 shadowCameraForward;
    float4 shadowSettings;
    uint4 shadowLocalSlots[16];
};
uint spot_slot(uint lightIndex) {
    if (lightIndex<256) {
        uint packed = shadowLocalSlots[lightIndex>>4][(lightIndex>>2)&3];
        uint slot = (packed >> (8*(lightIndex&3))) & 255;
        return slot ? slot-1 : SHINKOU_SHADOW_TILES;
    }
    [loop] for (uint s=(uint)shadowSettings.x; s<min((uint)SHINKOU_SHADOW_TILES,(uint)shadowCameraForward.w); ++s)
        if (shadowDistances[s].z == float(lightIndex+1)) return s;
    return SHINKOU_SHADOW_TILES;
}
// Face order matches layout_shadows: +X -X +Y -Y +Z -Z.
uint cube_face(float3 delta) {
    float3 a = abs(delta);
    return (a.x>=a.y && a.x>=a.z) ? (delta.x>=0 ? 0 : 1) :
           (a.y>=a.z ? (delta.y>=0 ? 2 : 3) : (delta.z>=0 ? 4 : 5));
}
// Fetch all four depths in one transaction. The coordinate is the
// intersection of the four texels, clamped to the interior of one tile.
// Swizzle the gather footprint into top-left to bottom-right row order.
float4 shadow_block(float2 origin, float2 stepUV, float4 rect, float depth, float invWidth) {
    float2 uv=clamp(origin,rect.xy+stepUV,rect.xy+rect.zw-stepUV);
    float4 z=ShadowAtlas.GatherRed(MaterialSampler,uv).wzxy;
    return saturate(.5+(z-depth)*invWidth);
}
float spot_projected(uint slot,float4 p,float slope,bool fog) {
    float3 ndc = p.xyz/max(p.w,1e-6);
    if (p.w<=0 || any(abs(ndc.xy)>1) || ndc.z<0 || ndc.z>1) return 1;
    float4 rect = shadowAtlasRect[slot];
    float texel = shadowSettings.z;
    float2 uv = (ndc.xy*float2(.5,-.5)+.5)*rect.zw+rect.xy;
    // A constant projected-depth offset would erase contact shadows far
    // down a cone. Scale it with the perspective depth derivative.
    float footprint = texel/max(rect.z,texel);
    float zScale = shadowDistances[slot].x/p.w;
    float bias = max(2e-6,(shadowSettings.y+footprint*(.6+3*slope))*zScale);
    float depth = ndc.z-bias;
    float width = max(2e-6,footprint*zScale*(fog ? 2.04 : .68));
    // Projection and filtering share the same normalized tile. Clamp
    // before computing the bilinear weights so the atlas edge is stable.
    float2 stepUV=texel*float2(1,rect.w/rect.z);
    if (rect.z<2*texel)
        return saturate(.5+(ShadowAtlas.Load(int3(int2(rect.xy/stepUV+.5),0)).r-depth)/width);
    float2 cell=clamp(uv,rect.xy+stepUV,rect.xy+rect.zw-stepUV)/stepUV-.5;
    float2 f=frac(cell);
    float4 cover=shadow_block((floor(cell)+1)*stepUV,stepUV,rect,depth,1/width);
    return lerp(lerp(cover.x,cover.y,f.x),lerp(cover.z,cover.w,f.x),f.y);
}
float spot_visibility(uint slot,float3 world,float slope) {
    if (slot>=SHINKOU_SHADOW_TILES) return 1;
    return spot_projected(slot,mul(shadowViewProjection[slot],float4(world,1)),slope,false);
}
#include "VolumetricFog.hlsli"

#ifdef SHINKOU_PBR_FOG
// Native resolution integrates and composites in one pass. The optional
// half-size field stores scattering and transmittance at even depth pixels.
float4 main(float4 position : SV_Position) : SV_Target {
    uint stride = uint(fogGrid.x);
    uint2 pixel = uint2(position.xy)*stride;
    uint w,h;
    BaseColor.GetDimensions(w,h);
    float z = BaseColor.Load(int3(pixel,0)).r;
    float4 fog = float4(0,0,0,1);
    [branch] if (z < 1) {
        float2 uv = (float2(pixel)+.5)/float2(w,h);
        float4 p = mul(inverseViewProjection,float4(uv*float2(2,-2)+float2(-1,1),z,1));
        if (abs(p.w)>1e-8)
            fog = fog_integral(p.xyz/p.w,(uint)lightingParameters.x);
    }
    if (stride == 2) return fog;
    float4 surfaceColor = FogColor.Load(int3(pixel,0));
    return float4(surfaceColor.rgb*fog.a+fog.rgb,surfaceColor.a);
}
#else
float shadow_visibility(uint lightIndex,float3 worldPosition,float3 normal,float3 lightDirection) {
    uint count=min(8u,(uint)shadowSettings.x);
    if (count==0 || lightIndex!=(uint)shadowSettings.w) return 1;
    float cameraDepth=dot(worldPosition-shadowCameraPosition.xyz,shadowCameraForward.xyz);
    uint cascade=0;
    while (cascade<count && cameraDepth>shadowDistances[cascade].y) ++cascade;
    if (cascade==count || cameraDepth<shadowDistances[cascade].x) return 1;
    float4 position=mul(shadowViewProjection[cascade],float4(worldPosition,1));
    float3 ndc=position.xyz/max(abs(position.w),1e-6);
    if (position.w<=0 || any(abs(ndc.xy)>1) || ndc.z<0 || ndc.z>1) return 1;
    float4 rect=shadowAtlasRect[cascade];
    float2 uv=(ndc.xy*float2(0.5,-0.5)+0.5)*rect.zw+rect.xy;
    // The orthographic volume spans twice as much depth as width.
    // Express the receiver slope and the comparison ramp in texel units.
    float texel=shadowSettings.z;
    float dz=.5*texel/max(texel,rect.z);
    float facing=saturate(dot(normal,lightDirection));
    float slope=min(3.,sqrt(saturate(1-facing*facing))/max(.25,facing));
    float depth=ndc.z-max(shadowSettings.y,.42*dz)-1.48*dz*slope;

    // Filter comparisons, never bilinearly interpolate the depths of
    // unrelated blockers. Integrate a 3-tap tent over the fractional
    // texel displacement. The outer taps go to zero as the kernel shifts.
    float2 stepUV=texel*float2(1,rect.w/rect.z);
    if (rect.z<2*texel)
        return saturate(.5+(ShadowAtlas.Load(int3(int2(rect.xy/stepUV+.5),0)).r-depth)*1.35/dz);
    float2 cell=uv/stepUV-.5;
    float2 f=frac(cell);
    float4 wx=float4(1-f.x,2-f.x,1+f.x,f.x)*.25;
    float4 wy=float4(1-f.y,2-f.y,1+f.y,f.y)*.25;
    float2 base=floor(cell)*stepUV;
    float visibility=0;
    [unroll] for (int y=0;y<4;y+=2) [unroll] for (int x=0;x<4;x+=2) {
        float2 tap=base+float2(x,y)*stepUV;
        float4 weights=float4(wx[x],wx[x+1],wx[x],wx[x+1])*float4(wy[y],wy[y],wy[y+1],wy[y+1]);
        visibility+=dot(weights,shadow_block(tap,stepUV,rect,depth,1.35/dz));
    }
    // A fixed region can end on visible scenery. Fade its outer border.
    float edge=max(abs(ndc.x),abs(ndc.y));
    return lerp(visibility,1,smoothstep(.93,1,edge));
}
float3 srgb_to_linear(float3 color) {
    return lerp(color/12.92,pow((max(color,0)+0.055)/1.055,2.4),step(0.04045.xxx,color));
}
float2 environment_uv(float3 direction) {
    float cs=cos(ibl.y),sn=sin(ibl.y);
    direction.xz=float2(cs*direction.x-sn*direction.z,sn*direction.x+cs*direction.z);
    return float2(atan2(direction.z,direction.x)/(2*SHINKOU_PI)+0.5,acos(clamp(direction.y,-1,1))/SHINKOU_PI);
}
#define SHINKOU_FORWARD_SURFACE 1
#ifdef SHINKOU_SURFACE_OUTPUT
// Only the extra MRT permutation carries normal and material data.
static float4 shinkouSurface = 0;
#endif
float4 shade_forward(PbrVertex input, float4 sampled, float3 albedo, float3 normal,
                     float3 viewDirection, uint count);
#ifdef SHINKOU_PBR_LAYERED_OPAQUE
[earlydepthstencil]
#endif
float4 main(PbrVertex input,bool frontFace:SV_IsFrontFace
#ifdef SHINKOU_SURFACE_OUTPUT
    ,out float4 surfaceData:SV_Target1
#endif
#ifdef SHINKOU_PBR_COVERAGE
            #ifndef SHINKOU_SPIRV
            ,uint incoming:SV_Coverage
#endif
            ,out uint coverage:SV_Coverage
#endif
            ):SV_Target {
    float4 sampled=sample_base_color(input.uv);
#ifdef SHINKOU_PBR_COVERAGE
    // Convert the local alpha slope into a pixel footprint.
    uint samples=min(8u,(uint)flags.y);
    float width=max(.0625,fwidth(sampled.a));
    float fraction=saturate(.5+(sampled.a-surface.w)/width);
    if (sampled.a<=0) fraction=0;
    if (sampled.a>=1) fraction=1;
    uint n=uint(fraction*samples+.5);
    uint mask=(1u<<n)-1u;
    if (samples==4 && n==2) mask=9u;
    if (samples==4 && n==3) mask=11u;
    // Vulkan intersects the fragment SampleMask with raster coverage.
    // glslc aliases input and output SV_Coverage if both are declared.
#ifdef SHINKOU_SPIRV
    coverage=mask;
#else
    coverage=mask & incoming;
#endif
    if (coverage==0u) discard;
#endif
    uint capacity,stride; lights.GetDimensions(capacity,stride);
    uint count=min(capacity,(uint)lightingParameters.x);
    float3 albedo=baseColorFactor.rgb*(flags.z>0.5?srgb_to_linear(sampled.rgb):sampled.rgb);
    float3 normal=dot(input.normal,input.normal)>1e-10?normalize(input.normal):normalize(cross(ddx(input.worldPosition),ddy(input.worldPosition)));
    if (!frontFace) normal=-normal;
    if (flags.x>0.5) {
        float3 dpdx=ddx(input.worldPosition),dpdy=ddy(input.worldPosition);
        float2 duvdx=ddx(input.uv),duvdy=ddy(input.uv);
        float3 tangent=dpdx*duvdy.y-dpdy*duvdx.y;
        tangent=normalize(tangent-normal*dot(tangent,normal)+1e-8);
        float handedness=sign(duvdx.x*duvdy.y-duvdx.y*duvdy.x);
        float3 bitangent=normalize(cross(normal,tangent))*handedness;
        float3 mapped=NormalMap.SampleBias(MaterialSampler,input.uv,lightingParameters.y).xyz*2-1;
        mapped.xy*=surface.y;
        normal=normalize(tangent*mapped.x+bitangent*mapped.y+normal*mapped.z);
    }
    float3 viewDirection=normalize(cameraPositionAndFlags.xyz-input.worldPosition+1e-8);
    float4 result=shade_forward(input,sampled,albedo,normal,viewDirection,count);
#ifdef SHINKOU_SURFACE_OUTPUT
    float2 oct = normal.xy/max(1e-6,dot(abs(normal),1.0.xxx));
    if (normal.z<0) oct=(1-abs(oct.yx))*(step(0,oct)*2-1);
    surfaceData=float4(oct*.5+.5,shinkouSurface.zw);
#endif
    result.rgb=local_fog(result.rgb,input.worldPosition,count);
#ifdef SHINKOU_LAYERED
    if (optics.z>.5) {
        // Optical depth is additive. The resolve reconstructs product(1-alpha).
        float tau=-log2(max(1-saturate(result.a),1./65536));
        return float4(result.rgb*tau,tau);
    }
#endif
    return result;
}
#endif
#endif
#endif
