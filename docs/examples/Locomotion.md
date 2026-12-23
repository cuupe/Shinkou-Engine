# 千咲移动与闪避示例

Windows 下运行 `shinkou_locomotion.exe`。这个独立的引擎场景使用 C++ 控制角色，启动时将安比的五段 FBX 动作重定向到千咲的 PMX 骨架。窗口标题显示当前动作和按键。窗口失去焦点或最小化时停止推进场景。

| 按键 | 操作 |
| --- | --- |
| W / A / S / D | 按镜头方向行走，可组合斜向。W 远离镜头，S 走向镜头 |
| 按住 Shift 并移动 | 跑步，松开 Shift 切回行走 |
| 移动方向 + 空格 | 朝输入方向闪避，动作开始后锁定方向 |
| 单按空格 | 相对角色当前朝向后闪。长按不会重复触发 |
| P | 暂停或继续 |
| Esc | 直接退出，暂停时也有效 |

## 本地素材

- 默认模型为 `D:/Assets/千咲/鸣潮_千咲1.02.pmx`，保留同目录贴图和使用说明。模型署名为鸣潮 / 1010浣。
- 在 `D:/Unity/unityResources/anims/Anbi/` 顶层读取 `Anbi_skin.FBX` 校准参考姿势，读取 `Anbi_Idle.FBX`、`Anbi_Walk.FBX`、`Anbi_Run.FBX`、`Anbi_Evade_Front.FBX` 和 `Anbi_Evade_Back.FBX` 播放动作。

程序只读取原文件，构建与仓库均不包含这些素材。换目录后用 `--model` 指定 PMX 文件、`--motions` 指定 FBX 目录。`--no-physics` 可关闭 PMX 刚体模拟。骨骼校准针对这组资源，角色未装配武器，部分手势保留持械姿势。

## 构建与运行

在仓库根目录的 PowerShell 中使用 MinGW 和 CMake。MMD 是可选扩展，需要显式启用并构建示例目标。

```powershell
$build = "out/build/locomotion-release"
cmake -S . -B $build -G "MinGW Makefiles" -DCMAKE_BUILD_TYPE=Release -DSHINKOU_BUILD_MMD=ON -DSHINKOU_BUILD_SAMPLE=ON -DSHINKOU_BUILD_EDITOR=OFF -DSHINKOU_BUILD_TESTS=ON -DSHINKOU_ENABLE_IMGUI=OFF -DSHINKOU_ENABLE_SDL3_INPUT=OFF -DSHINKOU_ENABLE_PHYSX=OFF -DSHINKOU_ENABLE_MINIAUDIO=OFF
cmake --build $build --target shinkou_locomotion shinkou_locomotion_tests --parallel 3
& "$build/shinkou_locomotion.exe"
```

## 动作实现与验证

[Anbi.cpp](../../engine/extensions/mmd/sample/locomotion/Anbi.cpp) 在启动时校准小腿和腰部的映射，分离 FBX 中与 `Bip001` 同级的 `Root` 水平轨迹。重定向后的位移按角色腿长缩放。[Locomotion.cpp](../../engine/extensions/mmd/sample/locomotion/Locomotion.cpp) 用 Animator 提取每次更新的水平根位移，键盘只选择动作和朝向。走跑切换保留步态相位，闪避在收招时可接移动。场地是平面，背景和地面标线随镜头循环显示。

第一条命令用合成骨架检查控制和蒙皮，无需素材。第二条使用上述默认路径逐段比较单线程和并行蒙皮。第三条使用 DirectX 11 隐藏窗口渲染七张 PNG，需可用显卡。选择空输出目录以免覆盖同名截图。

```powershell
ctest --test-dir $build -R '^shinkou_locomotion_tests$' --output-on-failure
& "$build/shinkou_locomotion_tests.exe" --assets
& "$build/shinkou_locomotion.exe" --probe out/locomotion-preview | Out-String
```
