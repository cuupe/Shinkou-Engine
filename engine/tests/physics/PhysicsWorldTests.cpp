#include "shinkou/physics/PhysicsWorld.h"
#include "shinkou/physics/SpringRig.h"
#include <algorithm>
#include <iostream>
#include <vector>

int main() {
    using namespace shinkou::physics;
    PhysicsWorldConfig config;
    config.backend = PhysicsBackend::Simple;
    config.useFixedTimeStep = false;
    config.gravity = {0.0f, -9.81f, 0.0f};

    auto world = create_physics_world(config);
    if (!world || world->backend() != PhysicsBackend::Simple || !world->is_available()) return 1;
    if (!PhysicsMaterialDesc{}.valid()) return 2;
    PhysicsMaterialDesc invalidMaterial;
    invalidMaterial.restitution = 2.0f;
    if (invalidMaterial.valid()) return 3;

    BodyDesc ground;
    ground.position = {0.0f, -0.5f, 0.0f};
    ground.dynamic = false;
    ground.halfExtents = {5.0f, 0.5f, 5.0f};
    const BodyId groundId = world->create_body(ground);
    if (!world->is_valid(groundId)) return 4;

    BodyDesc body;
    body.position = {0.0f, 2.0f, 0.0f};
    body.mass = 2.0f;
    body.userData = 42;
    body.halfExtents = {0.5f, 0.5f, 0.5f};
    const BodyId bodyId = world->create_body(body);
    if (!world->is_valid(bodyId)) return 5;

    BodyState state;
    if (!world->get_body_state(bodyId, state) || state.userData != 42 || !state.dynamic) return 6;
    world->step(0.1f);
    if (!world->get_body_state(bodyId, state) || !(state.position.y < 2.0f)) return 7;
    if (!world->add_force(bodyId, {0.0f, 20.0f, 0.0f})) return 8;
    if (!world->set_linear_velocity(bodyId, {1.0f, 0.0f, 0.0f})) return 9;
    if (!world->set_body_transform(bodyId, {1.0f, 3.0f, 0.0f}, shinkou::math::Quat::Identity())) return 10;

    RaycastHit hit;
    if (!world->raycast({1.0f, 5.0f, 0.0f}, {0.0f, -1.0f, 0.0f}, 10.0f, hit) || hit.body != bodyId || hit.userData != 42) return 11;
    RaycastQuery staticOnly;
    staticOnly.origin = {0.0f, 5.0f, 0.0f};
    staticOnly.direction = {0.0f, -1.0f, 0.0f};
    staticOnly.maxDistance = 10.0f;
    staticOnly.includeDynamic = false;
    if (!world->raycast(staticOnly, hit) || hit.body != groundId) return 12;

    std::vector<BodyId> ids;
    world->get_body_ids(ids);
    if (ids.size() != 2) return 13;
    std::vector<BodyState> states;
    world->get_body_states(states);
    if (states.size() != 2) return 14;
    world->destroy_body(bodyId);
    if (world->is_valid(bodyId)) return 15;

    auto automatic = create_physics_world();
    if (!automatic || !automatic->is_available()) return 16;
    const char* automaticBackend = automatic->backend_name();
    const BodyId automaticBody = automatic->create_body({});
    if (!automatic->is_valid(automaticBody)) return 17;

    if (physx_available()) {
        // PhysX permits one PxFoundation instance per process. Release the
        // Auto world before constructing the explicit PhysX coverage world.
        automatic.reset();
        PhysicsWorldConfig physxConfig = config;
        physxConfig.backend = PhysicsBackend::PhysX;
        auto physx = create_physics_world(physxConfig);
        if (!physx || !physx->is_available()) return 18;
        BodyDesc physxGround = ground;
        BodyDesc physxBody = body;
        physxBody.position = {0.0f, 2.0f, 0.0f};
        const BodyId physxGroundId = physx->create_body(physxGround);
        const BodyId physxBodyId = physx->create_body(physxBody);
        if (physxGroundId == InvalidBodyId || physxBodyId == InvalidBodyId) return 19;
        physx->step(0.1f);
        if (!physx->get_body_state(physxBodyId, state) || !(state.position.y < 2.0f)) return 20;
        physx->get_body_states(states);
        if (states.size() != 2) return 21;
        RaycastQuery physxStaticOnly;
        physxStaticOnly.origin = {0.0f, 5.0f, 0.0f};
        physxStaticOnly.direction = {0.0f, -1.0f, 0.0f};
        physxStaticOnly.maxDistance = 10.0f;
        physxStaticOnly.includeDynamic = false;
        if (!physx->raycast(physxStaticOnly, hit) || hit.body != physxGroundId) return 22;
        physx->destroy_body(physxBodyId);
        const BodyId recycledBodyId = physx->create_body(physxBody);
        if (recycledBodyId != physxBodyId || !physx->is_valid(recycledBodyId)) return 23;
    }

    // A kinematic root drives a hanging link with a constrained pivot.
    SpringRig rig;
    BodyDesc root;
    root.kinematic = true;
    root.shapes = {ShapeDesc::sphere(.1f)};
    root.filter.mask = 0;
    BodyDesc link;
    link.position = {0,-1,0};
    link.shapes = {ShapeDesc::capsule(.1f,.5f)};
    SpringJoint joint;
    joint.b = 1;
    joint.angularMin.z = -.5f;
    joint.angularMax.z = .5f;
    joint.angularSpring.z = 3;
    if (!rig.add_body(root) || !rig.add_body(link) || !rig.add_joint(joint)) return 24;
    rig.teleport(0,{.24f,0,0},{});
    rig.step();
    if (!(std::abs(rig.state(1).rotation.z)>.01f)) return 25;
    for (int i=0; i<180; ++i) rig.step();
    const auto &bob = rig.state(1);
    auto pivot = bob.position + shinkou::math::Rotate(bob.rotation,{0,1,0});
    if (!(shinkou::math::Length(pivot-rig.state(0).position)<.02f)) return 26;
    if (rig.contacts() || std::abs(bob.rotation.z)>.26f) return 27;
    rig.teleport(1,{0,-1,0},{});
    if (shinkou::math::Length(rig.state(1).linearVelocity)>0) return 28;
    for (bool masked : {false,true}) {
        SpringRig overlap({0,0,0});
        root.filter.mask = masked ? 0u : 1u;
        link.position = {.12f,0,0};
        if (!overlap.add_body(root) || !overlap.add_body(link)) return 29;
        overlap.step();
        if ((overlap.contacts()>0) == masked) return 30;
        if (masked ? overlap.state(1).position.x>.13f : overlap.state(1).position.x<.19f) return 31;
    }
    // Static, limited and unconstrained axes may all share a joint. The five
    // passes must apply the same implicit spring as the scalar expression.
    for (int mode=0; mode<3; ++mode) {
        using namespace shinkou::math;
        SpringRig limits({0,0,0});
        BodyDesc anchor;
        anchor.kinematic = true;
        anchor.filter.mask = 0;
        anchor.shapes = {ShapeDesc::sphere(.2f)};
        BodyDesc weight = anchor;
        weight.kinematic = false;
        weight.mass = 2.f;
        SpringJoint c;
        c.b = 1;
        c.linearMin = {.1f,-.25f,1.f};
        c.linearMax = mode == 0 ? c.linearMin : Vec3{.1f,.25f,-1.f};
        c.linearSpring = mode == 2 ? Vec3{1000,0,3600} : Vec3{};
        if (!limits.add_body(anchor) || !limits.add_body(weight) || !limits.add_joint(c))
            return 32;
        limits.teleport(1, {1,2,3}, {});
        limits.step();
        auto expected = Vec3{1,2,3};
        for(int pass=0;pass<5;++pass)
            for(int k=0;k<3;++k) {
                const auto lo=c.linearMin[k], hi=c.linearMax[k];
                auto clamp = [&](float x) { return lo<=hi ? std::clamp(x,lo,hi) : x; };
                const auto dt = SpringRig::stepSeconds;
                expected[k] = clamp(clamp(expected[k]) / (1+c.linearSpring[k]*.1f*dt*dt));
            }
        if (Length(limits.state(1).position-expected) > 1.e-5f) return 33;
    }
    // The first contact pushes the middle sphere into the third. The second
    // pair must see the new position, including in the broad phase.
    {
        SpringRig chain({0,0,0});
        BodyDesc sphere;
        sphere.shapes = {ShapeDesc::sphere(1)};
        sphere.kinematic = true;
        if (!chain.add_body(sphere)) return 34;
        sphere.kinematic = false;
        sphere.position.y = 1;
        if (!chain.add_body(sphere)) return 35;
        sphere.position.y = 3.5f;
        if (!chain.add_body(sphere)) return 36;
        chain.step();
        if (chain.state(2).position.y < 3.74f || chain.contacts() < 2) return 37;
    }
    std::cout << "physics world tests passed (" << automaticBackend << ")\n";
    return 0;
}
