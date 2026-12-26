#pragma once
#include "DxrLighting.h"
#include "shinkou/render/Renderer.h"
#include <array>
#include <cstring>
#include <unordered_map>

namespace shinkou::render::ray_detail {

// Extraction versions cover ordered draws, transforms and ranges. The bytes
// behind a persistent handle and the lighting material table can still change
// independently. Record just the distinct inputs consumed by ray shading.
class RayInputSnapshot {
    struct Material {
        std::array<float, 11> values{};
        ResourceHandle texture{};
        std::uint64_t textureRevision{};
        bool registered{}, visible{}, masked{};
        float cutoff{};

        static Material read(const Renderer &renderer, const RayMaterials &library, unsigned id) {
            const auto found = library.find(id);
            if (found == library.end())
                return {};
            const auto &m = found->second;
            // Visibility itself is tracked. Hidden materials consume neither
            // geometry nor texture data until the next visibility change.
            if (!m.visibleInRays) {
                Material hidden;
                hidden.registered = true;
                return hidden;
            }
            const auto &c = m.baseColorFactor;
            const auto &e = m.emissiveFactor;
            return {{c.x, c.y, c.z, c.w, e.x, e.y, e.z, m.emissiveStrength, m.roughness,
                     m.metallic, m.indirectDiffuseScale},
                    m.baseColorTexture, renderer.retained_data_revision(m.baseColorTexture),
                    true, m.visibleInRays, m.alphaTest, m.alphaCutoff};
        }
        bool operator==(const Material &rhs) const noexcept {
            return registered == rhs.registered && visible == rhs.visible && masked == rhs.masked &&
                   texture.id == rhs.texture.id && texture.kind == rhs.texture.kind &&
                   textureRevision == rhs.textureRevision &&
                   !std::memcmp(&cutoff, &rhs.cutoff, sizeof(cutoff)) &&
                   !std::memcmp(values.data(), rhs.values.data(), sizeof(float) * values.size());
        }
    };

    const Renderer *owner_{};
    std::uint64_t device_{}, revision_{}, staticRevision_{};
    std::size_t dynamicCount_{};
    std::unordered_map<unsigned, std::uint64_t> buffers_;
    std::unordered_map<unsigned, Material> materials_;
    unsigned vertex_{}, index_{}, material_{};
    bool recording_{}, hidden_{};

    bool same_inputs(const Renderer &renderer, const RenderScene &scene, const RayMaterials &library) const {
        if (!revision_ || !scene.geometry_revision() || owner_ != &renderer ||
            device_ != renderer.device_generation() ||
            scene.static_geometry_revision() != staticRevision_ || scene.ray_dynamic_count() != dynamicCount_)
            return false;
        for (const auto &[id, version] : buffers_)
            if (renderer.retained_data_revision({id, ResourceKind::Buffer}) != version)
                return false;
        for (const auto &[id, material] : materials_)
            if (!(material == Material::read(renderer, library, id)))
                return false;
        return true;
    }

  public:
    bool matches(const Renderer &renderer, const RenderScene &scene, const RayMaterials &library) const {
        return revision_ == scene.geometry_revision() && same_inputs(renderer, scene, library);
    }

    // The static revision covers draw order, rebasing and page lifetime.
    // Dynamic descriptors and stream sharing are checked separately by the packer.
    bool matches_static(const Renderer &renderer, const RenderScene &scene,
                        const RayMaterials &library) const {
        return staticRevision_ && dynamicCount_ && revision_ != scene.geometry_revision() &&
               same_inputs(renderer, scene, library);
    }

    void begin(const Renderer &renderer, const RenderScene &scene) {
        revision_ = 0;
        recording_ = scene.geometry_revision() != 0;
        owner_ = &renderer;
        device_ = renderer.device_generation();
        vertex_ = index_ = material_ = 0;
        hidden_ = false;
        buffers_.clear();
        materials_.clear();
    }

    void observe(const Renderer &renderer, const RayMaterials &library, const MeshDraw &draw,
                 ResourceHandle material) {
        if (!recording_) return;
        if (material.id != material_) {
            material_ = material.id;
            auto [entry, added] = materials_.try_emplace(material_);
            if (added) entry->second = Material::read(renderer, library, material_);
            // The CPU reference path renders unregistered materials as gray.
            hidden_ = entry->second.registered && !entry->second.visible;
        }
        if (hidden_) return;
        const auto buffer = [&](ResourceHandle handle, unsigned &last) {
            if (handle.id == last) return;
            last = handle.id;
            auto [entry, added] = buffers_.try_emplace(last);
            if (added) entry->second = renderer.retained_data_revision(handle);
        };
        buffer(draw.vertexBuffer, vertex_);
        buffer(draw.indexBuffer, index_);
    }

    void finish(const RenderScene &scene) noexcept {
        revision_ = scene.geometry_revision();
        staticRevision_ = scene.static_geometry_revision();
        dynamicCount_ = scene.ray_dynamic_count();
        recording_ = false;
    }
};
} // namespace shinkou::render::ray_detail
