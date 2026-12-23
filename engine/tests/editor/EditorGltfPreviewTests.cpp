#include "shinkou/editor/EditorModelPreview.h"
#include "shinkou/editor/EditorModelPreviewScene.h"

#include <atomic>
#include <cassert>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

namespace {

void append_u32(std::vector<std::uint8_t>& output, std::uint32_t value) {
    output.push_back(static_cast<std::uint8_t>(value & 0xffu));
    output.push_back(static_cast<std::uint8_t>((value >> 8u) & 0xffu));
    output.push_back(static_cast<std::uint8_t>((value >> 16u) & 0xffu));
    output.push_back(static_cast<std::uint8_t>((value >> 24u) & 0xffu));
}

void append_f32(std::vector<std::uint8_t>& output, float value) {
    std::uint32_t bits = 0;
    static_assert(sizeof(bits) == sizeof(value));
    std::memcpy(&bits, &value, sizeof(bits));
    append_u32(output, bits);
}

std::vector<std::uint8_t> triangle_binary() {
    std::vector<std::uint8_t> output;
    output.reserve(102);
    append_f32(output, -1.0f); append_f32(output, -1.0f); append_f32(output, 0.0f);
    append_f32(output, 1.0f); append_f32(output, -1.0f); append_f32(output, 0.0f);
    append_f32(output, 0.0f); append_f32(output, 1.0f); append_f32(output, 0.0f);
    output.push_back(0); output.push_back(0);
    output.push_back(1); output.push_back(0);
    output.push_back(2); output.push_back(0);
    append_f32(output, 0.0f); append_f32(output, 1.0f);
    append_f32(output, 1.0f); append_f32(output, 1.0f);
    append_f32(output, 0.5f); append_f32(output, 0.0f);
    append_f32(output, 0.0f); append_f32(output, 0.0f); append_f32(output, 1.0f);
    append_f32(output, 0.0f); append_f32(output, 0.0f); append_f32(output, 1.0f);
    append_f32(output, 0.0f); append_f32(output, 0.0f); append_f32(output, 1.0f);
    return output;
}

std::vector<std::uint8_t> animated_triangle_binary() {
    auto output = triangle_binary();
    append_f32(output, 0.0f); append_f32(output, 1.0f);
    append_f32(output, 0.0f); append_f32(output, 0.0f); append_f32(output, 0.0f); append_f32(output, 1.0f);
    constexpr float halfTurn = 0.70710678118f;
    append_f32(output, 0.0f); append_f32(output, 0.0f); append_f32(output, halfTurn); append_f32(output, halfTurn);
    return output;
}

std::vector<std::uint8_t> tiny_png() {
    return {
        0x89,0x50,0x4e,0x47,0x0d,0x0a,0x1a,0x0a,0x00,0x00,0x00,0x0d,0x49,0x48,0x44,0x52,
        0x00,0x00,0x00,0x01,0x00,0x00,0x00,0x01,0x08,0x06,0x00,0x00,0x00,0x1f,0x15,0xc4,
        0x89,0x00,0x00,0x00,0x0d,0x49,0x44,0x41,0x54,0x78,0x9c,0x63,0x60,0xf8,0xcf,0xc0,
        0x00,0x00,0x03,0x01,0x01,0x00,0xc9,0xfe,0x92,0xef,0x00,0x00,0x00,0x00,0x49,0x45,
        0x4e,0x44,0xae,0x42,0x60,0x82
    };
}

std::string triangle_json() {
    return R"json({
      "asset":{"version":"2.0"},
      "buffers":[{"byteLength":102,"uri":"triangle.bin"}],
      "bufferViews":[
        {"buffer":0,"byteOffset":0,"byteLength":36},
        {"buffer":0,"byteOffset":36,"byteLength":6},
        {"buffer":0,"byteOffset":42,"byteLength":24},
        {"buffer":0,"byteOffset":66,"byteLength":36}
      ],
      "accessors":[
        {"bufferView":0,"componentType":5126,"count":3,"type":"VEC3"},
        {"bufferView":1,"componentType":5123,"count":3,"type":"SCALAR"},
        {"bufferView":2,"componentType":5126,"count":3,"type":"VEC2"},
        {"bufferView":3,"componentType":5126,"count":3,"type":"VEC3"}
      ],
      "images":[{"name":"Albedo","uri":"textures/albedo.png","mimeType":"image/png"}],
      "samplers":[{}],
      "textures":[{"name":"AlbedoTexture","source":0,"sampler":0}],
      "materials":[{"name":"TriangleMaterial","pbrMetallicRoughness":{"baseColorFactor":[0.2,0.4,0.8,1.0],"metallicFactor":0.25,"roughnessFactor":0.75,"baseColorTexture":{"index":0},"metallicRoughnessTexture":{"index":0}},"alphaMode":"BLEND","doubleSided":true}],
      "animations":[{"name":"Idle","samplers":[{}],"channels":[{"sampler":0}]}],
      "meshes":[{"primitives":[{"attributes":{"POSITION":0,"TEXCOORD_0":2,"NORMAL":3},"indices":1}]}]
    })json";
}

std::string animated_triangle_json() {
    auto json = triangle_json();
    const auto bufferUri = json.find("triangle.bin");
    assert(bufferUri != std::string::npos);
    json.replace(bufferUri, std::string("triangle.bin").size(), "animated.bin");
    const auto byteLength = json.find("\"byteLength\":102");
    assert(byteLength != std::string::npos);
    json.replace(byteLength, std::string("\"byteLength\":102").size(), "\"byteLength\":142");
    const auto viewTail = json.find(R"({"buffer":0,"byteOffset":66,"byteLength":36})");
    assert(viewTail != std::string::npos);
    json.insert(viewTail + std::string(R"({"buffer":0,"byteOffset":66,"byteLength":36})").size(),
                ",{\"buffer\":0,\"byteOffset\":102,\"byteLength\":8},{\"buffer\":0,\"byteOffset\":110,\"byteLength\":32}");
    const auto accessorTail = json.find(R"({"bufferView":3,"componentType":5126,"count":3,"type":"VEC3"})");
    assert(accessorTail != std::string::npos);
    json.insert(accessorTail + std::string(R"({"bufferView":3,"componentType":5126,"count":3,"type":"VEC3"})").size(),
                ",{\"bufferView\":4,\"componentType\":5126,\"count\":2,\"type\":\"SCALAR\"},{\"bufferView\":5,\"componentType\":5126,\"count\":2,\"type\":\"VEC4\"}");
    const auto animationField = json.find(R"("animations":[{"name":"Idle","samplers":[{}],"channels":[{"sampler":0}]})");
    assert(animationField != std::string::npos);
    json.replace(animationField, std::string(R"("animations":[{"name":"Idle","samplers":[{}],"channels":[{"sampler":0}]})").size(),
                 R"("nodes":[{"name":"TriangleRoot","mesh":0}],"animations":[{"name":"Spin","samplers":[{"input":4,"output":5,"interpolation":"LINEAR"}],"channels":[{"sampler":0,"target":{"node":0,"path":"rotation"}}]})");
    return json;
}

void check_animation_interpolation(const std::filesystem::path &root,
                                   const shinkou::editor::FileSystemService &files) {
    using namespace shinkou::animation;
    auto bytes = triangle_binary();
    bytes.resize(36); // POSITION only
    const float channels[]{
        0, 2, // seconds
        0, 0, 0,  0, 1, 1,  0, 0, 4, // cubic translation (in, value, out)
        0, 0, -2, 2, 3, 3,  0, 0, 0,
        0, 0, 0, 0,  0, 0, 0, 1,  2, 3, 4, 0, // cubic rotation
        0, -1, 0, 0, 0, 0, 0, 1,  0, 0, 0, 0,
        2, 3, 4,  4, 6, 8 // stepped scale
    };
    for (float value : channels)
        append_f32(bytes, value);
    assert(bytes.size() == 236);
    // Identity and a half turn about X, stored in all four packed formats.
    bytes.insert(bytes.end(), {
        0, 0, 0, 127,  128, 0, 0, 0,
        0, 0, 0, 255,  255, 0, 0, 0,
        0, 0, 0, 0, 0, 0, 255, 127,  0, 128, 0, 0, 0, 0, 0, 0,
        0, 0, 0, 0, 0, 0, 255, 255,  255, 255, 0, 0, 0, 0, 0, 0
    });
    assert(bytes.size() == 284);
    {
        std::ofstream binary(root / "assets/curves.bin", std::ios::binary);
        binary.write(reinterpret_cast<const char *>(bytes.data()),
                     static_cast<std::streamsize>(bytes.size()));
    }
    const std::string json = R"json({
      "asset":{"version":"2.0"},
      "buffers":[{"byteLength":284,"uri":"curves.bin"}],
      "bufferViews":[
        {"buffer":0,"byteOffset":0,"byteLength":36},
        {"buffer":0,"byteOffset":36,"byteLength":8},
        {"buffer":0,"byteOffset":44,"byteLength":72},
        {"buffer":0,"byteOffset":116,"byteLength":96},
        {"buffer":0,"byteOffset":212,"byteLength":24},
        {"buffer":0,"byteOffset":236,"byteLength":48}
      ],
      "accessors":[
        {"bufferView":0,"componentType":5126,"count":3,"type":"VEC3"},
        {"bufferView":1,"componentType":5126,"count":2,"type":"SCALAR"},
        {"bufferView":2,"componentType":5126,"count":6,"type":"VEC3"},
        {"bufferView":3,"componentType":5126,"count":6,"type":"VEC4"},
        {"bufferView":4,"componentType":5126,"count":2,"type":"VEC3"}
      ],
      "nodes":[{"mesh":0}],
      "meshes":[{"primitives":[{"attributes":{"POSITION":0}}]}],
      "animations":[{"samplers":[
        {"input":1,"output":2,"interpolation":"CUBICSPLINE"},
        {"input":1,"output":3,"interpolation":"CUBICSPLINE"},
        {"input":1,"output":4,"interpolation":"STEP"}
      ],"channels":[
        {"sampler":0,"target":{"node":0,"path":"translation"}},
        {"sampler":1,"target":{"node":0,"path":"rotation"}},
        {"sampler":2,"target":{"node":0,"path":"scale"}}
      ]}]
    })json";
    const auto load = [&](const std::string &source) {
        return shinkou::editor::load_editor_gltf_preview_bytes(
            files, "assets/curves.gltf", std::vector<std::uint8_t>(source.begin(), source.end()),
            43, 103);
    };
    const auto curves = load(json);
    assert(curves.snapshot && curves.snapshot->valid() && curves.snapshot->animationSkeleton);
    const auto &animation = curves.snapshot->animations->front();
    assert(animation.cpuPlayable && animation.cpuClip && animation.playableChannelCount == 3);
    const auto &track = animation.cpuClip->track(0);
    assert(track.positionInterpolation == Interpolation::CubicSpline &&
           track.rotationInterpolation == Interpolation::CubicSpline &&
           track.scaleInterpolation == Interpolation::Step && track.scaleTangents.empty());
    assert(track.positionTangents[0].out.z == -4 && track.positionTangents[1].in.z == 2);
    assert(track.rotationTangents[0].out.x == -2 && track.rotationTangents[0].out.y == -3 &&
           track.rotationTangents[0].out.z == 4 && track.rotationTangents[1].in.y == 1);
    Animator animator(*curves.snapshot->animationSkeleton);
    const bool attached = animator.set_clip(animation.cpuClip.get());
    assert(attached);
    animator.seek(1.0f);
    const auto &mid = animator.pose().local.front();
    assert(std::abs(mid.position.z + 3.5f) < 1.0e-5f && mid.scale.z == 4);
    const auto expected = shinkou::math::Normalize(shinkou::math::Quat{-0.5f, -1, 1, 1});
    assert(std::abs(shinkou::math::Dot(mid.rotation, expected) - 1.0f) < 1.0e-5f);
    animator.seek(2.0f);
    assert(animator.pose().local.front().scale.z == 8);

    const std::string floatRotation = R"("bufferView":3,"componentType":5126,"count":6)";
    const std::string cubic = R"("output":3,"interpolation":"CUBICSPLINE")";
    const int offsets[]{0, 8, 16, 32};
    for (int index = 0; index < 4; ++index) {
        auto packed = json;
        packed.replace(packed.find(cubic), cubic.size(), R"("output":3)");
        const auto descriptor = R"("bufferView":5,"componentType":)" + std::to_string(5120 + index) +
                                R"(,"byteOffset":)" + std::to_string(offsets[index]) +
                                R"(,"normalized":true,"count":2)";
        packed.replace(packed.find(floatRotation), floatRotation.size(), descriptor);
        const auto result = load(packed);
        assert(result.snapshot && result.snapshot->animations->front().cpuPlayable);
        const auto &decoded = result.snapshot->animations->front().cpuClip->track(0);
        assert(decoded.rotationInterpolation == Interpolation::Linear &&
               decoded.rotations[0].value.w == 1 &&
               decoded.rotations[1].value.x == (index % 2 == 0 ? 1 : -1));
    }

    const auto changed = [&](const std::string &from, const std::string &to) {
        auto modified = json;
        modified.replace(modified.find(from), from.size(), to);
        return load(modified);
    };
    assert(changed(R"("count":6)", R"("count":5)").error.find("key count") != std::string::npos);
    // Point both times into the first all-zero tangent.
    assert(changed(R"("byteOffset":36)", R"("byteOffset":44)").error.find("input times") !=
           std::string::npos);
    assert(changed(R"("byteOffset":116)", R"("byteOffset":100)").error.find("degenerate") !=
           std::string::npos);
    assert(changed(R"("sampler":2,"target":{"node":0,"path":"scale")",
                   R"("sampler":0,"target":{"node":0,"path":"translation")")
               .error.find("duplicate") != std::string::npos);
    const auto unsupported = changed("STEP", "UNKNOWN");
    assert(unsupported.snapshot && !unsupported.snapshot->animations->front().cpuPlayable &&
           !unsupported.snapshot->animations->front().cpuClip);
    const auto noNodes = changed(R"("nodes":[{"mesh":0}],)", "");
    assert(noNodes.snapshot && !noNodes.snapshot->animations->front().cpuPlayable);
    const auto emptyTable = [&](const std::string &field) {
        auto modified = json;
        const auto first = modified.find('[', modified.find(field)) + 1u;
        modified.erase(first, modified.find(']', first) - first);
        return load(modified);
    };
    const auto emptySamplers = emptyTable("samplers");
    assert(emptySamplers.error.find("sampler index") != std::string::npos);
    const auto emptyAccessors = emptyTable("accessors");
    assert(emptyAccessors.error.find("accessor index") != std::string::npos);
}

void check_skin_and_morph(const std::filesystem::path &root,
                          const shinkou::editor::FileSystemService &files) {
    using namespace shinkou::editor;
    auto bytes = triangle_binary();
    bytes.resize(36);
    // Interleaved, unaligned-safe 8-bit joint indices and normalized weights.
    for (int i = 0; i < 3; ++i)
        bytes.insert(bytes.end(), {0, 1, 0, 0, 85, 170, 0, 0});
    for (int joint = 0; joint < 2; ++joint)
        for (int k = 0; k < 16; ++k)
            append_f32(bytes, k % 5 == 0 ? 1.f : k == 14 ? -2.f : 0.f);
    for (int i = 0; i < 3; ++i) {
        append_f32(bytes, 1);
        append_f32(bytes, 0);
        append_f32(bytes, 0);
    }
    append_f32(bytes, 0);
    append_f32(bytes, 1);
    for (int i = 0; i < 3; ++i) {
        append_f32(bytes, 0);
        append_f32(bytes, 1);
        append_f32(bytes, 0);
    }
    assert(bytes.size() == 268);
    const std::string json = R"json({
      "asset":{"version":"2.0"},
      "buffers":[{"byteLength":268,"uri":"skin.bin"}],
      "bufferViews":[
        {"buffer":0,"byteLength":36},
        {"buffer":0,"byteOffset":36,"byteLength":24,"byteStride":8},
        {"buffer":0,"byteOffset":60,"byteLength":128},
        {"buffer":0,"byteOffset":188,"byteLength":36},
        {"buffer":0,"byteOffset":224,"byteLength":8},
        {"buffer":0,"byteOffset":232,"byteLength":36}],
      "accessors":[
        {"bufferView":0,"componentType":5126,"count":3,"type":"VEC3"},
        {"bufferView":1,"componentType":5121,"count":3,"type":"VEC4"},
        {"bufferView":1,"componentType":5121,"count":3,"byteOffset":4,"normalized":true,"type":"VEC4"},
        {"bufferView":2,"componentType":5126,"count":2,"type":"MAT4"},
        {"bufferView":3,"componentType":5126,"count":3,"type":"VEC3"},
        {"bufferView":4,"componentType":5126,"count":2,"type":"SCALAR"},
        {"bufferView":5,"componentType":5126,"count":3,"type":"VEC3"}],
      "nodes":[{"mesh":0,"skin":0,"translation":[90,0,0]},{"translation":[3,0,0]},{"scale":[1,4,1]}],
      "skins":[{"joints":[2,1],"inverseBindMatrices":3}],
      "meshes":[{"primitives":[{"attributes":{"POSITION":0,"NORMAL":6,"JOINTS_0":1,"WEIGHTS_0":2},
                                  "targets":[{"POSITION":4,"NORMAL":4}]}]}],
      "animations":[{"samplers":[{"input":5,"output":5}],
                     "channels":[{"sampler":0,"target":{"node":0,"path":"weights"}}]}]
    })json";
    const auto load = [&]() {
        std::ofstream out(root / "assets/skin.bin", std::ios::binary);
        out.write(reinterpret_cast<const char *>(bytes.data()), bytes.size());
        out.close();
        return load_editor_gltf_preview_bytes(files, "assets/skin.gltf",
            std::vector<std::uint8_t>(json.begin(), json.end()), 99, 100);
    };
    const auto result = load();
    assert(result.snapshot && result.snapshot->skin && result.snapshot->morphs);
    EditorModelPreviewScene scene;
    scene.set_snapshot(result.snapshot);
    const auto first = scene.state();
    assert(first && first->animationPlayable);
    scene.seek_animation(0.5f);
    const auto second = scene.state();
    const auto point = second->transformedVertices->front();
    // -1 + 0.5 morph + (2/3)*3 joint translation. Do not reapply the mesh node.
    assert(std::abs(point.x - 1.5f) < 1e-5f && std::abs(point.z - 2.f) < 1e-5f);
    assert(std::abs(first->transformedVertices->front().x - 1.f) < 1e-5f);
    // The blended Y scale is 2. The normal (0.5, 1, 0) therefore becomes
    // (0.5, 0.5, 0), then gets normalized. The original pose remains intact.
    assert(first->transformedNormals && first->transformedNormals->front().y == 1.f);
    assert(second->transformedNormals);
    const auto n = second->transformedNormals->front();
    assert(std::abs(n.x - 0.70710678f) < 1e-5f && std::abs(n.y - 0.70710678f) < 1e-5f);
    scene.orbit({5, 0});
    assert(scene.state()->transformedVertices == second->transformedVertices);
    assert(scene.state()->transformedNormals == second->transformedNormals);

    auto variant = [&](std::string text, std::uint64_t stamp) {
        return load_editor_gltf_preview_bytes(files, "assets/skin.gltf",
            std::vector<std::uint8_t>(text.begin(), text.end()), 99, stamp);
    };
    auto onlyNormal = json;
    onlyNormal.erase(onlyNormal.find(R"("POSITION":4,)"), std::strlen(R"("POSITION":4,)"));
    const auto morph = variant(onlyNormal, 101);
    assert(morph.snapshot && morph.snapshot->morphs && morph.snapshot->morphs->targets.size() == 1);
    scene.set_snapshot(morph.snapshot);
    scene.seek_animation(0.5f);
    const auto normalState = scene.state();
    assert(normalState && normalState->transformedNormals);
    assert(std::abs(normalState->transformedVertices->front().x - 1.f) < 1e-5f);
    assert(std::abs(normalState->transformedNormals->front().x - n.x) < 1e-5f);
    onlyNormal.erase(onlyNormal.find(R"("NORMAL":6,)"), std::strlen(R"("NORMAL":6,)"));
    assert(!variant(onlyNormal, 102).snapshot);

    auto noNormals = json;
    noNormals.erase(noNormals.find(R"("NORMAL":6,)"), std::strlen(R"("NORMAL":6,)"));
    noNormals.erase(noNormals.find(R"(,"NORMAL":4)"), std::strlen(R"(,"NORMAL":4)"));
    const auto generated = variant(noNormals, 103);
    assert(generated.snapshot && !generated.snapshot->normals);
    scene.set_snapshot(generated.snapshot);
    assert(scene.state() && scene.state()->transformedNormals);
    assert(scene.state()->transformedNormals->front().z < -0.99f);

    // A rigid instance and a skinned instance share their source accessors.
    // The channel belongs to the later node, not the first use of mesh #0.
    auto repeated = json;
    repeated.insert(repeated.find(R"("skin":0)"), R"("weights":[0.25],)");
    const std::string lastNode = R"({"scale":[1,4,1]})";
    repeated.insert(repeated.find(lastNode) + lastNode.size(),
                    R"(,{"mesh":0,"translation":[5,0,0]})");
    repeated.replace(repeated.find(R"("node":0)"), std::strlen(R"("node":0)"), R"("node":3)");
    const auto instanced = variant(repeated, 104);
    assert(instanced.snapshot && instanced.snapshot->meshCount == 1 &&
           instanced.snapshot->objectCount == 2 && instanced.snapshot->vertexCount == 6 &&
           instanced.snapshot->triangleCount == 2 && instanced.snapshot->primitiveCount == 2);
    assert(instanced.snapshot->skin && instanced.snapshot->skin->vertex_count() == 6 &&
           instanced.snapshot->skin->weights()[3].count == 0);
    scene.set_snapshot(instanced.snapshot);
    scene.seek_animation(0.5f);
    const auto pair = scene.state();
    assert(pair && pair->animationPlayable && pair->transformedVertices && pair->transformedNormals);
    assert(std::abs((*pair->transformedVertices)[0].x - 1.25f) < 1e-5f);
    assert(std::abs((*pair->transformedVertices)[3].x - 4.5f) < 1e-5f);
    assert(std::abs((*pair->transformedVertices)[3].z) < 1e-5f);
    assert(std::abs((*pair->transformedNormals)[3].x - 0.4472136f) < 1e-5f);
    assert((*instanced.snapshot->indices)[3] == 3 && (*instanced.snapshot->indices)[4] == 5);
    auto excessive = repeated;
    excessive.replace(excessive.find(R"("count":3)"), std::strlen(R"("count":3)"),
                      R"("count":250002)");
    const auto rejected = variant(excessive, 105);
    assert(!rejected.snapshot && rejected.error.find("expanded geometry") != std::string::npos);

    bytes[36] = 2;
    assert(!load().snapshot);
    bytes[36] = 0;
    bytes[40] = bytes[41] = 0;
    assert(!load().snapshot);
}

std::vector<std::uint8_t> triangle_glb(std::string json = triangle_json(), bool motion = false) {
    const std::string file = motion ? ",\"uri\":\"animated.bin\"" : ",\"uri\":\"triangle.bin\"";
    const auto uri = json.find(file);
    assert(uri != std::string::npos);
    json.erase(uri, file.size());
    std::vector<std::uint8_t> jsonChunk(json.begin(), json.end());
    while (jsonChunk.size() % 4u != 0u)
        jsonChunk.push_back(' ');
    auto binary = motion ? animated_triangle_binary() : triangle_binary();
    while (binary.size() % 4u != 0u)
        binary.push_back(0);
    std::vector<std::uint8_t> output;
    const auto total = 12u + 8u + static_cast<std::uint32_t>(jsonChunk.size()) +
        8u + static_cast<std::uint32_t>(binary.size());
    append_u32(output, 0x46546c67u);
    append_u32(output, 2u);
    append_u32(output, total);
    append_u32(output, static_cast<std::uint32_t>(jsonChunk.size()));
    append_u32(output, 0x4e4f534au);
    output.insert(output.end(), jsonChunk.begin(), jsonChunk.end());
    append_u32(output, static_cast<std::uint32_t>(binary.size()));
    append_u32(output, 0x004e4942u);
    output.insert(output.end(), binary.begin(), binary.end());
    return output;
}

} // namespace

int main() {
    const auto root = std::filesystem::temp_directory_path() /
        ("shinkou-editor-gltf-preview-" + std::to_string(
            std::chrono::steady_clock::now().time_since_epoch().count()));
    std::error_code cleanup;
    std::filesystem::create_directories(root / "assets");
    std::filesystem::create_directories(root / "assets/textures");
    {
        std::ofstream json(root / "assets/triangle.gltf");
        json << triangle_json();
    }
    {
        const auto bytes = triangle_binary();
        std::ofstream binary(root / "assets/triangle.bin", std::ios::binary);
        binary.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    }
    {
        const auto bytes = animated_triangle_binary();
        std::ofstream binary(root / "assets/animated.bin", std::ios::binary);
        binary.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
        std::ofstream json(root / "assets/animated.gltf");
        json << animated_triangle_json();
    }
    {
        const auto bytes = tiny_png();
        std::ofstream image(root / "assets/textures/albedo.png", std::ios::binary);
        image.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    }
    {
        const auto bytes = triangle_glb();
        std::ofstream glb(root / "assets/triangle.glb", std::ios::binary);
        glb.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    }
    std::ofstream(root / "assets/broken.glb", std::ios::binary) << "bad";

    shinkou::editor::FileSystemService files(root);
    check_animation_interpolation(root, files);
    check_skin_and_morph(root, files);
    const auto gltf = shinkou::editor::load_editor_model_preview(files, "assets/triangle.gltf", 4, 10);
    assert(gltf.snapshot && gltf.snapshot->valid());
    assert(gltf.snapshot->sourceFormat == "gltf" && gltf.snapshot->vertexCount == 3 &&
           gltf.snapshot->triangleCount == 1 && gltf.snapshot->meshCount == 1 &&
           gltf.snapshot->primitiveCount == 1 && gltf.snapshot->materialCount == 1 &&
           gltf.snapshot->textureCount == 1 && gltf.snapshot->imageCount == 1 &&
           gltf.snapshot->animationCount == 1 && gltf.snapshot->animations &&
           gltf.snapshot->animations->front().name == "Idle" &&
           gltf.snapshot->animations->front().channelCount == 1 &&
           gltf.snapshot->animations->front().samplerCount == 1 &&
           gltf.snapshot->materials && gltf.snapshot->materials->front().name == "TriangleMaterial" &&
           gltf.snapshot->materials->front().baseColorTexture == 0 &&
           gltf.snapshot->materials->front().metallicRoughnessTexture == 0 &&
           gltf.snapshot->materials->front().alphaMode == "BLEND" &&
           gltf.snapshot->materials->front().doubleSided &&
           gltf.snapshot->textures && gltf.snapshot->textures->front().source == 0 &&
           gltf.snapshot->textureCoordinates && gltf.snapshot->textureCoordinates->size() == 3 &&
           (*gltf.snapshot->textureCoordinates)[1].x == 1.0f &&
           (*gltf.snapshot->textureCoordinates)[2].y == 0.0f &&
           gltf.snapshot->normals && gltf.snapshot->normals->size() == 3 &&
           (*gltf.snapshot->normals)[0].z == -1.0f &&
           gltf.snapshot->images && gltf.snapshot->images->front().mimeType == "image/png" &&
           gltf.snapshot->imageArtifacts && gltf.snapshot->imageArtifacts->size() == 1 &&
           gltf.snapshot->imageArtifacts->front().valid() &&
           gltf.snapshot->imageArtifacts->front().encodedBytes->size() == tiny_png().size());

    const auto animated = shinkou::editor::load_editor_model_preview(
        files, "assets/animated.gltf", 40, 100);
    assert(animated.snapshot && animated.snapshot->valid() && animated.snapshot->nodes &&
           animated.snapshot->nodes->size() == 1 && animated.snapshot->animationSkeleton &&
           animated.snapshot->animationSkeleton->valid() && animated.snapshot->vertexBones &&
           animated.snapshot->vertexBones->size() == 3 &&
           (*animated.snapshot->vertexBones)[0] != shinkou::animation::InvalidBone &&
           animated.snapshot->animations && animated.snapshot->animations->size() == 1 &&
           (*animated.snapshot->animations)[0].cpuPlayable &&
           (*animated.snapshot->animations)[0].playableChannelCount == 1 &&
           (*animated.snapshot->animations)[0].duration == 1.0f &&
           (*animated.snapshot->animations)[0].cpuClip);

    // Asymmetric source data checks geometry, winding, bind TRS and animated
    // quaternion in the same left-handed basis, including non-uniform scale.
    auto basisBytes = animated_triangle_binary();
    const float sourceZ[]{2.0f, -3.0f, 4.0f};
    for (std::size_t i = 0; i < 3; ++i)
        std::memcpy(basisBytes.data() + (i * 3 + 2) * sizeof(float), &sourceZ[i], sizeof(float));
    const float sourceQuaternion[]{0.5f, 0.5f, 0.5f, 0.5f};
    std::memcpy(basisBytes.data() + 126, sourceQuaternion, sizeof(sourceQuaternion));
    {
        std::ofstream output(root / "assets/basis.bin", std::ios::binary);
        output.write(reinterpret_cast<const char*>(basisBytes.data()), static_cast<std::streamsize>(basisBytes.size()));
    }
    auto basisJson = animated_triangle_json();
    basisJson.replace(basisJson.find("animated.bin"), std::string("animated.bin").size(), "basis.bin");
    const std::string node = R"({"name":"TriangleRoot","mesh":0})";
    basisJson.replace(basisJson.find(node), node.size(),
        R"({"name":"TriangleRoot","mesh":0,"translation":[1,2,3],"rotation":[0.5,0.5,0.5,0.5],"scale":[2,3,4]})");
    const auto basis = shinkou::editor::load_editor_gltf_preview_bytes(files, "assets/basis.gltf",
        std::vector<std::uint8_t>(basisJson.begin(), basisJson.end()), 42, 102);
    assert(basis.snapshot && basis.snapshot->valid());
    const auto& positions = *basis.snapshot->vertices;
    const auto& winding = *basis.snapshot->indices;
    assert(positions[0].z == -2 && positions[1].z == 3 && positions[2].z == -4);
    assert(winding[0] == 0 && winding[1] == 2 && winding[2] == 1);
    const auto& bind = basis.snapshot->animationSkeleton->bindPose[0];
    assert(bind.position.x == 1 && bind.position.y == 2 && bind.position.z == -3);
    assert(bind.scale.x == 2 && bind.scale.y == 3 && bind.scale.z == 4);
    assert(bind.rotation.x == -0.5f && bind.rotation.y == -0.5f && bind.rotation.z == 0.5f && bind.rotation.w == 0.5f);
    const auto& rotationKey = basis.snapshot->animations->front().cpuClip->track(0).rotations.back().value;
    assert(rotationKey.x == -0.5f && rotationKey.y == -0.5f && rotationKey.z == 0.5f && rotationKey.w == 0.5f);
    const auto enginePoint = shinkou::math::TransformPoint(shinkou::math::TransformMatrix(bind), positions[0]);
    shinkou::math::Transform sourceTransform;
    sourceTransform.position = {1,2,3}; sourceTransform.rotation = {0.5f,0.5f,0.5f,0.5f}; sourceTransform.scale = {2,3,4};
    auto sourcePoint = shinkou::math::TransformPoint(shinkou::math::TransformMatrix(sourceTransform), {-1,-1,2});
    sourcePoint.z = -sourcePoint.z;
    assert(shinkou::math::Length(enginePoint - sourcePoint) < 1.0e-5f);
    shinkou::editor::EditorModelPreviewScene rigid;
    rigid.set_snapshot(basis.snapshot);
    rigid.seek_animation(0.5f);
    const auto rigidState = rigid.state();
    assert(rigidState && rigidState->transformedNormals);
    const auto expectedNormal = shinkou::math::Rotate(rigid.animator().pose().local[0].rotation,
                                                      {0, 0, -1});
    assert(shinkou::math::Length(rigidState->transformedNormals->front() - expectedNormal) < 1e-5f);

    const auto glb = shinkou::editor::load_editor_model_preview(files, "assets/triangle.glb", 5, 11);
    assert(glb.snapshot && glb.snapshot->valid());
    assert(glb.snapshot->sourceFormat == "glb" && glb.snapshot->vertexCount == 3 && glb.snapshot->triangleCount == 1);
    auto motion = animated_triangle_json();
    const auto start = motion.find(R"("nodes":[)");
    const auto stop = motion.find(R"("animations":)");
    motion.replace(
        start, stop - start,
        R"("nodes":[{"name":"Base","children":[1]},{"name":"Child","translation":[0,1,0]}],)");
    motion.erase(motion.rfind(R"("meshes":)"));
    auto loadMotion = [&](std::string extension, const char *path) {
        auto source = triangle_glb(motion + R"("extensions":{)" + extension + "}}", true);
        return shinkou::editor::load_editor_gltf_preview_bytes(files, path, source, 52, 112);
    };
    auto vrma =
        loadMotion(R"("VRMC_vrm_animation":{"humanoid":{"humanBones":{"hips":{"node":0}}}})",
                   "assets/walk.vrma");
    assert(vrma.snapshot && vrma.snapshot->valid() && vrma.snapshot->skeletonOnly &&
           vrma.snapshot->humanoidBones.size() == 1 &&
           vrma.snapshot->humanoidBones.front().first == "hips" &&
           vrma.snapshot->humanoidBones.front().second == 0 && vrma.snapshot->animationCount == 1);
    auto old =
        loadMotion(R"("VRM":{"humanoid":{"humanBones":[{"bone":"leftThumbProximal","node":1}]}})",
                   "assets/legacy.vrm");
    assert(old.snapshot && old.snapshot->humanoidBones.size() == 1 &&
           old.snapshot->humanoidBones.front().first == "leftThumbMetacarpal");
    auto invalid = loadMotion(R"("VRMC_vrm":{"humanoid":{"humanBones":{"hips":{"node":7}}}})",
                              "assets/bad.vrm");
    assert(!invalid.snapshot);
    const auto glbSource = triangle_glb();
    const auto glbFromAssetSystemBytes = shinkou::editor::load_editor_gltf_preview_bytes(
        files, "assets/triangle.glb", glbSource, 51, 111);
    assert(glbFromAssetSystemBytes.snapshot && glbFromAssetSystemBytes.snapshot->valid() &&
           glbFromAssetSystemBytes.snapshot->imageArtifacts &&
           glbFromAssetSystemBytes.snapshot->imageArtifacts->size() == 1);
    auto dataUriJson = triangle_json();
    const auto externalImageUri = dataUriJson.find("textures/albedo.png");
    assert(externalImageUri != std::string::npos);
    dataUriJson.replace(externalImageUri, std::string("textures/albedo.png").size(),
                        "data:image/png;base64,AA==");
    std::ofstream(root / "assets/data-image.gltf") << dataUriJson;
    const auto dataUri = shinkou::editor::load_editor_model_preview(
        files, "assets/data-image.gltf", 52, 112);
    assert(dataUri.snapshot && dataUri.snapshot->imageArtifacts &&
           dataUri.snapshot->imageArtifacts->size() == 1 &&
           dataUri.snapshot->imageArtifacts->front().encodedBytes &&
           dataUri.snapshot->imageArtifacts->front().encodedBytes->size() == 1 &&
           dataUri.snapshot->imageArtifacts->front().encodedBytes->front() == 0);
    auto bufferViewImageJson = triangle_json();
    const auto imageObject = bufferViewImageJson.find(
        R"("images":[{"name":"Albedo","uri":"textures/albedo.png","mimeType":"image/png"}])");
    assert(imageObject != std::string::npos);
    bufferViewImageJson.replace(imageObject,
        std::string(R"("images":[{"name":"Albedo","uri":"textures/albedo.png","mimeType":"image/png"}])").size(),
        R"("images":[{"name":"Albedo","bufferView":1,"mimeType":"image/png"}])");
    std::ofstream(root / "assets/buffer-view-image.gltf") << bufferViewImageJson;
    const auto bufferViewImage = shinkou::editor::load_editor_model_preview(
        files, "assets/buffer-view-image.gltf", 53, 113);
    assert(bufferViewImage.snapshot && bufferViewImage.snapshot->imageArtifacts &&
           bufferViewImage.snapshot->imageArtifacts->size() == 1 &&
           bufferViewImage.snapshot->imageArtifacts->front().encodedBytes &&
           bufferViewImage.snapshot->imageArtifacts->front().encodedBytes->size() == 6);
    auto invalidMetallicRoughnessJson = triangle_json();
    const auto metallicRoughnessSlot = invalidMetallicRoughnessJson.find(
        "\"metallicRoughnessTexture\":{\"index\":0}");
    assert(metallicRoughnessSlot != std::string::npos);
    invalidMetallicRoughnessJson.replace(
        metallicRoughnessSlot, std::string("\"metallicRoughnessTexture\":{\"index\":0}").size(),
        "\"metallicRoughnessTexture\":{\"index\":9}");
    std::ofstream(root / "assets/invalid-metallic-roughness.gltf") << invalidMetallicRoughnessJson;
    const auto invalidMetallicRoughness = shinkou::editor::load_editor_model_preview(
        files, "assets/invalid-metallic-roughness.gltf", 54, 114);
    assert(!invalidMetallicRoughness.snapshot &&
           invalidMetallicRoughness.error.find("metallicRoughnessTexture index is invalid") !=
               std::string::npos);

    std::atomic_bool cancelled{true};
    const auto cancelledResult = shinkou::editor::load_editor_model_preview(
        files, "assets/triangle.glb", 6, 12, &cancelled);
    assert(!cancelledResult.snapshot && cancelledResult.error.find("cancelled") != std::string::npos);

    const auto broken = shinkou::editor::load_editor_model_preview(files, "assets/broken.glb", 7, 13);
    assert(!broken.snapshot && broken.error.find("GLB") != std::string::npos);
    auto unsafeJson = triangle_json();
    const auto imageUri = unsafeJson.find("textures/albedo.png");
    assert(imageUri != std::string::npos);
    unsafeJson.replace(imageUri, std::string("textures/albedo.png").size(), "../outside.png");
    std::ofstream(root / "assets/unsafe-image.gltf") << unsafeJson;
    const auto unsafe = shinkou::editor::load_editor_model_preview(files, "assets/unsafe-image.gltf", 8, 14);
    assert(!unsafe.snapshot && unsafe.error.find("project-relative") != std::string::npos);
    const auto outside = shinkou::editor::load_editor_model_preview(files, "../outside.glb", 9, 15);
    assert(!outside.snapshot && !outside.error.empty());
    std::filesystem::remove_all(root, cleanup);
    std::cout << "Editor glTF/GLB preview provider passed\n";
    return 0;
}
