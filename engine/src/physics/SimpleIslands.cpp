#include "SimpleDynamics.h"
#include "shinkou/jobs/JobSystem.h"
#include "shinkou/physics/SimplePhysicsWorld.h"
#include <algorithm>
#include <atomic>
#include <cmath>
#include <numeric>

namespace shinkou::physics {

// A stack can stop in one pass only when each support can supply the
// required impulse AND moment using nonnegative pressures inside its patch.
// The friction cone and center of pressure decide feasibility. Arbitrary
// impacts, tipping and sliding remain with the coupled iterative solver.
bool SimplePhysicsWorld::solve_stack(Island range) {
    using namespace math;
    auto first = order_.begin() + range.first, last = order_.begin() + range.end;
    const auto carries = [&](const Constraint &c) {
        return Dot(c.normal, up_) != 0 && (c.centered || c.count >= 3);
    };
    // Discover supported levels in ascending height order. Ignore edge-only
    // contacts between adjacent columns if a load-bearing face exists.
    bool sideContacts = false;
    for (auto it = first; it != last; ++it) {
        const auto &c = constraints_[*it];
        if (c.bounce)
            return false;
        if (!carries(c)) {
            sideContacts = true;
            // Adjacent resting towers can touch without exchanging load.
            // A closing side contact still needs a full impact solve, even
            // with zero restitution or a speed below the bounce threshold.
            const auto &a = solverBodies_[c.a], &b = solverBodies_[c.b];
            if (Dot(c.normal, up_) == 0 && (Dot(b.velocity - a.velocity, c.normal) < 0 ||
                                            Dot(b.position - a.position, c.normal) < c.target))
                return false;
            continue;
        }
        const bool positive = Dot(c.normal, up_) > 0;
        auto &base = solverBodies_[positive ? c.a : c.b],
             &top = solverBodies_[positive ? c.b : c.a];
        if (!(base.supports || !base.weight) || !top.weight || LengthSquared(top.omega) > 0 ||
            LengthSquared((positive ? c.normal : -c.normal) - up_) > 1.e-12f)
            return false;
        ++top.supports;
        top.load = -top.velocity * (1.f / top.weight);
    }
    if (sideContacts)
        for (auto it = first; it != last; ++it) {
            const auto &c = constraints_[*it];
            for (auto k : {c.a, c.b})
                if (solverBodies_[k].weight && !solverBodies_[k].supports)
                    return false;
        }
    auto reaction = [&](const SolverBody &top, const Constraint &c) {
        const auto share = top.load * (1.f / top.supports);
        const float pressure = Dot(share, up_);
        const auto tangent = share - up_ * pressure;
        const float limit = pressure * c.staticFriction;
        const float slip = LengthSquared(tangent);
        if (slip <= limit * limit)
            return share;
        return up_ * pressure +
               tangent * std::min(1.f, pressure * c.dynamicFriction / std::sqrt(slip));
    };
    // Store temporary pressure fractions in normalMass. On fallback the
    // velocity solver recomputes it, leaving all cached impulses untouched.
    for (auto it = last; it != first;) {
        auto &c = constraints_[*--it];
        if (!carries(c))
            continue;
        const bool positive = Dot(c.normal, up_) > 0;
        auto &base = solverBodies_[positive ? c.a : c.b],
             &top = solverBodies_[positive ? c.b : c.a];
        const auto impulse = reaction(top, c);
        const float pressure = Dot(impulse, up_);
        if (!(pressure > 0) || !detail::finite_vec3(impulse))
            return false;
        // A sliding top can still stay flat. If the supporting foundation
        // itself slides, solve the coupled relative velocities iteratively.
        if (LengthSquared(impulse - top.load * (1.f / top.supports)) > 0 &&
            (top.supports != 1 || LengthSquared(top.load + top.velocity * (1.f / top.weight)) > 0))
            return false;
        const auto arm = [&](unsigned i) {
            return positive ? points(c)[i].armB : points(c)[i].armA;
        };
        Vec3 center{};
        const float equal = 1.f / c.count;
        if (c.rect)
            center = positive ? c.rect.armB : c.rect.armA;
        else
            for (unsigned i = 0; i < c.count; ++i) {
                points(c)[i].normalMass = equal;
                center += arm(i) * equal;
            }
        // A single patch carries the entire wrench. For multiple supports
        // try an equal split and validate the combined moment below.
        if (top.supports == 1) {
            const auto r = (Cross(up_, top.moment) + impulse * Dot(center, up_)) * (1.f / pressure);
            if (c.rect) {
                // The four bilinear weights are nonnegative exactly inside
                // the support. Their first moment is the requested pressure.
                auto &rect = c.rect;
                const auto offset = r - center;
                if (std::abs(offset[rect.u]) > rect.halfU || std::abs(offset[rect.v]) > rect.halfV)
                    return false;
                rect.pressure = {.5f + .5f * offset[rect.u] / rect.halfU,
                                 .5f + .5f * offset[rect.v] / rect.halfV};
                center[rect.u] = r[rect.u];
                center[rect.v] = r[rect.v];
            } else if (LengthSquared(r - center) > 1.e-12f) {
                bool found = false;
                // Convex hull of at most four points. Test triangles directly
                // to avoid depending on the winding after manifold clipping.
                for (unsigned i = 0; i < c.count && !found; ++i)
                    for (unsigned j = i + 1; j < c.count && !found; ++j)
                        for (unsigned k = j + 1; k < c.count && !found; ++k) {
                            const auto u = arm(j) - arm(i), v = arm(k) - arm(i), d = r - arm(i);
                            const float area = Dot(up_, Cross(u, v));
                            if (area == 0)
                                continue;
                            const float y = Dot(up_, Cross(d, v)) / area,
                                        z = Dot(up_, Cross(u, d)) / area;
                            if (!(y >= 0 && z >= 0 && y + z <= 1))
                                continue;
                            for (unsigned q = 0; q < c.count; ++q)
                                points(c)[q].normalMass = 0;
                            points(c)[i].normalMass = 1 - (y + z);
                            points(c)[j].normalMass = y;
                            points(c)[k].normalMass = z;
                            center = arm(i) + u * y + v * z;
                            found = true;
                        }
                if (!found)
                    return false;
            }
        }
        top.moment -= Cross(center, impulse);
        if (base.weight) {
            base.load += impulse;
            const auto relative =
                c.rect ? (positive ? c.rect.armA - c.rect.armB : c.rect.armB - c.rect.armA)
                       : (positive ? points(c)[0].armA : points(c)[0].armB) - arm(0);
            base.moment += Cross(relative + center, impulse);
        }
    }
    for (auto it = first; it != last; ++it) {
        const auto &c = constraints_[*it];
        if (!carries(c))
            continue;
        const auto &top = solverBodies_[Dot(c.normal, up_) > 0 ? c.b : c.a];
        if (!(LengthSquared(top.moment) <= 4.e-12f * LengthSquared(top.load)))
            return false;
    }
    for (auto it = first; it != last; ++it) {
        auto &c = constraints_[*it];
        if (!carries(c)) {
            c.lambda = 0;
            if (c.rect)
                continue;
            for (unsigned i = 0; i < c.count; ++i) {
                points(c)[i].lambda = 0;
                points(c)[i].tangent = {};
            }
            continue;
        }
        const bool positive = Dot(c.normal, up_) > 0;
        auto &a = solverBodies_[c.a], &b = solverBodies_[c.b];
        auto &top = positive ? b : a;
        const auto supply = reaction(top, c);
        const auto impulse = positive ? supply : -supply;
        c.lambda = Dot(c.normal, impulse);
        c.tangent = impulse - c.normal * c.lambda;
        for (unsigned i = 0; !c.rect && i < c.count; ++i) {
            auto &p = points(c)[i];
            p.lambda = c.lambda * p.normalMass;
            p.tangent = c.tangent * p.normalMass;
        }
        top.velocity = top.supports == 1 ? (supply - top.load) * top.weight : math::Vec3{};
        if (config_.positionIterations > 1) {
            const float error = c.target - Dot(b.position - a.position, c.normal);
            if (error > 0)
                top.position += up_ * error;
        }
    }
    return true;
}

void SimplePhysicsWorld::solve_island(Island range, unsigned lane) {
    auto first = order_.begin() + range.first;
    auto firstJoint = range.end;
    while (firstJoint > range.first && constraints_[order_[firstJoint - 1]].joint != none)
        --firstJoint;
    auto last = order_.begin() + firstJoint;
    if (math::LengthSquared(up_) > 0) {
        std::sort(first, last, [this](std::size_t i, std::size_t j) {
            const float a = constraints_[i].height, b = constraints_[j].height;
            return a == b ? i < j : a < b;
        });
        if (firstJoint == range.end && config_.velocityIterations > 1 && solve_stack(range))
            return;
    }
    solve_velocities(range, firstJoint, lane);
    // Discovery projects new contacts. Project resting contacts and residuals
    // along the original separating axes without repeatedly doing narrow phase.
    // On the last pass propagate support from fixed surfaces up a stack. A
    // free-falling pair still splits corrections by inverse mass.
    for (unsigned pass = firstJoint == range.end ? 1u : 0u; pass < config_.positionIterations;
         ++pass) {
        const bool shock = pass + 1 == config_.positionIterations;
        bool changed = false;
        for (auto it = first; it != last; ++it) {
            const auto &c = constraints_[*it];
            auto &a = solverBodies_[c.a], &b = solverBodies_[c.b];
            float wa = a.weight, wb = b.weight;
            if (shock) {
                const float alignment = math::Dot(c.normal, up_);
                if (alignment > .95f && a.supported && wb) {
                    wa = 0;
                    b.supported = true;
                } else if (alignment < -.95f && b.supported && wa) {
                    wb = 0;
                    a.supported = true;
                }
            }
            const float error = c.target - math::Dot(b.position - a.position, c.normal);
            if (error <= 0)
                continue;
            const auto correction = c.normal * (error / (wa + wb));
            if (wa)
                a.position -= correction * wa;
            if (wb)
                b.position += correction * wb;
            changed = true;
        }
        for (auto i = firstJoint; i < range.end; ++i)
            solve_joint(constraints_[order_[i]], true);
        if (!changed && firstJoint == range.end)
            break;
    }
}

void SimplePhysicsWorld::solve_islands(float dt) {
    if (constraints_.empty()) {
        previous_.clear();
        return;
    }
    const auto n = bodies_.size();
    solverBodies_.resize(n + 1);
    parents_.resize(n + 1);
    std::iota(parents_.begin(), parents_.end(), std::size_t{0});
    for (std::size_t i = 0; i < n; ++i) {
        const auto &body = bodies_[i];
        const auto &d = body.desc;
        const float w = body.alive && d.enabled && d.dynamic && !d.kinematic ? 1.f / d.mass : 0.f;
        auto &s = solverBodies_[i];
        s = {body.center(), d.velocity, w, w == 0};
        s.rotation = d.rotation;
        s.omega = d.angularVelocity;
        if (w)
            s.inverse = simple::rotate_tensor(body.inverseInertia, d.rotation);
    }
    solverBodies_[n] = {{}, {}, 0, true};
    auto root = [this](std::size_t i) {
        while (parents_[i] != i) {
            parents_[i] = parents_[parents_[i]];
            i = parents_[i];
        }
        return i;
    };
    for (auto &c : constraints_) {
        if (solverBodies_[c.a].weight && solverBodies_[c.b].weight) {
            auto a = root(c.a), b = root(c.b);
            parents_[std::max(a, b)] = std::min(a, b);
        }
    }
    auto group = [&](const Constraint &c) { return root(solverBodies_[c.a].weight ? c.a : c.b); };
    counts_.assign(n, 0);
    for (const auto &c : constraints_)
        ++counts_[group(c)];
    islands_.clear();
    std::size_t offset = 0;
    for (auto &count : counts_) {
        if (!count)
            continue;
        const auto end = offset + count;
        islands_.push_back({offset, end});
        count = offset;
        offset = end;
    }
    order_.resize(offset);
    for (std::size_t i = 0; i < offset; ++i)
        order_[counts_[group(constraints_[i])]++] = i;
    statistics_.lastIslandCount = islands_.size();
    // Do not allocate a pool for small scenes, solitary piles or animation rigs.
    std::size_t lanes = 1;
    if (offset >= 128 && islands_.size() > 1 && config_.workerThreads != 1) {
        const auto requested =
            config_.workerThreads
                ? std::size_t(config_.workerThreads)
                : std::min<std::size_t>(8, jobs::JobSystem::hardware_worker_count());
        const auto limit = std::min(requested, jobs::JobSystem::kMaxWorkers);
        lanes = std::min({limit, islands_.size(), offset / 64});
        if (lanes > 1 && !jobs_)
            jobs_ = std::make_shared<jobs::JobSystem>(limit - 1);
    }
    statistics_.lastIslandTasks = lanes;
    if (patches_.size() <= lanes)
        patches_.resize(lanes + 1);
    if (lanes > 1) {
        std::atomic<std::size_t> next{0};
        std::atomic<unsigned> nextLane{1};
        const auto grain = std::max<std::size_t>(1, islands_.size() / (lanes * 8));
        const auto run = [&] {
            const auto lane = nextLane.fetch_add(1, std::memory_order_relaxed);
            for (;;) {
                const auto start = next.fetch_add(grain, std::memory_order_relaxed);
                if (start >= islands_.size())
                    break;
                const auto end = std::min(islands_.size(), start + grain);
                for (auto i = start; i < end; ++i)
                    solve_island(islands_[i], lane);
            }
        };
        jobs::Counter done;
        jobs_->submit_batch(jobs::JobSystem::Function{std::cref(run)}, lanes - 1, &done);
        run();
        jobs_->wait(done);
    } else {
        for (auto range : islands_)
            solve_island(range, 1);
    }
    // Publish only after the barrier. Workers never touch the BVH, event queue
    // or awake counters. Refit ancestors once even if many bodies have moved.
    bool moved = false;
    for (std::size_t i = 0; i < n; ++i) {
        auto &body = bodies_[i];
        body.invalidateImpulse = false;
        const auto &s = solverBodies_[i];
        if (!s.weight)
            continue;
        auto &d = body.desc;
        const bool rotated = math::LengthSquared(s.rotation - d.rotation) > 0;
        if (rotated || math::LengthSquared(s.position - body.center()) > 0) {
            d.rotation = s.rotation;
            d.position = body.offsetCenter ? s.position - math::Rotate(d.rotation, body.localCenter)
                                           : s.position;
            if (body.simulateShapes || body.queryShapes) {
                update_bounds(body);
                moved = true;
            }
            set_awake(body, true);
        }
        if (rotated || math::LengthSquared(s.omega - d.angularVelocity) > 0) {
            set_spin(body, limit_speed(s.omega, d.maxAngularVelocity));
            set_awake(body, true);
        }
        if (math::LengthSquared(s.velocity - d.velocity) > 0) {
            d.velocity = limit_speed(s.velocity, d.maxLinearVelocity);
            set_awake(body, true);
        }
    }
    if (moved)
        prepare_tree();
    // Joint rows are transient. Only shape pairs participate in warm starting.
    while (!constraints_.empty() && constraints_.back().joint != none)
        constraints_.pop_back();
    previousDt_ = dt;
    for (const auto &c : constraints_) {
        statistics_.lastCompactManifolds += bool(c.rect);
        if (config_.collectContactPoints && c.event != none)
            contactEvents_[c.event].impulse = c.normal * c.lambda + c.tangent;
    }
    previous_.swap(constraints_);
    oldPatches_.swap(patches_);
    for (auto &buffer : patches_)
        buffer.clear();
    constraints_.clear();
}

} // namespace shinkou::physics
