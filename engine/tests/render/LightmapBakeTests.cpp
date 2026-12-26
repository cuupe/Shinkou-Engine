#include "shinkou/render/LightmapBake.h"
#include "shinkou/render/Renderer.h"
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstring>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <string_view>

namespace {
using namespace shinkou;
using namespace shinkou::render;

void check(bool value, const char *message) {
    if (!value) throw std::runtime_error(message);
}

std::vector<LightmapTriangle> plane(float z = 1, float right = 1) {
    const math::Vec3 normal{0, 0, -1};
    const PbrMeshVertex a{{-1, -1, z}, {0, 0}, normal}, b{{right, -1, z}, {1, 0}, normal},
                        c{{right, 1, z}, {1, 1}, normal}, d{{-1, 1, z}, {0, 1}, normal};
    return {{a, b, c}, {a, d, c}}; // opposite windings share a diagonal
}

std::uint16_t channel(const TextureDesc &texture, unsigned x, unsigned y, unsigned c = 0) {
    std::uint16_t value{};
    std::memcpy(&value, texture.initialData.data() + (y * texture.width + x) * 8 + c * 2, 2);
    return value;
}

TextureDesc bake(const std::vector<LightmapTriangle> &input, const std::vector<LightRenderItem> &lights,
                 const LightmapBakeSettings &settings, LightmapBakeStats &stats) {
    TextureDesc result;
    std::string error;
    if (!bake_lightmap(input, lights, settings, result, error, &stats))
        throw std::runtime_error(error);
    return result;
}

void coverage_and_shadows() {
    const LightmapBakeSettings settings{8, 8, 1};
    LightmapBakeStats stats;
    auto triangles = plane();
    LightRenderItem sun;
    sun.light.color = {2, 1, .5f};
    sun.light.intensity = math::Pi;
    sun.light.castsShadow = true;
    const auto lit = bake(triangles, {sun}, settings, stats);
    check(lit.formatKind == TextureFormat::RGBA16Float && lit.format == "rgba16f" &&
          lit.colorSpace == "linear" && lit.hdr && lit.initialData.size() == 8 * 8 * 8 &&
          stats.coveredTexels == 64 && !stats.paddedTexels && !stats.unsampledTriangles &&
          stats.shadowRays == 64 && !stats.occludedRays, "coverage and format");
    for (unsigned i = 0; i < 8; ++i)
        check(channel(lit, i, i, 0) == 0x4000 && channel(lit, i, i, 1) == 0x3c00 &&
              channel(lit, i, i, 2) == 0x3800 && channel(lit, i, i, 3) == 0x3c00,
              "linear irradiance over pi along shared edge");
    bake(triangles, {sun}, {13, 13, 0}, stats);
    check(stats.coveredTexels == 169 && stats.shadowRays == 169, "odd-sized shared edge");
    for (auto t : plane(.5f, 0)) {
        t.receivesLight = false;
        t.a.uv = t.b.uv = t.c.uv = {};
        triangles.push_back(t);
    }
    const auto shadow = bake(triangles, {sun}, settings, stats);
    check(stats.occludedRays == 32 && channel(shadow, 2, 3) == 0 &&
          channel(shadow, 2, 3, 3) == 0x3c00 && channel(shadow, 6, 3) == 0x4000,
          "opaque shadow caster");
    std::reverse(triangles.begin(), triangles.end());
    check(bake(triangles, {sun}, settings, stats).initialData == shadow.initialData,
          "independent of triangle order");
    sun.light.castsShadow = false;
    check(bake(triangles, {sun}, settings, stats).initialData == lit.initialData &&
          stats.shadowRays == 0, "shadow toggle");

    Renderer renderer(BackendApi::Null);
    check(renderer.initialize(), "null renderer");
    PbrMaterialDesc material;
    material.lightmap = renderer.create_texture(shadow);
    check(material.lightmap && validate_pbr_material(material).valid(), "lightmap upload");
}

void local_lights() {
    LightmapBakeSettings settings{1, 1, 0};
    LightmapBakeStats stats;
    LightRenderItem point;
    point.light.type = LightType::Point;
    point.light.range = std::sqrt(2.f);
    point.light.intensity = math::Pi;
    point.light.castsShadow = true;
    auto triangles = plane();
    for (auto t : plane(-1)) {
        t.receivesLight = false;
        triangles.push_back(t);
    }
    check(channel(bake(triangles, {point}, settings, stats), 0, 0) == 0x3880 &&
          stats.unsampledTriangles == 1 && !stats.occludedRays, "falloff and shadow ray limit");
    point.light.type = LightType::Spot;
    check(channel(bake(triangles, {point}, settings, stats), 0, 0) == 0x3880, "spot center");
    point.transform.scale.z = -1;
    check(channel(bake(triangles, {point}, settings, stats), 0, 0) == 0, "outside cone");
    point.light.type = LightType::Point;
    point.light.range = .5f;
    check(channel(bake(triangles, {point}, settings, stats), 0, 0) == 0, "outside range");
    point.light.visible = false;
    settings.ambientIrradiance = {math::Pi, 0, 0};
    check(channel(bake(triangles, {point}, settings, stats), 0, 0) == 0x3c00, "ambient");
}

void atlas_and_errors() {
    LightmapBakeSettings settings{8, 8, 1};
    settings.ambientIrradiance = {math::Pi, math::Pi, 0};
    LightmapBakeStats stats;
    auto triangles = plane();
    for (auto &t : triangles)
        for (auto *v : {&t.a, &t.b, &t.c})
            v->uv = v->uv * .5f + math::Vec2{.25f, .25f};
    auto texture = bake(triangles, {}, settings, stats);
    check(stats.coveredTexels == 16 && stats.paddedTexels == 20 &&
          channel(texture, 1, 1) == 0x3c00 && !channel(texture, 0, 1), "one ring padding");
    const auto before = texture.initialData;
    std::string error;
    const auto fails = [&] {
        check(!bake_lightmap(triangles, {}, settings, texture, error, &stats) &&
              !error.empty() && texture.initialData == before && stats.paddedTexels == 20,
              "invalid input must not modify output");
    };
    triangles.push_back(triangles.front());
    fails();
    triangles.pop_back();
    triangles[0].c.uv.x -= .0001f;
    fails(); // overlap too thin for detection by texel centers
    triangles[0].c.uv.x = 2;
    fails();
    triangles[0].c.uv = triangles[0].b.uv;
    fails();
    triangles = plane();
    triangles[0].a.position.x = std::numeric_limits<float>::quiet_NaN();
    fails();
    triangles = plane();
    settings.width = UINT32_MAX;
    fails();
    settings.width = 8;
    settings.shadowBias = 0;
    fails();
    settings.shadowBias = .001f;
    settings.coverageSamples = 2;
    fails();
}

TextureDesc occlusion(const std::vector<LightmapTriangle> &triangles,
                      const LightmapBakeSettings &settings, LightmapBakeStats &stats) {
    TextureDesc output;
    std::string error;
    if (!bake_occlusion_map(triangles, settings, output, error, &stats))
        throw std::runtime_error(error);
    return output;
}

void sky_visibility() {
    LightmapBakeSettings settings{1, 1, 0};
    LightmapBakeStats stats;
    auto triangles = plane();
    for (auto t : plane(.5f)) {
        t.receivesLight = false;
        triangles.push_back(t);
    }
    LightRenderItem sun;
    sun.light.intensity = math::Pi;
    settings.ambientIrradiance = {math::Pi, 0, 0};
    const auto original = bake(triangles, {sun}, settings, stats);
    check(!stats.aoRays && channel(original, 0, 0) == 0x4000, "default sky changed");
    // From the center a unit-length ray hits the quad at distance .5
    // exactly when cos(theta) >= .5. Its cosine-weighted visibility is .25.
    settings.aoSamples = 64;
    auto map = occlusion(triangles, settings, stats);
    check(stats.coveredTexels == 1 && stats.coveredSamples == 1 && stats.aoRays == 64 &&
          stats.occludedAoRays == 48 && !stats.shadowRays && map.format == "rgba8" &&
          map.formatKind == TextureFormat::RGBA8Unorm && map.colorSpace == "linear" &&
          !map.hdr && map.initialData == std::vector<std::uint8_t>{64,64,64,255},
          "analytic cosine-weighted visibility");
    auto lightmap = bake(triangles, {sun}, settings, stats);
    check(channel(lightmap, 0, 0) == 0x3d00 && channel(lightmap, 0, 0, 1) == 0x3c00 &&
          stats.aoRays == 64 && !stats.shadowRays, "AO changed direct light");
    sun.light.castsShadow = true;
    lightmap = bake(triangles, {sun}, settings, stats);
    check(channel(lightmap, 0, 0) == 0x3400 && stats.shadowRays == 1 &&
          stats.occludedRays == 1 && stats.occludedAoRays == 48, "direct and sky occlusion");
    settings.ambientIrradiance = {};
    bake(triangles, {sun}, settings, stats);
    check(!stats.aoRays && stats.shadowRays == 1, "zero ambient issued AO rays");
    settings.aoDistance = .49f;
    check(occlusion(triangles, settings, stats).initialData[0] == 255 &&
          !stats.occludedAoRays, "AO passed its distance limit");
    settings.aoDistance = 1;
    for (auto &t : triangles) t.castsShadow = false;
    check(occlusion(triangles, settings, stats).initialData[0] == 255 && !stats.aoRays,
          "empty caster scene");
    std::string error;
    const auto before = map.initialData;
    const auto fails = [&] {
        check(!bake_occlusion_map(triangles, settings, map, error, &stats) && !error.empty() &&
              before == map.initialData && stats.coveredSamples == 1, "invalid AO changed output");
    };
    settings.aoSamples = 0;
    fails();
    settings.aoSamples = 1025;
    fails();
    settings.aoSamples = 1;
    settings.aoDistance = settings.shadowBias;
    fails();
    settings.aoDistance = std::numeric_limits<float>::infinity();
    fails();
}

void subpixel_coverage() {
    LightmapBakeSettings settings{35, 33, 0};
    settings.coverageSamples = 4;
    LightmapBakeStats stats;
    auto triangles = plane();
    LightRenderItem sun;
    sun.light.intensity = math::Pi;
    sun.light.castsShadow = true;
    bake(triangles, {sun}, settings, stats);
    check(stats.coveredTexels == 35*33 && stats.coveredSamples == 35*33*4 &&
          !stats.unsampledTriangles && stats.shadowRays == stats.coveredSamples,
          "odd atlas multi-tile shared edges");
    settings.width = settings.height = 1;
    for (auto t : plane(.5f, 0)) {
        t.receivesLight = false;
        triangles.push_back(t);
    }
    const auto shadow = bake(triangles, {sun}, settings, stats);
    check(channel(shadow, 0, 0) == 0x3800 && stats.occludedRays == 2 &&
          stats.coveredTexels == 1 && stats.coveredSamples == 4, "subpixel shadow average");
    settings.aoSamples = 32;
    const auto map = occlusion(triangles, settings, stats);
    check(stats.aoRays == 128, "AO rays per sample");
    std::reverse(triangles.begin(), triangles.end());
    check(occlusion(triangles, settings, stats).initialData == map.initialData,
          "AO depends on triangle order");
    auto tiny = plane();
    for (auto &t : tiny)
        for (auto *v : {&t.a, &t.b, &t.c}) v->uv = v->uv * .375f;
    check(channel(bake(tiny, {sun}, settings, stats), 0, 0) == 0x3c00 &&
          stats.coveredSamples == 1 && stats.unsampledTriangles == 1,
          "edge coverage darkened a tiny UV chart");
    settings.coverageSamples = 1;
    TextureDesc empty;
    std::string error;
    check(!bake_lightmap(tiny, {sun}, settings, empty, error), "unexpected center coverage");

    settings.width = settings.height = 8;
    settings.padding = 1;
    triangles = plane();
    for (auto &t : triangles)
        for (auto *v : {&t.a, &t.b, &t.c}) v->uv = v->uv * .5f + math::Vec2{.25f,.25f};
    for (auto t : plane(.99f)) {
        t.receivesLight = false;
        triangles.push_back(t);
    }
    const auto padded = occlusion(triangles, settings, stats);
    check(stats.coveredTexels == 16 && stats.paddedTexels == 20 &&
          padded.initialData[0] == 255 && padded.initialData[3] == 0 &&
          padded.initialData[9*4] == 0 && padded.initialData[9*4+3] == 255,
          "black AO and neutral uncovered texels");
    settings.padding = 2;
    occlusion(triangles, settings, stats);
    check(stats.paddedTexels == 48, "padding frontiers");
}

void material_binding() {
    Renderer renderer(BackendApi::Null);
    check(renderer.initialize(), "AO null renderer");
    LightmapBakeSettings settings{8,8,1};
    settings.aoSamples = 8;
    LightmapBakeStats stats;
    PbrMaterialDesc material;
    material.occlusionTexture = renderer.create_texture(occlusion(plane(), settings, stats));
    PbrMaterialLibrary library;
    check(material.occlusionTexture && library.initialize(renderer, "rgba8"), "AO texture upload");
    const auto handle = library.create_material(renderer, material);
    const auto *desc = renderer.resource_description(handle);
    check(desc && std::holds_alternative<MaterialDesc>(*desc), "AO material creation");
    const auto &bindings = std::get<MaterialDesc>(*desc).bindings;
    check(std::any_of(bindings.begin(), bindings.end(), [&](const DescriptorBinding &binding) {
        return binding.slot == 8 && binding.name == "Occlusion" &&
               binding.resource.id == material.occlusionTexture.id;
    }), "PBR AO texture binding");
    library.release(renderer);
    renderer.destroy_resource(material.occlusionTexture);
}

void benchmark() {
    LightmapBakeSettings settings{128,96,1};
    settings.aoSamples = 16;
    auto triangles = plane();
    for (auto t : plane(.5f, 0)) {
        t.receivesLight = false;
        triangles.push_back(t);
    }
    for (unsigned coverage : {1u, 4u}) {
        settings.coverageSamples = coverage;
        LightmapBakeStats stats;
        std::array<double, 5> times{};
        const auto reference = occlusion(triangles, settings, stats);
        for (auto &elapsed : times) {
            const auto start = std::chrono::steady_clock::now();
            const auto result = occlusion(triangles, settings, stats);
            elapsed = std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() - start).count();
            check(reference.initialData == result.initialData, "non-repeatable AO output");
        }
        std::sort(times.begin(), times.end());
        std::cout << "AO 128x96 coverage=" << coverage << " rays=" << stats.aoRays
                  << " median_ms=" << times[times.size()/2] << '\n';
    }
}
} // namespace

int main(int argc, char **argv) {
    try {
        if (argc == 2 && std::string_view(argv[1]) == "--benchmark") {
            benchmark();
            return 0;
        }
        coverage_and_shadows();
        local_lights();
        atlas_and_errors();
        sky_visibility();
        subpixel_coverage();
        material_binding();
        std::cout << "Lightmap bake tests passed\n";
        return 0;
    } catch (const std::exception &e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
