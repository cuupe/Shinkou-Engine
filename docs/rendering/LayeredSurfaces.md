# 前向分层材质

通过 `PbrMaterialDesc` 启用织物表层、清漆或薄片透射。普通 PBR、卡通和原有自定义片元程序继续使用原来的常量前缀。自定义程序不能与内建分层选项混用。下面两种材质均可交给 `StandardRenderPipeline::create_material`。

```cpp
PbrMaterialDesc velvet;
velvet.baseColorFactor = {.22f, .025f, .015f, 1};
velvet.sheen = .75f;
velvet.sheenColor = {1.f, .32f, .15f};
velvet.sheenRoughness = .4f;
velvet.clearCoat = .1f;
velvet.clearCoatRoughness = .28f;

PbrMaterialDesc glass;
glass.blend = SurfaceBlend::Alpha;
glass.transmission = 1.f;
glass.indexOfRefraction = 1.52f;
glass.thickness = .06f;
glass.absorption = {9.f, 1.8f, .5f};
```

## 织物与清漆

颜色为线性 RGB。织物权重、染色各通道、粗糙度和清漆权重均取 [0, 1]。默认织物权重为零。启用后先分配织物反射，再分配清漆，剩余权重留给基底、透射与自发光。这个顺序参考 Blender 的 Principled 分层思想，具体着色使用引擎内的低成本近似。

织物在掠射角更亮。令 a = 0.02 + 0.23 × sheenRoughness，余弦方向响应 A(x) = a + (1-a)(1-x)²。视向反射率为 sheen × sheenColor × A(N·V)。直接光还乘 A(N·L) / (a + (1-a)/6)，归一化后在均匀白环境下与复用漫反射辐照度的 IBL 近似相符。提高粗糙度会拓宽光泽。模型不模拟真实纱线的方位分布。

下层预算扣除织物 RGB 的最大分量，清漆用粗糙度修正的 Schlick 近似在剩余预算中取值。直接光用 GGX 分布，IBL 按清漆粗糙度采样预过滤反射，两者共用同一份视向权重。关掉清漆可跳过独立的环境反射采样。层权重限制的是能量分配，无法修复输入环境、光照贴图或 BRDF LUT 的错误标定。

## 玻璃

- `thickness` 为沿法线量取的厚度，沿用 [0, 1] 限制，单位与世界坐标一致。透射光程为厚度除以折射方向与法线夹角余弦的绝对值，分母至少为 0.0001。零厚度没有位移和体吸收。非透射材质上该值仍用于原来的散射模型。
- 折射率范围为 [1, 3]。吸收系数 `absorption` 各通道有限且非负，默认均为零。每通道透过率为 exp(−吸收系数 × 光程)。基色继续给透射染色。金属部分不透射。Alpha 控制覆盖率，建议连续玻璃表面从 Alpha = 1 开始调透射。
- 屏幕内双线性读取已有不透明 HDR 快照。投影落到相机后方或屏幕以外时，使用沿折射方向采样的环境或盒投影探针。没有 IBL 时读取未偏移的背景像素。屏幕边界内两像素平滑过渡。屏幕采样看不到其他透明层、真正的背面厚度和被遮挡的背景。
- 透射沿用 Alpha 或 WeightedOIT 队列，不能与裁切、加法、实例化或光照贴图同时使用。按物体排序仍可能遇到交叉面，WeightedOIT 也是近似。仅有透明度且 transmission 为零的薄片不会引入折射快照。

## 成本与验证

默认材质常量仍为 80 B，分层仍为 272 B。四个探针半径向量的 w 分量保存织物参数，玻璃与光照贴图互斥并复用同一布局。织物不增加纹理、采样器和渲染通道。玻璃只在边缘混合或离屏时需要备用背景读取。C++ 描述符末尾增加字段后，依赖该头的二进制需要重新编译。

运行 `shinkou_pbr_render_pipeline_tests` 验证参数约束、常量长度、四个探针与贴图的共存。分别以 `dx11`、`dx12`、`vulkan` 为参数运行 `shinkou_vfx_pipeline_tests`，检查白环境下的层权重、点光源下的织物染色、厚度与通道吸收、斜放玻璃的离屏回退。原生测试要求相应设备可用。
