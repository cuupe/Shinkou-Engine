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

## 排查间歇性卡顿

在上面的 Release 构建目录中，可用以下两种方式输出 `frames.csv`。以下命令从仓库根目录执行。目录中的同名文件会被替换。普通双击运行时没有逐帧记录。

```powershell
# 隐藏窗口，固定动作与镜头输入，适合比较不同版本
& "$build/shinkou_locomotion.exe" --probe out/locomotion-bench --benchmark | Out-String

# 高刷新率下使用相同时间线，记录 12 秒模拟时间
& "$build/shinkou_locomotion.exe" --probe out/locomotion-144 --benchmark-hz 144 | Out-String

# 前台实玩，按 Esc 正常退出后写出最近 16384 帧
& "$build/shinkou_locomotion.exe" --trace out/locomotion-live | Out-String
```

离屏基准默认预热 90 帧，随后记录 720 帧。固定模拟步长为 1/60 秒，渲染分辨率为 1280 × 720，关闭垂直同步，保留正常画质、物理和阴影。测试包括连续跑动、折返、松键收步、闪避与连击。没有逐帧回读或写盘。比较版本时应在相同供电和后台负载下分多轮运行，比较中位数、P95、P99 和超出目标帧预算的次数。

`--benchmark-hz` 接受 60 到 1000 的整数，自动启用隐藏基准，仍需指定 `--probe`。输入按同一条 60 Hz 时间线推进，相机角速度保持不变。144 Hz 测试预热 216 帧，采样 1,728 帧。按 `total_ms > 1000 / Hz` 统计超预算帧，并按 `steps` 区分执行物理步与未执行物理步的帧。该参数只设置模拟时间增量，程序不主动限速。

| 列 | 读法 |
| --- | --- |
| `frame`、`action` | 采样序号和当帧动作 |
| `interval_ms` | 本帧开始距上帧开始的实际时间。排查交互卡顿时先找长间隔，再看上一帧各阶段 |
| `total_ms` | 本帧从输入更新到提交完成的 CPU 墙钟耗时，含呈现，不含启动、事件轮询及最后等待 GPU 空闲 |
| `animation_ms` | 镜头、输入、动作状态和动画采样。前台模式还可能包含调整窗口尺寸的开销 |
| `physics_ms`、`steps` | 角色刚体模拟开销及本帧的 60 Hz 物理步数 |
| `skin_ms` | 除物理外的姿态更新、生成蒙皮矩阵、顶点形变、裙摆修正和等待并行任务收尾的合计时间 |
| `mesh_ms` | 镜头跟随、网格处理及上传 |
| `build_ms`、`submit_ms` | 构造渲染图及执行提交，提交列已扣除呈现 |
| `present_ms` | DirectX 11 的 Present 调用时间，可能包括垂直同步等待。CPU 提前完成工作时，这一列可能增加，与任务池等待分开看 |

这些时间反映 CPU 侧耗时。前台模式保留垂直同步，离屏数字无法直接换算为屏幕显示帧率。
