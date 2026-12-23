#include "VrmPreview.h"
#include "shinkou/animation/Avatar.h"
#include "shinkou/animation/FootPlant.h"
#include "shinkou/data/Json.h"
#include "shinkou/editor/AssetPreview.h"
#include "shinkou/editor/EditorModelPreview.h"
#include "shinkou/vrm/Humanoid.h"
#include <iostream>
#include <fstream>
#include "shinkou/animation/AnimationAsset.h"
#include <stdexcept>
using namespace shinkou;
using namespace shinkou::animation;
namespace {
void check(bool ok, const char *why) {
    if (!ok)
        throw std::runtime_error(why);
}
std::vector<std::uint8_t> motion(std::string extension) {
    // Source node IDs intentionally differ from topologically sorted bone IDs.
    std::string json = R"({
        "asset":{"version":"2.0"},"buffers":[{"byteLength":40}],
        "bufferViews":[{"buffer":0,"byteOffset":0,"byteLength":8},{"buffer":0,"byteOffset":8,"byteLength":32}],
        "accessors":[{"bufferView":0,"componentType":5126,"count":2,"type":"SCALAR"},
                     {"bufferView":1,"componentType":5126,"count":2,"type":"VEC4"}],
        "nodes":[{"name":"Child","translation":[0,1,0]},{"name":"Base","children":[0]}],
        "animations":[{"samplers":[{"input":0,"output":1}],"channels":[{"sampler":0,"target":{"node":1,"path":"rotation"}}]}],
        "extensions":{)" +
                       extension + "}}";
    while (json.size() % 4)
        json += ' ';
    std::vector<std::uint8_t> bytes;
    auto word = [&](std::uint32_t value) {
        for (int k = 0; k < 4; ++k)
            bytes.push_back(std::uint8_t(value >> (k * 8)));
    };
    word(0x46546c67);
    word(2);
    word(std::uint32_t(json.size() + 68));
    word(std::uint32_t(json.size()));
    word(0x4e4f534a);
    bytes.insert(bytes.end(), json.begin(), json.end());
    word(40);
    word(0x004e4942);
    for (auto v : {0, 1, 0, 0, 0, 1, 0, 1, 0, 0})
        word(v ? 0x3f800000u : 0u);
    return bytes;
}
void test_provider() {
    using namespace editor;
    FileSystemService files(std::filesystem::current_path());
    const std::string extension =
        R"("VRMC_vrm_animation":{"humanoid":{"humanBones":{"hips":{"node":1}}}})";
    auto load = [&](std::string extra, const char *path) {
        auto bytes = motion(std::move(extra));
        return load_editor_gltf_preview_bytes(files, path, bytes, 52, 112);
    };
    check(AssetPreviewCatalog::classify("assets/test.vrm") != AssetPreviewKind::Model &&
              !load(extension, "assets/test.vrma").snapshot,
          "no implicit registration");
    auto base = load(extension, "assets/test.glb");
    check(base.snapshot && base.snapshot->humanoidBones.empty(), "plain GLB before install");
    check(vrm::install_preview() && vrm::install_preview(), "install");
    check(AssetPreviewCatalog::classify("assets/test.VRM") == AssetPreviewKind::Model, "classify");
    auto vrma = load(extension, "assets/test.vrma");
    if (!vrma.snapshot)
        throw std::runtime_error(vrma.error);
    check(vrma.snapshot->valid() && vrma.snapshot->skeletonOnly &&
              vrma.snapshot->humanoidBones.size() == 1 &&
              vrma.snapshot->humanoidBones.front().first == "hips" &&
              vrma.snapshot->humanoidBones.front().second == 0 &&
              vrma.snapshot->animationCount == 1,
          "VRMA");
    auto old = load(R"("VRM":{"humanoid":{"humanBones":[{"bone":"leftThumbProximal","node":0}]}})",
                    "assets/test.vrm");
    check(old.snapshot && old.snapshot->neutralMaterial &&
              old.snapshot->humanoidBones.size() == 1 &&
              old.snapshot->humanoidBones.front().first == "leftThumbMetacarpal",
          "legacy thumb");
    check(!load(R"("VRMC_vrm":{"humanoid":{"humanBones":{"hips":{"node":7}}}})", "assets/test.vrm")
               .snapshot,
          "out of range");
    check(!load(R"("VRMC_vrm":{"humanoid":{"humanBones":{"hips":{"node":1},"spine":{"node":1}}}})",
                "assets/test.vrm")
               .snapshot,
          "duplicate node");
    check(
        !load(R"("VRMC_vrm":{"humanoid":{"humanBones":{"hips":{"node":0.5}}}})", "assets/test.vrm")
             .snapshot,
        "fractional node");
}
void real(int argc, char **argv) {
    if (argc < 2)
        return;
    editor::FileSystemService files(std::filesystem::u8path(argv[1]));
    std::shared_ptr<const editor::EditorModelPreviewSnapshot> src;
    const bool exporting = argc > 3 && std::string_view(argv[2]) == "--export";
    for (int i = exporting ? 3 : 2; i < argc; ++i) {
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
        FootPlantSolver solver;
        FootPlantState state;
        check(solver.bind(*src->animationSkeleton, Avatar::detect(*src->animationSkeleton),
                          *s.animationSkeleton, profile),
              "contact calibration");
        check(map.bake(*(*src->animations)[0].cpuClip, out, 60,
                       [&](const Pose &in, Pose &result, float time) {
                           return solver.apply(in, result, time, state);
                       }),
              "contact bake");
        if (exporting) {
            AvatarProfile settings;
            settings.declarations = s.humanoidBones;
            std::ofstream file(std::filesystem::u8path(argv[1]) /
                                   ("motion-" + std::to_string(i) + ".sanm"),
                               std::ios::binary);
            AnimationSource source{s.animationSkeleton, std::make_shared<AnimationClip>(out),
                                   std::move(settings), {}};
            AnimationAsset asset;
            check(source.import(asset) &&
                      write_animation(file, asset.skeleton, asset.clip, asset.profile),
                  "export motion");
        }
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
        test_provider();
        real(argc, argv);
    } catch (const std::exception &e) {
        std::cerr << e.what() << std::endl;
        return 1;
    }
    return 0;
}
