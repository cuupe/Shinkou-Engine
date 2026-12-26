#include "Locomotion.h"
#include "OrbitCamera.h"
#include "SampleAssets.h"
#include "shinkou/jobs/JobSystem.h"
#include "shinkou/mmd/Motion.h"
#include "shinkou/mmd/Pmx.h"
#include "shinkou/render/PbrRenderPipeline.h"
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <iostream>
#include <stdexcept>
#include <string>
using namespace shinkou;
using namespace shinkou::locomotion;
namespace {
void check(bool ok, const char *what) {
    if (!ok)
        throw std::runtime_error(what);
}
bool near(math::Vec3 a, math::Vec3 b) {
    return math::Length(a - b) <= 1.e-4f * (1.f + math::Length(b));
}
void frames(Character &actor, Keys input, int count) {
    for (int i = 0; i < count; ++i)
        actor.tick(input, 1.f / 60);
}
Motions synthetic() {
    Motions motions;
    auto s = std::make_shared<animation::Skeleton>();
    s->parents = {animation::InvalidBone};
    s->inverseBindMatrices.push_back(math::Mat4::Identity());
    motions.rig = s;
    motions.root = 0;
    std::array<float, Actions.size()> dz{};
    dz[unsigned(Action::WalkStart)] = dz[unsigned(Action::Walk)] = -4;
    dz[unsigned(Action::RunStart)] = dz[unsigned(Action::Run)] = -7;
    dz[unsigned(Action::EvadeFront)] = -12;
    dz[unsigned(Action::EvadeBack)] = 9;
    for (size_t i = 0; i < motions.clips.size(); ++i) {
        auto &clip = motions.clips[i];
        clip.resize_tracks(1);
        clip.set_duration(1);
        if (turning(Action(i))) {
            const auto turn = math::FromAxisAngle({0, 1, 0}, -math::Pi);
            clip.track(0).rotations = {{0, {}}, {.33f, turn}, {1, turn}};
        }
        clip.track(0).positions = {{0, {}}, {1, {0, 0, dz[i]}}};
    }
    return motions;
}
void controls() {
    auto set = synthetic();
    Character straight(set);
    Keys up;
    up.w = true;
    frames(straight, up, 30);
    const auto forward = straight.transform().position;
    check(forward.z > .9f && std::abs(forward.x) < 1.e-4f, "W from rest follows camera");

    Character actor(set);
    Keys keys;
    keys.s = true;
    frames(actor, keys, 60);
    check(actor.action() == Action::Walk && actor.transform().position.z < -2.4f, "walk");
    auto last = actor.transform().position;
    frames(actor, keys, 60);
    check(near(actor.transform().position - last, {0, 0, -2.8f}), "loop displacement");
    check(near(actor.player().pose().local[0].position, {}), "double root motion");
    keys.run = true;
    frames(actor, keys, 12);
    auto start = actor.transform().position;
    frames(actor, keys, 60);
    check(actor.action() == Action::Run && near(actor.transform().position - start, {0, 0, -7}),
          "run");
    keys.s = false;
    keys.d = keys.w = true;
    frames(actor, keys, 16);
    start = actor.transform().position;
    frames(actor, keys, 60);
    check(near(actor.transform().position - start, math::Normalize(math::Vec3{1, 0, 1}) * 7),
          "diagonal speed");
    keys.evade = true;
    frames(actor, keys, 3);
    check(actor.action() == Action::EvadeFront, "directional evade");
    keys.a = true;
    keys.w = keys.d = false;
    frames(actor, keys, 10);
    auto pos = actor.transform().position;
    check(pos.x > start.x && pos.z > start.z, "evade heading lock");
    keys.pause = true;
    auto time = actor.player().time();
    frames(actor, keys, 60);
    check(actor.paused() && actor.player().time() == time && near(pos, actor.transform().position),
          "pause edge");
    keys.pause = false;
    frames(actor, keys, 1);
    keys.pause = true;
    frames(actor, keys, 100);
    check(!actor.paused() && actor.action() == Action::Run, "held evade cannot repeat");
    frames(actor, {}, 2);
    check(actor.action() == Action::RunEnd, "stop clip");
    frames(actor, {}, 65);
    check(actor.action() == Action::Idle, "stop");
    Character back(set);
    keys = {};
    keys.evade = true;
    frames(back, keys, 20);
    check(back.action() == Action::EvadeBack && back.transform().position.z > 2, "back step");
    frames(back, keys, 62);
    check(back.action() == Action::Idle && back.transform().position.z < 9.01f, "back recovery");
    keys.pause = true;
    frames(back, keys, 1);
    keys.quit = true;
    frames(back, keys, 1);
    check(back.paused() && back.quit(), "exit paused");
}

math::Vec3 facing(const Character &c) {
    return math::Rotate(c.transform().rotation, {0, 0, -1});
}
void movement(const Motions &set) {
    Keys keys;
    keys.w = true;
    for (int hz : {24, 60, 144, 240}) {
        Character tap(set);
        tap.tick(keys, 1.f / hz);
        for (int i = 0; i < hz; i++)
            tap.tick({}, 1.f / hz);
        check(near(facing(tap), {0, 0, 1}), "single-tick complete turn");
        check(tap.action() == Action::Idle, "tap returns to idle");
        auto p = tap.transform().position;
        frames(tap, {}, 15);
        check(near(p, tap.transform().position), "stationary after tap");
    }
    for (int x = -1; x <= 1; x++)
        for (int z = -1; z <= 1; z++) {
            if (!x && !z)
                continue;
            Character quick(set);
            Keys tap;
            tap.w = z > 0;
            tap.s = z < 0;
            tap.a = x < 0;
            tap.d = x > 0;
            tap.cameraYaw = 2.93f;
            quick.tick(tap, 1.f / 240);
            frames(quick, {}, 29);
            auto expected = math::Rotate(math::FromAxisAngle({0, 1, 0}, tap.cameraYaw),
                                         math::Normalize(math::Vec3{float(x), 0, float(z)}));
            check(near(facing(quick), expected), "tap all directions across yaw wrap");
        }
    Character reverse(set);
    keys.run = true;
    frames(reverse, keys, 80);
    check(reverse.action() == Action::Run, "sustained run");
    keys.w = false;
    keys.s = true;
    frames(reverse, keys, 1);
    check(reverse.action() == Action::TurnBack, "enter pivot");
    frames(reverse, {}, 45);
    check(near(facing(reverse), {0, 0, -1}), "complete released pivot");
    Character brake(set);
    frames(brake, keys, 80);
    auto pos = brake.transform().position;
    frames(brake, {}, 1);
    auto after = brake.transform().position;
    check(after.z < pos.z && brake.action() == Action::RunEnd, "no instantaneous stop");
    frames(brake, {}, 110);
    pos = brake.transform().position;
    frames(brake, {}, 5);
    check(brake.action() == Action::Idle && near(pos, brake.transform().position), "settled");
    Character interrupt(set);
    frames(interrupt, keys, 3);
    auto before = interrupt.transform().position.z;
    frames(interrupt, keys, 1);
    float current = interrupt.transform().position.z;
    frames(interrupt, {}, 1);
    check(current - interrupt.transform().position.z > (before - current) * .75f,
          "retain velocity on interrupted fade");
    OrbitCamera orbit;
    orbit.rotate(math::HalfPi, .2f);
    orbit.zoom(2);
    orbit.update(1);
    const auto camera = orbit.transform(16.f / 9);
    auto forward = math::Rotate(camera.rotation, {0, 0, 1});
    check(forward.x > .8f && std::abs(forward.z) < .001f &&
              math::Length(camera.position - math::Vec3{0, 9, 0}) < 40,
          "orbit");
    keys = {};
    keys.w = true;
    keys.cameraYaw = orbit.yaw();
    Character rotated(set);
    frames(rotated, keys, 80);
    check(near(facing(rotated), {1, 0, 0}) && rotated.transform().position.x > 1,
          "camera relative W");
    orbit.set_enabled(false);
    orbit.rotate(2, 1);
    orbit.zoom(2);
    orbit.update(1);
    check(near(orbit.transform(16.f / 9).position, camera.position), "paused orbit");
    orbit.set_enabled(true);
    orbit.rotate(math::Pi, 0);
    orbit.update(1);
    check(std::abs(orbit.yaw() + math::HalfPi) < .001f, "orbit yaw wrap");
}
void actions(const Motions &set) {
    using A = Action;
    bool visited[unsigned(A::Count)]{};
    auto run = [&](Keys keys, int count) {
        Character c(set);
        for (int j = 0; j < count; ++j) {
            c.tick(keys, 1.f / 60);
            keys.command = A::Count;
            visited[unsigned(c.action())] = true;
        }
        return c.action();
    };
    Keys keys;
    keys.attack = true;
    check(run(keys, 260) == A::Idle, "combo recovery");
    for (auto a : {A::Attack1, A::Attack2, A::Attack3, A::Attack4, A::End4})
        check(visited[unsigned(a)], "normal combo");
    keys.run = true;
    run(keys, 260);
    check(visited[unsigned(A::Perfect4)] && visited[unsigned(A::Perfect4End)], "perfect finish");
    keys = {};
    for (auto a :
         {A::Branch4, A::Branch4P, A::Reflect, A::SwitchOut, A::SwitchAttack, A::ExStart}) {
        keys.command = a;
        check(run(keys, 240) == A::Idle && visited[unsigned(info(a).next)],
              "authored continuation");
    }
    check(visited[unsigned(A::ExEnd)], "EX end");
    // Release after the first, second or third strike to exercise every tail.
    for (int clicks = 1; clicks <= 3; clicks++) {
        Character sequence(set);
        int issued = 0;
        for (int frame = 0; frame < 270; frame++) {
            Keys press;
            if (issued < clicks && (frame == 0 || frame == 8 || frame == 32)) {
                press.command = A::Attack1;
                ++issued;
            }
            sequence.tick(press, 1.f / 60);
            visited[unsigned(sequence.action())] = true;
        }
        check(sequence.action() == A::Idle, "release combo to idle");
    }
    for (auto a : {A::Branch1, A::Branch1P, A::Rush, A::Quest, A::Afk, A::TurnBack, A::HitLFront,
                   A::HitLBack, A::HitHFront, A::HitHBack, A::FlyFront, A::FlyBack, A::Shake}) {
        keys = {};
        keys.command = a;
        run(keys, 2);
    }
    for (bool fast : {false, true}) {
        Character mover(set);
        for (int i = 0; i < 150; ++i) {
            Keys step;
            step.d = i < 90;
            step.run = fast;
            mover.tick(step, 1.f / 60);
            visited[unsigned(mover.action())] = true;
        }
        keys = {};
        keys.evade = true;
        keys.d = fast;
        run(keys, 1);
    }
    Character dead(set);
    keys = {};
    keys.command = A::Die;
    dead.tick(keys, 1.f / 60);
    keys = {};
    keys.w = true;
    frames(dead, keys, 90);
    check(dead.action() == A::Die, "death hold");
    visited[unsigned(dead.action())] = true;
    for (unsigned i = 0; i < Actions.size(); i++)
        check(visited[i], Actions[i].file);
    keys = {};
    keys.command = A::Idle;
    dead.tick(keys, 1.f / 60);
    check(dead.action() == A::Idle, "revive");
}
void pmx() {
    mmd::PmxModel model;
    model.bones.resize(3);
    auto &copy = model.bones[0];
    copy.name = "copy";
    copy.parent = 2;
    copy.appendParent = 1;
    copy.appendRotation = true;
    copy.appendWeight = 1;
    model.bones[1].name = "arm";
    model.bones[1].parent = 2;
    model.bones[2].name = "root";
    model.vertices.resize(1);
    auto &v = model.vertices[0];
    v.position = {1, 0, 0};
    v.normal = {0, 1, 0};
    v.bones[0] = 0;
    v.weights[0] = 1;
    mmd::MotionPlayer player;
    auto rig = player.bind_model(model);
    check(rig && rig->valid(), "model-only PMX bind");
    animation::Pose p;
    std::vector<render::PbrMeshVertex> vertices;
    check(!player.deform_pose(p, 0, vertices), "reject size");
    p.reset_to_bind_pose(*rig);
    p.local[rig->find_bone("arm")].rotation = math::FromAxisAngle({0, 0, 1}, math::HalfPi);
    p.local[rig->find_bone("root")].position = {1, 2, 3};
    check(player.deform_pose(p, 0, vertices) && vertices.size() == 1 &&
              near(vertices[0].position, {1, 3, 3}),
          "append and skin");
    p.local[0].position.x = NAN;
    check(!player.deform_pose(p, 0, vertices) && near(vertices[0].position, {1, 3, 3}),
          "reject invalid pose");
}
// Independent reference: the original BDEF algorithm rotates both vectors per
// influence. Use it to catch errors shared by the serial and parallel paths.
render::PbrMeshVertex reference_bdef(const mmd::PmxVertex &vertex,
                                     const std::array<math::Transform, 4> &joints) {
    math::Vec3 point{}, normal{};
    float total = 0;
    for (unsigned i = 0; i < 4; ++i) {
        const float weight = vertex.weights[i];
        if (weight <= 0)
            continue;
        const auto &bone = joints[vertex.bones[i]];
        point += (math::Rotate(bone.rotation, vertex.position) + bone.position) * weight;
        normal += math::Rotate(bone.rotation, vertex.normal) * weight;
        total += weight;
    }
    if (!total) {
        point = vertex.position;
        normal = vertex.normal;
    }
    const float n = math::LengthSquared(normal);
    return {point, vertex.uv, n > 1.e-20f ? normal * (1.f / std::sqrt(n)) : vertex.normal};
}

void skin_palette() {
    mmd::PmxModel model;
    model.bones.resize(4);
    for (int j = 0; j < 4; ++j) {
        model.bones[j].name = std::to_string(j);
        model.bones[j].position = {float(j), 3.f - j, -.5f * j};
    }
    mmd::MotionPlayer skin;
    auto rig = skin.bind_model(model);
    check(bool(rig), "bind empty geometry");
    animation::Pose pose;
    pose.reset_to_bind_pose(*rig);
    std::vector<render::PbrMeshVertex> serial(1), parallel;
    check(skin.deform_pose(pose, 0, serial) && serial.empty(), "empty geometry");
    skin = mmd::MotionPlayer{};

    // Include a partial final job and sparse slots with invalid, zero-weight indices.
    model.vertices.resize(24 * 1024 + 17);
    for (size_t i = 0; i < model.vertices.size(); ++i) {
        auto &v = model.vertices[i];
        v.position = {.125f * float(i % 27), 3.f, -float(i % 19)};
        v.normal = {1, .25f, .5f};
        v.uv = {.5f, .75f};
        v.bones = {0, 1, 2, 3};
        switch (i % 12) {
        case 0:
            break; // No influences.
        case 1:
            v.weights = {1};
            break;
        case 2:
            v.deform = 1;
            v.weights = {.5f, .5f};
            v.normal = {1, 0, 0}; // Opposing rotations cancel exactly.
            break;
        case 3:
            v.deform = 2;
            v.bones[1] = -1;
            v.weights = {.2f, 0, .3f, .5f};
            break;
        case 4:
            v.deform = 2;
            v.weights = {.1f, .2f, .3f, .4f};
            break;
        // Two identical SDEF joints or one QDEF joint reduce to rigid BDEF.
        case 5:
            v.deform = 3;
            v.bones[0] = v.bones[1] = 2;
            v.weights = {.25f, .75f};
            break;
        case 6:
            v.deform = 4;
            v.weights = {0, 0, 0, 1};
            break;
        case 7:
            v.deform = 1;
            v.bones = {2, 3, -1, -1};
            v.weights = {.35f, .65f};
            break;
        case 8:
            v.deform = 2;
            v.bones = {-1, 2, -1, 3};
            v.weights = {0, .3f, 0, .4f}; // Keep non-unit weights exactly as supplied.
            break;
        case 9:
            v.deform = 2;
            v.bones = {3, 1, 0, -1};
            v.weights = {.125f, .25f, .625f};
            break;
        case 10:
            v.deform = 3; // Degenerate SDEF falls back to linear skinning.
            v.bones = {-1, 3, -1, -1};
            v.weights = {0, 1};
            break;
        case 11:
            v.bones = {3, -1, -1, -1};
            v.weights = {1};
            v.normal = {};
            break;
        }
    }
    model.morphs.resize(1);
    model.morphs[0].vertices.push_back({15, {1, 0, 0}});
    rig = skin.bind_model(model);
    check(bool(rig), "bind weighted geometry with unused morph");
    pose.reset_to_bind_pose(*rig);
    pose.local[1].rotation = {0, 0, 1, 0};
    pose.local[2].rotation = math::FromAxisAngle({1, 2, 3}, .74f);
    pose.local[3].rotation = math::FromAxisAngle({-3, 4, 1}, -1.4f);
    pose.local[3].position += math::Vec3{1.5f, -3, 8};
    jobs::JobSystem jobs(2);
    check(skin.deform_pose(pose, 0, serial) && skin.deform_pose(pose, 0, parallel, &jobs) &&
              serial.size() == model.vertices.size() && parallel.size() == serial.size(),
          "BDEF serial and parallel");
    std::array<math::Transform, 4> joints;
    for (size_t i = 0; i < joints.size(); ++i) {
        const auto &b = model.bones[i];
        auto &joint = joints[i];
        check(skin.bone_rotation(b.name.c_str(), joint.rotation) &&
                  skin.bone_position(b.name.c_str(), joint.position),
              "BDEF joint");
        joint.position -= math::Rotate(joint.rotation, b.position);
    }
    for (size_t i = 0; i < serial.size(); ++i) {
        const auto ref = reference_bdef(model.vertices[i], joints);
        check(math::LengthSquared(serial[i].position - parallel[i].position) == 0 &&
                  math::LengthSquared(serial[i].normal - parallel[i].normal) == 0,
              "BDEF worker ranges give identical output");
        for (const auto *v : {&serial[i], &parallel[i]})
            check(near(v->position, ref.position) && near(v->normal, ref.normal) &&
                      v->uv.x == ref.uv.x && v->uv.y == ref.uv.y,
                  "BDEF quaternion reference");
    }
    skin = mmd::MotionPlayer{};
    model.vertices.back().weights[0] = NAN;
    check(!skin.bind_model(model), "reject non-finite skin weight");
}

void real() {
    mmd::PmxModel model;
    std::string error;
    if (!mmd::load_pmx(DefaultModel, model, error))
        throw std::runtime_error(error);
    mmd::MotionPlayer skin;
    auto motions = import_anbi(DefaultMotions, skin.bind_model(model));
    skin.set_skirt_collision(true);
    std::cout << model.name << " " << model.bones.size() << " bones " << model.vertices.size()
              << " vertices\n";
    std::vector<render::PbrMeshVertex> vertices, parallel;
    jobs::JobSystem jobs(2);
    movement(motions);
    for (unsigned index = 0; index < Actions.size(); ++index) {
        const auto a = Action(index);
        auto &clip = motions.clips[index];
        auto &pos = clip.track(motions.root).positions;
        const auto delta = pos.back().value.z - pos.front().value.z;
        std::cout << clip.name() << " " << clip.duration() << "s " << delta << " units\n";
        check(clip.name() == info(a).file && clip.valid_for(*motions.rig), "catalog");
        if (a == Action::Walk || a == Action::Run) {
            check(delta < -20, "forward trajectory");
            animation::Animator loop(*motions.rig);
            check(loop.set_clip(&clip) && loop.set_root_motion(motions.root), "bind loop");
            loop.set_playback_mode(animation::PlaybackMode::Loop);
            for (int j = 0; j < 150; j++) {
                loop.update(1.f / 60);
                float speed = loop.root_motion().translation.z * 60;
                check(std::abs(speed - delta / clip.duration()) < .08f * std::abs(speed),
                      "no held seam");
            }
        }
        if (turning(a))
            check(std::abs(
                      clip.sample_local(*motions.rig, motions.root, clip.duration()).rotation.w) <
                      .005f,
                  "authored turn");
        if (a == Action::EvadeBack)
            check(delta > 20, "back evade");
        if (a == Action::EvadeFront)
            check(delta < -20, "forward evade");
        if (a == Action::Idle)
            check(std::abs(delta) < .01f, "stationary idle");
        animation::Animator player(*motions.rig);
        check(player.set_clip(&clip) && player.set_root_motion(motions.root), "binding");
        for (int i = 0; i <= 10; ++i) {
            player.seek(clip.duration() * i / 10.f);
            check(skin.deform_pose(player.pose(), 0, vertices) &&
                      skin.deform_pose(player.pose(), 0, parallel, &jobs),
                  "skin");
            check(vertices.size() == model.vertices.size() && parallel.size() == vertices.size(),
                  "vertex count");
            math::Vec3 head, foot;
            check(skin.bone_position(u8"頭", head) && std::abs(head.z) < 15 && head.y > -3 &&
                      head.y < 46,
                  "local head");
            check(skin.bone_position(u8"左足首D", foot) && std::abs(foot.z) < 16, "local foot");
            for (size_t j = 0; j < vertices.size(); ++j)
                check(near(vertices[j].position, parallel[j].position) &&
                          near(vertices[j].normal, parallel[j].normal),
                      "parallel deformation");
        }
    }
    // A continuous about-face must accelerate in the new direction and
    // cross back into the running loop without a stationary frame.
    Character pivot(motions);
    Keys turn;
    turn.s = turn.run = true;
    frames(pivot, turn, 80);
    turn.s = false;
    turn.w = true;
    frames(pivot, turn, 49);
    for (int frame = 0; frame < 45; frame++) {
        float before = pivot.transform().position.z;
        frames(pivot, turn, 1);
        check(pivot.transform().position.z - before > 1.3f, "pivot exit velocity");
    }
    check(pivot.action() == Action::Run && near(facing(pivot), {0, 0, 1}), "pivot exits into run");
    Character player(motions);
    Keys keys;
    keys.w = keys.run = true;
    frames(player, keys, 30);
    using Clock = std::chrono::steady_clock;
    double elapsed = 0;
    std::array<double, 120> samples{};
    for (auto &ms : samples) {
        auto start = Clock::now();
        frames(player, keys, 1);
        check(skin.deform_pose(player.player().pose(), player.clock(), vertices, &jobs), "bench");
        ms = std::chrono::duration<double, std::milli>(Clock::now() - start).count();
        elapsed += ms;
    }
    check(player.transform().position.z > 200, "run travel");
    std::sort(samples.begin(), samples.end());
    std::cout << samples.size() << " run updates with CPU skinning, 2 workers: "
              << elapsed / samples.size() << " ms/update, p95 " << samples[samples.size() * 95 / 100 - 1]
              << " ms, max " << samples.back() << " ms\n";
}
} // namespace
int main(int argc, char **argv) try {
    controls();
    movement(synthetic());
    actions(synthetic());
    pmx();
    skin_palette();
    if (argc == 2 && std::string_view(argv[1]) == "--assets")
        real();
    std::cout << "Locomotion tests passed\n";
    return 0;
} catch (const std::exception &e) {
    std::cerr << e.what() << "\n";
    return 1;
}
