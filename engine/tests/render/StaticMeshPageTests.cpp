#include "shinkou/ecs/Transform.h"
#include "shinkou/render/Renderer.h"
#include "shinkou/render/StaticMeshPage.h"
#include "shinkou/render/StandardRenderPipeline.h"
#include "shinkou/render/HiZOcclusion.h"
#include "shinkou/render/StaticPageStreamer.h"
#include <algorithm>
#include <atomic>
#include <cmath>
#include <future>
#include <iostream>
#include <limits>
#include <random>
#include <stdexcept>
#include <unordered_map>

namespace {
using namespace shinkou;
using namespace shinkou::render;

void check(bool ok, const char *message) {
    if (!ok)
        throw std::runtime_error(message);
}

struct Fixture {
    Renderer renderer{BackendApi::Null};
    MeshRendererComponent mesh{};
    RasterExtraction raster{};
    RenderView view{};

    Fixture() {
        check(renderer.initialize(), "Null renderer initialization");
        mesh.vertexBuffer = renderer.create_buffer({96, 12, true, false, {}});
        mesh.indexBuffer = renderer.create_buffer({12, 2, false, true, {1, 0, 2, 0, 3, 0,
                                                                      1, 0, 3, 0, 2, 0}});
        PipelineDesc program;
        program.name = "page";
        program.vertexShader = 1;
        program.fragmentShader = 2;
        program.vertexInput = true;
        const auto pipeline = renderer.create_pipeline(program);
        mesh.material = renderer.create_material({"page", pipeline, {}, false});
        mesh.indexCount = 3;
        check(mesh.vertexBuffer && mesh.indexBuffer && mesh.material, "page geometry creation");
        raster.width = raster.height = 512;
        raster.shadows.enabled = false;
        CameraComponent camera;
        camera.orthographic = true;
        camera.orthographicSize = 8;
        camera.nearPlane = 1;
        camera.farPlane = 64;
        view = make_render_view(camera, {}, 1);
    }
};

void invalid_pages(const Fixture &f) {
    const auto rejected = [](std::vector<StaticMeshInstance> instances) {
        try {
            StaticMeshPage::build(std::move(instances));
        } catch (const std::invalid_argument &) {
            return true;
        }
        return false;
    };
    check(rejected({}), "empty page accepted");
    World world;
    const StaticMeshInstance valid{world.ecs().create(), f.mesh};
    for (float radius : {0.f, -1.f, std::numeric_limits<float>::infinity(),
                         std::numeric_limits<float>::quiet_NaN()}) {
        auto bad = valid;
        bad.mesh.boundsRadius = radius;
        check(rejected({bad}), "invalid page radius accepted");
    }
    auto bad = valid;
    bad.mesh.indexBuffer = {};
    check(rejected({bad}), "missing index buffer accepted");
    bad = valid;
    bad.mesh.material = bad.mesh.vertexBuffer;
    check(rejected({bad}), "wrong material handle kind accepted");
    bad = valid;
    bad.entity = {};
    check(rejected({bad}), "missing entity accepted");
    bad = valid;
    bad.transform(3, 0) = .5f;
    check(rejected({bad}), "projective page transform accepted");
}

void compare_to_ecs(const Fixture &f, int randomCount) {
    World ordinary, paged;
    std::vector<StaticMeshInstance> instances;
    std::unordered_map<std::uint32_t, Entity> counterpart;
    const auto append = [&](math::Mat4 transform, MeshRendererComponent mesh) {
        const auto original = ordinary.ecs().create();
        ordinary.ecs().emplace<TransformComponent>(original, TransformComponent{});
        ordinary.ecs().emplace<ecs::LocalToWorld>(original, ecs::LocalToWorld{transform});
        ordinary.ecs().emplace<MeshRendererComponent>(original, mesh);
        const auto entity = paged.ecs().create();
        counterpart.emplace(entity.id, original);
        instances.push_back({entity, mesh, transform});
        return entity;
    };
    // Orthographic x = 4, near = 1, far = 64. Exact contact is visible.
    const auto tangent = append(math::Translation({5, 0, 4}), f.mesh);
    const auto beyond = append(math::Translation({5.01f, 0, 4}), f.mesh);
    append(math::Translation({0, 0, 0}), f.mesh);
    append(math::Translation({0, 0, 65}), f.mesh);
    auto shear = math::Translation({5.25f, 0, 4});
    shear(0, 1) = 1;
    const auto stretched = append(shear, f.mesh);
    // More identical centers than a leaf can hold exercise equal Morton codes.
    for (int i = 0; i < 80; ++i)
        append(math::Translation({0, 0, 4}), f.mesh);
    std::minstd_rand random(691);
    const auto unit = [&] { return float(random() % 10000) / 10000.f; };
    for (int i = 0; i < randomCount; ++i) {
        auto mesh = f.mesh;
        mesh.firstIndex = i % 2 ? 3 : 0;
        mesh.vertexOffset = i % 3 - 1;
        mesh.boundsRadius = .05f + unit() * 2;
        mesh.boundsCenter = {unit() - .5f, unit() - .5f, unit() - .5f};
        auto model = math::Translation({unit() * 60 - 30, unit() * 32 - 16, unit() * 84 - 8}) *
                     math::Scale({(i % 2 ? -1.f : 1.f) * (.1f + unit() * 3),
                                  .1f + unit() * 2, .1f + unit()});
        model(0, 1) = unit() * 3 - 1.5f;
        model(1, 2) = unit() * 2 - 1;
        append(model, mesh);
    }
    const auto count = instances.size();
    const auto page = StaticMeshPage::build(std::move(instances));
    constexpr auto minimum = sizeof(Entity) + sizeof(math::Vec3) + 3*sizeof(std::uint32_t);
    check(page && page->size() == count && page->memory_bytes() >= count * minimum,
          "page storage accounting");
    // A repeated prototype needs only position, identity and palette indices
    // per placement. Include the entire BVH in the savings check.
    std::vector<StaticMeshInstance> copies;
    for (unsigned i = 0; i < 1024; ++i)
        copies.push_back({paged.ecs().create(), f.mesh, math::Translation({float(i),0,5})});
    const auto repeated = StaticMeshPage::build(std::move(copies));
    check(repeated->memory_bytes() < 1024 * sizeof(StaticMeshInstance) / 2,
          "repeated placements retain full transform or mesh descriptors");
    StaticMeshPageComponent component;
    component.detail = page;
    paged.ecs().emplace<StaticMeshPageComponent>(paged.ecs().create(), component);
    RenderScene reference, actual;
    const auto compare = [&](const RenderView &view) {
        reference.extract_raster(ordinary, f.renderer, f.raster, &view);
        actual.extract_raster(paged, f.renderer, f.raster, &view);
        std::unordered_map<std::uint32_t, const MeshRenderItem *> expected;
        for (const auto &item : reference.meshes())
            expected.emplace(item.entity.id, &item);
        for (const auto &item : actual.meshes()) {
            auto found = expected.find(counterpart.at(item.entity.id).id);
            check(found != expected.end(), "duplicate or unexpected static page mesh");
            const auto &other = *found->second;
            check(item.firstIndex == other.firstIndex && item.vertexOffset == other.vertexOffset &&
                      item.indexCount == other.indexCount && item.material.id == other.material.id &&
                      std::equal(item.transform.m, item.transform.m + 16, other.transform.m),
                  "static page changed a submesh range or affine transform");
            expected.erase(found);
        }
        check(expected.empty(), "page culling lost an ECS-visible mesh");
    };
    compare(f.view);
    const auto visible = [&](Entity id) {
        return std::any_of(actual.meshes().begin(), actual.meshes().end(),
                           [id](const auto &item) { return item.entity == id; });
    };
    check(visible(tangent) && !visible(beyond) && visible(stretched), "frustum edge or shear");
    for (int i = 0; i < 16; ++i) {
        auto lens = f.view.projection;
        lens.orthographic = i % 2 == 0;
        math::Transform pose;
        pose.position = {unit() * 40 - 20, unit() * 10 - 5, unit() * 12 - 4};
        pose.rotation = math::FromAxisAngle({0, 1, 0}, unit() * 2 - 1);
        compare(make_render_view(lens, pose, 1));
    }
    actual.extract(paged, f.renderer, 1, &f.view);
    check(actual.shadow_meshes().size() == count && actual.shadow_materials().size() == count,
          "full extraction dropped off-camera detail");
}

void rebase_and_replace(const Fixture &f) {
    World world;
    RenderScene scene;
    auto view = f.view;
    constexpr double origin = 68719476736.0;
    view.worldOrigin = {origin, -origin, origin};
    const auto page = world.ecs().create();
    const auto old = world.ecs().create();
    StaticMeshPageComponent component;
    component.origin = {origin + .375, -origin - .125, origin + 7.25};
    component.detail = StaticMeshPage::build({{old, f.mesh, math::Translation({.125f, -.25f, .5f})}});
    world.ecs().emplace<StaticMeshPageComponent>(page, component);
    const auto extract = [&] { scene.extract_raster(world, f.renderer, f.raster, &view); };
    extract();
    check(scene.meshes().size() == 1, "large page origin lost visible geometry");
    const auto p = math::TransformPoint(scene.meshes().front().transform, {});
    check(p.x == .5f && p.y == -.375f && p.z == 7.75f, "page origin rounded before subtraction");
    world.ecs().destroy(old);
    const auto next = world.ecs().create();
    extract();
    check(scene.meshes().empty(), "destroyed page entity survived generation change");
    auto &live = world.ecs().get<StaticMeshPageComponent>(page);
    live.detail = StaticMeshPage::build({{next, f.mesh}});
    extract();
    check(scene.meshes().size() == 1 && scene.meshes().front().entity == next,
          "replacement page retained previous instance");
    live.visible = false;
    extract();
    check(scene.meshes().empty() && scene.page_requests().empty(), "hidden page was submitted");
}

void stage_requirements() {
    using Stage = RenderFeatureGraphStage;
    using Need = SceneRequirement;
    StandardRenderPipelineDesc d;
    RenderFeatureGraphExecutor fallback;
    fallback.stage = Stage::Custom;
    fallback.sceneRequirement = Need::Full;
    d.executors = {fallback};
    check(!d.requires_full_scene(), "unused custom executor widened default extraction");
    d.executors[0].stage = Stage::Opaque;
    d.executors[0].name = "unselected";
    check(!d.requires_full_scene(), "unmatched name widened default extraction");
    d.executors[0].name = "opaque";
    check(d.requires_full_scene(), "selected Full executor ignored");
    d.executors[0].stage = Stage::SSR;
    d.executors[0].name = "ssr";
    check(d.requires_full_scene(), "active SSR requirement lost");
    d.rayLighting.reflections = true;
    check(!d.requires_full_scene(), "SSR replaced by ray reflections widened extraction");
    d.rayLighting.reflections = false;
    d.executors.clear();
    d.stages = {{"scene", Stage::Opaque}, {"display", Stage::ToneMap}, {"screen", Stage::Present}};
    check(!d.requires_full_scene(), "explicit built-ins requested full extraction");
    d.stages.insert(d.stages.begin() + 1, {"effect", Stage::Custom});
    auto &effect = d.stages[1];
    RenderFeatureGraphExecutor custom;
    custom.stage = Stage::Custom;
    custom.name = effect.name;
    custom.prepare = [](RenderGraph &, const auto &) { return RenderFeatureGraphCommands{}; };
    d.executors = {fallback, custom};
    check(d.requires_full_scene(), "ambiguous prepare lost the legacy scene");
    effect.inputs = {{"z", "depth"}, {"velocity", "motion_vectors"}};
    check(!d.requires_full_scene(), "explicit image inputs or named override ignored");
    effect.inputs.clear();
    effect.sceneRequirement = Need::Images;
    check(!d.requires_full_scene(), "explicit image declaration ignored");
    effect.sceneRequirement = Need::Automatic;
    d.executors.back().prepare = {};
    d.executors.back().record = [](auto &, const auto &) {};
    d.executors.back().accesses = {{{1, ResourceKind::Buffer}, ResourceUsage::UniformBuffer}};
    check(!d.requires_full_scene(), "plain color record with constants widened extraction");
    d.executors.back().accesses.front().usage = ResourceUsage::VertexBuffer;
    check(d.requires_full_scene(), "geometry access classified as image-only");
    d.executors.back().sceneRequirement = Need::Raster;
    check(!d.requires_full_scene(), "raster-only geometry declaration ignored");
    d.executors.back().name = "wrong_name";
    check(d.requires_full_scene(), "unmatched override superseded the kind fallback");
    d.rasterOnlyCustomStages = true;
    check(d.requires_full_scene(), "explicit Full lost to legacy hint");
    effect.enabled = false;
    check(!d.requires_full_scene(), "disabled executor requested a full scene");
}

void ray_ranges() {
    Fixture f;
    World world;
    const auto moving = world.ecs().create();
    TransformComponent pose;
    pose.local.position = {-50, 0, 8};
    world.ecs().emplace<TransformComponent>(moving, pose);
    world.ecs().emplace<MeshRendererComponent>(moving, f.mesh);
    auto view = f.view;
    constexpr double origin = 68719476736.0;
    view.worldOrigin = {origin, 0, 0};
    const auto a = world.ecs().create(), b = world.ecs().create();
    auto other = f.mesh;
    other.firstIndex = 3;
    other.vertexOffset = -1;
    auto transform = math::Scale({-1, 2, .5f});
    transform(0, 1) = .3f;
    StaticMeshPageComponent page;
    page.detail = StaticMeshPage::build({{a, other, transform}});
    page.origin = {origin + .375, 0, 8};
    const auto first = world.ecs().create();
    world.ecs().emplace<StaticMeshPageComponent>(first, page);
    page.origin[0] += 80;
    page.detail = StaticMeshPage::build({{b, f.mesh}});
    const auto second = world.ecs().create();
    world.ecs().emplace<StaticMeshPageComponent>(second, page);
    RenderScene raster, rays, baseline;
    auto options = f.raster;
    options.rayScene = &rays;
    const auto extract = [&] {
        raster.extract_raster(world, f.renderer, options, &view);
        baseline.extract(world, f.renderer, 1, &view);
        check(!raster.geometry_revision() && !baseline.geometry_revision() && rays.geometry_revision(),
              "independent geometry revision");
        check(raster.shadow_meshes().empty() && rays.meshes().empty() &&
              rays.shadow_meshes().size() == baseline.shadow_meshes().size() &&
              rays.shadow_materials().size() == baseline.shadow_materials().size() &&
              rays.shadow_meshes().size() == raster.stats().rayMeshes, "ray set size mismatch");
        for (std::size_t i = 0; i < baseline.shadow_meshes().size(); ++i) {
            const auto &actual = rays.shadow_meshes()[i];
            const auto &ref = baseline.shadow_meshes()[i];
            check(actual.indexCount == ref.indexCount && actual.firstIndex == ref.firstIndex &&
                  actual.vertexOffset == ref.vertexOffset && actual.vertexBuffer.id == ref.vertexBuffer.id &&
                  actual.indexBuffer.id == ref.indexBuffer.id &&
                  rays.shadow_materials()[i].id == baseline.shadow_materials()[i].id &&
                  std::equal(actual.transform.m, actual.transform.m + 16, ref.transform.m),
                  "ray order, ranges or rebased matrix differs from full scene");
        }
        return rays.geometry_revision();
    };
    auto version = extract();
    check(raster.meshes().size() == 1 && raster.stats().rayPagesRebuilt == 2 &&
          raster.stats().rejectedPages == 1 && raster.stats().rayMeshes == 3 &&
          rays.shadow_meshes()[1].transform.m[12] == .375f, "cold split extraction");
    const auto *storage = rays.shadow_meshes().data();
    auto camera = view.transform;
    camera.position.x = 80;
    view = make_render_view(f.view.projection, camera, 1);
    view.worldOrigin = {origin, 0, 0};
    check(extract() == version && raster.stats().rayPagesReused == 2 &&
          rays.shadow_meshes().data() == storage && raster.meshes().size() == 1 &&
          raster.meshes().front().entity == b,
          "camera changed the static ray scene");
    const auto unrelated = world.ecs().create();
    world.ecs().destroy(unrelated);
    check(extract() == version && raster.stats().rayPagesReused == 2,
          "unrelated entity churn rebuilt pages");
    const auto fixed = rays.static_geometry_revision();
    check(fixed && rays.ray_dynamic_count() == 1, "missing moving/static ray partition");
    world.ecs().get<TransformComponent>(moving).local.position.y += 1;
    check(extract() != version && raster.stats().rayPagesReused == 2,
          "moving rigid body changed static ranges or failed to invalidate revision");
    check(rays.static_geometry_revision() == fixed, "rigid motion invalidated static ray revision");
    version = rays.geometry_revision();
    world.ecs().get<MeshRendererComponent>(moving).firstIndex = 3;
    check(extract() != version && raster.stats().rayPagesReused == 2, "dynamic range stale");
    version = rays.geometry_revision();
    world.ecs().get<StaticMeshPageComponent>(second).origin[0] += .125;
    check(extract() != version && raster.stats().rayPagesReused == 1 &&
          raster.stats().rayPagesRebuilt == 1, "single-page update invalidation");
    check(rays.static_geometry_revision() != fixed, "page replacement retained static ray revision");
    version = rays.geometry_revision();
    view.worldOrigin[0] += .25;
    check(extract() != version && raster.stats().rayPagesRebuilt == 2, "rebase stale ray transforms");
    version = rays.geometry_revision();
    world.ecs().destroy(a);
    const auto replacement = world.ecs().create();
    check(extract() != version && raster.stats().rayMeshes == 2, "recycled stale ray entity");
    world.ecs().get<StaticMeshPageComponent>(first).detail =
        StaticMeshPage::build({{replacement, f.mesh}});
    check(extract() != version && raster.stats().rayMeshes == 3, "page replacement missing");
    world.ecs().get<MeshRendererComponent>(moving).visible = false;
    check(extract() && raster.stats().rayMeshes == 2, "moving prefix shrink left stale draws");
    world.ecs().get<MeshRendererComponent>(moving).visible = true;
    check(extract() && raster.stats().rayMeshes == 3, "moving prefix growth overwrote static draws");
    version = rays.geometry_revision();
    f.renderer.destroy_resource(f.mesh.indexBuffer);
    check(extract() != version && raster.stats().rayMeshes == 0, "retired index buffer remained live");
    options.rayScene = &raster;
    bool rejected = false;
    try {
        raster.extract_raster(world, f.renderer, options, &view);
    } catch (const std::invalid_argument &) {
        rejected = true;
    }
    check(rejected, "aliased raster and ray output accepted");
}

void parallel_ray_pages(const Fixture &f) {
    World world;
    auto &ecs = world.ecs();
    const auto sun = ecs.create();
    LightComponent light;
    light.castsShadow = true;
    ecs.emplace<LightComponent>(sun, light);
    ecs.emplace<TransformComponent>(sun, TransformComponent{});
    constexpr unsigned pages = 20, size = 1024;
    std::vector<Entity> ids(pages * size);
    ecs.create_batch(ecs.store().empty_archetype(), ids.data(), ids.size());
    constexpr double origin = 68719476736.;
    for (unsigned p = 0; p < pages; ++p) {
        std::vector<StaticMeshInstance> instances;
        for (unsigned i = 0; i < size; ++i) {
            auto mesh = f.mesh;
            mesh.firstIndex = i % 32 < 16 ? 0 : 3;
            mesh.vertexOffset = mesh.firstIndex ? -1 : 0;
            auto model = math::Translation({float(i % 32) - 16.f, 0, 1.f + float(i / 32)});
            if (i % 17 == 0) model(0, 1) = .5f;
            instances.push_back({ids[p * size + i], mesh, model});
        }
        StaticMeshPageComponent page;
        page.detail = StaticMeshPage::build(std::move(instances));
        page.origin = {origin + double(p) * .125, 0, 0};
        ecs.emplace<StaticMeshPageComponent>(ecs.create(), page);
    }
    auto options = f.raster;
    options.shadows = {512, 2, 48};
    TextureDesc atlas{512, 512, 1, 1, "d24s8"};
    RenderScene reference, raster, rays;
    auto compare = [&](float x, unsigned missing) {
        auto pose = f.view.transform;
        pose.position.x = x;
        auto view = make_render_view(f.view.projection, pose, 1);
        view.worldOrigin[0] = origin;
        options.rayScene = nullptr;
        reference.extract_raster(world, f.renderer, options, &view);
        options.rayScene = &rays;
        raster.extract_raster(world, f.renderer, options, &view);
        const auto &a = raster.stats(), &b = reference.stats();
        check(a.staticCandidates == b.staticCandidates && a.staticNodes == b.staticNodes &&
              a.staticLeafTests == b.staticLeafTests && a.visibleMeshes == b.visibleMeshes &&
              a.culledMeshes == b.culledMeshes && a.rayMeshes == ids.size() - missing &&
              raster.meshes().size() == reference.meshes().size() &&
              raster.shadow_meshes().size() == reference.shadow_meshes().size() &&
              raster.shadow_meshes().size() > raster.meshes().size() &&
              raster.shadow_masks(options.shadows, atlas) == reference.shadow_masks(options.shadows, atlas),
              "parallel page extraction changed visibility or shadow masks");
        for (std::size_t i = 0; i < raster.meshes().size(); ++i) {
            const auto &m = raster.meshes()[i], &n = reference.meshes()[i];
            check(m.entity == n.entity && m.firstIndex == n.firstIndex && m.vertexOffset == n.vertexOffset &&
                  m.vertexDescription && m.indexDescription && m.materialDescription &&
                  std::equal(m.transform.m, m.transform.m + 16, n.transform.m),
                  "parallel visible order or snapshot mismatch");
        }
        for (std::size_t i = 0; i < raster.shadow_meshes().size(); ++i) {
            const auto &m = raster.shadow_meshes()[i], &n = reference.shadow_meshes()[i];
            check(m.firstIndex == n.firstIndex && m.vertexOffset == n.vertexOffset &&
                  raster.shadow_materials()[i].id == reference.shadow_materials()[i].id &&
                  std::equal(m.transform.m, m.transform.m + 16, n.transform.m),
                  "parallel shadow order mismatch");
        }
    };
    compare(0, 0);
    compare(.03125f, 0);
    check(raster.stats().rayPagesReused == pages, "camera motion rebuilt ray pages");
    ecs.destroy(ids[10 * size + 16]); // Fall back in the middle of a contiguous batch.
    compare(-.03125f, 1);
}

void compact_caster_pages(const Fixture &f) {
    World world;
    auto &ecs = world.ecs();
    const auto sun = ecs.create();
    LightComponent light;
    light.castsShadow = true;
    ecs.emplace<LightComponent>(sun, light);
    ecs.emplace<TransformComponent>(sun, TransformComponent{});
    constexpr unsigned pages = 36, size = 1024;
    constexpr double origin = 68719476736.;
    std::vector<Entity> ids(pages * size);
    ecs.create_batch(ecs.store().empty_archetype(), ids.data(), ids.size());
    for (unsigned p = 0; p < pages; ++p) {
        std::vector<StaticMeshInstance> instances;
        for (unsigned i = 0; i < size; ++i) {
            auto mesh = f.mesh;
            mesh.firstIndex = (i / 64 + p) % 2 ? 0 : 3;
            mesh.vertexOffset = mesh.firstIndex ? -1 : 0;
            instances.push_back({ids[p * size + i], mesh,
                math::Translation({float(i % 32) / 16, float(i / 32) / 16, 0})});
        }
        StaticMeshPageComponent page;
        page.detail = StaticMeshPage::build(std::move(instances));
        page.origin = {origin + (p < 32 ? 12.25 : .125), 0, 8. + p};
        ecs.emplace<StaticMeshPageComponent>(ecs.create(), page);
    }
    auto options = f.raster;
    options.shadows = {512, 1, 64};
    options.shadows.focusRadius = 128;
    TextureDesc atlas{512, 512, 1, 1, "d24s8"};
    auto view = f.view;
    view.worldOrigin[0] = origin;
    RenderScene reference, raster, rays;
    const auto extract = [&] {
        options.compactCasters = false;
        options.rayScene = nullptr;
        reference.extract_raster(world, f.renderer, options, &view);
        options.compactCasters = true;
        options.rayScene = &rays;
        raster.extract_raster(world, f.renderer, options, &view);
    };
    const auto compare = [&](const RenderScene &result) {
        const auto &draws = result.shadow_meshes(), &expected = reference.shadow_meshes();
        const auto &surfaces = result.shadow_materials();
        const auto &bounds = result.shadow_bounds();
        check(draws.size() == expected.size() && draws.size() == bounds.size() &&
              draws.size() == surfaces.size() && result.meshes().size() == reference.meshes().size() &&
              result.shadow_masks(options.shadows, atlas) == reference.shadow_masks(options.shadows, atlas),
              "compact shadow stream lost casters or tile masks");
        for (std::size_t i = 0; i < result.meshes().size(); ++i) {
            const auto &a = result.meshes()[i], &b = reference.meshes()[i];
            check(a.entity == b.entity && a.vertexBuffer.id == b.vertexBuffer.id &&
                  a.indexBuffer.id == b.indexBuffer.id && a.material.id == b.material.id &&
                  a.firstIndex == b.firstIndex && a.vertexOffset == b.vertexOffset &&
                  a.indexCount == b.indexCount && a.instanced == b.instanced && a.gpuDriven == b.gpuDriven &&
                  a.vertexDescription && a.indexDescription && a.materialDescription &&
                  std::equal(a.transform.m, a.transform.m + 16, b.transform.m),
                  "parallel visible prototype or transform changed");
        }
        for (std::size_t i = 0; i < draws.size(); ++i) {
            const auto &a = draws[i], &b = expected[i];
            check(a.firstIndex == b.firstIndex && a.indexCount == b.indexCount &&
                  a.vertexOffset == b.vertexOffset && a.vertexBuffer.id == b.vertexBuffer.id &&
                  a.indexBuffer.id == b.indexBuffer.id && surfaces[i].id == reference.shadow_materials()[i].id &&
                  std::equal(a.transform.m, a.transform.m + 16, b.transform.m) &&
                  bounds[i].w == reference.shadow_bounds()[i].w, "compact shadow range or origin mismatch");
        }
    };
    extract();
    check(reference.shadow_meshes().size() == ids.size(), "focused atlas lost a static placement");
    const auto copy = raster;
    rays = {}; // A snapshot must not retain a raw view of the ray scene.
    auto reader = std::async(std::launch::async, [&] { return copy.shadow_meshes().data(); });
    check(raster.shadow_materials().size() == ids.size(), "missing lazy shadow materials");
    check(reader.get() == raster.shadow_meshes().data(), "copied compact scenes did not share expansion");
    compare(copy);
    // A small page with independent submeshes and a partially visible
    // footprint follows the repeated placements. Keep the moving prefix,
    // and change the view to exercise reused output slots and spare storage.
    const auto moving = ecs.create();
    TransformComponent pose;
    pose.local.position.z = 8;
    ecs.emplace<TransformComponent>(moving, pose);
    ecs.emplace<MeshRendererComponent>(moving, f.mesh);
    auto other = f.mesh;
    other.firstIndex = 3;
    other.vertexOffset = -1;
    StaticMeshPageComponent small;
    small.origin = {origin, 0, 12};
    small.detail = StaticMeshPage::build({
        {ecs.create(), other, math::Translation({-5,0,0})},
        {ecs.create(), f.mesh, math::Translation({8,0,0})},
        {ecs.create(), other, math::Translation({1,0,0})}});
    ecs.emplace<StaticMeshPageComponent>(ecs.create(), small);
    extract();
    check(rays.shadow_meshes().size() == ids.size() + 4, "incomplete mixed ray page extraction");
    ecs.get<TransformComponent>(moving).local.position.x = .5f;
    auto camera = f.view.transform;
    camera.position.x = .25f;
    view = make_render_view(f.view.projection, camera, 1);
    view.worldOrigin[0] = origin;
    extract();
    compare(raster);
    // Force an ordinary page after an already compacted prefix.
    ecs.destroy(ids.back());
    extract();
    compare(raster);
    check(raster.shadow_meshes().size() == ids.size() + 3 && copy.shadow_meshes().size() == ids.size(),
          "dynamic prefix or copied snapshot lost during re-extraction");
}

void occlusion(const Fixture &f) {
    HiZOcclusion pyramid;
    const OcclusionBox behind{{-.5f,-.5f,7},{.5f,.5f,9}};
    std::vector<OcclusionBox> walls{{{-3,-3,3},{3,3,4}}};
    check(!pyramid.occluded(behind),"uninitialized depth rejected geometry");
    check(pyramid.build(f.view,walls) && pyramid.occluded(behind),"solid wall failed");
    check(!pyramid.occluded({{-1,-1,2},{1,1,5}}),"nearer object culled");
    check(!pyramid.occluded({{-1,-1,-1},{1,1,5}}),"near plane crossed");
    check(!pyramid.occluded({{-.5f,-.5f,7},{NAN,.5f,9}}),"invalid bounds culled");
    check(!pyramid.occluded({{2,-2,8},{3.5f,2,9}}),"partially exposed object culled");
    check(pyramid.build(f.view,{{{-3,-3,3},{-.1f,3,4}},{{.1f,-3,3},{3,3,4}}}) &&
          !pyramid.occluded(behind),"depth hole lost in mip reduction");
    auto perspective=make_render_view({}, {}, 1);
    check(pyramid.build(perspective,walls) && pyramid.occluded(behind),"perspective rejection");
    check(!pyramid.build(perspective,{}) && !pyramid.occluded(behind),"stale occlusion");
    World world;
    RenderScene scene;
    auto raster=f.raster;
    raster.occluders=&walls;
    RenderScene rays;
    raster.rayScene = &rays;
    StaticMeshPageComponent page;
    page.detail=StaticMeshPage::build({{world.ecs().create(),f.mesh}});
    page.origin={0,0,8};
    world.ecs().emplace<StaticMeshPageComponent>(world.ecs().create(),page);
    scene.extract_raster(world,f.renderer,raster,&f.view);
    check(scene.meshes().empty() && scene.stats().hizRejected==1 &&
          rays.shadow_meshes().size()==1, "Hi-Z lost an occluded ray surface");
    const auto version = rays.geometry_revision();
    const auto sun=world.ecs().create();
    LightComponent l;
    l.castsShadow=true;
    world.ecs().emplace<LightComponent>(sun,l);
    world.ecs().emplace<TransformComponent>(sun,TransformComponent{});
    raster.shadows.enabled=true;
    raster.shadows.cascadeCount=1;
    raster.shadows.focusCenter={0,0,8};
    raster.shadows.focusRadius=4;
    scene.extract_raster(world,f.renderer,raster,&f.view);
    check(scene.meshes().empty() && scene.shadow_meshes().size()==1 &&
          rays.geometry_revision()==version && rays.lights().size()==1,
          "shadow caster lost or lighting invalidated ray geometry");
    walls.clear();
    scene.extract_raster(world,f.renderer,raster,&f.view);
    check(scene.meshes().size()==1,"disocclusion delayed");
}

void lod_and_requests(const Fixture &f) {
    World world;
    RenderScene scene;
    auto raster = f.raster;
    const auto page = world.ecs().create();
    const auto proxy = world.ecs().create();
    const auto detail = StaticMeshPage::build({{world.ecs().create(), f.mesh},
                                               {world.ecs().create(), f.mesh}});
    StaticMeshPageComponent component;
    component.proxy = StaticMeshPage::build({{proxy, f.mesh}});
    component.origin = {0, 0, 8};
    component.geometricError = .25f;
    component.maxPixelError = .1f;
    world.ecs().emplace<StaticMeshPageComponent>(page, component);
    const auto extract = [&] { scene.extract_raster(world, f.renderer, raster, &f.view); };
    const auto usingProxy = [&] {
        return scene.meshes().size() == 1 && scene.meshes().front().entity == proxy;
    };
    extract();
    check(usingProxy() && scene.page_requests().size() == 1 &&
              scene.page_requests().front().page == page, "missing detail lost proxy or request");
    const auto error = scene.page_requests().front().projectedError;
    check(std::isfinite(error) && error > component.maxPixelError, "invalid projected error");
    auto &live = world.ecs().get<StaticMeshPageComponent>(page);
    live.detail = detail;
    extract();
    check(scene.meshes().size() == 2 && scene.page_requests().empty(), "resident detail ignored");
    live.maxPixelError = error;
    RenderScene rays;
    raster.rayScene = &rays;
    extract();
    check(usingProxy() && scene.page_requests().empty() && rays.shadow_meshes().size()==2,
          "inclusive proxy error threshold or lost resident ray detail");
    scene.extract(world, f.renderer, 1, &f.view);
    check(scene.meshes().size() == 2 && scene.shadow_meshes().size() == 2,
          "full extraction substituted raster proxy");
    for (float invalid : {0.f, -1.f, std::numeric_limits<float>::infinity(),
                          std::numeric_limits<float>::quiet_NaN()}) {
        live.geometricError = invalid;
        live.maxPixelError = error * 2;
        extract();
        check(scene.meshes().size() == 2, "invalid geometric error selected proxy");
        live.geometricError = component.geometricError;
        live.maxPixelError = invalid;
        extract();
        check(scene.meshes().size() == 2, "invalid pixel budget selected proxy");
    }
    live.detail.reset();
    live.maxPixelError = 2 * error;
    extract();
    check(usingProxy() && scene.page_requests().empty(), "acceptable proxy requested detail");
    live.maxPixelError = .1f;
    live.origin[0] = 20;
    extract();
    check(scene.meshes().empty() && scene.page_requests().empty() &&
          rays.shadow_meshes().size()==1, "off-screen proxy lost or forced detail streaming");

    const auto sun = world.ecs().create();
    world.ecs().emplace<TransformComponent>(sun, TransformComponent{});
    LightComponent light;
    light.castsShadow = true;
    world.ecs().emplace<LightComponent>(sun, light);
    raster.shadows.enabled = true;
    raster.shadows.cascadeCount = 1;
    raster.shadows.focusCenter = {20, 0, 8};
    raster.shadows.focusRadius = 3;
    extract();
    check(scene.meshes().empty() && scene.shadow_meshes().size() == 1 &&
              scene.page_requests().size() == 1 && scene.page_requests().front().page == page,
          "shadow-only proxy lost caster or request");
    world.ecs().get<StaticMeshPageComponent>(page).origin[0] = 10000;
    extract();
    check(scene.meshes().empty() && scene.shadow_meshes().empty() && scene.page_requests().empty(),
          "page outside both camera and shadow views requested detail");
}

// Only the owner thread accesses the world. Loader callbacks use independent
// immutable results and explicit drains keep the checks free of timing races.
struct StreamingScene {
    const Fixture &fixture;
    World world;
    RenderScene scene;

    explicit StreamingScene(const Fixture &f) : fixture(f) {}
    std::shared_ptr<const StaticMeshPage> make_page() {
        return StaticMeshPage::build({{world.ecs().create(), fixture.mesh}});
    }
    Entity add(float error) {
        StaticMeshPageComponent component;
        component.proxy = make_page();
        component.geometricError = error;
        component.origin = {0, 0, 8};
        const auto entity = world.ecs().create();
        world.ecs().emplace<StaticMeshPageComponent>(entity, component);
        return entity;
    }
    StaticMeshPageComponent &get(Entity page) {
        return world.ecs().get<StaticMeshPageComponent>(page);
    }
    void tick(StaticPageStreamer &streamer, const RenderView *view = nullptr) {
        scene.extract_raster(world, fixture.renderer, fixture.raster, view ? view : &fixture.view);
        streamer.update(world, scene);
        streamer.wait();
    }
};

void streaming_stationary_perspective(const Fixture &f, jobs::JobSystem &jobs) {
    StreamingScene s(f);
    auto lens = f.view.projection;
    lens.orthographic = false;
    lens.verticalFieldOfView = math::Pi / 3;
    const auto view = make_render_view(lens, {}, 1);
    const auto page = s.add(.5f);
    // At z=8 with radius 1 the expanded envelope gives 58.3 px. Dropping
    // the expansion after loading would give 53.8 px and reselect the proxy.
    s.get(page).maxPixelError = 56;
    const auto instance = s.world.ecs().create();
    const auto detail = StaticMeshPage::build({{instance, f.mesh}});
    StaticPageBudget budget;
    budget.holdFrames = 0;
    std::atomic<unsigned> calls{0};
    StaticPageStreamer streamer(jobs, [&](Entity) {
        ++calls;
        return detail;
    }, budget);
    s.tick(streamer, &view);
    check(s.scene.page_requests().size() == 1 && !s.get(page).detail,
          "perspective error did not request missing detail");
    s.tick(streamer, &view);
    for (unsigned i = 0; i < 12; ++i) {
        s.tick(streamer, &view);
        check(s.scene.page_requests().empty() && s.get(page).detail == detail &&
                  s.scene.meshes().size() == 1 && s.scene.meshes().front().entity == instance,
              "stationary perspective switched away from requested detail");
    }
    check(calls == 1 && streamer.stats().published == 1 && !streamer.stats().evicted,
          "stationary perspective repeatedly loaded or evicted detail");
}

void streaming_priority_and_retention(const Fixture &f, jobs::JobSystem &jobs) {
    StreamingScene s(f);
    const auto low = s.add(.125f), high = s.add(.5f), manual = s.add(.25f);
    const auto instance = s.world.ecs().create();
    const auto loaded = StaticMeshPage::build({{instance, f.mesh}}), pinned = s.make_page();
    s.get(manual).detail = pinned;
    StaticPageBudget budget;
    budget.maxInFlight = budget.maxPublishes = 1;
    budget.residentBytes = loaded->memory_bytes();
    budget.holdFrames = 2;
    std::atomic<unsigned> calls{0};
    std::atomic<bool> draining{false};
    StaticPageStreamer streamer(jobs, [&](Entity page) {
        if (!jobs.is_worker_thread() && !draining)
            throw std::runtime_error("loader executed inline during update");
        ++calls;
        return page == high ? loaded : nullptr;
    }, budget);
    s.scene.extract_raster(s.world, f.renderer, f.raster, &f.view);
    streamer.update(s.world, s.scene);
    draining = true;
    streamer.wait();
    check(calls == 1 && !s.get(high).detail && !s.get(low).detail && !streamer.stats().published,
          "wait published a page or dispatch exceeded the in-flight cap");
    s.get(low).visible = false;
    s.tick(streamer);
    const auto drawn = [&] {
        return std::any_of(s.scene.meshes().begin(), s.scene.meshes().end(),
                           [instance](const auto &item) { return item.entity == instance; });
    };
    check(s.get(high).detail == loaded && streamer.stats().residentPages == 1 &&
              streamer.stats().residentBytes == budget.residentBytes && streamer.stats().published == 1 &&
              !drawn(),
          "highest error page did not publish at the exact byte limit");
    for (unsigned i = 0; i < budget.holdFrames + 2; ++i)
        s.tick(streamer);
    check(s.get(high).detail == loaded && calls == 1 && drawn(),
          "actively used detail missing, reloaded or evicted");
    s.get(high).origin[0] = 1000;
    for (unsigned i = 0; i < budget.holdFrames; ++i) {
        s.tick(streamer);
        check(s.get(high).detail == loaded, "offscreen detail retired during its hold interval");
    }
    s.tick(streamer);
    check(!s.get(high).detail && s.get(high).proxy && s.get(manual).detail == pinned &&
              !streamer.stats().residentPages && !streamer.stats().residentBytes &&
              streamer.stats().evicted == 1,
          "delayed eviction removed a proxy or counted manually resident data");
}

void streaming_budgets(const Fixture &f, jobs::JobSystem &jobs) {
    StreamingScene s(f);
    const auto a = s.add(.25f), b = s.add(.5f);
    const auto first = s.make_page(), second = s.make_page(), replacement = s.make_page();
    StaticPageBudget budget;
    budget.maxPublishes = 1;
    budget.maxInFlight = 2;
    budget.residentBytes = first->memory_bytes() + second->memory_bytes();
    const auto load = [=](Entity page) { return page == a ? first : second; };
    StaticPageStreamer streamer(jobs, load, budget);
    s.tick(streamer);
    s.tick(streamer);
    check(streamer.stats().residentPages == 1 && bool(s.get(a).detail) != bool(s.get(b).detail),
          "multiple completed loads exceeded the per-frame publication cap");
    s.tick(streamer);
    check(s.get(a).detail == first && s.get(b).detail == second &&
              streamer.stats().residentBytes == budget.residentBytes,
          "deferred publication lost an already completed page");
    s.get(a).detail = replacement;
    streamer.clear(s.world);
    check(s.get(a).detail == replacement && !s.get(b).detail && !streamer.stats().residentPages &&
              !streamer.stats().residentBytes && !streamer.stats().inFlight,
          "clear detached caller-owned data or retained streamer-owned pages");

    budget.residentBytes = second->memory_bytes() - 1;
    StaticPageStreamer limited(jobs, load, budget);
    s.tick(limited);
    s.tick(limited);
    check(!s.get(b).detail && s.get(b).proxy && !limited.stats().residentBytes &&
              !limited.stats().residentPages, "oversized page exceeded the resident budget");
}

void streaming_failures(const Fixture &f, jobs::JobSystem &jobs) {
    StreamingScene s(f);
    const auto page = s.add(.5f);
    const auto result = s.make_page();
    StaticPageBudget budget;
    budget.retryFrames = 4;
    std::atomic<unsigned> attempts{0};
    StaticPageStreamer streamer(jobs, [&](Entity) -> std::shared_ptr<const StaticMeshPage> {
        const auto attempt = ++attempts;
        if (attempt == 1)
            throw std::runtime_error("simulated loader failure");
        if (attempt == 2)
            return {};
        return result;
    }, budget);
    s.tick(streamer);
    s.tick(streamer);
    s.tick(streamer);
    check(attempts == 1 && streamer.stats().failures == 1 && !s.get(page).detail &&
              s.get(page).proxy && !jobs.take_exception(),
          "loader exception escaped or retried without a delay");
    for (unsigned i = 0; i < 4 * budget.retryFrames && !s.get(page).detail; ++i)
        s.tick(streamer);
    check(attempts == 3 && streamer.stats().failures == 2 && s.get(page).detail == result,
          "null result was not counted or a later retry failed to recover");
}

void streaming_stale_results(const Fixture &f, jobs::JobSystem &jobs) {
    StreamingScene s(f);
    const auto manual = s.add(.5f), swapped = s.add(.5f), removed = s.add(.5f), outside = s.add(.5f);
    const auto stale = s.make_page(), changed = s.make_page(), replacement = s.make_page();
    StaticPageBudget budget;
    budget.maxInFlight = budget.maxPublishes = 4;
    std::atomic<unsigned> calls{0};
    StaticPageStreamer streamer(jobs, [&](Entity) {
        ++calls;
        return stale;
    }, budget);
    s.tick(streamer);
    check(calls == 4, "did not queue all four stale-result fixtures");
    s.get(manual).detail = changed;
    s.get(swapped).proxy = replacement;
    s.get(outside).origin[0] = 1000;
    const auto old = s.get(removed);
    s.world.ecs().destroy(removed);
    const auto next = s.world.ecs().create();
    s.world.ecs().emplace<StaticMeshPageComponent>(next, old);
    s.tick(streamer);
    check(s.get(manual).detail == changed && !s.get(swapped).detail && !s.get(next).detail &&
              !s.get(outside).detail && streamer.stats().discarded == 4 &&
              !streamer.stats().published && !streamer.stats().residentBytes,
          "completed work outlived the proxy, entity generation, manual detail or visible request");
    streamer.clear(s.world);
}
} // namespace

int main() try {
    const Fixture fixture;
    stage_requirements();
    ray_ranges();
    parallel_ray_pages(fixture);
    compact_caster_pages(fixture);
    invalid_pages(fixture);
    occlusion(fixture);
    compare_to_ecs(fixture, 768);  // Direct per-instance masks.
    compare_to_ecs(fixture, 4096); // More than 4096 with the boundary cases, sparse fallback.
    rebase_and_replace(fixture);
    lod_and_requests(fixture);
    shinkou::jobs::JobSystem workers(2);
    streaming_stationary_perspective(fixture, workers);
    streaming_priority_and_retention(fixture, workers);
    streaming_budgets(fixture, workers);
    streaming_failures(fixture, workers);
    streaming_stale_results(fixture, workers);
    std::cout << "Static page visibility, precision, lifetime, proxy and streaming tests passed\n";
    return 0;
} catch (const std::exception &error) {
    std::cerr << error.what() << '\n';
    return 1;
}
