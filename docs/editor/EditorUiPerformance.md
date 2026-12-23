# 编辑器性能与观测

EditorHierarchy 按层级版本、筛选条件和展开状态缓存可见树，选中对象不会重建整棵树。EditorAssetBrowser 共用文件版本和目录状态。两个列表都用 `ui::visible_range` 限制控件和文字提交量。检查器读取异步生成的不可变资源快照。

EditorSurface 按物理帧缓冲尺寸复用位图、画刷和上传纹理。文字格式按字号与对齐方式缓存。绘制列表内容与尺寸均未变化时跳过栅格化和上传，世界图像仍由 GPU 每帧合成。动态曲线、视频或拖动会使界面发生变化，当前实现会重新栅格化和上传整张界面纹理。

## 验证方法

- `shinkou_editor_ui_performance_tests` 对 10,002 个对象检查末行滚动、筛选、展开、删除、选择和不同缩放下的命中。
- 设置 `SHINKOU_UI_METRICS_PATH` 后退出编辑器，查看 CSV 中不同工作负载的 P50、P95、峰值、上传量与缓存命中。首次编译着色器与稳定运行要分开分析。
- 在临时项目中运行 [原生窗口回归](../../Tools/UiCapture/README.md)。`SHINKOU_UI_QA_SNAPSHOT` 与 `set_ui_qa_enabled(true)` 可打开区域记录，日常使用默认关闭。生产输入不依赖 QA 字典。
- 项目内 `Saved/Editor/Logs/LastRun.txt` 记录后端、帧数、有效缩放、绘制命令数、文字数和各通道计时。GPU 时间为零时可能尚未收到计时结果。
