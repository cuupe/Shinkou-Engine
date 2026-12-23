#include "shinkou/animation/AnimationAsset.h"
#include "shinkou/animation/FootPlant.h"
#include "shinkou/animation/RigTake.h"
#include "shinkou/mmd/Motion.h"
#include "shinkou/mmd/Pmx.h"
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
// Optional local, headless comparison with a real character and its motion.
int verify_native(const fs::path &pmx, const fs::path &vmd, const fs::path &output) {
    using namespace shinkou;
    std::function<const animation::Pose *(float)> sample;
    std::shared_ptr<animation::RigTake> take;
    float largest = 0;
    {
        PmxModel model;
        MotionPlayer live;
        std::string error;
        if (!load_pmx(pmx, model, error) || !live.load(vmd, model, error)) {
            std::cerr << error;
            return 20;
        }
        if (!live.set_physics_enabled(true))
            return 21;
        live.set_skirt_collision(true);
        take = live.inspect_rig();
        sample = live.capture_sampler();
        if (!take || !sample)
            return 22;
        std::vector<render::PbrMeshVertex> mesh;
        for (int i = 0; i <= 48; ++i) {
            auto t = i / 60.f;
            live.sample(t, mesh);
            const auto *pose = sample(t);
            if (!pose || pose->model.size() != take->pose.model.size())
                return 23;
            for (size_t j = 0; j < pose->model.size(); ++j)
                for (int k = 0; k < 16; ++k) {
                    float delta = std::abs(pose->model[j].m[k] - take->pose.model[j].m[k]);
                    if (!math::IsFinite(delta))
                        return 24;
                    largest = (std::max)(largest, delta);
                }
        }
    }
    auto *pose = sample(0);
    if (!pose || !pose->compatible(*take->skeleton))
        return 25;
    // Verify the same captured pose provider can feed an offline transfer,
    // with both the source player and its model already destroyed.
    const auto &s = *take->skeleton;
    const auto human = animation::Avatar::detect(s, take->hints);
    std::cout << human.mapped << " mapped, " << human.missingRequired << " missing. ";
    if (!human.ready() || human.kind != animation::AvatarKind::Humanoid)
        return 27;
    animation::AnimationClip interval(s.bone_count()), baked;
    interval.set_duration(.8f);
    animation::AvatarTransfer transfer;
    animation::FootPlantSolver feet;
    animation::FootPlantState state;
    if (!transfer.bind(s, human, s, human) || !feet.bind(s, human, s, human))
        return 28;
    auto correct = [&](const auto &source, auto &target, float seconds) {
        return feet.apply(source, target, seconds, state);
    };
    if (!transfer.bake(interval, baked, 60, correct, sample) || !baked.valid_for(s))
        return 29;
    if (!output.empty()) {
        animation::AvatarProfile settings;
        settings.declarations = take->hints;
        std::ofstream file(output, std::ios::binary);
        animation::AnimationSource source{
            take->skeleton, std::make_shared<animation::AnimationClip>(interval), settings, sample};
        animation::AnimationAsset asset;
        if (!source.import(asset) ||
            !animation::write_animation(file, asset.skeleton, asset.clip, asset.profile, .25f))
            return 30;
        animation::Animator player(s);
        if (!player.set_clip(&asset.clip))
            return 31;
        for (int k = 0; k <= 48; ++k) {
            float t = k / 60.f;
            player.seek(t);
            auto *reference = sample(t);
            if (!reference)
                return 32;
            for (size_t j = 0; j < s.bone_count(); ++j)
                for (int i = 0; i < 16; ++i)
                    if (!(std::abs(reference->model[j].m[i] - player.pose().model[j].m[i]) <
                          .002f)) {
                        std::cerr << "capture mismatch at sample " << k << ", joint " << j
                                  << ", matrix " << i << ": " << reference->model[j].m[i] << " vs "
                                  << player.pose().model[j].m[i] << std::endl;
                        return 33;
                    }
        }
    }
    std::cout << "Live vs captured " << pose->model.size()
              << " joints, 49 samples, max matrix error " << largest << std::endl;
    return largest < 1e-4f ? 0 : 26;
}
int main(int argc, char **argv) {
    if (argc == 3 || argc == 4)
        return verify_native(fs::u8path(argv[1]), fs::u8path(argv[2]),
                             argc == 4 ? fs::u8path(argv[3]) : fs::path{});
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
    auto capture = player.capture_sampler();
    if (!capture || capture(-1) || !capture(0) || !capture(.1f))
        return 10;
    auto inspected = player.inspect_rig();
    if (!inspected || std::abs(inspected->time - 1.f / 60) > 1e-5f)
        return 11;
    auto before = inspected->pose.local.front().position;
    auto changed = std::make_shared<shinkou::animation::AnimationClip>(*inspected->clip);
    changed->track(0).positions = {{0, before + shinkou::math::Vec3{2, 0, 0}}};
    inspected->clip = changed;
    auto edited = player.capture_sampler();
    auto *pose = capture(.1f);
    if (!pose || shinkou::math::Length(pose->local.front().position - before) > 1e-5f)
        return 12;
    pose = edited ? edited(.1f) : nullptr;
    if (!pose || std::abs(pose->local.front().position.x - before.x - 2) > 1e-5f)
        return 13;
    inspected->clip = inspected->original;
    player.set_cloth_enabled(false);
    player.sample(1.f / 60, output);
    if (output[2].position.y != 0)
        return 6;
    if (!seated_drape(vmd)) {
        std::cerr << "seated drape failed";
        return 7;
    }
    {
        // A non-linear translation must survive native curve inspection and
        // remain available after the original player is destroyed.
        Writer w(vmd);
        w.out << "Vocaloid Motion Data 0002";
        w.zeros(25);
        w.u32(2);
        for (unsigned frame : {0u, 30u}) {
            w.out << "root";
            w.zeros(11);
            w.u32(frame);
            w.f(frame ? 1.f : 0.f);
            w.zeros(20);
            w.f(1);
            for (int value : {32, 0, 96, 0})
                for (int j = 0; j < 4; ++j)
                    w.u8(value);
            w.zeros(48);
        }
        w.u32(0);
    }
    if (!player.load(vmd, model, error))
        return 14;
    auto native = player.inspect_rig();
    auto offline = player.capture_sampler();
    player = MotionPlayer{};
    if (!native || !native->uses_native_curve(0, 0) || !offline)
        return 15;
    auto curve = native->nativeCurves(0, .5f);
    auto *sampled = offline(.5f);
    if (!sampled || std::abs(curve.position.x - .5f) < .1f ||
        std::abs(curve.position.x - sampled->local[0].position.x) > 1e-5f)
        return 16;
    std::cout << "Seated drape and seeks, PMX 2.1 triangle, invalid pin rejection, bone anchor, "
                 "gravity and cloth toggle passed\n";
}
