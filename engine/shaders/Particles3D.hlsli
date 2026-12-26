// Shared packing with Frame in Particles3D.cpp. All positions are relative to
// the current view origin and matrices use the engine's [0,1] clip depth.
#ifdef SHINKOU_SPIRV
#define SLOT(n) [[vk::binding(n,0)]]
#else
#define SLOT(n)
#endif
struct Particle {
    float4 positionAge;
    float4 velocityRotation;
    float4 blade;
};
SLOT(3) cbuffer ParticleFrame : register(b3) {
    float4x4 vp;
    float4x4 inverseVP;
    float4 rightAxis;
    float4 upAxis;
    float4 forwardAxis;
    float4 prevOrigin; // relative emitter positions, previous and current
    float4 origin;
    float4 prevBlade;
    float4 blade;
    float4 rebase;
    float4 velocity;
    float4 positionSpread;
    float4 velocitySpread;
    float4 accelerationDrag;
    float4 fieldRadius;
    float4 axisAttraction;
    float4 noiseSpin; // vortex, turbulence, frequency, spin
    float4 plane;
    float4 collision; // radius, restitution, friction, depth softness (-1 disabled)
    float4 timeData; // dt, lifetime, current phase, age of first continuous spawn
    uint4 counts; // live, retained, start in old buffer, number of burst spawns
    uint4 settings; // initial random key, shape, curve count, additive
    float4 appearance; // spawn interval, fade distance, light radius, intensity
    float4 viewport; // size, inverse size
    float4 shapeKeys[8]; // normalized time, size, emission
    float4 colors[8];
};

struct Varying {
    float4 position : SV_Position;
    float2 uv : TEXCOORD0;
    float4 color : TEXCOORD1;
    float3 center : TEXCOORD2;
};

float3 world_at(float2 uv, float depth) {
    float4 p = mul(inverseVP, float4(uv * float2(2, -2) + float2(-1, 1), depth, 1));
    return p.xyz / p.w;
}
