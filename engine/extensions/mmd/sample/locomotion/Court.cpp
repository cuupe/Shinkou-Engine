#include "Court.h"
#include <cmath>
#include <cstring>
#include <stdexcept>
namespace shinkou::locomotion {
using namespace render;
using math::Vec3;
namespace {
enum Finish { Deck, Tile, Joint, Paint, Signal, Skyline, Tower, Stripe, Glass, Trim, Count };
struct Geometry {
    std::vector<PbrMeshVertex> vertices;
    std::array<std::vector<std::uint32_t>, Count> faces;
    void quad(Finish finish, Vec3 a, Vec3 b, Vec3 c, Vec3 d) {
        auto first = std::uint32_t(vertices.size());
        auto normal = math::Normalize(math::Cross(b - a, c - a));
        for (auto v : {a, b, c, d})
            vertices.push_back({v, {}, normal});
        auto &list = faces[finish];
        list.insert(list.end(), {first, first + 1, first + 2, first, first + 2, first + 3});
    }
    void line(Finish f, float x, float z, float w, float l) {
        float y = .008f * float(f);
        quad(f, {x, y, z}, {x, y, z + l}, {x + w, y, z + l}, {x + w, y, z});
    }
    void panel(Finish f, float x, float y, float z, float w, float h) {
        quad(f, {x, y, z}, {x, y + h, z}, {x + w, y + h, z}, {x + w, y, z});
    }
    void build() {
        // The camera can now turn all the way around. Cover the far plane and
        // leave one half-period of overlap on every edge of the tiled deck.
        line(Deck, -680, -680, 1360, 1360);
        for (int i = -16; i < 16; ++i)
            for (int j = -16; j < 16; ++j)
                if ((i + j) % 2 == 0)
                    line(Tile, i * 24.f, j * 24.f, 24.f, 24.f);
        for (int i = -20; i <= 20; ++i) {
            const float at = 24.f * i;
            line(Joint, at, -480, .095f, 960);
            line(Joint, -480, at, 960, .095f);
            if (i % 4 == 0) {
                line(Paint, at - 23, -480, .16f, 960);
                line(Signal, at - 24, -480, .58f, 960);
                for (int j = -20; j < 20; ++j) {
                    line(Paint, at - 25, j * 24.f, 2, .25f);
                    line(Paint, at - 25, j * 24.f + 12, 1, .16f);
                }
            }
        }
        for (int i = -4; i <= 4; ++i)
            for (int j = -4; j <= 4; ++j) {
                float x = 96.f * i, z = j * 96.f;
                for (int k = 0; k < 80; ++k) {
                    if (k % 20 < 2)
                        continue;
                    auto pt = [&](float a, float r) {
                        return Vec3{x + std::cos(a) * r, .045f, z + std::sin(a) * r};
                    };
                    float a = math::TwoPi * k / 80.f, b = math::TwoPi * (k + 1) / 80.f;
                    quad(Paint, pt(a, 16), pt(b, 16), pt(b, 16.32f), pt(a, 16.32f));
                }
                for (int k = -1; k <= 1; ++k)
                    line(Signal, x - 1.3f + float(k) * 1.1f, z + 15.f, .68f, 2.7f);
                for (int side : {-1, 1}) {
                    line(Paint, x + side * 17.f - .25f, z - 1.4f, .50f, 2.8f);
                    line(Paint, x + side * 18.f - .15f, z - .8f, .3f, 1.6f);
                    for (int k = 0; k < 7; ++k)
                        line(Paint, x + side * 13.f - .12f, z + 41.f + 2 * k, .24f, 1);
                }
                line(Paint, x - .11f, z - 1.4f, .22f, 2.8f);
                line(Paint, x - 1.4f, z - .11f, 2.8f, .22f);
            }
        for (int i = -24; i <= 24; ++i) {
            const float x = i * 26.f;
            int index = (i + 24) % 12;
            const float height = 22.f + float((index * 7 + 2) % 13) * 1.7f;
            panel(Skyline, x, 0, 310, 24, height);
            panel(Skyline, x + 5, 0, 310, 9, height + 6);
            if (index % 3 == 1)
                panel(Skyline, x + 5, 0, 310, .75f, height + 13);
            const float h = 10.f + float((index * 7) % 11) * 2.3f, w = 16.f + float(index % 3) * 3;
            panel(Tower, x, 0, 215, w, h);
            panel(Stripe, x + w - 4, 0, 214.75f, 4, h);
            if (index % 2 == 0) {
                panel(Tower, x + 4, h, 215, w - 7, 3);
                panel(Glass, x + 2, h - 1.4f, 214.8f, w - 7, .34f);
                for (int k = 0; k < 3; ++k)
                    panel(Stripe, x + 2 + 3.f * k, 0, 214.7f, 1.25f, h - 3);
            } else {
                for (float y = 6; y < h - 1; y += 2.3f)
                    panel(Stripe, x + .6f, y, 214.7f, w - 5, .57f);
                panel(Glass, x + 1.6f, 4, 214.6f, .29f, h - 4);
            }
            // A continuous parapet prevents the floor seams from meeting the skyline.
            panel(Stripe, x, 0, 135, 26, 4.8f);
            panel(Glass, x, 4.8f, 135, 26, .24f);
            panel(Trim, x, 0, 134.75f, 26, 2.7f);
            panel(Trim, x + 1, 0, 134.65f, .38f, 5.12f);
            panel(Glass, x + 4, .85f, 134.6f, 4, .35f);
        }
    }
};
template <class T> ResourceHandle upload(Renderer &r, const std::vector<T> &v, bool indices) {
    BufferDesc desc{v.size() * sizeof(T), sizeof(T), !indices, indices, {}};
    desc.initialData.resize(desc.size);
    std::memcpy(desc.initialData.data(), v.data(), desc.size);
    auto handle = r.create_buffer(desc);
    if (!handle)
        throw std::runtime_error("Court upload: " + r.last_error());
    return handle;
}
} // namespace
void Court::create(Renderer &renderer, StandardRenderPipeline &pipeline, World &world) {
    Geometry geometry;
    geometry.build();
    std::vector<std::uint32_t> indices;
    for (auto &f : geometry.faces)
        indices.insert(indices.end(), f.begin(), f.end());
    vertices_ = upload(renderer, geometry.vertices, false);
    indices_ = upload(renderer, indices, true);
    auto &ecs = world.ecs();
    struct Material {
        const char *name;
        Vec3 color, glow;
    };
    constexpr Material materials[Count] = {{"Deck", {.27f, .335f, .398f}, {.075f, .098f, .14f}},
                                           {"Tile", {.29f, .35f, .41f}, {.086f, .11f, .15f}},
                                           {"Joint", {.11f, .15f, .22f}, {.042f, .057f, .081f}},
                                           {"Paint", {.79f, .85f, .88f}, {.31f, .36f, .41f}},
                                           {"Signal", {.85f, .26f, .035f}, {.76f, .15f, .022f}},
                                           {"Distance", {}, {.44f, .61f, .73f}},
                                           {"Tower", {}, {.30f, .45f, .55f}},
                                           {"Stripe", {}, {.235f, .365f, .47f}},
                                           {"Glass", {}, {.68f, 1.05f, 1.17f}},
                                           {"Trim", {}, {.095f, .17f, .22f}}};
    std::uint32_t first = 0;
    for (unsigned i = 0; i < Count; ++i) {
        auto &m = materials[i];
        PbrMaterialDesc mat;
        mat.name = m.name;
        mat.baseColorFactor = {m.color.x, m.color.y, m.color.z, 1};
        mat.emissiveFactor = m.glow;
        mat.doubleSided = true;
        mat.roughness = .75f;
        mat.metallic = 0;
        auto handle = pipeline.create_material(renderer, mat);
        if (!handle)
            throw std::runtime_error("Court material: " + pipeline.last_error());
        auto count = std::uint32_t(geometry.faces[i].size());
        MeshRendererComponent draw{vertices_, indices_, handle, count};
        draw.firstIndex = first;
        draw.boundsRadius = 0;
        first += count;
        // Reuse the same strip of buildings on each side. Its local X axis
        // gives the scrolling direction for that view of the skyline.
        const bool deck = i < Skyline;
        for (int side = 0; side < (deck ? 1 : 4); ++side) {
            auto id = ecs.create();
            TransformComponent transform;
            transform.local.rotation = math::FromAxisAngle({0, 1, 0}, side * math::HalfPi);
            ecs.emplace<TransformComponent>(id, transform);
            ecs.emplace<MeshRendererComponent>(id, draw);
            const Vec3 tangent = deck ? Vec3{} : math::Rotate(transform.local.rotation, {1, 0, 0});
            parts_.push_back({id, tangent, deck ? 0.f : i == Skyline ? .055f : .16f});
        }
    }
    auto light = [&](Vec3 color, float intensity, math::Vec3 angles, bool shadow) {
        auto id = ecs.create();
        TransformComponent transform;
        transform.local.rotation = math::FromEulerXYZ(angles);
        ecs.emplace<TransformComponent>(id, transform);
        LightComponent l;
        l.type = LightType::Directional;
        l.color = color;
        l.intensity = intensity;
        l.castsShadow = shadow;
        ecs.emplace<LightComponent>(id, l);
    };
    light({1, .91f, .82f}, 1.53f, {.84f, .48f, 0}, true);
    light({.64f, .77f, 1}, .71f, {.33f, -2.48f, 0}, false);
}
void Court::follow(World &world, Vec3 center) {
    const Vec3 deck{-std::remainder(center.x, 96.f), 0, -std::remainder(center.z, 96.f)};
    for (const auto &part : parts_) {
        const float distance = math::Dot(center, part.tangent) * part.parallax;
        world.ecs().get<TransformComponent>(part.entity).local.position =
            part.parallax == 0 ? deck : part.tangent * -std::remainder(distance, 312.f);
    }
}
void Court::release(Renderer &r) {
    if (vertices_)
        r.destroy_resource(vertices_);
    if (indices_)
        r.destroy_resource(indices_);
}
} // namespace shinkou::locomotion
