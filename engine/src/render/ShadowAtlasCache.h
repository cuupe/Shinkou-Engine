#pragma once

#include "StaticCasterStream.h"
#include "shinkou/render/PbrRenderPipeline.h"
#include "shinkou/render/Renderer.h"
#include <cstring>
#include <unordered_map>

namespace shinkou::render::detail {

// One snapshot per persistent depth atlas. The snapshot is tentative from
// prepare() until successful submission. A discarded frame cannot become a hit.
class ShadowAtlasCache {
    struct Input {
        ResourceHandle handle;
        std::uint64_t revision;
    };
    struct Caster {
        math::Mat4 transform;
        std::uint32_t vertex, index, surface, first, count, views;
        std::int32_t offset;
        bool matches(const MeshDraw &draw, ResourceHandle material, unsigned mask) const {
            return vertex == draw.vertexBuffer.id && index == draw.indexBuffer.id &&
                   surface == material.id && first == draw.firstIndex && count == draw.indexCount &&
                   views == mask && offset == draw.vertexOffset &&
                   !std::memcmp(transform.m, draw.transform.m, sizeof(transform.m));
        }
    };
    const Renderer *owner_{};
    std::uint64_t device_{}, world_{}, write_{}, generation_{};
    std::array<double, 3> origin_{};
    ResourceHandle atlas_{}, fallback_{};
    std::vector<ShadowCascade> layout_;
    std::vector<Caster> casters_;
    std::shared_ptr<const StaticCasterStream> compact_;
    std::unordered_map<std::uint32_t, Input> inputs_;
    bool valid_{}, pending_{};
    ShadowReuseStats stats_{};

    bool remember(ResourceHandle h) {
        if (!h) return false;
        if (inputs_.find(h.id) != inputs_.end()) return true;
        const auto version = owner_->retained_data_revision(h);
        const auto *desc = owner_->resource_description(h);
        if (!version || !desc) return false;
        if (const auto *buffer = std::get_if<BufferDesc>(desc)) {
            if (buffer->storageBuffer) return false;
        } else if (const auto *image = std::get_if<TextureDesc>(desc)) {
            if (image->storage || image->renderTarget || image->depthStencil) return false;
        }
        inputs_.emplace(h.id, Input{h, version});
        if (const auto *program = std::get_if<PipelineDesc>(desc)) {
            for (auto shader : {program->vertexShader, program->fragmentShader})
                if (shader && !remember({shader, ResourceKind::Shader})) return false;
        }
        return true;
    }

    bool surface_inputs(ResourceHandle surface, const PbrMaterialLibrary &materials) {
        if (inputs_.find(surface.id) != inputs_.end()) return true;
        if (!remember(surface)) return false;
        bool masked = false;
        auto pipeline = materials.depth_pipeline(surface, masked);
        const auto instance = compact_ ? materials.translation_depth_pipeline(surface)
                                       : materials.instanced_depth_pipeline(surface);
        if (instance) pipeline = instance;
        if (!remember(pipeline ? pipeline : fallback_)) return false;
        if (!masked) return true;
        // Exactly the three bindings consumed by DepthPass::material.
        const auto &desc = std::get<MaterialDesc>(*owner_->resource_description(surface));
        unsigned slots = 0;
        for (const auto &b : desc.bindings) {
            if (b.space || (b.slot != 0 && b.slot != 1 && b.slot != 4)) continue;
            if ((slots & (1u << b.slot)) || !b.resources.empty() || !remember(b.resource))
                return false;
            slots |= 1u << b.slot;
        }
        return !desc.bindless && slots == 0x13;
    }

    bool same_layout(const std::vector<ShadowCascade> &layout) const {
        if (layout.size() != layout_.size()) return false;
        for (std::size_t i = 0; i < layout.size(); ++i) {
            const auto &a = layout_[i], &b = layout[i];
            if (a.index != b.index || a.atlasX != b.atlasX || a.atlasY != b.atlasY ||
                a.atlasSize != b.atlasSize || a.atlasLight != b.atlasLight ||
                a.cubeFace != b.cubeFace ||
                std::memcmp(a.viewProjection.m, b.viewProjection.m, sizeof(a.viewProjection.m)))
                return false;
        }
        return true;
    }

    bool unchanged(const RenderGraph &graph) const {
        for (const auto &entry : inputs_)
            if (owner_->retained_data_revision(entry.second.handle) != entry.second.revision)
                return false;
        // Renderer revisions cover previously submitted graphs. A pending
        // producer in this graph has not bumped its revision yet.
        for (const auto &pass : graph.passes())
            for (const auto &access : pass.accesses) {
                const auto use = access.usage;
                if (use != ResourceUsage::CopyDestination && use != ResourceUsage::ShaderWrite &&
                    use != ResourceUsage::StorageWrite && use != ResourceUsage::DepthStencil &&
                    (use < ResourceUsage::ColorAttachment0 || use > ResourceUsage::ColorAttachment7))
                    continue;
                if (access.resource.id == atlas_.id || inputs_.count(access.resource.id))
                    return false;
            }
        return true;
    }

  public:
    ShadowReuseStats stats() const noexcept { return stats_; }
    void invalidate() noexcept { valid_ = pending_ = false; }
    void begin_frame() noexcept {
        if (pending_) invalidate();
        stats_ = {};
    }

    template<class Visibility>
    bool prepare(const Renderer &renderer, const RenderGraph &graph, const RenderScene &scene,
                 const std::vector<ShadowCascade> &layout, ResourceHandle target,
                 ResourceHandle fallback, const PbrMaterialLibrary &materials, Visibility visibility,
                 const std::shared_ptr<const StaticCasterStream> &compact = {}) {
        const bool stableLayout = same_layout(layout);
        const auto currentWrite = renderer.last_gpu_write(target);
        bool equal = valid_ && owner_ == &renderer && device_ == renderer.device_generation() &&
                     world_ == scene.world_id() && origin_ == scene.view().worldOrigin &&
                     atlas_.id == target.id && fallback_.id == fallback.id &&
                     write_ == currentWrite && stableLayout;
        invalidate();
        stats_.tiles = layout.size();
        if (scene.has_deformed_shadow_casters()) return false;
        // Compare depth-affecting data, not camera motion or shading parameters.
        // Keep only one copy, invalidating it before any potentially throwing edit.
        const auto entries = compact ? compact->runs.size() : scene.shadow_meshes().size();
        // A moving sun or cascade changes the exact projection every frame.
        // Avoid copying tens of MiB of caster state for a guaranteed miss.
        // Remember only the new layout until it repeats, then rebuild and
        // validate a complete snapshot before allowing any subsequent hit.
        if ((compact ? compact->translations.size() : entries) >= 32768 && !layout_.empty() && !stableLayout) {
            layout_ = layout;
            return false;
        }
        // A run boundary change can assign an unchanged translation to a
        // different surface or tile. Compare both the boundaries and payload.
        if (equal && bool(compact) != bool(compact_)) equal = false;
        if (equal && compact) {
            equal = entries == compact_->runs.size() &&
                    compact->translations.size() == compact_->translations.size() &&
                    !std::memcmp(compact->translations.data(), compact_->translations.data(),
                                 compact->translations.size()*sizeof(math::Vec4));
            for (std::size_t i = 0; equal && i < entries; ++i) {
                const auto &a = compact->runs[i], &b = compact_->runs[i];
                equal = a.first == b.first && a.count == b.count &&
                        a.surface.id == b.surface.id && a.views == b.views;
            }
        }
        compact_ = compact;
        std::size_t count = 0;
        ResourceHandle previousSurface;
        bool casts = false;
        for (std::size_t i = 0; i < entries; ++i) {
            const auto mask = visibility(i);
            if (!mask) continue;
            const auto surface = compact ? compact->runs[i].surface : scene.shadow_materials()[i];
            if (!previousSurface || previousSurface.id != surface.id) {
                previousSurface = surface;
                casts = materials.casts_shadow(previousSurface);
            }
            if (!casts) continue;
            stats_.casters += compact ? compact->runs[i].count : 1;
            const auto &draw = compact ? compact->runs[i].draw : scene.shadow_meshes()[i];
            if (draw.instanceCount != 1 || draw.firstInstance || !draw.vertexBindings.empty())
                return false;
            if (count == casters_.size() || !casters_[count].matches(draw, surface, mask)) {
                equal = false;
                Caster next{draw.transform, draw.vertexBuffer.id, draw.indexBuffer.id, surface.id,
                            draw.firstIndex, draw.indexCount, mask, draw.vertexOffset};
                if (count == casters_.size()) casters_.push_back(next);
                else casters_[count] = next;
            }
            ++count;
        }
        equal = equal && count == casters_.size();
        casters_.resize(count);
        generation_ = graph.generation();
        if (equal && unchanged(graph)) {
            stats_.reused = stats_.cacheable = pending_ = true;
            return true;
        }
        owner_ = &renderer;
        atlas_ = target;
        fallback_ = fallback;
        device_ = renderer.device_generation();
        world_ = scene.world_id();
        origin_ = scene.view().worldOrigin;
        write_ = currentWrite;
        layout_ = layout;
        inputs_.clear();
        const Caster *previous = nullptr;
        for (const auto &caster : casters_) {
            if ((!previous || previous->vertex != caster.vertex) &&
                !remember({caster.vertex, ResourceKind::Buffer}))
                return false;
            if ((!previous || previous->index != caster.index) &&
                !remember({caster.index, ResourceKind::Buffer}))
                return false;
            if ((!previous || previous->surface != caster.surface) &&
                !surface_inputs({caster.surface, ResourceKind::Material}, materials))
                return false;
            previous = &caster;
        }
        stats_.cacheable = pending_ = unchanged(graph);
        return false;
    }

    void complete(bool submitted) noexcept {
        valid_ = submitted && pending_ && owner_->device_generation() == device_ &&
                 owner_->graph().generation() == generation_;
        pending_ = false;
        if (!valid_) return;
        const auto current = owner_->last_gpu_write(atlas_);
        if (!current || ((current == write_) != stats_.reused)) {
            invalidate();
            return;
        }
        // Extra writes appended by the host after pipeline construction must
        // not certify a cleared or replaced atlas for the next frame.
        std::size_t writes = 0;
        for (const auto &pass : owner_->graph().passes())
            for (const auto &access : pass.accesses)
                if (access.resource.id == atlas_.id && access.usage != ResourceUsage::ShaderRead &&
                    access.usage != ResourceUsage::CopySource)
                    ++writes;
        valid_ = writes == (stats_.reused ? 0 : layout_.size());
        write_ = current;
    }
};
} // namespace shinkou::render::detail
