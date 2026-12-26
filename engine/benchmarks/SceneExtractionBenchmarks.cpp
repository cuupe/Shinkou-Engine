#include "shinkou/render/Renderer.h"
#include "shinkou/render/StaticMeshPage.h"
#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <iomanip>
#include <iostream>
#include <stdexcept>
#include <string_view>
#include <utility>
#include <vector>

namespace {
using namespace shinkou;
using namespace shinkou::render;
using Clock = std::chrono::steady_clock;
constexpr unsigned width = 1280, height = 720, pageSide = 32;
constexpr float aspect = float(width) / height;

void check(bool ok, const char *message) {
    if (!ok)
        throw std::runtime_error(message);
}

MeshRendererComponent make_mesh(Renderer &renderer) {
    constexpr float vertices[]{-.25f, -.25f, 0, 0, .25f, 0, .25f, -.25f, 0};
    BufferDesc vb{sizeof(vertices), 12, true, false, {}};
    vb.initialData.resize(sizeof(vertices));
    std::memcpy(vb.initialData.data(), vertices, sizeof(vertices));
    PipelineDesc pipeline;
    pipeline.name = "extraction";
    pipeline.vertexShader = 1;
    pipeline.fragmentShader = 2;
    pipeline.vertexInput = true;
    MeshRendererComponent mesh;
    mesh.vertexBuffer = renderer.create_buffer(vb);
    mesh.indexBuffer = renderer.create_buffer({6, 2, false, true, {0, 0, 1, 0, 2, 0}});
    mesh.material = renderer.create_material({"opaque", renderer.create_pipeline(pipeline), {}});
    mesh.indexCount = 3;
    mesh.boundsRadius = .4f;
    check(mesh.vertexBuffer && mesh.indexBuffer && mesh.material, "null mesh setup failed");
    return mesh;
}

// Use one resident detail per page. No LOD changes, entity churn or streaming IO
// during the trajectory. Static and moving instances share one opaque material.
std::vector<Entity> populate(World &world, MeshRendererComponent mesh, unsigned side, unsigned moving) {
    auto &ecs = world.ecs();
    const unsigned count = side * side;
    ecs.reserve(count + count / (pageSide * pageSide) + moving + 1);
    std::vector<Entity> ids(count);
    ecs.create_batch(ecs.store().empty_archetype(), ids.data(), count);
    unsigned index = 0;
    for (unsigned row = 0; row < side; row += pageSide) {
        for (unsigned col = 0; col < side; col += pageSide) {
            std::vector<StaticMeshInstance> instances;
            instances.reserve(pageSide * pageSide);
            for (unsigned z = 0; z < pageSide; ++z)
                for (unsigned x = 0; x < pageSide; ++x) {
                    const math::Vec3 p{float(x) + .5f, float(z % 8) - 3.5f, float(z) + .5f};
                    instances.push_back({ids[index++], mesh, math::Translation(p)});
                }
            StaticMeshPageComponent page;
            page.origin = {double(col), 0, double(row)};
            page.detail = StaticMeshPage::build(std::move(instances));
            ecs.emplace<StaticMeshPageComponent>(ecs.create(), std::move(page));
        }
    }
    const auto sun = ecs.create();
    ecs.emplace<TransformComponent>(sun, TransformComponent{});
    ecs.emplace<LightComponent>(sun, LightComponent{});
    std::vector<Entity> actors(moving);
    for (auto &actor : actors) {
        actor = ecs.create();
        ecs.emplace<TransformComponent>(actor, TransformComponent{});
        ecs.emplace<MeshRendererComponent>(actor, mesh);
    }
    return actors;
}

RenderView advance(World &world, const std::vector<Entity> &actors, unsigned side, unsigned frame) {
    CameraComponent camera;
    camera.orthographic = true;
    camera.orthographicSize = 9;
    camera.nearPlane = .25f;
    camera.farPlane = 12;
    math::Transform pose;
    pose.position = {10.125f + float((frame * 7) % (side - 20)), 0,
                     5.125f + float((frame * 5) % (side - 20))};
    for (unsigned i = 0; i < actors.size(); ++i) {
        // Half of the moving meshes stay behind the eye.
        const math::Vec3 p{float(i % 16) - 7.5f + .0625f * float(frame % 5),
                           float(i % 8) - 3.5f, (i % 2 ? -1.f : 1.f) * (2 + float(i / 32))};
        world.ecs().get<TransformComponent>(actors[i]).local.position = pose.position + p;
    }
    return make_render_view(camera, pose, aspect);
}

struct Metrics {
    double cold{};
    std::vector<double> samples;
    std::size_t candidates{}, rejected{}, visible{}, reused{}, rebuilt{};

    void record(unsigned frame, double elapsed, const RenderSceneStats &stats) {
        if (!frame) {
            cold = elapsed;
            return;
        }
        samples.push_back(elapsed);
        candidates += stats.staticCandidates;
        rejected += stats.rejectedPages;
        visible += stats.visibleMeshes;
        reused += stats.rayPagesReused;
        rebuilt += stats.rayPagesRebuilt;
    }

    void report(const char *path) {
        std::sort(samples.begin(), samples.end());
        const double n = double(samples.size());
        std::cout << "path=" << path << " cold_ms=" << cold
                  << " hot_p50_ms=" << samples[(samples.size() - 1) / 2]
                  << " hot_p95_ms=" << samples[(samples.size() * 95 + 99) / 100 - 1]
                  << " visible_mean=" << visible / n << " static_candidates_mean=" << candidates / n
                  << " rejected_pages_mean=" << rejected / n
                  << " ray_pages_reused_mean=" << reused / n
                  << " ray_pages_rebuilt_mean=" << rebuilt / n << '\n';
    }
};

void check_visible(const RenderScene &reference, const RenderScene &scene) {
    check(scene.meshes().size() == reference.meshes().size(), "visible count mismatch");
    for (std::size_t i = 0; i < scene.meshes().size(); ++i) {
        const auto &a = reference.meshes()[i], &b = scene.meshes()[i];
        check(a.entity.id == b.entity.id && !std::memcmp(a.transform.m, b.transform.m, sizeof(a.transform.m)),
              "visible order or transform changed");
    }
}

void check_rays(const RenderScene &full, const RenderScene &rays, unsigned total) {
    check(full.shadow_meshes().size() == total && rays.shadow_meshes().size() == total &&
          full.shadow_materials().size() == total && rays.shadow_materials().size() == total &&
          rays.lights().size() == 1, "missing ray geometry, material or light");
    for (unsigned i = 0; i < total; ++i) {
        const auto &a = full.shadow_meshes()[i], &b = rays.shadow_meshes()[i];
        check(a.vertexBuffer.id == b.vertexBuffer.id && a.indexBuffer.id == b.indexBuffer.id &&
              a.indexCount == b.indexCount && a.firstIndex == b.firstIndex &&
              a.vertexOffset == b.vertexOffset && full.shadow_materials()[i].id == rays.shadow_materials()[i].id &&
              !std::memcmp(a.transform.m, b.transform.m, sizeof(a.transform.m)),
              "ray draw differs from full extraction");
    }
}

void run(Renderer &renderer, MeshRendererComponent mesh, unsigned side, unsigned frames, unsigned moving) {
    World world;
    const auto actors = populate(world, mesh, side, moving);
    const auto count = side * side, total = count + moving, pages = count / (pageSide * pageSide);
    RasterExtraction raster;
    raster.width = width;
    raster.height = height;
    raster.shadows.enabled = false;
    RenderScene full, camera, split, rays;
    auto withRays = raster;
    withRays.rayScene = &rays;
    std::array<Metrics, 3> metrics;
    std::uint64_t revision = 0;
    std::size_t minOffscreen = total;
    for (unsigned frame = 0; frame <= frames; ++frame) {
        const auto view = advance(world, actors, side, frame);
        // Rotate the order to distribute cache and CPU frequency effects. All
        // validation, including the full draw comparison, is outside timings.
        for (unsigned step = 0; step < 3; ++step) {
            const auto path = (frame + step) % 3;
            const auto start = Clock::now();
            if (path == 0)
                full.extract(world, renderer, aspect, &view);
            else if (path == 1)
                camera.extract_raster(world, renderer, raster, &view);
            else
                split.extract_raster(world, renderer, withRays, &view);
            const auto elapsed = std::chrono::duration<double, std::milli>(Clock::now() - start).count();
            metrics[path].record(frame, elapsed, (path == 0 ? full : path == 1 ? camera : split).stats());
        }
        const auto &stats = split.stats();
        check_visible(full, camera);
        check_visible(full, split);
        check_rays(full, rays, total);
        check(!full.meshes().empty() && full.meshes().size() < total / 10 &&
              full.stats().staticCandidates == count && stats.staticCandidates < count / 10 &&
              stats.staticCandidates == camera.stats().staticCandidates &&
              camera.shadow_meshes().empty() && split.shadow_meshes().empty(),
              "raster extraction expanded to offscreen geometry");
        check(stats.rayMeshes == total && stats.rayPagesReused == (frame ? pages : 0) &&
              stats.rayPagesRebuilt == (frame ? 0 : pages), "unexpected ray page cache activity");
        check(rays.geometry_revision() && (!frame || (rays.geometry_revision() != revision) == bool(moving)),
              "ray revision did not track moving geometry");
        revision = rays.geometry_revision();
        minOffscreen = std::min(minOffscreen, total - full.meshes().size());
    }
    std::cout << "backend=null viewport=" << width << 'x' << height
              << " camera=ortho shadows=off static=" << count << " dynamic=" << moving
              << " page_side=" << pageSide << " pages=" << pages << " cold_frames=1 hot_frames=" << frames
              << " ray_meshes=" << total << " offscreen_retained_min=" << minOffscreen
              << " cold_ray_pages_rebuilt=" << pages << '\n';
    metrics[0].report("full");
    metrics[1].report("raster");
    metrics[2].report("raster+ray_cache");
}
} // namespace

int main(int argc, char **argv) try {
    bool quick = false, million = false;
    for (int i = 1; i < argc; ++i) {
        const std::string_view arg = argv[i];
        if (arg == "--quick") quick = true;
        else if (arg == "--million") million = true;
        else throw std::runtime_error("expected [--quick] [--million]");
    }
    Renderer renderer(BackendApi::Null);
    check(renderer.initialize(), "null renderer initialization failed");
    const auto mesh = make_mesh(renderer);
    std::cout << std::fixed << std::setprecision(4);
    for (const auto moving : {0u, 256u})
        run(renderer, mesh, million ? 1024 : quick ? 128 : 256, quick ? 10 : 31, moving);
    return 0;
} catch (const std::exception &e) {
    std::cerr << e.what() << '\n';
    return 1;
}
