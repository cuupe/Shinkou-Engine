# Shinkou 开发文档

初次构建从[仓库首页](../README.md)开始。迁移独立工程时，先看[模块与构建边界](Architecture.md)中的路径表。

## 运行时

- [公共数据契约](runtime/CoreArchitecture.md) · [平台接口](runtime/Platform.md) · [数学库](runtime/MathEngineeringWorkflow.md)
- [场景与游戏对象](runtime/GameObjectSystem.md) · [反射](runtime/Reflection.md) · [C# 脚本](../engine/scripting/README.md)
- [游戏组件开发计划、接入示例和性能基准](runtime/ComponentDevelopment.md)
- [ECS 块存储](runtime/EcsChunkStorage.md) · [ECS 调度](runtime/EcsRuntimeOptimization.md) · [任务系统](runtime/Jobs.md)
- [协程](runtime/Coroutines.md) · [日志](runtime/Logging.md) · [性能采集](runtime/Profiling.md)

## 资源与文件

- [导入与热重载](assets/AssetWorkflow.md) · [资源接口和缓存](assets/AssetSystem.md) · [资产包和在线更新](assets/AssetPacks.md)
- [Windows 虚拟文件系统](assets/WindowsVfs.md) · [依赖与离线构建](../third_party/README.md) · [资源读取库](../third_party/ASSET_READER_LIBRARIES.md)

## 动画、物理和音频

- [动画播放与流式加载](simulation/AnimationRuntime.md) · [蒙皮](simulation/SkinningIntegration.md) · [物理与 PhysX](simulation/PhysicsIntegration.md)
- [音频管线](simulation/AudioPipeline.md) · [独立混音工具](../Tools/AudioMixerTest/README.md)

## 渲染与示例

- [渲染接口](rendering/RenderingArchitecture.md) · [帧生命周期与渲染阶段](rendering/RenderPipeline.md) · [兼容性检查](rendering/BackendChecks.md)
- [图形设置](rendering/GraphicsSettings.md) · [Windows 显卡接口](rendering/WindowsGpu.md) · [海洋示例](examples/OceanDemo.md)
- [MMD 扩展与播放器](examples/MmdLive.md)
- [千咲动作测试场景](examples/Locomotion.md)

## 编辑器

- [构建和启动](editor/GettingStarted.md) · [编辑器工作流](editor/EditorUI.md) · [通用 UI 接口](editor/UISystem.md)
- [资源预览](editor/EditorAssetInspection.md) · [检查器](editor/EditorInspectorArchitecture.md) · [面板性能](editor/EditorUiPerformance.md)
- [高 DPI 与视口](editor/EditorViewport.md) · [交互和拾取](editor/EditorViewportInteraction.md) · [原生渲染后端](editor/EditorRendererBackends.md)
- [窗口回归工具](../Tools/UiCapture/README.md)
