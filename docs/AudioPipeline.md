# Shinkou 音频管线

## 实施与验收计划

本轮仅改音频库、原生音频工具及专属测试。保留旧工程的聚合初始化顺序、默认拒绝超额声部、可选 miniaudio 及第三方后端接口。

| 顺序 | 工作项 | 验收依据 |
| --- | --- | --- |
| 1 | 盘点旧产物，限定清理范围 | 只清理忽略目录内可重建的音频对象、依赖文件和本轮验证产物，保留原素材和依赖缓存 |
| 2 | 拆分设备、声部与浮点混音，预分配工作区，图快照按音频块发布 | 回调没有引擎互斥锁、分配、析构和文件 I/O。离线与设备路径使用同一混音器 |
| 3 | 完成轨道、总线、主输出、发送、返回、侧链、静音、独奏、推子和时间曲线 | 计算顺序可验证，拒绝环、失效句柄和非法曲线时继续播放旧图，空输入保留尾音 |
| 4 | 声部生命周期、资源复用、优先级、限流、空间参数、按帧调度 | 停止和淡出能回收，池满策略可选，销毁轨道和重启后旧句柄失效 |
| 5 | 扩充滤波、动态、空间与调制处理，加入效果参数元数据、旁路和插件扩展 | 离线与实时输出可比，参数越界、非有限样本、跨块状态有小规模回归用例 |
| 6 | 音频解码、采样率和声道转换、WAV 导出 | 短音频回读，验证格式与异常容器，保持外部编解码器可选 |
| 7 | 混音快照、效果预设、原生试听工具、电平与性能诊断 | 预设可往返，能定位轨道、总线和主输出的电平、削波和处理耗时 |
| 8 | 低干扰验收 | 复用本地头文件，单任务、无设备、短样本验证。保留另行运行的压力和听音检查清单 |

完整硬件矩阵、持续拖动参数、长时间播放、多设备切换、不同 DPI 的界面观察和延迟基准留给专门的验收窗口。短测试不能证明持续吞吐量或无爆音。

## 从播放到输出

1. `AudioSystem` 按归一化路径和流式标志缓存资源。短音效可用 `preload=true` 提前解码并持有到卸载。长音乐使用 `streaming=true`，此时跳过预解码。Windows 文件打开使用宽字符路径。
2. `AudioBackend.cpp` 管理声部、资源管理器和设备。miniaudio 负责解码、声像、音调、空间化及播放时间。每个声部只输出到一个输入，包括直达主输出的声音。
3. `AudioMixer.cpp` 汇总轨道和总线输入，按依赖顺序执行插入链、推子前发送、自动化增益、声像平衡、推子后发送及主路输出。主输出最后执行。没有输入时仍处理静音块，使延迟和混响自然衰减。销毁轨道会停止该轨的声音、移除关联发送和侧链并丢弃该轨尾音。需要保留的尾音宜放到长期存在的返回通道。
4. `AudioDSP.cpp` 为实时和离线处理提供同一套浮点 DSP。主输出不强制限幅。要控制输出峰值，请把 Limiter 放到主链末尾，主推子及其自动化保持在单位增益以下或等于单位增益。
5. `AudioSceneSystem` 按资源句柄计数，隔离同一路径的流式及预解码版本。实时更改音量、音调、循环和空间参数保留播放进度。切换资源、流模式或直达总线时重建绑定。

## 示例：对白压低配乐，配乐并行送入混响

以下代码在已经初始化的 `AudioSystem &audio` 上执行。独立返回轨可以避免和其他直达总线的声音一起进入混响。保存轨道句柄，后续更新复用它。

```cpp
using namespace shinkou::audio;
const auto room = audio.create_track({"Room return", AudioBus::Master});
if (!room || !audio.supports_mixing())
    return;
auto snapshot = audio.mix_snapshot();
auto &music = snapshot.buses[static_cast<std::size_t>(AudioBus::Music)];
music.sidechain = {AudioBus::Voice};
AudioEffectDesc duck{AudioEffectType::Compressor};
duck.name = "Dialogue duck";
duck.thresholdDb = -20;
duck.ratio = 4;
duck.releaseSeconds = 0.25f;
music.effects.push_back(duck);
music.sends.push_back({{AudioBus::Count, room}, 0.18f, false});
AudioEffectDesc reverb{AudioEffectType::Reverb};
reverb.name = "Room";
reverb.wet = 1;
snapshot.find_track(room)->strip.effects = {reverb};
snapshot.buses[0].effects.push_back({AudioEffectType::Limiter});
const auto t = audio.diagnostics().mixedFrames;
music.automation = {{t, 0.4f}, {t + audio.config().mixFormat.sampleRate, 1.0f}};
if (!audio.apply_mix(std::move(snapshot), 128)) {
    audio.destroy_track(room);
    return;
}
```

快照可复制、编辑、恢复，必须包含当前全部轨道的有效句柄。轨道可改主总线。发送目标可以是轨道或总线，`dryGain=0` 关闭主路，`preFader=true` 从插入后、推子前取信号。压缩器和噪声门使用指定通道的推子后信号，无侧链时检测自身。主输出禁止发送和独奏。即使发送电平为零，该依赖仍参加环检测，移除发送才能断开连接。验证失败保留上一份快照，错误见 `last_error()`。

轨道独奏会屏蔽其他轨道及所有直达输入，总线独奏只放行选中的子总线，直达主输出的通道保留。两层独奏可叠加，返回通道也须经过对应独奏选择。静音影响推子前、后发送。推子增益曲线使用递增的绝对帧，点间线性插值，区间外保持首尾值。快照的 `rampFrames` 用于已有通道的推子、平衡、主路与对应发送电平。删除路线、改侧链源或移除插入时按块切换，需渐隐时先把发送电平或效果的 `mix` 降至零。

## 实时线程与资源预算

- 仅一个控制线程调用 `AudioSystem`、修改快照、读表和创建插件。单个音频线程执行 `AudioMixer::process`。停止读者后再销毁混音器。控制端查询的快照是最后提交的配置，电平是最近处理的观测值。
- 控制端对主路、发送和侧链一起拓扑排序，分配 DSP 状态，并用一个原子索引交接。四个槽位分别用于控制端、待应用、当前处理和上一块的状态。连续编辑只保留待应用的最新版。旧链缓冲在块边界交换，由控制端回收。回调不复制共享所有权、不等待控制端。插件和外部设备驱动需要遵循各自的实时约束。
- 默认 48 kHz、立体声、512 帧、128 个声部、64 条轨道。单块时间预算约 10.67 ms，这不等于端到端延迟。可缩小 `audioThreadBufferFrames` 和 `maxTracks`，或关闭 `enableMeters` 以减少工作量。混音格式固定交错 Float32，`outputChannels` 决定通道数。
- 混音器支持 8–384 kHz、1–32 声道和 1–16384 帧的块。工作区为 `(6 + maxTracks) × 帧数 × 声道数 × 4` 字节，最多 64 MiB。默认约 280 KiB。miniaudio 还需要输入缓存，当前后端最多 248 条轨道，实际可用通道数受设备限制。
- 每条通道最多 64 个插入、64 路发送、65536 个曲线点。单张图的内置效果状态及延迟线按 64 MiB 预算预检。多份快照可能同时驻留，未改动的效果链共享状态。插件自己的内存、声部数据源、素材和转换缓冲另计。
- `bus_meter` 与 `track_meter` 返回块输入峰值、输出峰值、RMS、累计超过满幅的样本数及处理毫秒数。`diagnostics()` 报告混音帧数、最近和最大混音耗时、超预算块、拒绝图、声部丢弃及抢占。计时只覆盖混音器，`underruns` 只记录混音节点的异常短块或处理失败，驱动缺帧和底层解码总帧数无法据此推断。

## 声部、空间和传输

生成的测试音或程序音效可用 `audio.load_pcm(std::move(pcm))` 直接加载。输入应为与混音采样率一致的交错 Float32，所有样本必须有限。每次调用生成一个独立资源句柄，多次播放同一资源共享样本并各自维护游标。卸载时停止关联声部，后端在声部分离后释放样本引用。内存音频无需路径，不使用流式读取。

- `voicePolicy` 默认拒绝超额请求。启用 `StealLowestPriority` 后优先回收已结束的声部，再从优先级不高于请求的非保护声部中选择最低者，同级按最早创建排序。`maxInstances` 为该次请求的同资源并发上限，零表示不限。抢占会立即停止旧声部，建议预加载关键短音效。
- 每帧调用 `update`，回收已停止、自然结束和淡出完成的声部。暂停与停止分开。播放位置可查询、跳转，支持运行中切换循环。`startFrame` 对应引擎绝对帧，`loopBeginFrame` 到 `loopEndFrame` 是按解码后混音采样率计算的左闭右开区间，结束帧为零使用整个文件。
- 引擎坐标为 +Z 向前，后端统一转换方向、位置和速度。可设置反比、线性、指数或关闭衰减，方向锥用弧度，多普勒系数可设为零。远距离虚拟化默认关闭，启用后只对已知长度、无局部循环的空间声部生效。超出 `maxDistance` 后挂起混音，按混音时钟和音调推进，返回时定位恢复。虚拟声部保留槽位和数据源，恢复精度受解码器寻址能力影响。

## 效果、预设和离线工作流

| 类别 | 内置处理器 |
| --- | --- |
| 电平、立体声 | Gain、Pan、StereoWidth、MakeUpGain |
| 滤波、均衡 | LowPass、HighPass、BandPass、Notch、ParametricEq、LowShelf、HighShelf |
| 动态 | Compressor、NoiseGate、Limiter |
| 空间和调制 | Delay、Reverb、Chorus、Flanger、Tremolo |
| 非线性 | Saturation、SoftClip、Distortion |

效果使用 `name` 标识，建议同一条链内唯一。相同类型和名称可在重排时继承历史，无名效果按原位置匹配。全局 `mix` 与延迟类 `wet` 相乘，`bypass` 旁路，`smoothingSeconds` 控制兼容参数变化的渐变。范围和单位见 `audio_effect_parameters()`。Delay 最大 2 秒，Reverb 使用四条反馈延迟线，Limiter 使用采样峰值。自定义效果通过 `IAudioEffectFactory` 在控制端创建。处理器原地处理最多 64 帧的子块，不能分配、阻塞、抛异常或保存临时指针。

用 [音频工具](../Tools/AudioMixerTest/README.md) 保存或读取版本化 `.skfx` 内置效果链。完整混音快照保存在内存中，含会话相关轨道句柄。自定义工厂对象、推子、路由以及运行中的尾音不写入效果预设。

- 设 `startDevice=false` 可通过 `render_offline` 拉取与混音格式相符的浮点块，建议按配置块长拉取并调用 `update`。这条路径无需打开设备。没有 miniaudio 时可直接给独立 `AudioMixer` 输入 PCM，静默后端只提供控制和状态。
- `AudioCodec` 可独立读写 WAV，支持常规 PCM、浮点及多声道扩展头。可导出 Int16、Int24、Int32、Float32，整数可选三角分布抖动。离线默认加窗 sinc 重采样，可选线性插值。声道矩阵按目标声道 × 输入声道逐行排列。B 格式变更声道数需显式矩阵。解码和转换默认每份逻辑 PCM 上限 512 MiB，建议按项目调小。RIFF 文件大小受 32 位长度字段限制。
- 压缩音频可用性取决于 miniaudio 编译配置。显式调用 `transcode_ffmpeg` 需要本机可用的 FFmpeg，使用独立参数启动进程，不能在音频回调中调用。

## 验证范围

独立构建入口见 [Tools/AudioMixerTest](../Tools/AudioMixerTest/README.md)。`shinkou_audio_tests` 合并旧接口、22 种效果分块一致性、尾音和旁路、自定义处理、混音图、无设备播放、虚拟化、流式与区间循环、WAV、预设和异常输入检查。场景绑定依赖完整引擎，由 `shinkou_audio_scene_system_tests` 单独覆盖。压力和硬件验收请另选空闲时间，记录设备、采样率、块长、实际声部与效果数，以及回调耗时分位数和实际听感。
