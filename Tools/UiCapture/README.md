# 编辑器窗口回归

先构建 `shinkou_editor` 和 `shinkou_ui_capture`，然后在仓库根目录执行以下命令。

```powershell
& ./Tools/UiCapture/RunEditorInteraction.ps1 -BuildDirectory out/build/mingw-debug -Theme dark
```

脚本为本次运行创建新的临时项目，使用编辑器窗口的消息队列发送鼠标、键盘与 Unicode 文本。输入由 EditorWindowInput 接收。测试覆盖变换拖动和取消、撤销、游戏标签、相机、渲染图、对象改名、资源过滤、播放、性能面板、快捷键冲突与重新绑定、窗口缩放。默认使用 DX11，另可指定 light 或 high-contrast 主题。

- `interactive.bmp.steps.jsonl` 记录操作与断言。任何断言失败都会返回非零退出码。
- `*.state.txt` 记录当前命中区域、相机、对象与类型化属性。
- `*.bmp` 为引擎读取的 GPU 客户区图像，原生窗口标题和系统菜单不在该纹理中。
- `interactive.bmp.timings.csv` 包含输入、布局、绘制、栅格化、上传和帧间隔等统计。
- 指定 `--require-gpu` 可禁止工具回退到 GDI。使用 `--client-size 1280x720` 可指定物理客户区尺寸。
- 旧版独立浮窗、设置与部分资源操作的脚本使用历史控件标识，尚未迁移。以 [EditorInteraction.txt](EditorInteraction.txt) 作为当前窗口回归入口。

只有显式开启 QA 时记录区域。窗口输入脚本提供合成消息验证，实际硬件输入和屏幕阅读器行为需要另行检查。
