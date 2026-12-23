# Windows 显卡、抗锯齿与射线查询

引擎的 C++ 入口在 [GpuFeatures.h](../../engine/include/shinkou/render/GpuFeatures.h)、
[Renderer.h](../../engine/include/shinkou/render/Renderer.h) 和
[StandardRenderPipeline.h](../../engine/include/shinkou/render/StandardRenderPipeline.h)。
下列示例使用 `shinkou::render` 命名空间。可以直接使用 C++ 接口，JSON 与画质预设均可省略。

## 选择适配器

```cpp
#include "shinkou/render/WindowsGpu.h"
#include "shinkou/render/StandardRenderPipeline.h"
using namespace shinkou::render;

bool inspect(const GpuAdapter &chosen) {
    if (chosen.software || !chosen.luid) return false;
    RenderBackendConfig request;
    request.adapter.luid = chosen.luid;
    request.enableRayTracing = true;
    request.enableDlss = chosen.vendor() == GpuVendor::Nvidia;
    Renderer renderer(BackendApi::DirectX12, request);
    if (!renderer.initialize()) return false;
    const auto caps = renderer.capabilities();
    const auto &gpu = caps.hardware;
    auto hooks = windows_gpu_diagnostics(gpu.adapter);
    const auto budget = query_gpu_memory_budget(hooks, caps.api);
    // budget.valid 为真时可读取 budget.heaps 中各段的预算和用量。
    return gpu.adapter.luid == chosen.luid;
}
```

通过 `enumerate_windows_adapters()` 填充显卡列表。可以按 `vendor`、`deviceId`、
`luid` 任意组合过滤。指定条件全部匹配后才会创建设备。LUID 仅在当前 Windows 启动周期内有效，
同型号多卡优先由用户选定本次枚举的 LUID。PCI ID 和 LUID 都采用十进制，JSON 中 LUID 使用字符串。
未指定时使用后端默认适配器选择逻辑。使用 `Engine` 时把这些值传至 `EngineConfig` 对应字段。

物理显卡的 `dedicatedBytes` 和 `sharedBytes` 描述容量。运行时的 DXGI 钩子读取节点 0
的进程预算、用量、剩余预算和预约量。可以保留钩子并定期查询。预算可能随其他应用的占用变化，
不支持预算查询时检查 `valid` 和 `error`。切换适配器后请重新创建钩子。

| 设备 | 可用路径 |
| --- | --- |
| NVIDIA | 根据 DXR 或 Vulkan 能力开启硬件查询。额外通过 NGX 探测 DLAA、DLSS |
| AMD | 根据实际 DXR 或 Vulkan 能力开启硬件查询。可使用 TAAU、TAA、SMAA 等通用路径 |
| Intel、其他厂商 | 采用相同的图形 API 查询。驱动缺少光追支持时由调用者选择严格失败或 CPU 回退 |
| DX11 | 支持通用抗锯齿。光追请求可以明确选择 CPU BVH |

`hardware.dxrTier` 以 10、11 表示 DXR 1.0、1.1。`shaderModel` 以 65 表示 SM 6.5。
`hardware.rayPipeline` 表示设备报告的光追管线能力。`inlineRayQuery` 表示内联查询能力。
`supportsRayTracing` 和 `hardware.rayApi` 表示本次成功启用的引擎查询路径。
只看显卡名称、显存或厂商无法得出这些结论。设备恢复后重新查询。

## 选择抗锯齿

```cpp
StandardRenderPipelineDesc desc;
desc.width = 1920;
desc.height = 1080;
desc.antiAliasing.mode = AntiAliasing::MSAA;
desc.antiAliasing.samples = 4;
desc.antiAliasing.allowFallback = false;
StandardRenderPipeline pipeline;
// 在 renderer.initialize() 后调用并检查返回值。
if (!pipeline.initialize(renderer, desc)) throw std::runtime_error(pipeline.last_error());
const auto &effective = pipeline.anti_aliasing();
```

面向设置菜单时可调用 `select_anti_aliasing` 预检。运行时再看 `effective.requested`、
`active`、`samples`、`reason` 以及 `render_width()`、`render_height()`。
NGX 的推荐尺寸在管线初始化或窗口大小改变时查询。更换模式时先完成当前帧并等待设备空闲，
重新初始化管线并重建由其持有的材质。示例工程在启动时读取 [Graphics.json](../../engine/samples/Graphics.json)。

| `antiAliasing` | 实现和独立参数 |
| --- | --- |
| `default` | 兼容原有 `dlss` 和 `taa`。显式指定其他模式时以该模式为准 |
| `off` | 关闭抗锯齿。保留单独的 `renderScale` |
| `fxaa` | 显示变换后的方向性边缘过滤。相对阈值 `fxaaThreshold`，绝对阈值 `fxaaMinThreshold` |
| `smaa` | [SMAA 1x](https://github.com/iryoku/smaa/tree/71c806a838bdd7d517df19192a20f0c61b3ca29d) 的颜色边缘检测、面积与搜索表权重计算、邻域混合。阈值 `smaaThreshold` |
| `msaa` | `msaaSamples` 取 2、4、8。PBR 和天空绘制至多采样目标，硬件解析 HDR 颜色。后处理另绘制单采样深度 |
| `ssaa` | `ssaaScale` 为单轴比例 1.01–2，覆盖 `renderScale`。2 表示四倍像素，在线性光空间缩小 |
| `taa` | 在内部尺寸执行带运动重投影、历史夹取、深度拒绝及投影抖动补偿的时域累积 |
| `taau` | `renderScale` 取 0.25–1，按输出尺寸保存和重投影时域历史，后续泛光和显示使用输出尺寸 |
| `fsr`、`xess` | Windows x64 DX12。原生抗锯齿和时间超分共用 `upscaleQuality`，详见下文 |
| `dlaa`、`dlss` | 需要创建设备时开启 `enableDlss`。DLAA 原生尺寸，DLSS 默认 Quality，具体档位使用 `dlss` |

显式选择通用模式时，将 `dlss` 设为 `off` 或省略。JSON 中同时指定冲突的模式会返回错误。
例如在示例的 `Graphics.json` 中替换以下字段，即可请求 4× MSAA，并在设备支持时初始化光追查询。

```json
{
  "gpuVendor": "any",
  "dlss": "off",
  "antiAliasing": "msaa",
  "msaaSamples": 4,
  "allowAAFallback": false,
  "enableRayTracing": true
}
```

默认允许回退。MSAA 按请求值向下逐级匹配，
最低 2× 仍不可用时选 SMAA。NGX 缺失时使用 TAA，旧配置关闭 TAA 时使用普通缩放。
`allowAAFallback=false` 时不接受降级。内存分配错误会返回失败。

`hardware.sample_mask(format)` 的位值为 1、2、4、8，颜色还要求能够硬件解析。
`hardware.supports_msaa(4)` 检查 RGBA16F 与标准深度格式的交集。
自定义渲染图的颜色、深度及 PSO 必须使用一致的采样数，使用
`backend.resolve_texture(destination, source)` 解析。自动 MSAA 仅用于标准阶段序列。
向场景叠加精灵时使用 `pipeline.anti_aliasing().samples` 创建精灵 PSO，
解析后写入交换链的显示管线保持单采样。示例见 [EngineSample.cpp](../../engine/samples/EngineSample.cpp)。
DLSS 5 枚举继续保留，不能在配置中选择。

## 批量射线查询

构建时使用 DXC 将 `RayQuery.hlsl` 和 `DxrLighting.hlsl` 编译并嵌入对应后端，运行时无需单独分发光追着色器。
可用 `-DSHINKOU_RAY_DXC=.../dxc.exe` 指定编译器。仅支持 DXIL 的 DXC 可构建 DXR，
Vulkan 光追还需编译器支持 `-spirv`。
DX12 要求 [DXR 1.1 内联光追](https://devblogs.microsoft.com/directx/dxr-1-1/) 和 SM 6.5。
Vulkan 路径使用 Vulkan 1.2 及 [KHR acceleration structure 和 ray query](https://docs.vulkan.org/guide/latest/extensions/ray_tracing.html)。
缺少着色器或设备功能时硬件查询保持关闭。缺少 DXC 时仍可构建常规渲染与 CPU BVH。

```cpp
RayScene scene;
std::string error;
if (!scene.build({{{-1,-1,2}, {1,-1,2}, {0,1,2}}}, error))
    throw std::runtime_error(error);
std::vector<TraceRay> rays{{{0,0,0}, 0.001f, {0,0,1}, 100.f}};
auto result = renderer.trace_rays(scene, rays, RayPolicy::RequireHardware);
if (!result) throw std::runtime_error(result.diagnostic);
const auto &hit = result.hits.front();
// 命中时 hit.triangle 为 0，hit.t 为 2，重心权重为 1-u-v、u、v。
```

- 输入世界空间、不透明、双面三角形。顶点索引按传入顺序展开。方向可不归一化，
  命中位置为 `origin + t * direction`，方向为单位向量时 `t` 表示距离。
- `RayPolicy::RequireHardware` 默认严格要求硬件，`PreferHardware` 允许 CPU 回退，
  `Cpu` 强制使用 CPU BVH。`execution` 标识实际路径。`diagnostic` 包含失败或回退说明。
- 每批 1–4,194,240 条射线。要求所有输入有限，方向非零且 `0 <= tMin < tMax`。
  未命中时 `hit()` 返回假。共边或共面重叠三角形的等距命中顺序不保证一致。
- 同一设备缓存最近一个场景的 BLAS 和 TLAS。更新几何时再次调用 `build`，失败保留旧场景。
  在提交线程、渲染帧外调用。当前接口同步等待 GPU 结果，适合批量可见性查询、工具和烘焙。
  DX12 和 Vulkan 复用批量输入、输出及加速结构的临时缓冲。Vulkan 只等待本次提交的围栏。

## Windows DX12 超分辨率

[安装脚本](../../Tools/Install-RenderSdk.ps1)从固定提交获取
[AMD FidelityFX SDK](https://github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK/tree/7539ae8b6568ad29ed78a753404351daf3b5cca7)
和 [Intel XeSS](https://github.com/intel/xess/tree/de0fb9c1c510661c571164e1418ceca8101dab69)
所需文件并校验 SHA-256。首次构建前运行，已有构建目录也可重新配置。
可以指定 `-Provider amd` 或 `-Provider intel`，二者互相独立。没有 SDK 时仍可构建其他渲染功能。

```powershell
./Tools/Install-RenderSdk.ps1 -BuildDirectory out/build/mingw-debug
cmake -S . -B out/build/mingw-debug -DSHINKOU_TEST_UPSCALERS=ON
cmake --build out/build/mingw-debug --target shinkou_engine_sample shinkou_render_pipeline_execution_tests --parallel 6
ctest --test-dir out/build/mingw-debug -R 'shinkou_(fsr|xess)_dx12_tests' --output-on-failure
```

运行库 `amd_fidelityfx_upscaler_dx12.dll` 和 `libxess.dll` 放在实际可执行文件旁。
多配置构建时将脚本的目标目录设为相应配置的目录。使用其他 SDK 路径可以设置
`SHINKOU_SR_SDK`，目录结构与脚本生成的 `out/sr-sdk` 一致。发布产品时请遵循各 SDK 的分发条款。
SDK 和运行库留在本地构建目录，仓库不打包这些二进制文件。

`hardware.fsrRuntime` 和 `hardware.xessRuntime` 表示编译了适配器且发现对应文件。
只有成功查询输入尺寸并初始化上下文后，`anti_aliasing().active` 才报告对应算法。
两个 SDK 均直接探测当前 DX12 设备，具体实现版本由 SDK 和显卡决定。
不以厂商或 FSR API 头文件版本推断实际使用了哪一代模型。
初始化失败时默认改用 TAA 和 `renderScale`，严格模式直接返回错误。执行中失败会报告该帧失败。
一个设备同时使用一个 FSR 或 XeSS 时域上下文，切换前完成帧、等待空闲并重新初始化管线。
DX11 和 Vulkan 可使用 TAAU，未加载这两个 DX12 运行库。

```cpp
StandardRenderPipelineDesc desc;
desc.antiAliasing.mode = AntiAliasing::XeSS; // 或 AntiAliasing::FSR
desc.antiAliasing.quality = UpscaleQuality::Quality;
desc.antiAliasing.allowFallback = false;
```

`UpscaleQuality::NativeAA` 将内部尺寸设为输出尺寸。其他档位由各 SDK 决定输入尺寸。
管线提交线性 HDR 颜色、深度、RG16F 运动向量及亚像素抖动。窗口改变、设备恢复和
`invalidate_history()` 会重置时域历史。全屏 UI 在超分后绘制。帧生成、光线重建与 DLSS 5 未启用。

## 光追反射、间接光和降噪

### 实时硬件模式

在创建设备时传入 `enableRayTracing = true`，再启用 `rayLighting.realtimeHardware` 和反射或 GI。
[跨后端配置及资源要求](GraphicsSettings.md#dx12-与-vulkan-实时硬件光追)列出了两条路径的限制。
在标准管线里，DX12 和 Vulkan 的命中着色、漫反射探针和光照合成都在 GPU 上完成。
`stats.execution` 区分 DXR 1.1 与 Vulkan Ray Query，`stats.gpuTransfer` 标明光照图是否在 GPU 上传递。
将 `realtimeHardware` 和兼容字段 `realtimeDxr` 保持关闭，即可用下方参考模式。

### 参考模式

示例 [GraphicsRayTracing.json](../../engine/samples/GraphicsRayTracing.json) 在 DX12 使用 FSR 和硬件光追。
开发时可以用 `rayPolicy=preferHardware` 显式允许 CPU 查询。单独启用 `enableRayTracing` 只准备查询服务。
设置菜单可通过 [RayLighting.h](../../engine/include/shinkou/render/RayLighting.h) 配置两种效果及各自强度。
在 `StandardRenderPipelineDesc::rayLighting` 中设置参数，或直接调用 `RayLighting::render` 取得 RGBA16F 结果。
RGB 保存线性辐射亮度，A 保存正的相机空间深度，未命中时为零。空场景或全未命中时不分配输出。
`ray_lighting_stats()` 返回实际执行后端、主射线数、命中数、两类次级射线数及降噪状态。

- 读取启用 `retainCpuCopy` 的索引三角形，位置为顶点起始处的 float3。支持 16/32 位索引、
  firstIndex、vertexOffset、世界变换及摄像机视野外的网格。沿用场景提取的投影物列表。
  几何保持不变时复用 BVH、BLAS 和 TLAS。使用标准管线创建材质时自动记录 PBR 常量。
- 主射线从近裁面发出。反射采用菲涅耳权重和粗糙度扰动，漫反射采用余弦半球采样。
  次级命中按发光因子及方向光、点光和聚光灯计算，未命中时使用可配置的常量环境光。
  单次反弹，几何面法线，双面不透明。暂不采样材质纹理、透明遮罩、蒙皮变形或次级命中的阴影。
- 法线偏移取指定偏移和位置模长乘以 4 倍 float 机器精度的较大值。
  忽略两边叉积长度不超过边长乘积 1e-7 的近共线三角形。FP16 输出最大值 65504。
- 空间降噪执行两轮不同步长的深度与法线双边过滤，按全分辨率场景深度上采样后加到 HDR 场景色。
  开启镜面反射时关闭 SSR，避免重复计算。随后才执行 TAA、超分、泛光和显示变换。
- 当前实现同步等待批量查询，CPU 负责生成射线、着色和空间滤波。适合有限分辨率、预览和工具。
  大场景须实测预算。没有全 GPU 异步调度或专用时域光追降噪器。

## 验证

```powershell
cmake --build out/build/mingw-debug --target shinkou_gpu_features_tests --parallel 2
ctest --test-dir out/build/mingw-debug -R shinkou_gpu_features --output-on-failure
./out/build/mingw-debug/shinkou_gpu_features_tests.exe dx12 --rays-only
./out/build/mingw-debug/shinkou_gpu_features_tests.exe vulkan --rays-only
```

`--rays-only` 做无窗口检查，要求真实硬件路径可用。测试使用镜头外物体、可移动遮挡物和 63×47 光照图，
检查透明度变化、加速结构更新、镜面反射遮挡、探针换色以及渲染图 GPU 复制。标准测试仍可在无硬件光追时检查回退策略。

测试程序会列出当前适配器。将输出的十进制 LUID 作为第二个参数，可以对指定显卡复测。
测试比较 129 条射线的最近命中、未命中、距离区间、非单位方向、缓存复用和几何重建，
距离和重心坐标的绝对误差阈值为 1e-5。抗锯齿测试在 128×96 的目标上读回斜边像素，
覆盖 FXAA、SMAA、TAA、TAAU、SSAA 和 2×、4×、8× MSAA 请求。
另测镜面中的视野外发光体、噪声过滤、背景及 HDR 合成。
指定 LUID 后追加 `bench` 可运行同步光照基准。160×90、单个三角形、两种效果各 2 个样本、双边降噪，
12 帧的墙钟时间包括几何提取和各批查询等待，不含后续光栅绘制。
本机 RTX 4060 Laptop、MinGW Debug 的一次测量为 DXR 11.39 ms/帧，Vulkan 8.42 ms/帧。
小批次的 CPU BVH 参考路径约 8.67 ms/帧。不能据此推断其他场景的帧率。
