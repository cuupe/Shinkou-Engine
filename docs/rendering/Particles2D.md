# 2D 粒子

`ParticleEmitter2DComponent` 是局部空间的 CPU 粒子组件，随对象及其父级变换。默认持续发射点状粒子，保留原来的随机速度、重力、线性缩放和淡出。已有的 `burst`、`reset`、`particles` 和场景字段可继续使用。扩展了粒子运行时结构，依赖头文件的原生模块需要重新编译。

## 环形火花

```cpp
#include "shinkou/components/SpriteComponents.h"

using namespace shinkou;
using namespace shinkou::components;

void sparks(World &world, render::ResourceHandle atlasMaterial) {
    using E = ParticleEmitter2DComponent;
    auto *p = world.create_object("sparks").add_component<E>();
    p->sprite.style.material = atlasMaterial;
    p->sprite.style.columns = 4;
    p->sprite.size = {.15f, .08f};
    p->frameCount = 4;
    p->frameMode = E::Frames::Lifetime;
    p->emission = E::Emission::Burst;
    p->burstCount = 64;
    p->shape = E::Shape::Ring;
    p->radius = .08f;
    p->velocity = {};
    p->spread = .1f;
    p->radialSpeed = 3;
    p->speedVariation = .3f;
    p->lifetime = .8f;
    p->lifetimeVariation = .2f;
    p->gravity = {0, -4};
    p->drag = .5f;
    p->alignToVelocity = true;
    p->set_scale_curve({{0, .2f}, {.1f, 1}, {1, .1f}});
    p->set_color_curve({{0, 1, 1, .6f}, {1, 1, .1f, 0}});
    p->set_opacity_curve({{0, 1}, {.6f, 1}, {1, 0}});
    p->restart();
}
```

正常游戏循环由 `World::update(dt)` 前进一次。单独预览及预热可以调用 `simulate(dt)`，避免同一帧重复更新。用 [2D 组件接入说明](../runtime/ComponentDevelopment.md) 中的 `SpriteBatch` 提取并提交，精灵材质、图集、相机、遮罩、层级和像素对齐均沿用普通精灵流程。

## 发射时钟与生命周期

| 设置或调用 | 作用 |
| --- | --- |
| `Continuous` | 按每秒 `rate` 连续发射，保留跨帧小数，按帧内出生时刻计算年龄 |
| `Burst` | 在启动延迟结束及每个新循环开始时发射 `burstCount` 个 |
| `Combined` | 合并连续和突发事件，同一时间先排突发粒子 |
| `startDelay`、`duration`、`loop` | 首次启动等待一次。正时长可选择循环，到期不循环会关闭发射。零时长让连续模式无限运行，突发只在开始时触发一次 |
| `burst(count)` | 手工立即生成，独立于发射时钟，即使在暂停或停止时也能调用 |
| `pause()`、`resume()` | 冻结或恢复模拟和发射时钟，冻结期间仍然绘制 |
| `stop()`、`stop(true)` | 退出暂停并停止发射，默认等待存量粒子自然消亡，传 true 立即清空并重置时钟 |
| `reset()`、`restart()` | 清空粒子，重置随机序列、延迟和时钟。前者保持当前开关，后者解除暂停并启用发射 |
| `finished()` | 发射已关闭且没有存活粒子 |

`capacity` 限制粒子数，硬上限为 1,048,576。更新先稳定移除过期粒子，再保留当前帧可容纳的最新出生事件，按时间顺序生成。超额事件直接丢弃，长帧不会遍历所有错过的循环。满载时分帧方式可能影响保留下来的粒子及随机序列。负数和非有限时间步被忽略。非法寿命、加速度或阻力使模拟重置。曲线、方向和速度的可选随机通道由 `seed` 与出生序号决定，不占用原有速度的随机序列。

## 形状、运动和碰撞

- `origin` 是局部发射中心。`Point` 为定点，`Box` 使用完整边长 `shapeSize`，`Line` 从中心沿该向量向两侧各延伸一半。`Disk` 按面积均匀采样，`Ring` 沿圆周均匀采样，两者使用 `radius`。
- 初速度由 `velocity`、各轴随机偏差 `spread` 和径向速度 `radialSpeed` 叠加。`coneDegrees` 指整个随机旋转范围，`speedVariation`、`lifetimeVariation` 和 `sizeVariation` 在 [0, 1] 内指定相对随机幅度。
- `gravity + wind` 是局部加速度。`drag` 单位为每秒，常加速度和线性阻力使用解析积分。`apply_impulse` 给当前存活粒子施加一次速度增量。`radialForce` 正值向外，`tangentialForce` 正值逆时针，均以 `forceCenter` 为中心。`forceRadius` 为正时线性衰减到边界，为零时不限范围。
- 设置 `boundsMin`、`boundsMax` 和 `collisionRadius` 后，`Collision::Bounce` 根据 `restitution` 和 `friction` 反弹，`Clamp` 将法线速度归零，`Kill` 移除越界粒子。非法矩形会停用碰撞。边界为局部轴对齐矩形，粒子间及场景刚体间不做碰撞。
- 反弹按一步的直线位移计算，可跨越多面墙。局部力场在每步起点求值，大步长下弯曲路径可能在帧内越界又返回。精确复现此类运动时使用固定小步长。

## 曲线与图集

`set_scale_curve` 和 `set_opacity_curve` 接收 `(时间, 倍率)`，`set_color_curve` 接收 `(时间, R, G, B)`。时间按单粒子寿命归一化到 [0, 1]，必须严格递增，每条曲线最多 64 个键。键间线性插值，首末之外保持端点值。尺寸和 RGB 倍率范围是 [0, 10000]，透明度倍率为 [0, 1]。非法修改保留原曲线。清空曲线会恢复 `endScale`、`endOpacity` 和原精灵色。

`rotationDegrees` 是初始角，`spinDegrees` 是每秒旋转角。`rotationSpread` 和 `spinSpread` 设定各自正负偏差。`alignToVelocity` 额外使局部 +X 朝向速度。旋转围绕 `sprite.pivot` 发生在父级变换之前。

`frameCount = 0` 沿用对象上的 `SpriteAnimationComponent` 或 `sprite.frame`。正数从 `sprite.frame` 开始连续取帧，末尾限制在图集内。`Lifetime` 按寿命播放，`Once`、`Loop`、`PingPong` 使用 `framesPerSecond` 单次、循环或往返播放。`randomStartFrame` 为出生粒子设置固定随机起帧。

场景保存反射配置、曲线和 `materialAsset`。存量粒子、随机进度、时钟、`liveCount` 和 GPU 句柄不落盘。加载后需重新绑定 `sprite.style.material`。旧文档缺少的新字段使用默认值。

## 验证和计时

构建 `shinkou_sprite_components_tests`。默认运行组件、场景往返与 Null 渲染图测试。传 `dx11` 验证透明排序和旋转粒子的实际像素。传 `--benchmark` 测量 10 万可见粒子，预热 10 帧后取 101 帧的中位数和第 95 百分位。默认组和附加力场、阻力、碰撞、曲线、旋转的效果组分别报告 CPU 模拟与批次提取时间。测试不含上传、渲染图执行和 GPU 绘制。

以下 PowerShell 示例使用已启用 `SHINKOU_BUILD_TESTS` 和 `BUILD_TESTING` 的单配置 Windows 构建目录。组件子目录中的 CTest 默认运行 Null，离屏 DX11 需要系统能创建 D3D11 设备。

```powershell
$build = "out/build/components-release"
cmake --build $build --target shinkou_sprite_components_tests
ctest --test-dir $build -R '^shinkou_sprite_components_tests$' --output-on-failure
& "$build/shinkou_components/shinkou_sprite_components_tests.exe" dx11
& "$build/shinkou_components/shinkou_sprite_components_tests.exe" --benchmark
```
