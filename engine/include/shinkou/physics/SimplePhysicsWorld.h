#pragma once

#include "shinkou/physics/PhysicsWorld.h"
#include <array>
#include <tuple>
#include <unordered_map>
#include <utility>

namespace shinkou::jobs {
class JobSystem;
}
namespace shinkou::physics {

// Deterministic fallback used when the optional PhysX SDK is unavailable.
// It intentionally implements the same orchestration contract, while keeping
// its collision model small enough to remain a dependable bootstrap backend.
class SimplePhysicsWorld final : public IPhysicsWorld {
    struct Body {
        BodyId id{InvalidBodyId};
        BodyDesc desc{};
        math::Vec3 force{};
        math::Vec3 torque{};
        bool alive{true};
        bool awake{true};
        bool simulateShapes{};
        bool queryShapes{};
        float sweepRadius{};
        math::Aabb bounds{};
        std::size_t leaf{};
        bool invalidateImpulse{};
        math::Mat3 inertia{}, inverseInertia{};
        math::Vec3 localCenter{}, momentum{};
        bool offsetCenter{};
        math::Vec3 center() const {
            return offsetCenter ? desc.position + math::Rotate(desc.rotation, localCenter)
                                : desc.position;
        }
        bool continuous() const {
            return simulateShapes && desc.dynamic && !desc.kinematic && desc.continuousCollision;
        }
    };

    // Preorder layout permits stackless traversal (skip a rejected subtree).
    struct Node {
        math::Aabb bounds;
        std::size_t parent, escape, lastBody;
        bool dynamic;
    };

    struct Pair {
        BodyId a, b;
        ShapeIndex i, j;
        bool operator<(const Pair &other) const noexcept {
            return std::tie(a, b, i, j) < std::tie(other.a, other.b, other.i, other.j);
        }
    };

    // The velocity and position passes operate only on compact solver state.
    // Static and kinematic endpoints are shared, read-only island boundaries.
    struct SolverBody {
        math::Vec3 position, velocity;
        float weight;
        bool supported;
        math::Vec3 load{};
        unsigned supports{};
        math::Quat rotation{};
        math::Vec3 omega{}, moment{};
        math::Mat3 inverse{};
        math::Vec3 velocity_at(math::Vec3 r) const {
            return velocity + math::Cross(omega, r);
        }
        void impulse(math::Vec3 r, math::Vec3 value);
        void project(math::Vec3 move, math::Vec3 turn);
    };
    struct ContactPoint {
        math::Vec3 armA, armB, localA, localB;
        float bounce{}, lambda{}, normalMass{};
        math::Vec3 tangent{};
    };
    using Patch = std::array<ContactPoint, 4>;
    // An axis-aligned face has four witnesses with a common separation.
    // A bilinear pressure distribution represents the resultant and moment.
    struct Rectangle {
        math::Vec3 armA{}, armB{};
        float halfU{}, halfV{}, depth{};
        math::Vec2 pressure{.5f, .5f};
        unsigned u{}, v{};
        explicit operator bool() const {
            return halfU > 0;
        }
    };
    struct Joint {
        JointId id;
        JointDesc desc;
        float motorImpulse{};
    };
    struct Constraint {
        Pair key;
        std::size_t a, b, event;
        math::Vec3 normal;
        float target, bounce, staticFriction, dynamicFriction, height;
        float lambda{};
        math::Vec3 tangent{};
        Rectangle rect;
        std::size_t cached{none};
        std::size_t patch{none};
        unsigned lane{};
        unsigned count{};
        std::size_t joint{none};
        bool centered{};
    };
    struct Island {
        std::size_t first, end;
    };
    struct Impact {
        Pair key;
        std::size_t a, b;
        math::Vec3 normal, point;
        float time, depth;
        unsigned revisionA, revisionB;
        bool angular{};
    };
    struct SpinSegment {
        math::Quat endRotation;
        math::Vec3 turn, endVelocity, endMomentum;
        float until;
    };
    struct Motion {
        float time{};
        unsigned revision{};
        bool stopped{};
        std::size_t first{}, end{};
        float travel{};
        bool rotates() const {
            return first != end && !stopped;
        }
    };
    static constexpr std::size_t none = static_cast<std::size_t>(-1);
    std::vector<SolverBody> solverBodies_;
    std::vector<Constraint> constraints_, previous_;
    // Buffer 0 contains narrow-phase witnesses. Every concurrent solver
    // gets its own expansion buffer. Compact rows consume no patch storage.
    using PatchBuffers = std::vector<std::vector<Patch>>;
    PatchBuffers patches_{1}, oldPatches_{1};
    Patch &points(const Constraint &c) {
        return patches_[c.lane][c.patch];
    }
    std::vector<Joint> joints_;
    std::unordered_map<std::uint64_t, unsigned> suppressed_;
    JointId nextJoint_{1};
    float stepSeconds_{};
    std::vector<std::size_t> parents_, counts_, order_;
    std::vector<Island> islands_;
    std::shared_ptr<jobs::JobSystem> jobs_;
    float previousDt_{};
    float warmScale_{};
    float restingDepth_{};
    std::size_t previousCursor_{};
    math::Vec3 up_{};
    std::size_t continuousBodies_{};
    std::vector<Motion> motions_;
    std::vector<SpinSegment> spins_;
    std::vector<Impact> impacts_;
    std::vector<ContactEvent> sweptEvents_;

    std::vector<Body> bodies_;
    std::unordered_map<BodyId, std::size_t> bodyLookup_;
    BodyId nextId_{1};
    math::Vec3 gravity_{0.0f, -9.81f, 0.0f};
    PhysicsWorldConfig config_{};
    std::shared_ptr<ContactListener> contactListener_;
    std::vector<ContactEvent> contactEvents_;
    std::vector<Pair> activePairs_, currentPairs_;
    std::vector<Node> tree_;
    std::vector<std::size_t> slots_, candidates_;
    bool topologyDirty_{true};
    std::size_t simulatedBodies_{};
    double buildCost_{};
    PhysicsStatistics statistics_{};
    std::string lastError_;
    double accumulatorSeconds_{0.0};

    Body *find_body(BodyId id) noexcept;
    const Body *find_body(BodyId id) const noexcept;
    void set_awake(Body &, bool);
    void update_bounds(Body &);
    void rebuild_tree(std::size_t begin, std::size_t end, std::size_t parent);
    void refit_node(std::size_t);
    void refit_body(Body &);
    void prepare_tree();
    static math::Vec3 limit_speed(math::Vec3 velocity, float limit);
    void integrate_rotation(Body &, float dt, Motion *path = nullptr);
    math::Quat orientation_at(std::size_t slot, std::size_t segment, float time) const;
    void advance_pose(std::size_t slot, float time);
    bool angular_impact(Impact &hit, float start, float dt);
    static void set_spin(Body &, math::Vec3 velocity);
    void advance_continuous(float dt);
    void resolve_impact(const Impact &hit);
    void merge_impacts(std::size_t first);
    void constrain(Pair key, std::size_t a, std::size_t b, math::Vec3 normal, float depth,
                   math::Vec3 point, std::size_t event);
    void solve_islands(float dt);
    void solve_island(Island range, unsigned lane);
    void append_joints();
    void solve_joint(const Constraint &, bool position);
    bool suppressed(BodyId a, BodyId b) const;
    void remove_body_joints(BodyId);
    void solve_velocities(Island range, std::size_t firstJoint, unsigned lane);
    static ContactPoint corner(const Constraint &, unsigned index);
    void expand(Constraint &c, unsigned lane);
    bool solve_stack(Island range);
    void integrate_motion(Body &, float dt);
    bool solve_pair(Body &, Body &);
    void solve_contacts();
    void finish_contacts();
    void simulate(float dt);
    void publish_contacts();

  public:
    explicit SimplePhysicsWorld(const PhysicsWorldConfig &config = {});

    PhysicsBackend backend() const noexcept override {
        return PhysicsBackend::Simple;
    }
    bool is_available() const noexcept override {
        return true;
    }
    const char *backend_name() const noexcept override {
        return "Simple";
    }
    const std::string &last_error() const noexcept override {
        return lastError_;
    }

    BodyId create_body(const BodyDesc &) override;
    void destroy_body(BodyId) override;
    bool is_valid(BodyId) const noexcept override;
    bool get_body_state(BodyId, BodyState &) const noexcept override;
    void get_body_ids(std::vector<BodyId> &) const override;
    void get_body_states(std::vector<BodyState> &) const override;

    bool set_body_transform(BodyId, math::Vec3 position, math::Quat rotation,
                            bool wake = true) override;
    bool set_linear_velocity(BodyId, math::Vec3 velocity) override;
    bool set_angular_velocity(BodyId, math::Vec3 velocity) override;
    bool add_force(BodyId, math::Vec3 force) override;
    bool add_torque(BodyId, math::Vec3 torque) override;
    bool add_impulse_at_point(BodyId, math::Vec3 impulse, math::Vec3 worldPoint) override;
    JointId create_joint(const JointDesc &) override;
    void destroy_joint(JointId) override;
    bool is_joint_valid(JointId) const noexcept override;
    bool set_kinematic_target(BodyId, math::Vec3 position, math::Quat rotation) override;

    void set_gravity(math::Vec3 gravity) noexcept override;
    math::Vec3 gravity() const noexcept override {
        return gravity_;
    }
    void step(float dt) override;

    bool raycast(const RaycastQuery &, RaycastHit &) const override;
    void set_contact_listener(ContactListener listener) override {
        contactListener_ =
            listener ? std::make_shared<ContactListener>(std::move(listener)) : nullptr;
    }
    void drain_contact_events(std::vector<ContactEvent> &output) override;
    const PhysicsStatistics &statistics() const noexcept override {
        return statistics_;
    }
};

} // namespace shinkou::physics
