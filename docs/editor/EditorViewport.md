# 世界视口与高 DPI

Windows 报告物理客户区大小和 DPI。界面逻辑像素乘以系统 DPI 与用户缩放的乘积后得到目标像素。窗口输入、拖放、QA 区域与离屏纹理使用同一转换。渲染比例只改变世界纹理分辨率，保持工具栏和文字的物理清晰度。

场景使用 EditorViewportController 的编辑相机。游戏视图从世界提取活动相机。两者分别持有 EditorWorldViewport、颜色和深度目标。切换标签仅绘制当前可见的视口。没有活动相机时游戏视图显示提示。

相机投影和物体拾取使用相同的宽高比。渲染前先处理交互，再同步世界矩阵与模型实例。模型资源按对象与资源标识缓存。编辑器把场景纹理、可选的游戏纹理或模型预览交给 [最终合成通道](EditorRendererBackends.md)。

[操作说明](EditorViewportInteraction.md) · [界面性能](EditorUiPerformance.md)
