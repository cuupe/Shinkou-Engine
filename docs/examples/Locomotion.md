# 千咲动作测试场景

Windows 下运行 `shinkou_locomotion.exe`。示例使用 C++ 控制角色，启动时将安比的 45 段 FBX 动作重定向到千咲的 PMX 骨架。窗口标题显示当前动作和常用按键。失去焦点或最小化时暂停更新。场景用于查看动作、位移和衔接，不计算命中或伤害。

## 移动和镜头

| 输入 | 效果 |
| --- | --- |
| W / A / S / D | 跟随镜头方向行走，支持斜向。轻点后松开也会完成转向。稳定走跑时输入相反方向可折返 |
| 按住 Shift 并移动 | 跑步，松开 Shift 切回行走 |
| 方向 + 空格 / 单按空格 | 向指定方向闪避 / 相对角色朝向后闪。闪避期间锁定方向 |
| 按住鼠标右键拖动 / 滚轮 | 环绕角色、调俯仰 / 调整视距 |
| P / Esc | 暂停或继续 / 直接退出，暂停时也可退出 |
| R | 中断当前动作并回到原地待机，倒地后也可用 |

## 攻击与状态

| 输入 | 效果 |
| --- | --- |
| 鼠标左键或 J | 单击普攻，连续点击或按住打出四段。松开后自动收招。跑步中触发冲刺攻击 |
| 原地按住 Shift + J / 单按 G | 连至强化第四段 / 直接播放强化第四段 |
| K / Shift + K | 分支第一段 / 强化分支第一段。普攻第三段期间按下可衔接对应的分支第四段 |
| L / Shift + L | 直接播放分支第四段 / 强化分支第四段 |
| F / E | 冲刺攻击 / 弹反，自动衔接收招 |
| Q / Shift + Q | 入场攻击 / 强化入场完整动作，含前摇和收招 |
| Tab / Shift + Tab | 退场后重新入场 / 直接入场 |
| T / Y / U | 任务开场 / 折返 / 闲置动作。连续待机 12 秒也会进入闲置动作 |
| 数字行 1、2 / 3、4 / 5、6 | 正背面轻击 / 重击 / 击飞 |
| 数字行 7 / 8 | 受击震动 / 倒地，按 R 恢复 |

## 本地素材

- 默认模型为 `D:/Assets/千咲/鸣潮_千咲1.02.pmx`，保留同目录贴图和使用说明。模型署名为鸣潮 / 1010浣。
- 从 `D:/Unity/unityResources/anims/Anbi/` 顶层读取 `Anbi_skin.FBX` 校准参考姿势，再加载[动作清单](../../engine/extensions/mmd/sample/locomotion/Actions.inc)中的 45 段 `Anbi_*.FBX`。`UnityReady_Anbi` 下的同名精简文件无需重复加载。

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

[Anbi.cpp](../../engine/extensions/mmd/sample/locomotion/Anbi.cpp) 从人物骨架中剔除同级 `Root` 的绝对水平位置，仅将相对起点的位移按腿长缩放并写回根轨道。这样连续攻击和独立收招都从角色当前位置开始。对原始素材中带有半转身的三段动作单独提取根旋转。

[Locomotion.cpp](../../engine/extensions/mmd/sample/locomotion/Locomotion.cpp) 按素材的 60 Hz 时间轴对齐接触帧。起步在第 40 帧接入步态循环，走跑相互切换保留相位。走步与跑步的有效周期分别为 32 和 26 帧，去除导出时重复的静止尾帧。两种步态共用 `Run_End` 收步，快速轻点只完成朝向并淡回待机。

第一条命令用合成骨架检查全部动作状态、键盘逻辑、镜头和蒙皮，无需素材。第二条使用上述默认路径检查真实步态、折返速度并逐段比较单线程和并行蒙皮。第三条使用隐藏窗口测试短按消息并通过 DirectX 11 渲染 12 张 PNG，需可用显卡。选择空输出目录以免覆盖同名截图。

```powershell
ctest --test-dir $build -R '^shinkou_locomotion_tests$' --output-on-failure
& "$build/shinkou_locomotion_tests.exe" --assets
& "$build/shinkou_locomotion.exe" --probe out/locomotion-preview | Out-String
```
