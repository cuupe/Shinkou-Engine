# 模块与构建边界

从根目录的 [CMakeLists.txt](../CMakeLists.txt) 进入。编译选项集中在 [ShinkouOptions.cmake](../cmake/ShinkouOptions.cmake)。引擎实现按功能放入 `engine/src/<模块>`，公开头文件放入 `engine/include/shinkou`。新增运行时源文件时在 [Sources.cmake](../engine/src/Sources.cmake) 显式登记。独立目标在各自的 `CMakeLists.txt` 或 [ShinkouRuntime.cmake](../cmake/ShinkouRuntime.cmake) 中登记一次。

## 依赖关系

箭头从使用方指向依赖。图中省略了平台 SDK 和第三方库。

```mermaid
flowchart TD
    Editor[编辑器入口] -. 可选 .-> VrmPreview[VRM 预览适配]
    VrmPreview --> VRM
    VrmPreview --> Engine
    VRM --> Core
    Stage[MMD 示例] --> MMD
    Stage --> Anime
    MMD --> Engine
    Anime --> Engine
    Editor --> Engine
    Engine --> Assets
    Assets --> Core
    Engine --> PlatformSystem
    PlatformSystem --> Core
    Engine --> Physics
    Engine --> Display
    Engine --> Coroutines[协程运行库]
    AssetPack[Windows 资产包工具] --> Assets
    AssetPack --> PlatformSystem
```

- `Core` 只提供公共数据契约。`Engine` 和 `World` 的生命周期逻辑位于 `engine/src/runtime`。编辑器入口位于 `engine/editor`，共享控制器和面板实现位于 `engine/src/editor`。
- `Assets` 可供工具离线处理资源。Windows 打包和更新通过 `ShinkouEngine::AssetPack` 使用平台文件接口。资源缓存读写共用依赖指纹，资产 ID 的字节分隔符和历史哈希初值保持不变。
- `Display` 提供 CPU 显示列表、软件后端和预览。它与引擎 GPU 渲染图共存。可选 C 接口库 `shinkou_render_native` 链接同一份实现。`shinkou/renderlib` 的头文件路径保持不变。
- `Physics` 可供无窗口模拟和物理工具直接使用。`engine/input` 隔离 SDL3 DLL 边界，`engine/dlss` 使用独立工具链构建，`engine/scripting` 使用 .NET。
- [MMD](../engine/extensions/mmd) 保管格式、镜头、衣料适配、测试和播放示例。`SHINKOU_BUILD_MMD=ON` 显式加入此扩展。若仍需动画风格材质，可独立打开 `SHINKOU_BUILD_ANIME_PIPELINE`。
- 编辑器按快照类型共享 `EditorPreviewResult`。图片预览额外携带原始尺寸。渲染校验结果按领域分型，调度器复用 `RenderQueueBatch`。窗口像素与 UI 逻辑坐标保留各自的类型。

## 可选动作格式

两个 CMake 开关彼此独立，默认均为 `OFF`。可在已有工程中选择一项，也可同时开启。旧构建目录会沿用缓存里的值，切换时显式传入 ON 或 OFF。

| 开关 | 内容 | 接入点 |
| --- | --- | --- |
| `SHINKOU_BUILD_VRM` | VRM 0.x、1.0 与 VRMA 人形表 | [ShinkouEngine::VRM](../engine/extensions/vrm) 依赖 Core，预览适配层单独链接引擎 |
| `SHINKOU_BUILD_MMD` | PMX、VMD、舞台与姿态采样 | [ShinkouEngine::MMD](../engine/extensions/mmd) 消费动画运行时。Windows 舞台需要的渲染管线按目标加入 |

```powershell
cmake --preset mingw-debug -DSHINKOU_BUILD_VRM=ON -DSHINKOU_BUILD_MMD=OFF
cmake --build out/build/mingw-debug --target shinkou_editor --parallel 4
```

- 使用 VRM 数据的工具只需链接 `ShinkouEngine::VRM`，包含 `shinkou/vrm/Humanoid.h`。传入已解析的 JSON 根对象和节点数，`read_humanoid` 输出规范槽位与原始节点编号。映射到拓扑排序后的骨号由导入端完成。
- 编辑器入口在启动工作线程前显式调用 `vrm::install_preview()`。通用 glTF 加载器使用只读的格式回调，读取器负责识别额外容器与人形表。回调具备进程生命周期，重复注册同一函数安全。未注册时不会识别额外后缀，也不会解释 GLB 里的扩展人形表。
- 动画层通过姿态采样和姿态处理回调接收数据，不引用扩展头文件。当前只提供构建期选择与启动时接入，暂未引入动态装卸、插件管理界面或 C# 绑定。

## 独立构建

| 原 `cmake -S` 路径 | 当前路径 | 主要目标 |
| --- | --- | --- |
| `core` | [engine/src/core](../engine/src/core) | `shinkou_core` |
| `assets` | [engine/src/assets](../engine/src/assets) | `shinkou_assets` |
| `render` | [engine/src/render/display](../engine/src/render/display) | `shinkou_render`、`shinkou_render_native` |
| `engine/physics` | [engine/src/physics](../engine/src/physics) | `shinkou_physics` |

例如，在仓库根目录单独构建资源系统及其基础库。

```powershell
cmake -S engine/src/assets -B out/build/assets -G "MinGW Makefiles" -DCMAKE_BUILD_TYPE=Release
cmake --build out/build/assets --parallel 4
ctest --test-dir out/build/assets --output-on-failure
```

## 代码入口

| 工作 | 位置 |
| --- | --- |
| 编辑器面板、资源预览、视口和项目管理 | [editor](../engine/src/editor) 下的 `view`、`preview`、`viewport`、`assets` 和 `project` |
| 内置着色器和原生后端 | [ShinkouBuiltinShaders.cmake](../cmake/ShinkouBuiltinShaders.cmake) 和 [backends](../engine/src/render/backends) |
| 应用和示例程序 | [ShinkouApplications.cmake](../cmake/ShinkouApplications.cmake)、[ShinkouSample.cmake](../cmake/ShinkouSample.cmake)、[物理可视化](../cmake/ShinkouPhysicsVisualizer.cmake)、[着色器场景](../cmake/ShinkouShaderScene.cmake) |
| 测试和性能基准 | [ShinkouTests.cmake](../cmake/ShinkouTests.cmake) 和 [ShinkouBenchmarks.cmake](../cmake/ShinkouBenchmarks.cmake) |

测试文件按模块放进 `engine/tests/`。共享素材留在 `engine/tests/fixtures/`。扩展测试放在扩展目录内，随扩展开关注册。
