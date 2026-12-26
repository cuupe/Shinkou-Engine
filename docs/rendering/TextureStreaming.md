# BC 纹理加载与距离流送

`shinkou/render/TextureStreaming.h` 提供离线压缩纹理的索引、区间读取与按距离驻留。文件中的压缩块经暂存缓冲或 D3D11 上传接口送入原生 BC 纹理。着色器使用普通采样接口，GPU 在取样时解码。

## 文件与格式

| 数据 | 可用范围 |
| --- | --- |
| DDS | DXT1、DXT3、DXT5、ATI1、ATI2、BC4U/S、BC5U/S 和 DX10 扩展 |
| KTX2 | 明确指定 Vulkan BC 格式、未额外压缩、逐级带偏移与长度的原生块 |
| 颜色 | BC1、BC2、BC3、BC7 的 UNORM 与 sRGB 变体 |
| 通道 | BC4 的 R、BC5 的 RG，均支持 UNORM 和 SNORM |
| HDR | BC6H 的 UFLOAT 和 SFLOAT |
| 维度 | 单张二维纹理、二维数组，可带离线生成的 mip 链 |

输入应预先生成 mip。旧 DDS FourCC 按线性格式读取，需要 sRGB 硬件解码时应使用明确指定 sRGB 的 DX10 或 KTX2 文件。KTX2 的 BC1 RGB 块使用 BC1 RGBA 视图，纯 RGB 素材应忽略返回的 alpha。采样 sRGB 视图时着色器应避免重复做 gamma 解码。加载器保留文件中的行列方向和通道顺序，不解释 KTX 键值中的变换。容器需要直接可采样的原生数据。Basis Universal、Zstd、zlib、立方体、三维纹理和运行时编码需额外的离线处理。

```cpp
#include "shinkou/render/TextureStreaming.h"
#include "shinkou/render/Renderer.h"

using namespace shinkou::render;
TextureMipSource source(path);
auto packedBytes = source.bytes();
auto texture = renderer.create_texture(source.read());
```

索引只读文件头与 mip 索引。DDS 按层顺序存储一整条 mip 链，KTX2 按级别存储所有层，读取时均按 `layer`、`mipLevel` 填入 `TextureDesc::initialSubresources`。`read(firstMip, endMip, maxBytes)` 读取左闭右开的区间，末级参数为零时读到文件末级。返回纹理的首级从零开始，默认一次读取上限 512 MiB。打开失败、越界、截断、重叠、非法块大小与超预算会抛出 `std::runtime_error`。运行中应保持源文件不变，替换文件后重新建立索引。

## 常驻粗级和按需细节

```cpp
#include "shinkou/jobs/JobSystem.h"

TextureStreamBudget limits;
limits.residentBytes = 256u << 20;
limits.uploadBytesPerFrame = 32u << 20;
TextureStreamer stream(renderer, jobs, limits);
auto facade = stream.add(path, 12.f);  // 把此句柄绑定到普通材质

// 每帧在渲染线程上汇总。多个实例共用纹理时保留最近距离。
stream.request(facade, distanceToClosestVisibleInstance);
stream.update();
renderer.begin_graph();
```

`add` 在调用线程读取和上传粗级，返回即有可用图像。按 Direct3D 的压缩尺寸约束，流送首级优先选择宽、高均为 4 的倍数的最小图片，下方的 2×2 和 1×1 仍保留在同一纹理中。至少应预留全部粗级的空间。源首级最好是 4 的整倍数，小尺寸、非规则尺寸或只有一级的素材可能没有可节省的驻留空间。注册失败会抛出异常。

阈值 12 表示距离小于 24 时申请原始级，24 到 48 之间申请第 1 级，此后距离每翻一倍再降低一级，受可用级别及预算限制。靠近立即申请，远离或停止请求会在 `holdFrames` 后降低细节。预算不足时按归一化距离从小到大分配，先保证全部粗级，优先缩小远处的纹理。预算以完整替换链为单位；若单张全分辨率链超过帧上传上限，允许的最细级会相应降低。

工作线程只读取新需要的高分辨率级别。已驻留部分由渲染器的 CPU 恢复副本补齐，降级无需再读磁盘。`wait()` 只等 I/O 作业，下一轮 `request` 和 `update` 再决定是否发布。过期结果会被丢弃，读取或创建失败仍保留原图像，经过 `retryFrames` 后重试。用 `stats()` 检查在途读取数、压缩字节、当帧上传量、发布、过期和失败次数，用 `last_error()` 查看最近一次错误。

通过 `Renderer::replace_texture_mips` 先创建一条完整的新链，再交换后端图像。普通材质继续使用原句柄，Vulkan 描述符集及 DX12 描述符数组在下次绑定时重建，旧 GPU 资源按原有帧同步机制释放。已经发布在 bindless 表中的纹理会拒绝交换。原生 UI 纹理 ID 应在本帧发布后重新获取。流送器是这些图像的唯一写入方，必须在构建渲染图之前更新。销毁时先 `stream.untrack(facade)`，释放引用材质，最后用 `renderer.destroy_resource(facade)` 销毁图像。渲染器和作业池应比流送器存活更久。

## 内存与上传边界

每级每层的压缩字节数为 `ceil(width / 4) × ceil(height / 4) × blockBytes`。BC1、BC4 每块 8 字节，其他格式每块 16 字节。4096² 的 BC1 首级占 8 MiB，BGRA8 首级占 64 MiB。驻留和上传预算按紧密排列的块统计。实际显存还包含原生对齐、暂存、帧间待回收资源和切换期间新旧图像重叠，CPU 另有恢复副本和在途读取。每次发布上传完整目标链，未使用稀疏纹理硬件。同步注册粗级的流量独立于每帧更新限额。

普通 `Renderer::update_texture` 的位置与尺寸仍以像素表示，`rowPitch` 是相邻两行压缩块之间的字节数，零表示紧密排列。起始位置必须按 4 像素对齐，仅贴到 mip 边缘时允许不足 4 像素的末块，最后一级也需要完整块。带填充时提供每行完整的 pitch。压缩纹理只用于采样，不能作颜色、深度、存储、MSAA、自动 mip 生成目标。原有 readback 接口只读取支持的未压缩格式，调试时先采样到 RGBA8 目标。

## 复测

构建目标 `shinkou_texture_streaming_tests` 后，无参数执行走 Null 后端。传入 `dx11`、`dx12` 或 `vulkan` 会在相应设备上验证各格式和数组的上传、末级和分块更新，并用同一个持久材质交替采样红色、绿色 BC1 级别，读回 RGBA8 检查替换是否生效。Vulkan 着色器测试需要构建时配置 GLSLC。设备初始化失败返回 77。
