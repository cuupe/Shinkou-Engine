#pragma once

#include "shinkou/Math.h"
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace shinkou::animation { struct RigTake; struct Pose; struct Skeleton; }
namespace shinkou::render {
struct PbrMeshVertex;
}
namespace shinkou::jobs { class JobSystem; }

namespace shinkou::mmd {
struct PmxModel;

struct MotionPhysicsStats {
    std::size_t dynamicBodies{}, joints{}, steps{}, contacts{}, movedBones{};
    float maxAngle{}; // radians from the authored pose
    double milliseconds{};
    std::size_t clothVertices{}, clothEdges{}, clothContacts{}, clothInsideBefore{}, clothInsideAfter{};
    float penetrationBefore{}, penetrationAfter{};
    double clothMilliseconds{};
};

// One player per instance. The PMX model is borrowed, immutable and must
// outlive its players. Distinct players may be sampled on different workers.
class MotionPlayer {
    struct Impl;
    std::unique_ptr<Impl> impl_;

  public:
    MotionPlayer();
    ~MotionPlayer();
    MotionPlayer(MotionPlayer &&) noexcept;
    MotionPlayer &operator=(MotionPlayer &&) noexcept;
    MotionPlayer(const MotionPlayer &) = delete;
    MotionPlayer &operator=(const MotionPlayer &) = delete;

    bool load(const std::filesystem::path &vmd, const PmxModel &model, std::string &error);
    bool load(const std::filesystem::path &, PmxModel &&, std::string &) = delete;
    // A model-only binding takes native local poses in the returned skeleton's order.
    // PMX append bones and skinning run after FK. No VMD or PMX goal IK is applied.
    std::shared_ptr<const animation::Skeleton> bind_model(const PmxModel &model);
    std::shared_ptr<const animation::Skeleton> bind_model(PmxModel &&) = delete;
    bool deform_pose(const animation::Pose &, float seconds,
                     std::vector<render::PbrMeshVertex> &output, jobs::JobSystem *workers = nullptr);
    float duration() const;
    // Lazily create the inspector view. The live player remains the authoritative sampler.
    std::shared_ptr<animation::RigTake> inspect_rig();
    // Captures joint motion, active IK overrides and physics settings. The
    // independent sampler owns its inputs and may outlive the player/model.
    // Use on one worker at a time, in ascending time order for dynamics.
    std::function<const animation::Pose *(float)> capture_sampler();
    // Optional, deterministic skirt clearance for supported PMX rigs. Off by default.
    void set_skirt_collision(bool enabled) noexcept;
    // Opt in after load. Each player has its own engine physics island.
    // Backward seeks and large gaps reset dynamics to the sampled pose.
    bool set_physics_enabled(bool enabled);
    // Adds surface constraints after skinning. Requires physics to be enabled.
    void set_cloth_enabled(bool enabled) noexcept;
    MotionPhysicsStats physics_stats() const noexcept;
    // Absolute time in seconds, clamped to the motion. Output is in PMX model space.
    void sample(float seconds, std::vector<render::PbrMeshVertex> &output);
    void sample(float seconds, std::vector<render::PbrMeshVertex> &output, jobs::JobSystem *workers);
    // Last sampled pose or bind pose before the first sample.
    bool bone_position(const char *utf8Name, math::Vec3 &result) const noexcept;
    bool bone_rotation(const char *utf8Name, math::Quat &result) const noexcept;

  private:
    void skin_mesh(double seconds, std::vector<render::PbrMeshVertex> &, jobs::JobSystem *);
    bool skirtCollision_{};
};
} // namespace shinkou::mmd
