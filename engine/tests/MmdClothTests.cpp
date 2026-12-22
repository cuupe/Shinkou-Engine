#include "shinkou/mmd/Pmx.h"
#include "shinkou/mmd/Motion.h"
#include "shinkou/render/PbrRenderPipeline.h"
#include <chrono>
#include <fstream>
#include <iostream>
#include <stdexcept>

using namespace shinkou::mmd;
namespace fs = std::filesystem;
namespace {
struct Scratch {
    fs::path root = fs::temp_directory_path()/("shinkou-cloth-" +
        std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    Scratch() { if (!fs::create_directory(root)) throw std::runtime_error("test directory"); }
    ~Scratch() {
        std::error_code ec;
        fs::remove(root/"test.pmx",ec);
        fs::remove(root/"test.vmd",ec);
        fs::remove(root,ec);
    }
};
struct Writer {
    std::ofstream out;
    explicit Writer(const fs::path &p) : out(p,std::ios::binary) { out.exceptions(std::ios::failbit); }
    void u8(unsigned u) { out.put(char(u)); }
    void u32(unsigned u) { for (int j=0;j<4;++j) u8(u>>(8*j)); }
    void f(float v) { out.write(reinterpret_cast<const char*>(&v),4); }
    void zeros(unsigned n) { while (n--) u8(0); }
    void rootName() { u32(4); out<<"root"; u32(0); }
};
void fixture(const fs::path &p,unsigned pin) {
    Writer w(p);
    w.out<<"PMX "; w.f(2.1f);
    for (auto b : {8,1,0,1,1,1,1,1,1}) w.u8(b);
    w.zeros(16);
    w.u32(3);
    for (unsigned i=0;i<3;++i) {
        w.f(i==1); w.f(i<2); w.zeros(24);
        w.u8(0); w.u8(0); w.f(1);
    }
    w.u32(3); w.u8(0); w.u8(1); w.u8(2);
    w.u32(0); w.u32(1);
    w.zeros(73); w.u8(255); w.u8(255); w.u8(0); w.u8(1); w.u8(0); w.u32(0); w.u32(3);
    w.u32(1); w.rootName(); w.zeros(12); w.u8(255); w.zeros(18);
    w.u32(0); w.u32(0); // morphs and display frames
    w.u32(1); w.zeros(8); w.u8(0); w.zeros(4); w.f(.1f); w.zeros(53);
    w.u32(0); // joints
    w.u32(1); w.zeros(8); w.u8(0); w.u8(0); w.zeros(4);
    w.u32(0); w.u32(0); w.f(1); w.f(.02f); w.u32(0); w.zeros(100);
    w.u32(1); w.u8(0); w.u8(1); w.u8(1);
    w.u32(1); w.u8(pin);
}

// A bent thigh, a hem already clear of the leg, and two points that
// need contact. A second full thigh rotation used to fold the hem up.
bool seated_drape(const fs::path &vmd) {
    PmxModel model;
    model.bones = {{"root",{}},{u8"下半身",{},0},{u8"右足",{-1,0,0},1},
                   {u8"左足",{1,0,0},1},{u8"右ひざ",{-1,-3,-4},2},
                   {u8"左ひざ",{1,-3,-4},3},{"skirt",{},1}};
    model.vertices.resize(3);
    model.vertices[0].position={0,-.45f,-2.7f};
    model.vertices[1].position={-1,-2,-1.2f};
    model.vertices[2].position={1,-2,-1.2f};
    for (auto &v : model.vertices) {
        v.normal={0,0,-1};
        v.bones[0]=6;
        v.weights[0]=1;
    }
    model.indices={0,1,2};
    MotionPlayer player;
    std::string error;
    if (!player.load(vmd,model,error)) return false;
    player.set_skirt_collision(true);
    std::vector<shinkou::render::PbrMeshVertex> out;
    player.sample(0,out);
    using shinkou::math::Length;
    if (Length(out[0].position-model.vertices[0].position)>1e-5f) return false;
    for (unsigned i : {1,2}) {
        const auto p=out[i].position;
        if (!(p.y<0 && .8f*p.y-.6f*p.z>=.98f &&
              std::abs(Length(p)-Length(model.vertices[i].position))<1e-4f)) return false;
    }
    player.set_cloth_enabled(true);
    if (!player.set_physics_enabled(true)) return false;
    for (float t : {0.f,.016f,.032f,.8f,.3f}) {
        player.sample(t,out);
        const auto stats=player.physics_stats();
        if (stats.clothVertices!=3 || stats.clothInsideAfter!=0) return false;
        for (const auto &v : out) if (!(v.position.y<0)) return false;
    }
    return true;
}
}
int main() {
    Scratch tmp;
    auto pmx=tmp.root/"test.pmx", vmd=tmp.root/"test.vmd";
    fixture(pmx,0);
    PmxModel model;
    std::string error;
    if (!load_pmx(pmx,model,error)) { std::cerr<<error; return 1; }
    if (model.softBodies.size()!=1 || model.softBodies[0].anchors.at(0).vertex!=1 ||
        model.softBodies[0].pins.at(0)!=0) return 2;
    fixture(pmx,3);
    if (load_pmx(pmx,model,error) || model.softBodies[0].pins.at(0)!=0) return 3;
    {
        Writer w(vmd);
        w.out<<"Vocaloid Motion Data 0002"; w.zeros(25); w.u32(1);
        w.out<<"root"; w.zeros(11); w.u32(30); w.zeros(24); w.f(1); w.zeros(64); w.u32(0);
    }
    MotionPlayer player;
    if (!player.load(vmd,model,error) || !player.set_physics_enabled(true)) return 4;
    player.set_cloth_enabled(true);
    std::vector<shinkou::render::PbrMeshVertex> output;
    player.sample(0,output);
    player.sample(1.f/60,output);
    if (player.physics_stats().clothVertices!=3 || output[0].position.y!=1 ||
        output[1].position.y!=1 || !(output[2].position.y<0)) return 5;
    player.set_cloth_enabled(false);
    player.sample(1.f/60,output);
    if (output[2].position.y!=0) return 6;
    if (!seated_drape(vmd)) { std::cerr<<"seated drape failed"; return 7; }
    std::cout<<"Seated drape and seeks, PMX 2.1 triangle, invalid pin rejection, bone anchor, gravity and cloth toggle passed\n";
}
