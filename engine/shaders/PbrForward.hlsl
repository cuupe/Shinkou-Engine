#ifdef SHINKOU_PBR_LAYERED_OPAQUE
#define SHINKOU_PBR_LAYERED 1
#endif
#if defined(SHINKOU_PBR_SURFACE) || defined(SHINKOU_PBR_LAYERED_SURFACE) || defined(SHINKOU_PBR_LAYERED_AUX_SURFACE)
#define SHINKOU_SURFACE_OUTPUT 1
#if defined(SHINKOU_PBR_LAYERED_AUX_SURFACE)
#define SHINKOU_PBR_LAYERED_AUX 1
#elif defined(SHINKOU_PBR_LAYERED_SURFACE)
#define SHINKOU_PBR_LAYERED 1
#else
#define SHINKOU_PBR_FRAGMENT 1
#endif
#endif
#if defined(SHINKOU_PBR_LAYERED_COVERAGE) || defined(SHINKOU_PBR_LAYERED_AUX_COVERAGE)
#define SHINKOU_PBR_COVERAGE 1
#endif
#if defined(SHINKOU_PBR_LAYERED_AUX) || defined(SHINKOU_PBR_LAYERED_AUX_COVERAGE)
#define SHINKOU_AUX_MAP 1
#ifdef SHINKOU_SPIRV
[[vk::binding(15,0)]] Texture2D LayerMap;
#endif
#endif
#if defined(SHINKOU_AUX_MAP) || defined(SHINKOU_PBR_LAYERED) || defined(SHINKOU_PBR_LAYERED_COVERAGE)
#define SHINKOU_LAYERED 1
#define SHINKOU_FORWARD_PARAMETERS float4 layers; float4 scatter; float4 optics; float4 mapST; float4 probeCenter[4]; float4 probeExtent[4];
#endif
#include "ForwardCommon.hlsli"
#ifdef SHINKOU_FORWARD_SURFACE
#ifdef SHINKOU_LAYERED
float3 probe_radiance(float3 pos, float3 r, float lod) {
    if (optics.w<.5)
        return PrefilteredEnvironment.SampleLevel(MaterialSampler,environment_uv(r),lod).rgb;
    uint w,h;
    PrefilteredEnvironment.GetDimensions(w,h);
    float cell=w/optics.w;
    lod=min(lod,max(0.,floor(log2(cell))-1));
    float3 sum=0;
    float total=0;
    float3 inv=(step(0,r)*2-1)/max(abs(r),1e-5);
    [loop] for (uint i=0; i<(uint)optics.w; ++i) {
        float3 p=pos-probeCenter[i].xyz, e=probeExtent[i].xyz;
        float3 margin=e-abs(p);
        float weight=saturate(min(margin.x,min(margin.y,margin.z))/probeCenter[i].w);
        if (weight<=0) continue;
        float3 exits=max((-e-p)*inv,(e-p)*inv);
        float3 hit=p+r*min(exits.x,min(exits.y,exits.z));
        float2 uv=environment_uv(normalize(hit+1e-8));
        float pad=.5*exp2(ceil(lod))/cell;
        uv.x=(i+clamp(uv.x,pad,1-pad))/optics.w;
        sum+=weight*PrefilteredEnvironment.SampleLevel(MaterialSampler,uv,lod).rgb;
        total+=weight;
    }
    // The global diffuse environment supplies the out-of-box fallback.
    float3 fallback=Irradiance.SampleLevel(MaterialSampler,environment_uv(r),0).rgb;
    return (sum+fallback*saturate(1-total))/max(1,total);
}
float3 layer_tangent(PbrVertex v,float3 n) {
    float3 t=ddx(v.worldPosition)*ddy(v.uv).y-ddy(v.worldPosition)*ddx(v.uv).y;
    t-=n*dot(t,n);
    if (dot(t,t)<1e-16) t=cross(n,abs(n.y)<.99 ? float3(0,1,0) : float3(1,0,0));
    return normalize(t);
}
// A(mu) = a + (1-a)(1-mu)^2. Its cosine-weighted hemispherical mean
// is a + (1-a)/6. The normalized direct lobe integrates to the same
// view-dependent reflectance used for diffuse irradiance under white light.
float fabric_response(float cosine,float a) {
    float edge=1-cosine;
    return a+(1-a)*edge*edge;
}
struct LayerWeights {
    float3 fabric;
    float coat,base;
};
LayerWeights layer_weights(float nv) {
    LayerWeights w;
    float a=probeExtent[3].w;
    w.fabric=float3(probeExtent[0].w,probeExtent[1].w,probeExtent[2].w)*fabric_response(nv,a);
    float below=1-max(w.fabric.r,max(w.fabric.g,w.fabric.b));
    // The same rough Schlick approximation sets the coat energy for GGX
    // lights and prefiltered reflections. Evaluate it once per fragment.
    float coat=.04+(max(.04,1-layers.y)-.04)*pow(1-nv,5);
    w.coat=below*layers.x*coat;
    w.base=below-w.coat;
    return w;
}
float3 layer_direct(float3 albedo,float3 f0,float diffuseWeight,float rough,float3 n,float3 t,
                    float3 v,float3 l,float3 energy,LayerWeights w) {
    float3 h=normalize(v+l+1e-8);
    float nv=max(saturate(dot(n,v)),1e-4), nl=saturate(dot(n,l)), nh=saturate(dot(n,h));
    float vh=saturate(dot(v,h));
    float3 b=cross(n,t);
    float aspect=sqrt(1-.9*abs(layers.z));
    float2 a=max(.0025,rough*rough*float2(1/aspect,aspect));
    if(layers.z<0) a=a.yx;
    float2 ht=float2(dot(h,t),dot(h,b))/a;
    float q=dot(ht,ht)+nh*nh;
    float d=1/max(1e-9,SHINKOU_PI*a.x*a.y*q*q);
    float gv=nl*length(float3(a*float2(dot(v,t),dot(v,b)),nv));
    float gl=nv*length(float3(a*float2(dot(l,t),dot(l,b)),nl));
    float3 f=shinkou_fresnel(vh,f0);
#ifdef SHINKOU_AUX_MAP
    if (optics.x>0 && optics.y==1 && !any(f0)) f=0;
#endif
    // Single-scattering thin-surface approximation. Keep the specular lobe sharp.
    float wrap=.35*scatter.w;
    float wrapped=saturate((dot(n,l)+wrap)/(1+wrap))/(1+wrap);
    float back=saturate(-dot(n,l))*pow(saturate(dot(v,-l)),4)*(1-scatter.w);
    float3 diffusion=lerp(nl.xxx,wrapped.xxx+scatter.rgb*back,layers.w);
    float3 base=w.base*((1-f)*diffuseWeight*albedo*diffusion/SHINKOU_PI + f*d*.5*nl/max(1e-5,gv+gl));
    if (probeExtent[3].w>0) {
        float a0=probeExtent[3].w;
        base+=w.fabric*(fabric_response(nl,a0)*nl/(SHINKOU_PI*(a0+(1-a0)/6)));
    }
    if (w.coat>0) {
        float ac=max(.0025,layers.y*layers.y);
        float dc=nh*nh*(ac*ac-1)+1;
        float vc=.5/max(1e-5,nl*sqrt(nv*nv*(1-ac*ac)+ac*ac)+nv*sqrt(nl*nl*(1-ac*ac)+ac*ac));
        base+=w.coat*ac*ac*vc*nl/max(1e-10,SHINKOU_PI*dc*dc);
    }
    return base*energy;
}
#ifdef SHINKOU_AUX_MAP
// One opaque snapshot, no per-object copy or ray march. Blend to probes at
// the image boundary. Without IBL use the unshifted background at this pixel.
float3 slab_radiance(PbrVertex input,float3 v,float3 n,float rough) {
    float3 r=refract(-v,n,1/optics.y);
    float path=scatter.w/max(abs(dot(n,r)),1e-4);
    float4 p=mul(viewProjection,float4(input.worldPosition+r*path,1));
    uint w,h;
    LayerMap.GetDimensions(w,h);
    float2 size=float2(w,h);
    float2 uv=p.xy/max(p.w,1e-5)*float2(.5,-.5)+.5;
    float2 margin=min(uv,1-uv)*size;
    float onScreen=p.w>1e-5 ? saturate(.5*min(margin.x,margin.y)) : 0;
    float3 transmitted=0;
    [branch] if (onScreen>0) {
        float2 pixel=clamp(uv*size-.5,0,size-1);
        int2 a=int2(pixel), b=min(a+1,int2(w-1,h-1));
        float2 f=frac(pixel);
        transmitted=lerp(lerp(LayerMap.Load(int3(a,0)).rgb,LayerMap.Load(int3(b.x,a.y,0)).rgb,f.x),
                         lerp(LayerMap.Load(int3(a.x,b.y,0)).rgb,LayerMap.Load(int3(b,0)).rgb,f.x),f.y);
    }
    [branch] if (onScreen<1) {
        float3 fallback;
        if (ibl.w>.5)
            fallback=probe_radiance(input.worldPosition,r,rough*ibl.z)*ibl.x;
        else
            fallback=LayerMap.Load(int3(clamp(input.position.xy,0,size-1),0)).rgb;
        transmitted=lerp(fallback,transmitted,onScreen);
    }
    return transmitted*exp(-mapST.xyz*path);
}
#endif
#endif
float4 shade_forward(PbrVertex input, float4 sampled, float3 albedo, float3 normal,
                     float3 viewDirection, uint count) {
    float3 color=0;
#ifdef SHINKOU_LAYERED
    if (optics.x>0 && dot(normal,viewDirection)<0) normal=-normal;
    float3 tangent=layer_tangent(input,normal);
    bool wrappedLighting=layers.w>0;
#else
    bool wrappedLighting=false;
#endif
    float4 mr=1;
#ifdef SHINKOU_PBR_LAYERED_OPAQUE
    [branch] if (flags.y>=0)
#endif
        mr=MetallicRoughness.SampleBias(MaterialSampler,input.uv,lightingParameters.y);
    float metallic=saturate(emissiveMetallic.w*mr.b);
    float roughness=clamp(surface.x*mr.g,0.04,1);
#ifdef SHINKOU_SURFACE_OUTPUT
    shinkouSurface.zw=float2(roughness,metallic);
#endif
#ifdef SHINKOU_LAYERED
    float nv=saturate(dot(normal,viewDirection));
    LayerWeights weights=layer_weights(nv);
    float dielectric=optics.x>0 ? mapST.w : .04;
    float3 f0=lerp(dielectric.xxx,albedo,metallic);
    float diffuseWeight=(1-metallic)*(1-optics.x);
#ifdef SHINKOU_AUX_MAP
    float3 transmittance=optics.y==1 ? 1 : 1-shinkou_fresnel(nv,dielectric.xxx);
#endif
#endif
#ifndef SHINKOU_LINEAR_LIGHTS
    LightMask mask = surface_light_mask(input.worldPosition,count);
#endif
    [loop] for (uint index=0;index<count;++index) {
#ifndef SHINKOU_LINEAR_LIGHTS
        index = next_light(mask,index);
        if (index>=count) break;
#endif
        LightData light=lights[index];
        float3 direction=-light.direction.xyz;
        float attenuation=1;
        if (light.position.w>0.5) {
            float3 delta=light.position.xyz-input.worldPosition;
            float distanceSquared=max(dot(delta,delta),1e-4);
            float range=max(light.parameters.x,0.001);
            if (distanceSquared>=range*range || (!wrappedLighting && dot(delta,normal)<=0)) continue;
            direction=delta*rsqrt(distanceSquared);
            float ratio=distanceSquared/(range*range);
            float rangeWeight=1-ratio*ratio;
            attenuation=rangeWeight*rangeWeight/distanceSquared;
            if (light.position.w>1.5) {
                float outer=cos(light.direction.w*SHINKOU_PI*0.5);
                float inner=cos(light.parameters.y*SHINKOU_PI*0.5);
                attenuation*=smoothstep(outer,max(inner,outer+1e-4),dot(-direction,normalize(light.direction.xyz)));
            }
        }
        if (attenuation<=0 || (!wrappedLighting && light.position.w<.5 && dot(direction,normal)<=0)) continue;
        if (light.position.w>.5 && light.parameters.z>.5) {
            uint slot=spot_slot(index);
            if (light.position.w<1.5) slot+=cube_face(-direction);
            attenuation*=spot_visibility(slot,input.worldPosition,1-saturate(dot(normal,direction)));
        }
        else if (light.position.w<.5)
            attenuation*=shadow_visibility(index,input.worldPosition,normal,normalize(direction));
#ifdef SHINKOU_LAYERED
        color+=layer_direct(albedo,f0,diffuseWeight,roughness,normal,tangent,viewDirection,normalize(direction),
            light.colorIntensity.rgb*light.colorIntensity.w*attenuation,weights);
#else
        color+=shinkou_pbr_direct(albedo,metallic,roughness,normal,viewDirection,normalize(direction),
            light.colorIntensity.rgb*light.colorIntensity.w*attenuation);
#endif
    }
    float ao=1;
#ifdef SHINKOU_PBR_LAYERED_OPAQUE
    [branch] if (flags.y>=-1)
#endif
        ao=lerp(1,Occlusion.SampleBias(MaterialSampler,input.uv,lightingParameters.y).r,surface.z);
    if (ibl.w>0.5) {
#ifndef SHINKOU_LAYERED
        float nv=saturate(dot(normal,viewDirection));
        float3 f0=lerp(0.04.xxx,albedo,metallic);
#endif
        float3 fresnel=f0+(max((1-roughness).xxx,f0)-f0)*pow(1-nv,5);
        float3 irradiance=Irradiance.SampleLevel(MaterialSampler,environment_uv(normal),0).rgb;
        float2 brdf=BrdfLut.SampleLevel(MaterialSampler,float2(nv,roughness),0).rg;
#ifdef SHINKOU_LAYERED
        float3 reflected=reflect(-viewDirection,normal);
        float3 specular=probe_radiance(input.worldPosition,reflected,roughness*ibl.z);
        float3 specWeight=saturate(fresnel*brdf.x+brdf.y);
#ifdef SHINKOU_AUX_MAP
        if (optics.x>0 && optics.y==1 && !any(f0)) specWeight=0;
        transmittance=1-specWeight;
#endif
        float3 coatEnv=0;
        [branch] if (weights.coat>0)
            coatEnv=probe_radiance(input.worldPosition,reflected,layers.y*ibl.z);
        float3 base=(1-specWeight)*diffuseWeight*irradiance*albedo+specular*specWeight;
        color+=(weights.base*base+weights.fabric*irradiance+weights.coat*coatEnv)*ibl.x*ao;
#else
        float3 diffuse=irradiance*albedo;
        float3 specular=PrefilteredEnvironment.SampleLevel(MaterialSampler,environment_uv(reflect(-viewDirection,normal)),roughness*ibl.z).rgb;
        color+=((1-fresnel)*(1-metallic)*diffuse+specular*(fresnel*brdf.x+brdf.y))*ibl.x*ao;
#endif
    } else {
#ifdef SHINKOU_LAYERED
        color+=(weights.base*diffuseWeight*albedo+weights.fabric)*.03*ao;
#else
        color+=albedo*0.03*(1-metallic)*ao;
#endif
    }
#ifdef SHINKOU_AUX_MAP
    if (optics.x>0) {
        color+=weights.base*optics.x*(1-metallic)*transmittance*albedo*
               slab_radiance(input,viewDirection,normal,roughness);
    } else {
        float3 baked=LayerMap.SampleLevel(MaterialSampler,input.uv*mapST.xy+mapST.zw,0).rgb;
        color+=baked*(weights.base*diffuseWeight*albedo+weights.fabric)*ao;
    }
#endif
    float3 emission=1;
#ifdef SHINKOU_PBR_LAYERED_OPAQUE
    [branch] if (flags.y>=0)
#endif
        emission=Emissive.SampleBias(MaterialSampler,input.uv,lightingParameters.y).rgb;
    emission=(flags.w>.5 ? emission : srgb_to_linear(emission))*emissiveMetallic.rgb;
#ifdef SHINKOU_LAYERED
    emission*=weights.base;
#endif
    color+=emission;
    return float4(max(color,0),sampled.a);
}
#endif
