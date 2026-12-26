#pragma once

#include "shinkou/render/RenderScene.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <limits>

namespace shinkou::render::render_detail {

// Direction-space bins shared by surface lighting and every point along
// the eye-to-surface fog segment. No near-plane clip or per-bin truncation.
struct ForwardLightTiles {
    static constexpr unsigned columns = 16, rows = 9, tileCount = columns * rows;
    static constexpr unsigned limit = 256, threshold = 32, header = limit;
    static constexpr unsigned depthBins = 64, depthBase = header + 1 + tileCount;
    using Mask = std::array<std::uint32_t, limit / 32>;
    std::array<Mask, tileCount> masks{};
    std::array<Mask, depthBins> layers{};
    unsigned candidates{};
    float depthScale{}, depthBias{};
    bool layered{};

    struct Plane {
        math::Vec3 normal;
        float length;
    };
    template <unsigned N> struct Axis {
        std::array<Plane, N + 1> planes;
        bool init(math::Vec3 axis, math::Vec3 depth) noexcept {
            for (unsigned i = 0; i <= N; ++i) {
                const auto n = axis - depth * (2.f * i / N - 1.f);
                const float length = std::sqrt(math::Dot(n, n));
                if (!std::isfinite(length) || length < 1e-6f)
                    return false;
                planes[i] = {n, length};
            }
            return true;
        }
        // A sphere outside a separator cannot illuminate tiles on the
        // other side. Include both neighbours when it touches the plane.
        void bounds(math::Vec3 center, float radius, unsigned &lo, unsigned &hi) const noexcept {
            for (unsigned i = 0; i <= N; ++i) {
                const auto &plane = planes[i];
                const float d = math::Dot(center, plane.normal);
                if (d > radius * plane.length)
                    lo = i;
                else if (d < -radius * plane.length) {
                    hi = i;
                    break;
                }
            }
        }
    };

    // clip.w = dot(row3(VP).xyz, world - eye) on both CPU and GPU. Its
    // direction is the camera's positive depth axis, including with jitter.
    // First/last bins extend beyond the clipping range for custom projections.
    unsigned depth_bin(float w, float guard = 0) const noexcept {
        if (!(w > 0))
            return 0;
        const float bin = std::log2(w) * depthScale + depthBias;
        return unsigned(std::clamp(bin + guard, 0.f, float(depthBins - 1)));
    }

    struct Span {
        float center, radius;
        unsigned area;
    };

    // Estimate overlap at local light centers, without sampling the GPU or
    // constructing an XY x Z grid. Each light contributes its number of XY
    // tiles to all covered bins via two events. Directionals cover all bins.
    bool build_layers(const std::array<Span, limit> &spans, unsigned count,
                      float nearW, float farW) noexcept {
        if (candidates < 8 * tileCount || !(nearW >= 1.e-7f && farW <= 1.e12f &&
                                           farW >= 2 * nearW))
            return false;
        float nearest = farW, farthest = nearW, commonLo = nearW, commonHi = farW;
        for (unsigned i = 0; i < count; ++i) {
            const auto &s = spans[i];
            if (!s.area || !s.radius)
                continue;
            commonLo = std::max(commonLo, s.center - s.radius);
            commonHi = std::min(commonHi, s.center + s.radius);
            if (s.center > 0) {
                nearest = std::min(nearest, std::max(s.center, nearW));
                farthest = std::max(farthest, std::min(s.center, farW));
            }
        }
        // Coplanar and fully overlapping rigs stop here, before any log.
        if (farthest <= nearest * 1.1f || (nearest >= commonLo && farthest <= commonHi))
            return false;
        depthScale = depthBins / std::log2(farW / nearW);
        depthBias = -std::log2(nearW) * depthScale;
        std::array<unsigned, depthBins> samples{};
        std::array<int, depthBins + 1> events{};
        struct Interval { unsigned first, last; };
        std::array<Interval, limit> intervals;
        unsigned total = 0;
        // Cover CPU/GPU log2, rounding and fused multiply-add differences.
        // Scale <= 64 and |log2(w)| <= 40 in the active, unclamped range.
        constexpr float guard = 1.f / 64;
        for (unsigned i = 0; i < count; ++i) {
            const auto &s = spans[i];
            if (!s.area)
                continue;
            unsigned first = 0, last = depthBins - 1;
            if (s.radius > 0) {
                first = depth_bin(s.center - s.radius, -guard);
                last = depth_bin(s.center + s.radius, guard);
                if (s.center > 0) {
                    ++samples[depth_bin(s.center)];
                    ++total;
                }
            }
            events[first] += int(s.area);
            events[last + 1] -= int(s.area);
            intervals[i] = {first,last};
        }
        int density = 0;
        unsigned cost = 0;
        for (unsigned j = 0; j < depthBins; ++j) {
            density += events[j];
            cost += samples[j] * unsigned(density);
        }
        // Pay for the additional read only for a substantial improvement.
        // Compare to raw XY even if XY alone would have selected a full scan.
        if (!total || 4 * cost > 3 * candidates * total ||
            cost + 4 * tileCount * total > candidates * total ||
            3 * cost >= 2 * tileCount * count * total)
            return false;
        layers = {};
        for (unsigned i = 0; i < count; ++i)
            if (spans[i].area)
                for (unsigned j = intervals[i].first; j <= intervals[i].last; ++j)
                    layers[j][i / 32] |= 1u << (i % 32);
        return true;
    }

    // Keep the two-argument XY baseline available to offline comparisons.
    bool build(const RenderView &view, const std::vector<GpuLightData> &lights,
               bool allowDepth = false) noexcept {
        layered = false;
        candidates = 0;
        if (lights.size() < threshold || lights.size() > limit || !view.has_camera() ||
            view.projection.orthographic)
            return false;
        const auto &m = view.viewProjection.m;
        const math::Vec3 depth{m[3], m[7], m[11]};
        const auto eye = view.transform.position;
        Axis<columns> x;
        Axis<rows> y;
        if (!(math::Dot(depth, depth) > 1e-10f) ||
            !x.init({m[0], m[4], m[8]}, depth) || !y.init({m[1], m[5], m[9]}, depth))
            return false;

        // Two more families of separators trim the corners of the projected
        // rectangle. Each angular grid cell spans two diagonal intervals.
        constexpr unsigned diagonals = columns + rows;
        Axis<diagonals> plus, minus;
        const auto sx = math::Vec3{m[0], m[4], m[8]} * float(columns);
        const auto sy = math::Vec3{m[1], m[5], m[9]} * float(rows);
        const bool trim = plus.init((sx + sy) / float(diagonals), depth) &&
                          minus.init((sx - sy) / float(diagonals), depth);
        masks = {};
        Mask everywhere{};
        bool hasFull = false;
        std::array<Span, limit> spans;
        const float depthLength = std::sqrt(math::Dot(depth, depth));
        // Pad for float subtraction of world coordinates and reconstruction
        // of the closest approach in fog, where the ray can span the view.
        const auto scale = std::max({1.f, std::abs(view.projection.farPlane),
                                     std::abs(eye.x), std::abs(eye.y), std::abs(eye.z)});
        for (unsigned i = 0; i < lights.size(); ++i) {
            const auto &light = lights[i];
            unsigned x0 = 0, x1 = columns, y0 = 0, y1 = rows;
            unsigned p0 = 0, p1 = diagonals, m0 = 0, m1 = diagonals;
            if (allowDepth)
                spans[i] = {};
            if (light.position[3] > .5f && std::isfinite(light.parameters[0])) {
                const auto &p = light.position;
                const auto center = math::Vec3{p[0], p[1], p[2]} - eye;
                const auto range = std::max(.001f, light.parameters[0]);
                const float pad = 64.f * std::numeric_limits<float>::epsilon() *
                                  std::max({scale, range, std::abs(center.x),
                                            std::abs(center.y), std::abs(center.z)});
                if (std::isfinite(math::Dot(center, center)) && std::isfinite(pad)) {
                    x.bounds(center, range + pad, x0, x1);
                    y.bounds(center, range + pad, y0, y1);
                    if (trim && x1 > x0+1 && y1 > y0+1 &&
                        (x1-x0)*(y1-y0) != tileCount) {
                        plus.bounds(center, range + 2*pad, p0, p1);
                        minus.bounds(center, range + 2*pad, m0, m1);
                    }
                    if (allowDepth) {
                        const auto w = math::Dot(center, depth);
                        const auto radius = (range + pad) * depthLength;
                        if (std::isfinite(w) && std::isfinite(radius) && radius > 0)
                            spans[i] = {w, radius, 0};
                    }
                }
            }
            if (x0 >= x1 || y0 >= y1)
                continue;
            const unsigned area = (x1 - x0) * (y1 - y0);
            candidates += area;
            if (allowDepth)
                spans[i].area = area;
            // Dense fixtures often cover the entire grid. Accumulate their
            // bits once instead of rewriting all 144 tiles for each light.
            if (area == tileCount) {
                everywhere[i / 32] |= 1u << (i % 32);
                hasFull = true;
                continue;
            }
            for (unsigned row = y0; row < y1; ++row) {
                const unsigned reverse = rows-1-row;
                const auto first = std::max({x0, p0 > row+1 ? p0-row-1 : 0u,
                                             m0 > reverse+1 ? m0-reverse-1 : 0u});
                const auto last = std::min({x1, p1 > row ? p1-row : 0u,
                                            m1 > reverse ? m1-reverse : 0u});
                for (unsigned col = first; col < last; ++col)
                    masks[row * columns + col][i / 32] |= 1u << (i % 32);
            }
        }
        if (hasFull)
            for (auto &mask : masks)
                for (unsigned w = 0; w < mask.size(); ++w)
                    mask[w] |= everywhere[w];
        layered = allowDepth && build_layers(spans, unsigned(lights.size()),
                                             view.projection.nearPlane * depthLength,
                                             view.projection.farPlane * depthLength);
        return layered || candidates * 3 < tileCount * lights.size() * 2;
    }

    // The public light buffer always stays untouched. Only opted-in programs
    // see this private copy. Its 64-byte records retain the original prefix,
    // light count and ordering, even for older compiled shader variants.
    BufferDesc description(const std::vector<GpuLightData> &lights) const {
        BufferDesc desc;
        desc.stride = sizeof(GpuLightData);
        desc.size = (depthBase + (layered ? depthBins : 0)) * desc.stride;
        desc.structuredBuffer = true;
        desc.initialData.resize(desc.size);
        auto *out = desc.initialData.data();
        std::memcpy(out, lights.data(), lights.size() * desc.stride);
        GpuLightData tag{};
        tag.position[0] = float(columns);
        tag.position[1] = float(rows);
        tag.position[2] = float(lights.size());
        tag.position[3] = -1.f;
        if (layered) {
            tag.direction[0] = depthScale;
            tag.direction[1] = depthBias;
            tag.direction[2] = float(depthBins);
            tag.direction[3] = 1.f;
        }
        const auto pack = [&](unsigned record, const Mask &mask, const std::uint32_t *fog = nullptr) {
            // Float-exact halves avoid NaN payload and denormal handling
            // on backends exposing StructuredBuffer<LightData> as float4.
            GpuLightData tile{};
            for (unsigned j = 0; j < 4; ++j) {
                tile.position[j] = float(mask[j] & 65535);
                tile.direction[j] = float(mask[j] >> 16);
                tile.colorIntensity[j] = float(mask[j + 4] & 65535);
                tile.parameters[j] = float(mask[j + 4] >> 16);
                if (fog) {
                    // 16 integer bits and 8 fractional bits fit exactly in a
                    // float. Existing surface shaders truncate to the same
                    // words. Two records store a full 256-bit fog prefix.
                    tile.position[j] += float(fog[j] & 255u) / 256.f;
                    tile.direction[j] += float((fog[j] >> 8) & 255u) / 256.f;
                    tile.colorIntensity[j] += float((fog[j] >> 16) & 255u) / 256.f;
                    tile.parameters[j] += float(fog[j] >> 24) / 256.f;
                }
            }
            std::memcpy(out + record * desc.stride, &tile, sizeof(tile));
        };
        for (unsigned i = 0; i < tileCount; ++i)
            pack(header + 1 + i, masks[i]);
        if (layered) {
            Mask prefix{};
            for (unsigned j = 0; j < depthBins; j += 2) {
                for (unsigned k = 0; k < prefix.size(); ++k) {
                    const auto added = layers[j][k] | layers[j+1][k];
                    if (added & ~prefix[k])
                        tag.colorIntensity[0] = float(j);
                    prefix[k] |= added;
                }
                pack(depthBase+j, layers[j], prefix.data());
                pack(depthBase+j+1, layers[j+1], prefix.data()+4);
            }
            tag.colorIntensity[1] = float(depthBins/2);
        }
        std::memcpy(out + header * desc.stride, &tag, sizeof(tag));
        return desc;
    }
};
} // namespace shinkou::render::render_detail
