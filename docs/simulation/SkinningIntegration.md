# 运行时蒙皮与动画接入

适用范围为标准 PBR 三角网格。动画端保留 [AnimationRuntime](AnimationRuntime.md) 的
`SkinBinding` 和 `Pose`。渲染端的 [SkinningRenderer](../../engine/include/shinkou/render/SkinningRenderer.h)
持有每个网格实体的资源。示例程序的独立场景已使用 `build_world()`。原来的
`RenderScene::extract()` 和 `build(renderer, scene)` 仍可用于刚体场景。

## 调用顺序

1. 初始化 `StandardRenderPipeline`。从导入结果生成保留 CPU 副本的 `PbrMeshVertex` 顶点缓冲，
   顶点为位置、UV、法线，共 32 字节。实体的 `MeshRendererComponent::vertexBuffer` 指向这个源缓冲。
   每个顶点都有一个权重记录，顺序与完整顶点缓冲一致。共享索引范围仍使用 `firstIndex` 和
   `vertexOffset`。一个网格实体只绑定一套蒙皮。一个角色可让多个网格实体读取同一个播放器。
2. 动画端调用 `SkinBinding::bind` 完成索引校验和归一化，将结果作为
   `std::shared_ptr<const animation::SkinBinding>` 交给渲染端。绑定后保持源数据与权重不变。
   换装或重新导入时新建快照。相同源缓冲与同一绑定对象可共享 GPU 只读输入。
3. 在主线程完成 World 更新和根运动变换刷新后，借用 `AnimationEcsSystem::read(owner)` 返回的
   播放器。核对骨架身份与版本。仅检查骨骼数无法识别同样大小但顺序不同的骨架。
4. 先绑定，再按需更新姿态。以下片段位于返回 bool 的宿主函数内。
   `animations` 是安装 ECS 动画系统时保存的引用，`mesh` 是网格实体，`owner` 是动画实体。

```cpp
auto &skins = pipeline.skinning();
const auto *player = animations.read(owner);
if (!player || player->skeleton() != &skeleton)
    return false;
if (assetChanged) {
    if (!skins.bind(renderer, mesh, sourceVB, binding,
                    shinkou::render::SkinningMode::Automatic, &player->pose()))
        return false;
} else if (!skins.set_pose(mesh, player->pose())) {
    return false;
}
```

5. 绑定所有网格后，每个视图只构建一次。独立宿主可按下面的顺序提交。引擎已负责
   `begin_graph()` 和提交时，只在渲染回调内调用 `build_world()`，随后按实际结果完成该帧。

```cpp
renderer.begin_graph();
if (!pipeline.build_world(renderer, world, {}, deltaSeconds))
    return false;
renderer.submit();
const bool submitted = renderer.last_error().empty();
pipeline.complete_frame(submitted);
return submitted;
```

播放器和姿态指针都只在调用期间借用。错峰动画未求值时可以跳过 `set_pose`，渲染仍使用最近
一次姿态。没有首帧姿态时使用原始网格。镜头切换用 `pipeline.invalidate_history()`。
自定义图可改用独立的 `SkinningRenderer::extract`，再在同一个 `renderer.graph()` 中记录绘制，
提交后调用该实例的 `complete_frame`。构图失败后丢弃当次图，从新的 `begin_graph()` 重试。
每个视图、World 和渲染设备独立管理实例。销毁设备前调用管线或独立蒙皮实例的 `release`。

## 计算和兼容性

| 条件 | 行为 |
| --- | --- |
| DX11 功能级别 11 及以上、DX12、支持计算蒙皮的 Vulkan | 每组 64 线程。DX11 用原始 UAV 写入顶点，DX12 和 Vulkan 用结构化缓冲。深度、阴影、主画面和运动矢量复用同一变形结果 |
| Null、能力不足、着色器缺失或输入超限 | 自动模式在绑定时回退到 CPU。CPU 逐点使用相同的矩阵混合和法线算法 |
| 标准管线开启光追光照 | 当前光追场景在构图时读取 CPU 三角形，自动模式使用 CPU 蒙皮，避免 GPU 同步读回 |
| 强制选择 | `SkinningMode::Cpu` 用于对照。`SkinningMode::Compute` 要求 GPU 路径可用，否则绑定失败。`uses_compute(mesh)` 返回实际选择，失败原因由 `last_error()` 提供 |

GPU 输入含 80 字节的顶点与最多 8 个权重、每关节 48 字节的三行矩阵。矩阵为
`pose.model[bone] * inverseBind` 的前三行。顶点在角色模型空间变形，绘制时只应用一次实体世界变换。
CPU 与 GPU 对线性部分按最大绝对分量缩放，再按余子式和行列式符号计算逆转置法线。
缩放后行列式绝对值不超过 1e-8 或法线长度平方不超过 1e-20 时回退到归一化源法线，
源法线无效时使用 +Y。无影响顶点原样输出。动态切线、形变目标曲线与双四元数蒙皮尚未接入。

计算模式限制单个打包输入不超过 128 MiB 且不超过 65535 个线程组。每个实例保留两个
32 字节每顶点的输出，上一帧的位置作为第二路顶点输入。相同姿态复用上次结果，允许两路
指向同一缓冲。首次绑定、重绑、前帧未提交或设备变化后丢弃旧形变历史。
### 可见性和时域历史

绑定时按关节收集受影响的源顶点包围盒，零权重顶点单独保留。相同源缓冲和绑定共享这份数据。
姿态变化时按关节变换包围盒并合并，留出浮点误差余量。无法得到可靠边界时保留网格。
蒙皮网格仍独立绘制。标准管线启用阴影、光追光照或自定义阶段时，保留画外投影物的形变。
其余情况只处理视锥内网格，重新入镜时重置已跳过的形变历史。
自定义图只有在所有消费者都限于主视图时才可传入 `includeOffscreen=false`。

首次提取后，绑定归属于当前 World。切换 World 前须解除全部绑定或释放实例，避免同编号实体串用。
标准管线按 World、相机和投影识别视图变化，物体历史还需匹配几何与材质。同一相机瞬移时
由宿主显式调用 `invalidate_history()`。已录制的旧画面提交后也不会成为新镜头的历史。

## 流式加载交接

- [分段播放](AnimationRuntime.md#分段播放)提供文件烘焙、后台读页、热重载隔离和交叉淡入。
  缺页时继续推进时钟、根运动与事件，保持上次成功求值的姿态。宿主负责资产发布和预取时机。
- 在两次提交之间切换资源。先创建新源缓冲，用 `bind(..., &firstPose)` 校验首帧并分配新资源。
  成功后再切换 ECS 源句柄和索引范围。失败时继续保留原网格、绑定及历史。切换时旧、新资源会短暂共存。
  GPU 运行中提交失败须结束失败帧，不能将新结果作为历史。可在帧间显式改绑 CPU。
- 移除网格组件时调用 `unbind(renderer, mesh)`。实体销毁后下次提取会按实体代际清理。
  源顶点、索引、材质和动画资产仍由宿主管理。共享资源必须等最后一个使用者退出后再释放。

## 验收记录

Windows x64 的 MinGW Debug 构建通过独立 CPU 形变、Null 管线、DX11、DX12 和 Vulkan 实测。
原生管线测试使用 65 个顶点覆盖第二个线程组，比较常驻动画 CPU 与分段动画 GPU 输出，
检查 0、1、4、8 权重、非均匀缩放法线、冻结、镜头切换、局部运动矢量和计算派发次数。
编辑器模型预览另用三个后端分别创建隐藏窗口，更新动画后读回图像。另见[后端检查范围](../rendering/BackendChecks.md#兼容性与测量)。

公共 C++ 类型布局有变化，发布前需用一致的头文件重编引擎、插件、示例和编辑器。
Vulkan 部署需加入 `SKIN_DEFORM.spv` 和 `MOTION_SKINNED_VERTEX.spv`，并更新 `MOTION_BLUR.spv`。
仍需用真实角色复核镜像、剪切、多视图阴影和设备重建，另行验证 Linux 与 macOS 的 Vulkan 路径。
