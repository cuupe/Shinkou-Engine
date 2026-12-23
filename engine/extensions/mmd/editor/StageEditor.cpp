#include "StageEditor.h"
#include "StageScene.h"
#include "shinkou/components/GameUi.h"
#include "shinkou/editor/EditorLayer.h"
#include "shinkou/editor/EditorWorldViewport.h"
#include <sstream>

namespace shinkou::mmd {
namespace {
using namespace editor;
using namespace render;
constexpr auto saved = PropertyFlags::Serialized;
const auto hidden = saved | PropertyFlags::Hidden;
class Show final : public Component {
  public:
    bool solo{}, physics{}, muted{true};
    float start{}, duration{};
    std::string_view type_name() const noexcept override {
        return "Stage.Playback";
    }
    void define_properties(PropertyBuilder &p) override {
        p.add("solo", &solo, hidden);
        p.add("start", &start, saved, 0, duration, .01, "Start time");
        p.add("physics", &physics, saved, 0, 0, 0, "Character physics");
        p.add("muted", &muted, saved, 0, 0, 0, "Mute");
    }
};
class Lighting final : public Component {
  public:
    float key{1}, neon{1}, bloom{.62f}, density{.016f};
    bool fog{true};
    std::string_view type_name() const noexcept override {
        return "Stage.Lighting";
    }
    void define_properties(PropertyBuilder &p) override {
        p.add("key", &key, saved, 0, 2, .01, "Key light");
        p.add("neon", &neon, saved, 0, 2, .01, "Neon");
        p.add("bloom", &bloom, saved, 0, 1.8f, .01, "Bloom");
        p.add("fog", &fog, saved, 0, 0, 0, "Fog");
        p.add("density", &density, saved, 0, .06, .001, "Fog density");
    }
};
class Director final : public Component {
  public:
    bool wide{};
    float zoom{1}, yaw{};
    std::string_view type_name() const noexcept override {
        return "Stage.Camera";
    }
    void define_properties(PropertyBuilder &p) override {
        p.add("wide", &wide, saved, 0, 0, 0, "Wide shot");
        p.add("zoom", &zoom, saved, .5, 2, .01, "Distance");
        p.add("yaw", &yaw, saved, -1.57f, 1.57f, .01, "Orbit");
    }
};
class PerformerBinding final : public Component {
  public:
    std::int32_t slot{};
    float offset{};
    std::string_view type_name() const noexcept override {
        return "Stage.Performer";
    }
    void define_properties(PropertyBuilder &p) override {
        p.add("slot", &slot, hidden, 0, 2);
        p.add("offset", &offset, saved, -30, 30, .01, "Motion offset");
    }
};
void register_types(World &w) {
    w.register_component_type<Show>("Stage.Playback");
    w.register_component_type<Lighting>("Stage.Lighting");
    w.register_component_type<Director>("Stage.Camera");
    w.register_component_type<PerformerBinding>("Stage.Performer");
}
math::Vec3 anchor(bool solo, int i) {
    return solo ? math::Vec3{0, 8, 0}
                : math::Vec3{(i - 1) * 5.35f, i == 1 ? 8.f : 6.f, i == 1 ? 2.35f : 0.f};
}
math::Transform world_pose(const GameObject &object) {
    auto pose = object.get_component<components::TransformComponent>()->local;
    for (auto *p = object.parent(); p; p = p->parent())
        pose = math::Combine(p->get_component<components::TransformComponent>()->local, pose);
    return pose;
}
bool add_example(EditorLayer &editor, bool solo) {
    World w;
    register_types(w);
    auto &root = w.create_object(solo ? "Solo" : "Everybody");
    auto *show = root.add_component<Show>();
    show->solo = solo;
    show->start = solo ? 43.95f : 64.4f;
    root.add_component<Lighting>();
    const char *names[] = {"Left", "Center", "Right"};
    for (int j = 0; j < (solo ? 1 : 3); ++j) {
        auto &actor = root.create_child(solo ? "Performer" : names[j]);
        actor.get_component<components::TransformComponent>()->set_position(anchor(solo, j));
        actor.add_component<PerformerBinding>()->slot = j;
    }
    auto &camera = root.create_child("VMD Camera");
    camera.add_component<Director>()->wide = !solo;
    root.create_child("Game UI").add_component<components::ImGuiDebugComponent>();
    EditorDocument doc;
    std::string error;
    return EditorDocument::capture(w, root.id(), doc, error) &&
           editor.register_example(
               solo ? "solo" : "everybody", solo ? "Solo  /  独舞" : "Everybody  /  三人舞",
               solo ? "assets/Examples/Solo.scene" : "assets/Examples/Everybody.scene", doc);
}
class StagePreview final : public EditorScenePreview {
    std::filesystem::path assets, soloMotion;
    std::unique_ptr<stage::Scene> scene;
    std::unique_ptr<stage::Transport> transport;
    std::unique_ptr<ControlPanel> panel;
    ScenePlayback clock;
    World *world{};
    ObjectId root{}, director{}, actors[3]{};
    std::uint64_t revision{}, worldId{};
    bool running{}, paused{}, recorded{}, dirty{true}, suspended{}, failed{};
    unsigned width{}, height{};
    Controls effects{}, authored{};
    bool lastPhysics{}, lastMuted{};
    float lastStart{-1}, delta{};
    std::string message;
    void unload() {
        panel.reset();
        transport.reset();
        scene.reset();
        clock = {};
        message.clear();
        failed = recorded = false;
        effects = {};
        authored = {};
        lastStart = -1;
        dirty = true;
    }
    void index(World &w) {
        if (worldId == w.instance_id() && revision == w.composition_revision())
            return;
        revision = w.composition_revision();
        const auto previous = root;
        root = director = 0;
        std::fill_n(actors, 3, 0);
        w.each_game_object([&](const GameObject &o) {
            if (o.destroy_requested())
                return;
            if (!root && o.has_component<Show>())
                root = o.id();
            if (!director && o.has_component<Director>())
                director = o.id();
            if (auto *p = o.get_component<PerformerBinding>();
                p && p->slot >= 0 && p->slot < 3 && !actors[p->slot])
                actors[p->slot] = o.id();
        });
        // Scene documents may reuse the same object IDs.
        const bool changed =
            previous != root || worldId != w.instance_id() ||
            (scene && root && scene->solo != w.find_object(root)->get_component<Show>()->solo);
        if (changed || failed) {
            unload();
            suspended = true;
        }
        world = &w;
        worldId = w.instance_id();
    }
    void create(Renderer &r, unsigned w, unsigned h, const Show &show) {
        stage::StageSettings s;
        if (!assets.empty())
            s.assets = assets;
        if (show.solo)
            s.motion = soloMotion;
        s.solo = show.solo;
        s.start = show.start;
        s.muted = show.muted;
        s.requestRt = s.rays = false;
        s.physics = show.physics;
        s.cloth = show.physics;
        s.msaa = 1;
        s.resolve_paths();
        std::ostringstream report;
        auto next = std::make_unique<stage::Scene>(r);
        next->create(s, w, h, report);
        auto player = std::make_unique<stage::Transport>();
        player->open(s, next->duration, report);
        player->pause(!clock.playing);
        clock.duration = float(player->duration);
        clock.time = float(player->time);
        clock.title = s.solo ? "Solo" : "Everybody";
        clock.tracks.push_back({"camera.vmd", {}});
        for (size_t i = 0; i < next->camera.key_count(); ++i)
            clock.tracks.front().times.push_back(next->camera.key_time(i));
        const char *names[] = {"left.vmd", "middle.vmd", "right.vmd"};
        for (size_t i = 0; i < next->cast.size(); ++i)
            clock.tracks.push_back(
                {s.solo ? "motion.vmd" : names[i], {0, next->cast[i].motion.duration()}});
        width = w;
        height = h;
        lastPhysics = show.physics;
        lastMuted = show.muted;
        lastStart = show.start;
        scene = std::move(next);
        transport = std::move(player);
    }
    void sync() {
        auto *o = world->find_object(root);
        auto &show = *o->get_component<Show>();
        show.duration = clock.duration;
        if (lastStart != show.start) {
            lastStart = show.start;
            seek(show.start);
        }
        if (lastPhysics != show.physics) {
            set_physics(show.physics);
            lastPhysics = show.physics;
        }
        if (lastMuted != show.muted) {
            if (transport->muted != show.muted)
                transport->mute();
            lastMuted = show.muted;
        }
        auto *light = o->get_component<Lighting>();
        auto *rig = world->find_object(director);
        auto *cam = rig && rig->active_in_hierarchy() ? rig->get_component<Director>() : nullptr;
        const bool lights = light && light->enabled(), hasCam = cam && cam->enabled();
        // Runtime HUD values are temporary. Only an actual inspector edit replaces them.
        auto apply = [&](auto field, auto value) {
            if (authored.*field != value) {
                authored.*field = value;
                effects.*field = value;
            }
        };
        apply(&Controls::keyLight, lights ? light->key : 0.f);
        apply(&Controls::neon, lights ? light->neon : 0.f);
        apply(&Controls::bloom, lights ? light->bloom : 0.f);
        apply(&Controls::fogDensity, lights ? light->density : 0.f);
        apply(&Controls::fog, lights && light->fog);
        apply(&Controls::wide, hasCam && cam->wide);
        apply(&Controls::zoom, hasCam ? cam->zoom : 1.f);
        apply(&Controls::yaw, hasCam ? cam->yaw : 0.f);
        scene->stage.set_pose(scene->world, world_pose(*o), true);
        for (size_t j = 0; j < scene->cast.size(); ++j) {
            auto *actor = world->find_object(actors[j]);
            auto *binding = actor ? actor->get_component<PerformerBinding>() : nullptr;
            auto &person = scene->cast[j];
            if (!actor || !binding || !binding->enabled() || !actor->active_in_hierarchy()) {
                person.mesh.set_pose({}, false);
                continue;
            }
            const auto pivot = anchor(show.solo, int(j));
            auto pose = world_pose(*actor);
            pose.position = pose.position - math::Rotate(pose.rotation, {pivot.x * pose.scale.x,
                                                                         pivot.y * pose.scale.y,
                                                                         pivot.z * pose.scale.z});
            person.mesh.set_pose(pose, true);
            if (person.timeOffset != binding->offset) {
                person.timeOffset = binding->offset;
                dirty = true;
            }
        }
    }
    void set_physics(bool on) {
        for (auto &p : scene->cast)
            p.motion.set_cloth_enabled(on);
        scene->set_physics(on);
        dirty = true;
    }

  public:
    StagePreview(std::filesystem::path a, std::filesystem::path motion)
        : assets(std::move(a)), soloMotion(std::move(motion)) {
    }
    bool active() const override {
        return root && !suspended;
    }
    std::string_view error() const override {
        return message;
    }
    const ScenePlayback &playback() const override {
        return clock;
    }
    std::shared_ptr<animation::RigTake> rig(std::size_t slot) override {
        if (!scene || slot >= scene->cast.size())
            return {};
        auto &actor = scene->cast[slot];
        auto take = actor.motion.inspect_rig();
        if (take) {
            take->offset = actor.timeOffset;
            take->name = clock.tracks[slot + 1].name;
        }
        return take;
    }
    animation::AvatarTransfer::PoseSampler capture_motion(std::size_t slot) override {
        if (!scene || slot >= scene->cast.size())
            return {};
        return scene->cast[slot].motion.capture_sampler();
    }
    void play(bool value) override {
        clock.playing = value;
        if (transport)
            transport->pause(!value);
    }
    void seek(float seconds) override {
        if (!transport)
            return;
        transport->seek(seconds);
        clock.time = float(transport->time);
        dirty = true;
        scene->pipeline.invalidate_history();
    }
    void update(World &w, EditorViewportController &controller, float dt, bool playing,
                bool pause) override {
        const auto old = root;
        index(w);
        auto *obj = w.find_object(root);
        if (!obj || !obj->active_in_hierarchy() || !obj->get_component<Show>()->enabled()) {
            if (scene)
                unload();
            suspended = true;
            return;
        }
        if (old != root || suspended) {
            math::Transform pose;
            pose.position = {0, 9, obj->get_component<Show>()->solo ? -41.f : -23.f};
            controller.restore(pose, -pose.position.z, 16, false);
            running = false;
            paused = false;
        }
        suspended = false;
        if (running != playing || paused != pause) {
            running = playing;
            paused = pause;
            play(playing && !pause);
            if (!playing && scene)
                seek(lastStart);
        }
        delta = std::clamp(dt, .001f, .1f);
        if (transport && clock.playing) {
            transport->tick(delta);
            clock.time = float(transport->time);
            dirty = true;
        }
    }
    bool record(Renderer &r, ResourceHandle target, unsigned w, unsigned h, RenderView &camera,
                bool game) override {
        if (failed || recorded)
            return false;
        try {
            if (!scene)
                create(r, w, h, *world->find_object(root)->get_component<Show>());
            if (w != width || h != height) {
                r.wait_idle();
                if (!scene->pipeline.resize(r, w, h))
                    throw std::runtime_error(scene->pipeline.last_error());
                width = w;
                height = h;
            }
            sync();
            if (game) {
                auto *rig = world->find_object(director);
                if (rig && rig->active_in_hierarchy() &&
                    rig->get_component<Director>()->enabled()) {
                    const auto v =
                        stage::compose(scene->camera.sample(clock.time), float(w) / h, effects.wide,
                                       effects.zoom, effects.yaw, scene->solo);
                    camera = make_render_view(
                        v.projection, math::Combine(world_pose(*rig), v.transform), float(w) / h);
                }
            }
            if (effects.fog)
                camera.fog = {effects.fogDensity, clock.time};
            scene->record(clock.time, delta, camera, target, effects, dirty);
            recorded = true;
            dirty = false;
            return true;
        } catch (const std::exception &ex) {
            message = ex.what();
            failed = true;
            play(false);
            return false;
        }
    }
    void complete(bool ok) override {
        if (recorded && scene)
            scene->pipeline.complete_frame(ok);
        recorded = false;
    }
    ObjectId pick(const ViewportRay &ray) const override {
        float best = ray.maxDistance;
        ObjectId found{};
        if (!scene)
            return 0;
        for (size_t j = 0; j < scene->cast.size(); ++j) {
            auto *a = world->find_object(actors[j]);
            if (!a || !a->active_in_hierarchy() || !a->get_component<PerformerBinding>()->enabled())
                continue;
            auto pose = world_pose(*a);
            const auto p = anchor(scene->solo, int(j));
            auto point = [&](math::Vec3 v) {
                v = v - p;
                return pose.position +
                       math::Rotate(pose.rotation,
                                    {v.x * pose.scale.x, v.y * pose.scale.y, v.z * pose.scale.z});
            };
            const auto &person = scene->cast[j];
            const auto &idx = person.model.indices;
            for (std::size_t k = 0; k + 2 < idx.size(); k += 3) {
                auto hit = intersect_viewport_triangle(ray, point(person.vertices[idx[k]].position),
                                                       point(person.vertices[idx[k + 1]].position),
                                                       point(person.vertices[idx[k + 2]].position));
                if (hit && *hit < best) {
                    best = *hit;
                    found = actors[j];
                }
            }
        }
        return found;
    }
    void game_ui(Renderer &r, void *window, ui::Rect rect, bool visible, bool collapsed) override {
#ifdef SHINKOU_MMD_IMGUI
        if (!visible || !scene || !window || !r.capabilities().supportsImGui || rect.width < 180 ||
            rect.height < 90) {
            panel.reset();
            return;
        }
        if (!panel) {
            panel = std::make_unique<ControlPanel>();
            effects.minimized = collapsed;
            try {
                panel->open(r, window);
            } catch (const std::exception &ex) {
                message = ex.what();
                panel.reset();
                return;
            }
        }
        PanelFrame frame;
        frame.embedded = true;
        frame.originX = rect.x;
        frame.originY = rect.y;
        frame.width = unsigned(rect.width);
        frame.height = unsigned(rect.height);
        frame.sourceWidth = width;
        frame.sourceHeight = height;
        frame.samples = 1;
        frame.fps = int(1 / delta + .5f);
        frame.solo = scene->solo;
        frame.paused = !clock.playing;
        frame.time = clock.time;
        frame.duration = clock.duration;
        frame.physics = scene->physics;
        frame.hasAudio = bool(transport->voice);
        frame.muted = transport->muted;
        try {
            panel->draw(effects, frame);
            if (frame.togglePause)
                play(!clock.playing);
            if (frame.toggleMute)
                transport->mute();
            if (frame.seek)
                seek(float(frame.time));
            if (frame.togglePhysics)
                set_physics(!scene->physics);
        } catch (const std::exception &ex) {
            message = ex.what();
            panel.reset();
        }
#endif
    }
};
} // namespace
bool install_stage_editor(World &world, EditorLayer &editor, std::filesystem::path assets,
                          std::filesystem::path soloMotion) {
    register_types(world);
    editor.set_scene_preview(
        std::make_unique<StagePreview>(std::move(assets), std::move(soloMotion)));
    return add_example(editor, false) && add_example(editor, true);
}
} // namespace shinkou::mmd
