# 编辑器窗口回归

先构建 `shinkou_editor` 和 `shinkou_ui_capture`，然后在仓库根目录执行以下命令。

```powershell
& ./Tools/UiCapture/RunEditorInteraction.ps1 -BuildDirectory out/build/mingw-debug -Theme dark
```

脚本为本次运行创建新的临时项目，使用编辑器窗口的消息队列发送鼠标、键盘与 Unicode 文本。输入由 EditorWindowInput 接收。测试覆盖变换拖动和取消、撤销、游戏标签、相机、渲染图、对象改名、资源过滤、播放、性能分析器、快捷键冲突与重新绑定、窗口缩放。默认使用 DX11，另可指定 light 或 high-contrast 主题。

- `interactive.bmp.steps.jsonl` 记录操作与断言。任何断言失败都会返回非零退出码。
- `*.state.txt` 记录当前命中区域、相机、对象与类型化属性。
- 主窗口由引擎读回 GPU 客户区，原生标题和菜单不在纹理内。工具窗口通过 PrintWindow 采集各自的 Direct2D 客户区。
- `interactive.bmp.timings.csv` 包含输入、布局、绘制、栅格化、上传和帧间隔等统计。
- 指定 `--require-gpu` 可禁止主窗口回退到 GDI。使用 `--client-size 1280x720` 可指定物理客户区尺寸。
- 用 menu 调用可用菜单项，detached 断言目标是独立窗口。resize-tool、capture-window 和 close-panel 使用窗口内的控件标识定位目标。以 [EditorInteraction.txt](EditorInteraction.txt) 作为当前窗口回归入口。

使用以下命令在临时项目中生成一个带旋转轨道的三角形。脚本会打开动画窗口、定位时间轴、设置预览范围、播放并关闭窗口。

```powershell
& ./Tools/UiCapture/RunEditorInteraction.ps1 -Scenario animation
```

只有显式开启 QA 时记录区域。窗口输入脚本提供合成消息验证，实际硬件输入和屏幕阅读器行为需要另行检查。

## 可重复的 UI 负载

[EditorWorkload.txt](EditorWorkload.txt) 在临时项目的 100 个测试文件上执行悬停、拖动、撤销、筛选、滚动、性能分析器与窗口调整。示例机器的 Windows 显示比例为 150%，运行前把 `MonitorPercent` 改为当前显示器的实际百分比。两档目标分别使用 1280×720 和 1600×900 客户区。

```powershell
& ./Tools/UiCapture/RunEditorInteraction.ps1 -Scenario workload -MonitorPercent 150 -ScalePercent 100
& ./Tools/UiCapture/RunEditorInteraction.ps1 -Scenario workload -MonitorPercent 150 -ScalePercent 125
```

检查临时项目 `Saved/Editor/Logs/LastRun.txt` 中的有效 DPI 是否符合目标值。对照同后端、同分辨率的 `interactive.bmp.timings.csv`，分别查看 `hover` 和 `scroll` 的栅格化、上传耗时、全量与局部上传字节数。脚本末尾包含窗口调整，分析稳定负载时将其分开。完整交互脚本也覆盖性能曲线冻结、工作区保存、强调色与缩放。高对比度主题自动跳过自定义颜色步骤。
