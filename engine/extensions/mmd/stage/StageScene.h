#pragma once
#include "ControlPanel.h"
#include "MmdMesh.h"
#include "Stage.h"
#include "shinkou/audio/AudioSystem.h"
#include "shinkou/jobs/JobSystem.h"
#include "shinkou/mmd/Camera.h"
#include "shinkou/mmd/Motion.h"
#include "shinkou/platform/Window.h"
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <ostream>
#include <shlobj.h>
#include <stdexcept>
#include <windows.h>

namespace shinkou::mmd::stage {
namespace fs = std::filesystem;
using namespace render;
using Clock = std::chrono::steady_clock;
struct StageSettings : Controls {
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

    void resolve_paths() {
        if (solo) {
            if (portable && motion.empty())
                motion = bundle / "review";
            if (motion.empty()) {
                PWSTR desktop{};
                const auto result = SHGetKnownFolderPath(FOLDERID_Desktop, 0, nullptr, &desktop);
                if (FAILED(result))
                    throw std::runtime_error("Use --motion to specify the VMD directory");
                motion = fs::path(desktop) / L"review";
                CoTaskMemFree(desktop);
            }
            if (soloModel.empty())
                soloModel = assets / L"动作文件/MIKU/model.pmx";
            models[0] = soloModel;
            if (music.empty() && fs::is_regular_file(motion / L"motion.wav"))
                music = motion / L"motion.wav";
            return;
        }
        if (motion.empty())
            motion = assets / L"动作文件/Everybody (T7L's Edit)";
        if (music.empty())
            music = motion / "everybody.wav";
        if (models[0].empty())
            models[0] = assets / L"动作文件/HUTAO/胡桃.pmx";
        if (models[1].empty())
            models[1] = assets / L"流萤/星穹铁道—流萤·春日手信/星穹铁道—流萤·春日手信.pmx";
        if (models[2].empty())
            models[2] = assets / L"遐蝶/星穹铁道—遐蝶3.pmx";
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
    float timeOffset{};

    void load(const fs::path &pmx, const fs::path &vmd, int slot, std::ostream &report) {
        std::string reason;
        if (!load_pmx(pmx, model, reason))
            throw std::runtime_error(pmx.u8string() + "\n" + reason);
        if (!motion.load(vmd, model, reason))
            throw std::runtime_error(vmd.u8string() + "\n" + reason);
        // The three files were authored against rigs with different root origins.
        // Lock a single correction at time zero so later head/torso motion is untouched.
        math::Vec3 rest, head;
        if (!motion.bone_position(u8"頭", rest))
            throw std::runtime_error("PMX rig needs a head bone: " + model.name);
        scale = std::clamp(14.f / std::max(1.f, rest.y), .6f, 1.6f);
        motion.set_skirt_collision(true);
        motion.sample(0, vertices);
        motion.bone_position(u8"頭", head);
        if (slot < 0) {
            // Authored solo camera and root motion share native MMD units.
            // Never anchor a moving dancer to the trio's fixed head positions.
            scale = 1;
            offset = {};
            report << model.name << " vertices=" << vertices.size()
                   << " duration=" << motion.duration() << " root head=" << head.x << "," << head.y
                   << "," << head.z << std::endl;
            return;
        }
        const math::Vec3 anchor{(slot - 1) * 5.35f, slot == 1 ? 11.1f : 9.55f,
                                slot == 1 ? 2.35f : 0.f};
        offset = anchor - head * scale;
        // Fit the riser to the kneeling pose. Hair, ribbons and trailing fabric
        // should not raise the character off the floor.
        std::vector<bool> leg;
        for (const auto &bone : model.bones)
            leg.push_back(bone.name.find(u8"足") != std::string::npos ||
                          bone.name.find(u8"ひざ") != std::string::npos ||
                          bone.name.find(u8"つま先") != std::string::npos);
        float lowest = head.y, front = head.z + 20, back = head.z - 20;
        for (std::size_t i = 0; i < vertices.size(); ++i) {
            const auto &v = model.vertices[i];
            const auto j = std::max_element(v.weights.begin(), v.weights.end()) - v.weights.begin();
            if (v.bones[j] < 0 || !leg[v.bones[j]])
                continue;
            const auto &p = vertices[i].position;
            lowest = std::min(lowest, p.y);
            front = std::min(front, p.z);
            back = std::max(back, p.z);
        }
        if (front <= back) {
            const float y = lowest * scale + offset.y;
            offset.y += std::max(.18f - y, 0.f);
            platform = {anchor.x, std::max(.18f, y), (front + back) * .5f * scale + offset.z};
        } else {
            platform = {anchor.x, .18f, anchor.z};
        }
        report << model.name << " vertices=" << vertices.size()
               << " materials=" << model.materials.size() << " riser=" << platform.y << ","
               << platform.z << " duration=" << motion.duration() << " head=" << head.x << ","
               << head.y << "," << head.z << " scale=" << scale << std::endl;
    }

    void sample(float time, jobs::JobSystem *workers = nullptr) {
        motion.sample(std::max(0.f, time + timeOffset), vertices, workers);
        math::Vec3 left, right;
        if (motion.bone_position(u8"左目", left) && motion.bone_position(u8"右目", right) &&
            motion.bone_rotation(u8"頭", face.rotation)) {
            face.eyeCenter = (left + right) * (.5f * scale) + offset;
            face.eyeSpacing = math::Length(left - right) * scale;
        }
        if (scale != 1 || math::LengthSquared(offset) > 0)
            for (auto &v : vertices)
                v.position = v.position * scale + offset;
    }
};

struct Transport {
    audio::AudioSystem audio{audio::create_audio_backend()};
    audio::AudioVoiceId voice{};
    double duration{}, time{};
    bool paused{}, muted{};

    void open(const StageSettings &s, float seconds, std::ostream &report) {
        duration = seconds;
        muted = s.muted;
        if (!s.noAudio && !s.music.empty() && audio.initialize() && audio.supports_cursor()) {
            auto id = audio.load(s.music);
            if (id) {
                const auto info = audio.asset_info(id);
                audio::AudioPlayParams play;
                play.startPaused = play.loop = true;
                play.volume = muted ? 0.f : .35f;
                voice = audio.play(id, play);
                if (voice && info.durationKnown && info.durationSeconds > 0)
                    duration = info.durationSeconds;
            }
        }
        if (!(duration > 0))
            throw std::runtime_error("No playable motion or soundtrack");
        seek(s.start);
        report << "transport=" << (voice ? "audio" : "steady_clock") << " duration=" << duration
               << std::endl;
    }
    void seek(double next) {
        time = std::clamp(next, 0., std::max(0., duration - .001));
        if (voice)
            audio.seek(voice, time);
    }
    void pause(bool value) {
        paused = value;
        if (!voice)
            return;
        if (paused)
            audio.pause(voice);
        else
            audio.resume(voice);
    }
    void mute() {
        muted = !muted;
        if (voice)
            audio.set_volume(voice, muted ? 0.f : .35f);
    }
    void tick(double dt) {
        if (voice) {
            audio.update(static_cast<float>(dt));
            const auto state = audio.state(voice);
            if (state == audio::AudioVoiceState::Invalid ||
                state == audio::AudioVoiceState::Finished ||
                state == audio::AudioVoiceState::Stopped)
                voice = 0;
        }
        if (!paused)
            time = voice ? audio.cursor_seconds(voice) : std::fmod(time + dt, duration);
    }
};

inline RenderView compose(const CameraPose &camera, float aspect, bool wide, float zoom, float yaw,
                          bool solo) {
    CameraComponent lens;
    lens.nearPlane = 1;
    lens.farPlane = 120;
    lens.verticalFieldOfView = std::clamp(camera.fovDegrees, 12.f, 90.f) * math::Pi / 180;
    lens.orthographic = camera.orthographic;
    math::Transform pose;
    pose.rotation = math::FromAxisAngle({0, 1, 0}, yaw - camera.rotation.y) *
                    math::FromAxisAngle({1, 0, 0}, camera.rotation.x + (wide ? .09f : 0.f)) *
                    math::FromAxisAngle({0, 0, 1}, -camera.rotation.z);
    const float framing = solo ? (wide ? 1.48f : 1.09f) : (wide ? 2.14f : 1.135f);
    const auto target = camera.target + math::Vec3{0, solo ? 0.f : (wide ? -4.35f : .08f), 0};
    const auto axis = math::Rotate(pose.rotation, {0, 0, camera.distance > 0 ? 1.f : -1.f});
    float distance =
        std::max(std::abs(camera.distance), 1.f) * framing * zoom * std::max(1.f, 1.68f / aspect);
    // Extra framing distance must not pull a low VMD shot under the floor.
    // Dolly along the existing view axis so the target and roll stay fixed.
    constexpr float clearance = .35f;
    if (axis.y < 0 && target.y > clearance && target.y + axis.y * distance < clearance)
        distance = (target.y - clearance) / -axis.y;
    lens.farPlane = std::max(lens.farPlane, distance + 40);
    lens.orthographicSize = 2.f * distance * std::tan(lens.verticalFieldOfView * .5f);
    pose.position = target + axis * distance;
    return make_render_view(lens, pose, aspect);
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

    explicit Scene(Renderer &r) : renderer(r) {
    }
    ~Scene() {
        renderer.wait_idle();
        pipeline.release(renderer);
        for (auto &person : cast)
            person.mesh.release(renderer);
        stage.release(renderer);
        if (checkTarget)
            renderer.destroy_resource(checkTarget);
    }

    void create(const StageSettings &s, unsigned width, unsigned height, std::ostream &report) {
        solo = s.solo;
        StandardRenderPipelineDesc config;
        config.width = width;
        config.height = height;
        const bool temporal = s.dlss != DlssMode::Off;
        config.taa = config.motionVectors = config.temporalJitter = temporal;
        config.dlss = s.dlss;
        config.ssr = config.exposure = config.ssao = false;
        config.depthPrepass = !temporal && s.msaa > 1;
        config.halfResolutionFog = !s.fullFog;
        config.antiAliasing.mode =
            temporal     ? (s.dlss == DlssMode::DLAA ? AntiAliasing::DLAA : AntiAliasing::DLSS)
            : s.msaa > 1 ? AntiAliasing::MSAA
            : s.postAA == L"smaa" ? AntiAliasing::SMAA
            : s.postAA == L"fxaa" ? AntiAliasing::FXAA
                                  : AntiAliasing::Off;
        config.antiAliasing.samples = temporal ? 1u : s.msaa;
        config.fxaaAfterMsaa = s.postAA == L"fxaa";
        config.smaaAfterMsaa = s.postAA == L"smaa";
        config.antiAliasing.smaaThreshold = .065f;
        config.antiAliasing.fxaaThreshold = .105f;
        config.antiAliasing.fxaaMinThreshold = .025f;
        config.display.toneMapper = ToneMapper::Linear;
        config.anisotropy = 4;
        config.shadows = {3072, 1, 65.f, .00018f, true};
        config.shadows.focusCenter = {0, 9, solo ? -7.f : 0.f};
        config.shadows.focusRadius = solo ? 24.f : 15.f;
        config.bloom = true;
        PostProcessStageDesc bloom;
        bloom.kind = PostProcessStageKind::Bloom;
        bloom.parameters = BloomStageParameters{1.08f, .28f, s.bloom, 5, .78f};
        config.imageParameters.push_back(bloom);
        if (s.requestRt) {
            auto &rt = config.rayLighting;
            rt.realtimeDxr = rt.reflections = true;
            rt.globalIllumination = s.indirect;
            rt.indirectStrength = s.indirectLight;
            rt.probeCenter = {0, 10, solo ? -7.f : 0.f};
            rt.probeHalfExtent = {14, 10, solo ? 21.f : 11.f};
            rt.samples = s.rtSamples;
            rt.maxDimension = s.rtWidth;
            rt.denoise = true;
            rt.bias = .012f;
            rt.reflectionStrength = s.reflections;
            rt.localSpecularStrength = s.specular;
            rt.environment = {.003f, .004f, .012f};
        }
        if (!pipeline.initialize(renderer, config)) {
            if (!s.requestRt || s.requireRt)
                throw std::runtime_error("Pipeline initialization: " + pipeline.last_error());
            report << "DXR unavailable: " << pipeline.last_error() << std::endl;
            config.rayLighting = {};
            if (!pipeline.initialize(renderer, config))
                throw std::runtime_error("Pipeline initialization: " + pipeline.last_error());
        }
        dxr = config.rayLighting.realtimeDxr;
        active = dxr && s.rays;
        pipeline.set_ray_lighting_active(active);
        report << "aa=" << to_string(pipeline.anti_aliasing().active)
               << " ngx=" << pipeline.dlss_active() << " requested=" << int(s.dlss)
               << " note=" << pipeline.anti_aliasing().reason << std::endl;
        const unsigned rw = pipeline.render_width(), rh = pipeline.render_height();
        const float scale = std::min(1.f, float(s.rtWidth) / std::max(rw, rh));
        report << "scene=" << rw << "x" << rh << " msaa=" << pipeline.anti_aliasing().samples
               << " half_fog=" << config.halfResolutionFog << " smaa="
               << (pipeline.anti_aliasing().active == AntiAliasing::SMAA ||
                   (pipeline.anti_aliasing().active == AntiAliasing::MSAA && config.smaaAfterMsaa))
               << " fxaa="
               << (pipeline.anti_aliasing().active == AntiAliasing::FXAA ||
                   (pipeline.anti_aliasing().active == AntiAliasing::MSAA && config.fxaaAfterMsaa))
               << " dxr_size=" << (active ? unsigned(rw * scale + .5f) : 0) << "x"
               << (active ? unsigned(rh * scale + .5f) : 0) << " spp=" << (active ? s.rtSamples : 0)
               << " physics=" << s.physics << " fog=" << s.fogDensity << std::endl;
        std::string error;
        if (!camera.load(s.motion / "camera.vmd", error))
            throw std::runtime_error("Camera: " + error);
        duration = camera.duration();
        report << "camera_keys=" << camera.key_count() << " duration=" << duration << std::endl;
        cast.resize(solo ? 1 : 3);
        std::array<math::Vec3, 3> platforms{};
        const char *tracks[] = {"left.vmd", "middle.vmd", "right.vmd"};
        for (std::size_t i = 0; i < cast.size(); ++i) {
            auto &person = cast[i];
            person.load(s.models[i], s.motion / (solo ? "motion.vmd" : tracks[i]),
                        solo ? -1 : int(i), report);
            person.motion.set_cloth_enabled(s.cloth);
            platforms[i] = person.platform;
            person.sample(s.start);
            duration = std::max(duration, person.motion.duration());
            if (!person.mesh.create(renderer, pipeline, world, s.models[i], person.model,
                                    person.vertices, error, s.outline))
                throw std::runtime_error(person.model.name + ": " + error);
        }
        set_physics(s.physics);
        for (const auto &person : cast) {
            const auto stats = person.motion.physics_stats();
            report << person.model.name << " bodies=" << person.model.rigidBodies.size()
                   << " dynamic=" << stats.dynamicBodies << " joints=" << stats.joints << "/"
                   << person.model.joints.size() << " soft=" << person.model.softBodyCount
                   << " cloth_nodes=" << stats.clothVertices << " cloth_edges=" << stats.clothEdges
                   << std::endl;
        }
        if (!stage.create(renderer, pipeline, world, platforms, solo))
            throw std::runtime_error("Stage: " + pipeline.last_error() + renderer.last_error());
        if (!s.probe.empty() && !s.windowProbe) {
            checkTarget = renderer.create_texture({width, height, 1, 1, "bgra8", true, false, {}});
            if (!checkTarget)
                throw std::runtime_error(renderer.last_error());
        }
    }

    // The editor records into its existing graph. Only the standalone player submits.
    void record(float t, float dt, const RenderView &view, ResourceHandle target,
                const Controls &fx, bool samplePose = true) {
        auto stamp = Clock::now();
        auto split = [&]() {
            auto now = Clock::now();
            double ms = std::chrono::duration<double, std::milli>(now - stamp).count();
            stamp = now;
            return ms;
        };
        if (samplePose && cast.size() == 1) {
            cast.front().sample(t, &jobs);
            totals.animation += split();
        } else if (samplePose && !cast.empty()) {
            // Each performer owns its physics world, upload storage and retained
            // vertices. Snapshot the latter before dispatching any worker.
            std::array<const BufferDesc *, 3> current{};
            std::array<MmdMesh::PoseUpdate, 3> updates{};
            std::array<jobs::Counter, 3> done;
            if (cast.size() > done.size())
                throw std::runtime_error("MMD stage supports at most three performers");
            for (std::size_t i = 0; i < cast.size(); ++i)
                current[i] = cast[i].mesh.current_pose(renderer);
            const auto prepare = [&](std::size_t i) {
                auto &person = cast[i];
                person.sample(t, &jobs);
                updates[i] = person.mesh.prepare_update(current[i], person.vertices);
            };
            try {
                // Leave the first performer on this thread. Its upload can
                // start while the other two are still animating their hulls.
                for (std::size_t i = cast.size() - 1; i > 0; --i)
                    jobs.submit([&prepare, i] { prepare(i); }, &done[i]);
                prepare(0);
                for (std::size_t i = 0; i < cast.size(); ++i) {
                    if (i) {
                        jobs.wait(done[i]);
                        if (auto error = jobs.take_exception())
                            std::rethrow_exception(error);
                    }
                    totals.animation += split();
                    auto &person = cast[i];
                    if (!person.mesh.submit_update(renderer, person.face, updates[i]))
                        throw std::runtime_error("Vertex update: " + renderer.last_error());
                    totals.upload += split();
                }
            } catch (...) {
                // Never let a worker outlive the local snapshots or counters.
                for (auto &counter : done)
                    jobs.wait(counter);
                jobs.take_exception();
                throw;
            }
        }
        std::size_t moving = 0;
        for (const auto &person : cast) {
            const auto stats = person.motion.physics_stats();
            totals.physics += stats.milliseconds;
            totals.cloth += stats.clothMilliseconds;
            totals.clothContacts += stats.clothContacts;
            totals.before += stats.clothInsideBefore;
            totals.after += stats.clothInsideAfter;
            totals.depthBefore = std::max(totals.depthBefore, stats.penetrationBefore);
            totals.depthAfter = std::max(totals.depthAfter, stats.penetrationAfter);
            totals.steps += stats.steps;
            totals.contacts += stats.contacts;
            moving += stats.movedBones;
            totals.angle = std::max(totals.angle, stats.maxAngle);
        }
        totals.moving = std::max(totals.moving, moving);
        stage.light(world, t, solo ? cast.front().face.eyeCenter : math::Vec3{0, 10, 0},
                    fx.keyLight, fx.neon);
        pipeline.set_bloom_intensity(fx.bloom);
        if (dxr)
            pipeline.set_ray_intensities(fx.reflections, fx.specular, fx.indirectLight);
        if (samplePose && cast.size() == 1 &&
            !cast.front().mesh.update(renderer, cast.front().vertices, cast.front().face))
            throw std::runtime_error("Vertex update: " + renderer.last_error());
        totals.upload += split();
        if (!pipeline.build_world(renderer, world, target, dt, &view))
            throw std::runtime_error("Build: " + pipeline.last_error() + renderer.last_error());
        totals.graph += split();
    }

    void draw(float t, float dt, const RenderView &view, bool snapshot, const Controls &fx) {
        renderer.begin_graph();
        record(t, dt, view, snapshot ? checkTarget : ResourceHandle{}, fx);
        const auto start = Clock::now();
        renderer.submit(&jobs);
        totals.submit += std::chrono::duration<double, std::milli>(Clock::now() - start).count();
        pipeline.complete_frame(renderer.last_error().empty());
        if (!renderer.last_error().empty())
            throw std::runtime_error("Present: " + renderer.last_error());
    }

    TextureReadback inspect() {
        TextureReadback image;
        if (!renderer.read_texture({checkTarget}, image) || !image.valid())
            throw std::runtime_error("Readback: " + renderer.last_error());
        return image;
    }
};

} // namespace shinkou::mmd::stage
