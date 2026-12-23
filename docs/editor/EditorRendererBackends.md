# 编辑器渲染后端

Windows 客户区由引擎管理。EditorSurface 使用 Direct2D 的 WIC 位图目标与 DirectWrite 绘制文字、矩形、边框、线段、图像与裁剪区域。界面纹理使用预乘透明度的 BGRA8。场景、游戏与模型预览保留在 GPU 上。最终的 `editor_composite` 通道采样这些纹理，覆盖到同一个交换链目标。编辑器不会创建 ImGui 上下文，也不调用它的渲染适配器。

| 后端 | 编辑器行为 |
| --- | --- |
| Windows D3D11、D3D12 | 提交世界与界面通道，支持引擎 GPU 回读 |
| Windows Vulkan | 使用相同的合成通道，内联 HLSL 需要可用的 GLSLC 与临时目录 |
| Null、无窗口 | 用于模型、布局与输入测试，不能证明窗口像素正确 |
| 非 Windows | 尚未提供相应的文字和位图栅格化实现 |

每个视口独立持有离屏颜色与深度资源。画布在渲染图执行前按变化区域上传，未变化时复用上一帧纹理。见[局部更新与诊断](EditorUiPerformance.md)。合成通道显式声明纹理读取、常量、材质与管线依赖，图回调不保存临时列表指针。窗口缩放后重建界面目标，退出时在渲染器销毁前释放持久资源。

## 调试与验证

使用 `--render-validation` 打开可用的 Vulkan 校验。DirectX 保留 `SHINKOU_D3D11_DEBUG` 和 `SHINKOU_D3D12_DEBUG` 环境开关。原生回读见 [UiCapture](../../Tools/UiCapture/README.md)。同时检查项目的 `Saved/Editor/Logs/LastRun.txt` 和实际截图。
