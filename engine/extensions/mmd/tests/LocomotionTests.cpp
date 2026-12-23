#include "Locomotion.h"
#include "SampleAssets.h"
#include "shinkou/jobs/JobSystem.h"
#include "shinkou/mmd/Motion.h"
#include "shinkou/mmd/Pmx.h"
#include "shinkou/render/PbrRenderPipeline.h"
#include <chrono>
#include <cmath>
#include <iostream>
#include <stdexcept>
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
    const float dz[] = {0, -4, -7, -12, 9};
    for (size_t i = 0; i < motions.clips.size(); ++i) {
        auto &clip = motions.clips[i];
        clip.resize_tracks(1);
        clip.set_duration(1);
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
    frames(actor, {}, 20);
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
void real() {
    mmd::PmxModel model;
    std::string error;
    if (!mmd::load_pmx(DefaultModel, model, error))
        throw std::runtime_error(error);
    mmd::MotionPlayer skin;
    auto motions = import_anbi(DefaultMotions, skin.bind_model(model));
    std::cout << model.name << " " << model.bones.size() << " bones " << model.vertices.size()
              << " vertices\n";
    std::vector<render::PbrMeshVertex> vertices, parallel;
    jobs::JobSystem jobs(2);
    for (auto &clip : motions.clips) {
        auto &pos = clip.track(motions.root).positions;
        const auto delta = pos.back().value.z - pos.front().value.z;
        std::cout << clip.name() << " " << clip.duration() << "s " << delta << " units\n";
        check(clip.name() == "Idle"         ? std::abs(delta) < .01f
              : clip.name() == "Evade_Back" ? delta > 20
                                            : delta < -20,
              "trajectory");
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
            check(skin.bone_position(u8"頭", head) && std::abs(head.z) < 15 && head.y > 1 &&
                      head.y < 23,
                  "local head");
            check(skin.bone_position(u8"左足首D", foot) && std::abs(foot.z) < 16, "local foot");
            for (size_t j = 0; j < vertices.size(); ++j)
                check(near(vertices[j].position, parallel[j].position) &&
                          near(vertices[j].normal, parallel[j].normal),
                      "parallel deformation");
        }
    }
    Character player(motions);
    Keys keys;
    keys.w = keys.run = true;
    frames(player, keys, 30);
    using Clock = std::chrono::steady_clock;
    double elapsed = 0;
    for (int i = 0; i < 120; ++i) {
        auto start = Clock::now();
        frames(player, keys, 1);
        check(skin.deform_pose(player.player().pose(), player.clock(), vertices, &jobs), "bench");
        elapsed += std::chrono::duration<double>(Clock::now() - start).count();
    }
    check(player.transform().position.z > 200, "run travel");
    std::cout << "120 run updates with CPU skinning, 2 workers: " << elapsed * 1000 / 120
              << " ms/update\n";
}
} // namespace
int main(int argc, char **argv) try {
    controls();
    pmx();
    if (argc == 2 && std::string_view(argv[1]) == "--assets")
        real();
    std::cout << "Locomotion tests passed\n";
    return 0;
} catch (const std::exception &e) {
    std::cerr << e.what() << "\n";
    return 1;
}
