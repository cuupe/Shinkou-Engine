#pragma once
#include "shinkou/mmd/Pmx.h"
#include "shinkou/mmd/Motion.h"
#include "shinkou/physics/ClothSurface.h"
#include "shinkou/physics/SpringRig.h"
#include "shinkou/render/PbrRenderPipeline.h"
#include <algorithm>
#include <array>
#include <map>

namespace shinkou::mmd::motion_detail {

// Keep PMX indices and anchor semantics outside the general cloth solver.
class SkinnedCloth {
    using Vec = math::Vec3;
    using Surface = physics::ClothSurface;
    struct Anchor { unsigned node, body; Vec offset; };
    struct Source { unsigned vertex,node; };
    Surface cloth_;
    bool selfEdges_{};
    std::vector<Source> mapping_;
    std::vector<unsigned> triangles_;
    std::vector<Anchor> anchors_;
    std::vector<Vec> targets_, normalSum_;
    std::vector<Surface::Capsule> shapes_;
    float scale_{1};
  public:
    bool active() const { return cloth_.edges()!=0; }
    void reset() { cloth_.reset(); }
    void set_contact_refinement_enabled(bool enabled, unsigned passes, float tolerance) noexcept {
        cloth_.set_contact_refinement_enabled(enabled, passes, tolerance);
    }
    bool set_continuous_collision_enabled(bool enabled) noexcept {
        if (cloth_.continuous_collision_enabled() == enabled)
            return false;
        cloth_.set_continuous_collision_enabled(enabled);
        cloth_.reset();
        return true;
    }
    bool set_self_collision_enabled(bool enabled, bool includeEdges) noexcept {
        if (enabled == cloth_.self_collision_enabled() && selfEdges_ == includeEdges)
            return false;
        selfEdges_ = includeEdges;
        cloth_.set_self_collision_enabled(enabled);
        cloth_.set_self_edge_collision_enabled(includeEdges);
        cloth_.reset();
        return true;
    }
    void bind(const PmxModel &model,const std::vector<float> &weights,float radius) {
        scale_ = radius>math::Epsilon ? radius : 1;
        std::vector<float> free = weights, margin(free.size(),scale_*.052f);
        std::vector<bool> native(free.size()), pinned(free.size());
        // Inner lining, outer pleats and attached ornaments must never
        // collapse onto an identical contact radius. Keep the layer gap
        // small relative to the leg, and only apply it to skinned panels.
        std::vector<unsigned> layers(free.size());
        for (const auto &part : model.materials) {
            if (std::size_t(part.firstIndex)+part.indexCount>model.indices.size()) continue;
            const auto has=[&](const char *s) { return part.name.find(s)!=std::string::npos; };
            const unsigned layer = has(u8"内层") || has(u8"裏地") || has("Lining") ? 1 :
                                   has(u8"外层") || has(u8"表地") || has("Outer") ? 2 :
                                   has(u8"饰品") || has(u8"发光") ? 3 : 0;
            if (!layer) continue;
            for (unsigned j=0; j<part.indexCount; ++j) {
                const auto v=model.indices[part.firstIndex+j];
                if (v>=free.size() || free[v]<=0) continue;
                layers[v]=layer;
                margin[v]=scale_*(layer==1 ? .018f : layer==2 ? .115f : .171f);
            }
        }
        for (const auto &s : model.softBodies) {
            if (s.shape!=0 || std::size_t(s.material)>=model.materials.size()) continue;
            const auto &part = model.materials[s.material];
            if (std::size_t(part.firstIndex)+part.indexCount>model.indices.size()) continue;
            for (unsigned j=0; j<part.indexCount; ++j) {
                auto v = model.indices[part.firstIndex+j];
                if (v>=free.size()) continue;
                native[v]=true;
                free[v]=s.mass>0 ? 1.f : 0.f;
                margin[v]=std::min(s.margin,.2f*scale_);
            }
            for (auto v : s.pins) if (v<free.size()) pinned[v]=true;
            for (auto &a : s.anchors) if (a.vertex<free.size()) pinned[a.vertex]=true;
        }
        if (std::none_of(free.begin(),free.end(),[](float w){return w>0;})) return;
        std::vector<Surface::Node> nodes;
        std::vector<unsigned> lookup(free.size(),UINT32_MAX);
        std::map<std::array<float,4>,unsigned> seams;
        auto add = [&](unsigned v) {
            if (lookup[v]!=UINT32_MAX) return lookup[v];
            const auto p = model.vertices[v].position;
            unsigned node = unsigned(nodes.size());
            // Merge duplicate front/back and UV seam vertices on inferred
            // panels only. Native pins stay independent and deterministic.
            if (!native[v] && free[v]>0)
                node=seams.emplace(std::array<float,4>{p.x,p.y,p.z,float(layers[v])},node).first->second;
            if (node==nodes.size()) nodes.push_back({p,pinned[v]?0.f:free[v],margin[v]});
            mapping_.push_back({v,node});
            return lookup[v]=node;
        };
        for (std::size_t j=0; j+2<model.indices.size(); j+=3) {
            const auto a=model.indices[j], b=model.indices[j+1], c=model.indices[j+2];
            if (a>=free.size() || b>=free.size() || c>=free.size()) continue;
            if (!(free[a]+free[b]+free[c]>0)) continue;
            triangles_.push_back(add(a));
            triangles_.push_back(add(b));
            triangles_.push_back(add(c));
        }
        if (!cloth_.bind(nodes,triangles_)) return;
        for (const auto &s : model.softBodies) if (s.shape==0)
            for (const auto &a : s.anchors) {
                if (std::size_t(a.rigidBody)>=model.rigidBodies.size() || a.vertex>=lookup.size() ||
                    !native[a.vertex] || lookup[a.vertex]==UINT32_MAX) continue;
                const auto &b=model.rigidBodies[a.rigidBody];
                auto r=math::FromAxisAngle({0,1,0},b.rotation.y)*math::FromAxisAngle({1,0,0},b.rotation.x)*
                       math::FromAxisAngle({0,0,1},b.rotation.z);
                anchors_.push_back({lookup[a.vertex],unsigned(a.rigidBody),
                    math::Rotate(math::Conjugate(r),model.vertices[a.vertex].position-b.position)});
            }
        targets_.resize(nodes.size());
        normalSum_.resize(nodes.size());
        shapes_.reserve(8);
    }
    void begin() { shapes_.clear(); }
    void capsule(Vec a,Vec b,float radius) { shapes_.push_back({a,b,radius}); }
    void describe(MotionPhysicsStats &stats) const {
        stats.clothVertices = targets_.size();
        stats.clothEdges = cloth_.edges();
    }
    void solve(double time, std::vector<render::PbrMeshVertex> &output,
               const physics::SpringRig &rig, MotionPhysicsStats &stats) {
        for (const auto &m : mapping_) targets_[m.node]=output[m.vertex].position;
        for (const auto &a : anchors_) {
            const auto &body=rig.state(a.body);
            targets_[a.node]=body.position+math::Rotate(body.rotation,a.offset);
        }
        if (!cloth_.solve(time,targets_,shapes_,.51f*scale_,{0,-32.f*scale_,0})) return;
        const auto &p=cloth_.positions();
        const auto &r=cloth_.report();
        stats.clothContacts=r.contacts;
        stats.clothInsideBefore=r.insideBefore;
        stats.clothInsideAfter=r.insideAfter;
        stats.clothSelfCandidates = r.selfCandidates;
        stats.clothSelfContacts = r.selfContacts;
        stats.clothSelfDepth = r.selfDepth;
        stats.clothSelfEdgeCandidates = r.selfEdgeCandidates;
        stats.clothSelfEdgeContacts = r.selfEdgeContacts;
        stats.clothSelfEdgeDepth = r.selfEdgeDepth;
        stats.clothCcd = {r.ccdCandidates, r.ccdCapsuleContacts, r.ccdFaceContacts,
                          r.ccdEdgeContacts, r.ccdFirstTime};
        const auto &l = r.layers;
        stats.clothLayers = {l.measured, l.stalled, l.passes, l.capsulePairs, l.facePairs,
                             l.edgePairs, l.sweepPairs, l.initialDepth, l.depth, l.tolerance};
        stats.penetrationBefore=r.depthBefore;
        stats.penetrationAfter=r.depthAfter;
        // Area-weighted smooth normals, preserving the authored side on
        // reverse-wound panels. A collapsed face contributes no normal.
        std::fill(normalSum_.begin(),normalSum_.end(),Vec{});
        for (std::size_t j=0; j<triangles_.size(); j+=3) {
            auto a=triangles_[j], b=triangles_[j+1], c=triangles_[j+2];
            auto n=math::Cross(p[b]-p[a],p[c]-p[a]);
            normalSum_[a]+=n; normalSum_[b]+=n; normalSum_[c]+=n;
        }
        for (const auto &m : mapping_) {
            auto &v=output[m.vertex];
            v.position=p[m.node];
            const auto n=normalSum_[m.node];
            const float l2=math::LengthSquared(n);
            if (l2>1.e-14f*scale_*scale_*scale_*scale_) {
                const auto d=n*((math::Dot(v.normal,n)<0 ? -1.f : 1.f)/std::sqrt(l2));
                v.normal=math::Normalize(v.normal*.32f+d*.68f);
            }
        }
    }
};
} // namespace shinkou::mmd::motion_detail
