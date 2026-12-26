#include "shinkou/physics/SpringRig.h"
#include "PhysicsCommon.h"

#include <algorithm>
#include <cmath>
#include <limits>

namespace shinkou::physics {
using namespace math;
namespace {

bool finite(Vec3 v) {
    return IsFinite(v.x) && IsFinite(v.y) && IsFinite(v.z);
}

bool finite(Quat q) {
    return IsFinite(q.x) && IsFinite(q.y) && IsFinite(q.z) && IsFinite(q.w);
}

Vec3 capped(Vec3 v, float limit) {
    const float d = LengthSquared(v);
    return d > limit*limit ? v * (limit/std::sqrt(d)) : v;
}

// First order correction in world space. All angular impulses are bounded.
void rotate_by(Quat &q, Vec3 delta) {
    delta = capped(delta, .36f);
    q = Quat{delta.x*.5f, delta.y*.5f, delta.z*.5f, 1} * q;
    // Unit input and a capped kick give a squared norm in [1, 1.0324].
    // Keep robust normalization for unexpected input outside that range.
    const float norm = LengthSquared(q);
    q = norm >= .5f && norm <= 2.f ? q * (1.f / std::sqrt(norm)) : Normalize(q);
}

// Closest points on two finite capsule axes. Spheres have zero-length axes.
Vec3 separation(Vec3 p, Vec3 u, Vec3 q, Vec3 v) {
    const Vec3 r = p-q;
    const float a = Dot(u,u), b = Dot(u,v), c = Dot(v,v), d = Dot(u,r), e = Dot(v,r);
    // The determinant has units of length^4. Form it as |u x v|^2 so
    // neither a fixed length cutoff nor cancellation erases short/skew axes.
    const auto normal = Cross(u,v);
    const float det = Dot(normal,normal);
    float s = det > Epsilon*Epsilon*a*c ? std::clamp(Dot(Cross(v,r),normal)/det,-1.f,1.f) : 0.f;
    const float t = c > 0.f ? std::clamp((b*s+e)/c,-1.f,1.f) : 0.f;
    if (a > 0.f) s = std::clamp((b*t-d)/a,-1.f,1.f);
    return r + u*s - v*t;
}

// At an axis intersection the closest points coincide. A fixed X kick can
// slide a capsule along its axis indefinitely. Separate across both axes,
// preserving the side the bodies approached from when it is known.
Vec3 crossing_normal(Vec3 u, Vec3 v, Vec3 previous) {
    auto n = Cross(u,v);
    if (LengthSquared(n) <= Epsilon*Epsilon*LengthSquared(u)*LengthSquared(v)) {
        const auto axis = LengthSquared(u) > LengthSquared(v) ? u : v;
        const float a = LengthSquared(axis);
        n = a > 0.f ? previous-axis*(Dot(previous,axis)/a) : previous;
        if (LengthSquared(n) <= Epsilon*Epsilon*LengthSquared(previous))
            n = Cross(axis, std::abs(axis.x) > std::abs(axis.y) ? Vec3{0,1,0} : Vec3{1,0,0});
    }
    const float d2 = LengthSquared(n);
    if (d2 == 0.f) return {1,0,0};
    return n*((Dot(n,previous) < 0.f ? -1.f : 1.f)/std::sqrt(d2));
}
} // namespace

SpringRig::Limits::Limits(Vec3 lo, Vec3 hi, Vec3 spring, float inverseMass)
    : low(lo), high(hi), mode(Mode::Locked) {
    for (int k=0; k<3; ++k) {
        divisor[k] = 1.f + std::max(spring[k],0.f)*inverseMass*stepSeconds*stepSeconds;
        if (lo[k] != hi[k] && mode != Mode::Spring)
            mode = Mode::Range;
        if (divisor[k] != 1.f && lo[k] != hi[k])
            mode = Mode::Spring;
    }
}

Vec3 SpringRig::Limits::error(Vec3 v) const {
    if (mode == Mode::Locked) return v-low;
    Vec3 result{};
    for (int k=0; k<3; ++k) {
        const bool bounded = low[k] <= high[k];
        const float goal = bounded ? std::clamp(v[k],low[k],high[k]) : v[k];
        if (mode == Mode::Range) {
            result[k] = v[k] - goal;
        } else {
            const float relaxed = goal/divisor[k];
            result[k] = v[k] - (bounded ? std::clamp(relaxed,low[k],high[k]) : relaxed);
        }
    }
    return result;
}

SpringRig::SpringRig(Vec3 gravity) {
    world_.set_gravity(gravity);
}

bool SpringRig::add_body(BodyDesc body) {
    if (body.shapes.size()!=1 || !body.enabled ||
        particles_.size() >= std::numeric_limits<BodyId>::max()) return false;
    auto &s = body.shapes.front();
    if (s.localPosition.x != 0 || s.localPosition.y != 0 || s.localPosition.z != 0)
        return false; // The joint and inertia model assumes a centered primitive.
    Particle p;
    auto drag = [](float d) { return std::exp(-(IsFinite(d) && d >= 0.f ? d : .05f)*stepSeconds); };
    p.linearDrag = drag(body.linearDamping);
    p.angularDrag = drag(body.angularDamping);
    const auto filter = detail::combined_filter(body.filter, s.filter);
    const bool collidable = s.simulationEnabled && filter.layer && filter.mask;
    p.material = s.material.valid() ? s.material : PhysicsMaterialDesc{};
    p.axis = {0,1,0};
    if (s.type == ShapeType::Box) {
        // Inscribed rounded rod for narrow fabric panels, oriented on the long axis.
        auto h = s.halfExtents;
        int k = h.x > h.y ? 0 : 1;
        if (h.z > h[k]) k = 2;
        p.axis = {};
        p.axis[k] = 1;
        p.radius = std::min({h.x,h.y,h.z});
        p.length = h[k]-p.radius;
    } else if (s.type == ShapeType::Capsule || s.type == ShapeType::Sphere) {
        p.radius = s.radius;
        p.length = s.type == ShapeType::Capsule ? s.halfHeight : 0.f;
    } else return false;
    p.axis = Rotate(Normalize(s.localRotation),p.axis);
    p.bound = p.radius + p.length;
    if (!IsFinite(p.bound)) return false;
    if (body.dynamic && !body.kinematic) {
        if (!IsFinite(body.mass) || body.mass < 0.f) return false;
        // Match the world's zero-mass fallback, then apply the rig's mass
        // floor to both integration and projection so drive gains agree.
        body.mass = body.mass <= Epsilon ? 1.f : std::max(.001f,body.mass);
        p.weight = 1.f/body.mass;
    }
    p.inertia = p.weight / std::max(.01f,.4f*p.radius*p.radius + p.length*p.length/3.f);
    // Only use world_ for integration. Contacts are solved with the joints
    // here and the private world is never queried by gameplay.
    s.simulationEnabled = false;
    s.queryEnabled = false;
    p.id = world_.create_body(body);
    if (!p.id) return false;
    if (collidable)
        sweep_.push_back({static_cast<std::uint32_t>(particles_.size()), 0, filter, p.bound, body.position});
    particles_.push_back(p);
    states_.emplace_back();
    world_.get_body_state(p.id,states_.back());
    return true;
}

bool SpringRig::add_joint(const SpringJoint &j) {
    if (j.a>=states_.size() || j.b>=states_.size() || j.a==j.b) return false;
    if (!finite(j.position) || !finite(j.rotation) || !finite(j.linearMin) || !finite(j.linearMax) ||
        !finite(j.angularMin) || !finite(j.angularMax) || !finite(j.linearSpring) ||
        !finite(j.angularSpring)) return false;
    const auto &a = states_[j.a], &b = states_[j.b];
    if (!particles_[j.a].weight && !particles_[j.b].weight) return false;
    const auto qa = Conjugate(a.rotation), qb = Conjugate(b.rotation);
    const auto &pa = particles_[j.a], &pb = particles_[j.b];
    const auto rotation = Normalize(j.rotation);
    schedule_.clear();
    constraints_.push_back({j.a, j.b,
                            {j.linearMin,j.linearMax,j.linearSpring,(pa.weight+pb.weight)/5},
                            {j.angularMin,j.angularMax,j.angularSpring,(pa.inertia+pb.inertia)/5},
                            Rotate(qa,j.position-a.position),Rotate(qb,j.position-b.position),
                            qa*rotation,qb*rotation});
    return true;
}

void SpringRig::teleport(std::size_t i, Vec3 position, Quat rotation) {
    auto &s = states_.at(i);
    if (!world_.set_body_transform(s.body,position,rotation)) return;
    if (particles_[i].weight) {
        world_.set_linear_velocity(s.body,{});
        world_.set_angular_velocity(s.body,{});
    }
    world_.get_body_state(s.body,s);
}

void SpringRig::drive(std::size_t i, Vec3 position, Quat rotation,
                      float linearFrequency, float angularFrequency) {
    const auto &s = states_.at(i);
    const auto weight = particles_[i].weight;
    if (!weight || !finite(position) || !finite(rotation) ||
        !IsFinite(linearFrequency) || !IsFinite(angularFrequency)) return;
    // Stable implicit spring against the animated frame. A moving target
    // pulls progressively on the chain without teleporting its free end.
    auto acceleration = [&](Vec3 delta, Vec3 velocity, float hz) {
        const float omega = 2*Pi*std::clamp(hz,0.f,10.f);
        const float drag = 1.1f*omega;
        const float k = omega*omega;
        const float implicit = drag+stepSeconds*k;
        return (delta*k-velocity*implicit)/(1+stepSeconds*implicit);
    };
    auto error = Normalize(rotation*Conjugate(s.rotation));
    if (error.w<0) error = -error;
    const Vec3 turn{2*error.x,2*error.y,2*error.z};
    // Even a very small inverse mass is nonzero here. Vec3::operator/
    // treats small divisors as zero, which would disable heavy-body drives.
    auto force = [weight](Vec3 a) { return Vec3{a.x/weight, a.y/weight, a.z/weight}; };
    world_.add_force(s.body,force(acceleration(position-s.position,s.linearVelocity,linearFrequency)));
    world_.add_torque(s.body,force(acceleration(turn,s.angularVelocity,angularFrequency)));
}

void SpringRig::project(const Constraint &c) {
    auto &a = states_[c.a], &b = states_[c.b];
    const auto &pa = particles_[c.a], &pb = particles_[c.b];
    const float w = pa.weight+pb.weight;
    const auto qa = a.rotation*c.frameA;
    const auto ra = Rotate(a.rotation,c.armA), rb = Rotate(b.rotation,c.armB);
    auto delta = Rotate(Conjugate(qa), b.position + rb - a.position - ra);
    delta = Rotate(qa,c.linear.error(delta));
    const float magnitude = LengthSquared(delta);
    if (magnitude > 1.e-12f) {
        // Include the torque of the joint impulse about each centre of mass.
        const auto ta = Cross(ra,delta), tb = Cross(rb,delta);
        const float scale = 1.f / (w+(pa.inertia*LengthSquared(ta)+pb.inertia*LengthSquared(tb))/magnitude);
        a.position += delta*(scale*pa.weight);
        b.position -= delta*(scale*pb.weight);
        if (pa.weight) rotate_by(a.rotation,ta*(scale*pa.inertia));
        if (pb.weight) rotate_by(b.rotation,tb*(-scale*pb.inertia));
    }
    // Project the relative rotation vector in the authored joint frame.
    const auto frame = a.rotation*c.frameA;
    auto q = Conjugate(frame)*(b.rotation*c.frameB);
    if (q.w < 0) q = -q;
    const Vec3 xyz{q.x,q.y,q.z};
    const float length2 = LengthSquared(xyz);
    float factor = 2.f;
    if (length2 >= .0001f) {
        // xyz is the vector part of a unit relative rotation.
        const float angle = length2 <= 2.f ? std::sqrt(length2) : Length(xyz);
        factor = 2.f*std::atan2(angle,q.w)/angle;
    }
    const auto rel = xyz*factor;
    const float inv = pa.inertia+pb.inertia;
    auto turn = Rotate(frame,c.angular.error(rel));
    if (LengthSquared(turn) > 1.e-12f && inv > 0) {
        if (pa.weight) rotate_by(a.rotation,turn*(.82f*pa.inertia/inv));
        if (pb.weight) rotate_by(b.rotation,turn*(-.82f*pb.inertia/inv));
    }
}

void SpringRig::collide() {
    if (sweep_.size() < 2) return;
    // Keep the usual Y sweep on upright rigs. For wide or flat layouts
    // switch to the longer horizontal axis when it spans twice as far.
    Vec3 lo = states_[sweep_.front().index].position, hi = lo;
    for (auto &entry : sweep_) {
        const auto &state = states_[entry.index];
        auto &p = particles_[entry.index];
        p.segment = Rotate(state.rotation,p.axis)*p.length;
        entry.center = state.position;
        for (int k=0; k<3; ++k) {
            lo[k] = std::min(lo[k],entry.center[k]);
            hi[k] = std::max(hi[k],entry.center[k]);
        }
    }
    const auto span = hi-lo;
    int axis = span.x >= span.z ? 0 : 2;
    if (span[axis] <= 2.f*span.y) axis = 1;
    for (auto &entry : sweep_)
        entry.lower = entry.center[axis]-entry.bound;
    auto less = [](const auto &i,const auto &j) {
        return i.lower == j.lower ? i.index < j.index : i.lower < j.lower;
    };
    // Adjacent sweeps are usually almost ordered. Limit insertion work on
    // teleports and axis changes so sorting remains O(n log n) worst case.
    auto budget = sweep_.size();
    for (auto i=sweep_.begin()+1; i!=sweep_.end(); ++i) {
        if (!less(*i,*(i-1))) continue;
        const auto value = *i;
        auto j = i;
        do {
            *j = *(j-1);
            --j;
        } while (j!=sweep_.begin() && less(value,*(j-1)));
        *j = value;
        const auto moved = static_cast<std::size_t>(i-j);
        if (moved >= budget) {
            std::sort(sweep_.begin(),sweep_.end(),less);
            break;
        }
        budget -= moved;
    }
    auto lastMoved = sweep_.begin();
    for (auto first=sweep_.begin(); first!=sweep_.end(); ++first) {
        auto &a = states_[first->index];
        const auto &pa = particles_[first->index];
        float upper = a.position[axis]+pa.bound;
        for (auto next=first+1; next!=sweep_.end(); ++next) {
            // Contact projection can move entries past their neighbours.
            // Only the untouched suffix still permits an early exit.
            if (next->lower > upper) {
                if (next > lastMoved) break;
                continue;
            }
            if (!(first->filter.mask & next->filter.layer) || !(next->filter.mask & first->filter.layer))
                continue;
            const float range = pa.bound+next->bound;
            if (LengthSquared(next->center-a.position) >= range*range) continue;
            const auto &pb = particles_[next->index];
            const float mass = pa.weight+pb.weight;
            if (!mass) continue;
            auto &b = states_[next->index];
            auto delta = separation(b.position,pb.segment,a.position,pa.segment);
            const float d2 = LengthSquared(delta), radius = pa.radius+pb.radius;
            if (d2 >= radius*radius) continue;
            ++contacts_;
            const float d = std::sqrt(d2);
            // Vec3::operator/ uses an absolute epsilon, but tiny capsules can
            // have a meaningful separation below that threshold.
            const auto n = d <= Epsilon*range ? crossing_normal(pb.segment,pa.segment,pb.before-pa.before)
                                              : Vec3{delta.x/d,delta.y/d,delta.z/d};
            const auto relative = (b.position-pb.before)-(a.position-pa.before);
            const float closing = Dot(relative,n);
            const auto friction = std::clamp(std::min(pa.material.dynamicFriction,
                                                       pb.material.dynamicFriction),0.f,1.f);
            const auto bounce = std::clamp(std::min(pa.material.restitution,pb.material.restitution),0.f,1.f);
            const auto correction = n*(radius-d-bounce*std::min(0.f,closing)) -
                                    capped(relative-n*closing,friction*(radius-d));
            a.position -= correction*(pa.weight/mass);
            b.position += correction*(pb.weight/mass);
            // Only later entries are read from the sweep again. The outer
            // body's exact position is always read directly from its state.
            next->center = b.position;
            const float lower = b.position[axis]-pb.bound;
            if (lower != next->lower && next > lastMoved) lastMoved = next;
            next->lower = lower;
            upper = a.position[axis]+pa.bound;
        }
    }
}

void SpringRig::step() {
    if (schedule_.empty() && constraints_.size() >= 4)
        prepare_batches();
    contacts_ = 0;
    for (std::size_t i=0; i<particles_.size(); ++i) {
        particles_[i].before = states_[i].position;
        particles_[i].orientation = states_[i].rotation;
    }
    world_.step(stepSeconds);
    world_.get_body_states(states_);
    for (int pass=0; pass<5; ++pass) {
        if (pass==1 || pass==4) collide();
        project_joints();
    }
    for (std::size_t i=0; i<particles_.size(); ++i) {
        auto &s = states_[i];
        const auto &p = particles_[i];
        if (!p.weight) continue;
        auto q = s.rotation*Conjugate(p.orientation);
        if (q.w<0) q = -q;
        // Transfer projected impulses into the next world step. Retain the
        // integrator's damping on free motion, suppress high frequency chatter.
        s.linearVelocity = capped((s.position-p.before)*(p.linearDrag/stepSeconds),90.f);
        s.angularVelocity = capped(Vec3{q.x,q.y,q.z}*(2.f*p.angularDrag/stepSeconds),18.f);
        world_.set_body_transform(s.body,s.position,s.rotation);
        world_.set_linear_velocity(s.body,s.linearVelocity);
        world_.set_angular_velocity(s.body,s.angularVelocity);
    }
}

} // namespace shinkou::physics
