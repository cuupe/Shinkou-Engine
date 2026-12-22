# Windows 游戏资产打包

资产包将一个资源目录中的普通文件打成单个 `.shpak` 文件。包内路径使用 UTF-8 和 `/`，查询时使用打包时的大小写。游戏可通过 `AssetSystem` 的 URI、异步任务、processor 和 loader 按需加载。空文件保留，目录由文件路径隐式表示。

## 命令行

```powershell
cmake --build --preset mingw-debug --target shinkou_asset_pack_tool
$tool = '.\out\build\mingw-debug\shinkou_asset_pack_tool.exe'
& $tool pack .\GameAssets .\game.shpak fast
& $tool list .\game.shpak
& $tool verify .\game.shpak
& $tool extract .\game.shpak .\UnpackedAssets
```

输出包应放在源目录外，输出包的父目录应已存在。解包使用空目录并先校验整个包。对每个文件使用原子写入。`fast` 使用 LZ4，适合优先考虑游戏加载速度的包。`balanced` 使用 Deflate 级别 6，`store` 保留原始块并添加完整性校验。压缩后体积缩小的块才保存压缩结果。 [LZ4](https://github.com/lz4/lz4/releases/tag/v1.11.1) · [miniz](https://github.com/richgel999/miniz)

## 游戏运行时

在请求该 URI 方案的资源之前挂载打开的包。用固定方案打包项目时可以挂载为 `project`，这样资源引用可沿用 `project://`。也可以为各个资源包分配独立方案。

```cpp
#include "shinkou/Engine.h"
#include "shinkou/assets/AssetPack.h"

shinkou::core::Status mount_game_assets(shinkou::Engine &engine) {
    auto pack = shinkou::assets::AssetPack::open(engine.files(), "project://game.shpak");
    if (!pack) return pack.error();
    return engine.assets().mount_source("game", *pack);
}

// 运行时使用 engine.assets().request({"game://textures/player.png", ""})。
```

包保持只读，生命周期由 `AssetSystem` 持有。processor 和 loader 收到解压后的源字节及包内逻辑路径。需要操作系统绝对路径的导入器应走普通目录入口。包内依赖仍通过 URI 查找。包加载省去磁盘 artifact 缓存，避免将加密包的内容写进普通缓存。

`AssetPack::open()` 默认给每个包最多 8 MiB 的共享解码块缓存，按需分配，主要服务小资源和不对齐读取。可在第三个参数指定字节数，传 `0` 关闭缓存，每个包可配置到 64 MiB。连续的整块读取合并为每批最多 16 个块，解码直接写入目标缓冲，整块读取绕过解码缓存。`AssetPack::read_at()` 可直接写入调用方的缓冲。内置类型处理器把原有缓冲移交给加载器，资源数据由运行时持有。

需要加密发布时，调用 `AssetPack::build(files, "source://", "vault://game.shpak")`，其中 `vault` 是通过 `mount_encrypted()` 打开的目录。打包器流式读取源数据，直接向 VFS 写出先压缩再加密的块。运行时挂载同一加密目录后，`AssetPack::open()` 通过相同的 URI 接口打开包。密钥保管见 [Windows VFS](WindowsVfs.md)。

## Windows 客户端在线更新

为每个要独立更新的内容包配置一个资源 URI scheme 和专用的可写缓存目录。游戏首次启动可以直接使用随客户端交付的包。首次联网检查在引擎启动后立即执行，之后默认每 5 分钟检查一次。以下配置需要替换为游戏自己的 CDN 地址、公钥和当前用户目录。

```cpp
shinkou::EngineConfig config;
shinkou::assets::AssetUpdateConfig updates;
updates.scheme = "game";
updates.channel = "stable";
updates.compatibility = "content-1";
updates.bundledPackUri = "project://game.shpak";
updates.bundledVersion = 1;
updates.cacheDirectory = gameLocalAppData / "asset-updates" / "stable" / "game";
updates.repositoryUrl = L"https://cdn.example.com/game/stable/";
updates.publicKey = gameAssetSigningPublicKey;
config.assetUpdates.push_back(updates);
shinkou::Engine engine(config);
```

游戏始终用 `game://...` 请求资源。更新器在后台下载包，验证清单签名、兼容性、版本和包的 SHA-256，再通过 VFS 原子写入本地安装记录并切换挂载。下载以固定大小的缓冲流式写入磁盘。当前包和下载槽分开存放，断网、校验失败或写入失败时继续使用当前内容。重启后优先使用已验证的缓存包，缓存损坏时回到随客户端交付的包。一个缓存目录由一个客户端进程写入，其他进程可读取已安装内容。

资源系统自动重载内存中受影响的资源及其依赖方。旧句柄可读取原资源直到新一代就绪，已取得的 `shared_ptr` 按照原有生命周期继续可用。游戏可订阅 `AssetEventType::Reloaded` 并按原 URI 获取新句柄，在帧边界换入自己的纹理、音频或场景实例。引擎每帧调用 `assets().poll()` 派发事件。单个资源导入失败会发布 `Failed` 事件，原有资源继续可用。

`engine.asset_updater()->status()` 提供当前包版本、检查状态和最近一次错误，`check_now()` 可提前发起检查。每次只下载版本升级的包，传输单位为整个压缩包。可以把频繁变动的配置、活动内容或关卡拆成独立 scheme，控制每次下载量和重载范围。在线发布使用普通压缩 `.shpak`，支持使用加密包作为随客户端交付的回退包。需要更换原生客户端或升级资源 ABI 时，请使用匹配的客户端构建和兼容标识。

### 签名与发布

用 PowerShell 7.4 或更新版本运行发布脚本。生成密钥时保存受密码保护的 PFX，脚本打印供客户端固定的十六进制公钥。发布机保管 PFX，CDN 仅读取发布目录。

```powershell
./Tools/AssetPack/Publish-AssetUpdate.ps1 -GenerateKey -SigningKey C:/release-keys/game.pfx
./Tools/AssetPack/Publish-AssetUpdate.ps1 -SigningKey C:/release-keys/game.pfx `
    -AssetPackTool ./out/build/release/shinkou_asset_pack_tool.exe `
    -Pack ./game-v2.shpak -OutputDirectory ./publish/game/stable `
    -Scheme game -Channel stable -Compatibility content-1 -Version 2
```

先上传带版本和摘要的 `pack-*.shpak`，确认它在 CDN 上可读后，再发布 `manifest.shupdate`。HTTPS 地址应直接提供两个文件并保留包的原始字节。为清单设置较短的 CDN 缓存时间。每次内容变更都增加版本。同一内容可以生成新的有效期，但已经发布的版本必须沿用原包。需要恢复旧内容时，把它用更高版本重新签名发布。缓存的安装包可离线使用，远程清单过期后需要重新签发才能用于新的安装。

## 格式与校验

- `SHKPACK1` 有序索引记录每个文件的包内路径和逻辑大小。读取范围由索引定位，再由 VFS 解压相交的 64 KiB 块。
- 普通 LZ4 包以 XXH32 校验索引和各块，Deflate 及存储包继续使用 CRC-32。加密包以 AES-256-GCM 认证索引和各块，在送入解码器之前验证认证标签。旧版 Deflate 包可以直接加载，旧版读取器需要升级才能打开新的 LZ4 包。
- 读取器检查路径、同名冲突、索引范围、数据块边界和精确解压长度。包的逻辑总量最多 64 GiB，索引最多 32 MiB，条目上限为 131,072。
- miniz 固定至 3.1.2，包含针对 `tinfl_decompress` 的无限循环修复。 [miniz 3.1.2 发布说明](https://github.com/richgel999/miniz/releases/tag/3.1.2)
