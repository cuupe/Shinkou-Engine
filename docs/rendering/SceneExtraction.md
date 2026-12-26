# 分开提取光栅视图和光追几何

`StandardRenderPipeline::build_world` 默认按相机和实际启用的阴影视图提取光栅数据。打开标准管线的反射或间接光时，另行维护供光追使用的全景几何。光栅列表中的不可见物体不会因此进入前向、深度或速度绘制。镜头背后、被遮挡和超出相机远面的物体仍能参与光追。

## 使用方式

正常使用标准管线只需沿用 `build_world` 和 `complete_frame`。光追关闭时停止更新独立几何，重新打开时按当前世界、页、资源和实体重新核对。外部构建的 `RenderScene` 传入 `StandardRenderPipeline::build` 时仍由调用方决定提取范围。

自行组织渲染图时，可以同时取出两份数据。两份场景在帧间保留，指针仅在本次提取时使用。

```cpp
#include "shinkou/render/RenderScene.h"

using namespace shinkou::render;

struct SceneViews {
    RenderScene raster;
    RenderScene rays;

    void extract(const shinkou::World &world, const Renderer &renderer,
                 const RenderView &view, const ShadowSettings &shadows,
                 unsigned width, unsigned height, bool trace) {
        RasterExtraction inputs{shadows, width, height};
        if (trace) inputs.rayScene = &rays;
        raster.extract_raster(world, renderer, inputs, &view);
    }
};
```

| 数据 | 读取方式和用途 |
| --- | --- |
| 相机可见物体 | `raster.meshes()` 保留相机可见集合及渲染资源快照。透明物体不写入物体速度历史 |
| 光栅阴影 | `raster.shadow_meshes()` 和 `shadow_masks(...)` 覆盖本次阴影图集的投射体。没有活跃阴影阶段时，标准管线跳过对应的光栅阴影提取 |
| 光追 | 提取时传入 `rayScene`，将 `rays` 传给 `RayLighting::render`。为兼容现有 CPU 和硬件接口，独立结果在 `rays.shadow_meshes()`、`rays.shadow_materials()` 提供有序几何和材质，另含视图和灯光。该场景没有相机绘制快照和阴影视图掩码 |
| 旧接口 | `RenderScene::extract` 继续提供相机集合和完整的不透明物体列表，适用于依赖旧行为的扩展。对已裁剪的 `extract_raster` 结果调用外部 `build` 不会自动补齐屏外内容 |

只要光追需要场景，静态页就选取当下已驻留的细节。细节未加载时使用代理。相机和阴影视图仍按各自可见范围、Hi-Z、屏幕误差选择光栅 LOD。流式请求和驻留优先级由相机与投影视图决定，屏外光追不会把全世界的高精度页全部锁进内存。要让远处镜像里的某个物体始终保持精细，请由应用保证该页细节驻留。

普通动态 ECS 物体在一次遍历中分流。光追和光栅可以共享同一份蒙皮输出。标准管线在配置光追后使用可保留顶点数据的 CPU 蒙皮，保证光追建场时读取本帧姿态。自行使用 `SkinningRenderer` 时也要选择可读取的顶点路径，例如 `SkinningMode::Cpu`，并将 `RasterExtraction` 传给 `extract`。指定光追输出时，即使 `includeOffscreen` 为 false，仍会更新屏外光追所需的蒙皮。光栅阴影根据当前姿态的保守包围球检查各投影视图，缺少可靠包围时保留投射体。

## 自定义阶段声明

`RenderPipelineStage::sceneRequirement` 和 `RenderFeatureGraphExecutor::sceneRequirement` 都可指定最低需求，执行器按阶段类型和名称精确匹配，找不到时才使用同类型的无名执行器。任一已选阶段或执行器显式声明 `Full` 都会保留完整提取。未选中的执行器和禁用节点不会扩大提取范围。`StandardRenderPipelineDesc::requires_full_scene()` 预览请求的配置。`build_world` 按设备实际启用的抗锯齿、超分辨率和光追开关选取构图所用的同一批阶段。例如光追反射取代 SSR 期间，SSR 执行器的 `Full` 声明不生效。

```cpp
RenderPipelineStage grade{"grade", RenderFeatureGraphStage::Custom};
grade.sceneRequirement = SceneRequirement::Images;
grade.inputs = {{"z", "depth"}, {"velocity", "motion_vectors"}};

RenderPipelineStage capture{"capture", RenderFeatureGraphStage::Custom};
capture.sceneRequirement = SceneRequirement::Full;
```

- `Images` 表示只读取图像与相关参数。图像资源依赖仍需用 `source` 和 `inputs` 声明，速度等输入要有对应的上游生产阶段。
- `Raster` 表示只需相机及当前启用的光栅阴影集合，可用于自定义几何绘制。
- `Full` 用于从 `world_scene()` 读取完整不透明几何的扩展，例如从镜头之外发起探针查询。它优先于旧开关 `rasterOnlyCustomStages`。
- `Automatic` 是默认值。显式排列的内建阶段可以直接使用裁剪。只实现 `record` 的颜色后处理默认走裁剪，允许普通常量缓冲、纹理、深度和采样器。使用 `prepare` 时，显式图像输入、指定上游图像或声明输出纹理和图像域可以识别为图像处理。额外的几何访问、只产生副作用的阶段、无法判断输入的旧 `prepare` 和自定义阶段列表中替换内建实现的执行器保守使用完整提取。沿用默认阶段列表时只有选中且明示 `Full` 的执行器会扩大原有提取范围。

实际捕获场景的回调应显式设置需求。引擎无法通过着色器资源描述推断 C++ 闭包中的所有访问。标准管线自动光追与显式阶段列表仍沿用原有的配置限制，自定义图需要自行接入 `RayLighting::render`。

## 静态页怎样跨帧复用

动态绘制构成前缀，随后按原始页和实例顺序存放光追绘制。页原点和渲染原点先在双精度下做差，再与页内平移、非均匀缩放、镜像和剪切组合。冷启动时为独立集合生成绘制矩阵。稳定帧只检查不可变页身份、相对偏移、输出区间和压缩后的原型是否仍可用，无需重写该页每个实例的矩阵。

- 页缓存通过弱引用识别已替换的页，不阻止流式卸载。原型中的顶点缓冲、索引范围和不透明材质每帧检查。大量互不相同的原型仍会带来逐原型开销。
- ECS 实体创建、销毁或清空后再次校验实体代际。无关实体变动可能引起一次存活扫描。动态物体数量、页顺序或有效实例数量变化可能使后续区间移动，这些页按需重建。
- `raster.stats().rayMeshes` 是独立集合实际保留的绘制数。`rayPagesReused` 和 `rayPagesRebuilt` 分别统计本帧复用和重新生成的页数。两者反映 CPU 场景提取，不能据此推断 GPU 加速结构是否重建。
- `rays.geometry_revision()` 标识有序绘制的矩阵、材质和几何句柄、索引范围与顶点偏移。独立集合提供非零版本，普通提取返回 0。版本不涵盖缓冲区内容和贴图数据，同一缓冲区的原地更新需要下游另行校验。光照或相机变化本身不会使静态几何失效。

## 回归测试

- `shinkou_static_mesh_page_tests` 覆盖阶段匹配、完整几何逐项对照、原点切换、Hi-Z、代理、生成和销毁实体、已释放资源与动态前缀长度变化。
- `shinkou_pbr_render_pipeline_tests` 校验屏外蒙皮顶点、提交失败重试和阴影焦点移动。
- `shinkou_gpu_features_tests` 的镜面场景对照完整提取与独立集合。参考积分器检查整张图像字节，支持硬件光追的 DX12 和 Vulkan 还会检查连续三帧的屏后发光物体反射。
- `shinkou_ray_lighting_scene_tests` 对照新建场景和缓存结果，覆盖相机变化、同句柄更新、索引失效后修复、材质和图集更新。
- `shinkou_render_pipeline_execution_tests` 在运行中将图像效果从自动判断切换到完整提取，再切回仅需图像，校验实际裁剪和回调执行结果。

## 光追后端何时重用几何

独立几何版本相同后，参考积分器和硬件光追打包器还会检查渲染器、设备代次、每种顶点和索引缓冲区的保留数据版本，以及用到的材质参数和基础色纹理版本。检查通过时，`RayLightingStats::reusedGeometry` 为真。参考积分器跳过三角形展开，DXR 和 Vulkan 跳过几何收集与打包。每个在途帧槽首次使用新版表面数据时上传一次，视图和灯光参数每帧更新。

`Renderer::retained_data_revision` 针对 CPU 端保留的数据。通过渲染器成功更新、交换缓冲区或替换纹理内容会改变版本。只在 GPU 上写入的结果不会自动复制回 CPU。没有独立几何版本的普通场景继续进行逐次收集。几何、姿态或资源变化仍可能导致整个后端重新收集，之后根据顶点和拓扑变化决定是否更新或重建加速结构。当前没有按静态页拆分 BLAS。

## Release 提取基准

在启用测试和 `SHINKOU_BUILD_BENCHMARKS=ON` 的 Release 构建目录运行以下命令。

```powershell
.\shinkou_scene_extraction_benchmarks.exe
.\shinkou_scene_extraction_benchmarks.exe --million
.\shinkou_ray_lighting_scene_tests.exe --benchmark
```

Windows、MinGW、Null 后端。以 1280×720 正交相机沿固定轨迹移动，关闭阴影，每页 32×32 个重复实例。每组 1 帧冷启动、31 帧热缓存，轮换三条路径的执行顺序。每帧在计时之外对照相机可见实体、变换及光追绘制的几何句柄、材质、索引范围和变换。下表单位为毫秒，仅统计 CPU 场景提取。

| 静态实例 | 移动物体 | 提取方式 | 首帧 | 热缓存 P50 | 热缓存 P95 |
| ---: | ---: | --- | ---: | ---: | ---: |
| 65,536 | 0 | 原完整提取 | 7.5684 | 4.1389 | 5.1293 |
| 65,536 | 0 | 光栅与光追分离 | 4.8246 | 0.0401 | 0.0658 |
| 1,048,576 | 0 | 原完整提取 | 114.6991 | 67.7497 | 90.4436 |
| 1,048,576 | 0 | 仅光栅 | 0.1538 | 0.1367 | 0.2039 |
| 1,048,576 | 0 | 光栅与光追分离 | 78.0259 | 0.1047 | 0.2091 |
| 1,048,576 | 256 | 原完整提取 | 314.9361 | 131.3280 | 165.6548 |
| 1,048,576 | 256 | 仅光栅 | 0.3974 | 0.3450 | 0.4843 |
| 1,048,576 | 256 | 光栅与光追分离 | 204.2737 | 0.3243 | 0.5588 |

两组百万实例测试的光栅静态候选均从每帧 1,048,576 个降到平均 221 个。热缓存每帧复用全部 1,024 页。独立光追集合分别保留 1,048,576 和 1,048,832 条绘制。首次提取和存储开销仍随驻留集合增长。微小的计时差异受后台编译和缓存状态影响，不能据此判断增加光追比仅光栅更快。

另测 3 个角色、每个 20 个分段、共 180,000 个三角形的硬件光追 CPU 准备和提交逻辑。预热 8 次，采样 101 次。静止时，普通场景 P50 为 287.7 微秒，独立集合命中缓存后为 0.2 微秒。该测试使用模拟提交，未计入蒙皮计算、实际 GPU 上传、加速结构构建和光线追踪。上述数字不能换算成游戏帧率。
