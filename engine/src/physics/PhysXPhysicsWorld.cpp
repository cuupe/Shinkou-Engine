#include "shinkou/physics/PhysXPhysicsWorld.h"
#include "PhysicsCommon.h"
#include "shinkou/physics/SimplePhysicsWorld.h"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <functional>
#include <limits>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#if defined(SHINKOU_WITH_PHYSX)
#include "SimpleAngularSweep.h"
#include <PxPhysicsAPI.h>
#if defined(SHINKOU_WITH_PHYSX_EXTENSIONS)
#include <extensions/PxDefaultCpuDispatcher.h>
#include <extensions/PxDistanceJoint.h>
#include <extensions/PxFixedJoint.h>
#include <extensions/PxRevoluteJoint.h>
#include <extensions/PxRigidBodyExt.h>
#include <extensions/PxSphericalJoint.h>
#else
#include "SimpleDynamics.h"
#include <foundation/PxMathUtils.h>
#include <task/PxCpuDispatcher.h>
#endif
#if defined(SHINKOU_WITH_PHYSX_COOKING)
#include <cooking/PxCooking.h>
#endif
#endif

namespace shinkou::physics {

#if defined(SHINKOU_WITH_PHYSX)
namespace {

physx::PxVec3 to_px(math::Vec3 value) noexcept {
    return {value.x, value.y, value.z};
}
physx::PxQuat to_px(math::Quat value) noexcept {
    value = math::Normalize(value);
    return {value.x, value.y, value.z, value.w};
}
math::Vec3 from_px(const physx::PxVec3 &value) noexcept {
    return {value.x, value.y, value.z};
}
math::Quat from_px(const physx::PxQuat &value) noexcept {
    return math::Normalize(math::Quat{value.x, value.y, value.z, value.w});
}

// PhysX stores both inertia and inverse inertia along the principal axes
// of the mass frame, which may be rotated relative to the actor.
physx::PxVec3 apply_tensor(const physx::PxQuat &frame, const physx::PxVec3 &diagonal,
                           const physx::PxVec3 &vector) noexcept {
    return frame.rotate(diagonal.multiply(frame.rotateInv(vector)));
}

math::Quat rotation_between(math::Vec3 from, math::Vec3 to) noexcept {
    from = math::Normalize(from);
    to = math::Normalize(to);
    const float cosine = math::Dot(from, to);
    if (!math::IsFinite(cosine) || cosine >= 1.0f - math::Epsilon)
        return math::Quat::Identity();
    if (cosine <= -1.0f + math::Epsilon) {
        math::Vec3 axis = math::Cross(from, {0.0f, 1.0f, 0.0f});
        if (math::LengthSquared(axis) <= math::Epsilon)
            axis = math::Cross(from, {0.0f, 0.0f, 1.0f});
        return math::FromAxisAngle(axis, math::Pi);
    }
    const math::Vec3 cross = math::Cross(from, to);
    return math::Normalize(math::Quat{cross.x, cross.y, cross.z, 1.0f + cosine});
}

bool uses_ccd(const PhysicsWorldConfig &config, const BodyDesc &body) noexcept {
    return config.maxCcdPasses != 0 && body.continuousCollision && body.enabled && body.dynamic &&
           !body.kinematic;
}

bool angular_ccd(const BodyDesc &body) noexcept {
    // Rotation about the center of a lone solid sphere cannot sweep volume.
    if (body.shapes.size() != 1)
        return true;
    const auto &shape = body.shapes[0];
    return shape.type != ShapeType::Sphere &&
           (shape.type != ShapeType::Capsule || shape.halfHeight != 0);
}

constexpr physx::PxU32 sweepBit = 1u, rotationBit = 2u;

#if !defined(SHINKOU_WITH_PHYSX_EXTENSIONS)
// Use the original actor-space shapes (including Y-axis capsules) and
// convert the complete tensor to the SDK's principal-axis representation.
bool set_core_inertia(physx::PxRigidDynamic &body, const ShapeDesc *shapes, std::size_t count,
                      float mass) {
    math::Vec3 local{};
    math::Mat3 tensor{}, inverse{};
    if (!simple::mass_properties(shapes, count, mass, local, tensor, inverse))
        return false;
    auto center = to_px(local);
    physx::PxMat33 inertia(tensor.m);
#if defined(SHINKOU_WITH_PHYSX_COOKING)
    // Cooking can be linked independently of Extensions. Add cooked hulls
    // at unit density, merging about the running COM via the parallel axes.
    if (std::any_of(shapes, shapes + count, [](const auto &s) {
            return s.simulationEnabled && s.type == ShapeType::ConvexMesh;
        })) {
        const auto shift = [](physx::PxVec3 d) {
            return physx::PxMat33::createDiagonal(physx::PxVec3(d.magnitudeSquared())) -
                   physx::PxMat33(d * d.x, d * d.y, d * d.z);
        };
        float volume = 0;
        for (std::size_t i = 0; i < count; ++i)
            volume += static_cast<float>(simple::volume(shapes[i]));
        inertia *= volume / mass;
        for (physx::PxU32 i = 0; i < count; ++i) {
            physx::PxShape *shape = nullptr;
            if (!body.getShapes(&shape, 1, i) ||
                !shape->getFlags().isSet(physx::PxShapeFlag::eSIMULATION_SHAPE) ||
                shape->getGeometry().getType() != physx::PxGeometryType::eCONVEXMESH)
                continue;
            const auto &hull =
                static_cast<const physx::PxConvexMeshGeometry &>(shape->getGeometry());
            float v{};
            physx::PxMat33 aboutOrigin;
            physx::PxVec3 centroid;
            hull.convexMesh->getMassInformation(v, aboutOrigin, centroid);
            if (!(v > 0) || !std::isfinite(volume + v))
                return false;
            const auto pose = shape->getLocalPose();
            const auto offset = pose.transform(centroid) - center;
            const auto fraction = v / (volume + v);
            const physx::PxMat33 rotation(pose.q);
            inertia += rotation * (aboutOrigin - shift(centroid) * v) * rotation.getTranspose() +
                       shift(offset) * (volume * fraction);
            center += offset * fraction;
            volume += v;
        }
        if (!(volume > 0))
            return false;
        inertia *= mass / volume;
    }
#endif
    if (!center.isFinite() || !inertia.column0.isFinite() || !inertia.column1.isFinite() ||
        !inertia.column2.isFinite())
        return false;
    physx::PxQuat frame;
    const auto moments = physx::PxDiagonalize(inertia, frame);
    if (!moments.isFinite() || moments.minElement() <= 0 || !frame.isSane())
        return false;
    body.setMass(mass);
    body.setCMassLocalPose(physx::PxTransform(center, frame));
    body.setMassSpaceInertiaTensor(moments);
    return true;
}
#endif

template <bool reportEvents, bool reportPoints>
physx::PxFilterFlags
shinkou_filter_shader(physx::PxFilterObjectAttributes attributes0, physx::PxFilterData filterData0,
                      physx::PxFilterObjectAttributes attributes1, physx::PxFilterData filterData1,
                      physx::PxPairFlags &pairFlags, const void *, physx::PxU32) {
    if ((filterData0.word0 & filterData1.word1) == 0u ||
        (filterData1.word0 & filterData0.word1) == 0u)
        return physx::PxFilterFlag::eSUPPRESS;
    pairFlags = physx::PxPairFlag::eCONTACT_DEFAULT;
    // word2 is a per-actor opt-in. Keep the discrete flags for slow motion.
    if (filterData0.word2 || filterData1.word2) {
        pairFlags |= physx::PxPairFlag::eDETECT_CCD_CONTACT;
        if ((filterData0.word2 | filterData1.word2) & rotationBit) {
            pairFlags |= physx::PxPairFlag::eMODIFY_CONTACTS;
            // Even when the public event omits details, contactCount is
            // needed to distinguish ignored predictions from valid touches.
            if constexpr (reportEvents)
                pairFlags |= physx::PxPairFlag::eNOTIFY_CONTACT_POINTS;
        }
        if constexpr (reportEvents)
            pairFlags |= physx::PxPairFlag::eNOTIFY_TOUCH_CCD;
    }
    if constexpr (reportEvents)
        pairFlags |= physx::PxPairFlag::eNOTIFY_TOUCH_FOUND |
                     physx::PxPairFlag::eNOTIFY_TOUCH_PERSISTS |
                     physx::PxPairFlag::eNOTIFY_TOUCH_LOST;
    if constexpr (reportPoints)
        pairFlags |= physx::PxPairFlag::eNOTIFY_CONTACT_POINTS;
    if (physx::PxFilterObjectIsTrigger(attributes0) || physx::PxFilterObjectIsTrigger(attributes1))
        pairFlags = physx::PxPairFlag::eTRIGGER_DEFAULT;
#if defined(SHINKOU_WITH_PHYSX_EXTENSIONS)
    if (filterData0.word3 && filterData1.word3)
        return physx::PxFilterFlag::eCALLBACK;
#endif
    return physx::PxFilterFlag::eDEFAULT;
}

BodyId encoded_body_id(const physx::PxActor *actor) noexcept {
    return actor && actor->userData
               ? static_cast<BodyId>(reinterpret_cast<std::uintptr_t>(actor->userData))
               : InvalidBodyId;
}

ShapeIndex encoded_shape_index(const physx::PxShape *shape) noexcept {
    if (!shape || !shape->userData)
        return 0;
    const auto value = reinterpret_cast<std::uintptr_t>(shape->userData);
    return value > 0 ? static_cast<ShapeIndex>(value - 1u) : 0;
}

struct AngularCcd final : physx::PxContactModifyCallback {
    struct Orbit {
        physx::PxShape *shape;
        physx::PxVec3 arm;
        float offset;
    };
    struct Rotor {
        physx::PxRigidDynamic *body{};
        std::vector<Orbit> orbits;
        simple::AngularMotion motion{};
    };
    std::unordered_map<BodyId, Rotor> rotors;

    void insert(BodyId id, physx::PxRigidDynamic &body) {
        auto &rotor = rotors[id];
        rotor.body = &body;
        const auto center = body.getCMassLocalPose().p;
        const auto count = body.getNbShapes();
        for (physx::PxU32 i = 0; i < count; ++i) {
            physx::PxShape *shape{};
            if (!body.getShapes(&shape, 1, i) ||
                !shape->getFlags().isSet(physx::PxShapeFlag::eSIMULATION_SHAPE))
                continue;
            const auto arm = shape->getLocalPose().p - center;
            if (!arm.isZero())
                rotor.orbits.push_back({shape, arm, shape->getContactOffset()});
        }
    }

    void prepare(float dt) {
        for (auto &[id, rotor] : rotors) {
            const auto &body = *rotor.body;
            if (body.isSleeping() && math::LengthSquared(rotor.motion.turn) == 0 &&
                math::LengthSquared(rotor.motion.delta) == 0)
                continue;
            const auto pose = body.getGlobalPose();
            const auto turn = body.getAngularVelocity() * dt;
            rotor.motion = {from_px(pose.transform(body.getCMassLocalPose().p)),
                            from_px(body.getLinearVelocity() * dt), from_px(turn)};
            // The SDK inflates by each shape's own radius. Add the orbit of
            // its center about the COM, bounded by the orbit's diameter.
            for (const auto &part : rotor.orbits) {
                const auto reach = turn.cross(pose.q.rotate(part.arm)).magnitude();
                const auto offset = part.offset + std::min(reach, 2.f * part.arm.magnitude());
                if (std::isfinite(offset) && offset != part.shape->getContactOffset())
                    part.shape->setContactOffset(offset);
            }
        }
    }

    static bool primitive(const physx::PxGeometry &geometry, const physx::PxTransform &pose,
                          ShapeDesc &shape) {
        shape.localPosition = from_px(pose.p);
        shape.localRotation = from_px(pose.q);
        switch (geometry.getType()) {
        case physx::PxGeometryType::eBOX:
            shape.halfExtents =
                from_px(static_cast<const physx::PxBoxGeometry &>(geometry).halfExtents);
            break;
        case physx::PxGeometryType::eSPHERE:
            shape.type = ShapeType::Sphere;
            shape.radius = static_cast<const physx::PxSphereGeometry &>(geometry).radius;
            break;
        case physx::PxGeometryType::eCAPSULE: {
            const auto &capsule = static_cast<const physx::PxCapsuleGeometry &>(geometry);
            shape.type = ShapeType::Capsule;
            shape.radius = capsule.radius;
            shape.halfHeight = capsule.halfHeight;
            shape.localRotation = shape.localRotation * math::Quat{0, 0, -.70710678f, .70710678f};
            break;
        }
        case physx::PxGeometryType::ePLANE:
            shape.type = ShapeType::Plane;
            shape.planeNormal = {1, 0, 0};
            break;
        default:
            return false;
        }
        return true;
    }

    void refine(physx::PxContactModifyPair &pair) const {
        auto &contacts = pair.contacts;
        if (!contacts.size() || !pair.actor[0] || !pair.actor[1] || !pair.shape[0] ||
            !pair.shape[1])
            return;
        for (physx::PxU32 i = 0; i < contacts.size(); ++i)
            if (contacts.getSeparation(i) <= simple::skin)
                return;
        simple::AngularMotion motion[2]{};
        for (unsigned i = 0; i < 2; ++i) {
            const auto it = rotors.find(encoded_body_id(pair.actor[i]));
            if (it != rotors.end())
                motion[i] = it->second.motion;
            else if (pair.actor[i]->getConcreteType() != physx::PxConcreteType::eRIGID_STATIC)
                return; // Unknown dynamic trajectory. Leave the native constraint intact.
        }
        if (math::LengthSquared(motion[0].turn) + math::LengthSquared(motion[1].turn) == 0)
            return;
        // Read only immutable geometry and the transforms supplied by PhysX.
        // Body velocities and COM poses were snapshotted before simulate().
        ShapeDesc a, b;
        if (!primitive(pair.shape[0]->getGeometry(), pair.transform[0], a) ||
            !primitive(pair.shape[1]->getGeometry(), pair.transform[1], b))
            return;
        const BodyDesc identity{};
        simple::Contact hit;
        float fraction{};
        const auto result = simple::angular_trace({identity, a}, motion[0], {identity, b}, motion[1],
                                                  fraction, hit);
        if (result == simple::AngularResult::Inconclusive)
            return;
        if (result == simple::AngularResult::Miss) {
            for (physx::PxU32 i = 0; i < contacts.size(); ++i)
                contacts.ignore(i);
            return;
        }
        // Reorient the speculative constraint at the impact witness. The
        // initial closest features can have a very different moment arm.
        const auto velocity = [&](const simple::AngularMotion &path) {
            return path.delta +
                   math::Cross(path.turn, hit.point - (path.pivot + path.delta * fraction));
        };
        const float closing = math::Dot(velocity(motion[0]) - velocity(motion[1]), hit.normal);
        if (!std::isfinite(closing) || !detail::finite_vec3(hit.point) || !std::isfinite(fraction))
            return;
        contacts.setNormal(0, to_px(-hit.normal));
        contacts.setPoint(0, to_px(hit.point));
        contacts.setSeparation(0, std::max(0.f, closing * fraction));
        for (physx::PxU32 i = 1; i < contacts.size(); ++i)
            contacts.ignore(i);
    }

    void onContactModify(physx::PxContactModifyPair *const pairs, physx::PxU32 count) override {
        for (physx::PxU32 i = 0; i < count; ++i)
            refine(pairs[i]);
    }
};

} // namespace
#endif

struct PhysXPhysicsWorld::Impl {
    explicit Impl(const PhysicsWorldConfig &value) : config(detail::sanitize(value)) {
    }

    void enable_fallback() {
        if (fallback)
            return;
        PhysicsWorldConfig fallbackConfig = config;
        fallbackConfig.backend = PhysicsBackend::Simple;
        fallback = std::make_unique<SimplePhysicsWorld>(fallbackConfig);
    }

    PhysicsWorldConfig config{};
    std::unique_ptr<SimplePhysicsWorld> fallback;
    std::shared_ptr<ContactListener> contactListener;
    std::vector<ContactEvent> contactEvents;
    PhysicsStatistics statistics{};
    std::string lastError;
    double accumulatorSeconds{0.0};
    BodyId nextId{1};
    bool physxReady{false};

#if defined(SHINKOU_WITH_PHYSX)
    struct BodyRecord {
        physx::PxRigidActor *actor{nullptr};
        std::uint64_t userData{0};
        std::size_t activeIndex{0};

        BodyState state(BodyId id) const noexcept {
            const auto pose = actor->getGlobalPose();
            BodyState result;
            result.body = id;
            result.position = from_px(pose.p);
            result.centerOfMass = result.position;
            result.rotation = from_px(pose.q);
            result.userData = userData;
            result.enabled = !actor->getActorFlags().isSet(physx::PxActorFlag::eDISABLE_SIMULATION);
            if (const auto *dynamic = actor->is<physx::PxRigidDynamic>()) {
                result.dynamic = true;
                result.kinematic =
                    dynamic->getRigidBodyFlags().isSet(physx::PxRigidBodyFlag::eKINEMATIC);
                result.awake = result.enabled && !dynamic->isSleeping();
                result.linearVelocity = from_px(dynamic->getLinearVelocity());
                const auto omega = dynamic->getAngularVelocity();
                result.angularVelocity = from_px(omega);
                const auto massFrame = pose * dynamic->getCMassLocalPose();
                result.centerOfMass = from_px(massFrame.p);
                if (!result.kinematic && !omega.isZero())
                    result.angularMomentum = from_px(apply_tensor(
                        massFrame.q, dynamic->getMassSpaceInertiaTensor(), omega));
            }
            return result;
        }
    };

    struct MaterialKey {
        float staticFriction{0.0f};
        float dynamicFriction{0.0f};
        float restitution{0.0f};

        bool operator==(const MaterialKey &other) const noexcept {
            return staticFriction == other.staticFriction &&
                   dynamicFriction == other.dynamicFriction && restitution == other.restitution;
        }
    };

    struct MaterialKeyHash {
        std::size_t operator()(const MaterialKey &key) const noexcept {
            const auto hashFloat = [](float value) noexcept { return std::hash<float>{}(value); };
            std::size_t result = hashFloat(key.staticFriction);
            result ^= hashFloat(key.dynamicFriction) + static_cast<std::size_t>(0x9e3779b9u) +
                      (result << 6u) + (result >> 2u);
            result ^= hashFloat(key.restitution) + static_cast<std::size_t>(0x9e3779b9u) +
                      (result << 6u) + (result >> 2u);
            return result;
        }
    };

    physx::PxDefaultAllocator allocator;
#if defined(SHINKOU_WITH_PHYSX_EXTENSIONS)
    physx::PxDefaultErrorCallback errorCallback;
    physx::PxDefaultCpuDispatcher *dispatcher{nullptr};
    bool extensionsReady{false};
    struct ReleaseJoint {
        void operator()(physx::PxJoint *joint) const noexcept {
            joint->release();
        }
    };
    using OwnedJoint = std::unique_ptr<physx::PxJoint, ReleaseJoint>;
    std::unordered_map<JointId, OwnedJoint> joints;
    JointId nextJointId{1};

    // PhysX looks up one constraint per actor pair. Multiple links may have
    // different collision flags, and releasing one can evict that lookup.
    // Keep suppression until the last non-colliding link has been removed.
    struct JointFilter final : physx::PxSimulationFilterCallback {
        std::unordered_map<std::uint64_t, std::uint32_t> suppressed;

        static std::uint64_t key(const physx::PxActor *a, const physx::PxActor *b) {
            const auto x = encoded_body_id(a), y = encoded_body_id(b);
            return (std::uint64_t(std::min(x, y)) << 32u) | std::max(x, y);
        }

        physx::PxFilterFlags pairFound(physx::PxU64, physx::PxFilterObjectAttributes,
                                       physx::PxFilterData, const physx::PxActor *a,
                                       const physx::PxShape *, physx::PxFilterObjectAttributes,
                                       physx::PxFilterData, const physx::PxActor *b,
                                       const physx::PxShape *, physx::PxPairFlags &) override {
            return suppressed.count(key(a, b)) ? physx::PxFilterFlag::eSUPPRESS
                                               : physx::PxFilterFlag::eDEFAULT;
        }
        void pairLost(physx::PxU64, physx::PxFilterObjectAttributes, physx::PxFilterData,
                      physx::PxFilterObjectAttributes, physx::PxFilterData, bool) override {
        }
        bool statusChange(physx::PxU64 &, physx::PxPairFlags &, physx::PxFilterFlags &) override {
            return false;
        }
    } jointFilter;

    void wake_endpoint(physx::PxRigidActor *actor) {
        if (auto *body = writable_body(encoded_body_id(actor), false)) {
            if (body->isSleeping())
                ++statistics.activeDynamicBodyCount;
            body->wakeUp();
        }
    }

    void joint_changed(physx::PxRigidActor *a, physx::PxRigidActor *b, bool suppress, bool added) {
        wake_endpoint(a);
        wake_endpoint(b);
        if (!a || !b || !suppress)
            return;
        const auto key = JointFilter::key(a, b);
        auto &counts = jointFilter.suppressed;
        if (added) {
            if (++counts[key] > 1)
                return;
        } else {
            const auto it = counts.find(key);
            if (--it->second)
                return;
            counts.erase(it);
        }
        // word3 counts suppressed neighbors. Updating it re-evaluates cached
        // overlaps without resetting unrelated persistent contact manifolds.
        for (auto *actor : {a, b}) {
            const auto count = actor->getNbShapes();
            for (physx::PxU32 i = 0; i < count; ++i) {
                physx::PxShape *shape = nullptr;
                if (!actor->getShapes(&shape, 1, i))
                    continue;
                auto data = shape->getSimulationFilterData();
                data.word3 = added ? data.word3 + 1 : data.word3 - 1;
                shape->setSimulationFilterData(data);
            }
        }
    }
#else
    // Both PxDefaultErrorCallback and PxDefaultCpuDispatcherCreate live in
    // PhysXExtensions. A core-only SDK can run the same tasks synchronously.
    struct ErrorCallback final : physx::PxErrorCallback {
        void reportError(physx::PxErrorCode::Enum code, const char *message, const char *file,
                         int line) override {
            std::fprintf(stderr, "PhysX %d %s(%d) %s\n", static_cast<int>(code), file ? file : "",
                         line, message ? message : "");
        }
    } errorCallback;
    struct InlineDispatcher final : physx::PxCpuDispatcher {
        void submitTask(physx::PxBaseTask &task) override {
            task.run();
            task.release();
        }
        std::uint32_t getWorkerCount() const override {
            return 0;
        }
    } dispatcher;
#endif
    physx::PxFoundation *foundation{nullptr};
    physx::PxPhysics *physics{nullptr};
    physx::PxScene *scene{nullptr};
    std::size_t ccdBodyCount{};
    AngularCcd angularCcd;
    std::vector<BodyRecord> bodyRecords{1};
    std::vector<BodyId> activeBodyIds;
    std::vector<BodyId> freeBodyIds;
    std::unordered_map<MaterialKey, physx::PxMaterial *, MaterialKeyHash> materials;
    struct SimulationCallback;
    std::unique_ptr<SimulationCallback> callback;

    physx::PxRigidDynamic *writable_body(BodyId id, bool kinematic) const noexcept {
        if (!physxReady || id >= bodyRecords.size() || !bodyRecords[id].actor)
            return nullptr;
        auto *body = bodyRecords[id].actor->is<physx::PxRigidDynamic>();
        if (!body || body->getActorFlags().isSet(physx::PxActorFlag::eDISABLE_SIMULATION) ||
            body->getRigidBodyFlags().isSet(physx::PxRigidBodyFlag::eKINEMATIC) != kinematic)
            return nullptr;
        return body;
    }

    template <class Write> bool write_dynamic(BodyId id, bool kinematic, Write write) {
        auto *body = writable_body(id, kinematic);
        if (!body)
            return false;
        // A write can wake a sleeping body even when the next frame is too
        // short for fetchResults() to publish a new active list.
        const bool sleeping = body->isSleeping();
        write(*body);
        if (sleeping && !body->isSleeping())
            ++statistics.activeDynamicBodyCount;
        return true;
    }
#endif
};

#if defined(SHINKOU_WITH_PHYSX)
struct PhysXPhysicsWorld::Impl::SimulationCallback final : physx::PxSimulationEventCallback {
    Impl &owner;
    struct Pair {
        BodyId a, b;
        ShapeIndex x, y;
        bool operator==(const Pair &other) const noexcept {
            return a == other.a && b == other.b && x == other.x && y == other.y;
        }
    };
    struct PairHash {
        std::size_t operator()(const Pair &pair) const noexcept {
            const auto actors = (std::uint64_t(pair.a) << 32u) | pair.b;
            const auto shapes = (std::uint32_t(pair.x) << 16u) | pair.y;
            return std::hash<std::uint64_t>{}(actors) ^ std::hash<std::uint32_t>{}(shapes);
        }
    };
    // PhysX still emits notifications for prediction pairs with every
    // contact ignored. Publish transitions only for the visible contacts.
    std::unordered_set<Pair, PairHash> touching;

    void forget(BodyId id) {
        for (auto it = touching.begin(); it != touching.end();) {
            if (it->a == id || it->b == id)
                it = touching.erase(it);
            else
                ++it;
        }
    }

    explicit SimulationCallback(Impl &value) noexcept : owner(value) {
    }

    void onConstraintBreak(physx::PxConstraintInfo *, physx::PxU32) override {
    }
    void onWake(physx::PxActor **, physx::PxU32) override {
    }
    void onSleep(physx::PxActor **, physx::PxU32) override {
    }
    void onTrigger(physx::PxTriggerPair *, physx::PxU32) override {
    }
    void onAdvance(const physx::PxRigidBody *const *, const physx::PxTransform *,
                   const physx::PxU32) override {
    }

    void onContact(const physx::PxContactPairHeader &header, const physx::PxContactPair *pairs,
                   physx::PxU32 pairCount) override {
        // Removed actors may already have had their IDs and addresses reused.
        if (!header.actors[0] || !header.actors[1] || !pairs ||
            header.flags & physx::PxContactPairHeaderFlag::eREMOVED_ACTOR_0 ||
            header.flags & physx::PxContactPairHeaderFlag::eREMOVED_ACTOR_1)
            return;
        const BodyId bodyA = encoded_body_id(header.actors[0]);
        const BodyId bodyB = encoded_body_id(header.actors[1]);
        const auto &rotors = owner.angularCcd.rotors;
        const auto a = rotors.empty() ? rotors.end() : rotors.find(bodyA);
        const auto b = rotors.empty() ? rotors.end() : rotors.find(bodyB);
        const bool angular = a != rotors.end() || b != rotors.end();
        const bool rotating =
            (a != rotors.end() && math::LengthSquared(a->second.motion.turn) > 0) ||
            (b != rotors.end() && math::LengthSquared(b->second.motion.turn) > 0);
        for (physx::PxU32 pairIndex = 0; pairIndex < pairCount; ++pairIndex) {
            const auto remaining = owner.config.contactEventCapacity - owner.contactEvents.size();
            if (!remaining && !angular)
                return;
            const physx::PxContactPair &pair = pairs[pairIndex];
            ContactPhase phase;
            if (pair.events & physx::PxPairFlag::eNOTIFY_TOUCH_FOUND)
                phase = ContactPhase::Begin;
            else if (pair.events & physx::PxPairFlag::eNOTIFY_TOUCH_PERSISTS)
                phase = ContactPhase::Persist;
            else if (pair.events & physx::PxPairFlag::eNOTIFY_TOUCH_LOST)
                phase = ContactPhase::End;
            // An additional sweep may report a re-touch without a separate
            // FOUND or LOST flag. Keep the active pair alive in that case.
            else if (pair.events & physx::PxPairFlag::eNOTIFY_TOUCH_CCD)
                phase = ContactPhase::Persist;
            else
                continue;

            const ShapeIndex x = pair.flags & physx::PxContactPairFlag::eREMOVED_SHAPE_0
                                     ? 0
                                     : encoded_shape_index(pair.shapes[0]);
            const ShapeIndex y = pair.flags & physx::PxContactPairFlag::eREMOVED_SHAPE_1
                                     ? 0
                                     : encoded_shape_index(pair.shapes[1]);
            physx::PxContactPairPoint points[8];
            const auto limit = static_cast<physx::PxU32>(std::min<std::size_t>(8, remaining));
            physx::PxU32 pointCount{};
            if (pair.contactCount && (rotating || owner.config.collectContactPoints))
                pointCount = pair.extractContacts(points, rotating ? 8u : limit);
            if (rotating) {
                // Another, earlier constraint may already have redirected
                // the body before a later speculative witness could touch.
                const auto last = std::remove_if(points, points + pointCount, [](const auto &p) {
                    return p.separation > simple::skin && p.impulse.isZero();
                });
                pointCount = static_cast<physx::PxU32>(last - points);
            }
            if (angular) {
                const Pair key =
                    bodyA < bodyB ? Pair{bodyA, bodyB, x, y} : Pair{bodyB, bodyA, y, x};
                if (!pair.contactCount || (rotating && !pointCount) || phase == ContactPhase::End) {
                    if (!touching.erase(key))
                        continue;
                    phase = ContactPhase::End;
                } else if (remaining) {
                    phase =
                        touching.insert(key).second ? ContactPhase::Begin : ContactPhase::Persist;
                }
                if (!remaining)
                    continue;
            }
            pointCount = owner.config.collectContactPoints ? std::min(pointCount, limit) : 0u;
            const physx::PxU32 emittedCount = std::max<physx::PxU32>(pointCount, 1u);
            for (physx::PxU32 pointIndex = 0; pointIndex < emittedCount; ++pointIndex) {
                ContactEvent event;
                event.bodyA = bodyA;
                event.bodyB = bodyB;
                event.shapeA = x;
                event.shapeB = y;
                event.phase = phase;
                if (pointCount > 0) {
                    const auto &point = points[pointIndex];
                    event.point = from_px(point.position);
                    event.normal = from_px(point.normal);
                    event.impulse = from_px(point.impulse);
                    event.separation = point.separation;
                }
                owner.contactEvents.push_back(event);
            }
        }
    }
};
#endif

namespace {

#if defined(SHINKOU_WITH_PHYSX)
BodyId allocate_body_id(PhysXPhysicsWorld::Impl &impl) {
    if (!impl.freeBodyIds.empty()) {
        const BodyId id = impl.freeBodyIds.back();
        impl.freeBodyIds.pop_back();
        return id;
    }

    BodyId id = impl.nextId++;
    while (id == InvalidBodyId || (static_cast<std::size_t>(id) < impl.bodyRecords.size() &&
                                   impl.bodyRecords[id].actor != nullptr)) {
        if (impl.nextId == InvalidBodyId)
            impl.nextId = 1;
        id = impl.nextId++;
    }
    if (static_cast<std::size_t>(id) >= impl.bodyRecords.size())
        impl.bodyRecords.resize(static_cast<std::size_t>(id) + 1u);
    return id;
}

bool create_mesh_geometry(PhysXPhysicsWorld::Impl &impl, const ShapeDesc &desc,
                          physx::PxGeometryHolder &geometry, physx::PxBase *&ownedMesh) {
#if defined(SHINKOU_WITH_PHYSX_COOKING)
    ownedMesh = nullptr;
    if (!impl.physics || desc.vertices.empty())
        return false;
    std::vector<physx::PxVec3> points;
    points.reserve(desc.vertices.size());
    for (const auto vertex : desc.vertices)
        points.push_back(to_px(vertex));
    if (desc.type == ShapeType::ConvexMesh) {
        physx::PxConvexMeshDesc meshDesc;
        meshDesc.points.count = static_cast<physx::PxU32>(points.size());
        meshDesc.points.stride = sizeof(physx::PxVec3);
        meshDesc.points.data = points.data();
        meshDesc.flags = physx::PxConvexFlag::eCOMPUTE_CONVEX;
        const physx::PxCookingParams cookingParams(impl.physics->getTolerancesScale());
        auto *mesh = PxCreateConvexMesh(cookingParams, meshDesc,
                                        impl.physics->getPhysicsInsertionCallback());
        if (!mesh)
            return false;
        geometry = physx::PxConvexMeshGeometry(mesh);
        ownedMesh = mesh;
        return true;
    }
    if (desc.indices.size() < 3 || desc.indices.size() % 3 != 0)
        return false;
    physx::PxTriangleMeshDesc meshDesc;
    meshDesc.points.count = static_cast<physx::PxU32>(points.size());
    meshDesc.points.stride = sizeof(physx::PxVec3);
    meshDesc.points.data = points.data();
    meshDesc.triangles.count = static_cast<physx::PxU32>(desc.indices.size() / 3);
    meshDesc.triangles.stride = sizeof(std::uint32_t) * 3u;
    meshDesc.triangles.data = desc.indices.data();
    const physx::PxCookingParams cookingParams(impl.physics->getTolerancesScale());
    auto *mesh =
        PxCreateTriangleMesh(cookingParams, meshDesc, impl.physics->getPhysicsInsertionCallback());
    if (!mesh)
        return false;
    geometry = physx::PxTriangleMeshGeometry(mesh);
    ownedMesh = mesh;
    return true;
#else
    (void)impl;
    (void)desc;
    (void)geometry;
    (void)ownedMesh;
    return false;
#endif
}

physx::PxMaterial *get_or_create_material(PhysXPhysicsWorld::Impl &impl,
                                          const PhysicsMaterialDesc &desc) {
    const PhysXPhysicsWorld::Impl::MaterialKey key{desc.staticFriction, desc.dynamicFriction,
                                                   desc.restitution};
    if (const auto it = impl.materials.find(key); it != impl.materials.end())
        return it->second;

    auto *material =
        impl.physics->createMaterial(desc.staticFriction, desc.dynamicFriction, desc.restitution);
    if (!material)
        return nullptr;
    impl.materials.emplace(key, material);
    return material;
}

bool create_shape(PhysXPhysicsWorld::Impl &impl, physx::PxRigidActor &actor, const ShapeDesc &desc,
                  ShapeIndex index, const BodyDesc &body) {
    const PhysicsMaterialDesc materialDesc =
        desc.material.valid() ? desc.material : impl.config.defaultMaterial;
    auto *material = get_or_create_material(impl, materialDesc);
    if (!material)
        return false;
    physx::PxGeometryHolder geometry;
    physx::PxBase *ownedMesh = nullptr;
    switch (desc.type) {
    case ShapeType::Box:
        geometry.storeAny(physx::PxBoxGeometry(std::abs(desc.halfExtents.x),
                                               std::abs(desc.halfExtents.y),
                                               std::abs(desc.halfExtents.z)));
        break;
    case ShapeType::Sphere:
        geometry.storeAny(physx::PxSphereGeometry(std::abs(desc.radius)));
        break;
    case ShapeType::Capsule:
        if (desc.halfHeight == 0.0f)
            geometry.storeAny(physx::PxSphereGeometry(desc.radius));
        else
            geometry.storeAny(physx::PxCapsuleGeometry(desc.radius, desc.halfHeight));
        break;
    case ShapeType::Plane:
        if (!actor.is<physx::PxRigidStatic>()) {
            return false;
        }
        geometry.storeAny(physx::PxPlaneGeometry());
        break;
    case ShapeType::ConvexMesh:
    case ShapeType::TriangleMesh:
        if (!create_mesh_geometry(impl, desc, geometry, ownedMesh)) {
            return false;
        }
        break;
    default:
        return false;
    }
    auto *shape = impl.physics->createShape(geometry.any(), *material, true);
    if (!shape) {
        if (ownedMesh)
            ownedMesh->release();
        return false;
    }
    shape->userData = reinterpret_cast<void *>(static_cast<std::uintptr_t>(index) + 1u);
    math::Quat localRotation = desc.localRotation;
    if (desc.type == ShapeType::Plane)
        localRotation = math::Normalize(desc.localRotation *
                                        rotation_between({1.0f, 0.0f, 0.0f}, desc.planeNormal));
    if (desc.type == ShapeType::Capsule) {
        // PhysX capsules run along local X. Shinkou's capsule axis is local Y.
        constexpr math::Quat xToY{0.0f, 0.0f, 0.70710678f, 0.70710678f};
        localRotation = math::Normalize(desc.localRotation) * xToY;
    }
    shape->setLocalPose(physx::PxTransform(to_px(desc.localPosition), to_px(localRotation)));
    const auto filter = detail::combined_filter(body.filter, desc.filter);
    const auto ccd =
        uses_ccd(impl.config, body) ? sweepBit | (angular_ccd(body) ? rotationBit : 0u) : 0u;
    shape->setSimulationFilterData({filter.layer, filter.mask, ccd, 0u});
    shape->setQueryFilterData({filter.layer, 0u, 0u, 0u});
    shape->setFlag(physx::PxShapeFlag::eSIMULATION_SHAPE, desc.simulationEnabled);
    shape->setFlag(physx::PxShapeFlag::eSCENE_QUERY_SHAPE, body.enabled && desc.queryEnabled);
    if (!actor.attachShape(*shape)) {
        shape->release();
        if (ownedMesh)
            ownedMesh->release();
        return false;
    }
    shape->release();
    if (ownedMesh)
        ownedMesh->release();
    return true;
}
#endif

} // namespace

PhysXPhysicsWorld::PhysXPhysicsWorld(const PhysicsWorldConfig &config)
    : impl_(std::make_unique<Impl>(config)) {
#if defined(SHINKOU_WITH_PHYSX)
    impl_->foundation =
        PxCreateFoundation(PX_PHYSICS_VERSION, impl_->allocator, impl_->errorCallback);
    if (!impl_->foundation) {
        impl_->lastError = "PxCreateFoundation failed";
        impl_->enable_fallback();
        return;
    }
    impl_->physics =
        PxCreatePhysics(PX_PHYSICS_VERSION, *impl_->foundation, physx::PxTolerancesScale(), false);
    if (!impl_->physics) {
        impl_->lastError = "PxCreatePhysics failed";
        impl_->enable_fallback();
        return;
    }
    physx::PxSceneDesc sceneDesc(impl_->physics->getTolerancesScale());
    sceneDesc.gravity = to_px(impl_->config.gravity);
#if defined(SHINKOU_WITH_PHYSX_EXTENSIONS)
    impl_->extensionsReady = PxInitExtensions(*impl_->physics, nullptr);
    if (!impl_->extensionsReady) {
        impl_->lastError = "PxInitExtensions failed";
        impl_->enable_fallback();
        return;
    }
    const std::uint32_t detectedThreads = std::thread::hardware_concurrency();
    const std::uint32_t workerThreads =
        impl_->config.workerThreads == 0
            ? std::clamp(detectedThreads > 1 ? detectedThreads - 1u : 1u, 1u, 8u)
            : impl_->config.workerThreads;
    impl_->dispatcher = physx::PxDefaultCpuDispatcherCreate(workerThreads);
    if (!impl_->dispatcher) {
        impl_->lastError = "PxDefaultCpuDispatcherCreate failed";
        impl_->enable_fallback();
        return;
    }
    sceneDesc.cpuDispatcher = impl_->dispatcher;
    sceneDesc.filterCallback = &impl_->jointFilter;
#else
    sceneDesc.cpuDispatcher = &impl_->dispatcher;
#endif
    sceneDesc.flags |= physx::PxSceneFlag::eENABLE_ACTIVE_ACTORS;
    sceneDesc.solverType = physx::PxSolverType::eTGS;
    // Scene CCD is immutable. A zero pass budget avoids the SDK's extra
    // scheduling stage entirely in worlds that only use discrete collision.
    if (impl_->config.maxCcdPasses) {
        sceneDesc.flags |= physx::PxSceneFlag::eENABLE_CCD;
        sceneDesc.ccdMaxPasses = impl_->config.maxCcdPasses;
        sceneDesc.contactModifyCallback = &impl_->angularCcd;
    }
    sceneDesc.filterShader = shinkou_filter_shader<false, false>;
    if (config.enableContactEvents && config.contactEventCapacity > 0) {
        sceneDesc.filterShader = config.collectContactPoints ? shinkou_filter_shader<true, true>
                                                             : shinkou_filter_shader<true, false>;
        impl_->contactEvents.reserve(config.contactEventCapacity);
        impl_->callback = std::make_unique<Impl::SimulationCallback>(*impl_);
        sceneDesc.simulationEventCallback = impl_->callback.get();
    }
    impl_->scene = impl_->physics->createScene(sceneDesc);
    if (!impl_->scene) {
        impl_->lastError = "PxPhysics::createScene failed";
        impl_->enable_fallback();
        return;
    }
    impl_->physxReady = true;
#else
    (void)config;
    impl_->enable_fallback();
    impl_->lastError = "PhysX SDK was not found at configure time; using Simple fallback";
#endif
}

PhysXPhysicsWorld::~PhysXPhysicsWorld() {
#if defined(SHINKOU_WITH_PHYSX)
#if defined(SHINKOU_WITH_PHYSX_EXTENSIONS)
    impl_->joints.clear();
#endif
    for (const BodyId id : impl_->activeBodyIds) {
        if (static_cast<std::size_t>(id) >= impl_->bodyRecords.size())
            continue;
        auto *actor = impl_->bodyRecords[id].actor;
        if (!actor)
            continue;
        if (impl_->scene)
            impl_->scene->removeActor(*actor);
        actor->release();
    }
    impl_->activeBodyIds.clear();
    impl_->bodyRecords.clear();
    impl_->freeBodyIds.clear();
    for (auto &[key, material] : impl_->materials) {
        (void)key;
        if (material)
            material->release();
    }
    impl_->materials.clear();
    if (impl_->scene)
        impl_->scene->release();
#if defined(SHINKOU_WITH_PHYSX_EXTENSIONS)
    if (impl_->dispatcher)
        impl_->dispatcher->release();
    if (impl_->extensionsReady)
        PxCloseExtensions();
#endif
    if (impl_->physics)
        impl_->physics->release();
    if (impl_->foundation)
        impl_->foundation->release();
#endif
}

bool PhysXPhysicsWorld::is_available() const noexcept {
    return impl_->physxReady;
}

const std::string &PhysXPhysicsWorld::last_error() const noexcept {
    if (!impl_->lastError.empty())
        return impl_->lastError;
    if (impl_->physxReady || !impl_->fallback)
        return impl_->lastError;
    return impl_->fallback->last_error();
}

BodyId PhysXPhysicsWorld::create_body(const BodyDesc &desc) {
#if defined(SHINKOU_WITH_PHYSX)
    if (impl_->physxReady) {
        if (!detail::valid_body(desc)) {
            impl_->lastError = "invalid body description";
            return InvalidBodyId;
        }
        // Borrow the caller's shapes for the duration of cooking. Copying the
        // whole descriptor would also duplicate all mesh vertices and indices.
        ShapeDesc implicitBox = ShapeDesc::box(desc.halfExtents);
        implicitBox.material = impl_->config.defaultMaterial;
        const auto *shapes = desc.shapes.empty() ? &implicitBox : desc.shapes.data();
        const auto shapeCount = std::max<std::size_t>(1, desc.shapes.size());
        for (std::size_t i = 0; i < shapeCount; ++i) {
            const ShapeDesc &shape = shapes[i];
            if (!detail::valid_shape(shape)) {
                impl_->lastError = "invalid shape description";
                return InvalidBodyId;
            }
#if !defined(SHINKOU_WITH_PHYSX_COOKING)
            if (shape.type == ShapeType::ConvexMesh || shape.type == ShapeType::TriangleMesh) {
                impl_->lastError = "PhysX meshes require the PhysXCooking library";
                return InvalidBodyId;
            }
#endif
            if (desc.dynamic && !desc.kinematic && shape.simulationEnabled &&
                (shape.type == ShapeType::Plane || shape.type == ShapeType::TriangleMesh)) {
                impl_->lastError = "PhysX does not support simulated plane or triangle mesh shapes "
                                   "on non-kinematic dynamics";
                return InvalidBodyId;
            }
        }
        const BodyId id = allocate_body_id(*impl_);
        const auto release_allocated_id = [&]() noexcept {
            impl_->bodyRecords[id] = {};
            impl_->freeBodyIds.push_back(id);
        };
        auto *actor = desc.dynamic
                          ? static_cast<physx::PxRigidActor *>(impl_->physics->createRigidDynamic(
                                physx::PxTransform(to_px(desc.position), to_px(desc.rotation))))
                          : static_cast<physx::PxRigidActor *>(impl_->physics->createRigidStatic(
                                physx::PxTransform(to_px(desc.position), to_px(desc.rotation))));
        if (!actor) {
            release_allocated_id();
            impl_->lastError = "PhysX rigid actor creation failed";
            return InvalidBodyId;
        }
        auto *dynamic = actor->is<physx::PxRigidDynamic>();
        // Triangle meshes can only be attached to a dynamic actor after
        // it has been marked kinematic.
        if (dynamic && desc.kinematic)
            dynamic->setRigidBodyFlag(physx::PxRigidBodyFlag::eKINEMATIC, true);
        for (std::size_t i = 0; i < shapeCount; ++i) {
            if (!create_shape(*impl_, *actor, shapes[i], static_cast<ShapeIndex>(i), desc)) {
                actor->release();
                release_allocated_id();
                impl_->lastError =
                    "PhysX shape creation failed; check geometry and Cooking support";
                return InvalidBodyId;
            }
        }
        actor->userData = reinterpret_cast<void *>(static_cast<std::uintptr_t>(id));
        actor->setActorFlag(physx::PxActorFlag::eDISABLE_SIMULATION, !desc.enabled);
        if (dynamic && !desc.kinematic) {
            dynamic->setSolverIterationCounts(impl_->config.positionIterations,
                                              impl_->config.velocityIterations);
            if (uses_ccd(impl_->config, desc)) {
                dynamic->setRigidBodyFlag(physx::PxRigidBodyFlag::eENABLE_CCD, true);
                dynamic->setRigidBodyFlag(physx::PxRigidBodyFlag::eENABLE_CCD_FRICTION, true);
                if (angular_ccd(desc))
                    dynamic->setRigidBodyFlag(physx::PxRigidBodyFlag::eENABLE_SPECULATIVE_CCD, true);
            }
            if (desc.enabled) {
                dynamic->setLinearVelocity(to_px(desc.velocity));
                dynamic->setAngularVelocity(to_px(desc.angularVelocity));
            }
            const auto nonnegative = [](float value, float fallback) {
                return math::IsFinite(value) && value >= 0.0f ? value : fallback;
            };
            dynamic->setLinearDamping(nonnegative(desc.linearDamping, 0.05f));
            dynamic->setAngularDamping(nonnegative(desc.angularDamping, 0.05f));
            dynamic->setMaxLinearVelocity(nonnegative(desc.maxLinearVelocity, 1000.0f));
            dynamic->setMaxAngularVelocity(nonnegative(desc.maxAngularVelocity, 1000.0f));
            const float mass = desc.mass <= math::Epsilon ? 1.0f : std::max(desc.mass, 1.0e-4f);
#if defined(SHINKOU_WITH_PHYSX_EXTENSIONS)
            const bool validMass = physx::PxRigidBodyExt::setMassAndUpdateInertia(*dynamic, mass);
#else
            const bool validMass = set_core_inertia(*dynamic, shapes, shapeCount, mass);
#endif
            if (!validMass) {
                actor->release();
                release_allocated_id();
                impl_->lastError = "PhysX mass and inertia calculation failed";
                return InvalidBodyId;
            }
            const auto inertia = dynamic->getMassSpaceInertiaTensor();
            if (inertia.x != inertia.y || inertia.y != inertia.z)
                dynamic->setRigidBodyFlag(physx::PxRigidBodyFlag::eENABLE_GYROSCOPIC_FORCES, true);
        }
        if (!impl_->scene->addActor(*actor)) {
            actor->release();
            release_allocated_id();
            impl_->lastError = "PhysX scene rejected rigid actor";
            return InvalidBodyId;
        }
        // putToSleep requires a non-kinematic body already attached to a scene.
        if (dynamic && desc.enabled && !desc.kinematic && !desc.startAwake)
            dynamic->putToSleep();
        auto &record = impl_->bodyRecords[id];
        record.actor = actor;
        record.userData = desc.userData;
        record.activeIndex = impl_->activeBodyIds.size();
        impl_->activeBodyIds.push_back(id);
        if (uses_ccd(impl_->config, desc)) {
            ++impl_->ccdBodyCount;
            if (angular_ccd(desc))
                impl_->angularCcd.insert(id, *dynamic);
        }
        ++impl_->statistics.bodyCount;
        if (desc.dynamic)
            ++impl_->statistics.dynamicBodyCount;
        if (dynamic && desc.enabled && !dynamic->isSleeping())
            ++impl_->statistics.activeDynamicBodyCount;
        impl_->lastError.clear();
        return id;
    }
#endif
    return impl_->fallback ? impl_->fallback->create_body(desc) : InvalidBodyId;
}

void PhysXPhysicsWorld::destroy_body(BodyId id) {
#if defined(SHINKOU_WITH_PHYSX)
    if (static_cast<std::size_t>(id) < impl_->bodyRecords.size() && impl_->bodyRecords[id].actor) {
        auto &record = impl_->bodyRecords[id];
        auto *actor = record.actor;
#if defined(SHINKOU_WITH_PHYSX_EXTENSIONS)
        // Each release unlinks the constraint from both actors. Query slot
        // zero again so removal costs scale with this actor's connections.
        physx::PxConstraint *constraint{};
        while (!impl_->joints.empty() && actor->getConstraints(&constraint, 1)) {
            physx::PxU32 type{};
            auto *joint = static_cast<physx::PxJoint *>(constraint->getExternalReference(type));
            if (type != physx::PxConstraintExtIDs::eJOINT || !joint)
                break;
            const auto key =
                static_cast<JointId>(reinterpret_cast<std::uintptr_t>(joint->userData));
            if (!impl_->joints.count(key))
                break;
            destroy_joint(key);
        }
#endif
        auto *dynamic = actor->is<physx::PxRigidDynamic>();
        if (dynamic && dynamic->getRigidBodyFlags().isSet(physx::PxRigidBodyFlag::eENABLE_CCD)) {
            --impl_->ccdBodyCount;
            impl_->angularCcd.rotors.erase(id);
        }
        if (impl_->callback && !impl_->callback->touching.empty())
            impl_->callback->forget(id);
        const bool awake = dynamic &&
                           !actor->getActorFlags().isSet(physx::PxActorFlag::eDISABLE_SIMULATION) &&
                           !dynamic->isSleeping();
        if (impl_->scene)
            impl_->scene->removeActor(*actor);
        actor->release();
        const std::size_t activeIndex = record.activeIndex;
        const BodyId movedId = impl_->activeBodyIds.back();
        impl_->activeBodyIds[activeIndex] = movedId;
        impl_->bodyRecords[movedId].activeIndex = activeIndex;
        impl_->activeBodyIds.pop_back();
        record = {};
        impl_->freeBodyIds.push_back(id);
        if (impl_->statistics.bodyCount > 0)
            --impl_->statistics.bodyCount;
        if (dynamic && impl_->statistics.dynamicBodyCount > 0)
            --impl_->statistics.dynamicBodyCount;
        if (awake && impl_->statistics.activeDynamicBodyCount > 0)
            --impl_->statistics.activeDynamicBodyCount;
        return;
    }
#endif
    if (impl_->fallback)
        impl_->fallback->destroy_body(id);
}

JointId PhysXPhysicsWorld::create_joint(const JointDesc &desc) {
    if (impl_->fallback)
        return impl_->fallback->create_joint(desc);
#if defined(SHINKOU_WITH_PHYSX_EXTENSIONS)
    if (!impl_->physxReady)
        return InvalidJointId;
    if (!impl_->nextJointId || !detail::valid_joint(desc) ||
        (desc.bodyA && !is_valid(desc.bodyA)) || (desc.bodyB && !is_valid(desc.bodyB))) {
        impl_->lastError = "Invalid joint description or missing actor";
        return InvalidJointId;
    }
    auto *a = impl_->bodyRecords[desc.bodyA].actor;
    auto *b = impl_->bodyRecords[desc.bodyB].actor;
    if ((a && a->getActorFlags().isSet(physx::PxActorFlag::eDISABLE_SIMULATION)) ||
        (b && b->getActorFlags().isSet(physx::PxActorFlag::eDISABLE_SIMULATION)) ||
        (!impl_->writable_body(desc.bodyA, false) && !impl_->writable_body(desc.bodyB, false))) {
        impl_->lastError = "A joint needs enabled actors and at least one movable body";
        return InvalidJointId;
    }
    const physx::PxTransform frameA(to_px(desc.localAnchorA), to_px(desc.localRotationA));
    const physx::PxTransform frameB(to_px(desc.localAnchorB), to_px(desc.localRotationB));
    auto &physics = *impl_->physics;
    Impl::OwnedJoint joint;
    switch (desc.type) {
    case JointType::Fixed:
        joint.reset(physx::PxFixedJointCreate(physics, a, frameA, b, frameB));
        break;
    case JointType::Ball:
        joint.reset(physx::PxSphericalJointCreate(physics, a, frameA, b, frameB));
        break;
    case JointType::Hinge: {
        auto *hinge = physx::PxRevoluteJointCreate(physics, a, frameA, b, frameB);
        joint.reset(hinge);
        if (hinge && desc.enableLimit) {
            hinge->setLimit(physx::PxJointAngularLimitPair(desc.lowerLimit, desc.upperLimit));
            hinge->setRevoluteJointFlag(physx::PxRevoluteJointFlag::eLIMIT_ENABLED, true);
        }
        if (hinge && desc.enableMotor) {
            hinge->setConstraintFlag(physx::PxConstraintFlag::eDRIVE_LIMITS_ARE_FORCES, true);
            hinge->setDriveForceLimit(desc.maxMotorTorque);
            hinge->setDriveVelocity(desc.motorSpeed, false);
            hinge->setRevoluteJointFlag(physx::PxRevoluteJointFlag::eDRIVE_ENABLED, true);
        }
        break;
    }
    case JointType::Distance: {
        // A zero-length link has no defined direction. Lock all three
        // translations at the pivot instead of choosing an arbitrary normal.
        if (desc.maxDistance == 0) {
            joint.reset(physx::PxSphericalJointCreate(physics, a, frameA, b, frameB));
            break;
        }
        auto *distance = physx::PxDistanceJointCreate(physics, a, frameA, b, frameB);
        joint.reset(distance);
        if (distance) {
            distance->setMaxDistance(desc.maxDistance);
            distance->setMinDistance(desc.minDistance);
            distance->setTolerance(8.f * std::numeric_limits<float>::epsilon() *
                                   std::max(desc.maxDistance, .001f));
            distance->setDistanceJointFlags(physx::PxDistanceJointFlag::eMIN_DISTANCE_ENABLED |
                                            physx::PxDistanceJointFlag::eMAX_DISTANCE_ENABLED);
        }
        break;
    }
    }
    if (!joint) {
        impl_->lastError = "PhysX joint creation failed";
        return InvalidJointId;
    }
    joint->setConstraintFlag(physx::PxConstraintFlag::eCOLLISION_ENABLED, desc.collideConnected);
    const JointId id = impl_->nextJointId++;
    joint->userData = reinterpret_cast<void *>(static_cast<std::uintptr_t>(id));
    impl_->joints.emplace(id, std::move(joint));
    impl_->statistics.jointCount = impl_->joints.size();
    impl_->joint_changed(a, b, !desc.collideConnected, true);
    impl_->lastError.clear();
    return id;
#else
    impl_->lastError = "PhysX joints require the PhysXExtensions library";
    return InvalidJointId;
#endif
}

void PhysXPhysicsWorld::destroy_joint(JointId id) {
    if (impl_->fallback) {
        impl_->fallback->destroy_joint(id);
        return;
    }
#if defined(SHINKOU_WITH_PHYSX_EXTENSIONS)
    const auto it = impl_->joints.find(id);
    if (it == impl_->joints.end())
        return;
    physx::PxRigidActor *a{}, *b{};
    it->second->getActors(a, b);
    const bool suppress =
        !it->second->getConstraintFlags().isSet(physx::PxConstraintFlag::eCOLLISION_ENABLED);
    impl_->joints.erase(it);
    impl_->statistics.jointCount = impl_->joints.size();
    impl_->joint_changed(a, b, suppress, false);
#endif
}

bool PhysXPhysicsWorld::is_joint_valid(JointId id) const noexcept {
    if (impl_->fallback)
        return impl_->fallback->is_joint_valid(id);
#if defined(SHINKOU_WITH_PHYSX_EXTENSIONS)
    return impl_->physxReady && impl_->joints.count(id) != 0;
#else
    return false;
#endif
}

bool PhysXPhysicsWorld::is_valid(BodyId id) const noexcept {
#if defined(SHINKOU_WITH_PHYSX)
    if (impl_->physxReady && static_cast<std::size_t>(id) < impl_->bodyRecords.size() &&
        impl_->bodyRecords[id].actor)
        return true;
#endif
    return impl_->fallback && impl_->fallback->is_valid(id);
}

bool PhysXPhysicsWorld::get_body_state(BodyId id, BodyState &output) const noexcept {
#if defined(SHINKOU_WITH_PHYSX)
    if (impl_->physxReady && static_cast<std::size_t>(id) < impl_->bodyRecords.size() &&
        impl_->bodyRecords[id].actor) {
        output = impl_->bodyRecords[id].state(id);
        return true;
    }
#endif
    return impl_->fallback && impl_->fallback->get_body_state(id, output);
}

void PhysXPhysicsWorld::get_body_ids(std::vector<BodyId> &output) const {
    output.clear();
#if defined(SHINKOU_WITH_PHYSX)
    if (impl_->physxReady) {
        output = impl_->activeBodyIds;
        return;
    }
#endif
    if (impl_->fallback)
        impl_->fallback->get_body_ids(output);
}

void PhysXPhysicsWorld::get_body_states(std::vector<BodyState> &output) const {
    output.clear();
#if defined(SHINKOU_WITH_PHYSX)
    if (impl_->physxReady) {
        output.reserve(impl_->activeBodyIds.size());
        for (const BodyId id : impl_->activeBodyIds)
            output.push_back(impl_->bodyRecords[id].state(id));
        return;
    }
#endif
    if (impl_->fallback)
        impl_->fallback->get_body_states(output);
}

bool PhysXPhysicsWorld::set_body_transform(BodyId id, math::Vec3 position, math::Quat rotation,
                                           bool wake) {
#if defined(SHINKOU_WITH_PHYSX)
    if (impl_->physxReady && static_cast<std::size_t>(id) < impl_->bodyRecords.size() &&
        impl_->bodyRecords[id].actor) {
        auto *actor = impl_->bodyRecords[id].actor;
        if (!detail::finite_vec3(position) || !detail::finite_quat(rotation))
            return false;
        const auto *dynamic = wake ? actor->is<physx::PxRigidDynamic>() : nullptr;
        const bool sleeping =
            dynamic && !actor->getActorFlags().isSet(physx::PxActorFlag::eDISABLE_SIMULATION) &&
            dynamic->isSleeping();
        actor->setGlobalPose(physx::PxTransform(to_px(position), to_px(rotation)), wake);
        if (sleeping && !dynamic->isSleeping())
            ++impl_->statistics.activeDynamicBodyCount;
        return true;
    }
#else
    (void)position;
    (void)rotation;
    (void)wake;
#endif
    return impl_->fallback && impl_->fallback->set_body_transform(id, position, rotation, wake);
}

bool PhysXPhysicsWorld::set_linear_velocity(BodyId id, math::Vec3 velocity) {
#if defined(SHINKOU_WITH_PHYSX)
    if (impl_->physxReady)
        return detail::finite_vec3(velocity) && impl_->write_dynamic(id, false, [&](auto &body) {
            body.setLinearVelocity(to_px(velocity));
        });
#endif
    return impl_->fallback && impl_->fallback->set_linear_velocity(id, velocity);
}

bool PhysXPhysicsWorld::set_angular_velocity(BodyId id, math::Vec3 velocity) {
#if defined(SHINKOU_WITH_PHYSX)
    if (impl_->physxReady)
        return detail::finite_vec3(velocity) && impl_->write_dynamic(id, false, [&](auto &body) {
            body.setAngularVelocity(to_px(velocity));
        });
#endif
    return impl_->fallback && impl_->fallback->set_angular_velocity(id, velocity);
}

bool PhysXPhysicsWorld::add_force(BodyId id, math::Vec3 force) {
#if defined(SHINKOU_WITH_PHYSX)
    if (impl_->physxReady)
        return detail::finite_vec3(force) &&
               impl_->write_dynamic(id, false, [&](auto &body) { body.addForce(to_px(force)); });
#endif
    return impl_->fallback && impl_->fallback->add_force(id, force);
}

bool PhysXPhysicsWorld::add_torque(BodyId id, math::Vec3 torque) {
#if defined(SHINKOU_WITH_PHYSX)
    if (impl_->physxReady)
        return detail::finite_vec3(torque) &&
               impl_->write_dynamic(id, false, [&](auto &body) { body.addTorque(to_px(torque)); });
#endif
    return impl_->fallback && impl_->fallback->add_torque(id, torque);
}

bool PhysXPhysicsWorld::add_impulse_at_point(BodyId id, math::Vec3 impulse, math::Vec3 worldPoint) {
    if (impl_->fallback)
        return impl_->fallback->add_impulse_at_point(id, impulse, worldPoint);
#if defined(SHINKOU_WITH_PHYSX)
    auto *body = impl_->writable_body(id, false);
    if (!body || !detail::finite_vec3(impulse) || !detail::finite_vec3(worldPoint))
        return false;
    const auto massFrame = body->getGlobalPose() * body->getCMassLocalPose();
    const auto j = to_px(impulse);
    const auto deltaL = (to_px(worldPoint) - massFrame.p).cross(j);
    const auto linear = body->getLinearVelocity() + j * body->getInvMass();
    const auto angular = body->getAngularVelocity() +
                         apply_tensor(massFrame.q, body->getMassSpaceInvInertiaTensor(), deltaL);
    if (!linear.isFinite() || !angular.isFinite())
        return false;
    // Apply both velocity changes immediately so callers can read the
    // post-impact state without waiting for the next simulation tick.
    const bool sleeping = body->isSleeping();
    body->setLinearVelocity(linear);
    body->setAngularVelocity(angular);
    if (sleeping && !body->isSleeping())
        ++impl_->statistics.activeDynamicBodyCount;
    return true;
#else
    return false;
#endif
}

bool PhysXPhysicsWorld::set_kinematic_target(BodyId id, math::Vec3 position, math::Quat rotation) {
#if defined(SHINKOU_WITH_PHYSX)
    if (impl_->physxReady)
        return detail::finite_vec3(position) && detail::finite_quat(rotation) &&
               impl_->write_dynamic(id, true, [&](auto &body) {
                   body.setKinematicTarget(physx::PxTransform(to_px(position), to_px(rotation)));
               });
#endif
    return impl_->fallback && impl_->fallback->set_kinematic_target(id, position, rotation);
}

void PhysXPhysicsWorld::set_gravity(math::Vec3 gravity) noexcept {
    if (!math::IsFinite(gravity.x) || !math::IsFinite(gravity.y) || !math::IsFinite(gravity.z))
        return;
    impl_->config.gravity = gravity;
#if defined(SHINKOU_WITH_PHYSX)
    if (impl_->scene)
        impl_->scene->setGravity(to_px(gravity));
#endif
    if (impl_->fallback)
        impl_->fallback->set_gravity(gravity);
}

math::Vec3 PhysXPhysicsWorld::gravity() const noexcept {
#if defined(SHINKOU_WITH_PHYSX)
    if (impl_->scene)
        return from_px(impl_->scene->getGravity());
#endif
    return impl_->fallback ? impl_->fallback->gravity() : impl_->config.gravity;
}

#if defined(SHINKOU_WITH_PHYSX)
namespace {

bool simulate_once(PhysXPhysicsWorld::Impl &impl, float dt) {
    if (!impl.angularCcd.rotors.empty())
        impl.angularCcd.prepare(dt);
    if (!impl.scene->simulate(dt) || !impl.scene->fetchResults(true)) {
        impl.lastError = "PhysX scene simulation failed";
        return false;
    }
    // Only rigid actors are inserted into this scene. PhysX tracks its active
    // dynamics and kinematics, so static and sleeping actors need no scan.
    physx::PxU32 active = 0;
    auto **actors = impl.scene->getActiveActors(active);
    if (impl.ccdBodyCount) {
        // A sweep also advances the struck dynamic. Validate both sides via
        // the active list before publishing events or running another substep.
        // Some MSVC /fp:fast SDK builds produce NaNs at zero angular speed.
        for (physx::PxU32 i = 0; i < active; ++i) {
            const auto *actor = static_cast<const physx::PxRigidDynamic *>(actors[i]);
            if (!actor->getGlobalPose().isSane()) {
                impl.contactEvents.clear();
                impl.physxReady = false;
                impl.lastError = "Invalid PhysX CCD pose on body " +
                                 std::to_string(encoded_body_id(actor)) +
                                 ". Recreate the world. On MSVC build the PhysX SDK with "
                                 "PX_FLOAT_POINT_PRECISE_MATH=ON.";
                return false;
            }
        }
    }
    impl.statistics.activeDynamicBodyCount = active;
    ++impl.statistics.simulationSteps;
    impl.statistics.simulatedSeconds += dt;
    return true;
}

} // namespace
#endif

void PhysXPhysicsWorld::step(float dt) {
    if (impl_->fallback) {
        impl_->fallback->step(dt);
        return;
    }
#if defined(SHINKOU_WITH_PHYSX)
    if (!impl_->physxReady)
        return;
    impl_->contactEvents.clear();
    impl_->statistics.lastContactEventCount = 0;
    if (!math::IsFinite(dt) || dt <= 0.0f) {
        impl_->lastError = "step duration must be finite and positive";
        return;
    }
    const bool simulationOk =
        detail::advance(impl_->config, impl_->accumulatorSeconds, dt,
                        [this](float seconds) { return simulate_once(*impl_, seconds); });
    impl_->statistics.accumulatorSeconds = static_cast<float>(impl_->accumulatorSeconds);
    impl_->statistics.lastContactEventCount = impl_->contactEvents.size();
    if (simulationOk)
        impl_->lastError.clear();
    detail::publish(impl_->contactListener, impl_->contactEvents);
#endif
}

bool PhysXPhysicsWorld::raycast(const RaycastQuery &query, RaycastHit &hit) const {
#if defined(SHINKOU_WITH_PHYSX)
    if (impl_->physxReady) {
        if (!detail::finite_vec3(query.origin) || !detail::finite_vec3(query.direction) ||
            !math::IsFinite(query.maxDistance) || query.maxDistance <= 0.0f ||
            query.layerMask == 0u)
            return false;
        const float length = math::Length(query.direction);
        if (!math::IsFinite(length) || length <= math::Epsilon)
            return false;
        if (!query.includeStatic && !query.includeDynamic)
            return false;
        physx::PxQueryFlags flags;
        if (query.includeStatic)
            flags |= physx::PxQueryFlag::eSTATIC;
        if (query.includeDynamic)
            flags |= physx::PxQueryFlag::eDYNAMIC;
        // Matching word0 is PhysX's built-in non-batched layer test. A
        // zero-touch buffer requests the closest blocking hit only.
        const physx::PxQueryFilterData filter({query.layerMask, 0u, 0u, 0u}, flags);
        physx::PxRaycastBuffer buffer;
        const math::Vec3 direction = query.direction / length;
        if (!impl_->scene->raycast(to_px(query.origin), to_px(direction), query.maxDistance, buffer,
                                   physx::PxHitFlag::ePOSITION | physx::PxHitFlag::eNORMAL,
                                   filter) ||
            !buffer.hasBlock || !buffer.block.actor)
            return false;
        const auto &block = buffer.block;
        hit.body = encoded_body_id(block.actor);
        hit.point = from_px(block.position);
        hit.normal = from_px(block.normal);
        hit.distance = block.distance;
        hit.shape = encoded_shape_index(block.shape);
        hit.userData = static_cast<std::size_t>(hit.body) < impl_->bodyRecords.size() &&
                               impl_->bodyRecords[hit.body].actor
                           ? impl_->bodyRecords[hit.body].userData
                           : 0;
        return true;
    }
#endif
    return impl_->fallback && impl_->fallback->raycast(query, hit);
}

void PhysXPhysicsWorld::set_contact_listener(ContactListener listener) {
    if (impl_->fallback)
        impl_->fallback->set_contact_listener(std::move(listener));
    else
        impl_->contactListener =
            listener ? std::make_shared<ContactListener>(std::move(listener)) : nullptr;
}

void PhysXPhysicsWorld::drain_contact_events(std::vector<ContactEvent> &output) {
    if (impl_->fallback) {
        impl_->fallback->drain_contact_events(output);
        return;
    }
    detail::drain(impl_->contactEvents, output);
}

const PhysicsStatistics &PhysXPhysicsWorld::statistics() const noexcept {
    return impl_->physxReady || !impl_->fallback ? impl_->statistics
                                                 : impl_->fallback->statistics();
}

} // namespace shinkou::physics
