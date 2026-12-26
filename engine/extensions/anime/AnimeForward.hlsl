#define SHINKOU_FORWARD_PARAMETERS float4 style; float4 faceOrigin; float4 faceInverse;
#include "ForwardCommon.hlsli"

float3 head_local(float3 delta) {
    float3 twice = 2*cross(faceInverse.xyz,delta);
    return delta + faceInverse.w*twice + cross(faceInverse.xyz,twice);
}

// SurfaceShading values 1..6 use painted colour, a discrete shadow ramp and
// bounded accents. Do not accumulate a second BRDF over the authored lights.
float3 shade_anime(float3 albedo, float3 n, float3 v, float3 world, uint count) {
    uint kind = (uint)style.x;
    bool skin = kind == 2 || kind == 3;
    bool face = kind == 3;
    bool hair = kind == 4;
    bool detail = kind == 5;
    bool metal = kind == 6;
    float3 key = float3(0,0,-1);
    float3 keyColor = 0;
    float3 accent = 0;
    float3 kick = 0;
    float shadow = 1;
    bool found = false;
#ifndef SHINKOU_LINEAR_LIGHTS
    LightMask mask = surface_light_mask(world,count);
#endif
    [loop] for (uint i=0; i<count; ++i) {
#ifndef SHINKOU_LINEAR_LIGHTS
        i = next_light(mask,i);
        if (i>=count) break;
#endif
        LightData l = lights[i];
        float3 radiance = max(l.colorIntensity.rgb*l.colorIntensity.w,0);
        if (l.position.w < 0.5) {
            if (!found || i == (uint)shadowSettings.w) {
                key = normalize(-l.direction.xyz + 1e-7);
                keyColor = radiance;
                shadow = shadow_visibility(i,world,n,key);
                found = true;
            } else {
                accent += radiance * saturate(dot(n,-l.direction.xyz)) * .075;
            }
        } else {
            float3 delta = l.position.xyz - world;
            float r2 = max(dot(delta,delta),1e-4);
            float range = max(.001,l.parameters.x);
            if (r2>=range*range || dot(n,delta)<=0) continue;
            float3 dir = delta*rsqrt(r2);
            float ratio = saturate(r2/(range*range));
            float edge = (1-ratio*ratio)*(1-ratio*ratio);
            if (l.position.w > 1.5) {
                float outer = cos(l.direction.w*SHINKOU_PI*.5);
                edge *= smoothstep(outer,max(outer+1e-4,cos(l.parameters.y*SHINKOU_PI*.5)),
                                   dot(-dir,normalize(l.direction.xyz)));
            }
            float facing = dot(n,dir);
            if (edge<=0 || facing<=0) continue;
            if (l.parameters.z>.5) {
                uint slot = spot_slot(i);
                if (l.position.w<1.5) slot += cube_face(-dir);
                edge *= spot_visibility(slot,world,1-saturate(facing));
            }
            float3 incident = radiance * (edge/r2);
            float wrap = smoothstep(0,.18,facing)*(.72*facing+.28);
            accent += incident * wrap * (.55+.45*smoothstep(.01,.15,facing));
            kick += incident * saturate(facing+.42) * saturate(.52-dot(v,dir));
        }
    }
    // Compress intensity with one scalar to preserve a saturated emitter's hue.
    float peak = max(accent.r,max(accent.g,accent.b));
    accent /= 1+peak;
    float keyPower = max(keyColor.r,max(keyColor.g,keyColor.b));
    float3 tint = lerp(1.0.xxx, keyColor/max(.001,keyPower), skin ? .12 : .32);
    float ndl = dot(n,key);
    float nv = saturate(dot(n,v));
    float halfWidth = clamp(.025 + fwidth(ndl)*.8,.025,.15);
    // Faces keep a broad light plane even when a cheek or nose turns away.
    float cut = face ? -.16 : (skin ? .12 : .26);
    float lit = smoothstep(cut-halfWidth,cut+halfWidth,ndl);
    float blush = 0;
    float brow = 0;
    if (face && faceOrigin.w > 0) {
        // PMX supplies no face shadow map. Fit a curved shadow boundary in
        // head space so that small nose triangles don't dither as the head turns.
        float3 p = head_local(world-faceOrigin.xyz)*faceOrigin.w;
        float3 l = normalize(head_local(key)+1e-6);
        float side = p.x*(1.08-.21*saturate(-p.y));
        float cheekLight = -l.z + l.x*side - .14 - .14*saturate(-p.y);
        lit = smoothstep(-.045,.045,cheekLight);
        float2 d = (float2(abs(p.x),p.y)-float2(.64,-.33))*float2(3.7,6.);
        blush = exp2(-dot(d,d));
        brow = smoothstep(-.25,.48,p.y);
    }
    float cast = shadow;
    lit *= lerp(face ? .52 : .05,1.,cast);
    float luma = dot(albedo,float3(.2126,.7152,.0722));
    float3 paint = max(0,lerp(luma.xxx,albedo,hair ? 1.42 : 1.15));
    float3 cool = hair ? float3(.39,.33,.57) : float3(.38,.33,.52);
    float3 bright = hair ? float3(.82,.86,.98) : float3(.92,.88,.96);
    if (skin) {
        // Most MMD face textures leave complexion to the toon ramp.
        bright = float3(1,.815,.734);
        cool = face ? float3(.79,.415,.415) : float3(.72,.36,.39);
    }
    if (detail) {
        // Painted pupils and lashes should stay legible under the fringe.
        return max(0,lerp(luma.xxx,albedo,1.22)) * (.94+.06*cast);
    }
    float3 ramp = lerp(cool,bright*tint,lit);
    float3 color = paint*ramp*(.48+.51*saturate(keyPower*.45));
    if (face) {
        color *= lerp(1.0.xxx,float3(.90,.73,.78),brow);
        color *= lerp(1.0.xxx,float3(1.,.64,.66),.53*blush);
    }
    if (ibl.w>.5 && !metal) {
        float3 irradiance = Irradiance.SampleLevel(MaterialSampler,environment_uv(n),0).rgb*ibl.x;
        color += paint*irradiance*(face ? .32 : .62)*(1-.48*lit);
    }
    float3 halfVector = normalize(v+key+1.e-5);
    float nh = saturate(dot(n,halfVector));
    if (hair) {
        float band = 1-abs(n.y-halfVector.y)*5;
        float blur = min(.22,.55*fwidth(band));
        float shine = smoothstep(.66-blur,.85+blur,band) * smoothstep(.54,.87,nh);
        color += (.05 + paint*.105)*shine*lit;
    } else if (metal) {
        float blur = min(.08,.65*fwidth(nh));
        color += float3(1,.77,.42)*(.16*smoothstep(.64-blur,.69+blur,nh)+.68*smoothstep(.91-blur,.93+blur,nh))*lit;
    }
    // A coloured fill replaces part of the neutral key on the lit side.
    // Keep ink, pupils and facial highlights readable under saturated beams.
    float rim = 1-smoothstep(.18,.38,nv);
    float amount = face ? .43 : (skin ? .58 : .89);
    color *= 1 - (peak/(1+peak)-accent)*amount;
    color += accent * amount * ((skin ? .10 : .19) + .54*paint);
    color += rim * (.022 + accent*.64) * (skin ? .28 : 1.) * (.38 + .62*cast);
    // The coloured edge should read against the luminous set without
    // changing painted facial features or flattening dark hair.
    float edgeLight = 1-smoothstep(.16,.8,nv);
    float3 backLight = kick/(1+max(kick.r,max(kick.g,kick.b)));
    float power = max(backLight.x,max(backLight.y,backLight.z));
    color *= 1 - (power-backLight) * edgeLight * (skin ? .09 : .42);
    color += backLight * edgeLight * (skin ? .22 : (hair ? 1.34 : .93));
    // A narrow ink transition also keeps small intersecting seams readable.
    color *= lerp(skin ? .86 : .67,1.,smoothstep(.02,.12,nv));
    return max(0,color);
}
float4 shade_forward(PbrVertex input, float4 sampled, float3 albedo, float3 normal,
                     float3 viewDirection, uint count) {
    if (style.x > 6.5) return float4(baseColorFactor.rgb,1);
    return float4(shade_anime(albedo,normal,viewDirection,input.worldPosition,count),sampled.a);
}
