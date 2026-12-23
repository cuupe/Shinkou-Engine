# Shinkou Engine

Shinkou 是一个 C++ 游戏引擎，包含场景、动画、渲染、音频、物理、脚本和 Windows 原生编辑器。引擎公开接口使用 C++17，协程实现和使用协程的应用需要 C++20。

[文档索引](docs/README.md) · [模块与构建边界](docs/Architecture.md) · [第三方依赖](third_party/README.md)

## Windows 快速开始

需要 CMake 3.25 或更新版本和支持 C++20 的编译器。使用 MinGW 时，将同一套编译器、`mingw32-make` 和运行库所在目录放在 `PATH` 前面。首次配置会下载并校验固定版本的依赖。已备好缓存时可在配置命令末尾追加 `-DSHINKOU_FETCH_DEPENDENCIES=OFF`。

```powershell
cmake --preset mingw-debug
cmake --build --preset mingw-debug --parallel 4
ctest --test-dir out/build/mingw-debug --output-on-failure
```

在仓库根目录启动编辑器或运行指定帧数的示例。可将 `dx11` 换成 `dx12` 或 `vulkan`。

```powershell
./out/build/mingw-debug/shinkou_editor.exe
./out/build/mingw-debug/shinkou_engine_sample.exe --editor dx11 --project "D:/Projects/MyGame"
./out/build/mingw-debug/shinkou_engine_sample.exe dx12 --graphics engine/samples/Graphics.json --frames 120
```

`windows-vs` 预设使用 Visual Studio 18 2026 x64，对应构建预设为 `windows-vs-debug`。其他平台见[平台接口与预设](docs/runtime/Platform.md)。运行日志默认写入工作目录下的 `Saved/Logs/Engine.log`。

## 目录

| 位置 | 用途 |
| --- | --- |
| [engine/include/shinkou](engine/include/shinkou) | 公共 C++ 接口 |
| [engine/src](engine/src) | 基础类型、资源、运行时、编辑器和渲染等实现 |
| [engine/extensions](engine/extensions) | 可选的 VRM 与 MMD 扩展、独立的动画风格渲染管线 |
| [engine/editor](engine/editor) · [engine/samples](engine/samples) | 编辑器入口、引擎示例、物理和软件显示示例 |
| [engine/tests](engine/tests) · [engine/benchmarks](engine/benchmarks) | 按子系统组织的测试、测试数据和性能基准 |
| [engine/input](engine/input) · [engine/dlss](engine/dlss) · [engine/scripting](engine/scripting) | SDL3 输入 DLL、可选 DLSS 桥和 .NET 工程 |
| [engine/shaders](engine/shaders) | 内置着色器与随附许可 |
| [cmake](cmake) · [third_party](third_party) | 构建规则、依赖清单、补丁和 PhysX 子模块 |
| [Tools](Tools) | 编辑器 MCP、打包、音频和窗口测试工具 |

`out/` 存放本机构建与下载内容。`Saved/` 和 `.shinkou/cache/` 保存运行状态及资源缓存。以上目录和 `Tools/node_modules/` 都不提交。使用 MCP 工具前，从仓库根目录运行 `npm.cmd --prefix Tools ci` 和 `npm.cmd --prefix Tools run typecheck`。

## 修改与验证

引擎应用链接 `ShinkouEngine::Engine`。默认构建提供骨架、FK、IK、Avatar、脚部锁定和 FBX、glTF/GLB 动作预览。VRM 与 MMD 默认关闭，可以独立开启。参见[扩展与构建边界](docs/Architecture.md#可选动作格式)。

更新旧项目后重新配置并重编所有 C++ 调用方。旧版根目录下的 `core`、`assets`、`render` 以及 `engine/physics` 的独立构建入口见[迁移表](docs/Architecture.md#独立构建)。

只编译回归程序时可使用 `shinkou_editor_checks`。聚焦资源工作流的例子如下。

```powershell
cmake --build out/build/mingw-debug --target shinkou_editor_checks --parallel 4
ctest --test-dir out/build/mingw-debug -R "shinkou_(assets|asset_pack|asset_update|file_system)_tests" --output-on-failure
```

[资源管理](docs/assets/AssetWorkflow.md)介绍 URI、依赖和热重载。[编辑器工作流](docs/editor/EditorUI.md)介绍面板与文件事务。[画质配置](docs/rendering/GraphicsSettings.md)说明 GPU 后端和可选 SDK 的接入。
