# 粒子、材质与渲染管线接入

以下接口对应标准前向管线。更新后重新编译引擎、内置着色器和依赖引擎头文件的扩展。已有 PBR 参数、阴影常量、粒子结构及后端配置均有变化。

## 入口

| 任务 | 接口与示例 | 运行约束 |
| --- | --- | --- |
| 2D 火花、烟雾与精灵动画 | [ParticleEmitter2DComponent](Particles2D.md) | 局部空间 CPU 模拟，矩形边界碰撞，批次提取保持透明顺序 |
| 3D 粒子与刀光 | [ParticleSystem3D](Particles3D.md) | 默认 16,384 容量。支持 Billboard、Mesh 和 Ribbon，按设备能力选择 Compute 或 CPU |
| 静态直接光与硬阴影 | [bake_lightmap](LightmapBake.md) | 需要无重叠 UV0，不自动展开，不计算多次反弹 |
| BC1–BC7 与距离流送 | [TextureStreamer](TextureStreaming.md) | 加载原生 BC 的 DDS/KTX2，支持 2D 和数组。需提供离线 mip，不转码 Basis 或 Zstd |
| 点光源阴影与影视参数 | [GraphicsSettings](GraphicsSettings.md) | `shadowTiles` 为 1–24。LUT 与反射探针通过 C++ 绑定 |
| 帧生成和光线重建 | [可选 NGX V2 模块](../../engine/dlss/README.md) | DX12 显式渲染图接口，需分别探测能力、提供输入、管理显示节奏 |

`StandardRenderPipeline::set_particles` 持有借用指针。系统须活到提交结束，销毁前先解除登记。调用 `build_world` 后，成功构图的每一帧必须调用一次 `complete_frame(submitted)`，失败或弃帧传 false。标准管线向 Compute 提供场景深度。CPU 深度碰撞需在独立模拟时提供深度数组，避免隐式 GPU 回读。粒子光照按预算绘制可见表面的局部附加光，不写入场景光源表。

## 材质和半透明

```cpp
using namespace shinkou::render;
PbrMaterialDesc glass;
glass.baseColorFactor = {.92f, .98f, 1.f, .42f};
glass.blend = SurfaceBlend::Alpha;
glass.transmission = .9f;
glass.indexOfRefraction = 1.48f;
glass.thickness = .12f;
glass.clearCoat = .35f;
glass.clearCoatRoughness = .08f;
auto material = pipeline.create_material(renderer, glass);
```

- `Opaque` 仍支持裁切和实例化。额外材质层权重为零时沿用普通着色器。`make_pbr_material` 可转换已有 `PbrLightingParameters`。
- `clearCoat` 和 `clearCoatRoughness` 控制清漆层。`anisotropy` 为 −1 到 1，沿 UV 导数生成的切线或副切线拉伸直接光高光。`subsurface`、`scatterColor`、`thickness` 提供薄表面包裹漫反射与背光近似。该模型不计算跨像素的皮肤扩散。
- `Alpha` 和 `Additive` 按物体包围中心的观察空间深度从远到近稳定排序。相交面可用 `WeightedOIT`，它按光学厚度在一张 RGBA16F 目标上累积并合成，近似层间颜色。混用时先合成 OIT，再绘制有序透明，最后绘制粒子。各组之间没有逐像素全局排序。
- `Alpha` 与 `WeightedOIT` 的折射使用不透明场景快照，屏幕外和多层递归折射均不可见。普通 Alpha 不复制背景。透明材质只读场景深度，跳过不透明深度预处理、阴影投射、光追和运动向量。不能同时使用裁切、实例化或烘焙贴图。额外采样槽由折射、烘焙和实例路径共用。
- `lightmap` 绑定线性辐照度除以 π 的结果，`lightmapScaleOffset` 控制 UV0 缩放与偏移。相同光源不要再叠加一份动态直接光。
- 局部反射需要 IBL 的辐照度贴图、预过滤环境和 BRDF LUT。把 1–4 张等宽经纬度预过滤环境按 `reflectionProbes` 的顺序横向拼接，每一级 mip 独立过滤后再拼接。每个盒子给出中心、半尺寸、正过渡宽度。着色器用反射射线与盒子的交点校正方向，按到边界的距离混合，盒外回退到全局辐照度。调用者负责捕获与更新探针。

## 阴影与影视后处理

图集先分配主光级联，聚光灯占一格，点光源用六个连续的 90° 投影面。预算不足六格时整盏点光源跳过投影，仍参与照明。24 格最多容纳四盏独占图集的点光源。固定图集下增加灯数会降低单格分辨率，建议仅给近处重要光源开启投影。可用以下配置调节。

```json
{
  "shadowAtlas": 4096, "shadowTiles": 18, "shadowCascades": 4,
  "dofFocusDistance": 8, "dofHalfRange": 0.75,
  "dofRadius": 5, "dofAperture": 1.5, "dofSamples": 12,
  "vignette": 0.15, "chromaticAberration": 0.5
}
```

`StandardRenderPipelineDesc::film` 或 `set_film` 配置线性 HDR 后处理。景深按深度加权采样，最大半径为零时跳过。将 `gradingLut` 设为宽 N²、高 N 的线性单采样纹理，N 在 2–128。蓝色选择横向切片，红色为片内横轴，绿色为纵轴。`gradingStrength` 在 0–1 间混合，`lutDomain` 指定输入范围上限。景深、调色、暗角和色差共用一个阶段，全部关闭时不建立此阶段。后处理在透明合成后使用不透明场景深度，透明前景可能跟随背景焦距。

## 大场景与提交成本

- `pipeline.set_occluders({{{-10, 0, 4}, {10, 6, 5}}})` 声明实心遮挡盒，坐标相对于当前渲染原点。只放在保证不透明的墙体或地形内部，门窗和空洞必须拆开。移除遮挡物或切换原点时同步更新。当前帧 CPU 构造 128×64 最大深度金字塔，在静态页 BVH 遍历时保守拒绝被遮挡的相机分支，保留投影物。默认没有代理时关闭。统计见 `hizTests` 和 `hizRejected`。不读取上一帧 GPU 深度。
- 设备创建前设置 `RenderBackendConfig::framesInFlight`，DX12、Vulkan 取 2 或 3，默认 2。按每帧栅栏保护命令分配器、上传页和查询资源。DX11 由驱动管理。三帧会占用更多暂存内存，不保证降低输入延迟。
- DX12 对连续至少 512 个同材质、可使用对象常量页的索引绘制分块，工作线程独立录制，每组最多 8 个包，每个在途槽最多 32 个包。主列表按原顺序提交，资源或线程不足时走串行路径。命令包与主列表使用相同的描述符堆，参见 [ExecuteBundle](https://learn.microsoft.com/en-us/windows/win32/api/d3d12/nf-d3d12-id3d12graphicscommandlist-executebundle) 与 [Setting Descriptor Heaps](https://learn.microsoft.com/en-us/windows/desktop/direct3d12/setting-descriptor-heaps)。Vulkan 和 DX11 保留并行 CPU 准备与串行原生命令录制。
- DX12 和 Vulkan 对层号、mip 严格递增的连续上传共用一对状态切换。4096² 纹理的 13 级链最多从 26 次整图状态切换降为 2 次。重复或逆序写入会拆分批次。显存预算还应包含纹理替换期间的新旧链和待回收帧资源。

## 可复测的开销

Windows Release，64×64 离屏，16,384 个活跃粒子，每帧一次实例绘制。预热后计 60 帧，包含构图、模拟、提交与末尾等待，不计编译和像素读回。数值为一次本地运行的总耗时除以帧数，单位为毫秒。高分辨率烟雾还受过绘和带宽影响。

| 后端 | CPU 模拟 | Compute 模拟 |
| --- | ---: | ---: |
| DX11 | 2.445 | 0.114 |
| DX12 | 1.832 | 0.194 |
| Vulkan | 2.781 | 0.959 |

2D 独立 Release 测试中，10 万可见粒子的默认 CPU 批次提取由 7.49–8.35 ms 降至 4.69–5.67 ms，附加力场与曲线的效果组由 12.13–12.40 ms 降至 8.94–9.11 ms。基线是本轮补齐功能后、优化批处理前的版本。该数据不含 GPU 绘制。重测命令见 [2D](Particles2D.md) 与 [3D](Particles3D.md)。

`shinkou_vfx_pipeline_tests` 可传 `dx11`、`dx12` 或 `vulkan`。检查透明排序、加法、OIT、LUT、折射与烘焙光、各向异性高光方向、粒子弃帧重试、点光源图集和高槽位遮挡。DX12 额外连续提交五帧 520 次物体绘制，检查原生命令包计数与回读像素。`shinkou_texture_streaming_tests` 可用相同参数检查格式和驻留换级。缺少设备时用返回码 77 表示跳过。

## NGX 硬件验证

在 RTX 4060 Laptop、驱动 591.86 上，DX12 可选模块分别报告帧生成和光线重建可用。通过引擎渲染图连续四帧输入固定 HDR 平面，帧生成输入输出均为 1280×720，中心像素半精度 RGB 位模式为 `3c00 3400 3000`。光线重建将 853×480 输入重建到 1280×720，中心为 `3bfd 33fd 2ffc`。两项均通过读回与在途资源释放检查。退出时驱动关闭 NGX 用时超过两秒，引擎按现有机制转到后台清理，完成前无法重新初始化 NGX。

测试使用独立目录下的模块和合成引导图。尚未验证运动插值质量、真实场景引导图、HUD 和插帧显示节奏。复测步骤见 [NGX 模块说明](../../engine/dlss/README.md)。
