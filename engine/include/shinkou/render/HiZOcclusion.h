#pragma once
#include "shinkou/render/RenderScene.h"
#include <algorithm>
#include <array>
#include <cmath>

namespace shinkou::render {

// CPU max-depth pyramid for coarse BVH traversal. A base cell represents its
// entire continuous footprint, including edges, rather than a center sample.
// Only explicitly supplied inner opaque proxies may write depth. [0,1], +Z.
class HiZOcclusion {
    static constexpr int width=128, height=64;
    static constexpr float margin=.01f;
    struct Vertex { float x,y,z; };
    struct Projection {
        std::array<Vertex,8> corners;
        float minX=width, minY=height, maxX=0, maxY=0, nearZ=1;
    };
    std::array<float,width*height*2> depth_;
    math::Mat4 matrix_{};
    bool ready_{};

    bool project(const OcclusionBox &box, Projection &out) const noexcept {
        if (!(box.lo.x<=box.hi.x && box.lo.y<=box.hi.y && box.lo.z<=box.hi.z)) return false;
        const auto &m=matrix_.m;
        for (unsigned k=0;k<8;++k) {
            const math::Vec4 v{k&1 ? box.hi.x : box.lo.x, k&2 ? box.hi.y : box.lo.y,
                               k&4 ? box.hi.z : box.lo.z,1};
            const auto c=math::TransformVector4(matrix_,v);
            // Reject ill-conditioned projections, including severe cancellation
            // after origin changes. Never clip an occluder against the near plane.
            const float scale=std::max({1.f,std::abs(v.x),std::abs(v.y),std::abs(v.z)});
            if (!(c.w>1e-6f && c.z>0 && c.z<c.w)) return false;
            for (int row=0;row<4;++row) {
                const float bound=scale*(std::abs(m[row])+std::abs(m[4+row])+std::abs(m[8+row]))+
                                  std::abs(m[12+row]);
                if (!(bound<32*c.w)) return false;
            }
            auto &p=out.corners[k];
            p={(1+c.x/c.w)*(.5f*width),(1-c.y/c.w)*(.5f*height),c.z/c.w};
            if (!(std::abs(p.x)<4*width && std::abs(p.y)<4*height)) return false;
            out.minX=std::min(out.minX,p.x);
            out.maxX=std::max(out.maxX,p.x);
            out.minY=std::min(out.minY,p.y);
            out.maxY=std::max(out.maxY,p.y);
            out.nearZ=std::min(out.nearZ,p.z);
        }
        return out.minX<width && out.minY<height && out.maxX>0 && out.maxY>0;
    }

    void raster(const Projection &p) noexcept {
        constexpr int faces[6][4]={{0,2,6,4},{1,5,7,3},{0,4,5,1},{2,3,7,6},{0,1,3,2},{4,6,7,5}};
        for (auto &face : faces) {
            const auto &a=p.corners[face[0]], &b=p.corners[face[1]], &c=p.corners[face[2]];
            const float area=(b.x-a.x)*(c.y-a.y)-(b.y-a.y)*(c.x-a.x);
            if (std::abs(area)<.01f) continue;
            const float sign=area>0 ? 1.f : -1.f;
            struct Edge { float dx,dy,bias; };
            Edge edges[4];
            float z=0, x0=width, y0=height, x1=0, y1=0;
            for (unsigned i=0;i<4;++i) {
                const auto &v=p.corners[face[i]], &w=p.corners[face[(i+1)%4]];
                const float dx=(v.y-w.y)*sign, dy=(w.x-v.x)*sign;
                // Half-space minimum over a unit cell occurs at a corner.
                edges[i]={dx,dy,dx*v.x+dy*v.y+(.5f+margin)*(std::abs(dx)+std::abs(dy))};
                x0=std::min(x0,v.x); x1=std::max(x1,v.x);
                y0=std::min(y0,v.y); y1=std::max(y1,v.y);
                z=std::max(z,v.z);
            }
            const int right=std::min(width,int(x1)), bottom=std::min(height,int(y1));
            for (int y=std::max(0,int(y0));y<bottom;++y)
                for (int x=std::max(0,int(x0));x<right;++x) {
                    auto &d=depth_[y*width+x];
                    if (z>=d) continue;
                    bool inside=true;
                    for (const auto &e : edges)
                        if ((x+.5f)*e.dx+(y+.5f)*e.dy<=e.bias) { inside=false; break; }
                    if (inside) d=z;
                }
        }
    }

  public:
    bool build(const RenderView &view,const std::vector<OcclusionBox> &solid) noexcept {
        ready_=false;
        if (!view.has_camera() || solid.empty()) return false;
        matrix_=view.viewProjection;
        std::fill_n(depth_.data(),width*height,1.f);
        for (const auto &box : solid) {
            Projection p;
            if (project(box,p)) raster(p);
        }
        int base=0;
        for (int w=width,h=height;h>=2;w/=2,h/=2) {
            const int next=base+w*h;
            for (int y=0;y<h;y+=2)
                for (int x=0;x<w;x+=2) {
                    const float *q=depth_.data()+base+y*w+x;
                    depth_[next+(y/2)*(w/2)+x/2]=
                        std::max(std::max(q[0],q[1]),std::max(q[w],q[w+1]));
                }
            base=next;
        }
        ready_=true;
        return true;
    }

    bool occluded(const OcclusionBox &bounds) const noexcept {
        Projection p;
        if (!ready_ || !project(bounds,p)) return false;
        // Query every overlapped cell. Never cull an object that straddles
        // the viewport, or when its closest depth is numerically ambiguous.
        if (p.minX<margin || p.minY<margin || p.maxX>=width-margin || p.maxY>=height-margin)
            return false;
        int x0=int(p.minX-margin),y0=int(p.minY-margin);
        int x1=int(p.maxX+margin),y1=int(p.maxY+margin);
        int base=0, w=width,h=height;
        while (h>=2 && (x1-x0>3 || y1-y0>3)) {
            base+=w*h; w/=2; h/=2;
            x0/=2; y0/=2; x1/=2; y1/=2;
        }
        for (int y=y0;y<=y1;++y)
            for (int x=x0;x<=x1;++x)
                if (depth_[base+y*w+x]+.0001f>=p.nearZ) return false;
        return true;
    }
};
} // namespace shinkou::render
