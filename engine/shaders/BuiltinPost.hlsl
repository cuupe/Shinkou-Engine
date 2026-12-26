#ifdef SHINKOU_SPIRV
#define SLOT(n) [[vk::binding(n,0)]]
#else
#define SLOT(n)
#endif

#ifdef SHINKOU_RAY_COMPOSITE_BUFFER
#define SHINKOU_RAY_COMPOSITE 1
#endif
#ifdef SHINKOU_EXPOSURE_HISTOGRAM_TEMPORAL
#define SHINKOU_EXPOSURE_TEMPORAL 1
#define SHINKOU_EXPOSURE_HISTOGRAM 1
#endif
#if defined(SHINKOU_EXPOSURE_TEMPORAL) || defined(SHINKOU_EXPOSURE_HISTOGRAM)
#define SHINKOU_EXPOSURE 1
#endif

struct FullscreenVertex { float4 position : SV_Position; float2 uv : TEXCOORD0; };
#ifdef SHINKOU_VERTEX
FullscreenVertex main(uint id : SV_VertexID) {
    const float2 positions[6] = {float2(-1,-1),float2(-1,1),float2(1,1),float2(-1,-1),float2(1,1),float2(1,-1)};
    FullscreenVertex output;
    output.position = float4(positions[id],0,1);
    output.uv = positions[id]*float2(0.5,-0.5)+0.5;
    return output;
}
#else
SLOT(0) Texture2D Source : register(t0);
SLOT(1) SamplerState LinearClamp : register(s1);
#ifdef SHINKOU_EXPOSURE_HISTOGRAM
SLOT(9) StructuredBuffer<uint> LuminanceHistogram:register(t9);
#endif
#if defined(SHINKOU_FILM) || defined(SHINKOU_FOG_RESOLVE) || defined(SHINKOU_RAY_COMPOSITE) || defined(SHINKOU_SSR) || defined(SHINKOU_TAA) || defined(SHINKOU_MOTION_BLUR)
SLOT(2) Texture2D Depth : register(t2);
#endif
#if defined(SHINKOU_TAA) || defined(SHINKOU_EXPOSURE_TEMPORAL)
SLOT(3) Texture2D History : register(t3);
#endif
#ifdef SHINKOU_RAY_COMPOSITE_BUFFER
SLOT(3) StructuredBuffer<uint2> Secondary : register(t3);
#elif defined(SHINKOU_FILM) || defined(SHINKOU_OIT_RESOLVE) || defined(SHINKOU_FOG_RESOLVE) || defined(SHINKOU_BLOOM_UP) || defined(SHINKOU_RAY_COMPOSITE)
SLOT(3) Texture2D Secondary : register(t3);
#endif
#if defined(SHINKOU_TAA) || defined(SHINKOU_MOTION_BLUR)
SLOT(8) Texture2D MotionVectors : register(t8);
#endif
#if defined(SHINKOU_TONE_MAP)
SLOT(5) Texture2D Bloom : register(t5);
SLOT(6) Texture2D Exposure : register(t6);
SLOT(7) Texture2D AmbientOcclusion : register(t7);
#endif
#ifndef SHINKOU_PRESENT
SLOT(4) cbuffer Parameters : register(b4) {
    float4 settings;
    float4 viewport; // inverse dimensions, history valid, reserved
    float4x4 inverseProjection;
    float4x4 projection;
    float4x4 reprojection;
    float4 tuning;
    float4 temporal; // seconds, reserved, object motion available, reserved
    float4 metering; // log luminance range, low/high percentiles
};
float3 view_position(float2 uv, float depth) {
    float4 viewPoint = mul(inverseProjection,float4(uv*float2(2,-2)+float2(-1,1),depth,1));
    return viewPoint.xyz / max(abs(viewPoint.w),1e-6) * sign(viewPoint.w);
}
#ifdef SHINKOU_FILM
void lens_tap(uint i,float2 uv,float z,float radius,inout float2 axis,
              inout float3 sum,inout float total) {
    float2 at=uv+axis*(sqrt((i+.5)/settings.w)*radius)*viewport.xy;
    float other=abs(view_position(at,Depth.SampleLevel(LinearClamp,at,0).r).z);
    // Avoid dragging a sharp foreground over a defocused background.
    float weight=saturate(1-(z-other)/max(.001,.06*z));
    sum+=Source.SampleLevel(LinearClamp,at,0).rgb*weight;
    total+=weight;
    axis=float2(-.73736888*axis.x-.67549029*axis.y,
                 .67549029*axis.x-.73736888*axis.y);
}
#endif
#endif

#ifdef SHINKOU_RAY_COMPOSITE
#ifdef SHINKOU_RAY_COMPOSITE_BUFFER
float4 ray_sample(int2 pixel) {
    // Match Texture2D.Load's zero border. Row padding and counters are not pixels.
    if (any(uint2(pixel) >= uint2(settings.xy))) return 0;
    uint2 hit = Secondary[pixel.y * uint(viewport.x) + pixel.x];
    return f16tof32(uint4(hit.x & 65535, hit.x >> 16, hit.y & 65535, hit.y >> 16));
}
#else
#define ray_sample(pixel) Secondary.Load(int3(pixel,0))
#endif
#endif

#if defined(SHINKOU_EXPOSURE)
float exposure_value() {
#ifdef SHINKOU_EXPOSURE_HISTOGRAM
    uint count=0;
    [loop] for (uint bin=1;bin<256;++bin) count+=LuminanceHistogram[bin];
    if (!count) return tuning.y;
    float lower=count*metering.z,upper=count*metering.w;
    float prefix=0,weightedLog=0,weight=0;
    [loop] for (uint index=1;index<256;++index) {
        float samples=(float)LuminanceHistogram[index];
        float retained=max(0,min(prefix+samples,upper)-max(prefix,lower));
        float binLog=lerp(metering.x,metering.y,min(1.0,(index-1+0.5)/254));
        weightedLog+=binLog*retained;weight+=retained;prefix+=samples;
    }
    float luminance=exp2(weightedLog/max(weight,1e-5));
    return clamp(tuning.z/max(luminance,1e-6)*settings.x*exp2(settings.w),tuning.x,tuning.y);
#else
    float sum=0;
    [loop] for (uint y=0;y<16;++y) [loop] for (uint x=0;x<16;++x) {
        float3 color=Source.SampleLevel(LinearClamp,(float2(x,y)+0.5)/16,0).rgb;
        sum+=log(max(dot(color,float3(0.2126,0.7152,0.0722)),1e-4));
    }
    return clamp(tuning.z/exp(sum/256)*settings.x*exp2(settings.w),tuning.x,tuning.y);
#endif
}
#endif
#if defined(SHINKOU_BLOOM) || defined(SHINKOU_BLOOM_PREFILTER) || defined(SHINKOU_BLOOM_DOWN) || defined(SHINKOU_BLOOM_UP)
float3 bloom_filter(float2 uv) {
    float3 sum=0;
    [unroll] for (int y=-1;y<=1;++y) [unroll] for (int x=-1;x<=1;++x) {
        float weight=(x==0?2.0:1.0)*(y==0?2.0:1.0);
        sum+=Source.SampleLevel(LinearClamp,uv+float2(x,y)*viewport.xy,0).rgb*weight;
    }
    return sum/16;
}
#endif
#if defined(SHINKOU_TAA) || defined(SHINKOU_EXPOSURE_TEMPORAL)
struct TemporalOutput { float4 color:SV_Target0; float4 history:SV_Target1; };
TemporalOutput main(FullscreenVertex input) {
#ifdef SHINKOU_EXPOSURE_TEMPORAL
    float target=exposure_value();
    float exposure=target;
    if (viewport.z>0.5) {
        float old=History.SampleLevel(LinearClamp,float2(0.5,0.5),0).r;
        float rate=target>old && settings.z>0 ? settings.z:settings.y;
        exposure=lerp(clamp(old,tuning.x,tuning.y),target,1-exp(-rate*temporal.x));
    }
    TemporalOutput output;output.color=float4(exposure,0,0,1);output.history=output.color;return output;
#else
    // History lives on a stable output grid. Motion includes projection jitter.
    input.uv+=tuning.xy;
    float3 current=Source.SampleLevel(LinearClamp,input.uv,0).rgb;
    // A silhouette belongs to one depth layer. Filtering depth and velocity
    // together at a jittered UV invents motion and depth between surfaces.
    uint width,height;
    Depth.GetDimensions(width,height);
    int2 pixel=clamp(int2(input.uv*float2(width,height)),int2(0,0),int2(width,height)-1);
    float depth=Depth.Load(int3(pixel,0)).r;
    TemporalOutput output;
    if (viewport.z<0.5) {output.color=float4(current,1);output.history=float4(current,depth);return output;}
    float4 previous=mul(reprojection,float4(input.uv*float2(2,-2)+float2(-1,1),depth,1));
    float2 historyUv=previous.xy/max(abs(previous.w),1e-6)*float2(0.5,-0.5)+0.5;
    float previousDepth=previous.z/max(abs(previous.w),1e-6);
    float valid=previous.w>0?1.0:0.0;
    if (temporal.z>0.5) {
        float4 motion=MotionVectors.Load(int3(pixel,0));
        historyUv=input.uv+motion.xy;previousDepth=motion.z;valid=motion.w;
    }
    historyUv-=tuning.zw;
    float3 lo=current,hi=current;
    [unroll] for (int y=-1;y<=1;++y) [unroll] for (int x=-1;x<=1;++x) {
        float3 sampleColor=Source.SampleLevel(LinearClamp,input.uv+float2(x,y)*viewport.xy,0).rgb;
        lo=min(lo,sampleColor);hi=max(hi,sampleColor);
    }
    // Reject occluded history texels before bilinear interpolation. History
    // uses the output resolution, which can differ from depth under TAAU.
    float3 history=0;
    float weight=0;
    [branch] if (valid>=.5 && all(historyUv>=0) && all(historyUv<=1)) {
        History.GetDimensions(width,height);
        float2 texel=historyUv*float2(width,height)-.5;
        int2 origin=int2(floor(texel));
        float2 f=frac(texel);
        [unroll] for (int j=0;j<2;++j) [unroll] for (int i=0;i<2;++i) {
            int2 q=clamp(origin+int2(i,j),int2(0,0),int2(width,height)-1);
            float4 tap=History.Load(int3(q,0));
            float w=(i ? f.x : 1-f.x)*(j ? f.y : 1-f.y);
            if (abs(tap.a-previousDepth)<=settings.w) {
                history+=tap.rgb*w;
                weight+=w;
            }
        }
    }
    float3 old=clamp(history/max(weight,1e-6),lo,hi);
    float difference=length(current-old)/max(length(current),0.05);
    float feedback=weight*settings.x*(1-saturate(difference*settings.z));
    float3 color=lerp(current,old,feedback);
    color=max(0,color+(current-(lo+hi)*0.5)*settings.y);
    output.color=float4(color,1);output.history=float4(color,depth);return output;
#endif
}
#else
float4 main(FullscreenVertex input) : SV_Target {
#if defined(SHINKOU_POST_COPY)
    if (settings.x<.5) return 0;
    return Source.SampleLevel(LinearClamp,input.uv,0);
#elif defined(SHINKOU_OIT_RESOLVE)
    float4 src=Source.SampleLevel(LinearClamp,input.uv,0);
    float4 accum=Secondary.Load(int3(int2(input.position.xy),0));
    float tau=max(accum.a,0);
    return float4(lerp(src.rgb,accum.rgb/max(tau,1e-5),1-exp2(-tau)),src.a);
#elif defined(SHINKOU_FILM)
    float2 uv=input.uv, radial=uv*2-1;
    float r2=dot(radial,radial);
    float4 center=Source.SampleLevel(LinearClamp,uv,0);
    float3 c=center.rgb;
    if (settings.z>0) {
        float z=abs(view_position(uv,Depth.SampleLevel(LinearClamp,uv,0).r).z);
        float coc=saturate((abs(z-settings.x)-settings.y)*tuning.w/max(z,.001));
        float radius=coc*settings.z;
        [branch] if (radius>.5) {
            float3 sum=c;
            float total=1;
            float2 axis=float2(1,0);
            // Issue four pairs of depth/color reads per iteration. Preserve
            // the original spiral, accumulation order and arbitrary tap count.
            uint taps=(uint)settings.w;
            uint grouped=taps&~3u;
            [loop] for (uint base=0;base<grouped;base+=4) {
                [unroll] for (uint j=0;j<4;++j)
                    lens_tap(base+j,uv,z,radius,axis,sum,total);
            }
            [loop] for (uint i=grouped;i<taps;++i)
                lens_tap(i,uv,z,radius,axis,sum,total);
            c=sum/total;
        }
    }
    if (tuning.y>0) {
        float2 off=radial*r2*tuning.y*viewport.xy;
        c.r+=Source.SampleLevel(LinearClamp,uv+off,0).r-center.r;
        c.b+=Source.SampleLevel(LinearClamp,uv-off,0).b-center.b;
    }
    c=max(0,c)*(1-tuning.x*smoothstep(.15,1.6,r2));
    if (tuning.z>0) {
        // Linear RGB LUT. Red runs inside a slice, green down rows, blue across slices.
        float n=metering.x;
        float3 cell=saturate(c/metering.y)*(n-1);
        float plane=floor(cell.b);
        float2 st=(cell.rg+.5)/float2(n*n,n);
        float3 a=Secondary.SampleLevel(LinearClamp,st+float2(plane/n,0),0).rgb;
        float3 b=Secondary.SampleLevel(LinearClamp,st+float2(min(n-1,plane+1)/n,0),0).rgb;
        c=lerp(c,lerp(a,b,frac(cell.b))*metering.y+max(c-metering.y,0),tuning.z);
    }
    return float4(c,center.a);
#elif defined(SHINKOU_FOG_RESOLVE)
    int2 pixel=int2(input.position.xy);
    float4 color=Source.Load(int3(pixel,0));
    float z=Depth.Load(int3(pixel,0)).r;
    if (z>=1) return color;
    // Match in linear view depth. Thin foreground detail can lie between
    // all four volume samples. Do not import a distant beam in that case.
    float distance=abs(view_position(input.uv,z).z);
    float2 coord=float2(pixel)*.5;
    float2 f=frac(coord);
    int2 last=(int2(viewport.zw)-1)/2;
    float4 sum=0;
    float total=0;
    [unroll] for (int y=0;y<2;++y) [unroll] for (int x=0;x<2;++x) {
        int2 cell=min(int2(coord)+int2(x,y),last);
        float d=Depth.Load(int3(2*cell,0)).r;
        float dist=abs(view_position((2.*cell+.5)*viewport.xy,d).z);
        float delta=abs(dist-distance)/max(.015,.028*distance);
        float w=(x ? f.x : 1-f.x)*(y ? f.y : 1-f.y)*saturate(1-delta);
        if (d>=1) w=0;
        sum+=w*Secondary.Load(int3(cell,0));
        total+=w;
    }
    float4 fog=sum/max(total,.001);
    float confidence=smoothstep(0,.15,total);
    return float4(lerp(color.rgb,color.rgb*fog.a+fog.rgb,confidence),color.a);
#elif defined(SHINKOU_RAY_COMPOSITE)
    float4 color=Source.SampleLevel(LinearClamp,input.uv,0);
    float z=Depth.Load(int3(input.position.xy,0)).r;
    if(z>=1) return color;
    float distance=abs(view_position(input.uv,z).z);
    // At matching resolutions the centre ray already corresponds to this
    // fragment. Avoid a 16-tap cubic upscale and preserve thin highlights.
    [branch] if (settings.w>.5) {
        int2 p=int2(input.position.xy);
        float4 hit=ray_sample(p);
        float threshold=max(.001,.025*distance);
        if(hit.w<=0 || abs(distance-hit.w)>threshold) return color;
        float3 light=hit.rgb;
        if(settings.z>.5) {
            float3 weighted=hit.rgb*8;
            float weight=8;
            const int2 axis[4]={int2(-1,0),int2(1,0),int2(0,-1),int2(0,1)};
            [unroll] for(int i=0;i<4;++i) {
                float4 other=ray_sample(p+axis[i]);
                float w=saturate(1-abs(hit.w-other.w)/threshold);
                weighted+=w*other.rgb;
                weight+=w;
            }
            light=weighted/weight;
        }
        return float4(color.rgb+light,color.a);
    }
    // Bilateral upsampling rejects other layers at silhouettes.
    float2 coord=input.uv*settings.xy-0.5;
    int2 base=int2(floor(coord));
    float2 f=frac(coord);
    float3 sum=0;
    float total=0;
    // Filter sparse secondary hits in linear HDR. A 4x4 cubic footprint
    // avoids history trails on moving meshes. The reference path already
    // filters its own image, so preserve the original 2x2 reconstruction.
    int pad=settings.z>.5 ? 1 : 0;
    [loop] for(int y=-pad;y<2+pad;y++) [loop] for(int x=-pad;x<2+pad;x++){
        int2 pixel=clamp(base+int2(x,y),int2(0,0),int2(settings.xy)-1);
        float4 sampleValue=ray_sample(pixel);
        float weight=(x?f.x:1-f.x)*(y?f.y:1-f.y);
        if(pad>0) {
            float2 d=abs(float2(x,y)-f);
            float2 a=max(0,2-d),b=max(0,1-d);
            float2 w=(a*a*a-4*b*b*b)/6;
            weight=w.x*w.y;
        }
        weight*=sampleValue.a>0 ? saturate(1-abs(distance-sampleValue.a)/max(0.001,0.04*distance)):0;
        sum+=sampleValue.rgb*weight;
        total+=weight;
    }
    return float4(color.rgb+sum/max(total,0.05),color.a);
#elif defined(SHINKOU_SSAO)
    float centerDepth = Source.SampleLevel(LinearClamp,input.uv,0).r;
    if (centerDepth >= 0.999999) return 1;
    float3 center = view_position(input.uv,centerDepth);
    float3 normal = normalize(cross(ddx(center),ddy(center)));
    float occlusion = 0;
    uint count = min(64u,max(1u,(uint)settings.w));
    float pixelRadius = min(0.1,settings.x/max(abs(center.z),0.05));
    for (uint i=0;i<count;++i) {
        float angle = (i+0.5)*2.39996323;
        float2 offset = float2(cos(angle),sin(angle))*sqrt((i+0.5)/count)*pixelRadius;
        float sampleDepth = Source.SampleLevel(LinearClamp,saturate(input.uv+offset),0).r;
        float3 delta = view_position(input.uv+offset,sampleDepth)-center;
        float distance = length(delta);
        float horizon = max(0,dot(normal,delta)/max(distance,1e-5)-settings.z);
        occlusion += horizon*saturate(1.0-distance/max(settings.x,1e-4));
    }
    return pow(saturate(1.0-occlusion/count*2.0),settings.y).xxxx;
#elif defined(SHINKOU_SSR)
    float3 color = Source.SampleLevel(LinearClamp,input.uv,0).rgb;
    float depth = Depth.SampleLevel(LinearClamp,input.uv,0).r;
    if (depth >= 0.999999) return float4(color,1);
    float3 viewPoint = view_position(input.uv,depth);
    float3 normal = normalize(cross(ddx(viewPoint),ddy(viewPoint)));
    float3 ray = reflect(normalize(viewPoint),normal);
    float stepLength = settings.x / max(settings.w,1.0);
    for (uint i=1;i<=min(256u,(uint)settings.w);++i) {
        float3 candidate = viewPoint+normal*settings.y+ray*(i*stepLength*settings.z);
        float4 clip = mul(projection,float4(candidate,1));
        if (clip.w <= 0) break;
        float2 uv = clip.xy/clip.w*float2(0.5,-0.5)+0.5;
        if (any(uv<0) || any(uv>1)) break;
        float3 surface = view_position(uv,Depth.SampleLevel(LinearClamp,uv,0).r);
        float difference = candidate.z-surface.z;
        if (difference>0 && difference<settings.y) {
            float edge = saturate(min(min(uv.x,1-uv.x),min(uv.y,1-uv.y))*8.0);
            color = lerp(color,Source.SampleLevel(LinearClamp,uv,0).rgb,edge*0.25);
            break;
        }
    }
    return float4(color,1);
#elif defined(SHINKOU_BLOOM_PREFILTER)
    float3 color=bloom_filter(input.uv);
    float brightness=max(color.r,max(color.g,color.b));
    float knee=max(settings.x*settings.y,1e-5);
    float soft=clamp(brightness-settings.x+knee,0,2*knee);
    soft=soft*soft/(4*knee+1e-5);
    return float4(color*max(brightness-settings.x,soft)/max(brightness,1e-5),1);
#elif defined(SHINKOU_BLOOM_DOWN)
    return float4(bloom_filter(input.uv),1);
#elif defined(SHINKOU_BLOOM_UP)
    float3 low=0;
    [unroll] for (int y=-1;y<=1;++y) [unroll] for (int x=-1;x<=1;++x) {
        float weight=(x==0?2.0:1.0)*(y==0?2.0:1.0);
        low+=Secondary.SampleLevel(LinearClamp,input.uv+float2(x,y)*viewport.xy,0).rgb*weight;
    }
    return float4(lerp(Source.SampleLevel(LinearClamp,input.uv,0).rgb,low/16,tuning.x),1);
#elif defined(SHINKOU_BLOOM)
    return float4(bloom_filter(input.uv)*settings.z,1);
#elif defined(SHINKOU_EXPOSURE)
    return float4(exposure_value(),0,0,1);
#elif defined(SHINKOU_MOTION_BLUR)
    float4 current=Source.SampleLevel(LinearClamp,input.uv,0);
    float4 motion=MotionVectors.SampleLevel(LinearClamp,input.uv,0);
    if (motion.w<0.5) return current;
    float2 pixels=motion.xy/viewport.xy*settings.x;
    float radius=length(pixels);
    if (radius<0.5) return current;
    float2 velocity=pixels*(min(radius,settings.y)/max(radius,1e-5))*viewport.xy;
    float depth=Depth.SampleLevel(LinearClamp,input.uv,0).r;
    float3 sum=current.rgb;float weights=1;
    uint count=min(32u,max(2u,(uint)settings.w));
    for (uint i=0;i<count;++i) {
        float2 uv=input.uv+velocity*((float)i/(count-1)-0.5);
        if (any(uv<0) || any(uv>1)) continue;
        float sampleDepth=Depth.SampleLevel(LinearClamp,uv,0).r;
        float weight=1-saturate(abs(sampleDepth-depth)/max(settings.z,1e-5));
        sum+=Source.SampleLevel(LinearClamp,uv,0).rgb*weight;weights+=weight;
    }
    return float4(sum/weights,current.a);
#elif defined(SHINKOU_TONE_MAP)
    float3 color = Source.SampleLevel(LinearClamp,input.uv,0).rgb;
    // Integrate the output pixel footprint in linear light. At 2x per axis
    // these taps coincide with the four high-resolution texel centers.
    if (metering.x > 1 || metering.y > 1) {
        float2 offset = max(0, metering.xy - 1) * 0.5 * viewport.xy;
        color = 0.25 * (Source.SampleLevel(LinearClamp,input.uv+offset,0).rgb +
                        Source.SampleLevel(LinearClamp,input.uv-offset,0).rgb +
                        Source.SampleLevel(LinearClamp,input.uv+offset*float2(-1,1),0).rgb +
                        Source.SampleLevel(LinearClamp,input.uv+offset*float2(1,-1),0).rgb);
    }
    if (tuning.w > 0) {
        float2 dx = float2(viewport.x,0), dy = float2(0,viewport.y);
        float3 blur = (Source.SampleLevel(LinearClamp,input.uv+dx,0).rgb +
                       Source.SampleLevel(LinearClamp,input.uv-dx,0).rgb +
                       Source.SampleLevel(LinearClamp,input.uv+dy,0).rgb +
                       Source.SampleLevel(LinearClamp,input.uv-dy,0).rgb) * 0.25;
        color = max(0, color + tuning.w * (color - blur));
    }
    color *= AmbientOcclusion.SampleLevel(LinearClamp,input.uv,0).r;
    color += Bloom.SampleLevel(LinearClamp,input.uv,0).rgb;
    color *= Exposure.SampleLevel(LinearClamp,float2(0.5,0.5),0).r*settings.x;
    color = max(0, (color-0.18)*settings.z + 0.18);
    float luma = dot(color,float3(0.2126,0.7152,0.0722));
    color = max(0, lerp(luma.xxx,color,settings.w));
    // A diffuse white of 1.0 maps to paper white. Preserve highlights
    // above that level, compressing them towards the selected display peak.
    if (tuning.x > 0.5) {
        float headroom = max(0, tuning.z/tuning.y - 1);
        float3 high = max(0,color-1);
        float3 mapped = min(1,color) + headroom * high / max(headroom+high,1e-5);
        if (tuning.x > 1.5) {
            // Convert linear Rec.709 primaries to Rec.2020 before ST 2084.
            float3 wide = mul(float3x3(0.627404,0.329283,0.043313,
                                       0.069097,0.919540,0.011363,
                                       0.016391,0.088013,0.895596), mapped);
            float3 power = pow(saturate(wide*tuning.y/10000.0),2610.0/16384.0);
            float3 pq = pow((3424.0+2413.0*32*power)/(4096.0+2392.0*32*power),2523.0/32.0);
            return float4(pq,1);
        }
        return float4(mapped * (tuning.y/80.0), 1);
    }
    if (settings.y < 0.5)
        color = saturate((color*(2.51*color+0.03))/(color*(2.43*color+0.59)+0.14));
    else if (settings.y < 1.5)
        color = color/(1+color);
    else if (settings.y > 2.5) {
        // PBR Neutral in linear Rec.709. Preserve hue until the shoulder,
        // then converge to display white. The common sRGB OETF runs once.
        float dark = min(color.r,min(color.g,color.b));
        color -= dark < .08 ? dark - 6.25*dark*dark : .04;
        float peak = max(color.r,max(color.g,color.b));
        if (peak >= .76) {
            float mapped = 1-.0576/(peak-.52);
            float desaturation = 1-rcp(1+.15*(peak-mapped));
            color = lerp(color*(mapped/peak),mapped.xxx,desaturation);
        }
    } else
        color = saturate(color);
    color = lerp(color*12.92,1.055*pow(max(color,0),1.0/2.4)-0.055,step(0.0031308.xxx,color));
    return float4(color,1);
#else
    return Source.SampleLevel(LinearClamp,input.uv,0);
#endif
}
#endif
#endif
