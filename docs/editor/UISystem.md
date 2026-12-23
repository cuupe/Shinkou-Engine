# 通用 UI 与游戏调试层

`shinkou::ui` 提供主题、样式、媒体、绘制命令、独立控件运行时及适配器。编辑器复用主题和绘制列表，并通过自己的 EditorView 管理交互。开启游戏调试不会改变编辑器的展示路径。

## 控件类型

[Components.h](../../engine/include/shinkou/ui/Components.h) 提供可克隆、可保存为 JSON 的控件状态与事件。选择类控件共享选项与选中索引，数值控件共享上下限和步长。编辑器的布局和绘制由 EditorView 负责。

| 类型 | 组件 |
| --- | --- |
| 操作与开关 | Button、CheckBox、Switch |
| 选择 | ComboBox、ListBox、RadioGroup、TabBar |
| 数值 | NumberBox、Slider、ProgressBar |
| 文本与容器 | Label、TextBox、RichTextBox、Panel |

## 游戏界面组件

[GameUi.h](../../engine/include/shinkou/components/GameUi.h) 定义三种可保存的场景组件。World 创建时注册，编辑器按世界实例和结构版本缓存拥有这些组件的对象。游戏视图只处理已激活对象上的启用组件，文字和进度条按视口左上角的逻辑像素定位并裁剪。

- `GameUI.Text` 提供文本、位置和字号。
- `GameUI.Meter` 提供进度、位置、宽高，进度取值 0 到 1。
- `GameUI.ImGui` 提供调试层开关与默认收起状态。多个实例共用一个调试上下文。普通场景显示帧统计，舞台场景使用原有控制面板。关闭 ImGui 编译开关后仍可读写这类场景数据。

在自定义游戏循环中，可以把拥有这些组件的对象 ID 与游戏视口传给 `components::render_game_ui`，将文字和进度条加入绘制列表，并按返回的调试状态决定是否调用下方适配器。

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
