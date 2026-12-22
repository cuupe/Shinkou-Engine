#include "shinkou/physics/ClothSurface.h"
#include <algorithm>
#include <cmath>
#include <utility>

namespace shinkou::physics {
using math::Vec3;
namespace {
bool finite_point(Vec3 p) {
    return std::isfinite(p.x) && std::isfinite(p.y) && std::isfinite(p.z);
}
Vec3 bounded(Vec3 v, float limit) {
    const float s = math::LengthSquared(v);
    return s > limit*limit ? v*(limit/std::sqrt(s)) : v;
}
}

bool ClothSurface::bind(const std::vector<Node> &nodes, const std::vector<std::uint32_t> &tris) {
    if (nodes.empty() || tris.empty() || tris.size()%3) return false;
    for (auto &n : nodes)
        if (!finite_point(n.rest) || !(n.mobility>=0 && n.mobility<=1) ||
            !(n.thickness>=0 && std::isfinite(n.thickness))) return false;
    std::vector<std::uint64_t> pairs;
    pairs.reserve(tris.size());
    for (std::size_t i=0; i<tris.size(); ++i) {
        auto a = tris[i], b = tris[i%3==2 ? i-2 : i+1];
        if (a>=nodes.size() || b>=nodes.size()) return false;
        if (a==b || nodes[a].mobility+nodes[b].mobility==0) continue;
        if (a>b) std::swap(a,b);
        pairs.push_back((std::uint64_t(a)<<32)|b);
    }
    std::sort(pairs.begin(),pairs.end());
    pairs.erase(std::unique(pairs.begin(),pairs.end()),pairs.end());
    std::vector<Edge> edges;
    edges.reserve(pairs.size());
    for (auto pair : pairs) {
        const auto a=std::uint32_t(pair>>32), b=std::uint32_t(pair);
        const float l = math::Length(nodes[a].rest-nodes[b].rest);
        if (!std::isfinite(l)) return false;
        if (l>0) edges.push_back({a,b,l,nodes[a].mobility/(nodes[a].mobility+nodes[b].mobility)});
    }
    if (edges.empty()) return false;
    nodes_ = nodes;
    edges_ = std::move(edges);
    positions_.resize(nodes.size());
    previous_.resize(nodes.size());
    velocity_.resize(nodes.size());
    goals_.resize(nodes.size());
    retry_.resize(nodes.size());
    report_ = {};
    reset();
    return true;
}

bool ClothSurface::solve(double seconds, const std::vector<Vec3> &targets,
                         const std::vector<Capsule> &shapes, float travel, Vec3 gravity) {
    if (nodes_.empty() || targets.size()!=nodes_.size() || !finite_point(gravity) ||
        !(travel>0 && std::isfinite(travel)) || !std::isfinite(seconds) || seconds<0) return false;
    for (auto p : targets) if (!finite_point(p)) return false;
    for (auto &c : shapes)
        if (!finite_point(c.a) || !finite_point(c.b) || !(c.radius>0 && std::isfinite(c.radius)))
            return false;
    report_ = {};
    // Substep a continuous interval, but never carry velocities over a seek.
    const double dt = seconds-last_;
    const bool restart = last_<0 || dt<0 || dt>.10001;
    const int steps = restart ? 1 : std::clamp(int(std::ceil(dt*60-.001)),1,6);
    const float h = restart ? 0.f : float(dt/steps);
    const float drag = std::exp(-13.f*h);
    const float tolerance = travel*1.e-4f;
    const auto inspect = [&](const std::vector<Vec3> &points, std::size_t &count, float &depth, bool mark) {
        for (const auto &c : shapes) {
            const Vec3 axis = c.b-c.a;
            const float l2 = math::LengthSquared(axis);
            const float inv = l2>c.radius*c.radius*1.e-10f ? 1.f/l2 : 0;
            const auto lo=std::min(c.a.y,c.b.y)-c.radius, hi=std::max(c.a.y,c.b.y)+c.radius;
            for (std::size_t i=0; i<points.size(); ++i) {
                if (points[i].y<lo || points[i].y>hi || !nodes_[i].mobility) continue;
                auto d = points[i]-c.a;
                d -= axis*math::Clamp01(math::Dot(d,axis)*inv);
                const float s = math::LengthSquared(d);
                if (s >= c.radius*c.radius) continue;
                const float gap = c.radius-std::sqrt(s);
                if (gap>tolerance) {
                    ++count;
                    depth=std::max(depth,gap);
                    if (mark) retry_[i]=1;
                }
            }
        }
    };
    const auto project = [&](std::size_t i,const Capsule &c,Vec3 axis,float inv,float ymin,float ymax) {
        const float radius = c.radius+nodes_[i].thickness;
        if (positions_[i].y<ymin-radius || positions_[i].y>ymax+radius) return false;
        auto d = positions_[i]-c.a;
        d -= axis*math::Clamp01(math::Dot(d,axis)*inv);
        const float s = math::LengthSquared(d);
        if (s>=radius*radius) return false;
        Vec3 n;
        if (s>radius*radius*1.e-12f) n=d/std::sqrt(s);
        else {
            // A zero-length capsule is a sphere. On a segment
            // axis choose a perpendicular instead of dividing by zero.
            n = inv==0 ? Vec3{0,0,-1} : math::Normalize(math::Cross(axis,
                axis.y*axis.y<.8f*math::LengthSquared(axis) ? Vec3{0,1,0} : Vec3{1,0,0}));
        }
        positions_[i] += n*radius-d;
        ++report_.contacts;
        return true;
    };
    inspect(targets,report_.insideBefore,report_.depthBefore,false);
    if (restart) {
        positions_ = goals_ = targets;
        std::fill(velocity_.begin(),velocity_.end(),Vec3{});
    }
    for (int step=1; step<=steps; ++step) {
        const float alpha=float(step)/steps;
        previous_ = positions_;
        const float tetherFree=std::exp(-11.f*h), tetherPinned=std::exp(-23.f*h);
        for (std::size_t i=0; i<nodes_.size(); ++i) {
            const float w = nodes_[i].mobility;
            const Vec3 aim = math::Lerp(goals_[i],targets[i],alpha);
            if (w==0 || restart) { positions_[i]=aim; continue; }
            if (h==0) { positions_[i] += targets[i]-goals_[i]; continue; }
            const Vec3 drift = (targets[i]-goals_[i])*(1.f/steps);
            Vec3 p = positions_[i]+velocity_[i]*(drag*h)+drift*(1-.22f*w)+gravity*(h*h*w);
            positions_[i] = aim+bounded((p-aim)*math::Lerp(tetherPinned,tetherFree,w),travel*w);
        }
        for (int iteration=0; iteration<3; ++iteration) {
            if (h>0 || restart) for (const auto &e : edges_) {
                Vec3 delta = positions_[e.b]-positions_[e.a];
                const float s = math::LengthSquared(delta);
                // Allow folds and a small amount of stretch. A slack edge
                // cannot push an already-folded skirt away from the body.
                const float limit = e.rest*1.08f;
                if (s<=limit*limit) continue;
                const Vec3 d = delta*(.78f*(1-limit/std::sqrt(s)));
                positions_[e.a] += d*e.share;
                positions_[e.b] -= d*(1-e.share);
            }
            for (const auto &c : shapes) {
                const Vec3 axis = c.b-c.a;
                const float l2 = math::LengthSquared(axis);
                const float inv = l2>c.radius*c.radius*1.e-10f ? 1.f/l2 : 0;
                const float ymin=std::min(c.a.y,c.b.y), ymax=std::max(c.a.y,c.b.y);
                for (std::size_t i=0; i<positions_.size(); ++i) {
                    if (nodes_[i].mobility==0) continue;
                    project(i,c,axis,inv,ymin,ymax);
                }
            }
        }
        // A projection against a wrist or knee may put the same particle
        // back inside the neighbouring thigh. Iterate only those contacts.
        std::fill(retry_.begin(),retry_.end(),0);
        report_.insideAfter=0;
        report_.depthAfter=0;
        inspect(positions_,report_.insideAfter,report_.depthAfter,true);
        if (report_.insideAfter) {
            for (std::size_t i=0; i<positions_.size(); ++i) if (retry_[i]) {
                for (int pass=0; pass<20; ++pass) {
                    bool moved=false;
                    for (const auto &c : shapes) {
                        const auto axis=c.b-c.a;
                        const float l2=math::LengthSquared(axis);
                        const float inv=l2>c.radius*c.radius*1.e-10f ? 1.f/l2 : 0;
                        moved |= project(i,c,axis,inv,std::min(c.a.y,c.b.y),std::max(c.a.y,c.b.y));
                    }
                    if (!moved) break;
                }
            }
            report_.insideAfter=0;
            report_.depthAfter=0;
            inspect(positions_,report_.insideAfter,report_.depthAfter,false);
        }
        if (h>1.e-5f) for (std::size_t i=0; i<positions_.size(); ++i) {
            const auto drift = (targets[i]-goals_[i])*(1.f/steps);
            velocity_[i] = bounded((positions_[i]-previous_[i]-drift)/h,travel*6.f);
        }
    }
    for (auto p : positions_) if (!finite_point(p)) { reset(); return false; }
    goals_ = targets;
    last_ = seconds;
    return true;
}
} // namespace shinkou::physics
