# Shinkou 实时 MMD 舞台

Windows 示例 `shinkou_mmd_live` 直接读取用户提供的 PMX、VMD 和 WAV 文件。默认播放 Everybody (T7L's Edit)，动作编辑署名为 T7L / Temporal7Lizardo。左侧为胡桃，中间为流萤·春日手信，右侧为遐蝶。直接运行开发版播放器时请保留原目录结构和各自的使用说明。

MMD 默认关闭。启用 `SHINKOU_BUILD_MMD=ON` 后，使用方链接 `ShinkouEngine::MMD`。扩展提供 PMX、VMD、镜头和衣料适配，示例还需开启 `SHINKOU_BUILD_SAMPLE`。素材由使用方自行提供。请在分发前确认模型、动作、音乐和第三方库的授权范围。

## 在编辑器中打开

Windows 编辑器和独立播放器共享 `engine/extensions/mmd/stage` 的角色加载、动作采样、镜头和舞台渲染代码。只构建编辑器时可以关闭 `SHINKOU_BUILD_SAMPLE`。在仓库根目录执行以下命令，把项目路径换成自己的项目。

```powershell
cmake --preset mingw-debug -DSHINKOU_BUILD_EDITOR=ON -DSHINKOU_BUILD_MMD=ON -DSHINKOU_ENABLE_IMGUI=ON
cmake --build --preset mingw-debug --parallel 8 --target shinkou_editor
& ./out/build/mingw-debug/shinkou_editor.exe dx11 --project "D:/Projects/MyGame" --example everybody
```

也可以在“示例场景”中选三人舞 Everybody 或独舞 Solo。独舞对应 `--example solo`。默认读取 `D:/Assets` 和桌面上的 `review` 独舞动作目录。可用 `--stage-assets` 指定素材根目录，用 `--solo-motion` 指定包含 `motion.vmd` 和 `camera.vmd` 的独舞目录。模型和动作文件沿用播放器的目录结构，加载路径见 [StageSettings](../../engine/extensions/mmd/stage/StageScene.h)。

首次打开会在当前项目的 `assets/Examples` 下创建相应的 `Everybody.scene` 或 `Solo.scene`。再次打开读取上次保存的内容。场景保存组件参数，引用的原始模型、动作和音频保留在原处。

| 操作 | 入口 |
| --- | --- |
| 调整起始时间、静音、角色物理、主光、霓虹、泛光和雾 | 在层级树选择根对象 |
| 设置位置、旋转、缩放或动作时间偏移 | 在场景里点选角色，或在层级树选择角色 |
| 调整镜头距离、方位和广角 | 选择 VMD Camera，切换到“游戏”查看结果 |
| 播放、暂停、拖动定位、跳转镜头关键点 | 按 Ctrl+Shift+A 打开独立动画窗口，空格切换播放状态 |
| 保存或撤销检查器修改 | Ctrl+S 保存，Ctrl+Z 撤销 |

为方便调整，首次打开时定位到预设姿势并暂停，默认静音、关闭角色物理。场景视图使用自由编辑相机，游戏视图使用舞台镜头。动画窗口显示当前视口的三维画面、相机关键点与各动作的时长范围。点击角色轨道可[逐关节编辑、检查 IK 和保存动作副本](../editor/AnimationWorkspace.md#舞台动作)。保留原始 VMD。舞台使用专用渲染通道，目前只绘制舞台和绑定的角色，普通网格仍使用常规场景视口。

在游戏视图中展开“舞台控制”可临时调整效果。禁用 Game UI 对象的 `GameUI.ImGui` 组件会隐藏面板。以 `SHINKOU_ENABLE_IMGUI=OFF` 构建仍可编辑场景和播放动画。需要持久化的设置请在检查器修改。独立播放器的分辨率和图形模式切换由播放器管理。

## 独立播放器

用鼠标在左上角控制台操作，收起后点“舞台控制”可恢复。

- **画面** 可设输出分辨率、原生抗锯齿、DLSS 质量 / 平衡 / 性能、DLAA、DXR、反射、高光和间接光强度。面板上方显示实际模式、内部尺寸和输出尺寸。改变抗锯齿会重新载入场景，保留播放位置与暂停状态。
- **灯光** 可调主光、霓虹、泛光和体积雾强度。
- **镜头** 可切换全景、改变距离与水平旋转、开关角色物理。下方可拖动进度条、暂停、静音或切换独舞。独舞没有配套音轨。
- 没有微软雅黑字体的系统使用英文界面。可用性检测未通过时，时域配置使用 TAA，首次执行若被驱动拒绝，交互模式尝试重新载入原生路径。部分驱动退出时 NGX 清理需要额外等待。

DLSS 超分辨率同时降低光栅和 DXR 的输入尺寸，DLAA 保持输出尺寸计算。两者使用深度、相机抖动及逐顶点运动矢量，不包含帧生成或光线重建。角色和描边共享双缓冲的最终形变顶点，包含蒙皮及布料修正。普通非时域模式省去第二份动态顶点缓冲。ImGui 在重建完成后按输出尺寸绘制。

### 重新打包

在 Windows 构建中启用 MMD、示例与 ImGui。先用 MSVC x64 按 `engine/dlss/CMakeLists.txt` 构建 NGX 桥接库，将 Release 安装到播放器目录。需要 Vulkan SDK、NVIDIA DLSS SDK 和 Visual Studio 的 x64 VC 运行库。打包工具检查当前目录的 `nvngx_dlss.dll` 与 SDK 中的发布版是否一致。以下命令从仓库根目录运行，输出文件必须尚不存在。

```powershell
cmake --build out/build/mingw-debug --target shinkou_mmd_live shinkou_stage_bundle --parallel 2
python -B engine/extensions/mmd/sample/package.py --build out/build/mingw-debug --output out/StagePreview/Shinkou-Stage.exe
```

可以用 `--assets`、`--solo`、`--build`、`--sdk` 和 `--crt` 分别指定素材根目录、独舞文件夹、播放器目录、DLSS SDK 根目录和包含三个 VC 运行库 DLL 的目录。打包工具只收集清单及 PMX 贴图表中的文件。自定义模型需同步调整播放器默认路径和打包清单。

## 开发版的两个场景

双击 `shinkou_mmd_live.exe` 启动 Everybody 三人舞。双击同目录的 `shinkou_mmd_solo.cmd` 直接播放独舞，两个入口共用播放器。按 F2 时先释放旧场景，再载入另一支舞。

独舞默认读取桌面 `review` 下的 `motion.vmd` 和 `camera.vmd`，使用素材库中的 `动作文件/MIKU/model.pmx`。动作标注的模型是 Sour_Miku_Black，本机选用 Kinsama 式初音ミク V4C。保留原始根骨移动、93 个镜头关键帧和切镜时间，基础镜距放宽 9% 以适配模型身高。低角度镜头若会被拉到地板以下，沿原镜头轴线缩短距离，保持视点至少高于地板 0.35 个单位。轨道长度约 57.27 秒。独舞目录未提供音乐，默认使用计时器。可通过 `--music` 指定音轨，或在动作目录放置 `motion.wav`。指定音乐时以音乐时长为循环周期。

## 运行

在 Windows 构建目录中启用 `SHINKOU_BUILD_MMD=ON` 和 `SHINKOU_BUILD_SAMPLE=ON`。本机使用以下 PowerShell 命令。

```powershell
cmake --build out/build/mingw-debug --target shinkou_mmd_live --parallel 2
& ./out/build/mingw-debug/shinkou_mmd_live.exe --mute
& ./out/build/mingw-debug/shinkou_mmd_live.exe --solo --rt
```

直接双击程序会播放音频。`--mute` 只将本程序的初始音量设为零，仍按音轨同步。`--no-audio` 跳过音频，用计时器驱动动画。最小化时暂停。

可以在 GNU Debug 配置中打开 `SHINKOU_PROFILE_REALTIME=ON`，为渲染提交、动画、任务调度、物理和光追的热点文件启用优化，保留断言及调试符号。该选项默认关闭。其他机器可使用 Release，或在上述配置中显式启用此选项。

## 分辨率与画质

播放器默认请求 1920×1080 客户区。构建目录的 `shinkou_mmd_1080p.cmd` 和 `shinkou_mmd_1440p.cmd` 分别请求 1920×1080 和 2560×1440，并解除帧率上限。按 F2 可切换到另一支舞。正常窗口跟随实际客户区大小，拖动窗口或系统限制窗口大小都会改变实际像素数。

`shinkou_mmd_1440p_performance.cmd` 同样请求 2560×1440，使用一次反射采样及 2× MSAA。它保留逐像素主射线、动态遮挡、体积雾、动画物理和后处理。相比默认的双采样，粗糙反射会更锐利，细线边缘的平滑度也会下降。上述入口优先尝试硬件光追，在不支持的设备上仍能播放。测量硬件路径请加 `--rt`。

| 参数 | 用途 |
| --- | --- |
| `--720p`、`--1080p`、`--1440p` | 选择窗口尺寸或指定隐藏基准的输出尺寸 |
| `--rt-width 2560` | 光追长边上限，范围 256–2560。默认使用 2560，在两档 16∶9 场景中逐像素发射主射线 |
| `--rt-samples 2` | 每次命中光滑表面的反射样本数，可选 1–4 |
| `--dlss off` | 开发版默认关闭，可选 `quality`、`balanced`、`performance`、`dlaa`。启用时替代 MSAA 与 SMAA |
| `--msaa 4` | 选择 1、2、4 或 8。1 关闭多重采样，8 会增加显存和带宽开销 |
| `--post-aa smaa` | 默认使用 SMAA。可选 `fxaa` 或 `off`，独立于 MSAA |
| `--full-fog` | 使用标准管线的全分辨率雾，在可见像素上直接积分并合成，便于同机位比较开销和遮挡 |

三人舞和独舞都使用绒幕、阶梯灯及抛光台面。发丝、布料、皮肤和金属使用独立的光追粗糙度，面部保留动漫明暗分区。物体反射只追踪一跳，体积雾单独积分。

| 按键 | 操作 |
| --- | --- |
| 空格、M | 暂停或继续、切换静音 |
| F2 | 切换三人舞和独舞，保留静音状态 |
| L | 在硬件光追可用时切换光追，可暂停对比 |
| P | 开关当前场景的 PMX 刚体物理，重新开启时从当前姿态开始 |
| F | 开关局部体积雾，暂停时也能切换对比 |
| ←、→ | 后退或前进 5 秒 |
| R 或 Home | 从头开始 |
| C、↑、↓ | 切换全景与近景、拉近、拉远 |
| A、D、数字 0 | 左右环绕、恢复默认视角 |
| Esc | 退出 |

`--assets` 指定资源根目录，默认为 `D:/Assets`。`--motion` 指定动作目录，默认为 `D:/Assets/动作文件/Everybody (T7L's Edit)`，其中使用 `left.vmd`、`middle.vmd`、`right.vmd`、`camera.vmd` 和 `everybody.wav`。`--left`、`--middle`、`--right` 分别指定完整 PMX 路径。角色需有标准 MMD 骨骼，包括 `頭`。示例根据起始姿态对齐三人，调整镜头距离和台阶高度，其他动作可能需要重新布置。

`--start 42` 从第 42 秒开始，`--wide` 以全景开始，`--no-outline` 关闭描边。默认使用 DX11，也可传 `--dx12` 或 `--vulkan`。

独舞可通过 `--solo --motion <目录> --model <PMX文件>` 更换资源。默认尝试硬件光追，初始化不支持时回到常规光栅化。指定 `--rt` 只接受实际的硬件路径，`--no-rt` 跳过光追初始化。标题栏显示 DXR 1.1 时表示光追已开启。三人舞启用光追后以全景开场，独舞保持 VMD 镜头。

## 检查窗口显示

验证黑屏问题优先用 `--window-probe <新的PNG路径>`。它会显示静音窗口，使用正常的交换链输出，在预热 4 帧后通过 Win32 读取播放器自身的客户区，默认再过 45 帧复查。可用 `--frames` 指定 15 至 1800 帧。测量结束时等待 GPU 完成渲染，总耗时不包括最后一次像素读取和 PNG 编码。若可见像素过少、画面无变化或播放时间没有推进，程序报告失败。测试期间请保持窗口可见，避免最小化或调整大小。

```powershell
& ./out/build/mingw-debug/shinkou_mmd_live.exe --window-probe ./window-check.png
& ./out/build/mingw-debug/shinkou_mmd_live.exe --window-probe ./trio-qhd.png --1440p --rt --uncapped --wide --start 64.4 --frames 150
& ./out/build/mingw-debug/shinkou_mmd_live.exe --window-probe ./solo-qhd.png --1440p --rt --uncapped --solo --start 43.95 --rt-samples 1 --msaa 2 --frames 180
```

另可使用 `--probe <新的PNG路径>` 静音检查隐藏窗口的离屏纹理。此项只能验证场景渲染，无法检测交换链输出丢失。两项检查都会写入同名 `.log`，成功时保存末帧 PNG 后退出。短测不能替代持续帧率测试。

## 物理和性能测量

两个示例默认开启物理。单独使用 `MotionPlayer` 时，在加载动作后调用 `set_physics_enabled(true)`。每个角色有一个独立的 Shinkou `SimplePhysicsWorld`，在 IK 完成后按 60 Hz 计算，最多补 6 步。倒退、循环和大幅跳转会重新对齐，暂停不会推进物理。模型空间重力为每秒平方 98.1 个 PMX 单位。角色之间、角色和舞台之间没有接入碰撞。

`shinkou_physics` 中的 `SpringRig` 负责局部关节约束和碰撞。PMX 适配器传入刚体偏移、质量、阻尼、摩擦、恢复系数、碰撞层和碰撞掩码。掩码中置位的组允许碰撞。模式 0 跟随动画，模式 1 回写旋转与受限的平移，模式 2 保留骨骼层级决定的位置。支持类型 0 的弹簧关节，基于关节空间旋转向量近似角限制。为抑制快速转身时的翻折，增加了向动画姿态回弹的弹簧和骨骼回写角度限制。球和胶囊用线段间距检测，盒体用沿长轴的内接胶囊近似。特殊关节和冲量形变暂未模拟。裙摆及手部仍有额外几何避让。

### 衣料接触

四个示例 PMX 的原生软体数均为零。播放器基于裙骨、后摆骨及蒙皮权重识别可动区域，使用 `shinkou_physics` 的 `ClothSurface` 执行表面约束。先做骨骼动画、刚体求解与蒙皮，再根据腰部固定点、惯性、重力、边长和身体胶囊修正衣料。髋部半径根据绑定姿态的腿部顶点估计。开启裙摆避让时，裙骨刚体相对动画姿势的附加摆角上限约为 12°。在骨盆坐标中计算前裙到大腿切线的角度差，只补足接触所需的转角。已经离开大腿的点保持原有摆动，腰线和侧边逐渐减弱修正。对能从材质名识别的内衬、外裙和饰品设置不同接触厚度，并保留独立的接缝节点。碰撞及法线修正后的同一份网格用于阴影、光栅与 DXR。按 P 切换物理，`--no-cloth` 可单独关闭布料求解并保留刚体动画。

通用接口在加载后调用 `set_physics_enabled(true)` 和 `set_cloth_enabled(true)`。PMX 2.1 读取三角软体的材质、固定点、刚体锚点和模拟参数。当前以引擎自己的衣料模型求解，未逐项复现 Bullet 的空气动力学、簇参数、绳索或软体间碰撞。身体代理使用标准 MMD 腿和手部骨骼。大幅跳转会重置惯性。日志中的 `inside_before/after` 累计每帧可动节点和身体胶囊的穿入对数，`depth_before/after` 为最大穿入深度，单位为模型单位。该指标无法判断衣料层之间或三角面内部的穿透。`cloth_sum_ms` 是所有角色衣料耗时之和，已包含在动画耗时内。

需要处理裙摆折叠或同一角色衣料层之间的接触时，可在上述两个开关开启后调用 `player.set_cloth_self_collision_enabled(true)`。该选项默认关闭，切换时重置布料惯性。求解器用空间哈希查找顶点附近的三角面，排除同一面及直接相邻的顶点，按两侧厚度和可动权重分配修正量。自碰撞在身体胶囊修正之前执行，固定点保持原位。长条三角形的边可能在中段交叉，此时用 `player.set_cloth_self_collision_enabled(true, true)` 加开边与边检测。

采样后，`player.physics_stats()` 中的 `clothSelfCandidates` 统计进入精确检测的点面配对次数，`clothSelfContacts` 统计实际修正次数，`clothSelfDepth` 记录修正前的最大重叠深度，单位为模型单位。边与边的对应指标为 `clothSelfEdgeCandidates`、`clothSelfEdgeContacts`、`clothSelfEdgeDepth`。可用 `shinkou_physics_benchmarks --cloth-self` 对比对折布和交叉边在开关前后的间距与单步耗时。

默认只检测采样位置。快速踢腿、挥臂或衣摆在两次采样间穿过另一层时，调用 `player.set_cloth_continuous_collision_enabled(true)` 开启连续碰撞检测（CCD）。它检测运动中的身体胶囊，并对已经开启的点面、边边自碰撞做扫掠。切换选项、倒退或大幅跳转后，从新姿态开始记录运动。每个子步按端点线性插值，保留接触切向位移。快速旋转的弧线、厚度变化很大的局部擦碰以及多层同时挤压仍可能产生残余穿透。

`player.physics_stats().clothCcd` 中的 `candidates` 为连续检测候选次数，`capsuleContacts`、`faceContacts`、`edgeContacts` 分别统计三类连续修正。`firstTime` 是一次采样间隔内最早修正的归一化时刻，0 代表起点，1 表示没有提前命中。运行 `shinkou_physics_benchmarks --cloth-ccd` 可比较三类高速穿越的修正次数、最早命中时刻、带符号间距和每步耗时。

### 多层衣料受挤压时

身体胶囊把外裙压回内衬时，单次修正一个接触可能让另一处重新穿入。可在开启衣料、自碰撞后调用 `player.set_cloth_contact_refinement_enabled(true, 32)`。该功能默认关闭。开启后默认最多追加 24 轮，达到容差就会提前停止。第二个参数可设为 0 到 64，设为 0 仅测量原有结果。求解器保留固定点，按照各顶点的可动权重分配位移，联合检查身体胶囊、点面、可选边边以及本子步的连续接触。启用时不自动打开自碰撞或 CCD。

采样后检查 `player.physics_stats().clothLayers`。仅 `measured` 为真时有有效测量。最后一个子步的 `initialDepth` 和 `depth` 分别给出追加迭代前及最终的最大剩余穿入深度，包含两侧接触厚度。实际轮数为 `passes`。第三个参数是相对于布料允许位移的容差，默认取其万分之一，换算后的模型空间值为 `tolerance`。`converged()` 表示最大剩余深度不超过此值。`capsulePairs`、`facePairs`、`edgePairs` 和 `sweepPairs` 分别记录超差的约束数，同一接触可能同时违反几何间距和连续碰撞方向约束。

两侧夹缝小于布料所需厚度或固定点冲突时，可能无法同时满足所有约束。若继续投影和折中都没有改善，求解器保留较好的姿态并置 `stalled`。达到预算也可能留下残余。使用 `shinkou_physics_benchmarks --cloth-layers` 比较单层和五层压缩，`budget=-1` 表示关闭，`min_signed_gap` 为相邻层最小带符号距离，负数表示层序反转。

`shinkou_cloth_tests --bench` 可复测 4096 个节点的布料约束。`shinkou_mmd_cloth_tests` 使用临时合成模型，检查 PMX 2.1 锚点、固定点、非法引用、重力、开关及屈腿后前裙的接触与跳转。三人舞近景可从 43.8 秒起播，检查 44.67 秒附近的下摆与袖口阴影。公共 C++ 类型布局已变化，请一起重新编译调用模块。

普通窗口启用垂直同步和约 60 FPS 的节流，`--uncapped` 取消两者。每个基准输出路径必须是新文件。`--benchmark` 固定每帧推进 1/60 秒，隐藏窗口不等待显示器、不启用音频。预热后默认测 45 帧，可用 `--frames 120` 覆盖两次加速结构重建。计时包括等待 GPU 完成全部测量帧，排除末帧截图回读、像素检查及保存。P50/P95/P99 是提交帧的 CPU 墙钟时间，包含帧内同步等待。各阶段并非 GPU 时间戳。`over_budget` 记录超过 16.67 毫秒的提交帧数。`physics_sum_ms` 是各角色物理耗时之和，已经包含在并行的 `anim_ms` 中，不能重复累加。接触数为求解过程的接触次数，包含多轮修正。

```powershell
cmake -S . -B out/build/mingw-debug -DSHINKOU_PROFILE_REALTIME=ON
cmake --build out/build/mingw-debug --target shinkou_mmd_live --parallel 2
$player = './out/build/mingw-debug/shinkou_mmd_live.exe'
& $player --benchmark --frames 120 --1440p --wide --start 64.4 --rt --probe ./trio1440.png
& $player --benchmark --frames 120 --1440p --solo --start 43.95 --rt --probe ./solo1440.png
& $player --benchmark --wide --start 65 --rt --probe ./both.png
& $player --benchmark --wide --start 65 --rt --no-physics --probe ./rt.png
& $player --benchmark --wide --start 65 --no-rt --probe ./physics.png
```

`SHINKOU_PROFILE_REALTIME` 默认关闭。开启后在 GNU 或 Clang 的 Debug 配置中对物理、蒙皮、网格提交和 DXR 数据准备等热点源文件启用 `-O2`。发布版本请使用正常的 Release 配置。修改此选项可能导致构建系统重新编译依赖。

## 阴影与抗锯齿

主平行光的方向和投影范围固定在舞台空间。3072×3072 的图集中，主光占 1536×1536，六盏运动聚光灯各占 768×768。主光在比较深度后用 4×4 个样本平滑边缘，聚光灯表面和雾使用 2×2 个样本。主光覆盖范围以三人舞和独舞各自的活动区为中心，边缘淡出，换用大范围位移动作时需调整 `focusCenter` 和 `focusRadius`。

开发版关闭 DLSS 时默认采用 4× MSAA。透明裁剪边缘用透明度和屏幕空间梯度计算样本覆盖率。描边图集缩小前对透明度取平均，图块周围保留边距。单采样深度和阴影仍使用材质阈值。光追、泛光和色调映射完成后，SMAA 根据邻域边缘形状做混合。日志中的 `msaa=4` 和 `smaa=1` 表示两个阶段都开启。该原生模式没有使用历史帧，细于像素的发丝和快速移动的高光仍可能闪动。

## 霓虹灯与体积雾

三人舞使用玫红和冰蓝灯，独舞使用紫色和薄荷绿。四束窄光沿椭圆轨迹反向旋转，两盏宽角侧灯覆盖人物和地面。独舞的照明目标跟随角色位置。角色着色按局部入射光的色相调整明暗面和轮廓，DXR 倒影也计算同一组灯的照明。按空格暂停再按 F，可以单独查看雾散射的影响。灯具自发光、舞台投影、人物轮廓光和 Bloom 独立于这个开关。

播放器默认打开 `halfResolutionFog`。每个 2×2 像素块从全尺寸深度取一个可见表面点，按灯光和阴影计算散射与透射率。合成时比较线性深度，降低跨越人物轮廓的相邻样本权重。找不到同一深度的样本时保留原色，因此极细边缘可能少一层雾。该设置只缩小雾的计算网格，光栅、光追、深度和输出尺寸不变。日志中的 `fog_integrate` 和 `fog_resolve` 记录这两次绘制。

`--fog` 设置每世界单位的消光系数，默认值为 `0.016`，允许范围为 0 至 0.1。可从以下命令开始调整。

```powershell
& ./out/build/mingw-debug/shinkou_mmd_live.exe --mute --start 65.6 --fog 0.016
& ./out/build/mingw-debug/shinkou_mmd_live.exe --mute --wide --fog 0.025
```

开启 DXR 后，舞台侧翼的发光板、幕布和其他可追踪几何会影响人物的漫反射。用 `--no-indirect` 可保留镜面反射并关闭漫反射探针。硬件光追不可用时仍可使用聚光灯阴影。普通游戏场景若提供辐照度贴图，动漫着色器也会采样该贴图。

其他使用前向渲染的场景可设置 `view.fog = {.016f, seconds}`，并把该视图传给 `build_world`。普通视图的初始密度为零。新增的 `RenderView` 字段会影响 C++ 结构布局，使用该结构的模块需要一起重新编译。GPU 的 `SceneFrameData` 沿用原有大小。

`engine/shaders/VolumetricFog.hlsli` 使用局部单次散射近似。视线从可见表面截到相机，先与灯光范围求交。点光源使用带有限半径的反平方衰减积分，聚光灯在裁剪区间内取 8 个样本。世界空间噪声按播放时间变化，跳转和暂停时可复现。计算在 HDR 合成和 Bloom 前完成，无需硬件光追。重叠体积的消光取最大值。六盏聚光灯与主平行光共用一张阴影图，每两个雾样本共用一次光源到雾的遮挡查询。灯光不会直接照亮背向光源的动漫表面。采样间隔较大的位置仍可能出现分层，点光源未接入阴影。当前实现仅覆盖前向着色的可见表面，不覆盖单独绘制的天空。

## 接入引擎

通用光追配置、性能代价和边界见 [运行时图形设置](../rendering/GraphicsSettings.md#dx12-与-vulkan-实时硬件光追)。日志中的 `size`、`scene`、`dxr_size` 分别记录输出、内部光栅化和光追尺寸。`transfer=gpu-shared` 表示使用 GPU 共享纹理，`cpu-copy` 表示整图回读。可以用末帧主射线计数复核，1080p 和 1440p 应分别为 2,073,600 和 3,686,400。反射和可见性射线数量由命中材质和视角决定。

- `engine/extensions/mmd/include/shinkou/mmd/` 中的 `Pmx.h`、`Motion.h` 和 `Camera.h` 提供模型、动作与镜头接口。每个角色使用独立的 `MotionPlayer`。模型须在播放器整个生命周期内保持有效，按秒采样时输出模型空间顶点。Windows 使用 CP932 解码 VMD 名称，其他平台需有相应的 iconv 支持才能正确还原日文名称。
- `engine/extensions/mmd/sample/` 使用 Win32 窗口和 WIC 贴图解码。动作、表情、IK、BDEF/SDEF/QDEF 蒙皮与法线更新在 CPU 上执行。GPU 通过引擎渲染管线绘制角色和舞台，计算动态阴影、4 倍 MSAA、五级 Bloom 和 SMAA。
- 示例显式链接 `shinkou_anime_pipeline`，通过 `shinkou::anime::create_material` 组装角色材质。实现位于 [AnimePipeline.cpp](../../engine/extensions/anime/AnimePipeline.cpp) 和 [AnimeForward.hlsl](../../engine/extensions/anime/AnimeForward.hlsl)。脸部方向、五官、皮肤、发丝、衣料、金属和描边规则都由扩展维护。舞台仍用内置 PBR。光追命中共用物理光照模型，面部和五官的间接光权重由扩展提供，描边壳不投射阴影也不参与光追。
- Windows 构建示例时会带上扩展。独立项目可启用 `SHINKOU_BUILD_ANIME_PIPELINE=ON` 并链接该目标，引入 `<shinkou/anime/AnimePipeline.h>`。旧的 `render::SurfaceShading`、`render::AnimeFaceBinding` 和 `render::AnimeFacePose` 已迁至 `shinkou::anime`。更新时需一起重编引擎、着色器和依赖模块。
- 当前范围是 PMX/VMD。尚未支持 PMD/VPD。UV 与材质变形、原版 Toon 和球面贴图的复现仍有限，透明材质目前以透明度裁剪为主。播放器仅在 Windows 上实测。PMX 模型数据布局已变，使用旧头文件编译的模块需要一起重新构建。

## 画面参考

[《原神》GDC 分享](https://www.youtube.com/watch?v=-JFyAdI_rO8)介绍了动画风格与场景设计。[《崩坏：星穹铁道》社区 NPR 着色器文档](https://srshader.stalomeow.com/)是独立开发者的实现资料。[《明日方舟：终末地》团队访谈](https://www.gcores.com/articles/192321)讨论了明暗关系、颜色和材质区分。这里的着色器在 Shinkou 中独立实现。
