# GameObject / ECS 对象系统

[游戏组件指南](ComponentDevelopment.md)列出了内置动画、渲染、2D、运动、刚体及碰撞组件，包含共享资源绑定和批量更新示例。

## 同类型实例

两种存储都按具体类型管理创作组件。默认每个类型每物体一个实例。C++ 组件在 public 区声明 `static constexpr bool allowMultiple = true;` 可开放多实例，C# 脚本在具体类使用 `[AllowMultipleComponents]`。内置 AudioSource 已开放。Transform 自动创建且不能单独移除。

| 操作 | 原生接口 | C# 脚本接口 |
| --- | --- | --- |
| 获取最早挂载的实例 | `get_component<T>()` | `GetComponent<T>()` |
| 按挂载顺序查询所有实例 | `get_components<T>()` | `GetComponents<T>()` |
| 逐帧查询 | `each_component<T>(fn)` | `GetComponents(list)`，复用列表 |
| 删除指定实例 | `remove_component(id)` 或 `remove_component(*instance)` | `RemoveComponent(instance)` |

多实例查询含停用项。跨帧持有原生组件请使用 `ComponentHandle`。世界级 `World::each_component<T>` 按类型索引遍历，删除后顺序可能变化。两种显式遍历都应在返回后再做结构修改。组件更新回调中删除同类实例不会跳过其后的存活实例。

Shinkou 的场景对象系统把**编辑器/编剧数据**和**运行时数据**分开存放：

- `ObjectStorage::Regular`（默认）：对象的一切数据都是 `GameObject` 持有的 `Component` 对象，适合编辑器、层级树和少量 gameplay 对象。
- `ObjectStorage::Ecs`：`GameObject` 仍然持有 authoring `Component`（Transform、Lifetime、Camera…），运行时数据存放在 16 KiB archetype/chunk 中，通过 8 字节 `Entity` 句柄访问。

```cpp
auto& player = world.create_object("Player"); // 默认 Regular
auto& particles = world.create_object("Particles", shinkou::ObjectStorage::Ecs);
auto& child = player.create_child("Weapon", shinkou::ObjectStorage::Ecs);
```

## Authoring 与运行时数据的边界

继承 `shinkou::Component` 的类型是 **authoring 对象**：带虚函数、生命周期回调、`PropertyBuilder` 反射和 `std::string`，永远由 `GameObject::components_` 持有，**不会**进入 chunk。

chunk 内的热数据优先使用紧凑的值类型，用 `add_ecs_component<T>()` 写入。

```cpp
struct Position { float x, y, z; };
struct Velocity { float x, y, z; };

auto& particles = world.create_object("Particles", shinkou::ObjectStorage::Ecs);
particles.add_ecs_component<Position>(Position{0.0f, 0.0f, 0.0f});
particles.add_ecs_component<Velocity>(Velocity{1.0f, 0.0f, 0.0f});
```

两条访问路径的语义如下：

| 目标 | API | 存储 |
| --- | --- | --- |
| authoring 组件 | `add_component<T>()` / `get_component<T>()` | `GameObject::components_` |
| 运行时组件 | `add_ecs_component<T>()` / `get_ecs_component<T>()` | archetype chunk |
| 局部变换 | 自动随 `ObjectStorage::Ecs` 创建 | chunk `ecs::LocalTransform` |
| 世界矩阵 | 自动随 `ObjectStorage::Ecs` 创建 | chunk `ecs::LocalToWorld` |
| 批量遍历 | `world.ecs().each<T...>()` / `view<T...>().each()` | archetype chunk |
| 并行遍历 | `ecs::parallel_chunks<T...>(jobs, query, grain, fn)` | archetype chunk |

`add_ecs_component<T>()` 拒绝 `Component` 派生类型。运行时组件需可复制或可无异常移动，
也可使用 [DynamicBuffer 与 BlobAsset](EcsChunkStorage.md#dynamicbuffer-与-blobasset) 管理变长列表和共享资源。

```cpp
// authoring：生命周期与反射可用
auto* camera = player.add_component<components::CameraComponent>();

// 运行时：零虚调用、零逐实体分配、按 chunk 连续
particles.add_ecs_component<Position>();
world.ecs().view<Position, const Velocity>().each(
    [](shinkou::Entity entity, Position& position, const Velocity& velocity) {
        position.x += velocity.x;
    });
```

`view()`/`each()` 现在直接迭代 chunk：每个匹配 archetype 的每条组件数组都是连续内存，回调里的 `Entity` 就是存储句柄本身（没有 EnTT 原生实体→代际句柄的哈希转换）。

## 生命周期顺序

对象创建：

1. 分配 ObjectId；`ObjectStorage::Ecs` 同时创建 Entity 并绑定 `entity id -> GameObject` 的扁平表。
2. 自动挂载 `TransformComponent`（authoring）。
3. 组件 `on_attach` -> `on_create` -> 当前层级激活时 `on_enable`。
4. GameObject `created` 回调。

更新：

1. 同步 Transform。导入变更块的局部变换，脏对象按层级深度并行刷新，世界矩阵写入 chunk 的 `LocalToWorld` 并回写 authoring 视图。
2. 常规对象进入常规管线（`regularObjectOrder_`）。
3. 更新 ECS 对象持有的 authoring 组件。刷新两套物体通过 setter 修改的变换，随后按 `EcsSystem::order()` 执行原生系统，再执行 chunk 管线。系统可以自行决定是否立即刷新挂点。
4. 同步原生系统直接修改的 `LocalTransform`，再执行旧版 `World::add_system` 回调。
5. 刷新 Registry 延迟销毁请求。
6. 收集对象树销毁并同步网格和灯光的渲染代理。

`destroy()` 只发出请求；更新中始终延迟到帧末，避免迭代器和 chunk 指针失效。父对象销毁会递归请求所有子对象。组件销毁顺序是禁用 -> `on_detach` -> `on_destroy`。

## 关键不变量

- **跨帧保存句柄**。增删组件或改变共享值会迁移实体，并可能触发源槽 swap-back。结构变更后用 `Entity` 和类型重新查找，版本快照后也需重新取得可写引用。
- **渲染读 chunk 世界矩阵**。`TransformComponent::set_*` 发布到 `ecs::LocalTransform` 并标脏，刷新时更新 `ecs::LocalToWorld` 和 authoring `world_matrix()`。无写入且脏队列为空时可直接返回。
- **authoring 组件指针稳定**：它们由 `GameObject` 独占持有，`World::find_component(ComponentId)` 依旧有效。
- **Entity 是 8 字节代际句柄**：`{index, generation}`。`destroy()` 递增 generation；`clear()` 递增全部已有代际，因此 clear 前的句柄不会重新变成有效句柄。
- **`has_ecs_entity()` 只表示"该对象有运行时存储"**，不表示它没有 authoring 组件。
- **`.scene` 仍只序列化 OOP 树**：chunk 数据没有属性反射，带 entity 的对象在文档保存时明确拒绝（无有损保存）。

## 性能约束

- 对象更新不创建每帧临时快照；组件和子对象采用索引遍历，允许回调中请求增删并保持延迟销毁安全。
- `World::each_game_object` 使用维护好的扁平指针索引；`World::find_object(Entity)` 是 entity id 直接索引，不再哈希。
- `World::reserve()`、`World::optimize()`、自动容量优化把 map/vector 扩容移出稳定帧热路径。
- `Registry::reserve()` 预留 Entity 表、回收列表和延迟销毁队列；`destroy_deferred()` + `flush_destroyed()` 支持系统内安全销毁。
- `World::statistics()` 提供对象、组件、ECS 实体和更新计数。
- `engine/benchmarks/EcsChunkBenchmarks.cpp` 对比常规对象、EnTT 稀疏集、chunk 批量创建/更新/销毁与 chunk 并行；`ObjectBenchmarks.cpp` 保留常规 vs ECS 的对象管线对比。
- chunk 存储的完整设计与实测数据见 [ECS chunk 存储](EcsChunkStorage.md)。

## 选择建议

默认 Regular。对象数量大、数据按类型成批、更新不需要 authoring 生命周期时用 Ecs，并且把热数据做成 POD 放进 chunk；authoring 组件只留真正需要编辑器编辑的部分。两种对象可以任意混用，共享同一套 Transform、Tag、Lifetime 语义。
