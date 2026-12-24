#include "Locomotion.h"
#include "shinkou/animation/Avatar.h"
#include "shinkou/editor/AssetPreview.h"
#include "shinkou/editor/EditorModelPreview.h"
#include <cmath>
#include <stdexcept>
#include <ufbx.h>
#include <unordered_map>
namespace shinkou::locomotion {
using namespace animation;
namespace {
using RestPose = std::unordered_map<std::string, math::Transform>;
// Each motion FBX stores a different first frame as the default pose.
// Use only the neutral joints of Anbi_skin. Ignore geometry and external links.
RestPose rest_pose(const editor::FileSystemService &files) {
    std::string bytes, error;
    bool truncated = false;
    if (!files.read_text_limited("Anbi_skin.FBX", 128u << 20, bytes, &truncated, &error) ||
        truncated)
        throw std::runtime_error("Cannot read Anbi_skin.FBX: " + error);
    ufbx_load_opts opts{};
    opts.file_format = UFBX_FILE_FORMAT_FBX;
    opts.target_axes = ufbx_axes_left_handed_y_up;
    opts.target_unit_meters = 1;
    opts.ignore_geometry = opts.ignore_embedded = true;
    opts.load_external_files = false;
    opts.temp_allocator.memory_limit = opts.result_allocator.memory_limit = 256u << 20;
    std::unique_ptr<ufbx_scene, decltype(&ufbx_free_scene)> scene(
        ufbx_load_memory(bytes.data(), bytes.size(), &opts, nullptr), ufbx_free_scene);
    if (!scene)
        throw std::runtime_error("Invalid Anbi_skin.FBX");
    RestPose rest;
    for (auto *node : scene->nodes) {
        const auto &t = node->local_transform;
        auto v = t.translation;
        auto q = t.rotation;
        auto s = t.scale;
        rest.emplace(std::string(node->name.data, node->name.length),
                     math::Transform{{float(v.x), float(v.y), float(v.z)},
                                     {float(q.x), float(q.y), float(q.z), float(q.w)},
                                     {float(s.x), float(s.y), float(s.z)}});
    }
    return rest;
}
BoneIndex require(const Skeleton &rig, const char *name) {
    auto id = rig.find_bone(name);
    if (id == InvalidBone)
        throw std::runtime_error(std::string("Missing joint ") + name);
    return id;
}
AnimationClip convert(const editor::EditorModelPreviewSnapshot &asset, const RestPose &rest,
                      const Skeleton &dst, const Avatar &target, BoneIndex root, Action action) {
    const std::string name = info(action).file;
    const auto &source = *asset.animationSkeleton;
    const auto &input = *asset.animations->front().cpuClip;
    if (!(input.duration() > 0 && input.duration() < 30))
        throw std::runtime_error("Invalid duration of " + name);
    Skeleton neutral = source;
    for (size_t i = 0; i < source.bone_count(); ++i) {
        const auto it = rest.find(source.names[i]);
        if (it != rest.end() && !source.names[i].empty())
            neutral.bindPose[i] = it->second;
    }
    // knee_L and knee_R are side branches. Calf is on the foot chain.
    const auto from = Avatar::detect(neutral, {},
                                     {{"leftLowerLeg", require(source, "Bip001 L Calf")},
                                      {"rightLowerLeg", require(source, "Bip001 R Calf")}},
                                     AvatarKind::Humanoid);
    const auto marker = require(source, "Root");
    const auto lower = target.bone("hips"), waist = require(dst, u8"腰");
    AvatarTransfer transfer;
    Animator sampler(source);
    if (!from.ready() || !target.ready() || dst.parents[lower] != waist ||
        !sampler.set_clip(&input) || !transfer.bind(neutral, from, dst, target))
        throw std::runtime_error("Humanoid binding failed for " + name);
    AvatarScratch scratch;
    scratch.resize(source, dst);
    Pose pose;
    pose.resize(dst.bone_count());
    AnimationClip result(dst.bone_count());
    // These 60 Hz exports include the first sample of a padded tail. Keeping
    // that extra tick stalls the root and both feet once per stride.
    const int frames =
        int(std::lround(input.duration() * 60.f)) - (action == Action::Shake ? 0 : 1);
    if (frames < 1)
        throw std::runtime_error("Empty motion " + name);
    result.set_duration(float(frames) / 60.f);
    result.set_name(name);
    const auto origin = math::TransformPoint(sampler.pose().model[marker], {});
    auto yaw = [](const math::Mat4 &m) { return std::atan2(m(0, 2), m(2, 2)); };
    float previous = yaw(sampler.pose().model[marker]), angle = 0;
    for (int frame = 0; frame <= frames; ++frame) {
        const float time = float(frame) / 60;
        sampler.seek(time);
        auto &in = sampler.pose();
        // The marker is a sibling of Bip001. Combo segments start at nonzero
        // coordinates: subtract the absolute marker, accumulate only the delta.
        const auto &markerMatrix = in.model[marker];
        const auto point = math::TransformPoint(markerMatrix, {});
        auto travel = point - origin;
        travel.y = 0;
        auto &hip = in.model[from.bone("hips")];
        math::Vec3 localHip{hip(0, 3) - point.x, hip(1, 3), hip(2, 3) - point.z};
        if (turning(action)) {
            // Keep travel in clip-entry space. Remove the authored half turn
            // before retargeting so the actor can retain it into the next clip.
            const auto facing = yaw(markerMatrix);
            angle += std::remainder(facing - previous, math::TwoPi);
            previous = facing;
            result.track(root).rotations.push_back({time, math::FromAxisAngle({0, 1, 0}, angle)});
            const auto inverse = math::FromAxisAngle({0, 1, 0}, -angle);
            for (size_t j = 0; j < source.bone_count(); ++j)
                if (source.parents[j] == InvalidBone)
                    in.local[j].rotation = inverse * in.local[j].rotation;
            localHip = math::Rotate(inverse, localHip);
        }
        // AvatarTransfer reads local rotations and the model-space hips position.
        hip(0, 3) = localHip.x;
        hip(2, 3) = localHip.z;
        if (!transfer.apply(in, pose, scratch))
            throw std::runtime_error("Invalid pose in " + name);
        // PMX torso and legs share the waist. Translate it once and keep
        // independent rotations on the upper and lower branches.
        auto shift = pose.local[lower].position - dst.bindPose[lower].position;
        result.track(waist).positions.push_back({time, dst.bindPose[waist].position + shift});
        result.track(root).positions.push_back(
            {time, dst.bindPose[root].position + travel * transfer.translation_scale()});
        for (size_t i = 0; i < dst.bone_count(); ++i) {
            if (i == root)
                continue;
            auto &track = result.track(i);
            auto q = pose.local[i].rotation;
            if (track.rotations.empty() && math::LengthSquared(q - math::Quat{}) == 0)
                continue;
            if (track.rotations.empty() && frame)
                track.rotations.push_back({float(frame - 1) / 60.f, {}});
            track.rotations.push_back({time, q});
        }
    }
    result.compact_constant_keys();
    if (!result.valid_for(dst))
        throw std::runtime_error("Conversion failed for " + name);
    return result;
}
} // namespace
Motions import_anbi(const std::filesystem::path &path, std::shared_ptr<const Skeleton> rig) {
    if (!rig)
        throw std::runtime_error("Cannot bind PMX model");
    const auto &dst = *rig;
    Motions result;
    result.rig = std::move(rig);
    result.root = require(dst, u8"全ての親");
    const auto target = Avatar::detect(dst, {},
                                       {{"hips", require(dst, u8"下半身")},
                                        {"chest", require(dst, u8"上半身3")},
                                        {"upperChest", require(dst, u8"上半身2")}},
                                       AvatarKind::Humanoid);
    editor::FileSystemService files(path);
    const auto rest = rest_pose(files);
    for (size_t i = 0; i < Actions.size(); ++i) {
        const std::string file = std::string("Anbi_") + Actions[i].file + ".FBX";
        // Reuse the engine CPU importer. No editor or GPU is opened.
        auto data = editor::load_editor_model_preview(files, file, 1, i + 1);
        auto &s = data.snapshot;
        if (!s || !s->animationSkeleton || !s->animations || s->animations->empty() ||
            !s->animations->front().cpuClip)
            throw std::runtime_error("Cannot import " + file + ": " + data.error);
        result.clips[i] = convert(*s, rest, dst, target, result.root, Action(i));
    }
    return result;
}
} // namespace shinkou::locomotion
