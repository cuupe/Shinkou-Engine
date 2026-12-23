#include "shinkou/editor/EditorModelPreviewScene.h"
#include "shinkou/render/SkinDeformation.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <utility>

namespace shinkou::editor {
namespace {

constexpr std::size_t kMaxProjectedSegments = 8192;
constexpr float kMinDistance = 0.75f;
constexpr float kMaxDistance = 8.0f;
constexpr float kMinPitch = -1.45f;
constexpr float kMaxPitch = 1.45f;

// Shared vertices get the area-weighted normal of the deformed surface. Scale
// before normalizing so very small models don't inherit a fixed world normal.
void derive_normals(const std::vector<math::Vec3> &points,
                    const std::vector<std::uint32_t> &indices,
                    std::vector<math::Vec3> &normals) {
    normals.assign(points.size(), math::Vec3{});
    for (std::size_t i = 0; i + 2 < indices.size(); i += 3) {
        const auto a = indices[i], b = indices[i + 1], c = indices[i + 2];
        if (a >= points.size() || b >= points.size() || c >= points.size())
            continue;
        const auto area = math::Cross(points[b] - points[a], points[c] - points[a]);
        normals[a] += area;
        normals[b] += area;
        normals[c] += area;
    }
    for (auto &n : normals) {
        const float largest = std::max({std::abs(n.x), std::abs(n.y), std::abs(n.z)});
        if (largest > 0 && math::IsFinite(largest)) {
            const math::Vec3 scaled{n.x / largest, n.y / largest, n.z / largest};
            const auto length2 = math::LengthSquared(scaled);
            if (math::IsFinite(length2)) {
                n = scaled * (1.0f / std::sqrt(length2));
                continue;
            }
        }
        n = {0, 0, 1};
    }
}

std::uint64_t mix(std::uint64_t value, std::uint64_t input) noexcept {
    value ^= input + 0x9e3779b97f4a7c15ull + (value << 6u) + (value >> 2u);
    return value;
}

std::uint64_t projection_revision(std::uint64_t geometryRevision,
                                  const EditorModelPreviewCameraState &camera,
                                  std::uint64_t animationRevision) noexcept {
    std::uint32_t yawBits = 0;
    std::uint32_t pitchBits = 0;
    std::uint32_t distanceBits = 0;
    static_assert(sizeof(yawBits) == sizeof(camera.yaw));
    std::memcpy(&yawBits, &camera.yaw, sizeof(yawBits));
    std::memcpy(&pitchBits, &camera.pitch, sizeof(pitchBits));
    std::memcpy(&distanceBits, &camera.distance, sizeof(distanceBits));
    auto result = mix(0xcbf29ce484222325ull, geometryRevision);
    result = mix(result, animationRevision);
    result = mix(result, yawBits);
    result = mix(result, pitchBits);
    result = mix(result, distanceBits);
    return result == 0 ? 1 : result;
}

} // namespace

bool EditorModelPreviewCameraState::valid() const noexcept {
    return std::isfinite(yaw) && std::isfinite(pitch) && std::isfinite(distance) &&
           pitch >= kMinPitch && pitch <= kMaxPitch && distance >= kMinDistance &&
           distance <= kMaxDistance;
}

void EditorModelPreviewScene::clear() noexcept {
    snapshot_.reset();
    wireSegments_.reset();
    transformedVertices_.reset();
    camera_ = {};
    projectionRevision_ = 0;
    clear_animation();
}

void EditorModelPreviewScene::set_snapshot(
    std::shared_ptr<const EditorModelPreviewSnapshot> snapshot) noexcept {
    if (snapshot_ && snapshot && snapshot_->revision == snapshot->revision)
        return;
    snapshot_ = std::move(snapshot);
    camera_ = {};
    clear_animation();
    if (snapshot_ && snapshot_->animationSkeleton &&
        animator_.set_skeleton(*snapshot_->animationSkeleton) && snapshot_->animations) {
        for (std::size_t index = 0; index < snapshot_->animations->size(); ++index) {
            if ((*snapshot_->animations)[index].cpuPlayable &&
                select_animation(static_cast<std::int32_t>(index)))
                return; // select_animation has already rebuilt the projection
        }
    }
    rebuild_projection();
}

void EditorModelPreviewScene::clear_animation() noexcept {
    animator_ = {};
    edited_.reset();
    bakeGeneration_ = 0;
    skinPalette_.clear();
    transformedVertices_.reset();
    transformedNormals_.reset();
    animationIndex_ = -1;
    animationRevision_ = 0;
}

void EditorModelPreviewScene::reset_camera() noexcept {
    camera_ = {};
    rebuild_projection();
}

void EditorModelPreviewScene::orbit(ui::Vec2 delta) noexcept {
    if (!snapshot_ || !snapshot_->valid() || !std::isfinite(delta.x) || !std::isfinite(delta.y))
        return;
    camera_.yaw = math::Wrap(camera_.yaw + delta.x * 0.01f, -math::Pi, math::Pi);
    camera_.pitch = std::clamp(camera_.pitch + delta.y * 0.01f, kMinPitch, kMaxPitch);
    rebuild_projection();
}

void EditorModelPreviewScene::zoom(float wheelDelta) noexcept {
    if (!snapshot_ || !snapshot_->valid() || !std::isfinite(wheelDelta))
        return;
    camera_.distance =
        std::clamp(camera_.distance * std::exp(-wheelDelta * 0.08f), kMinDistance, kMaxDistance);
    rebuild_projection();
}

bool EditorModelPreviewScene::select_animation(std::int32_t index) noexcept {
    if (!snapshot_ || !snapshot_->animations || !snapshot_->animationSkeleton || index < 0 ||
        static_cast<std::size_t>(index) >= snapshot_->animations->size())
        return false;
    const auto &animation = (*snapshot_->animations)[static_cast<std::size_t>(index)];
    if (!animation.cpuPlayable || !animation.cpuClip ||
        !animator_.set_clip(animation.cpuClip.get()))
        return false;
    if (animator_.layers()) {
        animator_.set_layers({});
        animator_.evaluate();
    }
    animator_.set_playback_mode(animation::PlaybackMode::Loop);
    animator_.play();
    animationIndex_ = index;
    edited_.reset();
    bakeGeneration_ = 0;
    animationRevision_ = animationRevision_ == std::numeric_limits<std::uint64_t>::max()
                             ? 1
                             : animationRevision_ + 1;
    rebuild_projection();
    return true;
}

bool EditorModelPreviewScene::preview_take(std::shared_ptr<const animation::AnimationClip> clip,
                                           float time, unsigned bakeGeneration) {
    if (!snapshot_ || !clip || !animator_.set_clip(clip.get()))
        return false;
    edited_ = std::move(clip);
    bakeGeneration_ = bakeGeneration;
    animator_.pause();
    seek_animation(time);
    return true;
}

bool EditorModelPreviewScene::preview_weight(std::size_t index, float value) {
    return animator_.set_layer_weight(index, value) && preview_layers(animator_.layers());
}

bool EditorModelPreviewScene::preview_layers(std::shared_ptr<const animation::AnimationLayers> layers) {
    if (!animator_.clip() || !animator_.set_layers(std::move(layers)))
        return false;
    animator_.evaluate();
    animationRevision_ = animationRevision_ == std::numeric_limits<std::uint64_t>::max()
                             ? 1 : animationRevision_ + 1;
    rebuild_projection();
    return true;
}

void EditorModelPreviewScene::play_animation() noexcept {
    if (!animator_.clip())
        return;
    animator_.play();
}

void EditorModelPreviewScene::pause_animation() noexcept {
    if (!animator_.clip())
        return;
    animator_.pause();
}

void EditorModelPreviewScene::toggle_animation() noexcept {
    if (animator_.playing())
        pause_animation();
    else
        play_animation();
}

void EditorModelPreviewScene::seek_animation(float seconds) noexcept {
    if (!animator_.clip() || !std::isfinite(seconds))
        return;
    animator_.seek(seconds);
    animationRevision_ = animationRevision_ == std::numeric_limits<std::uint64_t>::max()
                             ? 1
                             : animationRevision_ + 1;
    rebuild_projection();
}

void EditorModelPreviewScene::advance_animation(float deltaSeconds) noexcept {
    if (!animator_.clip() || !std::isfinite(deltaSeconds))
        return;
    const auto before = animator_.time();
    animator_.update(std::clamp(deltaSeconds, -0.5f, 0.5f));
    if (before == animator_.time())
        return;
    animationRevision_ = animationRevision_ == std::numeric_limits<std::uint64_t>::max()
                             ? 1
                             : animationRevision_ + 1;
    rebuild_projection();
}

void EditorModelPreviewScene::rebuild_projection() noexcept {
    if (!snapshot_ || !snapshot_->valid()) {
        wireSegments_.reset();
        projectionRevision_ = 0;
        return;
    }
    const auto &vertices = *snapshot_->vertices;
    const auto &indices = *snapshot_->indices;
    // Camera-only changes reuse both immutable buffers. Prior scene states can outlive us.
    if (!snapshot_->morphs && (!animator_.skeleton() || (!snapshot_->skin && !snapshot_->vertexBones))) {
        transformedVertices_ = snapshot_->vertices;
        transformedNormals_ = snapshot_->normals;
    } else if (!transformedVertices_ || transformedRevision_ != animationRevision_) {
        auto points = std::make_shared<std::vector<math::Vec3>>(vertices);
        const bool authoredNormals = snapshot_->normals && snapshot_->normals->size() == vertices.size();
        auto normals = std::make_shared<std::vector<math::Vec3>>();
        if (authoredNormals)
            *normals = *snapshot_->normals;
        if (const auto &morphs = snapshot_->morphs) {
            morphWeights_ = morphs->defaultWeights;
            if (animationIndex_ >= 0 && animator_.clip()) {
                const auto &slots = (*snapshot_->animations)[animationIndex_].morphSlots;
                for (std::size_t i = 0; i < slots.size(); ++i) {
                    if (slots[i] < morphWeights_.size()) {
                        auto &weight = morphWeights_[slots[i]];
                        weight = animator_.clip()->sample_curve(i, animator_.time(), weight);
                    }
                }
            }
            bool normalsChanged = false;
            for (const auto &target : morphs->targets) {
                if (target.weight >= morphWeights_.size() || target.vertexOffset > points->size() ||
                    target.positionDeltas.size() > points->size() - target.vertexOffset ||
                    target.normalDeltas.size() > points->size() - target.vertexOffset)
                    continue;
                const float weight = morphWeights_[target.weight];
                if (weight == 0 || !math::IsFinite(weight))
                    continue;
                for (std::size_t i = 0; i < target.positionDeltas.size(); ++i)
                    (*points)[target.vertexOffset + i] += target.positionDeltas[i] * weight;
                if (authoredNormals && !target.normalDeltas.empty()) {
                    normalsChanged = true;
                    for (std::size_t i = 0; i < target.normalDeltas.size(); ++i)
                        (*normals)[target.vertexOffset + i] += target.normalDeltas[i] * weight;
                }
            }
            // All morphs precede skinning. Cancellation of opposing normals
            // falls back to the authored normal, preserving valid lighting.
            if (normalsChanged) {
                for (std::size_t i = 0; i < normals->size(); ++i) {
                    const auto n = math::Normalize((*normals)[i]);
                    (*normals)[i] = math::LengthSquared(n) > 0 ? n : (*snapshot_->normals)[i];
                }
            }
        }
        const auto deform = [&](std::size_t i, const animation::SkinWeights &weights,
                                const animation::SkinMatrix *palette) {
            const auto vertex = render::deform_pbr_vertex(
                {(*points)[i], {}, (*normals)[i]}, weights, palette);
            (*points)[i] = vertex.position;
            (*normals)[i] = vertex.normal;
        };
        if (const auto &skin = snapshot_->skin) {
            skinPalette_.resize(skin->joint_count());
            if (skin->vertex_count() == points->size() &&
                skin->build_palette(animator_.pose(), {skinPalette_.data(), skinPalette_.size()})) {
                if (authoredNormals) {
                    for (std::size_t i = 0; i < points->size(); ++i)
                        if (skin->weights()[i].count)
                            deform(i, skin->weights()[i], skinPalette_.data());
                } else {
                    skin->skin_positions({skinPalette_.data(), skinPalette_.size()},
                                         {points->data(), points->size()}, {points->data(), points->size()});
                }
            }
        }
        const auto &model = animator_.pose().model;
        if (const auto &bones = snapshot_->vertexBones) {
            const auto count = std::min(vertices.size(), bones->size());
            animation::SkinWeights rigid{};
            rigid.count = 1;
            rigid.weights[0] = 1;
            animation::SkinMatrix matrix{};
            auto previous = animation::InvalidBone;
            for (std::size_t i = 0; i < count; ++i) {
                const auto bone = (*bones)[i];
                if (bone >= model.size())
                    continue;
                if (!authoredNormals) {
                    (*points)[i] = math::TransformPoint(model[bone], (*points)[i]);
                    continue;
                }
                // A rigid mesh is a one-joint skin. Share the PBR inverse
                // transpose policy, including nonuniform and mirrored scales.
                if (previous != bone) {
                    const auto &m = model[bone];
                    for (int r = 0; r < 3; ++r)
                        matrix.rows[r] = {m(r, 0), m(r, 1), m(r, 2), m(r, 3)};
                    previous = bone;
                }
                deform(i, rigid, &matrix);
            }
        }
        if (!authoredNormals)
            derive_normals(*points, indices, *normals);
        transformedVertices_ = std::move(points);
        transformedNormals_ = std::move(normals);
        transformedRevision_ = animationRevision_;
    }
    const auto transformed = [&](std::size_t index) {
        return index < transformedVertices_->size() ? (*transformedVertices_)[index] : math::Vec3{};
    };
    math::Vec3 minimum{std::numeric_limits<float>::max(), std::numeric_limits<float>::max(),
                       std::numeric_limits<float>::max()};
    math::Vec3 maximum{std::numeric_limits<float>::lowest(), std::numeric_limits<float>::lowest(),
                       std::numeric_limits<float>::lowest()};
    for (std::size_t index = 0; index < vertices.size(); ++index) {
        const auto point = transformed(index);
        minimum.x = std::min(minimum.x, point.x);
        minimum.y = std::min(minimum.y, point.y);
        minimum.z = std::min(minimum.z, point.z);
        maximum.x = std::max(maximum.x, point.x);
        maximum.y = std::max(maximum.y, point.y);
        maximum.z = std::max(maximum.z, point.z);
    }
    const math::Vec3 center{(minimum.x + maximum.x) * 0.5f, (minimum.y + maximum.y) * 0.5f,
                            (minimum.z + maximum.z) * 0.5f};
    const math::Vec3 extent{maximum.x - minimum.x, maximum.y - minimum.y, maximum.z - minimum.z};
    const float radius = std::max(1.0e-6f, 0.5f * math::Length(extent));
    const auto rotation = math::FromAxisAngle({0.0f, 1.0f, 0.0f}, camera_.yaw) *
                          math::FromAxisAngle({1.0f, 0.0f, 0.0f}, camera_.pitch);
    const float scale = std::clamp(1.15f / camera_.distance, 0.08f, 2.0f) / radius;
    auto projected = std::make_shared<std::vector<ui::Vec2>>();
    projected->reserve(std::min<std::size_t>(indices.size() * 2u, kMaxProjectedSegments * 2u));
    const auto project = [&](std::uint32_t index) {
        if (index >= vertices.size())
            return ui::Vec2{0.5f, 0.5f};
        const auto view = math::Rotate(rotation, transformed(index) - center);
        return ui::Vec2{0.5f + view.x * scale, 0.5f - view.y * scale};
    };
    for (std::size_t index = 0;
         index + 2 < indices.size() && projected->size() < kMaxProjectedSegments * 2u; index += 3) {
        const auto a = indices[index];
        const auto b = indices[index + 1];
        const auto c = indices[index + 2];
        projected->push_back(project(a));
        projected->push_back(project(b));
        projected->push_back(project(b));
        projected->push_back(project(c));
        projected->push_back(project(c));
        projected->push_back(project(a));
    }
    wireSegments_ = std::move(projected);
    projectionRevision_ = projection_revision(snapshot_->revision, camera_, animationRevision_);
}

std::shared_ptr<const EditorModelPreviewSceneState> EditorModelPreviewScene::state() const {
    if (!snapshot_ || !snapshot_->valid() || !wireSegments_ || projectionRevision_ == 0)
        return {};
    auto result = std::make_shared<EditorModelPreviewSceneState>();
    result->geometryRevision = snapshot_->revision;
    result->projectionRevision = projectionRevision_;
    result->animationRevision = animationRevision_;
    result->camera = camera_;
    result->wireSegments = wireSegments_;
    result->transformedVertices = transformedVertices_;
    result->transformedNormals = transformedNormals_;
    result->animationIndex = animationIndex_;
    result->animationTime = animator_.clip() ? animator_.time() : 0.0f;
    result->animationDuration = animator_.clip() ? animator_.clip()->duration() : 0.0f;
    result->animationPlaying = animator_.clip() && animator_.playing();
    result->animationPlayable = animator_.clip() != nullptr;
    return result;
}

} // namespace shinkou::editor
