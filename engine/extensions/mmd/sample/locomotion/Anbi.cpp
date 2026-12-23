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
                      const Skeleton &dst, const Avatar &target, BoneIndex root,
                      const std::string &name) {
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
    result.set_duration(input.duration());
    result.set_name(name);
    const auto origin = math::TransformPoint(sampler.pose().model[marker], {});
    const unsigned count = unsigned(std::ceil(input.duration() * 60.f));
    for (unsigned frame = 0; frame <= count; ++frame) {
        const float time = input.duration() * (float(frame) / count);
        sampler.seek(time);
        auto &in = sampler.pose();
        // Root is a sibling of Bip001. Remove its trajectory in source space
        // so the reference frame correction cannot tilt travel into height.
        auto travel = math::TransformPoint(in.model[marker], {}) - origin;
        travel.y = 0;
        for (auto &matrix : in.model) {
            matrix(0, 3) -= travel.x;
            matrix(2, 3) -= travel.z;
        }
        if (!transfer.apply(in, pose, scratch))
            throw std::runtime_error("Invalid pose in " + name);
        // PMX torso and legs share the waist. Translate it once and keep
        // independent rotations on the upper and lower branches.
        auto shift = pose.local[lower].position - dst.bindPose[lower].position;
        result.track(waist).positions.push_back({time, dst.bindPose[waist].position + shift});
        result.track(root).positions.push_back(
            {time, dst.bindPose[root].position + travel * transfer.translation_scale()});
        for (size_t i = 0; i < dst.bone_count(); ++i) {
            auto &track = result.track(i);
            auto q = pose.local[i].rotation;
            if (track.rotations.empty() && math::LengthSquared(q - math::Quat{}) == 0)
                continue;
            if (track.rotations.empty() && frame)
                track.rotations.push_back({input.duration() * (float(frame - 1) / count), {}});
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
    for (size_t i = 0; i < Names.size(); ++i) {
        const std::string file = std::string("Anbi_") + Names[i] + ".FBX";
        // Reuse the engine CPU importer. No editor or GPU is opened.
        auto data = editor::load_editor_model_preview(files, file, 1, i + 1);
        auto &s = data.snapshot;
        if (!s || !s->animationSkeleton || !s->animations || s->animations->empty() ||
            !s->animations->front().cpuClip)
            throw std::runtime_error("Cannot import " + file + ": " + data.error);
        result.clips[i] = convert(*s, rest, dst, target, result.root, Names[i]);
    }
    return result;
}
} // namespace shinkou::locomotion
