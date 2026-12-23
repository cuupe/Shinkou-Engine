#include "SkeletonPreview.h"
#include "shinkou/core/Hash.h"
#include "shinkou/editor/EditorModelPreview.h"
#include <algorithm>
#include <cmath>
#include <limits>
#include <ufbx.h>

namespace shinkou::editor {
namespace {

float fbx_float(double value) noexcept {
    return std::abs(value) <= 1e20 ? static_cast<float>(value)
                                   : std::numeric_limits<float>::quiet_NaN();
}

math::Transform fbx_transform(const ufbx_transform &t) noexcept {
    const auto vector = [](ufbx_vec3 v) -> math::Vec3 {
        return {fbx_float(v.x), fbx_float(v.y), fbx_float(v.z)};
    };
    const auto &q = t.rotation;
    return {vector(t.translation), {fbx_float(q.x), fbx_float(q.y), fbx_float(q.z), fbx_float(q.w)},
            vector(t.scale)};
}

math::Mat4 fbx_matrix(const ufbx_matrix &matrix) noexcept {
    auto result = math::Mat4::Identity();
    for (int col = 0; col < 4; ++col)
        for (int row = 0; row < 3; ++row)
            result(row, col) = fbx_float(matrix.cols[col].v[row]);
    return result;
}

// Preserve the shared world-space vertex buffer. Undo the original node transform
// for rigid meshes, or the complete geometry transform before each cluster bind.
void attach_fbx_animation(const ufbx_scene &scene, const std::vector<std::size_t> &starts,
                            const std::vector<std::uint32_t> &logicalVertices,
                            std::vector<EditorModelNodePreview> &nodes,
                            std::vector<EditorModelAnimationPreview> &animations,
                            EditorModelPreviewSnapshot &snapshot, const std::atomic_bool *cancel) {
    const auto count = scene.nodes.count;
    const bool motionOnly = !snapshot.vertexCount;
    if (animations.size() > 64 || count > 4096 || snapshot.vertexCount > 500000 ||
        scene.cache_deformers.count)
        return;
    const auto cancelled = [&] { return cancel && cancel->load(std::memory_order_relaxed); };
    auto skeleton = std::make_shared<animation::Skeleton>();
    std::vector<animation::SkinJoint> joints;
    std::vector<animation::SkinWeights> weights(snapshot.vertexCount);
    std::vector<bool> affectsMesh(count, motionOnly);
    for (const auto *node : scene.nodes) {
        const auto i = skeleton->bone_count();
        if (node->typed_id != i || node->inherit_mode != UFBX_INHERIT_MODE_NORMAL ||
            (node->parent && node->parent->typed_id >= i) || cancelled())
            return;
        skeleton->parents.push_back(node->parent ? static_cast<animation::BoneIndex>(
                                                       node->parent->typed_id)
                                                 : animation::InvalidBone);
        skeleton->names.push_back(nodes[i].name);
        skeleton->bindPose.push_back(fbx_transform(node->local_transform));
        skeleton->inverseBindMatrices.push_back(math::Mat4::Identity());
        const auto *mesh = node->mesh;
        if (!mesh)
            continue;
        if (mesh->skin_deformers.count > 1)
            return;
        const auto *skin = mesh->skin_deformers.count ? mesh->skin_deformers.data[0] : nullptr;
        const auto inverse = ufbx_matrix_invert(skin ? &node->geometry_to_world
                                                     : &node->node_to_world);
        if (ufbx_matrix_determinant(&inverse) == 0)
            return;
        const auto offset = joints.size();
        if (skin) {
            if ((skin->skinning_method != UFBX_SKINNING_METHOD_LINEAR &&
                 skin->skinning_method != UFBX_SKINNING_METHOD_RIGID) ||
                mesh->instances.count != 1 || !skin->clusters.count ||
                skin->clusters.count > 4096 - offset ||
                logicalVertices.size() != snapshot.vertexCount)
                return;
            for (const auto *cluster : skin->clusters) {
                const auto *bone = cluster->bone_node;
                if (!bone || bone->typed_id >= count)
                    return;
                affectsMesh[bone->typed_id] = true;
                const auto bind = ufbx_matrix_mul(&cluster->geometry_to_bone, &inverse);
                joints.push_back({static_cast<animation::BoneIndex>(bone->typed_id),
                                  fbx_matrix(bind)});
            }
        } else {
            if (offset >= 4096)
                return;
            affectsMesh[i] = true;
            skeleton->inverseBindMatrices[i] = fbx_matrix(inverse);
            joints.push_back({static_cast<animation::BoneIndex>(i), fbx_matrix(inverse)});
        }
        for (std::size_t v = starts[i]; v < starts[i + 1]; ++v) {
            if ((v & 1023) == 0 && cancelled())
                return;
            auto &out = weights[v];
            if (!skin) {
                out.count = 1;
                out.joints[0] = static_cast<animation::BoneIndex>(offset);
                out.weights[0] = 1;
                continue;
            }
            const auto index = logicalVertices[v];
            if (index >= skin->vertices.count)
                return;
            const auto vertex = skin->vertices.data[index];
            const std::size_t first = vertex.weight_begin;
            if (!vertex.num_weights || vertex.num_weights > out.weights.size() ||
                first > skin->weights.count || vertex.num_weights > skin->weights.count - first)
                return;
            out.count = static_cast<std::uint8_t>(vertex.num_weights);
            for (std::size_t k = 0; k < out.count; ++k) {
                const auto weight = skin->weights.data[first + k];
                if (weight.cluster_index >= skin->clusters.count)
                    return;
                out.joints[k] = static_cast<animation::BoneIndex>(offset + weight.cluster_index);
                out.weights[k] = fbx_float(weight.weight);
            }
        }
    }
    auto skin = std::make_shared<animation::SkinBinding>();
    if (!skeleton->valid() ||
        (!motionOnly && !skin->bind(*skeleton, std::move(joints), std::move(weights))))
        return;
    for (std::size_t i = count; i-- > 0;)
        if (affectsMesh[i] && skeleton->parents[i] != animation::InvalidBone)
            affectsMesh[skeleton->parents[i]] = true;

    // Bound the total work across takes. Evaluate only affected nodes, allowing
    // cancellation during sampling and preserving FBX pivots, layers and axis conversion.
    std::size_t remaining = 1000000;
    bool playable = false;
    for (std::size_t take = 0; take < animations.size(); ++take) {
        const auto *stack = scene.anim_stacks.data[take];
        auto &info = animations[take];
        const double duration = stack->time_end - stack->time_begin;
        if (!stack->anim || !(duration > 0 && duration <= 120) || stack->layers.count > 8)
            continue;
        std::vector<bool> active(count);
        bool supported = true;
        for (const auto *layer : stack->layers) {
            if (layer->anim_props.count > 4096) {
                supported = false;
                break;
            }
            for (const auto &prop : layer->anim_props) {
                const auto *node = ufbx_as_node(prop.element);
                const std::string_view name(prop.prop_name.data, prop.prop_name.length);
                if (!node || (name != UFBX_Lcl_Translation && name != UFBX_Lcl_Rotation &&
                              name != UFBX_Lcl_Scaling)) {
                    continue; // Property/visibility curves do not invalidate skeletal channels.
                }
                if (affectsMesh[node->typed_id])
                    active[node->typed_id] = true;
            }
        }
        const auto numNodes = static_cast<std::size_t>(std::count(active.begin(), active.end(), true));
        const auto frames = static_cast<std::size_t>(std::ceil(duration * 60));
        if (!supported || !numNodes || numNodes * (frames + 1) > remaining)
            continue;
        remaining -= numNodes * (frames + 1);
        auto clip = std::make_shared<animation::AnimationClip>(count);
        clip->set_name(info.name);
        clip->set_duration(info.duration);
        for (const auto *node : scene.nodes) {
            if (!active[node->typed_id])
                continue;
            auto &track = clip->track(node->typed_id);
            track.positions.reserve(frames + 1);
            track.rotations.reserve(frames + 1);
            track.scales.reserve(frames + 1);
            for (std::size_t frame = 0; frame <= frames; ++frame) {
                if (cancelled())
                    return;
                const double t = duration * (static_cast<double>(frame) / frames);
                const auto trs = fbx_transform(
                    ufbx_evaluate_transform(stack->anim, node, stack->time_begin + t));
                const float time = static_cast<float>(t);
                track.positions.push_back({time, trs.position});
                track.rotations.push_back({time, trs.rotation});
                track.scales.push_back({time, trs.scale});
            }
        }
        if (!clip->valid_for(*skeleton))
            continue;
        clip->compact_constant_keys();
        info.channelCount = info.samplerCount = info.playableChannelCount = numNodes * 3;
        info.cpuClip = std::move(clip);
        info.cpuPlayable = playable = true;
    }
    // A skinned model without takes can receive an external motion.
    // Unsupported takes must keep the previous static-preview fallback.
    if (!playable && (motionOnly || !animations.empty() || !scene.skin_deformers.count))
        return;
    for (std::size_t i = 0; i < count; ++i) {
        nodes[i].bone = static_cast<animation::BoneIndex>(i);
        if (skeleton->parents[i] != animation::InvalidBone)
            nodes[i].parent = skeleton->parents[i];
    }
    snapshot.animationSkeleton = std::move(skeleton);
    if (!motionOnly)
        snapshot.skin = std::move(skin);
}
} // namespace

EditorModelPreviewResult load_editor_fbx_preview(const FileSystemService &files,
                                                 std::string_view path, std::uint64_t generation,
                                                 std::uint64_t stamp,
                                                 const std::atomic_bool *cancel) {
    EditorModelPreviewResult result;
    result.path = path;
    result.generation = generation;
    result.sourceStamp = stamp;
    std::string bytes;
    bool truncated = false;
    if (!files.read_text_limited(std::filesystem::u8path(path), 128u * 1024u * 1024u, bytes,
                                 &truncated, &result.error))
        return result;
    if (truncated) {
        result.error = "FBX exceeds 128 MiB preview limit";
        return result;
    }
    if (cancel && cancel->load()) {
        result.error = "model preview cancelled";
        return result;
    }
    ufbx_load_opts opts{};
    opts.file_format = UFBX_FILE_FORMAT_FBX;
    opts.load_external_files = false;
    opts.ignore_embedded = true;
    opts.temp_allocator.memory_limit = 256u * 1024u * 1024u;
    opts.result_allocator.memory_limit = 256u * 1024u * 1024u;
    opts.target_axes = ufbx_axes_left_handed_y_up;
    opts.target_unit_meters = 1;
    opts.progress_cb.fn = [](void *user, const ufbx_progress *) {
        const auto *flag = static_cast<const std::atomic_bool *>(user);
        return flag && flag->load(std::memory_order_relaxed) ? UFBX_PROGRESS_CANCEL
                                                             : UFBX_PROGRESS_CONTINUE;
    };
    opts.progress_cb.user = const_cast<std::atomic_bool *>(cancel);
    ufbx_error error{};
    std::unique_ptr<ufbx_scene, decltype(&ufbx_free_scene)> scene(
        ufbx_load_memory(bytes.data(), bytes.size(), &opts, &error), ufbx_free_scene);
    if (!scene) {
        char message[512]{};
        ufbx_format_error(message, sizeof(message), &error);
        result.error = message;
        return result;
    }
    auto next = std::make_shared<EditorModelPreviewSnapshot>();
    auto vertices = std::make_shared<std::vector<math::Vec3>>();
    auto normals = std::make_shared<std::vector<math::Vec3>>();
    auto uv = std::make_shared<std::vector<math::Vec2>>();
    auto indices = std::make_shared<std::vector<std::uint32_t>>();
    auto materials = std::make_shared<std::vector<EditorModelMaterialPreview>>();
    auto nodes = std::make_shared<std::vector<EditorModelNodePreview>>();
    std::vector<std::size_t> starts;
    std::vector<std::uint32_t> logicalVertices;
    const bool recordVertices = scene->nodes.count <= 4096 && scene->skin_deformers.count;
    next->minX = next->minY = next->minZ = std::numeric_limits<float>::max();
    next->maxX = next->maxY = next->maxZ = std::numeric_limits<float>::lowest();
    for (auto *node : scene->nodes) {
        if (scene->nodes.count <= 4096)
            starts.push_back(vertices->size());
        if (cancel && cancel->load()) {
            result.error = "model preview cancelled";
            return result;
        }
        nodes->push_back({std::string(node->name.data, node->name.length), -1, node->mesh ? 0 : -1,
                          animation::InvalidBone});
        const auto *mesh = node->mesh;
        if (!mesh)
            continue;
        ++next->objectCount;
        if (mesh->max_face_triangles > 1000000 || mesh->num_triangles > 500000 ||
            vertices->size() + mesh->num_triangles * 3 > 1500000) {
            result.error = "FBX geometry exceeds preview budget";
            return result;
        }
        std::vector<std::uint32_t> tri(mesh->max_face_triangles * 3);
        const auto normalMatrix = ufbx_matrix_for_normals(&node->geometry_to_world);
        for (const auto face : mesh->faces) {
            if (cancel && cancel->load()) {
                result.error = "model preview cancelled";
                return result;
            }
            const auto count = ufbx_triangulate_face(tri.data(), tri.size(), mesh, face);
            for (std::size_t i = 0; i < count * 3u; ++i) {
                const auto p = ufbx_transform_position(
                    &node->geometry_to_world, ufbx_get_vertex_vec3(&mesh->vertex_position, tri[i]));
                if (!std::isfinite(p.x) || !std::isfinite(p.y) || !std::isfinite(p.z) ||
                    std::abs(p.x) > 1e20 || std::abs(p.y) > 1e20 || std::abs(p.z) > 1e20) {
                    result.error = "FBX contains invalid positions";
                    return result;
                }
                const math::Vec3 v{static_cast<float>(p.x), static_cast<float>(p.y),
                                   static_cast<float>(p.z)};
                indices->push_back(static_cast<std::uint32_t>(vertices->size()));
                vertices->push_back(v);
                if (recordVertices && vertices->size() <= 500000)
                    logicalVertices.push_back(mesh->vertex_indices.data[tri[i]]);
                next->minX = std::min(next->minX, v.x);
                next->maxX = std::max(next->maxX, v.x);
                next->minY = std::min(next->minY, v.y);
                next->maxY = std::max(next->maxY, v.y);
                next->minZ = std::min(next->minZ, v.z);
                next->maxZ = std::max(next->maxZ, v.z);
                if (mesh->vertex_normal.exists) {
                    const auto n = ufbx_transform_direction(
                        &normalMatrix, ufbx_get_vertex_vec3(&mesh->vertex_normal, tri[i]));
                    normals->push_back({static_cast<float>(n.x), static_cast<float>(n.y),
                                        static_cast<float>(n.z)});
                } else
                    normals->push_back({0, 1, 0});
                if (mesh->vertex_uv.exists) {
                    const auto t = ufbx_get_vertex_vec2(&mesh->vertex_uv, tri[i]);
                    uv->push_back({static_cast<float>(t.x), static_cast<float>(t.y)});
                } else
                    uv->push_back({0, 0});
                if (!mesh->vertex_normal.exists && i % 3 == 2) {
                    const auto end = vertices->size();
                    const auto &a = (*vertices)[end - 3];
                    const auto &b = (*vertices)[end - 2];
                    const auto &c = (*vertices)[end - 1];
                    const auto n = math::Normalize(math::Cross(b - a, c - a));
                    (*normals)[end - 3] = (*normals)[end - 2] = (*normals)[end - 1] = n;
                }
            }
        }
    }
    if (indices->empty() && (!scene->anim_stacks.count || !scene->nodes.count)) {
        result.error = "FBX contains no previewable triangles";
        return result;
    }
    for (const auto *m : scene->materials) {
        EditorModelMaterialPreview material;
        material.name.assign(m->name.data, m->name.length);
        const auto color = m->fbx.diffuse_color.value_vec3;
        if (m->fbx.diffuse_color.has_value)
            material.baseColorFactor = {static_cast<float>(color.x), static_cast<float>(color.y),
                                        static_cast<float>(color.z), 1};
        material.metallicFactor = static_cast<float>(m->pbr.metalness.value_real);
        material.roughnessFactor =
            m->pbr.roughness.has_value ? static_cast<float>(m->pbr.roughness.value_real) : 0.7f;
        materials->push_back(std::move(material));
    }
    auto wire = std::make_shared<std::vector<ui::Vec2>>();
    const float dx = std::max(1e-6f, next->maxX - next->minX),
                dy = std::max(1e-6f, next->maxY - next->minY);
    const auto project = [&](std::uint32_t i) {
        const auto &p = (*vertices)[i];
        return ui::Vec2{(p.x - next->minX) / dx, 1 - (p.y - next->minY) / dy};
    };
    for (std::size_t i = 0; i + 2 < indices->size() && wire->size() < 24000; i += 3)
        for (int j = 0; j < 3; ++j) {
            wire->push_back(project((*indices)[i + j]));
            wire->push_back(project((*indices)[i + (j + 1) % 3]));
        }
    auto hash = core::hash_string(path, core::legacyFnvOffset);
    hash ^= stamp;
    hash *= core::fnv1aPrime;
    next->revision = hash ? hash : 1;
    next->sourceFormat = "fbx";
    next->vertexCount = vertices->size();
    next->triangleCount = indices->size() / 3;
    next->meshCount = scene->meshes.count;
    next->primitiveCount = next->objectCount;
    next->materialCount = materials->size();
    next->vertices = vertices;
    next->indices = indices;
    next->normals = normals;
    next->textureCoordinates = uv;
    next->wireSegments = wire;
    next->materials = materials;
    next->nodes = nodes;
    auto animations = std::make_shared<std::vector<EditorModelAnimationPreview>>();
    for (const auto *stack : scene->anim_stacks) {
        EditorModelAnimationPreview a;
        a.name.assign(stack->name.data, stack->name.length);
        a.duration = static_cast<float>(stack->time_end - stack->time_begin);
        animations->push_back(std::move(a));
    }
    if (!starts.empty()) {
        starts.push_back(vertices->size());
        attach_fbx_animation(*scene, starts, logicalVertices, *nodes, *animations, *next, cancel);
    }
    if (cancel && cancel->load()) {
        result.error = "model preview cancelled";
        return result;
    }
    if (indices->empty() && !build_skeleton_preview(*next)) {
        result.error = "FBX has no previewable skeleton";
        return result;
    }
    next->animations = animations;
    next->animationCount = animations->size();
    result.snapshot = next;
    return result;
}
} // namespace shinkou::editor
