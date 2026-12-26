#include "shinkou/render/LightmapBake.h"
#include "shinkou/MathSpatial.h"
#include "shinkou/render/GpuFeatures.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <limits>

namespace shinkou::render {
namespace {
using math::Vec2;
using math::Vec3;

bool finite(Vec3 v) {
    return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z);
}
bool valid_uv(Vec2 p) {
    return p.x >= 0 && p.y >= 0 && p.x <= 1 && p.y <= 1;
}

struct Edge {
    Vec2 a, b;
    double evaluate(double x, double y) const {
        // Always subtract the same endpoint on shared edges. This also
        // makes opposite orientations exact negatives on odd-sized atlases.
        if (a.y > b.y || (a.y == b.y && a.x > b.x))
            return (double(a.y) - b.y) * (x - b.x) - (double(a.x) - b.x) * (y - b.y);
        return (double(b.x) - a.x) * (y - a.y) - (double(b.y) - a.y) * (x - a.x);
    }
    double evaluate(Vec2 p) const { return evaluate(p.x, p.y); }
    // Half-open coverage assigns a center on a shared edge to one face.
    bool covers(double distance) const {
        return distance > 0 || (distance == 0 && (a.y > b.y || (a.y == b.y && a.x < b.x)));
    }
};

double area(const LightmapTriangle &t) {
    return Edge{t.a.uv, t.b.uv}.evaluate(t.c.uv);
}

bool separated(const LightmapTriangle &t, const LightmapTriangle &other) {
    const double sign = area(t) > 0 ? 1 : -1;
    for (const auto e : {Edge{t.a.uv, t.b.uv}, Edge{t.b.uv, t.c.uv}, Edge{t.c.uv, t.a.uv}}) {
        if (sign * e.evaluate(other.a.uv) <= 0 && sign * e.evaluate(other.b.uv) <= 0 &&
            sign * e.evaluate(other.c.uv) <= 0)
            return true;
    }
    return false;
}

// Check chart interiors in UV space, including overlaps smaller than a texel.
// Shared edges and vertices are legal. Shadow-only faces have no chart.
bool validate_atlas(const std::vector<LightmapTriangle> &triangles, math::StaticBvh &bvh,
                    std::string &error) {
    std::vector<math::BvhPrimitive> charts;
    const auto uv = [](Vec2 p) { return Vec3{p.x, p.y, 0}; };
    for (std::uint32_t i = 0; i < triangles.size(); ++i) {
        const auto &t = triangles[i];
        const auto n = math::Cross(t.b.position - t.a.position, t.c.position - t.a.position);
        if (!finite(t.a.position) || !finite(t.b.position) || !finite(t.c.position) ||
            !finite(n) || (n.x == 0 && n.y == 0 && n.z == 0)) {
            error = "Invalid world geometry on triangle " + std::to_string(i);
            return false;
        }
        if (!t.receivesLight) continue;
        if (!finite(t.a.normal) || !finite(t.b.normal) || !finite(t.c.normal) ||
            !valid_uv(t.a.uv) || !valid_uv(t.b.uv) || !valid_uv(t.c.uv) || area(t) == 0) {
            error = "Invalid normal or UV0 on triangle " + std::to_string(i);
            return false;
        }
        const math::Triangle chart{uv(t.a.uv), uv(t.b.uv), uv(t.c.uv)};
        charts.push_back({math::Bounds(chart), i});
    }
    if (charts.empty()) {
        error = "No lightmap receivers";
        return false;
    }
    bvh.build({charts.data(), charts.size()});
    for (const auto &chart : charts) {
        const auto &a = triangles[chart.id];
        bvh.query(chart.bounds, [&](std::uint32_t j) {
            if (j >= chart.id || !error.empty()) return;
            const auto &b = triangles[j];
            if (!separated(a, b) && !separated(b, a))
                error = "UV0 overlap between triangles " + std::to_string(j) + " and " +
                        std::to_string(chart.id);
        });
        if (!error.empty()) return false;
    }
    return true;
}

Vec3 unit(Vec3 n) {
    const auto scale = std::max({std::abs(n.x), std::abs(n.y), std::abs(n.z)});
    if (!(scale > 0) || !std::isfinite(scale)) return {};
    const Vec3 v{n.x / scale, n.y / scale, n.z / scale};
    return v / std::sqrt(math::LengthSquared(v));
}

struct Light {
    LightComponent source;
    Vec3 position, axis;
    float outer{}, coneScale{};
};

bool prepare_lights(const std::vector<LightRenderItem> &input, std::vector<Light> &lights,
                    std::string &error) {
    for (const auto &item : input) {
        const auto &l = item.light;
        if (!l.visible) continue;
        const auto validation = validate_light_component(l);
        if (!validation.errors.empty()) {
            error = validation.errors.front();
            return false;
        }
        if ((l.type != LightType::Directional && l.type != LightType::Point &&
             l.type != LightType::Spot) || !finite(item.transform.position)) {
            error = "Invalid light type or position";
            return false;
        }
        if (l.intensity == 0) continue;
        Light light{l, item.transform.position, {}};
        if (l.type != LightType::Point) {
            const auto m = math::TransformMatrix(item.transform);
            light.axis = unit(math::TransformVector(m, {0, 0, 1}));
            if (!finite(light.axis) || math::LengthSquared(light.axis) < .5f) {
                error = "Invalid directional or spot light axis";
                return false;
            }
        }
        if (l.type == LightType::Spot) {
            light.outer = std::cos(l.outerCone * math::Pi * .5f);
            const float inner = std::cos(l.innerCone * math::Pi * .5f);
            light.coneScale = 1.f / std::max(.0001f, inner - light.outer);
        }
        lights.push_back(light);
    }
    return true;
}

std::array<float, 3> xyz(Vec3 v) { return {v.x, v.y, v.z}; }

// Hammersley points mapped onto the unit disk then lifted onto the upper
// hemisphere. The cosine-weighted PDF makes uniform-sky visibility a mean.
std::vector<Vec3> hemisphere(unsigned samples) {
    std::vector<Vec3> directions;
    directions.reserve(samples);
    for (unsigned i = 0; i < samples; ++i) {
        float reversed = 0, weight = .5f;
        for (unsigned n = i; n; n >>= 1, weight *= .5f)
            if (n & 1u) reversed += weight;
        const float u = (float(i) + .5f) / samples;
        const float r = std::sqrt(u), angle = 2 * math::Pi * reversed;
        directions.push_back({r * std::cos(angle), r * std::sin(angle), std::sqrt(1 - u)});
    }
    return directions;
}

float sky_visibility(Vec3 position, Vec3 normal, unsigned sample,
                     const std::vector<Vec3> &directions, const RayScene &scene,
                     const LightmapBakeSettings &settings, LightmapBakeStats &stats) {
    // Decorrelate neighboring samples without RNG state or dependence on
    // triangle traversal order. Rotate the basis only once per sample.
    unsigned phase = (sample + 1) * 0x9e3779b9u;
    phase = (phase ^ (phase >> 16)) * 0x85ebca6bu;
    const float angle = float(phase >> 8) * (2 * math::Pi / 16777216.f);
    const auto axis = std::abs(normal.z) < .9f ? Vec3{0,0,1} : Vec3{0,1,0};
    const auto x = unit(math::Cross(axis, normal));
    const auto tangent = x * std::cos(angle) + math::Cross(normal, x) * std::sin(angle);
    const auto bitangent = math::Cross(normal, tangent);
    TraceRay ray{xyz(position), settings.shadowBias, {}, settings.aoDistance};
    unsigned blocked = 0;
    for (const auto &d : directions) {
        ray.direction = xyz(tangent * d.x + bitangent * d.y + normal * d.z);
        blocked += scene.intersect(ray).hit();
    }
    stats.aoRays += directions.size();
    stats.occludedAoRays += blocked;
    return float(directions.size() - blocked) / float(directions.size());
}

Vec3 illuminate(Vec3 position, Vec3 normal, const std::vector<Light> &lights,
                const RayScene &scene, const LightmapBakeSettings &settings,
                LightmapBakeStats &stats, Vec3 sum) {
    for (const auto &light : lights) {
        const auto &l = light.source;
        Vec3 direction = -light.axis;
        float attenuation = 1, limit = std::numeric_limits<float>::max();
        if (l.type != LightType::Directional) {
            const auto delta = light.position - position;
            const auto squared = math::LengthSquared(delta);
            if (!(squared > 0) || !std::isfinite(squared)) continue;
            const float range = std::max(l.range, .001f);
            const float d2 = std::max(squared, .0001f);
            const float ratio = d2 / (range * range);
            if (ratio >= 1) continue;
            const float distance = std::sqrt(squared);
            direction = delta * (1.f / distance);
            limit = std::nextafter(distance, 0.f);
            // Match PbrForward's finite-range inverse-square falloff.
            const float falloff = 1.f - ratio * ratio;
            attenuation = falloff * falloff / d2;
            if (l.type == LightType::Spot) {
                const auto angle = math::Dot(-direction, light.axis);
                const auto t = std::clamp((angle - light.outer) * light.coneScale, 0.f, 1.f);
                attenuation *= t * t * (3.f - 2.f * t);
            }
        }
        const float cosine = math::Dot(normal, direction);
        if (cosine <= 0 || attenuation <= 0) continue;
        if (l.castsShadow && scene.revision() && limit > settings.shadowBias) {
            const TraceRay ray{xyz(position), settings.shadowBias, xyz(direction), limit};
            ++stats.shadowRays;
            if (scene.intersect(ray).hit()) {
                ++stats.occludedRays;
                continue;
            }
        }
        const double flux = double(l.intensity) * attenuation * cosine;
        for (unsigned c = 0; c < 3; ++c)
            sum[c] = float(std::min(double(sum[c]) + l.color[c] * flux, 65504. * math::Pi));
    }
    return sum / math::Pi;
}

// Non-negative, finite binary16 with saturation, including subnormal values.
std::uint16_t half(float v) {
    if (!(v > 0)) return 0;
    if (v >= 65504) return 0x7bff;
    if (v < 0x1p-14f) return std::uint16_t(v * 16777216.f + .5f);
    std::uint32_t bits;
    std::memcpy(&bits, &v, sizeof(bits));
    return std::uint16_t((bits - 0x38000000u + 4095u + ((bits >> 13) & 1u)) >> 13);
}

struct Region {
    unsigned x0, y0, x1, y1;
};

template <unsigned Grid, class Emit>
bool rasterize(const LightmapTriangle &t, const LightmapBakeSettings &settings,
               Region region, Emit emit) {
    // Reorder only the UV rasterizer. Fallback normals retain world winding.
    const auto face = unit(math::Cross(t.b.position - t.a.position, t.c.position - t.a.position));
    const double signedArea = area(t);
    const auto &a = t.a;
    const auto &b = signedArea > 0 ? t.b : t.c;
    const auto &c = signedArea > 0 ? t.c : t.b;
    const auto vertexNormal = [&](Vec3 n) {
        const auto normalized = unit(n);
        return math::LengthSquared(normalized) > .5f ? normalized : face;
    };
    const auto na = vertexNormal(a.normal), nb = vertexNormal(b.normal), nc = vertexNormal(c.normal);
    const Edge oppositeA{b.uv, c.uv}, oppositeB{c.uv, a.uv}, oppositeC{a.uv, b.uv};
    const double w = settings.width * Grid, h = settings.height * Grid;
    const auto x0 = std::max(region.x0*Grid, unsigned(w * std::min({a.uv.x, b.uv.x, c.uv.x})));
    const auto y0 = std::max(region.y0*Grid, unsigned(h * std::min({a.uv.y, b.uv.y, c.uv.y})));
    const auto x1 = std::min(region.x1*Grid, unsigned(std::ceil(w * std::max({a.uv.x, b.uv.x, c.uv.x}))));
    const auto y1 = std::min(region.y1*Grid, unsigned(std::ceil(h * std::max({a.uv.y, b.uv.y, c.uv.y}))));
    bool hit = false;
    for (auto y = y0; y < y1; ++y) {
        const double v = (y + .5) / h;
        for (auto x = x0; x < x1; ++x) {
            const double u = (x + .5) / w;
            const auto da = oppositeA.evaluate(u, v), db = oppositeB.evaluate(u, v);
            const auto dc = oppositeC.evaluate(u, v);
            if (!oppositeA.covers(da) || !oppositeB.covers(db) || !oppositeC.covers(dc)) continue;
            const auto total = std::abs(signedArea);
            const float wa = float(da / total), wb = float(db / total), wc = float(dc / total);
            const auto position = a.position * wa + b.position * wb + c.position * wc;
            auto normal = unit(na * wa + nb * wb + nc * wc);
            if (math::LengthSquared(normal) < .5f) normal = face;
            emit(x/Grid, y/Grid, (y%Grid)*Grid + x%Grid, position, normal);
            hit = true;
        }
    }
    return hit;
}

// Query the existing UV BVH in small tiles. Keep each subpixel separate until
// resolve so adjacent triangles can share a texel without order-dependent sums.
template <class Shade, class Store>
void multisample(const std::vector<LightmapTriangle> &triangles, const math::StaticBvh &charts,
                 const LightmapBakeSettings &settings, LightmapBakeStats &stats,
                 Shade shade, Store store) {
    constexpr unsigned side = 32;
    struct Pixel {
        std::array<Vec3, 4> values;
        unsigned count{};
    };
    std::vector<Pixel> tile(side*side);
    std::vector<bool> sampled(triangles.size());
    const auto w = settings.width, h = settings.height;
    for (unsigned y = 0; y < h; y += side) {
        for (unsigned x = 0; x < w; x += side) {
            const Region rect{x, y, std::min(x+side, w), std::min(y+side, h)};
            std::fill(tile.begin(), tile.end(), Pixel{});
            const math::Aabb box{{float(x)/w, float(y)/h, 0},
                                 {float(rect.x1)/w, float(rect.y1)/h, 0}};
            const auto emit = [&](unsigned u, unsigned v, unsigned s, Vec3 p, Vec3 n) {
                auto &pixel = tile[(v-y)*side + u-x];
                pixel.values[s] = shade(v*w + u, s, p, n);
                ++pixel.count;
            };
            charts.query(box, [&](unsigned i) {
                if (rasterize<2>(triangles[i], settings, rect, emit))
                    sampled[i] = true;
            });
            for (auto v = y; v < rect.y1; ++v)
                for (auto u = x; u < rect.x1; ++u) {
                    const auto &pixel = tile[(v-y)*side + u-x];
                    if (!pixel.count) continue;
                    const auto &c = pixel.values;
                    store(v*w + u, ((c[0]+c[1]) + (c[2]+c[3])) / float(pixel.count));
                }
        }
    }
    for (std::size_t i = 0; i < triangles.size(); ++i)
        if (triangles[i].receivesLight && !sampled[i]) ++stats.unsampledTriangles;
}

// Expand one ring at a time. Alpha marks occupied texels, including black
// shadows, so no color can overwrite a valid texel or jump across a chart.
void pad(TextureDesc &texture, unsigned rings, LightmapBakeStats &stats) {
    const unsigned w = texture.width, h = texture.height;
    if (!rings || stats.coveredTexels == w * h) return;
    auto *bytes = texture.initialData.data();
    const unsigned stride = texture.hdr ? 8 : 4;
    const auto occupied = [&](unsigned i) {
        const auto end = (i+1)*stride;
        return bytes[end-1] || (stride == 8 && bytes[end-2]);
    };
    // Keep only the current and next boundary rings.
    std::vector<unsigned> pending, next;
    const auto expand = [&](unsigned i, bool findBoundary) {
        const unsigned x = i % w, y = i / w;
        for (auto v = y ? y - 1 : 0; v <= std::min(y + 1, h - 1); ++v) {
            for (auto u = x ? x - 1 : 0; u <= std::min(x + 1, w - 1); ++u) {
                const auto j = v*w + u;
                if (occupied(j)) continue;
                if (findBoundary) {
                    next.push_back(i);
                    return;
                }
                std::memcpy(bytes + j*stride, bytes + i*stride, stride);
                next.push_back(j);
                ++stats.paddedTexels;
            }
        }
    };
    for (unsigned i = 0; i < w*h; ++i)
        if (occupied(i)) expand(i, true);
    for (unsigned ring = 0; ring < rings && !next.empty(); ++ring) {
        pending.swap(next);
        next.clear();
        for (auto i : pending) expand(i, false);
    }
}

bool bake(const std::vector<LightmapTriangle> &triangles, const std::vector<LightRenderItem> &lights,
          const LightmapBakeSettings &settings, TextureDesc &output, std::string &error,
          LightmapBakeStats *stats, bool aoOnly) {
    error.clear();
    const auto ambient = settings.ambientIrradiance;
    if (!settings.width || !settings.height || settings.width > 4096 || settings.height > 4096 ||
        !(settings.shadowBias > 0) || !std::isfinite(settings.shadowBias) || !finite(ambient) ||
        ambient.x < 0 || ambient.y < 0 || ambient.z < 0 ||
        triangles.size() > UINT32_MAX / sizeof(RayTriangle)) {
        error = "Invalid lightmap size, bias, ambient irradiance or triangle count";
        return false;
    }
    if (settings.coverageSamples != 1 && settings.coverageSamples != 4) {
        error = "Lightmap coverageSamples must be 1 or 4";
        return false;
    }
    if ((aoOnly && !settings.aoSamples) || settings.aoSamples > 1024 ||
        (settings.aoSamples && (!std::isfinite(settings.aoDistance) ||
                                settings.aoDistance <= settings.shadowBias))) {
        error = "AO needs 1-1024 rays and a finite distance greater than the ray bias";
        return false;
    }
    std::vector<Light> prepared;
    math::StaticBvh charts;
    if (!prepare_lights(lights, prepared, error) || !validate_atlas(triangles, charts, error))
        return false;
    if (settings.coverageSamples == 1) charts = {};
    const bool ao = settings.aoSamples && (aoOnly || ambient.x || ambient.y || ambient.z);
    RayScene scene;
    if (ao || std::any_of(prepared.begin(), prepared.end(),
                          [](const Light &l) { return l.source.castsShadow; })) {
        std::vector<RayTriangle> casters;
        casters.reserve(std::count_if(triangles.begin(), triangles.end(),
                                      [](const auto &t) { return t.castsShadow; }));
        for (const auto &t : triangles)
            if (t.castsShadow)
                casters.push_back({xyz(t.a.position), xyz(t.b.position), xyz(t.c.position)});
        if (!casters.empty() && !scene.build(std::move(casters), error)) return false;
    }
    TextureDesc texture;
    texture.width = settings.width;
    texture.height = settings.height;
    texture.format = aoOnly ? "rgba8" : "rgba16f";
    texture.formatKind = aoOnly ? TextureFormat::RGBA8Unorm : TextureFormat::RGBA16Float;
    texture.hdr = !aoOnly;
    const unsigned size = texture.width * texture.height;
    texture.initialData.resize(size * (aoOnly ? 4 : 8));
    if (aoOnly)
        for (unsigned i = 0; i < size; ++i) {
            auto *p = texture.initialData.data() + i*4;
            p[0] = p[1] = p[2] = 255; // Neutral outside the padded charts.
        }
    LightmapBakeStats counts{};
    const auto directions = hemisphere(ao && scene.revision() ? settings.aoSamples : 0);
    const auto shade = [&](unsigned index, unsigned sample, Vec3 position, Vec3 normal) {
        ++counts.coveredSamples;
        const float visibility = directions.empty() ? 1.f :
            sky_visibility(position, normal, index*4 + sample, directions, scene, settings, counts);
        if (aoOnly) return Vec3{visibility, visibility, visibility};
        return illuminate(position, normal, prepared, scene, settings, counts, ambient * visibility);
    };
    const auto store = [&](unsigned index, Vec3 rgb) {
        if (aoOnly) {
            const auto value = std::uint8_t(std::clamp(rgb.x, 0.f, 1.f) * 255.f + .5f);
            auto *p = texture.initialData.data() + index*4;
            p[0] = p[1] = p[2] = value;
            p[3] = 255;
        } else {
            const std::uint16_t pixel[] = {half(rgb.x), half(rgb.y), half(rgb.z), 0x3c00};
            std::memcpy(texture.initialData.data() + index * 8, pixel, sizeof(pixel));
        }
        ++counts.coveredTexels;
    };
    if (settings.coverageSamples == 1) {
        const Region all{0, 0, settings.width, settings.height};
        const auto emit = [&](unsigned x, unsigned y, unsigned s, Vec3 p, Vec3 n) {
            const auto i = y * settings.width + x;
            store(i, shade(i, s, p, n));
        };
        for (const auto &t : triangles)
            if (t.receivesLight && !rasterize<1>(t, settings, all, emit))
                ++counts.unsampledTriangles;
    } else {
        multisample(triangles, charts, settings, counts, shade, store);
    }
    if (!counts.coveredTexels) {
        error = settings.coverageSamples == 1 ? "No UV0 chart covers a texel center at this resolution"
                                              : "No UV0 chart covers a sample at this resolution";
        return false;
    }
    pad(texture, settings.padding, counts);
    output = std::move(texture);
    if (stats) *stats = counts;
    return true;
}
} // namespace

bool bake_lightmap(const std::vector<LightmapTriangle> &triangles,
                   const std::vector<LightRenderItem> &lights,
                   const LightmapBakeSettings &settings, TextureDesc &output,
                   std::string &error, LightmapBakeStats *stats) {
    return bake(triangles, lights, settings, output, error, stats, false);
}

bool bake_occlusion_map(const std::vector<LightmapTriangle> &triangles,
                        const LightmapBakeSettings &settings, TextureDesc &output,
                        std::string &error, LightmapBakeStats *stats) {
    return bake(triangles, {}, settings, output, error, stats, true);
}
} // namespace shinkou::render
