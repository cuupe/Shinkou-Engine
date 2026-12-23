# 通用 UI 与游戏调试层

`shinkou::ui` 提供主题、样式、媒体、绘制命令、独立控件运行时及适配器。编辑器复用主题和绘制列表，并通过自己的 EditorView 管理交互。开启游戏调试不会改变编辑器的展示路径。

## 游戏内使用 Dear ImGui

新构建默认关闭 `SHINKOU_ENABLE_IMGUI`。已有构建缓存保留原选项。需要调试面板时，用 `-DSHINKOU_ENABLE_IMGUI=ON` 重新配置。Windows 游戏目标链接 `ShinkouEngine::GameDebug`，即可使用 [GameDebugOverlay](../../engine/include/shinkou/debug/GameDebugOverlay.h) 和 imgui.h。完整用例见 [OceanSample.cpp](../../engine/samples/OceanSample.cpp)。

```cmake
target_link_libraries(my_game PRIVATE ShinkouEngine::GameDebug)
```

```cpp
#include "shinkou/debug/GameDebugOverlay.h"
#include <imgui.h>

// Initialize once after creating the game window and renderer.
shinkou::debug::GameDebugOverlay debug;
if (!debug.initialize(renderer, window.native_handle()))
    return 1;

// In the game's render callback, before renderer.submit().
if (debug.begin_frame()) {
    ImGui::Begin("Game diagnostics");
    ImGui::Text("Frame time %.2f ms", ImGui::GetIO().DeltaTime * 1000.0f);
    ImGui::End();
    debug.end_frame();
}

// Shut down before the renderer and game window.
debug.shutdown();
```

调试层独占一个 ImGui 上下文。调用者在游戏循环中根据 `captures_mouse()` 和 `captures_keyboard()` 决定游戏是否处理输入。窗口过程只把当前游戏窗口的消息交给适配器。已有自管上下文的独立工具仍可使用 Renderer 的低层接口，同一个渲染器仅使用一种生命周期管理方式。
