#include "shinkou/components/SpriteComponents.h"
#include "shinkou/components/AnimationComponents.h"
#include "shinkou/render/Renderer.h"
#include "shinkou/render/TextureModel.h"
#include <algorithm>
#include <cstring>
#include <tuple>
#include <unordered_map>

namespace shinkou::components {
namespace {
using math::Vec2;
using render::ResourceHandle;
using render::ResourceKind;
using render::ResourceUsage;

bool finite(Vec2 v) {
    return std::isfinite(v.x) && std::isfinite(v.y);
}

struct Basis {
    Vec2 origin, x, y;
    Vec2 point(Vec2 p) const { return origin + x * p.x + y * p.y; }
    Vec2 vector(Vec2 v) const { return x * v.x + y * v.y; }
    bool inverse(Basis &out) const {
        const double det = double(x.x) * y.y - double(x.y) * y.x;
        const double scale = double(math::Length(x)) * math::Length(y);
        if (!(std::abs(det) > 8 * std::numeric_limits<float>::epsilon() * scale))
            return false;
        out.x = {float(y.y / det), float(-x.y / det)};
        out.y = {float(-y.x / det), float(x.x / det)};
        out.origin = -out.vector(origin);
        return finite(out.x) && finite(out.y) && finite(out.origin);
    }
};

Basis xy(const math::Mat4 &m) {
    return {{m.m[12], m.m[13]}, {m.m[0], m.m[1]}, {m.m[4], m.m[5]}};
}

template <class T> render::BufferDesc geometry(const std::vector<T> &input, bool indices) {
    render::BufferDesc desc;
    desc.size = sizeof(T) * input.size();
    desc.stride = sizeof(T);
    desc.vertexBuffer = !indices;
    desc.indexBuffer = indices;
    desc.initialData.resize(desc.size);
    std::memcpy(desc.initialData.data(), input.data(), desc.size);
    return desc;
}
} // namespace

bool SpriteBatch::extract(const World &world, std::uint32_t width, std::uint32_t height,
                          const Camera2DComponent *camera) {
    sources_.clear();
    runs_.clear();
    const auto invalid = [&] {
        vertices_.clear();
        indices_.clear();
        return false;
    };
    // Quad topology is invariant. Overwrite the previous vertex prefix and
    // generate indices only for new quads at the end of a growing batch.
    std::uint32_t vertexCount = 0, indexCount = 0;
    width_ = width;
    height_ = height;
    if (!width || !height)
        return invalid();
    if (!camera)
        world.each_component<Camera2DComponent>([&](const auto &c) {
            if (c.is_active_and_enabled() &&
                (!camera || c.priority > camera->priority ||
                 (c.priority == camera->priority && c.id() < camera->id())))
                camera = &c;
        });
    // Work in pixels about viewport center until the final conversion to NDC.
    Basis view{{}, {1, 0}, {0, 1}};
    if (camera) {
        if (!camera->is_active_and_enabled() || &camera->game_object().world() != &world ||
            !camera->game_object().transform_component() || !(camera->height > 0) ||
            !std::isfinite(camera->height) ||
            !xy(camera->game_object().transform_component()->world_matrix()).inverse(view))
            return invalid();
        const float scale = float(height) / camera->height;
        if (!std::isfinite(scale))
            return invalid();
        view.origin *= scale;
        view.x *= scale;
        view.y *= scale;
    }
    const auto accept = [&](const SpriteStyle &s) {
        return s.material && s.material.kind == ResourceKind::Material && s.columns && s.rows &&
               (!camera || (camera->mask & s.mask)) && std::isfinite(s.tint.x) &&
               std::isfinite(s.tint.y) && std::isfinite(s.tint.z) &&
               std::isfinite(s.opacity) && s.opacity > 0;
    };
    const auto collect = [&](const auto &c, const SpriteStyle &style, const Sprite *sprite,
                             const TilemapComponent *map, const ParticleEmitter2DComponent *emitter) {
        if (!c.is_active_and_enabled() || !accept(style))
            return;
        const auto &obj = c.game_object();
        const auto *t = obj.transform_component();
        if (!t)
            return;
        const auto *anim = obj.template get_component<SpriteAnimationComponent>();
        const auto frame = anim && anim->is_active_and_enabled() ? anim->frame()
                                                                : (sprite ? sprite->frame : 0);
        sources_.push_back({&style, &t->world_matrix(), sprite, map, emitter, c.id(), frame});
    };
    world.each_component<SpriteRendererComponent>([&](const auto &c) {
        collect(c, c.sprite.style, &c.sprite, nullptr, nullptr);
    });
    world.each_component<TilemapComponent>([&](const auto &c) {
        collect(c, c.style, nullptr, &c, nullptr);
    });
    world.each_component<ParticleEmitter2DComponent>([&](const auto &c) {
        if (!c.particles().empty())
            collect(c, c.sprite.style, &c.sprite, nullptr, &c);
    });
    world.ecs().each<Sprite, ecs::LocalToWorld>(
        [&](Entity e, const Sprite &s, const ecs::LocalToWorld &pose) {
            if (!accept(s.style))
                return;
            const auto *owner = world.find_object(e);
            if (owner && (!owner->active_in_hierarchy() || owner->destroy_requested()))
                return;
            sources_.push_back({&s.style, &pose.matrix, &s, nullptr, nullptr,
                                (std::uint64_t{1} << 63) | e.id, s.frame});
        });
    // Material sorting would break transparent overlaps. Only adjacent
    // materials can be merged after establishing a deterministic paint order.
    const auto less = [](const Source &a, const Source &b) {
        return std::tie(a.style->layer, a.style->order, a.id) <
               std::tie(b.style->layer, b.style->order, b.id);
    };
    if (!std::is_sorted(sources_.begin(), sources_.end(), less))
        std::sort(sources_.begin(), sources_.end(), less);

    const Vec2 half{width * .5f, height * .5f}, ndc{2.f / width, 2.f / height};
    for (const auto &source : sources_) {
        const auto &s = *source.style;
        const auto local = xy(*source.matrix);
        Basis basis{view.point(local.origin), view.vector(local.x), view.vector(local.y)};
        if (!finite(basis.origin) || !finite(basis.x) || !finite(basis.y))
            continue;
        if (camera && camera->pixelSnap) {
            basis.origin.x = std::round(basis.origin.x + half.x) - half.x;
            basis.origin.y = std::round(basis.origin.y + half.y) - half.y;
        }
        // A particle group often shares one frame. Keep the last atlas
        // rectangle locally, including flips, without allocating a lookup table.
        std::uint64_t lastFrame = UINT64_MAX;
        float u{}, v{}, r{}, b{};
        const auto quad = [&](Vec2 anchor, Vec2 pivot, Vec2 size, std::uint32_t frame,
                              float opacity, math::Vec3 color, float angle = 0.f) {
            if (!(size.x > 0 && size.y > 0 && opacity > 0) || !std::isfinite(opacity) ||
                !std::isfinite(angle) ||
                !std::isfinite(color.x) || !std::isfinite(color.y) || !std::isfinite(color.z))
                return;
            Vec2 p, dx, dy;
            if (angle == 0) {
                p = basis.point(anchor - pivot * size);
                dx = basis.x * size.x;
                dy = basis.y * size.y;
            } else {
                // Rotate locally about the sprite's pivot, before parent scale.
                const float c = std::cos(angle), sn = std::sin(angle);
                dx = basis.vector({c, sn}) * size.x;
                dy = basis.vector({-sn, c}) * size.y;
                p = basis.point(anchor) - dx * pivot.x - dy * pivot.y;
            }
            const Vec2 radius{.5f * (std::abs(dx.x) + std::abs(dy.x)),
                              .5f * (std::abs(dx.y) + std::abs(dy.y))};
            const Vec2 center = p + (dx + dy) * .5f;
            if (!finite(center) || !finite(radius) || std::abs(center.x) >= half.x + radius.x ||
                std::abs(center.y) >= half.y + radius.y || indexCount > UINT32_MAX - 6)
                return;
            if (lastFrame != frame) {
                const auto row = frame / s.columns;
                if (row >= s.rows) return;
                lastFrame = frame;
                u = float(frame % s.columns) / s.columns;
                v = float(row) / s.rows;
                r = u + 1.f / s.columns;
                b = v + 1.f / s.rows;
                if (s.flipX) std::swap(u, r);
                if (s.flipY) std::swap(v, b);
            }
            const math::Vec4 tint{color.x, color.y, color.z, std::min(opacity, 1.f)};
            const auto p0 = p * ndc, p1 = (p + dx) * ndc;
            const auto p2 = (p + dx + dy) * ndc, p3 = (p + dy) * ndc;
            if (!finite(p0) || !finite(p1) || !finite(p2) || !finite(p3))
                return;
            if (runs_.empty() || runs_.back().material.id != s.material.id)
                runs_.push_back({s.material, indexCount, 0});
            runs_.back().indexCount += 6;
            if (vertexCount == vertices_.size())
                vertices_.resize(vertexCount + 4);
            auto *out = vertices_.data() + vertexCount;
            out[0] = {p0, {u, b}, tint};
            out[1] = {p1, {r, b}, tint};
            out[2] = {p2, {r, v}, tint};
            out[3] = {p3, {u, v}, tint};
            vertexCount += 4;
            indexCount += 6;
        };
        if (const auto *map = source.map) {
            Basis inv;
            const auto cell = map->cellSize;
            if (!finite(cell) || !(cell.x > 0 && cell.y > 0) || !basis.inverse(inv))
                continue;
            // Bound all four inverse-projected viewport corners in cell space.
            const Vec2 extent{std::abs(inv.x.x) * half.x + std::abs(inv.y.x) * half.y,
                              std::abs(inv.x.y) * half.x + std::abs(inv.y.y) * half.y};
            const auto bound = [](double x, std::uint32_t limit) {
                return static_cast<std::uint32_t>(std::clamp(x, 0., double(limit)));
            };
            const auto x0 = bound((inv.origin.x - extent.x) / cell.x, map->width());
            const auto y0 = bound((inv.origin.y - extent.y) / cell.y, map->height());
            const auto x1 = bound(std::ceil((inv.origin.x + extent.x) / cell.x), map->width());
            const auto y1 = bound(std::ceil((inv.origin.y + extent.y) / cell.y), map->height());
            for (auto y = y0; y < y1; ++y)
                for (auto x = x0; x < x1; ++x)
                    if (const auto frame = map->tile(x, y); frame != TilemapComponent::empty)
                        quad({x * cell.x, y * cell.y}, {}, cell, frame, s.opacity, s.tint);
        } else if (const auto *emitter = source.emitter) {
            if (!(emitter->lifetime > 0))
                continue;
            for (const auto &p : emitter->particles()) {
                const auto a = emitter->appearance(p, source.frame);
                quad(p.position, source.sprite->pivot, a.size, a.frame, a.opacity, a.tint,
                     a.rotation);
            }
        } else {
            const auto &sprite = *source.sprite;
            quad({}, sprite.pivot, sprite.size, source.frame, s.opacity, s.tint);
        }
    }
    vertices_.resize(vertexCount);
    const auto oldCount = static_cast<std::uint32_t>(indices_.size());
    indices_.resize(indexCount);
    for (std::uint32_t i = oldCount, n = oldCount / 6 * 4; i < indexCount; i += 6, n += 4) {
        indices_[i] = indices_[i + 3] = n;
        indices_[i + 1] = n + 1;
        indices_[i + 2] = indices_[i + 4] = n + 2;
        indices_[i + 5] = n + 3;
    }
    sources_.clear();
    return true;
}

render::ShaderDesc SpriteBatch::vertex_shader() {
    render::ShaderDesc shader;
    shader.name = "sprite_2d_vertex";
    shader.source = R"(
        struct Output {
            float4 position : SV_Position;
            float2 uv : TEXCOORD0;
            float4 color : COLOR0;
        };
        Output main(float2 position : POSITION, float2 uv : TEXCOORD0, float4 color : COLOR0) {
            Output result;
            result.position = float4(position, 0, 1);
            result.uv = uv;
            result.color = color;
            return result;
        }
    )";
    return shader;
}
render::ShaderDesc SpriteBatch::fragment_shader() {
    render::ShaderDesc shader;
    shader.name = "sprite_2d_fragment";
    shader.stage = render::ShaderStage::Fragment;
    shader.source = R"(
        Texture2D Atlas : register(t0);
        SamplerState AtlasSampler : register(s1);
        float4 main(float4 position : SV_Position, float2 uv : TEXCOORD0,
                    float4 color : COLOR0) : SV_Target {
            return Atlas.Sample(AtlasSampler, uv) * color;
        }
    )";
    return shader;
}
render::MaterialDesc SpriteBatch::atlas(ResourceHandle program, ResourceHandle texture,
                                       ResourceHandle sampler) {
    return {"sprite_atlas", program, {{"Atlas", texture, render::DescriptorType::Texture, 0},
                                      {"AtlasSampler", sampler, render::DescriptorType::Sampler, 1}}};
}

render::PipelineDesc SpriteBatch::pipeline(ResourceHandle vertex, ResourceHandle fragment) {
    using render::VertexFormat;
    render::PipelineDesc p;
    p.name = "sprite_2d";
    p.vertexShader = vertex.id;
    p.fragmentShader = fragment.id;
    p.depthTest = p.depthWrite = false;
    p.depthFormat = "none";
    p.cullMode = "none";
    p.vertexInput = p.alphaBlend = true;
    render::BlendAttachmentState blend;
    blend.enabled = true;
    blend.dstAlpha = render::BlendFactor::OneMinusSrcAlpha;
    p.blendAttachments = {blend};
    p.vertexLayout.bindings = {{0, sizeof(SpriteVertex)}};
    p.vertexLayout.attributes = {
        {"POSITION", 0, 0, 0, VertexFormat::Float2, offsetof(SpriteVertex, position)},
        {"TEXCOORD", 0, 1, 0, VertexFormat::Float2, offsetof(SpriteVertex, uv)},
        {"COLOR", 0, 2, 0, VertexFormat::Float4, offsetof(SpriteVertex, color)}};
    return p;
}

bool SpriteBatch::submit(render::Renderer &renderer, ResourceHandle target, bool clear) const {
    auto &graph = renderer.graph();
    const auto describe = [&](ResourceHandle h) -> const render::ResourceDesc * {
        if (!h)
            return nullptr;
        if (const auto *node = graph.find_resource(h))
            return node->handle.kind == h.kind ? &node->description : nullptr;
        return renderer.resource_description(h);
    };
    const auto *surface = std::get_if<render::TextureDesc>(describe(target));
    if (!surface || !surface->renderTarget || target.kind != ResourceKind::Texture2D ||
        surface->width != width_ || surface->height != height_)
        return false;
    if (runs_.empty() && !clear)
        return true;
    std::vector<render::ResourceAccess> access{{target, ResourceUsage::ColorAttachment}};
    std::unordered_map<std::uint32_t, ResourceKind> seen;
    const auto read = [&](ResourceHandle h, ResourceUsage usage = ResourceUsage::ShaderRead) {
        if (!h || h.id == target.id || !describe(h))
            return false;
        const auto inserted = seen.emplace(h.id, h.kind);
        if (inserted.second)
            access.push_back({h, usage});
        return inserted.first->second == h.kind;
    };
    for (const auto &run : runs_) {
        if (seen.count(run.material.id))
            continue;
        const auto *m = std::get_if<render::MaterialDesc>(describe(run.material));
        if (!m || !read(run.material) || !read(m->pipeline))
            return false;
        const auto *program = std::get_if<render::PipelineDesc>(describe(m->pipeline));
        if (!program || !program->vertexShader || !program->fragmentShader ||
            program->computeShader || program->sampleCount != surface->sampleCount ||
            program->colorFormats.size() > 1)
            return false;
        const auto &format = program->colorFormats.empty() ? program->colorFormat
                                                           : program->colorFormats.front();
        if (render::texture_format_from_name(format) != render::texture_format_of(*surface))
            return false;
        for (const auto &binding : m->bindings) {
            if (binding.type == render::DescriptorType::StorageTexture ||
                binding.type == render::DescriptorType::StorageBuffer)
                return false;
            const auto usage = binding.type == render::DescriptorType::UniformBuffer
                                   ? ResourceUsage::UniformBuffer
                                   : ResourceUsage::ShaderRead;
            if (binding.resources.empty()) {
                if (!read(binding.resource, usage))
                    return false;
            } else {
                for (const auto &resource : binding.resources)
                    if (!read(resource, usage))
                        return false;
            }
        }
    }
    for (const auto &entry : access)
        if (!graph.contains_resource(entry.resource))
            graph.import_resource(entry.resource, *renderer.resource_description(entry.resource));
    ResourceHandle vb, ib;
    if (!runs_.empty()) {
        vb = graph.create_buffer(geometry(vertices_, false));
        ib = graph.create_buffer(geometry(indices_, true));
        access.push_back({vb, ResourceUsage::VertexBuffer});
        access.push_back({ib, ResourceUsage::IndexBuffer});
    }
    graph.add_pass("sprites_2d", std::move(access),
                   [vb, ib, runs = runs_](auto &backend, const auto &) {
                       for (const auto &run : runs) {
                           backend.bind_material(run.material);
                           render::MeshDraw draw{vb, ib, run.indexCount};
                           draw.firstIndex = run.firstIndex;
                           backend.draw_mesh(draw);
                       }
                   }, render::RenderQueue::Graphics, true, clear);
    return true;
}
} // namespace shinkou::components
