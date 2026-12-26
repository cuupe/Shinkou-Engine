# ECS chunk 存储

本文记录运行时对象存储的重构：EnTT 稀疏集被替换为 DOTS 风格的
**archetype + 16 KiB chunk + 8 字节实体句柄**，作为运行时唯一数据真源；
`GameObject` 保留为 authoring/编辑器门面。

迁移边缓存、命令页复用、并行命令分区和组件读写依赖调度见
[ECS 运行时优化](EcsRuntimeOptimization.md)。

## 目标与边界

- 运行时热数据按 **类型连续（SoA）** 存放，批量遍历没有逐实体间接寻址。
- 实体句柄固定 8 字节，解析是"一次数组索引"，不是哈希。
- 查询结果按 archetype 缓存，迭代单位是 chunk。
- 结构性变更（增删组件）通过 archetype 迁移完成，语义与 DOTS 一致。
- 保留编辑器所需的一切：`GameObject` 树、`Component` 生命周期、属性反射、
  `.scene` 序列化（chunk 数据不参与序列化）。

原生 C++ 运行时支持共享值分组、启用位图、按类型过滤变更、动态列表和不可变共享资源。
`LocalTransform` 与 `LocalToWorld` 均存入 chunk，层级关系仍由 `GameObject` 树保存。
SubScene/Baking、Burst 等价编译器及 C# 存储不在本次范围内。

## 内存结构

```text
EntityStore
├── EntityInChunk table[]      // index -> {Chunk*, slot}，一次索引定位
├── versions[]                 // index -> generation
├── freeIndices[]              // LIFO 回收
└── Archetype[]                // 按组件类型集合唯一
    ├── types[]                // 升序 TypeId，签名
    ├── columns[]              // 类型 → 数据列、版本、共享值和位图偏移
    └── Chunk*[]               // 16 KiB 块

Chunk (16 KiB, 64-byte aligned)
┌────────────────────────────────────────────────────┐
│ header: Archetype* count capacity index ver        │
│ ColumnVersion[types] + 每个共享类型的一个值         │
│ Entity   entities[capacity]        ← 8B/实体       │
│ Position positions[capacity]       ← 连续           │
│ Velocity velocities[capacity]      ← 连续           │
│ 每个 enableable 类型一张按 64 位字排列的位图          │
└────────────────────────────────────────────────────┘
```

同一个 chunk 内所有数组共享一个下标空间：第 i 个实体的 `Position` 在
`positions[i]`，`Velocity` 在 `velocities[i]`。因此遍历一个 chunk 只需要
一次指针解引用和 N 次连续读写；不同类型的数组虽然没有交错，但**处在同一个
16 KiB 块内**，缓存与 TLB 局部性明显优于"每类型一个全局大数组"。

容量计算（`Archetype::compute_layout`）从
`(16384 - entityOffset) / entityStride` 开始向下收缩，直到含对齐填充和位图的精确布局
不超过 16 KiB。`Position(12B) + Velocity(12B)` 的每行步长仍为 32 B。
布局无法容纳一行或需要超过 64 B 对齐时，创建 archetype 抛出 `std::length_error`。

## 类型系统

`component_type_info<T>()` 在首次使用时注册 `TypeId`、名字、大小、对齐、是否
tag、共享及启用属性和构造、析构、复制、迁移操作。

- tag 组件（`std::is_empty_v<T>`）不占 chunk 空间，只参与签名；
- 平凡拷贝类型走 `memcpy`，其他类型优先使用无异常移动构造，否则在可复制时回退到拷贝；
- `type_id<T>()` 内部先注册再返回 id，因此不会出现"有 id 没描述"的窗口。

`TypeId` 是进程内自增，archetype 签名按 id 升序保存；跨进程不保证一致（这与
DOTS 的 TypeManager 不同，但没有持久化需求）。

## 实体与句柄

`shinkou::Entity { uint32 id; uint32 generation; }`，`sizeof == 8`。

- `create()` 复用 LIFO 空闲下标，否则追加；`versions[id]` 保持当前代际。
- `destroy()` 先析构组件、swap-back 释放槽位，然后 `++versions[id]`。
- `valid(entity)` 同时检查 `id != 0`、槽位在用、代际匹配，因此旧句柄不会误判。
- `clear()` 销毁全部实体（每个都递增代际）后重置下标游标，清空前的句柄全部失效。

`EntityInChunk` 表按下标直接寻址：`locate(entity)` 是一次边界检查 + 一次数组读。
`World` 另有一张 `entity id -> GameObject*` 扁平表，所以 `World::find_object(Entity)`
也不再哈希。

## 结构性变更

`emplace<T>` / `remove<T>` 是 archetype 迁移：

1. 计算目标 archetype（源类型集合 ∪/∖ {T}），必要时创建。
2. 在目标 chunk 分配槽位（`count++`）。
3. 在新槽位构造 `T`（`emplace` 的实参直接落位）。
4. `migrate` 将两边共有的逐行组件和启用位转移到新槽位。共享值已在选择目标 chunk 时确定。
5. 写入实体数组，更新 `table[id]`。
6. `destroy_slot`：析构源槽位的全部组件；`release_slot`：把源 chunk 最后一个
   实体 swap-back 到空洞处，`count--`；chunk 变空则归还分配器。

**失效规则**：迁移会改变实体所在地址，所以任何组件指针在下一次结构变更后都无效；
chunk 指针、实体句柄保持稳定。作者代码应持有 `Entity + 类型`，或在同一段无结构
变更的代码里使用指针。

`remove<T>` 走同一流程，跳过 `T` 的拷贝并在源侧析构它。删除最后一个组件会迁移到
空 archetype。

## 分配器与 chunk 生命周期

`ChunkAllocator` 以 16 KiB + 64B 的块为单位分配，块在 store 生命周期内不释放，
chunk 指针因此永远稳定（`EntityInChunk` 可以裸存 `Chunk*`）。释放的 chunk 进入
空闲链表，按 archetype 重新初始化 header 后复用。

archetype 维护 `firstPartialChunk` 提示：分配槽位从该位置向后扫描；`release_slot`
把提示回退到刚腾出的 chunk，避免每次从头扫描。空 chunk 立即回收（空 archetype 例外，
保留一块用于实体创建/销毁的抖动）。

## 按材质或场景分组

继承 `ISharedComponentData`，提供默认值、复制构造及值相等比较。示例中的材质 ID
和场景 ID 由调用方提供。普通渲染组件保留原有布局，只有显式添加共享组件才会分组。

```cpp
using namespace shinkou::ecs;
struct Material : ISharedComponentData {
    unsigned id{};
    bool operator==(const Material &other) const noexcept { return id == other.id; }
};
struct Scene : ISharedComponentData {
    unsigned id{};
    bool operator==(const Scene &other) const noexcept { return id == other.id; }
};
auto &store = world.ecs().store();
auto e = store.create(store.archetype<LocalTransform, LocalToWorld>());
store.set(e, Material{{}, 42});
store.set(e, Scene{{}, 7});
store.query<Material, Scene, LocalToWorld>().each_chunk<const LocalToWorld>(
    with_shared(Scene{{}, 7}), [](Chunk &chunk, const LocalToWorld *matrices) {
        const auto material = chunk.shared<Material>()->id;
        // matrices[0..chunk.count) 共用 material。
    });
```

同一 archetype 内按全部共享值的组合选择有空位的 chunk。每个 chunk 为每个共享类型
保存一份只读值。`get<Material>()` 返回常量引用，`each<Material>()` 也按行传递常量引用。
用 `set`、`emplace` 或命令缓冲改值，相等时不操作，值改变时迁移该实体。
提供 `std::hash<T>` 可加速候选查找，哈希冲突或未提供哈希时仍逐项比较。优先选择低基数的
稳定键，过多的唯一值会产生大量半空 chunk。

## 启用位图与变更过滤

```cpp
struct Visible : shinkou::ecs::IEnableableComponent {};
store.emplace<Visible>(e);
store.set_enabled<Visible>(e, false);
// has<Visible>(e) 仍为 true，is_enabled<Visible>(e) 为 false。
store.set_enabled<Visible>(e, true);
auto &q = store.query<Visible, LocalTransform, LocalToWorld>();
auto since = store.change_version(); // 在任务 join 后取快照
store.get<LocalTransform>(e).position.x += 1.f;
q.each_changed<const LocalTransform>(since, [](shinkou::Entity, const LocalTransform &pose) {
    // 访问局部变换列有写入的 chunk 中所有符合查询的行。
});
q.each_chunk<const LocalTransform, LocalToWorld>(
    changed<LocalTransform, Visible>(since),
    [](Chunk &chunk, const LocalTransform *local, LocalToWorld *output) {
        // 显式指定任一输入列变化时访问，输出列的写入不会触发该过滤器。
    });
since = store.change_version();
```

- 实体新建、批量创建、新增组件时默认启用。开关仅更新所在位和该组件版本，
  不改变地址、签名、结构版本或顺序版本。`all` 要求存在且启用，`none` 接受不存在或已禁用。
  `has` 和直接访问不受开关影响。结构迁移和 swap-back 保留已有位。
- `chunks()` 返回供调度用的物理候选块。使用 `each`、`each_chunk`、并行遍历或
  `ChunkPipeline` 自动应用位图，手动调度可对每块调用 `query.visit(*chunk, fn)`。
  有空洞时，每个连续有效区间回调一次，`entities()`、`data<T>()` 及 `count` 已调整到区间内。
  不要保存回调中的临时 Chunk 引用。开关在同步点修改，并行回调使用
  `CommandBuffer::set_enabled<T>` 延迟回放，避免同一位图字的写冲突。
- 每个消费系统分别保存 `change_version()` 快照。过滤按 chunk 与组件类型判断，
  获取可写指针或引用即视为可能写入。读取用 `const T` 或只读 store / Registry。
  快照只在工作线程结束后获取，快照后重新取得写引用，或调用 `chunk.mark_changed(type_id<T>())`。
  行增删会使涉及的源块、目标块所有列失效。过滤只枚举仍存活的行，不提供删除事件。
- `each_changed<Ts...>` 按所传类型的任一列变化筛选。查询依赖启用状态时，
  用 `changed<T, Visible>(since)` 显式包含开关。多个消费系统共享缓存查询时互不改变对方的过滤条件。

## DynamicBuffer 与 BlobAsset

```cpp
#include "shinkou/ecs/DynamicBuffer.h"
#include "shinkou/ecs/BlobAsset.h"

using Path = shinkou::ecs::DynamicBuffer<unsigned, 4>;
using Table = shinkou::ecs::BlobAsset<std::vector<float>>;
store.emplace<Path>(e).push_back(3);
auto table = Table::create(std::vector<float>{1.f, 2.f});
store.set(e, table);
```

`DynamicBuffer<T, N>` 独占连续列表，适合内联的小型平凡元素默认使用至多 16 B
的内联空间。非平凡元素默认使用堆。超出内联容量后扩容，`clear()` 保留容量，
移动迁移可转交堆内存，命令记录与组件复制则独立复制内容。扩容后重新取得元素指针。
`BlobAsset<T>` 以共享所有权持有只读对象，最后一份引用释放时析构。T 应自行拥有
其引用的数据，运行时不递归冻结外部指针，也不负责持久化。

## 世界矩阵管线

`ecs::LocalToWorld`（`math::Mat4`，64 B）是渲染读取的世界矩阵，存放在 chunk 里。
每个 `ObjectStorage::Ecs` 对象创建或提升时一次性获得该组件和 `ecs::LocalTransform`
的 position、rotation、scale 三个字段。authoring `TransformComponent::local` 仍是编辑面。
原生实体同时含有两列时按无父节点的根计算，只有世界矩阵列的实体保留原有系统写入方式。

每帧分三步，静态场景在第 2 步前就返回：

1. **脏列表**：`TransformComponent` 的 setter 调用 `notify_transform_changed()`，
   立即发布局部变换并把对象 id 推进 `pendingTransformUpdates_`。直接修改 authoring
   的 `local` 后也应调用通知。原生系统可以直接写入 `LocalTransform`，World
   在刷新及 chunk 管线合流后只检查变更块，并把实际变化同步给对象树和矩阵。常规对象在世界上出现第一个 ECS
   对象之后也走这条路径，因此混合层级不会读到过期矩阵。
2. **按深度分配**：把每个脏对象的**整棵子树**按 `hierarchyDepth_` 推进
   `dirtyTransformLevels_[depth]`，同层对象互不依赖，可以并行。
3. **逐层计算**：从 depth 0 开始，每层调用
   `jobs::parallel_for(level.size(), 32, kernel)`：
   - ECS 对象：`LocalToWorld = parentWorld × TransformMatrix(local)`，并回写
     authoring `world_matrix_`，编辑器 gizmo / 拾取看到的矩阵与运行时一致；
   - 常规对象：走原来的 `update_world_transform()`（内部有 dirty 与父矩阵比较）。
   - 父矩阵来源：ECS 父 → chunk `LocalToWorld`；常规父 → authoring `world_matrix()`。

无写入且脏列表为空时直接返回，动画场景按层并行。`World::refresh_transforms()`
（编辑器暂停模式）走同一条管线。

## 查询

`Query` 持有 `all`/`none` 签名，按需重建匹配的 chunk 列表：

- 缓存键是 `store.structure_version()`；只有 archetype 创建或 chunk 增删会递增，
  实体增删（未改变 chunk 集合）不会让查询失效。
- `each<Ts...>(fn)`：chunk 主序，每个 chunk 内先取出各类型数组指针，再线性遍历。
- `each_chunk<Ts...>(fn)`：把 `(Chunk&, T*...)` 交给调用方，用于并行或自定义 kernel。
- `query<Ts...>()` 结果按查询签名缓存在 store 内，热路径零分配。

因为实体只属于一个 archetype，匹配结果天然不相交，`entity_count()` 汇总启用过滤后的行数。

## 并行分块

`shinkou/ecs/Parallel.h` 提供：

```cpp
ecs::parallel_chunks<Position, Velocity>(jobs, query, grain, [](Chunk& chunk, Position* p, Velocity* v) {
    for (uint32_t i = 0; i < chunk.count; ++i) p[i].x += v[i].x * dt;
});
```

工作项是 chunk（或每 `grain` 个 chunk 一个），与 DOTS 的 `IJobChunk` 分区方式一致。
回调运行在工作线程，**禁止结构性变更**；需要创建/销毁实体时记录到 `CommandBuffer`。

`World::set_job_system()` 允许宿主注入线程池；设置后根子树数量足够多时，
Transform 快照阶段会按根子树并行（根之间没有共享状态）。

## 命令缓冲

`CommandBuffer` 记录 create/destroy/add/remove/set，`playback()` 在同步点顺序执行。
buffer 内创建的实体返回占位句柄，后续命令在 playback 时解析成真实实体，因此系统可以
"创建实体并立刻给它加组件"而不触发迁移。

## 过滤和开关基准

`EcsRuntimeBenchmarks.cpp` 的 `--filters` 模式固定使用 10 万个实体。
以下为 Windows / MinGW GCC 15.2、C++17、`-O3 -DNDEBUG` 的 5 次运行中位数。
同机另有编译任务，计时会随负载波动。数据只衡量表中两种工作负载。

| 工作负载 | 对照路径 | 优化路径 |
| --- | --- | --- |
| 每帧仅写第一行，随后累加位置，共 1000 帧 | 全量 127.856 µs/帧 | 变更过滤 1.773 µs/帧 |
| 对全部实体关闭再打开空标记，共 20 轮 | 移除再添加 13.335 ms/轮 | 启用位图 2.474 ms/轮 |

两次累加的校验和均为 500500。此布局每帧访问行数从 100000 降至 810。
如果每块都有写入，变更过滤无法省掉整块遍历。开关测试另外检查匹配数量、位置值和位图操作前后的结构版本。

可在启用 `SHINKOU_BUILD_BENCHMARKS` 的 Release 目录构建
`shinkou_ecs_runtime_benchmarks`，也可直接用 MinGW 单独复测。

```powershell
g++ -std=c++17 -O3 -DNDEBUG -static -Iengine/include engine/benchmarks/EcsRuntimeBenchmarks.cpp `
    engine/src/ecs/*.cpp engine/src/jobs/JobSystem.cpp -o out/ecs-filters.exe
out/ecs-filters.exe --filters
```

## 初版存储实测（加入版本和位图前）

环境：Windows / MinGW GCC 15.2 / 32 逻辑核，`RelWithDebInfo` + 基准目标 `-O3`，
10 万实体、240 帧、2 个 3-float 组件；数字取空闲机器上 3 次运行的区间。

| 路径 | 构建 10 万实体 | 每帧更新 |
| --- | --- | --- |
| 常规 OOP（`World::update` 全帧，含 Transform 树与销毁扫描） | 50–52 ms | 9.3–9.7 ms |
| EnTT 稀疏集（`view<Position,Velocity>().each`） | 4.4–5.1 ms | 0.29–0.33 ms |
| chunk：`create()` + 两次迁移 | 30–33 ms | 0.052–0.055 ms |
| chunk：`create(archetype)` 一次性落位 | 4.9–5.9 ms | 0.050–0.056 ms |
| chunk：销毁 10 万实体 | — | 2.0–2.1 ms（整体） |
| chunk 并行（grain 1 / 8 / 32） | — | 0.064–0.103 ms |

结论：

- 稳态更新比 EnTT 稀疏集快 **5–6×**，比常规对象全帧快约两个数量级（后者包含
  Transform 层级与对象树扫描，不是同一口径）。
- 一次性按 archetype 创建比"创建后逐组件迁移"快约 **6×**；批量生成应优先
  `create(archetype)` 或预先确定 archetype。
- 裸双数组 SoA（两个相距 1.2 MB 的 `std::vector`）实测 0.164–0.172 ms，反而慢于
  chunk 的 0.050–0.056 ms：同 archetype 组件共处一个 16 KiB 块带来的局部性是主要差异。
- 当前规模下并行**没有收益**（196 个 chunk，工作项太细，调度与内存带宽主导）。
  下一步应把 chunk 合并成更大的批、或让系统在更高层并行，而不是逐 chunk 提交。
- `ObjectBenchmarks`（5 万对象走完整 `World::update`）：常规对象 4.5 ms/帧，
  ECS 对象 **0.75 ms/帧（约 6×）** —— 组件循环快速路径与 chunk 世界矩阵共同作用。
- 世界矩阵管线（10 万 ECS 对象）：静态场景每帧 **~0.01 µs**（脏列表为空，直接返回）；
  全对象每帧动画时串行 30–37 ms → 按层并行 **11–16 ms（2.3–2.6×）**。
- 同样的 10 万对象走完整 `World::update`：ECS 对象 **2.8–3.5 ms/帧**，常规对象
  11–12.5 ms/帧（约 3.5–4.5×）。

复现：

```powershell
cmake -S . -B out/build/dots -G "MinGW Makefiles" -DCMAKE_BUILD_TYPE=RelWithDebInfo `
  -DSHINKOU_BUILD_TESTS=ON -DSHINKOU_BUILD_BENCHMARKS=ON -DSHINKOU_ENABLE_SDL3_INPUT=OFF
cmake --build out/build/dots --target shinkou_ecs_chunk_benchmarks -j 16
out/build/dots/shinkou_ecs_chunk_benchmarks.exe
```

## 使用规则

1. 高频列优先使用紧凑数据，非平凡组件应支持安全迁移，authoring 状态留在 `Component`。
2. 跨帧不要保存组件指针；保存 `Entity` 或 `(Entity, 类型)`。
3. 系统内的结构性变更走 `CommandBuffer`，在同步点统一 playback。
4. 需要 entity→GameObject 时用 `World::find_object(Entity)`（O(1)），不要自建 map。
5. 批量生成使用 `EntityStore::create(archetype)`；`Registry::create()` + 多次
   `emplace` 会支付迁移成本。
6. 并行回调只读写传入的数组；不要在里面创建/销毁实体或增删组件。
