#include "../../src/render/backends/RayLightingScene.h"
#include "shinkou/animation/Skinning.h"
#include "shinkou/render/OfflineRender.h"
#include "shinkou/render/StandardRenderPipeline.h"
#include "shinkou/render/StaticMeshPage.h"
#include <array>
#include <chrono>
#include <iostream>
#include <limits>

namespace {
using namespace shinkou;
using namespace shinkou::render;
using namespace shinkou::math;

void check(bool ok, const char *message) {
    if (!ok)
        throw std::runtime_error(message);
}

template <class T> std::vector<std::uint8_t> bytes(const std::vector<T> &v) {
    std::vector<std::uint8_t> result(v.size() * sizeof(T));
    std::memcpy(result.data(), v.data(), result.size());
    return result;
}

struct Fixture {
    Renderer renderer;
    World world;
    RenderScene scene;
    RayMaterials library;
    RayLightingSettings settings;
    ResourceHandle mat, second;

    Fixture() {
        const auto pipeline = renderer.create_pipeline({"rays", 1, 2, 0, true, true, false, true});
        mat = renderer.create_material({"opaque", pipeline, {}, false});
        second = renderer.create_material({"cutout", pipeline, {}, false});
        check(mat && second, "create null materials");
        library[mat.id] = {};
        library[second.id].alphaTest = true;
        settings.globalIllumination = true;
    }

    template <class T> ResourceHandle buffer(const std::vector<T> &v) {
        constexpr bool vertices = std::is_same_v<T, PbrMeshVertex>;
        auto handle = renderer.create_buffer({v.size() * sizeof(T), sizeof(T), vertices, !vertices,
                                              bytes(v)});
        check(bool(handle), "create retained stream");
        return handle;
    }

    Entity draw(ResourceHandle vb, ResourceHandle ib, ResourceHandle material, unsigned start,
                unsigned count, int offset = 0, Vec3 position = {}) {
        auto entity = world.ecs().create();
        TransformComponent transform;
        transform.local.position = position;
        world.ecs().emplace<TransformComponent>(entity, transform);
        MeshRendererComponent mesh{vb, ib, material, count};
        mesh.firstIndex = start;
        mesh.vertexOffset = offset;
        world.ecs().emplace<MeshRendererComponent>(entity, mesh);
        return entity;
    }
};

struct Probe : ray_detail::LightingScene {
    using LightingScene::indexData_;
    using LightingScene::ranges_;
    using LightingScene::geometry_data;
    using LightingScene::geometry_count;
    using LightingScene::params;
    using LightingScene::surfaces_;
    using LightingScene::sourceIndices_;
    using LightingScene::sourceVertices_;
    using LightingScene::newIndices;
    using LightingScene::newVertices;
    using LightingScene::reusedGeometry_;
    using LightingScene::splitGeometryCount_;
    using LightingScene::dynamicVertexCount_;
    using LightingScene::prefixOnly_;
    using LightingScene::surfaceVersion_;
    using LightingScene::rebuild;
    using LightingScene::atlas_;
    using LightingScene::pack_vertices;
    using LightingScene::refit;
    using LightingScene::streams_;
    using LightingScene::vertexData_;
    RayLightingStats recorded;

    bool run(Fixture &f) {
        return prepare(f.renderer, f.scene, f.library, f.scene.view(), f.settings, 1920, 1080);
    }
    unsigned submit() {
        TextureDesc output;
        commit(output, recorded, RayExecution::Cpu);
        return recorded.triangles;
    }
    template <class T> static bool equal(const std::vector<T> &a, const std::vector<T> &b) {
        return a.size() == b.size() && !std::memcmp(a.data(), b.data(), a.size() * sizeof(T));
    }
    void verify(Fixture &f) {
        f.scene.extract(f.world, f.renderer);
        Probe cold;
        check(run(f) && cold.run(f), "empty test scene");
        check(equal(vertexData_, cold.vertexData_) && equal(indexData_, cold.indexData_) &&
                  equal(ranges_, cold.ranges_) && equal(surfaces_, cold.surfaces_) &&
                  equal(atlas_, cold.atlas_) && equal(lights, cold.lights) &&
                  !std::memcmp(&params, &cold.params, sizeof(params)),
              "cached GPU inputs differ from a cold scene");
        const auto triangles = unsigned(indexData_.size() / 3);
        check(submit() == triangles, "triangle count changed after commit");
    }
};

void check_transforms() {
    std::vector<PbrMeshVertex> input(16 * 1024 + 3);
    for (unsigned i = 0; i < input.size(); ++i)
        input[i] = {{float(i % 101), -float(i), 1}, {.3f, .5f},
                    {float(i % 13), -float(i % 17), float(i % 23)}};
    input[1].normal = {0, -0.f, 1e-25f};
    input[2].normal = {1e28f, 1e30f, -1e29f};
    input[3].normal.x = std::numeric_limits<float>::infinity();
    input[4].normal.y = std::numeric_limits<float>::quiet_NaN();
    input[1023].normal = input[1024].normal = input[1025].normal = {1, -0.f, 0};
    BufferDesc vb{};
    vb.initialData = bytes(input);
    Probe probe;
    Mat4 matrix = Translation({3, -2, 1}) * Rotation(FromAxisAngle({1, 2, 3}, .7f)) *
                  Scale({-2, .75f, 4});
    probe.streams_.push_back({{}, matrix, &vb, 0, unsigned(input.size() - 1)});
    const auto verify = [&](bool valid, bool changed) {
        Mat4 inverse;
        check(Inverse(matrix, inverse), "invert test matrix");
        auto expected = input;
        for (auto &v : expected) {
            v.position = TransformPoint(matrix, v.position);
            const auto n = v.normal;
            const auto &m = inverse.m;
            v.normal = Normalize(Vec3{Dot(n, {m[0], m[1], m[2]}), Dot(n, {m[4], m[5], m[6]}),
                                      Dot(n, {m[8], m[9], m[10]})});
        }
        probe.streams_.front().matrix = matrix;
        probe.pack_vertices(valid);
        check(Probe::equal(expected, probe.vertexData_) && probe.newVertices == changed,
              "ray vertex batch differs from scalar transform");
    };
    verify(false, true);
    verify(true, false);
    input.back().position.z = 3;
    vb.initialData = bytes(input);
    verify(true, true);
    input.front().normal = {1e-25f, 0, 0}; // Still normalizes to zero.
    vb.initialData = bytes(input);
    verify(true, false);
    matrix.m[3] = -.1f; // Projective, including w == 0.
    verify(true, true);
    if (auto *pool = render_detail::default_pool()) {
        jobs::Counter done;
        matrix.m[3] = 0;
        pool->submit([&] { verify(true, true); }, &done);
        pool->wait_for_workers(done);
        if (auto error = pool->take_exception())
            std::rethrow_exception(error);
    }
}

void shared_linear_transforms() {
    std::vector<PbrMeshVertex> input{
        {{1, -2, 3}, {.5f, .8f}, {1, -0.f, 0}},
        {{-4, 5, 0}, {}, {2, -3, 4}},
        {{2, 3, 1}, {}, {1e-25f, 0, 0}}};
    auto other = input;
    other[0].normal = {0, 1, 0};
    BufferDesc vb{}, vb2{};
    vb.initialData = bytes(input);
    vb2.initialData = bytes(other);
    Probe p;
    auto linear = Scale({-2, .75f, 4});
    linear.m[4] = .625f;
    auto projective = linear;
    projective.m[3] = .025f;
    for (const auto &basis : {Mat4::Identity(), linear, projective}) {
        for (unsigned i = 1; i <= 5; ++i) {
            auto matrix = basis;
            matrix.m[12] = float(i) * .125f;
            matrix.m[13] = -float(i);
            p.streams_.push_back({{}, matrix, i == 4 ? &vb2 : &vb, 0, 2});
        }
    }
    const auto verify = [&](bool valid, bool changed) {
        std::vector<PbrMeshVertex> expected;
        for (const auto &stream : p.streams_) {
            Mat4 inv;
            check(Inverse(stream.matrix, inv), "invert instance transform");
            for (auto v : stream.buffer == &vb ? input : other) {
                v.position = TransformPoint(stream.matrix, v.position);
                const auto n = v.normal;
                const auto &m = inv.m;
                v.normal = Normalize(Vec3{Dot(n, {m[0], m[1], m[2]}), Dot(n, {m[4], m[5], m[6]}),
                                          Dot(n, {m[8], m[9], m[10]})});
                expected.push_back(v);
            }
        }
        p.pack_vertices(valid);
        check(Probe::equal(expected, p.vertexData_) && p.newVertices == changed,
              "shared linear transforms differ from per-instance scalar inverses");
    };
    verify(false, true);
    verify(true, false);
    p.streams_[2].matrix.m[14] = 11;
    verify(true, true);
    input[1].normal = {0, 0, -1};
    vb.initialData = bytes(input);
    verify(true, true);
    p.streams_[1].matrix.m[12] = std::numeric_limits<float>::infinity();
    bool rejected = false;
    try { p.pack_vertices(false); } catch (const std::runtime_error &) { rejected = true; }
    check(rejected, "non-finite translation bypassed inverse validation");
}

void split_geometry_cache() {
    Fixture f;
    std::vector<PbrMeshVertex> vertices{
        {{-1, -1, 0}, {}, {0, 0, -1}}, {{0, 1, 0}, {}, {0, 0, -1}},
        {{1, -1, 0}, {}, {0, 0, -1}}};
    const auto vb = f.buffer(vertices);
    const auto ib = f.buffer(std::vector<unsigned>{0, 1, 2});
    const auto front = f.draw(vb, ib, f.mat, 0, 3, 0, {0, 0, 3});
    f.draw(vb, ib, f.mat, 0, 3, 0, {0, 0, -5});
    auto texture = f.renderer.create_texture({1, 1, 1, 1, "rgba8", false, false, {255, 0, 0, 255}});
    check(bool(texture), "ray material texture");
    f.library[f.mat.id].baseColorTexture = texture;
    f.settings.policy = RayPolicy::Cpu;
    RenderScene raster;
    RasterExtraction extract{{}, 64, 64};
    extract.shadows.enabled = false;
    extract.rayScene = &f.scene;
    auto camera = make_render_view({}, {}, 1);
    Probe gpu;
    RayLighting cpu;
    auto verify = [&](bool reuse, unsigned triangles = 2) {
        raster.extract_raster(f.world, f.renderer, extract, &camera);
        check(raster.meshes().size() == 1 && raster.shadow_meshes().empty() &&
              f.scene.shadow_meshes().size() == 2 && f.scene.geometry_revision(), "independent ray scene");
        check(gpu.run(f) && gpu.reusedGeometry_ == reuse && gpu.submit() == triangles,
              "incorrect GPU geometry cache decision");
        Probe cold;
        check(cold.run(f) && Probe::equal(cold.vertexData_, gpu.vertexData_) &&
              Probe::equal(cold.indexData_, gpu.indexData_) && Probe::equal(cold.atlas_, gpu.atlas_),
              "ray cache differs from cold packing");
        for (const auto &entry : f.library)
            cpu.set_material({unsigned(entry.first), ResourceKind::Material}, entry.second);
        TextureDesc pixels;
        std::string error;
        check(cpu.render(f.renderer, f.scene, camera, f.settings, 8, 8, 0, pixels, error), error.c_str());
        check(cpu.stats().reusedGeometry == reuse && cpu.stats().triangles == triangles &&
              !pixels.initialData.empty(), "incorrect CPU geometry cache decision");
    };
    verify(false);
    verify(true);
    const auto revision = f.scene.geometry_revision();
    Transform moved;
    moved.position.x = .1f;
    camera = make_render_view({}, moved, 1);
    verify(true);
    check(f.scene.geometry_revision() == revision, "camera invalidated world geometry");
    const auto vbRevision = f.renderer.retained_data_revision(vb);
    check(!f.renderer.update_buffer({vb, 900, {1}}) &&
          f.renderer.retained_data_revision(vb) == vbRevision, "failed update changed the revision");
    verify(true);
    vertices[1].position.y = 1.5f;
    BufferUpdate upload{vb, 0, bytes(vertices)};
    check(f.renderer.update_buffer_and_swap(upload), "skin-style buffer swap");
    verify(false);
    check(gpu.newVertices && !gpu.newIndices, "missed in-place vertex change");
    verify(true);
    check(f.renderer.update_buffer({ib, 0, bytes(std::vector<unsigned>{0, 2, 1})}), "index edit");
    verify(false);
    check(gpu.newIndices, "missed in-place topology update");
    check(f.renderer.update_texture({texture, 0, 0, 1, 1, 4, {0, 255, 0, 255}}), "texture edit");
    verify(false);
    check(gpu.atlas_.front() == 0xff00ff00u, "stale secondary hit texture");
    f.library[f.mat.id].roughness = .35f;
    verify(false);
    verify(true);
    f.world.ecs().get<TransformComponent>(front).local.position.z += .5f;
    verify(false);
    verify(true);
    check(f.renderer.update_buffer({ib, 0, bytes(std::vector<unsigned>{8})}), "invalid index upload");
    bool rejected = false;
    try {
        gpu.run(f);
    } catch (const std::runtime_error &) {
        rejected = true;
    }
    check(rejected, "invalid retained indices bypassed validation");
    check(f.renderer.update_buffer({ib, 0, bytes(std::vector<unsigned>{0})}), "restore indices");
    verify(false);
    check(gpu.newIndices && gpu.newVertices, "failed gather was reused");
}

void offline_snapshot() {
    Fixture f;
    std::vector<PbrMeshVertex> vertices{
        {{100, 100, 100}}, {{-1, -1, 0}}, {{0, 1, 0}}, {{1, -1, 0}}};
    const auto vb = f.buffer(vertices);
    const auto ib = f.buffer(std::vector<std::uint16_t>{99, 99, 99, 2, 3, 4, 2, 2, 2});
    const auto wide = f.buffer(std::vector<std::uint32_t>{99, 99, 99, 0, 1, 2});
    const auto front = f.draw(vb, ib, f.mat, 3, 6, -1, {0, 0, 3});
    f.draw(vb, wide, f.second, 3, 3, 1, {0, 0, -5});
    RayLighting lighting;
    RayScene geometry;
    std::vector<OfflineSurface> surfaces;
    std::string error;
    const auto camera = make_render_view({}, {}, 1);
    RenderScene raster;
    RasterExtraction request{{}, 8, 8};
    request.shadows.enabled = false;
    request.rayScene = &f.scene;
    const auto extract = [&] { raster.extract_raster(f.world, f.renderer, request, &camera); };
    extract();
    const auto capture = [&] {
        if (!lighting.snapshot_offline(f.renderer, f.scene, geometry, surfaces, error))
            throw std::runtime_error(error);
    };
    const auto reject = [&](const char *why) {
        const auto revision = geometry.revision();
        const auto before = surfaces;
        check(!lighting.snapshot_offline(f.renderer, f.scene, geometry, surfaces, error) &&
                  error.find(why) != std::string::npos,
              "invalid offline input accepted or missing its diagnostic");
        check(revision == geometry.revision() && surfaces.size() == before.size() &&
                  (before.empty() || Probe::equal(before, surfaces)),
              "failed capture changed previous outputs");
    };
    check(!lighting.snapshot_offline(f.renderer, raster, geometry, surfaces, error) &&
              error.find("rayScene") != std::string::npos, "accepted a culled raster scene");
    reject("unregistered");
    PbrMaterialDesc red;
    red.baseColorFactor = {.8f, .4f, .2f, 1};
    red.metallic = .5f;
    red.emissiveFactor = {1, 0, 0};
    red.emissiveStrength = 2;
    lighting.set_material(f.mat, red);
    auto blue = f.library.at(f.second.id);
    lighting.set_material(f.second, blue);
    reject("alpha");
    blue.visibleInRays = false;
    lighting.set_material(f.second, blue);
    capture();
    check(surfaces.size() == 1 && geometry.triangles().size() == 1 &&
              surfaces[0].albedo.x == .4f && surfaces[0].emission.x == 2 &&
              geometry.triangles()[0].a == std::array<float,3>{-1, -1, 3},
          "offline filtering, offsets, transform or material factors");
    const auto one = geometry.revision();
    blue.visibleInRays = true;
    blue.alphaTest = false;
    blue.emissiveFactor = {0, 0, 1};
    lighting.set_material(f.second, blue);
    capture();
    const auto back = geometry.intersect({{0, 0, 0}, 0, {0, 0, -1}, 10});
    check(geometry.revision() != one && surfaces.size() == 2 && back.hit() && back.t == 5 &&
              surfaces.at(back.triangle).emission.z == 1, "missing off-camera geometry or wrong surface");
    OfflineRenderSettings settings;
    settings.width = settings.height = settings.samplesPerPixel = 1;
    settings.diffuseBounces = 0;
    settings.denoise = false;
    OfflineFrame frame;
    if (!render_offline(geometry, f.scene.view(), surfaces, f.scene.lights(), settings, frame, error))
        throw std::runtime_error(error);
    check(frame.radiance[0].x == 2 && frame.radiance[0].z == 0, "wrong offline primary hit");
    const auto two = geometry.revision();
    red.emissiveStrength = 4;
    lighting.set_material(f.mat, red);
    capture();
    const auto primary = geometry.intersect({{0, 0, 0}, 0, {0, 0, 1}, 10});
    check(geometry.revision() == two && primary.hit() && surfaces.at(primary.triangle).emission.x == 4,
          "material-only change rebuilt the BVH or reused old shading");
    TextureDesc pixels;
    f.settings.policy = RayPolicy::Cpu;
    if (!lighting.render(f.renderer, f.scene, camera, f.settings, 8, 8, 0, pixels, error))
        throw std::runtime_error(error);
    RayScene sharedA, sharedB;
    check(lighting.snapshot_offline(f.renderer, f.scene, sharedA, surfaces, error) &&
              lighting.snapshot_offline(f.renderer, f.scene, sharedB, surfaces, error) &&
              sharedA.revision() == sharedB.revision(), "failed to share reference BVH");
    blue.baseColorFactor.y = 2;
    lighting.set_material(f.second, blue);
    reject("albedo");
    blue.baseColorFactor.y = 1;
    blue.emissiveStrength = std::numeric_limits<float>::infinity();
    lighting.set_material(f.second, blue);
    reject("emission");
    blue.emissiveStrength = 1;
    lighting.set_material(f.second, blue);
    auto &mesh = f.world.ecs().get<MeshRendererComponent>(front);
    mesh.vertexOffset = -3;
    extract();
    reject("vertex outside");
    mesh.vertexOffset = -1;
    BufferDesc unretained{vertices.size() * sizeof(PbrMeshVertex), sizeof(PbrMeshVertex), true,
                          false, bytes(vertices)};
    unretained.retainCpuCopy = false;
    mesh.vertexBuffer = f.renderer.create_buffer(unretained);
    extract();
    reject("retained");
    mesh.vertexBuffer = vb;
    extract();
    vertices[1].position.x = std::numeric_limits<float>::quiet_NaN();
    check(f.renderer.update_buffer({vb, 0, bytes(vertices)}), "NaN vertex upload");
    reject("invalid transformed");
    vertices[1].position.x = -2;
    check(f.renderer.update_buffer({vb, 0, bytes(vertices)}), "offline vertex upload");
    capture();
    check(geometry.revision() != two && sharedA.triangles()[0].a[0] == -1 &&
              geometry.triangles()[0].a[0] == -2, "stale or mutated offline BVH");
    blue.visibleInRays = false;
    lighting.set_material(f.second, blue);
    f.scene.extract(f.world, f.renderer, 1, &camera);
    capture();
    check(geometry.triangles().size() == 1, "full scene capture retained a hidden triangle");
    red.visibleInRays = false;
    lighting.set_material(f.mat, red);
    reject("no visible");
}

void standard_offline_materials() {
    Renderer renderer(BackendApi::Null);
    StandardRenderPipeline pipeline;
    StandardRenderPipelineDesc options;
    check(!options.retainOfflineMaterials && !options.rayLighting.enabled(), "unexpected ray defaults");
    options.width = options.height = 16;
    options.presentationFormat = "rgba8";
    options.shadows.enabled = options.ssao = options.ssr = options.bloom = options.exposure = false;
    options.retainOfflineMaterials = true;
    check(renderer.initialize() && pipeline.initialize(renderer, options), "offline null pipeline");
    const std::vector<PbrMeshVertex> vertices{{{-1, -1, 0}}, {{0, 1, 0}}, {{1, -1, 0}}};
    const auto vb = renderer.create_buffer({3 * sizeof(PbrMeshVertex), sizeof(PbrMeshVertex),
                                             true, false, bytes(vertices)});
    const auto ib = renderer.create_buffer({12, 4, false, true, bytes(std::vector<unsigned>{0, 1, 2})});
    PbrMaterialDesc desc;
    desc.emissiveFactor.y = 3;
    const auto material = pipeline.create_material(renderer, desc);
    check(vb && ib && material, "offline pipeline resources");
    World world;
    const auto mesh = world.ecs().create();
    world.ecs().emplace<TransformComponent>(mesh, TransformComponent{});
    world.ecs().emplace<MeshRendererComponent>(mesh, MeshRendererComponent{vb, ib, material, 3});
    RenderScene scene;
    scene.extract(world, renderer);
    RayScene geometry;
    std::vector<OfflineSurface> surfaces;
    std::string error;
    check(pipeline.ray_lighting().snapshot_offline(renderer, scene, geometry, surfaces, error) &&
              surfaces.size() == 1 && surfaces[0].emission.y == 3,
          "raster-only pipeline did not register offline factors");
    pipeline.release(renderer);
    check(geometry.revision() && surfaces[0].emission.y == 3, "snapshot borrowed pipeline state");
}

void merged_geometry() {
    Fixture f;
    const auto paint = f.renderer.create_texture({1,1,1,1,"rgba8",false,false,{255,0,0,255}});
    check(bool(paint), "ray texture setup");
    auto &a = f.library.at(f.mat.id);
    auto &b = f.library.at(f.second.id);
    a.baseColorTexture = paint;
    b = a; // Different handles, identical shader-visible values.
    std::vector<PbrMeshVertex> vertices{{{-1,-1,0}},{{1,-1,0}},{{1,1,0}},{{-1,1,0}}};
    std::vector<std::uint16_t> indices{2,3,4,2,4,5};
    const auto vb = f.buffer(vertices), ib = f.buffer(indices);
    for (unsigned i=0; i<1024; ++i)
        f.draw(vb,ib,i>=256 && i<768 ? f.second : f.mat,0,6,-2,{float(i+1),0,4});
    RenderScene raster;
    RasterExtraction request{{},64,64};
    request.shadows.enabled = false;
    request.rayScene = &f.scene;
    const auto view = make_render_view({}, {}, 1);
    raster.extract_raster(f.world,f.renderer,request,&view);
    Probe p;
    const auto prepare = [&](unsigned runs, bool topology, bool pose) {
        check(p.run(f) && p.ranges_.size() == runs && p.surfaces_.size() == runs &&
                  p.newIndices == topology && p.newVertices == pose, "ray run update flags");
        check(p.sourceIndices_.size() == 12 && p.sourceVertices_.size() == 4,
              "repeated geometry duplicated source snapshots");
    };
    const auto verify = [&] {
        check(p.submit() == 2048 && p.indexData_.size() == 6144 && p.vertexData_.size() == 4096,
              "merging changed the triangle or vertex count");
        // Mirror Candidate/CommittedGeometryIndex + PrimitiveIndex addressing.
        for (unsigned r=0; r<p.ranges_.size(); ++r) {
            const auto start = p.ranges_[r].firstTriangle;
            const auto end = r+1<p.ranges_.size() ? p.ranges_[r+1].firstTriangle : 2048u;
            for (unsigned primitive=0; primitive<end-start; ++primitive) {
                const auto tri = start + primitive, draw = tri / 2;
                const auto &m = f.library.at(f.scene.shadow_materials()[draw].id);
                const auto &surface = p.surfaces_[r];
                check(p.ranges_[r].opaque == unsigned(!m.alphaTest || m.alphaCutoff<=0) &&
                          surface.cutoff == (m.alphaTest ? m.alphaCutoff : 0.f) &&
                          surface.rough == m.roughness && surface.tile == 0,
                      "ray hit resolved to an incorrect surface");
                for (unsigned j=0; j<3; ++j) {
                    const auto v = indices[(tri%2)*3+j]-2;
                    const auto id = p.indexData_[tri*3+j];
                    check(id == draw*4+v && p.vertexData_[id].position.y == vertices[v].position.y &&
                              p.vertexData_[id].position.x == vertices[v].position.x + draw + 1,
                          "ray hit resolved to an incorrect triangle");
                }
            }
        }
    };
    prepare(1,true,true);
    verify();
    prepare(1,false,false);
    check(p.reusedGeometry_, "stable merged scene missed the version cache");
    verify();
    b.alphaTest = true;
    prepare(3,true,false);
    check(p.ranges_[1].firstTriangle == 512 && p.ranges_[2].firstTriangle == 1536,
          "nonadjacent runs or masked ranges merged");
    verify();
    b.alphaCutoff = .25f;
    prepare(3,false,false);
    verify();
    b.alphaTest = false;
    b.roughness = .2f;
    prepare(3,true,false);
    verify();
    b = a;
    prepare(1,true,false);
    verify();
    indices[1] = 5;
    check(f.renderer.update_buffer({ib,0,bytes(indices)}), "shared ray topology edit");
    prepare(1,true,false);
    verify();
    vertices[2].position.y = 3;
    check(f.renderer.update_buffer({vb,0,bytes(vertices)}), "shared ray vertex edit");
    prepare(1,false,true);
    verify();
    check(f.renderer.update_texture({paint,0,0,1,1,4,{0,255,0,255}}), "shared ray paint edit");
    prepare(1,false,false);
    check(!p.reusedGeometry_ && p.atlas_[0] == 0xff00ff00u, "stale merged surface atlas");
    verify();
    b.visibleInRays = false;
    prepare(1,true,true);
    check(p.submit() == 1024, "hidden run remained in the acceleration structure");
    b.visibleInRays = true;
    prepare(1,true,true);
    verify();
}

void fragmented_geometry() {
    Fixture f;
    constexpr unsigned count = 4097;
    auto &a = f.library.at(f.mat.id);
    auto &b = f.library.at(f.second.id);
    a.roughness = .25f;
    b.roughness = .75f;
    b.alphaCutoff = .45f;
    const auto separate = f.renderer.create_material(
        std::get<MaterialDesc>(*f.renderer.resource_description(f.mat)));
    check(bool(separate), "create independent material");
    f.library[separate.id] = a;
    const auto vb = f.buffer(std::vector<PbrMeshVertex>{{{-1,-1,0}},{{1,-1,0}},{{0,1,0}}});
    const auto ib = f.buffer(std::vector<std::uint16_t>{0,1,2,0,2,1});
    for (unsigned i=0; i<count; ++i)
        f.draw(vb,ib,i%2 ? f.second : (i==4 ? separate : f.mat),0,i%2 ? 6 : 3,0,{float(i),0,2});
    Probe probe;
    const auto verify = [&](bool masked) {
        probe.verify(f);
        const auto &data = probe.geometry_data();
        const auto groups = probe.geometry_count();
        check(groups == 17 && probe.ranges_.size() == count, "fragmented geometry count");
        unsigned tri = 0;
        for (unsigned run=0; run<count; ++run) {
            const auto &header = data.at(run/256);
            check((header.opaque >> 1) == groups &&
                  bool(header.opaque & 1) == (!masked || run==count-1),
                  "incorrect opacity in a mixed hardware geometry");
            if (run%256 == 0)
                check(header.firstTriangle == tri, "incorrect group primitive offset");
            for (unsigned k=0; k<1+run%2; ++k,++tri) {
                const auto &pair = data.at((header.opaque >> 1) + tri/2);
                const auto word = tri%2 ? pair.opaque : pair.firstTriangle;
                const auto id = (word >> probe.params.materialShift) & probe.params.materialMask;
                check((word & 65535u) == run && id == run%2 &&
                      !std::memcmp(&probe.surfaces_.at(id), &probe.surfaces_.at(run),
                                   sizeof(ray_detail::Surface)) &&
                      probe.surfaces_.at(id).cutoff == (masked && run%2 ? .45f : 0.f),
                      "fragmented hit resolved to the wrong material");
            }
        }
        check(data.size() == groups+(tri+1)/2, "packed triangle table size");
    };
    verify(true);
    f.library.at(separate.id).roughness = .4f;
    check(probe.run(f) && !probe.newIndices && !probe.newVertices &&
              probe.params.materialShift == 0 && probe.params.materialMask == 65535u &&
              probe.surfaces_.at(4).rough == .4f,
          "edited shared material did not fall back to original IDs without an AS rebuild");
    probe.submit();
    f.library.at(separate.id) = a;
    verify(true);
    b.alphaTest = false;
    verify(false);
    b = a;
    probe.verify(f);
    check(probe.geometry_count()==1 && probe.geometry_data().size()==1,
          "coalesced material retained a stale triangle table");
}

void moving_prefix() {
    Fixture f;
    std::vector<PbrMeshVertex> vertices{
        {{-1,-1,0},{},{1,0,0}}, {{1,-1,0},{},{0,1,0}},
        {{0,1,0},{},{0,0,1}}, {{0,0,1},{},{0,2,0}}};
    std::vector<std::uint16_t> indices{1,2,3,2,3,4};
    const auto vb = f.buffer(vertices), ib = f.buffer(indices);
    const auto a = f.draw(vb, ib, f.mat, 0, 3, -1);
    const auto b = f.draw(vb, ib, f.mat, 3, 3, -1);
    f.draw(vb, ib, f.second, 0, 3, -1, {1,2,3});
    f.library.at(f.second.id).visibleInRays = false;
    auto &ecs = f.world.ecs();
    MeshRendererComponent first{vb, ib, f.mat, 3};
    first.vertexOffset = -1;
    auto other = first;
    other.firstIndex = 3;
    const auto owner = ecs.create();
    StaticMeshPageComponent component;
    component.detail = StaticMeshPage::build({{ecs.create(), first}, {ecs.create(), other},
                                              {ecs.create(), first, Translation({80,0,0})}});
    ecs.emplace<StaticMeshPageComponent>(owner, component);
    RenderScene raster;
    RasterExtraction request{{},64,64};
    request.rayScene = &f.scene;
    request.shadows.enabled = false;
    auto view = make_render_view({}, {}, 1);
    auto &poseA = ecs.get<TransformComponent>(a).local;
    auto &poseB = ecs.get<TransformComponent>(b).local;
    Probe p;
    const auto extract = [&] { raster.extract_raster(f.world, f.renderer, request, &view); };
    const auto verify = [&](bool prefix, bool reuse = false) {
        const auto version = p.surfaceVersion_;
        extract();
        Probe cold;
        check(p.run(f) && cold.run(f) && p.prefixOnly_ == prefix && p.reusedGeometry_ == reuse,
              "incorrect dynamic prefix decision");
        check(p.splitGeometryCount_ == 1 && p.geometry_count() == 2 &&
              p.geometry_data()[1].firstTriangle == 2 && p.dynamicVertexCount_ == cold.dynamicVertexCount_,
              "shared surface or stream crossed the dynamic boundary");
        for (unsigned i = 0; i < p.indexData_.size(); ++i)
            check((p.indexData_[i] < p.dynamicVertexCount_) == (i < 6),
                  "a static BLAS referenced a dynamic vertex");
        check(Probe::equal(p.vertexData_, cold.vertexData_) && Probe::equal(p.indexData_, cold.indexData_) &&
              Probe::equal(p.geometry_data(), cold.geometry_data()) && Probe::equal(p.surfaces_, cold.surfaces_) &&
              !std::memcmp(&p.params, &cold.params, sizeof(p.params)),
              "dynamic pose, material or probe bounds differ from cold packing");
        if (prefix)
            check(!p.newIndices && p.newVertices && p.rebuild && p.refit && version == p.surfaceVersion_,
                  "prefix update reuploaded static inputs");
        check(p.submit() == 5 && p.recorded.dynamicTriangles == 2 &&
              p.recorded.reusedStaticBlas == prefix, "split submission stats");
    };
    verify(false);
    check(p.dynamicVertexCount_ == 4, "shared submeshes duplicated prefix vertices");
    verify(false, true);
    poseA.position.x = poseB.position.x = -150;
    verify(true);
    poseA.rotation = poseB.rotation = FromAxisAngle({0,1,0}, .7f);
    poseA.scale = poseB.scale = {-2, .25f, 3};
    verify(true);
    poseA = poseB = {};
    verify(true);
    poseA.position.x = -3; // Two submeshes no longer share one stream.
    verify(false);
    check(p.newIndices && p.dynamicVertexCount_ == 6, "split dynamic stream retained topology");
    poseA.position.x = -4;
    verify(true);
    poseB.position.x = -4;
    verify(false);
    f.library.at(f.mat.id).roughness = .17f;
    poseA.position.y = poseB.position.y = 2;
    verify(false);
    vertices[1].position.y = -12;
    check(f.renderer.update_buffer({vb,0,bytes(vertices)}), "edit shared prefix vertex buffer");
    verify(false);
    std::swap(indices[0],indices[1]);
    check(f.renderer.update_buffer({ib,0,bytes(indices)}), "edit shared prefix index buffer");
    verify(false);
    check(p.newIndices, "shared static index edit missed");
    ecs.get<StaticMeshPageComponent>(owner).origin[0] += 20;
    verify(false);
    view.worldOrigin[0] += .25;
    verify(false);
    poseA.position.z = poseB.position.z = 5;
    extract();
    check(p.run(f) && p.prefixOnly_, "expected moving prefix before failed submission");
    verify(false); // No submit. Retry must refresh both ASs.
    check(p.newIndices && p.newVertices && !p.refit, "failed prefix reused GPU inputs");
    poseA.scale.x = poseB.scale.x = 0;
    extract();
    bool rejected = false;
    try { p.run(f); } catch (const std::runtime_error &) { rejected = true; }
    check(rejected, "singular prefix transform accepted");
    poseA.scale.x = poseB.scale.x = 1;
    verify(false);
    f.library.at(f.mat.id).visibleInRays = false;
    f.library.at(f.second.id).visibleInRays = true;
    check(p.run(f) && !p.splitGeometryCount_ && !p.dynamicVertexCount_ && p.submit() == 1 &&
          !p.recorded.dynamicTriangles, "filtered static suffix retained a split");
}

void fragmented_prefix() {
    Fixture f;
    // Just beyond 128 triangles per run. In a split scene large meshes
    // must not push dense static pages back to one geometry per material.
    constexpr unsigned count = 4097, perRun = 129, triangles = 1 + count * perRun;
    auto &ecs = f.world.ecs();
    const auto vb = f.buffer(std::vector<PbrMeshVertex>{{{-1,-1,0}},{{1,-1,0}},{{0,1,0}}});
    std::vector<unsigned> indices(3 * perRun);
    for (unsigned i = 0; i < indices.size(); ++i) indices[i] = i % 3;
    const auto ib = f.buffer(indices);
    const auto moving = f.draw(vb, ib, f.mat, 0, 3);
    std::vector<StaticMeshInstance> items;
    for (unsigned i = 0; i < count; ++i)
        items.push_back({ecs.create(), {vb,ib,i%2 ? f.second : f.mat,3 * perRun}, Translation({float(i),0,0})});
    StaticMeshPageComponent component;
    component.detail = StaticMeshPage::build(std::move(items));
    ecs.emplace<StaticMeshPageComponent>(ecs.create(), component);
    RenderScene raster;
    RasterExtraction request{{},64,64};
    request.rayScene = &f.scene;
    request.shadows.enabled = false;
    Probe p;
    for (unsigned frame = 0; frame < 2; ++frame) {
        ecs.get<TransformComponent>(moving).local.position.x = -float(frame);
        raster.extract_raster(f.world, f.renderer, request);
        check(p.run(f) && p.prefixOnly_ == bool(frame) && p.splitGeometryCount_ == 1 &&
              p.dynamicVertexCount_ == 3 && p.geometry_count() == 18 && p.ranges_.size() == count + 1,
              "fragmented split group count");
        const auto &data = p.geometry_data();
        for (unsigned tri = 0; tri < triangles; ++tri) {
            const auto run = tri ? 1 + (tri - 1) / perRun : 0;
            const auto group = run ? 1 + (run - 1) / 256 : 0;
            const auto &header = data.at(group);
            const auto start = group ? 1 + (group - 1) * 256 * perRun : 0;
            const auto &pair = data.at((header.opaque >> 1) + tri / 2);
            const auto word = tri % 2 ? pair.opaque : pair.firstTriangle;
            const auto id = (word >> p.params.materialShift) & p.params.materialMask;
            check(header.firstTriangle == start && (header.opaque >> 1) == 18 &&
                  bool(header.opaque & 1) == (!group || group == 17) && (word & 65535) == run &&
                  id == (run && !(run % 2) ? 2u : 0u), "fragmented prefix material addressing");
        }
        check(p.submit() == triangles && p.recorded.dynamicTriangles == 1,
              "incorrect dynamic triangles after packed split");
    }
}

void million_instances() {
    Fixture f;
    auto &ecs = f.world.ecs();
    constexpr unsigned count = 1024*1024, chunk = 1024;
    const auto vb = f.buffer(std::vector<PbrMeshVertex>{{{-1,-1,0}},{{1,-1,0}},{{0,1,0}}});
    const auto ib = f.buffer(std::vector<std::uint16_t>{0,1,2});
    const MeshRendererComponent mesh{vb,ib,f.mat,3};
    ecs.reserve(count+count/chunk);
    std::vector<Entity> ids(count);
    ecs.create_batch(ecs.store().empty_archetype(),ids.data(),count);
    for (unsigned row=0; row<count/chunk; ++row) {
        std::vector<StaticMeshInstance> items;
        items.reserve(chunk);
        for (unsigned i=0; i<chunk; ++i)
            items.push_back({ids[row*chunk+i],mesh,Translation({3.f*i,0,-4})});
        StaticMeshPageComponent page;
        page.origin = {0,3.*row,0};
        page.detail = StaticMeshPage::build(std::move(items));
        ecs.emplace<StaticMeshPageComponent>(ecs.create(),std::move(page));
    }
    RasterExtraction request{{},1920,1080};
    request.rayScene = &f.scene;
    request.shadows.enabled = false;
    RenderScene raster;
    const auto view = make_render_view({}, {}, 16.f/9.f);
    raster.extract_raster(f.world,f.renderer,request,&view);
    check(f.scene.shadow_meshes().size()==count, "missing million-scene geometry");
    Probe p;
    using Clock = std::chrono::steady_clock;
    const auto measure = [&] {
        const auto begin = Clock::now();
        check(p.run(f), "million ray gather");
        const auto elapsed = Clock::now()-begin;
        check(p.submit()==count && p.vertexData_.size()==3*count && p.ranges_.size()==1 &&
                  p.surfaces_.size()==1, "million scene did not coalesce");
        return std::chrono::duration<double,std::micro>(elapsed).count();
    };
    const double cold = measure();
    std::array<double,31> hot{};
    for (auto &sample : hot) {
        sample = measure();
        check(p.reusedGeometry_, "million scene failed to reuse the snapshot");
    }
    std::sort(hot.begin(),hot.end());
    std::cout << "instances=" << count << " triangles=" << count << " geometries=" << p.ranges_.size()
              << " surfaces=" << p.surfaces_.size() << " cold_ms=" << cold/1000
              << " cached_median_us=" << hot[15] << " source_vertex_bytes="
              << p.sourceVertices_.size()*sizeof(PbrMeshVertex)
              << " source_index_bytes=" << p.sourceIndices_.size() << '\n';
}

void correctness() {
    moving_prefix();
    fragmented_prefix();
    merged_geometry();
    fragmented_geometry();
    offline_snapshot();
    standard_offline_materials();
    check_transforms();
    shared_linear_transforms();
    split_geometry_cache();
    Fixture f;
    std::vector<PbrMeshVertex> vertices(10);
    for (unsigned i = 0; i < vertices.size(); ++i)
        vertices[i] = {{float(i), float(i * i), -float(i)}, {.3f, .4f}, {0, 1, 0}};
    const auto vb = f.buffer(vertices);
    const auto ib = f.buffer(std::vector<unsigned>{9, 9, 9, 1, 2, 3, 6, 7, 8});
    const auto ib16 = f.buffer(std::vector<std::uint16_t>{2, 3, 4});
    const auto a = f.draw(vb, ib, f.mat, 3, 3);
    const auto b = f.draw(vb, ib, f.second, 6, 3);
    const auto c = f.draw(vb, ib16, f.mat, 0, 3, -2, {1, 2, 3});
    Probe probe;
    f.scene.extract(f.world, f.renderer);
    check(probe.run(f) && probe.indexData_ == std::vector<unsigned>{0, 1, 2, 5, 6, 7, 8, 9, 10} &&
              probe.vertexData_.size() == 11 && probe.vertexData_[10].position.y == 6,
          "mixed-width stream offsets");
    probe.submit();
    probe.verify(f);
    check(!probe.newIndices && !probe.newVertices, "unchanged scene reuploaded");
    check(f.renderer.update_buffer({ib, 0, bytes(std::vector<unsigned>{27})}), "unused edit");
    probe.verify(f);
    check(!probe.newIndices && !probe.newVertices, "unused indices invalidated a scene");
    check(f.renderer.update_buffer({ib, 4 * 4, bytes(std::vector<unsigned>{3})}), "edit u32");
    probe.verify(f);
    check(probe.newIndices && !probe.newVertices, "missed retained u32 edit");
    check(f.renderer.update_buffer({ib16, 2, bytes(std::vector<std::uint16_t>{4})}), "edit u16");
    probe.verify(f);
    check(probe.newIndices && !probe.newVertices, "missed retained u16 edit");
    vertices[2].position.y = -256;
    check(f.renderer.update_buffer({vb, 0, bytes(vertices)}), "edit vertex");
    probe.verify(f);
    check(!probe.newIndices && probe.newVertices && probe.refit, "pose edit did not refit");
    f.world.ecs().get<TransformComponent>(c).local.position.x = 8;
    probe.verify(f);
    check(!probe.newIndices && probe.newVertices, "transform edit did not update");
    f.library[f.second.id].roughness = .3f;
    probe.verify(f);
    check(!probe.newIndices && !probe.newVertices, "surface edit changed geometry");
    f.library[f.second.id].alphaTest = false;
    probe.verify(f);
    check(probe.newIndices && !probe.newVertices, "opacity did not change geometry flags");
    f.library[f.second.id].visibleInRays = false;
    probe.verify(f);
    f.library[f.second.id].visibleInRays = true;
    f.world.ecs().get<TransformComponent>(b).local.position.x = 8;
    probe.verify(f);
    f.world.ecs().get<TransformComponent>(a).local.position.x = 8;
    probe.verify(f);
    auto &mesh = f.world.ecs().get<MeshRendererComponent>(c);
    mesh.vertexOffset = -3;
    f.scene.extract(f.world, f.renderer);
    bool rejected = false;
    try {
        probe.run(f);
    } catch (const std::runtime_error &) {
        rejected = true;
    }
    check(rejected, "cached negative index accepted");
    mesh.vertexOffset = -2;
    probe.verify(f);
    check(probe.newIndices && probe.newVertices && !probe.refit, "failed snapshot survived");
    Fixture other;
    vertices[2].position.x = 95;
    const auto otherVb = other.buffer(vertices);
    const auto otherIb = other.buffer(std::vector<unsigned>{1, 3, 2});
    check(vb.id == otherVb.id && ib.id == otherIb.id, "fixture must reuse handle IDs");
    other.draw(otherVb, otherIb, other.mat, 0, 3);
    probe.verify(other);
    probe.verify(f);

    // Identical draw layout, transform and handles across different owners.
    Fixture replacement;
    vertices[1].uv.x = .9f;
    const auto newVb = replacement.buffer(vertices);
    const auto newIb = replacement.buffer(std::vector<unsigned>{1, 2, 3});
    replacement.draw(newVb, newIb, replacement.mat, 0, 3);
    probe.verify(other);
    probe.verify(replacement);
    check(probe.newVertices && probe.newIndices, "renderer switch reused stale geometry");
    check(replacement.renderer.update_buffer({newVb, 2 * sizeof(PbrMeshVertex),
                                               bytes(std::vector<float>{.1f})}), "pose upload");
    check(probe.run(replacement), "prepare before failed submission");
    // Do not commit this pose. The next submission must upload everything.
    probe.verify(replacement);
    check(probe.newVertices && probe.newIndices && !probe.refit, "uncommitted refit reused");
    Fixture shortStream;
    shortStream.draw(shortStream.buffer(std::vector<PbrMeshVertex>(3)),
                     shortStream.buffer(std::vector<unsigned>{1, 2, 3}), shortStream.mat, 0, 3);
    shortStream.scene.extract(shortStream.world, shortStream.renderer);
    rejected = false;
    try {
        probe.run(shortStream);
    } catch (const std::runtime_error &) {
        rejected = true;
    }
    check(rejected, "cached upper index bound ignored");
}

void benchmark() {
    using namespace shinkou::animation;
    Fixture f;
    f.settings.probeHalfExtent = {10, 10, 10};
    constexpr unsigned count = 32768, parts = 20, triangles = 3000;
    std::vector<PbrMeshVertex> vertices(count);
    std::vector<Vec3> bind(count), deformed(count), normals(count);
    SkinWeights weights;
    weights.count = 2;
    weights.joints[1] = 1;
    weights.weights[0] = .4f;
    weights.weights[1] = .6f;
    Skeleton skeleton;
    skeleton.parents = {InvalidBone, 0};
    skeleton.bindPose.resize(2);
    skeleton.inverseBindMatrices.resize(2, Mat4::Identity());
    SkinBinding skin;
    check(skin.bind(skeleton, {{0}, {1}}, std::vector<SkinWeights>(count, weights)), "skin bind");
    for (unsigned i = 0; i < count; ++i) {
        bind[i] = {float(i % 251), float(i / 251), 1};
        vertices[i] = {bind[i], {}, {0, 1, 0}};
        normals[i] = Normalize(Vec3{float(i % 251) - 125, float(i / 251) - 65, 36});
    }
    std::vector<unsigned> indices(parts * triangles * 3);
    for (unsigned i = 0; i < indices.size(); ++i)
        indices[i] = i % count;
    std::array<BufferUpdate, 3> uploads{};
    for (unsigned actor = 0; actor < uploads.size(); ++actor) {
        const auto vb = f.buffer(vertices), ib = f.buffer(indices);
        uploads[actor] = {vb, 0, bytes(vertices)};
        for (unsigned j = 0; j < parts; ++j)
            f.draw(vb, ib, j % 2 ? f.mat : f.second, j * triangles * 3, triangles * 3,
                   0, {float(actor) * 2, 0, 0});
    }
    f.scene.extract(f.world, f.renderer);
    Probe probe;
    RenderScene raster;
    RasterExtraction extract{{}, 1920, 1080};
    extract.shadows.enabled = false;
    extract.rayScene = &f.scene;
    for (std::string_view mode : {"static", "cached", "skinned", "curved", "positions"}) {
        if (mode == "cached")
            raster.extract_raster(f.world, f.renderer, extract);
        const bool moving = mode != "static" && mode != "cached";
        std::array<double, 101> samples{};
        for (int frame = -8; frame < int(samples.size()); ++frame) {
            if (moving) {
                for (unsigned a = 0; a < uploads.size(); ++a) {
                    const float angle = float(frame) * .05f + float(a);
                    const float c = std::cos(angle), s = std::sin(angle);
                    SkinMatrix palette[2] = {{{{1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 1, 0}}},
                                             {{{c, -s, 0, 0}, {s, c, 0, 0}, {0, 0, 1, 0}}}};
                    check(skin.skin_positions({palette, 2}, {bind.data(), count},
                                              {deformed.data(), count}), "skin update");
                    const auto normal = Normalize(Vec3{-.6f * s, .4f + .6f * c, 0});
                    for (unsigned i = 0; i < count; ++i) {
                        vertices[i].position = deformed[i];
                        const auto n = normals[i];
                        if (mode == "curved")
                            vertices[i].normal = {c * n.x - s * n.y, s * n.x + c * n.y, n.z};
                        else
                            vertices[i].normal = mode == "positions" ? n : normal;
                    }
                    auto &upload = uploads[a];
                    std::memcpy(upload.data.data(), vertices.data(), upload.data.size());
                    check(f.renderer.update_buffer_and_swap(upload), "swap character vertices");
                }
            }
            using Clock = std::chrono::steady_clock;
            const auto start = Clock::now();
            check(probe.run(f), "expected geometry");
            const auto total = probe.submit();
            const auto elapsed = Clock::now() - start;
            check(total == 180000 && (frame < 0 || (!probe.newIndices && probe.newVertices == moving)),
                  "unexpected upload in benchmark");
            if (frame >= 0) {
                check(probe.reusedGeometry_ == (mode == "cached"), "unexpected ray packing cache decision");
                samples[frame] = std::chrono::duration<double, std::micro>(elapsed).count();
            }
        }
        std::sort(samples.begin(), samples.end());
        std::cout << mode << " actors=3 triangles=180000"
                  << " median_us=" << samples[50] << " p95_us=" << samples[95] << '\n';
    }
}
} // namespace

int main(int argc, char **argv) {
    try {
        if (argc == 2 && std::string_view(argv[1]) == "--benchmark")
            benchmark();
        else if (argc == 2 && std::string_view(argv[1]) == "--million")
            million_instances();
        else
            correctness();
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
