#include "shinkou/render/OfflineRender.h"
#include "shinkou/jobs/JobSystem.h"
#include "shinkou/render/PbrRenderPipeline.h"
#include <algorithm>
#include <cmath>
#include <limits>
#include <ostream>

namespace shinkou::render {
namespace {
using math::Vec3;
using math::Vec4;
constexpr float infinity = std::numeric_limits<float>::max();

bool valid_rgb(Vec3 v) {
    return v.x >= 0 && v.y >= 0 && v.z >= 0 &&
           std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z);
}
bool finite(Vec3 v) {
    return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z);
}
Vec3 unit(Vec3 v) {
    const auto scale = std::max({std::abs(v.x), std::abs(v.y), std::abs(v.z)});
    if (!(scale > 0) || !std::isfinite(scale)) return {};
    v = {v.x / scale, v.y / scale, v.z / scale};
    return v * (1.f / std::sqrt(math::LengthSquared(v)));
}
Vec3 vec(const std::array<float,3> &v) { return {v[0], v[1], v[2]}; }
std::array<float,3> xyz(Vec3 v) { return {v.x, v.y, v.z}; }

struct Sampler {
    std::uint32_t state;
    // Stateless with respect to worker assignment. Mix consecutive pixel
    // seeds before every draw and take 24 exactly representable bits.
    float uniform() {
        auto x = (state += 0x9e3779b9u);
        x = (x ^ (x >> 16)) * 0x7feb352du;
        x = (x ^ (x >> 15)) * 0x846ca68bu;
        return float((x ^ (x >> 16)) >> 8) * (1.f / 16777216.f);
    }
    Vec3 hemisphere(Vec3 n) {
        const auto tangent = unit(math::Cross(n, std::abs(n.z) < .9f ? Vec3{0,0,1} : Vec3{1,0,0}));
        const auto r2 = uniform(), phi = uniform() * (2 * math::Pi);
        return (tangent * std::cos(phi) + math::Cross(n, tangent) * std::sin(phi)) * std::sqrt(r2)
               + n * std::sqrt(1 - r2);
    }
};

struct Camera {
    math::Mat4 inverse;
    Vec3 axis;
    float nearZ, farZ;
    Vec3 right{}, up{};
    float nearShift{}, slope{};
    bool thinLens{};
    bool ray(float u, float v, Sampler &lens, TraceRay &out, float &depthRate) const {
        // Sampling halfway in clip space avoids a divide by a nearly zero
        // homogeneous w at the far plane of a long perspective projection.
        const Vec4 p = math::TransformVector4(inverse, {2*u-1, 1-2*v, 0, 1});
        const Vec4 q = math::TransformVector4(inverse, {2*u-1, 1-2*v, .5f, 1});
        if (!(p.w > 0 && q.w > 0)) return false;
        Vec3 start{p.x/p.w, p.y/p.w, p.z/p.w};
        const Vec3 mid{q.x/q.w, q.y/q.w, q.z/q.w};
        Vec3 direction = unit(mid - start);
        depthRate = math::Dot(axis, direction);
        if (thinLens) {
            if (!(depthRate > 0)) return false;
            const float radius = std::sqrt(lens.uniform());
            const float angle = 2 * math::Pi * lens.uniform();
            const auto disk = (right * std::cos(angle) + up * std::sin(angle)) * radius;
            // For lens offset L the ray shifts by L*(1-z/focus) at view depth z.
            // Shift its near-plane origin too, and clip using the new direction.
            start += disk * nearShift;
            direction = unit(direction - disk * (slope * depthRate));
            depthRate = math::Dot(axis, direction);
        }
        if (!(depthRate > 0) || !finite(start) || !finite(direction)) return false;
        out = {xyz(start), 0, xyz(direction), (farZ-nearZ)/depthRate};
        return std::isfinite(out.tMax);
    }
};

struct Light {
    LightComponent source;
    Vec3 position, axis;
    float outer{}, scale{};
};

// Radiance reflected by a white Lambertian surface. Local light attenuation
// and angular falloff match the CPU lightmap bake.
Vec3 direct(const RayScene &scene, const std::vector<Light> &lights, Vec3 p, Vec3 n,
            float bias, OfflineRenderStats &stats) {
    Vec3 result{};
    for (const auto &light : lights) {
        const auto &l = light.source;
        Vec3 direction = -light.axis;
        float attenuation = 1, end = infinity;
        if (l.type != LightType::Directional) {
            const auto delta = light.position - p;
            const auto distance2 = math::LengthSquared(delta);
            if (!(distance2 > 0) || !std::isfinite(distance2)) continue;
            const float range = std::max(l.range, .001f), d2 = std::max(distance2, .0001f);
            const float ratio = d2 / (range * range);
            if (ratio >= 1) continue;
            const float distance = std::sqrt(distance2);
            direction = delta * (1.f / distance);
            end = std::nextafter(distance, 0.f);
            const float falloff = 1 - ratio*ratio;
            attenuation = falloff*falloff/d2;
            if (l.type == LightType::Spot) {
                const float t = std::clamp((math::Dot(-direction, light.axis) - light.outer) *
                                           light.scale, 0.f, 1.f);
                attenuation *= t*t*(3-2*t);
            }
        }
        const float cosine = math::Dot(n, direction);
        if (cosine <= 0 || attenuation <= 0) continue;
        if (l.castsShadow && end > bias) {
            ++stats.shadowRays;
            if (scene.intersect({xyz(p), bias, xyz(direction), end}).hit()) {
                ++stats.occludedRays;
                continue;
            }
        }
        result += l.color * ((cosine/math::Pi) * attenuation * l.intensity);
    }
    return result;
}

struct Pixel {
    Vec3 indirect;
    unsigned surface{UINT32_MAX};
};
struct Row {
    OfflineRenderStats stats;
    bool failed{};
};
struct Integrator {
    const RayScene &scene;
    const std::vector<OfflineSurface> &materials;
    const OfflineRenderSettings &settings;
    Camera camera{};
    std::vector<Vec3> normals;
    std::vector<Light> lights;
    const OfflineSurface &surface(unsigned triangle) const {
        static constexpr OfflineSurface fallback{};
        return materials.empty() ? fallback : materials[materials.size() == 1 ? 0 : triangle];
    }

    bool pixel(unsigned x, unsigned y, OfflineFrame &frame, Pixel *filter, OfflineRenderStats &stats) const {
        const auto index = y * settings.width + x;
        Sampler random{settings.seed ^ index};
        // Lens samples must not advance the subpixel and bounce sequence.
        Sampler lens{settings.seed ^ index ^ 0xd1b54a35u};
        const auto count = settings.samplesPerPixel;
        const float inv = 1.f / count;
        Vec3 visible{}, indirect{};
        bool smooth = true;
        auto &normal = frame.normal[index];
        auto &depth = frame.depth[index];
        unsigned first = UINT32_MAX;
        for (unsigned sample = 0; sample < count; ++sample) {
            const float dx = count == 1 ? .5f : (sample + random.uniform()) * inv;
            const float dy = count == 1 ? .5f : random.uniform();
            TraceRay ray;
            float depthRate;
            if (!camera.ray((x+dx)/settings.width, (y+dy)/settings.height, lens, ray, depthRate))
                return false;
            ++stats.primaryRays;
            Vec3 throughput{inv,inv,inv};
            for (unsigned bounce = 0;; ++bounce) {
                auto &sum = bounce ? indirect : visible;
                const auto hit = scene.intersect(ray);
                if (!hit.hit()) {
                    sum += throughput * settings.environment;
                    if (!bounce) smooth = false;
                    break;
                }
                const auto &m = surface(hit.triangle);
                Vec3 n = normals[hit.triangle];
                if (math::Dot(n, vec(ray.direction)) > 0) n = -n;
                if (!bounce) {
                    const float z = camera.nearZ + hit.t * depthRate;
                    if (!std::isfinite(z)) return false;
                    if (first == UINT32_MAX) first = hit.triangle;
                    if (depth > 0 && (math::Dot(n, normal) < .95f ||
                                      std::abs(depth-z) > .02f * std::min(depth,z) ||
                                      math::LengthSquared(surface(first).albedo - m.albedo) > 0))
                        smooth = false;
                    if (depth == 0 || z < depth) {
                        depth = z;
                        normal = n;
                    }
                }
                const auto &t = scene.triangles()[hit.triangle];
                const auto p = vec(t.a) * (1-hit.u-hit.v) + vec(t.b)*hit.u + vec(t.c)*hit.v;
                if (!finite(p)) return false;
                sum += throughput * m.emission;
                // Cosine-weighted sampling cancels cos(theta)/pi against
                // its PDF, leaving only the albedo per diffuse bounce.
                throughput = throughput * m.albedo;
                if (throughput.x == 0 && throughput.y == 0 && throughput.z == 0) break;
                const float bias = std::max(settings.rayBias, 8*std::numeric_limits<float>::epsilon() *
                                            std::max({std::abs(p.x), std::abs(p.y), std::abs(p.z)}));
                sum += throughput * direct(scene, lights, p, n, bias, stats);
                if (bounce == settings.diffuseBounces) break;
                ray = {xyz(p), bias, xyz(random.hemisphere(n)), infinity};
                ++stats.secondaryRays;
            }
        }
        if (!valid_rgb(visible + indirect)) return false;
        if (filter && smooth) {
            filter[index] = {indirect, first};
            frame.radiance[index] = visible;
        } else {
            frame.radiance[index] = visible + indirect;
        }
        return true;
    }

    // Read immutable guides and indirect radiance, write only this output
    // pixel. Mixed primary coverage, direct shadows and emission are untouched.
    bool filter_pixel(unsigned x, unsigned y, const Pixel *input, OfflineFrame &frame,
                      OfflineRenderStats &stats) const {
        const auto i = y * settings.width + x;
        if (input[i].surface == UINT32_MAX) return true;
        const auto albedo = surface(input[i].surface).albedo;
        Vec3 sum{};
        float weights = 0;
        for (auto b = y ? y-1 : 0; b <= std::min(y+1, settings.height-1); ++b)
            for (auto a = x ? x-1 : 0; a <= std::min(x+1, settings.width-1); ++a) {
                const auto j = b * settings.width + a;
                if (input[j].surface == UINT32_MAX ||
                    math::LengthSquared(albedo - surface(input[j].surface).albedo) > 0) continue;
                const float delta = std::abs(frame.depth[i] - frame.depth[j]);
                const float limit = .02f * std::min(frame.depth[i],frame.depth[j]);
                const float cosine = math::Dot(frame.normal[i],frame.normal[j]);
                if (delta >= limit || cosine <= .95f) continue;
                const float spatial = (x == a ? .5f : .25f) * (y == b ? .5f : .25f);
                const float weight = spatial * (1 - delta/limit) * (std::min(1.f,cosine) - .95f)*20;
                sum += input[j].indirect * weight;
                weights += weight;
            }
        frame.radiance[i] += weights > 0 ? sum / weights : input[i].indirect;
        ++stats.filteredPixels;
        return valid_rgb(frame.radiance[i]);
    }
};
} // namespace

bool render_offline(const RayScene &scene, const RenderView &view,
                    const std::vector<OfflineSurface> &surfaces,
                    const std::vector<LightRenderItem> &lights, const OfflineRenderSettings &s,
                    OfflineFrame &out, std::string &error, OfflineRenderStats *stats,
                    jobs::JobSystem *workers) try {
    error.clear();
    const auto fail = [&](const char *message) { error = message; return false; };
    const auto size = std::uint64_t(s.width) * s.height;
    if (!size || size > (1u<<25) || !s.samplesPerPixel || s.samplesPerPixel > 65536 ||
        s.diffuseBounces > 8 || !(s.rayBias > 0) || !std::isfinite(s.rayBias) ||
        !valid_rgb(s.environment))
        return fail("invalid offline dimensions, sampling settings, bias or environment");
    Integrator trace{scene, surfaces, s, {}, {}, {}};
    auto &camera = trace.camera;
    camera.nearZ = view.projection.nearPlane;
    camera.farZ = view.projection.farPlane;
    const auto &v = view.viewMatrix;
    camera.axis = {v.m[2],v.m[6],v.m[10]};
    if (!view.has_camera() || !(camera.nearZ > 0 && camera.farZ > camera.nearZ) ||
        !std::isfinite(camera.farZ) || !finite(camera.axis) ||
        !math::Inverse(view.viewProjection, camera.inverse))
        return fail("invalid offline camera or clip range");
    if (!(s.apertureRadius >= 0) || !std::isfinite(s.apertureRadius))
        return fail("offline aperture radius must be finite and non-negative");
    if (s.apertureRadius > 0) {
        if (view.projection.orthographic)
            return fail("offline thin lens requires a perspective camera");
        if (!(s.focusDistance > 0) || !std::isfinite(s.focusDistance))
            return fail("offline focus distance must be finite and positive");
        const double slope = double(s.apertureRadius) / s.focusDistance;
        const double shift = s.apertureRadius - camera.nearZ * slope;
        if (slope > infinity || std::abs(shift) > infinity)
            return fail("offline thin lens exceeds the supported ray range");
        camera.up = unit(math::Cross(camera.axis, {v.m[0],v.m[4],v.m[8]}));
        camera.right = unit(math::Cross(camera.up, camera.axis));
        if (math::LengthSquared(camera.right) < .5f)
            return fail("invalid offline camera basis for thin lens");
        camera.nearShift = float(shift);
        camera.slope = float(slope);
        camera.thinLens = true;
    }
    if (!scene.revision() || (surfaces.size() > 1 && surfaces.size() != scene.triangles().size()))
        return fail("missing scene or inconsistent offline surface count");
    for (const auto &m : surfaces)
        if (!valid_rgb(m.albedo) || std::max({m.albedo.x,m.albedo.y,m.albedo.z}) > 1 ||
            !valid_rgb(m.emission)) return fail("invalid offline reflectance or emission");
    trace.normals.reserve(scene.triangles().size());
    for (const auto &t : scene.triangles()) {
        const auto ab = unit(vec(t.b)-vec(t.a)), ac = unit(vec(t.c)-vec(t.a));
        const auto n = unit(math::Cross(ab,ac));
        if (!(math::LengthSquared(n) > .5f)) return fail("degenerate offline triangle");
        trace.normals.push_back(n);
    }
    for (const auto &item : lights) {
        const auto &l = item.light;
        if (!l.visible) continue;
        if (!validate_light_component(l).valid() || !finite(item.transform.position) ||
            (l.type != LightType::Directional && l.type != LightType::Point && l.type != LightType::Spot))
            return fail("invalid offline light");
        if (!l.intensity) continue;
        Light prepared{l,item.transform.position,{}};
        if (l.type != LightType::Point) {
            prepared.axis = unit(math::TransformVector(math::TransformMatrix(item.transform), {0,0,1}));
            if (math::LengthSquared(prepared.axis) < .5f) return fail("invalid light axis");
        }
        if (l.type == LightType::Spot) {
            prepared.outer = std::cos(l.outerCone * math::Pi * .5f);
            prepared.scale = 1.f / std::max(.0001f, std::cos(l.innerCone * math::Pi * .5f) - prepared.outer);
        }
        trace.lights.push_back(prepared);
    }

    OfflineFrame frame;
    frame.width = s.width;
    frame.height = s.height;
    frame.radiance.resize(size);
    frame.normal.resize(size);
    frame.depth.resize(size);
    std::vector<Row> rows(s.height);
    std::vector<Pixel> filter;
    if (s.denoise && s.diffuseBounces) filter.resize(size);
    const auto pass = [&](auto operation) {
        const auto row = [&](std::size_t y) {
            for (unsigned x = 0; x < s.width; ++x)
                if (!operation(x, unsigned(y), rows[y].stats)) {
                    rows[y].failed = true;
                    break;
                }
        };
        if (workers) workers->parallel_for(s.height, 1, row);
        else for (unsigned y = 0; y < s.height; ++y) row(y);
        return std::none_of(rows.begin(),rows.end(),[](const Row &r) { return r.failed; });
    };
    if (!pass([&](unsigned x,unsigned y,auto &sums) {
            return trace.pixel(x,y,frame,filter.empty() ? nullptr : filter.data(),sums);
        })) return fail("invalid primary ray or non-finite offline radiance");
    if (!filter.empty() && !pass([&](unsigned x,unsigned y,auto &sums) {
            return trace.filter_pixel(x,y,filter.data(),frame,sums);
        })) return fail("non-finite filtered radiance");
    if (stats) {
        *stats = {};
        for (const auto &row : rows) {
            stats->primaryRays += row.stats.primaryRays;
            stats->secondaryRays += row.stats.secondaryRays;
            stats->shadowRays += row.stats.shadowRays;
            stats->occludedRays += row.stats.occludedRays;
            stats->filteredPixels += row.stats.filteredPixels;
        }
    }
    out = std::move(frame);
    return true;
} catch (const std::exception &e) {
    error = e.what();
    return false;
}

bool write_offline_pfm(std::ostream &out, const OfflineFrame &frame, std::string &error) try {
    error.clear();
    if (!frame.width || !frame.height ||
        std::uint64_t(frame.width) * frame.height != frame.radiance.size() ||
        !std::all_of(frame.radiance.begin(),frame.radiance.end(),valid_rgb)) {
        error = "invalid linear RGB frame";
        return false;
    }
    static_assert(sizeof(Vec3) == 12 && sizeof(float) == 4);
    const std::uint16_t one = 1;
    const bool little = *reinterpret_cast<const unsigned char *>(&one) == 1;
    const auto header = "PF\n" + std::to_string(frame.width) + " " + std::to_string(frame.height)
                        + (little ? "\n-1.0\n" : "\n1.0\n");
    out.write(header.data(), std::streamsize(header.size()));
    for (auto y = frame.height; y && out; --y)
        out.write(reinterpret_cast<const char *>(frame.radiance.data() + std::size_t(y-1)*frame.width),
                  std::streamsize(frame.width * sizeof(Vec3)));
    if (!out) error = "offline PFM write failed";
    return bool(out);
} catch (const std::exception &e) {
    error = e.what();
    return false;
}
} // namespace shinkou::render
