#include "shinkou/platform/Window.h"

#include <cassert>
#include <cstdint>
#include <iostream>
#include <string>
#include <type_traits>

int main() {
    using shinkou::platform::Window;
    static_assert(!std::is_copy_constructible_v<Window> && !std::is_move_constructible_v<Window>);
    Window window;
    // These requests must be rejected before calling any native window API.
    assert(!window.create({"invalid", 0, 100, false}));
    assert(!window.create({"invalid", 100, UINT32_MAX, false}));
    assert(!window.create({std::string("title\0tail", 10), 100, 100, false}));
    assert(!window.is_open() && !window.native_handle());
    std::string received;
    std::int32_t receivedX = 0;
    std::int32_t receivedY = 0;
    std::size_t calls = 0;
    window.set_file_drop_handler([&](std::string path, std::int32_t x, std::int32_t y) {
        received = std::move(path);
        receivedX = x;
        receivedY = y;
        ++calls;
    });

    window.dispatch_file_drop("C:/Project/assets/preview.obj", 123, 456);
    assert(calls == 1);
    assert(received == "C:/Project/assets/preview.obj");
    assert(receivedX == 123 && receivedY == 456);

    // Preserve mutable callback state across dispatches and tolerate removal
    // while the previous handler is still executing.
    int observed = 0;
    window.set_menu_command_handler([&window, &observed, count = 0](std::uint32_t) mutable {
        if (++count == 2)
            window.set_menu_command_handler({});
        observed = count;
    });
    window.dispatch_menu_command(1);
    window.dispatch_menu_command(1);
    window.dispatch_menu_command(1);
    assert(observed == 2);

    // Destroy clears the adapter so a late native message cannot call an
    // editor object after the window/lifecycle has been torn down.
    window.destroy();
    window.destroy();
    window.dispatch_file_drop("C:/Project/assets/late.obj", 1, 2);
    assert(calls == 1);

    std::cout << "Window file-drop adapter dispatch and teardown passed\n";
    return 0;
}
