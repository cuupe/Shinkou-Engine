// Offline feasibility check for surface lighting. No runtime shader or ABI changes.
// Build from the repository root as described in ../BlenderRenderingReview.md.
#include "ForwardLightTiles.h"
#include <iomanip>
#include <iostream>
#include <numeric>

namespace {
using namespace shinkou::render;
using Tiles = render_detail::ForwardLightTiles;
constexpr float nearZ = .1f, farZ = 120.f;
constexpr unsigned bins = 64;
using Lights = std::vector<GpuLightData>;
using Layers = std::array<Tiles::Mask, bins>;

double boundary(unsigned i) {
    return nearZ * std::pow(double(farZ) / nearZ, double(i) / bins);
}

Layers depth_masks(const Lights &lights) {
    Layers layers{};
    for (unsigned j = 0; j < bins; ++j) {
        const double lo = boundary(j), hi = boundary(j + 1);
        for (unsigned i = 0; i < lights.size(); ++i) {
            const auto &l = lights[i];
            const double z = l.position[2]; // Identity camera, positive view Z.
            const double r = std::max(.001f, l.parameters[0]) +
                             64 * std::numeric_limits<float>::epsilon() * farZ;
            if (l.position[3] <= .5f || !(z - r > hi || z + r < lo))
                layers[j][i / 32] |= 1u << (i % 32);
        }
    }
    return layers;
}

struct Stats {
    std::vector<unsigned> counts;
    void report() {
        std::sort(counts.begin(), counts.end());
        const auto total = std::accumulate(counts.begin(), counts.end(), 0ull);
        std::cout << " sum=" << total << " mean=" << double(total) / double(counts.size())
                  << " p95=" << counts[(95 * counts.size() - 1) / 100];
    }
};

bool run(const RenderView &view, const char *name, const Lights &lights,
         const std::vector<float> &depths) {
    Tiles tiles;
    const bool enabled = tiles.build(view, lights);
    // These fixtures satisfy build()'s perspective and light count preconditions.
    // Even if the density cutoff rejects XY, compare against the full scan in use.
    const auto layers = depth_masks(lights);
    const auto &m = view.viewProjection.m;
    Stats current, rawXY, combined;
    unsigned missed = 0, affecting = 0;
    auto sample = [&](unsigned u, unsigned v, float z, bool record) {
        const unsigned tile = v / 2 * Tiles::columns + u / 2;
        const double x = ((u + .5) / Tiles::columns - 1) * z / m[0];
        const double y = ((v + .5) / Tiles::rows - 1) * z / m[5];
        const double t = std::log(double(z) / nearZ) / std::log(double(farZ) / nearZ);
        const auto j = std::clamp(int(t * bins), 0, int(bins - 1));
        unsigned before = 0, raw = 0, after = 0;
        for (unsigned i = 0; i < lights.size(); ++i) {
            const auto bit = 1u << (i % 32);
            const bool xy = (tiles.masks[tile][i / 32] & bit) != 0;
            const bool xyz = xy && (layers[j][i / 32] & bit);
            before += !enabled || xy;
            raw += xy;
            after += xyz;
            // Independent double-precision sphere oracle, without tile or bin tests.
            const auto &l = lights[i];
            const double dx = x - l.position[0], dy = y - l.position[1];
            const double dz = double(z) - l.position[2], r = l.parameters[0];
            if (l.position[3] <= .5f || dx * dx + dy * dy + dz * dz <= r * r) {
                ++affecting;
                missed += !xyz;
            }
        }
        if (record) {
            current.counts.push_back(before);
            rawXY.counts.push_back(raw);
            combined.counts.push_back(after);
        }
    };
    for (unsigned v = 0; v < 2 * Tiles::rows; ++v)
        for (unsigned u = 0; u < 2 * Tiles::columns; ++u) {
            for (float z : depths) sample(u, v, z, true);
            // Probe both sides of every depth boundary separately from the workload.
            for (unsigned k = 0; k <= bins; ++k) {
                const auto edge = float(boundary(k));
                sample(u, v, std::nextafter(edge, nearZ), false);
                sample(u, v, std::nextafter(edge, farZ), false);
            }
        }
    std::cout << name << " samples=" << current.counts.size() << (enabled ? " XY" : " full");
    current.report();
    if (!enabled) {
        std::cout << " forcedXY";
        rawXY.report();
    }
    std::cout << " XY&Z";
    combined.report();
    std::cout << " missed=" << missed << "/" << affecting << '\n';
    return !missed && affecting > 0;
}
} // namespace

int main() {
    RenderView view;
    view.cameraAvailable = true;
    view.projection.nearPlane = nearZ;
    view.projection.farPlane = farZ;
    view.viewProjection = shinkou::math::Perspective(shinkou::math::Pi / 3, 16.f / 9, nearZ, farZ);
    std::cout << std::fixed << std::setprecision(2);
    const std::vector<float> streets{6, 12, 24, 48, 96};
    Lights grid(256), street(256), wide(256), dense(256);
    for (unsigned i = 0; i < grid.size(); ++i) {
        auto &g = grid[i];
        g.position[0] = float(i % 16) - 7.5f;
        g.position[1] = (float(i / 16) - 7.5f) * .6f;
        g.position[2] = 5;
        g.position[3] = (i == 31 || i == 128 || i == 255) ? 0.f : (i % 3 ? 1.f : 2.f);
        g.parameters[0] = 1.3f;
        auto &s = street[i];
        const float z = streets[i % streets.size()];
        s.position[0] = (float(i / 5 % 9) - 4.f) * .21f * z;
        s.position[1] = (float(i / 45) - 2.5f) * .18f * z;
        s.position[2] = z;
        s.position[3] = i == 255 ? 0.f : 1.f;
        s.parameters[0] = 3.f;
        wide[i] = s;
        wide[i].parameters[0] = .85f * z;
        dense[i] = s;
        dense[i].parameters[0] = 300.f;
    }
    bool ok = run(view, "coplanar", grid, {5});
    ok &= run(view, "layered", street, streets);
    ok &= run(view, "wide", wide, streets);
    ok &= run(view, "dense", dense, streets);
    return ok ? 0 : 1;
}
