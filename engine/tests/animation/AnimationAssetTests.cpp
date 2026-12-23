#include "shinkou/animation/AnimationAsset.h"
#include "shinkou/animation/AnimationLayers.h"
#include "shinkou/animation/AnimationEcs.h"
#include "shinkou/animation/AnimationOptimization.h"
#include "shinkou/animation/AnimationStream.h"
#include "shinkou/animation/RigTake.h"
#include "shinkou/editor/AssetPreview.h"
#include "shinkou/editor/EditorModelPreview.h"
#include <chrono>
#include <cmath>
#include <fstream>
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
AnimationAsset fixture() {
    AnimationAsset a;
    auto &s = a.skeleton;
    s.names = {"Root", "脚"};
    s.parents = {InvalidBone, 0};
    s.inverseBindMatrices.resize(2, math::Mat4::Identity());
    s.inverseBindMatrices[1].m[13] = -2;
    s.bindPose.resize(2);
    s.bindPose[1].position.y = 2;
    a.profile = {AvatarKind::Generic, {}, {{"foot", 1}}, {{1, {-1, 0, 0}, {1, 0, 0}}}};
    auto &c = a.clip;
    c.resize_tracks(2);
    c.set_duration(2);
    c.set_name("Run");
    c.events = {{1, 7, 10}, {1, 9, 5}};
    c.track(0).positions = {{0, {}}, {2, {4, 0, 0}}};
    auto &t = c.track(1);
    t.rotations = {{0, {}}, {1, math::FromAxisAngle({1, 0, 0}, .4f)}, {2, {}}};
    t.rotationInterpolation = Interpolation::CubicSpline;
    t.rotationTangents.resize(3);
    t.rotationTangents[1].out.y = .27f;
    c.curves.push_back({"weight", {{0, 0}, {.1f, 1}, {1, 0}, {2, 1}}, Interpolation::Step, {}});
    return a;
}
void optimize() {
    auto a = fixture();
    auto &t = a.clip.track(1);
    t.rotations.clear();
    t.rotationTangents.clear();
    t.rotationInterpolation = Interpolation::Linear;
    a.clip.curves.push_back({"linear", {}, Interpolation::Linear, {}});
    for (int i = 0; i <= 1024; ++i) {
        auto time = i / 512.f;
        t.positions.push_back({time, {time, 0, time * time}});
        auto q = math::FromAxisAngle({0, 0, 1}, std::sin(3 * time));
        t.rotations.push_back({time, i % 2 ? -q : q});
        t.scales.push_back({time, {1, time, 1}});
        a.clip.curves.back().keys.push_back({time, 2 * time});
    }
    KeyReduction report;
    AnimationClip out;
    check(reduce_keys(a.skeleton, a.clip, {.001f, .001f, .001f, .00001f}, out, report) &&
              report.removed > 3500 && report.rotationError <= .001f &&
              out.curves[0].keys.size() == 4 && out.track(0).positions.size() == 2 &&
              out.events[0].id == 7,
          "offline reduction");
    for (auto &key : t.rotations) {
        auto sample = out.sample_local(a.skeleton, 1, key.time);
        auto original = a.clip.sample_local(a.skeleton, 1, key.time);
        auto q =
            math::Dot(sample.rotation, original.rotation) < 0 ? -sample.rotation : sample.rotation;
        check(math::LengthSquared(q - original.rotation) <= .000502f * .000502f &&
                  math::Length(sample.position - original.position) <= .001002f &&
                  math::Length(sample.scale - original.scale) <= .001002f &&
                  std::abs(out.sample_curve(1, key.time) - key.time * 2) < .000011f,
              "compression bounds");
    }
    auto count = report.removed;
    check(!reduce_keys(a.skeleton, a.clip, {NAN}, out, report) && report.removed == count,
          "invalid tolerance");
    a = fixture();
    check(reduce_keys(a.skeleton, a.clip, {1, 1, 1, 1}, out, report) &&
              out.track(1).rotationTangents.size() == 3 &&
              out.track(1).rotationTangents[1].out.y == .27f,
          "preserve cubic");
}
void matrices() {
    Skeleton s;
    Pose p;
    std::vector<math::Mat4> reference;
    for (unsigned i = 0; i < 257; ++i) {
        s.parents.push_back(i ? BoneIndex((i - 1) / 2) : InvalidBone);
        math::Transform t;
        t.scale = {i % 3 ? .8f : -.5f, i % 4 ? .2f : 1.2f, 1.4f};
        t.position = {std::sin(i * .1f), float(i) / 100.f, -1.f};
        t.rotation = math::FromEulerXYZ({i * .013f, i * .34f, i * .012f});
        s.bindPose.push_back(t);
        s.inverseBindMatrices.push_back(math::Mat4::Identity());
        auto local = math::TransformMatrix(t);
        reference.push_back(i ? reference[s.parents[i]] * local : local);
    }
    p.reset_to_bind_pose(s);
    for (size_t i = 0; i < reference.size(); ++i)
        for (int j = 0; j < 16; ++j) {
            auto x = reference[i].m[j];
            check(std::abs(x - p.model[i].m[j]) < .00001f * (1 + std::abs(x)),
                  "matrix scalar oracle");
        }
}
void preview() {
    namespace fs = std::filesystem;
    auto a = fixture();
    auto folder = fs::temp_directory_path() /
                  ("native-take-" +
                   std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    check(fs::create_directory(folder), "scratch");
    editor::FileSystemService files(folder);
    std::ostringstream bytes, rig;
    check(editor::AssetPreviewCatalog::classify(fs::path("clip.sanm")) ==
                  editor::AssetPreviewKind::Model &&
              write_animation(bytes, a.skeleton, a.clip, a.profile) &&
              write_skeleton(rig, a.skeleton) &&
              files.write_text_atomic("clip.sanm", bytes.str()) &&
              files.write_text_atomic("base.skel", rig.str()),
          "save preview");
    auto result = editor::load_editor_model_preview(files, "clip.sanm", 1, 9);
    auto rest = editor::load_editor_model_preview(files, "base.skel", 2, 10);
    fs::remove(folder / "clip.sanm");
    fs::remove(folder / "base.skel");
    fs::remove(folder);
    check(result.snapshot && result.snapshot->valid() && result.snapshot->animationCount == 1 &&
              result.snapshot->avatarProfile->limits.size() == 1 && rest.snapshot &&
              rest.snapshot->valid() && !rest.snapshot->animationCount,
          "standalone preview");
}
void runtime() {
    auto a = fixture();
    auto yaw = math::FromAxisAngle({0, 1, 0}, math::HalfPi),
         tilt = math::FromAxisAngle({1, 0, 0}, .3f);
    a.clip.track(0).positions.back().value.y = 2;
    a.clip.track(0).rotations = {{0, {}}, {2, yaw * tilt}};
    auto shared = AnimationResource::publish(a);
    std::weak_ptr<const AnimationResource> lifetime = shared;
    Animator one, two;
    check(one.bind_resource(shared) && two.bind_resource(shared) && one.clip() == two.clip() &&
              one.pose().local.data() != two.pose().local.data(),
          "shared immutable");
    auto *storage = one.pose().local.data();
    one.pause();
    one.set_speed(-1);
    check(one.bind_resource(shared) && one.playing() && storage == one.pose().local.data(),
          "reuse pose");
    check(one.set_root_motion(0, {true, false, true, RootRotation::Yaw}), "yaw mode");
    one.set_playback_mode(PlaybackMode::Once);
    one.update(2);
    check(std::abs(one.root_motion().translation.x - 4) < .0001f &&
              one.root_motion().translation.y == 0 && one.pose().local[0].position.y == 2 &&
              math::LengthSquared(one.pose().local[0].rotation - tilt) < 1.e-9f &&
              math::LengthSquared(one.root_motion().rotation - yaw) < 1.e-9f && two.time() == 0,
          "yaw/vertical split");
    check(two.set_root_motion(0, {true, false, false, RootRotation::None}), "translate only");
    two.set_speed(-1);
    two.update(4);
    check(std::abs(two.root_motion().translation.x + 8) < 1.e-4f &&
              two.root_motion().rotation.w == 1,
          "reverse cycles");
    one.release();
    two.release();
    check(!one.clip() && !one.skeleton() && one.pose().local.empty(), "detach");
    {
        jobs::JobSystem jobs(2);
        World world;
        world.set_job_system(&jobs);
        auto &system = world.add_ecs_system<AnimationEcsSystem>(true, 4);
        std::vector<Entity> instances;
        for (int i = 0; i < 128; ++i) {
            auto entity = world.create_object("clone", ObjectStorage::Ecs).ecs_entity();
            check(system.bind_resource(entity, shared), "bind ecs");
            instances.push_back(entity);
        }
        shared.reset();
        world.update(.25f);
        for (auto entity : instances)
            check(system.read(entity) && system.read(entity)->time() == .25f &&
                      system.read(entity)->pose().local[0].position.x == .5f,
                  "parallel fleet");
        check(!lifetime.expired(), "owner");
    }
    check(lifetime.expired(), "release last instance");
    a.skeleton.parents[1] = 1;
    check(!AnimationResource::publish(std::move(a)), "invalid publication");
}
void codec() {
    auto a = fixture();
    AnimationSource source{std::make_shared<Skeleton>(a.skeleton),
                           std::make_shared<AnimationClip>(a.clip),
                           a.profile,
                           {}};
    AnimationAsset imported;
    check(source.import(imported) && imported.valid(), "import");
    source.sample = [](float) -> const Pose * { return nullptr; };
    check(!source.import(imported) && imported.clip.name() == "Run", "atomic import");
    std::stringstream rig, avatar, legacy;
    check(write_skeleton(rig, a.skeleton) && write_avatar(avatar, a.skeleton, a.profile),
          "write resources");
    Skeleton s;
    AvatarProfile p;
    check(read_skeleton(rig, s) && s.names == a.skeleton.names &&
              s.inverseBindMatrices[1].m[13] == -2 && read_avatar(avatar, s, p) &&
              p.resolve(s).bone("foot") == 1 && p.limits[0].maximum.x == 1,
          "read resources");
    s.names[0] = "renamed";
    avatar.clear();
    avatar.seekg(0);
    check(!read_avatar(avatar, s, p) && p.overrides.size() == 1, "profile signature");
    check(bake_animation(legacy, a.skeleton, a.clip, .2f), "legacy write");
    AnimationStream reader;
    AnimationClip old;
    check(!reader.open(legacy) && reader.open(legacy, a.skeleton) && !reader.profile() &&
              reader.read_take(legacy, old),
          "legacy rig");
    for (float step : {.1f, .125f, .33f, 1.f, 3.f}) {
        std::stringstream file;
        check(write_animation(file, a.skeleton, a.clip, a.profile, step), "write");
        AnimationAsset b;
        check(read_animation(file, b) && b.valid() && b.clip.events[1].id == 9 &&
                  b.clip.curves[0].keys.size() == 4 &&
                  b.clip.track(1).rotationTangents.size() == 3 &&
                  b.clip.track(1).rotationTangents[1].out.y == .27f &&
                  b.profile.overrides == p.overrides,
              "page seam");
        check(!reader.open(file, s) && reader.open(file) && reader.profile(), "owned stream");
        Animator player(*reader.skeleton());
        check(player.set_clip(reader.timeline()), "timeline");
        for (int k = 0; k <= 100; ++k) {
            float t = k * .02f;
            player.seek(t);
            AnimationPage page;
            check(reader.load(file, t, page) && page.evaluate(player) &&
                      math::LengthSquared(player.pose().local[1].rotation -
                                          a.clip.sample_local(a.skeleton, 1, t).rotation) <
                          1.e-9f &&
                      page.sample_curve(0, t) == a.clip.sample_curve(0, t),
                  "stream playback");
        }
        auto bytes = file.str();
        for (size_t offset :
             {size_t(0), size_t(4), size_t(29), bytes.size() - 16, bytes.size() - 1}) {
            auto bad = bytes;
            bad[offset] ^= 1;
            std::istringstream in(bad);
            b.clip.set_name("keep");
            check(!read_animation(in, b) && b.clip.name() == "keep", "corruption changed output");
        }
        std::istringstream cut(bytes.substr(0, bytes.size() - 1));
        check(!read_animation(cut, b), "truncation");
    }
    auto stream = std::make_unique<std::stringstream>();
    auto calibrated = a.profile;
    calibrated.kind = AvatarKind::Humanoid;
    calibrated.reference.resize(2);
    calibrated.reference[1] = math::FromAxisAngle({1, 0, 0}, .7f);
    std::stringstream ref;
    check(write_animation(ref, a.skeleton, a.clip, calibrated), "write reference");
    auto resource = AnimationResource::load(ref);
    check(resource && resource->asset().profile.reference[1].x == calibrated.reference[1].x,
          "read reference");
    check(write_animation(*stream, a.skeleton, a.clip, a.profile, .25f), "cache input");
    auto cache = AnimationPageCache::open(std::move(stream));
    check(cache && cache->skeleton().names == a.skeleton.names && cache->stream().page_count() == 8,
          "owned cache");
    p.limits[0].maximum.x = -2;
    check(!p.valid_for(a.skeleton), "inverted limits");
    Pose pose;
    pose.reset_to_bind_pose(a.skeleton);
    AnimationClip captured;
    check(capture_animation(
              a.skeleton, a.clip,
              [&](float t) {
                  pose.local[1].scale.y = 1 + t;
                  return &pose;
              },
              captured) &&
              captured.track(1).scales.size() == 121 && captured.track(0).positions.size() == 1 &&
              captured.events.size() == 2,
          "capture");
    check(!capture_animation(
              a.skeleton, a.clip, [](float) -> const Pose * { return nullptr; }, captured) &&
              captured.events.size() == 2,
          "capture aborted");
}
using Snapshot = std::shared_ptr<const editor::EditorModelPreviewSnapshot>;
Snapshot external(const char *path) {
    auto file = std::filesystem::absolute(std::filesystem::u8path(path));
    editor::FileSystemService files(file.parent_path());
    auto result = editor::load_editor_model_preview(files, file.filename().u8string(), 1, 2);
    check(result.snapshot && result.snapshot->valid() && result.snapshot->skeletonOnly &&
              result.snapshot->avatarProfile,
          "native preview");
    auto &s = *result.snapshot->animationSkeleton;
    auto profile = result.snapshot->avatarProfile->resolve(s);
    auto clip = *result.snapshot->animations->front().cpuClip;
    Animator player(s);
    check(player.set_clip(&clip) && profile.ready(), "native playback");
    player.update(.2f);
    auto root = player.pose().local[0];
    player.release();
    check(edit_key(clip.track(0), 0, KeyAction::Insert, 0, 0, root, clip.duration()),
          "native edit");
    AvatarTransfer transfer;
    AnimationClip out;
    check(transfer.bind(s, profile, s, profile) && transfer.bake(clip, out) && out.valid_for(s),
          "native rebake");
    std::cout << path << " " << s.bone_count() << " bones, " << transfer.matched() << " mapped\n";
    return result.snapshot;
}
void cross_rigs(const std::vector<Snapshot> &files) {
    size_t count = 0;
    for (auto &source : files) {
        auto &s = *source->animationSkeleton;
        auto a = source->avatarProfile->resolve(s);
        Animator player(s);
        check(player.set_clip(source->animations->front().cpuClip.get()), "source player");
        for (auto &destination : files) {
            if (source == destination)
                continue;
            auto &d = *destination->animationSkeleton;
            auto b = destination->avatarProfile->resolve(d);
            AvatarTransfer transfer;
            AvatarScratch scratch;
            scratch.resize(s, d);
            Pose pose;
            pose.resize(d.bone_count());
            check(transfer.bind(s, a, d, b) && transfer.matched() >= 15, "cross bind");
            auto overlay = std::make_shared<AnimationClip>();
            check(transfer.bake(*player.clip(), *overlay, 24), "retarget layer");
            MotionLayer upper;
            upper.clip = overlay;
            check(upper.mask.select(d, b, BodyRegion::Upper) && upper.mask.at(b.bone("spine")) &&
                      !upper.mask.at(b.bone("hips")) && !upper.mask.at(b.bone("leftFoot")) &&
                      !upper.mask.at(b.bone("rightFoot")), "upper mask excludes locomotion");
            auto stack = AnimationLayers::compile(d, {upper});
            auto &base = *destination->animations->front().cpuClip;
            Animator mixed(d), lower(d), top(d);
            check(stack && mixed.set_clip(&base) && mixed.set_layers(stack) && lower.set_clip(&base)
                      && top.set_clip(overlay.get()), "mixed playback");
            for (unsigned n = 0; n <= 24; ++n) {
                auto time = base.duration() * n / 24.f;
                mixed.seek(time);
                lower.seek(time);
                top.seek(base.duration() > 0 ? time / base.duration() * overlay->duration() : 0);
                for (size_t i = 0; i < d.bone_count(); ++i) {
                    auto expected = lower.pose().local[i];
                    if (upper.mask.at(BoneIndex(i))) {
                        auto &channels = overlay->track(i);
                        auto &value = top.pose().local[i];
                        if (!channels.positions.empty())
                            expected.position = value.position;
                        if (!channels.rotations.empty())
                            expected.rotation = value.rotation;
                        if (!channels.scales.empty())
                            expected.scale = value.scale;
                    }
                    auto a = math::TransformMatrix(expected);
                    auto actual = math::TransformMatrix(mixed.pose().local[i]);
                    for (size_t j = 0; j < 16; ++j)
                        check(std::abs(actual.m[j] - a.m[j]) < 1e-5f * (1 + std::abs(a.m[j])),
                              "masked layer changed wrong joint or channel");
                }
                player.seek(player.clip()->duration() * n / 24.f);
                check(transfer.apply(player.pose(), pose, scratch), "cross apply");
                for (auto &m : pose.model)
                    for (auto v : m.m)
                        check(math::IsFinite(v), "non-finite cross pose");
            }
            ++count;
        }
    }
    if (count)
        std::cout << count << " directed rig pairs, 25 poses and upper-body masks per pair verified.\n";
}
} // namespace
int main(int argc, char **argv) try {
    codec();
    runtime();
    matrices();
    optimize();
    preview();
    std::vector<Snapshot> snapshots;
    for (int i = 1; i < argc; ++i)
        snapshots.push_back(external(argv[i]));
    cross_rigs(snapshots);
    return 0;
} catch (const std::exception &e) {
    std::cerr << e.what() << "\n";
    return 1;
}
