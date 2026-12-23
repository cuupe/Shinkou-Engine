# 启动 Shinkou 编辑器

在 Windows 上使用 MinGW 预设。以下命令构建独立编辑器、窗口验收工具和三项界面测试。

```powershell
cmake --preset mingw-debug -DSHINKOU_ENABLE_IMGUI=OFF
cmake --build --preset mingw-debug --parallel 8 --target shinkou_editor shinkou_ui_capture shinkou_editor_presentation_tests shinkou_editor_ui_performance_tests shinkou_editor_scale_tests
ctest --test-dir out/build/mingw-debug -R "editor_(presentation|ui_performance|scale)" --output-on-failure
& ./out/build/mingw-debug/shinkou_editor.exe dx11 --project "D:/Projects/MyGame"
```

把项目路径换成自己的目录。省略项目参数时使用构建时的仓库目录。后端可选 `dx11`、`dx12` 或 `vulkan`。用 `--theme light` 或 `--theme high-contrast` 切换主题。指定 `--frames 60` 可以做限帧启动检查。

## 工作区

- 左侧层级树可以过滤对象。点加号创建空对象，点名称选择对象。用上下键切换选中行，左右键折叠、展开或定位父子节点。Home、End 与可拖动的滚动条可快速定位长列表。
- 在检查器里编辑属性，Enter 提交，Esc 取消。拖动向量分量可连续调整。Ctrl+Z 撤销，Ctrl+Y 重做。
- 中间的视口和游戏标签分别显示编辑相机与场景相机。播放、暂停、单帧操作由编辑器控制。
- 底部的资源浏览器支持树形、列表和图标模式。把资源拖到场景区域可创建引用。
- 控制台显示编辑器消息。工具栏可打开性能曲线和渲染图。窗口较窄时，可从原生菜单切换面板。
- 按 Ctrl+F 定位层级或资源筛选框。按 Ctrl+Shift+P 搜索命令，用上下键选择并按 Enter 执行。设置里可调整显示比例、相机、网格、吸附步长、渲染分辨率和启动后端。
- 在设置的“快捷键”页点击按键，再输入新组合键。Esc 取消，冲突会保留原绑定。需要换用已占用的组合键时，先清除原来的绑定，再重新录入。点击“保存”写入项目偏好设置。

## 外观和缩放

按 Ctrl+滚轮调节界面比例，Ctrl+0 恢复到系统缩放。用户比例可在 50% 到 300% 间调整。状态栏显示叠加系统 DPI 后的实际比例。窗口缩放时，绘制与输入命中使用同一比例。

在设置的“外观”页选择预设强调色，或输入 `#RRGGBB` 后按 Enter。此页还能调整缩放、紧凑行距、工具栏、状态栏和停靠开关。高对比度主题使用固定配色。点击“保存”保留偏好和工作区。

手动拖动分隔条调整空间，拖动标签至另一组标签可重新停靠。实际布局保存在项目的 `Saved/Editor/Layouts/Default.json.dock.json`，样式保存在同目录的 `Default.json.style.json`。已有的 `.imgui.ini` 文件保持原样，编辑器不再读取其中的浮窗位置。旧项目若隐藏了游戏标签，可从窗口菜单开启，或重置布局。

[编辑器实现](EditorUI.md) · [视口操作](EditorViewportInteraction.md) · [独立游戏调试层](UISystem.md)
