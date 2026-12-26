# 3D 粒子与刀光

`shinkou/render/Particles3D.h` 中的一个 `ParticleSystem3D` 拥有一组同材质、同寿命的粒子。默认容量 16,384，允许设置到 1,048,576。容量是内存上限，实际算力和透明填充率决定每帧可处理的数量。

## 在标准管线中使用

下面的代码假定 `renderer` 和 `pipeline` 已初始化，`sparks` 在各帧之间保持存活。所有坐标均相对于该视图的渲染原点，单位与场景一致。

```cpp
using namespace shinkou::render;
ParticleSystem3D sparks;
ParticleEmitter3D effect;
effect.position = {0, 1, 5};
effect.velocity = {0, 2, 0};
effect.velocitySpread = {2, 1, 2};
effect.acceleration = {0, -9.8f, 0};
effect.rate = 12000;
effect.lifetime = 1;
effect.collidePlane = true;
effect.turbulence = .6f;
effect.curve = {{0, .035f, 5, {1, .65f, .2f, 1}},
                {.7f, .02f, 2, {1, .25f, .1f, .8f}},
                {1, 0, 0, {1, 0, 0, 0}}};
effect.lightRadius = .35f;
effect.maxLights = 16;
if (!sparks.initialize(renderer, effect))
    throw std::runtime_error(sparks.last_error());
if (!pipeline.set_particles({&sparks}))
    throw std::runtime_error(pipeline.last_error());
sparks.emit(512);
```

依照正常流程提交标准管线并调用 `pipeline.complete_frame(submitted)`。管线会在透明阶段推进并绘制粒子，随后由后处理接收 HDR 辐射。释放时先结束或放弃当前帧，调用 `pipeline.set_particles({})` 解除借用，再调用 `sparks.release(renderer)`。纹理和网格始终由调用者持有。一个系统在同一时刻只能由一个管线推进。

## 独立 RenderGraph

在不透明颜色和深度已有内容后追加以下步骤。导入的颜色需为单采样二维 `rgba16f`、`rgba8` 或 `bgra8` 渲染目标。深度为同尺寸可采样 `d24s8`、`d32f` 或 `r32f`，近端 0，远端 1。相机使用引擎左手系和列向量矩阵。

```cpp
if (!sparks.simulate(renderer, graph, view, depth, seconds))
    throw std::runtime_error(sparks.last_error());
if (!sparks.build(renderer, graph, view, color, depth)) {
    sparks.complete(false);
    throw std::runtime_error(sparks.last_error());
}
std::string error;
const bool submitted = renderer.execute_graph(graph, &error);
sparks.complete(submitted);
if (!submitted) throw std::runtime_error(error);
```

同一图内可用不同视图复用模拟结果，各视图要共用渲染原点。模拟使用首个视图的深度。即使放弃了整个图，也必须在下一次模拟前调用 `complete(false)`。丢弃帧会保留上次成功提交的粒子、待发射数量和种子序列。

## 发射、轨迹与碰撞

- `set_rate()` 控制每秒连续发射数。`emit()` 在下一步开始时发射一批。连续发射按帧内时刻插值位置与刀刃向量。满载时最早出生的粒子先退出。`reset()` 会重置队列和种子。每步支持 0 到 1 秒，内部最多 16 次积分。推荐 1/60 秒附近的小步长，较大步长下高速物体可能越过屏幕边缘。
- `Billboard` 以曲线尺寸为直径，面向相机并带圆形边缘渐隐。`Mesh` 使用 `mesh` 中调用者提供的 PBR 顶点流与 16 或 32 位索引三角形，通过曲线尺寸缩放。`spin` 以弧度每秒控制旋转。默认叠加发光，可关闭 `additive` 使用按出生顺序合成的预乘透明。深度只读，不写回透明粒子遮挡。
- `Ribbon` 将相邻采样的刀柄与刀尖连接成四边形。初始化时令 `velocity = {}`、`shape = ParticleShape3D::Ribbon`，曲线尺寸设为 1。逐帧传入 `set_pose(hilt, tip - hilt)`，按时间发射，或在 `rate = 0` 时每帧调用 `emit(1)`。首个点只记录轨迹，第二个点起绘制。换刀或瞬移时调用 `reset()` 避免跨空档连接。
- `curve` 接受 2 到 8 个严格递增的关键点，时间首尾为 0 和 1。各通道线性插值。可叠加定向加速度、阻力、有限范围内吸引或排斥、轴向涡流、随时间滚动的正弦湍流。平面碰撞使用法向与偏移，碰撞半径独立于外观尺寸。
- `collideDepth` 用屏幕深度与相邻像素重建接触面。靠近表面时在 `depthSoftness` 范围内衰减入射速度，接触时施加恢复系数与摩擦。仅可碰撞摄像机可见的最近表面。CPU 仿真需通过 `simulate` 末参提供 `ParticleDepth3D`，连续浮点像素按从上至下的行顺序存储。标准管线没有 CPU 深度副本，启用深度碰撞时应选择 `Compute`。
- `softDistance` 控制与不透明场景接近时的透明度渐隐，独立于碰撞。场景发光由曲线的线性颜色和辐射强度相乘。启用 `lightRadius` 后另用一次实例绘制照亮深度重建的可见表面，最新的 `maxLights` 个粒子参与，使用有界距离衰减。该屏幕空间近似不产生投影，不参与 PBR 光源列表、离屏反射或间接光追踪。

## 开销与测试

`Automatic` 在设备支持计算时使用 GPU，其他设备选择 CPU。CPU 通过 `cpu_particles()` 暴露上次提交的状态。GPU 使用两份 48 字节每粒子的结构化缓冲，16,384 容量占 1.5 MiB。时间与寿命批次由 CPU 跟踪，GPU 按活跃数发起 64 线程组，无状态读回。普通绘制为一次索引实例调用，表面照明可再增加一次。设备重建会丢弃 GPU 粒子历史。

```powershell
cmake --build out/build/mingw-debug --target shinkou_particles3d_tests
ctest --test-dir out/build/mingw-debug -R shinkou_particles3d --output-on-failure
./out/build/mingw-debug/shinkou_particles3d_tests.exe dx12 --bench
```

可将 `dx12` 换为 `dx11` 或 `vulkan`。计时模式先预热，再运行 60 帧，每帧 16,384 个粒子，64×64 离屏目标。计时包括 CPU 构图、模拟、绘制及末尾等待完成，不包含编译与图像读回。小目标主要测模拟和提交成本，无法代表高分辨率烟雾的过度绘制成本。
