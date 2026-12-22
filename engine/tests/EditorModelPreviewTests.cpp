#include "shinkou/editor/EditorModelPreview.h"

#include <atomic>
#include <cassert>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

static bool fbx_animation_preview_test(shinkou::editor::FileSystemService &files) {
    using namespace shinkou::editor;
    // The mesh and its animated parent both have nonzero rest translations.
    // The single take spans seconds [1,2] in FBX ticks.
    std::string source = R"(; FBX 7.4.0 project file
FBXHeaderExtension: {
 FBXHeaderVersion: 1003
 FBXVersion: 7400
}
GlobalSettings: {
 Version: 1000
 Properties70: { P: "UnitScaleFactor", "double", "Number", "",100 }
}
Objects: {
 Geometry: 1, "Geometry::Triangle", "Mesh" {
  Vertices: *9 { a: -1,0,0,1,0,0,0,2,0 }
  PolygonVertexIndex: *3 { a: 0,1,-3 }
 }
 Model: 2, "Model::Triangle", "Mesh" {
  Properties70: { P: "Lcl Translation", "Lcl Translation", "", "A",10,0,0 }
 }
 Model: 3, "Model::Parent", "Null" {
  Properties70: { P: "Lcl Translation", "Lcl Translation", "", "A",2,0,0 }
 }
 AnimationStack: 4, "AnimStack::Slide", "" {
  Properties70: {
   P: "LocalStart", "KTime", "Time", "",46186158000
   P: "LocalStop", "KTime", "Time", "",92372316000
  }
 }
 AnimationLayer: 5, "AnimLayer::BaseLayer", "" { }
 AnimationCurveNode: 6, "AnimCurveNode::T", "" {
  Properties70: {
   P: "d|X", "Number", "", "A",2
   P: "d|Y", "Number", "", "A",0
   P: "d|Z", "Number", "", "A",0
  }
 }
 AnimationCurve: 7, "AnimCurve::", "" {
  Default: 2
  KeyVer: 4008
  KeyTime: *2 { a: 46186158000,92372316000 }
  KeyValueFloat: *2 { a: 2,6 }
  KeyAttrFlags: *1 { a: 4 }
  KeyAttrDataFloat: *4 { a: 0,0,0,0 }
  KeyAttrRefCount: *1 { a: 2 }
 }
}
Connections: {
 C: "OO",1,2
 C: "OO",2,3
 C: "OO",3,0
 C: "OO",5,4
 C: "OO",6,5
 C: "OP",6,3,"Lcl Translation"
 C: "OP",7,6,"d|X"
}
)";
    if (!files.write_text_atomic("assets/slide.fbx", source))
        return false;
    const auto result = load_editor_fbx_preview(files, "assets/slide.fbx", 2, 1);
    const auto &s = result.snapshot;
    if (!s || !s->valid() || s->animationCount != 1 || !s->animationSkeleton || !s->skin)
        return false;
    const auto &take = s->animations->front();
    if (!take.cpuPlayable || !take.cpuClip || !(std::abs(take.duration - 1) < 0.0001f))
        return false;
    shinkou::animation::Animator animator(*s->animationSkeleton);
    if (!animator.set_clip(take.cpuClip.get()))
        return false;
    std::vector<shinkou::animation::SkinMatrix> palette(s->skin->joint_count());
    std::vector<shinkou::math::Vec3> points(s->vertexCount);
    for (float t : {0.0f, 0.5f, 1.0f}) {
        animator.seek(t);
        if (!s->skin->build_palette(animator.pose(), {palette.data(), palette.size()}))
            return false;
        if (!s->skin->skin_positions({palette.data(), palette.size()},
                                     {s->vertices->data(), s->vertexCount},
                                     {points.data(), points.size()}))
            return false;
        const auto delta = points.front() - s->vertices->front();
        if (!(std::abs(shinkou::math::Length(delta) - 4 * t) < 0.0001f))
            return false;
    }
    // Detach the mesh from the moving node and use that node as a skin joint.
    // Logical vertex 2 blends its movement with a stationary joint.
    auto weighted = source;
    weighted.replace(weighted.find("2,3\n"), 3, "2,0");
    weighted.insert(weighted.find(" Geometry: 1"), R"(
 Model: 8, "Model::Fixed", "Null" { }
 Deformer: 9, "Deformer::Skin", "Skin" {
  Version: 101
  SkinningType: "Linear"
 }
 Deformer: 10, "SubDeformer::Moving", "Cluster" {
  Indexes: *2 { a: 0,2 }
  Weights: *2 { a: 1,0.25 }
  Transform: *16 { a: 1,0,0,0,0,1,0,0,0,0,1,0,8,0,0,1 }
  TransformLink: *16 { a: 1,0,0,0,0,1,0,0,0,0,1,0,2,0,0,1 }
 }
 Deformer: 11, "SubDeformer::Fixed", "Cluster" {
  Indexes: *2 { a: 1,2 }
  Weights: *2 { a: 1,0.75 }
  Transform: *16 { a: 1,0,0,0,0,1,0,0,0,0,1,0,10,0,0,1 }
  TransformLink: *16 { a: 1,0,0,0,0,1,0,0,0,0,1,0,0,0,0,1 }
 }
)");
    weighted.insert(weighted.find(" C: \"OO\",1,2"), R"(
 C: "OO",8,0
 C: "OO",9,1
 C: "OO",10,9
 C: "OO",11,9
 C: "OO",3,10
 C: "OO",8,11
)");
    if (!files.write_text_atomic("assets/skin.fbx", weighted))
        return false;
    const auto skinned = load_editor_fbx_preview(files, "assets/skin.fbx", 4, 1).snapshot;
    if (!skinned || !skinned->animationSkeleton || !skinned->skin ||
        skinned->skin->joint_count() != 2 || skinned->animationCount != 1 ||
        !skinned->animations->front().cpuPlayable)
        return false;
    shinkou::animation::Animator player(*skinned->animationSkeleton);
    if (!player.set_clip(skinned->animations->front().cpuClip.get()))
        return false;
    palette.resize(2);
    player.seek(1);
    if (!skinned->skin->build_palette(player.pose(), {palette.data(), palette.size()}) ||
        !skinned->skin->skin_positions({palette.data(), palette.size()},
                                       {skinned->vertices->data(), skinned->vertexCount},
                                       {points.data(), points.size()}))
        return false;
    for (std::size_t i = 0; i < points.size(); ++i) {
        const auto rest = (*skinned->vertices)[i];
        const float expected = rest.y > 1 ? 1.0f : (rest.x < 10 ? 4.0f : 0.0f);
        if (!(std::abs(shinkou::math::Length(points[i] - rest) - expected) < 0.0001f))
            return false;
    }
    source.replace(source.find("92372316000"), 11, "9237231600000");
    if (!files.write_text_atomic("assets/long.fbx", source))
        return false;
    const auto longTake = load_editor_fbx_preview(files, "assets/long.fbx", 3, 1);
    return longTake.snapshot && longTake.snapshot->valid() && !longTake.snapshot->skin &&
           longTake.snapshot->animationCount == 1 &&
           !longTake.snapshot->animations->front().cpuPlayable;
}

int main() {
    const auto root = std::filesystem::temp_directory_path() /
        ("shinkou-editor-model-preview-" + std::to_string(
            std::chrono::steady_clock::now().time_since_epoch().count()));
    std::error_code cleanup;
    std::filesystem::create_directories(root / "assets");
    std::ofstream(root / "assets/preview.obj") <<
        "# bounded OBJ fixture\n"
        "o Triangle\n"
        "v -1 -1 0\n"
        "v 1 -1 0\n"
        "v 0 1 0\n"
        "f 1/1/1 2/2/1 3/3/1\n";
    std::ofstream(root / "assets/broken.obj") << "v nan 0 0\n";

    shinkou::editor::FileSystemService files(root);
    const bool fbxPassed = fbx_animation_preview_test(files);
    const auto result = shinkou::editor::load_editor_model_preview(
        files, "assets/preview.obj", 7, 11);
    assert(result.generation == 7 && result.sourceStamp == 11);
    assert(result.snapshot && result.snapshot->valid());
    assert(result.snapshot->vertexCount == 3 && result.snapshot->triangleCount == 1);
    assert(result.snapshot->objectCount == 1 && result.snapshot->wireSegments->size() == 6);
    assert(result.snapshot->minX == -1.0f && result.snapshot->maxX == 1.0f);

    const std::string assetSource =
        "o AssetSystemTriangle\n"
        "v -2 -1 0\n"
        "v 2 -1 0\n"
        "v 0 2 0\n"
        "f 1 2 3\n";
    const std::vector<std::uint8_t> assetBytes(assetSource.begin(), assetSource.end());
    const auto assetResult = shinkou::editor::load_editor_obj_preview_bytes(
        "assets/preview.obj", assetBytes, 17, 19);
    assert(assetResult.snapshot && assetResult.snapshot->valid());
    assert(assetResult.snapshot->vertexCount == 3 && assetResult.snapshot->triangleCount == 1 &&
           assetResult.snapshot->minX == -2.0f && assetResult.snapshot->maxY == 2.0f);

    std::atomic_bool cancelled{true};
    const auto cancelledResult = shinkou::editor::load_editor_model_preview(
        files, "assets/preview.obj", 8, 12, &cancelled);
    assert(!cancelledResult.snapshot && cancelledResult.error.find("cancelled") != std::string::npos);

    const auto broken = shinkou::editor::load_editor_model_preview(
        files, "assets/broken.obj", 9, 13);
    assert(!broken.snapshot && broken.error.find("invalid vertex") != std::string::npos);
    const auto outside = shinkou::editor::load_editor_model_preview(
        files, "../outside.obj", 10, 14);
    assert(!outside.snapshot && !outside.error.empty());
    std::filesystem::remove_all(root, cleanup);
    if (!fbxPassed)
        return 1;
    std::cout << "Editor model preview provider passed\n";
    return 0;
}
