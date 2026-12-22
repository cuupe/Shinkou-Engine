#include "ForwardCommon.hlsli"
#ifdef SHINKOU_FORWARD_SURFACE
float4 shade_forward(PbrVertex input, float4 sampled, float3 albedo, float3 normal,
                     float3 viewDirection, uint count) {
    float3 color=0;
    float4 mr=MetallicRoughness.SampleBias(MaterialSampler,input.uv,lightingParameters.y);
    float metallic=saturate(emissiveMetallic.w*mr.b);
    float roughness=clamp(surface.x*mr.g,0.04,1);
    for (uint index=0;index<count;++index) {
        LightData light=lights[index];
        float3 direction=-light.direction.xyz;
        float attenuation=1;
        if (light.position.w>0.5) {
            float3 delta=light.position.xyz-input.worldPosition;
            float distanceSquared=max(dot(delta,delta),1e-4);
            float range=max(light.parameters.x,0.001);
            if (distanceSquared>=range*range || dot(delta,normal)<=0) continue;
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
        if (attenuation<=0 || (light.position.w<.5 && dot(direction,normal)<=0)) continue;
        if (light.position.w>1.5 && light.parameters.z>.5)
            attenuation*=spot_visibility(spot_slot(index),input.worldPosition,1-saturate(dot(normal,direction)));
        else if (light.position.w<.5)
            attenuation*=shadow_visibility(index,input.worldPosition,normal,normalize(direction));
        color+=shinkou_pbr_direct(albedo,metallic,roughness,normal,viewDirection,normalize(direction),
            light.colorIntensity.rgb*light.colorIntensity.w*attenuation);
    }
    float ao=lerp(1,Occlusion.SampleBias(MaterialSampler,input.uv,lightingParameters.y).r,surface.z);
    if (ibl.w>0.5) {
        float nv=saturate(dot(normal,viewDirection));
        float3 f0=lerp(0.04.xxx,albedo,metallic);
        float3 fresnel=f0+(max((1-roughness).xxx,f0)-f0)*pow(1-nv,5);
        float3 diffuse=Irradiance.SampleLevel(MaterialSampler,environment_uv(normal),0).rgb*albedo;
        float3 specular=PrefilteredEnvironment.SampleLevel(MaterialSampler,environment_uv(reflect(-viewDirection,normal)),roughness*ibl.z).rgb;
        float2 brdf=BrdfLut.SampleLevel(MaterialSampler,float2(nv,roughness),0).rg;
        color+=((1-fresnel)*(1-metallic)*diffuse+specular*(fresnel*brdf.x+brdf.y))*ibl.x*ao;
    } else color+=albedo*0.03*(1-metallic)*ao;
    color+=srgb_to_linear(Emissive.SampleBias(MaterialSampler,input.uv,lightingParameters.y).rgb)*emissiveMetallic.rgb;
    return float4(max(color,0),sampled.a);
}
#endif
