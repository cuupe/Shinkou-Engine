#include "shinkou/animation/AnimationStream.h"
#include "shinkou/animation/FootPlant.h"
#include "shinkou/animation/Kinematics.h"
#include "shinkou/animation/RigTake.h"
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
    auto split = humanoid(1);
    split.parents[2] = 0;
    check(Avatar::detect(split).ready(), "split torso with shared waist");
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
void geometry_and_twist() {
    for (float units : {.001f, 1.f, 1000.f}) {
        auto s = humanoid(units);
        for (size_t i = 0; i < s.names.size(); ++i)
            s.names[i] = "Bone" + std::to_string(100 + i);
        auto detected = Avatar::detect(s);
        check(detected.kind == AvatarKind::Humanoid && detected.ready() &&
                  detected.bone("hips") == 1 && detected.bone("leftUpperArm") == 4 &&
                  detected.bone("leftLowerArm") == 6 && detected.bone("rightFoot") == 17 &&
                  detected.joint(6)->evidence == BoneEvidence::Geometry &&
                  detected.joint(6)->confidence() == 60,
              "anonymous hierarchy");
        s.names.clear();
        auto declared = Avatar::detect(s, {{"leftUpperLeg", 15}});
        check(declared.ready() && declared.bone("leftHand") == 14, "explicit side wins");
        s.bindPose[5].position.x = -.8f * units;
        s.bindPose[6].position.x = -.4f * units;
        s.bindPose[7].position.x = -.8f * units;
        check(!Avatar::detect(s, {}, {}, AvatarKind::Humanoid).ready(), "two elbow candidates");
    }
    auto s = humanoid(1);
    auto a = Avatar::detect(s);
    AvatarTransfer transfer;
    AvatarScratch work;
    work.resize(s, s);
    Pose p, q;
    p.reset_to_bind_pose(s);
    q.resize(s.bone_count());
    p.local[6].rotation = math::FromAxisAngle({1, 0, 0}, 1);
    check(update_model_matrices(s, p) && transfer.bind(s, a, s, a) && transfer.apply(p, q, work) &&
              std::abs(q.local[5].rotation.x - std::sin(.25f)) < 1.e-5f &&
              std::abs(q.model[7].m[5] - p.model[7].m[5]) < 1.e-5f,
          "twist distribution");
    AnimationClip clip(s.bone_count()), out;
    clip.set_duration(1);
    clip.track(6).rotations = {{0, {}}, {1, p.local[6].rotation}};
    check(transfer.bake(clip, out) && out.track(5).rotations.size() > 1, "baked twist");
    auto target = a;
    target.limits = {{6, {0, 0, 0}, {.1f, 0, 0}}};
    check(transfer.bind(s, a, s, target) && transfer.apply(p, q, work) &&
              std::abs(q.local[6].rotation.x - std::sin(.05f)) < 1.e-5f,
          "retarget limit");
    a.reference.resize(s.bone_count());
    a.reference[6] = p.local[6].rotation;
    check(transfer.bind(s, a, s, target) && transfer.apply(p, q, work) &&
              std::abs(q.local[6].rotation.x) < 1.e-5f,
          "reference calibration");
    a.reference.pop_back();
    check(!transfer.bind(s, a, s, target), "invalid calibration");
}
void test_plant() {
    using namespace math;
    for (float scale : {.001f, 1.f, 1000.f}) {
        auto src = humanoid(1), dst = humanoid(scale, true);
        // Insert a rotated twist bone between the thigh and shin.
        dst.parents.insert(dst.parents.begin() + 9, 8);
        for (size_t i = 10; i < dst.parents.size(); ++i)
            if (dst.parents[i] >= 9)
                ++dst.parents[i];
        dst.parents[10] = 9;
        dst.names.insert(dst.names.begin() + 9, "thigh_twist");
        auto twist = FromAxisAngle({0, 1, 0}, .6f);
        dst.bindPose.insert(dst.bindPose.begin() + 9, Transform{{0, -.25f * scale, 0}, twist});
        dst.bindPose[10].position.y = -.75f * scale;
        dst.inverseBindMatrices.push_back(Mat4::Identity());
        auto a = Avatar::detect(src), b = Avatar::detect(dst);
        FootPlantSolver solver;
        check(solver.bind(src, a, dst, b), "plant setup");
        Pose x, y;
        x.reset_to_bind_pose(src);
        y.reset_to_bind_pose(dst);
        auto foot = b.bone("leftFoot");
        auto at = [&] { return TransformPoint(y.model[foot], {}); };
        auto point = at();
        auto axis = TransformVector(y.model[foot], {1, 0, 0});
        FootPlantState state;
        check(solver.apply(x, y, 0, state) && state.feet[0].planted, "plant start");
        y.reset_to_bind_pose(dst);
        y.local[1].position.x += scale * .22f;
        check(update_model_matrices(dst, y) && solver.apply(x, y, .1f, state), "solve plant");
        check(Length(at() - point) < scale * 1e-4f && state.hipDrop > 0 &&
                  state.feet[1].error < scale * 1e-4f,
              "no drift");
        check(Length(TransformVector(y.model[foot], {1, 0, 0}) - axis) < 1e-4f &&
                  std::abs(Dot(y.local[9].rotation, twist) - 1) < 1e-5f,
              "preserve ankle and helper");
        x.local[1].position.y += .2f;
        y.reset_to_bind_pose(dst);
        check(update_model_matrices(src, x) && solver.apply(x, y, .2f, state) &&
                  !state.feet[0].planted && state.feet[0].weight == 0,
              "release on lift");
        x.reset_to_bind_pose(src);
        y.local[1].position.x += scale * .4f;
        check(update_model_matrices(dst, y) && solver.apply(x, y, .01f, state) &&
                  Length(at() - state.feet[0].anchor) < scale * .0001f,
              "seek resets anchors");
        x.local[1].position.z += .2f;
        check(update_model_matrices(src, x) && solver.apply(x, y, .11f, state) &&
                  !state.feet[1].planted,
              "release on speed");
        check(solver.apply(x, y, .11f, state) && !state.feet[1].planted, "pause does not replant");
        FootPlantSettings manual;
        manual.contact = {FootContact::Plant, FootContact::Release};
        manual.groundOffset = scale * .05f;
        y.reset_to_bind_pose(dst);
        check(solver.apply(x, y, 1, state, manual) && state.feet[0].planted &&
                  !state.feet[1].planted && std::abs(at().y - manual.groundOffset) < scale * .0002f,
              "explicit plant on step");
        y.reset_to_bind_pose(dst);
        manual.groundOffset = scale * .08f;
        check(solver.apply(x, y, 1.05f, state, manual) &&
                  std::abs(at().y - manual.groundOffset) < scale * .0002f,
              "support height changed");
        auto prev = at();
        manual.contactHeight = NAN;
        check(!solver.apply(x, y, 1.1f, state, manual) && Length(at() - prev) == 0 &&
                  state.time == 1.05f,
              "invalid parameter");
        check(!solver.apply(x, y, INFINITY, state) && !solver.apply(x, x, 1, state),
              "invalid time or alias");
        y.local[8].scale.x = 0;
        check(!solver.apply(x, y, 1.2f, state), "unsupported leg scale");
        state.reset();
        check(state.time < 0 && state.feet[0].weight == 0, "explicit reset");
        AvatarTransfer retarget;
        check(retarget.bind(src, a, dst, b), "bake setup");
        AnimationClip in(src.bone_count()), out;
        in.set_duration(1);
        in.track(1).positions = {{0, {0, 2, 0}}, {1, {.08f, 2, 0}}};
        check(retarget.bake(in, out, 30,
                            [&](const Pose &raw, Pose &target, float time) {
                                return solver.apply(raw, target, time, state);
                            }) &&
                  out.valid_for(dst),
              "filtered bake");
        Animator animator(dst);
        check(animator.set_clip(&out), "baked clip");
        animator.seek(.6f);
        check(Length(TransformPoint(animator.pose().model[foot], {}) - point) < scale * .0002f,
              "baked anchor");
        check(!retarget.bake(in, out, 30, [](auto &, auto &, float) { return false; }) &&
                  out.valid_for(dst),
              "abort bake");
    }
}
void test_fabrik() {
    using namespace math;
    for (float scale : {.001f, 1.f, 1000.f}) {
        auto s = humanoid(scale);
        Pose p, scratch;
        p.reset_to_bind_pose(s);
        scratch.resize(s.bone_count());
        IkResult r;
        auto point = [&](BoneIndex id) { return TransformPoint(p.model[id], {}); };
        auto anchor = point(4);
        check(solve_fabrik_ik(s, p, 4, 7, anchor + Vec3{-scale, 0, 0}, {}, r, 64) && r.reached,
              "fold a straight chain");
        check(Length(point(4) - anchor) < scale * .0001f &&
                  std::abs(Length(point(7) - point(6)) - scale) < scale * 1.e-4f,
              "preserve segment");
        p.reset_to_bind_pose(s);
        auto far = anchor + Vec3{0, 5 * scale, 0};
        check(solve_fabrik_ik(s, p, 4, 7, far, {}, r) && !r.reached &&
                  std::abs(r.error - 3 * scale) < scale * .0001f,
              "unreachable projection");
        p.reset_to_bind_pose(s);
        JointLimit lock{4, {}, {}};
        check(solve_fabrik_ik(s, p, 4, 7, far, {&lock, 1}, r) &&
                  std::abs(p.local[4].rotation.w - 1) < 1.e-5f,
              "fabrik limit");
        p.reset_to_bind_pose(s);
        auto left = point(4) + Vec3{-scale, .7f * scale, 0},
             right = point(11) + Vec3{scale, .7f * scale, 0};
        IkGoal goals[] = {{4, 7, left, 1}, {11, 14, right, .5f}};
        auto weighted = Lerp(point(14), right, .5f);
        IkResult results[2];
        check(solve_ik_goals(s, p, scratch, {goals, 2}, {}, {results, 2}) && results[0].reached &&
                  results[1].reached && Length(point(7) - left) < scale * .0003f &&
                  Length(point(14) - weighted) < scale * .0003f,
              "multi goal");
        auto before = point(7);
        goals[1].target.y = NAN;
        check(!solve_ik_goals(s, p, scratch, {goals, 2}, {}, {results, 2}) &&
                  Length(point(7) - before) == 0,
              "atomic reject");
        check(!solve_fabrik_ik(s, p, 4, 10, left, {}, r) &&
                  !solve_fabrik_ik(s, p, 4, 7, {0, NAN, 0}, {}, r),
              "invalid chain");
        s.bindPose[5].position = {};
        p.reset_to_bind_pose(s);
        check(!solve_fabrik_ik(s, p, 4, 7, left, {}, r), "collapsed link");
    }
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

} // namespace
int main() {
    try {
        test_transfer();
        geometry_and_twist();
        test_keys();
        test_ik();
        test_fabrik();
        test_plant();
    } catch (const std::exception &e) {
        std::cerr << e.what() << std::endl;
        return 1;
    }
    return 0;
}
