# 实时渲染增强与离线输出

使用标准管线时，下列配置可通过 `parse_graphics_settings` 读取。Ultra 预设开启增强路径的选择开关。景深还需要设置模糊半径，运动模糊还需要打开 `motionBlur`。Low、Medium 和 High 沿用原有的镜头与 SSR 路径。显示变换由项目单独选择。

```json
{
  "quality": "high",
  "ssao": true,
  "ssr": true,
  "hierarchicalReflections": true,
  "motionBlur": true,
  "tileMotionBlur": true,
  "layeredDof": true,
  "dofFocusDistance": 5,
  "dofHalfRange": 0.25,
  "dofRadius": 8,
  "dofAperture": 2,
  "dofSamples": 16,
  "toneMapper": "pbrNeutral",
  "reuseStaticAtlas": true,
  "retainOfflineMaterials": true
}
```

C++ 使用 `StandardRenderPipelineDesc::hierarchicalReflections`、`tileMotionBlur`、`film.layeredDof`、`display.toneMapper = ToneMapper::PbrNeutral`。禁用各效果时不分配对应的中间图像。额外的前向着色器变体在启用分层反射与 SSR 后按材质类型准备，常量和网格布局保持兼容。

## 深度分层反射

当单采样标准管线使用 SSR 且可见不透明材质全部有内置 PBR 变体时，前向着色额外输出线性 RGBA8。RG 编码法线贴图生效后的八面体世界法线，B 是最终粗糙度，A 是金属度。它和主颜色共享一次绘制、同一份裁切与深度。分层和实例化材质均支持。透明绘制不写这个附件。

- 对含精灵、外部不透明材质、MSAA、显式自定义阶段列表或覆盖默认不透明与反射执行器的场景保留原 SSR。启用光追反射会停用 SSR。没有消费者时渲染图不产生 `surface_data` 和 `ssr/hiz_*`。
- 从场景深度开始生成四级 R32F 最小深度。每级宽高分别向上取半，末行和末列用边缘值扩展。当前约定深度由近到远从 0 增至 1，1 代表背景。归约、法线与深度查询使用整数像素。
- 在投影空间按射线和格子的交点前进。仅当射线段的两个端点都比格内最近深度更靠近相机时越过整格。遇到可能命中时逐级细分，在全分辨率格内求交，用视深厚度和朝向拒绝错误交点。透视相机和正交相机分别构造入射方向。粗糙度达到 0.8 的表面提前退出。
- `SsrStageParameters` 的 `maxDistance` 为世界距离上限，`maxSteps` 限制单像素总迭代，最多 256。增强路径的 `stride` 调节开始查询的层级，`thickness` 以视空间距离计。未命中或接近边缘时回到已有前向着色，包含材质原有的环境和探针项。当前为屏幕颜色近似混合，没有独立镜面分量或离屏硬件补查。

## 镜头与颜色

运动模糊先在 16×16 块中找最长有效像素速度，再按快门半径扩张相邻块。静止背景可从前方经过的物体取得样本。深度和速度线段覆盖共同决定权重，防止后方运动拖过前景。切镜或传送后调用 `invalidate_history()`。运动模糊基于不透明物体与相机速度。

分层景深以对焦距离和清晰区间计算带符号的弥散圆。线性 HDR 先分出半分辨率前后景，再分别采样、按覆盖率合成并送往后续后处理。焦内且附近没有前景覆盖的区域跳过圆盘采样。它是光栅近似，单层深度无法恢复被遮挡的全部背景。静态摄影可使用[离线薄透镜相机](OfflineRender.md)。

`pbrNeutral` 对线性 Rec.709 场景色执行 PBR Neutral 曲线，再进入共用 sRGB 编码。用双精度计算同一公式并对比本机 Blender 的 `release/datafiles/colormanagement/luts/pbrNeutral.cube`。按配置中的 log2 范围 −9 到 10 在 57³ 个格点取值，最大绝对通道误差小于 5×10⁻⁸。此项校验仅针对公式与参考格点。运行时没有依赖 Blender 文件或 OCIO，HDR10 与 scRGB 保持原映射。

## 开销与复现

以 2560×1440 为例，表面附件约 14.06 MiB，四级最小深度约 4.67 MiB，两张 RG16F 速度块合计约 0.11 MiB，景深的四张半分辨率 RGBA16F 约 28.13 MiB。上述是按尺寸计算的载荷，未计图资源复用、全分辨率颜色、驱动对齐或在途帧数。

在启用测试的 Release 目录执行以下命令。去掉 `--benchmark` 可只跑正确性测试。用 `--production` 替换它可关闭验证层，按 1920×1080 连续测 180 帧。两种模式使用相同的三帧在途配置。基础景深每组处理四个采样点，最后单独处理余数。分层景深按近景、远景各自的弥散半径跳过空层。速度归约每组读取四个像素，速度相同时仍选取逐行扫描遇到的第一个有效像素。参见[后端实测](NativeBackendPerformance.md)。

```powershell
.\shinkou_screen_effects_tests.exe dx11 --benchmark
.\shinkou_screen_effects_tests.exe dx12 --benchmark
.\shinkou_screen_effects_tests.exe vulkan --benchmark
```

像素测试使用 97×65 的正交相机、倾斜法线的实例化镜面和分层自发光面，校验奇数边界、粗糙度、镜面反射、焦内与焦外边缘、运动轮廓和切镜。计时使用 1280×720 的相同场景，启用 SSAO、SSR、运动模糊和 32 样本景深。预热 6 帧后测 60 帧。场景只有两个静态四边形，背景占比高，速度块主要走早退路径。实际运动和高覆盖镜面场景需另外测量。

| 后端 | 原效果 GPU P50 | 增强效果 GPU P50 | 原效果整段均值 | 增强效果整段均值 |
| --- | ---: | ---: | ---: | ---: |
| DX11 | 无计时样本 | 无计时样本 | 0.635 ms | 0.664 ms |
| DX12 | 0.562 ms | 0.536 ms | 0.750 ms | 0.616 ms |
| Vulkan | 0.546 ms | 0.515 ms | 0.837 ms | 1.031 ms |

本机 RTX 4060 Laptop GPU、MinGW Release。整段时间包含提取、构图、提交与末尾 GPU 排空。多道全屏处理会增加 CPU 和驱动开销，尤其在 Vulkan 上。基础与增强路径画面不同，不宜用此表预测完整游戏帧率。

## 相关实现

- [多光源分层和实测](LightDepthBins.md)、[静态阴影图集有效性](ShadowReuse.md)、[清漆、织物和玻璃](LayeredSurfaces.md)
- [从引擎提取静帧快照](OfflineSnapshot.md)、[CPU 静帧渲染和 HDR 导出](OfflineRender.md)、[静态光照与 AO 烘焙](LightmapBake.md)
