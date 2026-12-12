# IME（微软拼音）中文输入测试步骤

Studio 使用自绘 ImGui 输入框，微软输入法的候选框位置和预编辑串由应用侧回调驱动。
以下为手动验收步骤（IME 无法在自动化 probe 里模拟，需要真实键盘输入）。

## 前置
1. 构建：`cmake --build build --target probe_studio paperclip_studio -j 8`（或 `.\scripts\abuild.ps1 -Dir studio -Target probe_studio`）。
2. 启动：`build\bin\paperclip_studio.exe`（或 `build-studio\bin\paperclip_studio.exe`）。
3. 输入法：Win+Space 切到「微软拼音」，确保任务栏显示「中」。
4. 字体：确认日志有 `CJK font loaded: C:\Windows\Fonts\msyh.ttc (16px, full range)`；
   若日志出现 `no CJK font found`，说明系统缺字体，中文会显示为 `?`。

## 用例 1：候选框跟随输入框
1. 点击底部聊天输入框（多行，占位提示 `Enter 发送 · Shift+Enter 换行`）。
2. 输入拼音 `baocun`，不要按空格。
3. **预期**：候选框出现在输入框光标正上方/附近（不是屏幕左上角），且随输入内容移动；
   窗口拖动或输入框在窗口中滚动后重新点击输入框，候选框仍应跟随。
4. 按空格上屏「保存」。

## 用例 2：中文长句 + 标点
1. 输入 `nihao，zhongwen shuru ceshi，baocun quxiao`（中文标点用 Shift+, / Shift+.）。
2. **预期**：输入框显示「你好，中文输入测试，保存取消」，无 `?`、无乱码。
3. 按 **Shift+Enter** 换行 → 应插入换行而不是发送。
4. 按 **Enter** → 应发送消息（气泡显示完整中文）。

## 用例 3：生僻字 / 4 字节字符
1. 输入 `你好𠮷龘䶮`（𠮷 = U+20BB7，龘 = U+9F98，䶮 = U+4DAE；可用输入法手写/生僻字面板输入）。
2. **预期**：BMP 生僻字（龘/䶮）完整显示（正文图集已用 `GetGlyphRangesChineseFull`）。
   `𠮷` 属于 CJK 扩展 B（U+20000 以上），需要 ImGui 以 `IMGUI_USE_WCHAR32` 编译
   （当前 CMake 尚未加该宏，见 STATUS「遗留」）；未开启时该字符会显示为方框，但不会崩溃。
3. 4 字节 emoji（如 😀）同上，需要 `IMGUI_USE_WCHAR32` + 合并 Segoe UI Emoji 字体。

## 用例 4：IME 回车不误发送
1. 输入拼音后直接按 Enter（候选框打开、还未选词）。
2. **预期**：Enter 只确认候选词，**不会**发送消息。
   （实现：`studioImeComposing()` 通过 `ImmGetCompositionStringW(GCS_COMPSTR)` 检测未上屏的组合串，
   输入框的 Enter 发送逻辑在该状态下跳过。）

## 已知限制
- ImGui 1.90 不显示输入法预编辑串（拼音字母），只有系统候选窗口；上屏后文字才进入输入框。
  如需显示拼音串，需处理 `WM_IME_COMPOSITION` 的 `GCS_COMPSTR` 并自行绘制（未实现，非必须）。
- 自动化回归：`probe_studio --frames 200` 会用 `PC_STUDIO_INPUT_TEXT` 注入测试串并截图，
  可验证字体渲染（`UserData/studio_ime.png`），但无法验证候选框位置，需按上文手动步骤。
