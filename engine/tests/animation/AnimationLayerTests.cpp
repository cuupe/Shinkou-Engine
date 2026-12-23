#include "shinkou/animation/AnimationController.h"
#include "shinkou/animation/AnimationLayers.h"
#include "shinkou/animation/AnimationStream.h"
#include "shinkou/jobs/JobSystem.h"
#include <cmath>
#include <iostream>
#include <sstream>
#include <stdexcept>

using namespace shinkou;
using namespace shinkou::animation;

namespace {
void check(bool ok, const char *message) {
    if (!ok)
        throw std::runtime_error(message);
}
bool near(float a, float b) {
    return std::abs(a - b) < .0001f;
}
Skeleton skeleton() {
    Skeleton s;
    s.parents = {InvalidBone, 0, 1, 2, 3, 4, 1, 6, 1, 8, 2};
    s.names = {"root",         "hips",     "spine",         "leftUpperArm", "twist", "leftHand",
               "leftUpperLeg", "leftFoot", "rightUpperLeg", "rightFoot",    "head"};
    s.inverseBindMatrices.resize(s.bone_count(), math::Mat4::Identity());
    s.bindPose.resize(s.bone_count());
    for (auto &t : s.bindPose)
        t.position.y = 1;
    return s;
}
void masks(const Skeleton &s) {
    AvatarMask mask;
    auto a = Avatar::detect(s, {}, {}, AvatarKind::Humanoid);
    check(mask.select(s, a, BodyRegion::Upper) && mask.at(1) == 0 && mask.at(4) == 1 &&
              mask.at(7) == 0,
          "upper");
    check(mask.select(s, a, BodyRegion::Lower) && mask.at(0) == 0 && mask.at(1) == 1 &&
              mask.at(2) == 0 && mask.at(9) == 1,
          "lower");
    check(mask.select(s, a, BodyRegion::LeftArm) && mask.at(3) == 1 && mask.at(4) == 1 &&
              mask.at(5) == 1 && mask.at(10) == 0,
          "arm");
    check(mask.paint(s, 4, .3f, true) && mask.paint(s, 5, .7f, false) && mask.at(4) == .3f &&
              mask.at(5) == .7f,
          "paint");
    check(!mask.paint(s, 4, NAN, true) && !mask.paint(s, InvalidBone, 0, false) &&
              !mask.select(s, a, BodyRegion::RightArm) && mask.at(5) == .7f,
          "mask rejects");
    std::stringstream file;
    AvatarMask round;
    check(write_mask(file, s, mask) && read_mask(file, s, round) && round.weights == mask.weights,
          "mask round trip");
    auto other = s;
    other.names[3] = "other";
    file.seekg(0);
    check(!read_mask(file, other, round) && round.weights == mask.weights, "mask wrong rig");
    auto raw = file.str();
    raw.back() ^= 4;
    std::istringstream corrupt(raw);
    check(!read_mask(corrupt, s, round) && round.weights == mask.weights, "corrupt mask");
}
AnimationClip base(const Skeleton &s) {
    AnimationClip b(s.bone_count());
    b.set_duration(2);
    b.track(0).positions = {{0, {0, 1, 0}}, {2, {8, 1, 0}}};
    b.track(3).positions = {{0, {2, 1, 0}}};
    b.track(4).positions = {{0, {1, 1, 0}}, {2, {3, 1, 0}}};
    b.track(4).positionInterpolation = Interpolation::CubicSpline;
    b.track(4).positionTangents.resize(2);
    b.track(4).positionTangents[0].out.x = 2;
    b.track(3).scales = {{0, {2, 2, 2}}};
    b.events = {{.5f, 7, 0}};
    b.curves.push_back({"blink", {{0, 0}, {2, 1}}, Interpolation::Step, {}});
    return b;
}
MotionLayer layer(const Skeleton &s, float x = 10) {
    auto clip = std::make_shared<AnimationClip>(s.bone_count());
    clip->set_duration(1);
    clip->set_name("pose");
    clip->track(0).positions = {{0, {20, 0, 0}}};
    clip->track(3).positions = {{0, {4, 1, 0}}, {1, {x, 1, 0}}};
    clip->track(3).rotations = {{0, {}}, {1, math::FromAxisAngle({0, 0, 1}, math::HalfPi)}};
    clip->events.push_back({.25f, 99, 1});
    MotionLayer l;
    l.clip = clip;
    l.mask.weights.resize(s.bone_count());
    check(l.mask.paint(s, 3, .5f, true), "setup mask");
    return l;
}
void playback(const Skeleton &s, const AnimationClip &b) {
    auto l = layer(s);
    auto plan = AnimationLayers::compile(s, {l});
    Animator player(s);
    check(player.set_clip(&b) && player.set_layers(plan) && player.set_root_motion(0), "bind");
    player.update(.5f);
    check(player.events().size() == 1 && player.events()[0].id == 7 &&
              player.root_motion().translation.x == 2 && player.pose().local[0].position.x == 0,
          "metadata belongs to base");
    player.pause();
    player.seek(1);
    auto &t = player.pose().local[3];
    check(near(t.position.x, 4.5f) && near(t.rotation.z, std::sin(math::Pi / 16)) && t.scale.x == 2,
          "masked TRS");
    auto before = player.pose().local.data();
    auto copy = player;
    check(player.set_layer_weight(0, 0) && !player.set_layer_weight(0, NAN) &&
              !player.set_layer_parameter(0, {}),
          "controls");
    player.update(0);
    check(near(t.position.x, 2) && near(copy.pose().local[3].position.x, 4.5f) &&
              before == player.pose().local.data(),
          "paused independent");
    auto other = s;
    other.bindPose[3].position.y += .1f;
    check(!player.set_layers(AnimationLayers::compile(other, {l})) && player.layers() == plan,
          "binding atomic");
    l.mode = LayerMode::Additive;
    l.firstFrame = true;
    l.channels.rotation = false;
    l.envelope = {{0, 0}, {.5f, 1}, {1, 0}};
    check(player.set_layers(AnimationLayers::compile(s, {l})), "additive");
    player.update(0);
    check(near(t.position.x, 3.5f) && near(t.rotation.w, 1), "first frame delta");
    player.seek(.5f);
    check(near(t.position.x, 2.375f), "envelope");
    player.seek(2);
    check(t.position.x == 2, "envelope end");
    l.envelope.clear();
    l.offset = .25f;
    l.speed = -1;
    l.syncPhase = false;
    l.playback = PlaybackMode::Loop;
    check(player.set_layers(AnimationLayers::compile(s, {l})), "loop");
    player.seek(.5f);
    check(near(t.position.x, 4.25f), "negative cycle");
    l.playback = PlaybackMode::PingPong;
    check(player.set_layers(AnimationLayers::compile(s, {l})), "pingpong");
    player.seek(.5f);
    check(near(t.position.x, 2.75f), "negative reflection");
    auto add = layer(s), over = layer(s, 6);
    add.mode = LayerMode::Additive;
    add.firstFrame = true;
    add.mask.weights[3] = 1;
    over.mask.weights[3] = 1;
    check(player.set_layers(AnimationLayers::compile(s, {over, add})), "order");
    player.seek(1);
    check(near(t.position.x, 8), "override then add");
    check(player.set_layers(AnimationLayers::compile(s, {add, over})), "reverse order");
    player.seek(1);
    check(near(t.position.x, 5), "add then override");
    check(player.set_layers(AnimationLayers::compile(s, {add})) && player.cross_fade(b, 1, 1),
          "fade");
    player.update(.1f);
    check(player.cross_fade(b, 1, 1.1f), "interrupt");
    player.evaluate();
    check(near(t.position.x, 5.3f), "interrupt applies additive once");
    check(player.set_layers(nullptr), "clear");
    player.update(0);
    check(near(t.position.x, 2), "restore base");
    check(player.set_layers(plan) && player.set_skeleton(s) && !player.layers() &&
              !player.set_layer_weight(0, .3f),
          "rig rebind drops compiled indices");
}
void spaces(const Skeleton &s, const AnimationClip &b) {
    auto a = layer(s), c = layer(s, 14), d = layer(s, 18);
    auto space = std::make_shared<BlendSpace>();
    check(space->bind_2d(s,
                         {{{0, 0}, a.clip.get()}, {{1, 0}, c.clip.get()}, {{0, 1}, d.clip.get()}},
                         {{0, 1, 2}}),
          "2D");
    MotionLayer motion;
    motion.space = space;
    motion.mask = a.mask;
    motion.parameter = {.25f, .25f};
    Animator player(s);
    auto plan = AnimationLayers::compile(s, {motion});
    check(player.set_clip(&b) && player.set_layers(plan), "blend layer");
    player.seek(2);
    check(near(player.pose().local[3].position.x, 7.5f), "weighted triangle");
    check(player.set_layer_parameter(0, {0, 2}) && !player.set_layer_parameter(0, {NAN, 1}),
          "2d parameter");
    player.update(0);
    check(near(player.pose().local[3].position.x, 10), "edge");
    auto line = std::make_shared<BlendSpace>();
    check(line->bind_1d(s, {{{0, 0}, a.clip.get()}, {{1, 0}, c.clip.get()}}), "1d");
    motion.space = line;
    AnimationStateMachine machine;
    machine.states.push_back({"base", &b});
    AnimationController ctrl;
    check(ctrl.bind(s, machine) && ctrl.set_layers(AnimationLayers::compile(s, {motion})) &&
              ctrl.set_layer_parameter(0, {.5f, 0}),
          "controller");
    ctrl.update(1);
    check(near(ctrl.animator().pose().local[3].position.x, 5), "one dimensional blend");
}
void archive(const Skeleton &s, const AnimationClip &b) {
    auto l = layer(s);
    l.speed = .75f;
    l.offset = .1f;
    l.envelope = {{0, 0}, {.3f, .5f}, {1, 1}};
    l.mode = LayerMode::Additive;
    l.firstFrame = true;
    auto silent = l;
    silent.enabled = false;
    std::stringstream bytes;
    std::vector<MotionLayer> decoded;
    check(write_layers(bytes, s, {l, silent}) && read_layers(bytes, s, decoded) &&
              decoded.size() == 2 && decoded[0].firstFrame && decoded[0].envelope.size() == 3 &&
              !decoded[1].enabled,
          "project");
    auto corrupt = bytes.str();
    corrupt.pop_back();
    std::istringstream broken(corrupt);
    check(!read_layers(broken, s, decoded) && decoded.size() == 2, "reject partial");
    auto wrong = s;
    wrong.names[0] = "other";
    bytes.seekg(0);
    check(!read_layers(bytes, wrong, decoded), "wrong skeleton");
    auto plan = AnimationLayers::compile(s, decoded);
    AnimationClip baked;
    check(bake_layers(s, b, plan, baked) && baked.events.size() == 1 &&
              baked.curves[0].keys.size() == 2 && baked.track(4).positionTangents.size() == 2 &&
              baked.track(4).positionTangents[0].out.x == 2 && baked.track(3).scales.size() == 1,
          "preserve untouched");
    Animator a(s), c(s);
    check(a.set_clip(&b) && a.set_layers(plan) && c.set_clip(&baked), "compare");
    for (int k = 0; k <= 120; ++k) {
        auto time = k / 60.f;
        a.seek(time);
        c.seek(time);
        for (size_t j = 0; j < s.bone_count(); ++j)
            for (int i = 0; i < 16; ++i)
                check(near(a.pose().model[j].m[i], c.pose().model[j].m[i]), "baked mismatch");
    }
    AnimationClip untouched;
    auto zero = l;
    zero.envelope = {{0, 0}, {1, 0}};
    check(bake_layers(s, b, AnimationLayers::compile(s, {zero}), untouched) &&
              untouched.track(3).rotations.empty() && untouched.track(3).positions.size() == 1 &&
              untouched.track(4).positionInterpolation == Interpolation::CubicSpline,
          "silent layer preserves keys");
    l.mask.weights[1] = NAN;
    check(!AnimationLayers::compile(s, {l}), "bad weights");
    l = layer(s);
    l.envelope = {{.2f, 1}, {.2f, 0}};
    check(!AnimationLayers::compile(s, {l}), "duplicate time");
    l = layer(s);
    l.clip.reset();
    check(!AnimationLayers::compile(s, {l}), "absent clip");
    std::stringstream stream;
    AnimationStream input;
    AnimationPage page;
    check(bake_animation(stream, s, b, .5f) && input.open(stream, s) &&
              a.set_clip(input.timeline()),
          "paged layer");
    a.seek(1);
    c.seek(1);
    check(input.load(stream, 1, page) && page.evaluate(a) &&
              near(a.pose().local[3].position.x, c.pose().local[3].position.x),
          "page evaluation");
}
void parallel(const Skeleton &s, const AnimationClip &b) {
    auto l = layer(s);
    auto plan = AnimationLayers::compile(s, {l});
    std::vector<Animator> actors(64);
    AnimationSystem system;
    for (size_t i = 0; i < actors.size(); ++i) {
        auto &actor = actors[i];
        check(actor.set_skeleton(s) && actor.set_clip(&b) && actor.set_layers(plan) &&
                  actor.set_layer_weight(0, float(i) / 64),
              "batch");
        system.add(actor);
    }
    jobs::JobSystem jobs(2);
    system.update_parallel(jobs, 1.f, 4);
    for (size_t i = 0; i < actors.size(); ++i)
        check(near(actors[i].pose().local[3].position.x, 2 + 2.5f * i / 64), "parallel");
}
} // namespace
int main() try {
    auto s = skeleton();
    auto b = base(s);
    masks(s);
    playback(s, b);
    spaces(s, b);
    archive(s, b);
    parallel(s, b);
    return 0;
} catch (const std::exception &e) {
    std::cerr << e.what() << '\n';
    return 1;
}
