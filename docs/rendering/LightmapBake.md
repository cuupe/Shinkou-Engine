# CPU 静态光照贴图

`shinkou/render/LightmapBake.h` 提供同步的 `render::bake_lightmap`。在资源导入阶段或离线工具中调用一次。结果是单层、单级、线性空间的 RGBA16F 纹理。RGB 保存辐照度除以 π，尚未乘表面颜色。A 为 1 表示该像素已被覆盖或补色，空白区域为 0。

## 从静态几何生成纹理

```cpp
#include "shinkou/render/LightmapBake.h"
#include "shinkou/render/Renderer.h"

using namespace shinkou::render;

bool bake_floor(Renderer &renderer, const std::vector<LightmapTriangle> &geometry,
                const std::vector<LightRenderItem> &staticLights, PbrMaterialDesc &floor,
                std::string &error) {
    LightmapBakeSettings config;
    config.width = config.height = 512;
    config.padding = 3;
    TextureDesc pixels;
    LightmapBakeStats stats;
    if (!bake_lightmap(geometry, staticLights, config, pixels, error, &stats))
        return false;
    const auto handle = renderer.create_texture(pixels);
    if (!handle) {
        error = renderer.last_error();
        return false;
    }
    floor.lightmap = handle;
    floor.lightmapScaleOffset = {1, 1, 0, 0};
    return true;
}
```

将描述传给 PBR 材质库创建材质，并由调用方管理纹理句柄的释放。只烘焙选定的固定灯光，避免在实时直接光中再次累加同一份漫反射。

- `LightmapTriangle` 接收三个 `PbrMeshVertex`，位置和法线都用世界坐标。网格含非均匀缩放时先用逆转置变换法线。插值法线为零时采用面的绕序法线。
- 接收光照的 UV0 必须在 [0, 1] 内预先展开，三角形可共享顶点和边，内部不能相交。若运行时对 UV0 使用 `lightmapScaleOffset`，烘焙时将每个接收顶点的 UV 预先变换为 `uv * xy + zw`。纯遮挡物设 `receivesLight = false`，无需 UV。设 `castsShadow = false` 可从遮挡物中排除指定面。
- 输入使用与场景一致的 `LightRenderItem`。支持方向光、点光和聚光，光轴取变换后的局部 +Z，半锥角按引擎的归一化角度换算。点光与聚光应用 PBR 距离衰减。只有灯的 `castsShadow` 为真才查询遮挡。环境项 `ambientIrradiance` 是均匀的附加辐照度。
- 遮挡查询复用 `RayScene` 的 CPU BVH，双面不透明，局部光只检测到光源的线段。正数 `shadowBias` 是射线起点附近跳过的世界距离，默认 0.001。过大会漏掉靠近表面的遮挡，过小可能产生自阴影。
- 每个维度为 1 至 4096。默认每个像素只在中心采样一次，V 增大对应纹理行号增大。`unsampledTriangles` 报告没有覆盖任何采样点的接收面。图集全部未命中、UV 重叠、几何退化或非法参数会返回 false 并设置 `error`，原纹理和统计保持不变。
- `padding` 每轮向八邻域复制一个像素，保留已有的黑色阴影。为隔离线性采样，岛之间至少预留两侧补色所需的总宽度，并在纹理边缘预留空白。单级图集不自动生成 mip。

## 烘焙环境遮蔽

`aoSamples` 默认为 0，不增加射线。启用后，每个已覆盖采样点在插值法线的半球上发出 1 至 1024 条余弦加权射线。Hammersley 序列在每次烘焙开始时生成一次，按纹素和子样本编号旋转切线基，结果与输入三角形的遍历顺序无关。`aoDistance` 使用世界单位，必须有限且大于 `shadowBias`。查询沿用双面不透明的 `castsShadow` 三角形和 CPU BVH。

两种输出可按材质需求选择。

1. **独立 AO。** `bake_occlusion_map` 生成线性 RGBA8，RGB 保存未被遮挡的比例，白色表示无遮挡。A 标记覆盖和补色区。PBR 从槽位 8 以原始 UV0 读取 R 通道。在该路径下请直接使用 UV0 的图集坐标，`lightmapScaleOffset` 只适用于光照贴图。

```cpp
bool bake_ao(Renderer &renderer, const std::vector<LightmapTriangle> &geometry,
             PbrMaterialDesc &surface, std::string &error) {
    LightmapBakeSettings config;
    config.aoSamples = 32;
    config.aoDistance = 1.5f;
    config.coverageSamples = 4;
    TextureDesc ao;
    if (!bake_occlusion_map(geometry, config, ao, error))
        return false;
    const auto handle = renderer.create_texture(ao);
    if (!handle) {
        error = renderer.last_error();
        return false;
    }
    surface.occlusionTexture = handle;
    surface.occlusionStrength = 1.f;
    return true;
}
```

2. **烘入均匀天光。** 给 `bake_lightmap` 设置正的 `aoSamples` 和非零 `ambientIrradiance`，天光项先乘可见度，再与直接照明相加。静态直接光及其阴影保持原值。环境辐照度为零时跳过 AO 查询。PBR 的 `occlusionTexture` 也会衰减光照贴图，因此同一份遮蔽只应用一次。

## 覆盖和成本

将 `coverageSamples` 设为 4 可在每个纹素内用 2×2 网格采样，改善细小 UV 岛和硬阴影边缘。只对覆盖范围内的样本求平均。多采样路径复用 UV 验证阶段的 BVH，逐个 32×32 块处理，子样本临时缓冲约 52 KiB。中心采样路径直接写入结果。补色只保留相邻的两圈边界。图集仍需保留足够间距，避免不同 UV 岛落入同一纹素。

`coveredTexels` 统计原始覆盖的纹素，`coveredSamples` 统计实际着色的样本。`aoRays` 和 `occludedAoRays` 分别记录环境射线及命中数，与直接光的 `shadowRays` 和 `occludedRays` 分开。每次离线烘焙的射线成本随覆盖样本数和 `aoSamples` 增长。建议先用小图、单点覆盖和 16 条射线预览，再根据误差调整。没有投射面的场景直接返回无遮挡。

自动 UV 展开、透明遮挡、间接反弹、软阴影、纹理压缩和磁盘缓存由上层资源流程处理。

## 验证

构建并运行 `shinkou_lightmap_bake_tests`。测试包括共享边、混合绕序、方向光和局部光的解析值、子像素阴影、跨块覆盖、解析天光可见度、距离截断、补色范围、UV 重叠、非法输入回滚及 Null 渲染器 PBR 材质绑定。追加 `--benchmark` 对 128×96、每采样点 16 条 AO 射线的场景计时，报告 5 次烘焙的中位数并检查输出可重复性。

同一台机器上，MinGW Release 的四三角形测试，单点覆盖发射 196,608 条 AO 射线，中位耗时 7.55 ms。四点覆盖发射 786,432 条，耗时 30.98 ms。计时仅覆盖 CPU 烘焙。
