// Local, lit volumes in world space. Trace from the visible fragment to
// the eye so clipped geometry and MSAA coverage also clip the in-scattering.
// No depth fetches, history buffers or hardware ray tracing are needed.
float4 fog_hash(float4 cells) {
    float4 p = frac(cells*.1031);
    p *= p+33.33;
    return frac(p*(p+p));
}
float fog_noise(float3 p) {
    float3 i = floor(p), f = frac(p);
    f = f*f*(3-2*f);
    float4 cells = dot(i,float3(1,57,113)) + float4(0,1,57,58);
    float4 corners = lerp(fog_hash(cells),fog_hash(cells+113),f.z);
    float2 rows = lerp(corners.xz,corners.yw,f.x);
    return lerp(rows.x,rows.y,f.y);
}
float fog_wisps(float3 p, float seconds) {
    float3 q = p*float3(.34,.63,.4) - seconds*float3(.17,.056,.09);
    return .24 + 1.06*fog_noise(q) + .46*fog_noise(2.7*q.yzx+seconds*.12);
}
// Henyey-Greenstein with moderate forward scattering, per steradian.
float fog_phase(float cosine) {
    const float g = .38;
    float u = 1+g*g-2*g*clamp(cosine,-1.,1.);
    return (1-g*g)*.07957747*rsqrt(u)/u;
}

// Work in units of the light radius. 'p' is the vector from the emitter
// to the closest point on the unbounded camera ray. Interval endpoints
// are signed distances along that ray measured from the closest point.
float spot_integral(float3 p,float3 ray,float lo,float hi,LightData light,
                    float opticalRadius,uint slot,out float column,out float midpoint) {
    column = midpoint = 0;
    float3 axis = light.direction.xyz;
    float a = dot(p,axis), b = dot(ray,axis);
    // Reject the back half before squaring the cone inequality.
    if (max(a+b*lo,a+b*hi) <= 0) return 0;
    if (b > 1e-5) lo = max(lo,-a/b);
    if (b < -1e-5) hi = min(hi,-a/b);
    if (hi<=lo) return 0;
    float outer = min(1.565,max(.001,light.direction.w*1.57079633));
    float k = tan(outer);
    float inner = tan(clamp(light.parameters.y*1.57079633,0,outer*.995));
    // Finite emitter width both softens the tip and removes singularities.
    const float tip = .012;
    float3 q = p-axis*a, slope = ray-axis*b;
    float r = tip+k*a, dr = k*b;
    float A = dot(slope,slope)-dr*dr;
    float B = dot(q,slope)-r*dr;
    float C = dot(q,q)-r*r;
    // Side-on rays cross a bounded interval. Nearly axial rays have
    // already been clipped to the front hemisphere, so integrate it directly.
    if (A > 1e-5) {
        float discr = B*B-A*C;
        if (discr <= 0) return 0;
        float root = sqrt(discr);
        lo = max(lo,(-B-root)/A);
        hi = min(hi,(-B+root)/A);
    } else {
        // An axial ray often misses a broad light completely. On the
        // clipped segment the distance to the axis is minimized at
        // 'closest', and the largest cone radius is at one endpoint.
        float closest=clamp(-dot(q,slope)/max(1e-20,dot(slope,slope)),lo,hi);
        float minRadius=length(q+closest*slope);
        if (minRadius>=r+max(dr*lo,dr*hi)) return 0;
    }
    if (hi <= lo) return 0;
    midpoint = (lo+hi)*.5;
    float dt = (hi-lo)*.125;
    float energy = 0;
    // Visibility is light-to-sample. A camera depth test alone cannot
    // stop a beam that has already passed through a foreground object.
    float visibility = 1;
    // The shadow projection is linear in homogeneous space. Transform
    // the interval once and advance along it before the perspective divide.
    float4 projectedOrigin=0, projectedStep=0;
    if (slot<SHINKOU_SHADOW_TILES) {
        float3 start=light.position.xyz+(p+ray*(lo+dt))*light.parameters.x;
        projectedOrigin=mul(shadowViewProjection[slot],float4(start,1));
        projectedStep=mul(shadowViewProjection[slot],float4(ray*(dt*light.parameters.x),0));
    }
    [unroll] for (int s=0;s<8;++s) {
        float t = lo+(s+.5)*dt;
        float h = max(0,a+t*b);
        // Reuse the quadratic coefficients instead of constructing
        // and squaring a separate 3D vector at every sample.
        float radius = sqrt(max(0,dot(q,q)+t*(2*dot(q,slope)+t*dot(slope,slope))));
        float beam = 1-smoothstep(tip*.3+inner*h,tip+k*h,radius);
        float d2 = saturate(dot(p,p)+t*t);
        float weight = beam*(1-d2)*(1-d2);
        column += weight;
        if (slot<SHINKOU_SHADOW_TILES && (s&1)==0)
            visibility = spot_projected(slot,projectedOrigin+projectedStep*s,0,true);
        energy += visibility*weight*exp2(-1.442695*opticalRadius*(hi-t))/(.009+d2);
    }
    column *= dt;
    // Vary the source across its aperture, following the light's cone.
    // Project once per ray, outside the integration loop.
    float3 aperture = (q+slope*midpoint)/max(tip,r+dr*midpoint);
    float pattern = .63+.74*fog_noise(aperture*5.5);
    return pattern*energy*dt*fog_phase(b)*min(18.,2.2/k);
}

float4 fog_integral(float3 world, uint count) {
    float density = lightingParameters.z;
    [branch] if (density <= 0 || count == 0) return float4(0,0,0,1);
    float3 eye = cameraPositionAndFlags.xyz-world;
    if (dot(viewProjection[3].xyz,viewProjection[3].xyz) < 1e-10) {
        float3 z = viewProjection[2].xyz;
        eye = z*dot(eye,z)/max(dot(z,z),1e-16);
    }
    float distanceToEye = length(eye);
    float3 ray = eye/max(distanceToEye,1e-6);
    float3 inscatter = 0;
    float depth = 0;
#ifndef SHINKOU_LINEAR_LIGHTS
    LightMask mask = light_mask(world,count);
#endif
    [loop] for (uint i=0; i<count; ++i) {
#ifndef SHINKOU_LINEAR_LIGHTS
        i = next_light(mask,i);
        if (i>=count) break;
#endif
        LightData light = lights[i];
        float range = light.parameters.x;
        if (light.position.w < .5 || range <= .0001 || light.colorIntensity.w <= 0) continue;
        float3 origin = (world-light.position.xyz)/range;
        float center = -dot(origin,ray);
        // Since span <= 1, neither rejected interval can survive the
        // exact segment clipping below. Keep its original arithmetic.
        float end = distanceToEye/range-center;
        if (center <= -1 || end <= -1) continue;
        float3 p = origin+ray*center;
        float perp2 = dot(p,p);
        if (perp2 >= 1) continue;
        float span = sqrt(1-perp2);
        float lo = max(-center,-span);
        float hi = min(end,span);
        if (hi <= lo) continue;
        float energy, column, midpoint;
        float opticalRadius = density*range;
        [branch] if (light.position.w > 1.5) {
            uint slot = light.parameters.z>.5 ? spot_slot(i) : SHINKOU_SHADOW_TILES;
            energy = spot_integral(p,ray,lo,hi,light,opticalRadius,slot,column,midpoint);
        } else {
            // Closed-form integral of a finite-core inverse-square point
            // source. Approximate the smooth range window at closest approach.
            midpoint = clamp(0.,lo,hi);
            float fade = saturate(1-perp2-midpoint*midpoint);
            float inv = rsqrt(.0036+perp2);
            column = .5*(hi-lo)*fade*fade;
            energy = (atan(hi*inv)-atan(lo*inv))*inv*fade*fade*.07957747;
            energy *= exp2(-1.442695*opticalRadius*column*.5);
        }
        if (energy <= 0) continue;
        float3 samplePos = light.position.xyz + (p+ray*midpoint)*range;
        if (light.position.w<1.5 && light.parameters.z>.5)
            energy *= spot_visibility(spot_slot(i)+cube_face(samplePos-light.position.xyz),samplePos,0);
        float modulation = fog_wisps(samplePos,lightingParameters.w);
        // A shared local medium should not go opaque when spots overlap.
        depth = max(depth,opticalRadius*column*modulation);
        inscatter += max(0,light.colorIntensity.rgb)*light.colorIntensity.w *
                     (density*modulation*energy/range);
    }
    return float4(inscatter,exp2(-1.442695*depth));
}

float3 local_fog(float3 surfaceColor, float3 world, uint count) {
    float4 fog=fog_integral(world,count);
    return surfaceColor*fog.a+fog.rgb;
}
