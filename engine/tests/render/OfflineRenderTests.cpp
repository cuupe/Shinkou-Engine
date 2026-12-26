#include "shinkou/render/OfflineRender.h"
#include "shinkou/jobs/JobSystem.h"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <iostream>
#include <limits>
#include <sstream>
#include <stdexcept>
#include <string_view>

namespace {
using namespace shinkou;
using namespace shinkou::render;

void check(bool condition, const char *message) {
    if (!condition) throw std::runtime_error(message);
}
bool close(float a, float b) { return std::abs(a-b) < 2e-5f; }

void panel(std::vector<RayTriangle> &out, float left, float right, float z, float slope = 0) {
    const auto p = [&](float x, float y) { return std::array<float,3>{x,y,z+slope*x}; };
    const auto a=p(left,-100), b=p(left,100), c=p(right,100), d=p(right,-100);
    out.push_back({a,b,c});
    out.push_back({a,d,c}); // reversed winding on the same surface
}
RayScene build(std::vector<RayTriangle> triangles) {
    RayScene scene;
    std::string error;
    if (!scene.build(std::move(triangles),error)) throw std::runtime_error(error);
    return scene;
}
RenderView view() {
    CameraComponent camera;
    camera.orthographic = true;
    camera.orthographicSize = 2;
    camera.nearPlane = 1;
    camera.farPlane = 5;
    return make_render_view(camera,{},1);
}
OfflineFrame render(const RayScene &scene, const OfflineRenderSettings &s,
                    const std::vector<OfflineSurface> &materials,
                    const std::vector<LightRenderItem> &lights, OfflineRenderStats &stats,
                    jobs::JobSystem *pool = nullptr, const RenderView &v = view()) {
    OfflineFrame output;
    std::string error;
    if (!render_offline(scene,v,materials,lights,s,output,error,&stats,pool))
        throw std::runtime_error(error);
    return output;
}

void lighting() {
    std::vector<RayTriangle> triangles;
    panel(triangles,-2,2,2);
    const auto plane = build(triangles);
    OfflineRenderSettings s{11,9,4};
    s.environment = {1,.5f,2};
    LightRenderItem sun;
    sun.light.intensity = 2 * math::Pi;
    sun.light.castsShadow = true;
    OfflineRenderStats stats;
    const OfflineSurface surface{{.5f,1,.25f},{1,0,0}};
    const auto lit = render(plane,s,{surface},{sun},stats);
    check(stats.primaryRays == 396 && stats.secondaryRays == 396 && stats.shadowRays == 396 &&
          !stats.occludedRays && stats.filteredPixels == 99, "ray counters");
    for (unsigned i=0; i<99; ++i) {
        const auto &c = lit.radiance[i];
        check(close(c.x,2.5f) && close(c.y,2.5f) && close(c.z,1), "unclipped indirect HDR");
        check(close(lit.depth[i],2) && close(lit.normal[i].z,-1), "view depth and normals");
    }
    // A primary ray starts on the near plane, but a shadow ray must see
    // geometry closer to the eye, even when it covers the entire screen.
    panel(triangles,-2,2,.5f);
    s.diffuseBounces = 0;
    const auto blocked = render(build(triangles),s,{surface},{sun},stats);
    check(!stats.secondaryRays && !stats.filteredPixels && stats.occludedRays == 396 &&
          close(blocked.radiance[0].x,1) && !blocked.radiance[0].y, "off-camera occluder");

    s.width = s.height = s.samplesPerPixel = 1;
    sun.light.type = LightType::Point;
    sun.light.range = 4;
    const auto point = render(plane,s,{surface},{sun},stats);
    check(close(point.radiance[0].y,.5f*(1-.25f*.25f)*(1-.25f*.25f)), "finite point falloff");
    sun.light.type = LightType::Spot;
    sun.transform.rotation = math::FromAxisAngle({0,1,0},math::Pi);
    check(!render(plane,s,{surface},{sun},stats).radiance[0].y, "spot outside cone");
}

void sampling_and_camera() {
    OfflineRenderSettings s{1,1,8};
    s.environment = {0,0,2};
    const OfflineSurface red{{},{8,0,0}};
    std::vector<RayTriangle> triangles;
    panel(triangles,-2,0,2);
    OfflineRenderStats stats;
    const auto edge = render(build(triangles),s,{red},{},stats);
    check(close(edge.radiance[0].x,4) && close(edge.radiance[0].z,1) &&
          !stats.filteredPixels, "mixed subpixel background coverage");
    triangles.clear();
    panel(triangles,-5,5,3);
    for (auto &t : triangles)
        for (auto *v : {&t.a,&t.b,&t.c}) std::swap((*v)[0], (*v)[2]);
    const auto wall = build(triangles);
    math::Transform pose;
    pose.position.x = 1;
    pose.rotation = math::FromAxisAngle({0,1,0},math::Pi/2);
    CameraComponent camera;
    camera.nearPlane=.5f;
    camera.farPlane=4;
    s.width = 5;
    const auto image = render(wall,s,{red},{},stats,nullptr,make_render_view(camera,pose,1));
    for (auto z : image.depth) check(close(z,2), "perspective depth differs from view Z");
    camera.farPlane = 1;
    const auto sky = render(wall,s,{red},{},stats,nullptr,make_render_view(camera,pose,1));
    check(sky.depth[0] == 0 && close(sky.radiance[0].z,2), "far plane clipping");
}

void thin_lens(jobs::JobSystem &pool) {
    CameraComponent camera;
    camera.nearPlane = 1;
    camera.farPlane = 8;
    camera.verticalFieldOfView = math::Pi / 2;
    const auto perspective = make_render_view(camera, {}, 2);
    const OfflineSurface red{{}, {1, 0, 0}};
    OfflineRenderSettings s{40,20,64};
    s.environment = {0,0,1};
    s.diffuseBounces = 0;
    s.focusDistance = 4;
    OfflineRenderStats stats;
    std::vector<RayTriangle> triangles;
    // The edge projects to x=23.125, so eight of the 64 horizontal
    // strata cover red in pixel 23. Focus is a plane, not a sphere.
    panel(triangles,-100,1.25f,4);
    const auto focused = build(triangles);
    const auto pinhole = render(focused,s,{red},{},stats,nullptr,perspective);
    s.apertureRadius = .8f;
    const auto sharp = render(focused,s,{red},{},stats,nullptr,perspective);
    for (unsigned i=0; i<s.width*s.height; ++i) {
        const auto expected = i%s.width < 23 ? 1.f : i%s.width == 23 ? .125f : 0.f;
        check(close(sharp.radiance[i].x,expected) && sharp.radiance[i].x == pinhole.radiance[i].x &&
              close(sharp.depth[i],expected > 0 ? 4.f : 0.f), "lens shifted an in-focus pixel");
    }

    triangles.clear();
    panel(triangles,-100,0,2);
    panel(triangles,-100,100,.5f); // nearer than the near plane
    panel(triangles,-100,100,8.5f); // beyond the far plane
    math::Transform pose;
    pose.position.x = 1;
    pose.rotation = math::FromAxisAngle({0,1,0},math::Pi/2);
    for (auto &t : triangles)
        for (auto *v : {&t.a,&t.b,&t.c})
            *v = {1+(*v)[2],(*v)[1],-(*v)[0]};
    const auto rotated = make_render_view(camera,pose,2);
    const auto foreground = build(triangles);
    const auto blur = render(foreground,s,{red},{},stats,nullptr,rotated);
    const auto parallel = render(foreground,s,{red},{},stats,&pool,rotated);
    check(stats.primaryRays == s.width*s.height*s.samplesPerPixel && !stats.secondaryRays &&
          !std::memcmp(blur.radiance.data(),parallel.radiance.data(),blur.radiance.size()*sizeof(math::Vec3)) &&
          !std::memcmp(blur.normal.data(),parallel.normal.data(),blur.normal.size()*sizeof(math::Vec3)) &&
          blur.depth == parallel.depth, "worker schedule changed lens sampling");
    unsigned mixed = 0;
    for (unsigned i=0; i<s.width*s.height; ++i) {
        const auto x = i%s.width;
        const auto c = blur.radiance[i];
        check(close(c.x + c.z,1) && close(blur.depth[i],c.x > 0 ? 2.f : 0.f),
              "lens lost near/far clipping or view-space depth");
        // At z=2 the disk radius is .8*(1-2/4)=.4 world units, or two pixels.
        if (x < 18 || x >= 22)
            check(c.x == (x < 18 ? 1.f : 0.f), "lens exceeded its projected circle of confusion");
        else if (c.x > 0 && c.x < 1)
            ++mixed;
    }
    check(mixed >= 3*s.height, "thin lens did not blur foreground edges");
    ++s.seed;
    const auto changed = render(foreground,s,{red},{},stats,nullptr,rotated);
    check(std::memcmp(blur.radiance.data(),changed.radiance.data(),blur.radiance.size()*sizeof(math::Vec3)),
          "lens ignored the sampling seed");
}

void guides(jobs::JobSystem &jobs, bool tilt) {
    std::vector<RayTriangle> triangles;
    panel(triangles,-2,0,2);
    panel(triangles,0,2,tilt ? 2.f : 3.f,tilt ? .6f : 0.f);
    // The camera cannot see this black surface. Random indirect samples
    // alternate between the uniformly lit sky and the blocker.
    panel(triangles,-100,0,-1);
    const auto scene = build(triangles);
    OfflineRenderSettings s{48,31,1};
    s.environment = {1,1,1};
    s.denoise = false;
    const OfflineSurface white{{1,1,1},{}};
    const std::vector<OfflineSurface> materials{white,white,white,white,{},{}};
    OfflineRenderStats stats;
    const auto raw = render(scene,s,materials,{},stats);
    s.denoise = true;
    const auto smooth = render(scene,s,materials,{},stats);
    const auto parallel = render(scene,s,materials,{},stats,&jobs);
    check(!std::memcmp(smooth.radiance.data(),parallel.radiance.data(),
                       smooth.radiance.size()*sizeof(math::Vec3)) &&
          stats.filteredPixels == s.width*s.height, "worker scheduling changed the image");
    double noise = 0;
    for (unsigned y=0; y<s.height; ++y)
        for (unsigned x=0; x<24; ++x) {
            // Independent convolution on the flat left side. Right-side
            // texels must be rejected either by normal or by depth.
            float sum = 0, weight = 0;
            for (int j=-1; j<=1; ++j) for (int k=-1; k<=1; ++k) {
                int u=int(x)+j, v=int(y)+k;
                if (u<0 || u>=24 || v<0 || v>=int(s.height)) continue;
                const int tap=(j ? 1 : 2)*(k ? 1 : 2);
                sum += tap*raw.radiance[unsigned(v)*s.width+unsigned(u)].x;
                weight += tap;
            }
            const auto c = smooth.radiance[y*s.width+x].x;
            check(close(c,sum/weight), "filter crossed a depth or normal edge");
            noise += (c-.5)*(c-.5);
        }
    check(noise/(24*s.height) < .12, "indirect noise reduction");
}

void validation_and_pfm() {
    std::vector<RayTriangle> triangles;
    panel(triangles,-2,2,2);
    const auto scene = build(triangles);
    OfflineFrame frame;
    frame.width=1;
    frame.height=2;
    frame.radiance={{4,1,0},{0,.25f,8}};
    OfflineRenderStats stats;
    stats.primaryRays=17;
    std::string error;
    OfflineRenderSettings s{1,1,1};
    auto rejected = [&](const RenderView &camera,const std::vector<OfflineSurface> &m) {
        check(!render_offline(scene,camera,m,{},s,frame,error,&stats) && !error.empty() &&
              stats.primaryRays==17 && frame.height==2 && frame.radiance.back().z==8,
              "failed render changed the output");
    };
    s.width=0;
    rejected(view(),{});
    s.width=1;
    rejected(view(),std::vector<OfflineSurface>(3));
    rejected(view(),{{{1,1,std::numeric_limits<float>::quiet_NaN()},{}}});
    auto bad=view();
    bad.viewProjection={};
    rejected(bad,{});
    const auto perspective=make_render_view({}, {}, 1);
    s.apertureRadius=-1;
    rejected(perspective,{});
    s.apertureRadius=std::numeric_limits<float>::quiet_NaN();
    rejected(perspective,{});
    s.apertureRadius=.1f;
    rejected(view(),{});
    s.focusDistance=0;
    rejected(perspective,{});
    s.focusDistance=std::numeric_limits<float>::infinity();
    rejected(perspective,{});
    std::ostringstream file;
    check(write_offline_pfm(file,frame,error) && error.empty(), "PFM output");
    const auto data = file.str();
    const auto header = data.find('\n',7);
    check(data.find("PF\n1 2\n")==0 && header!=std::string::npos && data.size()==header+1+24 &&
          !std::memcmp(data.data()+header+1,&frame.radiance[1],12) &&
          !std::memcmp(data.data()+header+13,&frame.radiance[0],12), "PFM orientation or HDR range");
    file.setstate(std::ios::badbit);
    check(!write_offline_pfm(file,frame,error) && !error.empty(), "failed PFM write");
}

void benchmark(jobs::JobSystem &pool, bool lens) {
    std::vector<RayTriangle> triangles;
    panel(triangles,-2,2,2);
    panel(triangles,-2,0,-1);
    const auto scene = build(triangles);
    OfflineRenderSettings s{320,180,4};
    s.environment={1,1,1};
    const auto camera=make_render_view({}, {}, 16.f/9.f);
    s.apertureRadius=lens ? .1f : 0.f;
    s.focusDistance=4;
    LightRenderItem sun;
    sun.light.castsShadow=true;
    OfflineFrame reference;
    for (const bool parallel : {false,true}) {
        OfflineRenderStats stats;
        std::array<double,5> ms{};
        for (auto &elapsed : ms) {
            const auto start=std::chrono::steady_clock::now();
            const auto frame=render(scene,s,{}, {sun},stats,parallel ? &pool : nullptr,camera);
            elapsed=std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-start).count();
            if (reference.radiance.empty()) reference=frame;
            else check(!std::memcmp(reference.radiance.data(),frame.radiance.data(),
                                    frame.radiance.size()*sizeof(math::Vec3)), "benchmark image changed");
        }
        std::sort(ms.begin(),ms.end());
        std::cout << "320x180 spp=4 bounces=1 denoise=on triangles=4 workers="
                  << (parallel ? pool.worker_count() : 0) << " aperture=" << s.apertureRadius
                  << " median_ms=" << ms[2]
                  << " primary=" << stats.primaryRays << " secondary=" << stats.secondaryRays
                  << " shadow=" << stats.shadowRays << '\n';
    }
}
} // namespace

int main(int argc, char **argv) try {
    lighting();
    sampling_and_camera();
    shinkou::jobs::JobSystem pool(2);
    thin_lens(pool);
    guides(pool,false);
    guides(pool,true);
    validation_and_pfm();
    if (argc==2 && std::string_view(argv[1])=="--benchmark") {
        benchmark(pool,false);
        benchmark(pool,true);
    }
    else check(argc==1,"expected [--benchmark]");
    std::cout << "Offline HDR render tests passed\n";
    return 0;
} catch (const std::exception &e) {
    std::cerr << e.what() << '\n';
    return 1;
}
