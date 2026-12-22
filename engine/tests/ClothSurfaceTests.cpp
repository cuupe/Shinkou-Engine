#include "shinkou/physics/ClothSurface.h"
#include <chrono>
#include <cmath>
#include <iostream>
#include <limits>
#include <string_view>
using shinkou::physics::ClothSurface;
using shinkou::math::Vec3;
int main(int argc,char **argv) {
    ClothSurface cloth;
    const std::vector<ClothSurface::Node> nodes{
        {{0,2,0},0,0},{{1,1,0},1,.01f},{{0,0,0},1,.01f},{{1,0,0},1,.01f}};
    const std::vector<unsigned> indices{0,1,2,2,1,3};
    auto bad = nodes;
    bad[0].rest.x=std::numeric_limits<float>::quiet_NaN();
    if (cloth.bind({}, {}) || cloth.bind(bad,indices) || cloth.bind(nodes,{0,1,5}) ||
        !cloth.bind(nodes,indices) || cloth.edges()!=5) return 1;
    std::vector<Vec3> p;
    for (auto n : nodes) p.push_back(n.rest);
    std::vector<ClothSurface::Capsule> caps{{{0,-1,0},{0,1,0},.32f},{{1,0,0},{1,0,0},.26f}};
    if (!cloth.solve(0,p,caps,.4f,{}) || cloth.report().insideBefore!=2 ||
        cloth.report().insideAfter || cloth.positions()[0].y!=2 ||
        std::abs(shinkou::math::Length(cloth.positions()[3]-p[3])-.27f)>1.e-5f) return 2;
    const auto rest = cloth.positions();
    if (!cloth.solve(0,p,caps,.4f,{}) || shinkou::math::Length(cloth.positions()[2]-rest[2])>1.e-5f)
        return 3;
    if (!cloth.solve(.016,p,{},.4f,{0,-9,0}) || cloth.positions()[3].y>=rest[3].y ||
        !cloth.solve(0,p,caps,.4f,{}) || shinkou::math::Length(cloth.positions()[3]-rest[3])>1.e-5f)
        return 4;
    if (cloth.solve(.05,{},caps,.4f,{}) || cloth.solve(.05,p,{{{},{},-1}},.4f,{})) return 5;
    p[0].x=std::numeric_limits<float>::infinity();
    if (cloth.solve(.1,p,caps,.4f,{})) return 6;
    // The second hip can push a node back into the first one. Verify the
    // sparse follow-up pass, including an elapsed-time discontinuity.
    const std::vector<ClothSurface::Capsule> hips{
        {{-.45f,0,0},{-.45f,0,0},.5f},{{.45f,0,0},{.45f,0,0},.5f}};
    p[0]=nodes[0].rest;
    p[2].z=.04f;
    if (!cloth.solve(.5,p,hips,.4f,{}) || cloth.report().insideBefore!=2 ||
        cloth.report().insideAfter || cloth.positions()[2].z<.21f) return 9;
    std::cout<<"cloth constraints, pins, sphere, axial contact, overlapping capsules, seek, invalid inputs passed\n";
    if (argc<2 || std::string_view(argv[1])!="--bench") return 0;
    std::vector<ClothSurface::Node> grid;
    std::vector<unsigned> tris;
    p.clear();
    for (unsigned i=0; i<4096; ++i) {
        p.push_back({(int(i%64)-32)*.05f,(int(i/64)-32)*.05f,.19f});
        grid.push_back({p.back(),i>=4032 ? 0.f : 1.f,.01f});
        if (i>=64 && i%64) tris.insert(tris.end(),{i-65,i-64,i,i-65,i,i-1});
    }
    if (!cloth.bind(grid,tris)) return 7;
    auto begin=std::chrono::steady_clock::now();
    for (int i=0; i<120; ++i) {
        caps[0].a.x=.15f*std::sin(i*.1f);
        if (!cloth.solve(i/60.,p,caps,.35f,{0,-9,0})) return 8;
    }
    std::cout<<"4096 vertices, "<<cloth.edges()<<" edges, 120 steps, ms/step="
             <<std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-begin).count()/120
             <<" residual="<<cloth.report().insideAfter<<"\n";
}
