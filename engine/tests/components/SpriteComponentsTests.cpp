#include "shinkou/components/SpriteComponents.h"
#include "shinkou/components/AnimationComponents.h"
#include "shinkou/editor/EditorDocument.h"
#include "shinkou/render/Renderer.h"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <iostream>
#include <stdexcept>

namespace {
using namespace shinkou;
using namespace shinkou::components;

void check(bool value, const char *message) {
    if (!value)
        throw std::runtime_error(message);
}
bool close(float a, float b) {
    return std::abs(a - b) < 1e-5f;
}
constexpr render::ResourceHandle material{1, render::ResourceKind::Material};

void sprites() {
    World world;
    SpriteBatch batch;
    check(batch.extract(world, 64, 64) && batch.runs().empty(), "empty world");
    auto &camera = world.create_object("orthographic");
    auto *view = camera.add_component<Camera2DComponent>();
    view->height = 4;
    view->mask = 2;
    auto &parent = world.create_object("parent", ObjectStorage::Ecs);
    parent.transform_component()->set_position({2, 0, 0});
    auto &object = parent.create_child("sprite");
    auto *anim = object.add_component<SpriteAnimationComponent>();
    anim->frameCount = 4;
    anim->framesPerSecond = 4;
    auto &sprite = object.add_component<SpriteRendererComponent>()->sprite;
    sprite.style.material = material;
    sprite.style.columns = sprite.style.rows = 2;
    sprite.style.flipX = true;
    sprite.style.mask = 2;
    sprite.size = {2, 2};
    world.update(.25f);
    check(batch.extract(world, 80, 40) && batch.vertices().size() == 4, "animated sprite");
    auto v = batch.vertices()[0];
    check(close(v.position.x, .25f) && close(v.position.y, -.5f) &&
          close(v.uv.x, 1) && close(v.uv.y, .5f), "parent motion and flipped atlas");
    object.set_storage(ObjectStorage::Ecs);
    anim->set_enabled(false);
    object.transform_component()->set_euler_degrees({0, 0, 90});
    world.update(.25f);
    check(batch.extract(world, 80, 40) && batch.vertices().size() == 4, "switch storage");
    v = batch.vertices().front();
    check(close(v.position.x, .75f) && close(v.position.y, -.5f) && close(v.uv.x, .5f),
          "rotation and disabled animation fallback");
    view->mask = 1;
    check(batch.extract(world, 80, 40) && batch.runs().empty(), "camera mask");
    view->mask = ~0u;
    camera.transform_component()->set_position({20, 0, 0});
    world.update(0);
    check(batch.extract(world, 80, 40) && batch.runs().empty(), "camera culling");
    camera.transform_component()->set_scale({0, 1, 1});
    world.update(0);
    check(!batch.extract(world, 80, 40, view) && batch.vertices().empty(), "singular camera");
    view->set_enabled(false);
    sprite.size.x = std::numeric_limits<float>::infinity();
    check(batch.extract(world, 80, 40) && batch.runs().empty(), "invalid size");
    check(!batch.extract(world, 0, 40), "zero viewport");
}

void maps_and_particles() {
    World world;
    auto &object = world.create_object("grid");
    auto *map = object.add_component<TilemapComponent>();
    map->style.material = material;
    check(map->set_tiles(64, 32, std::vector<std::uint32_t>(2048)), "create grid");
    check(!map->set_tiles(2, 2, {1}) && map->width() == 64 &&
          !map->set_property("tiles", std::string{"2 2 5 0"}) && map->height() == 32,
          "atomic grid rejection");
    check(map->set_tile(1, 1, TilemapComponent::empty) && !map->set_tile(64, 0, 1), "bounds");
    world.update(0);
    SpriteBatch batch;
    check(batch.extract(world, 4, 4) && batch.indices().size() == 18, "cull grid and skip holes");
    object.transform_component()->set_scale({-1, 1, 1});
    world.update(0);
    check(batch.extract(world, 4, 4) && batch.indices().size() == 18, "mirrored grid");
    object.set_active(false);
    auto *p = world.create_object("particles", ObjectStorage::Ecs)
                  .add_component<ParticleEmitter2DComponent>();
    p->sprite.style.material = material;
    p->rate = 4;
    p->capacity = 3;
    world.update(.5f);
    check(p->particles().size() == 2 && close(p->particles()[0].age, .25f), "timed emission");
    const auto first = p->particles()[0].velocity;
    p->burst(1000);
    check(p->particles().size() == 3 && batch.extract(world, 16, 16) &&
          batch.runs().size() == 1 && batch.indices().size() == 18, "bounded particle batch");
    const auto topology = batch.indices();
    p->reset();
    p->burst(1);
    check(p->particles()[0].velocity.x == first.x, "seed replay");
    check(batch.extract(world, 16, 16) && batch.vertices().size() == 4 &&
          batch.indices().size() == 6, "shrink batch");
    p->burst(2);
    check(batch.extract(world, 16, 16) && batch.indices() == topology, "regrow quad indices");
    p->emitting = false;
    world.update(1);
    check(p->particles().empty(), "particle retirement");
}

using Emitter = ParticleEmitter2DComponent;

void emission_clock() {
    Emitter e;
    e.emission = Emitter::Emission::Combined;
    e.burstCount = 2;
    e.rate = 4;
    e.startDelay = .25f;
    e.duration = .5f;
    e.loop = true;
    e.lifetime = 4;
    e.simulate(1.25f);
    const auto full = e.particles();
    check(full.size() == 10 && close(full.front().age, 1) && full.back().age == 0,
          "combined boundaries including delay");
    e.restart();
    e.pause();
    e.simulate(8);
    check(e.particles().empty(), "paused delay");
    e.resume();
    for (int i = 0; i < 5; ++i) e.simulate(.25f);
    check(e.particles().size() == full.size(), "partitioned emission");
    for (std::size_t i = 0; i < full.size(); ++i) {
        const auto &p = e.particles()[i];
        check(close(p.age, full[i].age) && close(p.position.x, full[i].position.x) &&
              close(p.position.y, full[i].position.y) && p.velocity.x == full[i].velocity.x,
              "time partition changed seed or position");
    }
    e.pause();
    e.simulate(1);
    check(e.particles().front().age == 1, "paused live particles");
    e.stop();
    check(!e.finished(), "draining");
    e.simulate(4);
    check(e.finished(), "finished");
    e.loop = false;
    e.restart();
    e.simulate(1.25f);
    check(!e.emitting && e.particles().size() == 4 && close(e.particles().back().age, .5f),
          "finite duration including long frame tail");
    e.stop(true);
    check(e.finished(), "immediate stop");
    e.startDelay = e.duration = 0;
    e.emission = Emitter::Emission::Burst;
    e.restart();
    e.simulate(.125f);
    e.simulate(.125f);
    check(!e.emitting && e.particles().size() == 2 && close(e.particles()[1].age, .25f),
          "one shot");
    e.capacity = 3;
    e.emission = Emitter::Emission::Combined;
    e.duration = .125f;
    e.loop = true;
    e.rate = 1.e6f;
    e.burstCount = UINT32_MAX;
    e.restart();
    e.simulate(1.e12f);
    check(e.particles().size() == 3 && e.particles()[0].age == 0, "hitch bounded by capacity");
    e.capacity = 0;
    e.simulate(0);
    check(e.particles().empty(), "zero capacity");
    e.capacity = UINT32_MAX;
    e.burst(1);
    e.simulate(-1);
    e.simulate(std::numeric_limits<float>::infinity());
    e.simulate(std::numeric_limits<float>::quiet_NaN());
    check(e.particles().size() == 1 && e.particles()[0].age == 0, "invalid dt");
    e.gravity.x = std::numeric_limits<float>::infinity();
    e.simulate(.25f);
    check(e.particles().empty(), "invalid acceleration");
}

void spawn_shapes() {
    Emitter e;
    e.origin = {2, 3};
    e.spread = 0;
    e.velocity = {};
    e.radialSpeed = 2;
    e.radius = 3;
    e.shapeSize = {4, 8};
    for (auto shape : {Emitter::Shape::Point, Emitter::Shape::Line, Emitter::Shape::Box,
                       Emitter::Shape::Disk, Emitter::Shape::Ring}) {
        e.reset();
        e.shape = shape;
        e.burst(128);
        check(e.particles().size() == 128, "shape spawn count");
        for (const auto &p : e.particles()) {
            const auto d = p.position - e.origin;
            const auto r = math::Length(d);
            check(close(math::Length(p.velocity), 2), "radial speed");
            if (shape == Emitter::Shape::Ring) check(close(r, 3), "ring");
            if (shape == Emitter::Shape::Disk) check(r <= 3.00001f, "disk");
            if (shape == Emitter::Shape::Point) check(r == 0, "point");
            if (shape == Emitter::Shape::Box)
                check(std::abs(d.x) <= 2 && std::abs(d.y) <= 4, "box");
            if (shape == Emitter::Shape::Line)
                check(close(d.y, 2*d.x) && std::abs(d.x) <= 2, "line");
        }
    }
    e.coneDegrees = 45;
    e.speedVariation = .25f;
    e.sizeVariation = e.lifetimeVariation = .25f;
    e.randomStartFrame = true;
    e.frameCount = 4;
    e.rotationSpread = e.spinSpread = 30;
    e.reset();
    e.burst(32);
    const auto previous = e.particles();
    e.reset();
    e.burst(32);
    for (std::size_t i = 0; i < previous.size(); ++i) {
        const auto &p = e.particles()[i];
        check(p.lifetimeScale >= .75f && p.lifetimeScale <= 1.25f &&
              p.sizeScale >= .75f && p.sizeScale <= 1.25f &&
              math::Length(p.velocity) >= 1.49999f && math::Length(p.velocity) <= 2.50001f &&
              p.frameOffset < 4 && p.frameOffset == previous[i].frameOffset &&
              p.spin == previous[i].spin && p.rotation == previous[i].rotation &&
              p.velocity.x == previous[i].velocity.x, "repeatable variation");
    }
}

void forces_and_walls() {
    Emitter e;
    e.emitting = false;
    e.lifetime = 10;
    e.spread = 0;
    e.velocity = {3, 0};
    e.gravity = {0, -2};
    e.wind = {2, 0};
    e.drag = 2;
    const auto advance = [&]() {
        e.reset();
        e.burst(1);
        e.simulate(1);
        return e.particles().at(0);
    };
    auto p = advance();
    const float decay = std::exp(-2.f);
    check(close(p.position.x, 2 - decay) && close(p.velocity.x, 1 + 2*decay) &&
          close(p.velocity.y, decay - 1), "analytic drag and acceleration");
    e.reset();
    e.burst(1);
    for (int i = 0; i < 8; ++i) e.simulate(.125f);
    check(close(p.position.x, e.particles()[0].position.x), "drag partition");
    e.apply_impulse({1, 0});
    check(close(p.velocity.x + 1, e.particles()[0].velocity.x), "impulse");
    e.gravity = e.wind = e.velocity = {};
    e.drag = 0;
    e.origin = {1, 0};
    e.forceRadius = 2;
    e.radialForce = 2;
    e.tangentialForce = 4;
    p = advance();
    check(close(p.velocity.x, 1) && close(p.velocity.y, 2), "local force falloff");
    e.origin = {2, 0};
    check(advance().velocity.x == 0, "outside field");
    e.origin = {};
    e.radialForce = e.tangentialForce = 0;
    e.velocity = {5.25f, 0};
    e.collision = Emitter::Collision::Bounce;
    e.restitution = 1;
    p = advance();
    check(close(p.position.x, .75f) && close(p.velocity.x, -5.25f), "multiple bounces");
    e.restitution = e.friction = .5f;
    e.velocity = {2, .5f};
    p = advance();
    check(close(p.position.x, .5f) && close(p.velocity.x, -1) && close(p.velocity.y, .25f),
          "lossy bounce and friction");
    e.velocity = {7, 0};
    p = advance();
    check(close(p.position.x, -.5f) && close(p.velocity.x, 1.75f), "second lossy bounce");
    e.collisionRadius = .25f;
    e.collision = Emitter::Collision::Clamp;
    p = advance();
    check(close(p.position.x, .75f) && p.velocity.x == 0, "clamp with radius");
    e.collision = Emitter::Collision::Kill;
    e.reset();
    for (float x : {.25f, 1.f, -.5f}) {
        e.velocity.x = x;
        e.burst(1);
    }
    e.simulate(1);
    check(e.particles().size() == 2 && e.particles()[0].position.x == .25f &&
          e.particles()[1].position.x == -.5f, "kill preserves order");
    e.boundsMin = e.boundsMax;
    e.velocity = {10, 0};
    check(advance().position.x == 10, "invalid bounds ignored");
}

void particle_appearance() {
    World world;
    register_sprite_components(world);
    auto &obj = world.create_object("fire");
    auto &e = *obj.add_component<Emitter>();
    e.sprite.style.material = material;
    e.materialAsset = "effects/fire";
    e.sprite.style.columns = 4;
    e.sprite.frame = 1;
    e.sprite.style.tint = {.5f, 1, 1};
    e.sprite.style.opacity = .5f;
    e.sprite.size = {2, 1};
    e.sprite.pivot = {};
    e.velocity = {};
    e.spread = 0;
    e.emitting = false;
    e.lifetime = 2;
    e.frameCount = 3;
    e.spinDegrees = 90;
    check(e.set_scale_curve({{0, 1}, {.5f, 2}, {1, 1}}) &&
          e.set_opacity_curve({{0, 1}, {1, 0}}) &&
          e.set_color_curve({{0, 1, 0, 1}, {1, 1, 1, 0}}), "valid curves");
    check(!e.set_property("scaleCurve", PropertyArray{{math::Vec2{0, 1}, 2.}}) &&
          !e.set_scale_curve({{0, 1}, {0, 2}}) && e.scale_curve().size() == 3 &&
          !e.set_color_curve({{.5f, 0, 1, -1}}) &&
          !e.set_opacity_curve({{0, std::numeric_limits<float>::quiet_NaN()}}) &&
          !e.set_property("liveCount", std::uint64_t(1)), "atomic invalid keys");
    e.burst(1);
    world.update(1);
    SpriteBatch batch;
    check(batch.extract(world, 8, 8) && batch.vertices().size() == 4, "particle extraction");
    const auto &v = batch.vertices();
    check(close(v[0].position.x, 0) && close(v[0].position.y, 0) &&
          close(v[1].position.x, 0) && close(v[1].position.y, 1) &&
          close(v[3].position.x, -.5f) && close(v[0].uv.x, .5f) &&
          close(v[0].color.x, .5f) && close(v[0].color.y, .5f) &&
          close(v[0].color.z, .5f) && close(v[0].color.w, .25f),
          "pivot rotation and curve tint");
    auto p = e.particles().front();
    e.framesPerSecond = 4;
    e.frameMode = Emitter::Frames::PingPong;
    int i = 0;
    for (unsigned frame : {1, 2, 3, 2, 1}) {
        p.age = .25f * i++;
        check(e.appearance(p, 0).frame == frame, "ping pong frame");
    }
    e.frameMode = Emitter::Frames::Once;
    check(e.appearance(p, 0).frame == 3, "once frame");
    e.frameMode = Emitter::Frames::Loop;
    check(e.appearance(p, 0).frame == 2, "loop frame");
    e.frameCount = 0;
    e.alignToVelocity = true;
    p.velocity = {0, 1};
    check(e.appearance(p, 3).frame == 3 && close(e.appearance(p, 3).rotation, math::Pi),
          "inherited frame and velocity orientation");
    e.frameCount = UINT32_MAX;
    e.framesPerSecond = std::numeric_limits<float>::max();
    check(e.appearance(p, 0).frame < 4, "atlas clamp and extreme frame step");
    e.frameCount = 3;
    e.framesPerSecond = 4;
    e.shape = Emitter::Shape::Disk;
    e.emission = Emitter::Emission::Combined;
    e.collision = Emitter::Collision::Bounce;
    std::string json, error;
    editor::EditorDocument saved, decoded;
    ObjectId selection{};
    if (!editor::EditorDocument::capture(world, obj.id(), saved, error) ||
        !saved.to_json(json, error) || !editor::EditorDocument::from_json(json, decoded, error) ||
        !decoded.restore(world, selection, error))
        throw std::runtime_error("particle document " + error);
    auto *copy = world.find_object(selection);
    auto *loaded = copy ? copy->get_component<Emitter>() : nullptr;
    check(loaded && loaded->particles().empty() && loaded->materialAsset == "effects/fire" &&
          !loaded->sprite.style.material && loaded->frameMode == Emitter::Frames::Loop &&
          loaded->shape == Emitter::Shape::Disk && loaded->emission == Emitter::Emission::Combined &&
          loaded->collision == Emitter::Collision::Bounce &&
          loaded->scale_curve().size() == 3 && loaded->scale_curve()[1].y == 2 &&
          loaded->color_curve().size() == 2 && loaded->color_curve()[0].w == 1 &&
          loaded->opacity_curve().size() == 2 &&
          json.find("liveCount") == std::string::npos, "particle scene round trip");
    for (auto &component : decoded.objects.front().components) {
        if (component.type != "ParticleEmitter2D") continue;
        auto &fields = component.properties;
        fields.erase(std::remove_if(fields.begin(), fields.end(), [](const auto &field) {
            return field.name != "lifetime" && field.name != "materialAsset" &&
                   field.name != "spread" && field.name != "emitting";
        }), fields.end());
    }
    if (!decoded.restore(world, selection, error)) throw std::runtime_error(error);
    auto *legacy = world.find_object(selection)->get_component<Emitter>();
    check(legacy && legacy->lifetime == 2 && legacy->spread == 0 && !legacy->emitting &&
          legacy->materialAsset == "effects/fire" && !legacy->frameCount &&
          legacy->emission == Emitter::Emission::Continuous && legacy->shape == Emitter::Shape::Point &&
          legacy->collision == Emitter::Collision::None && legacy->scale_curve().empty(),
          "legacy particle defaults");
}

void benchmark_particles() {
    using Clock = std::chrono::steady_clock;
    World world;
    auto &e = *world.create_object().add_component<Emitter>();
    e.sprite.style.material = material;
    e.emitting = false;
    e.lifetime = 30;
    e.capacity = 100000;
    SpriteBatch batch;
    for (bool effects : {false, true}) {
        e.reset();
        if (effects) {
            e.shape = Emitter::Shape::Disk;
            e.spinSpread = 120;
            e.drag = .2f;
            e.tangentialForce = 1;
            e.collision = Emitter::Collision::Bounce;
            e.set_scale_curve({{0, 1}, {.5f, 2}, {1, 0}});
        }
        e.burst(e.capacity);
        std::vector<double> simulate, extract;
        for (int i = -10; i < 101; ++i) {
            const auto start = Clock::now();
            e.simulate(1.f / 60);
            const auto mid = Clock::now();
            check(batch.extract(world, 1280, 720), "particle benchmark extract");
            const auto end = Clock::now();
            check(batch.indices().size() == e.capacity * 6, "particle benchmark count");
            if (i >= 0) {
                simulate.push_back(std::chrono::duration<double, std::milli>(mid - start).count());
                extract.push_back(std::chrono::duration<double, std::milli>(end - mid).count());
            }
        }
        std::sort(simulate.begin(), simulate.end());
        std::sort(extract.begin(), extract.end());
        std::cout << (effects ? "effects" : "default") << " live=" << e.capacity
                  << " simulate_ms median=" << simulate[50] << " p95=" << simulate[95]
                  << " extract_ms median=" << extract[50] << " p95=" << extract[95] << '\n';
    }
}

void submit(render::BackendApi api) {
    render::Renderer renderer(api);
    if (!renderer.initialize())
        throw std::runtime_error("initialize renderer " + renderer.last_error());
    const auto vs = SpriteBatch::vertex_shader(), ps = SpriteBatch::fragment_shader();
    const auto pipeline = renderer.create_pipeline(
        SpriteBatch::pipeline(renderer.create_shader(vs), renderer.create_shader(ps)));
    check(bool(pipeline), "sprite pipeline");
    render::TextureDesc texture;
    texture.initialData = {255, 255, 255, 255};
    const auto image = renderer.create_texture(texture);
    const auto sampler = renderer.create_sampler({});
    const auto a = renderer.create_material(SpriteBatch::atlas(pipeline, image, sampler));
    const auto b = renderer.create_material(SpriteBatch::atlas(pipeline, image, sampler));
    check(a && b, "materials");
    render::TextureDesc desc;
    desc.width = desc.height = 32;
    desc.renderTarget = true;
    const auto target = renderer.create_texture(desc);
    World world;
    const auto add = [&](int order, render::ResourceHandle m) -> Sprite & {
        auto &sprite = world.create_object().add_component<SpriteRendererComponent>()->sprite;
        sprite.style.material = m;
        sprite.style.order = order;
        sprite.size = {16, 16};
        return sprite;
    };
    add(2, a).style.tint = {0, 1, 0};
    add(1, b);
    add(0, a);
    const auto entity = world.ecs().create();
    world.ecs().emplace<ecs::LocalToWorld>(entity);
    auto &native = world.ecs().emplace<Sprite>(entity);
    native.style.material = a;
    native.style.order = -1;
    world.update(0);
    renderer.begin_graph();
    SpriteBatch batch;
    check(batch.extract(world, 32, 32) && batch.runs().size() == 3 &&
          batch.runs()[0].indexCount == 12 && batch.runs()[2].firstIndex == 18,
          "adjacent runs across native and authored sprites");
    check(batch.submit(renderer, target, true), "graph submission");
    world.clear_objects();
    check(batch.extract(world, 32, 32) && batch.runs().empty(), "batch reuse");
    std::string error;
    if (!renderer.execute_graph(renderer.graph(), &error))
        throw std::runtime_error("sprite graph " + error);
    check(renderer.stats().meshCalls == 3, "immutable recorded draws");
    if (api != render::BackendApi::Null) {
        render::TextureReadback pixels;
        check(renderer.read_texture({target}, pixels), "read sprite pixel");
        const auto center = 16 * pixels.rowPitch + 16 * 4;
        check(pixels.data.at(center) < 5 && pixels.data.at(center + 1) > 250 &&
              pixels.data.at(center + 2) < 5, "final sprite pixel");
    }
    renderer.begin_graph();
    auto *particle = world.create_object().add_component<Emitter>();
    particle->sprite.style.material = a;
    particle->sprite.size = {8, 16};
    particle->emitting = false;
    particle->velocity = {};
    particle->spread = 0;
    particle->endOpacity = particle->endScale = 1;
    particle->spinDegrees = 180;
    check(particle->set_color_curve({{0, 0, 0, 0}, {.5f, 1, 0, 0}}), "particle color");
    particle->burst(1);
    world.update(.5f);
    check(batch.extract(world, 32, 32) && batch.submit(renderer, target, true) &&
          renderer.execute_graph(renderer.graph(), &error), "particle graph");
    if (api != render::BackendApi::Null) {
        render::TextureReadback pixels;
        check(renderer.read_texture({target}, pixels), "read particle pixel");
        const auto rotated = 16 * pixels.rowPitch + 22 * 4;
        check(pixels.data.at(rotated) > 250 && pixels.data.at(rotated + 1) < 5 &&
              pixels.data.at(rotated + 2) < 5, "rotated particle pixel");
    }
    world.clear_objects();
    renderer.begin_graph();
    renderer.destroy_resource(a);
    add(1, a);
    world.update(0);
    check(batch.extract(world, 32, 32) && !batch.submit(renderer, target), "released material");
}
} // namespace

int main(int argc, char **argv) {
    try {
        sprites();
        maps_and_particles();
        emission_clock();
        spawn_shapes();
        forces_and_walls();
        particle_appearance();
        if (argc > 1 && std::string_view(argv[1]) == "--benchmark") benchmark_particles();
        submit(argc > 1 && std::string_view(argv[1]) == "dx11" ? render::BackendApi::DirectX11
                                                              : render::BackendApi::Null);
        std::cout << "Sprite component tests passed\n";
        return 0;
    } catch (const std::exception &e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
