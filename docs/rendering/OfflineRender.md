# CPU 离线静帧

`render_offline` 从已构建的 `RayScene` 追踪多样本主射线，输出场景线性 RGB 浮点数据与法线、深度引导。可以传入已有作业池，也可以在调用线程执行。导出、追踪和滤波都由调用方主动触发。实时渲染图不增加通道、纹理或读回。

## 捕获已有场景

在初始化 `StandardRenderPipeline` 前设置 `StandardRenderPipelineDesc::retainOfflineMaterials = true`，再通过该管线创建 PBR 材质。已经配置光追时也会保留材质。下例的 `stream` 可以是用 `std::ios::binary` 打开的 `std::ofstream`，文件后缀为 `.pfm`。传入的视图应与输出宽高比一致。

```cpp
#include "shinkou/render/OfflineRender.h"
#include "shinkou/render/StandardRenderPipeline.h"

using namespace shinkou::render;

bool save_frame(Renderer &renderer, const shinkou::World &world,
                const StandardRenderPipeline &pipeline, const RenderView &view,
                std::ostream &stream, std::string &error, shinkou::jobs::JobSystem *jobs) {
    RenderScene scene;
    scene.extract(world, renderer, 16.f/9, &view);
    RayScene geometry;
    std::vector<OfflineSurface> surfaces;
    if (!pipeline.ray_lighting().snapshot_offline(renderer, scene, geometry, surfaces, error))
        return false;
    OfflineRenderSettings settings;
    settings.width = 1280;
    settings.height = 720;
    settings.samplesPerPixel = 16;
    settings.diffuseBounces = 2;
    settings.environment = {.2f, .24f, .32f};
    OfflineRenderStats stats;
    OfflineFrame frame;
    if (!render_offline(geometry, view, surfaces, scene.lights(), settings,
                        frame, error, &stats, jobs))
        return false;
    return write_offline_pfm(stream, frame, error);
}
```

只在需要离线捕获时执行完整提取。如果已经有 `RasterExtraction::rayScene` 的独立结果，直接把它作为 `snapshot_offline` 输入，复用 `geometry` 和 `surfaces`。镜头外的遮挡物与发光面也会影响结果，单独的光栅可见列表不够。模型需要保留 CPU 可读的几何。材质转换使用已登记的不透明材质因子，不读取贴图。具体适用范围见[离线场景快照](OfflineSnapshot.md)。

也可以直接通过 `RayScene::build` 提供世界空间三角形与同一坐标系的相机、灯光。材质数组可为空、只提供一份，或按三角形原顺序逐一提供。默认灰色反射率为 0.8。反射率各通道取 [0, 1]，发射和环境辐射亮度允许大于 1。所有输入均应有限。三角形双面可见，几何法线朝向入射线的起点。退化几何、无效投影或负光强会报告错误，保留上一次的帧和计数器。

## 透视相机的薄透镜景深

默认 `apertureRadius = 0` 保留原来的主射线。要让主体清晰、前后景自然虚化，在调用 `render_offline` 前设置光圈半径和对焦距离。例如场景以米为单位，主体在相机正前方 3 米，光圈半径为 10 毫米时可设置

```cpp
settings.apertureRadius = .01f;
settings.focusDistance = 3.f;
settings.samplesPerPixel = 64;
settings.seed = 42;
```

两个长度都使用世界单位。`focusDistance` 表示从相机光心沿前向轴到对焦平面的距离。对焦点在画面边缘时，用点与相机位置的差向量点乘相机前向单位向量来计算。光圈半径须为有限非负数，开启景深时对焦距离须为有限正数。正交相机使用非零光圈会返回错误。

每个主样本在圆形光圈上按面积均匀取点，射线穿过原像素样本在对焦平面上的位置。深度为 `z` 处的射线束半径为 `apertureRadius * abs(1 - z / focusDistance)`。近裁剪面上的起点和到远裁剪面的射程随方向调整。相机裁剪范围、焦平面构图和平均曝光保持不变。法线与深度引导仍取最近的主射线命中。

光圈取样有独立的固定种子序列，不会消耗像素抖动和漫反射所用的随机数。每个样本的主射线数仍为一。大光圈或高反差的虚焦边界需要增加样本数，以减少可见噪声。模型使用理想圆形光圈，不模拟光圈叶片、衍射或镜片像差。

## 算法与边界

- 透视和正交视图使用引擎的 [0, 1] 裁剪深度。主射线从近面开始，在远面停止。要求 0 < nearPlane < farPlane。相机外的几何保留给间接光和阴影。光源使用平行光、点光和聚光的有限范围衰减，按 `castsShadow` 进行遮挡查询。
- `diffuseBounces` 取 0 至 8。0 时只计算直接光、可见自发光与背景。更高档位用余弦分布采样漫反射半球，逐次累乘表面反射率。小型自发光体需要更多样本。暂不模拟镜面、折射、透明度或法线贴图。
- 单样本取像素中心。多样本模式使用可复现的像素内抖动。每个像素独立生成随机序列，同一构建和输入下，线程调度不改变像素累加顺序。每像素样本数为 1 至 65,536，总像素数至多 33,554,432。
- 可选降噪在曝光前只处理间接光。3×3 核使用视深与世界空间法线引导。深度差达到较近深度的 2%、法线点积不大于 0.95、反射率不一致时拒绝邻居。背景、混合覆盖和突变边缘保留原样。直接光、自发光与阴影不参加滤波。
- 输出每像素占 28 字节，包括 RGB、法线和正视深。开启间接光滤波时额外使用每像素 16 字节的工作区。每个三角形额外预计算 12 字节面法线。已传入的场景、旧输出和线程栈另计。可重复使用只读 BVH，调用期间请保持输入有效且不变。
- `OfflineFrame` 从左上角排列，`write_offline_pfm` 按 PFM 规范从底行写出 32 位浮点 RGB。导出不施加曝光、色调映射或 sRGB 编码。显示时由查看器处理亮度。

## 复测

`shinkou_offline_render_tests` 检查 HDR 数值、裁剪、离屏阴影、点光衰减、聚光角、重叠采样、引导滤波、线程一致性与文件行序。景深用例检查偏离画面中心的焦平面边缘、旋转相机下的失焦范围、近远裁剪和固定种子下的像素一致性。

传入 `--benchmark` 会在同一透视场景下比较光圈半径 0 和 0.1，对焦距离为 4。每组使用 320×180、4 样本、一次漫反射、一次滤波，输出五次运行的中位毫秒数与射线数。串行和两工作线程的测量均包括引导缓冲生成与降噪，不包括构建 BVH 和文件输出。

本机 MinGW Release 的四三角形场景测量如下。两工作线程组还包含参与执行的调用线程。该结果适合比较同一测试下镜头采样的开销，大场景耗时还会受到 BVH 遍历和遮挡分布影响。

| 光圈半径 | 串行中位耗时 | 两工作线程加调用线程中位耗时 |
| --- | ---: | ---: |
| 0 | 46.1521 ms | 17.5062 ms |
| 0.1 | 50.0624 ms | 19.0386 ms |

本机 MinGW Release，4 个三角形、1 盏方向灯，5 帧中位时间如下。两工作线程时调用线程也可协助执行。所有模式每帧发出 230,400 条主射线。同一光圈和种子下，各线程配置的 HDR RGB 逐字节一致。

| 世界单位光圈半径 | 串行 | 2 个工作线程 |
| ---: | ---: | ---: |
| 0 | 46.15 ms | 17.51 ms |
| 0.1 | 50.06 ms | 19.04 ms |

实际使用可按[场景快照示例](OfflineSnapshot.md)转换网格和材质。场景规模、分辨率、反弹次数和光源数量会改变耗时。
