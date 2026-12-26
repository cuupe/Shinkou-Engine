# 运行时图形设置

Windows 开发者可直接使用 [显卡能力、抗锯齿与射线查询 API](WindowsGpu.md)。
文档包含显卡枚举、显存预算、独立采样配置、严格匹配与回退策略、光追调用示例。

在仓库根目录启动独立示例。构建目录可按本机预设替换。

```powershell
./out/build/mingw-debug/shinkou_engine_sample.exe dx12 --graphics engine/samples/Graphics.json --frames 120
```

`--graphics` 选择标准运行时管线。省略 `--frames` 时示例只跑三帧，指定 0 时一直运行到关闭窗口。
[示例配置](../../engine/samples/Graphics.json)请求 HDR 和 DLSS Quality。启动日志中的
`display`、`dlss-active`、`render` 和 `output` 表示实际选择。
帧统计中的 `dlss/pack_motion` 与 `dlss` 表示转换速度和执行超分辨率的两个阶段。
不指定配置时保持原有启动行为。编辑器视口和 ImGui 仍使用 SDR。

[动态分辨率示例](../../engine/samples/GraphicsAdaptive.json)使用中等预设、SDR 和 TAAU。
重新构建后，将上面的配置路径换成 `engine/samples/GraphicsAdaptive.json` 即可试用。
在 1280×720 客户区中，场景尺寸可在 800×450 和 1280×720 之间调整。输出始终保持
1280×720。该示例不要求厂商超分模块。原有配置默认维持固定比例。

## DX12 与 Vulkan 实时硬件光追

游戏可以在 `StandardRenderPipeline` 上开启实时光追。DX12 和 Vulkan 共用 [场景采集与缓存](../../engine/src/render/backends/RayLightingScene.h) 和 [光照着色器](../../engine/shaders/DxrLighting.hlsl)，分别通过 [DXR](../../engine/src/render/backends/DxrLighting.cpp) 和 [Vulkan Ray Query](../../engine/src/render/backends/VulkanLighting.h) 调度。

```json
{
  "enableRayTracing": true,
  "realtimeHardware": true,
  "rayPolicy": "hardware",
  "rayReflections": true,
  "rayGI": true,
  "rayIndirectStrength": 1.0,
  "raySamples": 2,
  "rayMaxDimension": 2560,
  "rayDenoise": true,
  "rayLocalSpecularStrength": 0.5
}
```

使用 C++ 时，先在创建设备前设置 `RenderBackendConfig::enableRayTracing = true`，再在管线初始化前设置 `desc.rayLighting.realtimeHardware = true` 和 `desc.rayLighting.reflections = true`。用 `pipeline.create_material` 登记 PBR 材质，再按常规调用 `build_world`、提交、`complete_frame`。运行中可用 `set_ray_lighting_active(false)` 暂停射线调度。查询 `ray_lighting_stats()` 可查看最近一次调度的执行方式、主射线、命中、反射和可见性计数。

DX12 要求 DXR 1.1 和 Shader Model 6.5。Vulkan 需要 1.2、支持计算的图形队列、缓冲区设备地址、KHR 加速结构、延迟主机操作和 KHR 射线查询。构建需提供 DXC，Vulkan 需支持 SPIR-V 输出。内联射线查询与光照内核嵌入引擎。设备或内核不可用时，严格硬件模式会返回错误。DX11 保留按适配器 LUID 匹配的 DX12 辅助队列。

- `rayGI` 可独立于 `rayReflections` 开启。实时路径每帧为 12×8×12 个探针各发出 64 条球面分布的射线。射线拾取自发光、环境色和命中表面的直接照明，直接照明还会检查通往光源的遮挡。使用一阶球谐系数和三线性插值，按接收表面的法线、基础色和金属度计算漫反射。统计中的 `indirect` 只计探针发出的 73728 条射线。关闭 GI 或强度为零可跳过探针调度。
- 可在 C++ 里设置 `probeCenter` 和三轴均为正的 `probeHalfExtent`，将采样区固定在需要照明的游戏空间。默认半尺寸全零，使用可追踪几何的包围盒。场外查询钳制到边界。稀疏探针只能近似一次间接光，插值可能跨越薄墙，镜面命中点会对有贡献且开启 `castsShadow` 的光源追踪遮挡射线。大范围关卡应控制采样区大小。
- `shadowTiles` 控制图集预算，默认 24。先给投影平行光分配级联，其余按提取顺序分给有效的聚光灯和点光源。每个聚光灯占一格，点光源按 +X、−X、+Y、−Y、+Z、−Z 连续占六格。遇到放不下的点光源时保留其照明，继续为后续聚光灯寻找空位。主光使用 4×4 深度比较过滤，局部光和体积雾使用 2×2 过滤。
- 默认按相机视锥分级，在以世界原点为基准的光源坐标中对齐阴影纹素。固定场地可在 C++ 中设置 `ShadowSettings::cascadeCount=1`、`focusCenter` 和正值 `focusRadius`，让单级主光投影固定于指定区域，深度范围跟随该区域，接收相机使用完整的远裁剪距离。此时若总共使用 5 至 13 个槽位，主光占 4×4 图集网格左上方的 2×2 区域，其他槽位各占一格。默认半径为 0，使用原有的相机距离设置。
- C++ 选项 `StandardRenderPipelineDesc::smaaAfterMsaa` 和 `fxaaAfterMsaa` 均默认关闭。实际启用 MSAA 时可追加其中一种呈现滤波，两者同时开启时优先使用 SMAA。阈值沿用 `smaaThreshold`、`fxaaThreshold` 和 `fxaaMinThreshold`。PBR 的多采样裁剪材质会输出样本覆盖掩码，深度和阴影仍按裁剪阈值处理。相关 C++ 结构布局已变化，需重新编译调用模块。
- `StandardRenderPipeline` 在相机可用、局部灯有效且 `RenderView::fog.density` 为正时，对使用内置 PBR 材质的标准不透明场景集中计算雾。默认的 `fog_full` 读取原尺寸深度，每个可见像素只积分一次并立即合成，无需半分辨率中间纹理。只有平行光时跳过此局部雾通道。
- C++ 和 JSON 选项 `halfResolutionFog` 默认关闭。开启后，`fog_integrate` 用半宽半高的 RGBA16F 纹理保存散射和透射率，`fog_resolve` 按原尺寸深度重建。两个模式都在光追合成后执行。独立前向渲染、自定义阶段或执行器、混用外部材质和包含精灵的场景保留逐材质路径。
- TAA 和 TAAU 按同一个像素读取当前深度和运动矢量。重投影时先逐个检查相邻历史像素的深度，再混合通过检查的颜色。TAAU 根据各自的纹理尺寸定位输入像素与历史像素。
- 光滑表面接受 1–4 个稳定采样，用于单次镜面反射。对光泽明显的表面，每像素至多另发一条可见性射线，检验最强局部高光的遮挡。按材质范围建立几何描述，不透明三角形由硬件直接求交，镂空材质保留逐候选透明度测试。等分辨率合成使用中心及上下左右共 5 个深度引导采样，较低分辨率可用 4×4 采样重建。原有 CPU、DXR 和 Vulkan 的参考积分器仍可用于间接光和交叉校验。
- 目前支持保留 CPU 副本的 `PbrMeshVertex` 及 16 或 32 位三角形索引，可处理非均匀缩放、分段索引、变形顶点和相机外几何。硬件光追跳过未登记的材质。将材质的 `visibleInRays` 设为 `false` 可从光追场景排除该几何体，`castsShadow` 单独控制阴影贴图投射。需要先将实例化绘制展开为独立变换。基础色与裁剪使用 256×256 的 RGBA8 或 BGRA8 纹理页，最多 256 页。通过 `Renderer` 更新保留的 CPU 纹理副本后，同一句柄的图集页会重新采样。仅在 GPU 端写入的纹理、半透明折射及复杂材质图仍有限制。
- 顶点和索引不变时复用加速结构。顶点数、索引、材质分段和不透明标记保持一致时，动态网格可以原地更新底层加速结构。连续更新 59 次后，下次几何变化会完整重建。拓扑变化会立即触发重建。几何和反射贴图图集使用本地显存。[独立光追场景](SceneExtraction.md) 的绘制、资源和材质版本匹配时跳过几何收集。相机与灯光参数逐帧更新。动态几何仍可能触发全量收集，超大场景应实测时间与显存开销。
- 在标准管线中，DX11 合成端和 DX12 光追队列通过 [共享资源](https://learn.microsoft.com/en-us/windows/win32/api/d3d12/nf-d3d12-id3d12device-createsharedhandle) 和 [队列等待](https://learn.microsoft.com/en-us/windows/win32/api/d3d11_3/nf-d3d11_3-id3d11devicecontext4-wait) 交换半精度 HDR 图。在合成前复制到图内纹理，后续光追等待读取结束的信号。CPU 仅在复用上传资源、显式查询统计和销毁时等待尚未完成的光追任务。DX11 不可共享时回退到整图回读。
- DX12 和 Vulkan 复用呈现设备的图形队列。`ray_lighting` 直接读取光追输出缓冲区的半精度颜色和深度，省去原来的整图复制。行跨度按 32 个像素对齐，合成阶段按实际图像尺寸检查边界。GPU 传递图像时 `ray_lighting_stats().gpuTransfer` 为真。CPU 侧每个 8×8 线程组只接收 16 字节统计数据，显式查询统计可能等待 GPU。直接调用 `RayLighting::render` 且未请求图传递时仍同步返回像素。相关 C++ 结构布局已变化，应同步重编调用模块。

## 配置字段

使用 UTF-8 JSON 对象，最大 64 KiB。先应用预设，再覆盖所写字段。字段名和值区分大小写。
未知字段、类型错误或非法范围会使整个配置失败。只想使用预设时可写
`{"quality":"medium","hdr":true,"dlss":"balanced"}`。

| 字段 | 可选值与作用 |
| --- | --- |
| `quality` | `low`、`medium`、`high`、`ultra`。默认 high |
| `width`、`height` | 初始窗口尺寸 1–16384。运行时使用实际客户区像素计算输出尺寸 |
| `frameLimit`、`vsync` | 0–1000 FPS，0 关闭软件限帧。垂直同步独立控制 |
| `renderScale` | 0.25–2。关闭 DLSS 或回退时控制内部尺寸，缩放后每边最多 16384 像素 |
| `dynamicResolution` | 默认 false。开启后以 `renderScale` 为初始比例和上限，上限不得超过 1 |
| `minRenderScale` | 最低单轴比例 0.25–1，默认 0.5。启用动态分辨率时不得超过 `renderScale` |
| `targetGpuMs` | GPU 阶段累计时间预算 1–100 毫秒，默认 16.67。独立于帧率上限和垂直同步 |
| `dlss` | `off`、`quality`、`balanced`、`performance`、`ultraPerformance`、`dlaa` |
| `antiAliasing` | `default` 兼容原有 `dlss` 和 `taa`。显式模式可选 `off`、`fxaa`、`smaa`、`msaa`、`ssaa`、`taa`、`taau`、`dlaa`、`dlss`、`fsr`、`xess`。选择通用模式、FSR 或 XeSS 时把 `dlss` 改为 `off` |
| `upscaleQuality` | DX12 的 FSR、XeSS 可选 `nativeAA`、`quality`、`balanced`、`performance`、`ultraPerformance`，默认 `quality` |
| `msaaSamples`、`ssaaScale`、`allowAAFallback` | MSAA 模式可选 2、4、8，其他模式也接受 1 表示单采样。SSAA 单轴倍率 1.01–2。允许抗锯齿降级默认为真 |
| `fxaaThreshold`、`fxaaMinThreshold`、`smaaThreshold` | FXAA 相对阈值和 SMAA 阈值为 0.001–1，FXAA 绝对阈值为 0–1 |
| `gpuVendor`、`gpuDeviceId`、`gpuLuid` | 按 `any`、`nvidia`、`amd`、`intel`、十进制 PCI 设备编号或十进制 LUID 字符串筛选。省略字段代表不限制 |
| `enableRayTracing` | 初始化硬件射线查询服务，默认关闭。应用通过 `Renderer::trace_rays` 传入自己的三角形场景和射线 |
| `realtimeHardware` | 选择当前后端的实时硬件光照内核，要求 `rayPolicy` 为 `hardware` 且开启反射或 GI。默认关闭。兼容原 `realtimeDxr` 字段，两个配置同时存在时须一致 |
| `rayLocalSpecularStrength` | 最强局部高光的额外可见光强度，0–16，默认 0.5，设为 0 可跳过可见性射线 |
| `rayReflections`、`rayGI`、`rayDenoise` | 镜面反射和单次漫反射间接光默认关闭。启用光照后默认执行双边降噪。光追反射取代 SSR |
| `rayPolicy` | `hardware` 默认要求启用硬件光追。还可选 `preferHardware` 允许 CPU 回退，或 `cpu` |
| `rayMaxDimension`、`raySamples` | 实时硬件光照允许长边 1–2560 和 1–4 次采样，参考路径允许长边 1–1024 和 1–16 次采样。默认 256 和 1。实际尺寸不会超过场景分辨率 |
| `rayDistance`、`rayBias` | 次级射线长度 0.001–1000000，默认 100。法线偏移 1e-7–100，默认 0.001，必须小于射线长度 |
| `rayReflectionStrength`、`rayIndirectStrength` | 分别控制反射和间接光的强度，0–16，默认 1 |
| `anisotropy` | 1–16 的整数。PBR 材质采样。Vulkan 按物理设备上限限制 |
| `depthPrepass`、`shadows` | 布尔开关 |
| `reuseStaticAtlas` | 默认开启。标准阶段序列对静态投影者和阴影图集做[跨帧复用](ShadowReuse.md)，任一区失效即重绘整图 |
| `retainOfflineMaterials` | 默认关闭。只在创建材质时登记 PBR 参数，允许未启用实时光追的管线[导出离线快照](OfflineSnapshot.md) |
| `shadowAtlas`、`shadowCascades`、`shadowTiles`、`shadowDistance` | 图集边长 128–16384，级联 1–8，总槽位 1–24，距离 1–100000 |
| `dofFocusDistance`、`dofHalfRange` | 对焦距离 0.001–1000000，对焦范围半宽 0–1000000，单位与场景一致 |
| `dofRadius`、`dofAperture`、`dofSamples` | 最大模糊半径 0–64 像素，光圈强度 0–64，采样数 1–64。半径默认为 0，关闭景深 |
| `vignette`、`chromaticAberration` | 暗角强度 0–1，色差 0–32 像素，均默认关闭。分级调色表通过 [FilmSettings](VfxPipeline.md) 绑定线性纹理 |
| `sky`、`skyIntensity` | 天空开关和 0–100 强度 |
| `ssao`、`ssr`、`bloom`、`taa`、`motionBlur` | 环境光遮蔽、反射、泛光、时域抗锯齿和运动模糊。单独关闭 SSAO 会同步关闭 SSR，单独开启 SSR 会同步开启 SSAO。显式指定互相冲突的值会报错 |
| `hierarchicalReflections` | SSR 启用时，允许单采样内置 PBR 输出表面数据并使用四级最小深度。MSAA 和不兼容材质保留原路径 |
| `tileMotionBlur` | 运动模糊启用时，允许从相邻的 16×16 速度块获取高速物体的运动范围 |
| `layeredDof` | 有非零光圈和半径时启用半分辨率前后景分离。以上三个增强开关由 Ultra 预设默认启用，见[屏幕效果和测试](ScreenEffects.md) |
| `autoExposure`、`metering`、`exposureEV` | 自动曝光开关，`average` 或 `histogram`，补偿 −16 到 +16 EV。关闭自动曝光时直接按 2 的 EV 次幂调整亮度 |
| `toneMapper` | SDR 可用 `aces` 拟合曲线、`reinhard`、`linear` 或 `pbrNeutral`。最后一项在场景线性空间应用 PBR Neutral 曲线，沿用统一的 sRGB 编码。HDR 输出仍按显示设备映射 |
| `sharpness`、`contrast`、`saturation` | 锐化 0–1，对比度和饱和度 0–2 |
| `hdr`、`paperWhiteNits`、`peakNits` | 请求 HDR。纸白 80–500 nit，峰值 80–10000 nit 且不低于纸白。请按显示器能力设置 |

| 预设 | 比例 | 各向异性 | 阴影图集 / 级联 | SSAO 采样 | SSR 步数 | 泛光层级 |
| --- | --- | --- | --- | --- | --- | --- |
| low | 70% | 1 | 关闭 | 关闭 | 关闭 | 关闭 |
| medium | 85% | 4 | 1024 / 2 | 8 | 关闭 | 3 |
| high | 100% | 8 | 2048 / 4 | 16 | 64 | 5 |
| ultra | 100% | 16 | 4096 / 4 | 32 | 128 | 6 |

## 引擎接入

用 `parse_graphics_settings` 解析字符串，示例入口在 [EngineSample.cpp](../../engine/samples/EngineSample.cpp)。
在创建设备前传入 `EngineConfig` 的窗口尺寸、`vsync`、`targetFrameRate`、
`requestHDR`、`adapter`、`enableRayTracing` 和 `enableDlss = graphics.requests_dlss()`。将
`graphics.pipeline` 的尺寸设为实际窗口像素后传给 `StandardRenderPipeline::initialize`。
窗口变化时在完成上一帧之后调用 `resize`。相机切换时调用 `invalidate_history()`。
显示模式和设备级选项在启动时生效。切换输出设备或系统 HDR 状态后需重建设备和管线。

场景使用线性 RGBA16F。显示变换在曝光、环境光遮蔽和泛光合成后执行。
SDR 输出使用 sRGB。scRGB 使用 FP16，线性 1.0 对应 80 nit。HDR10 使用
Rec.2020 色度与 ST 2084，10 位交换链。HDR 高光超过纸白后平滑压缩至显示峰值。
`offscreenEncoding` 允许对显式浮点目标进行显示编码测试，便于没有 HDR 屏幕的开发环境验证像素。
测试不覆盖显示器校准、操作系统合成或 HDR10 静态元数据。

| 环境 | 窗口和输出 | DLSS |
| --- | --- | --- |
| Windows DX11 / DX12 | Win32。检测当前显示器的高级颜色状态，支持时用 FP16 scRGB，否则 SDR | 可选 x64 NGX 模块 |
| Windows Vulkan | Win32。优先 scRGB，其次 HDR10，最后 SDR | 可选 x64 NGX 模块 |
| 非 Windows Vulkan | 需要 SDL3 输入、Vulkan 加载器、glslc、支持的窗口系统和设备。依据表面公布的格式选择输出 | 提供 Linux x86-64 模块构建入口 |
| Null / 无兼容设备 | Null 只供无窗口合约测试，缺少所请求的原生设备时初始化失败 | 关闭 |

Linux 和 macOS 有专用的 Vulkan 预设。安装 Vulkan 头文件、加载器和 glslc 后，
在项目根目录执行以下命令。macOS 将第一行改成 `preset=macos-vulkan`，并提供兼容
Vulkan 的实现，例如 MoltenVK。

```sh
preset=linux-vulkan
cmake --preset "$preset"
cmake --build --preset "$preset" --parallel 4
ctest --preset "$preset"
./out/build/"$preset"/shinkou_engine_sample vulkan --graphics engine/samples/Graphics.json --frames 120
```

这些预设关闭编辑器与 ImGui，启用 SDL3 窗口和输入。Vulkan 开启可用的 portability 扩展。
CTest 中设备不可用的测试会标为跳过，需核对实际执行数量。当前验证机器为 Windows，
其他系统的完整编译、打包和真机显示仍需验证。
本次没有增加独立 Metal、WebGPU、主机 SDK 或移动应用入口。

## 动态分辨率的行为

仅标准自动阶段支持此选项。可用 `off`、`fxaa`、`smaa`、`taa`、`taau` 或关闭
DLSS 后的 `default`。与自定义阶段、MSAA、SSAA、DLSS、DLAA、FSR 或 XeSS 组合会报告配置错误。
在 DX11 或无法提供有效时间戳的设备上直接使用固定比例。需要更低固定负载时，可把
`renderScale` 设为 0.75，或关闭动态分辨率并选择 `low` 预设。

DX12 和 Vulkan 使用已取回的 GPU 时间戳，无额外同步等待。控制器对各阶段耗时之和做指数平滑。
连续 12 次超过预算的 108% 时下调，连续 60 次低于 80% 时上调。每次按单轴 1/16 的步长
调整并限制在配置范围内，提出变更后等待 30 个有效样本。重复、无效或可能截断的采样不会
触发调节。多个队列并行时耗时相加可能高于实际帧时间，CPU 或垂直同步受限时也无法保证目标帧率。

应用可读取 `anti_aliasing().scale`、`render_width()` 和 `render_height()` 查看实际选择。
示例在退出时用 `dynamic-resolution` 一行输出最终比例、场景尺寸、预算和最近一次可用的阶段耗时总和。
`gpu-pass-sum-ms=unavailable` 表示当前没有有效样本。默认的三帧运行不足以观察一次自动降档。
内部比例改变会重置时域图像和运动历史，保留曝光历史。分配失败且设备仍可用时继续使用
上一组目标，并在 `last_plan().diagnostics` 中报告。关闭 `dynamicResolution` 即可恢复固定比例。

## 可选 NVIDIA 模块

默认引擎构建不依赖厂商 SDK。模块通过可执行文件旁的动态库加载，支持 MinGW 主程序搭配
MSVC 编译的 Windows 模块。以下命令使用已验证的 [NVIDIA DLSS SDK v310.4.0](https://github.com/NVIDIA/DLSS/tree/v310.4.0)。
SDK 和厂商运行库留在本机构建目录。发布前检查 SDK 许可，并为自己的游戏传入专用的
`-DNGX_PROJECT_ID=<项目 GUID>`。默认 GUID 仅用于 Shinkou 示例。

```powershell
git clone --depth 1 --branch v310.4.0 https://github.com/NVIDIA/DLSS.git out/ngx-sdk
cmake -S engine/dlss -B out/build/ngx -G "Visual Studio 18 2026" -A x64 "-DNGX_ROOT=$((Resolve-Path out/ngx-sdk).Path)"
cmake --build out/build/ngx --config Release
cmake --install out/build/ngx --config Release --prefix out/build/mingw-debug
```

Linux x86-64 使用相同的独立 CMake 工程，省略 Visual Studio 生成器和 `-A x64`，指定
`-DCMAKE_BUILD_TYPE=Release`。模块构建需要 Vulkan SDK。

NGX 先查询硬件支持和推荐输入尺寸。DLSS 或 DLAA 取代默认 TAA，读取线性 HDR 场景色、
深度和 RG16F 运动矢量。速度采用前一帧 UV 减当前 UV，包含投影抖动。相机切换、尺寸变化和
失败帧会重置时域历史。设备恢复后会重新获取推荐尺寸并丢弃旧帧历史。
每个渲染设备当前只支持一条标准 DLSS 视图。自定义阶段列表保留自己的顺序。
未安装模块、硬件不支持或尺寸不可用时按配置使用 TAA 或普通缩放。运行中求值失败会使该帧失败，
后续帧停用 DLSS。Windows 驱动清理超过两秒时会输出警告，由后台继续持有设备与模块，
清理完成前同一进程不再加载 NGX。驱动持续阻塞时资源可能保留到进程退出。
标准管线自动选择超分辨率或 DLAA。D3D12 的帧生成和光线重建需要可选 [NGX V2 接口](../../engine/dlss/README.md) 与显式渲染图阶段。程序需提供对应输入、历史重置和插帧呈现调度。图形配置不会自动打开这两项。DLSS 5 仅保留枚举位置。

## 验证

```powershell
cmake -S . -B out/build/mingw-debug -DSHINKOU_TEST_DLSS=ON
cmake --build out/build/mingw-debug --target shinkou_render_pipeline_execution_tests --parallel 4
ctest --test-dir out/build/mingw-debug -R "shinkou_(render_pipeline_(execution|dx12|vulkan)|dlss_.*)_tests" --output-on-failure
```

原生测试检查时域互斥、无 NGX 回退、渲染比例、纸白、高光与 100 nit 的 PQ 编码。
DLSS 硬件测试需要安装模块，设备或 NGX 不可用时返回 77，CTest 将其标记为跳过。
参考[微软高级颜色说明](https://learn.microsoft.com/en-us/windows/win32/direct3darticles/high-dynamic-range)和
[Vulkan 色彩空间规范](https://docs.vulkan.org/refpages/latest/refpages/source/VkColorSpaceKHR.html)。
