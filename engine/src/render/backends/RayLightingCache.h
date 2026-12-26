#pragma once
#include "RayLightingScene.h"
#include <chrono>
#include <future>
#include <tuple>

namespace shinkou::render::ray_detail {
// Releasing a completed scene build can unmap hundreds of MB in the driver.
// Only hand off buffers after their producer fence. Limit the backlog to a
// single job and join it on teardown, before the native device goes away.
class BuildRetirement {
    std::future<void> pending_;
public:
    template<class... Buffers> void release(Buffers &...buffers) noexcept {
        auto resources = std::make_tuple(std::move(buffers)...);
        try {
            if (pending_.valid() && pending_.wait_for(std::chrono::seconds(0)) != std::future_status::ready)
                return;
            pending_ = std::async(std::launch::async, [batch = std::move(resources)]() mutable {
                // The shared state can outlive execution. Destroy this local
                // copy here, never on a later wait_for or future replacement.
                auto owned = std::move(batch);
                (void)owned;
            });
        } catch (...) {
            // Resource exhaustion falls back to synchronous destruction.
        }
    }
};

// A new large BLAS is optimized solely for traversal. On the first edit we
// promote it to an updateable build. Never refit a static hierarchy or keep
// switching modes when a scene alternates between animation and rest.
struct LightingBlasPolicy {
    bool updateable{};
    unsigned buildSlot{UINT32_MAX};

    void begin_build(bool existing, size_t indices, unsigned slot, bool &refit) noexcept {
        refit = refit && existing && updateable;
        updateable = existing || indices / 3 < 65536;
        buildSlot = slot;
    }
    bool release_static_build(unsigned completedSlot, bool rebuilding) noexcept {
        if (rebuilding || updateable || buildSlot != completedSlot)
            return false;
        buildSlot = UINT32_MAX;
        return true;
    }
};

// updateProbe in DxrLighting.hlsl uses deterministic world-space directions.
// The coefficients occupy a distinct tail of the device-local output, beyond
// the image and counters. Only the per-pixel pass depends on the moving camera.
class IrradianceCache {
    Parameters key_{};
    std::vector<GpuLightData> lights_;
    std::vector<Surface> surfaces_;
    std::uint64_t surfaceVersion_{};
    bool valid_{};

    template<class T> static bool equal(const std::vector<T> &a, const std::vector<T> &b) {
        return a.size() == b.size() &&
               (a.empty() || !std::memcmp(a.data(), b.data(), a.size() * sizeof(T)));
    }
  public:
    void invalidate() noexcept { valid_ = false; }
    bool reuse(Parameters key, const std::vector<GpuLightData> &lights,
               const std::vector<Surface> &surfaces, std::uint64_t surfaceVersion,
               bool changed) {
        if (!(key.indirect > 0)) {
            invalidate();
            return false;
        }
        // Keep dimensions, probe address, light count and any additional
        // shader parameters in the key. Compare the entire packed light list.
        key.inverseVP = key.view = {};
        key.samples = 0;
        key.strength = key.specular = key.farPlane = 0;
        key.indirect = 1;
        if (valid_ && !changed && !std::memcmp(&key, &key_, sizeof(key)) &&
            equal(lights, lights_) &&
            (surfaceVersion == surfaceVersion_ || equal(surfaces, surfaces_))) {
            surfaceVersion_ = surfaceVersion;
            return true;
        }
        // Full extraction can repack identical surfaces each frame. Bound
        // the comparison copy for such scenes. Larger tables must match by
        // version from the renderer's independent ray input snapshot.
        invalidate();
        key_ = key;
        lights_ = lights;
        surfaceVersion_ = surfaceVersion;
        if (surfaces.size() <= (1u << 20) / sizeof(Surface))
            surfaces_ = surfaces;
        else
            surfaces_.clear();
        valid_ = true;
        return false;
    }
};
} // namespace shinkou::render::ray_detail
