# Paperclip 架构与开发约定（v2）

> 本文是团队协作的唯一事实来源。改接口前先看这里；写代码前先读自己的头文件。

## 1. 目标

Paperclip 是一个**本地视觉优先的 Windows 电脑操作 AI**：

1. **本地视觉引擎**：不靠云端多模态模型"猜坐标"，用 DXGI 采集 + 自研 CV + Windows UIA 元素树 + 本地 OCR，
   把"点击保存按钮"变成"点击元素 #37（bounds 精确、可验证、可回放）"。
2. **闭环验证**：每个动作后本地验证（像素差异 / UIA 状态变化 / 窗口变化），失败自动重试或换候选。
3. **串行任务 / 玩游戏**：高帧率采集 + 输入录制回放 + 视觉状态机，支撑重复性 UI 流程与游戏操作。
4. **ImGui Studio**：实时画面 + 元素叠加 + grounding 候选排序 + 动作日志 + 录制回放 + 基准测试。
5. 第一阶段对标：DSH（DeepSeek Harness）级别的 computer-use 能力。

## 2. 工具链（已部署，不要另装）

| 项目 | 值 |
|---|---|
| 编译器 | `g++` MinGW-w64 GCC 16.2.0（在 PATH） |
| 构建 | `cmake` + `ninja`（在 PATH），C++17 |
| 构建命令 | `.\scripts\build.ps1`（或 `cmake --build build -j`） |
| Python | `python` 3.12（脚本/测试用） |
| 图形 | D3D11 + DXGI 1.2 + ImGui 1.90.1（`third_party/imgui`） |
| 采集 | DXGI Desktop Duplication（已验证可用，1920x1080，~14ms/帧）+ GDI 兜底 |
| 可访问性 | IUIAutomation（`uiautomationclient.h` 已在 MinGW 头文件中） |
| OCR | Windows.Media.Ocr（WinRT；系统语言 zh-Hans-CN，PowerShell 实测 ~59ms/帧） |
| 网络 | libcurl（`third_party/curl`） |
| 存储 | SQLite（`third_party/sqlite`，编译进静态库） |
| 图片 | stb（`third_party/stb`，PNG/JPEG 编解码） |
| JSON | nlohmann/json（`third_party/json`） |
| 系统 | Windows 10 专业版，40 逻辑核，16GB，GTX 660，1920x1080 @ 100% DPI |

**没有 git。** 改动前不要幻想可回滚；写新文件为主，改别人文件前必须沟通。原始 v1 代码保留在 `legacy/v1/`
和 `<仓库>\_baseline_snapshot`。

## 3. 目录与文件归属（写作用域，严禁越界）

```
CMakeLists.txt                  lead
scripts/*                       lead
include/paperclip/**            lead（冻结接口，改需 lead 同意）
third_party/**                  已归置，不要动
apps/paperclip_inspect.cpp      lead
apps/paperclip_cli.cpp          agent-core
apps/paperclip_studio.cpp       studio-ui
src/core/*                      lead（log/util/config 已实现）
src/net/*                       lead（base64/http/model 已实现；png 编码在 image.cpp）
src/vision/image.cpp            lead
src/vision/elements.cpp         lead（Element/角色/快照模型，已完成）
src/platform/win/input.cpp      platform-win
src/platform/win/screen.cpp     platform-win
src/platform/win/process.cpp    platform-win
src/vision/capture_dxgi.cpp     platform-win
src/vision/cv_basic.cpp         vision-cv-a
src/vision/cv_binary.cpp        vision-cv-a
src/vision/cv_detect.cpp        vision-cv-b
src/vision/cv_match.cpp         vision-cv-b
src/vision/cv_diff.cpp          vision-cv-b
src/vision/elements.cpp         lead（Element/角色/快照模型，已完成）
src/vision/uia_win.cpp          vision-sense
src/vision/ocr_win.cpp          vision-sense
src/vision/resolver.cpp         vision-ground
src/vision/verifier.cpp         vision-ground
src/vision/memory.cpp           vision-ground
src/vision/recorder.cpp         vision-ground
src/vision/engine.cpp           vision-ground
src/agent/*.cpp                 agent-core
src/studio/*.cpp                studio-ui
tests/test_<area>.cpp           对应模块 owner
tests/probes/probe_<area>.cpp   对应模块 owner
docs/**                         lead
```

## 4. 模块依赖图

```
apps (cli / studio / inspect)
  ├─ pc_agent   ── agent loop + tools + container
  │    └─ pc_vision ── engine(采集+UIA+OCR+CV+resolver+verifier+memory+recorder)
  │         ├─ pc_platform ── Win32 输入/窗口/GDI 采集/进程
  │         ├─ pc_net      ── curl / model client / png
  │         └─ pc_core     ── log / util / config / image
  └─ pc_studio  ── ImGui + DX11 面板
```

## 5. 构建与自测

> **多人并行编译规则（重要）**：每个 agent 使用**自己的**构建目录，禁止共用 `build/`（Ninja 会因
> build.ninja 重新生成竞争而报 `failed recompaction: Permission denied`）。统一用 helper：

```powershell
# 每个 agent 自己的目录（把 -Dir 换成你的名字，如 platform / cv-a / cv-b / sense / ground / agent / studio）
.\scripts\abuild.ps1 -Dir platform -Target pc_platform
.\scripts\abuild.ps1 -Dir studio   -Target probe_studio
```
产物在 `build-<Dir>\bin\`。lead 的集成构建在 `build/`（`.\scripts\build.ps1`）。

```powershell
# 全量（lead 集成用）
.\scripts\build.ps1
# 只编译某个库（快速迭代）
cmake --build build-<dir> --target pc_vision -j 16
# 探针（每个模块 owner 必须有可运行证据）
.\scripts\abuild.ps1 -Dir cv-a -Target probe_cv ; .\build-cv-a\bin\probe_cv.exe
# 单元测试（待全部模块就绪）
.\scripts\abuild.ps1 -Dir lead -Target pc_tests ; .\build-lead\bin\pc_tests.exe
cmake --build build --target paperclip_inspect -j 16 ; .\build\bin\paperclip_inspect.exe --query "保存"
```

探针目标（已在 CMakeLists 定义好，main 由各 owner 写）：

| 目标 | 链接库 | owner |
|---|---|---|
| `probe_platform` | pc_platform | platform-win |
| `probe_cv` | pc_core | vision-cv-a |
| `probe_cv2` | pc_core + pc_vision | vision-cv-b |
| `probe_sense` | pc_vision | vision-sense |
| `probe_ground` | pc_vision | vision-ground |
| `probe_agent` | pc_agent | agent-core |
| `probe_studio` | pc_studio | studio-ui |

**注意**：静态库按需链接对象。`probe_sense` 只用 UIA/OCR 时不会拖入 engine.cpp，所以可以独立验证。

## 6. 接口约定（已冻结）

所有公共头在 `include/paperclip/`。要点：

- **`vision/image.h`**：`Image` 是引用计数、共享 buffer 的图像容器（BGRA8/RGBA8/RGB24/GRAY8）。`Frame` 附带桌面原点与光标信息。坐标统一规则：
  - `Element.bounds` / CV 结果 / OCR 结果 = **帧内图像坐标**
  - `Element.screenBounds`、`Frame.screenOrigin`、`PointI` 屏幕点 = **桌面物理像素坐标**
  - 调用 `Snapshot::reindex()` 刷新 `screenBounds`。
- **`vision/cv.h`**：自研 CV 基元。全部输入 GRAY8（除 `dominantColor`/`isFlatRegion`/`saliencyMap` 接受任意格式）。
  返回 `Image` 时补全宽高与 stride；GRAY8 二值图约定 0=背景，255=前景。
- **`vision/uia.h`**：`UiaModel::refresh()` 生成 `Element` 数组（`source=Uia`，`caps` 按 pattern 填），
  动作方法按 elementId 操作（内部保存 COM 元素引用）。
- **`vision/ocr.h`**：`OcrEngine::recognize(Image)` → `OcrLine`（图像坐标）。内部负责缩放与坐标还原。
- **`vision/engine.h`**：`VisionEngine` 是唯一门面，agent/studio 只用它。`perceive()` 要并行/流水线，
  目标 1080p 全量 < 120ms（UIA ~15ms / OCR ~60ms / CV ~30ms）。
- **`agent/tools.h`**：工具注册表 + 宽容解析（JSON 为主，XML 标签兼容；另有一个宽松方言给丢括号的小模型）。
  工具说明按章组织（`chapter` / `doc` 字段 + `promptManualIndex()` / `manualSection()`），系统提示词只带目录，
  细节由 `help` 工具按需加载。
- 头文件里**不要加新的公共头依赖**；需要改接口先发消息给 lead。

## 7. 编码规范

- C++17，无异常(不用 try/catch 做流程控制)，无 RTTI 依赖，STL 够用；**不引入新第三方库**（除非 lead 同意）。
- 每个实现文件顶部一行注释：`// paperclip/src/vision/xxx.cpp`。
- 中文注释 OK（源码 UTF-8）。**不要用 PowerShell 改写源码文件**（会破坏 UTF-8），一律用 write/edit 工具。
- 日志：`PC_LOGI("vision", "...%d", x)`，tag 用模块名。
- 线程：采集/感知可能多线程；共享状态用 mutex 或消息队列，**不要在 COM/UIA 线程间传原始指针**。
- 错误处理：返回 bool/错误字符串，不要 abort；`lastError()` 模式参考头文件。
- 性能目标（1080p）：采集 ≤ 8ms/帧（DXGI 读回）、CV 单遍 ≤ 15ms、UIA 全桌面 ≤ 30ms、OCR ≤ 80ms。

## 8. 安全红线

- **禁止**对真实用户正在操作的窗口发送输入做测试：不要 SendInput 真实点击/打字（除非用户自己的任务明确要执行）。
  所有交互测试只对准自己 `CreateWindowExW` 创建的测试窗口。
- `platform::InputGuard::setDryRun(true)` 必须在测试/probe 中启用。
- 不改系统设置、不装全局软件、不动 `D:\MyEngine`、不动 `legacy/`。

## 9. 完成定义（每个 owner）

1. 代码编译通过：`cmake --build build --target <lib>` 零 error。
2. 有一个可运行探针（`probe_*` 或 `tests/test_*.cpp`），能打印实测数据（耗时/正确性）。
3. 把自己的进展/坑写进 `docs/STATUS.md`（append 到自己的小节）。
4. 向 lead 汇报：改了什么、怎么验证、遗留风险。
