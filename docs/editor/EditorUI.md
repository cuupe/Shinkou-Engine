# 编辑器界面开发

编辑器使用引擎自己的工作区、控件和绘制列表。单独构建编辑器需要 `SHINKOU_BUILD_EDITOR=ON`。可选的 ImGui 开关控制游戏调试与独立示例。

## 一帧的执行顺序

1. Win32 原生菜单发送命令。窗口输入适配器收集鼠标、按键、Unicode 和失焦事件。没有 HWND 时，测试通过 InputSystem 注入同类事件。
2. EditorLayer 在本帧更新前处理上一帧可见控件的命中、属性事务和相机操作。数据库、文档、撤销、异步预览、构建进程与文件操作归控制器所有。
3. EditorUiModel 同步层级及反射字段。EditorView 根据 DockWorkspace 生成逻辑像素布局和 UiRenderList。Scene 与 Game 使用独立的 EditorWorldViewport。
4. EditorSurface 把面板与场景纹理送入同一张渲染图。提交完成后，性能分析器与渲染图面板读取已完成帧的计时，避免读取刚重置的图。

## 代码入口

| 职责 | 文件 |
| --- | --- |
| 生命周期、文档、命令与事务 | [EditorLayer.cpp](../../engine/src/editor/EditorLayer.cpp) |
| 工作区、菜单、主题与公共控件 | [EditorView.cpp](../../engine/src/editor/view/EditorView.cpp) |
| 原生事件队列 | [EditorWindowInput.cpp](../../engine/src/editor/view/EditorWindowInput.cpp) |
| 焦点、文本编辑、手势与快捷键 | [EditorViewInput.cpp](../../engine/src/editor/view/EditorViewInput.cpp) |
| 层级、检查器、资源、媒体和渲染图 | [EditorPanels.cpp](../../engine/src/editor/view/EditorPanels.cpp) |
| 滑条、精确输入、颜色与下拉选择 | [EditorProperties.cpp](../../engine/src/editor/view/EditorProperties.cpp) |
| 世界视口、拾取和变换 | [EditorViewport.cpp](../../engine/src/editor/view/EditorViewport.cpp) |
| 绘制列表栅格化、缓存与 GPU 合成 | [EditorSurface.cpp](../../engine/src/editor/view/EditorSurface.cpp) |

`EditorLayer::initialize(false)` 可单独初始化控制器。`initialize(true)` 使用相同控制器并创建编辑器界面。无窗口测试可以检查实际逻辑布局。Null 后端不输出 GPU 图像。

## 独立工具窗口

[EditorTools.cpp](../../engine/src/editor/view/EditorTools.cpp) 管理工具的创建与释放。[EditorToolWindow.cpp](../../engine/src/editor/view/EditorToolWindow.cpp) 管理各自的 Win32 窗口、客户区尺寸与 DPI。三个窗口共用编辑器控制器，各自持有输入、布局、滚动、焦点和绘制缓存。主窗口保留场景与游戏的 GPU 合成路径。工具窗口复用 Direct2D 和 WIC 位图，变化时重绘，无需额外的场景交换链。

| 工具 | 入口 |
| --- | --- |
| 分类、搜索与偏好保存 | [EditorSettingsWindow.cpp](../../engine/src/editor/view/EditorSettingsWindow.cpp) |
| 历史记录、通道与 CPU 阶段 | [EditorProfiler.cpp](../../engine/src/editor/view/EditorProfiler.cpp) |
| 模型片段与区间预览 | [EditorAnimation.cpp](../../engine/src/editor/view/EditorAnimation.cpp) |

## 三维预览扩展

在应用层通过 [EditorScenePreview](../../engine/include/shinkou/editor/EditorScenePreview.h) 接入场景，使用 `register_example` 注册可以编辑的示例文档。[舞台适配器](../../engine/extensions/mmd/editor/StageEditor.cpp) 在可选扩展中注册组件，维护播放、拾取和渲染状态。场景与游戏标签共用该实例，每帧只向当前视口录制一次。提交后调用 `complete` 推进渲染管线历史。

主视口直接采样 GPU 纹理。独立动画窗口仅在打开且未最小化时回读当前舞台或模型的图像，播放时最高每秒 15 次，暂停且时间未变时最高每秒 4 次，预览帧最长边不超过 1280 像素。时间轴与图像分别更新。模型预览没有可用 GPU 画面时保留原有的几何预览。

## 自定义面板

`register_panel` 使用稳定的面板 ID。回调中从 `EditorPanelContext` 取得世界、模型和当前面板的逻辑像素矩形。用 `canvas` 在 `bounds` 内绘制。画布与回调参数仅在该次回调中有效。原有直接调用 ImGui 的扩展面板需要改用这个入口。

```cpp
editor.register_panel({"project.stats", "Project statistics", true,
    [](shinkou::editor::EditorPanelContext &panel) {
        panel.canvas->text(panel.bounds, "Project statistics", {0.4f, 0.7f, 1.0f, 1.0f});
    }});
```

操作场景使用 `select_object`、`execute_command` 或类型化检查器事务。操作资源使用 `set_selected_asset`、`set_asset_directory` 和 `handle_asset_action`。文件撤销与重做失败会保留原历史项。

[构建和启动](GettingStarted.md) · [后端](EditorRendererBackends.md) · [性能](EditorUiPerformance.md) · [窗口验收](../../Tools/UiCapture/README.md)
