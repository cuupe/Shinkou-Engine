# Windows 虚拟文件系统

`shinkou::platform::VirtualFileSystem` 提供进程内 URI 命名空间。普通目录和加密目录使用同一套读取、原子写入、目录枚举、创建、重命名和删除接口。挂载可以设置为只读。Windows 上也可以通过 `Engine::files()` 访问同一个接口，引擎启动时将默认项目目录发布为 `project://`，沿用对应资源挂载的只读标记。

项目内现有的编辑器文件服务、资源导入器、外部工具各自仍按原有契约访问文件。需要保密的数据可使用单独的 VFS 挂载，调用方通过 `VfsReadFile` 读取明文。库由 `ShinkouEngine::PlatformSystem` 提供，也可独立于编辑器和渲染器使用。

## 挂载和读写

传入一个已存在的空目录创建加密存储。创建时写入 `.shinkou-vfs-key` 认证标记，后续挂载用它检查密钥并派生目录密钥。重复挂载使用原来的 32 字节主密钥。`generate_key()` 使用 Windows CNG 随机数。加密挂载内的目录、文件名和文件长度对宿主文件系统可见。

`protect_key_for_current_user()` 用 Windows DPAPI 生成可保存的密钥封装，`unprotect_key_for_current_user()` 恢复主密钥。封装使用当前 Windows 用户的默认保护范围和无交互模式。应用负责选择封装文件的位置和权限。跨账户或设备恢复时，使用独立安全保管的主密钥备份。备份加密目录时连同认证标记一起保存。 [微软 DPAPI 保护范围](https://learn.microsoft.com/en-us/windows/win32/api/dpapi/nf-dpapi-cryptprotectdata) · [微软 DPAPI 解封装](https://learn.microsoft.com/en-us/windows/win32/api/dpapi/nf-dpapi-cryptunprotectdata)

```cpp
#include "shinkou/platform/VirtualFileSystem.h"

using namespace shinkou;

core::Result<std::size_t> store_and_read(platform::VirtualFileSystem &files,
                                        const std::filesystem::path &root,
                                        const platform::VfsKey &key) {
    if (auto status = files.mount_encrypted("vault", root, key); !status)
        return status.error();
    if (auto status = files.create_directories("vault://save"); !status)
        return status.error();
    constexpr std::string_view data = "example payload";
    if (auto status = files.write_atomic("vault://save/slot.bin", data.data(), data.size()); !status)
        return status.error();
    auto file = files.open_read("vault://save/slot.bin");
    if (!file)
        return file.error();
    std::array<char, 7> output{};
    return file->read_at(8, output.data(), output.size());
}
```

- URI 使用 UTF-8 和 `/`，挂载名按 ASCII 大小写归一。Windows 文件名规则由 VFS 在进入系统调用前检查，目录遍历拒绝重解析点。
- `read_at()` 支持多线程对同一句柄进行独立偏移读取。返回读取字节数，到达 EOF 时可能短读。认证失败会清除该次实际请求范围内的输出。
- `write_atomic()` 接收内存或按块填充的回调。回调返回失败时清理临时文件，原文件继续可用。成功前刷新临时文件数据，再在同一目录内原子发布。支持 `FileRenameInfoEx` 的 Windows 文件系统允许替换仍被读者持有的旧文件，已打开的读句柄继续读到原版本。
- `list()` 枚举一层目录，预算超出时返回错误。`remove()` 删除文件或空目录，`rename()` 在同一挂载下移动文件或目录，目标路径须可用。卸载使新请求失去挂载，已打开的读取句柄保持可用。

`write_atomic()` 可选 `VfsCompression::Fast`、`Balanced` 或 `Store`。三个选项都生成带索引的 64 KiB 分块文件，分别使用 LZ4、Deflate 和原始块。普通挂载的 LZ4 文件用 XXH32 校验分块索引和数据块，Deflate 和原始块格式使用 CRC-32。加密挂载先压缩，再对数据块及索引做 GCM 认证加密。`open_read()` 从文件头识别分块格式。调用方可通过 `VfsReadOptions` 给部分块读取配置小块解码缓存。详细用法见 [Windows 游戏资产打包](AssetPacks.md)。

## 文件格式和兼容性

- 新标记是 `SHKVLT02`，新文件是 `SHKVFS02`。64 字节头部包含格式标识、明文长度、32 字节随机盐和 16 字节认证标签。密钥派生使用 SP 800-108 的单输出块 HMAC-SHA-256 计数器模式。标记认证、目录密钥和文件密钥各有独立标签。目录密钥以已认证的标记盐为上下文，文件密钥再用该目录密钥和每次写入随机生成的文件盐派生。单个文件的密文因此不能导入另一个独立创建的加密目录，即使两个目录共用主密钥。 [NIST SP 800-108 Rev. 1](https://csrc.nist.gov/pubs/sp/800/108/r1/upd1/final) · [NIST 2026 年修订征询](https://csrc.nist.gov/pubs/sp/800/108/r2/iprd)
- Windows CNG 对每段最多 64 KiB 明文执行 AES-256-GCM，使用 96 位 nonce 和 128 位认证标签。每个文件密钥下，头部和数据块使用不同记录序号。随机读取直接定位并认证相交的数据块。单个加密文件支持最多 64 GiB。 [NIST 2026 年 GCM 修订征询](https://csrc.nist.gov/pubs/sp/800/38/d/r1/2prd)
- 兼容模式可以读取使用 `SHKVFS01` 标记的已有存储。所有新写入使用 `SHKVFS02`，已有文件在被重写时升级。新建的 `SHKVLT02` 存储只读取当前格式。应用可传入 `VfsFormatPolicy::CurrentOnly` 要求使用当前标记。需要将整个旧目录转为严格模式时，创建新存储并通过 VFS 读取旧目录、写入新目录，校验迁移后再切换应用挂载。
- 文件认证覆盖头部、内容和块顺序。目录身份由认证标记决定，保留标记的整库备份延续同一身份。宿主文件名和版本仍由磁盘管理，完整旧版本回放与同一目录内完整密文的交换属于此格式的信任边界。

## 性能和验证

- 普通文件使用 Windows 缓存 I/O 和显式偏移。加密文件仅为与读取范围相交的块分配工作缓冲。读者持有文件和 CNG 密钥句柄，避免重复打开文件和派生密钥。

```powershell
cmake --build out/build/mingw-debug --target shinkou_vfs_tests --parallel 4
ctest --test-dir out/build/mingw-debug -R '^shinkou_vfs(_dpapi)?_tests$' --output-on-failure
cmake --preset mingw-debug -B out/build/vfs-release -DCMAKE_BUILD_TYPE=Release
cmake --build out/build/vfs-release --target shinkou_vfs_tests --parallel 4
& .\out\build\vfs-release\shinkou_vfs_tests.exe --benchmark
```

实现使用 Windows CNG 和按句柄发布文件的接口。 [CNG 认证加密](https://learn.microsoft.com/en-us/windows/win32/api/bcrypt/ns-bcrypt-bcrypt_authenticated_cipher_mode_info) · [Win32 文件重命名](https://learn.microsoft.com/en-us/windows/win32/api/winbase/ns-winbase-file_rename_info)
