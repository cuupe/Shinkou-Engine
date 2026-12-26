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

[GameUi.h](../../engine/include/shinkou/components/GameUi.h) 和 [GameUiComponents.h](../../engine/include/shinkou/components/GameUiComponents.h) 提供九种可保存的场景组件。World 创建时注册，编辑器按世界实例和结构版本缓存拥有这些组件的对象。没有布局组件时，原有文字和进度条继续按视口左上角的逻辑像素定位并裁剪。

- `GameUI.RectTransform` 用归一化锚点、枢轴、偏移和尺寸定义矩形。锚点不重合时，尺寸是拉伸后的增量。Y 轴向下。
- `GameUI.Panel` 绘制带圆角的背景。`GameUI.LayoutGroup` 以行、列或网格排列直接子项，支持内边距、间距、滚动偏移和可见区域裁剪。禁用控件保留位置，停用物体释放位置。
- `GameUI.Button` 通过 `consume_click()` 逐次读取点击。`GameUI.Slider` 支持横向、竖向、连续和步进取值，通过 `consume_changed()` 消费用户修改。游戏标签页路由指针，切换标签、失焦和 DPI 改变会取消捕获。
- `GameUI.Image` 支持拉伸、等比完整显示和等比覆盖。游戏标签页使用项目索引与现有图片预览服务，按可见路径异步请求，最长边 512 像素，每视图最多缓存 64 项。运行时可用 `bind(key, pixels)` 绑定不可变预乘 BGRA8 快照，该绑定优先于预览。场景只保存资源 URI 和布局。

编辑器的 GameObject 菜单可直接创建按钮、滑块、图片、面板和布局组，同时添加可编辑的矩形。独立宿主为每个视口保留一个 `GameUiRuntime`。调用 `layout`、`paint` 生成现有 UI 指令，或用 `render` 一次完成。向 `process_input` 传入像素坐标事件和 DPI 比例，返回 true 表示事件已处理。可在 `paint` 传入自己的 `GameUiImageSource`，只查询可见且未显式绑定的图片。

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
