#include "../LiveCheck.h"
#include "Court.h"
#include "Locomotion.h"
#include "MmdMesh.h"
#include "OrbitCamera.h"
#include "SampleAssets.h"
#include "SceneInput.h"
#include "shinkou/jobs/JobSystem.h"
#include "shinkou/mmd/Motion.h"
#include "shinkou/platform/FrameThread.h"
#include "shinkou/platform/Window.h"
#include "shinkou/ui/Performance.h"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <fstream>
#include <shellapi.h>
#include <stdexcept>

namespace shinkou::locomotion {
namespace {
using namespace render;
namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;

struct Settings {
    fs::path model{DefaultModel};
    fs::path motion{DefaultMotions};
    fs::path probe, trace;
    bool dynamics{true}, benchmark{};
    int benchmarkHz{60};
    void parse(int argc, wchar_t **args) {
        for (int i = 1; i < argc; ++i) {
            std::wstring arg = args[i];
            if (arg == L"--benchmark") {
                benchmark = true;
                continue;
            }
            if (arg == L"--no-physics") {
                dynamics = false;
                continue;
            }
            if (++i == argc)
                throw std::runtime_error("Missing option value");
            if (arg == L"--model")
                model = args[i];
            else if (arg == L"--motions")
                motion = args[i];
            else if (arg == L"--probe")
                probe = args[i];
            else if (arg == L"--trace")
                trace = args[i];
            else if (arg == L"--benchmark-hz") {
                const std::wstring rate = args[i];
                if (rate.empty() || rate.size() > 4 ||
                    rate.find_first_not_of(L"0123456789") != std::wstring::npos)
                    throw std::runtime_error("Expected a numeric benchmark rate");
                benchmarkHz = std::stoi(rate);
                if (benchmarkHz < 60 || benchmarkHz > 1000)
                    throw std::runtime_error("Benchmark rate must be between 60 and 1000 Hz");
                benchmark = true;
            } else
                throw std::runtime_error("Unknown option");
        }
    }
};

struct Scene {
    Renderer &renderer;
    World world;
    StandardRenderPipeline pipeline;
    Court court;
    mmd::PmxModel model;
    mmd::MotionPlayer skin;
    mmd::MmdMesh mesh;
    Motions motions;
    std::unique_ptr<Character> actor;
    std::vector<PbrMeshVertex> vertices;
    jobs::JobSystem workers{2};
    ResourceHandle texture{};
    unsigned width{}, height{};
    OrbitCamera orbit;
    math::Vec3 previous{}, lag{};
    float lift{}, jump{};
    explicit Scene(Renderer &r) : renderer(r) {
    }
    ~Scene() {
        renderer.wait_idle();
        pipeline.release(renderer);
        mesh.release(renderer);
        court.release(renderer);
        if (texture)
            renderer.destroy_resource(texture);
    }

    void create(const Settings &settings, unsigned w, unsigned h) {
        width = w;
        height = h;
        std::string error;
        if (!mmd::load_pmx(settings.model, model, error))
            throw std::runtime_error(settings.model.u8string() + ": " + error);
        motions = import_anbi(settings.motion, skin.bind_model(model));
        actor = std::make_unique<Character>(motions);
        if (settings.dynamics && !skin.set_physics_enabled(true))
            throw std::runtime_error("PMX secondary motion unavailable. Use --no-physics.");
        skin.set_skirt_collision(true);
        StandardRenderPipelineDesc desc;
        desc.width = w;
        desc.height = h;
        desc.ssao = desc.ssr = desc.taa = desc.bloom = desc.exposure = false;
        desc.motionVectors = desc.temporalJitter = desc.depthPrepass = false;
        desc.antiAliasing.mode = AntiAliasing::MSAA;
        desc.antiAliasing.samples = 4;
        desc.smaaAfterMsaa = true;
        desc.antiAliasing.smaaThreshold = .065f;
        desc.display.toneMapper = ToneMapper::Linear;
        desc.anisotropy = 4;
        desc.shadows = {2048, 1, 75.f, .00018f, true};
        desc.shadows.focusCenter = {0, 9, 0};
        desc.shadows.focusRadius = 32;
        desc.sky.enabled = true;
        desc.sky.horizon = {.65f, .82f, .94f};
        desc.sky.zenith = {.075f, .27f, .54f};
        if (!pipeline.initialize(renderer, desc))
            throw std::runtime_error("Pipeline: " + pipeline.last_error() + renderer.last_error());
        court.create(renderer, pipeline, world);
        if (!skin.deform_pose(actor->player().pose(), 0, vertices, &workers) ||
            !mesh.create(renderer, pipeline, world, settings.model, model, vertices, error))
            throw std::runtime_error("Character: " + error);
        if (!settings.probe.empty()) {
            texture = renderer.create_texture({width, height, 1, 1, "bgra8", true, false, {}});
            if (!texture)
                throw std::runtime_error(renderer.last_error());
        }
    }
    void resize(unsigned w, unsigned h) {
        renderer.wait_idle();
        if (!renderer.resize(w, h) || !pipeline.resize(renderer, w, h))
            throw std::runtime_error("Resize: " + renderer.last_error() + pipeline.last_error());
        width = w;
        height = h;
    }
    void deform() {
        if (!skin.deform_pose(actor->player().pose(), actor->clock(), vertices, &workers))
            throw std::runtime_error("Invalid FK pose");
    }
    void update(float dt) {
        deform();
        update_mesh(dt);
    }
    void update_mesh(float dt) {
        auto transform = actor->transform();
        // Exact first-order follow for a target travelling at uniform velocity
        // between frames. Simple lerp to the end point shimmers at uneven FPS.
        const float x = dt * 24.f;
        lag = x > 0 ? lag * std::exp(-x) + (transform.position - previous) * (-std::expm1(-x) / x)
                    : math::Vec3{};
        previous = transform.position;
        // Limit lag during very fast attacks. Keep the shadow volume close to the actor.
        transform.position = lag / std::sqrt(1.f + math::LengthSquared(lag) / 36.f);
        court.follow(world, previous - transform.position);
        float bottom = vertices.front().position.y, top = bottom;
        for (const auto &v : vertices) {
            bottom = std::min(bottom, v.position.y);
            top = std::max(top, v.position.y);
        }
        // Filter the floor correction through toe-off instead of releasing
        // the entire penetration in one frame as the supporting foot changes.
        const float contact = std::clamp(-bottom, 0.f, 1.4f);
        lift = dt > 0 ? lift + (contact - lift) *
                                   (1.f - std::exp(-(contact > lift ? 34.f : 14.f) * dt))
                      : contact;
        transform.position.y += lift;
        // A high jump can exceed twice the standing height. Leave the ordinary
        // gait inside a dead zone and bound lag on the way up and down.
        const float above = std::max(0.f, (top + bottom) * .5f - 10.8f);
        jump = std::clamp(jump + (above - jump) * (1 - std::exp(-25 * dt)), above - 1.5f,
                          above + 1.5f);
        mesh.set_pose(transform, true);
        anime::AnimeFacePose face;
        math::Vec3 left, right;
        if (skin.bone_position(u8"左目", left) && skin.bone_position(u8"右目", right) &&
            skin.bone_rotation(u8"頭", face.rotation)) {
            face.eyeSpacing = math::Length(left - right);
            face.eyeCenter =
                math::Rotate(transform.rotation, (left + right) * .5f) + transform.position;
            face.rotation = transform.rotation * face.rotation;
        }
        if (!mesh.update(renderer, vertices, face))
            throw std::runtime_error("Mesh update: " + renderer.last_error());
    }
    void draw(float dt) {
        build(dt);
        submit();
    }
    void build(float dt) {
        const float aspect = float(width) / height;
        CameraComponent lens;
        lens.nearPlane = .8f;
        lens.farPlane = 480;
        lens.verticalFieldOfView = .64f;
        auto camera = orbit.transform(aspect);
        camera.position.y += jump;
        auto view = make_render_view(lens, camera, aspect);
        renderer.begin_graph();
        if (!pipeline.build_world(renderer, world, texture, dt, &view))
            throw std::runtime_error("Frame: " + pipeline.last_error() + renderer.last_error());
    }
    void submit() {
        renderer.submit(&workers);
        pipeline.complete_frame(renderer.last_error().empty());
        if (!renderer.last_error().empty())
            throw std::runtime_error(renderer.last_error());
    }
    void capture(const fs::path &path) {
        draw(1.f / 60);
        TextureReadback pixels;
        if (!renderer.read_texture({texture}, pixels) || !pixels.valid())
            throw std::runtime_error("Readback: " + renderer.last_error());
        mmd::save_live_check(path, pixels);
    }
};

// Use the same CPU timings in the offscreen replay and, on request, during
// normal vsynced play. Samples are bounded and written only after rendering.
class FrameTrace {
    struct Sample {
        Action action;
        double frame, animation, dynamics, skin, upload, graph, submit, present;
        size_t steps;
        double interval;
    };
    std::vector<Sample> samples;
    size_t next{};

    static double ms(Clock::time_point a, Clock::time_point b) {
        return std::chrono::duration<double, std::milli>(b - a).count();
    }

  public:
    explicit FrameTrace(size_t capacity) : samples(capacity) {
    }
    bool enabled() const {
        return !samples.empty();
    }

    void render(Scene &scene, float dt, Clock::time_point start, double interval) {
        const auto animated = Clock::now();
        scene.deform();
        const auto deformed = Clock::now();
        scene.update_mesh(dt);
        const auto uploaded = Clock::now();
        scene.build(dt);
        const auto built = Clock::now();
        scene.submit();
        const auto end = Clock::now();
        const auto physics = scene.skin.physics_stats();
        const double present = ui::ui_performance().current(ui::UiStage::Present);
        samples[next % samples.size()] = {scene.actor->action(),
                                          ms(start, end),
                                          ms(start, animated),
                                          physics.milliseconds,
                                          ms(animated, deformed) - physics.milliseconds,
                                          ms(deformed, uploaded),
                                          ms(uploaded, built),
                                          ms(built, end) - present,
                                          present,
                                          physics.steps,
                                          interval};
        ++next;
    }

    void save(const fs::path &folder) const {
        fs::create_directories(folder);
        std::ofstream out(folder / "frames.csv");
        out << "frame,action,total_ms,animation_ms,physics_ms,skin_ms,mesh_ms,build_ms,submit_ms,"
               "present_ms,steps,interval_ms\n";
        for (size_t i = next - std::min(next, samples.size()); i < next; ++i) {
            const auto &s = samples[i % samples.size()];
            out << i << ',' << info(s.action).file << ',' << s.frame << ',' << s.animation << ','
                << s.dynamics << ',' << s.skin << ',' << s.upload << ',' << s.graph << ','
                << s.submit << ',' << s.present << ',' << s.steps << ',' << s.interval << '\n';
        }
        if (!out.flush())
            throw std::runtime_error("Cannot write frame trace");
    }
};

void benchmark(Scene &scene, const fs::path &folder, platform::Window &window, int hz) {
    platform::FrameThreadScope frameThread;
    frameThread.set_active(true);
    const float dt = 1.f / hz;
    const int warmup = hz * 3 / 2, count = hz * 12;
    FrameTrace trace(count);
    auto last = Clock::now();
    for (int frame = -warmup; frame < count; ++frame) {
        window.process_events();
        if (!window.is_open())
            throw std::runtime_error("Benchmark interrupted");
        Keys keys;
        // The input timeline runs at 60 ticks/s regardless of render rate.
        const int phase = frame < 0 ? 0 : (frame * 60 / hz) % 360;
        keys.w = phase < 100 || (phase >= 260 && phase < 310);
        keys.s = phase >= 100 && phase < 185;
        keys.run = phase < 160;
        keys.evade = phase == 260;
        keys.attack = phase >= 310;
        ui::ui_performance().begin_frame();
        const auto start = Clock::now();
        scene.orbit.rotate(.003f * (60.f / hz), 0);
        scene.orbit.update(dt);
        keys.cameraYaw = scene.orbit.yaw();
        scene.actor->tick(keys, dt);
        if (frame < 0) {
            scene.update(dt);
            scene.draw(dt);
        } else {
            trace.render(scene, dt, start,
                         std::chrono::duration<double, std::milli>(start - last).count());
        }
        last = start;
    }
    scene.renderer.wait_idle();
    trace.save(folder);
}

// The probe follows the same input, skinning and World path, without showing the window.
void verify(Scene &scene, const fs::path &folder) {
    auto simulate = [&](Keys keys, int frames, const char *name) {
        for (int i = 0; i < frames; ++i) {
            scene.orbit.update(1.f / 60);
            keys.cameraYaw = scene.orbit.yaw();
            scene.actor->tick(keys, 1.f / 60);
            keys.command = Action::Count;
            scene.update(1.f / 60);
            keys.evade = false;
        }
        scene.capture(folder / name);
    };
    scene.update(0);
    scene.draw(0);
    simulate({}, 1, "idle.png");
    Keys keys;
    keys.d = true;
    simulate(keys, 75, "walk.png");
    keys.run = true;
    simulate(keys, 24, "run.png");
    keys.evade = true;
    simulate(keys, 16, "front.png");
    simulate({}, 108, "recover.png");
    keys = {};
    keys.evade = true;
    simulate(keys, 12, "back.png");
    keys = {};
    keys.w = true;
    simulate(keys, 57, "forward.png");
    keys = {};
    keys.s = true;
    simulate(keys, 15, "turn.png");
    simulate({}, 32, "stop.png");
    scene.orbit.rotate(math::Pi, .08f);
    scene.orbit.zoom(1.f);
    simulate({}, 80, "orbit.png");
    keys = {};
    keys.attack = true;
    simulate(keys, 52, "combo.png");
    keys = {};
    keys.command = Action::Branch4;
    simulate(keys, 49, "jump.png");
    keys = {};
    keys.pause = true;
    scene.actor->tick(keys, 1.f / 60);
    const auto clock = scene.actor->clock();
    scene.actor->tick({}, 1.f / 60);
    if (!scene.actor->paused() || clock != scene.actor->clock())
        throw std::runtime_error("Pause failed");
    keys = {};
    keys.quit = true;
    scene.actor->tick(keys, 1.f / 60);
    if (!scene.actor->quit())
        throw std::runtime_error("Exit failed");
}

void run(const Settings &settings) {
    const bool probe = !settings.probe.empty();
    platform::Window window;
    if (!window.create({"Shinkou | Locomotion", 1280, 720, false, false, false}))
        throw std::runtime_error("Cannot create scene window");
    auto hwnd = static_cast<HWND>(window.native_handle());
    RenderBackendConfig config{window.native_handle(), window.width(), window.height(), !probe};
    Renderer renderer(BackendApi::DirectX11, config);
    if (!renderer.initialize() || !renderer.capabilities().deviceReady)
        throw std::runtime_error("DirectX 11: " + renderer.last_error());
    Scene scene(renderer);
    scene.create(settings, window.width(), window.height());
    if (!scene.orbit.attach(hwnd))
        throw std::runtime_error("Cannot attach orbit camera");
    SceneInput input(hwnd);
    if (probe) {
        // Exercise the real window callback without taking foreground focus.
        SendMessageW(hwnd, WM_KEYDOWN, 'W', 1);
        SendMessageW(hwnd, WM_KEYUP, 'W', 0xc0000001);
        if (!input.read(0).w)
            throw std::runtime_error("Missed short press");
        if (settings.benchmark)
            benchmark(scene, settings.probe, window, settings.benchmarkHz);
        else
            verify(scene, settings.probe);
        return;
    }
    auto &actor = *scene.actor;
    const auto title = [&] {
        std::wstring status = actor.paused() ? L"已暂停" : info(actor.action()).label;
        SetWindowTextW(hwnd, (L"Shinkou  /  千咲    ·    " + status +
                              L"       WASD 移动   Shift 跑   空格 闪避   左键 连击   右键 视角   "
                              L"滚轮 缩放   R 复位   P 暂停   Esc 退出")
                                 .c_str());
    };
    scene.update(0);
    scene.draw(0);
    title();
    FrameTrace trace(settings.trace.empty() ? 0 : 16384);
    platform::FrameThreadScope frameThread;
    ShowWindow(hwnd, SW_SHOWNORMAL);
    auto last = Clock::now();
    while (window.is_open()) {
        window.process_events();
        if (!window.is_open())
            break;
        if (IsIconic(hwnd) || GetForegroundWindow() != hwnd || !window.width() ||
            !window.height()) {
            frameThread.set_active(false);
            Sleep(32);
            last = Clock::now();
            continue;
        }
        frameThread.set_active(!actor.paused());
        if (trace.enabled())
            ui::ui_performance().begin_frame();
        auto now = Clock::now();
        const auto elapsed = std::chrono::duration<double>(now - last).count();
        float dt = std::clamp(float(elapsed), 0.f, .1f);
        last = now;
        auto action = actor.action();
        bool paused = actor.paused();
        if (!paused)
            scene.orbit.update(dt);
        actor.tick(input.read(scene.orbit.yaw()), dt);
        if (paused != actor.paused())
            scene.orbit.set_enabled(!actor.paused());
        if (actor.quit())
            break;
        if (paused != actor.paused() || action != actor.action())
            title();
        const bool resized = window.width() != scene.width || window.height() != scene.height;
        if (resized)
            scene.resize(window.width(), window.height());
        if (actor.paused() && !resized) {
            Sleep(12);
            continue;
        }
        if (actor.paused()) {
            scene.draw(0);
        } else if (trace.enabled()) {
            trace.render(scene, dt, now, elapsed * 1000);
        } else {
            scene.update(dt);
            scene.draw(dt);
        }
    }
    if (trace.enabled())
        trace.save(settings.trace);
}
} // namespace
} // namespace shinkou::locomotion
int WINAPI WinMain(HINSTANCE, HINSTANCE, LPSTR, int) {
    using namespace shinkou::locomotion;
    int argc = 0;
    auto args = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (!args)
        return 1;
    auto com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    Settings settings;
    int status = 0;
    try {
        settings.parse(argc, args);
        if ((settings.benchmark && settings.probe.empty()) ||
            (!settings.trace.empty() && !settings.probe.empty()))
            throw std::runtime_error("Use --probe <directory> --benchmark or --trace <directory>");
        if (!settings.probe.empty())
            std::filesystem::create_directories(settings.probe);
        run(settings);
    } catch (const std::exception &e) {
        status = 1;
        if (settings.probe.empty())
            MessageBoxW(nullptr, std::filesystem::u8path(e.what()).c_str(), L"Shinkou | Locomotion",
                        MB_OK | MB_ICONERROR);
        else
            std::ofstream(settings.probe / "error.txt") << e.what() << '\n';
    }
    LocalFree(args);
    if (SUCCEEDED(com))
        CoUninitialize();
    return status;
}
