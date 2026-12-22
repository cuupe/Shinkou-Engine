#include "MmdMesh.h"
#include "Stage.h"
#include "ControlPanel.h"
#include "shinkou/audio/AudioSystem.h"
#include "shinkou/jobs/JobSystem.h"
#include "shinkou/mmd/Camera.h"
#include "shinkou/mmd/Motion.h"
#include "shinkou/platform/Window.h"
#include "LiveCheck.h"
#include <shellapi.h>
#include <shlobj.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <fstream>
#include <iomanip>
#include <sstream>
#include <thread>

namespace shinkou::mmd {
namespace {
namespace fs = std::filesystem;
using namespace render;
using Clock = std::chrono::steady_clock;

struct Settings : Controls {
    bool portable{}, hold{}, cameraChosen{};
    fs::path bundle;

    fs::path assets{L"D:/Assets"}, motion, probe;
    fs::path soloModel, music;
    std::array<fs::path, 3> models{};
    BackendApi api{BackendApi::DirectX11};
    float start{};
    int measureFrames{45};
    unsigned width{1920}, height{1080}, rtWidth{2560}, rtSamples{2}, msaa{4};
    std::wstring postAA{L"smaa"};
    bool fullFog{};
    bool requestRt{true}, requireRt{}, solo{};
    bool physics{true}, cloth{true}, indirect{true}, uncapped{}, benchmark{};
    bool muted{}, noAudio{}, outline{true}, windowProbe{};

    void parse(int argc, wchar_t **args) {
        for (int i = 1; i < argc; ++i) {
            const std::wstring key = args[i];
            auto value = [&]() {
                if (++i >= argc)
                    throw std::runtime_error("Missing option value");
                return args[i];
            };
            if (key == L"--portable") {
                portable = true;
                wchar_t path[32768]{};
                auto length = GetModuleFileNameW(nullptr,path,32768);
                if (!length || length>=32768) throw std::runtime_error("Invalid bundle path");
                bundle = fs::path(path).parent_path();
                assets = bundle / "Assets";
                uncapped = true;
                dlss = DlssMode::Quality;
            }
            else if (key == L"--dlss") {
                std::wstring mode = value();
                if (mode==L"off") dlss=DlssMode::Off;
                else if (mode==L"quality") dlss=DlssMode::Quality;
                else if (mode==L"balanced") dlss=DlssMode::Balanced;
                else if (mode==L"performance") dlss=DlssMode::Performance;
                else if (mode==L"dlaa") dlss=DlssMode::DLAA;
                else throw std::runtime_error("--dlss takes off, quality, balanced, performance or dlaa");
            }
            else if (key == L"--panel-tab") {
                tab=std::stoi(value());
                if (tab<0 || tab>2) throw std::runtime_error("--panel-tab must be 0, 1 or 2");
            }
            else if (key == L"--assets") assets = value();
            else if (key == L"--motion") motion = value();
            else if (key == L"--solo") solo = true;
            else if (key == L"--model") soloModel = value();
            else if (key == L"--music") music = value();
            else if (key == L"--left") models[0] = value();
            else if (key == L"--middle") models[1] = value();
            else if (key == L"--right") models[2] = value();
            else if (key == L"--start") start = std::stof(value());
            else if (key == L"--720p") { width=1280; height=720; }
            else if (key == L"--1080p") { width=1920; height=1080; }
            else if (key == L"--1440p") { width=2560; height=1440; }
            else if (key == L"--rt-width") rtWidth = std::stoul(value());
            else if (key == L"--rt-samples") rtSamples = std::stoul(value());
            else if (key == L"--post-aa") postAA = value();
            else if (key == L"--full-fog") fullFog = true;
            else if (key == L"--msaa") msaa = std::stoul(value());
            else if (key == L"--fog") fogDensity = std::stof(value());
            else if (key == L"--mute") muted = true;
            else if (key == L"--rt") requestRt = requireRt = true;
            else if (key == L"--no-rt") requestRt = requireRt = false;
            else if (key == L"--no-physics") physics = false;
            else if (key == L"--no-cloth") cloth = false;
            else if (key == L"--no-indirect") indirect = false;
            else if (key == L"--uncapped") uncapped = true;
            else if (key == L"--benchmark") benchmark = true;
            else if (key == L"--frames") measureFrames = std::stoi(value());
            else if (key == L"--no-audio") noAudio = true;
            else if (key == L"--no-outline") outline = false;
            else if (key == L"--wide") wide = true;
            else if (key == L"--dx12") api = BackendApi::DirectX12;
            else if (key == L"--vulkan") api = BackendApi::Vulkan;
            else if (key == L"--probe" || key == L"--window-probe") {
                probe = value();
                if (probe.empty()) throw std::runtime_error("Probe path is empty");
                windowProbe = key == L"--window-probe";
                muted = true;
            }
            else throw std::runtime_error("Unknown option");
        }
        if (!std::isfinite(start) || start < 0)
            throw std::runtime_error("Start time must be nonnegative");
        if (postAA!=L"smaa" && postAA!=L"fxaa" && postAA!=L"off")
            throw std::runtime_error("--post-aa takes smaa, fxaa or off");
        if (!std::isfinite(fogDensity) || fogDensity < 0 || fogDensity > .1f)
            throw std::runtime_error("--fog takes a density from 0 to 0.1");
        if (rtWidth<256 || rtWidth>2560 || rtSamples<1 || rtSamples>4 ||
            (msaa!=1 && msaa!=2 && msaa!=4 && msaa!=8))
            throw std::runtime_error("Invalid ray resolution, sample count or MSAA");
        if (measureFrames<15 || measureFrames>1800 || (!benchmark && !windowProbe && measureFrames!=45))
            throw std::runtime_error("--frames requires --benchmark or --window-probe and a length of 15 to 1800");
        if (benchmark) {
            if (probe.empty() || windowProbe) throw std::runtime_error("--benchmark requires --probe");
            uncapped = noAudio = true;
        }
        fog = fogDensity>0;
        rays = requestRt;
        resolve_paths();
    }

    void resolve_paths() {
        if (solo) {
            if (portable && motion.empty()) motion = bundle / "review";
            if (motion.empty()) {
                PWSTR desktop{};
                const auto result = SHGetKnownFolderPath(FOLDERID_Desktop,0,nullptr,&desktop);
                if (FAILED(result)) throw std::runtime_error("Use --motion to specify the VMD directory");
                motion = fs::path(desktop)/L"review";
                CoTaskMemFree(desktop);
            }
            if (soloModel.empty()) soloModel = assets/L"动作文件/MIKU/model.pmx";
            models[0] = soloModel;
            if (music.empty() && fs::is_regular_file(motion/L"motion.wav")) music = motion/L"motion.wav";
            return;
        }
        if (motion.empty()) motion = assets / L"动作文件/Everybody (T7L's Edit)";
        if (music.empty()) music = motion / "everybody.wav";
        if (models[0].empty()) models[0] = assets / L"动作文件/HUTAO/胡桃.pmx";
        if (models[1].empty()) models[1] = assets / L"流萤/星穹铁道—流萤·春日手信/星穹铁道—流萤·春日手信.pmx";
        if (models[2].empty()) models[2] = assets / L"遐蝶/星穹铁道—遐蝶3.pmx";
    }
};

struct Performer {
    PmxModel model;
    MotionPlayer motion;
    MmdMesh mesh;
    anime::AnimeFacePose face;
    std::vector<PbrMeshVertex> vertices;
    math::Vec3 offset{};
    math::Vec3 platform{};
    float scale{1};

    void load(const fs::path &pmx, const fs::path &vmd, int slot, std::ostream &report) {
        std::string reason;
        if (!load_pmx(pmx,model,reason))
            throw std::runtime_error(pmx.u8string() + "\n" + reason);
        if (!motion.load(vmd,model,reason))
            throw std::runtime_error(vmd.u8string() + "\n" + reason);
        // The three files were authored against rigs with different root origins.
        // Lock a single correction at time zero so later head/torso motion is untouched.
        math::Vec3 rest, head;
        if (!motion.bone_position(u8"頭",rest))
            throw std::runtime_error("PMX rig needs a head bone: " + model.name);
        scale = std::clamp(14.f / std::max(1.f,rest.y),.6f,1.6f);
        motion.set_skirt_collision(true);
        motion.sample(0,vertices);
        motion.bone_position(u8"頭",head);
        if (slot < 0) {
            // Authored solo camera and root motion share native MMD units.
            // Never anchor a moving dancer to the trio's fixed head positions.
            scale = 1;
            offset = {};
            report << model.name << " vertices=" << vertices.size() << " duration=" << motion.duration()
                   << " root head=" << head.x << "," << head.y << "," << head.z << std::endl;
            return;
        }
        const math::Vec3 anchor{(slot-1)*5.35f, slot==1 ? 11.1f : 9.55f, slot==1 ? 2.35f : 0.f};
        offset = anchor - head*scale;
        // Fit the riser to the kneeling pose. Hair, ribbons and trailing fabric
        // should not raise the character off the floor.
        std::vector<bool> leg;
        for (const auto &bone : model.bones)
            leg.push_back(bone.name.find(u8"足") != std::string::npos ||
                          bone.name.find(u8"ひざ") != std::string::npos ||
                          bone.name.find(u8"つま先") != std::string::npos);
        float lowest = head.y, front = head.z+20, back = head.z-20;
        for (std::size_t i=0; i<vertices.size(); ++i) {
            const auto &v = model.vertices[i];
            const auto j = std::max_element(v.weights.begin(),v.weights.end())-v.weights.begin();
            if (v.bones[j] < 0 || !leg[v.bones[j]]) continue;
            const auto &p = vertices[i].position;
            lowest = std::min(lowest,p.y);
            front = std::min(front,p.z);
            back = std::max(back,p.z);
        }
        if (front <= back) {
            const float y = lowest*scale+offset.y;
            offset.y += std::max(.18f-y,0.f);
            platform = {anchor.x, std::max(.18f,y), (front+back)*.5f*scale+offset.z};
        } else {
            platform = {anchor.x,.18f,anchor.z};
        }
        report << model.name << " vertices=" << vertices.size() << " materials=" << model.materials.size()
               << " riser=" << platform.y << "," << platform.z
               << " duration=" << motion.duration() << " head=" << head.x << "," << head.y << ","
               << head.z << " scale=" << scale << std::endl;
    }

    void sample(float time, jobs::JobSystem *workers = nullptr) {
        motion.sample(time,vertices,workers);
        math::Vec3 left, right;
        if (motion.bone_position(u8"左目",left) && motion.bone_position(u8"右目",right) &&
            motion.bone_rotation(u8"頭",face.rotation)) {
            face.eyeCenter = (left+right)*(.5f*scale) + offset;
            face.eyeSpacing = math::Length(left-right)*scale;
        }
        if (scale!=1 || math::LengthSquared(offset)>0)
            for (auto &v : vertices)
                v.position = v.position*scale + offset;
    }
};

struct Transport {
    audio::AudioSystem audio{audio::create_audio_backend()};
    audio::AudioVoiceId voice{};
    double duration{}, time{};
    bool paused{}, muted{};

    void open(const Settings &s, float seconds, std::ostream &report) {
        duration = seconds;
        muted = s.muted;
        if (!s.noAudio && !s.music.empty() && audio.initialize() && audio.supports_cursor()) {
            auto id = audio.load(s.music);
            if (id) {
                const auto info = audio.asset_info(id);
                audio::AudioPlayParams play;
                play.startPaused = play.loop = true;
                play.volume = muted ? 0.f : .35f;
                voice = audio.play(id,play);
                if (voice && info.durationKnown && info.durationSeconds > 0)
                    duration = info.durationSeconds;
            }
        }
        if (!(duration > 0))
            throw std::runtime_error("No playable motion or soundtrack");
        seek(s.start);
        report << "transport=" << (voice ? "audio" : "steady_clock") << " duration=" << duration << std::endl;
    }
    void seek(double next) {
        time = std::clamp(next,0.,std::max(0.,duration-.001));
        if (voice)
            audio.seek(voice,time);
    }
    void pause(bool value) {
        paused = value;
        if (!voice) return;
        if (paused) audio.pause(voice);
        else audio.resume(voice);
    }
    void mute() {
        muted = !muted;
        if (voice) audio.set_volume(voice,muted ? 0.f : .35f);
    }
    void tick(double dt) {
        if (voice) {
            audio.update(static_cast<float>(dt));
            const auto state = audio.state(voice);
            if (state == audio::AudioVoiceState::Invalid || state == audio::AudioVoiceState::Finished ||
                state == audio::AudioVoiceState::Stopped)
                voice = 0;
        }
        if (!paused)
            time = voice ? audio.cursor_seconds(voice) : std::fmod(time+dt,duration);
    }
};

RenderView compose(const CameraPose &camera, float aspect, bool wide, float zoom, float yaw, bool solo) {
    CameraComponent lens;
    lens.nearPlane = 1;
    lens.farPlane = 120;
    lens.verticalFieldOfView = std::clamp(camera.fovDegrees,12.f,90.f)*math::Pi/180;
    lens.orthographic = camera.orthographic;
    math::Transform pose;
    pose.rotation = math::FromAxisAngle({0,1,0},yaw-camera.rotation.y) *
                    math::FromAxisAngle({1,0,0},camera.rotation.x+(wide ? .09f : 0.f)) *
                    math::FromAxisAngle({0,0,1},-camera.rotation.z);
    const float framing = solo ? (wide ? 1.48f : 1.09f) : (wide ? 2.14f : 1.135f);
    const auto target = camera.target + math::Vec3{0,solo ? 0.f : (wide ? -4.35f : .08f),0};
    const auto axis = math::Rotate(pose.rotation,{0,0,camera.distance > 0 ? 1.f : -1.f});
    float distance = std::max(std::abs(camera.distance),1.f) * framing *
                     zoom * std::max(1.f,1.68f/aspect);
    // Extra framing distance must not pull a low VMD shot under the floor.
    // Dolly along the existing view axis so the target and roll stay fixed.
    constexpr float clearance = .35f;
    if (axis.y<0 && target.y>clearance && target.y+axis.y*distance<clearance)
        distance = (target.y-clearance)/-axis.y;
    lens.farPlane = std::max(lens.farPlane,distance+40);
    lens.orthographicSize = 2.f*distance*std::tan(lens.verticalFieldOfView*.5f);
    pose.position = target + axis*distance;
    return make_render_view(lens,pose,aspect);
}

struct Scene {
    Renderer &renderer;
    World world;
    StandardRenderPipeline pipeline;
    Stage stage;
    std::vector<Performer> cast;
    VmdCamera camera;
    jobs::JobSystem jobs{2};
    ResourceHandle checkTarget{};
    bool dxr{}, active{};
    bool physics{};
    struct Timings {
        double animation{}, physics{}, cloth{}, upload{}, graph{}, submit{};
        std::size_t clothContacts{}, before{}, after{};
        float depthBefore{}, depthAfter{};
        std::size_t steps{}, contacts{}, moving{};
        float angle{};
    } totals;

    void set_physics(bool enabled) {
        for (auto &person : cast)
            if (!person.motion.set_physics_enabled(enabled))
                throw std::runtime_error(person.model.name + ": invalid rigid body");
        physics = enabled;
    }
    bool solo{};
    float duration{};

    explicit Scene(Renderer &r) : renderer(r) {}
    ~Scene() {
        renderer.wait_idle();
        pipeline.release(renderer);
        for (auto &person : cast)
            person.mesh.release(renderer);
        stage.release(renderer);
        if (checkTarget) renderer.destroy_resource(checkTarget);
    }

    void create(const Settings &s, unsigned width, unsigned height, std::ostream &report) {
        solo = s.solo;
        StandardRenderPipelineDesc config;
        config.width = width;
        config.height = height;
        const bool temporal = s.dlss != DlssMode::Off;
        config.taa = config.motionVectors = config.temporalJitter = temporal;
        config.dlss = s.dlss;
        config.ssr = config.exposure = config.ssao = false;
        config.depthPrepass = false;
        config.halfResolutionFog = !s.fullFog;
        config.antiAliasing.mode = temporal ? (s.dlss==DlssMode::DLAA ? AntiAliasing::DLAA : AntiAliasing::DLSS) :
            s.msaa>1 ? AntiAliasing::MSAA :
            s.postAA==L"smaa" ? AntiAliasing::SMAA :
            s.postAA==L"fxaa" ? AntiAliasing::FXAA : AntiAliasing::Off;
        config.antiAliasing.samples = temporal ? 1u : s.msaa;
        config.fxaaAfterMsaa = s.postAA==L"fxaa";
        config.smaaAfterMsaa = s.postAA==L"smaa";
        config.antiAliasing.smaaThreshold = .065f;
        config.antiAliasing.fxaaThreshold = .105f;
        config.antiAliasing.fxaaMinThreshold = .025f;
        config.display.toneMapper = ToneMapper::Linear;
        config.anisotropy = 4;
        config.shadows = {3072,1,65.f,.00018f,true};
        config.shadows.focusCenter = {0,9,solo ? -7.f : 0.f};
        config.shadows.focusRadius = solo ? 24.f : 15.f;
        config.bloom = true;
        PostProcessStageDesc bloom;
        bloom.kind = PostProcessStageKind::Bloom;
        bloom.parameters = BloomStageParameters{1.08f,.28f,s.bloom,5,.78f};
        config.imageParameters.push_back(bloom);
        if (s.requestRt) {
            auto &rt = config.rayLighting;
            rt.realtimeDxr = rt.reflections = true;
            rt.globalIllumination = s.indirect;
            rt.indirectStrength = s.indirectLight;
            rt.probeCenter = {0,10,solo ? -7.f : 0.f};
            rt.probeHalfExtent = {14,10,solo ? 21.f : 11.f};
            rt.samples = s.rtSamples;
            rt.maxDimension = s.rtWidth;
            rt.denoise = true;
            rt.bias = .012f;
            rt.reflectionStrength = s.reflections;
            rt.localSpecularStrength = s.specular;
            rt.environment = {.003f,.004f,.012f};
        }
        if (!pipeline.initialize(renderer,config)) {
            if (!s.requestRt || s.requireRt)
                throw std::runtime_error("Pipeline initialization: " + pipeline.last_error());
            report << "DXR unavailable: " << pipeline.last_error() << std::endl;
            config.rayLighting = {};
            if (!pipeline.initialize(renderer,config))
                throw std::runtime_error("Pipeline initialization: " + pipeline.last_error());
        }
        dxr = config.rayLighting.realtimeDxr;
        active = dxr && s.rays;
        pipeline.set_ray_lighting_active(active);
        report << "aa=" << to_string(pipeline.anti_aliasing().active)
               << " ngx=" << pipeline.dlss_active() << " requested=" << int(s.dlss)
               << " note=" << pipeline.anti_aliasing().reason << std::endl;
        const unsigned rw = pipeline.render_width(), rh = pipeline.render_height();
        const float scale = std::min(1.f,float(s.rtWidth)/std::max(rw,rh));
        report << "scene=" << rw << "x" << rh << " msaa=" << pipeline.anti_aliasing().samples
               << " half_fog=" << config.halfResolutionFog
               << " smaa=" << (pipeline.anti_aliasing().active==AntiAliasing::SMAA ||
                    (pipeline.anti_aliasing().active==AntiAliasing::MSAA && config.smaaAfterMsaa))
               << " fxaa=" << (pipeline.anti_aliasing().active==AntiAliasing::FXAA ||
                    (pipeline.anti_aliasing().active==AntiAliasing::MSAA && config.fxaaAfterMsaa))
               << " dxr_size=" << (active ? unsigned(rw*scale+.5f) : 0) << "x"
               << (active ? unsigned(rh*scale+.5f) : 0) << " spp=" << (active ? s.rtSamples : 0)
               << " physics=" << s.physics << " fog=" << s.fogDensity << std::endl;
        std::string error;
        if (!camera.load(s.motion / "camera.vmd",error))
            throw std::runtime_error("Camera: " + error);
        duration = camera.duration();
        report << "camera_keys=" << camera.key_count() << " duration=" << duration << std::endl;
        cast.resize(solo ? 1 : 3);
        std::array<math::Vec3,3> platforms{};
        const char *tracks[] = {"left.vmd","middle.vmd","right.vmd"};
        for (std::size_t i = 0; i < cast.size(); ++i) {
            auto &person = cast[i];
            person.load(s.models[i],s.motion / (solo ? "motion.vmd" : tracks[i]),solo ? -1 : int(i),report);
            person.motion.set_cloth_enabled(s.cloth);
            platforms[i] = person.platform;
            person.sample(s.start);
            duration = std::max(duration,person.motion.duration());
            if (!person.mesh.create(renderer,pipeline,world,s.models[i],person.model,person.vertices,error,s.outline))
                throw std::runtime_error(person.model.name + ": " + error);
        }
        set_physics(s.physics);
        for (const auto &person : cast) {
            const auto stats = person.motion.physics_stats();
            report << person.model.name << " bodies=" << person.model.rigidBodies.size()
                   << " dynamic=" << stats.dynamicBodies << " joints=" << stats.joints << "/"
                   << person.model.joints.size() << " soft=" << person.model.softBodyCount
                   << " cloth_nodes=" << stats.clothVertices << " cloth_edges=" << stats.clothEdges << std::endl;
        }
        if (!stage.create(renderer,pipeline,world,platforms,solo))
            throw std::runtime_error("Stage: " + pipeline.last_error() + renderer.last_error());
        if (!s.probe.empty() && !s.windowProbe) {
            checkTarget = renderer.create_texture({width,height,1,1,"bgra8",true,false,{}});
            if (!checkTarget)
                throw std::runtime_error(renderer.last_error());
        }
    }

    void draw(float t, float dt, const RenderView &view, bool snapshot, const Controls &fx) {
        auto stamp = Clock::now();
        auto split = [&]() {
            auto now = Clock::now();
            double ms = std::chrono::duration<double,std::milli>(now-stamp).count();
            stamp = now;
            return ms;
        };
        if (cast.size()==1) {
            cast.front().sample(t,&jobs);
        } else {
            // parallel_for measures one chunk before handing work to helpers.
            // Here each chunk is a whole character with its own physics world.
            jobs::Counter done;
            std::array<jobs::JobSystem::Function,3> tasks;
            for (std::size_t i=0; i<cast.size(); ++i)
                tasks[i] = [this,t,i] { cast[i].sample(t); };
            jobs.submit_batch(tasks.data(),cast.size(),&done);
            jobs.wait(done);
            if (auto error = jobs.take_exception()) std::rethrow_exception(error);
        }
        totals.animation += split();
        std::size_t moving = 0;
        for (const auto &person : cast) {
            const auto stats = person.motion.physics_stats();
            totals.physics += stats.milliseconds;
            totals.cloth += stats.clothMilliseconds;
            totals.clothContacts += stats.clothContacts;
            totals.before += stats.clothInsideBefore;
            totals.after += stats.clothInsideAfter;
            totals.depthBefore = std::max(totals.depthBefore,stats.penetrationBefore);
            totals.depthAfter = std::max(totals.depthAfter,stats.penetrationAfter);
            totals.steps += stats.steps;
            totals.contacts += stats.contacts;
            moving += stats.movedBones;
            totals.angle = std::max(totals.angle,stats.maxAngle);
        }
        totals.moving = std::max(totals.moving,moving);
        stage.light(world,t,solo ? cast.front().face.eyeCenter : math::Vec3{0,10,0},
                    fx.keyLight,fx.neon);
        pipeline.set_bloom_intensity(fx.bloom);
        if (dxr) pipeline.set_ray_intensities(fx.reflections,fx.specular,fx.indirectLight);
        renderer.begin_graph();
        for (auto &person : cast)
            if (!person.mesh.update(renderer,person.vertices,person.face))
                throw std::runtime_error("Vertex update: " + renderer.last_error());
        totals.upload += split();
        if (!pipeline.build_world(renderer,world,snapshot ? checkTarget : ResourceHandle{},dt,&view))
            throw std::runtime_error("Build: " + pipeline.last_error() + renderer.last_error());
        totals.graph += split();
        renderer.submit();
        totals.submit += split();
        pipeline.complete_frame(renderer.last_error().empty());
        if (!renderer.last_error().empty())
            throw std::runtime_error("Present: " + renderer.last_error());
    }

    TextureReadback inspect() {
        TextureReadback image;
        if (!renderer.read_texture({checkTarget},image) || !image.valid())
            throw std::runtime_error("Readback: " + renderer.last_error());
        return image;
    }
};

std::wstring caption(const Transport &track, int fps, bool fog, const Scene &scene) {
    std::wostringstream text;
    int sec = int(track.time);
    text << (scene.solo ? L"Shinkou   /   SOLO     " : L"Shinkou   /   EVERYBODY   •   T7L's Edit     ")
         << sec/60 << L":"
         << std::setw(2) << std::setfill(L'0') << sec%60;
    if (track.paused) text << L"   暂停";
    else if (fps) text << L"   " << fps << L" FPS";
    text << (scene.active ? L"   DXR" : L"   Raster");
    if (scene.pipeline.dlss_active())
        text << (scene.pipeline.anti_aliasing().active==AntiAliasing::DLAA ? L"   DLAA" : L"   DLSS");
    if (fog) text << L"   雾";
    return text.str();
}

enum class Action { Exit, Switch, Configure };
Action play(Settings &s, std::ostream &report, platform::Window &window, Renderer &renderer,
            ControlPanel &panel) {
    const bool probe = !s.probe.empty();
    auto hwnd = static_cast<HWND>(window.native_handle());
    const bool offscreen = probe && !s.windowProbe;
    auto width = offscreen ? s.width : window.width(), height = offscreen ? s.height : window.height();
    report << "gpu=" << renderer.capabilities().hardware.adapter.name << " size="
           << width << "x" << height << std::endl;
    Scene scene(renderer);
    scene.create(s,width,height,report);
    Transport track;
    track.open(s,scene.duration,report);
    if (!s.cameraChosen && scene.active && !s.solo && !probe) s.wide = true;
    s.cameraChosen = true;
    bool automaticPause = false;
    auto &wide=s.wide;
    auto &fog=s.fog;
    auto &zoom=s.zoom;
    auto &yaw=s.yaw;
    auto restart = [&](Action action) {
        s.muted = track.muted;
        s.start = action==Action::Switch ? 0.f : float(track.time);
        s.hold = track.paused;
        s.physics = scene.physics;
        renderer.set_imgui_draw_data(nullptr);
        SetWindowTextW(hwnd, L"Shinkou  /  正在载入");
        return action;
    };
    std::array<bool,256> previous{};
    previous[VK_F2] = true;
    TextureReadback first;
    auto last = Clock::now(), epoch = last;
    int fps = 0, frames = 0, count = 0;
    bool dirty = true;
    if (!probe || s.windowProbe) {
        SetWindowTextW(hwnd,caption(track,0,fog,scene).c_str());
        ShowWindow(hwnd,s.windowProbe ? SW_SHOWNOACTIVATE : SW_SHOWNORMAL);
        UpdateWindow(hwnd);
    }
    const auto inspect = [&]() {
        return s.windowProbe ? inspect_live_window(hwnd) : scene.inspect();
    };
    const int firstCheck = s.benchmark ? 6 : (s.windowProbe ? 4 : 0);
    const int measured = s.measureFrames;
    std::vector<double> frameMs(measured);
    if (probe) report << "surface=" << (s.windowProbe ? "window" : "texture") << std::endl;
    while (window.is_open()) {
        window.process_events();
        if (!window.is_open()) break;
        if (!window.width() || !window.height() || IsIconic(hwnd)) {
            if (!track.paused) { track.pause(true); automaticPause = true; }
            std::this_thread::sleep_for(std::chrono::milliseconds(80));
            last = Clock::now();
            continue;
        }
        if (automaticPause) {
            track.pause(false);
            automaticPause = false;
            dirty = true;
        }
        if (!offscreen && (width != window.width() || height != window.height())) {
            width = window.width();
            height = window.height();
            renderer.wait_idle();
            if (!renderer.resize(width,height) || !scene.pipeline.resize(renderer,width,height))
                throw std::runtime_error("Resize: " + renderer.last_error() + scene.pipeline.last_error());
            dirty = true;
        }
        auto now = Clock::now();
        const auto dt = s.benchmark ? 1./60 : std::chrono::duration<double>(now-last).count();
        last = now;
        const double oldTime = track.time;
        if (frames) track.tick(dt);
        if (track.time<oldTime || track.time-oldTime>.2)
            scene.pipeline.invalidate_history();
        if (panel.active()) {
            PanelFrame p;
            p.fps=fps;
            if (s.windowProbe && frames>firstCheck+1) {
                double seconds=std::chrono::duration<double>(now-epoch).count();
                if (seconds>0) p.fps=int((frames-firstCheck-1)/seconds+.5);
            }
            p.time=track.time;
            p.duration=track.duration;
            p.width=width;
            p.height=height;
            p.sourceWidth=scene.pipeline.render_width();
            p.sourceHeight=scene.pipeline.render_height();
            p.samples=scene.pipeline.anti_aliasing().samples;
            p.solo=s.solo;
            p.paused=track.paused;
            p.hasAudio=bool(track.voice);
            p.muted=track.muted;
            p.physics=scene.physics;
            p.dxr=scene.dxr;
            p.gi=s.indirect;
            p.ngx=scene.pipeline.dlss_active();
            p.available=renderer.capabilities().supportsDlss;
            panel.draw(s,p,frames==firstCheck ? &report : nullptr);
            if (p.switchDance) return restart(Action::Switch);
            if (p.reconfigure) return restart(Action::Configure);
            if (p.togglePause) track.pause(!track.paused);
            if (p.toggleMute) track.mute();
            if (p.togglePhysics) scene.set_physics(!scene.physics);
            if (p.seek) track.seek(p.time);
            if (s.windowProbe && (p.seek || p.togglePause || p.togglePhysics || p.resetHistory))
                report<<"ui_input=1 time="<<track.time<<" physics="<<scene.physics<<std::endl;
            if (p.seek || p.resetHistory || p.togglePhysics || scene.active!=(s.rays && scene.dxr))
                scene.pipeline.invalidate_history();
            scene.active = s.rays && scene.dxr;
            scene.pipeline.set_ray_lighting_active(scene.active);
        }
        if (!probe) {
            const bool focused = GetForegroundWindow()==hwnd && !panel.capture_keyboard();
            const auto pressed = [&](int key) {
                const bool down = focused && (GetAsyncKeyState(key) & 0x8000);
                const bool fire = down && !previous[key];
                previous[key] = down;
                dirty |= fire;
                return fire;
            };
            if (pressed(VK_ESCAPE)) break;
            if (pressed(VK_F2)) return restart(Action::Switch);
            if (pressed(VK_SPACE)) track.pause(!track.paused);
            if (pressed('M')) track.mute();
            if (pressed('F')) {
                fog = !fog;
                if (fog && !s.fogDensity) s.fogDensity = .016f;
            }
            if (pressed('P')) scene.set_physics(!scene.physics);
            if (pressed('L') && scene.dxr) {
                s.rays = scene.active = !scene.active;
                scene.pipeline.set_ray_lighting_active(scene.active);
            }
            if (pressed('C')) wide = !wide;
            if (pressed('R') || pressed(VK_HOME)) track.seek(0);
            if (pressed(VK_LEFT)) track.seek(track.time-5);
            if (pressed(VK_RIGHT)) track.seek(track.time+5);
            if (pressed(VK_UP)) zoom = std::max(.75f,zoom-.075f);
            if (pressed(VK_DOWN)) zoom = std::min(1.45f,zoom+.075f);
            if (pressed('A')) yaw = std::max(-.55f,yaw-.075f);
            if (pressed('D')) yaw = std::min(.55f,yaw+.075f);
            if (pressed('0')) { wide = false; zoom = 1; yaw = 0; }
            if (dirty)
                SetWindowTextW(hwnd,caption(track,fps,fog,scene).c_str());
            if (dirty) scene.pipeline.invalidate_history();
            if (track.paused && !dirty && !panel.active()) {
                std::this_thread::sleep_for(std::chrono::milliseconds(24));
                continue;
            }
        }
        dirty = false;
        const auto t = static_cast<float>(track.time);
        auto view = compose(scene.camera.sample(t),float(width)/height,wide,zoom,yaw,scene.solo);
        if (fog)
            view.fog = {s.fogDensity,t};
        const bool capture = probe && (frames == firstCheck || frames == firstCheck+measured);
        try {
            scene.draw(t,std::clamp(float(dt),.001f,.1f),view,offscreen,s);
        } catch (const std::exception &) {
            if (probe || s.dlss==DlssMode::Off || !scene.pipeline.dlss_active() ||
                renderer.capabilities().supportsDlss) throw;
            // A driver may reject a mode at first evaluation despite the capability query.
            s.dlss=DlssMode::Off;
            return restart(Action::Configure);
        }
        if (probe && frames>firstCheck)
            frameMs[frames-firstCheck-1] = std::chrono::duration<double,std::milli>(Clock::now()-now).count();
        if (frames == firstCheck) {
            scene.totals = {};
            if (probe) {
                first = inspect();
                for (const auto &pass : renderer.graph().pass_timings())
                    report << pass.name << "=" << pass.drawCalls << " ";
                report << std::endl;
            }
            if (!firstCheck) track.pause(s.hold);
            epoch = last = Clock::now();
        } else if (!frames) {
            track.pause(false);
        } else if (capture) {
            renderer.wait_idle();
            const double elapsed = std::chrono::duration<double>(Clock::now()-epoch).count();
            auto image = inspect();
            if (offscreen && (image.width != s.width || image.height != s.height))
                throw std::runtime_error("Rendered image size differs from requested size");
            if (image.width != first.width || image.height != first.height ||
                image.data.size() != first.data.size())
                throw std::runtime_error("Unexpected frame dimensions");
            std::size_t changed{}, lit{};
            for (std::size_t i = 0; i < image.data.size(); i+=4) {
                if (std::abs(int(image.data[i+1]) - int(first.data[i+1])) > 6)
                    ++changed;
                if (std::max({image.data[i],image.data[i+1],image.data[i+2]}) > 72)
                    ++lit;
            }
            report << "frames=" << measured << " elapsed=" << elapsed << " fps=" << measured/elapsed
                   << " changed=" << changed << " lit=" << lit << " playback=" << track.time << std::endl;
            std::sort(frameMs.begin(),frameMs.end());
            const auto &m = scene.totals;
            auto percentile = [&](int pct) { return frameMs[(measured*pct+99)/100-1]; };
            report << "fixed_clock=" << s.benchmark << " p50_ms=" << percentile(50)
                   << " p95_ms=" << percentile(95) << " p99_ms=" << percentile(99)
                   << " over_budget=" << (frameMs.end()-std::upper_bound(frameMs.begin(),frameMs.end(),1000./60))
                   << " anim_ms=" << m.animation/measured << " physics_sum_ms=" << m.physics/measured
                   << " upload_ms=" << m.upload/measured << " graph_ms=" << m.graph/measured
                   << " submit_ms=" << m.submit/measured << " steps=" << m.steps << " contacts=" << m.contacts
                   << " moved_bones_peak=" << m.moving << " angle_peak_deg=" << m.angle*180/math::Pi << std::endl;
            report << "cloth_sum_ms=" << m.cloth/measured << " cloth_contacts=" << m.clothContacts
                   << " inside_before=" << m.before << " inside_after=" << m.after
                   << " depth_before=" << m.depthBefore << " depth_after=" << m.depthAfter << std::endl;
            if (scene.active) {
                const auto &rt = scene.pipeline.ray_lighting_stats();
                report << "DXR=" << (rt.execution==RayExecution::DXR11)
                       << " triangles=" << rt.triangles << " primary=" << rt.primary
                       << " hits=" << rt.hits << " reflected=" << rt.reflections
                       << " visibility=" << rt.visibility << " indirect=" << rt.indirect
                       << " transfer=" << (rt.gpuTransfer ? "gpu-shared" : "cpu-copy") << std::endl;
                if (rt.execution!=RayExecution::DXR11 || !rt.hits)
                    throw std::runtime_error("Hardware ray tracing did not execute");
            }
            if (lit < image.width*image.height/100)
                throw std::runtime_error("Presentation is black or shows only the clear color");
            if (changed < image.width*image.height/200 || std::abs(track.time-s.start) < .01)
                throw std::runtime_error("Motion did not advance");
            if (s.windowProbe) report<<"panel_tab="<<s.tab<<" neon="<<s.neon<<" bloom="<<s.bloom
                                     <<" key="<<s.keyLight<<" fog="<<s.fogDensity<<std::endl;
            report << "ngx_active=" << scene.pipeline.dlss_active()
                   << " render=" << scene.pipeline.render_width() << "x" << scene.pipeline.render_height()
                   << " output=" << width << "x" << height << std::endl;
            save_live_check(s.probe,image);
            return Action::Exit;
        }
        ++frames;
        ++count;
        if (!probe) {
            const double elapsed = std::chrono::duration<double>(now-epoch).count();
            if (elapsed > 1) {
                fps = int(count/elapsed+.5);
                epoch = now;
                count = 0;
                SetWindowTextW(hwnd,caption(track,fps,fog,scene).c_str());
            }
            // Keep fast GPUs from running the sample unbounded at high refresh rates.
            if (track.paused)
                std::this_thread::sleep_until(last+std::chrono::milliseconds(32));
            else if (!s.uncapped)
                std::this_thread::sleep_until(last+std::chrono::microseconds(16300));
        }
    }
    if (probe) throw std::runtime_error("Probe closed before presentation");
    return Action::Exit;
}

void run(const Settings &initial, std::ostream &report) {
    platform::Window window;
    if (!window.create({"Shinkou / MMD",initial.width,initial.height,false,false,initial.api==BackendApi::Vulkan}))
        throw std::runtime_error("Cannot create Shinkou window");
    RenderBackendConfig backend{window.native_handle(),window.width(),window.height(),
                                !initial.uncapped && (initial.probe.empty() || initial.windowProbe)};
    backend.enableDlss = initial.dlss!=DlssMode::Off || initial.probe.empty() || initial.windowProbe;
    if (initial.portable) backend.adapter.vendor = GpuVendor::Nvidia;
    Renderer renderer(initial.api,backend);
    if (!renderer.initialize() || !renderer.capabilities().deviceReady)
        throw std::runtime_error("Cannot initialize native graphics: " + renderer.last_error());
    ControlPanel panel;
    if (initial.probe.empty() || initial.windowProbe)
        panel.open(renderer,window.native_handle());
    Settings current = initial;
    for (;;) {
        const auto action = play(current,report,window,renderer,panel);
        if (action==Action::Exit) break;
        if (action==Action::Configure) continue;
        current.solo = !current.solo;
        current.motion.clear();
        current.music.clear();
        current.models = {};
        if (current.solo == initial.solo) {
            current.motion=initial.motion;
            current.music=initial.music;
            current.models=initial.models;
        }
        current.resolve_paths();
        current.zoom = 1;
        current.yaw = 0;
        current.wide = initial.wide;
        current.cameraChosen = false;
    }
}
} // namespace
} // namespace shinkou::mmd

int WINAPI WinMain(HINSTANCE, HINSTANCE, LPSTR, int) {
    using namespace shinkou::mmd;
    Settings options;
    int argc = 0;
    auto args = CommandLineToArgvW(GetCommandLineW(),&argc);
    if (!args) return 1;
    const auto com = CoInitializeEx(nullptr,COINIT_MULTITHREADED);
    std::ofstream report;
    int status = 0;
    try {
        options.parse(argc,args);
        if (!options.probe.empty()) {
            const std::filesystem::path log = options.probe.wstring()+L".log";
            if (std::filesystem::exists(options.probe) || std::filesystem::exists(log))
                throw std::runtime_error("Probe files already exist");
            report.open(log);
            if (!report) throw std::runtime_error("Cannot write probe log");
        }
        run(options,report);
    } catch (const std::exception &e) {
        if (!options.probe.empty())
            report << "ERROR " << e.what() << std::endl;
        else {
            const auto reason = std::filesystem::u8path(e.what()).wstring();
            MessageBoxW(nullptr,reason.c_str(),L"Shinkou | MMD",MB_OK|MB_ICONERROR);
        }
        status = 1;
    }
    LocalFree(args);
    if (SUCCEEDED(com)) CoUninitialize();
    return status;
}
