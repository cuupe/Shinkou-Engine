#include "Particles3D.hlsli"
SLOT(2) Texture2D<float> SceneDepth : register(t2);
SLOT(4) Texture2D Sprite : register(t4);
SLOT(5) SamplerState SpriteSampler : register(s5);

float4 main(Varying input) : SV_Target {
    float d = SceneDepth.Load(int3(int2(input.position.xy),0));
    float2 uv = input.position.xy * viewport.zw;
    if (settings.y == 3) {
        if (d >= 1) discard;
        float3 delta = input.center - world_at(uv,d);
        float radial = saturate(1 - dot(delta,delta)/(appearance.z * appearance.z));
        return float4(input.color.rgb * input.color.a * appearance.w * radial * radial,0);
    }
    if (input.position.z > d) discard;
    float opacity = input.color.a;
    if (appearance.y>0 && d<1) {
        float3 gap = world_at(uv,d) - world_at(uv,input.position.z);
        opacity *= saturate(dot(gap,forwardAxis.xyz)/appearance.y);
    }
    if (settings.y == 0) {
        float2 xy = input.uv * 2 - 1;
        opacity *= 1 - smoothstep(.4,1,dot(xy,xy));
    }
    float4 texel = Sprite.Sample(SpriteSampler,input.uv);
    opacity = saturate(opacity * texel.a);
    // Premultiplication lets additive light and source-over sprites share a PSO.
    return float4(texel.rgb * input.color.rgb * opacity, settings.w ? 0 : opacity);
}
