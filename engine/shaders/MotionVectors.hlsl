#ifdef SHINKOU_SPIRV
#define SLOT(n) [[vk::binding(n,0)]]
#else
#define SLOT(n)
#endif
SLOT(2) cbuffer MotionCamera : register(b2) {
    float4x4 currentViewProjection;
    float4x4 previousViewProjection;
    float4x4 inverseCurrentViewProjection;
    float4 cameraPosition;
    float4 motionFlags; // history valid, orthographic, reserved
};
#if defined(SHINKOU_MOTION_BACKGROUND_VERTEX) || defined(SHINKOU_MOTION_BACKGROUND_FRAGMENT)
struct BackgroundVertex {float4 position:SV_Position;float2 uv:TEXCOORD0;};
#ifdef SHINKOU_MOTION_BACKGROUND_VERTEX
BackgroundVertex main(uint id:SV_VertexID) {
    const float2 positions[6]={float2(-1,-1),float2(-1,1),float2(1,1),float2(-1,-1),float2(1,1),float2(1,-1)};
    BackgroundVertex output;output.position=float4(positions[id],0,1);
    output.uv=positions[id]*float2(0.5,-0.5)+0.5;return output;
}
#else
SLOT(0) Texture2D SceneDepth:register(t0);
SLOT(1) SamplerState DepthSampler:register(s1);
float4 main(BackgroundVertex input):SV_Target {
    if (SceneDepth.SampleLevel(DepthSampler,input.uv,0).r<0.999999 || motionFlags.x<0.5) return float4(0,0,1,0);
    if (motionFlags.y>0.5) return float4(0,0,1,1);
    float4 world=mul(inverseCurrentViewProjection,float4(input.uv*float2(2,-2)+float2(-1,1),1,1));
    // A direction at infinity removes both current and previous translation.
    float3 direction=world.xyz-cameraPosition.xyz*world.w;
    float4 previous=mul(previousViewProjection,float4(direction,0));
    float2 previousUv=previous.xy/max(abs(previous.w),1e-6)*float2(0.5,-0.5)+0.5;
    return float4(previousUv-input.uv,1,previous.w>0?1.0:0.0);
}
#endif
#else
#if defined(SHINKOU_MOTION_INSTANCED_VERTEX) || defined(SHINKOU_MOTION_TRANSLATION_VERTEX)
struct MotionInstance {
#ifdef SHINKOU_MOTION_TRANSLATION_VERTEX
    float4 currentTranslation; // xyz world translation, w history validity
    float4 previousTranslation;
#else
    float4x4 currentModel;
    float4x4 previousModel;
    float4 objectHistory;
#endif
};
SLOT(15) StructuredBuffer<MotionInstance> motionInstances : register(t15);
#else
SLOT(3) cbuffer MotionObject : register(b3) {
    float4x4 currentModel;
    float4x4 previousModel;
    float4 objectHistory;
};
#endif
struct MotionVertex {
    float4 position:SV_Position;
    float4 currentClip:TEXCOORD0;
    float4 previousClip:TEXCOORD1;
    nointerpolation float hasHistory:TEXCOORD2;
};
#if defined(SHINKOU_MOTION_TRANSLATION_VERTEX)
MotionVertex main(float3 position:POSITION, uint instance:SV_InstanceID) {
    MotionInstance pose = motionInstances[instance];
    MotionVertex output;
    output.currentClip = mul(currentViewProjection,float4(position+pose.currentTranslation.xyz,1));
    output.previousClip = mul(previousViewProjection,float4(position+pose.previousTranslation.xyz,1));
    output.position = output.currentClip;
    output.hasHistory = pose.currentTranslation.w;
    return output;
}
#elif defined(SHINKOU_MOTION_VERTEX) || defined(SHINKOU_MOTION_SKINNED_VERTEX) || defined(SHINKOU_MOTION_INSTANCED_VERTEX)
#ifdef SHINKOU_MOTION_INSTANCED_VERTEX
MotionVertex main(float3 position:POSITION, uint instance:SV_InstanceID) {
    float3 previousPosition=position;
    float4x4 currentModel=motionInstances[instance].currentModel;
    float4x4 previousModel=motionInstances[instance].previousModel;
    float4 objectHistory=motionInstances[instance].objectHistory;
#elif defined(SHINKOU_MOTION_SKINNED_VERTEX)
MotionVertex main(float3 position:POSITION0, float3 previousPosition:POSITION1) {
#else
MotionVertex main(float3 position:POSITION) {
    float3 previousPosition=position;
#endif
    MotionVertex output;
    // Match the PBR position calculation for the read-only equal depth test.
    float3 worldPosition=mul(currentModel,float4(position,1)).xyz;
    output.currentClip=mul(currentViewProjection,float4(worldPosition,1));
    output.previousClip=mul(previousViewProjection,mul(previousModel,float4(previousPosition,1)));
    output.position=output.currentClip;
    output.hasHistory=objectHistory.x;
    return output;
}
#else
float4 main(MotionVertex input):SV_Target {
    float3 current=input.currentClip.xyz/max(abs(input.currentClip.w),1e-6);
    float3 previous=input.previousClip.xyz/max(abs(input.previousClip.w),1e-6);
    float2 velocity=(previous.xy-current.xy)*float2(0.5,-0.5);
    float valid=input.hasHistory>0.5 && input.previousClip.w>0 && previous.z>=0 && previous.z<=1 ? 1.0:0.0;
    return float4(valid>0.5?velocity:float2(0,0),previous.z,valid);
}
#endif
#endif
