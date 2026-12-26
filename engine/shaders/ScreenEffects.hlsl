// Forward screen effects. Depth is standard [0,1], near to far.
// Use integer loads for reduction, surface IDs, and all depth comparisons.
#ifdef SHINKOU_SPIRV
#define SLOT(n) [[vk::binding(n,0)]]
#else
#define SLOT(n)
#endif
struct Fragment { float4 position:SV_Position; float2 uv:TEXCOORD0; };
SLOT(0) Texture2D Source : register(t0);
SLOT(1) SamplerState LinearClamp : register(s1);
SLOT(2) Texture2D Depth : register(t2);
SLOT(3) Texture2D Aux : register(t3);
SLOT(4) cbuffer ScreenParameters : register(b4) {
    float4 viewport;    // dimensions, inverse dimensions
    float4 settings;
    float4x4 inverseProjection;
    float4x4 projection;
    float4x4 view;
    float4 options;
};
SLOT(5) Texture2D Extra : register(t5);
SLOT(6) Texture2D Level4 : register(t6);
SLOT(7) Texture2D Level8 : register(t7);
SLOT(8) Texture2D Level16 : register(t8);
float3 reconstruct(float2 uv,float depth) {
    float4 h=mul(inverseProjection,float4(uv*float2(2,-2)+float2(-1,1),depth,1));
    return h.xyz/max(1e-8,h.w);
}
float3 decode_normal(float2 oct) {
    float2 xy=oct*2-1;
    float3 n=float3(xy,1-abs(xy.x)-abs(xy.y));
    n.xy-=clamp(-n.z,0,1)*(step(0,n.xy)*2-1);
    return normalize(mul((float3x3)view,n));
}
#ifdef SHINKOU_SCREEN_MIN
float main(Fragment input):SV_Target {
    uint w,h;
    Source.GetDimensions(w,h);
    int2 p=int2(input.position.xy)*2;
    int2 q=min(p+1,int2(w-1,h-1));
    return min(min(Source.Load(int3(p,0)).r,Source.Load(int3(q.x,p.y,0)).r),
               min(Source.Load(int3(p.x,q.y,0)).r,Source.Load(int3(q,0)).r));
}
#elif defined(SHINKOU_SCREEN_TRACE)
float nearest_depth(int2 pixel,int level) {
    if (level==4) return Level16.Load(int3(pixel>>4,0)).r;
    if (level==3) return Level8.Load(int3(pixel>>3,0)).r;
    if (level==2) return Level4.Load(int3(pixel>>2,0)).r;
    if (level==1) return Extra.Load(int3(pixel>>1,0)).r;
    return Depth.Load(int3(pixel,0)).r;
}
float4 main(Fragment input):SV_Target {
    int2 pixel=int2(input.position.xy);
    float4 base=Source.Load(int3(pixel,0));
    float depth=Depth.Load(int3(pixel,0)).r;
    float4 surface=Aux.Load(int3(pixel,0));
    float smoothness=1-smoothstep(.15,.8,surface.z);
    [branch] if (depth>=1 || smoothness<=0 || settings.y<=0) return base;
    float3 normal=decode_normal(surface.xy);
    float3 origin=reconstruct(input.uv,depth);
    float3 incident=projection[3][3]>.5 ? float3(0,0,1) : normalize(origin);
    if (dot(incident,normal)>0) normal=-normal;
    float3 direction=reflect(incident,normal);
    // Clip against near and far in homogeneous space before the perspective divide.
    float4 a=mul(projection,float4(origin,1));
    float4 b=mul(projection,float4(origin+direction*settings.x,1));
    if (b.z<0) b=lerp(a,b,saturate(a.z/max(1e-8,a.z-b.z)));
    if (b.z>b.w) b=lerp(a,b,saturate((a.w-a.z)/max(1e-8,(a.w-a.z)-(b.w-b.z))));
    if (b.w<=1e-7) return base;
    float3 end=b.xyz/b.w;
    float2 delta=((end.xy*float2(.5,-.5)+.5)-input.uv)*viewport.xy;
    float lengthPixels=max(abs(delta.x),abs(delta.y));
    if (lengthPixels<=1.5) return base;
    float2 dir=delta/lengthPixels;
    float dz=(end.z-depth)/lengthPixels;
    float2 inverseDir=rcp(max(abs(dir),1e-7));
    float2 start=input.position.xy;
    float t=1.5;
    int level=clamp((int)floor(log2(max(1.0,settings.z*4))),0,4);
    // NDC depth varies linearly along the projected segment. Skip a whole
    // cell only if both endpoints are nearer than its minimum depth.
    [loop] for (uint i=0;i<(uint)settings.w && t<lengthPixels;++i) {
        float2 p=start+t*dir;
        if (any(p<0) || any(p>=viewport.xy)) break;
        float side=(float)(1u<<level);
        float2 bound=(floor(p/side)+step(0,dir))*side;
        float2 travel=abs(bound-p)*inverseDir;
        if (abs(dir.x)<1e-7) travel.x=1e8;
        if (abs(dir.y)<1e-7) travel.y=1e8;
        float nextT=min(lengthPixels,t+min(travel.x,travel.y));
        float nearDepth=nearest_depth(int2(p),level);
        float z0=depth+t*dz, z1=depth+nextT*dz;
        if (nearDepth<1 && max(z0,z1)>=nearDepth) {
            if (level>0) { --level; continue; }
            // Clamp the analytical crossing to this pixel's ray interval.
            float hitT=abs(dz)>1e-9 ? clamp((nearDepth-depth)/dz,t,nextT) : t;
            float2 uv=(start+dir*hitT)*viewport.zw;
            float surfaceZ=reconstruct(uv,nearDepth).z;
            float gap=reconstruct(uv,depth+hitT*dz).z-surfaceZ;
            if (gap>=-1e-4*max(1.0,surfaceZ) && gap<settings.y) {
                float3 hitNormal=decode_normal(Aux.Load(int3(int2(p),0)).xy);
                float3 toHit=projection[3][3]>.5 ? incident : reconstruct(uv,nearDepth);
                if (dot(toHit,hitNormal)>0) hitNormal=-hitNormal;
                float facing=saturate(-dot(hitNormal,direction)*8);
                // A shallow ray can still be inside the origin's thickness
                // interval. Continue past back faces instead of terminating.
                if (facing<=0 || abs(surfaceZ-origin.z)<max(.00001,origin.z*.00001)) {
                    t=nextT+.002;
                    level=1;
                    continue;
                }
                float2 edge=min(uv,1-uv);
                float confidence=saturate(min(edge.x,edge.y)*12)*smoothness*facing;
                float ndv=saturate(-dot(incident,normal));
                float f0=lerp(.04,.85,surface.w);
                float fresnel=f0+(1-f0)*pow(1-ndv,5);
                float3 reflected=Source.SampleLevel(LinearClamp,saturate(uv),0).rgb;
                return float4(lerp(base.rgb,reflected,confidence*fresnel),base.a);
            }
        }
        t=nextT+.002;
        level=min(level+1,4);
    }
    return base;
}
#elif defined(SHINKOU_SCREEN_VELOCITY)
// Retain the fastest valid *pixel* vector in a 16x16 tile.
float4 main(Fragment input):SV_Target {
    int2 start=int2(input.position.xy)*16;
    uint w,h;
    Source.GetDimensions(w,h);
    int2 stop=min(start+16,int2(w,h));
    float2 fastest=0;
    // Keep the original row-major tie break. A short unrolled group
    // lets hardware overlap independent loads instead of 256 serial taps.
    [loop] for(int y=start.y;y<stop.y;++y)
        [loop] for(int x=start.x;x<stop.x;x+=4) {
            [unroll] for(int j=0;j<4;++j) {
                float4 v=Source.Load(int3(min(x+j,stop.x-1),y,0));
                float2 pixels=v.xy*float2(w,h);
                if (v.w>.5 && dot(pixels,pixels)>dot(fastest,fastest)) fastest=pixels;
            }
        }
    return float4(clamp(fastest,-64000,64000),0,1);
}
#elif defined(SHINKOU_SCREEN_NEIGHBOR)
float4 main(Fragment input):SV_Target {
    int2 center=int2(input.position.xy);
    uint w,h;
    Source.GetDimensions(w,h);
    int radius=max(1,(int)ceil(settings.y/32));
    float2 fastest=0;
    [loop] for (int y=max(0,center.y-radius);y<=min((int)h-1,center.y+radius);++y)
        [loop] for (int x=max(0,center.x-radius);x<=min((int)w-1,center.x+radius);++x) {
            float2 v=Source.Load(int3(x,y,0)).xy;
            if (dot(v,v)>dot(fastest,fastest)) fastest=v;
        }
    return float4(fastest,0,1);
}
#elif defined(SHINKOU_SCREEN_BLUR)
float2 shutter(float2 velocity) {
    return velocity*min(settings.x,settings.y/max(length(velocity),1e-5));
}
float4 main(Fragment input):SV_Target {
    float4 current=Source.SampleLevel(LinearClamp,input.uv,0);
    int2 p=int2(input.uv*viewport.xy);
    float2 major=shutter(Extra.Load(int3(p/16,0)).xy);
    if (dot(major,major)<.25) return current;
    float4 own=Aux.Load(int3(p,0));
    float2 local=own.w>.5 ? shutter(own.xy*viewport.xy) : 0;
    float depth=Depth.Load(int3(p,0)).r;
    float3 sum=current.rgb;
    float total=1;
    uint taps=min((uint)settings.w,max(2u,(uint)ceil(length(major))));
    [loop] for (uint i=0;i<taps;++i) {
        // Alternate local motion and neighborhood maximum. Neighbor samples
        // must actually sweep over this pixel and be in front of it.
        bool self=(i&1)==0 && dot(local,local)>.25;
        float2 offset=(self ? local : major)*((i+.5)/taps-.5);
        float2 uv=input.uv+offset*viewport.zw;
        if (any(uv<0)||any(uv>=1)) continue;
        int2 q=int2(uv*viewport.xy);
        float d=Depth.Load(int3(q,0)).r;
        float4 v=Aux.Load(int3(q,0));
        float2 sweep=shutter(v.xy*viewport.xy);
        float along=clamp(dot(offset,sweep)/max(1e-5,dot(sweep,sweep)),-.5,.5);
        float coverage=saturate(1-length(offset-sweep*along));
        float dz=(d-depth)/max(1e-6,settings.z);
        float weight=self ? saturate(1-abs(dz)) : 0;
        if (v.w>.5 && dot(sweep,sweep)>.25)
            weight=max(weight,coverage*saturate(1-dz));
        sum+=Source.SampleLevel(LinearClamp,uv,0).rgb*weight;
        total+=weight;
    }
    return float4(sum/total,current.a);
}
#else
struct Layers { float4 nearColor:SV_Target0; float4 farColor:SV_Target1; };
float coc(float2 uv,float depth) {
    float z=max(.001,abs(reconstruct(uv,depth).z));
    float delta=z-settings.x;
    return sign(delta)*saturate((abs(delta)-settings.y)*settings.z/z);
}
#ifdef SHINKOU_SCREEN_SPLIT
Layers main(Fragment input) {
    int2 start=int2(input.position.xy)*2;
    float3 front=0,back=0;
    float nearWeight=0,farWeight=0,nearCoc=0,farCoc=0;
    [unroll] for(int i=0;i<4;++i) {
        int2 p=min(start+int2(i&1,i>>1),int2(viewport.xy)-1);
        float c=coc((p+.5)*viewport.zw,Depth.Load(int3(p,0)).r);
        float3 color=Source.Load(int3(p,0)).rgb;
        front+=color*max(-c,0); back+=color*max(c,0);
        nearWeight+=max(-c,0); farWeight+=max(c,0);
        nearCoc=max(nearCoc,-c); farCoc=max(farCoc,c);
    }
    Layers result;
    result.nearColor=float4(front/max(nearWeight,1e-6),nearCoc);
    result.farColor=float4(back/max(farWeight,1e-6),farCoc);
    return result;
}
#elif defined(SHINKOU_SCREEN_GATHER)
// At zero extent the original gather samples the center with zero
// weight on every tap. Skip that entire layer, including its trig recurrence.
float4 gather_disk(Texture2D layer,float4 center,float extent,float2 uv,float2 scale) {
    float4 sum=float4(center.rgb*center.a,center.a);
    float2 axis=float2(1,0);
    [loop] for(uint i=0;i<(uint)options.x;++i) {
        float r=sqrt((i+.5)/options.x);
        float4 s=layer.SampleLevel(LinearClamp,uv+axis*(r*settings.w*extent)*scale,0);
        float w=s.a*saturate((s.a-r*extent)*settings.w+1);
        sum+=float4(s.rgb*w,w);
        axis=float2(-.73736888*axis.x-.67549029*axis.y,.67549029*axis.x-.73736888*axis.y);
    }
    return float4(sum.rgb/max(sum.a,1e-5),sum.a/(1+options.x));
}
Layers main(Fragment input) {
    int2 p=int2(input.position.xy);
    float4 centerN=Source.Load(int3(p,0)),centerF=Aux.Load(int3(p,0));
    Layers result;
    result.nearColor=centerN;
    result.farColor=centerF;
    // Nearby foreground can cover an in-focus pixel. Use a small coverage
    // test before paying for both disks.
    float radius=settings.w;
    float2 scale=rcp(2*ceil(viewport.xy*.5));
    float2 uv=input.uv;
    float maxN=centerN.a;
    [unroll] for (int j=0;j<8;++j) {
        float2 dir=float2((j&1)?1:-1,(j&2)?1:-1);
        if (j>=4) dir=(j&2) ? float2(dir.x,0) : float2(0,dir.x);
        maxN=max(maxN,Source.SampleLevel(LinearClamp,uv+dir*radius*.5*scale,0).a);
    }
    if (max(maxN,centerF.a)*radius<.5) return result;
    [branch] if (maxN>0) result.nearColor=gather_disk(Source,centerN,maxN,uv,scale);
    [branch] if (centerF.a>0)
        result.farColor=float4(gather_disk(Aux,centerF,centerF.a,uv,scale).rgb,centerF.a);
    return result;
}
#else
float4 main(Fragment input):SV_Target {
    int2 p=int2(input.position.xy);
    float4 base=Source.Load(int3(p,0));
    float c=coc(input.uv,Depth.Load(int3(p,0)).r);
    float2 uv=input.position.xy/(2*ceil(viewport.xy*.5));
    float4 nearLayer=Aux.SampleLevel(LinearClamp,uv,0);
    float4 farLayer=Extra.SampleLevel(LinearClamp,uv,0);
    float3 color=lerp(base.rgb,farLayer.rgb,saturate(c*settings.w-.5)*saturate(8*farLayer.a));
    float coverage=max(saturate(-c*settings.w-.5),saturate(nearLayer.a));
    return float4(lerp(color,nearLayer.rgb,coverage),base.a);
}
#endif
#endif
