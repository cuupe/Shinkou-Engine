# 从引擎场景生成离线静帧快照

`RayLighting::snapshot_offline` 从完整的场景几何、渲染器保留的 CPU 数据和登记过的 PBR 材质得到 `RayScene` 与按三角形排列的 `OfflineSurface`。它是一次显式的同步 CPU 操作，可以在关闭实时光追时使用。生成的结果可重复传给 [离线渲染器](OfflineRender.md)，无需为每张图片重新提取或构建 BVH。

## 登记材质

使用标准管线时，若没有开启反射或 GI，在初始化前设置 `retainOfflineMaterials`，再通过该管线创建场景材质。此开关默认关闭，只影响创建材质时的登记，不会开启逐帧射线场景提取、光追着色器或 GPU 回读。已配置光追的管线会自动登记。

```cpp
using namespace shinkou::render;

StandardRenderPipelineDesc config;
config.retainOfflineMaterials = true;
StandardRenderPipeline pipeline;
if (!pipeline.initialize(renderer, config))
    throw std::runtime_error(pipeline.last_error());
const auto material = pipeline.create_material(renderer, pbr);
if (!material)
    throw std::runtime_error(pipeline.last_error());
// 将 material 用作场景中 MeshRendererComponent 的材质句柄。
```

独立使用时可创建 `RayLighting lighting;`，对每个会出现在场景里的不透明材质调用 `lighting.set_material(handle, pbr);`。下方示例中的 `pipeline.ray_lighting()` 可直接换成 `lighting`。登记以传入的 `PbrMaterialDesc` 为准，修改 GPU 常量或替换描述符不会自动更新这份记录。外部创建的材质、动态参数或定制着色器可以通过独立的 `RayLighting` 显式登记离线近似值。

## 取一次快照并渲染

包含 `shinkou/render/OfflineRender.h`、`shinkou/render/StandardRenderPipeline.h`、`<fstream>` 和 `<stdexcept>`。下面的 `world`、`renderer`、`pipeline`、`camera` 和 `pose` 来自已有应用。使用与场景和材质句柄匹配的同一渲染器。

```cpp
OfflineRenderSettings settings;
settings.width = 1280;
settings.height = 720;
settings.samplesPerPixel = 16;
const auto view = make_render_view(camera, pose, float(settings.width) / settings.height);
RenderScene scene;
scene.extract(world, renderer, float(settings.width) / settings.height, &view);

RayScene geometry;
std::vector<OfflineSurface> surfaces;
std::string error;
if (!pipeline.ray_lighting().snapshot_offline(renderer, scene, geometry, surfaces, error))
    throw std::runtime_error(error);

OfflineFrame frame;
if (!render_offline(geometry, scene.view(), surfaces, scene.lights(), settings, frame, error))
    throw std::runtime_error(error);
std::ofstream file("still.pfm", std::ios::binary);
if (!write_offline_pfm(file, frame, error))
    throw std::runtime_error(error);
```

如果应用已经在用[独立光追提取](SceneExtraction.md)，将那份 `rayScene` 直接传入 `snapshot_offline` 即可。需要同时得到光栅和射线集合时，可以用下面的代码替换上面的 `scene.extract(...)`。无需再额外执行全量提取。

```cpp
RenderScene raster;
RasterExtraction extraction;
extraction.width = settings.width;
extraction.height = settings.height;
extraction.shadows.enabled = false;
extraction.rayScene = &scene;
raster.extract_raster(world, renderer, extraction, &view);
```

`extract_raster` 的主输出可能遗漏相机或阴影视锥外的投射者。快照会拒绝此类输入。标准管线的 `world_scene()` 也可能是裁剪集合，不能默认用于离线静帧。静态页只使用已驻留几何，未载入细节时仍使用代理。坐标保持提取时的世界原点，切换原点后应重新提取。

## 几何、材质与失败行为

- 仅处理场景提取器输出的不透明网格，保留相机外几何。精灵、粒子和透明绘制不在该列表内。蒙皮模型要先准备目标姿态的 CPU 顶点流，单独调用 `extract` 不会执行动画或读取 GPU 蒙皮结果。
- 顶点必须以三个 `float` 位置分量开始，允许更大的步长。索引支持 16 位和 32 位，按 `firstIndex`、`indexCount` 和有符号 `vertexOffset` 解码。两个缓冲都要保留 CPU 副本。曾由图内 GPU 写入的几何无法确认 CPU 数据同步，需提供新的 CPU 数据缓冲。越界索引、缺失资源和非有限变换会报错。
- 退化三角形和对应表面一起丢弃。若没有剩余的有效三角形，快照失败。材质须已登记，`visibleInRays = false` 会先排除整个绘制。可见的 `alphaTest`、透射或非不透明材质无法用当前表面表示，会明确报错。不要把透明裁剪的树叶简化为实心挡板。
- 表面为线性 RGB 双面漫反射。反照率等于 `baseColorFactor.rgb * (1 - metallic)`，必须在 `[0, 1]` 内。自发光等于 `emissiveFactor * emissiveStrength`，允许非负 HDR 值。纯金属只保留自发光。此转换不采样贴图，也不模拟镜面、清漆、法线贴图、烘焙光照或自定义片元程序。
- 失败时函数返回 `false`，错误信息指出原因，已有的输出保持不变。成功后，几何和表面不再依赖原网格或管线的生命周期。要延后渲染，请一并保存相机和灯光副本。
- 同一静态几何可以直接替换视角、灯光和采样设置重复渲染。重新抓取时复用同一个 `geometry`，函数会对比实际的世界空间三角形。几何完全相同时保留原有 `RayScene::revision()` 和 BVH，仅更新表面。首次抓取也可共享同一 `RayLighting` 已建立且逐三角形相同的 CPU 参考 BVH。重新抓取仍需遍历网格，避免在实时帧循环里无条件调用。

## 回归测试

在构建目录运行 `ctest -R '^shinkou_ray_lighting_scene_tests$' --output-on-failure`。该目标覆盖混合索引宽度与正负偏移、退化面、屏外命中、材质过滤、单像素离线渲染、重复快照的 BVH 复用、原地更新、错误时保留输出和仅光栅标准管线的显式材质登记。
