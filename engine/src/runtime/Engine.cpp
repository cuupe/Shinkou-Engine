#include "shinkou/Engine.h"
#include "shinkou/components/InputComponents.h"
#include "shinkou/platform/FrameThread.h"
#include "shinkou/ui/Performance.h"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <thread>

namespace shinkou {
namespace {

assets::AssetSystemConfig asset_config_for(const EngineConfig &config) {
    auto result = config.assets;
    // Editor resource URIs are project-relative. Keep the runtime AssetSystem
    // on the same root unless the caller explicitly supplied an asset root.
    if (config.editor && result.projectRoot.empty() && !config.editorProjectRoot.empty())
        result.projectRoot = config.editorProjectRoot;
    return result;
}

audio::AudioConfig audio_config_for(const EngineConfig &config) {
    auto result = config.audio;
    if (result.assetRoot.empty()) {
        if (!config.editorProjectRoot.empty())
            result.assetRoot = config.editorProjectRoot;
        else if (!config.assets.projectRoot.empty())
            result.assetRoot = config.assets.projectRoot;
    }
    return result;
}

} // namespace

Engine::Engine(const EngineConfig &config)
    : config_(config), assets_(asset_config_for(config)), renderer_(config.renderBackend),
      physics_(config.enablePhysics ? physics::create_physics_world(config.physics) : nullptr),
      physicsScene_(physics_ ? std::make_unique<components::PhysicsSceneSystem>(*physics_) : nullptr),
      audio_(audio::create_audio_backend(), audio_config_for(config)), network_(config.network),
      input_(input::create_sdl3_input_backend()),
      scripts_(scripting::create_runtime(scripting::Language::CSharp)),
      coroutines_(config.coroutines) {
    if (!log::initialize(config_.logging))
        return;
    SHINKOU_LOG_DEBUG("Engine object created");
}

bool Engine::initialize() {
    if (initialized_)
        return true;
    SHINKOU_LOG_INFO("Engine initialization started; backend={}, window={}x{}",
                     static_cast<int>(config_.renderBackend), config_.window.width,
                     config_.window.height);
    if (!assets_.initialize()) {
        SHINKOU_LOG_ERROR("Asset system initialization failed");
        return false;
    }
#if defined(_WIN32)
    for (const auto &mount : assets_.mounts()) {
        if (mount.virtualRoot != "project") continue;
        const auto result = files_.mount_directory("project", mount.physicalRoot, mount.readOnly);
        if (!result && result.error().code != core::ErrorCode::AlreadyExists)
            SHINKOU_LOG_WARN("Project VFS mount failed: {}", result.error().describe());
        break;
    }
    for (std::size_t i = 0; i < config_.assetUpdates.size(); ++i) {
        if (i == assetUpdaters_.size())
            assetUpdaters_.push_back(std::make_unique<assets::AssetUpdater>(assets_, files_, config_.assetUpdates[i]));
        const auto result = assetUpdaters_[i]->initialize();
        if (!result) {
            SHINKOU_LOG_ERROR("Asset update configuration {} failed: {}", i, result.error().describe());
            shutdown();
            return false;
        }
    }
#endif
    if (!network_.initialize()) {
        SHINKOU_LOG_ERROR("Network system initialization failed: {}", network_.stats().lastError);
        shutdown();
        return false;
    }
    auto windowConfig = config_.window;
    windowConfig.vulkanSurface = config_.renderBackend == render::BackendApi::Vulkan;
    if (!window_.create(windowConfig)) {
        SHINKOU_LOG_ERROR("Window creation failed");
        shutdown();
        return false;
    }
    input_.attach_window(window_.native_handle());
    windowWidth_ = window_.width();
    windowHeight_ = window_.height();
    if (config_.editor) {
        editor_.set_native_window(window_.native_handle());
        window_.set_file_drop_handler([this](std::string path, std::int32_t clientX,
                                             std::int32_t clientY) {
            editor_.create_asset_reference_from_window_drop(
                world_, std::move(path),
                editor::WindowClientPx{static_cast<float>(clientX), static_cast<float>(clientY)});
        });
        window_.set_close_handler([this] {
            editor_.execute_command(editor::EditorCommand::Quit, {}, world_);
            return editor_.quit_requested();
        });
        editor_.set_display_size(static_cast<float>(windowWidth_),
                                 static_cast<float>(windowHeight_), window_.dpi_scale());
        window_.set_menu_command_handler([this](std::uint32_t command) {
            if (command == 49001 && std::getenv("SHINKOU_UI_CAPTURE_PATH"))
                renderer_.request_ui_capture();
            else
                editor_.handle_native_menu_command(command, world_);
        });
    }
    renderer_.set_config({window_.native_handle(), windowWidth_, windowHeight_, config_.vsync,
                          config_.enableRenderValidation, config_.requestHDR && !config_.editor,
                          config_.enableDlss && !config_.editor, config_.adapter,
                          config_.enableRayTracing});
    if (!renderer_.initialize()) {
        SHINKOU_LOG_ERROR("Renderer initialization failed: {}", renderer_.last_error());
        shutdown();
        return false;
    }
    if (config_.editor && !config_.editorProjectRoot.empty())
        editor_.set_project_root(config_.editorProjectRoot);
    if (!audio_.initialize() || !input_.initialize() || !scripts_.initialize()) {
        SHINKOU_LOG_ERROR("Engine subsystem initialization failed");
        shutdown();
        return false;
    }
    if (config_.editor) {
        editor_.set_audio_system(&audio_);
        editor_.set_audio_scene_system(&audioScene_);
        editor_.set_asset_system(&assets_);
        if (!editor_.initialize(true)) {
            SHINKOU_LOG_ERROR("Editor subsystem initialization failed");
            shutdown();
            return false;
        }
    }
    if (config_.editor) {
        // Installing the native Windows menu can synchronously or lazily
        // change the client framebuffer height. Resolve that resize before
        // callers create scene targets, otherwise the first editor frame can
        // bind a target/depth pair with stale dimensions.
        window_.process_events();
        const auto currentWidth = window_.width();
        const auto currentHeight = window_.height();
        if (currentWidth > 0 && currentHeight > 0 &&
            (currentWidth != windowWidth_ || currentHeight != windowHeight_)) {
            if (!renderer_.resize(currentWidth, currentHeight)) {
                SHINKOU_LOG_ERROR("Renderer resize after editor shell setup failed: {}",
                                  renderer_.last_error());
                shutdown();
                return false;
            }
            windowWidth_ = currentWidth;
            windowHeight_ = currentHeight;
            editor_.set_display_size(static_cast<float>(currentWidth),
                                     static_cast<float>(currentHeight), window_.dpi_scale());
        }
    }
    initialized_ = true;
    running_ = true;
    frame_ = 0;
#if defined(_WIN32)
    for (const auto &updater : assetUpdaters_) {
        const auto result = updater->start();
        if (!result) SHINKOU_LOG_WARN("Asset update worker did not start: {}", result.error().describe());
    }
#endif
    SHINKOU_LOG_INFO("Engine initialized successfully");
    return true;
}

void Engine::tick(Seconds dt) {
    if (!initialized_ || !running_)
        return;
    if (!std::isfinite(dt) || dt < 0.0f)
        dt = 0.0f;
    if (config_.editor) {
        ui::ui_performance().begin_frame();
        ui::ui_performance().add(ui::UiStage::FrameInterval, static_cast<double>(dt) * 1000);
    }
    lastDeltaSeconds_ = (std::min)(dt, (std::max)(0.0f, config_.maxDeltaSeconds));
    window_.process_events();
    const auto currentWidth = window_.width();
    const auto currentHeight = window_.height();
    // DPI can change without a client resize when moving across monitors.
    if (config_.editor && currentWidth && currentHeight)
        editor_.set_display_size(static_cast<float>(currentWidth),
                                 static_cast<float>(currentHeight), window_.dpi_scale());
    if (currentWidth != windowWidth_ || currentHeight != windowHeight_ ||
        renderer_.capabilities().deviceState == render::RenderDeviceState::NeedsResize) {
        if (currentWidth > 0 && currentHeight > 0 &&
            renderer_.resize(currentWidth, currentHeight)) {
            windowWidth_ = currentWidth;
            windowHeight_ = currentHeight;
        }
    }
    network_.poll();
    input_.poll();
    assets_.poll();
    assets_.trim();
    if (config_.editor)
        editor_.process_input(input_, world_);
    const bool quitRequested = std::any_of(
        input_.events().begin(), input_.events().end(),
        [](const input::InputEvent &event) { return event.type == input::InputEventType::Quit; });
    if (quitRequested && window_.is_open())
        window_.request_close();
    if (!window_.is_open() || (config_.editor && editor_.quit_requested())) {
        running_ = false;
        return;
    }
    const bool simulate = !config_.editor || editor_.consume_simulation_step();
    components::sample_game_input(world_, input_, simulate);
    coroutines_.begin_frame(simulate ? lastDeltaSeconds_ : 0.0, static_cast<double>(dt));
    coroutines_.run(coroutines::Phase::Update);
    if (simulate) {
        if (physicsScene_)
            physicsScene_->step(world_, lastDeltaSeconds_);
        world_.update(lastDeltaSeconds_);
    }
    audio_.update(lastDeltaSeconds_);
    audioScene_.sync(world_, audio_, &assets_);
    coroutines_.run(coroutines::Phase::LateUpdate);
    if (config_.editor)
        world_.refresh_transforms();
    renderer_.begin_graph();
    if (config_.editor) {
        renderer_.begin_editor_frame();
        // Resolve the editor's dock layout before the scene callback. The
        // callback therefore renders only into the active LevelViewport seam.
        editor_.prepare_frame(renderer_, world_);
    }
    if (renderCallback_)
        renderCallback_(renderer_, world_, dt, frame_);
    if (config_.editor)
        editor_.draw(renderer_, world_, lastDeltaSeconds_, frame_);
    {
        ui::UiTimer timer(ui::UiStage::Submit);
        renderer_.submit(world_.job_system());
    }
    if (config_.editor)
        editor_.capture_render_stats(renderer_);
    coroutines_.run(coroutines::Phase::EndOfFrame);
    if (auto failure = coroutines_.take_exception()) {
        try {
            std::rethrow_exception(failure);
        } catch (const std::exception &error) {
            SHINKOU_LOG_ERROR("Coroutine failed: {}", error.what());
        } catch (...) {
            SHINKOU_LOG_ERROR("Coroutine failed with a non-standard exception");
        }
    }
    if (config_.editor)
        ui::ui_performance().end_frame();
    ++frame_;
}

bool Engine::run(std::uint64_t maxFrames) {
    if (!initialized_ && !initialize())
        return false;
    SHINKOU_LOG_INFO("Engine run started; maxFrames={}", maxFrames);
    const auto targetFrameTime = config_.targetFrameRate > 0.0
                                     ? std::chrono::duration<double>(1.0 / config_.targetFrameRate)
                                     : std::chrono::duration<double>::zero();
    platform::FrameThreadScope frameThread;
    std::uint64_t executedFrames = 0;
    auto previous = std::chrono::steady_clock::now();
    while (running_ && (maxFrames == 0 || executedFrames < maxFrames)) {
        if (!config_.editor && config_.renderBackend != render::BackendApi::Null)
            frameThread.update(window_);
        const auto frameStart = std::chrono::steady_clock::now();
        const auto measuredDelta = std::chrono::duration<double>(frameStart - previous).count();
        previous = frameStart;
        tick(static_cast<Seconds>(measuredDelta));
        ++executedFrames;
        if (targetFrameTime > std::chrono::duration<double>::zero()) {
            const auto elapsed = std::chrono::steady_clock::now() - frameStart;
            const auto remaining = targetFrameTime - elapsed;
            if (remaining > std::chrono::duration<double>::zero())
                std::this_thread::sleep_for(remaining);
        }
    }
    SHINKOU_LOG_INFO("Engine run stopped; frames={}, running={}", executedFrames, running_);
    return true;
}

void Engine::shutdown() {
    coroutines_.cancel_all();
    if (!initialized_ && !window_.is_open() && !assets_.initialized())
        return;
    SHINKOU_LOG_INFO("Engine shutdown started");
    running_ = false;
#if defined(_WIN32)
    for (const auto &updater : assetUpdaters_) updater->stop();
#endif
    network_.shutdown();
    scripts_.shutdown();
    if (config_.editor) {
        // Editor preview workers may still hold AssetSystem futures. Drain
        // them before stopping the resource workers, while AudioSystem is
        // still alive for the media transport teardown.
        editor_.shutdown(&renderer_);
    }
    assets_.shutdown();
    input_.shutdown();
    audioScene_.shutdown(audio_);
    audio_.shutdown();
    renderer_.shutdown();
    window_.set_file_drop_handler({});
    window_.destroy();
    initialized_ = false;
    windowWidth_ = 0;
    windowHeight_ = 0;
    lastDeltaSeconds_ = 0;
    log::flush();
}
} // namespace shinkou
