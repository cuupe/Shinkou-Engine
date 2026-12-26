#include "Particles3D.hlsli"
SLOT(0) StructuredBuffer<Particle> Particles : register(t0);

Varying main(float3 position : POSITION, float2 uv : TEXCOORD0, uint index : SV_InstanceID) {
    uint mode = settings.y;
    // One indexed quad connects each consecutive pair of blade samples.
    if (mode == 2 && uv.x > .5) index++;
    if (mode == 3) index += counts.z;
    Particle item = Particles[index];
    float age = saturate(item.positionAge.w / timeData.y);
    uint hi = 1;
    [loop] while (hi + 1 < settings.z && age > shapeKeys[hi].x) hi++;
    float t = saturate((age - shapeKeys[hi-1].x) / (shapeKeys[hi].x - shapeKeys[hi-1].x));
    float2 style = lerp(shapeKeys[hi-1].yz,shapeKeys[hi].yz,t);
    Varying output;
    output.color = lerp(colors[hi-1],colors[hi],t);
    output.color.rgb *= style.y;
    output.uv = uv;
    output.center = item.positionAge.xyz;
    float3 p = output.center;
    float s,c;
    sincos(item.velocityRotation.w,s,c);
    if (mode == 0) {
        float2 xy = position.xy * c + float2(-position.y,position.x)*s;
        p += (rightAxis.xyz * xy.x + upAxis.xyz * xy.y) * style.x;
    } else if (mode == 1) {
        position.xz = position.xz * c + float2(position.z,-position.x)*s;
        p += position * style.x;
    } else if (mode == 2) {
        p += item.blade.xyz * uv.y * style.x;
        output.uv.x = age;
    } else {
        p += (rightAxis.xyz * position.x + upAxis.xyz * position.y) * (2*appearance.z);
    }
    output.position = mul(vp,float4(p,1));
    return output;
}
