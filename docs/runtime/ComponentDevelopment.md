# 游戏组件开发计划

目标是让同一份游戏代码能在 `ObjectStorage::Regular` 和 `ObjectStorage::Ecs` 间切换。编辑属性由 GameObject 持有，纯 ECS 数据仍可直接由 chunk 系统处理。沿用已有渲染器、动画库和物理世界，组件层只消费公开接口。

| 阶段 | 开发项 | 验收方式 |
| --- | --- | --- |
| 1 | 统一注册、可复用的类型查询、生命周期和同帧变换刷新 | 按名添加、禁用、删除、换存储、混合父子层级和场景往返 |
| 2 | 骨骼动画、变换轨道和精灵序列帧 | 采样、暂停、循环边界、切换物体存储、资源解绑 |
| 3 | 3D 网格、材质和着色器绑定、灯光与场景提取 | 使用公开资源句柄和场景 API，检查失效资源、可见性、混合对象和销毁 |
| 4 | 2D 精灵、图集、瓦片、正交相机和批绘制 | 校验层序、裁剪、UV、变换、连续合批和提交 |
| 5 | 刚体、盒体、球体、胶囊体和物理材质 | 复用宿主的一次物理步进，验证动态回写、静态体、重建和清理 |
| 6 | 通用运动组件和原生 ECS 批处理 | 对照两条对象路径和纯 ECS 数据，测大批量更新和提取吞吐 |
| 7 | 集成测试、基准、使用示例与边界说明 | 独立目录构建并运行聚焦测试和已有回归，记录配置及限制 |

以上七个阶段为第一轮实现。组件的 GPU、动画和物理运行时资源不写入场景文档。渲染和物理的后端、求解器、原有着色器源文件及其构建规则由其他工作单独维护。

### 第二轮开发计划与边界

| 优先级 | 范围 | 进度与验收 |
| --- | --- | --- |
| P0 | 原生组件与 C# 脚本多实例 | 按类型开放，保留首次查询。检查按实例删除、回调中的增删、存储切换与句柄失效 |
| P0 | 属性与检查器 | 新增 Vec4、Color、Enum、ObjectRef、AssetRef 和单层 Array，检查错误值拒绝、枚举选项、资源拖放、撤销定位 |
| P0 | 场景与预制体 | 检查旧 JSON、前向引用、循环引用、重复实例、失效引用、错误回滚与 ECS 存储恢复 |
| P1 | 独立于渲染和物理的组件 | AudioListener、多路 AudioSource、LookAtConstraint，以及 Follow 目标、骨骼挂点、动画中间帧和 Tag 列表持久化 |
| 转入第三轮 | 输入、时间线和动画 | PlayerInput 复用输入动作映射。TimelinePlayer 定义轨道和事件顺序。AimIK 和 FootIK 在挂点发布前求解 |
| 等待对应模块接口稳定 | 渲染和物理 | 保留现有碰撞体单实例。多碰撞体、MeshCollider、布料、角色控制、环境体积和后处理不在此次改动范围 |

第二轮 P0 和 P1 已完成。Windows MinGW Debug、Release 的组件回归各通过 25 项，含 8 项组件专项测试。编辑器使用 Null 渲染器和模拟输入验证枚举选择、对象选择、资源拖放和组件移除。媒体交互测试开启了 miniaudio。C# 脚本测试在独立的 .NET Release 构建中通过，包括 32 个脚本连续 128 帧的组件快照分配检查。未测试 PhysX 或实际音频设备。

核心用例见 [组件查询与生命周期](../../engine/tests/components/ComponentMechanismTests.cpp)、[场景与预制体](../../engine/tests/components/PropertyDocumentTests.cpp)、[检查器撤销](../../engine/tests/editor/TransformInspectorTests.cpp) 和 [编辑器交互](../../engine/tests/editor/EditorPresentationTests.cpp)。

### 第三轮开发计划

| 组 | 交付内容 | 验收重点 |
| --- | --- | --- |
| 输入 | PlayerInput、InputReceiver | 复用现有动作映射，多人独立路由，按下、持续、释放、焦点丢失和禁用 |
| 时间线 | TimelinePlayer | 多轨资源、目标重绑定、循环和反向事件、随机定位、批量采样 |
| 骨骼 | IkRig、AimIK、FootIK | 使用动画库公开求解接口，挂点读取解算后的姿势，不依赖碰撞查询 |
| 变换 | ParentConstraint、Billboard | 目标切换、保持偏移、局部与世界变换、镜头选择、退化输入 |
| 游戏 UI | GameUI.RectTransform、Panel、LayoutGroup、Image、Button、Slider | 游戏标签页输入、裁剪、层级和 DPI，复用现有 UI 绘制列表 |
| 音频 | AudioReverbZone | 掩码分组、重叠区域、衰减和平滑，只写指定混响槽位 |
| 验证 | Regular、Ecs 及混合父子层级 | 场景往返、禁用与删除、专用微基准、两种构建配置的回归 |

### 第一轮验证记录

| 验收范围 | 结果 |
| --- | --- |
| Windows MinGW Debug 和 Release | 两种配置各通过 17 项测试，含 6 项组件测试和 11 项既有回归。另完成编辑器目标构建及示例语法检查 |
| 引擎模拟帧 | Simple 后端验证物理开关、单次步进、ECS 动态父物体与 Regular 子物体同步、销毁后回收 |
| 图形 | Null 后端检查 3D 场景提取、着色器工厂调用和 CPU 蒙皮顶点。DX11 无窗口测试在两种配置下都读回了预期的精灵覆盖像素 |
| 本轮未验证 | PhysX、DX12、Vulkan、GPU 蒙皮和完整游戏场景的端到端帧率 |

## 前两轮的 21 种扩展组件

引入 [GameComponents.h](../../engine/include/shinkou/components/GameComponents.h)，链接 `ShinkouEngine::Engine`。注册名后加 `Component` 就是 `shinkou::components` 中的 C++ 类名。原有 Transform、Camera、PrimitiveMesh、Tag、Lifetime、AudioSource 和游戏 UI 继续可用。

| 组 | 注册名 | 用法 |
| --- | --- | --- |
| 骨骼 | Animator | 共享动作资源或绑定状态机，支持根运动、事件、骨骼挂点和分帧求值 |
| 时间轨道 | TransformAnimation、SpriteAnimation | TRS 首尾帧与中间帧、序列帧图集，支持单次、循环、往返和反向 |
| 3D | MeshRenderer、SkinnedMesh、Light | 共享顶点及索引区间、蒙皮绑定、方向光、点光和聚光灯 |
| 表面 | Material、Shader | PBR 参数、纹理、透明裁切、双面、自定义片元程序和常量 |
| 2D | SpriteRenderer、Camera2D、Tilemap、ParticleEmitter2D | 正交视图、透明层序、遮罩、图集、镜像、像素对齐、可编辑瓦片、可复现粒子 |
| 物理 | RigidBody、BoxCollider、SphereCollider、CapsuleCollider、PhysicsMaterial | 静态、动态、运动学、复合形状、碰撞过滤、查询、摩擦与弹性 |
| 运动 | Motion、Follow、LookAtConstraint | 线加速度、阻尼、限速、局部角速度、世界偏移、半衰期跟随与转向 |
| 听者 | AudioListener | 按优先级选取启用中的听者，可从其他物体读取朝向 |

### 多实例与音频

原生自定义组件可在类的 public 区声明 `static constexpr bool allowMultiple = true;`。C# 脚本在具体类上加 `[AllowMultipleComponents]`。默认每个物体每个具体类型只能挂一个。Transform 必须保留。按注册名查询规则可用 `world.allows_multiple("AudioSource")`。同一 C++ 类型的不同注册别名共享实例序列。

```cpp
#include "shinkou/components/GameComponents.h"
#include "shinkou/audio/AudioSceneSystem.h"
using namespace shinkou;
using namespace shinkou::components;

void setup_audio(GameObject &player, GameObject &camera,
                 audio::AudioSceneSystem &scene, audio::AudioSystem &device) {
    auto *steps = player.add_component<AudioSourceComponent>();
    auto *voice = player.add_component<AudioSourceComponent>();
    steps->clipPath = "audio/steps.wav";
    voice->clipPath = "audio/voice.wav";
    steps->loop = true;
    auto &listener = player.get_or_add_component<AudioListenerComponent>();
    listener.priority = 10;
    listener.orientationTarget = {camera.id()};
    scene.play(player.world(), audio::AudioSourceId{voice->id()}, device);
    player.each_component<AudioSourceComponent>([](auto &s) { s.volume = .75f; });
}
```

`get_component<T>()`、`get_or_add_component<T>()` 和按物体 ID 播放都选取首个挂载实例，含停用实例。`get_components<T>()` 返回按挂载顺序排列的指针数组；逐帧优先使用不分配数组的 `each_component<T>(fn)`。遍历结束后用 `remove_component(id)` 或 `remove_component(*instance)` 移除指定实例。`remove_component<T>()` 仅移除首个。若需跨帧保存引用，请使用组件句柄。物体更新回调里新增的同物体组件从下次更新开始执行。

听者位置来自挂载物体，朝向目标无效时使用自身朝向。相同优先级选最早挂载的有效听者，缺少听者时沿用原相机回退。音频系统在同步时回收已移除实例的声音。相同资源可共用音频数据，播放进度和控制独立。编辑器的共用波形预览仍显示首个音源。

检查器为可重复的组件标注序号。点标题右侧的 × 可以移除对应实例，撤销会恢复原来的挂载顺序和属性。Tag 可以逐项增删改。其他数组使用下方的带类型文本。把项目资源从文件列表拖放到资源字段即可填写相对路径。在编辑器中重命名文件或目录时，场景中的资源字段、未打开的场景与预制体会跟随更新，覆盖项目相对路径和 `project://` 路径。其他协议由资源提供方处理。

### 属性和引用

| 属性 | 写法与约束 |
| --- | --- |
| Vec4、Color | 用 `builder.add` 绑定 `math::Vec4` 和 `shinkou::Color`，通道必须有限，允许 HDR 颜色 |
| Enum | `builder.add_enum("mode", &mode, {{0, "Once"}, {1, "Loop"}})`，仅接受声明的选项。动画模式兼容旧无符号整数 |
| ObjectRef | 运行时使用当前 World 的对象 ID，零值清空引用。文档保存对象顺序编号，恢复时重映射；数组中的引用也适用 |
| AssetRef | `builder.add_asset("asset", &asset)` 为原有字符串提供 URI 编辑与拖放。资源键由宿主解析，旧字符串可以读入 |
| Array | `builder.add_list("values", &values)` 支持同类型向量，整组校验后提交。自定义混合数组用 `PropertyArray`，不嵌套，最多 100,000 项 |

数组文本示例为 `[string "hero", string "local"]`。Animator 的 `sockets` 依次存放直接子物体引用和骨骼索引。TransformAnimation 的 `keys` 依次存放归一化时间和变换，时间严格递增且位于 0 与 1 之间。Tag 的列表不允许重复，场景继续沿用原标签字段。

LookAtConstraint 的 Spatial 模式把局部 +Z 轴指向目标，PlanarXY 模式把局部 +X 轴指向目标在父空间 XY 平面的投影。目标失效、重合或父矩阵不可逆时保持现有旋转。半衰期设为 0 可立即对齐。该组件只修改本地旋转，避免与其他旋转写入者共用。

### 混合层级

```cpp
#include "shinkou/components/GameComponents.h"
#include "shinkou/render/Renderer.h"
using namespace shinkou;
using namespace shinkou::components;

void setup(World &world) {
    auto &ship = world.create_object("Ship", ObjectStorage::Ecs);
    ship.add_component<MotionComponent>()->motion.velocity = {2, 0, 0};
    auto &lamp = ship.create_child("Lamp", ObjectStorage::Regular);
    lamp.transform_component()->set_position({0, 1, 0});
    auto *light = lamp.add_component<LightComponent>();
    light->light.type = render::LightType::Point;
    light->light.intensity = 3;
    auto &camera = world.create_object("Camera");
    camera.add_component<Camera2DComponent>()->height = 18;
    auto *follow = camera.add_component<FollowComponent>();
    follow->follow(ship);
    follow->halfLife = .12f;
}
```

`World::update` 自动更新两套物体。Follow 读取帧开始时的目标矩阵，避免更新顺序影响结果。父级矩阵不可逆时跳过该帧。Motion 的速度和加速度使用父空间，角速度单位是弧度每秒。避免在一个物体上同时启用多个位置写入者，例如动态刚体与 Motion。脚本修改变换应使用 setter，直接写 `local` 不会通知混合层级。

`world.each_component<T>(fn)` 按实际类型查找，含停用和待销毁的组件。可以用 `is_active_and_enabled()` 过滤。遍历时不要增删物体或 authoring 组件。移除以末项填空，顺序可能改变。每次切换存储仍保留 authoring 组件，降回 Regular 会释放原本物体的原生 POD。

### 场景、资源与动画

EditorDocument 保存 Regular 物体和只有引擎变换列的 ECS 物体。保存前同步原生 `ecs::LocalTransform` 修改，载入时从场景的本地变换重建它和 `ecs::LocalToWorld`，保留原存储方式。旧文档未写入 `ecs` 时按 Regular 读取。额外的原生 chunk 数据缺少独立编码器时会拒绝保存。失效引用保存为空，复制预制体子树时若引用仍存活的外部物体则明确失败，避免错误绑定。运行中的粒子、播放进度及 GPU 句柄不持久化。Tilemap 使用从左下起的行主序，空格用 `TilemapComponent::empty`，上限 16,777,216 格。网格按连续相同帧编号压缩。

场景恢复后可以把项目加载器得到的资源填入 `ComponentResources` 的 `clips`、`skins`、`meshes`、`shaders` 和 `atlases`。对每个物体调用 `resources.bind(object, renderer, error)`。空键保留手动绑定，非空键缺失时返回失败和物体名。绑定成功后为 Material 显式调用 `build`。首次绑定动画保留文档恢复的挂点，更换已有资源会重置进度和挂点，需重新调用 `bind_bone`。使用同一设备和它创建的句柄。

Animator 的 `bind(shared_ptr<const AnimationResource>)` 保留共享资源。状态机方式用 `bind(std::move(controller))`，需要让骨架、状态机及片段在播放期间一直有效。用 `controller()->trigger(index)` 触发状态转换，用 `player()->events()` 读取当前步事件，使用前先检查指针。骨骼挂点只接受直接子物体。分帧求值时 `interval=2`、`phase=0/1` 可错开两组角色，零间隔仅推进时间、事件和根运动。大规模角色仍可用 [AnimationEcsSystem](../../engine/include/shinkou/animation/AnimationEcs.h)，不要对同一姿势重复驱动。

### 3D 材质与蒙皮

```cpp
bool attach_mesh(GameObject &actor, render::Renderer &renderer,
                 render::PbrMaterialLibrary &library, render::ResourceHandle vertices,
                 render::ResourceHandle indices, std::uint32_t count,
                 render::ForwardMaterialProgram::Factory fragment) {
    auto &mesh = actor.get_or_add_component<MeshRendererComponent>();
    if (!mesh.bind_mesh(renderer, vertices, indices, count))
        return false;
    auto &surface = actor.get_or_add_component<MaterialComponent>();
    surface.material.metallic = .6f;
    surface.material.roughness = .35f;
    if (fragment) {
        auto &shader = actor.get_or_add_component<ShaderComponent>();
        shader.program.fragment = fragment;
        shader.program.constants = {{1, .8f, .6f, 1}};
    }
    return surface.build(renderer, library);
}
```

传入已初始化的库或使用 `StandardRenderPipeline` 重载。片元工厂按后端和覆盖率变体返回 `ShaderDesc`，遵循现有前向管线的输入和资源布局。构建失败保留旧的可用材质。材质由库持有到 `release`，不要逐帧重建。完整例子见 [RenderComponentsTests.cpp](../../engine/tests/components/RenderComponentsTests.cpp)。

每次世界更新后，网格和光源分别维护独立的 ECS 渲染代理。Regular 物体保持原来的存储，已有原生网格不会被覆盖。两套渲染数据若都有效会分别提交。代理计入 ECS 实体数，可由 `RenderOwner` 找到所属物体。暂停编辑或帧外修改后调用 `world.refresh_transforms()` 和 `sync_render_components(world)`，再执行场景提取。不要在遍历 chunk 时调用同步。

SkinnedMesh 读取同物体 Animator 的姿势，也可显式指定共享 pose。每个视图持有一个 `SkinningBindings`，在 `build_world` 或蒙皮提取之前调用 `bindings.sync(world, renderer, skinning)`，在更换或释放管线前用原本的 skinning 调用 `bindings.clear(renderer, skinning)`。绑定失败需检查结果。

### 2D 批绘制

```cpp
render::ResourceHandle make_atlas(render::Renderer &r, render::ResourceHandle texture) {
    auto vs = r.create_shader(SpriteBatch::vertex_shader());
    auto ps = r.create_shader(SpriteBatch::fragment_shader());
    auto pipeline = r.create_pipeline(SpriteBatch::pipeline(vs, ps));
    auto sampler = r.create_sampler({"nearest", "clamp", "clamp", "clamp"});
    return r.create_material(SpriteBatch::atlas(pipeline, texture, sampler));
}

void add_sprite(World &world, render::ResourceHandle atlas) {
    auto &actor = world.create_object("Runner");
    auto &sprite = actor.add_component<SpriteRendererComponent>()->sprite;
    sprite.style.material = atlas;
    sprite.style.columns = 8;
    sprite.size = {2, 2};
    auto *animation = actor.add_component<SpriteAnimationComponent>();
    animation->frameCount = 8;
    animation->framesPerSecond = 12;
}
```

默认着色器用 t0 图集、s1 采样器和直通 alpha。项目负责管理创建的图形资源。默认输出 rgba8，需要其他格式时更改创建管线用的 `colorFormat`。在引擎渲染回调中复用 `SpriteBatch batch`，调用 `batch.extract(world, width, height)` 和 `batch.submit(renderer, colorTarget, clear)` 并检查返回值。输出目标尺寸须与提取尺寸相同。叠加在 3D 画面上时使用 `clear=false`。提交会复制图所需顶点、索引和绘制区间，可以立即复用 batch。

XY 平面向右和向上为正，默认按激活相机优先级选择视图，缺相机时原点居中且一个世界单位对应一个像素。图集从左上起逐行编号，pivot 从精灵左下量起。按 layer、order 和稳定标识排序，只合并相邻同材质，避免透明物体前后穿插。粒子位于发射器局部空间，容量最多 1,048,576 个，超过容量丢弃。原生 ECS 可以直接使用 `Sprite + ecs::LocalToWorld`，每次提取均重新读取 chunk。

### 刚体和碰撞体

```cpp
auto &ball = world.create_object("Ball", ObjectStorage::Ecs);
ball.transform_component()->set_position({0, 5, 0});
auto *body = ball.add_component<RigidBodyComponent>();
auto settings = body->settings();
settings.mass = 2;
settings.initialVelocity = {1, 0, 0};
body->configure(settings);
ball.add_component<SphereColliderComponent>();
ball.add_component<PhysicsMaterialComponent>()->set_property("restitution", .7);
```

引擎模式设置 `EngineConfig::enablePhysics = true`。引擎在模拟帧内自动推进一次，使用 `engine.physics_scene()->body_id(ball)` 取得当前句柄后可通过 `engine.physics()` 施力或查询。形状和材料变更会重建刚体，不能跨重建缓存 BodyId。独立 World 由宿主持有 `PhysicsSceneSystem scene(backend)`，让后端寿命覆盖适配器。每帧选用 `scene.step(world, dt)` 或分开调用 `prepare`、后端 `step` 和 `synchronize`。

至少启用一个碰撞体。只挂碰撞体创建静态物体，禁用刚体暂停整个物理体。移除或销毁在下次同步时回收。盒体按三轴缩放，球和胶囊取最大正轴作保守缩放。动态子物体要求父世界变换可分解且正等比缩放，剪切或退化情形拒绝创建。只查询形状可以关闭 `simulationEnabled`，保留 `queryEnabled`。未新增触发器重叠事件或独立 2D 物理解算器。

### 批量运动与验证

只需要原生运动的对象可通过 `world.add_ecs_system<MotionSystem>()` 注册一次，并对纯实体批量创建 `MotionBody + ecs::LocalToWorld`。可选 `world.set_job_system(&jobs)` 按 chunk 并行。已有关联 GameObject 的实体由自身变换系统管理。参考 [ComponentBenchmarks.cpp](../../engine/benchmarks/ComponentBenchmarks.cpp)。

```powershell
cmake --build out/build/components-release --target shinkou_component_regressions shinkou_component_benchmarks --parallel 4
ctest --test-dir out/build/components-release -L components --output-on-failure
./out/build/components-release/shinkou_components/shinkou_component_benchmarks.exe 8192 120 4
./out/build/components-release/shinkou_components/shinkou_component_benchmarks.exe 32768 60 4
./out/build/components-release/shinkou_components/shinkou_sprite_components_tests.exe dx11
```

使用已配置的构建目录，开启 `SHINKOU_BUILD_TESTS`、`BUILD_TESTING` 和 `SHINKOU_BUILD_BENCHMARKS`。仅编译组件测试可指定 `shinkou_component_checks`。上面的 `-L components` 只执行组件标签组。完整编辑器交互与波形预览回归需要 `SHINKOU_ENABLE_MINIAUDIO=ON`。MinGW 的运行库需要与编译器匹配。基准预热 8 帧，不计初始化，验证实例遍历校验和、最终矩阵和精灵顶点。精灵项只测 CPU 提取。

本机使用 Windows、MinGW GCC 15.2、Release（`-O3`，未开启 AVX2）单次测量。每次模拟步长为 1/64 秒。运动包含平移与旋转，精灵全部可见且使用同一材质。各列是独立场景的平均毫秒数。

| 数量 / 计时帧 | Regular 物体 | Ecs 物体 | 纯 ECS 单线程 | 纯 ECS 4 工作线程 | 纯 ECS 精灵提取 |
| --- | ---: | ---: | ---: | ---: | ---: |
| 8,192 / 120 | 1.898 | 1.739 | 0.788 | 0.312 | 0.252 |
| 32,768 / 60 | 9.416 | 8.364 | 3.222 | 0.947 | 0.976 |

上述数据用于选择更新方式。不同硬件、层级深度、线程争用、资源数量和显示分辨率都会影响实际帧时间。测试没有计入着色器编译、GPU 上传、光照、物理或整个游戏的渲染时间。

### 多实例遍历基准

第二轮使用 Windows、MinGW GCC 15.2、Release，开启 miniaudio，关闭 PhysX。每个物体挂 4 个 AudioSource，Regular 与 Ecs 各占一半。每帧读取所有音源的 `assetId` 并累加，结束后核对校验和。预热 8 帧，下表取 3 次运行各自平均帧耗时的中位数。仅测 CPU 遍历，未执行播放、解码、空间音频或混音。

| 物体数 | 音源数 | 计时帧 | 逐物体查询同类实例 | 按 World 类型索引遍历 |
| ---: | ---: | ---: | ---: | ---: |
| 2,048 | 8,192 | 120 | 56.97 微秒 | 3.65 微秒 |
| 8,192 | 32,768 | 60 | 273.40 微秒 | 72.22 微秒 |

如果系统需要读取全场同类型组件，优先使用 `world.each_component<T>`。需要按物体处理并保持挂载顺序时，使用 `object.each_component<T>`。

## 第三轮的 15 种扩展组件

与前两轮一样，使用 [GameComponents.h](../../engine/include/shinkou/components/GameComponents.h) 和 `ShinkouEngine::Engine`。输入、时间线、IK、变换约束和音频组件的类名是注册名加 `Component`。游戏 UI 的注册名 `GameUI.Button` 对应 `GameUiButton`，其他五个控件同理。

### 玩家输入与游戏 UI

一个 `PlayerInput` 复用宿主已有的动作映射。默认动作是 MoveX、MoveY、Jump、Fire。配置前缀可把多个玩家的同名动作分开，配置时为每个动作生成完整名称。多个 `InputReceiver` 可以观察同一动作，互不消费。未指定来源时从自身向父级查找最近的玩家，显式来源失效时清空采样。摇杆采用径向死区，`axes()` 输出处理后的向量，`primary()` 和 `secondary()` 保留原动作采样。

Engine 在输入轮询后、协程和模拟前自动采样。独立运行 World 时，在每次 `input.poll()` 后调用一次 `sample_game_input(world, input)`。暂停模拟、收到失焦事件或禁用组件时清空采样。按钮和滑块的独立视口接入见 [游戏 UI](../editor/UISystem.md)。

```cpp
#include "shinkou/components/GameComponents.h"
using namespace shinkou;
using namespace shinkou::components;

void add_controls(World &world, input::InputSystem &input) {
    input.bind_action("P1.Jump", {{"key:space"}});
    auto &actor = world.create_object("Player", ObjectStorage::Ecs);
    actor.add_component<PlayerInputComponent>()->configure("P1.", {"Jump"});
    auto &controls = actor.create_child("Actions", ObjectStorage::Regular);
    auto *jump = controls.add_component<InputReceiverComponent>();
    jump->action = "Jump";
    auto *rect = controls.add_component<GameUiRectTransform>();
    rect->anchorMin = rect->anchorMax = rect->pivot = {1, 1};
    rect->offset = {-24, -24};
    controls.add_component<GameUiButton>()->label = "Jump";
}

bool wants_jump(GameObject &controls) {
    auto *button = controls.get_component<GameUiButton>();
    auto *key = controls.get_component<InputReceiverComponent>();
    const bool clicked = button && button->consume_click();
    return clicked || (key && key->pressed());
}
```

### 多物体时间线

`TimelineResource::publish` 校验并发布共享动画片段。每个 `TimelinePlayer` 保留独立游标、事件窗口和轨道目标。位置、旋转、缩放只写有关键帧的通道，同一目标可接收互不重叠的轨道。支持阶梯、线性和三次 Hermite 插值，可用 `sample_curve` 读取标量曲线。物体结构变化后重新解析缓存的目标，失效目标跳过。

支持 Once、Loop、PingPong、负速度倒放、暂停、重新开始与定位。事件区间包含到达点，排除出发点，定位不触发事件。一次更新最多保留 32 个事件，使用 `events_overflowed()` 检测超限。时间线的片段、引用和播放设置一起存档，受单个属性数组上限约束，当前播放位置不持久化。

```cpp
bool animate_door(World &world) {
    auto &door = world.create_object("Door", ObjectStorage::Ecs);
    auto &switchObject = world.create_object("Switch");
    animation::AnimationClip clip(1);
    clip.set_duration(1);
    clip.track(0).positions = {{0, {0, 0, 0}}, {1, {0, 3, 0}}};
    clip.events = {{.5f, 7}};
    auto resource = TimelineResource::publish(std::move(clip));
    if (!resource)
        return false;
    auto *timeline = switchObject.add_component<TimelinePlayerComponent>();
    timeline->mode = animation::PlaybackMode::PingPong;
    return timeline->bind(resource, {{door.id()}});
}
```

### 动画求解与约束

IK 组件与 `Animator` 挂在同一个物体上。动画采样并处理根运动后，先计算 FootIK，再按挂载顺序计算多个 IkRig 和多个 AimIK，最后发布骨骼挂点。每个物体保留自己的求解姿势。按间隔跳过采样的帧保留前一次显示姿势。直接更改目标后立即 `seek` 时，先调用 `world.refresh_transforms()`。

| 组件 | 使用说明 |
| --- | --- |
| FootIK | 需要可识别的人形骨架或 Avatar 配置。按模型空间锁定脚部接触，`ground` 可选，提供共同地面高度。没有地形射线检测 |
| IkRig | 每个实例指定根骨、末骨和目标。支持 FABRIK、CCD 与双骨解算。前两者支持相对绑定姿势的弧度关节限制，双骨可指定极向参考物体 `pole`。权重混合末端目标，`result().reached` 针对混合后的目标 |
| AimIK | 指定骨骼、局部朝向轴、目标和权重。AimIK 与 IkRig 的 `offset` 均在目标局部空间 |
| ParentConstraint | `bind` 和 `bind_secondary` 默认保留最近刷新过的世界姿势，传入 false 可取消偏移。`mix` 在两个目标之间混合，位置、旋转、缩放独立开关。父矩阵不可逆或所需 TRS 含剪切时保持原姿势。仅复制位置时可处理剪切 |
| Billboard | 默认选择启用且优先级最高的 Camera，同优先级选择物体 ID 较小者。也可显式指定目标。支持球面、绕指定轴旋转、与屏幕平行。默认局部 +Z 为正面，`flip` 反转 |

两个变换约束均支持以秒计的半衰期，零表示立即对齐。目标读取帧开始时的世界变换。Billboard 在组件更新后按类型统一执行，每个世界每帧至多自动选一次镜头。多个系统需要驱动同一通道时，应由游戏逻辑确定写入顺序，避免循环依赖。

### 混响区域

`AudioReverbZone` 以物体世界坐标为球心，内外半径使用世界单位。相同优先级按影响权重混合，高优先级区域逐渐覆盖低优先级区域。掩码无交集的区域跳过。使用 `sample_reverb` 立即采样，或为每个听者和混音目标保留一个 `ReverbZoneRuntime` 做跨帧平滑。

宿主显式指定已有总线或音轨、插槽序号与唯一的效果名称。槽位失配或类型不符时拒绝修改。采样与直接修改 `AudioMixSnapshot` 不分配堆内存。向 AudioMixer 或 AudioSystem 提交快照可能分配内存，只能在控制线程执行。示例要求 Sfx 总线的第一个插槽已有名为 Room 的混响。

```cpp
ReverbApplyResult update_room(const World &world, math::Vec3 listener, Seconds dt,
                              ReverbZoneRuntime &rooms, audio::AudioMixSnapshot &mix) {
    static const ReverbSlot slot{{audio::AudioBus::Sfx, 0}, 0, "Room"};
    return apply_reverb(mix, slot, rooms.update(world, listener, dt));
}
```

### 第三轮验证与基准

Windows MinGW 的 Debug 和 Release 均完成编辑器构建，各自通过 36 项聚焦回归，其中 14 项带有 components 标签。包含组件与场景往返、原生 ECS 本地变换写入后存档、输入、动画、音频、编辑器交互和图片预览。编辑器交互使用模拟输入与 Null 渲染器。未在本次验证中使用 PhysX、实际输入或音频设备，也未测量 GPU 游戏帧率。

在已启用测试、基准和 miniaudio 的 Windows MinGW 构建目录中运行。每项基准独立建场、预热、计时并校验结果。常规物体和 ECS 物体交替创建。输入路由不含设备轮询，时间线、约束和 IK 包含 World 更新，UI 不含后端提交，混响只计采样。各项测试的场景不同，耗时不能直接相加推算游戏帧率。

```powershell
cmake --build out/build/components-release --target shinkou_component_regressions shinkou_gameplay_benchmarks shinkou_gameplay_allocations --parallel 4
ctest --test-dir out/build/components-release -L components --output-on-failure
./out/build/components-release/shinkou_components/shinkou_gameplay_benchmarks.exe 1024 120
./out/build/components-release/shinkou_components/shinkou_gameplay_benchmarks.exe 4096 120
./out/build/components-release/shinkou_components/shinkou_gameplay_allocations.exe
```

[分配检查](../../engine/benchmarks/GameplayAllocationChecks.cpp) 独立于生产程序。128 个角色、128 个子物体、三骨 FABRIK、循环时间线、移动镜头、父约束和 80 个可见按钮。预热 16 帧后记录 128 帧，分别统计输入、World 更新、滚动 UI 与混响采样的 C++ 堆分配。仅检查当前线程的普通和对齐 `new`，不统计 C 分配器、后台线程、驱动、资源加载与混音快照发布。

本机 MinGW Release 的分配检查四段均为 0 次。下表是 120 帧的单次平均耗时，单位为微秒。运行期间有其他编译任务，数据用于复测参考。

| 场景 | 1,024 个 | 4,096 个 |
| --- | ---: | ---: |
| 输入路由，每 64 个接收器共享一个玩家 | 34.90 | 141.92 |
| ParentConstraint，单个移动目标 | 345.14 | 1,709.99 |
| Billboard，自动选择移动镜头 | 401.83 | 1,438.24 |
| TimelinePlayer，共享双轨、64 个起始相位 | 282.61 | 904.20 |
| IkRig，三骨 FABRIK 追踪移动目标 | 1,066.12 | 3,286.01 |
| 滚动网格，可见 80 个按钮，100% DPI，布局、输入和指令生成合计 | 6.75 | 5.13 |
| 同一网格，125% DPI | 6.45 | 4.93 |
| 混响区域，单听者采样 | 9.66 | 36.45 |
