#include "shinkou/physics/PhysicsWorld.h"
#include "shinkou/physics/SpringRig.h"
#include "ClothBenchmarks.h"
#include "PhysicsSolverBenchmarks.h"
#include "SpringBenchmarks.h"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <iomanip>
#include <iostream>
#include <string_view>
#include <vector>

namespace {
int benchmark_simple() {
    using namespace shinkou::physics;
    using Clock = std::chrono::steady_clock;
    // Shuffle spatial neighbours apart in creation order. The three scenes use
    // the same solver, including queue drain for the persistent contact case.
    constexpr unsigned count = 4096, warmup = 5, steps = 30, rays = 256;
    for (const std::string_view scene : {"moving", "static-heavy", "contacts"}) {
        PhysicsWorldConfig config;
        config.backend = PhysicsBackend::Simple;
        config.gravity = {};
        config.enableContactEvents = scene == "contacts";
        auto world = create_physics_world(config);
        for (unsigned i = 0; i < count; ++i) {
            const unsigned cell = (i * 2333u) % count;
            BodyDesc body;
            body.dynamic = scene != "static-heavy" || cell % 16 == 0;
            body.position = {float(cell % 64) * 2, 4, float(cell / 64) * 2};
            if (scene == "contacts")
                body.position.x -= float(cell % 2);
            else if (body.dynamic)
                body.velocity.x = (cell & 1) ? .25f : -.25f;
            if (!world->create_body(body))
                return 1;
        }
        std::vector<ContactEvent> contacts;
        std::vector<double> times;
        times.reserve(steps);
        for (unsigned i = 0; i < warmup + steps; ++i) {
            const auto start = Clock::now();
            world->step(config.fixedTimeStep);
            if (config.enableContactEvents)
                world->drain_contact_events(contacts);
            const auto end = Clock::now();
            if (i >= warmup)
                times.push_back(std::chrono::duration<double, std::milli>(end - start).count());
            if (config.enableContactEvents && contacts.size() != count / 2)
                return 2;
        }
        std::sort(times.begin(), times.end());
        double checksum = 0;
        unsigned hits = 0;
        const auto start = Clock::now();
        for (unsigned i = 0; i < rays; ++i) {
            const auto cell = (i * 131u) % count;
            RaycastHit hit;
            if (world->raycast({float(cell % 64) * 2, 10, float(cell / 64) * 2},
                               {0, -1, 0}, 20, hit)) {
                checksum += hit.body + hit.distance;
                ++hits;
            }
        }
        const auto elapsed = std::chrono::duration<double, std::micro>(Clock::now() - start);
        std::vector<BodyState> states;
        world->get_body_states(states);
        for (const auto &s : states)
            checksum += s.position.x + 2 * s.position.y + 3 * s.position.z;
        std::cout << "Simple " << scene << " bodies=" << count << " steps=" << steps
                  << " median_ms=" << times[steps / 2] << " p95_ms=" << times[steps * 95 / 100]
                  << " contacts=" << contacts.size() << " us/ray=" << elapsed.count() / rays
                  << " hits=" << hits << " checksum=" << std::setprecision(15) << checksum
                  << std::setprecision(6) << std::endl;
        if (hits != (config.enableContactEvents ? rays / 2 : rays) || !std::isfinite(checksum))
            return 3;
    }
    return 0;
}

int benchmark_springs() {
    using namespace shinkou::physics;
    using namespace shinkou::math;
    // Deliberately leave a tail after each group of four independent joints.
    constexpr std::size_t chains = 257, links = 6, stride = links + 1;
    constexpr int warmup = 30, iterations = 480;
    SpringRig rig;
    for (std::size_t i = 0; i < chains; ++i) {
        BodyDesc body;
        body.filter.mask = 0; // Isolate constraints from inter-chain contacts.
        body.shapes = {ShapeDesc::capsule(.04f, .1f)};
        body.mass = .5f + .1f * float(i % 8);
        for (std::size_t j = 0; j <= links; ++j) {
            body.kinematic = j == 0;
            body.position = {0, -.25f * float(j), 0};
            if (!rig.add_body(body))
                return 1;
            if (j == 0)
                continue;
            SpringJoint joint;
            joint.b = i * stride + j;
            joint.a = joint.b - 1;
            joint.position = body.position + Vec3{0, .125f, 0};
            joint.angularMin = {-.35f, -.15f, -.4f};
            joint.angularMax = {.35f, .15f, .4f};
            joint.angularSpring = {2, 1, 3};
            if (!rig.add_joint(joint))
                return 2;
        }
    }

    using Clock = std::chrono::steady_clock;
    Clock::duration measured{};
    for (int step = -warmup; step < iterations; ++step) {
        // Animate the kinematic anchors outside the measured solver interval.
        for (std::size_t i = 0; i < chains; ++i) {
            const float t = .08f * float(step) + .13f * float(i);
            const Vec3 p{.15f * std::sin(t), 0, .08f * std::cos(t)};
            rig.teleport(i * stride, p, FromAxisAngle({0, 0, 1}, .4f * std::sin(t)));
        }
        const auto start = Clock::now();
        rig.step();
        if (step >= 0)
            measured += Clock::now() - start;
    }
    const double elapsed = std::chrono::duration<double>(measured).count();
    double checksum = 0;
    for (std::size_t i = 0; i < chains * stride; ++i) {
        const auto &s = rig.state(i);
        checksum += Dot(s.position, Vec3{1, 2, 3}) + Dot(s.rotation, Quat{1, 2, 3, 4});
    }
    std::cout << "spring rig benchmark\n"
              << "  chains: " << chains << "\n"
              << "  bodies: " << chains * stride << "\n"
              << "  joints: " << rig.joints() << "\n"
              << "  measured steps: " << iterations << "\n"
              << "  ms/step: " << elapsed * 1000 / iterations << "\n"
              << "  joint-steps/s: " << double(rig.joints()) * iterations / elapsed << "\n"
              << "  checksum: " << std::setprecision(17) << checksum << "\n";
    return std::isfinite(checksum) && elapsed > 0 ? 0 : 3;
}
} // namespace

int main(int argc, char **argv) {
    if (argc == 2 && std::string_view(argv[1]) == "--cloth-layers") {
        RunClothLayerBenchmarks();
        return 0;
    }
    if (argc == 2 && std::string_view(argv[1]) == "--angular-ccd")
        return RunAngularBenchmarks();
    if (argc == 2 && std::string_view(argv[1]) == "--cloth-ccd") {
        RunClothContinuousBenchmarks();
        return 0;
    }
    if (argc == 2 && std::string_view(argv[1]) == "--islands")
        return RunIslandBenchmarks();
    if (argc == 2 && std::string_view(argv[1]) == "--joints")
        return RunJointBenchmarks();
    if (argc == 2 && std::string_view(argv[1]) == "--ccd")
        return RunCcdBenchmarks();
    if (argc == 2 && std::string_view(argv[1]) == "--cloth-self") {
        RunClothSelfBenchmarks();
        return 0;
    }
    if (argc == 2 && std::string_view(argv[1]) == "--cloth") {
        RunClothBenchmarks();
        return 0;
    }
    if (argc == 2 && std::string_view(argv[1]) == "--spring-collisions") {
        RunSpringCollisionBenchmarks();
        return 0;
    }
    if (argc == 2 && std::string_view(argv[1]) == "--simple")
        return benchmark_simple();
    if (argc == 2 && std::string_view(argv[1]) == "--spring")
        return benchmark_springs();

    using namespace shinkou::physics;
    PhysicsWorldConfig config;
    config.backend = PhysicsBackend::PhysX;
    config.useFixedTimeStep = false;
    config.workerThreads = 0;
    auto world = create_physics_world(config);
    if (!world || world->backend() != PhysicsBackend::PhysX || !world->is_available()) {
        std::cerr << "physics benchmark requires a real PhysX backend: "
                  << (world ? world->last_error() : "allocation failed") << '\n';
        return 1;
    }

    constexpr std::size_t bodyCount = 4096;
    constexpr int iterations = 120;
    for (std::size_t index = 0; index < bodyCount; ++index) {
        BodyDesc desc;
        desc.position = {static_cast<float>(index % 64u),
                         2.0f + static_cast<float>(index / 64u) * 1.1f, 0.0f};
        desc.halfExtents = {0.45f, 0.45f, 0.45f};
        desc.userData = index;
        if (world->create_body(desc) == InvalidBodyId)
            return 2;
    }

    const auto start = std::chrono::steady_clock::now();
    for (int iteration = 0; iteration < iterations; ++iteration)
        world->step(1.0f / 60.0f);
    const double elapsed =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    std::vector<BodyId> ids;
    world->get_body_ids(ids);
    double checksum = 0.0;
    BodyState state;
    for (const BodyId id : ids)
        if (world->get_body_state(id, state))
            checksum += state.position.y;
    const double simulatedBodies = static_cast<double>(bodyCount) * iterations;
    std::cout << "physics benchmark\n"
              << "  backend: " << world->backend_name() << "\n"
              << "  bodies: " << bodyCount << "\n"
              << "  steps/s: " << static_cast<double>(iterations) / elapsed << "\n"
              << "  body-steps/s: " << simulatedBodies / elapsed << "\n"
              << "  checksum: " << checksum << "\n";
    return std::isfinite(checksum) ? 0 : 3;
}
