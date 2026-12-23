# 类型化检查器

EditorUiModel 保留反射字段标识、组件、编辑值、范围与候选项。EditorPanels 根据数据类型选择控件。布尔值使用开关，向量逐轴输入或拖动，文本与数值可用 Enter 提交，Esc 放弃。组件标题可折叠。切换对象会放弃仍在输入的旧字段内容，避免写入新的对象。

EditorInspectorController 按所有者与组件解析属性绑定。单次编辑和拖动共用同一套事务。拖动开始时记录原值，结束时合并为一项撤销记录，取消时恢复原值。属性历史按组件与对象身份检查，场景恢复时重新绑定。构建配置由独立的构建文档处理。

## Transform

位置与缩放使用局部坐标。检查器以角度显示 XYZ 欧拉旋转，场景仍保存归一化四元数。`editorGet` 与 `editorSet` 负责转换。列向量约定下的旋转顺序为 `Rx * Ry * Rz`。重新加载可能得到等价的另一组角度。设置器拒绝非有限数与零长度四元数。

## 扩展与测试

[EditorUI](EditorUI.md) 说明自定义面板画布。运行 `shinkou_editor_presentation_tests` 和 [窗口脚本](../../Tools/UiCapture/EditorInteraction.txt) 可检查逐轴布局、键盘编辑、拖动及撤销。
