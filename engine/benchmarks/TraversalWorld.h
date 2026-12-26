#pragma once

#include "OpenWorldModels.h"
#include "shinkou/jobs/JobSystem.h"
#include "shinkou/render/StandardRenderPipeline.h"
#include "shinkou/render/StaticMeshPage.h"
#include "shinkou/render/TextureStreaming.h"

#include <array>
#include <chrono>
#include <cstring>
#include <memory>

namespace shinkou::render::bench {

// Deterministic BC1 tiles. Each file has a full mip chain so each residency
// transition exercises the production DDS reader, upload and retirement path.
struct DistrictFiles {
    std::filesystem::path directory;
    std::vector<std::filesystem::path> files;

    DistrictFiles() {
        directory = std::filesystem::temp_directory_path() /
            ("shinkou-route-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
        if (!std::filesystem::create_directory(directory))
            throw std::runtime_error("cannot create route directory");
    }
    ~DistrictFiles() {
        std::error_code ec;
        for (const auto &file : files) std::filesystem::remove(file, ec);
        std::filesystem::remove(directory, ec);
    }
    std::filesystem::path write(unsigned seed) {
        auto path = directory / (std::to_string(seed) + ".dds");
        files.push_back(path);
        std::ofstream out(path, std::ios::binary);
        std::array<std::uint32_t,32> header{};
        header[0]=0x20534444; header[1]=124; header[2]=0xA1007;
        header[3]=header[4]=1024; header[5]=524288; header[7]=11;
        header[19]=32; header[20]=4; header[21]=0x31545844; header[27]=0x401008;
        out.write(reinterpret_cast<const char *>(header.data()), sizeof(header));
        std::vector<std::uint32_t> data;
        for (unsigned extent=1024; extent; extent/=2) {
            const unsigned n=(extent+3)/4;
            for (unsigned y=0; y<n; ++y)
                for (unsigned x=0; x<n; ++x) {
                    const unsigned intensity = 21+((x*13+y*17+seed)%10);
                    data.push_back(0x84100000u | (intensity<<11) | (intensity<<6) | intensity);
                    data.push_back(((x+y+seed)%11) ? 0x00000000u : 0xccccccccu);
                }
        }
        out.write(reinterpret_cast<const char *>(data.data()), data.size()*sizeof(data[0]));
        out.close();
        if (!out) throw std::runtime_error("cannot write route texture");
        return path;
    }
};

struct TraversalWorld {
    static constexpr unsigned districts=64, bodies=12288;
    static constexpr float speed=120.f;
    DistrictFiles files;
    jobs::JobSystem jobs{2};
    TextureStreamer stream;
    std::array<ResourceHandle,districts> textures{};
    std::vector<Entity> moving;
    std::vector<std::pair<Entity,math::Vec3>> rig;
    unsigned objects{}, triangles{}, importedTriangles{}, dynamicTriangles{};
    std::uint64_t measuredBytes{}, measuredReads{}, measuredPublishes{}, pageBytes{};

    template <class T>
    static std::vector<std::uint8_t> copy(const std::vector<T> &v) {
        std::vector<std::uint8_t> result(v.size()*sizeof(T));
        std::memcpy(result.data(), v.data(), result.size());
        return result;
    }
    static MeshRendererComponent upload(Renderer &renderer, const WorldModel &model, ResourceHandle material) {
        auto vb=renderer.create_buffer({model.vertices.size()*sizeof(PbrMeshVertex),
            sizeof(PbrMeshVertex),true,false,copy(model.vertices)});
        auto ib=renderer.create_buffer({model.indices.size()*4,4,false,true,copy(model.indices)});
        if (!vb || !ib) throw std::runtime_error("route mesh upload failed " + renderer.last_error());
        MeshRendererComponent mesh{vb,ib,material,std::uint32_t(model.indices.size())};
        for (const auto &v : model.vertices)
            mesh.boundsRadius=std::max(mesh.boundsRadius,math::Length(v.position)+.001f);
        return mesh;
    }
    TraversalWorld(World &world, Renderer &renderer, StandardRenderPipeline &pipeline,
                   PbrMaterialDesc paint, ResourceHandle surface, const std::filesystem::path &root)
        : stream(renderer, jobs, {64u<<20,4u<<20,4,2,8,60}) {
        auto &ecs=world.ecs();
        std::vector<MeshRendererComponent> sculptures;
        for (const char *name : {"blender_293_suzanne_subsurf_uv.obj","zbrush_polygroup_mess_0_obj.obj",
                                 "blender_293_instancing.obj","max2009_blob.obj",
                                 "maya_kenney_character_4.obj","max_cache_box_44.obj"}) {
            auto mesh=upload(renderer,landmark(root/name),surface);
            importedTriangles+=mesh.indexCount/3;
            sculptures.push_back(mesh);
        }
        WorldModel road;
        road.vertices={{{-256,0,-12},{0,0},{0,1,0}},{{-256,0,12},{0,4},{0,1,0}},
                       {{256,0,12},{64,4},{0,1,0}},{{256,0,-12},{64,0},{0,1,0}}};
        road.indices={0,1,2,0,2,3};
        auto pavement=upload(renderer,road,surface);
        for (unsigned i=0;i<districts;++i) {
            textures[i]=stream.add(files.write(i),40.f);
            if (!textures[i]) throw std::runtime_error("DDS mip tail: "+stream.last_error());
            paint.occlusionTexture=textures[i];
            paint.baseColorFactor={.28f+.06f*(i%4),.31f+.03f*(i%5),.36f+.04f*(i%3),1};
            const auto material=pipeline.create_material(renderer,paint);
            if (!material) throw std::runtime_error(pipeline.last_error());
            pavement.material=material;
            std::vector<StaticMeshInstance> instances;
            const auto place=[&](MeshRendererComponent mesh, float x, float y, float z) {
                instances.push_back({ecs.create(),mesh,math::Translation({x,y,z})});
                ++objects;
                triangles+=mesh.indexCount/3;
            };
            const float sign=i%2 ? -1.f : 1.f;
            place(pavement,0,-2,0);
            place(upload(renderer,building(1009u*i+13u),material),sign*26,-2,0);
            place(sculptures[i%sculptures.size()],-sign*13,-2,0);
            StaticMeshPageComponent page;
            page.detail=StaticMeshPage::build(std::move(instances));
            pageBytes+=page.detail->memory_bytes();
            page.origin={512.,0.,12.+24.*i};
            ecs.emplace<StaticMeshPageComponent>(ecs.create(),std::move(page));
        }
        WorldModel drone;
        drone.vertices={{{0,.36f,0},{.5f,0},{0,1,0}},{{0,-.26f,0},{.5f,1},{0,-1,0}}};
        for (unsigned i=0;i<6;++i) {
            float t=math::Pi*i/3, x=std::cos(t), z=std::sin(t);
            drone.vertices.push_back({{x*.54f,0,z*.72f},{.5f+.5f*x,.5f+.5f*z},{x,0,z}});
            const unsigned a=i+2,b=(i+1)%6+2;
            drone.indices.insert(drone.indices.end(),{0,b,a,1,a,b});
        }
        const auto body=upload(renderer,drone,surface);
        moving.resize(bodies);
        ecs.create_batch(ecs.store().archetype<TransformComponent,MeshRendererComponent>(),
                         moving.data(),bodies);
        for (Entity id : moving) ecs.get<MeshRendererComponent>(id)=body;
        dynamicTriangles=bodies*(body.indexCount/3);
        objects+=bodies;
        triangles+=dynamicTriangles;
    }

    void advance(World &world, math::Transform &camera, unsigned frame, bool measured) {
        const float seconds=frame/60.f;
        camera.position={512.f+2.f*std::sin(seconds*2),1.f,9.f+speed*seconds};
        auto &ecs=world.ecs();
        for (const auto &[entity,offset] : rig)
            ecs.get<TransformComponent>(entity).local.position=camera.position+offset;
        for (unsigned i=0;i<bodies;++i) {
            const float phase=seconds*(.7f+.13f*(i%11))+.23f*i;
            ecs.get<TransformComponent>(moving[i]).local.position={
                512.f+float(int(i*173u%307)-153)+5.f*std::sin(phase),
                1.f+.72f*(i%19)+2.f*std::cos(phase),
                float(i/8)+seconds*(i%2 ? 8.f : -9.f)+.25f*(i%7)};
        }
        for (unsigned i=0;i<districts;++i)
            if (!stream.request(textures[i],std::abs(camera.position.z-(12.f+24.f*i))))
                throw std::runtime_error("texture request failed");
        const auto old=stream.stats();
        stream.update();
        const auto &now=stream.stats();
        if (now.failures) throw std::runtime_error(stream.last_error());
        if (measured) {
            measuredBytes+=now.uploadedThisFrame;
            measuredReads+=now.bytesRead-old.bytesRead;
            measuredPublishes+=now.published-old.published;
        }
    }
};
} // namespace shinkou::render::bench
