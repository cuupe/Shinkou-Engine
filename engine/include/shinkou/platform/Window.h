#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <utility>

namespace shinkou::platform {
struct WindowConfig {
    std::string title{"ShinkouEngine"};
    std::uint32_t width{1280};
    std::uint32_t height{720};
    bool visible{true};
    bool maximized{false};
    bool vulkanSurface{false};
};

class Window final {
    void *nativeHandle_{nullptr};
    bool open_{false};
    std::uint32_t width_{0};
    std::uint32_t height_{0};
    // A callback may replace itself or destroy the native window. Keep the
    // current callable alive for the dispatch without copying its mutable state.
    template <typename F> static std::shared_ptr<F> retain_handler(F handler) {
        return handler ? std::make_shared<F>(std::move(handler)) : nullptr;
    }
    std::shared_ptr<std::function<void(std::uint32_t)>> menuCommandHandler_;
    std::shared_ptr<std::function<bool()>> closeHandler_;
    std::shared_ptr<std::function<void(std::string, std::int32_t, std::int32_t)>> fileDropHandler_;

  public:
    // Native message dispatch retains this object's address until destruction.
    // Create, pump and destroy on the same UI thread.
    Window() = default;
    ~Window() { destroy(); }
    Window(const Window &) = delete;
    Window &operator=(const Window &) = delete;
    Window(Window &&) = delete;
    Window &operator=(Window &&) = delete;

    bool create(const WindowConfig &config);
    void set_close_handler(std::function<bool()> handler) {
        closeHandler_ = retain_handler(std::move(handler));
    }
    bool request_close() {
        if (!open_)
            return true;
        const auto handler = closeHandler_;
        if (handler && !(*handler)())
            return false;
        open_ = false;
        return true;
    }
    void notify_native_destroyed() noexcept {
        nativeHandle_ = nullptr;
        open_ = false;
        width_ = height_ = 0;
    }
    void process_events();
    void destroy();
    bool is_open() const noexcept {
        return open_;
    }
    void *native_handle() const noexcept {
        return nativeHandle_;
    }
    void set_menu_command_handler(std::function<void(std::uint32_t)> handler) {
        menuCommandHandler_ = retain_handler(std::move(handler));
    }
    void dispatch_menu_command(std::uint32_t command) {
        if (const auto handler = menuCommandHandler_)
            (*handler)(command);
    }
    // Native adapters dispatch client-area physical pixels. The editor host
    // owns the DPI/logical-coordinate conversion and routes the path through
    // its single validated resource ingress.
    void
    set_file_drop_handler(std::function<void(std::string, std::int32_t, std::int32_t)> handler) {
        fileDropHandler_ = retain_handler(std::move(handler));
    }
    void dispatch_file_drop(std::string path, std::int32_t clientX, std::int32_t clientY) {
        if (const auto handler = fileDropHandler_)
            (*handler)(std::move(path), clientX, clientY);
    }
    std::uint32_t width() const noexcept {
        return width_;
    }
    std::uint32_t height() const noexcept {
        return height_;
    }
    float dpi_scale() const noexcept;
    void set_client_size(std::uint32_t width, std::uint32_t height) noexcept {
        width_ = width;
        height_ = height;
    }
};
} // namespace shinkou::platform
