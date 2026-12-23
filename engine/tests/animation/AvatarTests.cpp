#include "shinkou/animation/AnimationStream.h"
#include "shinkou/animation/RigTake.h"
#include "shinkou/editor/EditorModelPreview.h"
#include "shinkou/editor/FileSystem.h"
#include <cmath>
#include <iostream>
#include <sstream>
#include <stdexcept>
using namespace shinkou;
using namespace shinkou::animation;
namespace {
void check(bool ok, const char *what) {
    if (!ok)
        throw std::runtime_error(what);
}
Skeleton humanoid(float size, bool mirror = false) {
    Skeleton s;
    auto add = [&](std::string name, int parent, math::Vec3 p) {
        s.names.push_back(name);
        s.parents.push_back(BoneIndex(parent));
        s.bindPose.push_back({p * size, {}});
        s.inverseBindMatrices.push_back(math::Mat4::Identity());
    };
    add("Armature", -1, {});
    if (mirror)
        s.bindPose[0].scale.x = -1;
    add("mixamorig:Hips", 0, {0, 2, 0});
    add("Spine", 1, {0, 1, 0});
    add("Head", 2, {0, 1, 0});
    for (float sign : {-1.f, 1.f}) {
        std::string side = sign < 0 ? "Left" : "Right";
        int i = int(s.names.size());
        add(side + "Arm", 2, {sign, .5f, 0});
        add("Twist" + side, i, {sign * .2f, 0, 0});
        add(side + "ForeArm", i + 1, {sign * .8f, 0, 0});
        add(side + "Hand", i + 2, {sign, 0, 0});
        add(side + "UpLeg", 1, {sign * .3f, 0, 0});
        add(side + "Leg", i + 4, {0, -1, 0});
        add(side + "Foot", i + 5, {0, -1, 0});
    }
    return s;
}
void test_transfer() {
    auto s = humanoid(1), t = humanoid(2);
    auto a = Avatar::detect(s), b = Avatar::detect(t);
    check(a.ready() && a.mapped == 15 && a.bone("leftLowerArm") == 6 && b.bone("rightFoot") == 17,
          "alias chain");
    Pose x, y;
    x.reset_to_bind_pose(s);
    y.resize(t.bone_count());
    AvatarScratch w;
    w.resize(s, t);
    AvatarTransfer map;
    check(map.bind(s, a, t, b) && map.translation_scale() == 2, "bind ratio");
    x.local[0].position = {3, 0, 0};
    x.local[5].rotation = math::FromAxisAngle({0, 0, 1}, math::Pi / 2);
    check(update_model_matrices(s, x) && map.apply(x, y, w), "transfer");
    check(std::abs(y.model[1].m[12] - 6) < 1e-4f && std::abs(y.local[5].rotation.w - 1) < 1e-5f &&
              std::abs(y.local[6].rotation.z - .7071067f) < 1e-4f,
          "world root and helper");
    check(!map.apply(x, x, w), "alias");
    x.local[6].rotation.x = std::numeric_limits<float>::quiet_NaN();
    check(!map.apply(x, y, w), "nan");
    auto mirrored = humanoid(1, true);
    x.reset_to_bind_pose(mirrored);
    x.local[4].rotation = math::FromAxisAngle({0, 0, 1}, .4f);
    check(update_model_matrices(mirrored, x) && map.bind(mirrored, a, mirrored, a) &&
              map.apply(x, y, w) &&
              std::abs(y.local[4].rotation.z - x.local[4].rotation.z) < .0001f,
          "mirror identity");
    auto tilted = humanoid(1);
    tilted.bindPose[4].rotation = math::FromAxisAngle({0, 0, 1}, .7f);
    x.reset_to_bind_pose(s);
    check(map.bind(s, a, tilted, a) && map.apply(x, y, w) &&
              std::abs(y.model[7].m[13] - x.model[7].m[13]) < .0001f,
          "A/T correction");
    auto gap = humanoid(1);
    gap.names[9] = "Joint27";
    gap.names[13] = "ValveBiped.Bip01_R_Forearm";
    auto inferred = Avatar::detect(gap);
    check(inferred.ready() && inferred.bone("leftLowerLeg") == 9 &&
              inferred.joint(9)->evidence == BoneEvidence::Hierarchy,
          "unique intermediate");
    gap.names[6] = "Joint22";
    check(!Avatar::detect(gap).ready(), "refuse ambiguous twist chain");
    auto stale = b;
    stale.joints.push_back({"hips", 0, BoneEvidence::Manual, true});
    check(!map.bind(s, a, t, stale), "duplicate slot");
    t.names[7] = "x";
    check(!Avatar::detect(t).ready() && Avatar::detect(t, {{"leftHand", 7}}).ready(),
          "metadata overrides name");
    check(!Avatar::detect(t, {{"leftHand", 14}}).ready(), "reject wrong chain");
    t.names[7] = "RightHand";
    check(Avatar::detect(t, {}, {{"leftHand", 7}}).ready(), "manual mapping");
    Skeleton g;
    g.names = {"body", "tail.01", "tail.02"};
    g.parents = {InvalidBone, 0, 1};
    g.inverseBindMatrices.resize(3, math::Mat4::Identity());
    auto generic = Avatar::detect(g);
    check(generic.kind == AvatarKind::Generic && map.bind(g, generic, g, generic), "generic");
    auto manual =
        Avatar::detect(g, {}, {{"tail01", 2}, {"tail01", 1}, {"tail01", 2}}, AvatarKind::Generic);
    check(manual.mapped == 2 && manual.bone("tail01") == 2, "generic override cardinality");
    g.names[1] = "tail.02";
    check(Avatar::detect(g).mapped == 1, "ambiguous generic");
}
void test_ik() {
    auto s = humanoid(1);
    Pose p;
    p.reset_to_bind_pose(s);
    IkResult result;
    check(solve_chain_ik(s, p, 4, 7, {-2, 2.5f, 0}, {}, result, 80) && result.reached, "CCD reach");
    check(!solve_chain_ik(s, p, 1, 7, {NAN, 0, 0}, {}, result), "invalid target");
    check(!solve_chain_ik(s, p, 4, 10, {}, {}, result), "wrong ancestry");
    p.reset_to_bind_pose(s);
    JointLimit fixed{6, {}, {}};
    p.local[6].rotation = math::FromAxisAngle({0, 0, 1}, .8f);
    check(update_model_matrices(s, p), "FK");
    auto atGoal = math::TransformPoint(p.model[7], {});
    check(solve_chain_ik(s, p, 6, 7, atGoal, {&fixed, 1}, result) && !result.reached &&
              std::abs(p.local[6].rotation.w - 1) < 1e-6f,
          "apply limits even at goal");
    p.reset_to_bind_pose(s);
    check(solve_chain_ik(s, p, 6, 7, {-2, 3, 0}, {&fixed, 1}, result) && !result.reached &&
              std::abs(p.local[6].rotation.w - 1) < 1e-6f,
          "limit");
}
void test_keys() {
    auto s = humanoid(1);
    AnimationClip clip(s.bone_count());
    clip.set_duration(2);
    clip.set_name("Walk");
    auto &t = clip.track(4);
    t.positionInterpolation = Interpolation::CubicSpline;
    math::Transform value;
    value.position.x = 3;
    check(edit_key(t, 0, KeyAction::Insert, .2f, 0, value, 2) &&
              edit_key(t, 0, KeyAction::Insert, .8f, 0, {}, 2),
          "insert");
    t.positionTangents.front().out.x = 5;
    check(!edit_key(t, 0, KeyAction::Move, .2f, .8f, {}, 2) &&
              edit_key(t, 0, KeyAction::Move, .2f, 1.5f, {}, 2),
          "collision and reorder");
    check(t.positionTangents.back().out.x == 5 && t.positions.back().value.x == 3, "move tangents");
    check(edit_key(t, 0, KeyAction::Erase, .8f, 0, {}, 2) && clip.valid_for(s), "erase");
    check(clip.sample_local(s, 4, 1.5f).position.x == 3, "curve graph query");
    clip.events.push_back({.2f, 42, 1});
    clip.curves.push_back({"Morph", {{.4f, 1}}});
    std::stringstream data;
    check(bake_animation(data, s, clip, 2), "write");
    AnimationStream stream;
    AnimationClip loaded;
    check(stream.open(data, s) && stream.read_take(data, loaded) && loaded.valid_for(s) &&
              loaded.track(4).positionTangents[0].out.x == 5 && loaded.events[0].id == 42 &&
              loaded.curves[0].keys[0].value == 1,
          "restore");
}

void real(int argc, char **argv) {
    if (argc < 2)
        return;
    editor::FileSystemService files(std::filesystem::u8path(argv[1]));
    std::shared_ptr<const editor::EditorModelPreviewSnapshot> src;
    for (int i = 2; i < argc; ++i) {
        auto r = editor::load_editor_model_preview(files, argv[i], 1, i);
        check(r.snapshot && r.snapshot->animationSkeleton, "missing preview rig");
        auto &s = *r.snapshot;
        auto profile = Avatar::detect(*s.animationSkeleton, s.humanoidBones);
        check(profile.ready() && profile.kind == AvatarKind::Humanoid, "missing required slots");
        if (!src) {
            src = r.snapshot;
            check(src->animations && !src->animations->empty() && (*src->animations)[0].cpuClip,
                  "motion-only FBX");
            continue;
        }
        AvatarTransfer map;
        AnimationClip out;
        check(!s.humanoidBones.empty() &&
                  map.bind(*src->animationSkeleton, Avatar::detect(*src->animationSkeleton),
                           *s.animationSkeleton, profile) &&
                  map.bake(*(*src->animations)[0].cpuClip, out) && map.matched() >= 15 &&
                  out.valid_for(*s.animationSkeleton),
              "FBX to VRM");
        std::cout << argv[i] << " " << map.matched() << " common joints, scale "
                  << map.translation_scale() << " duration " << out.duration() << std::endl;
        AnimationClip back;
        check(map.bind(*s.animationSkeleton, profile, *src->animationSkeleton,
                       Avatar::detect(*src->animationSkeleton)) &&
                  map.bake(out, back) && back.valid_for(*src->animationSkeleton),
              "reverse");
    }
}
} // namespace
int main(int argc, char **argv) {
    try {
        test_transfer();
        test_keys();
        test_ik();
        real(argc, argv);
    } catch (const std::exception &e) {
        std::cerr << e.what() << std::endl;
        return 1;
    }
    return 0;
}
