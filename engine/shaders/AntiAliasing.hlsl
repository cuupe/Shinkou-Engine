#ifdef SHINKOU_SPIRV
#define SLOT(n) [[vk::binding(n,0)]]
#else
#define SLOT(n)
#endif
SLOT(0) Texture2D Source : register(t0);
SLOT(1) SamplerState LinearClamp : register(s1);
SLOT(4) cbuffer Parameters : register(b4) {
    float4 config;
    float4 metrics;
};
struct Pixel { float4 position : SV_Position; float2 uv : TEXCOORD0; };

#ifdef SHINKOU_FXAA
float3 sampleColor(float2 uv) { return Source.SampleLevel(LinearClamp,uv,0).rgb; }
float luminance(float3 c) { return dot(c,float3(.299,.587,.114)); }
float4 main(Pixel p) : SV_Target {
    float2 d=metrics.xy;
    float3 center=sampleColor(p.uv);
    float m=luminance(center);
    float nw=luminance(sampleColor(p.uv-d)), se=luminance(sampleColor(p.uv+d));
    float ne=luminance(sampleColor(p.uv+d*float2(1,-1)));
    float sw=luminance(sampleColor(p.uv+d*float2(-1,1)));
    float lo=min(m,min(min(nw,ne),min(sw,se))), hi=max(m,max(max(nw,ne),max(sw,se)));
    if (hi-lo<max(config.y,hi*config.x)) return float4(center,1);
    float2 dir=float2((sw+se)-(nw+ne),(nw+sw)-(ne+se));
    float reduce=max((nw+ne+sw+se)/32,1.0/128);
    dir=clamp(dir/(min(abs(dir.x),abs(dir.y))+reduce),-8,8)*d;
    float3 a=.5*(sampleColor(p.uv-dir/6)+sampleColor(p.uv+dir/6));
    float3 b=.5*a+.25*(sampleColor(p.uv-dir*.5)+sampleColor(p.uv+dir*.5));
    float l=luminance(b);
    return float4((l<lo || l>hi)?a:b,1);
}
#else
#define SMAA_CUSTOM_SL 1
#define SMAA_RT_METRICS metrics
#define SMAA_THRESHOLD config.z
#define SMAATexture2D(tex) Texture2D tex
#define SMAATexturePass2D(tex) tex
#define SMAASampleLevelZero(tex,coord) tex.SampleLevel(LinearClamp,coord,0)
#define SMAASampleLevelZeroPoint(tex,coord) tex.SampleLevel(LinearClamp,coord,0)
#define SMAASampleLevelZeroOffset(tex,coord,off) tex.SampleLevel(LinearClamp,coord,0,off)
#define SMAASample(tex,coord) tex.SampleLevel(LinearClamp,coord,0)
#define SMAASamplePoint(tex,coord) tex.SampleLevel(LinearClamp,coord,0)
#define SMAASampleOffset(tex,coord,off) tex.SampleLevel(LinearClamp,coord,0,off)
#define SMAA_FLATTEN [flatten]
#define SMAA_BRANCH [branch]
#include "third_party/smaa/SMAA.hlsl"
#if defined(SHINKOU_SMAA_EDGES)
float4 main(Pixel p) : SV_Target {
    float4 offsets[3];
    SMAAEdgeDetectionVS(p.uv, offsets);
    return float4(SMAAColorEdgeDetectionPS(p.uv,offsets,Source),0,0);
}
#elif defined(SHINKOU_SMAA_WEIGHTS)
SLOT(2) Texture2D Area : register(t2);
SLOT(3) Texture2D Search : register(t3);
float4 main(Pixel p) : SV_Target {
    float4 offsets[3];
    float2 pos;
    SMAABlendingWeightCalculationVS(p.uv,pos,offsets);
    return SMAABlendingWeightCalculationPS(p.uv,pos,offsets,Source,Area,Search,0);
}
#else
SLOT(2) Texture2D Weights : register(t2);
float4 main(Pixel p) : SV_Target {
    float4 offset;
    SMAANeighborhoodBlendingVS(p.uv,offset);
    return SMAANeighborhoodBlendingPS(p.uv,offset,Source,Weights);
}
#endif
#endif
