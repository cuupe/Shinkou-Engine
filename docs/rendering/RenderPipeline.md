# 渲染管线与资源生命周期

## 使用与生命周期

独立样例使用 `StandardRenderPipeline`。运行：

```powershell
$env:PATH = 'D:\paths\GNU\mingw64\bin;' + $env:PATH
out/build/mingw-debug/shinkou_engine_sample.exe --sample dx11 --frames 120
```

后端参数可替换为 `dx12` 或 `vulkan`。初始化后用 `create_material()` 创建
`PbrMeshVertex` 布局的材质。每帧顺序为 `Renderer::begin_graph()`、提取场景、
`pipeline.build(renderer, scene, target, deltaSeconds)`、提交、`pipeline.complete_frame(success)`。
`target` 可为空以呈现到窗口；曝光适应使用实际秒数。
相机切换调用 `invalidate_history()`。有 pending 帧时禁止再次构建和缩放。
`build()` 可传离屏显示目标，尺寸与格式必须匹配配置；退出前调用 `release(renderer)`。

完全定制时组合底层材质库、ForwardRenderer、图像库和功能图构建器。工作线程
只能向 `RenderCommandList` 追加命令，原生设备操作仍在提交线程执行。
编辑器保持原有 viewport 与 UI overlay 边界，预览共享 BRDF。

Vulkan 内置 HLSL 在构建时通过 `glslc` 编译，顶点输出翻转 Y；缺少产物会明确
初始化失败。DX11/DX12 内置源路径目前使用 Shader Model 5。

## 渲染顺序和阶段扩展

`StandardRenderPipelineDesc::stages` 是实际执行的命名序列，空列表使用默认顺序。
可在初始化时设置，也可在没有 pending 帧时通过 `set_stages(stages, executors)` 替换。
后者会重置运动/TAA/曝光历史。每个名字唯一，原有 SSAO/SSR/TAA/Bloom/曝光/阴影开关
仍然过滤对应阶段；motionVectors、motionBlur 决定默认序列的插入，显式序列则使用节点的 enabled。
天空由 `settings.sky.enabled` 控制。以下序列需开启天空，例如先做阴影，再做深度，或将 SSR 放在 TAA 前后：

```cpp
using Stage = shinkou::render::RenderFeatureGraphStage;
settings.stages = {
    {"sun", Stage::ShadowCascades}, {"depth_pass", Stage::DepthPrepass},
    {"scene", Stage::Opaque}, {"background", Stage::Sky},
    {"velocity", Stage::MotionVectors},
    {"reflections", Stage::SSR}, {"resolve", Stage::TAA},
    {"blur", Stage::MotionBlur}, {"glow", Stage::Bloom},
    {"adapt", Stage::Exposure}, {"display", Stage::ToneMap},
    {"screen", Stage::Present}
};
```

`$color` 跟随前一个替换颜色流的阶段；`source` 也可显式引用前面阶段的名字。
Bloom、曝光和 SSAO 默认输出辅助纹理，不替换颜色流，由 ToneMap 组合。
`inputs` 绑定额外命名资源，`dependsOn` 表达无共享纹理时也必须遵守的前置依赖。
顺序约束同时进入图编译、工作线程录制依赖和跨队列等待，不依赖插入顺序的偶然性。
Present 必须最后；HDR 效果不能读取已转为显示颜色的输出；读取未来/缺失资源会失败。
构建在候选图中完成，准备失败或依赖无效不会破坏调用方原来的图。

自定义节点使用 `Stage::Custom`，通过 `RenderFeatureGraphExecutor::name` 精确匹配实例；
空执行器名字是该类型的默认实现。可自定义输出尺寸、格式、颜色域、队列，以及
`replacesColor`、`producesImage`；仅有副作用的阶段可令 `source` 为空并关闭图像输出。
额外外部输入通过 `RenderFeatureGraphDesc::resources` 注册。图像 HDR 当前采用 RGBA16F。
`prepare()` 可以注册完整子图，或注册中间 pass 后返回最终录制函数；返回计划中的
`passIndices` 暴露该阶段实际包含的全部 pass。内置 Bloom 即使用这一机制。
缺少执行器不会生成占位效果，`plan()` 与可执行的 `build()` 仍然明确区分。

## 时域画质实现

- 刚体运动矢量：RGBA16F 存储前帧 UV 减当前 UV、前帧 NDC 深度和有效位。
  相机、对象模型矩阵和八样本 Halton 投影抖动使用一致的前后帧变换。
  新对象、重新出现的对象和历史失效帧不接受旧历史。当前仅支持标准 PBR 顶点布局。
- TAA：运动矢量重投影、历史 alpha 深度检查、屏外/无效速度剔除、邻域颜色限制，
  可调反馈和锐化。没有运动输入时支持相机矩阵重投影。
- Bloom：半分辨率预过滤、逐级降采样、逐级上采样重建和全分辨率输出。
  层级、软阈值、强度、scatter 可配置；降至 1×1 后停止分配。
- 曝光：16×16 采样的几何平均亮度、middle gray、EV 补偿、曝光上下限，以及
  `1-exp(-rate*deltaSeconds)` 时间适应。可独立设置场景变暗时的速率；1×1 历史双缓冲。
  `adaptationRate=0` 为即时曝光；标准管线默认启用时间适应。
- 运动模糊：按 UV 速度、快门比例和像素半径采样，使用深度限制跨物体混色，最多 32 样本。
  默认关闭，可加入命名序列；底层构建器也接受命名外部速度输入。

`complete_frame(true)` 才提交前帧对象/相机和两组历史；失败、缩放、相机切换或修改
阶段序列必须重置历史。标准入口拥有一份 TAA 和一份曝光历史；多实例应通过底层
构建器分别提供历史纹理和按实例命名的参数。天空背景已支持无穷远方向重投影；骨骼与顶点形变运动尚未实现。

## 环境天空与直方图曝光

`StandardRenderPipelineDesc::sky.enabled=true` 在默认链的不透明阶段之后插入 Sky；显式
序列通过 `RenderFeatureGraphStage::Sky` 定位。天空在已有 HDR 附件上绘制远平面，保留
几何颜色与深度，可以在其他 HDR 阶段之后绘制，但不能放在场景附件生产之前或 ToneMap 之后。
`SkySettings` 支持线性 HDR 渐变，以及调用方持有的二维经纬环境图、强度和绕 Y 轴旋转；
sRGB 环境纹理先转为线性颜色。正交相机使用平行射线。环境纹理不因天空模块释放而销毁。
`set_sky()` 在没有 pending 帧时修改设置并重置时域历史。

MotionVectors 现在先绘制背景速度，再保留该附件并绘制几何速度。背景通过无穷远方向
重投影去除相机平移，保留透视相机旋转和 jitter；只填充深度为远平面的像素。历史无效
时有效位为零，供 TAA 拒绝旧内容。正交天空方向在整个屏幕恒定，使用零 UV 速度。

曝光可选择 `ExposureMetering::LogAverage` 或 `Histogram`。前者保留兼容的 16×16 采样；
后者读取全部输入像素，在 GPU 上清空 256 桶缓冲、以 16×16 工作组统计，然后进行百分位
归约和已有的时间适应。bin 0 为近黑像素（亮度不大于 1e-6），不参与有效像素百分位。
可调对数亮度范围、低/高百分位；全黑返回最大曝光。默认范围 -12 到 16 EV，裁剪 2%/98%。

```cpp
settings.sky.enabled = true;
settings.sky.environment = hdrEquirectangularTexture; // 可为空以使用渐变
settings.sky.intensity = 1.0f;
settings.exposureParameters.metering = ExposureMetering::Histogram;
settings.exposureParameters.lowPercentile = 0.02f;
settings.exposureParameters.highPercentile = 0.98f;
```

库的默认测光模式仍是 LogAverage；独立样例明确启用天空和 Histogram。Histogram 要求计算
能力，缺失时构建失败并保留原图，不悄悄替换算法。展开后的清空/统计/归约 pass 和跨队列
依赖都可从管线计划与 RenderGraph 检查。

这条真实计算路径同时修复了公共后端问题：连续 StorageWrite 的内存屏障、DX11 dispatch
原生 Shader 检查、DX12 缓冲区显式 UAV 元素布局，以及 Vulkan 离屏计算管线对图形 render
pass 的错误依赖。StorageWrite 屏障包含读写访问，适用于原子读改写。
