# 大世界渲染接入与复测

## 选择场景表示

人物、移动物体、蒙皮和运行时修改的几何继续用普通 ECS 组件。建筑、树木和道具等空间稳定的内容适合按地块建立 `StaticMeshPage`。每页保留自己的小型包围盒层次结构（BVH），一页替换时无需重建其他页。相机每帧检查已注册页的根包围盒，只深入与相机或阴影视图相交的分支。最坏情况下所有物体都在视野内，遍历和绘制开销仍会随物体数量增长。

普通 ECS 的网格仍逐个提取。启用标准光栅管线时，它们也会提前剔除各阴影视图之外的投影物，并共享资源快照。游戏需显式将静态内容分块，避免把每个建筑同时注册成普通网格和页面实例。

```cpp
#include "shinkou/render/StaticPageStreamer.h"

using namespace shinkou;
using namespace shinkou::render;

// 在世界线程准备实体和已有资源。每个实例需要独立的有效实体作为运动历史键。
Entity add_grove(World &world, MeshRendererComponent tree,
                 const std::vector<math::Mat4> &localModels) {
    std::vector<StaticMeshInstance> trees;
    trees.reserve(localModels.size());
    for (const auto &local : localModels)
        trees.push_back({world.ecs().create(), tree, local});
    StaticMeshPageComponent cell;
    cell.origin = {12000000.0, 0.0, -30000000.0};
    cell.detail = StaticMeshPage::build(std::move(trees));
    const auto owner = world.ecs().create();
    world.ecs().emplace<StaticMeshPageComponent>(owner, std::move(cell));
    return owner;
}
```

- 建页要求实例数组非空、有效的顶点/索引/材质句柄、有限仿射矩阵和保守的本地包围球。球须覆盖所有顶点和着色器位移。无法保证时继续用普通 ECS 并将半径设为零。页数据在构建后只读，移动或删除局部实例需要替换所在页。已销毁的实例实体不会因 ID 复用而重新出现。
- `origin` 和 `RenderView::worldOrigin` 是绝对双精度坐标。相减后才转成浮点数，与页内局部平移相加。相机、灯光、动态对象、阴影焦点仍使用相对同一原点的浮点坐标。应用负责统一换原点，并在相机跳转时重置历史。物理系统和整个 ECS 的数值精度没有改变。
- `StandardRenderPipeline::build_world` 会按阶段需求提取。光追单独使用已驻留的细节页，缺页时保留代理。光栅仍按相机和阴影视图裁剪。手动构图时，可用 `RasterExtraction{shadowSettings, width, height}` 并按需设置 `rayScene`。阴影目标的短边须与 `atlasSize` 一致。需要原有完整不透明集合的工具可继续使用 `scene.extract`。光追加速结构的规模仍取决于驻留几何总量。详见[场景提取与实测](SceneExtraction.md)。
- 重复几何可在创建材质前设置 `PbrMaterialDesc::instanced = true`。内置顶点着色器从 t15 读取矩阵，按连续相同材质、缓冲、索引范围和顶点偏移批量提交。单次最多 65536 个实例。保持原有顺序，遮罩材质沿用其透明度测试。几何和材质碎片很多时应先整理资源，避免为单一实例建立大量独立缓冲。
- `MeshRenderItem` 的三个描述字段改为强类型的只读共享快照。外部代码通过 `mesh.materialDescription->bindings` 等方式读取。跨帧持有快照时会保留旧内容，顶点与索引数据仍由渲染器管理。同步重编所有消费者，Vulkan 部署增加 `PBR_INSTANCED_VERTEX.spv`、`PBR_LINEAR_FRAGMENT.spv`、`PBR_LINEAR_COVERAGE.spv` 并更新所有前向着色器。

## 代理、加载与内存预算

`StaticMeshPageComponent::proxy` 是应用提供的粗略几何，和细节页共用原点。`geometricError` 是两种表示的保守空间误差上限，单位为世界单位。相机和每张相关阴影贴图都必须满足 `maxPixelError` 才允许放弃驻留细节。透视下使用包围盒内最小的齐次 W 估算最坏投影误差，穿过眼平面时优先保留细节。无有效误差或预算时保留已有细节。只有代理可用时，误差超限的页按误差从高到低进入 `page_requests()`。

```cpp
// loader 的入参是页实体。用独立的只读索引把实体映射到已知资源与磁盘记录。
// 可以在工作线程读盘、解压和调用 StaticMeshPage::build，禁止并发访问 World/Renderer。
StaticPageBudget budget;
budget.residentBytes = 256u * 1024 * 1024;
budget.maxInFlight = 4;
budget.maxPublishes = 2;
budget.holdFrames = 60;
budget.retryFrames = 120;
StaticPageStreamer streaming(jobs, loader, budget);

// 每次成功构图后在世界线程调用一次。下一次提取才会读取刚发布的细节。
streaming.update(world, pipeline.world_scene());

// 切换世界前显式排空并卸下由该加载器发布的细节页。
streaming.clear(world);
```

加载器、任务池与句柄映射必须覆盖所有未完成任务。一个加载器跟踪一个世界和一个主视图。每次更新检查实体代际、代理身份、页原点与当前需求，拒绝过期结果，不覆盖手动替换的细节。没有视野需求的已发布页保留一段时间，达到内存上限时可提前淘汰未在本帧使用的页。失败和超大页面会延时再请求。析构等待在途任务，已发布页面仍由世界持有。

预算只统计加载器发布的细节页 CPU 数组容量。代理、调用方手动发布的页、在途任务、解压临时内存、ECS、GPU 几何、纹理和驱动分配均需额外预算。使用 `stats()` 检查驻留字节、在途项、发布、淘汰、失败与丢弃计数。资产提供方负责实际文件格式、解压、GPU 资源驻留和代理生成。

## 算法依据

- 页内使用排序后的三轴 Morton 编码，按最高差异位分裂。相同编码以索引稳定地平分，叶子最多 8 个实例。参考 [Karras 的 BVH 构建论文](https://research.nvidia.com/sites/default/files/pubs/2012-06_Maximizing-Parallelism-in/karras2012hpg_paper.pdf) 中的空间排序和公共前缀分组。这里由 CPU 在建页阶段构建，支持不同页独立加载。
- 视锥已完全分类的页按原始顺序直接输出。部分相交且不超过 4,096 个实例的页按原始索引写入掩码，再按实例顺序扫描，临时空间上限 32 KiB。更大的页仍仅收集并排序命中项。仅参与光栅阴影的画外物体按连续原型验证几何和材质，每个实例仍检查实体代次。可见物体、完整提取和光追保持各自的数据要求。
- 每个树节点向下传递仍与包围盒相交的视锥平面掩码。采用引擎的零到一深度范围，并为仿射缩放、剪切、平移消减与浮点舍入保留余量。参考 [Assarsson 和 Möller 对包围盒视锥裁剪的研究](https://cgvr.cs.uni-bremen.de/teaching/cg_literatur/vfc_bbox.pdf)。
- 近处细节和远处整页代理的选择参考 [Erikson 和 Manocha 的层次细节研究](https://gamma-web.iacs.umd.edu/papers/documents/technicalreports/tr00012.pdf)。本实现是两级选择，尚无自动代理生成、几何渐变和接缝处理。
- 内置 PBR、Anime 与体积雾使用保守的 16×9 视锥分块和按原灯号遍历的掩码，参考 [Olsson 和 Assarsson 的 Tiled Shading](https://www.cse.chalmers.se/~uffe/tiled_shading_preprint.pdf)。少于 32 盏、正交视图、不可靠的投影或平均候选达到总数的三分之二时，直接扫描原灯表。保留场景中前 256 盏可见灯的上限，未扩展到无限灯光或光追灯光分箱。

## 灯光与角色材质

前向管线在材质请求分块灯表时才构建掩码，主视图与雾共用同一组数据。通用角色材质以 `anime::LightSelection::Automatic` 为默认值。舞台和运动样例的灯光数量固定且小于 32，创建材质时显式传入 `anime::LightSelection::Linear`，使用独立编译的线性着色器。它仍访问完整灯表，不会截掉后加入的灯光。将这些模型迁移到大量动态灯光的开放场景时应恢复自动模式。

舞台固定使用 15 盏灯。普通 PBR 材质可以通过 `ForwardMaterialProgram{builtin_linear_pbr_fragment, {}, true}` 选择线性扫描，同时省去材质内雾积分的掩码查询。灯数与分布变化较大的区域可保持默认 PBR。主视图以外的独立雾积分仍按运行时负载选择。

两种模式都有普通和透明度转覆盖率的变体。使用 Vulkan 时重新生成内嵌的 Anime SPIR-V 并重编扩展。自定义前向程序默认使用原灯表，支持分块协议的程序才应设置 `ForwardMaterialProgram::tiledLights`。

## 复测

在启用测试和 `SHINKOU_BUILD_BENCHMARKS` 的 Release 目录运行。普通 ECS 和分页两组使用相同实例 ID、轨迹和材质参数。场景沿地面布置重复的三角形，用于分离 CPU 提取、提交和阴影开销。输出中的 `ecs_chunk_bytes` 与 `page_bytes` 只统计对应结构的容量。计时不包括初始化，`drained_mean_ms` 包含末尾 GPU 排空和帧间校验工作。

```powershell
$build = 'out/build/locomotion-release'
cmake --build $build --target shinkou_static_mesh_page_tests shinkou_static_world_benchmarks shinkou_forward_light_tiles_tests shinkou_pbr_render_pipeline_tests shinkou_anime_pipeline_tests
& "$build/shinkou_static_mesh_page_tests.exe"
ctest --test-dir $build -R '^shinkou_(pbr_render_pipeline_tests|anime_(dx11|dx12|vulkan))$' --output-on-failure
& "$build/shinkou_static_world_benchmarks.exe" --wide --million --instances
foreach ($api in 'dx12', 'vulkan', 'dx11') {
    & "$build/shinkou_static_world_benchmarks.exe" --gpu $api --wide --million --instances
    & "$build/shinkou_forward_light_tiles_tests.exe" "--benchmark-$api"
}
& "$build/shinkou_static_world_benchmarks.exe" --gpu dx12 --wide --million
& "$build/shinkou_forward_light_tiles_tests.exe" --benchmark
```

## 实测范围和验证方式

在 Windows、MinGW GCC 15.2 Release、RTX 4060 Laptop GPU 上比较同一版程序中的两条路径。每组先预热 3 帧，再按相同的移动相机轨迹测 60 帧。普通 ECS 组也启用了本轮的资源快照和光栅阴影裁剪优化。每组单独生成场景，计时排除场景建立、着色器预热与图像回读。表中单位为毫秒。

- 场景有 1,048,576 个静态实例，重复使用一个三角形网格和同一种材质。分页组共有 1,024 页，每页 32×32 个实例。透视相机远平面为 74，颜色目标为 640×360 RGBA16F，太阳光使用 1,024×1,024 的两级联阴影图集。所有细节常驻内存，未使用代理替换或降分辨率。
- 每帧平均可见 4,217.22 个实例，范围 3,829 至 4,250。两个阴影视图平均共需 51,304.9 个投影实例，跨级联重复计算。每帧平均跳过 955.48 个完整页面，约 30,531 个实例需要进入叶节点检查。原路径平均约 55,522 次主视图与阴影绘制，开启实例化后为 1 次主视图和 2 次阴影。不同网格、材质、索引范围或非连续排列会增加批数。
- 逐帧比对排序后的可见实体 ID 集合和各级联的投影实例数。在每个后端内再比对首尾帧的 RGBA16F 颜色和阴影深度哈希。分页独立组仅验证颜色、可见集合及每级投影数。额外的 Null 测试逐个核对 65,544 个物体的矩阵、跨 65,536 边界分批、掩码材质和普通绘制混排。
- ECS 块容量从 108.55 MiB 变为 8.125 MiB，另有 40.14 MiB 页数据，合计 48.27 MiB，减少约 55.5%。这里使用相同网格和纯平移变换，页内复用相邻的网格描述和非单位线性变换。多样化的模型需要更多存储。容量包含页对象与内部数组，不含实体索引、分配器开销、提取临时数据、纹理、GPU 或驱动资源。
- 这些数字反映静态几何提取、光栅提交和重复物体的批处理能力。完整开放世界还需单独测试地形、不同资产、磁盘加载、GPU 驻留、动画、长距离遮挡与光追。

### 百万静态物体的帧耗时

每格从普通 ECS 到对应的分页方案。提取与构图提交两列为各自的中位数，不能直接相加。总计 P50、P95 覆盖提取开始到前向和阴影提交结束。整段均值用包含逐帧校验和末尾 GPU 排空的总时间除以帧数。

| 后端与方案 | 提取 P50 | 构图提交 P50 | 总计 P50 | 总计 P95 | 整段均值 |
| --- | ---: | ---: | ---: | ---: | ---: |
| DX12 分页与实例化 | 118.34 → 3.87 | 16.31 → 3.89 | 136.58 → 7.87 | 158.55 → 12.35 | 137.40 → 8.71 |
| Vulkan 分页与实例化 | 114.31 → 3.79 | 17.13 → 4.16 | 131.47 → 8.00 | 151.98 → 13.07 | 134.03 → 8.65 |
| DX11 分页与实例化 | 112.17 → 3.34 | 16.63 → 1.92 | 129.41 → 5.30 | 170.77 → 10.63 | 134.12 → 6.16 |
| DX12 仅分页 | 117.50 → 4.06 | 16.13 → 15.16 | 133.86 → 19.77 | 154.67 → 32.49 | 136.62 → 21.16 |

每个后端的对照独立执行，设备频率和后台负载可能变化。仅分页组仍逐个提交，主要节省了场景提取时间。该离屏测试没有交换链、后处理和游戏逻辑，无法换算为实际游戏帧率。

### 256 灯分块光照

960×540 的 PBR 平面按同一灯号顺序分别走全灯表扫描与分块扫描。每组预热 4 次，交替测试 31 次，包含同步回读。所有测量帧的 RGBA8 结果逐字节相同。每块平均候选 24 盏，P95 为 27 盏。下表单位为毫秒。

| 后端 | 雾密度 | 全量 P50 → 分块 P50 | 全量 P95 → 分块 P95 |
| --- | ---: | ---: | ---: |
| DX12 | 0 | 3.39 → 2.13 | 6.28 → 2.83 |
| DX12 | 0.08 | 5.35 → 2.74 | 5.74 → 2.94 |
| Vulkan | 0 | 9.22 → 8.05 | 10.85 → 8.58 |
| Vulkan | 0.08 | 11.19 → 8.88 | 12.78 → 14.29 |
| DX11 | 0 | 3.26 → 1.78 | 3.44 → 2.02 |
| DX11 | 0.08 | 4.99 → 2.58 | 5.68 → 3.15 |

这轮三后端的中位耗时均下降。Vulkan 有雾时的 P95 从 12.78 增至 14.29 毫秒，另一次无雾测试也出现尾部波动。回读会等待设备完成，单次 31 帧样本不足以确定长尾原因。

### 既有场景检查

本机 Release 选取 50 项回归，覆盖渲染管线、着色器、光照、任务调度、数学、蒙皮、动画、布料和编辑器预览。50 项全部通过。Debug 编辑器及 Release 样例均重新链接。

同一三角色样例使用 2560×1440、4×MSAA、宽镜头，从 64.4 秒开始，固定 1/60 秒推进。三后端均启用 2 spp 光追，DX11 经共享资源调用 DXR。开启物理和布料，与第三轮结束时的可执行文件比对，最终程序的 180 帧末图像平均 RGB 绝对差为 0.1003 至 0.1005（0 至 255 标度），约 0.47% 像素至少一个通道相差超过 8。该对照还包含同期物理模块改动，两版 Vulkan 运行时依赖同一部署目录，因此仅作为集成检查。单独比较本轮加入固定少灯版本前后的结果，开启物理和布料时，三后端同一后端内的末帧 PNG 均逐字节一致。

关闭物理与布料，保持相同的 180 帧轨迹。仅角色改用固定少灯版本的中间构建曾在 DX12 上出现一次末帧差异，5,601 个像素不同，其中 537 个像素至少一个通道相差超过 8，平均 RGB 绝对差 0.00348。第二次运行时差异消失。最终构建将固定少灯版本扩展至舞台 PBR 材质及其内联雾积分，DX11、Vulkan 各一轮，DX12 两轮，末帧 PNG 均与相同后端的第三轮基线逐字节一致。只比较末帧，无法证明动画全程一致。

DX12 按旧、新、新、旧交替运行时，两组主材质绘制的 GPU 时间分别为 2.285 → 2.234 毫秒和 2.249 → 1.914 毫秒。期间有其他编译任务，结果用于排查少灯路径的额外开销。未将这两轮的帧率变化作为性能结论。单独重新链接所有关联库后，样例在三后端开启及关闭物理时都正常退出。

少灯与自动分块版本还在同一程序中做了独立对照，采用 3 盏和 48 盏局部灯照射测试表面，分别测试单采样和 4×MSAA，后者把透明度设在裁切阈值上。三后端对照区的像素均相同。300 帧普通前向测试使用 256 个网格、16 个材质，三个后端的末帧 RGBA16F 校验值均为 `34a1cb5237f43ade`。
