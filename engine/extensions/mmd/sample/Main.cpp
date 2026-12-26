#include "StageScene.h"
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

using namespace stage;
struct Settings : StageSettings {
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
    // GPU timestamps arrive from a retired frame. Attribute them only for a
    // fixed pass sequence, and exclude the first two samples after warm-up.
    std::vector<RenderPassTiming> passTotals;
    int gpuSamples = 0;
    bool stablePasses = true;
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
        if (s.benchmark && frames>firstCheck+2 && stablePasses &&
            renderer.graph().diagnostics().gpuTimingDelayed) {
            const auto &passes = renderer.graph().pass_timings();
            if (!gpuSamples) {
                passTotals = passes;
            } else {
                stablePasses = passes.size() == passTotals.size();
                for (std::size_t i=0; stablePasses && i<passes.size(); ++i) {
                    stablePasses = passes[i].name == passTotals[i].name;
                    passTotals[i].gpuNanoseconds += passes[i].gpuNanoseconds;
                }
            }
            ++gpuSamples;
        }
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
            if (stablePasses && gpuSamples && !passTotals.empty()) {
                // The ray acceleration build and dispatch run outside this graph.
                report << "graph_gpu_samples=" << gpuSamples;
                double total = 0;
                for (const auto &pass : passTotals) {
                    const double ms = double(pass.gpuNanoseconds) / (gpuSamples*1.e6);
                    report << ' ' << pass.name << "_ms=" << ms;
                    total += ms;
                }
                report << " graph_gpu_sum_ms=" << total << std::endl;
            }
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
                const bool vulkan = s.api == BackendApi::Vulkan;
                const auto expected = vulkan ? RayExecution::VulkanRayQuery : RayExecution::DXR11;
                report << (vulkan ? "VulkanRayQuery=" : "DXR=") << (rt.execution==expected)
                       << " triangles=" << rt.triangles << " primary=" << rt.primary
                       << " hits=" << rt.hits << " reflected=" << rt.reflections
                       << " visibility=" << rt.visibility << " indirect=" << rt.indirect
                       << " transfer=" << (rt.gpuTransfer ? "gpu-shared" : "cpu-copy") << std::endl;
                if (rt.execution!=expected || !rt.hits)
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
    backend.enableRayTracing = initial.requestRt;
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
