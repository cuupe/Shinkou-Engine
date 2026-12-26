#if defined(__SSE2__) || defined(_M_X64) || (defined(_M_IX86_FP) && _M_IX86_FP >= 2)
#include <emmintrin.h>
#define SHINKOU_SPRING_SSE2 1
#else
#define SHINKOU_SPRING_SSE2 0
#endif
#include "shinkou/physics/SpringRig.h"
#include <algorithm>
#include <limits>
#include <numeric>

namespace shinkou::physics {

void SpringRig::prepare_batches() {
#if SHINKOU_SPRING_SSE2
    // A Gauss-Seidel pass must observe the last write to *each* endpoint.
    // Assign a joint to the first level after both predecessors. Only disjoint
    // joints can land at the same level. The schedule survives all pose changes.
    std::vector<std::size_t> next(states_.size()), levels, ends;
    levels.reserve(constraints_.size());
    std::size_t batchCount = 0;
    for (const auto &c : constraints_) {
        const auto level = std::max(next[c.a], next[c.b]);
        next[c.a] = next[c.b] = level + 1;
        levels.push_back(level);
        if (level == ends.size())
            ends.push_back(0);
        if (++ends[level] % 4 == 0)
            ++batchCount;
    }
    std::partial_sum(ends.begin(), ends.end(), ends.begin());
    // The per-body level table is dead. Reuse its storage for the stable sort.
    auto &indices = next;
    indices.resize(levels.size());
    for (auto i = levels.size(); i != 0; --i)
        indices[--ends[levels[i - 1]]] = i - 1;
    ends.push_back(indices.size());

    auto packLimits = [](PackedLimits &out, LimitFlags &flags, const Limits &limits, unsigned lane) {
        const float inf = std::numeric_limits<float>::infinity();
        flags.locked = (lane == 0 || flags.locked) && limits.mode == Limits::Mode::Locked;
        flags.compliant |= limits.mode == Limits::Mode::Spring;
        for (int k = 0; k < 3; ++k) {
            const bool bounded = limits.low[k] <= limits.high[k];
            out.low[k][lane] = bounded ? limits.low[k] : -inf;
            out.high[k][lane] = bounded ? limits.high[k] : inf;
            out.divisor[k][lane] = limits.mode == Limits::Mode::Spring ? limits.divisor[k] : 1.f;
        }
    };
    auto packSide = [this](Batch::Side &side, std::size_t i, math::Vec3 arm, math::Quat frame,
                           unsigned lane) {
        side.index[lane] = i;
        side.weight[lane] = particles_[i].weight;
        side.inertia[lane] = particles_[i].inertia;
        for (int k = 0; k < 3; ++k)
            side.arm[k][lane] = arm[k];
        side.frame[0][lane] = frame.x;
        side.frame[1][lane] = frame.y;
        side.frame[2][lane] = frame.z;
        side.frame[3][lane] = frame.w;
    };
    batches_.clear();
    batches_.reserve(batchCount);
    schedule_.reserve(constraints_.size() - 3 * batchCount);
    for (std::size_t level = 1; level < ends.size(); ++level) {
        auto i = ends[level - 1];
        for (; i + 4 <= ends[level]; i += 4) {
            schedule_.push_back({batches_.size(), true});
            auto &batch = batches_.emplace_back();
            for (unsigned lane = 0; lane < 4; ++lane) {
                const auto &c = constraints_[indices[i + lane]];
                packSide(batch.a, c.a, c.armA, c.frameA, lane);
                packSide(batch.b, c.b, c.armB, c.frameB, lane);
                packLimits(batch.linear, batch.linearFlags, c.linear, lane);
                packLimits(batch.angular, batch.angularFlags, c.angular, lane);
            }
        }
        for (; i < ends[level]; ++i)
            schedule_.push_back({indices[i], false});
    }
#endif
}

void SpringRig::project_joints() {
#if SHINKOU_SPRING_SSE2
    if (!batches_.empty()) {
        for (auto work : schedule_) {
            if (work.packed)
                project_batch(batches_[work.index]);
            else
                project(constraints_[work.index]);
        }
        return;
    }
#endif
    for (const auto &c : constraints_)
        project(c);
}

#if SHINKOU_SPRING_SSE2
namespace {
// Four independent scalar values per register. Mirror Math.h operation
// ordering and use full-precision division, sqrt and atan2 on every lane.
struct Float4 {
    __m128 v;
    Float4(__m128 x) : v(x) {
    }
    Float4(float x) : v(_mm_set1_ps(x)) {
    }
    Float4(const std::array<float, 4> &x) : v(_mm_loadu_ps(x.data())) {
    }
    Float4 operator+(Float4 b) const {
        return _mm_add_ps(v, b.v);
    }
    Float4 operator-(Float4 b) const {
        return _mm_sub_ps(v, b.v);
    }
    Float4 operator*(Float4 b) const {
        return _mm_mul_ps(v, b.v);
    }
    Float4 operator/(Float4 b) const {
        return _mm_div_ps(v, b.v);
    }
    Float4 operator-() const {
        return _mm_xor_ps(v, _mm_set1_ps(-0.f));
    }
};
Float4 choose(__m128 mask, Float4 yes, Float4 no) {
    return _mm_or_ps(_mm_and_ps(mask, yes.v), _mm_andnot_ps(mask, no.v));
}
struct VectorBatch {
    Float4 x, y, z;
    VectorBatch operator+(VectorBatch b) const {
        return {x + b.x, y + b.y, z + b.z};
    }
    VectorBatch operator-(VectorBatch b) const {
        return {x - b.x, y - b.y, z - b.z};
    }
    VectorBatch operator*(Float4 s) const {
        return {x * s, y * s, z * s};
    }
};
struct RotationBatch {
    VectorBatch xyz;
    Float4 w;
};
Float4 squared(VectorBatch a) {
    return a.x * a.x + a.y * a.y + a.z * a.z;
}
VectorBatch cross(VectorBatch a, VectorBatch b) {
    return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x};
}
VectorBatch rotate(RotationBatch q, VectorBatch v) {
    auto t = cross(q.xyz, v) * 2.f;
    return v + t * q.w + cross(q.xyz, t);
}
RotationBatch conjugate(RotationBatch a) {
    return {{-a.xyz.x, -a.xyz.y, -a.xyz.z}, a.w};
}
RotationBatch mul(RotationBatch a, RotationBatch b) {
    auto p = a.xyz, q = b.xyz;
    return {{a.w * q.x + p.x * b.w + p.y * q.z - p.z * q.y,
             a.w * q.y - p.x * q.z + p.y * b.w + p.z * q.x,
             a.w * q.z + p.x * q.y - p.y * q.x + p.z * b.w},
            a.w * b.w - p.x * q.x - p.y * q.y - p.z * q.z};
}
VectorBatch select(__m128 mask, VectorBatch a, VectorBatch b) {
    return {choose(mask, a.x, b.x), choose(mask, a.y, b.y), choose(mask, a.z, b.z)};
}
void correct(RotationBatch &q, VectorBatch delta, __m128 active) {
    if (!_mm_movemask_ps(active))
        return;
    auto d = squared(delta);
    auto cap = _mm_cmpgt_ps(d.v, Float4(.36f * .36f).v);
    if (_mm_movemask_ps(cap)) {
        Float4 scale = Float4(.36f) / _mm_sqrt_ps(choose(cap, d, 1.f).v);
        delta = select(cap, delta * scale, delta);
    }
    auto r = mul({delta * .5f, 1.f}, q);
    auto n = squared(r.xyz) + r.w * r.w;
    const auto ordinary =
        _mm_and_ps(_mm_cmpge_ps(n.v, Float4(.5f).v), _mm_cmple_ps(n.v, Float4(2.f).v));
    auto s = Float4(1.f) / _mm_sqrt_ps(choose(ordinary, n, 1.f).v);
    r = {r.xyz * s, r.w * s};
    if (_mm_movemask_ps(ordinary) != 15) {
        float x[4], y[4], z[4], w[4];
        _mm_storeu_ps(x, r.xyz.x.v);
        _mm_storeu_ps(y, r.xyz.y.v);
        _mm_storeu_ps(z, r.xyz.z.v);
        _mm_storeu_ps(w, r.w.v);
        for (int i = 0; i < 4; ++i)
            if (!(_mm_movemask_ps(ordinary) & (1 << i))) {
                const auto u = math::Normalize(math::Quat{x[i], y[i], z[i], w[i]});
                x[i] = u.x;
                y[i] = u.y;
                z[i] = u.z;
                w[i] = u.w;
            }
        r = {{_mm_loadu_ps(x), _mm_loadu_ps(y), _mm_loadu_ps(z)}, _mm_loadu_ps(w)};
    }
    q = {select(active, r.xyz, q.xyz), choose(active, r.w, q.w)};
}
VectorBatch relative_rotation(RotationBatch q) {
    const auto negative = _mm_cmplt_ps(q.w.v, _mm_setzero_ps());
    auto v = select(negative, conjugate(q).xyz, q.xyz);
    auto length = squared(v);
    float d[4], w[4], factor[4] = {2, 2, 2, 2};
    _mm_storeu_ps(d, length.v);
    _mm_storeu_ps(w, choose(negative, -q.w, q.w).v);
    for (int i = 0; i < 4; ++i) {
        if (!(d[i] >= .0001f))
            continue;
        float a = std::sqrt(d[i]);
        if (d[i] > 2.f) {
            float x[4], y[4], z[4];
            _mm_storeu_ps(x, v.x.v);
            _mm_storeu_ps(y, v.y.v);
            _mm_storeu_ps(z, v.z.v);
            a = math::Length(math::Vec3{x[i], y[i], z[i]});
        }
        factor[i] = 2.f * std::atan2(a, w[i]) / a;
    }
    return v * _mm_loadu_ps(factor);
}
struct Pose {
    VectorBatch p;
    RotationBatch q;
};
Pose gather(BodyState *states, const std::size_t *ids) {
    auto &a = states[ids[0]], &b = states[ids[1]], &c = states[ids[2]], &d = states[ids[3]];
    auto fields = [&](auto get) { return Float4(_mm_set_ps(get(d), get(c), get(b), get(a))); };
    return {{fields([](auto &s) { return s.position.x; }),
             fields([](auto &s) { return s.position.y; }),
             fields([](auto &s) { return s.position.z; })},
            {{fields([](auto &s) { return s.rotation.x; }),
              fields([](auto &s) { return s.rotation.y; }),
              fields([](auto &s) { return s.rotation.z; })},
             fields([](auto &s) { return s.rotation.w; })}};
}
void scatter(BodyState *states, const std::size_t *ids, Pose a) {
    float x[4], y[4], z[4], i[4], j[4], k[4], w[4];
    _mm_storeu_ps(x, a.p.x.v);
    _mm_storeu_ps(y, a.p.y.v);
    _mm_storeu_ps(z, a.p.z.v);
    _mm_storeu_ps(i, a.q.xyz.x.v);
    _mm_storeu_ps(j, a.q.xyz.y.v);
    _mm_storeu_ps(k, a.q.xyz.z.v);
    _mm_storeu_ps(w, a.q.w.v);
    for (int l = 0; l < 4; ++l) {
        auto &s = states[ids[l]];
        s.position = {x[l], y[l], z[l]};
        s.rotation = {i[l], j[l], k[l], w[l]};
    }
}
} // namespace

void SpringRig::project_batch(const Batch &joint) {
    auto vector = [](const Lanes *v) { return VectorBatch{v[0], v[1], v[2]}; };
    auto quat = [&](const Lanes *v) { return RotationBatch{vector(v), v[3]}; };
    auto error = [&](const PackedLimits &limits, LimitFlags flags, VectorBatch v) {
        if (flags.locked)
            return v - vector(limits.low);
        auto axis = [&](Float4 value, int k) {
            Float4 lo = limits.low[k], hi = limits.high[k];
            auto clamp = [&](Float4 x) { return Float4(_mm_min_ps(hi.v, _mm_max_ps(lo.v, x.v))); };
            Float4 goal = clamp(value);
            if (flags.compliant)
                goal = clamp(goal / limits.divisor[k]);
            return value - goal;
        };
        return VectorBatch{axis(v.x, 0), axis(v.y, 1), axis(v.z, 2)};
    };
    auto &pa = joint.a, &pb = joint.b;
    auto a = gather(states_.data(), pa.index), b = gather(states_.data(), pb.index);
    const Float4 wa = pa.weight, wb = pb.weight, ia = pa.inertia, ib = pb.inertia;
    auto frame = mul(a.q, quat(pa.frame));
    auto ra = rotate(a.q, vector(pa.arm)), rb = rotate(b.q, vector(pb.arm));
    auto delta = rotate(conjugate(frame), b.p + rb - a.p - ra);
    delta = rotate(frame, error(joint.linear, joint.linearFlags, delta));
    auto magnitude = squared(delta);
    const auto linear = _mm_cmpgt_ps(magnitude.v, Float4(1.e-12f).v);
    const auto moveA = _mm_cmpneq_ps(wa.v, _mm_setzero_ps()),
               moveB = _mm_cmpneq_ps(wb.v, _mm_setzero_ps());
    if (_mm_movemask_ps(linear)) {
        auto ta = cross(ra, delta), tb = cross(rb, delta);
        auto scale =
            Float4(1.f) /
            (wa + wb + (ia * squared(ta) + ib * squared(tb)) / choose(linear, magnitude, 1.f));
        a.p = select(linear, a.p + delta * (scale * wa), a.p);
        b.p = select(linear, b.p - delta * (scale * wb), b.p);
        correct(a.q, ta * (scale * ia), _mm_and_ps(linear, moveA));
        correct(b.q, tb * (-scale * ib), _mm_and_ps(linear, moveB));
        frame = mul(a.q, quat(pa.frame));
    }
    auto rel = relative_rotation(mul(conjugate(frame), mul(b.q, quat(pb.frame))));
    auto turn = rotate(frame, error(joint.angular, joint.angularFlags, rel));
    auto inv = ia + ib;
    auto angular = _mm_and_ps(_mm_cmpgt_ps(squared(turn).v, Float4(1.e-12f).v),
                              _mm_cmpgt_ps(inv.v, _mm_setzero_ps()));
    if (_mm_movemask_ps(angular)) {
        auto divisor = choose(angular, inv, 1.f);
        correct(a.q, turn * (Float4(.82f) * ia / divisor), _mm_and_ps(angular, moveA));
        correct(b.q, turn * (Float4(-.82f) * ib / divisor), _mm_and_ps(angular, moveB));
    }
    scatter(states_.data(), pa.index, a);
    scatter(states_.data(), pb.index, b);
}
#endif
} // namespace shinkou::physics
