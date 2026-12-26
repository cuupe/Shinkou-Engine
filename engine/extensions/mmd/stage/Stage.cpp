#include "Stage.h"
#include "shinkou/render/BuiltinShaders.h"
#include <array>
#include <cmath>
#include <cstring>

namespace shinkou::mmd {
namespace {
using namespace render;
using math::Vec3;
enum Surface { Floor, Back, Brass, Amber, Rose, Aqua, Dust, Core, Velvet, Wick, Count };
// Lens geometry and light origins share one coordinate system.
constexpr std::array<Vec3,4> lenses{{
    {-8.55f,14.55f,10.5f},{8.55f,14.55f,10.5f},
    {-9.05f,3.7f,10.5f},{9.05f,3.7f,10.5f}
}};
constexpr Vec3 pink{1.f,.004f,.245f}, cyan{.016f,.22f,1.f};
struct StageGeometry {
    std::vector<PbrMeshVertex> vertices;
    std::array<std::vector<std::uint32_t>, Count> faces;

    void quad(Surface surface, Vec3 a, Vec3 b, Vec3 c, Vec3 d) {
        const auto base = static_cast<std::uint32_t>(vertices.size());
        const auto normal = math::Normalize(math::Cross(b - a, c - a));
        for (const auto p : {a, b, c, d})
            vertices.push_back({p, {}, normal});
        auto &indices = faces[surface];
        indices.insert(indices.end(), {base, base+1, base+2, base, base+2, base+3});
    }
    void panel(Surface surface, float x, float y, float z, float w, float h) {
        quad(surface, {x-w/2,y-h/2,z}, {x-w/2,y+h/2,z}, {x+w/2,y+h/2,z}, {x+w/2,y-h/2,z});
    }
    void arc(Surface surface, float radius, float width, float begin, float end, float z) {
        const auto p = [z](float r, float angle) -> Vec3 {
            return {r*std::cos(angle), 8.0f + r*std::sin(angle), z};
        };
        const auto steps = 1 + int((end - begin) * 42);
        for (int i = 0; i < steps; ++i) {
            const float a = begin+(end-begin)*i/steps, b = begin+(end-begin)*(i+1)/steps;
            quad(surface, p(radius,a), p(radius,b), p(radius+width,b), p(radius+width,a));
        }
    }

    void podium(Vec3 center, float radius) {
        const float h = center.y;
        auto p = [center](float a,float r,float y) -> Vec3 {
            return {center.x+r*std::cos(a),y,center.z+r*std::sin(a)};
        };
        for (int j = 0; j < 96; ++j) {
            const float a = j*math::TwoPi/96, b = (j+1)*math::TwoPi/96;
            quad(Floor,p(a,radius,.0f),p(a,radius,h),p(b,radius,h),p(b,radius,.0f));
            quad(Brass,p(a,radius+.01f,h-.15f),p(a,radius+.01f,h),
                       p(b,radius+.01f,h),p(b,radius+.01f,h-.15f));
            quad(Amber,p(a,radius+.02f,h-.115f),p(a,radius+.02f,h-.08f),
                       p(b,radius+.02f,h-.08f),p(b,radius+.02f,h-.115f));
            const auto base = static_cast<std::uint32_t>(vertices.size());
            for (const auto v : {center,p(b,radius,h),p(a,radius,h)})
                vertices.push_back({v, {}, {0,1,0}});
            faces[Floor].insert(faces[Floor].end(),{base,base+1,base+2});
        }
    }
    // The roaming camera looks back across both wings. Wrap a pair of
    // staggered light galleries around the long, uninterrupted dance floor.
    void gallery() {
        for (float sign : {-1.f,1.f}) {
            const auto hue = sign<0 ? Rose : Aqua;
            const auto strip = [&](Surface surface,float x,float z,float y,float w,float h) {
                x *= sign;
                quad(surface,{x,y,z-w},{x,y+h,z-w},{x,y+h,z+w},{x,y,z+w});
            };
            strip(Back,24,-8,-3,36,47);
            for (int i=0;i<36;i++) {
                float z=13.f-1.38f*i;
                float y=13.5f+3.f*std::sin(i*.54f)+1.6f*std::cos(i*.85f);
                strip(Brass,23.5f,z,0,.48f,38);
                strip(i%4 ? hue : Amber,23.4f,z,.3f,.039f,y+6);
                strip(hue,23.4f,z,y+7,.016f,8);
                strip(Amber,23.4f,z,y+6.45f,.12f,.14f);
                const float x=sign*(10.8f+.22f*std::cos(.37f*i));
                quad(i%5 ? hue : Core,{x,.018f,z},{x,.018f,z-1.13f},
                     {x+.065f,.018f,z-1.13f},{x+.065f,.018f,z});
            }
            for (int i=0;i<15;i++) {
                const float a=sign*(1.8f+1.2f*i);
                const float h=25+3.2f*std::cos(.45f*i);
                panel(i%4 ? hue : Amber,a,h,13.3f,.048f,11);
            }
        }
    }
    // Share vertices across cloth strips. Differentiating the surface keeps
    // the highlight continuous at the seams, including the scalloped folds.
    template<class SurfacePoint>
    void fabric(unsigned nx,unsigned ny,SurfacePoint point) {
        const auto start = static_cast<std::uint32_t>(vertices.size());
        constexpr float eps=.0002f;
        for (unsigned i=0; i<=ny; ++i) {
            const float v=float(i)/ny;
            for (unsigned j=0; j<=nx; ++j) {
                const float u=float(j)/nx;
                const auto right = point(u+eps,v)-point(u-eps,v);
                const auto up = point(u,v+eps)-point(u,v-eps);
                vertices.push_back({point(u,v),{u,v},math::Normalize(math::Cross(up,right))});
                if (!i || !j) continue;
                const auto c=start+i*(nx+1)+j,b=c-1,d=c-nx-1,a=d-1;
                auto &out=faces[Velvet];
                out.insert(out.end(),{a,b,c,a,c,d});
            }
        }
    }
    // A raked proscenium with fluted velvet and brass-edged stair treads.
    // The facets catch the moving light even when the fixtures leave frame.
    void theatre() {
        for (float side : {-1.f,1.f}) {
            auto fold = [&](float u, float v) -> Vec3 {
                const float phase = u*math::TwoPi*13.f+.46f*std::sin(v*3.5f+u*4.f);
                const float pleat = .28f*std::sin(phase)+.085f*std::sin(2*phase+.4f);
                return {side*(9.75f+u*14.f+.72f*std::sin(math::Pi*v)),
                        25*v,13.25f-7*u+pleat*(1.2f-.52f*v)};
            };
            fabric(130,6,fold);
            // Small frosted glass sconces. The lit core, lip and foot are
            // separate geometry, so the reflected silhouette stays readable.
            auto sconce = [&](float x, float y, float z, float r, float h) {
                auto ring = [&](float a,float radius,float height) -> Vec3 {
                    return {x+radius*std::cos(a),y+height,z+radius*std::sin(a)};
                };
                for (int i=0; i<12; ++i) {
                    float a=i*math::TwoPi/12,b=(i+1)*math::TwoPi/12;
                    auto band = [&](Surface mat, float bottom, float top, float low, float high) {
                        quad(mat,ring(a,bottom,low),ring(a,top,high),ring(b,top,high),ring(b,bottom,low));
                    };
                    band(Brass,r*1.25f,r,0,.07f);
                    band(Wick,r*.72f,r*.72f,.07f,h);
                    band(Brass,r,r*.94f,h,h+.04f);
                    band(Wick,r*.7f,0,h+.04f,h+.13f);
                }
            };
            for (int j=0; j<8; ++j) {
                float a=side*9.6f, b=side*21.f;
                float z=1+j*1.3f,h=.36f*(j+1);
                quad(Floor,{a,h,z},{a,h,z+1.3f},{b,h,z+1.3f},{b,h,z});
                quad(Back,{a,h-.36f,z},{a,h,z},{b,h,z},{b,h-.36f,z});
                panel(Brass,(a+b)*.5f,h-.045f,z-.01f,11.4f,.09f);
                if (j%2==0) {
                    sconce(side*(10.25f+j*.29f),h,z+.52f,.155f,.47f+.07f*j);
                    sconce(side*(10.72f+j*.29f),h,z+.28f,.098f,.31f);
                    sconce(side*(11.12f+j*.29f),h,z+.68f,.13f,.62f);
                }
            }
        }
        // Overhead gathered fabric follows three shallow catenary-like arcs.
        auto swag = [](float u,float v) -> Vec3 {
            const float sag = std::abs(std::sin(u*math::Pi*3));
            const float wave = std::sin(32*v+1.4f*std::cos(4*math::Pi*u));
            return {44*u-22,18.8f-2.4f*sag+v*8.5f+.07f*wave,
                    5.05f+.38f*sag-.36f*wave};
        };
        fabric(60,40,swag);
    }
    void build(bool solo) {
        theatre();
        quad(Floor, {-80,0,-50}, {-80,0,50}, {80,0,50}, {80,0,-50});
        panel(Back,0,14,15,110,40);
        if (solo) gallery();
        // Tall diffusers in the wings illuminate the set via actual emissive
        // geometry. Keep them outside both the cast and the tracking camera.
        for (float side : {-1.f,1.f}) {
            const float x=side*18.f;
            const float z=solo ? -10.f : -5.f;
            for (int j=0; j<3; ++j) {
                const float a=z-5.f+j*3.6f;
                quad(side<0 ? Rose : Aqua,{x,3,a},{x,16,a},{x,16,a+2.8f},{x,3,a+2.8f});
            }
        }
        // Fluted wall, two broken light rails and inlaid brass trims.
        for (int i = -36; i <= 36; ++i) {
            float x = i * .72f;
            quad(Back,{x,0,14.9f},{x,29,14.9f},{x+.44f,29,14.6f},{x+.44f,0,14.6f});
            quad(Back,{x+.44f,0,14.6f},{x+.44f,29,14.6f},{x+.7f,29,14.9f},{x+.7f,0,14.9f});
        }
        for (int side : {-1,1}) {
            const auto hue = side < 0 ? Rose : Aqua;
            for (int i = 0; i < 4; ++i) {
                const float x = side * (10.4f + i*3.55f);
                const float z = 11.6f - 1.8f*i;
                panel(Brass,x,10,z,.28f,21);
                panel(hue,x,9.4f,z-.05f,.05f,11.5f);
                panel(Amber,x,3.52f,z-.06f,.15f,.15f);
            }
        }
        for (const auto &lens : lenses) {
            const auto hue = lens.x < 0 ? Rose : Aqua;
            auto edge = [&](float a,float r,float z) -> Vec3 {
                return {lens.x+r*std::cos(a),lens.y+r*std::sin(a),lens.z+z};
            };
            for (int j = 0; j < 32; ++j) {
                const auto a = j*math::TwoPi/32, b = (j+1)*math::TwoPi/32;
                quad(Brass,edge(a,.47f,.2f),edge(b,.47f,.2f),edge(b,.28f,0),edge(a,.28f,0));
                quad(hue,edge(a,.28f,0),edge(b,.28f,0),edge(b,.13f,0),edge(a,.13f,0));
                const auto base = static_cast<std::uint32_t>(vertices.size());
                for (const auto v : {edge(a,.13f,0),edge(b,.13f,0),lens})
                    vertices.push_back({v, {}, {0,0,-1}});
                faces[Core].insert(faces[Core].end(),{base,base+1,base+2});
            }
        }
        for (int i = 0; i < 8; ++i) {
            const float a = i * math::Pi/4, b = a + math::Pi/4;
            arc(Brass,7.82f,.58f,a+.006f,b-.006f,11.8f);
            arc(Amber,8.f,.12f,a+.022f,b-.022f,11.73f);
            arc(i%2 ? Aqua : Rose,8.66f,.043f,a+.032f,b-.032f,11.9f);
            arc(Brass,9.35f,.24f,a+.004f,b-.004f,12.f);
            for (int j = 0; j < 12; ++j) {
                const float angle = a + j*math::Pi/48;
                arc(j%3 ? Dust : Amber,8.94f,j%3 ? .08f : .22f,angle,angle+.005f,11.55f);
            }
        }
        // Small prismatic points of light at different depths.
        std::uint32_t seed = 2037;
        auto random = [&]() { seed = seed*1664525u + 1013904223u; return (seed>>8)/16777216.f; };
        for (int i = 0; i < 84; ++i) {
            const float x = (random()-.5f)*36, y = random()*22, z = 5+6*random();
            const float s = .014f+.043f*random();
            quad(i%8 ? Dust : Amber,{x-s,y,z},{x,y+1.6f*s,z},{x+s,y,z},{x,y-1.6f*s,z});
        }
        for (int i = 0; i < 3; ++i) {
            const float radius = 10.1f+i*.36f;
            auto p = [solo](float r, float a) -> Vec3 {
                return {r*std::cos(a),.016f,r*std::sin(a)*(solo?1.48f:1.f)-(solo?6.f:0.f)};
            };
            for (int j = 0; j < 240; ++j) {
                const float a = j*math::TwoPi/240, b = (j+1)*math::TwoPi/240;
                quad(i==1 ? Amber : Brass,p(radius,a),p(radius,b),p(radius+.065f,b),p(radius+.065f,a));
            }
        }
        // Recessed footlights beyond the stage ring. The sloping panels
        // carry light down to the polished floor even at grazing angles.
        for (float side : {-1.f,1.f}) {
            const auto hue = side < 0 ? Rose : Aqua;
            for (int i = 0; i < 6; ++i) {
                const float x = side*(11.3f+.89f*i), z = 3.9f+.48f*i;
                panel(Brass,x,.2f,z,.86f,.4f);
                panel(hue,x,.25f,z-.024f,.82f,.06f);
                quad(hue,{x-.32f,.06f,z-.05f},{x-.32f,.22f,z-.035f},
                         {x+.32f,.22f,z-.035f},{x+.32f,.06f,z-.05f});
            }
        }
    }
};

template<class T>
ResourceHandle buffer(Renderer &r, const std::vector<T> &data, bool index) {
    BufferDesc desc{sizeof(T)*data.size(), sizeof(T), !index, index, {}};
    desc.initialData.resize(desc.size);
    std::memcpy(desc.initialData.data(),data.data(),desc.size);
    return r.create_buffer(desc);
}

Entity lamp(World &world, Vec3 color, float strength, LightType type, bool shadows = false) {
    auto &ecs = world.ecs();
    const auto id = ecs.create();
    ecs.emplace<TransformComponent>(id, TransformComponent{});
    LightComponent light;
    light.type = type;
    light.color = color;
    light.intensity = strength;
    light.range = 23;
    light.castsShadow = shadows;
    ecs.emplace<LightComponent>(id, light);
    return id;
}
} // namespace

bool Stage::create(Renderer &r, StandardRenderPipeline &pipeline, World &world,
                   const std::array<math::Vec3,3> &platforms, bool solo) {
    solo_ = solo;
    StageGeometry geo;
    geo.build(solo);
    if (!solo)
        for (const auto &center : platforms)
            geo.podium(center,3.15f);
    std::vector<std::uint32_t> indices;
    for (const auto &f : geo.faces)
        indices.insert(indices.end(),f.begin(),f.end());
    vertices_ = buffer(r,geo.vertices,false);
    indices_ = buffer(r,indices,true);
    if (!vertices_ || !indices_)
        return false;
    struct Finish { const char *name; Vec3 paint, emission; float metal, rough; };
    Finish finishes[Count] = {
        {"Obsidian", {.031f,.025f,.065f}, {}, .24f,.12f},
        {"Midnight", {.002f,.001f,.009f}, {.0003f,.0002f,.001f}, .94f,.94f},
        {"Brass", {.045f,.02f,.012f}, {}, .83f,.57f},
        {"Amber", {}, {1.65f,.36f,.068f}, 0,1},
        {"Rose", {}, {2.45f,.008f,.55f}, 0,1},
        {"Aqua", {}, {.038f,.42f,2.50f}, 0,1},
        {"Dust", {}, {.74f,.35f,.16f}, 0,1},
        {"Core", {}, {3.2f,2.35f,3.2f}, 0,1},
        {"Velvet", {.079f,.006f,.046f}, {}, .02f,.84f},
        {"Sconce", {}, {5.8f,1.85f,.34f}, 0,1}
    };
    if (solo) {
        finishes[Amber].emission = {.32f,1.65f,1.26f};
        finishes[Rose].emission = {.82f,.14f,3.1f};
        finishes[Aqua].emission = {.02f,2.25f,1.85f};
        finishes[Dust].emission = {.18f,.68f,.8f};
    }
    auto &ecs = world.ecs();
    // Render the broad opaque back wall after the objects that hide it.
    for (int i : {Floor,Velvet,Brass,Amber,Rose,Aqua,Dust,Core,Wick,Back}) {
        auto &f = finishes[i];
        PbrMaterialDesc mat;
        mat.name = f.name;
        mat.baseColorFactor = {f.paint.x,f.paint.y,f.paint.z,1};
        mat.emissiveFactor = f.emission;
        mat.metallic = f.metal;
        mat.roughness = f.rough;
        mat.doubleSided = true;
        // This stage has a fixed rig of 15 lights, below the tile threshold.
        const auto material = pipeline.create_material(r, mat, {builtin_linear_pbr_fragment, {}, true});
        if (!material)
            return false;
        MeshRendererComponent item{vertices_,indices_,material,static_cast<std::uint32_t>(geo.faces[i].size())};
        item.firstIndex = 0;
        for (int j=0; j<i; ++j)
            item.firstIndex += static_cast<std::uint32_t>(geo.faces[j].size());
        item.boundsRadius = 0;
        const auto e = ecs.create();
        ecs.emplace<TransformComponent>(e,TransformComponent{});
        ecs.emplace<MeshRendererComponent>(e,item);
        surfaces_.push_back(e);
    }
    key_ = lamp(world,{1,.85f,.77f},1.48f,LightType::Directional,true);
    const auto fill = lamp(world,{.21f,.31f,1},.68f,LightType::Directional);
    ecs.get<TransformComponent>(fill).local.rotation = math::FromEulerXYZ({-.12f,-.68f,0});
    const auto leftHue = solo ? Vec3{.32f,.055f,1.f} : pink;
    const auto rightHue = solo ? Vec3{.01f,1.f,.76f} : cyan;
    left_ = lamp(world,leftHue,0,LightType::Spot,true);
    right_ = lamp(world,rightHue,0,LightType::Spot,true);
    for (auto id : {left_,right_}) {
        auto &spot = ecs.get<LightComponent>(id);
        spot.range = solo ? 21.f : 27.f;
        spot.innerCone = .134f;
        spot.outerCone = .31f;
    }
    for (std::size_t i = 0; i < beams_.size(); ++i) {
        const auto lens = lenses[i];
        const auto hue = lens.x < 0 ? leftHue : rightHue;
        const auto id = beams_[i] = lamp(world,hue,0,LightType::Spot,true);
        ecs.get<TransformComponent>(id).local.position = lens;
        auto &spot = ecs.get<LightComponent>(id);
        spot.range = solo ? 42.f : 33.f;
        spot.innerCone = i < 2 ? .038f : .019f;
        spot.outerCone = i < 2 ? .089f : .056f;
        // Local spill around the lens and the nearby fluted panels.
        auto spill = lamp(world,hue,i < 2 ? 27.f : 21.f,LightType::Point);
        ecs.get<LightComponent>(spill).range = 8.f;
        ecs.get<TransformComponent>(spill).local.position =
            lens + Vec3{lens.x<0 ? -4.2f : 4.2f,i<2 ? -1.7f : 1.6f,-.7f};
    }
    auto crown = lamp(world,{.44f,.038f,1},27,LightType::Point);
    ecs.get<LightComponent>(crown).range = 9;
    ecs.get<TransformComponent>(crown).local.position = {0,17,6};
    for (float side : {-1.f,1.f}) {
        auto foot = lamp(world,{1.f,.29f,.042f},16.f,LightType::Point);
        ecs.get<LightComponent>(foot).range = 6.8f;
        ecs.get<TransformComponent>(foot).local.position = {side*11.1f,1.7f,2.2f};
    }
    light(world,0);
    return true;
}

void Stage::light(World &world, float t, Vec3 focus, float keyStrength, float neonStrength) {
    auto &ecs = world.ecs();
    ecs.get<LightComponent>(key_).intensity = 1.48f * keyStrength;
    // Keep the base shadow grid stationary. The six independent spot
    // fixtures supply the moving colour, highlights and volumetric beams.
    ecs.get<TransformComponent>(key_).local.rotation = math::FromEulerXYZ({.57f,.43f,0});
    auto aim = [&](Entity id, Vec3 target, float intensity) {
        auto &pose = ecs.get<TransformComponent>(id).local;
        const auto d = math::Normalize(target-pose.position);
        pose.rotation = math::FromAxisAngle({0,1,0},std::atan2(d.x,d.z)) *
                        math::FromAxisAngle({1,0,0},-std::asin(std::clamp(d.y,-1.f,1.f)));
        ecs.get<LightComponent>(id).intensity = intensity * neonStrength;
    };
    // Broad side keys cross the cast. Keep their spill on the dance floor
    // when the soloist travels far from the upstage lighting truss.
    for (int side : {-1,1}) {
        const Entity id = side<0 ? left_ : right_;
        const float phase = t*1.26f + side*1.35f;
        auto &pose = ecs.get<TransformComponent>(id).local;
        pose.position = focus + Vec3{side*(solo_ ? 9.f : 12.f),3+2*std::cos(phase),-4.5f};
        aim(id,focus+Vec3{side*2.f,-3.6f+2.7f*std::sin(phase),2.1f*std::cos(phase)},
            (solo_ ? 130.f : 185.f)*(1+.24f*std::sin(2.1f*t+side)));
    }
    // The target traces an ellipse in the plane of the dancers. Opposite
    // angular velocities let the two fans cross and separate each cycle.
    for (std::size_t i=0; i<beams_.size(); ++i) {
        const bool upper = i<2;
        const float sign = i%2 ? 1.f : -1.f;
        const float phase = (upper ? 1.45f : -1.94f)*t + sign*.67f + (upper ? 0 : 1.8f);
        const float swing = std::sin(phase);
        const Vec3 target = focus + Vec3{
            sign*((upper ? -1.7f : 1.3f)+(solo_ ? 4.8f : 7.5f)*swing),
            (upper ? -5.4f : -.5f)+(upper ? 4.1f : 5.2f)*std::cos(phase),
            -1.6f+1.3f*std::sin(.71f*phase)};
        aim(beams_[i],target,(upper ? 1180.f : 740.f)*(.86f+.14f*std::cos(3.1f*t+sign)));
    }
}

void Stage::set_pose(World &world, const math::Transform &pose, bool visible) {
    for (auto id : surfaces_) {
        auto &item = world.ecs().get<render::TransformComponent>(id);
        item.local = pose;
        item.visible = visible;
    }
}

void Stage::release(Renderer &r) {
    if (vertices_) r.destroy_resource(vertices_);
    if (indices_) r.destroy_resource(indices_);
    vertices_ = indices_ = {};
}
} // namespace shinkou::mmd
