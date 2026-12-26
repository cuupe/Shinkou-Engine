#include "shinkou/render/BuiltinRenderFeatures.h"
#include "shinkou/render/PbrRenderPipeline.h"
#include "shinkou/render/GraphicsSettings.h"
#include "shinkou/render/StaticMeshPage.h"
#include "shinkou/render/StandardRenderPipeline.h"
#include "shinkou/animation/AnimationStream.h"
#include <sstream>
#include <cstring>
#include <iostream>
#include <stdexcept>
#include <cmath>
#include <map>
#include <atomic>
#include <thread>
#include <fstream>

using namespace shinkou::render;
namespace {
void require(bool value,const std::string& message) { if (!value) throw std::runtime_error(message); }
std::vector<std::uint8_t> bytes(const void* data,std::size_t size) {
    std::vector<std::uint8_t> result(size); std::memcpy(result.data(),data,size); return result;
}
float half_float(std::uint16_t value) {
    const auto exponent=(value>>10)&31u, fraction=value&1023u;
    const float magnitude=exponent==0?std::ldexp(static_cast<float>(fraction),-24):
        exponent==31?std::numeric_limits<float>::infinity():std::ldexp(1.0f+fraction/1024.0f,static_cast<int>(exponent)-15);
    return value&0x8000u?-magnitude:magnitude;
}
void configuration_tests() {
    PipelineDesc pipeline;
    std::string error;
    require(validate_pipeline_state(pipeline,error),error);
    const auto legacy=resolve_vertex_layout(PipelineDesc{"legacy",1,2,0,true,true,false,true});
    require(legacy.bindings.front().stride==12,"legacy vertex layout changed");
    pipeline.vertexLayout.bindings={{0,12,false,1},{1,16,true,1}};
    pipeline.vertexLayout.attributes={{"POSITION",0,0,0,VertexFormat::Float3,0},{"COLOR",0,1,1,VertexFormat::Float4,0}};
    require(validate_pipeline_state(pipeline,error),error);
    const auto original=pipeline_state_key(pipeline);
    pipeline.depthStencilState=DepthStencilState{};
    pipeline.depthStencilState->depthCompare=CompareOp::Greater;
    require(original!=pipeline_state_key(pipeline),"depth state is absent from the pipeline cache key");
    pipeline.vertexLayout.attributes[1].offset=8;
    require(!validate_pipeline_state(pipeline,error),"out-of-stride vertex attribute accepted");
    pipeline.vertexLayout.attributes[1].offset=0;
    pipeline.vertexLayout.attributes[1].location=0;
    require(!validate_pipeline_state(pipeline,error),"duplicate vertex location accepted");
    GraphicsSettings graphics;
    require(parse_graphics_settings(R"({"antiAliasing":"taau","dynamicResolution":true,"minRenderScale":0.6,"targetGpuMs":12})",
                                    graphics, error) && graphics.pipeline.dynamicResolution.enabled &&
            graphics.pipeline.dynamicResolution.targetGpuMs == 12, "dynamic TAAU configuration");
    require(parse_graphics_settings(R"({"ssao":false})", graphics, error) &&
            !graphics.pipeline.ssao && !graphics.pipeline.ssr, "SSAO override left preset SSR on");
    require(parse_graphics_settings(R"({"quality":"low","ssr":true})", graphics, error) &&
            graphics.pipeline.ssao && graphics.pipeline.ssr, "SSR override did not enable SSAO");
    require(parse_graphics_settings(R"({"quality":"medium","dlss":"balanced","hdr":true,"contrast":1.2})",
                                    graphics, error), error);
    require(graphics.hdr && graphics.requests_dlss() && graphics.pipeline.dlss == DlssMode::Balanced &&
            !graphics.pipeline.ssr && graphics.pipeline.anisotropy == 4, "graphics preset or overrides");
    for (const auto *invalid : {R"({"frameLimit":-1})", R"({"quality":"bad"})", R"({"dlss":"5"})",
                               R"({"paperWhiteNits":400,"peakNits":200})", R"({"vsync":1})",
                               R"({"shadowCascades":1.5})", R"({"renderScale":0})", R"({"typo":true})",
                               R"({"ssao":false,"ssr":true})", R"({"targetGpuMs":0})",
                               R"({"dynamicResolution":true,"minRenderScale":0.8,"renderScale":0.7})",
                               R"({"dynamicResolution":true,"dlss":"quality"})",
                               R"({"dynamicResolution":true,"antiAliasing":"ssaa"})"})
        require(!parse_graphics_settings(invalid, graphics, error) && !error.empty() &&
                graphics.pipeline.dlss == DlssMode::Balanced, "invalid settings accepted or partially applied");
    Renderer nullRenderer;
    require(nullRenderer.initialize(),"null renderer init");
    RenderGraph invalid;
    invalid.add_pass("unknown",{{{999,ResourceKind::Texture2D},ResourceUsage::ShaderRead}},[](auto&,const auto&){});
    require(!nullRenderer.execute_graph(invalid),"execute_graph swallowed an error when no output pointer was passed");
    RenderGraph constants;
    BufferDesc first;first.size=16;first.stride=16;first.uniformBuffer=true;first.initialData.resize(16,1);
    auto second=first;second.initialData.assign(16,2);
    const auto a=constants.create_buffer(first),b=constants.create_buffer(second);
    constants.add_pass("first_constants",{{a,ResourceUsage::UniformBuffer}},[](auto&,const auto&){});
    constants.add_pass("second_constants",{{b,ResourceUsage::UniformBuffer}},[](auto&,const auto&){});
    require(constants.compile(&error),error);
    require(constants.physical_resource(a).id!=constants.physical_resource(b).id,"distinct initialized constant buffers were aliased");

    RenderGraph recorded;
    const auto submissionThread=std::this_thread::get_id();
    std::atomic<unsigned> workers{0};
    for (unsigned i=0;i<2;++i) {
        const auto index=recorded.add_pass("record_"+std::to_string(i),std::vector<ResourceAccess>{},
            [](auto&,const auto&) { throw std::runtime_error("legacy callback ran for a recorded pass"); });
        recorded.set_command_recorder(index,[&](auto& commands,const auto&) {
            if (std::this_thread::get_id()!=submissionThread) ++workers;
            commands.draw_sprite({});
        });
    }
    const auto beforeDraws=nullRenderer.stats().drawCalls;
    require(nullRenderer.execute_graph(recorded,&error),error);
    require(workers==2 && recorded.diagnostics().recordedPassCount==2 &&
        nullRenderer.stats().drawCalls-beforeDraws==2,"worker command packets did not reach backend submission");
    RenderGraph rejected;
    const auto rejectedPass=rejected.add_pass("invalid_commands",std::vector<ResourceAccess>{},{});
    rejected.set_command_recorder(rejectedPass,[](auto& commands,const auto&) {commands.bind_material({123,ResourceKind::Material});});
    const auto beforeFrames=nullRenderer.stats().frames;
    require(!nullRenderer.execute_graph(rejected,&error) && error.find("undeclared")!=std::string::npos &&
        nullRenderer.stats().frames==beforeFrames,"bad command recording reached native frame execution");
    rejected.set_command_recorder(rejectedPass,[](auto&,const auto&) {throw std::runtime_error("recording failure");});
    require(!nullRenderer.execute_graph(rejected,&error) && error.find("recording failure")!=std::string::npos,
        "worker recording failure was swallowed");
}

void image_pipeline(Renderer& renderer) {
    BuiltinRenderFeatures images;
    require(images.initialize(renderer),images.last_error());
    PbrMaterialLibrary materials;
    require(materials.initialize(renderer),materials.last_error());
    PbrMaterialDesc emissive;
    emissive.name="image_pipeline_hdr_seed";emissive.baseColorFactor={0,0,0,1};
    emissive.emissiveFactor={4,0.5f,0.1f};emissive.doubleSided=true;
    const auto seedMaterial=materials.create_material(renderer,emissive);
    require(static_cast<bool>(seedMaterial),materials.last_error());
    const PbrMeshVertex vertices[]{{{-1,-1,0},{0,1},{0,0,-1}},{{-1,3,0},{0,-1},{0,0,-1}},{{3,-1,0},{2,1},{0,0,-1}}};
    const std::uint32_t indices[]{0,1,2};
    const auto vb=renderer.create_buffer({sizeof(vertices),sizeof(PbrMeshVertex),true,false,bytes(vertices,sizeof(vertices))});
    const auto ib=renderer.create_buffer({sizeof(indices),4,false,true,bytes(indices,sizeof(indices))});
    std::vector<Renderer::PersistentResource> dependencies;
    for (const auto handle:{seedMaterial,vb,ib}) dependencies.push_back({handle,*renderer.resource_description(handle)});
    const auto nativeSeed=std::get<MaterialDesc>(*renderer.resource_description(seedMaterial));
    for (const auto& binding:nativeSeed.bindings)
        if (std::none_of(dependencies.begin(),dependencies.end(),[&](const auto& resource){return resource.handle.id==binding.resource.id;}))
            dependencies.push_back({binding.resource,*renderer.resource_description(binding.resource)});
    const bool canRead=renderer.capabilities().supportsTextureReadback;
    const bool canObserve=renderer.capabilities().supportsInPassTextureReadback;
    TextureDesc targetDescription;
    targetDescription.width=targetDescription.height=32; targetDescription.renderTarget=true;
    const auto target=renderer.create_texture(targetDescription);
    TemporalRenderHistory history;
    require(history.resize(renderer,32,32),"history allocation");
    const auto initialHistory=history.input();
    for (unsigned frame=0;frame<3;++frame) {
        renderer.begin_graph();
        auto& graph=renderer.graph();
        RenderFeatureGraphDesc description;
        description.capabilities=renderer.capabilities(); description.width=description.height=32;
        description.lighting.binning.mode=LightBinningMode::Tiles;
        description.presentTarget=target; description.presentDescription=targetDescription;
        description.historyValid=history.valid();
        description.featureRequests={
            {RenderFeature::DepthPrepass,false,true},{RenderFeature::CascadedShadows,false,false},
            {RenderFeature::ScreenSpaceAmbientOcclusion,false,true},{RenderFeature::ScreenSpaceReflections,false,true},
            {RenderFeature::TemporalAntiAliasing,false,true},{RenderFeature::Bloom,false,true},{RenderFeature::Exposure,false,true}};
        PostProcessStageDesc taa; history.configure(taa); description.postProcessStages.push_back(taa);
        // Depth dependencies are explicit: this pass clears depth to the far
        // plane, representing a scene with a constant HDR background.
        description.executors.push_back({RenderFeatureGraphStage::DepthPrepass,
            [](auto& backend,const auto&) { backend.set_viewport(0,0,32,32); },{},{}});
        RenderFeatureGraphExecutor opaque;
        opaque.stage=RenderFeatureGraphStage::Opaque;
        opaque.prepare=[seedMaterial,vb,ib,dependencies](auto& graph,const auto&) {
            RenderFeatureGraphCommands result;
            for (const auto& resource:dependencies) {
                graph.import_resource(resource.handle,resource.description);
                const auto* buffer=std::get_if<BufferDesc>(&resource.description);
                auto usage=buffer && buffer->uniformBuffer?ResourceUsage::UniformBuffer:ResourceUsage::ShaderRead;
                if (resource.handle.id==vb.id) usage=ResourceUsage::VertexBuffer;
                if (resource.handle.id==ib.id) usage=ResourceUsage::IndexBuffer;
                result.accesses.push_back({resource.handle,usage});
            }
            result.record=[=](auto& backend,const auto&) { backend.bind_material(seedMaterial); backend.draw_mesh({vb,ib,3}); };
            return result;
        };
        description.executors.push_back(opaque);
        require(images.install(description),"image programs install");
        std::map<RenderFeatureGraphStage,std::array<float,4>> observed;
        for (auto& executor:description.executors) {
            if (!canObserve || !executor.prepare || executor.stage==RenderFeatureGraphStage::Opaque) continue;
            const auto prepare=executor.prepare;
            executor.prepare=[prepare,&observed,stage=executor.stage](auto& graph,const auto& contract) {
                auto commands=prepare(graph,contract);
                if (contract.outputs.empty() || !commands.record) return commands;
                const auto output=contract.outputs.front();
                const auto record=commands.record;
                // The observer reads native results during the pass. Keep
                // this diagnostic callback on the submission thread.
                commands.recordCommands={};
                commands.record=[record,output,&observed,stage](auto& backend,const auto& context) {
                    record(backend,context);
                    TextureReadback readback;
                    TextureReadbackRequest request{output.handle}; request.width=request.height=1;
                    require(backend.read_texture(request,readback),"stage readback failed: "+backend.last_error());
                    std::array<float,4> pixel{};
                    if (std::get<TextureDesc>(output.description).format=="rgba16f") {
                        std::uint16_t halves[4];std::memcpy(halves,readback.data.data(),8);
                        for (unsigned i=0;i<4;++i) pixel[i]=half_float(halves[i]);
                    } else for (unsigned i=0;i<4;++i) pixel[i]=readback.data[i]/255.0f;
                    observed[stage]=pixel;
                };
                return commands;
            };
        }
        const auto plan=RenderFeatureGraphBuilder::build(graph,description);
        require(plan.valid && plan.executable,plan.error);
        require(plan.featurePlan.decision(RenderFeature::TemporalAntiAliasing)->enabled,"TAA was silently disabled");
        std::string error;
        if (!renderer.execute_graph(graph,&error)) throw std::runtime_error("native image pipeline: "+error);
        if (canRead) {
        TextureReadback readback;
        require(renderer.read_texture({target},readback),"pixel readback: "+renderer.last_error());
        const auto offset=(readback.height/2)*readback.rowPitch+(readback.width/2)*4;
        const auto red=readback.data[offset],green=readback.data[offset+1],blue=readback.data[offset+2];
        if (canObserve) {
        require(std::abs(observed.at(RenderFeatureGraphStage::SSAO)[0]-1.0f)<0.01f,"a planar surface must remain unoccluded");
        require(std::abs(observed.at(RenderFeatureGraphStage::Exposure)[0]-0.1481f)<0.005f,"automatic exposure used the wrong luminance/parameters");
        require(std::abs(observed.at(RenderFeatureGraphStage::Bloom)[0]-2.4f)<0.02f,"bloom threshold/intensity parameters were not applied");
        }
        require(red>green && green>blue && red>100 && blue>5,"HDR/effects/tone mapping did not reach final pixels: "+
            std::to_string(red)+","+std::to_string(green)+","+std::to_string(blue)+" frame="+std::to_string(frame));
        }
        require(graph.diagnostics().executedPassCount>=9,"image stages were not executed");
        if (!canObserve) require(graph.diagnostics().recordedPassCount>=7,"image command recording did not participate in execution");
        history.advance();
    }
    require(history.input().id!=initialHistory.id,"history did not ping-pong");
    require(renderer.stats().transientTextureReuses>0,"transient render targets were recreated on every frame");
    require(history.resize(renderer,16,16) && !history.valid(),"resize retained stale temporal feedback");
    history.release(renderer);
    images.release(renderer);
    materials.release(renderer);
}

void vertex_stream_pixels(Renderer& renderer) {
    ShaderDesc vertex;
    vertex.name="multi_stream_vertex";
    vertex.source="struct O { float4 p:SV_Position; float4 c:COLOR0; }; O main(float3 p:POSITION,float4 c:COLOR0) { O o; o.p=float4(p,1); o.c=c; return o; }";
    ShaderDesc fragment;
    fragment.stage=ShaderStage::Fragment; fragment.name="multi_stream_fragment";
    fragment.source="float4 main(float4 p:SV_Position,float4 c:COLOR0):SV_Target { return c; }";
    const auto vs=renderer.create_shader(vertex),ps=renderer.create_shader(fragment);
    PipelineDesc pipeline;
    pipeline.name="multi_stream_test"; pipeline.vertexShader=vs.id; pipeline.fragmentShader=ps.id;
    pipeline.depthFormat="none"; pipeline.depthTest=pipeline.depthWrite=false; pipeline.cullMode="none";
    pipeline.vertexLayout.bindings={{0,12,false,1},{1,16,true,1}};
    pipeline.vertexLayout.attributes={{"POSITION",0,0,0,VertexFormat::Float3,0},{"COLOR",0,1,1,VertexFormat::Float4,0}};
    const auto program=renderer.create_pipeline(pipeline);
    require(vs && ps && program,"custom vertex pipeline: "+renderer.last_error());
    auto other=pipeline;
    other.depthStencilState=DepthStencilState{}; other.depthStencilState->depthCompare=CompareOp::Greater;
    const auto different=renderer.create_pipeline(other);
    require(different.id!=program.id,"distinct custom PSO states aliased in cache");
    const float positions[]{-1,-1,0, -1,3,0, 3,-1,0};
    const float colors[]{1,0,0,1, 0,1,0,1};
    const std::uint32_t indices[]{0,1,2};
    const auto vb=renderer.create_buffer({sizeof(positions),12,true,false,bytes(positions,sizeof(positions))});
    const auto instances=renderer.create_buffer({sizeof(colors),16,true,false,bytes(colors,sizeof(colors))});
    const auto ib=renderer.create_buffer({sizeof(indices),4,false,true,bytes(indices,sizeof(indices))});
    TextureDesc output; output.width=output.height=16; output.renderTarget=true;
    const auto target=renderer.create_texture(output);
    renderer.begin_graph();
    auto& graph=renderer.graph();
    for (const auto resource:{vb,instances,ib,program,target}) graph.import_resource(resource,*renderer.resource_description(resource));
    const auto material=graph.create_material({"multi_stream",program,{}});
    graph.add_pass("custom_vertex_draw",{{target,ResourceUsage::ColorAttachment},{vb,ResourceUsage::VertexBuffer},
        {instances,ResourceUsage::VertexBuffer},{ib,ResourceUsage::IndexBuffer},{material,ResourceUsage::ShaderRead}},
        [=](auto& backend,const auto&) {
            backend.bind_material(material);
            MeshDraw draw{vb,ib,3}; draw.vertexBindings={{vb,0,0},{instances,1,0}}; draw.firstInstance=1;
            backend.draw_mesh(draw);
        });
    std::string error;
    if (!renderer.execute_graph(graph,&error)) throw std::runtime_error("custom vertex draw: "+error);
    TextureReadback readback;
    require(renderer.read_texture({target},readback),renderer.last_error());
    const auto center=8*readback.rowPitch+8*4;
    require(readback.data[center]<5 && readback.data[center+1]>250 && readback.data[center+2]<5,
        "custom stream or first-instance vertex fetch did not reach final pixels");
}

void pbr_material_pixels(Renderer& renderer) {
    PbrMaterialLibrary materials;
    require(materials.initialize(renderer),materials.last_error());
    PbrMaterialDesc description;
    description.name="pbr_emissive_reference";description.baseColorFactor={0,0,0,1};
    description.emissiveFactor={4,0.5f,0.1f};description.doubleSided=true;
    const auto material=materials.create_material(renderer,description);
    require(static_cast<bool>(material),materials.last_error());
    const PbrMeshVertex vertices[]{{{-1,-1,0},{0,1},{0,0,-1}},{{-1,3,0},{0,-1},{0,0,-1}},{{3,-1,0},{2,1},{0,0,-1}}};
    const std::uint32_t indices[]{0,1,2};
    const auto vb=renderer.create_buffer({sizeof(vertices),sizeof(PbrMeshVertex),true,false,bytes(vertices,sizeof(vertices))});
    const auto ib=renderer.create_buffer({sizeof(indices),4,false,true,bytes(indices,sizeof(indices))});
    TextureDesc output;output.width=output.height=16;output.renderTarget=true;output.format="rgba16f";output.hdr=true;
    const auto target=renderer.create_texture(output);
    auto depthDescription=output;depthDescription.format="d24s8";depthDescription.hdr=false;depthDescription.renderTarget=false;
    const auto depth=renderer.create_depth_stencil(depthDescription);
    renderer.begin_graph();auto& graph=renderer.graph();
    for (const auto handle:{material,vb,ib,target,depth}) graph.import_resource(handle,*renderer.resource_description(handle));
    const auto& nativeMaterial=std::get<MaterialDesc>(*renderer.resource_description(material));
    std::vector<ResourceAccess> accesses{{material,ResourceUsage::ShaderRead},{vb,ResourceUsage::VertexBuffer}};
    for (const auto& binding:nativeMaterial.bindings) {
        graph.import_resource(binding.resource,*renderer.resource_description(binding.resource));
        if (std::none_of(accesses.begin(),accesses.end(),[&](const auto& value){return value.resource.id==binding.resource.id;}))
            accesses.push_back({binding.resource,binding.type==DescriptorType::UniformBuffer?ResourceUsage::UniformBuffer:ResourceUsage::ShaderRead});
    }
    auto direct = accesses;
    direct.push_back({ib, ResourceUsage::IndexBuffer});
    direct.push_back({target, ResourceUsage::ColorAttachment});
    direct.push_back({depth, ResourceUsage::DepthStencil});
    graph.add_pass("pbr_reference",std::move(direct),[=](auto& backend,const auto&) {
        backend.bind_material(material);backend.draw_mesh({vb,ib,3});
    });

    // The first three indices form a degenerate triangle. Only firstIndex=1
    // in units of 16-bit elements can cover the independent, cleared target.
    const std::uint16_t indices16[]{0, 0, 1, 2};
    const std::uint32_t command[]{3, 1, 1, 0, 0};
    const auto ib16 = graph.create_buffer({sizeof(indices16), sizeof(indices16[0]), false, true,
                                           bytes(indices16, sizeof(indices16))});
    const auto args = graph.create_buffer({sizeof(command), sizeof(command), false, false,
                                           bytes(command, sizeof(command)), true});
    const auto indirectTarget = renderer.create_texture(output);
    require(static_cast<bool>(indirectTarget), renderer.last_error());
    graph.import_texture(indirectTarget, output);
    accesses.push_back({ib16, ResourceUsage::IndexBuffer});
    accesses.push_back({args, ResourceUsage::IndirectArguments});
    accesses.push_back({indirectTarget, ResourceUsage::ColorAttachment});
    accesses.push_back({graph.create_depth_stencil(depthDescription), ResourceUsage::DepthStencil});
    graph.add_pass("pbr_indirect_uint16", std::move(accesses), [=](auto &backend, const auto &) {
        backend.bind_material(material);
        backend.draw_mesh_indirect({vb, ib16, args, 1});
    });
    const auto beforeIndirect = renderer.stats().indirectDrawCalls;
    std::string error;
    if (!renderer.execute_graph(graph,&error)) throw std::runtime_error("PBR material rendering failed: "+error);
    require(renderer.stats().indirectDrawCalls == beforeIndirect + 1, "missing indexed indirect draw");
    for (auto image : {target, indirectTarget}) {
        TextureReadback readback;
        TextureReadbackRequest request{image};
        request.x = request.y = 8;
        request.width = request.height = 1;
        require(renderer.read_texture(request, readback), renderer.last_error());
        std::uint16_t pixel[4];
        std::memcpy(pixel, readback.data.data(), sizeof(pixel));
        require(std::abs(half_float(pixel[0]) - 4) < .01f &&
                std::abs(half_float(pixel[1]) - .5f) < .01f &&
                std::abs(half_float(pixel[2]) - .1f) < .01f,
                image.id == target.id ? "PBR emissive did not preserve HDR radiance"
                                      : "16-bit indexed indirect draw produced incorrect HDR pixels");
    }
    materials.release(renderer);
    for (auto handle : {vb, ib, target, depth, indirectTarget})
        renderer.destroy_resource(handle);
}

void shadowed_scene(Renderer& renderer) {
    PbrMaterialLibrary materials;
    require(materials.initialize(renderer),materials.last_error());
    PbrMaterialDesc description;description.name="shadow_receiver";description.doubleSided=true;
    const auto material=materials.create_material(renderer,description);
    require(static_cast<bool>(material),materials.last_error());
    const PbrMeshVertex vertices[]{{{-1,-1,0},{0,1},{0,0,-1}},{{-1,1,0},{0,0},{0,0,-1}},
        {{1,1,0},{1,0},{0,0,-1}},{{1,-1,0},{1,1},{0,0,-1}}};
    const std::uint32_t indices[]{0,1,2,0,2,3};
    const auto vb=renderer.create_buffer({sizeof(vertices),sizeof(PbrMeshVertex),true,false,bytes(vertices,sizeof(vertices))});
    const auto ib=renderer.create_buffer({sizeof(indices),4,false,true,bytes(indices,sizeof(indices))});
    shinkou::World world;
    const auto camera=world.ecs().create();
    TransformComponent cameraTransform;cameraTransform.local.position={0,0,-5};
    world.ecs().emplace<TransformComponent>(camera,cameraTransform);
    CameraComponent cameraDescription;cameraDescription.nearPlane=0.1f;cameraDescription.farPlane=20;
    world.ecs().emplace<CameraComponent>(camera,cameraDescription);
    const auto lightEntity=world.ecs().create();
    TransformComponent lightTransform;lightTransform.local.rotation=shinkou::math::FromAxisAngle({0,1,0},shinkou::math::Pi/4);
    world.ecs().emplace<TransformComponent>(lightEntity,lightTransform);
    LightComponent light;light.intensity=3;light.castsShadow=true;
    world.ecs().emplace<LightComponent>(lightEntity,light);
    for (unsigned index=0;index<3;++index) {
        const auto entity=world.ecs().create();
        TransformComponent transform;
        if (index==0) transform.local.scale={2,2,1};
        else if (index==1) { transform.local.position={-0.5f,0,-1};transform.local.scale={0.35f,0.35f,1}; }
        else transform.local.position={100,0,0}; // Must remain available as a shadow caster.
        world.ecs().emplace<TransformComponent>(entity,transform);
        world.ecs().emplace<MeshRendererComponent>(entity,MeshRendererComponent{vb,ib,material,6});
    }
    RenderScene scene;scene.extract(world,renderer,1);
    require(scene.shadow_meshes().size()==3 && scene.meshes().size()==2,"camera culling removed off-screen shadow casters");
    TextureDesc color;color.width=color.height=64;color.format="rgba16f";color.hdr=true;color.renderTarget=true;
    const auto target=renderer.create_texture(color);
    TextureDesc depth;color.initialData.clear();depth.width=depth.height=64;depth.format="d24s8";
    const auto depthTarget=renderer.create_depth_stencil(depth);
    TextureDesc atlas=depth;atlas.width=atlas.height=512;
    const auto shadowTarget=renderer.create_depth_stencil(atlas);
    ShadowSettings settings;settings.atlasSize=512;settings.cascadeCount=2;settings.maxDistance=10;
    ForwardRenderer forward;
    std::vector<float> reference;
    for (unsigned frame=0;frame<3;++frame) {
        renderer.begin_graph();
        if (frame==1) forward.build_shadows(renderer,scene,settings,materials.shadow_pipeline(),shadowTarget,atlas);
        forward.build(renderer,scene,target,color,depthTarget,depth);
        std::string error;
        if (!renderer.execute_graph(renderer.graph(),&error)) throw std::runtime_error("shadow scene execution: "+error);
        if (!renderer.capabilities().supportsTextureReadback) continue;
        TextureReadback image;require(renderer.read_texture({target},image),renderer.last_error());
        std::vector<float> pixels;
        for (unsigned y=0;y<64;++y) for (unsigned x=0;x<64;++x) {
            std::uint16_t red;std::memcpy(&red,image.data.data()+y*image.rowPitch+x*8,2);pixels.push_back(half_float(red));
        }
        if (frame==0) reference=pixels;
        else if (frame==1) {
            unsigned shadowed=0;
            for (std::size_t i=0;i<pixels.size();++i) if (reference[i]>0.1f && pixels[i]<reference[i]*0.75f) ++shadowed;
            require(shadowed>10,"cascade atlas/PCF did not affect PBR pixels: "+std::to_string(shadowed));
        } else {
            for (std::size_t i=0;i<pixels.size();++i)
                require(std::abs(reference[i]-pixels[i])<0.01f,"previous frame shadow resources leaked across graph reset");
        }
    }
    materials.release(renderer);
}

void shadow_reuse(Renderer &renderer) {
    StandardRenderPipeline pipeline;
    StandardRenderPipelineDesc settings;
    settings.width=settings.height=64;
    settings.presentationFormat="rgba8";
    settings.ssao=settings.ssr=settings.taa=settings.temporalJitter=settings.bloom=settings.exposure=false;
    settings.shadows.cascadeCount=1;
    settings.shadows.atlasSize=256;
    settings.shadows.focusRadius=4;
    require(pipeline.initialize(renderer,settings),pipeline.last_error());
    TextureDesc texture;
    texture.initialData={255,255,255,255};
    const auto mask=renderer.create_texture(texture);
    PbrMaterialDesc material;
    material.doubleSided=true;
    const auto receiver=pipeline.create_material(renderer,material);
    material.alphaTest=true;
    material.baseColorTexture=mask;
    const auto cutout=pipeline.create_material(renderer,material);
    const PbrMeshVertex vertices[]{{{-1,-1,0},{0,1},{0,0,-1}},{{-1,1,0},{0,0},{0,0,-1}},
        {{1,1,0},{1,0},{0,0,-1}},{{1,-1,0},{1,1},{0,0,-1}}};
    const std::uint32_t indices[]{0,1,2,0,2,3};
    const auto vb=renderer.create_buffer({sizeof(vertices),sizeof(PbrMeshVertex),true,false,bytes(vertices,sizeof(vertices))});
    const auto ib=renderer.create_buffer({sizeof(indices),4,false,true,bytes(indices,sizeof(indices))});
    TextureDesc output;
    output.width=output.height=64;
    output.renderTarget=true;
    const auto target=renderer.create_texture(output);
    require(mask && receiver && cutout && vb && ib && target,"static shadow resources");
    shinkou::World world;
    auto &ecs=world.ecs();
    const auto light=ecs.create();
    TransformComponent sun;
    sun.local.rotation=shinkou::math::FromAxisAngle({0,1,0},shinkou::math::Pi/4);
    ecs.emplace<TransformComponent>(light,sun);
    LightComponent source;
    source.intensity=3;
    source.castsShadow=true;
    ecs.emplace<LightComponent>(light,source);
    const auto blocker=ecs.create();
    TransformComponent caster;
    // Fully off camera, the diagonal sun still projects this quad onto the floor.
    caster.local.position={-1.9f,0,-1.7f};
    caster.local.scale={.35f,.35f,1};
    ecs.emplace<TransformComponent>(blocker,caster);
    ecs.emplace<MeshRendererComponent>(blocker,MeshRendererComponent{vb,ib,cutout,6});
    const auto floor=ecs.create();
    TransformComponent ground;
    ground.local.scale={2,2,1};
    ecs.emplace<TransformComponent>(floor,ground);
    ecs.emplace<MeshRendererComponent>(floor,MeshRendererComponent{vb,ib,receiver,6});
    CameraComponent lens;
    lens.orthographic=true;
    lens.orthographicSize=2;
    lens.nearPlane=.1f;
    lens.farPlane=20;
    shinkou::math::Transform camera;
    camera.position.z=-5;
    ResourceHandle atlas;
    unsigned frame=0;
    std::string error;
    const auto render=[&](bool reuse, bool submit=true, unsigned tiles=1, bool cacheable=true) {
        const auto view=make_render_view(lens,camera,1);
        renderer.begin_graph();
        require(pipeline.build_world(renderer,world,target,1.f/60,&view),pipeline.last_error());
        const auto stats=pipeline.shadow_reuse_stats();
        require(stats.cacheable==cacheable && stats.reused==reuse && stats.tiles==tiles,
                "unexpected atlas reuse on frame "+std::to_string(++frame));
        for (const auto &res : pipeline.last_plan().resources)
            if (res.name=="shadow_atlas") atlas=res.handle;
        unsigned writes=0, reads=0;
        for (const auto &p : renderer.graph().passes())
            for (const auto &access : p.accesses) if (access.resource.id==atlas.id) {
                writes+=access.usage==ResourceUsage::DepthStencil;
                reads+=access.usage==ResourceUsage::ShaderRead;
            }
        require(atlas && writes==(reuse?0:std::max(1u,tiles)) && (reads || !tiles),
                "unexpected depth writes or missing atlas sampling");
        bool fresh=false;
        for (const auto &node : renderer.graph().resources()) {
            const auto *data=std::get_if<BufferDesc>(&node.description);
            if (!data || data->initialData.size()!=sizeof(ShadowFrameData)) continue;
            ShadowFrameData uniforms;
            std::memcpy(&uniforms,data->initialData.data(),sizeof(uniforms));
            fresh|=uniforms.cameraPosition.x==camera.position.x &&
                   uniforms.cameraPosition.z==camera.position.z && uniforms.cameraForward.w==float(tiles);
        }
        require(!tiles || fresh,"stale shadow sampling parameters");
        const auto before=renderer.last_gpu_write(atlas);
        require(renderer.execute_graph(renderer.graph(),&error),error);
        pipeline.complete_frame(submit);
        require((renderer.last_gpu_write(atlas)==before)==reuse,"untracked atlas write");
    };
    const auto read=[&] {
        TextureReadback image;
        require(renderer.read_texture({pipeline.scene_color()},image),renderer.last_error());
        return image;
    };
    const bool readback=renderer.capabilities().supportsTextureReadback;
    render(false);
    TextureReadback first;
    if (readback) first=read();
    render(true);
    if (readback) {
        const auto cached=read();
        for (unsigned y=0;y<64;++y)
            require(!std::memcmp(first.data.data()+y*first.rowPitch,cached.data.data()+y*cached.rowPitch,64*8),
                    "cached shadows changed HDR pixels");
    }
    require(renderer.update_texture({mask,0,0,1,1,4,{255,255,255,0}}),renderer.last_error());
    render(false);
    if (readback) {
        const auto clear=read();
        unsigned brightened=0;
        for (unsigned y=0;y<64;++y) for (unsigned x=0;x<64;++x) {
            std::uint16_t a,b;
            std::memcpy(&a,first.data.data()+y*first.rowPitch+x*8,2);
            std::memcpy(&b,clear.data.data()+y*clear.rowPitch+x*8,2);
            brightened+=half_float(b)>half_float(a)+.1f;
        }
        require(brightened>10,"off-screen cutout update did not remove the shadow");
    }
    camera.position.x=.125f;
    render(true);
    renderer.begin_graph();
    renderer.graph().import_resource(atlas,*renderer.resource_description(atlas));
    renderer.graph().add_pass("overwrite_shadow",{{atlas,ResourceUsage::DepthStencil}},{});
    require(renderer.execute_graph(renderer.graph(),&error),error);
    render(false);
    render(true,false);
    render(false);
    ecs.get<TransformComponent>(blocker).local.position.x-=.1f;
    render(false,false);
    render(false);
    require(renderer.update_buffer({vb,0,bytes(vertices,sizeof(vertices))}),renderer.last_error());
    render(false);
    require(renderer.update_buffer({ib,0,bytes(indices,sizeof(indices))}),renderer.last_error());
    render(false);
    auto desc=std::get<MaterialDesc>(*renderer.resource_description(cutout));
    desc.name+="_updated";
    require(renderer.update_material(cutout,desc),renderer.last_error());
    render(false);
    for (const auto &binding : desc.bindings) if (!binding.space && binding.slot==4) {
        const auto params=std::get<BufferDesc>(*renderer.resource_description(binding.resource));
        require(renderer.update_buffer({binding.resource,0,params.initialData}),renderer.last_error());
        render(false);
    }
    ecs.get<LightComponent>(light).castsShadow=false;
    render(false,true,0,false);
    ecs.get<LightComponent>(light).castsShadow=true;
    render(false);
    ecs.get<LightComponent>(light).type=LightType::Point;
    ecs.get<TransformComponent>(light).local.position.z=-2;
    render(false,true,6);
    render(true,true,6);
    ecs.emplace<DeformedMeshHistory>(blocker,DeformedMeshHistory{vb});
    render(false,true,6,false);
    render(false,true,6,false);
    pipeline.release(renderer);
    require(!pipeline.shadow_reuse_stats().cacheable,"shadow cache survived release");
    for (const auto resource : {vb,ib,target,mask}) renderer.destroy_resource(resource);
}

void standard_pipeline_lifecycle(Renderer& renderer) {
    StandardRenderPipeline pipeline;
    StandardRenderPipelineDesc description;
    description.width=description.height=16;description.presentationFormat="rgba8";description.shadows.enabled=false;
    description.ssao=description.ssr=description.taa=description.bloom=description.exposure=false;
    if (!pipeline.initialize(renderer,description)) throw std::runtime_error(pipeline.last_error());
    require(!pipeline.motion_vectors(), "unused motion target allocated");
    TextureDesc targetDescription;targetDescription.width=targetDescription.height=16;targetDescription.renderTarget=true;
    const auto target=renderer.create_texture(targetDescription);
    shinkou::World world;RenderScene scene;scene.extract(world,renderer,1);
    renderer.begin_graph();
    if (!pipeline.build(renderer,scene,target)) throw std::runtime_error(pipeline.last_error());
    const auto passCount=renderer.graph().passes().size();
    require(!pipeline.build(renderer,scene,target) && renderer.graph().passes().size()==passCount,"pending standard frame was silently overwritten");
    require(!pipeline.resize(renderer,32,32),"resize invalidated a pending graph");
    std::string error;
    if (!renderer.execute_graph(renderer.graph(),&error)) throw std::runtime_error("standard empty scene: "+error);
    pipeline.complete_frame(true);
    require(renderer.graph().diagnostics().recordedPassCount==3,"standard pipeline did not record depth and image commands");
    const auto original=pipeline.scene_color();
    using Stage = RenderFeatureGraphStage;
    require(pipeline.set_stages({{"scene",Stage::Opaque},{"velocity",Stage::MotionVectors},
                                 {"display",Stage::ToneMap},{"screen",Stage::Present}}),pipeline.last_error());
    renderer.begin_graph();
    require(pipeline.build(renderer,scene,target),pipeline.last_error());
    const auto velocity = pipeline.motion_vectors();
    require(velocity && pipeline.scene_color().id==original.id,"stage switch did not reuse scene color");
    pipeline.complete_frame(false);
    require(pipeline.set_stages({}),pipeline.last_error());
    renderer.begin_graph();
    require(pipeline.build(renderer,scene,target),pipeline.last_error());
    require(!pipeline.motion_vectors() && !renderer.resource_description(velocity),"unused motion target retained");
    pipeline.complete_frame(false);
    // Exercise build_world itself. An image effect must not pull a page
    // behind the camera into the caster list or bypass page-level rejection.
    const PbrMeshVertex vertices[3]{};
    const std::uint32_t indices[]{0, 1, 2};
    const auto vb = renderer.create_buffer({sizeof(vertices), sizeof(PbrMeshVertex), true, false,
                                            bytes(vertices, sizeof(vertices))});
    const auto ib = renderer.create_buffer({sizeof(indices), 4, false, true, bytes(indices, sizeof(indices))});
    const auto material = pipeline.create_material(renderer, PbrMaterialDesc{});
    require(vb && ib && material, "custom stage test resources");
    StaticMeshPageComponent page;
    page.origin = {0, 0, -10};
    page.detail = StaticMeshPage::build({{world.ecs().create(), {vb, ib, material, 3}}});
    world.ecs().emplace<StaticMeshPageComponent>(world.ecs().create(), page);
    const auto camera = make_render_view({}, {}, 1);
    const auto checkExtraction = [&](SceneRequirement need, bool full) {
        RenderPipelineStage effect{"filter", Stage::Custom};
        effect.sceneRequirement = need;
        RenderFeatureGraphExecutor filter;
        filter.stage = Stage::Custom;
        filter.name = "filter";
        bool executed = false;
        filter.record = [&](IRenderBackend &, const RenderPassContext &) { executed = true; };
        require(pipeline.set_stages({{"scene", Stage::Opaque}, effect, {"display", Stage::ToneMap},
                                     {"screen", Stage::Present}}, {filter}), pipeline.last_error());
        renderer.begin_graph();
        require(pipeline.build_world(renderer, world, target, 1.f / 60.f, &camera), pipeline.last_error());
        const auto &visible = pipeline.world_scene();
        require(visible.meshes().empty() && visible.stats().staticCandidates == unsigned(full) &&
                    visible.stats().rejectedPages == unsigned(!full) &&
                    visible.shadow_meshes().size() == unsigned(full),
                "custom stage selected the wrong extraction scope");
        const bool done = renderer.execute_graph(renderer.graph(), &error);
        pipeline.complete_frame(done);
        require(done && executed, "custom stage did not execute: " + error);
    };
    checkExtraction(SceneRequirement::Automatic, false);
    checkExtraction(SceneRequirement::Full, true);
    checkExtraction(SceneRequirement::Images, false);
    require(pipeline.set_stages({}), pipeline.last_error());
    renderer.destroy_resource(vb);
    renderer.destroy_resource(ib);
    require(!pipeline.resize(renderer,0,32) && pipeline.scene_color().id==original.id,"failed resize discarded working targets");
    require(pipeline.resize(renderer,32,32) && pipeline.scene_color().id!=original.id,"standard targets did not resize");
    const auto resized=pipeline.scene_color();
    pipeline.release(renderer);
    require(renderer.resource_description(resized)==nullptr,"standard pipeline release retained owned targets");
    renderer.destroy_resource(target);
}

std::array<float,4> hdr_pixel(Renderer& renderer,ResourceHandle texture,unsigned x=0,unsigned y=0) {
    TextureReadback image;TextureReadbackRequest request{texture};request.x=x;request.y=y;request.width=request.height=1;
    require(renderer.read_texture(request,image),"HDR readback: "+renderer.last_error());
    std::uint16_t values[4];std::memcpy(values,image.data.data(),8);
    return {half_float(values[0]),half_float(values[1]),half_float(values[2]),half_float(values[3])};
}
std::vector<std::uint8_t> half_pixels(unsigned size,std::array<std::uint16_t,4> pixel) {
    std::vector<std::uint8_t> result(size*size*8);
    for (unsigned i=0;i<size*size;++i) std::memcpy(result.data()+i*8,pixel.data(),8);
    return result;
}
// A page contains 256 distinct object matrices. Exercise its first and last
// ranges, page rollover and a material switch with another frame still queued.
void queued_object_pixels(Renderer &renderer, bool instanced) {
    PbrMaterialLibrary library;
    require(library.initialize(renderer), library.last_error());
    PbrMaterialDesc desc;
    desc.doubleSided = true;
    desc.baseColorFactor = {0, 0, 0, 1};
    desc.emissiveFactor = {2, 0, 0};
    desc.instanced = instanced;
    const auto red = library.create_material(renderer, desc);
    desc.instanced = false; // End the instance run with a conventional uniform page.
    desc.emissiveFactor = {0, 2, 0};
    const auto green = library.create_material(renderer, desc);
    require(red && green, library.last_error());
    const PbrMeshVertex vertices[]{{{-.16f,-.6f,0},{0,1},{0,0,-1}},
                                   {{0,.6f,0},{.5f,0},{0,0,-1}},
                                   {{.16f,-.6f,0},{1,1},{0,0,-1}}};
    const std::uint16_t indices[]{0, 0, 1, 2};
    const auto vb = renderer.create_buffer({sizeof(vertices),sizeof(PbrMeshVertex),true,false,
                                             bytes(vertices,sizeof(vertices))});
    const auto ib = renderer.create_buffer({sizeof(indices),sizeof(indices[0]),false,true,bytes(indices,sizeof(indices))});
    require(vb && ib, renderer.last_error());
    const TextureDesc color{64, 32, 1, 1, "rgba16f", true};
    const TextureDesc z{64, 32, 1, 1, "d24s8"};
    const ResourceHandle targets[]{renderer.create_texture(color), renderer.create_texture(color)};
    const auto velocity = renderer.create_texture(color);
    MotionVectorRenderer motion;
    PreviousObjectTransforms previous;
    require(motion.initialize(renderer), motion.last_error());
    const auto depth = renderer.create_depth_stencil(z);
    shinkou::World world;
    auto &ecs = world.ecs();
    std::vector<shinkou::Entity> entities;
    for (unsigned i = 0; i < 258; ++i) {
        const auto entity = ecs.create();
        entities.push_back(entity);
        TransformComponent pose;
        pose.local.position = {5.f + float(i), 0, .5f};
        ecs.emplace<TransformComponent>(entity, pose);
        MeshRendererComponent mesh{vb, ib, i < 257 ? red : green, 3};
        mesh.firstIndex = 1;
        ecs.emplace<MeshRendererComponent>(entity, mesh);
    }
    ForwardRenderer forward;
    RenderScene scene;
    for (unsigned frame = 0; frame < 8; ++frame) {
        const unsigned slot = frame % 2;
        const unsigned visible[]{0, 255, 256, 257};
        for (unsigned i = 0; i < 4; ++i)
            ecs.get<TransformComponent>(entities[visible[i]]).local.position.x =
                -.75f + .5f * float(slot ? 3 - i : i);
        renderer.begin_graph();
        scene.extract(world, renderer);
        auto &graph = renderer.graph();
        forward.build_depth(renderer, graph, scene, scene.view(), library.shadow_pipeline(), depth, z, &library);
        forward.build(renderer, scene, targets[slot], color, depth, z, {}, &graph, nullptr, true);
        require(graph.passes().size() == 2, "forward material batches split the render target");
        graph.import_texture(velocity, color);
        if (instanced && frame == 7)
            previous.erase(entities[255]);
        require(motion.record(renderer, graph, scene, scene.view(), scene.view().viewProjection,
                              previous, frame != 0, velocity, depth), motion.last_error());
        for (const auto &mesh : scene.meshes())
            previous[mesh.entity] = mesh.transform;
        std::string error;
        require(renderer.execute_graph(graph, &error), error);
        const unsigned expected = instanced ? 2 : 258;
        require(graph.pass_timings().size() == 4 && graph.pass_timings()[0].drawCalls == expected &&
                graph.pass_timings()[1].drawCalls == expected && graph.pass_timings()[3].drawCalls == expected,
                "missing depth, surface or motion draws");
    }
    for (unsigned slot = 0; slot < 2; ++slot)
        for (unsigned x = 0; x < 4; ++x) {
            const auto pixel = hdr_pixel(renderer, targets[slot], 8 + x * 16, 16);
            const unsigned channel = x == (slot ? 0u : 3u) ? 1u : 0u;
            require(std::abs(pixel[channel] - 2.f) < .01f && pixel[1 - channel] < .01f,
                    "queued 16-bit indexed draw used the wrong object matrix, material or index range");
            if (slot == 1) {
                const auto v = hdr_pixel(renderer, velocity, 8 + x * 16, 16);
                if (instanced && x == 2)
                    require(v[3] == 0 && v[0] == 0, "a new instance inherited another object's motion");
                else
                    require(v[3] > .5f && std::abs(v[0] - (.75f - .5f * float(x))) < .002f,
                            "queued object motion history used the wrong range");
            }
        }
    forward.release(renderer);
    motion.release(renderer);
    library.release(renderer);
    for (auto handle : {vb, ib, targets[0], targets[1], depth, velocity})
        renderer.destroy_resource(handle);
}

void display_and_scaling(Renderer &renderer, bool dlss, AntiAliasing provider) {
    const bool external = provider != AntiAliasing::Default;
    const bool upscale = dlss || external;
    StandardRenderPipeline pipeline;
    auto settings = quality_preset(QualityPreset::Low);
    settings.width = 640;
    settings.height = 360;
    settings.renderScale = 0.5f;
    settings.offscreenEncoding = DisplayEncoding::ScRGB;
    settings.dlss = dlss ? DlssMode::Quality : DlssMode::DLSS5Reserved;
    settings.antiAliasing.mode = provider;
    settings.antiAliasing.allowFallback = !external;
    settings.sky.enabled = true;
    settings.sky.zenith = settings.sky.horizon = settings.sky.ground = {1, 2, 4};
    settings.exposure = false;
    settings.display.paperWhiteNits = 160;
    settings.display.peakNits = 800;
    if (!pipeline.initialize(renderer, settings))
        throw std::runtime_error(pipeline.last_error());
    require(pipeline.dlss_active() == dlss, "unexpected DLSS activation or NGX resolution failure");
    if (external)
        require(pipeline.anti_aliasing().active == provider, "provider silently fell back");
    require(upscale ? pipeline.render_width() < settings.width :
                   pipeline.render_width() == 320 && pipeline.render_height() == 180,
            "scene resolution was not scaled");
    TextureDesc targetDesc;
    targetDesc.width = settings.width;
    targetDesc.height = settings.height;
    targetDesc.hdr = targetDesc.renderTarget = true;
    targetDesc.format = "rgba16f";
    const auto target = renderer.create_texture(targetDesc);
    shinkou::World world;
    RenderScene scene;
    scene.extract(world, renderer, 16.f / 9);
    for (int i = 0; i < 3; ++i) {
        renderer.begin_graph();
        if (i == 2)
            pipeline.invalidate_history();
        if (!pipeline.build(renderer, scene, target))
            throw std::runtime_error(pipeline.last_error());
        bool hasDlss = false, hasTaa = false, hasUpscaler = false;
        for (const auto &pass : pipeline.last_plan().passes) {
            hasUpscaler |= pass.enabled && pass.stage == RenderFeatureGraphStage::Upscale;
            hasDlss |= pass.enabled && pass.stage == RenderFeatureGraphStage::Dlss;
            hasTaa |= pass.enabled && pass.stage == RenderFeatureGraphStage::TAA;
        }
        require(hasDlss == dlss && hasTaa != upscale && hasUpscaler == external, "incorrect temporal stage selection");
        std::string error;
        if (!renderer.execute_graph(renderer.graph(), &error))
            throw std::runtime_error("scaled scRGB frame: " + error);
        pipeline.complete_frame(true);
        if (renderer.capabilities().supportsTextureReadback) {
            const auto pixel = hdr_pixel(renderer, target, 320, 180);
            std::cout << "scRGB " << pixel[0] << "," << pixel[1] << "," << pixel[2] << std::endl;
            require(std::abs(pixel[0] - 2) < (upscale ? 0.2f : 0.01f) &&
                    std::abs(pixel[1] - 3.6f) < (upscale ? 0.3f : 0.01f) &&
                    pixel[2] > pixel[1] && pixel[2] < 10, "incorrect scRGB reference white or highlight rolloff");
        }
    }
    renderer.wait_idle();
    const auto generation = renderer.device_generation();
    require(renderer.recover() && renderer.device_generation() != generation, "device recovery failed");
    renderer.begin_graph();
    require(pipeline.build(renderer, scene, target), pipeline.last_error());
    if (external)
        require(pipeline.anti_aliasing().active == provider, "upscaler lost after recovery");
    else if (!renderer.capabilities().supportsDlss)
        require(!pipeline.dlss_active() && pipeline.render_width() == 320 && pipeline.render_height() == 180,
                "recovery ignored fallback render scale");
    std::string recoveryError;
    require(renderer.execute_graph(renderer.graph(), &recoveryError), recoveryError);
    pipeline.complete_frame(true);
    renderer.wait_idle();
    pipeline.release(renderer);
    if (!upscale) {
        settings.offscreenEncoding = DisplayEncoding::HDR10;
        settings.sky.zenith = settings.sky.horizon = settings.sky.ground = {1, 1, 1};
        settings.display.paperWhiteNits = 100;
        settings.dlss = DlssMode::Quality; // No NGX requested at device creation.
        require(pipeline.initialize(renderer, settings), pipeline.last_error());
        require(!pipeline.dlss_active(), "missing NGX did not fall back");
        renderer.begin_graph();
        require(pipeline.build(renderer, scene, target), pipeline.last_error());
        std::string error;
        require(renderer.execute_graph(renderer.graph(), &error), error);
        pipeline.complete_frame(true);
        // ST 2084 code for a neutral 100 cd/m^2 reference patch.
        const auto pixel = hdr_pixel(renderer, target, 320, 180);
        for (unsigned channel = 0; channel < 3; ++channel)
            require(std::abs(pixel[channel] - 0.5080784f) < 0.002f, "HDR10 PQ reference mismatch");
        pipeline.release(renderer);
    }
    renderer.destroy_resource(target);
}

void motion_vector_history(Renderer& renderer) {
    StandardRenderPipeline pipeline;StandardRenderPipelineDesc settings;
    settings.width=settings.height=64;settings.presentationFormat="rgba8";settings.shadows.enabled=false;
    settings.ssao=settings.ssr=settings.bloom=settings.exposure=false;settings.motionBlur=true;settings.temporalJitter=false;
    require(pipeline.initialize(renderer,settings),pipeline.last_error());
    PbrMaterialDesc material;material.name="moving_quad";material.doubleSided=true;material.emissiveFactor={1,0,0};
    const auto surface=pipeline.create_material(renderer,material);require(bool(surface),pipeline.last_error());
    const PbrMeshVertex vertices[]{{{-.25f,-.25f,0},{0,1},{0,0,-1}},{{-.25f,.25f,0},{0,0},{0,0,-1}},
        {{.25f,.25f,0},{1,0},{0,0,-1}},{{.25f,-.25f,0},{1,1},{0,0,-1}}};
    const std::uint32_t indices[]{0,1,2,0,2,3};
    const auto vb=renderer.create_buffer({sizeof(vertices),sizeof(PbrMeshVertex),true,false,bytes(vertices,sizeof(vertices))});
    const auto ib=renderer.create_buffer({sizeof(indices),4,false,true,bytes(indices,sizeof(indices))});
    shinkou::World world;const auto camera=world.ecs().create(),object=world.ecs().create();
    TransformComponent cameraPose;cameraPose.local.position={0,0,-5};
    world.ecs().emplace<TransformComponent>(camera,cameraPose);
    CameraComponent projection;projection.orthographic=true;projection.orthographicSize=2;projection.nearPlane=.1f;projection.farPlane=20;
    world.ecs().emplace<CameraComponent>(camera,projection);
    TransformComponent pose;pose.local.position.x=-.2f;world.ecs().emplace<TransformComponent>(object,pose);
    world.ecs().emplace<MeshRendererComponent>(object,MeshRendererComponent{vb,ib,surface,6});
    TextureDesc output;output.width=output.height=64;output.renderTarget=true;
    const auto target=renderer.create_texture(output);
    const bool read=renderer.capabilities().supportsTextureReadback;
    unsigned frameIndex=0;
    const auto frame=[&](bool commit,unsigned x) {
        RenderScene scene;scene.extract(world,renderer,1);renderer.begin_graph();
        require(pipeline.build(renderer,scene,target),pipeline.last_error());
        if (frameIndex++==0) require(!pipeline.set_stages({}),"stage changes invalidated a pending frame");
        std::string error;require(renderer.execute_graph(renderer.graph(),&error),error);
        const auto pixel=read?hdr_pixel(renderer,pipeline.motion_vectors(),x,32):std::array<float,4>{};
        pipeline.complete_frame(commit);return pixel;
    };
    auto pixel=frame(true,25);if (read) require(pixel[3]<.5f,"first frame object motion must reject history");
    world.ecs().get<TransformComponent>(object).local.position.x=.2f;
    pixel=frame(true,38);
    if (read) require(std::abs(pixel[0]+.2f)<.002f && std::abs(pixel[1])<.002f && pixel[3]>.5f,
        "object motion must be previous UV minus current UV: "+std::to_string(pixel[0])+","+std::to_string(pixel[3]));
    world.ecs().get<TransformComponent>(camera).local.position.x=.2f;
    pixel=frame(true,32);
    if (read) require(std::abs(pixel[0]-.1f)<.002f && pixel[3]>.5f,"camera translation missing from motion vectors");
    pipeline.invalidate_history();pixel=frame(false,32);
    if (read) require(pixel[3]<.5f,"camera cut retained previous object history");
    pixel=frame(true,32);if (read) require(pixel[3]<.5f,"failed frame committed motion history");
    pixel=frame(true,32);if (read) require(std::abs(pixel[0])<.001f && pixel[3]>.5f,"stationary motion is not zero");
    using Stage=RenderFeatureGraphStage;
    require(pipeline.set_stages({{"z",Stage::DepthPrepass},{"scene",Stage::Opaque},{"velocity",Stage::MotionVectors},
        {"resolve",Stage::TAA},{"display",Stage::ToneMap},{"screen",Stage::Present}}),pipeline.last_error());
    pixel=frame(true,32);if (read) require(pixel[3]<.5f,"stage reconfiguration retained stale motion history");
    pipeline.release(renderer);
    settings.temporalJitter=true;require(pipeline.initialize(renderer,settings),pipeline.last_error());
    world.ecs().get<MeshRendererComponent>(object).material=pipeline.create_material(renderer,material);
    frame(true,32);pixel=frame(true,32);
    if (read) require(std::abs(pixel[0]-.25f/64)<.0002f && std::abs(pixel[1]+(1.0f/3)/64)<.0002f,
        "jitter was not included consistently in scene and motion projections: "+std::to_string(pixel[0])+","+std::to_string(pixel[1]));
    pipeline.release(renderer);for (auto handle:{vb,ib,target}) renderer.destroy_resource(handle);
}

// Four strips, a stationary camera and no object transform changes. Any velocity
// must come from the two deformed vertex streams. Exercise the last partial group.
void animated_surface_pixels(Renderer &renderer) {
    using namespace shinkou::animation;
    using namespace shinkou::math;
    StandardRenderPipeline pipeline;
    StandardRenderPipelineDesc settings;
    settings.width = settings.height = 64;
    settings.presentationFormat = "rgba8";
    settings.shadows.enabled = settings.temporalJitter = false;
    settings.ssao = settings.ssr = settings.bloom = settings.exposure = false;
    settings.motionBlur = true;
    require(pipeline.initialize(renderer, settings), pipeline.last_error());
    PbrMaterialDesc material;
    material.name = "animated_strips";
    material.doubleSided = true;
    material.emissiveFactor = {0, .25f, 0};
    const auto surface = pipeline.create_material(renderer, material);
    require(bool(surface), pipeline.last_error());
    Skeleton skeleton;
    // Keep the root resident. All eight moving joints must come from the page.
    skeleton.parents.assign(9, 0);
    skeleton.parents[0] = InvalidBone;
    skeleton.inverseBindMatrices.assign(9, Mat4::Identity());
    AnimationClip clip(9);
    clip.set_duration(1);
    std::vector<SkinJoint> joints;
    for (BoneIndex bone = 1; bone <= 8; ++bone) {
        joints.push_back({bone});
        clip.track(bone).positions = {{0, {}}, {.5f, {bone <= 4 ? .125f : .5f, 0, 0}}};
        clip.track(bone).scales = {{0, {1, 1, 1}}, {.5f, {1, 1, 3}}};
    }
    std::stringstream file(std::ios::in | std::ios::out | std::ios::binary);
    AnimationStream streamed;
    require(bake_animation(file, skeleton, clip, .25f) && streamed.open(file, skeleton) &&
                streamed.page_count() == 4, "animation stream creation");
    PbrMeshVertex vertices[65]{};
    std::vector<SkinWeights> weights(65);
    std::vector<std::uint32_t> indices;
    constexpr unsigned influences[]{0, 1, 4, 8};
    constexpr float shift[]{0, .5f, .125f, .3125f};
    for (unsigned strip = 0; strip < 4; ++strip) {
        const auto first = strip == 3 ? 61u : strip * 4;
        for (unsigned corner = 0; corner < 4; ++corner) {
            const float x = corner >= 2 ? .16f : -.16f;
            const float y = .75f - strip * .5f + (corner == 1 || corner == 2 ? .16f : -.16f);
            vertices[first + corner] = {{x, y, 0}, {}, {1, 0, -1}};
            auto &w = weights[first + corner];
            w.count = influences[strip];
            for (unsigned i = 0; i < w.count; ++i) {
                w.joints[i] = w.count == 1 ? 7 : static_cast<BoneIndex>(i);
                w.weights[i] = 1;
            }
        }
        for (unsigned i : {0, 1, 2, 0, 2, 3})
            indices.push_back(first + i);
    }
    auto binding = std::make_shared<SkinBinding>();
    require(binding->bind(skeleton, std::move(joints), std::move(weights)), "skin normalization");
    const auto vb = renderer.create_buffer({sizeof(vertices), sizeof(PbrMeshVertex), true, false,
                                             bytes(vertices, sizeof(vertices))});
    const auto ib = renderer.create_buffer({indices.size() * 4, 4, false, true,
                                             bytes(indices.data(), indices.size() * 4)});
    shinkou::World world;
    const auto object = world.ecs().create();
    world.ecs().emplace<TransformComponent>(object, TransformComponent{});
    world.ecs().emplace<MeshRendererComponent>(object, MeshRendererComponent{vb, ib, surface, 24});
    const auto camera = world.ecs().create();
    TransformComponent position;
    position.local.position.z = -5;
    world.ecs().emplace<TransformComponent>(camera, position);
    CameraComponent projection;
    projection.orthographic = true;
    projection.orthographicSize = 2;
    projection.farPlane = 20;
    world.ecs().emplace<CameraComponent>(camera, projection);
    for (const float angle : {0.f, Pi}) {
        const auto sun = world.ecs().create();
        TransformComponent transform;
        transform.local.rotation = FromAxisAngle({0, 1, 0}, angle);
        world.ecs().emplace<TransformComponent>(sun, transform);
        world.ecs().emplace<LightComponent>(sun, LightComponent{});
    }
    TextureDesc output;
    output.width = output.height = 64;
    output.renderTarget = true;
    const auto target = renderer.create_texture(output);
    auto &skin = pipeline.skinning();
    const bool compute = renderer.capabilities().supportsComputeSkinning;
    std::array<float, 4> reference{};
    for (auto mode : {SkinningMode::Cpu, SkinningMode::Automatic}) {
        const bool paged = mode == SkinningMode::Automatic;
        Animator animator(skeleton);
        AnimationPage page;
        require(animator.set_clip(paged ? streamed.timeline() : &clip), "animation clip rejected");
        const auto evaluate = [&] {
            if (paged)
                require(streamed.load(file, animator.time(), page) && page.evaluate(animator),
                        "streamed pose evaluation");
            else
                animator.evaluate();
        };
        evaluate();
        require(skin.bind(renderer, object, vb, binding, mode, &animator.pose()), skin.last_error());
        const bool gpu = compute && mode == SkinningMode::Automatic;
        require(skin.uses_compute(object) == gpu, "advertised compute skinning fell back to CPU");
        for (unsigned frame = 0; frame < 4; ++frame) {
            if (frame == 1) {
                animator.advance(.5f);
                if (paged)
                    require(!page.evaluate(animator), "stale page replaced the current pose");
                evaluate();
            }
            if (frame == 3)
                pipeline.invalidate_history();
            require(skin.set_pose(object, animator.pose()), skin.last_error());
            renderer.begin_graph();
            require(pipeline.build_world(renderer, world, target), pipeline.last_error());
            const auto &passes = renderer.graph().passes();
            const auto dispatches = std::count_if(passes.begin(), passes.end(), [](const auto &p) {
                return p.name.rfind("skin_deform_", 0) == 0;
            });
            require(dispatches == (gpu && frame < 2 ? 1 : 0), "duplicate or missing skin dispatch");
            std::string error;
            require(renderer.execute_graph(renderer.graph(), &error), error);
            pipeline.complete_frame(true);
            for (unsigned strip = 0; strip < 4; ++strip) {
                const unsigned x = 32 + (frame ? unsigned(shift[strip] * 32) : 0);
                const unsigned y = 8 + strip * 16;
                const auto color = hdr_pixel(renderer, pipeline.scene_color(), x, y);
                const auto velocity = hdr_pixel(renderer, pipeline.motion_vectors(), x, y);
                const auto label = std::string(gpu ? "GPU" : "CPU") + " skin frame " +
                                   std::to_string(frame) + " strip " + std::to_string(strip);
                require(color[1] >= .24f, label + " missing deformed surface");
                const bool valid = frame == 1 || frame == 2;
                const float expected = frame == 1 ? -.5f * shift[strip] : 0;
                require((velocity[3] > .5f) == valid && std::abs(velocity[0] - expected) < .002f &&
                            std::abs(velocity[1]) < .002f, label + " velocity " +
                            std::to_string(velocity[0]) + " history " + std::to_string(velocity[3]));
                if (frame == 1) {
                    if (mode == SkinningMode::Cpu)
                        reference[strip] = color[0];
                    require(std::abs(reference[strip] - color[0]) < .003f, label + " normal mismatch");
                }
            }
        }
        require(std::abs(reference[0] - reference[1]) > .01f, "scaled normals did not change lighting");
    }
    std::cout << "Skinning pixels verified: resident CPU + streamed " << (compute ? "compute" : "fallback")
              << ", 0/1/4/8 influences, 65 vertices, velocity and normals\n";
    pipeline.release(renderer);
    for (auto handle : {vb, ib, target})
        renderer.destroy_resource(handle);
}

void temporal_image_references(Renderer& renderer) {
    using Stage=RenderFeatureGraphStage;
    BuiltinRenderFeatures images;require(images.initialize(renderer,"rgba16f"),images.last_error());
    TextureDesc hdr;hdr.width=hdr.height=8;hdr.format="rgba16f";hdr.hdr=true;hdr.renderTarget=true;
    hdr.initialData=half_pixels(8,{0x3c00,0x3c00,0x3c00,0x3c00});
    const auto source=renderer.create_texture(hdr);
    auto clean=hdr;clean.initialData.clear();const auto target=renderer.create_texture(clean);
    TextureDesc z;z.width=z.height=8;z.format="d24s8";const auto depth=renderer.create_depth_stencil(z);
    TemporalRenderHistory exposure;require(exposure.resize(renderer,1,1),"exposure history");
    const auto base=[&] {
        RenderFeatureGraphDesc desc;desc.width=desc.height=8;desc.capabilities=renderer.capabilities();
        desc.lighting.binning.mode=LightBinningMode::Tiles;desc.preferComputePostProcess=false;
        desc.sceneColor=source;desc.sceneColorDescription=hdr;desc.depthTarget=depth;desc.depthDescription=z;
        desc.presentTarget=target;desc.presentDescription=clean;return desc;
    };
    float expected=.18f;
    for (unsigned frame=0;frame<5;++frame) {
        renderer.begin_graph();auto desc=base();desc.stages={{"exposure",Stage::Exposure}};
        PostProcessStageDesc config;exposure.configure(config,PostProcessStageKind::Exposure);
        ExposureStageParameters params;params.adaptationRate=1;params.darkAdaptationRate=2;config.parameters=params;
        desc.postProcessStages={config};desc.exposureHistoryValid=exposure.valid();desc.deltaSeconds=frame==2?0:1;
        if (frame==1) {
            TextureUpdate update;update.texture=source;update.width=update.height=8;update.rowPitch=64;
            update.data=half_pixels(8,{0x4400,0x4400,0x4400,0x3c00});
            require(renderer.update_texture(update),renderer.last_error());
            expected=.18f+(.045f-.18f)*(1-std::exp(-1.0f));
        }
        if (frame==3) {exposure.invalidate();desc.exposureHistoryValid=false;expected=.045f;}
        if (frame==4) {
            TextureUpdate change;change.texture=source;change.width=change.height=8;change.rowPitch=64;
            change.data=half_pixels(8,{0x3c00,0x3c00,0x3c00,0x3c00});
            require(renderer.update_texture(change),renderer.last_error());
            expected=.045f+(.18f-.045f)*(1-std::exp(-2.0f));
        }
        require(images.install(desc),"exposure install");
        const auto plan=RenderFeatureGraphBuilder::build(renderer.graph(),desc);require(plan.valid,plan.error);
        std::string error;require(renderer.execute_graph(renderer.graph(),&error),error);
        if (renderer.capabilities().supportsTextureReadback) {
            const auto actual=hdr_pixel(renderer,exposure.output())[0];
            require(std::abs(actual-expected)<.0008f,"exposure adaptation reference mismatch: "+std::to_string(actual)+" expected "+std::to_string(expected));
        }
        exposure.advance();
    }
    auto current=half_pixels(8,{0,0,0,0x3c00});
    for (unsigned y=0;y<8;++y) for (unsigned x=4;x<8;++x) {
        const std::array<std::uint16_t,4> p{x==4?std::uint16_t(0x3800):std::uint16_t(0x3c00),0,0,0x3c00};
        std::memcpy(current.data()+(y*8+x)*8,p.data(),8);
    }
    TextureUpdate update;update.texture=source;update.width=update.height=8;update.rowPitch=64;update.data=current;
    require(renderer.update_texture(update),renderer.last_error());
    auto old=hdr;old.initialData=half_pixels(8,{0x3400,0,0,0x3c00});
    for (unsigned y=0;y<8;++y) {const std::uint16_t one=0x3c00;std::memcpy(old.initialData.data()+(y*8+6)*8,&one,2);}
    const auto history=renderer.create_texture(old),historyOutput=renderer.create_texture(clean);
    auto velocity=hdr;velocity.initialData=half_pixels(8,{0x3400,0,0x3c00,0x3c00});
    const auto motion=renderer.create_texture(velocity);
    for (unsigned scenario=0;scenario<4;++scenario) {
        renderer.begin_graph();auto& graph=renderer.graph();graph.import_resource(depth,z);
        graph.add_pass("clear_reference_depth",{{depth,ResourceUsage::DepthStencil}},{});
        auto desc=base();desc.stages={{"resolve",Stage::TAA},{"screen",Stage::Present}};
        desc.stages.front().inputs={{"motion_vectors","velocity"}};
        desc.resources={{"velocity",motion,velocity,RenderImageDomain::Data}};desc.historyValid=true;
        PostProcessStageDesc config;config.kind=PostProcessStageKind::TAA;
        config.historyTexture=history;config.historyDescription=old;config.historyOutput=historyOutput;config.historyOutputDescription=clean;
        TaaStageParameters params;params.feedback=1;params.sharpness=params.motionRejection=0;config.parameters=params;desc.postProcessStages={config};
        if (scenario) {
            TextureUpdate change;change.width=change.height=8;change.rowPitch=64;
            if (scenario==1) {change.texture=history;change.data=half_pixels(8,{0x3c00,0,0,0});}
            else {
                if (scenario==2) {
                    TextureUpdate restore;restore.texture=history;restore.width=restore.height=8;restore.rowPitch=64;restore.data=old.initialData;
                    require(renderer.update_texture(restore),renderer.last_error());
                }
                change.texture=motion;change.data=half_pixels(8,scenario==2?
                std::array<std::uint16_t,4>{0x3400,0,0x3c00,0}:std::array<std::uint16_t,4>{0x3c00,0,0x3c00,0x3c00});}
            require(renderer.update_texture(change),renderer.last_error());
        }
        require(images.install(desc),"TAA install");const auto plan=RenderFeatureGraphBuilder::build(graph,desc);require(plan.valid,plan.error);
        std::string error;require(renderer.execute_graph(graph,&error),error);
        if (renderer.capabilities().supportsTextureReadback) {
            const auto pixel=hdr_pixel(renderer,target,4,4);
            require(std::abs(pixel[0]-(scenario==0?1.0f:.5f))<.005f,"TAA motion/disocclusion reference mismatch: "+std::to_string(scenario)+" = "+std::to_string(pixel[0]));
        }
    }
    update.data=half_pixels(8,{0,0,0,0x3c00});
    for (unsigned y=0;y<8;++y) {const std::uint16_t one=0x3c00;std::memcpy(update.data.data()+(y*8+4)*8,&one,2);}
    require(renderer.update_texture(update),renderer.last_error());
    for (unsigned moving=0;moving<2;++moving) {
        renderer.begin_graph();auto desc=base();desc.stages={{"blur",Stage::MotionBlur},{"screen",Stage::Present}};
        desc.stages.front().inputs={{"motion_vectors","velocity"}};desc.resources={{"velocity",motion,velocity,RenderImageDomain::Data}};
        TextureUpdate change;change.texture=motion;change.width=change.height=8;change.rowPitch=64;
        change.data=half_pixels(8,{moving?std::uint16_t(0x3800):std::uint16_t(0),0,0x3c00,0x3c00});
        require(renderer.update_texture(change),renderer.last_error());
        PostProcessStageDesc config;config.kind=PostProcessStageKind::MotionBlur;MotionBlurStageParameters params;
        params.shutterFraction=1;params.sampleCount=9;config.parameters=params;desc.postProcessStages={config};
        require(images.install(desc),"motion blur install");const auto plan=RenderFeatureGraphBuilder::build(renderer.graph(),desc);require(plan.valid,plan.error);
        std::string error;require(renderer.execute_graph(renderer.graph(),&error),error);
        if (renderer.capabilities().supportsTextureReadback) {
            const auto center=hdr_pixel(renderer,target,4,4)[0],neighbor=hdr_pixel(renderer,target,3,4)[0];
            require(moving?(center>.1f && center<.8f && neighbor>.05f):(center>.99f && neighbor<.01f),
                "motion blur did not preserve stationary pixels or integrate moving radiance");
        }
    }
    // A bright impulse must spread spatially, and increasing pyramid levels
    // must increase its reach. Inspect the final full-resolution Bloom image.
    update.data=half_pixels(8,{0,0,0,0x3c00});
    for (unsigned y=3;y<=4;++y) for (unsigned x=3;x<=4;++x) {
        const std::uint16_t bright=0x4800;std::memcpy(update.data.data()+(y*8+x)*8,&bright,2);
    }
    require(renderer.update_texture(update),renderer.last_error());
    float narrow=0;
    for (unsigned levels:{1u,8u}) {
        renderer.begin_graph();auto desc=base();desc.stages={{"glow",Stage::Bloom},{"screen",Stage::Present}};
        desc.stages.back().source="glow";
        PostProcessStageDesc config;config.kind=PostProcessStageKind::Bloom;
        BloomStageParameters params;params.mipLevels=levels;params.intensity=1;params.scatter=1;config.parameters=params;
        desc.postProcessStages={config};require(images.install(desc),"Bloom install");
        const auto plan=RenderFeatureGraphBuilder::build(renderer.graph(),desc);require(plan.valid,plan.error);
        require(plan.passes.front().passIndices.size()==(levels==1?2u:6u),"Bloom pyramid did not stop at 1x1 or omitted reconstruction passes");
        std::string error;require(renderer.execute_graph(renderer.graph(),&error),error);
        if (renderer.capabilities().supportsTextureReadback) {
            const auto halo=hdr_pixel(renderer,target,0,0)[0];
            if (levels==1) narrow=halo;
            else require(halo>narrow+.02f,"additional Bloom levels did not spread radiance to distant pixels");
        }
    }
    exposure.release(renderer);images.release(renderer);
    for (auto handle:{source,target,depth,history,historyOutput,motion}) renderer.destroy_resource(handle);
}

void custom_stage_order_pixels(Renderer& renderer) {
    using Stage=RenderFeatureGraphStage;
    const auto api=renderer.capabilities().api;
    const auto vertex=renderer.create_shader(builtin_fullscreen_vertex_shader(api));
    ShaderDesc fragment;fragment.stage=ShaderStage::Fragment;fragment.name="pipeline_order_reference";
    std::ifstream shader(api==BackendApi::Vulkan?SHINKOU_PIPELINE_TEST_SPIRV:SHINKOU_PIPELINE_TEST_SHADER,std::ios::binary);
    require(bool(shader),"custom pipeline test shader is missing");
    if (api==BackendApi::Vulkan) {fragment.sourceKind=ShaderSourceKind::SpirV;fragment.bytecode.assign(std::istreambuf_iterator<char>(shader),{});}
    else fragment.source.assign(std::istreambuf_iterator<char>(shader),{});
    const auto pixel=renderer.create_shader(fragment);PipelineDesc pso;
    pso.name="pipeline_order_reference";pso.vertexShader=vertex.id;pso.fragmentShader=pixel.id;
    pso.vertexInput=false;pso.depthTest=pso.depthWrite=false;pso.depthFormat="none";pso.cullMode="none";pso.colorFormat="rgba16f";
    const auto pipeline=renderer.create_pipeline(pso);require(bool(pipeline),renderer.last_error());
    SamplerDesc linear;linear.addressU=linear.addressV=linear.addressW="clamp";
    const auto sampler=renderer.create_sampler(linear);
    TextureDesc hdr;hdr.width=hdr.height=8;hdr.format="rgba16f";hdr.hdr=true;hdr.renderTarget=true;
    hdr.initialData=half_pixels(8,{0,0,0,0x3c00});const auto source=renderer.create_texture(hdr);
    auto output=hdr;output.initialData.clear();const auto target=renderer.create_texture(output);
    TextureDesc z;z.width=z.height=8;z.format="d24s8";const auto depth=renderer.create_depth_stencil(z);
    BuiltinRenderFeatures images;require(images.initialize(renderer,"rgba16f"),images.last_error());
    // Keep the transient test on every backend. On DX11, also update two
    // different destinations from the same upload stream before either draw.
    // Exercise native padding, the stream limit and the large-buffer fallback.
    std::vector<unsigned> sizes{0};
    if (api==BackendApi::DirectX11) sizes={0,32,33,1024,1025};
    else sizes={0,32,1024};
    for (auto size:sizes) {
        ResourceHandle uniforms[2]{};
        BufferDesc persistent;
        if (size) {
            persistent.size=size; persistent.stride=16; persistent.uniformBuffer=true;
            for (auto& uniform:uniforms) {
                uniform=renderer.create_buffer(persistent);
                require(bool(uniform),renderer.last_error());
            }
        }
        for (unsigned reverse=0;reverse<2;++reverse) {
            renderer.begin_graph();RenderFeatureGraphDesc desc;
            desc.capabilities=renderer.capabilities();desc.width=desc.height=8;desc.lighting.binning.mode=LightBinningMode::Tiles;
            desc.sceneColor=source;desc.sceneColorDescription=hdr;desc.depthTarget=depth;desc.depthDescription=z;
            desc.presentTarget=target;desc.presentDescription=output;
            desc.stages={{"gain",Stage::Custom},{"bias",Stage::Custom},{"screen",Stage::Present}};
            if (reverse) std::swap(desc.stages[0],desc.stages[1]);
            for (unsigned index=0;index<2;++index) {
                RenderFeatureGraphExecutor executor;executor.stage=Stage::Custom;executor.name=index==0?"gain":"bias";
                const float parameters[]{index==0?2.0f:1.0f,1,1,1,index==0?0.0f:.25f,0,0,0};
                auto buffer=persistent;
                buffer.size=size?size:sizeof(parameters);buffer.stride=16;buffer.uniformBuffer=true;
                buffer.initialData=bytes(parameters,sizeof(parameters));
                buffer.initialData.resize(buffer.size);
                // Swap the destinations on the second graph to check that
                // previous contents cannot survive a same-sized replacement.
                const auto uniform=uniforms[index^reverse];
                if (uniform)
                    require(renderer.update_buffer({uniform,0,buffer.initialData}),renderer.last_error());
                executor.prepare=[=](auto& graph,const auto& contract) {
                    graph.import_resource(pipeline,pso);graph.import_resource(sampler,linear);
                    if (uniform) graph.import_resource(uniform,buffer);
                    const auto constants=uniform?uniform:graph.create_buffer(buffer);
                    const auto material=graph.create_material({contract.name,pipeline,{{"Source",contract.inputs.front().handle,DescriptorType::Texture,0},
                        {"LinearClamp",sampler,DescriptorType::Sampler,1},{"Transform",constants,DescriptorType::UniformBuffer,4}},false});
                    RenderFeatureGraphCommands commands;commands.accesses={{pipeline,ResourceUsage::ShaderRead},{sampler,ResourceUsage::ShaderRead},
                        {constants,ResourceUsage::UniformBuffer},{material,ResourceUsage::ShaderRead}};
                    commands.recordCommands=[material](auto& list,const auto&){list.bind_material(material);list.draw_sprite({});};
                    return commands;
                };
                desc.executors.push_back(std::move(executor));
            }
            require(images.install(desc),"custom pipeline image programs");
            const auto plan=RenderFeatureGraphBuilder::build(renderer.graph(),desc);require(plan.valid,plan.error);
            std::string error;require(renderer.execute_graph(renderer.graph(),&error),error);
            if (renderer.capabilities().supportsTextureReadback)
                require(std::abs(hdr_pixel(renderer,target,4,4)[0]-(reverse?.5f:.25f))<.002f,
                    "custom pipeline reordering did not change native output pixels");
        }
        for (auto uniform:uniforms)
            if (uniform) renderer.destroy_resource(uniform);
    }
    images.release(renderer);
    for (auto handle:{pipeline,sampler,source,target,depth,pixel,vertex}) renderer.destroy_resource(handle);
}
}
int main(int argc,char** argv) {
    try {
        configuration_tests();
        const std::string requested=argc>1?argv[1]:"dx11";
        const auto api=requested=="dx12"?BackendApi::DirectX12:requested=="vulkan"?BackendApi::Vulkan:BackendApi::DirectX11;
        const bool dlss = argc > 2 && std::string(argv[2]) == "--dlss";
        Renderer renderer(api,{nullptr,32,32,false,true,false,dlss});
        if (!renderer.initialize() || !renderer.capabilities().deviceReady) {
            std::cout<<requested<<" native device unavailable: "<<renderer.last_error()<<'\n'; return 77;
        }
        if (dlss && !renderer.capabilities().supportsDlss) {
            std::cerr << "NGX unavailable for " << requested << '\n';
            return 77;
        }
        try {
            const auto provider = argc > 2 && std::string(argv[2]) == "--fsr" ? AntiAliasing::FSR
                                  : argc > 2 && std::string(argv[2]) == "--xess" ? AntiAliasing::XeSS
                                  : AntiAliasing::Default;
            display_and_scaling(renderer, dlss, provider);
            if (provider != AntiAliasing::Default) return 0;
            if (dlss)
                std::cout << "DLSS frame checks passed" << std::endl;
        } catch (const std::exception &e) {
            std::cerr << "display test failed: " << e.what() << std::endl;
            return 1;
        }
        if (dlss)
            return 0;
        pbr_material_pixels(renderer);
        queued_object_pixels(renderer, false);
        queued_object_pixels(renderer, true);
        shadowed_scene(renderer);
        shadow_reuse(renderer);
        standard_pipeline_lifecycle(renderer);
        motion_vector_history(renderer);
        animated_surface_pixels(renderer);
        temporal_image_references(renderer);
        custom_stage_order_pixels(renderer);
        image_pipeline(renderer);
        if (api==BackendApi::DirectX11) vertex_stream_pixels(renderer);
        std::cout<<"Verified native PBR, HDR effects, temporal history and resource reuse\n";
        return 0;
    } catch(const std::exception& error) { std::cerr<<error.what()<<'\n'; return 1; }
}
