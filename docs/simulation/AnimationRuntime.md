# 动画运行时

现有 C++17 接口、左手系、列向量、列主序矩阵及按父级在前排列的骨架继续使用。动画系统负责输出局部姿态、模型空间姿态、事件、根运动和蒙皮数据。图形后端、着色器和命令提交归渲染系统。编辑器只调整动画导入与姿态消费。所有模块都应可在无图形设备的环境中计算。

## 接入和兼容

本轮保留了 `Animation.h` 中的 `Skeleton`、`Pose`、`AnimationClip`、`Animator`、`blend`、`build_skin_matrices` 和 `AnimationSystem` 等源代码入口。新增数据改变了部分 C++ 类型的布局，应用、插件与引擎发布时需用同一版本头文件重编。不要持久化对象的原始内存。新增运行时源码需在 `engine/src/Sources.cmake` 登记。纯动画代码只依赖标准库与引擎数学头文件。接入 World 使用 `AnimationEcs.h`，异步页缓存使用 `AnimationPageCache.h` 与引擎任务系统。

### 自包含动画资产

[AnimationAsset.h](../../engine/include/shinkou/animation/AnimationAsset.h) 提供三类原生资源。骨架、Avatar 和动作可分别读写，也可合并发布。

| 内容 | 读写接口 | 所需输入 |
| --- | --- | --- |
| 骨架 `.skel` | `write_skeleton`、`read_skeleton` | 保存层级、名称、绑定姿态、逆绑定矩阵 |
| Avatar 二进制档案 | `write_avatar`、`read_avatar` | 绑定同一骨架签名，包含类型、格式声明、手工覆盖、参考旋转和限位 |
| 动作 `.sanm` v2 | `write_animation`、`read_animation` | 内嵌骨架与档案，按时间分页，保留事件和浮点曲线 |
| 动作 `.sanm` v1 | `bake_animation`、`AnimationStream::open(input, rig)` | 宿主另外提供原骨架 |

格式适配器向 `AnimationSource` 提供共享只读骨架、片段和档案。纯轨道导入保留键与切线。需要原生求解时，提供独立的 `sample` 回调，在扩展仍可用时调用 `import`。导入成功后的 `AnimationAsset` 仅含原生数据，源对象和扩展可以释放。采样默认 60 Hz，时刻为整数采样序号除以采样率，末尾保留精确片长。支持 1 至 240 Hz、最多 3600 秒、3200 万次关节采样、192 MiB 的变换键预算。格式特有的网格变形需另行处理。

```cpp
using namespace shinkou::animation;
auto resource = AnimationResource::load(input);
Animator actor;
if (!actor.bind_resource(resource))
    return false;
actor.set_root_motion(0, {true, false, true, RootRotation::Yaw});
actor.update(1.f / 60);
const auto &pose = actor.pose();
```

`AnimationResource::publish` 接收已经导入的资产。资源发布后可由多个 `Animator` 或 `AnimationEcsSystem::bind_resource` 持有。每个实例独立维护游标、姿态和事件。调用 `release()` 解除绑定并保留姿态与游标容量，重新绑定从零时刻开始。ECS 移除角色后由系统回收实例。已有的裸指针接口仍要求调用方保证对象生命周期。

只需流式播放时用 `AnimationStream::open(input)` 或 `AnimationPageCache::open(std::move(input))` 读取 v2，保持流或缓存存活。编辑时 `read_take` 按页重组，通过左闭右开区间去重，最后一页包含片尾。编辑器对整段读取设置 256 MiB 预算。无法识别的版本、不匹配的签名与损坏的数据会使读取失败，原目标对象保持不变。

### 数据准备

1. 构建父节点在前的 `Skeleton`，根的父索引用 `InvalidBone`。允许多根。上限 65,535 根，可用索引为 0 到 65,534。提供等长的逆绑定矩阵，纯节点动画可填单位矩阵。省略整组绑定姿态时使用单位 TRS。
2. 每个片段按骨架索引分配轨道，片长以秒计。键时间必须在片段内、有限、严格递增。位置、旋转、缩放都可以缺省。缺省回到相应的局部绑定值，直接切片不会继承前一段的残留通道。以前依赖这种残留来叠加动作的代码应改用 `blend_layers`。零时长静态姿态可采样。
3. 可在导入结束时先调用 `valid_for`，再调用 `compact_constant_keys`。压缩仅折叠完全相等的阶梯和线性连续值，不改变事件、片长和样条。近似相等的值不做有损简化。每个三次样条键配一对以秒为单位的入、出导数。四元数样条按分量 Hermite 插值后归一化，导数不归一化。线性旋转走最短弧，近角度单位键采用归一化线性插值。浮点曲线通过 `sample_curve` 独立读取。
4. 绑定后共享的骨架、片段和状态机由宿主持有，使用期间必须不可变、地址稳定。热重载时先建立新数据并重新绑定所有使用者，旧片段需存活到过渡结束。姿态、游标和事件属于实例。直接调用 `AnimationClip::sample` 会完整校验输入，高频循环优先绑定 `Animator` 或 `BlendSpace`。它们在绑定时校验，顺序播放先看相邻区间，跳帧用二分查找。
5. 骨骼局部矩阵采用 T × R × S，模型空间为父模型矩阵乘局部矩阵。手动编辑 `Pose::local` 后调用 `update_model_matrices`。模型空间保留旋转与非均匀缩放产生的剪切。零四元数、非有限绑定数据和错误层级会被拒绝。局部有限值并不能保证超大缩放在多层连乘后仍能以 float 表示。

### 播放、动作与游戏逻辑

以下示例假定 `rig`、`idle`、`run`、`graph` 都由游戏持有，角色沿用索引 0 的根骨骼。配置可在资源载入时创建，多名角色共享。

```cpp
using namespace shinkou::animation;
graph.parameters = {{"speed", ParameterType::Float}};
graph.states = {{"idle", &idle}, {"run", &run}};
graph.transitions = {
    {0, 1, {{0, ConditionOp::Greater, 0.15f}}, 0.20f},
    {1, 0, {{0, ConditionOp::Less, 0.10f}}, 0.18f}
};
AnimationController driver;
if (!driver.bind(rig, graph) || !driver.set_root_motion(0))
    return false;
driver.set_float(0, speed);
driver.update(deltaSeconds);
const auto &animation = driver.animator();
const auto &delta = animation.root_motion();
const auto &pose = animation.pose();
```

- `AnimationController.h` 支持 Float、Bool、Trigger。过渡条件取交集。优先级较高的过渡先选，同级时当前状态优先于 AnyState，之后按声明顺序。每步最多切换一次，只有胜出的过渡消耗触发器。退出时间是归一化相位，跨越标记的那一步末尾切换，保留源片段该步的事件和位移。可设置从不打断、仅高优先级打断或允许打断。
- `Animator::cross_fade` 同时推进源与目标。再次中断时冻结当前合成姿态，避免叠加无限层过渡。普通 Animator 首次过渡可能扩展临时缓冲，Controller 在绑定时预分配。过渡时间按经过的秒数计算，暂停冻结过渡。速度为零仍可淡入静止姿态。过渡期间采集目标片段的事件，跨越淡入结束点时，根运动按淡入区间的平均权重混合，再合成目标片段剩余位移，长步长遇到非线性轨迹会有近似误差。
- `advance(dt)` 更新时钟、根运动与事件，`evaluate()` 在需要时计算姿态。`update(dt)` 合并两步并跳过不变的姿态。支持带符号的步长与速度。内部时钟用 double，外部键与姿态使用 float。显式 seek、stop 和换片会清空瞬时输出，不补发跳过的事件。
- 事件按时间升序保存，同一时间可以有多个事件。排除离开点并包含到达点，正向回绕时另进入零点，反向越过零点时进入片尾。往返转向只触发一次。每步最多保留前 32 条，检查 `events_overflowed()`。事件视图到下一次推进或重绑定前有效。逻辑要逐步读取，尤其是多次固定步长推进时。
- 根运动仅对无父骨骼生效，默认将姿态中的根平移和旋转恢复为绑定值。输出是上一步根坐标系内的刚体增量，不含缩放。跨圈按刚体变换乘幂合成。超大位移溢出 float 时返回单位增量。应用位移时先乘角色缩放，再按角色当前朝向旋转，旋转增量右乘。自行消费时关闭 ECS 自动写回，避免移动两次。

- `RootMotionChannels` 在提取前选择根的平移轴。旋转可选 `Full`、`Yaw`、`None`。偏航相对于绑定旋转绕 Y 轴提取。使用水平位移与偏航时，垂直位移和倾斜保留在姿态中。脚部目标、地面查询和角色移动策略由上层提供。

### Avatar 与动作复用

[Avatar.h](../../engine/include/shinkou/animation/Avatar.h) 提供可复用的人形与通用骨架映射。编辑流程见[动画窗口](../editor/AnimationWorkspace.md)。

- `Avatar::detect` 优先使用手工覆盖、文件中声明的人形表，随后匹配标准名、别名和父子链。55 个槽位中 15 个必需。支持带命名空间的 FBX、Mixamo、Biped、常见日文骨名。[可选 VRM 读取器](../Architecture.md#可选动作格式)处理 VRM 0.x 与 1.0 的拇指差异和 VRMA 的 `VRMC_vrm_animation`。两个已知标志关节之间仅缺一节时可补全前臂、小腿或脊柱。无法消歧时保留未映射状态。检查 `AvatarJoint::evidence` 与 `missingRequired`。
- 缺少至少八个必需槽位时，形体推断会寻找唯一的髋部三分支、上身三分支和成对的四肢。使用引擎 +X 向右的约定，显式的大腿左右标记优先。匿名骨架的朝向、额外分支和扭转骨可能导致无法自动识别。重复候选会保留为缺失。置信度 100、90、75、60 分别对应手动或声明、名称、层级、形体，只用于表示依据的优先级。
- 人形档案的 `reference` 可提供按骨架顺序排列的单位局部四元数。重定向使用校准姿态建立方向与尺度。目标四肢的共线辅助骨分摊轴向扭转，镜像链跳过该分摊。目标 `limits` 在绑定姿态的局部 XYZ 角度空间内约束结果。
- `AvatarTransfer::bind` 借用两套不可变骨架，必须保证它们在转换期间有效。通过头、髋和左右大腿建立身体坐标系，按双腿长度比缩放髋位移。旋转使用模型空间的绑定姿势差，处理镜像父级、额外扭转骨和四肢 A/T 姿势差。未参与扭转和限位的未映射关节保留局部参考姿态。通用模式用唯一规范名和手工配对构建 `RetargetMap`。不假定非人形角色有髋和四肢。
- 实时使用时每个播放器独立调用一次 `scratch.resize(sourceRig, targetRig)` 和 `output.resize(targetRig.bone_count())`。源姿态需有最新的模型矩阵。每次 `transfer.apply(sourcePose, output, scratch)` 复用缓冲，输入输出必须分离。两套骨架的层级遍历成本随骨骼数线性增长。
- `transfer.bake(clip, output)` 默认按 60 Hz 重新采样并保留末端点，复制事件和浮点曲线。最高 240 Hz、片长 3600 秒、最多 300 万个关节采样点。重采样不能保证保留原曲线在任意时刻的精确形状。带回调的重载允许使用原生求解后的源姿态，并在记录目标键前校正接触。
- `solve_chain_ik` 在模型空间中使用 CCD，支持相对绑定姿势的 XYZ 弧度限位，链长与迭代各限制在 128 以内。返回值表示输入是否可求解，`IkResult::reached` 和 `error` 表示是否到达以及剩余距离。常规双骨链可用 `solve_two_bone_ik`。
- `AnimationClip::sample_local` 只查询指定关节。`edit_key` 保持关键帧时间顺序及三次样条的键与切线配对。`AnimationStream::read_take` 可恢复单页与多页 SANM 的原始键和导数。

### 脚部接触与姿态采样

[FootPlantSolver](../../engine/include/shinkou/animation/FootPlant.h) 在绑定时读取两套人形档案，保存静止姿势的髋至头方向、左右脚踝高度和腿长。实时使用时先计算原始 FK 与重定向，再调用 `solver.apply(source, target, seconds, state, settings)`。每个角色单独持有 `FootPlantState`，无需逐帧分配。两套骨架须在绑定期间保持有效，两个姿态必须分离且模型矩阵已更新。每次传入本帧未校正的目标姿态，避免反馈漂移。

- 自动检测以源角色每条腿的长度为单位。默认进入阈值为脚踝距参考高度 3.5% 腿长、速度每秒 20% 腿长，退出阈值放宽至 1.65 倍。权重过渡 65 毫秒，倒放、倒退跳转或时间间隔大于 250 毫秒时重新建立锚点。更换片段或角色时调用 `state.reset()`。
- 可通过 `settings.contact` 对左右脚分别指定 Detect、Plant 或 Release。锚点固定在目标模型空间，`groundOffset` 以目标模型单位调节支撑高度。为保持双脚可达，髋部最多下降较短腿长的 8%。观察 `feet[i].error` 判断残差。没有地形射线查询、脚掌斜坡倾角或运动平台世界坐标跟随。
- 求解保留膝间辅助骨的局部旋转和脚踝绝对朝向。大腿到脚踝父级之间要求非零均匀缩放，拒绝退化腿段。允许腿链上方的镜像变换。极小段的判定按两段总长的百万分之一计算。
- `AvatarTransfer::bake` 的可选 `PoseSampler` 返回的指针借用到下次采样，返回空指针会终止。可选 `PoseFilter` 在写入关键帧前处理当前目标姿态。回调失败时不发布半成品。MMD 的 `capture_sampler()` 使用独立求解状态，能在原播放器和 PMX 释放后顺序采样，避免持有舞台、网格或显卡资源。

在 Windows x64、MinGW GCC 15.2、Release、单线程下，用 64 个角色、每个 96 骨骼和 180 帧跑三次独立基准。包含源姿态矩阵更新时，普通重定向中位数约为每秒 9.94 万姿态，启用双脚接触后约为 6.89 万姿态。运行 `engine/benchmarks/animation` 的 `shinkou_animation_benchmarks` 可复测，结果不含渲染或文件导入。

### 骨骼蒙版和动作层

使用 `AnimationLayers.h` 将一个或多个动作层绑定给 `Animator` 或 `AnimationController`。下面的函数为已绑定基础动作的角色添加上身覆盖，保留腿部行走。传入的片段必须已按目标骨架的索引与绑定姿态制作。异骨架输入先用 `AvatarTransfer` 重定向。片段本身不携带源骨架，不能只靠轨道数判断兼容。

```cpp
#include "shinkou/animation/AnimationLayers.h"

using namespace shinkou::animation;
bool overlay(Animator &player, const Avatar &avatar,
             std::shared_ptr<const AnimationClip> wave) {
    auto *rig = player.skeleton();
    MotionLayer layer;
    if (!rig || !player.clip() || !layer.mask.select(*rig, avatar, BodyRegion::Upper))
        return false;
    layer.clip = std::move(wave);
    layer.channels = {false, true, false};
    layer.envelope = {{0, 0}, {.15f, 1}, {.85f, 1}, {1, 0}};
    auto plan = AnimationLayers::compile(*rig, {layer});
    return plan && player.set_layers(plan) && player.set_layer_weight(0, .8f);
}
```

- `AvatarMask` 空数组表示全身。用 `weights.assign(rig.bone_count(), 0)` 清空，再用 `paint(rig, joint, .6f, true)` 给整条分支赋权。末项为 `false` 时只写指定关节。人形预设按 Avatar 槽位选分支，包含中间辅助骨。上身从脊柱开始，下身包含髋与双腿分支，根骨不会因下身预设自动选中。
- 最多 32 层依次合成。覆盖在前一结果和采样值间插值。叠加使用局部位置、缩放差和相对旋转，基准为绑定姿态，`firstFrame` 可换成动作首帧。位置、旋转、缩放可分别关闭。所有参与片段都没有键的通道保持下层值。每层有效权重为实例权重、蒙版和 `envelope` 的乘积。乘数键按基础片段归一化时间严格递增，首尾之外保持端值。时间、键值和权重均在 0 到 1 之间。
- 默认与基础片段同步相位。`syncPhase = false` 用基础片段当前秒数除以来源时长，混合空间采用加权时长。相位乘 `speed` 后加以周期计的 `offset`，再执行单次截断、循环或往返。基础片段换片、循环或跳转也会改变层时钟。事件、标量曲线和运行时根运动提取归基础片段。若要求烘焙后根轨道不变，请从蒙版排除根骨或关闭相关通道。
- `clip` 和 `space` 二选一。混合空间沿用下节的点和三角形，由 `set_layer_parameter(index, {x, y})` 控制。计划共享只读片段或空间，空间借用的骨架和采样片段须在使用期间存活且不可修改。编译时跳过静音层、全零乘数和零权重关节。每个实例有独立的权重、参数和游标。只调整权重或参数无需重新编译，下次求值时生效，常驻片段暂停时可用 `update(0)`。层叠加在基础过渡之后，最终只传播一次骨骼层级。中断过渡时保留叠层前的姿态，防止重复叠加。
- `set_layers(nullptr)` 移除计划。重新绑定骨架也会清空计划，直接换基础片段会保留。分页基础片段由 `AnimationPage::evaluate` 采样，附加层需常驻。编译失败返回空指针，绑定前应先检查，避免意外清空旧计划。
- `write_mask` 和 `read_mask` 读写 `.smask`，`write_layers` 和 `read_layers` 读写 `.smix`。文件使用骨架签名与校验值，载荷上限 32 MiB。分层文件内嵌各层片段、蒙版、通道、时钟和曲线，基础片段另存。参数混合空间只在运行时绑定。`bake_layers` 使用计划默认权重和参数离线采样，默认 60 Hz，保留事件、标量曲线和未参与混合的原始通道及切线。受影响通道以采样键近似，中间时刻和阶跃边缘可能与实时混合有差异。

### 混合、重定向与约束

- `AnimationBlendSpace.h` 的一维点按横坐标排序，二维点使用显式三角形，顺逆时针均可。域外投影到最近边，重叠时采用首个覆盖三角形。令每个实例持有 `BlendSpaceCursors cursors(rig.bone_count())` 和预分配 Pose，调用 `space.sample({speed, direction}, phase, pose, cursors)`。使用共同的 0 到 1 相位，至多混合三个片段，旋转以最大权重样本为半球基准。循环相位、事件和根运动由控制播放的宿主管理。
- `subtree_mask` 生成骨骼子树遮罩。`blend_layers` 按数组顺序处理覆盖层和叠加层，最后只传播一次层级。叠加层用局部位置和缩放差，以及相对参考姿态的局部旋转，默认参考绑定姿态。输出可与基础姿态相同。遮罩和权重限制在 0 到 1。
- [Kinematics.h](../../engine/include/shinkou/animation/Kinematics.h) 支持最长 128 节的 FABRIK 链。使用当前模型空间矩阵，目标超出可达范围时查看 `IkResult::reached` 和误差。零长度链节、非法层级或不可逆父变换返回失败。`solve_ik_goals` 最多接收 32 个目标与 16 次正反向交替迭代，使用独立预分配的临时姿态。权重在输入末端与目标间插值一次。共享关节的目标可能互相冲突，返回的是同一最终姿态下各末端对加权目标的残差。
- `AnimationRig.h` 的 `RetargetMap` 按唯一名称或显式目标到源索引表绑定。按父级绑定坐标系转移位移与旋转差，保留目标绑定缩放。支持平移比例和未映射骨骼，源和输出须分离。需要人体语义时使用上文的 Avatar 接口。
- `solve_two_bone_ik` 使用模型空间目标和弯曲提示点，要求直属三关节链、链根均匀非零缩放、上级线性变换可逆。超出范围时限制在可达距离。位置长度使用尺度相关判定，方向近平行时选取稳定的垂直方向。`aim_at` 调整局部轴朝向。两者应使用最新模型矩阵并在蒙皮之前调用。


### 批量调度和 ECS

普通列表使用 `AnimationSystem::reserve` 和 `add`。注册表只保存借用指针，播放器移动或销毁之前必须移除。登记、查找和移除平均常数时间，移除会用尾元素填空，迭代次序可能改变。同步调用 `update_parallel(jobs, dt, grain)` 时不要改动集合。独立角色可共享资源，不能共享可写姿态。小批量可直接 `update`。使用 `set_interval(actor, 4, i % 4)` 将角色分成四组交错计算。间隔 0 仅推进逻辑。重新可见的第一帧可显式 `evaluate()`。

World 接入示例假定角色已经使用 ECS 存储，动作控制器已经绑定。每个 World 注册一次系统。普通 GameObject 可以直接作为输出挂点。

```cpp
auto &system = world.add_ecs_system<shinkou::animation::AnimationEcsSystem>(true, 32);
system.reserve(characterCount);
const auto id = actor.ecs_entity();
if (!system.bind(id, std::move(driver)))
    return false;
auto &policy = world.ecs().get<shinkou::animation::AnimationPlayback>(id);
policy.applyRootMotion = true;
policy.interval = 2;
policy.phase = 1;
system.bind_bone(id, handIndex, socket, shinkou::animation::BoneSpace::Model);
```

- 系统构造参数依次为是否在末尾统一刷新 World 变换、并行粒度。默认 false 和 32，粒度 0 串行。World 默认先刷新变换再执行 ECS 系统，同帧要用挂点世界矩阵时传 true 或在宿主统一 `refresh_transforms()`。任务系统只做每个角色独立的动画计算。对象访问、写回和变换刷新留在主线程。
- 既可以绑定 Animator，也可以绑定 AnimationController。`find` 和 `find_controller` 分别修改这两类驱动，`read` 统一读取姿态、事件和增量。返回值只借用到下一次绑定、解绑、预留或 World 更新。实体代际和槽位一起校验。只原地修改 AnimationPlayback 的公开控制字段。组件移除、实体销毁后，系统在后续更新回收槽位。禁用或层级不活跃时保留触发器并清除上帧瞬时输出。
- Local 目标应复制源骨骼的父空间。Model 目标应直接挂在角色下，无法分解为 TRS 的矩阵跳过写回。每个变换只安排一个写入者。没有对应 GameObject 的纯 ECS 实体由宿主读取根运动。无需为每根骨头创建 GameObject，也无需改动 ECS 存储或世界更新次序。

### 离线压缩

[AnimationOptimization.h](../../engine/include/shinkou/animation/AnimationOptimization.h) 的 `reduce_keys` 可独立设置位置、旋转弧度、缩放及标量曲线误差，零表示保留。默认保留根轨道，始终保留阶梯、三次样条和事件。以最多 256 个间隔为一块，在原始键时刻验证局部误差，报告移除键数和各通道最大误差。多关节链可能放大末端偏差，关键接触动作还需检查模型空间残差。编辑器保存不会自动调用有损压缩。

### 分段播放

使用 [AnimationStream.h](../../engine/include/shinkou/animation/AnimationStream.h) 的 `bake_animation(output, rig, clip, pageSeconds)`
向新的二进制流写入一个 SANM v1 片段。写入失败丢弃临时文件，成功关闭后再发布。格式为小端，保留分段边界两侧的键和原始导数。
元数据和每个编码页分别上限 32 MiB，每个片段最多 65,536 页、65,536 条浮点曲线。骨架映射与绑定姿态必须匹配。
校验和用于发现数据损坏。根轨道、时长、事件和曲线名常驻，其余骨骼轨道和曲线值按时间加载。

下面假定 `rig` 为 `std::shared_ptr<const Skeleton>`，`jobs` 是 World 使用的任务系统，`animations` 是已注册的 ECS 动画系统。
加载时读取目录，可在角色出现前请求首帧。

```cpp
using namespace shinkou::animation;
auto cache = AnimationPageCache::open(std::make_unique<std::ifstream>(path, std::ios::binary), rig);
if (!cache)
    return false;
cache->request(jobs, 0);
if (!animations.bind_stream(owner, cache))
    return false;
```

- ECS 在求值时取页，缺页时保留上次姿态和挂点，逻辑照常推进，批量求值结束后向 World 的任务系统请求缺页。首帧尚未到达时子骨骼使用绑定姿态。没有 World 任务系统时由宿主发起读页。需要首帧立即可见时，先等 `acquire(0)` 命中再绑定。
- 换片调用 `animations.cross_fade_stream(owner, next, seconds, startTime)`，两份缓存需共享同一骨架对象。正常淡入按各自的时间取两页。中断时需要当前混合姿态，瞬切需要目标页，缺页会返回 false，预取后可重试。不要直接给流式播放器换骨架或用 `set_clip` 替换时间线。常驻状态机仍用 `bind`。
- 每份 [AnimationPageCache](../../engine/include/shinkou/animation/AnimationPageCache.h) 独占一个可定位的输入流，保留最近解码的两页。共享指针可以延长页面寿命。每次只读一页，同页请求合并。先请求当前页，再按播放方向预取。`Busy` 表示别的页正在读取，可在下一帧重试。`Failed` 表示读取失败。`cancel()` 抑制在途结果发布并允许重试，保留已命中的页。热重载创建新缓存。
- 独立播放器先绑定 `cache->stream().timeline()`。每步调用 `advance(dt)`，随后用 `acquire(player.time())` 返回的页执行 `page->evaluate(player)`。有 `outgoing_clip()` 时还需按 `outgoing_time()` 取得旧页并作为第二个指针参数传入。切勿直接用 `update` 采样只有根轨道的时间线。手动管理生命周期时保持骨架和两份时间线有效。浮点曲线使用 `page->sample_curve`。
- 低层同步接口 `AnimationStream::open` 和 `load` 适合已有独立 I/O 调度的宿主。读取失败保留旧索引或旧页。应用仍需将烘焙接入自己的资源发布流程，并按角色规模安排预取和总内存预算。

### 资产与蒙皮交接

标准 PBR 支持计算蒙皮、CPU 回退、动态法线和前后帧运动矢量。按[渲染侧接入与验收说明](SkinningIntegration.md)绑定网格并提交最新姿态。

`Skinning.h` 将网格关节顺序独立于骨架顺序。每个 SkinJoint 保存骨骼索引与该网格的逆绑定矩阵，同一骨骼可出现在多套调色板内。`SkinBinding::bind` 校验、归一化并剔除零权重，支持每个顶点 1 至 8 个有效影响。count 为零表示未蒙皮的顶点，声明有影响却全零会拒绝。为每个角色预留与 joint_count 等长的 SkinMatrix 缓冲，`build_palette` 输出模型矩阵乘逆绑定矩阵的前三行，每关节三个 float4 共 48 字节，平移在各行 w 分量。旧 `build_skin_matrices` 仍按骨架顺序输出完整的列主序 Mat4。两种格式不可直接互换。

`skin_positions` 是 CPU 位置蒙皮接口，支持完全原地或互不重叠的输入输出。编辑器先在局部空间叠加形变，再蒙皮。刚体、骨骼和法线形变都会更新预览法线，缺失时可按几何生成。镜头变动复用本帧快照，旧快照不被覆盖。动态切线尚未接入。

- glTF/GLB 预览支持平移、旋转、缩放与位置与法线形变权重，支持 LINEAR、STEP、CUBICSPLINE。旋转和权重支持 float 或归一化 8/16 位整数。支持两组 JOINTS 与 WEIGHTS 属性，关节使用无符号字节或短整型，权重使用 float 或归一化无符号整数。换基作用于节点、位置、四元数、导数、形变和逆绑定矩阵。同一 mesh 的不同节点分别计算变换、蒙皮和形变权重。需要连续或带步长的 bufferView，不展开 sparse accessor、压缩网格、`EXT_mesh_gpu_instancing` 和外部扩展动画通道。
- 每套 glTF 预览的轨道、关键帧、导数及形变位置和法线数据共用 64 MiB 解码预算，关节表、顶点权重、临时数组与输入缓冲另计。最多展开 4,096 个实例、50 万个顶点和 100 万个三角形。每通道最多 65,536 个时间点，时长最多 3,600 秒。空元数据记录仍可显示，未支持的通道不会被标记为完整可播放。损坏、重复、越界或超预算数据返回加载错误。

- FBX 使用已有 ufbx 将常规继承的 TRS 栈按约 60 Hz 采样，保留起始时间偏移，支持刚性节点以及单个线性或刚性蒙皮变形器。每顶点 1 至 8 项，合并调色板最多 4,096 个关节条目。已转到世界空间的静态顶点先消去原几何变换，再应用关节绑定。当前预览预算为 64 个动画栈、4,096 个节点、500,000 个展开顶点、累计 1,000,000 个节点采样点，每栈不超过 120 秒、8 层、每层 4,096 个属性。超出范围、蒙皮网格多实例、双四元数、形变缓存、FBX 表情变形和约束等情形保留静态与元数据。离散重采样可能平滑非常短的动作或原始阶梯。

## 验证记录和复现

Windows x64、MinGW GCC 15.2、C++17、Debug 增量构建。核心构建关闭 VRM 与 MMD，运行 60 项无窗口测试。另一配置同时启用 VRM 和 MMD，关闭 ImGui，运行两项扩展测试。下表的图形后端结果来自此前的验收。原生管线的对照条件见[联合验收](SkinningIntegration.md#验收记录)。

| 检查入口 | 主要覆盖 | 结果 |
| --- | --- | --- |
| AnimationLayerTests.cpp | 分区权重、叠加与覆盖、时钟、混合空间、过渡中断、分页、烘焙、读写与 64 个并行实例 | 通过 |
| AnimationAssetTests.cpp | 自包含与旧版分页、损坏输入、无窗口预览、资源释放、128 个并行实例、压缩误差、矩阵对照 | 通过 |
| AnimationTests.cpp | 插值、事件、根运动、过渡、IK、重定向、蒙皮、文件读页、损坏页、异步取消、ECS 缺页保持与中断淡入 | 通过 |
| EditorModelPreviewSceneTests.cpp | 播放、暂停、跳转、相机、快照、蒙版层权重预览、动作源和烘焙路径 | 通过 |
| EditorGltfPreviewTests.cpp | glTF/GLB 共享网格多节点、插值、权重和形变、无效数据与取消 | 通过 |
| EditorModelPreviewTests.cpp | OBJ 回归、FBX 刚性动画和双关节权重、预算回退 | 通过 |
| AvatarTests.cpp | 编号骨架推断、参考旋转、扭转分配、限位、长链与多目标 IK | 通过 |
| EditorModelPreviewRendererTests.cpp | DX11、DX12、Vulkan 隐藏窗口预览、动画更新和读回 | 此前通过，本轮未运行 |

扩展构建的 `shinkou_mmd_cloth_tests <model.pmx> <motion.vmd> <output.sanm>` 可导出 0.8 秒的求解片段，按 60 Hz 对比首尾在内的 49 个姿态。`shinkou_vrm_tests <project> --export <motion.fbx> <a.vrm> <b.vrm> <c.vrm>` 将重定向结果写到测试项目根目录。用单独的测试目录保存输出。关闭扩展的 `shinkou_animation_asset_tests` 可接收多个原生文件路径，检查重新打开、编辑、烘焙、双向传递和矩阵有限性。三套 MMD 与三套 VRM 组合得到 30 对有方向的传递，每对抽查 25 个时刻，逐关节比较上身覆盖后的局部变换和基础动作保留的通道。这项检查不评估视觉自然度。

### 独立 CPU 基准

只在空闲时运行。以下单配置示例使用本机已有的 MinGW 工具链。独立目录不需要配置根工程或下载依赖。

```powershell
cmake -S engine/benchmarks/animation -B out/animation-bench -G "MinGW Makefiles" -DCMAKE_BUILD_TYPE=Release
cmake --build out/animation-bench --parallel 1
& ./out/animation-bench/shinkou_animation_benchmarks.exe
```

另建目录并给 CMake 传入 `-DSHINKOU_ANIMATION_SCALAR=ON` 可禁用姿态矩阵的显式 SSE2 路径。两组使用相同输入和校验值。线性通道的旋转误差设为 0.001 弧度时，基准动作额外移除 1,213 个键，四页文件从 145,212 字节降至 122,092 字节，原始键处最大角误差 0.00099946 弧度。

本次独立 Release 基准采用单线程、64 个角色，每个 96 根骨骼。片长 1 秒，每通道 61 个原始键，折叠 11,460 个重复键。分段文件 145,212 字节，共 4 页。蒙皮段独立使用 8,192 个顶点，每顶点四个影响。双层用例在子树 2 上使用覆盖层，子树 5 上使用相对首帧的叠加层，包含基础采样、层采样和层级计算。各段预热后计时 180 帧。加 `--quick` 可缩短至 8 帧。

每种实现运行三轮，表中为单线程每秒处理量的中位数。标量列使用可移植的姿态矩阵代码，编译器仍可能自动向量化。两列的基准校验输出一致。

| 工作负载 | SSE2 | 标量对照 |
| --- | ---: | ---: |
| 人形重定向含输入 FK，次 | 101,623 | 92,945 |
| 人形重定向含脚部锁定，次 | 76,598 | 66,212 |
| FABRIK 求解含姿态重置，次 | 213,429 | 183,125 |
| 缓存命中后的姿态求值，根骨骼 | 31,441,000 | 25,679,900 |
| 从内存解码动画页，页 | 20,112 | 18,548 |
| 每帧时钟、采样和层级求值，角色更新 | 291,597 | 223,112 |
| 每帧含两个蒙版动作层，角色更新 | 119,562 | 115,331 |
| 四帧错峰，角色更新 | 1,004,600 | 937,958 |
| 一维双片段混合及层级计算，根骨骼 | 16,452,400 | 15,413,400 |
| 通用重定向及层级计算，根骨骼 | 15,992,600 | 16,768,600 |
| 构建 3×4 调色板，关节 | 222,968,000 | 226,772,000 |
| CPU 位置蒙皮，顶点 | 125,147,000 | 116,174,000 |

错峰数据包含只推进逻辑的角色，内存解码不包含磁盘读取。每项独立测量，不能相加或推算整机帧率和旧版提速。发布前需固定机器与素材重复运行，记录中位数、尾帧、内存峰值和稳态分配。
