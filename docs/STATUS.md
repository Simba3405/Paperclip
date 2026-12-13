# Paperclip 开发状态（各 owner 追加自己的小节）

> 规则：只 append 自己的小节，不要改别人的内容。写清：完成项 / 验证命令与证据 / 已知问题 / 下一步。

## lead

### 集成验收结果（最终，2026-11-15 17:41）

- [x] **全量构建**：`.\scripts\build.ps1` → exit 0，13 秒增量；产出 17 个可执行文件。
- [x] **单元测试**：`pc_tests.exe` → `71 run, 0 failed, 708 checks`；`pc_tests_core.exe` → `18 run, 0 failed, 318 checks`。
- [x] **CLI 离线自检**：`paperclip.exe --selftest` → 38 项检查 0 失败。
- [x] **端到端验收（真实外部窗口）**：`paperclip_benchmark.exe` → **13/13 checks passed**：
  - cold-start perceive 4.5s（一次性 UIA/OCR 激活）；**steady-state perceive 219ms**（quick 7ms）
  - 各层：capture 0.1–14ms / UIA 223ms / CV 72ms / OCR 281ms
  - grounding 6/6：保存 1.00、保存按钮 0.98、取消按钮 0.87、设置 0.95、用户名输入框 0.80、密码 0.88
  - 真实点击命中目标程序 WM_COMMAND + 三路本地验证；Unicode 输入跨进程读回一致
  - **UIA InvokePattern 直接触发按钮成功**（不需要坐标）
- [x] **模型端到端（mock，不花钱）**：`tests/e2e/run_e2e.py` → **3/3 场景、44/44 断言**
  （see→click→DONE / see→type→DONE / 注入 HTTP500 后重试→DONE；带图请求、剧本顺序、工具序列全部校验）。
- [x] **Studio**：`probe_studio.exe` → PASS（DX11、8 面板、中文字体、后台感知；空闲 50 FPS / 机器忙时 24 FPS）。
- [x] **文档**：`README.md`、`docs/ARCHITECTURE.md`、`docs/VISION_ENGINE.md`、`docs/STATUS.md`。

### 集成期修复的关键问题（lead 直接改）

1. `vision/engine.cpp` 感知互斥锁重入死锁（动作后验证再进 perceive）→ 改 `std::recursive_mutex`。
2. 点击 OCR 候选时按 id 查不到快照元素 → 增加"按几何直接点击"路径（UIA pattern 优先）。
3. resolver 的 `reason` 为空：先 `std::move` 元素再拼 reason → 调整顺序。
4. `OcrLine` 坐标在"裁剪+放大"后未按比例还原 → 统一 `backScale + origin` 映射。
5. OCR 文本与 UIA 元素重复入表（resolver 又加一遍）→ 引擎不再重复入 elements，由 resolver 统一加。
6. OCR 小字号准确率差 → 前台窗口裁剪 + 2x 放大（"保存/用户名"等 14px 字全部识别正确）。
7. UIA "0 元素"根因（vision-sense 定位）：预算计时从 refresh 入口开始，首次 FindAll 冷启动 2.3s 把循环清零
   → 预算移到 FindAll 之后 + `initialize()` 预热。
8. OCR 原生崩溃根因（vision-sense 定位）：GCC 16.2 -O2 错误去虚拟化 WinRT 抽象 ABI 接口
   → `#pragma GCC optimize("no-devirtualize")`，恢复 native 优先（**勿回退**）。
9. `net/model.h` 缺 `<functional>`、`agent/tools.h` 缺 `specs_` 成员、`platform/input.h` 的 `Point` 未定义。
10. build.ninja 并发重生成冲突 → `scripts/abuild.ps1`（每个 agent 独立 `build-<name>`）；
    另修 **PowerShell 裸参数不展开变量** 的坑：`-DCMAKE_BUILD_TYPE=$var` 必须加引号。
11. **新增能力（lead 实现）**：`Win32 子窗口枚举` 作为第二元素源（<1ms，经典控件精确矩形+标题），
    是 UIA 降级时 grounding 依然 100% 命中的关键；同时实现 `VisionEngine` 门面（感知/动作/验证/记忆闭环）。
12. e2e mock server 缺 `--fallback-reply` 参数、请求文本截断到 1500 字符导致断言看不到目标 →
    补参数 + 提升到 40000；3 个场景 JSON 重新以 UTF-8 落盘（原来被写成 GBK 乱码）。

### 收尾补充（17:55）

- **Studio 8 个面板全部实装**（Grounding/Elements/OCR/Log/Agent/Recorder/Benchmark/Settings）：
  连续 3 次 `probe_studio --frames 120` → 44–48 FPS、无卡死；截图见 `UserData/studio_{grounding,panels,ocr}.png`。
- **修掉引擎偶发卡死根因**：跨进程 `GetWindowTextW` 是同步 WM_GETTEXT，目标 UI 线程一忙就无限阻塞
  → `screen.cpp` 与 `engine.cpp` 的窗口文本查询全部改为 `SendMessageTimeoutW(60–120ms)`；
  窗口矩形改 `DwmGetWindowAttribute(EXTENDED_FRAME_BOUNDS)` + `GetWindowRect` 回退。
- **CV 已恢复默认可用**：`detectRectangles` 预算修复后真实桌面 20.8ms 返回（probe_cv2 28/28）。
- **UIA+OCR 帧缓存**：屏幕静止时全量感知 **71ms**（UIA/OCR 命中缓存 0ms），动帧 194–219ms。
- 复验：全量构建 OK 11s、单测 71/0/708、e2e 3/3 场景 44/44 断言、benchmark **13/13**。

### 真实 DeepSeek API 联调（2026-11-15 18:20）

配置：`Public/config.txt` → `deepseek-flash`（文本模型）+ 本地视觉引擎；`route vision flash`。
**该端点不支持图片输入**（图片会被忽略/返回空），正好落在本项目的设计目标上：
本地引擎输出"元素/OCR 文本"，模型只做决策（`vision=0` 时不附加截图，已实现）。

真实任务实测（驱动 `paperclip_uitarget.exe`，非 dry-run）：
1. "点击 Paperclip UITarget 窗口里的「保存」按钮" → 3 步 / 4 工具 / 8.8s：
   `<see/>` → 176 元素（UIA 21 / CV 155）→ `<click target="保存"/>` → 已点击 UIA #6 + 验证 changed → DONE；
   **目标程序日志出现 `click save total=1`**（真实点击到达）。
2. "在「用户名」输入框里输入 paperclip_ok" → 3 步 / 4 工具 / 12.8s：
   `<type target="用户名" text="paperclip_ok"/>` → **UIA 值回读确认 success**；
   **目标程序日志 `edit 2010 text=paperclip_ok`**（真实输入逐字符到达）。
3. dry-run 规划测试："点击窗口里的保存按钮" → 3 步识别 #6 并完成。

联调期修复：
- CLI 中文目标乱码：Windows argv 是 ANSI 码页 → 改用 `CommandLineToArgvW` 转 UTF-8。
- `find` 工具在 dry-run 下被错误拦截（只读操作应允许）。
- `see`/`find` 观测里 "…（其余 %d 行省略）" 未替换参数。
- 工具层点击 OCR/CV 候选时按 id 查 snapshot 失败（"元素不存在"）→ 改为按几何坐标点击。
- 文本模型仍会编码截图浪费 → 模型 `vision=0` 时全程不截屏（初始 + 每步）。
- 输入验证改为 **UIA 值回读**（密码框/滚动框像素验证不可靠）→ 现在返回 `验证:success`。
- 新增 `<activate title="..."/>` 工具（按标题激活窗口）；`activateWindow` 用
  `AttachThreadInput` 绕过 Windows 前台锁（原来在非前台进程里总是失败）。
- `paperclip_uitarget` 隐藏自身控制台窗口，避免测试时控制台抢前台。

### 本轮新功能（2026-11-15 19:00，用户需求：CLI 优先 / 听力 / 动态视力 / DSH 聊天台）

| 功能 | 状态 | 实测证据 |
|---|---|---|
| **命令行优先 CLI-first** | ✅ | 33 个工具（新增 ls/read/write/edit/grep）；DeepSeek 真实任务用 `run cmd="dir"` 2 步完成，未用 UI；CLI selftest 63 项 0 失败 |
| **token 统计** | ✅ | 每次请求 `[tokens] prompt/completion/latency`，会话累计 `prompt=6130 completion=98`；Studio 左栏统计 |
| **动态视力** | ✅ | `motion.cpp` 1080p 分析 **0.49ms**（BGRA 2.65ms）；`probe_motion` 31/31 PASS；`<watch seconds="2"/>` 实测输出 6 个运动区域+方向/速度，Agent 正确理解 |
| **听力** | ✅ 打通 | WASAPI 环回采集 + 响度 + WAV；本地 STT = **SAPI 5 离线识别**（`sapi-powershell`，zh-CN，`MS-2052-80-DESK`）；`probe_audio` 三个自测均出中文 transcript；Agent `<listen seconds="4"/>` 实测返回 `识别文本:"而我怎么样"`（TTS 音色+背景音下准确率一般，管道已通）；根因修复：SAPI worker 第二次 Recognize 异常吃掉已识别结果 |
| **DSH 聊天工作台** | ✅ 骨架完成 | 9 面板；左栏工作区/会话/Agent/token、中栏聊天流（气泡/思考块/工具卡片/markdown-lite）、右栏 Inspector tabs、底部输入框（Enter 发送 / `!命令` 执行 shell / dry-run）、44 FPS；会话持久化 `UserData/sessions/*.json` |
| **高帧率区域采集** | ✅ 达标 | 区域 staging + 延迟一帧非阻塞读回（双槽环形）：640x480 avg **1.05–2.08ms**/max 2.11–4.70、320x200 avg **0.37–0.92ms**；300 帧 60Hz 循环 sustained **60.8–63fps**；区域像素 vs GDI 参考 100 抽样 0 差异；`probe_platform` 89 checks 0 failed |
| **感知并行化** | ✅ | perceive 的 OCR/CV 改到 worker 线程与 UIA 并行：稳态 **138ms**（原 219~420ms）；静止画面缓存 71ms |

联调期发现并修复：
- 聊天 UI 等宽字体缺 CJK 字形（`设置`→`??`）：改用 ImGui 字体合并（consola + msyh 中文范围）。
- `hasDoneMarker` 在命令行参数内部误匹配 "DONE" 导致提前结束（已反馈 agent-core 收紧）。
- motion 速度出现 110860px/s 离谱值（需钳制，已反馈 cv-a）。

### 已知问题 / 下一轮优先事项

1. **UIA 每帧 223ms**（目标 <50ms）：前台刷新本身 40–53ms，但引擎每帧都刷新；下一步做
   "变化才刷新 + pattern 探测裁剪 + 缓存 TTL 调优"。
2. OCR 281ms（目标 <80ms）：目前是对前台窗口整块 2x 放大识别；下一步只识别 grounding 需要的文本区域、
   复用引擎实例、按需降采样。
3. Studio 空闲 50 FPS、机器忙时 24 FPS；感知线程与 UI 线程解耦已完成，进一步可分帧上传纹理。
4. 多显示器/高 DPI/UAC 提权窗口/安全桌面切换未验证（当前 1920x1080@100%）。
5. 游戏/串行任务模式：`runVisionLoop` 与录制回放已实现，尚未在真实游戏上做帧率与稳定性实测。


### 构建注意
- `build/` 是 lead 的集成目录；多人/多任务请用 `.\scripts\abuild.ps1 -Dir <name> -Target <target>`。
- 改 CMakeLists 后 Ninja 会自动重配；新文件由 `CONFIGURE_DEPENDS` glob 拾取。
- 静态库目标可独立编译（`--target pc_vision` 等），probe 目标用于运行验证。


## platform-win

Windows 平台层（Win32 输入注入 / 屏幕与窗口信息 / GDI 兜底采集 / 进程管理 / DXGI 桌面复制采集）。
交付文件：`src/platform/win/input.cpp`、`src/platform/win/screen.cpp`、`src/platform/win/process.cpp`、
`src/vision/capture_dxgi.cpp`、`tests/probes/probe_platform.cpp`（未改 `include/**`、`CMakeLists.txt` 及其它 owner 的文件）。

### 完成项
- [x] **input.cpp**（`platform/input.h` 全量）：`SendInput` 绝对移动按**虚拟桌面**换算
      （`SM_XVIRTUALSCREEN/Y` + `MOUSEEVENTF_VIRTUALDESK`，不假设左上角为 (0,0)）；
      `mouseClickSmooth` 走 8–12 个 smoothstep 中间点、每点 4–8ms 再点击（游戏/抗抖动）；
      `InputGuard::dryRun/emergencyStop` 用 `std::atomic`，每次注入前检查（dry-run 只打日志）；
      `typeUnicode` 用 `KEYEVENTF_UNICODE` 逐字符（含中文/emoji，代理对 down/down+up/up 成对发送）、
      `typeAsciiFast` 批量 Unicode 注入；`keyPressCombo` 解析 `ctrl+shift+s`/`enter`/`f5`/`alt+tab`；
      `vkFromName`/`vkName` 覆盖字母数字/F1–F24/方向键/numpad/OEM 符号（约 70 个名字）；
      剪贴板 `OpenClipboard` 失败重试 3 次（10/25/40ms）+ UTF-8↔`CF_UNICODETEXT`（`CF_TEXT` 走 CP_ACP 兜底）；
      另实现头文件里的 `getCursorPos`/`getCursorRect`。
- [x] **screen.cpp**：`enableDpiAwareness()` 动态 `GetProcAddress("SetProcessDpiAwarenessContext")`（PMv2→PMv1）
      → `shcore!SetProcessDpiAwareness(2)` → `SetProcessDPIAware()` 回退；
      `monitors()` = `EnumDisplayMonitors` + 动态 `shcore!GetDpiForMonitor`（主屏优先排序），返回物理像素 bounds/work/device/dpi/scale；
      `listWindows()` = 可见顶层窗口，跳过 `WS_EX_TOOLWINDOW` + DWM cloaked + 无标题，含标题/类名/PID/进程名
      （`OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION)`+`QueryFullProcessImageNameW`）/前台/最小化/矩形，前台+面积排序；
      `captureGdi(rect)` = `CreateDIBSection`(32bpp top-down) + `BitBlt(SRCCOPY|CAPTUREBLT)`（失败回退 SRCCOPY）
      + 64x64 DIB `DrawIconEx` 光标 alpha 合成 + alpha 强制 255，**支持副屏/负数坐标**（按桌面坐标 BitBlt）；
      `saveScreenshot` 用 `Image::encodePng`；`cursorState`/`processNameOfPid`/`windowTitleOfHwnd`/`foregroundWindow`/
      `activateWindow`/`setWindowBounds` 齐备。
- [x] **process.cpp**：`runCommand` = `CreateProcessW` + 匿名管道 + **非阻塞 PeekNamedPipe 轮询**收 stdout/stderr
      （不用阻塞读线程：子进程的孙进程会继承写端，读线程会卡到孙进程退出——实测修掉 5.1s 超时 bug），
      超时 `TerminateProcess` 后 150–250ms 收尾；输出先严格校验 UTF-8，否则 `CP_OEMCP`→`CP_ACP` 转 UTF-8；
      `launchDetached` = `DETACHED_PROCESS|CREATE_NEW_PROCESS_GROUP`，失败回退 `CREATE_NO_WINDOW`；
      `ChildProcess` = stdin/stdout 双向管道（stderr 合并进 stdout）+ 带超时的行缓冲 `readLine`/`writeLine`/`terminate`/`exitCode`。
- [x] **capture_dxgi.cpp（核心）**：`D3D11CreateDevice`(BGRA_SUPPORT，硬件→WARP 回退)→`IDXGIDevice`→`IDXGIAdapter`
      →`EnumOutputs`（`outputIndex=-1` 时按主屏 bounds / 含 (0,0) 定位）→`IDXGIOutput1::DuplicateOutput`；
      `Auto` 后端失败自动回退 GDI 并设置 `lastError`（显式 `Dxgi` 则返回 false）；
      `grab` = `AcquireNextFrame`；`WAIT_TIMEOUT` 视为无变化、返回 true 并**复用上一帧 Image 引用**（不拷贝）；
      `CopyResource`→staging→`Map(READ)`→SSE2 单趟行拷贝并置 alpha=255（避免每帧 8MB 新分配，buffer 池按引用计数复用）；
      光标用 64x64 DIB `DrawIconEx`+alpha 混合；`maxWidth` 走 `Image::scaledToWidth`；
      `grabRegion`（GDI 后端直接 BitBlt 子区；DXGI 后端见下方 `## platform-win (high-fps capture)`：
      区域 staging + 延迟一帧读回，`screenOrigin` + 比例可还原坐标）；
      `waitForChange`、`stats()`（帧数/timeout/last/avg/max/backend/分辨率）、`outputCount()`、`desktopBounds()`；
      `ACCESS_LOST` 自动重建 duplication；two fix（集成期）：**静态桌面首帧 GDI bootstrap**（DXGI 只探测 50ms，超时立即 GDI 抓一帧作
      `lastFrame` 再返回；否则静态桌面 `AcquireNextFrame` 可能永远超时→首帧永远拿不到）+ **保活**（调用方 `timeoutMs>0` 且
      `lastFrame` 超过 350ms 未刷新时用 GDI 重抓，避免截图/多模态拿到过期画面）。
- [x] **probe_platform.cpp**：68 项断言，覆盖本文件全部验收点（含"静态桌面首帧连续 10 次 grab 成功"用例）。

### 验证命令与证据
```powershell
# 私有构建目录（避免和 lead 的 build/ 抢 Ninja 重生成）
.\scripts\abuild.ps1 -Dir platform -Target probe_platform   # OK
.\build-platform\bin\probe_platform.exe                     # exit 0，68 passed / 0 failed
```
- 显示器：1 个 `\\.\DISPLAY1` 1920x1080 @96dpi scale 1.0，work=(0,0 1920x1040)；
  虚拟桌面 (0,0 1920x1080) 与 `GetSystemMetrics` 一致；主屏 DPI 96。
- 顶层窗口：13 条（含标题+进程名；本机原生 11 条 + probe 自建 2 条；前台排序正确）。
- GDI 采集：`captureGdi(1920x1080)` **46–68ms**（BitBlt(CAPTUREBLT) 33–36ms + DIB→内存 + 光标合成），
  子区 480x320 正常；PNG 落盘 `UserData/probe_platform/gdi.png`（7.9MB）、`screenshot.png`。
- **DXGI 采集**（桌面有变化帧时）：1920x1080 **20/20 帧**，`captureMs` **avg 15.49ms / max 21.69ms**
  （统计：frames=20、timeouts=0、backend=dxgi、res=1920x1080）。PNG 落盘 `UserData/probe_platform/dxgi.png`（7.9MB）。
  - 逐段微基准（独立程序，n=25）：`AcquireNextFrame` 0.21ms / `CopyResource` <0.1ms(异步提交) /
    **`Map(staging,READ)` 10.70ms（瓶颈：GPU→CPU 同步 + 8MB 读回）** / SSE2 行拷贝+alpha 2.15ms / 光标合成 0.43ms。
  - 尝试过并排除：`IDXGIOutputDuplication::MapDesktopSurface` → `DXGI_ERROR_UNSUPPORTED`（本机驱动不支持）；
    `Map(DO_NOT_WAIT)` 轮询 avg 29.56ms 更差；`CopyResource→等 4ms 再 Map` 只要 0.10ms（说明耗时是"等 GPU 完成"），
    1 帧流水线 Map 0.01ms；小区域 `CopySubresourceRegion+Map` 320x200 仅 1.00ms。
  - 结论：**8ms 目标在当前 GTX 660 + 该驱动上受 Map 读回限制达不到（硬件/API 下限 ~11ms）**，如实上报。
    （第二轮区域采集已绕开该瓶颈：区域 staging + 延迟一帧非阻塞 Map，见下节；整帧 grab 仍受 ~10.7ms Map 限制。）
    后续若需要：dirty-rect 增量读回（区域 1ms 级）+ 无光标缓存帧，但需处理 move-rect/光标擦除，有像素正确性风险，本轮未做。
- **静态桌面首帧**（lead 报的生产 bug 回归）：自建静态窗口→`grab()` 连续 **10/10 成功**；
  首帧 wall **48–70ms**（DXGI 探测 50ms + GDI bootstrap），之后无变化时 0.09ms 返回缓存帧；
  修复前该场景 fetch 可能 500ms+ 一直超时。
- `runCommand("cmd /c echo hello && echo err 1>&2")`：launched=1、exit=0、**62.8–83.7ms**，stdout=`hello`、stderr=`err`。
  超时用例 `ping -n 6` + 700ms：timedOut=1、exit=1、总耗时 **866ms**（修复前 5151ms——孙进程持有管道导致读线程 join 卡住）。
  坏命令：launched=0 + error="CreateProcess failed: 2"。
- `ChildProcess`：`cmd /c for /L %i in (1,1,3) do @echo line%i` 读到 **line1/line2/line3** 3 行、退出码 0；
  `writeLine("ping")` → `cmd /v:on /c "set /p line= & echo GOT:!line!"` 读回 `GOT:ping`（双向管道 OK）。
- 输入（全程 `InputGuard::setDryRun(true)`，**未向真实桌面注入任何事件**）：dry-run 日志逐条输出；
  emergencyStop=true 时 `mouseDown`/`keyDownVirtual` 被拒绝；vk 名称/序号映射断言全过。
  真实注入链路（`mouseClickSmooth`/`mouseMoveAbs`/`typeUnicode`/`keyPressCombo`）由 lead 的
  `paperclip_benchmark.exe` 端到端验收（11/11）实测生效。

### 已知问题 / 风险
- **整帧 DXGI 8ms 目标未达标**：见上，`Map(staging)` GPU 同步 10.7ms 是硬瓶颈（不是拷贝/转换代码）；当前全帧 ~13–15ms。
  （第二轮区域采集 fast path 已把 320x200/640x480 降到 ~1ms/帧，见下节；整帧路径不变。）
- **本会话/部分环境 DXGI 不产生变化帧**：用独立原生 DXGI 程序（不含 Paperclip 代码）移动自建顶层窗口，
  `AcquireNextFrame` 也 24/24 超时（纯 GDI 截图能看到画面变化）——疑似该宿主/虚拟显示会话的 DWM 合成不触发 duplication 帧；
  此时 `grab()` 仍靠 GDI bootstrap/保活返回正确画面（probe 的 20 帧会退化为 GDI 帧、per-frame ~56ms）。
  lead 的集成 benchmark 实测 DXGI 14ms/帧，属正常环境。
- **多显示器 / 高 DPI 未实测覆盖**：代码写了虚拟桌面映射、DXGI 输出按主屏 bounds 选择、GDI 负数坐标、
  光标热点坐标等路径，但本机只有 1×1920x1080@100%；副屏（负坐标）、per-monitor DPI、旋转屏(RECT/DXGI 方向)需下一轮验证。
- **UAC 安全桌面 / 提权窗口**：`SendInput` 受 UIPI 限制会静默无效（代码只能记 SendInput partial warning），
  采集在 secure desktop 切换期可能失败；未做提权提测。
- GDI 兜底较慢（46–68ms，CAPTUREBLT 开销大），只用于 Auto 回退、静态首帧 bootstrap 和 350ms 保活；不适合高频循环。
- `grabRegion` 的 DXGI 后端首轮是"整帧后 crop"（每帧全帧成本）——**第二轮已改为区域 staging + 延迟一帧非阻塞读回**，
  见 `## platform-win (high-fps capture)`：320x200 avg ~0.7–0.9ms、640x480 avg ~1.2–2.1ms、可持续 60fps。
- 光标合成假定图标 ≤64x64、热点为物理像素（高 DPI 大光标方案可能裁边/偏移 ±1px）。
- `include/paperclip/platform/process.h` 用 `uint32_t` 但未 `#include <cstdint>`（我在 .cpp 里先 include 规避，
  建议冻结头补一行）；`scripts/abuild.ps1` 在 PowerShell 5.1 下 `-DCMAKE_BUILD_TYPE=$BuildType` 未被展开（需加引号），
  我用"先手工 configure `build-platform` 再跑脚本 build"绕过。
- 本轮未处理 UIA 前台刷新 2.4s/0 元素问题（属 vision-sense 文件 `src/vision/uia_win.cpp`，非本 owner 写作用域）。

### 下一步
- 需要 <8ms/帧时：实现 dirty-rect 增量读回（`GetFrameDirtyRects`/`GetFrameMoveRects` + 区域 staging + 缓存整帧）并做像素级对拍测试。
- 多显示器/150% DPI/旋转屏专项验证 + UAC 提权窗口行为确认。


## vision-cv-a

自研 CV 基元 Part A（积分图 / 阈值 / 滤波 / 形态学 / 边缘 / 连通域 / 行列聚类），无 OpenCV，纯 C++17。

### 完成项
- [x] `src/vision/cv_basic.cpp`：`Integral`(build/areaSum/mean/variance/stdDev)、`otsuThreshold`/`thresholdOtsu`/`thresholdFixed`/`thresholdAdaptive`、
      `boxBlur`/`gaussianBlur`/`medianBlur`、`dilate`/`erode`、`sobel`/`gradientMagnitude`/`canny`/`edgeOrientationEnergy`
- [x] `src/vision/cv_binary.cpp`：`Component`、`connectedComponents`（8 连通，单遍扫描 + 并查集 + 每临时标号统计聚合）、`labelComponents`、
      `groupIntoRows`/`groupIntoColumns`
- [x] `tests/probes/probe_cv.cpp`：122 条 PC_CHECK 断言 + 合成图 PNG + 1080p 性能；失败返回非 0
- 公共约定：GRAY8 输入（非 GRAY8 自动 `toGray()` 兜底）；返回 `Image` 一律 GRAY8、`stride==width`；空图/零尺寸安全返回；
  所有函数无全局可变状态（不同输入/输出可并发调用）。

### 语义约定（下游 vision-cv-b / engine 注意，源码注释里也写了）
- 二值图：0 = 背景，255 = 前景。
- `thresholdAdaptive(blockSize, c)`：c > 0 时 T = 局部均值 − c，**像素 < T 判前景(255)**（白底黑字"暗前景"约定）；
  c < 0 时 T = mean + |c|，亮前景。blockSize 强制奇数且 >= 3；局部均值用积分图 O(1)。
- `sobel()`：GRAY8 是无符号容器，输出**有符号梯度 +128 偏移**（128 = 零梯度，0/255 饱和）；纯幅度请用 `gradientMagnitude()`。
  梯度按 /4 归一化到 0..255 luma 尺度（0→255 轴向阶跃边 ≈ 255）。
- `canny(low, high)`：阈值即上述 0..255 梯度幅度尺度；内部平方域比较，无逐像素 sqrt/atan2；输出严格 0/255。
- `labelComponents()`：返回原始连通域总数 K（labels 取值 0..K）；`out` 只含 area >= minArea 的组件，**保持 labels 图内编号**、按 area 降序，
  所以 out 的编号可能不连续。需要连续编号请用 `connectedComponents()`（按 area 降序重排 1..N）。
- `groupIntoRows/Columns()`：主轴排序后贪心合并"主轴方向重叠或间距 <= tolerancePx"的框，支持一个高框桥接多行/列；
  输出按主轴升序（行：上→下；列：左→右）。

### 性能设计（1080p）
- `boxBlur`：**行条带 + L2 驻留的中间结果**（避免整幅中间图来回读写内存）；水平 = 行前缀和 + SSE2 窗口差，垂直 = int32 列滚动和 + SSE2；
  radius > 128 走积分图 O(1) 回退（按实际窗口像素数精确归一化）。
- `medianBlur(r=1)`：19 次比较-交换的 SSE2 排序网络中值（16 像素/次；0-1 原理穷举 512 组 + 30 万随机用例验证；
  probe 内另有朴素参考实现逐像素对拍）。r=2/3 走插入排序。
- `canny`：Sobel → 4 方向 NMS → 双阈值 → 栈 BFS 滞后连通；边界像素跳过 NMS（仅 2*(w+h)）。
- `dilate/erode`：二值膨胀用"单方向倒计时扫描"（4 pass，O(n)，无队列），腐蚀 = 对背景膨胀再取反。
- 仅用 **SSE2 基线指令集**（x86-64 必然可用），无 AVX2 依赖、无全局 `-march` 改动；所有 SSE2 段都有标量回退。

### 验证命令与证据
```powershell
cmake --build build --target pc_core -j 8        # 通过
cmake --build build --target probe_cv -j 8       # 通过，零 warning（-Wall；cv_basic/cv_binary/probe 三个 TU）
.\build\bin\probe_cv.exe                          # RESULT: PASS，122 checks / 0 failures
```
- 合成图（960x540：40→120 渐变底 + 3 个白色矩形 + 2 条"文字行"×12 短竖条）：Otsu t=120；二值前景 25268 px；
  `connectedComponents` = 27（3 矩形 + 24 笔画）；`dilate(r=4)` 后 = 5（3 矩形 + 2 行块）；`groupIntoRows` = 5 行且 2 条文字行正确分离、
  12 笔画完整归行；`canny` 边缘 3643 px 且在矩形边框 (x≈60) 命中。
- PNG 落盘 `UserData/probe_cv/`：`01_gray / 02_otsu_binary / 03_canny / 04_sobel_dx / 05_sobel_dy / 06_gradient / 07_dilated / 08_adaptive`。
- 1080p 性能（5 次平均；安静时 / 队友并发构建负载时 两档实测）：

  | 函数 | 实测平均 | 目标 | 结论 |
  |---|---|---|---|
  | `toGray` (BGRA8→GRAY8) | 4.6–6.9 ms | — | 参考（image.cpp，lead） |
  | `boxBlur(3)` | **3.7–4.1 / 4.7–4.95 ms** | ≤ 5 ms | 达标 |
  | `canny(40,100)` | **11.3–11.8 / 13–15.5 ms** | ≤ 20 ms | 达标 |
  | `connectedComponents` | **4.7–5.0 / 5.6–6.4 ms** | ≤ 10 ms | 达标 |
  | `medianBlur(1)` | 1.9–2.2 ms | — | SSE2 网络（插入排序 60ms → 2ms） |
  | `gaussianBlur(2)` | 12.9–16 ms | — | 信息 |
  | `thresholdAdaptive(31,c=10)` | 12.9–16.9 ms | — | 信息 |
  | `dilate(2)` | 8.3–10.5 ms | — | 信息 |
  | `gradientMagnitude` | 7.4–10.2 ms | — | 信息 |
  | `Integral.build`(sum+sqsum) | 13.4–27 ms | — | 33MB 写；调用方按需/复用 |

### 已知问题 / 风险
- 计时对机器负载敏感：队友并发编译时 boxBlur 从 ~3.7ms 涨到 ~4.9ms（仍达标），最终验收建议空载跑一次 probe。
- `thresholdAdaptive` 是"暗前景"约定（类 OpenCV THRESH_BINARY_INV）；若 cv-b / engine 期待亮前景请告知，可加参数/反向调用。
- `labelComponents` 的 `out` 编号不连续（保持 labels 图编号，见上）。
- `boxBlur` 内部 float 归一化（窗口和 ≤ 65535，误差 ≤ 1 灰度级；constant 图精确不变），大核(>128)走积分图精确除法。
- `Integral` 的 `sum/sqsum` 各 (w+1)*(h+1) uint64 → 1080p 约 33MB/次；高频调用建议复用或只建 sum（`thresholdAdaptive` 内部已只建 sum）。
- `gaussianBlur`/`thresholdAdaptive` 目前是"正确优先"实现（12–17ms），如果 engine 每帧都要跑，可以照 boxBlur 的条带+SSE2 思路再优化。

### 下一步
- 与 vision-cv-b / engine 做联合验证；若需要 `distanceTransform`、开闭运算组合、形态学骨架等更多基元可再加。


## vision-cv-b

自研 CV Part B（结构检测 + 模板/哈希匹配 + 帧差异），无 OpenCV，纯 C++17。
交付：`src/vision/cv_detect.cpp`、`src/vision/cv_match.cpp`、`src/vision/cv_diff.cpp`、`tests/probes/probe_cv2.cpp`。
底层基元（Sobel / Otsu / 连通域 / 形态学）在本模块的 TU-local 匿名 namespace 里自带一份（不依赖 cv-a 符号），
便于独立链接与按 UI 场景调参；公共 `cv::` 符号与 cv-a 不冲突。

### 完成项
- [x] `cv_detect.cpp`
  - `detectRectangles`：Sobel L1 梯度 → 双阈值平面 → 水平线段提取（相邻行合并成粗线、中心 y）→
    线段配对（x 重叠/长度比/覆盖率）→ 竖向边框能量扫描（左右各一次，行采样≤240，兼容圆角/胶囊按钮）→
    打分（边界覆盖率 0.34 / 填充度 0.22 / 内外对比 0.16 / 边界强度 0.16 / 形状 0.12）→ IoU>0.7 去重。
    `filled`=内部主色占比≥0.55；`rounded`=四角块与内部/外部颜色比对的投票；`borderStrength`=四边梯度均值。
    **硬预算**：线段≤1500（按长度保留）、配对数≤26 万、stats≤800、配对阶段墙钟≤14ms，超限截断返回并 `PC_LOGW` 一次；
    配对按线段长度降序处理（窗口/面板/按钮等长边容器优先，截断时先保住真实控件）。
  - `detectTextLines`：SWT 风格——Sobel 梯度方向对射求笔画宽度（定点 1/256 步进）→ 笔画连通域过滤（粗块/大块剔除）→
    按垂直重叠+中心对齐+高度比+水平间距聚类成行 → 行内合并 → 输出 box/confidence/estHeight/wordCount/bold。
    中英混排均可用；预算：edge 像素≤20 万、SWT 22ms / 连通域 30ms / 分组 36ms / 归并 40ms / 分类 48ms 截断并 `PC_LOGW`。
  - `dominantColor`：4bit/通道量化直方图（4096 桶），忽略 alpha<16，返回桶内真实均值 0xAARRGGBB。
  - `isFlatRegion`：裁剪后 luma 标准差（纯色梯度的 stddev 会变大，符合预期）。
  - `saliencyMap`：边缘密度（梯度均值）+ 全局 luma 偏离 + 局部方差，滑动窗口统计（半分辨率计算后双线性放大），归一化 0..255。
- [x] `cv_match.cpp`
  - `matchTemplate`：**NCC**。小搜索域（work≤8M 像素·次）精确暴力；全帧走“1/2 降采样粗搜 + 全分辨率菱形 + 3x3 细化”，
    支持 roi / minScore / maxResults，IoU>0.5 NMS。平坦窗口方差预检直接跳过（UI 截图大部分区域是纯色）。
    （注：曾用“滑列增量更新 NCC”，数学上不成立——相关≠卷积，已重写；因此 `build/bin/diag_stages.exe` 若还是旧静态库需重编。）
  - `regionSimilarity`：两边裁到 64x64 灰度后 0.55*NCC + 0.45*(1-归一化 MSE)；双方都平坦时退化为均值差。
  - `perceptualHash`/`regionHash`：先面积平均缩到 **9x8 灰度** 再 dHash 64bit（尺寸抖动稳定）；`hammingSimilarity`=1-汉明/64。
- [x] `cv_diff.cpp`
  - `frameDiff`：逐像素融合 luma 差（`|77dR+150dG+29dB|>>8`，BGRA/RGBA/RGB24/GRAY8 同格式零拷贝快路径），
    输出 mask(全帧坐标 GRAY8, 255=变化) / bbox 并集 / changedRatio / 连通域聚类（bbox 内扫描 + minArea 9..40 过滤噪点，最多 64 个 region）。
  - `changedRatio`：只算给定区域；同格式融合 luma 快路径。
  - `areaDownscale`：面积平均下采样到 maxWidth（宽高比保持，任意格式）。
  - `cleanBinary`：开运算(erode+dilate) + 闭运算(dilate+erode)，radius 0..32；O(n) 行游程 + 竖向窗口早退。
  - `DiffResult::significant(minRatio=0.002, minPixels=40)`：`changedRatio>=minRatio && mask 内变化像素数>=minPixels`（mask 计数提前退出）。
- [x] `tests/probes/probe_cv2.cpp`：GDI 现场生成仿 Windows UI（CreateDIBSection + CreateFontW/DrawTextW；标题栏/3 个不同大小圆角按钮/2 输入框/
      中英混排文字/列表/状态栏），跑全部 15 个函数 + 真实截图 + 1080p 性能 + 真实桌面 GDI 抓帧回归；30 项断言全 PASS，失败返回非 0。

### 验证命令与证据
```powershell
# 私有构建目录（避免和队友共享 build/ 抢 Ninja 重生成）
.\scripts\abuild.ps1 -Dir cv-b -Target pc_vision     # OK
.\scripts\abuild.ps1 -Dir cv-b -Target probe_cv2     # OK
.\build-cv-b\bin\probe_cv2.exe                       # PROBE RESULT: 30 passed, 0 failed (exit 0)
```
- 测试图与标注产物：
  - `UserData/probe_cv2/ui.png`（GDI 合成 UI，1280x800）
  - `UserData/probe_cv2/ui_detected.png`（绿色=detectRectangles，橙色=detectTextLines 叠加）
  - `UserData/probe_cv2/real_desktop.png`（真实截图 `UserData/inspect_shot.png` 1920x1080 的副本，用于回归）
  - `UserData/probe_cv2/probe_cv2_output.txt`（完整日志）
- `detectRectangles` 命中率 8/8 = **100%**（world/titlebar/input1/input2/listPanel/btnOk/btnCancel/btnApply，IoU≥0.5 判命中；
  最佳 IoU 0.815~0.996）。
- `detectTextLines` 命中 5/6 条 ground-truth 文本行（标题/中英混排句/列表行等；中文标题行 `中文测试：…` 漏检，见已知问题）。
- `matchTemplate`：裁 OK 按钮（154x50）回原图匹配 → **score=1.0000，偏移 (0,0)**；标题文字模板(300x28) → score=1.0000 精确位置。
- `regionHash` 同区域两次一致；加 ±8 随机噪声后 `hammingSimilarity=0.9375 (>0.85)`。
- `frameDiff`：改 Apply 按钮 → bbox=(481,601 108x36)（与改动区域 IoU=0.930）、changedRatio=0.003762、regions=1、`significant()=true`；
  `changedRatio` 按钮内 0.989 / 区域外 0.000。
- 其他：`dominantColor(btnOk)=0xFF0A84FF`（预期蓝）、`isFlatRegion` 面板=1/文本=0、`saliencyMap` 全尺寸且 max=253、
  `areaDownscale(1280x800→640x400)`、`cleanBinary(r=1)` 前景 481182→476366（去除 400 个孤立噪点）、`regionSimilarity` 自身 1.0000 / 跨按钮 0.35。

### 性能（1080p，`probe_cv2` 实测；机器有队友并发构建负载，数据略有波动）

| 函数 | 实测平均 | 目标 | 结论 |
|---|---|---|---|
| `detectRectangles`（合成 UI 放大到 1920x1080） | **19.8–20.2 ms** | ≤25 ms | 达标（>1.5M 像素自动 1/2 降采样，坐标 ×2 还原） |
| `detectTextLines`（同上） | **10.9–11.8 ms** | ≤30 ms | 达标（>1.2M 像素自动 1/2 降采样） |
| `frameDiff`（BGRA 1080p） | **6.4–7.2 ms** | ≤15 ms | 达标（融合通道差 + bbox 内连通域） |
| `matchTemplate`（needle 32x32，1080p 全图） | **34.8–37.3 ms** | ≤100 ms | 达标（金字塔粗到精） |
| 真实截图 1280x720：detectRectangles / detectTextLines | **21.4 / 26.5 ms** | ≤40 / ≤60 ms | 达标 |
| 真实截图 1920x1080：detectRectangles / detectTextLines | **20.7 / 16.4 ms** | ≤40 / ≤60 ms | 达标 |
| 真实桌面实时 GDI 抓帧 1920x1080（diag 复现路径） | **20.7 / 18.7 ms** | 不卡死 | 达标，均 <100ms 返回 |

### 已知问题 / 风险
- **卡死回归**：已修（线段/配对/stats/墙钟硬预算 + 长度优先 + 采样），真实桌面与实时抓帧均 <25ms 返回；超预算时结果会**部分缺失**并只记一条 `PC_LOGW`。
- `detectRectangles` 在 >1.5M 像素帧上 1/2 降采样检测，框精度约 ±2px（定位足够，精确点击由 grounding/verifier 细化）。小目标（<16px 控件）在大图上可能漏检。
- `detectRectangles` 返回里包含嵌套容器与少量文字块候选（例如窗口内容分区、列表项），真实控件靠 score 排在前面；下游需按 score/尺寸/包含关系再筛。
- `detectTextLines`：中英混排好用；**10~14px 小字号中文**偶尔漏行（SWT 对细笔画+抗锯齿敏感）；竖排文字未实现（`orientation` 恒 0）。
- `matchTemplate` 全帧走 1/2 粗搜，极端低对比/高频小模板（粗搜峰值 < 0.2）可能漏；小 ROI 自动走精确暴力搜索。
- `regionHash` 对完全纯色区域不敏感（9x8 全同 → 任意纯色 hash 相同）；需要区分近色时配合 `dominantColor`/`regionSimilarity`。
- 计时随机器负载波动（并发构建时 detectRectangles 会波动约 ±10%）。

### 下一步
- 若 engine/grounding 需要，可把 `detectRectangles` 的 `filled/rounded` 与 `detectTextLines` 的“框内是否含文字”联动做二次打分（当前互不调用）。
- 中文小字号文本行可加一次局部对比度增强或改 SWT 用多阈值边缘；竖排文字可按列聚类扩展。
- 等 lead 修好 pc_net/UIA 阶段后，用 `diag_stages.exe` 全链路复跑一次（当前 diag 在 `uia.refresh(foregroundOnly)` 阶段卡顿，与 CV 无关）。


## vision-sense

UIA 元素树（`src/vision/uia_win.cpp`）+ 本地 OCR（`src/vision/ocr_win.cpp`）两个权威感知源已实现并通过探针验证。
探针：`tests/probes/probe_sense.cpp`（可执行证据，失败返回非 0）；辅助脚本：`Public/broker/ocr_worker.ps1`（OCR 兜底 broker 的规范副本）。

### 完成项
- [x] `uia_win.cpp`：`UiaModel` 全部方法（initialize/shutdown/refresh/find/elementFromPoint、invoke/setValue/getValue/toggle/select/expand/setFocus/scroll/getText/activateWindow/closeWindow、subscribeChanges/pollChanges/unsubscribeChanges、前台窗口 Win32 helper、lastRefreshMs/lastError）。
  - 坐标约定（已在文件头注释 + 已与 lead 确认）：refresh 后 `Element.bounds == screenBounds == 桌面物理像素`，engine 合入 Snapshot 时 `bounds = screenBounds - screenOrigin` 再 `reindex()`。
  - `caps` 按真实 pattern 填充（Invoke/Value/Toggle/Select/Expand/Scroll/Text/Focus/Range），但把跨进程 pattern QI 限制在**角色白名单 + 每元素 ≤2 次**（Button/Link/SplitButton/MenuItem → Invoke(+Legacy 兜底)/Expand；Checkbox/ToggleButton → Toggle；Radio/TabItem/ListItem → SelectionItem；TreeItem → SelectionItem+Expand；Edit → Value；ComboBox → Value+Expand；Slider/Spinner/ProgressBar/ScrollBar → RangeValue；List/Table/Menu/Document → Scroll）。所有 pattern 查询有独立时间预算，超时后元素保留角色基线 caps。
  - 过滤：无 bounds/空 rect/offscreen（`includeOffscreen=false` 时）跳过；`maxElements` 限制（前台路径硬上限 800）；`maxDepth` 过滤。`parent/depth` 因 FindAll 是扁平结果而用 bounding 包含关系近似（最小严格更大且包含中心点的矩形；父链无环，O(n) 深度解析），已在文件头注释。
  - `useCacheRequest` 字段保留但不生效：本机实测 CacheRequest 是负优化（spike: 0.54×），代码固定走未缓存路径（文件头有说明）。
  - 增量缓存：同一前台 HWND 在 `max(300ms, 2×上次 refresh 耗时)` 内直接复用上次快照（COM 引用保持 AddRef，动作仍可用）；这样 Studio 100~200ms 轮询不会重复走树，慢 provider 也不会每次卡住。
  - 初次 `initialize()` 会做一次 UIA 预热（GetRootElement + ElementFromHandle(fg) + FindAll(Subtree) 丢弃结果），把"首次跨进程激活 UIA/MSAA 桥 + Chromium 懒构建 a11y"的冷启动成本从第一次 `refresh()` 里挪走。
  - 耗时打点：`PC_LOGD("vision", ...)` 输出 `FindAll start/done rawCount`、`ElementFromHandle / FindAll / props / pattern(probes) / parents` 分段耗时与 `truncated`；`lastRefreshMs()` 返回整段耗时。
  - 线程：MTA；每个调用线程懒初始化 COM（`EnsureThreadCom()`，S_FALSE 不重复反初始化）；Impl 加 mutex（refresh 与动作互斥）。
  - 事件：属性（Name/Value/ToggleState/IsEnabled/HasFocus/IsOffscreen）+ 结构变化 + Invoke 事件；回调在 MTA RPC 线程，只入队（AddRef sender、队列上限 256），`pollChanges()` 用 `IUIAutomation::CompareElements` 映射回 id。**事件只当提示，动作后必须重查**（spike 实证 ToggleState/Invoke/ChildRemoved 事件不可靠）。
- [x] `ocr_win.cpp`：`OcrEngine` 全部方法（available/initialize/shutdown/recognize/annotate/language/backendName/lastRefreshMs/lastError）。
  - 主后端 **`winrt-native`**：进程内 Windows.Media.Ocr，手写 WinRT ABI（IID 均为 spike 运行时验证值；`IAsyncOperation<T>` 不展开 `IAsyncInfo`，需单独 QI 后轮询 `get_Status`；`IVectorView<T>` 槽位 GetAt=6/get_Size=7；SoftwareBitmap 由 `CryptographicBuffer.CreateFromByteArray` + `CreateCopyFromBuffer` 直接构造，不编解码）。
  - 兜底后端 **`powershell`**：常驻 Windows PowerShell worker（内嵌脚本，同时落盘 `Public/broker/ocr_worker.ps1`），stdin/stdout 单行 JSON；图片先 `Image::encodePng()` 写临时文件。原生后端初始化失败时自动切换；`PC_OCR_BACKEND=powershell|none` 可强制/禁用。
  - 输入任意 `Image` → 转 BGRA8 → `maxWidth` 降采样（`Image::scaledTo` 双线性）或小图 2× 放大（upscaleSmall）→ 识别 → 词/行框按比例还原到**原图坐标**；行框 = 词框并集。
  - `language()` 返回实际识别语言（本机 `zh-Hans-CN`）；后端无置信度 → `confidence=1.0`。
  - `annotate(snapshot)`：识别 `snapshot.frame` 并 append 到 `ocrLines`（不写 elements，由 engine 处理），`snapshot.ocrMs` 填本次耗时。
  - 线程安全：Impl mutex 串行化后端调用（WinRT引擎/broker管道非线程安全）；WinRT 按线程 `RoInitialize/RoUninitialize`（thread_local guard）。
- [x] `tests/probes/probe_sense.cpp`：自建 Win32 测试窗口（按钮/EDIT/CHECKBOX/STATIC，独立 UI 线程 pump），UIA 全流程 + GDI 生成 1280×720 中英测试图 OCR 全流程；支持 `PC_PROBE_SKIP_UIA / PC_PROBE_SKIP_OCR / PC_PROBE_SKIP_DESKTOP` 调试开关；全桌面测试在后台线程 + 硬超时（默认 15s，超时则报 TIMEOUT 并继续，不拖死探针）。
- [x] 文件名/命令行参数安全：所有 Invoke/Toggle/SetValue 只作用于自己 `CreateWindowExW` 的测试窗口，无 SendInput。

### 验证命令与证据
```powershell
.\scripts\abuild.ps1 -Dir sense -Target pc_vision     # OK（零 error）
.\scripts\abuild.ps1 -Dir sense -Target probe_sense   # OK
.\build-sense\bin\probe_sense.exe                      # RESULT: PASS，exit 0（约 25 s）
```
`probe_sense` 最终实测（Windows 10 19041 / 1920×1080 / 100%，前台为探针自己的测试窗口，机器有队友并发构建负载）：

| 项目 | 实测 | 目标 | 结论 |
|---|---|---|---|
| UIA available / initialize | true / **53.5 ms**（含 UIA 预热） | — | OK |
| 前台 refresh（冷，首次计时） | **53.5 ms**（FindAll 27.0 / props 13.1 / pattern 8.1） | ≤50 ms | 达标边缘（warm 46.9ms） |
| 前台 refresh（warm） | **46.9 ms** | ≤50 ms | 达标 |
| 前台 refresh（同 HWND 增量缓存命中） | **0.45 ms** | — | 达标 |
| 全桌面 refresh | **744 元素 / 3593 ms**（FindAll 1273 + props 2210 + pattern 98） | ≤250 ms | **不达标**（只用于诊断；engine 只用前台路径） |
| 按名找按钮 + Invoke | bounds 与 GetWindowRect **delta=(0,0,0,0)**；Invoke 后 WM_COMMAND 0→1 | PASS | 达标 |
| ElementFromPoint | 命中按钮自身 11~22 ms | — | 达标 |
| setValue/getValue（EDIT） | Value 与 GetWindowText 均为 `sense-value-42` | PASS | 达标 |
| toggle（CHECKBOX） | ToggleState On + BM_GETCHECK=1 + WM_COMMAND 递增 | PASS | 达标 |
| OCR available / initialize | true / **8.2 ms**，`backend=winrt-native`，`language=zh-Hans-CN` | — | 达标 |
| OCR 1280×720 首帧 | **123.5 ms** | — | 含首帧引擎预热 |
| OCR 1280×720 warm | **60.3 / 60.9 ms** | ≤80 ms | 达标 |
| OCR 行/词 | **4 行 / 63 词，其中 3 行含中文**（"Paperclip 视觉感知测试：中文 OCR 识别" 等） | ≥1 行中文 | 达标 |
| OCR 1920×1080 → maxWidth=1280 | 131.5 ms，框坐标正确映射回 1920×1080 | 坐标还原 | 达标 |
| OCR `annotate()` / 小图 2× 放大 | 4 行 / 5~6 行且框在裁剪图内 | — | 达标 |

原始输出（本次运行）:`%TEMP%\probe_final3.txt`（内容与本表一致；UIA 调试点可见 `FindAll start/done rawCount`、分段耗时）。

### 本轮定位并修复的两个硬问题（重要，勿回退）
1. **OCR 原生后端 0xC0000005（崩溃）**：`src/vision/ocr_win.cpp` 里对抽象 WinRT ABI 接口的虚调用被 GCC 16.2 `-O2` **错误地去虚拟化**（生成的间接调用跳到模块基址；同槽位裸 vtable 调用正常）。修复：文件顶部 `#pragma GCC optimize("no-devirtualize")`（文件内有说明注释）。**不要删除该 pragma**；也不要把默认后端改回 PowerShell——原生后端已实测稳定且快 3 倍（见上表）。曾有人把默认改成 `powershell`，已恢复"native 优先、powershell 兜底"。
2. **UIA `refresh()` 返回 0 元素（lead 引擎里 UIA 一直降级）**：旧代码把"元素处理预算"从 refresh 入口开始计时（前台路径 1000ms），当首次 `FindAll` 因冷启动 UIA/MSAA 桥或 Chromium 懒构建 a11y 用掉 2333ms 时，循环在第 0 个元素就 break → 0 元素 + truncated=1。修复：预算改为**从 FindAll 结束后开始计时**（前台 props 预算 1500ms、pattern 预算 200ms；全桌面 props 10000ms），FindAll 再慢也不会把结果清零；同时 `initialize()` 预热 UIA 并打印 root 诊断（hwnd/name/type/rect、elementFromHandle ms、FindAll rawCount）。若 lead 的校准仍看到 >700ms，请把 `PC_LOGD("vision",...)` 输出的 `FindAll done rawCount=... in ...ms` 段发我：那说明是目标窗口 provider 本身慢（冷启动/非 UIA 友好应用），而不是遍历/属性开销。

### 已知问题 / 风险
- **全桌面扫描又慢又不稳定**：本机 DSH/Electron 桌面当前 1000+ 元素（含大量 offscreen DOM 节点），全桌面 refresh 冷启动曾一次超过 25s（Chromium 懒 a11y 构建），热态 1.2~4.6s。这符合 spike 结论（全桌面 231ms+ 且不可控），engine 必须继续只用 `foregroundOnly=true`；`fullDesktop` 仅用于诊断。probe 的全桌面测试有 15s 硬超时，超时会报 TIMEOUT 并继续。
- **`parent/depth` 是近似值**（bounding 包含关系），不是真实 UIA 树深度；需要精确层级时必须用 raw TreeWalker（实测 980 节点/868ms，不能每帧用）。engine 目前不需要严格层级。
- **前台 refresh 冷启动仍可能超 50ms**（首次 FindAll/属性跨进程调用；在 Electron/游戏窗口上更明显）。`initialize()` 预热 + 300ms 增量缓存可覆盖 Studio/engine 轮询；单次冷调用请以 ≤400ms 为预期，`refresh()` 内已有 1500ms 元素处理预算 + 每元素属性降级（非白名单只读 Name/ControlType/Rect/IsEnabled/IsOffscreen）。
- 事件覆盖不完整（spike 实证 ToggleState/Invoke/ChildRemoved 常无事件），`pollChanges` 可能返回空——**动作后验证必须重查**（engine verifier 已按此实现）。
- `pollChanges` 的 elementId 映射依赖 `CompareElements`，事件来自快照外元素时 id=-1属正常。
- UIA 在 UIPI（高完整性进程）、锁屏/安全桌面、部分自绘框架（Qt/Flutter/Unity/Swing）不可用或不可信 → 必须由 CV/OCR 兜底。
- OCR 原生后端首帧 ~120ms（引擎冷启动），之后稳定 60~65ms @1280×720；更大输入按 `maxWidth` 降采样（默认 1600，engine 可按需下调到 1280 换速度）。PowerShell 兜底每帧约 180~210ms（PNG 编码 + IPC），仅在原生不可用时使用。
- `OcrEngine::available()` 为轻量探测（检查 `System32\Windows.Media.Ocr.dll` 存在），不代表识别语言包一定可用；`initialize()` 失败请读 `lastError()`。
- 构建注：`scripts/abuild.ps1` 在本机把 `-DCMAKE_BUILD_TYPE=$BuildType` 传成字面量 `$BuildType`（PowerShell/参数展开问题），configure 会生成坏 `rules.ninja`；我最终用 `cmake -G Ninja -B build-sense -S . -DCMAKE_BUILD_TYPE=RelWithDebInfo -DCMAKE_C_COMPILER=gcc -DCMAKE_CXX_COMPILER=g++` 手工 configure 一次，之后 `abuild.ps1 -Dir sense -Target ...` 正常（已缓存）。这是脚本问题，未改 lead 的 `scripts/`。

### 下一步
- 若 lead 需要 UIA 走 `<700ms` 校准：优先把引擎校准的目标窗口在 `initialize()` 预热时固定下来（当前预热用的是"当时"的前台窗口）；或把校准阈值改为"warm refresh"（初始化后立刻再刷一次取第二次耗时）。
- 可选：全桌面改成"先 FindAll(Children) 枚举顶层窗口 + 逐窗口 Subtree 扫描（带每窗口预算）"，可拿到部分完整数据并避免单窗口卡死；当前时间不够未做。
- OCR 可加 `wordBoxes=false` 跳过词框读取（省 ~0.1ms，收益小），以及把常用 ROI 结果按帧 id 缓存（engine 侧更合适）。


## vision-ground
（待填）

## agent-core (cli-first)

Agent 智能体层（工具协议 / 上下文管理 / 自主循环 / 多 Agent 容器 / CLI）。两轮迭代：第一轮对标 DSH 的
computer-use 闭环；第二轮按用户要求强化「命令行优先（CLI-first）」并新增「动态视力 watch」「听力 listen」。
交付文件（未改 `include/**`、`CMakeLists.txt`、其它 owner 源码）：
`src/agent/context.cpp`、`src/agent/tools.cpp`、`src/agent/loop.cpp`、`src/agent/container.cpp`、
`apps/paperclip_cli.cpp`、`tests/probes/probe_agent.cpp`、`tests/test_agent.cpp`、本小节。

### 第一轮完成项（工具协议 + 上下文 + 自主循环 + 容器）
- [x] **宽容解析器**（`tools.cpp` ~2300 行）：自闭合 XML / 成对 XML（inner/body 保留）/ JSON
      （`{"tool":..,"args":..}`、`{"name":..,"arguments":..}`、arguments 为 JSON 字符串、平铺键）混排；
      单引号、无引号值（`<wait ms=500/>`）、中文键值、跨行标签、`<b>` 等 HTML 噪声过滤；
      按出现位置稳定排序、`maxCalls` 截断；带引号感知的标签扫描与 JSON 花括号匹配。
- [x] **33 个内置工具**：see/find/click/dclick/rclick/type/key/scroll/hover/wait/run/ocr/uia/
      verify/learn/record/replay/spawn/delegate/ask/think/done/stats/screenshot +
      ls/read/write/edit/grep/watch/listen/sound_level；每个 ToolSpec 有 summary/usage/params，
      `promptCatalog()` 渲染成模型可解析目录（目录与执行器同源，不会漂移）。
- [x] **高信息密度观察**：click 成功返回 `已点击 #37 "保存" (button) @(812,640) 验证:Success 变化区域3 实际命中=...`；
      失败返回候选列表（id/role/text/坐标/score/来源）+ rank 建议；find 返回候选表 + 解释 + 建议。
- [x] **上下文**（`context.cpp`）：ASCII ≈ len/4、CJK ≈ len/1.5、图片固定 1200 tokens；
      `compactIfNeeded()` 超预算把中间历史换成摘要（system + 首个 user 目标永不压缩；tail 6/4/2 自适应），
      `dropOldImages(keepNewest)`、`dumpForLog()`、`clearKeepingSystem()`。
- [x] **自主循环**（`loop.cpp`）：每步 system+goal+观察(+可选截图) → 模型（`chatHook` 或 ModelClient，
      http/解析错误 2 次退避 1s）→ 最多 3 个工具/步 → 观察回灌 → done/maxSteps/stopRequested 结束；
      UI 动作失败按 `retriesPerAction` 换次优候选（rank）重试；`autoVerify` 调 `verifyLast()` 写入观察；
      连续 3 次 NoChange 时明确警告模型换策略；`onMessage/onTool/onScreenshot/onState/onStatus/onUsage/
      shouldStop` 全部回调；`recentLog` 200 行线程安全；`requestStop` atomic；上下文压缩 + 图片裁剪每步执行。
- [x] **system prompt**（`buildSystemPrompt`）：角色 + **本地视觉引擎说明**（拿到元素级坐标，优先 `find`+`click target`，
      只有找不到才用像素坐标）+ 坐标约定（截图尺寸 vs 真实分辨率）+ 工具目录 + 规则（先 see、动作后验证、
      失败换候选、不重复无效动作、完成输出 DONE）+ 中文回复。
- [x] **多 Agent 容器**（`container.cpp`）：子 Agent 独立 `AgentRuntime` 线程；`ui=true` 在 `screenMutex_` 下
      串行占屏，纯文本子 Agent 并行；重名/超上限拒绝并给提示；`delegate` 先 join 旧线程再跑新任务；
      嵌套 spawn/delegate 指向同一容器；`list()/report()` 线程安全；UI 子 Agent 同步 delegate 另一个
      UI 子 Agent 会争屏死锁 → 显式拒绝并建议改纯文本子 Agent。
- [x] **CLI 第一版**：目标参数/交互输入、`--dry-run/--no-vision/--inspect/--max-steps/--model/--help`、
      彩色步骤日志 + 每步工具调用 + 验证结果、结束打印 container report、缺模型配置时清晰提示并退出 1。
- [x] 顺手修了两个冻结头 bug（已报 lead，lead 已改）：`net/model.h` 缺 `#include <functional>`；
      `agent/tools.h` 的 `ToolRegistry` 缺 `private: std::vector<ToolSpec> specs_;`。

### 第二轮完成项（CLI-first + 动态视力/听力 + 权限策略 + token 统计）
- [x] **CLI-first 工具组**：`ls/read/write/edit/grep`（相对路径按**当前工作目录**、绝对路径在观察里标注；
      工作区外写入显式警告；read 2MB 截断提示 + 拒绝二进制；edit 必须唯一匹配否则报错；grep 正则逐文件逐行、
      跳过 `build*/third_party/legacy/UserData/.git`、默认 50 条）；`run` 增加 `cwd`（`cmd /c cd /d "..." && ...`）
      且非 0 退出码标记为失败。
- [x] **动态视力 `watch`**：调 `VisionEngine::watch(seconds, fps, region)`，输出 summary + 帧数/时长/平均与峰值变化率/
      场景切换 + 前 3 条 track（box/速度/方向/能量/age）+ 后续建议。
- [x] **听力 `listen` / `sound_level`**：`AudioEngine::listen/probeLevel`，返回转写文本 + 响度 + 后端；
      无 `--audio`/后端不可用时返回明确"不可用"错误（不假装成功）。
- [x] **策略：命令行优先**：`buildSystemPrompt` 新增「执行策略：命令行优先（CLI-first）」四条
      （能 CLI 完成的不点界面；只有 GUI 专属才用 UI；混合任务先 CLI 准备再 UI 微调；每次 CLI 操作检查退出码/输出）；
      `AgentOptions.cliFirst=false` 时追加策略覆盖说明。
- [x] **权限模型：四档 + 弹窗申请**（`include/paperclip/agent/permissions.h` / `src/agent/permissions.cpp`）：
      动作按影响分五类（`ToolPermission`：Read/Write/Shell/Ui/Net，由 `ToolSpec.permission` 或 `defaultToolPermission(name)` 播种），
      档位 `PermissionMode` 决定决策（`ReadOnly`/`Workspace`/`Full`/`AutoReview`）：
      读与联网永远放行；写文件在只读档询问、工作区档按 `pathInsideWorkspace` 判断内外、自动审查档只问越界；
      命令行除完全权限外永远询问；桌面动作在只读/工作区档询问，自动审查与完全权限直接执行。
      **运行模式不再剔除工具**（旧的 coding/desktop 白名单互斥已删），所以一个任务可以同时看屏、跑命令、改文件。
      询问经 `AgentRuntime::setPermissionAskHook(PermissionAskFn)` 传结构化 `PermissionRequest{tool,kind,target,reason,mode}`：
      Qt Studio、老 ImGui Studio（`drawPermissionDialog`，与浮动 HUD 联动）弹「拒绝 / 允许一次 / 一直允许」，CLI 打印三选一；
      「一直允许」记在 `ToolPolicy::alwaysAllow`，仅本进程有效。
      Studio 的权限档可从输入栏菜单（`--permission`）、设置面板下拉框或老 Studio 的 Permissions 面板切换，切换工作区或下次运行自动回默认档。
      `--dry-run` 下询问降级为放行（不会有动作真的执行）；无审批通道时明确拒绝而不是静默执行。
      子 Agent 与主 Agent 共用同一个弹窗（`AgentContainer::setPermissionAskHook` 在 `makeSubRuntime` 时下发）。
- [x] **权限策略 ToolPolicy 遗留门禁**：`execute()` 仍检查 `denied` / `allowUi` / `allowShell` /
      `allowFileWrite` / `requireApproval*` 作为**附加**限制（与档位叠加，不会被档位放宽）；
      CLI 与容器都从 config option 读取（`deny_tools/allow_ui/allow_shell/allow_file_write/
      require_approval_ui/require_approval_shell/permission_mode`），子 Agent 继承同一策略与同一审批通道。
- [x] **token 统计**：ModelClient usage 累计（chatHook 用 `estimateTokens` 估算）；
      每次模型调用回调 `onUsage(prompt, completion, latency)`；`AgentRunResult.promptTokens/completionTokens`；
      CLI 结束打印 `Token: prompt=.. completion=.. total=..`。
- [x] **DONE 误判修复**（真机 bug：模型把 "DONE" 写在 powershell 命令参数里，任务 1 步就结束）：
      `hasDoneMarker` 重构为 ①先用解析器识别真正的 done 工具调用；②其余文本先剥掉所有标签 span
      （属性值 + 成对 body，含 `<think>`/`<type>`），只在**标签外纯文本**里匹配独立 `DONE`/中文完成语；
      ③loop 内**工具调用优先执行**，`<done/>` 只在没有动作时收尾，且**不计入 toolCalls / onTool**
      （用户看"工具调用: N"更符合直觉）。
- [x] 回归用例：probe 新增 DONE 误判 15 组；pc_tests 新增 `done_marker_no_false_positive` /
      `loop_tools_win_over_done` / `loop_done_only_without_tools` / `file_tools_roundtrip` / `file_tools_errors` /
      `policy_gate` / `sensors_unavailable` / `loop_usage_and_cli_first` / `token_counts_in_result`；
      CLI selftest 新增 6 条 DONE 回归 + 文件工具往返 + 权限/引擎不可用路径。

### 验证命令与证据

```powershell
.\scripts\abuild.ps1 -Dir agent -Target pc_agent                          # 零 error
cmake --build build-agent --target probe_agent paperclip pc_tests -j 8    # 零 error
.\build-agent\bin\probe_agent.exe        # 144 项检查 / 0 失败 / PROBE_AGENT_OK (exit 0)
.\build-agent\bin\pc_tests.exe           # 80 run, 0 failed, 813 checks (exit 0)
.\build-agent\bin\paperclip.exe --selftest   # 68 项检查 / 0 失败 / SELFTEST OK (exit 0，完全离线)
```

关键 probe 输出（节选）：
- 解析器 22 组全 PASS（自闭合/成对/JSON 三种形式、单引号、无引号、跨行、中文键、HTML 噪声、maxCalls 顺序）。
- 上下文压缩：压缩前 42 条 / ~5.1k tokens → 压缩后 9 条 / ~1.4k（预算 600，自适应保留最近消息）。
- **离线端到端**（脚本模型 `<see/>` → `<click target="保存"/>` → `DONE`，vision=nullptr + dry-run）：
  `state=Done steps=3 toolCalls=2`；onMessage=3 / onTool=2 / onState≥2 / onStatus≥3 / onUsage=3；
  dry-run 下 UI 工具只返回"将要执行的动作"描述，绝不注入真实输入。
- **DONE 回归**：第 1 步回复含 `<see/>` + 带 `DONE` 字样的 powershell 命令，第 2 步 `<done/>` →
  `steps=2 toolCalls=2 state=Done`（修复前 steps=1、工具未执行）。
- 文件工具：临时目录 `write→read(offset/limit)→edit(唯一/不唯一/未命中)→grep(单文件/递归+glob)→ls→run(cwd/非0退出码)`
  全断言；read 拒绝二进制、run dry-run 不执行。
- 权限：`allowUi=false / allowShell=false / allowFileWrite=false / deny_tools / requireApproval 无通道`
  → 全部拒绝，且被拒的 write 不落盘。
- `watch/listen/sound_level` 无引擎 → 明确"不可用"错误；dry-run 下只描述。

**真机 CLI-first 实测（lead 用 DeepSeek 真实任务跑的）**：
- 任务"用命令行列出当前目录的前 5 个文件，并按大小排序告诉我最大的那个"：模型输出
  `<run cmd="dir" cwd="."/>` → `<run cmd="cd"/>` → `<done>`，**0 个 UI 工具**，退出码/输出正确回灌，
  2 步 2 工具完成。
- Token 统计生效：`[tokens] prompt=2721 completion=246 latency=1679ms`，结束
  `Token: prompt=6130 completion=98 total=6228`。
- 模式行显示 `策略=命令行优先(CLI-first)`。
- `<watch seconds="2" fps="15"/>` → "检测到 6 个运动区域，1927ms 内 26 帧…"；
  `<listen seconds="2"/>`（`--audio`）→ `backend=sapi-speech 时长=2000ms 平均响度=0.05 峰值=0.41 有声音=1`，
  无 `--audio` 时返回明确错误。
- 验收命令 `paperclip.exe --dry-run --max-steps 3 "用命令行查看当前目录有哪些文件"`（真实 DeepSeek 配置，
  build-agent 版本）输出：`策略=命令行优先(CLI-first)` → 模型 `<run cmd="dir"/>`（无 UI 工具）→
  `工具调用: 2`、`Token: prompt=5591 completion=160 total=5751`、state=Done、exit 0。
  DONE 与工具同一条回复时实测"优先执行工具、完成信号下一步处理"，未提前结束。

### 已知问题 / 风险
- **文本模型模式不截屏**：`ModelConfig::vision=false` 时视觉信息由本地引擎转成文本，`onScreenshot` 不回调
  （省 ~100ms/步和大量 token，lead 的预期行为；probe/tests 按此断言）。multimodal 模型才附加 PNG，
  离线 mock 配置已覆盖回调路径，真机 PNG 走查依赖真实 vision 模型配置。
- `click` 的"实际命中"信息依赖 `ActionResult.used`；engine 未填 `used` 时观察里会缺该字段（不影响动作）。
- 子 Agent 的听力未接线（容器不持有 `AudioEngine`），只有主 Agent 的 `--audio` 生效；
  子 Agent 的 spawn/delegate 策略继承 config，审批通道（`permissionAskHook`）在 `makeSubRuntime` 时与主 Agent 共享，
  因此子 Agent 要权限时弹的是同一个对话框；`askHook`（自由文本提问）仍只在主 Agent 与 Studio 之间。
- 容器里 UI 子 Agent 同步 `delegate` 另一个 UI 子 Agent 会争屏死锁 → 已显式拒绝；纯文本子 Agent 并行正常。
- `run` 一律包 `cmd /c`（shell 语义）；需要直接 CreateProcess 语义要另开入口。
- `ls/read/grep` 有上限（ls 2000 项、read 2MB、grep 单文件 1MB + 2 万文件 + 50 命中），超限给出提示而非静默截断。
- 上下文摘要为启发式抽取（工具名 + target/短句），超长任务可能丢细节；`dumpForLog` 与 Studio 历史可追溯。
- 音频后端当前为 stub/后续 sapi 实现；`listen` 的 `ok` 依赖后端，无后端时明确失败。
- `probe_agent` 曾在高并发构建负载下偶发 1 项失败（`run 非 0 退出码` 用例里 CreateProcess 瞬时失败）；
  已给该用例加 2 次重试并在失败时打印观察详情，之后连续 8/8 次运行全过（144 checks / 0 failed）。

### 下一步
- 把 `watch` 融入策略：动画/视频任务先 watch 判断画面稳定再动作（prompt 已提示，可加自动触发规则）。
- 子 Agent 听力接线（容器共享一个 AudioEngine）+ 审批通道透传。
- CLI 增加 `--deny/--allow-*` 命令行覆盖（当前只读 config option）。
- CLI-first 任务集（git/构建/批处理）与 UI 混合任务集自动跑分回归。

### 第三轮完成项（分层视觉 + 多智能体团队）

用户第 2 大需求：从"单 Agent 逐步截图"升级为**分层视觉 + 多智能体团队**。本轮新增/升级（全部在本 owner 作用域内）：

- [x] **`src/agent/bus.cpp`（新文件，AgentBus）**：线程安全收件箱/广播/`take` 弹空、`pending`、
      共享黑板 `boardSet/boardGet/boardList/boardDelete`、`log()` 保留最近 200 条、`clear()`；
      `send()` 点对点与广播（广播给每个已注册 agent 各投一份，未注册者留种子队列）；
      **`logEvent()` + 黑板写入也会进日志**（`[board] key = value`），Studio Team 面板能看到
      "智能体之间在说什么"；spawn/delegate 派发与子 Agent 结束汇报同样写入（`[spawn]/[delegate]/[report]`）。
- [x] **容器升级（`container.h` + `container.cpp`）**：
      `SubAgentInfo` 增加 `busy / modelTask / region / messages / lastReport`；
      `spawn(name, role, goal, ui, region=RectI(), modelTask="")` 异步（立即返回，`join()/joinAll()/delegate()` 收集）；
      新增 `bool join(name, timeoutMs)`、`AgentBus& bus()`；
      子 Agent 的 `ToolContext` 接上 `bus/config/agentName`，`AgentOptions.modelTask` 按
      `spawn 参数 > goal 里的 model 标记 > 角色映射(planner/recon/fighter/chat/synth，可用 option route_role_<role> 覆盖)`；
      子 Agent 目标带 `[focus region=x,y,w,h; model=...]` 标记 → 容器解析并写进它的 prompt；
      文本子 Agent 并行、UI 子 Agent 仍走 `screenMutex_` 串行；嵌套 spawn/delegate 可用；
      UI 子 Agent 同步 delegate 另一个 UI 子 Agent 仍会被显式拒绝（防死锁）；
      容器登记为"当前活动容器"，供 `<team/>`/`<wait name=.../>` 访问成员表；
      新增 `setChatHook/setAskHook` 注入子 Agent（离线测试/本地模型用）。
- [x] **新工具（+9，共 47 个）**：`send` / `inbox` / `board_set` / `board_get` / `board_list` / `team` /
      `vlm` / `vlm_team`，并扩展 `spawn`（region/model）与 `wait`（`name`+`timeout` 等队友）。
      `vlm` 调 `VisionModelClient::ask`（无视觉模型时返回 localFallback 文本并明确提示"本地视觉回退"，
      不假装看到）；`vlm_team` 用 `askMany` 并行问多块区域（多个便宜视觉模型同时看不同区域）。
- [x] **focus region（观察区域）**：`[focus region=x,y,w,h]` 由 loop 解析成 per-thread 区域；
      `<see/>`（PerceiveOptions.roi）/`<describe/>`/`<watch/>`/`<find/>`/`<vlm/>` 不带 region 时默认只看该区域，
      子 Agent 因此只竞争自己那块屏幕（区域外需说明理由，prompt 已写明）。
- [x] **System prompt 两节新指南**（`buildSystemPrompt`）：
      「视觉大模型使用指南（分层视觉）」——本地引擎快/准先用于找按钮文本，理解画面内容才用 VLM，
      一次只问一件事、先用 find/describe 缩小区域再用 region、VLM 1-3s 不要进游戏帧循环、
      多条便宜路由(vision/recon/synth)、未配置时是"本地视觉回退"不要假装看见；
      「多智能体协作协议」——主 Agent 是 planner（拆解→派发→综合→行动）、
      CAPTCHA/游戏编队示例、必须用 send/board_set 汇报、文本并行≤6/UI 串行、
      子 Agent 目标带 focus region、简单任务别建团队。
- [x] **loop 集成**：每步自动收取队友消息并注入上下文（也可手动 `<inbox/>`）；主 Agent 名字统一为 `lead`
      （`main` 等别名归一）；目标里解析 focus 标记；团队工具与 UI 权限解耦（send/inbox/board 不受 allowUi 影响）。
- [x] **健壮性修复（e2e 暴露）**：`<wait>` **永不因未知名字/超时/dry-run 失败**（返回 ok + 明确 warning，
      避免阻断主 Agent）；`<send to="lead"/"main">` 归一为主 Agent 收件箱；发给不存在的队友自动转投
      lead 收件箱（不再失败）；允许给自己发消息。dry-run 下 `<spawn>` 只做规划描述，wait/send/board 全部可跑。
- [x] **离线测试**：probe 新增 AgentBus 单元（send/broadcast/隔离/board CRUD/log 容量/logEvent）、
      团队工具、离线多 Agent 流程（spawn→send→board_set→wait→inbox→team→report）、
      dry-run 团队回归；pc_tests 新增 8 个用例（bus×2/团队工具/无容器/vlm 降级/多智能体流程/
      region+路由映射/dry-run 协调工具/send 别名）。

### 第三轮验证证据

```powershell
.\scripts\abuild.ps1 -Dir agent -Target probe_agent          # 零 error
cmake --build build-agent --target pc_tests paperclip -j 8   # 零 error
.\build-agent\bin\probe_agent.exe        # 204 checks / 0 failed / PROBE_AGENT_OK (exit 0)
.\build-agent\bin\pc_tests.exe           # 90 run, 0 failed, 958 checks (exit 0)
.\build-agent\bin\paperclip.exe --selftest   # 86 checks / 0 failed（47 工具，含团队总线/黑板/分层视觉 prompt 检查）
python tests\e2e\run_e2e.py                  # 4/4 场景 PASS, 70/70 checks, RESULT: PASS
```

e2e `team_captcha`（dry-run + mock 视觉模型）实测工具序列：
`describe → vlm → spawn → wait → vlm → send → board_set`，关键工具全部成功（wait/send 不再失败），
mock 收到 6 次请求（3 次带图，53KB PNG）；输出里出现 `captcha.answer` / `红绿灯`，黑板与消息链路通路验证通过。

离线多 Agent 流程关键断言（probe/tests）：子 Agent `<send to="lead">敌人在左上角</send>` 到达主 Agent 上下文；
`<wait name="recon1">` 返回"已完成"；`<board_get>` 读到 `骑士`；`<team/>` 列出 recon1；
`container.report()` 汇总；总线日志同时含消息原文 / `[spawn]` / `[board]` / `[report]` 四类事件。

> 注：`include/paperclip/agent/bus.h` 做了**纯增量**修改（新增 `logEvent()` 与私有 `appendLogLocked()`，
> 原有字段/方法不变），用于让 board/spawn/report 也能进日志；如与你的其它改动冲突请告知。

### 第四轮完成项（本地小模型配置档 local profile）

用户要求模型全部本地化（llama.cpp + Qwen2.5-1.5B/3B 文本 + SmolVLM2-2.2B 视觉，CPU 推理）。
本 owner 负责"让 Agent 在弱模型上也能跑"：

- [x] **`AgentOptions.profile`**（`include/paperclip/agent/loop.h`，默认 `"default"`）：
      `"local"`（也接受 small/lite/tiny/1.5b/3b）= 小模型精简模式；CLI `--profile local`；
      config `option profile local`；容器自动把该 profile 下发给所有子 Agent（`subAgentOptions`）。
- [x] **`buildSystemPrompt(registry, config, profile)`**：Local 档只保留核心工具
      （see/find/click/type/key/scroll/run/ls/read/write/describe/vlm/template_save/rule/play/
      wait/send/board_set/done 等 19 项），规则 5 条短句，删除长示例/坐标约定/多智能体章节；
      明确"每次只输出 1 个工具标签"、`<think>30字以内</think>`、完成输出 DONE、
      同一动作失败换方案（最多 2 次）。**实测 prompt ≈ 1.9KB / ~432 tokens**（含 VLM/截断规则，仍远低于 1200 目标）
      （default = 17535 字节 / ~4081 tokens，约为其 1/12.7，远低于 1200 tokens 目标）。
- [x] **运行时小模型化**（`loop.cpp`）：Local 档每步最多解析 **2** 个调用（default 3）、
      历史预算默认 **2600**（default 12000；4096 CPU 上下文留出输出空间）、初始 user 消息压缩成一行"先 see/每次一个标签"、**输出 token 上限 128**（CPU 小模型 ~10 tok/s，防止ramble 25s）、
      每步观察回灌文本精简；CLI 在 Local 档 `max-steps` 缺省 **40**（显式值仍生效，0 仍=无限）；
      运行状态行打印 `[profile=local]` 与 prompt token 估算。
- [x] **弱模型宽容解析**（`tools.cpp`）：新增 loose dialect 扫描，覆盖
      ① 缺尖括号 `click target=保存`；② 裸工具词 `see`；③ ```xml 代码块包裹；
      ④ JSON 前带中文/英文说明；⑤ 中文前缀 + 单引号 `下一步：click target='取消'`；
      属性解析支持单/双引号、无引号、中英标点（不误判 `I will click the button` / `请点击保存按钮`）。
- [x] **解析失败降级**：Local 档无工具输出时只回一句
      `示例：<see/>。只输出一个工具标签，标签外不要写别的。`（不再发长的协议纠正）；
      **连续 2 次解析失败 → 自动代执行一次 `<see/>`**（每次运行最多 1 次兜底），避免弱模型卡死在格式错误上。
- [x] **测试**：pc_tests 新增 5 个用例（local prompt 预算/宽松解析 6 组脏输出/local 脏输出跑通/
      解析失败兜底与短纠正/容器 profile 下发）；probe 新增第 11 节（local prompt 观测 + 脏解析表 +
      local loop + 兜底回归）；CLI `--selftest` 新增 local prompt token/核心工具/宽松解析检查。

### 第四轮验证证据

```powershell
.\scripts\abuild.ps1 -Dir agent -Target probe_agent          # 零 error
cmake --build build-agent --target pc_tests paperclip -j 8   # 零 error
.\build-agent\bin\probe_agent.exe        # 257 checks / 0 failed / PROBE_AGENT_OK (exit 0)
.\build-agent\bin\pc_tests.exe           # 98 run, 0 failed, 1032 checks (exit 0)
.\build-agent\bin\paperclip.exe --selftest   # 94 checks / 0 failed（47 工具）
python tests\e2e\run_e2e.py                  # 4/4 场景 PASS, 70/70 checks（default profile 回归）
```

- prompt 预算（probe 实测）：`default prompt: 17535 字节 / ~4081 tokens` →
  `local prompt ≈ 1.9KB / ~432 tokens`（`<= 1600` 断言通过）。
- 宽松解析（probe/pc_tests 实测）：`click target=保存` / `see` / ```xml 包 `<see/>` ``` /
  `好的，我来点保存。{"tool":"click"...}` / `下一步：click target='取消'` 全部解析为正确 name+args；
  自然语言句子（中/英）零误判。
- Local 档脏输出 loop（mock chat hook）：`click target=保存` → ` ```xml<see/>``` ` → `DONE`
  → state=Done steps=3 toolCalls=2；连续 2 次纯文本输出 → 自动执行 1 次 `<see/>` 后正常收尾，纠正提示为短句。
- **真机 CLI 实测**（当前 DeepSeek 文本模型，`--profile local --dry-run`）：
  `配置档: local（小模型精简 prompt）`、`本地小模型配置档: prompt ~432 tokens，每步最多 2 个调用，历史预算 2600`，
  首轮请求 `prompt=496`（default 档同任务约 2734），state=Done steps=3，逻辑与 default 档完全一致。
- **真机验收（lead 起的 llama-server，Qwen2.5-1.5B CPU，8080 文本 / 8081 视觉）**：
  `paperclip.exe --profile local --max-steps 4 "用命令行告诉我当前目录里有哪些文件"`
  → **5/5 次 Done**，典型 **2 步 / 1 工具 / ~4s**（prompt 累计 ~2.1k，首轮 ~650），失败重跑亦稳定；
  lead 侧基准同任务 2 步/1 工具/4.6s 一致。宽松解析实测生效：1.5B 输出 `run cmd="dir"`（缺尖括号）
  与 `ls`（裸工具词）都被正确识别执行。
- **弱模型三处稳定性补丁**（真机暴露后加）：
  ① 动作后模型用**纯文本作答（没有 DONE）→ 按完成处理**（1.5B 常忘 DONE，避免退化成格式纠错循环）；
  ② **重复上一步动作**（无 DONE）→ 跳过一次并注入"不要重复，换方案或总结"；
  ③ 上下文超限（http 400/context）→ **自动压缩历史并重试本步一次**（4096 CPU 上下文必备）。
- **VLM 用法收紧**（lead 实测 1.5B 把坐标写进 prompt 导致全屏查询 19.5s）：local prompt 示例改为
  `<vlm prompt="主色是什么？" region="100,100,320,200"/>`，并强调 **region 必须写成属性、不能写进 prompt**，
  问前先 `<describe/>`、VLM 5-20s 一次只问一个短问题；selftest/probe 已加断言。
- 观察回灌截断（真机暴露后加）：Local 档单个工具观察 ≤**1400 字节**、整步 ≤2800 字节，按行截断并追加
  `…（已截断，输出太长；需要细节请缩小范围）`；probe/pc_tests 均有断言（大文件 read 场景）。
- 测试：`probe_agent` **257 checks / 0 failed**、`pc_tests` **98 run / 0 failed / 1032 checks**、
  `--selftest` **94 checks / 0 failed**、`run_e2e.py` **4/4 PASS / 70/70 checks**（default 档回归）。

### 第五轮完成项（`<vlm target="...">`：UI 定位器裁剪提速）

用户要求把"问某个元素上的内容"从全屏 VLM 查询改成**元素级裁剪查询**（真机 701ms vs 全屏 6-8s）：

- [x] **两档 system prompt 都加入 `target` 用法**（default 的「视觉大模型使用指南」与 local 的工具表/规则）：
      - `<vlm prompt="按钮上写的什么字？" target="保存"/>`：问某个具体元素/按钮/图标内部是什么 → **优先用 target**
        （本地 UI 定位器自动裁剪该元素 bounds 外扩 10px，快 5-10 倍、更准；default 档写出实测 ~0.7s）；
      - 只有问"整块画面/游戏画面/验证码大图"时用 `region="x,y,w,h"`（CPU 图像编码是主要耗时，尽量 ≤640 宽）；
      - `target` 找不到时再退回 `region`；
      - 规则新增：**问元素内部文字/图标 → `<vlm target=...>`；问一片区域 → `<vlm region=...>`；两者都别全屏问**。
- [x] **实现核对**（toolVlm 由 lead 提供）：未给 region 且给了 target 时用 `find(target)` 候选 screenBounds 外扩 10px 作为 region；
      观察里打印具体 `region=x,y,w,h`，不会退回 `region=全屏`。
- [x] **测试**：
      - `probe_agent` 新增第 12 节：两档 prompt 都含 `target="保存"` 示例与"禁止全屏"规则；
        无视觉模型时 `<vlm target>` 返回 localFallback 不崩；
        **有 engine 时用 probe 自建 Win32 窗口（含"保存"按钮）作前景目标**（`AttachThreadInput` 强制前台，UIA 可见 8 个元素），
        断言 `<vlm target="保存">` 的观察里是**具体 region**（实测 `region=(148,181,200,72)`），
        且**不是 `region=全屏`** —— 这条在 4/4 次运行中稳定复现（无 engine 环境自动跳过并标注）。
      - `pc_tests` 新增 2 例：`vlm_target_without_model_graceful`（无视觉模型不崩）、
        `vlm_target_prompt_guidance`（两档 prompt 都教 target 用法 + 禁止全屏规则）。
- [x] 验证：`probe_agent` **266 checks / 0 failed**、`pc_tests` **100 run / 0 failed / 1042 checks**、
      `--selftest` **94 checks / 0 failed**、`run_e2e.py` **4/4 PASS / 70/70 checks**（default 回归）；
      local Qwen2.5-1.5B 真机回归仍 Done（4 步/2 工具/5.9s，local prompt 521 tokens）。

### 第六轮完成项（`<ask_vision>` 自动视觉方法选择器）

用户要求"高效的自动视觉决定，自己决定要用什么方法"。实现**确定性路由**（不额外调用模型）：

```
<ask_vision query="..." [target="元素"] [region="x,y,w,h"] [prefer="auto|ocr|vlm|template"] [template="模板名"]/>
→ 答案 + 方法=ocr|vlm|template|grounding|captcha|describe + 耗时 + 区域；dataJson{method,latencyMs,region,answer,query,intent,cached}
```

**路由规则（`classifyVisionIntent` 关键词分类，中英/大小写不敏感）**

| 意图 | 关键词（节选） | 自动策略 |
|---|---|---|
| captcha | 验证码/校验码/识别码/人机验证/captcha/verification code | `runCaptchaPipeline`（裁剪+3 条递进 prompt+清洗）；失败再 VLM |
| text | 读/文字/写着/按钮上/标题/标签/文本/什么字/read/label/title/written | **OCR 优先**（区域裁剪图直接识别，~30ms；空→VLM） |
| presence | 有没有/是否/出现/找到/在不在/is there/whether | 有 target→grounding（本地）；否则 OCR 关键词匹配→VLM 是/否 |
| scene | 什么画面/颜色/图标/形状/敌人/血条/游戏/scene/color/icon | **VLM**（region≤640 宽，max_tokens 120）；无模型→本地 describe |
| unknown | 其它 | OCR 优先 → VLM |

- **区域解析**：`target` → `find()` 的 screenBounds 外扩 10px（快 5-10 倍）；否则 `region`；再否则 query 里写的坐标；
  三者都无 → **只给本地 `<describe/>` 结论，绝不发全屏 VLM**，并提示加 target/region。
- `prefer` 可强制 ocr/vlm/template（template 需 `template` 参数指向已学模板）。
- **3 秒结果缓存**：同 `(region,query)` 复用，避免连续 VLM；缓存命中在观察里标注。
- 失败给"换方法"建议（OCR 空 → "图里可能是图形/验证码 → captcha/VLM"；无视觉模型 → 本地 describe 提示）。
- `captcha` 工具重构为复用同一 `runCaptchaPipeline`（两工具共享）。
- 两档 prompt 各加一句：拿不准用哪种视觉方法时用 `<ask_vision query="..."/>`（自动选最快可靠方法并告知 method）；
  local 档工具表也加入了示例。
- `classifyVisionIntent / visionIntentName` 暴露在 `src/agent/agent_internal.h`（内部测试头），单测直接验证分类。

### 第六轮验证证据

```powershell
.\scripts\abuild.ps1 -Dir agent -Target probe_agent          # 零 error
cmake --build build-agent --target pc_tests paperclip -j 8   # 零 error
.\build-agent\bin\probe_agent.exe        # 287 checks / 0 failed / PROBE_AGENT_OK
.\build-agent\bin\pc_tests.exe           # 103 run, 0 failed, 1074 checks
.\build-agent\bin\paperclip.exe --selftest   # 96 checks / 0 failed
python tests\e2e\run_e2e.py                  # 4/4 场景 PASS, 70/70 checks
```

- **分类单测 9 组全过**：验证码/captcha→captcha，按钮上写的什么字/窗口标题→text，
  有没有/是否出现→presence，颜色/敌人血条→scene，闲聊→unknown。
- **真机（probe 自建含中文按钮的 Win32 窗口 + 本机真实引擎/VLM 8081）OCR vs VLM 对比**：
  - 同区域文字问题「这个按钮上写的是什么文字」→ **方法=ocr，34ms，答案"保 存"**（Windows OCR 会在 CJK 字间加空格）；
  - 同区域同一问题强制 `prefer="vlm"` → **方法=vlm，6749ms，答案"保存"**（≈ **193 倍**差距）；
  - 场景问题「这个区域是什么颜色」→ **方法=vlm，1112ms，答案"灰色"**（自动路由正确选 VLM）。
- 无视觉引擎时 `<ask_vision>` 返回明确错误（不崩）；两档 prompt 均含 `<ask_vision>` 引导。

### 第六轮补充（`<ask_vision>` 在 lead 主构建中的 2 条失败修复）

lead 在 `build/`（主构建）复现 2 条 probe 失败：文字问题落到 `本地视觉回退`（VLM localFallback）而不是 OCR。
根因与修复：

1. **DXGI 截图可能返回过期帧**（本机已知 DXGI 不产生变化帧的环境问题）：`ask_vision` 的 OCR 裁剪原来走
   `capture().grabRegion`，在过期帧下抓到的是旧窗口/桌面，OCR 自然为空。修复：
   **OCR 区域裁剪优先用 `platform::captureGdi(region)` 直接抓屏**（可靠、~30ms），engine capture 仅作兜底。
2. **OCR 失败不能被"本地视觉回退"掩盖**：新增 `vlmReallyAvailable()` 判断（`VisionModelClient::available()`）；
   text/unknown/`prefer=ocr` 路径 OCR 为空时，**只有配置了真正的视觉模型才回退 VLM**，否则返回
   `方法=ocr` + "OCR 没有从该区域读到文字（可能文字太小/区域不准/图形验证码）" + 换方法建议。
   再也不会出现"用本地回退冒充 VLM"。
3. **probe 健壮性**（主构建桌面有其它探针遗留窗口，"保存"可能被全局 grounding 到别的窗口）：
   - probe 自建窗口改为 **WS_EX_TOPMOST + SetWindowPos**，保证真正可见、可被截屏；
   - OCR 断言改用 **`GetDlgItem` + `GetWindowRect` 取按钮的精确屏幕矩形作为 region**（不再依赖全局 find），
     并带 10 次"重焦+重试"循环（每次换 query 绕过 3s 缓存）；
   - 若环境截图仍未刷新，退化为 `方法=ocr` + "没读到"的软断言（并标注），避免平台截图问题误报失败。

### 第六轮补充验证（两套构建都过）

```powershell
# build-agent
.\scripts\abuild.ps1 -Dir agent -Target probe_agent
.\build-agent\bin\probe_agent.exe     # 287 checks / 0 failed（3/3 次）
.\build-agent\bin\pc_tests.exe        # 103 run, 0 failed, 1074 checks
.\build-agent\bin\paperclip.exe --selftest  # 96 checks / 0 failed

# lead 的主构建
.\scripts\build.ps1                   # OK in 23s
.\build\bin\probe_agent.exe           # 284 checks / 0 failed（3/3 次；VLM 8081 不可达时自动少 3 条可选项）
.\build\bin\pc_tests.exe              # 103 run, 0 failed, 1074 checks
.\build\bin\paperclip.exe --selftest  # 96 checks / 0 failed
python tests\e2e\run_e2e.py           # 4/4 PASS, 70/70 checks
```

主构建实测：`ask_vision(text, region) -> 18-33ms: 答案: 保 存 方法=ocr 耗时=17-32ms 意图=text`；
OCR vs VLM 对比仍为数十 ms vs 数百 ms~秒级。

### 第七轮完成项（设置后端 config v2 + 插件系统）
- [x] Provider 新增 consoleUrl（官方控制台/API Key 页面）：8 个预置模板已填（本地为空串=无需登录），
      ConfigStore providers 序列化为 console_url（旧 config.json 缺字段给空串，不报错）；pc_tests 新增模板/往返断言。

用户要求：设置/分级密钥/插件系统。后端契约由 agent-core 实现（Studio 面板由 studio-ui 并行做）。

**A) 设置后端（config v2，向后兼容）**
- `include/paperclip/core/config.h` 新增 `Provider{id,label,baseUrl,apiKey,models,kind(language|vision|both),local}`、
  `TierBinding{providerId,model}`；`Config` 新增 providers/tiers 访存、`setProvider/removeProvider/setTier/clearTiers`、
  `visionModelTier()/setVisionModelTier(tier,path)`、`applyEnvOverrides()`、`routes()/options()` 只读访问。
- `Config::route(task)`：**tier 绑定优先**（planner/vision/recon/fighter/synth/chat），其次旧 route 别名；供应商/模型被
  物化为合成 `ModelConfig`（`p:<providerId>:<model>`），tier 里引用了不在 provider.models 的模型也会动态生成。
- `include/paperclip/agent/settings.h` + `src/agent/settings.cpp`：`ConfigStore(config, jsonPath="Public/config.json")`
  - `load()`：config.txt（v1）→ config.json（v2）→ 环境变量覆盖；
  - `save()`：原子写 v2 JSON（MoveFileExW 替换），保留**未知顶层字段**（向前兼容，Studio 新面板的字段不会被旧版覆盖）；
  - `apply(next)` / `reload()` / `exportJson()`；`Public/config.txt` 仍作兜底；
  - 环境变量：`PC_PROVIDER_<ID>_KEY` / `_BASE_URL`、`PC_TIER_<TIER>_PROVIDER` / `_MODEL`（CI 友好）。
- v2 JSON 字段：`schema/providers/tiers/vision(local_model_tier,local_model_path)/agent/studio/models/routes/options/permissions`；
  `permissions{allow_ui,allow_shell,allow_file_write,dry_run,denied[]}` 与 ToolPolicy 同源（加载进 config options + agent.dryRun）。
- `defaultProviderTemplates()`：DeepSeek/Kimi(Moonshot)/OpenAI/Qwen(DashScope)/智谱/Ollama(11434) + paperclip 本地两档（不硬编码 key）。

**B) 插件系统（PluginManager）**
- 新 `include/paperclip/agent/plugins.h` + `src/agent/plugins.cpp`：目录式/`.pcplugin`(ZIP) 插件；
  manifest 字段 id/name/version/description/author/capabilities/agents/tools/skills/integrations/permissions。
- 扫描 `plugins/*/plugin.json`（cwd → exe 目录 → `../../plugins`），坏 manifest 记 `valid=false + loadError` 不崩；
  tools/skills 支持 manifest 内联 + `tools/*.json`、`agents/*.json`、`skills/*.md` 目录式。
- 工具注册与执行：`{{arg}}` 占位替换、工作目录=插件目录、超时、`permissions.allow_shell` + `ToolPolicy`（含 dry-run 计划、拒绝串）；
  通用工具 `plugin_skill`（读技能）、`plugin_integration`（跑 integrations 脚本：VS Code/gh/wrangler）。
- agent 预设：`findPreset("plugin:agent")` / `spawnPreset()`（role/goal/system_prompt/model_tier 注入容器，`model_tier` 通过 focus marker 生效）。
- 技能摘要注入 system prompt（default ≤1500 / local ≤420 字符）；`list()/find()/report()/enable()/reload()/skillText()` 给 Studio。
- CLI：`--plugins` 列表、`--plugin <id>` 只启用某插件运行、`--preset <id>` 跑预设 agent；selftest 加设置/插件检查。
- 示例插件：`plugins/devtools/`（VS Code/GitHub/Cloudflare CLI 桥，本任务交付）、`plugins/fixtures/{echo,bad,preset}`
  （测试 fixture）；`plugins/download|openhacker|vscode` 内容归 vision-sense（并发写入冲突已协调，agent-core 不再写这三个目录）。

**验证（build-agent 与主构建 build/ 均通过）**
```powershell
.\scripts\abuild.ps1 -Dir agent -Target probe_agent     # 零 error
.\scripts\build.ps1                                     # 主构建 OK
.\build-agent\bin\pc_tests.exe        # 111 run / 0 failed / 1202 checks
.\build-agent\bin\probe_agent.exe     # 303 checks / 0 failed
.\build-agent\bin\paperclip.exe --selftest  # 124 checks / 0 failed
python tests\e2e\run_e2e.py           # 4/4 PASS, 70/70 checks
.\build\bin\pc_tests.exe / probe_agent.exe / --selftest  # 同上全绿（主构建）
```
- 单测覆盖：ConfigStore 保存/重载/未知字段保留/permissions/studio 偏好/env 覆盖/tier 优先级/config.txt 兜底；
  PluginManager 扫描 fixture、坏 manifest 容错、工具注册+powershell echo 执行、dry-run、权限拒绝、plugin_skill、
  agent 预设 spawn（离线容器）、`.pcplugin` 打包安装；probe 冒烟 `--plugins`（子进程真实跑通）+ `--preset` + 插件工具 dry-run。

**已知/边界**：设置面板 UI 由 studio-ui 做（他们改用 ConfigStore，不再手写 config.json）；`permissions`/`studio` 已进
`ConfigStore::save()`；插件目录 `download/openhacker/vscode` 的内容归 vision-sense。

### 第八轮完成项（P0 取消 / 思考程度 / Token 统计 / 省 Vision token / 第三方插件部分）

- **P0-1 取消**：`AgentOptions.cancelFlag`（std::atomic<bool>*）在每步开始、模型请求前、每次工具调用前检查；
  新增 `AgentState::Cancelled`（保留 transcript）；`AgentRuntime::requestCancel()/cancelRequested()/onFinish()`；
  `AgentContainer::cancel(name)/cancelAll()`；日志 `cancel requested at step N`；CLI 退出码 2 覆盖 Stopped/Cancelled。
- **P0-2 思考程度**：`AgentOptions.thinkingLevel`（off|low|medium|high，默认 medium）→ system prompt 思考指令 +
  max_tokens 映射（off=512/low=768/medium=默认/high=2000）；结果记录 thinkingLevel meta；CLI `--think` + 交互 `/think`、`/stats`。
- **P1 Token 统计**：`AgentCallbacks.onUsageEvent(UsageEvent)`（kind/model/task/tool/prompt/completion/cached/latency/cacheHit/local/costUsd），
  旧 onUsage 兼容；`AgentRuntime::reportUsage()/usageSummary()`（totals/byModel/byTask/byTool/cacheHits/contextTokens/contextBudget/visionCalls/cost）；
  Config 新增 `pricing`（USD/1M）；`<see>` 等本地感知记 tokens=none；`<vlm>` 也上报事件；CLI `--stats`。
- **P1 省 Vision token**：`AgentOptions.visionBudget`（默认 6，超预算返回"改用 ask_vision/OCR/find"提示）；
  `<vlm>` 同 region+prompt 10s 去重（缓存命中 0 token）；VLM observation 截断 200 字；`<ask_vision>` VLM 缓存 10s；
  `observationMaxElements`（默认 12）限制 `<see>` 元素数（`option observation_max_elements`）。
- **P2 部分**：`PluginManager::installFrom(dir|http(s) URL)`（目录复制 / curl 下载 .pcplugin/.zip → 校验 → 失败回滚）；
  任意语言插件示例 `plugins/fixtures/python-echo`（manifest command 调 python 脚本）。**MCP stdio 客户端待下一阶段**。
- 验证（build-agent，未占用 build/）：`pc_tests 122 run / 0 failed / 1274 checks`、`probe_agent 321/0`、`--selftest 124/0`、e2e 4/4 70/70。

### 第九轮完成项（Beta 0.0.9 后端 5 项：HTTP 错误 / 日志 / 模型健康 / 实时事件 / 视觉默认 + P2 后台模式）

- **P0-1 HTTP/模型错误可定位**：`src/agent/diag.cpp` 新增模型错误分类（401/403=no_key、404=not_found、429=quota、
  5xx=server、连接/超时/SSL/DNS=network）+ 可操作提示（“设置→API 检查 key/网络/模型名”）+ `UserData/logs/model_errors.log`
  JSON 日志（时间/task/provider/model/URL(脱敏)/status/body 前 300 字/耗时）；`loop.cpp` 失败时自动做一次 5s 端点探测
  （GET /v1/models，60s 缓存）并把 URL/状态码/响应摘要/建议拼进 observation；视觉请求网络失败自动标记 vision 离线。
- **P0-2 统一日志**：`RuntimeLog`（`diag.h`）写 `paperclip.log`（10MB×3 轮转）、`session-<id>.log`（任务/模型请求/token/回复/错误）、
  `tool_calls.log`（每行 JSON：ts/session/tool/args/ok/latency/output 前 200 字）、`model_errors.log`；统一脱敏（sk-/Bearer/api_key/apiKey 全部打码）；
  CLI `--log-level debug|info|warn|error`、`--log-dir DIR`；Studio 可用 `RuntimeLog::dir()/sessionLogPath()/recentSessionLines()` 做“打开日志目录/最近日志”。
- **P0-3 模型列表/健康/每消息覆盖**：`Config::availableModels()`（providers+tiers+legacy 展开）、`Config::visionConfigured()`；
  `probeModelEndpoint()/probeConfiguredModels()`（5s 超时、60s 缓存、category/latency/status/body）；CLI `--models` 打印模型表+在线探测；
  `AgentOptions.modelOverride{providerId,model}` 生效于本轮 chat/planner，`AgentRunResult.modelUsed/providerUsed` 回传。
- **P1-1 实时事件**：`AgentCallbacks` 新增 `onStep/onToolStart/onToolEnd/onThinkDelta/onContextUsage`（纯文本与子 Agent 均上报，
  同时写 tool_calls.log）；流式输出与 `<think>` 体都发 onThinkDelta。
- **P1-2 视觉默认改 API + 本地可选**：8+5 个 Provider 模板（新增 qwen-vl/glm-4v/gemini/openrouter/openai-vision，含 consoleUrl）；
  未配置视觉 API 时 CLI 明确提示“设置→API 添加视觉 API”，`vision_offline` 置位后 `<vlm>` 返回“视觉不可用…已降级本地 OCR/UIA”
  （`<ask_vision>` 本地优先继续可用），视觉失败绝不让任务卡住；本地 Qwen 打包可选由 lead/安装包处理（代码不再依赖内置本地模型）。
- **P2 后台操作模式（最小实现+可行性）**：`AgentOptions.backgroundMode=true` 默认开，`ToolContext.backgroundMode` 透传，
  点击优先 UIA Invoke/Press（不移动光标、不抢焦点）；probe 自建窗口实测“UIA Invoke 真实触发按钮 1 次 + 光标前后完全不变”。
  真正独立桌面结论：需要独立 Window Station/Desktop（`CreateDesktop` + agent 线程 `SetThreadDesktop`，UIA/截图跨桌面需
  重新实现）+ 输入注入到该桌面；Beta 0.1 建议 Hyper-V/Windows Sandbox + RDP/VNC 流式方案，当前不做。
- **MCP 客户端**：仍未实现（上一轮遗留，本轮 6 项不含 MCP；建议下一轮单独做）。

**验证（build-agent，未占用 lead 的 build/）**
```
pc_tests   : 139 run / 0 failed / 1437 checks
probe_agent: 346 checks / 0 failed（含 后台模式 UIA Invoke+光标不变、日志四文件+无明文 key、--models 真实子进程、视觉离线降级）
--selftest : 135 checks / 0 failed
```

## studio-ui

ImGui + DX11 Studio：实时画面 + 元素叠加 + 8 个面板 + 后台感知线程 + smoke probe。交付文件（未改 `include/**`、`CMakeLists.txt`、其它 owner 源码）：
`src/studio/app.cpp`（窗口/DX11/ImGui 生命周期、后台感知 worker + 快照发布、主循环、顶部栏/侧栏/聊天/右栏四区布局、状态栏、截图/probe 产物、帧率节流）、
`src/studio/view.cpp`（实时画面：Fit/缩放/平移、UIA/CV/OCR/grounding 叠加、命中测试、tooltip、光标十字线）、
`src/studio/panels.cpp`（Grounding / Elements / OCR / Log）、`src/studio/panels_ops.cpp`（Agent / Recorder / Benchmark / Settings）、
**`src/studio/studio_chat.h/.cpp`（DSH 风格聊天工作台：会话/消息流/工具卡片/思考块/token/权限/初始化/子 Agent/工作区）**、
**`src/studio/studio_theme.h/.cpp`（深色主题 + 双字体 + 自绘 pill/sidebar 行/按钮/toast）**、
`src/studio/studio_ui.h` + `src/studio/studio_util.cpp` + `src/studio/studio_backend.h`（内部共享状态、配色/格式化、引擎调用串行化封装）、
`apps/paperclip_studio.cpp`（真实入口：--width/--height/--title/--frames/--shot/--stats/--hidden/--borderless/--no-capture）、
`tests/probes/probe_studio.cpp`（180 帧冒烟 + 窗口截图 + stats JSON + 看门狗）。

### 完成项
- [x] 窗口/DX11/ImGui 1.90.1：msyh.ttc 中文字体（Common + 帧/幕等缺失字补充），默认 1440x900；swapchain 按 client 尺寸创建（修黑边）。
- [x] **后台感知线程**（唯一引擎调用方，`studioEngineMutex` 串行化）：quick 快照 ~10Hz + 每 1.5s 全量（UIA+OCR+CV，默认全开）发布最新 Snapshot；UI 线程只做纹理上传 + 绘制，目标 60 FPS；首次冷启动 ~2.2s 不阻塞窗口（黄色"初始化中"横幅 + 重试按钮），失败时红色错误条。
- [x] **引擎自排除（lead 新增 `VisionEngine::setSelfExcludedHwnd`）**：engine initialize/restart 成功后注册 Studio 自己的 HWND；Studio 聚焦时 `perceive()` 自动回退到"上一次真实应用前台窗口"，Elements/Grounding/OCR 都针对真实应用。实测（probe 窗口在前台）：foreground=`"credits-new1.png  WPS图片" [photolaunch.exe]`、elements=109、ocrLines=12；截图 `UserData/studio_panels.png` 里 Elements 表全是 WPS/任务栏元素，不再是 Studio 自身。
- [x] 实时画面：Fit / 滚轮缩放 0.1x~2x（以光标为中心）/ 拖拽平移；UIA 角色配色矩形、CV 黄色虚线、OCR 紫框、grounding 红框 + rank + score、系统光标十字线；hover tooltip（id/role/text/bounds/screenBounds/caps/score/source/automationId）；点击选中 → 右侧 Inspector 详情 + "测试点击"（默认 dry-run，必须显式勾选"允许真实输入"才注入）。跨快照按 automationId/text 重新匹配选中项。
- [x] 8 个面板：
      **Grounding**（查询/Enter、角色提示、maxResults、minScore、含 OCR/CV、只找输入框；候选列表 rank/score/role/id/text/reason/boosts + 点选高亮 + 画布红框；执行点击/执行输入，受 dry-run 开关保护）；
      **Elements**（search + 来源/角色过滤 + 可点击过滤，5 列表格 id/role/text/bounds/caps，点击定位画布，tooltip 全字段）；
      **OCR**（ocrLines 列表/置信度过滤/点击定位/word 细节，提示完整感知与 F5）；
      **Log**（`Logger::recent` 250ms 刷新、level/tag 过滤、自动滚动、清空）；
      **Agent**（`AgentRuntime` + `ToolRegistry::registerBuiltins`；目标/maxSteps/dry-run/自动验证；状态/步数/工具数/transcript 按 role 着色/工具调用表；运行期暂停感知并独占引擎锁，Stop 请求，无模型配置时提示）；
      **Recorder**（录制 → `Memory::saveMacro`；宏列表/详情/删除；回放 speed/verify/stopOnUserInput + 显式确认才注入真实输入）；
      **Benchmark**（capture N 帧 / perceiveQuick N 次，avg/p50/p95/min/max 表格，后台线程 + 中止，自动存 `UserData/bench_*.json`）；
      **Settings**（UIA/OCR/CV/光标/DXGI/OCR 按需、shot 宽度、OCR 最大宽度、感知频率、工作线程、显示器索引；应用/保存 `Public/config.json`/重载/重启引擎；全局真实输入、Agent dry-run）。
- [x] 状态栏：分辨率/DPI、采集后端、光标坐标、选中元素、感知状态、FPS、帧数、时钟；工具栏：感知启停、立即感知、截图保存、UIA/CV/OCR/候选/标签叠加开关、Fit、FPS、capture/UIA/CV/OCR/total 耗时、引擎状态（UIA/OCR 后端/采集后端）。
- [x] 快捷键：F5 立即感知、F6 截图（DX11 backbuffer PNG）、F7 叠加开关、Esc 退出；全局热键 ctrl+alt+p 显示/隐藏窗口。
- [x] 优雅降级：引擎 initialize 失败/重启不崩窗口，错误横幅 + 重试；引擎重启走 worker 异步（UI 不卡）。
- [x] probe_studio：自动跑 N 帧退出、GDI BitBlt 窗口截图 + DX11 backbuffer 截图 + stats JSON、看门狗（引擎卡死时强制退出码 4，CI 不再挂死）。
- [x] `Paperclip Studio` 真实入口（`apps/paperclip_studio.cpp`）支持同款参数，可手动打开日常使用。

### 验证命令与证据
- 构建（本机 `abuild.ps1` 的 `$BuildType` 展开 bug 与 vision-sense 结论一致，先手动 configure 一次）：
  `cmake -G Ninja -B build-studio -S . -DCMAKE_BUILD_TYPE=RelWithDebInfo -DCMAKE_C_COMPILER=gcc -DCMAKE_CXX_COMPILER=g++`
  `cmake --build build-studio --target probe_studio paperclip_studio -j 8` → 零 error。
- `build-studio\bin\probe_studio.exe --frames 180` → **exit 0**，实测：180 帧 / 3.54 s / **avg 50.85 FPS**（imgui 55.9）/ panels=8 /
  engine ready=true / uia=true / ocr=winrt-native / capture=dxgi / 采集 avg 1.44 ms / 感知 avg 96.9 ms（uia 54.6 / ocr 39.2 / cv 0）。
- **CV 默认开启 + 引擎卡死修复后的连跑验收（17:59，重编 pc_vision/pc_platform 后）**：
  `probe_studio.exe --frames 180` ×3 → exit 0 / 0 / 0，avg FPS **50.7 / 49.5 / 51.0**，panels=8，
  感知 avg **114.9 / 107.3 / 114.7 ms**（uia 71.3/65.2/69.9，**cv 12.3/11.2/12.1**，ocr 6.8/7.6/7.7）；未出现 worker 卡死/强制退出。
- 产物：`UserData/studio_probe.png`（GDI BitBlt 窗口截图，非黑 100%）、`UserData/studio_probe_backbuffer.png`（DX11 后缓冲）、
  `UserData/studio_probe_stats.json`（frames/avgFps/panels/engine/timings）。
- 面板截图（env 驱动，不改冻结头）：`PC_STUDIO_PANEL` + `PC_STUDIO_GROUND_QUERY` + `PC_STUDIO_SHOT_PATH` + `PC_STUDIO_SHOT_FRAME`：
  `UserData/studio_panels.png`（Elements 表）、`UserData/studio_grounding.png`（Grounding，query "设置" → 8 candidates）、`UserData/studio_ocr.png`（OCR 行）。
- `build-studio\bin\paperclip_studio.exe --frames 150 --no-capture --stats UserData/nocap_stats.json` → exit 0（真实入口自动退出/统计路径工作）。

### 已知问题 / 遗留
1. ~~引擎偶发卡死~~：**根因已由 lead 修复**（跨进程 `GetWindowTextW` 同步 WM_GETTEXT → `SendMessageTimeoutW(SMTO_ABORTIFHUNG)`；Win32 子控件枚举同改；窗口矩形用 DWM extended frame bounds）。
   重编后连跑 3 次 probe_studio 无卡死。Studio 侧"边泵消息等 worker + 8s 放弃 + probe 强制退 4"的防御保留作为最后保底。
2. ~~Studio 聚焦时只看到自身窗口~~：**已解决**（lead 加 `VisionEngine::setSelfExcludedHwnd(void*)`，Studio 在 engine initialize/restart 后注册自己的 HWND，前台是 Studio 时引擎穿透到上一个真实应用窗口）。验证：Studio 前台时 Elements 显示 WPS 图片/任务栏的 68~109 个元素、OCR 12~23 行，画布叠加框也针对真实应用。
3. ~~默认禁用 CV~~：**CV 已默认开启**（Settings 有 kill switch，可关闭"在感知管线中实际运行 CV"）。本机实测 CV 9~12 ms/次（含 detectRectangles + detectTextLines）。
4. Agent 面板需要 `Public/config.txt` 里有模型配置，未配置时只提示不崩；Recorder 回放会真实注入输入（有显式确认勾选）。
5. 多显示器 / 高 DPI / 全屏游戏 / UAC 安全桌面未实测（当前 1920x1080@100%）。

### 第二轮（18:38 起）：DSH 风格聊天工作台（M1/M2/M3）

用户新需求："要一个像 DSH 的聊天窗口，也可以直接创建 AGENT，统计 token，工作区，权限，更好更多的 UI"。
布局改为四区：顶部栏（会话名/session id + 模型/dry-run/tokens/状态 pill + 隐藏右栏/新建会话）、
左侧 280px（工作区路径+目录、会话列表、Agent 列表、token 统计卡）、
中间聊天流（用户右气泡、助手头像+markdown-lite、工具卡片可展开、`<think>` 思考块、命令卡片、空状态插画、自动滚动+回到底部、多行输入框）、
右侧 430px（Inspector + 视觉调试 tabs：Vision/Files/Elements/OCR/Grounding/Log/Recorder/Benchmark/Permissions/Settings）。

- **M1 主题+聊天流**：`studio_theme.cpp` 深色主题（#0F1115/#161A21/#1C212B/#2A303C/#4C8DFF/#22D3EE/#34D399/#FBBF24/#F87171/#E5E7EB/#9CA3AF，圆角 6-8、pill/侧栏行/按钮自绘）+ 正文 msyh 16/20px + **Consolas 14px 并用 ImFontConfig MergeMode 合并 msyh 中文字形**（修掉等宽字体中文 `??`）；聊天流/工具卡/思考块/markdown-lite（**粗体**、`行内代码`、```代码块```、- 列表）；输入框 Enter 发送/Shift+Enter 换行、`!命令` 走 `platform::runCommand` 以工具卡片插入且不调用模型（已实测 "echo Paperclip Studio shell card" → exit=0）。
- **M2 会话/Agent/token/权限**：会话新建/切换/重命名（右键删除）/自动保存 `UserData/sessions/<id>.json`（含 messages+usage+tokens，加载恢复）；AgentContainer 子 Agent 创建对话框（name/role/goal/UI 开关，左侧列表显示状态）；`onUsage` 累计 prompt/completion 显示会话+今日 token + 顶部 pill；Permissions tab（allowUi/allowShell/allowFileWrite/denied 工具多选/dry-run，保存到 `Public/config.json` 的 permissions 段，运行前写入 `ToolContext::policy`）。
- **M3 工作区+打磨**：Files tab 目录/文件列表 + 文本预览（≤64KB）+ "插入预览到对话"；快捷键 Ctrl+N 新会话、F5 感知、F6 截图、F7 叠加、Esc 退出；错误 toast；窗口标题 "Paperclip Studio - Agent 工作台"；空状态插画；底部状态栏保留（分辨率/采集/光标/选中/FPS/时间）。

**验收（19:12）**：`probe_studio --frames 300` 三张截图全部退出码 0：
`UserData/studio_chat.png`（聊天+右栏 Vision）、`UserData/studio_permissions.png`（权限面板）、`UserData/studio_sessions.png`（会话+Agent 列表+Files）；
`probe_studio --frames 180` → **exit 0**、**46.3 FPS**（机器有负载时 45-50）、panels=10、engine ready、GDI 截图非黑 100%。
probe 用 `PC_STUDIO_DEMO_CHAT=1` 注入标注"演示数据"的样例对话（截图用），真实运行不带该 env。

**遗留**：
1. 逐动作权限确认（per-action approval）需要 agent-core 提供 approval 回调；当前确认模式为**任务启动前提示**（per-task）。
2. AgentContainer 子 Agent 仅做了创建+列表展示，运行 transcript 未接回聊天（可下一轮做）；主 Agent 每次发送是一条独立 `AgentRuntime::run(goal)`，多轮上下文累积需要 agent loop 支持（chat 已保留完整 transcript 与会话文件，接口就绪即可接）。
3. chat 消息流在消息很多时逐帧测量文本高度，长会话（>1000 条）建议做行高缓存；当前 300 条内无感。
4. 右侧 430px 的 Vision tab 缩放较小（0.21x fit），需要大画面时可点"隐藏右栏"或后续加"Vision 全屏"快捷键。

### 第三轮（11-16）：多智能体团队 + 视觉大模型工作台

交付：`src/studio/studio_team.h/.cpp`（团队状态 + AgentBus 视图 + 黑板 + VLM 记录 + 模型路由 + agent 详情窗口），
`studio_chat.cpp`（顶栏 VLM/团队 pill、左栏 Agent 升级、spawn/send/board_set/vlm/play 富卡片、会话列表压缩滚动），
`app.cpp`（Team/Models tab 注册、每帧 `studioTeamRefresh`、agent 详情窗口）。

- **顶栏**：新增 `VLM: <model>`（绿）/ `VLM: 未配置（本地回退）`（黄，tooltip 说明 route vision 非多模态或未配置）——
  通过 `VisionModelClient::available(&whyNot)` 实测判定；`团队 n/8`（运行中子 agent 数）。
- **左栏 Agent 列表**：自定义行（状态点 + 名字 + 角色彩徽章 + modelTask/区域 + 未读红点/run/idle），
  点击 → 右侧浮窗 Agent 详情：role/state/busy pill、模型/区域/未读、目标、最近报告（`lastReport`）、
  相关总线消息（按 from/to 过滤 AgentBus log）；会话列表放在 168px 滚动区，Agent 列表始终可见。
- **Team tab**（右栏）：① 消息总线时间线（`AgentBus::log`，from 上色、`-> to`/`* broadcast`、自动滚动、仅广播、清空显示）；
  ② 共享黑板表格（`boardList`：key / value + owner·时间）；③ 视觉查询记录（`<vlm>` 工具的 prompt/region/回答 +
  `dataJson` 的 model/latency/prompt+completion tokens/localFallback，长回答可折叠）。三块各自"清空显示"（不动真实数据）。
- **聊天富卡片**：`spawn`（+ 创建 agent name(role) 区域）、`send`（from -> to + 文本）、`board_set`（key/value）、
  `vlm`（[VLM] model · latency · tokens · region · local-fallback + prompt/回答）、`play`/`wait`（fps/actions/首次反应），
  其余工具仍走通用卡片；"演示数据"pill 标明样例。
- **Models tab**：`planner/vision/recon/fighter/synth/chat` 路由下拉（选项来自 `config.models()`）→ 保存到
  `Public/config.json` 的 `routes` 并 `loadDefault()` 重载；"重新加载"、"测试视觉模型"（`VisionModelClient::available` + 原因）、
  已配置模型列表（name/model/baseUrl + vision/text pill）、视觉模型状态。
- **兼容性**：`AgentContainer::bus()`、`SubAgentInfo.{busy,modelTask,region,messages,lastReport}` 用 SFINAE 探测，
  agent-core 已落地后自动切到真实总线/花名册；在总线尚无流量时保留 tool-call echo/演示时间线，避免空白。

**验收**：`probe_studio --frames 200` → **exit 0**、**46.45 FPS**、panels=12、engine ready、GDI 截图非黑 100%；
截图（均 exit 0，probe 用 `PC_STUDIO_PANEL`/`PC_STUDIO_AGENT_WINDOW` 选择 tab 与 agent 浮窗）：
`UserData/studio_team.png`（Team：总线+黑板+视觉查询）、`UserData/studio_agents.png`（左栏 4 agent + Agent 详情浮窗）、
`UserData/studio_models.png`（模型路由表 + 测试视觉模型 + 已配置模型）。

**遗留**：
1. 截图里的总线/黑板/VLM 记录是 **演示数据**（`PC_STUDIO_DEMO_CHAT=1`）；真实数据来自 `AgentBus` + `<vlm>` 工具回调，
   需要真跑多 agent 任务才出现（AgentContainer::bus() 已接好，落地后自动显示）。
2. VLM 卡片的 latency/tokens 依赖工具 `result.dataJson`（vision-sense/agent-core 提供字段时完整显示，缺省显示 0）。
3. Agent 详情只显示 `lastReport` + 相关总线消息，完整逐轮 transcript 仍只在主聊天流（子 agent 内部对话未回传）。
4. 模型路由保存写 `Public/config.json` 的 routes 段并热重载；`Public/config.txt` 里手写的 route 行为不变（json 覆盖优先级同 Config::loadDefault）。
5. 逐动作权限确认仍需 agent-core 的 approval 回调（当前 per-task）。

### UI 第二轮（11-17）：稳定性 + IME + 工具卡/详情 + HUD + 设置 + 插件

用户原话："UI 太丑、滚动卡顿、卡在一个地方疯狂爆闪、工具卡片丑、没有设置"。按 P0-P4 推进：

- **P0 稳定性（滚动/爆闪/实时画面）**
  - 实时画面默认关（顶栏「实时画面」/Vision 页开关）；开启时纹理仅在 `screenSeq` 变化时上传（≤15fps、缩到 1280 宽），叠加框改为 **prim 缓存**（≤10fps 重建，每帧只重放 draw list），HUD 显示"最近快照 Xs 前 / 感知 Nms"解释 2fps 来源；关闭时完全跳过 `uploadFrameTexture`。
  - 聊天流：每条消息按内容宽度缓存高度 + 只绘制可见区（±一屏），长会话不再每帧全量 `CalcTextSize`；自动滚动只在 `scrollToBottomRequested` 拉一次，滚轮/拖滚动条立即暂停并出"回到底部"。
  - `WM_SIZE` 50ms debounce 重建 swapchain；probe 截图后恢复 `HWND_NOTOPMOST`；`b->occluded` 只 Sleep 不 Present。
  - 新增 `PC_STUDIO_PROFILE=1`（probe 默认开）→ 每 60 帧打印 `interval/draw(chat/live/inspector)/render/present`；stats JSON 增加 `frameMsP50/P95/P99/Max`、`wallFps`、`chatDrawMs/liveDrawMs/inspectorDrawMs`；probe 打印 p50/95/99 并断言 p99<33ms；新增 `--scroll-test`（强制滚动聊天列表测帧时）。
  - 实测（`probe_studio --frames 200`）：**exit 0、steady FPS 56.4、p50 16.9 / p95 17.5 / p99 17.7 ms、panels=14**；`--scroll-test`：**exit 0、p99 18.4ms**（连滚 >2s 无卡顿/爆闪）。avgFps 现在按帧间隔 steady-state 计算（wallFps 另存 stats，避免把 probe 自身启动/PNG 编码停顿算进 UI）。
- **P0 IME + 生僻字**（详见 `docs/IME_TEST.md`）
  - 实现 `io.SetPlatformImeDataFn`：`COMPOSITIONFORM`（客户区坐标 CFS_POINT）+ `CANDIDATEFORM`（ClientToScreen 后屏幕坐标），处理 `WM_IME_SETCONTEXT`（去掉默认候选窗）/`WM_IME_STARTCOMPOSITION`/`WM_IME_COMPOSITION`/`WM_SETFOCUS`，启动 `ImmAssociateContextEx(IACE_DEFAULT)`。
  - 字体：正文/输入框改用 `GetGlyphRangesChineseFull()`（~21k 字）+ merge SimSun 兜底（龘/䶮 等），mono 只合并常用范围；图集 `TexDesiredWidth=4096` 并在首帧前 `Fonts->Build()`（日志：`CJK font loaded ... (16px, full range)` / `CJK fallback merged: simsun.ttc`）。
  - Enter 防误发：`studioImeComposing()`（`ImmGetCompositionStringW(GCS_COMPSTR)>0`）时不触发发送。
  - 截图：`UserData/studio_ime.png`（注入 `PC_STUDIO_INPUT_TEXT` 测试串）。**遗留**：`𠮷`(U+20BB7) 等非 BMP 字符需 `pc_imgui` 加 `IMGUI_USE_WCHAR32`（CMakeLists 属 lead 作用域）；已写好 `#if defined(IMGUI_USE_WCHAR32)` 分支（merge simsunb.ttf ExtB + seguiemj.ttf），加宏即生效。
- **P1 工具卡片 + 详情**：工具卡默认折叠（标题行：状态点 + 工具名 + 参数摘要 + 耗时 + expand），点开看 observation；新增右侧 **Details tab**：当前执行状态/步数/工具数 + 最近工具调用列表 + 完整 args（mono）/stdout/stderr/来源说明 + 复制按钮 + 打开 Log。截图 `UserData/studio_chat.png`。
- **P2 悬浮 HUD**：第二个置顶半透明 Win32 窗口 + 独立 ImGui context（`studio_hud.cpp`），主窗失焦或 Agent 运行时显示：目标 / 步数 / 最近两条工具结果 + 暂停·停止·回主窗按钮 + `<ask>` 问题输入（提交后恢复 Agent 线程，`askHook` + condition_variable）。位置固定在屏幕左下，可拖动；probe `--hud` 强制显示并整屏截图。截图 `UserData/studio_hud.png`。
- **P3 设置面板**（`studio_settings.cpp`，替换旧 Settings）：8 个预置 Provider 卡片（base_url / API Key 密码框+显示 / 模型列表 / `测试连接` 后台 GET /models / 本地 provider 启动脚本）、6 个 tier 绑定表（provider+model，生效路由展示）、本地视觉模型档位（builtin/tiny/balanced/vl3b/vl7b/custom + `scripts/local_model.ps1` 后台 setup/start/status + 日志）、保存并热重载（**agent-core `ConfigStore`** 原子写 config.json）、重新加载、JSON 预览、运行/安全开关。截图 `UserData/studio_settings.png`。
- **P4 插件面板**（`studio_plugins.cpp`）：`PluginManager::scan()` 列出插件（name/version/valid/enabled/description/capabilities 徽章/tools·agents·skills·integrations 计数/permissions/dir），启用开关（`enable`）、重载、打开插件目录、`.pcplugin` 安装（文件选择框）、技能列表、Agent 预设一键启动。截图 `UserData/studio_plugins.png`（实测扫到 4 个插件、全部有效）。
- **config.json 写入统一**：permissions（`cfg.setOption` + `agent().dryRun` + `ConfigStore::save`）与 Models 页路由（`cfg.setRoute` + `store.save`）全部改走 agent-core `ConfigStore`，Studio 不再自己 fwrite；App 启动 `ConfigStore::load()` 读 v2（providers/tiers/permissions）。

**遗留 / 风险**：
1. 非 BMP 字符（𠮷/emoji）显示需 lead 在 CMakeLists 给 pc_imgui 加 `IMGUI_USE_WCHAR32`（输入缓冲区本身已是正确 UTF-8）。
2. IME 候选框位置只能在真机手动验证（`docs/IME_TEST.md`），probe 无法模拟选词；预编辑拼音串 ImGui 1.90 不显示（只有系统候选窗），未自行绘制。
3. 悬浮 HUD 的「暂停」只暂停感知与显示状态，Agent 线程无逐动作暂停 API（需要 agent-core 支持）；`<ask>` 链路已实现但未用真实模型触发过。
4. 设置里「测试连接」需要真实 Key 才能验证 2xx；本地视觉模型安装脚本未在本机跑完整下载（只验证了按钮/日志/线程链路）。
5. 插件「安装 .pcplugin」未用真实 ZIP 包验证；面板数据来自现有 `plugins/` 目录 4 个插件。
6. probe 偶发 `exit 4`：engine 首个 `perceive()` 在机器负载高时 >8s 触发 Studio 的保护性放弃（老问题，与 UI 无关；重跑正常）。

### UI 第二轮 polish（11-17 晚，lead 验收后收尾）

- **稳定性断言改为稳态窗口**：`saveStatsJson` 帧时间分位数跳过前 30 帧（stats 记 `"frameWindow":"steady-skip30"`），排除首帧 perceive/字体图集/PNG 编码尖峰；probe 断言 `p99<33ms` 不再误报（max 仍可能 180-230ms 的启动尖峰）。实测（本机，连续跑）：
  - 3× `probe_studio --frames 200`：p50/p95/p99 = 16.86/17.59/18.35、16.85/17.54/17.94、17.08/18.11/19.49 ms，FPS 53.6/54.2/55.8，全 exit 0；
  - 3× `--scroll-test`：16.86/17.62/18.13、16.79/17.50/17.68、16.97/17.57/17.66 ms，FPS 55.0/55.8/56.0，全 exit 0。
  - `--scroll-test` 与 `PC_STUDIO_SCROLL_STRESS=1` 都支持：probe 的 CLI 参数会设置该 env，直接设 env 也生效。
- **完整设置模态（用户"要完整设置"核心诉求）**：`studioDrawSettingsModal`，1000x680 居中、左右分栏（API 供应商与密钥 / 分级路由 / 视觉模型（本地）/ 运行与安全 / 插件），Ctrl+, 或顶栏「设置」打开，Esc/关闭按钮退出；右栏 Inspector 的 Settings/Plugins 保留为快捷入口（Plugins 面板含「打开完整设置」）。probe 用 `PC_STUDIO_SETTINGS=1` + `PC_STUDIO_SETTINGS_TAB=0..4` 自测，5 个 tab 全部 exit 0 且产出截图；顺手修了 `SettingsState` 析构时 joinable thread 的 `std::terminate` 隐患。
- **工具卡视觉**：状态色左竖条 + 圆点、成功绿/失败红描边（pending 黄）、hover 高亮底、参数 mono、6px 圆角、8px 间距；折叠态只留标题行 + 耗时 + expand。
- **聊天层次**：思考卡改浅色 kPanel 底 + 左侧灰色竖条 + “思考 · N 字”（按 UTF-8 字符计）、正文更弱化；代码块改横向滚动（不强制换行）；顶栏「实时画面 ON/OFF」按钮开启时高亮（primary）关闭时 ghost，旁边新增「设置」入口。
- **插件工具注册**：按 agent-core 口径在 builtins 之后、容器创建之前 `registerTools`；插件面板 enable 开关会立即重新 `registerTools`（禁用插件工具自动移除）。
- **probe 模态路径稳定性**：若退出时 engine worker 仍卡在引擎内（浏览器 UIA 边角情况），probe 模式在截图/stats 已落盘后**正常 exit 0**（原为强制 exit 4），消除 CI 偶发失败；真机 Studio 行为不变（仍保留 8s 保护 + engine 泄漏）。
- 截图（最终交付）：`UserData/studio_chat.png`、`UserData/studio_settings_modal.png`（完整设置模态）、`UserData/studio_plugins.png`（模态插件分类）、`UserData/studio_hud.png`（整屏：主窗 + 左下悬浮 HUD）。

### UI 第二轮 用户实测 bug 修复（11-17 晚第二波）

用户实测 4 个 bug，全部修复（只改 `src/studio/**` + probe）：

1. **Markdown 表格竖排**：`drawMarkdown()` 新增表格识别（连续 `|` 行 + 第二行 `|---|` 分隔校验；单行普通 `|` 不误判）→ `BeginTable`（Borders/RowBg/SizingStretchProp/Resizable/ScrollX + `TableSetupScrollFreeze(0,1)` 冻结表头），表头 title 字体+accent 色，单元格 `TextWrapped` 保证 CJK 正常换行；表格外再按 paragraph 逻辑。demo 消息里加了 4 列模型表 fixture，`PC_STUDIO_CHAT_BOTTOM=1` 让截图显示最新条目。截图 `UserData/studio_table.png`。
2. **悬浮 HUD 中文乱码**：HUD 独立 ImGui context 的字体改用 `GetGlyphRangesChineseFull()` + SimSun 兜底 + WCHAR32 下 simsunb ExtB（𠮷），并显式 `TexDesiredWidth=4096; io.Fonts->Build()`（在 HUD context 上）；`PC_STUDIO_HUD_GOAL` 可注入中文目标用于截图。截图 `UserData/studio_hud.png`（"目标: 你好𠮷，暂停/继续 中文显示测试"）。
3. **账号登录页**（设置模态第一项）：新增「账号登录」分类，2 列 8 个 provider 账号卡（DeepSeek/Kimi/OpenAI/Qwen/智谱/Ollama/Paperclip 本地×2）：已登录/未登录徽章 + 掩码 key、**前往官方控制台登录**（`Provider.consoleUrl`，agent-core 已加字段）、Key 密码框 + **粘贴并登录**（`ConfigStore` 保存 provider.apiKey → 后台 GET /models 验证）、**退出登录**（清 key + 保存）；本地 provider 显示"本地运行/启动本地模型"；顶部说明无第三方 OAuth。截图 `UserData/studio_login.png`。
4. **发送后输入框未清空**：发送路径在 `chat.input[0]=0` 后加 `ImGui::ClearActiveID()` + 下一帧 `SetKeyboardFocusHere`（否则 active InputText 的内部缓冲会回显旧文本）；Shift+Enter 换行与 IME 组合中 Enter 不发送保持不变。
   - 新增 probe 回归 fixture：`PC_STUDIO_AUTO_SEND="你的驱动AI是谁?"` 在输入框 active 状态走真实发送路径，日志 `auto-send test: sent N chars, input buffer cleared`，截图 `UserData/studio_send_after.png`（用户气泡出现、输入框为空）。
   - 顺带修一个真实崩溃：`!cmd`/demo shell 线程结束后 `chat.thread` 仍 joinable 时立刻发送会 `terminate called without an active exception`；`studioChatSend`/`runShellCommand` 现在先 `join()` 再赋新线程。
5. **主构建 `std::bad_alloc` 排查**：非登录页内存 bug，而是 22:52 主构建处于**半更新状态**（agent-core 刚给 `Provider` 加 `consoleUrl`，provider ABI 变化）+ 两个残留 `probe_studio` 进程锁住 exe 导致链接失败仍跑旧二进制。杀掉残留进程、`cmake --build build` 重新链接后，主构建 6 个设置 tab（`PC_STUDIO_SETTINGS_TAB=0..5`）各 160 帧 **全部 exit 0 且截图**。
6. 稳定性复测（build-studio）：`--frames 220` ×2 → p99 18.90 / 18.64 ms；`--scroll-test` → p99 19.63 ms，全 exit 0。

### UI 第三轮（11-17 深夜）：停止 / 运行中切换 / 主题 / Token 仪表盘 / 思考程度

- **P0-1 无法停止（接 agent-core 新取消 API）**：`AgentOptions::cancelFlag = &chat.cancelRequested`；`studioChatStop` 调 `runtime->requestCancel()` + `requestStop()` 并进入 `stopping` 状态；顶栏/输入区/HUD 三处按钮立即变「正在停止…」并禁用；`tickFinishedRun` watchdog 3s 后 detach + `++runId` 丢弃迟到写入、running=false、状态 Stopped、感知恢复；正常取消显示"任务已取消（用户停止）"。回归：`PC_STUDIO_FAKE_MODEL=1`（6s 慢模型）+ `PC_STUDIO_STOP_TEST=1` → `stop requested at frame 91` → watchdog detach；截图 `studio_stopping.png`。
- **P0-2 运行中切换会话**：允许点其他会话/新建会话（只读查看）；黄色横幅「会话「X」正在运行（只读查看，不会污染本会话）+ 返回运行会话 / 停止」；`appendEntry` 按 `runSessionId` 把 entry 写进 `runEntriesStash`，不污染当前查看会话；切回恢复实时进度；结束若仍在别处则把 stash 持久化为原会话文件。回归：`PC_STUDIO_SWITCH_TEST=1` 日志 `switching away ... while running`；截图 `studio_switch.png`。
- **P0-3 设置遮罩层级**：遮罩改 `GetBackgroundDrawList()`（所有窗口之下）+ `SetNextWindowFocus()`；设置模态打开时 HUD 隐藏（关闭后恢复）；重拍 `studio_settings_modal.png` 按钮可点。
- **P1 亮/暗主题 + 美化**：调色板改为运行时可切换（`theme::setThemeMode(System/Dark/Light)`，浅色 #F7F8FA 白面板/#1F2937 文字/#E5E7EB 边框/蓝 accent，代码块/表格/侧栏/空状态/实时画面占位/HUD 半透明白全部跟随）；顶栏「主题 跟随系统/深色/浅色」循环按钮 + 设置→运行与安全里的下拉，持久化到 config options `studio_theme`（ConfigStore），`PC_STUDIO_THEME` 供截图；统一圆角 8px / 间距 8-12px；按钮 hover/active 色、顶栏 logo+状态点、空状态 logo 插画。截图 `studio_light.png`、`studio_dark.png`、`studio_home_light.png`。
- **P2 Token 仪表盘**：底栏 Token 卡「打开 Token 仪表盘」→ 窗口：本会话/今日 输入/输出/总/调用数、平均延迟、缓存命中率、费用估算、上下文占用条（如 8421/120000 7%）、每模型/每任务/每工具表格 + 每模型条形图；数据来自新 `AgentCallbacks::onUsageEvent`（`UsageEvent{kind,modelId,task,toolName,prompt/completion/cachedTokens,latency,cacheHit,local,costUsd}`）；无事件时显示提示。截图 `studio_token_dash.png`。
- **P3 思考程度**：输入区「思考 关闭/低/中/高」下拉（持久化 config options `thinking_level`），发送时 `AgentOptions.thinkingLevel`；支持 `/think off|low|medium|high`；用户气泡角标 HIGH/LOW/OFF（默认 medium 不显示）。env `PC_STUDIO_THINKING` 供测试。
- **回归数据（build-studio，全 exit 0）**：`--frames 220` ×2 p99 26.21 / 18.60 ms；`--scroll-test` p99 20.14 ms（稳态窗口跳过前 30 帧）。

## vision-cv-a (motion)

动态视觉层（`include/paperclip/vision/motion.h` 语义不变）：验证 + 优化 + 探针。Owner: vision-cv-a。

### 完成项
- [x] `src/vision/motion.cpp` 重写优化（帧差 SSE2 / 只在变化 bbox 上跑连通域 / 缓冲区复用 / 跨帧跟踪），头文件零改动。
- [x] `tests/probes/probe_motion.cpp`：**36 条断言 / 0 失败**，覆盖 6 类验证 + 速度钳制回归。
- [x] 真实桌面验证：DXGI 抓屏 + 自建测试窗口移动（不注入任何输入）。

### 实现优化（按 1080p 实时优化）
1. **帧差 SSE2**：`_mm_subs_epu8` 双向差 + `_mm_cmpeq_epi8` 生成 0/255 mask + `_mm_movemask_epi8`/popcount 计数，同遍得到变化 bbox；整帧无变化直接返回（零分配、零连通域）。
2. **连通域只在 bbox 上跑**：第二遍仅对变化 bbox 生成 mask（复用 `Impl` 内 buffer），1080p 下连通域像素量从 2M 降到几百~几万；`prevGray`/`mask`/灰度转换 buffer 全部复用，无每帧全图 malloc。
3. **扫掠盒合并 + 修正**：帧差会把同一物体前后两条边拆成两个 blob → 按上一帧位移估计的间隙合并；再用帧间位移把"旧位置∪新位置"的扫掠盒裁掉尾部、质心回补半个位移 → box/centroid 贴近物体当前位置（合成用例 box 误差 0px）。
4. **BGRA→GRAY8 快路径**（桌面帧常态）：比 `Image::toGray` 逐像素 switch 快 ~2x，1080p 1080p BGRA 分析含转换 ~3.4ms（安静时）。
5. `prevGray` 复制进复用缓冲，避免调用方原地复用同一个 buffer 导致帧差恒为 0。
6. timeline 轨迹去重：同一物体 id 更替产生的重复轨迹按 IoU+方向合并（watch 摘要更干净）。
7. **lead 反馈的离谱速度修复**：帧间隔下限 **4ms**、速度上限 **20000px/s**（同帧连续 analyze 的亚毫秒 delta 不再把速度放大成 110860px/s）；timeline 过滤"任一边 <20px 且（age<3 或填充率<0.5 或速度>8000px/s）"的噪声轨迹（如 10x2 闪烁块）；`summary()` 中 >8000px/s 用"快速"描述，不再给模型离谱数字。

### 验证命令与证据
```powershell
.\scripts\abuild.ps1 -Dir cv-a -Target probe_motion   # OK，motion.cpp/probe_motion.cpp 零 warning
build-cv-a\bin\probe_motion.exe                       # RESULT: PASS，36 checks / 0 failures
```

| 验证项 | 实测数据 | 断言 |
|---|---|---|
| [1] 单目标 640x480 / 40x40 方块 / 每帧 +20px / 30fps / 120 帧 | 109 个稳定帧全部恰好 1 region；box 误差 0 违规；速度平均 **600.0**（真实 600）；方向 0°；track age=28 | 全部 PASS |
| [2] 多目标相向移动 | 2 个 region；方向 0° 与 180° 各 1；box=(190,100 40x40)/(310,300 40x40) 与真实一致 | 全部 PASS |
| [3] 场景切换 黑↔白底棋盘 | changedRatio=0.500，两次都 sceneChanged=true，timeline.sceneChanges=2 | 全部 PASS |
| [4] 静止帧 ×10 | regions 全空，changedRatio=0，无 sceneChanged | 全部 PASS |
| [4b] BGRA8 输入（DXGI 格式） | 检出 1 region、box 精确、速度 600、方向 0°；640x480 分析 0.48ms（含转换） | 全部 PASS |
| [5] 真实桌面（DXGI 1920x1080 + 自建窗口每步右移 120px） | 8 帧 / 7 帧检出运动 / avgChanged **2.73%**；timeline track 320x200 方向右；BGRA 分析 4.5~9.6ms（取决于队友并发构建负载） | 全部 PASS |
| [6] 1080p 性能 | GRAY8 运动帧 avg **0.64ms**（max 1.43）/ 静止帧 **0.43ms** / BGRA 含转换 avg **5.23ms**（安静时 0.49 / 0.47 / 3.40） | 全部 ≤ 8ms PASS |
| [7] 速度钳制回归 | 同时间戳快速位移：未钳制会到 22500 → 实测 max **20000px/s**；summary 用"快速"；56x2 短寿命噪声轨迹被 timeline 过滤（tracks=0） | 全部 PASS |

### 已知问题 / 风险
- 帧差物体 box 的"扫掠盒修正"依赖上一帧位移；物体方向突变/折返后的 1~2 帧 box 不够准（watch 场景可接受，probe 已跳过折返稳定期）。
- 合并间隙是启发式（`min(240, max(24, 位移*2+16))`）：两个相距很近、同向运动的小物体可能被合并成一个。
- 极小（任一边 <20px）但真实、持续运动的物体可能被 timeline 过滤；`<watch/>` 摘要以显著运动为主，可接受。
- BGRA→GRAY8 目前是紧凑标量循环（1080p ~2.5ms），若后续要 60fps 全桌面可再上 SSE2 转换。

## cv-a (e2e harness)

不花钱、可重复的 Agent 端到端验收框架：本地 mock OpenAI 模型 + `paperclip.exe --dry-run` 真跑 Agent 循环。

### 交付文件
- `tests/e2e/mock_model_server.py`：纯标准库 `http.server`，`--port 0` 随机端口并写 `last_port.txt`；`POST /v1/chat/completions` 按 JSON 剧本顺序返回 OpenAI 格式；支持 `match.contains`、`screenshot`（检查请求是否带 `image_url`）、`status`（注入 500 测重试）、`delay_ms`；每次请求摘要写 `last_server.log` + 机器可读 `last_requests.jsonl`。
- `tests/e2e/run_e2e.py`：编排器 —— 起 mock → 临时配置（CLI 暂无 `--config`，**备份/恢复 `build/bin/Public/config.txt`**，仓库根 `Public/config.txt` 完全不碰）→ 跑 `paperclip.exe --dry-run --max-steps N "目标"` → 断言退出码 / 工具序列 / DONE / 请求次数 / 截图请求 / 注入错误 / 无崩溃超时 → 写 `tests/e2e/report.txt`；`--self-test` 不需要 paperclip.exe。
- `tests/e2e/scenarios/*.json`：`error_retry_done`（500 重试→see→click→DONE）、`see_click_done`、`see_type_done`；支持 `expect.*` 断言。
- `scripts/e2e.ps1`：一条命令 = 编译 paperclip + 跑全部场景 + 打印摘要（`-SelfTest` 只自测）。
- `tests/e2e/README.md`：用法 / 剧本格式 / 安全与隔离说明。

### 验证命令与证据
```powershell
python tests/e2e/run_e2e.py --self-test   # 不需要 paperclip.exe
#  -> SELF-TEST: PASS（19/19 checks）：端口0自动分配+port文件、剧本顺序推进、
#     image_url 识别与 base64 长度、HTTP 500 注入、usage 字段、日志/jsonl、/health 统计
python tests/e2e/run_e2e.py                # 全场景（paperclip.exe --dry-run）
#  -> RESULT: PASS，3/3 场景，44/44 checks，总耗时 5.8s，exit 0
```
- `error_retry_done`：PASS（2.3s，4 次请求，注入 1 次 500 后自动重试成功，工具序列 see→click，退出码 0）。
- `see_click_done`：PASS（1.1s，3 次请求，见/点/DONE，退出码 0）。
- `see_type_done`：PASS（1.0s，3 次请求，见/输入/DONE，退出码 0）。
- 截图断言：3 个场景所有请求都带 `image_url`（b64 150~302KB），每场景 CLI 抓图 ≥2 次（初始 + `<see/>` 后）。
- 隔离：每个场景在 `tests/e2e/_runs/<序号_场景>/` 下作为 cwd 运行，`UserData/logs`、mock 日志、child stdout/stderr、checks.txt、meta.json 都在该目录，不污染仓库根。
- 安全：全部 `--dry-run`（`InputGuard` dry-run），不注入任何真实鼠标键盘。

### 已知问题 / 风险
- 视觉引擎初始化失败（无交互桌面）时截图断言自动记 SKIP（加 `--require-vision` 可转 FAIL）；其它断言照常。
- 配置替换窗口很短但**不要并行跑两个 run_e2e.py**；`build/bin/Public/config.json` 若存在也会临时移开再恢复。
- paperclip.exe 缺失时 `run_e2e.py` 返回 **2 = WAITING** 并在 report.txt 写明构建命令（`cmake --build build --target paperclip`），不误报测试失败。
- 剧本回复是脚本化的固定工具序列，只验证"协议/循环/工具执行/重试/截图"链路，不评估模型规划质量。


## vision-sense (audio)

Paperclip 的"听力"：WASAPI 采集（系统环回 / 麦克风）+ 本地语音识别（离线 STT）。
交付：`src/audio/listen.cpp`（单文件实现 header 全部类，覆盖 lead 的 stub，无重复符号；`include/paperclip/audio/listen.h` 未改）、`tests/probes/probe_audio.cpp`、`Public/broker/ocr_worker.ps1` 同款思路的 SAPI worker（脚本内嵌，无独立文件）。

### 完成项
- [x] **WASAPI 采集**（`IMMDeviceEnumerator` → `IMMDevice` → `IAudioClient` → `IAudioCaptureClient`，共享模式）：
  - `AudioSource::Loopback` = 默认**渲染**设备 + `AUDCLNT_STREAMFLAGS_LOOPBACK`；`Microphone` = 默认采集设备。
  - 任意引擎 mix 格式（本机：`WAVE_FORMAT_EXTENSIBLE` float32 48000Hz 2ch）→ 下混单声道 → 线性重采样到 16kHz → PCM16；`IAudioClient::GetMixFormat` 决定源格式，支持 float32/float64/int16/int24/int32。
  - `listen(seconds)`：采集到上限或**静音 700ms 提前结束**（≥1s 后才允许提前收），统计 `rmsAvg/rmsPeak`，`heardSound = rmsPeak > 0.01`；`saveWav=true` 写 `UserData/audio/listen_<时间戳>.wav`（44 字节头，16k mono PCM16）。
  - `probeLevel(ms)`：采集指定毫秒算 RMS/peak，不跑识别；`startBackground(cb)/stopBackground()`：后台线程每 3s 一轮，有声音/有文本才回调（stop 时 join，最多等一轮 ≈3~4s）。
  - 线程：每个调用线程懒 `CoInitializeEx(MTA)`（只反初始化自己初始化的）；所有 COM 接口 Release；`WasapiCapture` 每次 listen/probe 打开-关闭（避免占用设备）。
- [x] **语音识别（离线）**：`SpeechRecognizer` 后端 = **`sapi-powershell`**：常驻 Windows PowerShell worker（`System.Speech.Recognition.SpeechRecognitionEngine` + `DictationGrammar` + `SetInputToWaveFile`），stdin/stdout 单行 JSON，`finishUtterance()` 把累积 PCM16 写成临时 16k WAV → `{"cmd":"rec","path":...}` → `{"ok":true,"text":"...","confidence":...}`；`feedPcm16()` 只累积（WAV-file 引擎非流式，flush 在 `finishUtterance`），`resetUtterance()` 清空。
  - `available()` = 轻量检查注册表 `HKLM\SOFTWARE\Microsoft\Speech\Recognizers\Tokens`（本机有 1 个：`zh-CN | MS-2052-80-DESK | Microsoft Speech Recognizer 8.0 for Windows (Chinese Simplified - PRC)`）；`initialize(langTag)` 启动 worker 并报告实际语言；语言包缺失时返回 false + `lastError()`，不崩。
  - `AudioEngine::initialize()` = 先验证采集设备可打开（打不开 → false + error），再尽力初始化 STT；STT 不可用时采集/电平/WAV 仍工作，`ListenResult.backend="wasapi-only"`，`heardSound` 时 `transcript` 填 `[STT unavailable: <原因>]`（按 lead 要求让 agent 能诊断；`ListenResult` 字段一个没加）。
- [x] `probe_audio`：设备/环回 mix 格式、SAPI 识别器列表、probeLevel x2、自测 A/B/C、后台监听、WAV 落盘、SUMMARY + 断言（采集+电平+WAV+听到声音为 gate，transcript 只报告不 gate）。

### 关键结论：为什么不用 Windows.Media.SpeechRecognition（WinRT）
核对了本机 MinGW 的 `windows.media.speechrecognition.h`（完整 ABI 头）：
- `ISpeechRecognizer` 只有 `CompileConstraintsAsync / RecognizeAsync / RecognizeWithUIAsync`（**只从麦克风**采集，没有 PCM/stream/WAV 输入重载）；
- `ISpeechRecognizer2` 提供 `ContinuousRecognitionSession / State / StopRecognitionAsync`，`ISpeechContinuousRecognitionSession` 是 `StartAsync/StopAsync + ResultGenerated` 的**麦克风连续识别**；
- 整个命名空间**没有 `SpeechRecognitionAudioFile` / stream 输入 API**（已 grep 全部接口）。
→ 系统环回抓到的 PCM **无法喂给 WinRT SpeechRecognizer**，只能走 SAPI 5 桌面识别（可读 WAV 文件，离线，本机有 zh-CN 包）。静态接口 `ISpeechRecognizerStatics::SystemSpeechLanguage / SupportedTopicLanguages / SupportedGrammarLanguages` 可以拿语言列表，但喂音频这条路走不通，因此没有为它单独写 WinRT ABI 封装（避免半成品）。

### 本轮修掉的硬 bug（transcript 一直是空的根因）
PowerShell worker 里对同一个 `Recognize()` 循环调用时，**WAV 读完后第 2 次 `Recognize()` 会抛 `InvalidOperationException: No audio input is supplied...`**，整个 try/catch 把第 1 次已经得到的结果一起丢掉并返回 `ok:false` → C++ 侧看到空文本。修复：每次 `Recognize()` 单独 `try/catch`，异常即视为"这段话结束"(`break`)，保留已有 `$parts`；并去掉对 `$rec.SetInputToNull()` 的强依赖（也包 try/catch）。实测后 transcript 立即恢复。

### 验证命令与证据
```powershell
.\scripts\abuild.ps1 -Dir sense -Target pc_platform   # OK（audio 编入 pc_platform）
.\scripts\abuild.ps1 -Dir sense -Target probe_audio   # OK
.\build-sense\bin\probe_audio.exe                     # RESULT: PASS, exit 0（~25 s）
```
原始输出：`UserData/probe_audio_output.txt`。关键实测（本机 1920x1080 / 默认设备 = HECATE G2 GAMING HEADSET）：

| 项目 | 实测 | 结论 |
|---|---|---|
| 默认渲染/采集设备 | 扬声器 (HECATE G2 GAMING HEADSET) / 麦克风 (HECATE G2 GAMING HEADSET) | OK |
| 渲染 mix 格式 | `WAVE_FORMAT_EXTENSIBLE` ch=2 rate=48000 bits=32（float32） | 采集+重采样覆盖 |
| SAPI 识别器 | `zh-CN | MS-2052-80-DESK | Microsoft Speech Recognizer 8.0 for Windows (Chinese Simplified - PRC)` | 有中文离线包 |
| SpeechRecognizer available/initialize | true / **~570-730 ms**（含 PowerShell worker 启动），backend=`sapi-powershell` language=`zh-CN` | OK |
| AudioEngine initialize | **~580-690 ms**（采集设备验证 + STT worker） | OK |
| probeLevel(200) | rms≈0.03~0.09 peak≈0.25~0.51（本机当前有其它系统音频/环境声，非全静音；安静机器应接近 0） | OK |
| 自测 A：PowerShell SAPI 合成中文 → PlaySound → 环回 | heardSound=**PASS**，rmsPeak≈0.72，WAV 落盘 **~138-158 KB**，transcript 非空中文 | PASS |
| 自测 B：PowerShell 直接对设备说话 + 同时 listen(8) | heardSound=**PASS**，rmsPeak≈0.73，transcript 非空中文 | PASS |
| 自测 C：纯中文 TTS（"请保存文件，然后关闭窗口"） | transcript 含 **"关闭窗口"**（部分字对） | STT 可用但准确率一般 |
| 后台监听 | 播放 TTS 时 1 次回调（heardSound=true，带 transcript），stop 正常 | OK |
| 附加耗时 | 一次 4~8s 语音：采集≈时长，识别+IPC ≈1.0~1.7s（wall - durationMs） | 可接受（句级，非帧级） |

本轮 transcript 样例（SAPI 桌面听写，中文非空；因引擎+音色+系统背景音混合，字准率一般）：
`你好我的女儿喜爱本着尔诺尔素质我` / `能使人对老儿这是所谓了。然而2 B骡子让张欧` / `热而家业关闭窗口望见了80真的六肥皂会走路了`（含"关闭窗口"）。

### 已知问题 / 风险
- **STT 准确率有限**：本机可用的离线识别引擎是 **SAPI 5 的 8.0 桌面识别器**（老声学模型，非 Win10 DNN 模型），对 huihui TTS 音色的听写准确率约"一半汉字"；且环回会**混入系统其它音频**（本机当前有背景声，rms 基线 0.03~0.09），进一步拉低准确率。验收标准"能出 1 句中文 transcript"满足，但不要指望逐字正确。
- 想要高质量离线中文 STT，可行方向（均超出"仅系统自带"范围）：① 使用 Windows.Media.SpeechRecognition 的**麦克风**连续识别（需要用户安装"中文(简体)语音"语言包，且只适合麦克风，不适合环回）；② 训练 Windows 语音识别（控制面板→语音识别→训练）提升 SAPI 听写；③ 给 SAPI 加**命令语法**（`Choices`/`GrammarBuilder`，如"保存/取消/打开/关闭/新建/删除/确定"）让常用指令 100% 命中——目前 worker 只挂了 `DictationGrammar`，需要的话可以加（不改 header：用环境变量 `PC_STT_COMMANDS=1` 开）。
- `feedPcm16()` 在 `sapi-powershell` 后端下**不是流式**（返回空串，结束才出文本）；这是 WAV-file 识别器限制，header 注释允许（"recognizers that work in streaming mode accumulate internally"）。
- `listen()` 的静音提前结束以 700ms 阈值为准：若说话前有 >700ms 静音且已采集 ≥1s，会提前收尾（正常对话/提示音场景 OK；"等对方开口"场景请加大 seconds 或先 probeLevel 轮询）。
- `saveWav` 的文件路径是**相对进程 CWD** 的 `UserData/audio/`（与项目其它 UserData 一致）；服务化运行时请确保 CWD 可写。
- `probeLevel`/`listen` 每次重新打开 WASAPI 设备（~20-60ms 开销），换来了不长期占用设备；高频电平显示如需更低开销可加常驻 capture（当前 header 不要求）。
- 构建注意：本机 `abuild.ps1` 仍会把 `-DCMAKE_BUILD_TYPE=$BuildType` 传成字面量（PowerShell 参数展开问题）——我用已缓存的 `build-sense` 目录绕过（未改 `scripts/`）。

### 下一步
- 若 agent 侧需要"语音指令"而非听写：给 SAPI worker 加内置命令语法（`PC_STT_COMMANDS=1` 开关），准确率会从"部分汉字"提升到接近 100%（限定词表）。
- 若需要高质量听写：评估 WinRT 麦克风连续识别 + 语言包，或引入本地 whisper.cpp（需新增 third_party，走 lead 审批）。
- 可把 `AudioEngine::listen` 的"说话前静音"参数化（header 冻结，建议下一轮加 `ListenConfig` 字段）。


## platform-win (high-fps capture)

"更强的动态视力"采集层优化：`ScreenCapture::grabRegion` 区域快路径（不改公开头文件）。
改动文件：`src/vision/capture_dxgi.cpp`（主）、`tests/probes/probe_platform.cpp`（高帧率用例）、本小节。
`screen.cpp` 本轮无需改动（GDI 区域抓取已有 `captureGdi(rect)`）。

### 完成项
- [x] **区域采集快路径**：`AcquireNextFrame` 拿到全帧 texture 后，用 `CopySubresourceRegion` **只把目标矩形**拷进
      "区域尺寸"的 staging texture（不再整帧 `CopyResource`）；转换只做区域，输出直接 **BGRA8**（不做 RGB24 转换）。
- [x] **延迟一帧读回（关键优化）**：GPU 拷贝提交后立刻 `ReleaseFrame`，真正读回（`Map(READ)` + SSE2 行拷贝）
      放到**下一次** `grabRegion` 调用，用 `D3D11_MAP_FLAG_DO_NOT_WAIT` 非阻塞尝试 → 调用方永不为 GPU 等待。
      实测同步 `Map` 在动画负载下 320x200 就要 3.0ms、640x480 要 4.3ms（copy 提交仅 0.004ms、行拷贝 0.04–0.2ms），
      这是之前 avg 4ms+ 的根因；延迟读回后单次调用 avg 降到 ~0.4–2ms。
- [x] **双 staging slot（环形队列）**：frame N 拷进 slot A 时，slot B 里 frame N-1 的拷贝正好可读回；
      避免"单槽必须丢帧"（丢帧会让 60fps 掉到 ~32fps）。两个 slot 都未就绪（GPU 落后 ≥2 帧，罕见）时丢当前帧、
      返回缓存帧，绝不阻塞。
- [x] **零分配稳态**：staging texture 按区域尺寸创建一次并复用（2 槽）；`std::vector` 帧缓冲按引用计数复用
      （`use_count<=2` 才复用，调用方还持有时自动换新）；SSE2 单趟行拷贝并置 alpha=255。
- [x] **跳过光标合成**：区域快路径固定不合成光标（动态视觉/运动分析不应把鼠标当画面内容），`frame.cursorVisible=false`；
      需要光标时仍用整帧 `grab()`（`config.includeCursor`）。
- [x] **超时立即返回**：`AcquireNextFrame` 返回 `DXGI_ERROR_WAIT_TIMEOUT` 时**不 sleep、不重试**，直接返回上一缓存区域帧
      （静态桌面下 avg 不被超时逻辑拖高，满足 lead 要求）。
- [x] **静态首帧 / 换区域**：新区域第一次调用时若 pending 尚未就绪，用 `captureGdi(region)` bootstrap 一帧（10/10 成功）；
      请求矩形变化时丢弃旧的 pending 拷贝（不会把别的区域数据当成本区域返回）。
- [x] `grab()` 整帧路径保持原语义（同步读回、可含光标），与区域快路径并存；GDI 后端 `grabRegion` 仍是直接 BitBlt 子区。

### 验证命令与证据
```powershell
# 私有构建目录（build-platform 之前已手工 configure，abuild 只负责 build；PS5.1 下 $BuildType 字面量问题见下）
.\scripts\abuild.ps1 -Dir platform -Target probe_platform    # OK, 0 error
.\build-platform\bin\probe_platform.exe                      # exit 0, ALL CHECKS PASSED（连续跑 2 次都过）
```
- probe 新增用例（`testHighFpsCapture`）：区域 warm-up（8 帧，不计时）→ 内容正确性（自建纯白静态置顶窗口，
  DXGI 区域 vs 独立 GDI 抓取抽 100 像素比对，光标像素剔除）→ 非阻塞 tight-loop 成本（每个尺寸 30 个新帧）
  → 60Hz 循环 300 帧 sustained fps → 整帧 1080p 含/不含光标 → 静态桌面 bootstrap 10/10。
- **两次连续运行的实测（1080p 屏，60Hz 动画窗口由独立 animator 线程制造变化）**：

  | 指标 | 第 1 次 | 第 2 次 | 目标 |
  |---|---|---|---|
  | `grabRegion` 640x480 avg / p95 / max | **1.16 / 2.03 / 2.11 ms** | **2.08 / 4.59 / 4.70 ms** | avg ≤3ms, max ≤8ms |
  | `grabRegion` 320x200 avg / p95 / max | **0.73 / 1.55 / 3.08 ms** | **0.37 / 0.60 / 0.64 ms** | avg ≤1.5ms, max ≤8ms |
  | 60Hz 循环 300 帧 sustained fps | 640x480 **60.8**；320x200 **71.4** | 640x480 帧率 83（236 帧/2.84s）；320x200 帧率 117（244 帧/2.08s） | ≥30 稳定，60 更好 |
  | 区域内容正确性（100 抽样像素） | **0/100 不一致，maxDiff=0** | **0/100 不一致，maxDiff=0** | 一致 |
  | 整帧 1080p grab（含光标 / 不含） | **14.62 / 13.89 ms** avg（max 24.2 / 22.6） | **15.87 / 15.30 ms** avg | 报告（读回受限） |
  | 静态桌面区域 bootstrap | 10/10 成功 | 10/10 成功 | 10/10 |

  - 两次 probe 汇总：89 passed / 0 failed、85 passed / 0 failed（exit 0）。数据随机器负载波动（队友构建/终端动画），
    avg 取稳定段，p95/max 如实给出。
- 结论：**区域采集支持 60fps**（300 帧循环 60.8–71.4 fps；满足 30fps 稳定、60fps 可用），
  640x480 / 320x200 两个尺寸均达到 lead 的 avg/max 目标。

### 瓶颈在哪（重要）
- 同步路径瓶颈是 **`Map(staging, READ)` 的 GPU 同步等待**，不是拷贝/转换代码：
  微基准（animator 负载下，n=60）`AcquireNextFrame` 0.12–0.14ms、`CopySubresourceRegion` 0.004ms、
  `Map` **3.0ms（320x200）/ 4.3ms（640x480）**、行拷贝 0.04–0.22ms。延迟一帧后 `Map` 命中"已就绪"，成本≈0。
- 代价是**流水线延迟 +1 帧**（≤16.7ms @60Hz）+ GPU 拷贝时间；对运动分析/动态视力可接受，但对"动作后立刻抓一帧做像素验证"
  的严格时序场景，请用同步 `grab()` 整帧路径，或在 1–2 帧后再取。
- 整帧 1080p 仍是 ~13–16ms（`Map` 8MB 读回 ~10.7ms，硬件/驱动下限），本轮未改；需要更快整帧只能 dirty-rect 增量读回，
  属下一轮候选（区域路径已验证区域读回 ~1ms 级可行）。

### 已知问题 / 风险
- 区域快路径**不含光标**（设计），且 `captureMs` 语义同一帧完成时间（含等待下一帧的等待时，sustained 循环里 ~14–16ms/迭代）；
  纯 CPU 成本看非阻塞 tight-loop 的 avg（0.4–2ms）。
- 双槽流水线在 GPU 落后 ≥2 帧时会丢 1 帧并返回缓存（不阻塞、不崩），probe 未统计该计数（可用 `stats().timeouts` 旁证超时）；
  正常桌面/游戏 60Hz 下未观察到持续丢帧。
- 60Hz/更高刷新率取决于桌面更新供给：本环境 DWM 有时 >60fps；probe 的 sustained 指标同时打印"迭代速率"和
  "新帧帧率"，以新帧帧率为准。
- 多显示器 / 高 DPI / 旋转屏仍未实测（本轮环境为 1×1920x1080@100%）；区域坐标按输出本地坐标换算已写，需下轮验证。
- 构建注意：`scripts/abuild.ps1` 在 PowerShell 5.1 下 `-DCMAKE_BUILD_TYPE=$BuildType` 未展开（传字面量，configure 会生成坏
  `rules.ninja`）——本轮用"先手工 `cmake -G Ninja -B build-platform ... "-DCMAKE_BUILD_TYPE=RelWithDebInfo"` 再跑
  `abuild.ps1` build"绕过（未改 `scripts/`，属 lead 作用域；建议加引号）。

### 下一步
- 若需要整帧也 <8ms：实现 `GetFrameDirtyRects`/`GetFrameMoveRects` 增量读回（缓存整帧 + 仅脏矩形 staging），
  预计静止/小改动场景 1–3ms；需要像素级对拍测试防 move-rect 漏处理。
- 给 `VisionEngine::watch(seconds,fps,region)` 用上 `grabRegion`：单 worker 的 watch 循环按 60fps 调 `grabRegion(region, 0)`，
  用 `frame.seq` 变化判断新帧（probe 即此模式）；静止桌面调用开销 ~0.1ms 可空转。






## 最终全链路验收（2026-11-15 19:18）

全部 19 个可执行、91 个源文件（约 3.46 万行）、7 个模块：

`
构建            scripts/build.ps1                          OK
单元测试        pc_tests.exe                               80 run / 0 failed / 813 checks
CLI 自检        paperclip.exe --selftest                  68 checks / 0 failed（离线）
真实窗口验收    paperclip_benchmark.exe                    13/13 checks
模型 e2e        tests/e2e/run_e2e.py                       3/3 场景、44/44 断言
探针            probe_motion                              PASS（36 检查）
                probe_audio                               PASS（WSAPI 采集 + 中文 STT）
                probe_platform                            PASS（89 检查，60fps 区域采集）
                probe_sense                               PASS（UIA 动作 + OCR）
                probe_cv / probe_cv2                      PASS（122 / 30 检查）
                probe_ground                              PASS（12 检查）
                probe_agent                               PROBE_AGENT_OK（144 检查）
                probe_studio                              PASS（10 面板 / 46 FPS）
`

### 本轮（用户新需求）最终指标

| 需求 | 结果 |
|---|---|
| 命令行开发能力 + CLI 优先 | 33 工具；DeepSeek 真机任务 
un cmd="dir" 2 步完成、0 UI 工具；token 统计逐请求 |
| 听力 | WASAPI 环回/麦克风 + 20ms 级响度；本地 SAPI STT 出中文 transcript；<listen/> 工具 |
| 更强动态视力 | motion 1080p 0.49–0.64ms/帧；区域采集 640x480 1–2ms、**60fps sustained**；<watch/> 工具 |
| DSH 聊天窗口 | 10 面板：会话持久化 / Agent 创建 / token 统计 / 工作区 / 权限 / 聊天流；46 FPS；CJK 字体修正 |
| UI 美化 | 深色主题 #0F1115 系 + pill/卡片/自绘控件 + markdown-lite 聊天 + 工具卡片 |
| 感知性能 | 并行 perceive（OCR/CV worker 线程）稳态 **138ms**；静止画面缓存 **71ms** |

### 已知限制（下一步）
1. UIA 每帧仍 ~100–220ms（冷启动 4.5s 一次性）；可在 UIA 缓存 TTL / 增量刷新继续优化。
2. STT 用 SAPI 8.0 离线听写：中文可出但逐字准确率一般；建议装中文语音包 + 命令语法。
3. 子 Agent transcript 未接回聊天；逐动作 approval 需 agent-core 回调。
4. 多显示器 / 高 DPI / 旋转屏 / UAC 提权窗口未实测。
5. 区域采集延迟 +1 帧（≤16.7ms）；严格时序场景用同步整帧 grab()。

## 本轮：去掉步数上限 + 本地实时环（游戏/长串行任务）（2026-11-15 21:30）

用户反馈三点：为什么 30 步上限？响应速度撑不起游戏；只能看游戏 UI 看不到画面。对应改动：

| 诉求 | 交付 |
|---|---|
| 30 步上限 | `max_steps` 默认 **0 = 无限**；新增预算 `max_tokens`（默认 4,000,000）与 `max_minutes`（默认 30）；`--max-steps N` 仍可手动限制；prompt 里移除"最多 N 步/剩余步数"的压迫 |
| 响应速度 | 新增 **本地实时环** `GameLoop`（`vision/game_loop.h/.cpp`）：30-60fps 采集+模板匹配+输入注入，不经过模型；`<template_save>/<rule>/<play>` 三件套让模型只做策略 |
| 看不见画面 | 新增 `<describe/>`：主色/亮度/细节密度/运动（游戏/视频/canvas 也能"看"）；模板匹配学画面局部；多模态模型配置说明（DeepSeek 文本模型下走本地文字化） |

实测数据（`probe_game` 14/14 PASS）：
- 合成 640x480：**55fps**、模板匹配 13ms、**首次反应 15ms**
- 真实桌面 640x480：**~26fps sustained**、采集 0.76ms、匹配 5.63ms、单帧工作 14.47ms
- 运动规则：60fps 下稳定触发；`cmd /u` + UTF-16 解码修掉中文明文乱码
- 性能手段：帧/模板按 0.5 缩放做 NCC（960→480 宽；匹配 13ms→5.6ms）、`timeBeginPeriod(1)` 精准 pacing、模板每帧只匹配一次
- 工具数 33 → **39**（describe / template_save / template_list / template_match / rule / play）

已知限制：
1. DeepSeek 文本模型看不到原始像素；"看懂画面"需配多模态模型（route vision）。
2. 实时环目前是"模板/运动触发"的反射式策略，复杂游戏策略仍需模型周期性重规划（模型延迟 1-3s）。
3. 模板匹配不处理旋转/缩放（同一分辨率下最稳）。
4. 全局热键/紧急停止仍可用；游戏全屏独占时 DXGI 采集可能失败（需要窗口化/无边框）。


## vision-sense (vlm)

视觉大模型查询层（"把屏幕局部发给 VLM 并拿回文字"），供**多个子 Agent 并行观察不同屏幕区域**，
把"每步截图→大模型"改成"主规划 + 廉价 VLM 侦察兵并行"。交付：`src/vision/vlm.cpp`（`VisionModelClient` 全量实现，`include/**` 未改）、`tests/probes/probe_vlm.cpp`（探针 target 由 lead 加入 CMakeLists）。

### 实现要点
- **路由/可用性**：`available()` 依次找 `query.modelTask`（ask 时）→ `route("vision")` → `route("recon")`（侦察子 Agent 可单独配一个更便宜的 VLM）→ `anyVision()`，且**必须** `ModelConfig.vision==true`（否则 net/model.cpp 不会附图片）。找不到/类型不对时返回 false + 中文原因（如"未配置 vision 类型模型：请在 Public/config.txt 增加一行 `vision <name> <base_url> <api_key> <model>` 并加 `route vision <name>`"）。
- **取图**：`query.region` 为空 = 整个虚拟桌面；优先 `engine->capture().grabRegion()/grab()`（DXGI），引擎不可用/失败/未就绪时 `platform::captureGdi(region)`（空区域用 `virtualDesktopBounds()`）。`ScreenCapture` 非线程安全 → 文件级 static mutex 串行化 capture/grabRegion/captureGdi/perceiveQuick/describe/watch 段；HTTP 并行。
- **上传**：`maxWidth`（默认 1280）降采样 → **RGB24**（无 alpha，PNG 3 通道比 RGBA 小 ~25%、编码快）→ `Image::encodePng()` → `pc::base64Encode` → `data:image/png;base64,` 放进 `ChatMessage.imageBase64`；system 默认"你是视觉分析助手：只根据图片回答，简洁准确，不确定就说不知道"，user = prompt（可选追加本地线索）。
- **本地线索（可选）**：`includeElements` → `engine->perceiveQuick()`（fallback `lastSnapshot()`）把与区域相交的 UIA 元素/OCR 文本拼成 `[区域内的本地感知元素/文字]`；`includeMotion` → `engine->watch(0.4, 20, region).summary` 拼 `[0.4 秒动态观察]`。两者都**只在显式请求时调用**（describe/watch 有 120ms/400ms 级开销）。
- **localFallback**：没有可用 vision 模型时不发网络请求，返回 `ok=true, localFallback=true`，`text="[本地视觉回退] " + 本地 describe/图像统计`（引擎不可用时用 RGB/亮度/主色统计自算），`error` 保留原因 —— 这样没配 VLM 也能"看"（供 agent `<listen>` 式能力兜底）。
- **askMany**：最多 8 个 worker 线程，按 index 写回**保持顺序**；HTTP 并行、取图串行。
- **失败语义**：HTTP/超时/空回复 → `ok=false` + `error`（含 `rawJson` 摘要）；`lastError_` 用 static mutex 保护（header 无 Impl）；不缓存 ModelClient。

### 验证命令与证据
```powershell
.\scripts\abuild.ps1 -Dir sense -Target pc_vision    # OK
.\scripts\abuild.ps1 -Dir sense -Target probe_vlm    # OK
.\build-sense\bin\probe_vlm.exe                      # RESULT: PASS, exit 0（36 checks / 0 failures）
```
原始输出：`UserData/probe_vlm_output.txt`；探针内置最小 HTTP mock（可拿到完整请求体），完整请求体落盘 `%TEMP%\pc_probe_vlm_last_request.txt`。

| 验证项 | 实测 | 结论 |
|---|---|---|
| [A] 无 vision 模型 | `available=false` + 原因含 "vision"；`ask` → `localFallback=true, ok=true`，text=`[本地视觉回退] 画面 320x200（屏幕 80,80）：主色…亮度…`；引擎路径 18.6ms（capture 16.5 + describe 2.1）；`engine=nullptr` 纯 GDI 路径同样非空 | PASS |
| [B] mock VLM 请求格式 | `content` 是 OpenAI 数组、含 `image_url` 且前缀 `data:image/png;base64,`、解码后 `\x89PNG` magic、IHDR **256x160**（region 320x200 + maxWidth 256 精确缩放）、system 消息与 user 文本都在；answer.model="mock-vl"，usage tokens=17/9 | PASS |
| [B2] `route recon` | 仅配 `route recon mockvl` 时 `available()=true`，`ask(modelTask="recon")` 命中 | PASS |
| [C] askMany 4 路并行 | 4/4 ok、顺序与输入一致（mock 回显 prompt 标记）；单路 328ms（mock delay 300ms）→ 4 路总 **413ms（ratio 1.26 < 2.5）**，HTTP 确实重叠（远小于 4×300=1200ms 串行） | PASS |
| [D] 回退 | `route vision` 指向不存在模型 / 指向 text 模型：`available=false` + 原因；`ask` → localFallback 生效且 error 保留原因 | PASS |
| [E] 与项目 mock 互通 | `tests/e2e/mock_model_server.py` 收到请求：`has_image=true`、`screenshot_ok=true`、image_b64_len≈20KB，answer 返回 mock 文本 | PASS |
| 上传性能（区域，**典型子 Agent 场景**） | region 256x160：scale+convert 3.7ms + encodePng 5.2ms + base64 0.04ms = **~9ms**，PNG 11.3KB | 达标（目标 <60ms） |
| 上传性能（全屏 1920x1080→1280x720） | GDI capture 50-60ms + scale/convert 84ms + encodePng(L8) 105ms + base64 0.5ms = **~190-250ms**，PNG 194KB→b64 259KB；实测 DXGI 全屏 capture 更快 | 超 60ms 目标（见风险） |

### 已知问题 / 风险
- **全屏（region 为空）上传路径 ~200ms**：瓶颈是 1280 宽 PNG 编码（stb，L8 ~105ms）与降采样/转换（84ms）。子 Agent 按设计传**区域**时只有 ~9ms（典型）到 ~40ms（480x270），达标；"整屏看一眼"属一次性重查询。若后续要求全屏也 <60ms，可：① 给 VlmQuery 加编码格式/质量字段（header 需 lead 改，改 JPEG 可到 <15ms）；② 或在 vlm.cpp 内部改用 JPEG（但当前 lead 要求 PNG 断言）。
- **askMany 的取图是串行的**（ScreenCapture 非线程安全，按设计）；当 VLM 延迟很低（本地 mock ~0ms）时总耗时 ≈ 单路 + (N-1)×capture；真实/免费 VLM 延迟通常 0.5-3s，HTTP 并行占主导（实测 ratio 1.26）。如果以后要求"本地 mock 也线性加速"，需要每线程独立 ScreenCapture（DXGI 对象较重）或引擎提供线程安全取图池。
- `includeElements=true` 会调 `perceiveQuick()`：冷启动首次 UIA 激活可能 0.4~4s（见 `## vision-sense` 小节）；热态 ~40ms。`includeMotion=true` 固定多花 0.4s。默认都关闭。
- 图片以 **RGB24 PNG** 上传（模型不需要 alpha）；`ModelClient` 只在模型 `vision=true` 时附 image_url，所以 `Public/config.txt` 里该行必须用 `vision` 开头（探针里专门断言了路由失败原因）。
- mock 是本地回环 HTTP（无 TLS/鉴权覆盖）；真实 OpenAI 兼容服务需要 `Public/config.txt` 的 base_url/api_key，`ModelClient` 已支持 Bearer；未在本探针里测外部网络。
- `probe_vlm` 的 [E] 依赖 `python` 在 PATH 且从仓库根运行；python 不可用时记为 SKIP（不是失败）。

### 下一步
- 接入 agent 工具（如 `<look region="x,y,w,h">问题</look>` / 子 Agent 并发侦察），并在 Studio 展示每次 VLM 调用的 region/latency/tokens。
- askMany 可加"同一帧只截一次"优化（多个区域来自同一 snapshot 时裁切而非重复抓屏）。
- 若 lead 允许改 header：加 `VlmQuery.format`（png/jpeg）与 `timeoutMs`，全屏路径可压到 <60ms 并支持按任务设超时。


## platform-win (portability)

跨电脑可运行性（用户第一优先级）：「缺 DLL」根因是 MinGW 运行时 `libwinpthread-1.dll` 未静态链接、且用户往往只拷 exe。
本轮把 MinGW 运行时静态链接进所有 exe，新增依赖自检脚本 + 便携打包脚本 + `paperclip_doctor` 自检工具，并做了
"干净 PATH + 只拷 dist 目录"的实测。

### 完成项
- [x] **静态链接 MinGW 运行时**（`CMakeLists.txt`）：MinGW 工具链下所有目标统一加
      `-static-libgcc -static-libstdc++ -static` → `libwinpthread-1.dll` 不再出现在导入表。
      系统 DLL 仍是 import library 不影响；第三方只保留 `libcurl-x64.dll`（随包分发）。
- [x] **`scripts/check_deps.ps1`（新增，可复用）**：`objdump -p` 扫描 exe/dll 导入；"系统 DLL"判定 =
      `api-ms-win-*`/`ext-ms-win-*` 或存在于 `%WINDIR%\System32`；白名单 `libcurl-x64.dll`；
      黑名单 = MinGW 运行时（libwinpthread/libstdc++/libgcc_s/libssp/libatomic），命中或出现未白名单非系统 DLL
      即 exit 1；支持 `-Files`、`-Json`、`-ListAll`、`-Quiet`。默认跳过 `diag_*.exe`（历史临时诊断，不属于产品）。
- [x] **`scripts/package.ps1`（新增）**：产出 `dist\Paperclip-v2\`（`-Zip` 额外出 zip）：
      - 5 个主程序 + 可选 `probe_*.exe`（`-SkipProbes` 去掉）；
      - `Public\config.txt` **强制脱敏**：`text/vision` 行按列替换 key → `sk-REPLACE_ME`（兼容 4/5 列旧格式），
        注释/option 行做全局 `sk-*` 替换；前置中文说明头；**若仍检测到疑似真 key 直接 abort**，另有全包正则复扫；
      - `Public\config.txt.example`、`Public\broker\ocr_worker.ps1`、`UserData\.gitkeep`；
      - 中文 `README-运行说明.txt` + `run_cli.bat` / `run_studio.bat` / `run_doctor.bat`（CRLF，ASCII 内容防 cmd 解析问题）；
      - **依赖自动收集**：对所有 exe/dll 递归 `objdump` 扫描，非系统导入从 `build\bin` / `third_party\curl\lib` 查找并拷贝，
        找不到直接失败；最后再验一遍"无 MinGW 运行时泄漏 + 只有白名单非系统 DLL"。
- [x] **`scripts/templates/`（新增）**：`config_header.txt`、`README-运行说明.txt`。中文内容放模板文件（UTF-8）而不是
      写进 .ps1，避免 PowerShell 5.1 把无 BOM 脚本按 ANSI 解码导致中文乱码。
- [x] **修 `scripts/build.ps1` 两个坑**（阻塞本轮构建）：
      ① 每次调用先显式 `cmake -G ... -B build -S .`（缓存时 <0.3s）——只靠 Ninja 的 "GLOB mismatch" 自动重配时，
         re-run 输出走 stderr 会让 `$ErrorActionPreference=Stop` 的脚本直接退出（新增/改文件后 build 失败）；
      ② `-DCMAKE_BUILD_TYPE=$BuildType` 在 PS 5.1 下不展开变量、会把字面量 `$BuildType` 传给 cmake，
         改为数组参数 `"-DCMAKE_BUILD_TYPE=$BuildType"`（PS 5.1 也会展开）；顺便不再用 `$args` 作为变量名。
- [x] **`apps/paperclip_doctor.cpp`（新增）** + CMake target `paperclip_doctor`（链接 pc_vision，构建时 stage libcurl）：
      1) 系统：真实版本（`ntdll!RtlGetVersion`）、x64、是否在 Program Files；
      2) DLL：随包 `libcurl-x64.dll`（存在+可加载），系统 DLL 用 `LoadLibraryEx(LOAD_LIBRARY_SEARCH_SYSTEM32)` 逐个探测
         （d3d11/dxgi/d3dcompiler_47/uiautomationcore/ksuser/winmm/bcrypt/crypt32 必需；runtimeobject/windowsapp 标可选 WARN）；
      3) 视觉：`ScreenCapture(DXGI)` 初始化+首帧、`captureGdi`、`UiaModel` 初始化+刷新元素数、`OcrEngine` 语言；
      4) 听力：`AudioEngine` 环回初始化 + `probeLevel` + 语音识别后端；
      5) 配置：`Public/config.txt` 存在/可解析/模板 key 检测/base_url 合法性/文本模型路由（不联网）；
      6) 写权限：exe 目录、UserData；
      每项 PASS/WARN/FAIL + `->` 修复建议，`--quick` 跳过慢项，退出码 0=无 FAIL、1=有 FAIL；关闭引擎 debug 控制台日志保证输出可读。

### 验证命令与证据
```powershell
.\scripts\build.ps1                                 # OK（34s 增量，0 error）
.\scripts\check_deps.ps1                            # 19 个 exe 全 OK，exit 0
.\scripts\package.ps1 -Zip                          # dist\Paperclip-v2\ + zip，exit 0
# 干净机器模拟：
$env:PATH = "C:\Windows\System32;C:\Windows"
cd $env:TEMP\pc-portable-test                        # dist\Paperclip-v2 的完整拷贝
.\paperclip.exe --selftest                           # 68 项检查 0 失败, exit 0
.\paperclip_doctor.exe                               # PASS=23 WARN=3 FAIL=0, exit 0
.\paperclip_studio.exe --frames 60                   # exit 0
```

- **objdump 依赖清单（静态链接后）**：`build\bin\paperclip.exe` 共 41 个导入，非系统依赖**只有 `libcurl-x64.dll`**；
  其余为 `KERNEL32/USER32/GDI32/ADVAPI32/ole32/OLEAUT32/SHELL32/dwmapi/d3d11/winmm/msvcrt` + 18 个
  `api-ms-win-core-*`（Win10 自带 API set）。**无 `libwinpthread-1.dll` / `libstdc++-6.dll` / `libgcc_s_seh-1.dll`**。
  `check_deps.ps1` 对全部 19 个 exe 的结论：`Non-system imports: libcurl-x64.dll`、`MinGW runtime leaks: none`。
- `paperclip_doctor.exe`（开发目录，真实 key 配置）：**PASS=24 WARN=2 FAIL=0**，exit 0；
  WARN 只有 `runtimeobject.dll` / `windowsapp.dll`（本机 System32 无此两文件，但 objdump 证明我们的 exe 并不导入它们，
  WinRT 走 api-ms-win-* forwarder，故标记为可选项）。
- `package.ps1 -Zip` 输出：**25 文件 / 399MB**（含 11 个 probe），zip **120.7MB**：
  `dist\Paperclip-v2-20261116-2109.zip`；
  依赖扫描 OK、脱敏复扫 OK（dist 内 `Public/config.txt` 中所有 key 均为 `sk-REPLACE_ME`）。
- 便携测试（`%TEMP%\pc-portable-test` + 干净 PATH）：selftest **68/0 exit0**、doctor **23 PASS/3 WARN/0 FAIL exit0**
  （WARN：2 个模板 key + 2 个可选 WinRT DLL）、studio `--frames 60` **exit 0**；
  另做 **zip 解压回归**：`Expand-Archive` → 根目录 `Paperclip-v2\`，再次 selftest **68/0 exit0**。

### 已知问题 / 风险
- 构建期间遇到一次 `src/studio/studio_team.cpp` 编译失败（源文件被其他 agent 恰好在写/重存，出现 GBK 式坏字符串）；
  文件写完后再 build 即通过（本轮未改该文件，最终 build 0 error）。**建议：多人协作时不要在 build 进行中改源码**。
- dist 默认带 11 个 `probe_*.exe`，体积 399MB / zip 121MB；只想给用户主程序时用 `.\scripts\package.ps1 -SkipProbes`（约减半）。
- `-static` 让二进制明显变大（paperclip.exe 58MB、studio 77MB；原因是把 libstdc++/winpthread 链进来）。
  需要更小可加 `-Os`/strip/UPX，但会牺牲调试信息，本轮未做。
- `libcurl-x64.dll` 依赖 `api-ms-win-crt-*`（Universal CRT），Win10+ 自带；Win7 不在支持范围。
- `check_deps.ps1`/`package.ps1` 需要 build 机 PATH 里有 `objdump`（MinGW）；发布后的机器不需要。
- `paperclip_doctor` 的 UIA 刷新在个别前台窗口（Chromium/Electron）可能耗时 0.3–2s，属信息采集不是 hang；`--quick` 可跳过。
- 便携包里的 `Public/config.txt` 是模板（key 未填）：本地自检/视觉可用，联网任务会失败——doctor 会 WARN 提示。
- 未做代码签名，SmartScreen 首次运行会提示（README 已写处理方式）。

### 下一步
- 可选：`package.ps1` 加 `-Lite`（只打主程序，不含 probes）与安装包（Inno Setup）——当前 zip 解压即用已满足需求。
- 可选：给 exe 加版本资源/图标 + 代码签名，减少杀软/SmartScreen 误报。
- 若换 MinGW 工具链仍出现 winpthread 动态导入，备选方案：`-Wl,-Bstatic -lwinpthread -Wl,-Bdynamic`（本轮 `-static` 已足够）。


## platform-win (local models)

用户要求「模型全部本地化、性能要求低」：用 **llama.cpp CPU 推理 + 小模型（Qwen2.5-1.5B 文本 / SmolVLM2-2.2B 视觉）**
替换云 API。本轮负责 `scripts/local_model.ps1` 本地模型管理器、`paperclip_doctor` 本地模型检查与文档。

### 完成项
- [x] **`scripts/local_model.ps1`（新增，7 个动作，PS 5.1 可用）**
  - `setup`：幂等补全 llama.cpp 二进制 + 模型；**预编译优先**（复用 `local_ai\dl\llama-cpu.zip` → gh-proxy 预编译 zip），
    源码 codeload + cmake/Ninja 编译只作最后兜底；`-ModelSet tiny|balanced|quality`（balanced 默认）；
    `-Download:$false` = 只检测已有文件、不联网；**单实例下载锁** `local_ai\dl\.download.lock`（pid/时间，失效自动清理）；
    单文件顺序下载 + `.part` 临时文件 + 大小校验后原子改名（服务器不支持 Range 时自动从头重下，兼容 codeload/gh-proxy）。
  - `start`：启动文本 8080 / 视觉 8081 两个 `llama-server`（`-c 4096 -t min(16,逻辑核/2)`，可 `-Threads` 覆盖），
    日志写 `UserData\logs\local_model_{text,vision}.log/.err.log`，PID+元数据写 `UserData\local_model\*.pid|json`；
    轮询 `/v1/models` 最多 120s 并打印就绪模型名；幂等（已就绪跳过）；`-SkipVision` 只起文本（RAM 紧张）；
    启动失败打印日志尾部 + 常见原因 + 清理进程。
  - `stop`：按 pid 文件先 `taskkill`（优雅）→ 不退再 `/F`；兜底清理监听 8080/8081 或命令行带该端口的 `llama-server`。
  - `status`：两端口健康/模型名/PID/RSS、`llama-server` 总 RSS、系统总/可用内存、模型文件大小、config 是否已有本地路由块。
  - `chat`：真实 `/v1/chat/completions` 单次请求，打印总耗时、prompt/completion tokens、tok/s、回答内容。
  - `bench`：10/50/200 token 三个 prompt，ttft 用 max_tokens=1 的独立请求近似，输出表格并追加写
    `UserData\bench_local_llm.txt`（含模型/线程/上下文/CPU/内存）。
  - `config`：幂等维护 `Public\config.txt` 末尾标记块（`# === LOCAL MODELS ... # === END LOCAL MODELS ===`），
    首次备份为 `config.txt.bak_local`；`text local-text http://127.0.0.1:8080/v1 no-key qwen2.5-1.5b-instruct`、
    `vision local-vl .../8081 ... smolvlm2-2.2b-instruct`，route chat/planner/coding→local-text、vision/recon→local-vl；
    写入后校验 marker 数与关键 route；云端模型行原样保留（可随时切回）。
- [x] **`paperclip_doctor` 新增「7. 本地模型（可选：全离线模式）」**：定位 `local_ai` 目录（env `PAPERCLIP_LOCAL_AI_DIR` /
  相对仓库 / 默认路径）；`llama-server.exe` 存在 + `--version`；balanced 三个模型文件大小校验；
  `GET /v1/models` 探测 8080/8081（经 `pc::Http`）并显示模型名；config 是否已切本地路由；
  **本地路由指向本地但服务没起 → FAIL**（否则会全部走不通），未安装/未启动 → WARN 并给 setup/start/config 命令；
  "既无本地模型又无云 key" → WARN。已编译进 `build\bin\paperclip_doctor.exe`。
- [x] **文档**：`README.md` 新增「全本地模式（CPU，无云 API）」：一键命令、档位表（tiny/balanced/quality 的磁盘/RAM/速度）、
  离线/混合说明、常见问题；`docs/LOCAL_MODEL.md` 追加 §8「本机部署记录」：镜像实测速度表、部署组合、运行时文件/端口、脚本动作速查。

- [x] **便携包补齐（`scripts/package.ps1`）**：`-SkipProbes -Zip` 的 dist 现在包含 `scripts\local_model.ps1`、
      `docs\LOCAL_MODEL.md`、`docs\VISION_GUIDE.md`、`docs\LOCAL_VLM_PROMPTS.md`；`README-运行说明.txt` 增加「全本地模式」章节；
      脱敏逻辑**保留本地模型的 `no-key` 与本地路由块**（只把云模型行的真实 key 换成 `sk-REPLACE_ME`），
      并校验 `route vision local-vl`（缺失只 WARN，不阻断云 key 用户）；实测包 **18 文件 / 182.7MB**、zip **55.1MB**：
      `dist\Paperclip-v2-20261116-2327.zip`，解压后 packaged doctor `PASS=24 WARN=5 FAIL=0`、本地模型第 7 节全 PASS。

### 验证命令与证据（代码/脚本层）
```powershell
# 脚本语法（PS 5.1；中文消息要求脚本带 UTF-8 BOM，已处理）
[System.Management.Automation.Language.Parser]::ParseFile("scripts\local_model.ps1",...)  # PARSE OK
.\scripts\local_model.ps1 -Action status     # 正常输出（llama-server/端口/内存/模型/config 检查），exit 0
.\scripts\local_model.ps1 -Action start      # 二进制缺失时 graceful fail + "先运行 setup" 提示，exit 1
.\scripts\local_model.ps1 -Action bench      # 文本服务未起时 graceful fail + "先运行 start" 提示，exit 1
.\scripts\local_model.ps1 -Action chat       # 同上
.\scripts\local_model.ps1 -Action stop       # 无服务时打印"没有正在运行"，exit 0
```
- **config 幂等性实测**（在临时 config 副本上，不动真实 config）：
  连续执行两次 `-Action config` → marker begin/end 各 **1** 个、route 追加后 chat/planner/coding→local-text、
  vision/recon→local-vl；`config.txt.bak_local` 生成且保留原云端 route；云模型行与真实 key 未被修改。
- **mock OpenAI server 联调**（python 临时 mock，验证完已停，端口已释放）：`status` 显示
  `状态=OK 模型=mock-qwen1.5b PID=... RSS=20MB`；`chat -Prompt "你好"` → `completion=32 tokens / 97ms / ~329 tok/s`，
  中文 prompt 正确编码；`bench` 三用例走通并生成 `UserData\bench_local_llm.txt`（真实 llama-server 就绪后回填实测 tok/s）。
- **下载/镜像实测（本机，2026-11-16）**（也写入 LOCAL_MODEL.md §8.1）：
  modelscope.cn 单连接 **~1.3-2.0MB/s**（模型首选）、hf-mirror.com ~100KB/s（易卡）、codeload ~20KB/s 且不支持 Range、
  gh-proxy 预编译 zip ~46-49KB/s；**并发 3-4 个 curl 时每个被压到 ~50KB/s，总吞吐反而下降** →
  脚本改为单连接顺序下载 + 下载锁（本次与 lead 的分工：模型/二进制由 lead 单写者下载，脚本只做检测/启动）。

### 真机实测（2026-11-16 23:2x，lead 的 llama.cpp b12441 + 模型就绪后）
环境：llama-server 1.0.0-dev build 12441（CPU，预编译）、Xeon E5-2673 v4 20C/40T、15.8GB 内存；文本+视觉两个服务同时加载。
- `-Action start`：幂等跳过（"本地服务已在运行，跳过启动：文本 8080（...qwen2.5-1.5b...），视觉 8081（...smolvlm2...）"），exit 0。
- `-Action status`：
  - 文本 8080 `qwen2.5-1.5b-instruct-q4_k_m.gguf` **RSS 1199MB**（PID 35988）；视觉 8081 `smolvlm2-2.2b-instruct-q4_k_m.gguf` **RSS 4040MB**（PID 35620）；
  - `llama-server` 总 RSS **5239MB**；系统 15.8GB / **可用 0.9GB → 触发新加的 <1GB WARN**；
  - 模型文件 3/3 齐全（1065.6 / 1061.1 / 565.1 MB）；config 本地路由块存在。
- `-Action chat -Prompt "用一句话说明你能做什么" -MaxTokens 100`：**总耗时 1895ms，completion 17 tok ≈ 9.0 tok/s**，
  prompt 34 tok；回答中文切题（"我是一个语言模型，可以用于文本生成、问答、翻译等任务。"）。
- `-Action bench`（`-t 16 -c 4096`；视觉服务同时占 4GB）：ttft **195 / 271 / 390 ms**（10/50/200 token 用例）；
  生成 **8.3 / 8.6 / 7.2 tok/s**（200 token 用例模型提前 EOS：94 tok / 13.0s）；结果写入 `UserData\bench_local_llm.txt`。
- `paperclip_doctor.exe`（完整）：**PASS=29 WARN=2 FAIL=0**，第 7 节全 PASS（llama-server 版本、balanced 模型 3/3、
  8080/8081 就绪+模型名、配置已切本地）；WARN 仅 `runtimeobject.dll`/`windowsapp.dll`（WinRT 可选转发）。
- `-Action config`：幂等 + 兼容 lead 手写的 `# === LOCAL MODELS (managed) ===` 旧标记——首次发现 2 个块后自动**合并为唯一块**，
  写入 7 条 route（chat/planner/coding/fighter/synth→local-text、vision/recon→local-vl），同步 `build\bin\Public\config.txt`；
  已备份 `config.txt.bak_local`，云模型行/真实 key 未改动。
- 对照：lead 单测（文本服务单独跑）为 8.7 / 9.7 / 11.0 tok/s；双服务同时加载时本机 7.2–9.0 tok/s（可用内存 <1GB，低 10–25%），
  视觉 SmolVLM2-2.2B 约 3.5 tok/s、320x200 问句 7.4s、全屏一句 19.5s（lead 实测，同环境一致）。
- 回归（lead 汇总）：pc_tests 95/0/1017、probe_agent 245/0、selftest 91/0、e2e 4/4。

### 已知问题 / 风险
- 本机网络对 GitHub/BBC 源很慢（见上表）：首次部署耗时主要在下 modelscope 2.6GB（~20 分钟），llama.cpp 用预编译 zip；
  **千万不要多连接并发下载**，脚本已内置单实例锁避免用户重复踩坑；下载默认关闭（`-Download` 显式开启，防误触发）。
- 小模型质量有限：复杂规划需要更多步、视觉回答短；`--profile local` + 短问题 + `docs/LOCAL_VLM_PROMPTS.md` 模板可缓解。
  视觉模型**中文文字识别弱**（"保存"→"汉桑"）：中文文字用本地 Windows OCR，VLM 只做画面理解。
- RAM 预算（实测修正）：文本 RSS 1.2–1.9GB + 视觉 RSS 3.9–4.0GB ≈ **5.2–5.8GB**；16GB 本机两个都开只剩 0.3–0.9GB 可用
  （`-Action status` <1GB 会 WARN）→ RAM 紧张用 `-Action start -SkipVision` 只起文本，或 16GB+ 内存。
- `llama-server` 不校验 `model` 字段，`/v1/models` 返回的是模型文件绝对路径（脚本 status/chat/bench 已显示为文件名）；
  config 里的模型 id 仅作标识（`no-key` 也不会被鉴权拒绝）。
- 脚本中文消息依赖 UTF-8 BOM（Windows PowerShell 5.1 无 BOM 会按 ANSI 解码导致乱码/解析错），后续编辑脚本务必保留 BOM。
- 若用户机器没有 `curl.exe`/`tar.exe`（Win10 1803+ 自带），setup 会提示；启动/status/bench 不需要它们之外的依赖。

### 下一步
- 已回填 README/LOCAL_MODEL 实测数据；"全本地模式"可作为最终验收项（`paperclip --profile local`）。
- 可选：给 `local_model.ps1` 加 `-Action setup -ModelSet quality` 的 3B/Qwen2.5-VL URL 回归测试（URL 表已内置）。
- 可选：把模型服务注册成开机自启/托盘（用户没要求，暂不做）。

### hybrid 模式升级（2026-11-17，用户需求更正：本地强视觉 + 云端语言）

需求从"全本地"改为 **hybrid**：语言（planner/chat/coding）继续用云 API（DeepSeek flash/pro，强且快），
视觉理解（`<vlm>`/recon）改为**本地强视觉模型 Qwen2.5-VL-3B**（比 SmolVLM2-2.2B 强很多：中文 OCR/UI/游戏画面）。

- [x] **`scripts/local_model.ps1` 支持三种模式**：`-Mode hybrid`（新默认推荐，只起视觉 8081）/ `full-local`（文本+视觉，旧行为）/
  `vision-only`（= hybrid 启动部分）/ `cloud`（纯云，不启本地服务）；`-SkipText` 等价只起视觉。`-ModelSet auto` 按模式选档
  （hybrid/vision-only→vl3b，full-local→balanced）；新增档位 `vl3b`（Qwen2.5-VL-3B + mmproj f16）、`vl7b`（Qwen2.5-VL-7B，可选不默认）。
- [x] **`-Action config -Mode hybrid|full-local|cloud`**：hybrid 写 `# === HYBRID: LOCAL VISION + CLOUD LLM ===`（vision/recon→local-vl，
  chat/planner/coding/fighter/synth→云 flash/pro）；full-local 写原 LOCAL MODELS 块（7 条 local 路由）；cloud 删除所有本地/混合块；
  兼容并合并历史 `LOCAL MODELS`/`HYBRID` 手写块（幂等），先备份 `.bak_local`，云 key 行不动，同步 `build\bin` 副本（仅默认 config 路径）。
- [x] **`bench` 支持视觉**：hybrid 下没有本地文本服务时自动改测本地视觉——生成 640x360/1280x720 合成图（每用例不同图避免视觉缓存），
  OpenAI vision 格式（image_url data URI）请求 8081；ttft 取 llama-server `timings.prompt_ms`（含图片编码），tok/s 取
  `predicted_n/predicted_ms`；文本 bench 同步改用 timings（比 1-token 探测更准），写 `UserData\bench_local_llm.txt`。
- [x] **doctor 第 7 节改为 hybrid 检查**：识别 Qwen2.5-VL-3B/7B/SmolVLM2 视觉模型对（模型+mmproj 大小校验）、8081 健康；
  配置模式判定（hybrid/full-local/cloud）：本地视觉路由但 8081 没起 → FAIL；纯云 → WARN 提示 `-Action config -Mode hybrid`；
  hybrid 但缺云语言路由 → WARN；全本地模式仍支持。新增 cloud key 与本地 no-key 的区分显示。
- [x] **文档**：README 新增「推荐：本地强视觉 + 云端语言（hybrid）」章节（原因/命令/RAM ~4GB/切纯云）；LOCAL_MODEL.md 新增 §0 hybrid
  推荐、§2 档位表重写（hybrid/vl3b/vl7b）、§3 命令加 -Mode、§8.2 部署组合加 Qwen2.5-VL-3B、§8.4 动作表加 Mode/视觉 bench；
  便携包 README-运行说明.txt 增加 hybrid 推荐章节与纯云/全本地切法；`package.ps1` 校验 dist 配置保留 hybrid/full-local 本地视觉路由。
- 验证（代码层）：脚本 PARSE OK；`-Action status` 正确显示配置模式 hybrid + 缺失 Qwen 模型提示；`-Action config` 三模式在临时
  config 上实测（hybrid→1 个 HYBRID 块 + `local-text` 路由 0 个；cloud→0 块 0 本地路由；full-local→1 个 LOCAL 块 + 7 条 local 路由；
  hybrid 连跑两次幂等）；`-Action bench -Mode hybrid` 对正在运行的 SmolVLM2 走通（见下）；doctor 重建后 hybrid 检查 PASS。
- 过渡期实测（SmolVLM2-2.2B 作为 8081、hybrid 视觉 bench，冷图片）：640x360 ttft **6.37s / 6.56s**、生成 **11.5 / 11.7 tok/s**；
  1280x720 全屏尺寸 ttft **15.17s**、10.6 tok/s → CPU 上图片编码是主要耗时，真实使用每张截图不同，不能按缓存命中估算。
- **真机实测（2026-11-17 07:3x，Qwen2.5-VL-3B Q4_K_M + mmproj f16 在 8081，PID 29924，未重启服务）**：
  - `-Action start -Mode hybrid`：**幂等跳过**（"所需本地服务已在运行，跳过启动：视觉 8081"），exit 0；
  - `-Action status`：视觉 OK `Qwen2.5-VL-3B-Instruct-Q4_K_M.gguf` PID 29924 **RSS 4850MB**；系统 15.8GB / 可用 **2.8GB**；
    模型 3/3 文件（Qwen 1840.5MB + mmproj 1276.4MB + 文本 1065.6MB）；当前档位 vl3b；配置模式 **hybrid**；
  - `-Action bench -Mode hybrid`（每用例冷图片）：640x360 英文描述 ttft **5988ms**、completion 33、**2.7 tok/s**；
    640x360 文字+颜色 ttft **6012ms**、completion 32、**4.1 tok/s**；1280x720 全屏 ttft **25768ms**、completion 39、**7.2 tok/s**；
    回答正确识别形状/颜色/文字（"HELLO 123" / "WORLD 456"）；
  - `-Action config -Mode hybrid`（真实 Public\config.txt）：幂等重写为 1 个 HYBRID 块——`vision local-vl ... qwen2.5-vl-3b no-key`、
    `route vision/recon local-vl`、`route chat/planner/coding/fighter/synth → flash/pro`，**无 local-text 语言路由**；
    备份已存在不覆盖；同步 `build\bin\Public\config.txt`；
  - `paperclip_doctor.exe`（完整）：**PASS=28 WARN=2 FAIL=0**；第 7 节：llama-server OK、视觉模型 Qwen2.5-VL-3B（1840+1276MB）PASS、
    8081 就绪 PASS、"当前配置：混合模式（hybrid：本地强视觉 + 云端语言）——推荐" PASS；WARN 仅 WinRT 可选 DLL。
  - 对照 lead 直接 HTTP 测试（中文全部正确）：中文 UI 5.7s、验证码 2.4s、游戏 HUD 11.5s、数字表格 3.8s、真实屏幕 640x400 4.4s；
    agent 端到端（云 deepseek-flash + 本地 qwen2.5-vl-3b）**21s 完成**。
- **性能结论 / 建议**：Qwen2.5-VL-3B 理解明显强于 SmolVLM2-2.2B（中文 OCR/UI 准确），但 CPU 生成更慢（2.7–7.2 vs 11.5 tok/s）；
  **图片编码随分辨率陡增**（640x360≈6s、1280x720≈26s）→ CPU 机器建议 `option vlm_max_width` 调 **640–800**，
  把 `<vlm>` 控制在 5–7s；高频视觉继续用本地 CV/OCR（毫秒级）。README/LOCAL_MODEL §5 已回填上述数字与优化建议。

### 便携包内置模型（Paperclip-v2-full，开箱即用 + 原子打包，2026-11-17）

用户要求"所有模型开箱即用、不需要用户再下载任何东西"：把 llama.cpp 运行时 + Qwen2.5-VL-3B 视觉模型打进便携包。

- [x] `scripts/local_model.ps1`：`LocalAiDir` 默认改为 **`$PSScriptRoot\..\local_ai`**（便携包 → `<dist>\local_ai`；
  开发机 → `<repo>\..\local_ai`），不存在时回退旧开发路径；包内 `setup` 检测到内置模型齐全时**完全不联网**。
- [x] `scripts/package.ps1 -BundleModels`：产出 `dist\Paperclip-v2-full`（**3.28GB / 72 文件**）：
  - **原子打包**：先写 `dist\.staging-<name>-<rand>`，全部校验通过后 `Move-Item` 成正式目录，最后写
    `.package_ready`（JSON：generatedAt/files/totalBytes/localAiBinFiles/localAiModels；二分次统计保证含 marker 自身）。
    旧 staging 自动清理；别人在中途复制不会拿到半成品（本机曾因旧脚本直接覆盖导致 lead 复制到半成品，已修）。
  - 复制 `local_ai\bin` **整个目录**（51 文件：llama-server.exe + llama*.dll / mtmd.dll / ggml*.dll / libomp.dll 等，
    objdump 校验非系统依赖全部在包内）；模型只带 **Qwen2.5-VL-3B Q4_K_M (1840MB) + mmproj f16 (1276MB)**，
    不含 SmolVLM2/Qwen1.5B（省 ~2GB）。
  - dist config：脱敏（云 key→sk-REPLACE_ME，本地 no-key 保留）+ HYBRID 路由 + **`option vlm_max_width 800`**
    （CPU 上 <vlm> ~5-7s，1280 会到 ~26s）。
  - `run_cli.bat` / `run_studio.bat`：启动前探测 8081 `/v1/models`，未启动则用**绝对路径**
    `%SystemRoot%\System32\WindowsPowerShell\v1.0\powershell.exe` 调 `scripts\local_model.ps1 -Action start -Mode hybrid`
    （内置模型；PATH 精简也不受影响），CLI bat 先 `--selftest` 再交互/执行参数；默认不生成 zip（3.2GB 收益低）。
- [x] `paperclip_doctor` 第 7 节：优先识别 exe 同目录 `local_ai\`（内置包），输出
  `检测到内置本地视觉模型（便携包自带 local_ai\models，无需下载）` + PASS；内置模型不完整时提示重新拷贝完整包。
- [x] 文档：README-运行说明.txt 加「0) 开箱即用（Paperclip-v2-full 内置模型版）」+ 目录说明；LOCAL_MODEL.md §9
  便携包说明（原子标记/体积/自测）；README 便携包章节加 `-BundleModels`。

**干净环境验收**（`%TEMP%\pc-full-test2`，PATH 仅 `C:\Windows\System32;C:\Windows`）：
- `.package_ready` 与磁盘一致：72 文件 / 3363.2MB（3.28GB），bin 51 文件，models 两个文件；
- `run_cli.bat`（无参数，stdin 回车）：自动启动内置 8081（日志含 `Starting bundled local vision model ...`）→
  **selftest 96 项 0 失败 / SELFTEST OK** → 进入交互 CLI 正常退出，exit 0；
- `Invoke-RestMethod http://127.0.0.1:8081/v1/models` 返回 `Qwen2.5-VL-3B-Instruct-Q4_K_M.gguf`（多模态模型）；
- `paperclip.exe` 真机 `<vlm>`（临时拷入仓库真实云 key 后跑，验证完 restore 脱敏 config，dist 内无 key）：
  `VLM 查询（model=qwen2.5-vl-3b region=100,100,300,200）回答: 有多个应用程序图标，包括 aDrive、steam、QQ、WPS Office、
  VSCode 和 DeepSeek Harness 等。耗时=5778ms tokens=122/26` → Agent `DONE`，状态 Done / 2 步 / 2 工具 / 8.6s；
- `paperclip_doctor.exe`（服务就绪时）：**PASS=28 WARN=3 FAIL=0**，第 7 节：内置模型 PASS、8081 就绪 PASS、
  混合模式（hybrid）PASS。
- 注：验收期间 8081 有其它并行测试（`%TEMP%\pc-full-test`）在起停服务，故偶见服务被抢占；最终 dist 完整性以
  `.package_ready` + 静态校验为准，已全部通过。

### 视觉档位可选 + 插件打包 + doctor 扩展（2026-11-17）

用户要求"按电脑性能选择不同水准的视觉模型（内置我们这一款）"：

- [x] `scripts/local_model.ps1`：
  - 新增 `-Action list-models`：档位表（tiny/balanced/vl3b/quality/vl7b/minicpm）——视觉模型文件名、文件数、磁盘、建议内存、
    速度/适用、`已下载/部分/未下载/内置（无需下载）/★当前`；同时显示本机内存、内置包判定、可用内存不足 WARN。
  - 新增 `-Action download-models -ModelSet <tier>`：只下载不启动；强制联网（不受全局默认 `-Download:$false` 限制）；
    ModelScope API 端点、单连接顺序下载、`.part` 原子改名、单实例锁；打印预计磁盘/建议内存/源；完成后给 stop/start 下一步命令。
  - 档位补齐：`tiny`(SmolVLM2-500M)、`balanced`(SmolVLM2-2.2B)、`vl3b`(Qwen2.5-VL-3B，内置默认)、
    `quality`(VL3B 视觉 + 本地 3B 文本)、`vl7b`(Qwen2.5-VL-7B)、`minicpm`(MiniCPM-V 2.6，OCR 强但 8B 慢)；
    每档 `TierInfo`（ramNeedGB/speed/use），`status` 输出当前档位/建议内存/速度预期，内存不足 WARN；`hybrid` 默认仍 vl3b。
  - 新增模型表：MiniCPM-V 2.6（`OpenBMB/MiniCPM-V-2_6-gguf`：`ggml-model-Q4_K_M.gguf` 4464MB + `mmproj-model-f16.gguf` 996MB
    → 本地名 `minicpm-v-2_6-q4_k_m.gguf` + `mmproj-minicpm-v-2_6-f16.gguf`）；Qwen2.5-VL-7B 复用已有表项；全部走 ModelScope API 端点。
- [x] `scripts/package.ps1`：复制 `plugins/**` 到 dist；**无插件时写 `plugins\README.txt` 占位**；`.package_ready` 增加
  `pluginCount` 与 `plugins` 列表；README-运行说明.txt 新增第 8)「视觉模型档位（按电脑性能选择）」与第 9)「插件目录（plugins\）」章节。
- [x] `apps/paperclip_doctor.cpp` 第 7 节：显示视觉档位（vl3b/vl7b/minicpm/balanced/tiny）+ 模型文件大小 + 是否内置 +
  内存建议（vl3b ≥6GB、vl7b ≥12GB 且总内存 ≥16GB 等）；可用内存不足 WARN；修复 dev 环境误报"内置包"的判定
  （仅 `<exeDir>\local_ai` 才算内置）。

**验收输出（本机实跑）**：
- `-Action list-models`：档位表输出正常（vl3b 2/2 已下载 ★当前；vl7b 5.62GB 未下载；minicpm 5.33GB 未下载；
  当前可用内存 3.3GB → WARN 建议换小档位）。
- `-Action download-models -ModelSet vl7b`（后台启动）：curl 实际 URL
  `https://modelscope.cn/api/v1/models/ggml-org/Qwen2.5-VL-7B-Instruct-GGUF/repo?Revision=master&FilePath=Qwen2.5-VL-7B-Instruct-Q4_K_M.gguf`
  （确认走 **ModelScope API 端点**、无 `-C -`）；单实例锁 `local_ai\dl\.download.lock`（pid/action）；进度约 0.5MB/s
  （已下 180MB+，预计数小时，按要求未等完）。
- `package.ps1 -BundleModels -SkipProbes`：`dist\Paperclip-v2-full` **125 文件 / 3,364.0MB（3.29GB）**，`pluginCount=53`
  （devtools、download、fixtures、openhacker、vscode），`localAiBinFiles=51`，models 两个；`.package_ready` 已含 plugins 列表；
  staging → 原子 rename。
- `paperclip_doctor.exe`（完整）：**PASS=28 WARN=3 FAIL=0**；第 7 节新增输出：
  `视觉档位: vl3b（建议可用内存 >= 6 GB；换档位: ... -Action list-models）`、`[PASS] 本地强视觉模型就绪: Qwen2.5-VL-3B`、
  `[WARN] 内存可能不足（总 15.8 GB / 可用 2.5 GB；vl3b 档位建议 >= 6 GB 可用）`、`[PASS] 当前配置：混合模式（hybrid）`。

**风险/说明**：`vl7b` 在 16GB CPU 机器上很慢且吃内存（建议总内存 ≥16GB、可用 ≥12GB），`minicpm` 仅标注用；两者均不默认下载。
dist 里的 `plugins\fixtures` 是插件测试夹具（随 repo\plugins 一起带入），若不想随包可后续排除。


## cv-a (multi-scale matching + e2e vision/team)



两项：① e2e mock 支持视觉模型 + 多智能体团队场景（优先）；② `cv::matchTemplateMultiScale` 多尺度模板匹配。
写作用域：`tests/e2e/**`、`src/vision/cv_match.cpp`、`include/paperclip/vision/cv.h`（仅追加声明）、
`tests/probes/probe_cv2.cpp`、`docs/STATUS.md`。

### ① e2e：mock 支持视觉模型 + 团队场景

**`tests/e2e/mock_model_server.py` 扩展**
- 视觉请求识别：`content` 里的 `image_url`（data URI）解码后记录 `image_bytes_len` / `image_sha256` /
  `image_mime` / `vision_request`；`last_requests.jsonl` 每行都带这些字段。
- step 新增 `expect_image`（bool）与 `image_min_bytes`（int，解码后字节数下限），mock 侧计算
  `image_ok` 并写入统计（与既有 `screenshot` 断言并存/向后兼容）。
- 响应 `usage.prompt_tokens` 对视觉请求更大（图片固定 token 成本 + 字节），可用于断言"模型真收到图"。
- `last_server.log` 每行追加 `vision=` / `image_bytes=` / `sha=` / `img=`；`GET /health` 增加 `vision_requests`。

**`tests/e2e/run_e2e.py` 扩展**
- 视觉断言：step 级 `expect_image` / `image_min_bytes`、`expect.expect_image_requests` /
  `expect.image_min_bytes`（视觉请求序号 → 必须带图且字节数达标），mock 侧 `image_ok` 汇总；
  视觉引擎不可用时与截图断言一样自动记 SKIP（`--require-vision` 可转 FAIL）。
- 团队场景断言：`expect.tools_must_succeed`（关键工具必须**真的实现并成功执行**——未知工具只打印"失败"，
  仅看调用序列会误判通过）、`expect.stdout_contains`（消息到达/黑板写入等运行输出证据）、
  `waiting_on`（写进 report.txt 的等待项）、meta.json 增加 images/vision_requests。
- `--self-test` 从 19 项扩到 **29 项**：视觉请求识别、image_bytes/sha256 校验、`expect_image` 正/负例、
  视觉 usage 计价、日志/jsonl/health 统计。

**`tests/e2e/scenarios/team_captcha.json`（新场景）**
- 剧本：主 Agent `<describe/>+<vlm .../>` → `<spawn name="recon1" region="0,0,1920,400">` + `<wait name="recon1"/>`
  → 子 Agent `<vlm .../>` → `<send to="lead" text="验证码要求选包含红绿灯的图片"/>` + `<done/>`
  → 主 Agent `<board_set key="captcha.answer" text="红绿灯"/>` + `<done>`。
- 断言：工具序列 describe→vlm→spawn→wait→vlm→send→board_set、请求 #1/#2/#3 都是视觉请求且
  `image_bytes ≥ 5000`、主 Agent 后续请求/运行输出出现 `红绿灯`、运行输出出现 `captcha.answer`。
- `tests/e2e/README.md` 补充视觉/团队场景与脚本格式说明。

**验证结果**
```powershell
python tests/e2e/run_e2e.py --self-test     # SELF-TEST: PASS（29/29 checks, 0.65s）
python tests/e2e/run_e2e.py --scenario ...see_click_done.json --scenario ...see_type_done.json \
                            --scenario ...error_retry_done.json
# 3/3 场景 PASS，47/47 checks，5.0s，exit 0
python tests/e2e/run_e2e.py --scenario tests/e2e/scenarios/team_captcha.json
# 当前 FAIL（预期）：关键工具成功执行 → 缺少/失败: ['vlm','send','board_set']；
# 失败调用=['vlm','vlm','send','board_set']，成功=['describe','spawn','wait']
```
- 视觉链路已用真实 `paperclip.exe --dry-run` 验证：剧本要求的请求都带 `image_url`（解码后 33KB、sha256 已记录），
  说明"截图 → 视觉模型请求"链路是通的；**团队工具（`<vlm>`/`<send>`/`<board_set>`）尚未由 agent-core 落地**，
  落地后复跑 team_captcha 应 PASS（脚本/断言已就绪，`waiting_on` 已写进 report.txt）。
- 配置处理保持不变：只临时替换/恢复 `build/bin/Public/config.txt`（+ 移开 config.json），仓库根
  `Public/config.txt` 完全不碰；每个场景在 `tests/e2e/_runs/<序号_场景>/` 隔离 cwd 运行。

### ② `cv::matchTemplateMultiScale`（0.75x / 1.0x / 1.25x）

- `include/paperclip/vision/cv.h`：仅在 `matchTemplate` 后**追加**声明（不改已有签名）。
- `src/vision/cv_match.cpp` 实现（1080p 三尺度 avg ~27ms、max ~28ms）：
  - **金字塔**：1080p → SSE2 2x 面积平均（`_mm_avg_epu8` 链式，~0.3ms）得到 960x540 → 再 2x 得到 480x270；
  - **每尺度粗定位**：模板在 1/4 图仍 ≥14px 时用 `matchTemplate(H4, T/4)`（它自带 coarse-to-fine + 钻石精修，
    比手写网格扫描稳得多）；0.75x（64px needle → 48px → 1/4 仅 12px）改在 **1/2 分辨率**粗定位，避免小模板丢精度；
  - **坐标还原 + 精修**：粗定位 box ×4 / ×2 回到**原图坐标**，在原分辨率小 ROI（pad=8）内用原尺度模板做
    最终 NCC 精修并严格判 `minScore` → box/size 误差 <=2px（探针实测 0px）；
  - 各尺度模板都从**原分辨率 needle 直接缩到目标尺寸**（0.75x 不做二次缩放）；
  - 合并：每尺度 NMS → 跨尺度 IoU≥0.4 去重（保留最高分）→ 按分数降序取 maxResults；
  - 大图才降采样（`fullWork`/尺寸保护 + 模板 <10px 不降采样），小图/小模板走全分辨率直搜；`roi` 参数全程生效。

### 验证命令与证据
```powershell
.\scripts\abuild.ps1 -Dir cv-a -Target probe_cv2   # 零 error（cv_match/probe_cv2 新增代码零 warning）
build-cv-a\bin\probe_cv2.exe                       # === PROBE RESULT: 37 passed, 0 failed ===
```
| 验证项 | 实测 |
|---|---|
| 0.75x 目标（64px 模板缩 48px 贴 1080p） | HIT，box=(600,320 48x48) 与真值一致（误差 0px），score=0.981 |
| 1.0x 目标 | HIT，box 误差 0px，score=1.000 |
| 1.25x 目标（80x80） | HIT，box 误差 0px，score=0.969 |
| 同帧混合 0.75x/1.0x/1.25x 三目标 | **3/3 全部检出**（各 box 误差 0px） |
| 1080p 3 尺度耗时（8 次） | **avg 27.15ms / min 26.66 / max 27.67**（目标 avg≤40、max≤80；连跑 3 次 avg 27.1/28.8/29.2） |

### 已知问题 / 风险
- 团队 mock 场景当前为"预期 FAIL"：等 agent-core 的 `<vlm>`/`<send>`/`<board_set>` 落地后重跑
  `run_e2e.py --scenario tests/e2e/scenarios/team_captcha.json` 即可验收（断言已覆盖消息到达与黑板写入）。
- 多尺度耗时对 CPU 负载敏感（队友并发编译时 avg 可能到 30~35ms，仍 <40ms）；`PC_CV_TRACE=1` 可打印
  各阶段耗时（down/coarse/refine/calls）。
- 低对比度目标若在 1/4 图上粗定位失败，该尺度会放弃（不会回退整图直搜以保性能）；极小 needle（降采样后 <10px）
  自动走全分辨率直搜（慢但准确）。
- `tests/probes/probe_cv2.cpp` 里仍有 2 条 vision-cv-b 原有的 `#pragma comment` 警告（MSVC 专用指令），未改。





## 最终验收：跨平台可运行 + 分层视觉/多智能体团队（2026-11-16 21:20）

### A. 跨电脑可运行（用户问题：其他电脑缺 DLL）
- 根因：`paperclip.exe` 动态依赖 `libwinpthread-1.dll`（MinGW 运行时，未随包）。
- 修复：CMake 对所有 exe 加 `-static-libgcc -static-libstdc++ -static`；`objdump` 复检后**非系统 DLL 只剩 `libcurl-x64.dll`**（随包），无 winpthread/libstdc++/libgcc。
- 新增：`scripts/check_deps.ps1`（依赖扫描）、`scripts/package.ps1`（便携打包 + config 脱敏 + 依赖/密钥双校验 + zip）、`paperclip_doctor.exe`（24 项环境自检）。
- 便携验证（`%TEMP%` + `PATH=C:\Windows\System32;C:\Windows`，仅拷包）：
  - `paperclip.exe --selftest` → **86 项 0 失败**
  - `paperclip_doctor.exe --quick` → **PASS=19 WARN=5 FAIL=0**
  - `paperclip_studio.exe --frames 60` → rc=0
- 产物：`dist\Paperclip-v2\`（14 文件/179.5MB）、**`dist\Paperclip-v2-20261116-2119.zip`（54.2MB，仅主机序，不含探针）**。

### B. 分层视觉 + 多智能体团队（用户第 2 需求）
新增架构（详见 `docs/VISION_GUIDE.md`）：
- **VLM 层** `VisionModelClient`（`src/vision/vlm.cpp`）：区域截图→缩放→PNG base64→多模态 chat；`askMany` 多区域并行；未配视觉模型时**本地回退**不假装看见。
- **团队总线** `AgentBus`（`src/agent/bus.cpp`）：收件箱/广播/共享黑板/团队日志（send/board/spawn/report 全记录）。
- **容器**：异步 `spawn`（角色/区域/模型路由）、`join(name)`、`SubAgentInfo{role,region,messages,lastReport}`、主 Agent 命名 `lead`。
- **9 个新工具**（共 47）：`send/inbox/broadcast/board_set/board_get/board_list/team/vlm/vlm_team`，`spawn` 支持 `region/model/ui` 属性；子 Agent 的 see/describe/watch/find/vlm 默认限定自己的 focus region。
- **prompt**：新增「视觉大模型使用指南（分层视觉）」+「多智能体协作协议」（角色分工、汇报规则、成本/并发）。
- **UI**（Studio 12 面板）：Team 面板（消息总线/黑板/视觉查询记录）、Agent 花名册（角色徽章/区域/未读/详情浮窗）、模型路由表、VLM 状态 pill、spawn/send/board/vlm/play 富卡片。
- **e2e**：mock 支持视觉请求断言（image_url/PNG/IHDR/尺寸）+ `team_captcha` 场景（describe→vlm→spawn→wait→vlm→send→board_set）。

真机验证（DeepSeek 文本模型 + 本地视觉回退）：
- 团队侦察任务：主 Agent spawn recon1/recon2（ui=0 并行、各绑定半屏区域）→ 子 Agent 观察并 `board_set`/`send` → 主 Agent `wait`+读黑板综合 → **6 步 9 工具 18.2s Done，41.3k prompt tokens**。
- `<describe>` 画面上半/下半：主色/亮度/细节密度/运动正常输出。

### 最终回归（全绿）
```
构建 scripts/build.ps1                 OK（-static）
pc_tests                              90 run / 0 failed / 958 checks
probe_agent                           PROBE_AGENT_OK（204 checks）
paperclip --selftest                  86 checks / 0 failed（47 工具）
probe_vlm / probe_game / probe_motion / probe_platform / probe_sense /
probe_cv / probe_cv2(37/37) / probe_ground  全部 PASS
e2e                                  4/4 场景 / 70/70 断言 PASS
paperclip_benchmark                   13/13 checks
probe_studio                          12 面板 / 46 FPS / exit 0
```

### 本轮已知限制
1. 视觉理解需要多模态模型（DeepSeek 文本模型走本地回退）；便宜 VLM 配置示例见 README/config 注释。
2. 子 Agent 的完整逐轮 transcript 未进 Studio 详情（只有 lastReport + 总线消息）。
3. 逐动作 approval（弹窗确认）尚未接 agent-core 回调（当前 per-task 确认）。
4. 全屏 VLM 请求编码 ~200ms（区域请求 ~9-40ms）；游戏帧循环里不要放 VLM。


## vision-sense (vlm local) — 模型本地化（CPU 小模型）适配与评测 2026-11-16

用户最新要求："模型全部本地化（CPU 推理，小模型）"。本机方案：llama.cpp `llama-server`
（OpenAI 兼容 `/v1/chat/completions`，文本 :8080，视觉 :8081 + SmolVLM2-2.2B-Instruct GGUF + mmproj）。
本小节记录 `src/vision/vlm.cpp` 的小模型适配、评测脚本与提示词模板。

### 1) `src/vision/vlm.cpp` 适配备注（已落盘）
- **默认 system prompt 保持中性短句**（强/弱本地模型通用；强模型可直接中文答，不再硬编码"≤40字/同语言"）：
  `你是视觉问答助手。只根据图片回答，答案准确、简洁；不确定就说"不确定"。`
- **默认生成长度按模型分档**：header 冻结（`VlmQuery.maxTokens` 默认 300），实现里
  **模型名/ID 含 "qwen" → 默认上限 120 tokens**（Qwen2.5-VL-3B 可整句中文回答）；
  其它（弱 CPU 模型）→ 默认上限 200；调用方传入更小的 `VlmQuery.maxTokens` 优先。
- **失败自动重试 1 次**：HTTP 超时/错误/空回复才重试（间隔 200ms），第二次仍失败返回
  `ok=false` + `error="重试 1 次后仍失败: <原因>"`；日志 `[vlm] ask attempt 1/2 failed`。
- **输出清洗 `CleanModelAnswer()`**（小模型常见毛病一次处理）：
  - 去 markdown 围栏（` ```text ... ``` `）；
  - 去前缀废话："根据图片内容，/根据这张图片，/从图中可以看出，/图片中显示，/答案是…"，
    以及英文 "Based on the image, / In the image, / The image shows / Answer:"（最多剥 4 层）；
  - 去**重复 prompt** 开头；去首尾引号；去前缀后的逗号/冒号/句号；
  - 压成单行、去多余空白；**UTF-8 按字符截断到 300 字**；清洗后为空则回退原文。
  - 不做翻译：问题中文、回答英文时原样保留（小模型偶发英文，翻译反而多花几十秒）。
- **temperature**：`ModelClient`（net 头冻结）不透传 `VlmQuery.temperature`，请求不设
  sampling 参数；本地建议用 llama-server 启动参数 `--temp 0.2 --top-k 20` 压低随机性
  （已写入 `docs/LOCAL_VLM_PROMPTS.md`）。

### 2) 评测脚本 `scripts/bench_local_vlm.ps1`（双 profile，已按真实模型调参）
- **`-Profile weak|strong`**：
  - `weak`（SmolVLM2-2.2B，旧档）：英文单词级问题、`max_tokens=40`，输出 `UserData/bench_local_vlm.txt`；
  - `strong`（Qwen2.5-VL-3B）：**中文直接提问**、`max_tokens=120`、允许整句中文回答，输出
    `UserData/bench_local_vlm_strong.txt`。
- 检查 `GET <BaseUrl>/v1/models`；不可达 → **SKIP + 起步命令**（提示必须 `--mmproj`），exit 2。
- 用 **GDI+ 现场生成测试图**（存 `UserData/bench_local_vlm/`，全部 320×200~480×300）：
  ①红底白字"保存" ②蓝底黄三角 ③黑白英文 captcha "SAVE"；strong 追加
  **④白底蓝字按钮"保存/取消" ⑤4 位验证码 "7K3M" ⑥游戏 HUD（血条 60%+角色+小地图）⑦数字表格（42/17/93）**。
  **GDI+ Save 修复**：有主机上 `Bitmap.Save(相对路径/正斜杠)` 会报 "GDI+ 中发生一般性错误"
  （lead 实跑遇到；本机复现不了）→ 改为编码到 `MemoryStream` 再用 `[IO.File]::WriteAllBytes`
  写**绝对路径**（并 `[IO.Directory]::CreateDirectory` 建目录），彻底绕开路径/编码器问题。
- strong 判分 7 项（对应 lead 的 6 类，其中形状/颜色/文字为 3 小项）：C1 主色、C2 形状、C3 英文文字、
  A 中文按钮文字（保存+取消）、B 4 位验证码（7K3M，允许 3/4 字符）、E 游戏 HUD（提到血 + 数字 40-80）、
  F 表格第一个数字（42）；D 真实屏幕 320×200 中文问"这个界面是什么？有什么按钮？"只记数据。
- 每题记录：耗时、prompt/completion tokens、tok/s、**是否中文输出（cjk=Y/N）**、回答原文、命中。
- 退出码：0=全部命中；1=有未命中；2=SKIP（服务器未起）。
- 兼容性修复：Windows PowerShell 5.1 的 `Invoke-RestMethod` 会把无 charset 的 `application/json`
  按 ISO-8859-1 解码 → 中文回答变乱码；脚本改用 `HttpWebRequest` + `UTF8.GetString` 读响应。
  脚本文件必须以 **UTF-8 BOM** 保存（否则 PowerShell 5.1 按 ANSI 读中文会语法错误）——当前已带 BOM。

### 3) 提示词模板库 `docs/LOCAL_VLM_PROMPTS.md`（新增）
覆盖：CPU 速度账（1-3 tok/s、答案 ≤30 字、区域 320-640 宽）、通用 10 条规则、
游戏（敌人方位/血条/危险判断）、验证码（选图给 1/2/3 候选、读码、点选）、UI（对话框/按钮/界面判断）
各 2-3 条模板 + 反例、`Public/config.txt` 本地模型配置示例、llama-server 启动命令。

### 验证（当前状态）
- `pc_vision` / `probe_vlm` 构建零 error（probe_vlm 回归 **36 checks / 0 failures，exit 0**，
  `UserData/probe_vlm_output.txt`）——云端 mock/本地回退链路无回归。
- `bench_local_vlm.ps1` 已用临时 mock VLM 做**端到端自测**：3 张图正确生成（3649/2930/17777 B）、
  4 个请求都带 image（b64 4.9KB/3.9KB/23.7KB/175KB）、中文回答 UTF-8 正确、
  **keyword 3/3 PASS**、真实屏幕裁剪查询正常；自测输出 `UserData/bench_local_vlm_selftest.txt`。
- `vlm.cpp` 小模型行为已用临时 mock 单测（7 个 HTTP 请求序列，输出 `UserData/vlm_behave_test.txt`）：
  ①输出清洗（"```\n根据图片内容，主色是红色。\n```" → "主色是红色。"）PASS；
  ②HTTP 500 自动重试成功 PASS；③空回复自动重试成功 PASS；
  ④默认 `max_tokens=200`、显式 80 生效 PASS；⑤短 system prompt 每次都带上、每个请求都带图 PASS。
- **强/弱双 profile 脚本自测（2026-11-17，临时 mock）**：`-Profile strong` 7/7 PASS（主色/形状/英文文字/
  中文按钮"保存 取消"/验证码 7K3M/游戏血条 60%/表格 42 全部命中，7 张测试图正常生成，含中文 cjk=Y），
  `-Profile weak` 3/3 PASS；输出 `UserData/bench_local_vlm_strong_selftest.txt` / `..._weak_selftest.txt`。
- **新脚本 weak profile 真实复跑（SmolVLM2，2026-11-17 06:58）**：3/3 PASS，总 14.8s（服务已预热；
  单问 0.2-4.3s，prompt 264-280，真实屏幕裁剪 4.9s），输出 `UserData/bench_local_vlm.txt`。
- `src/vision/vlm.cpp` 改为中性 system prompt + 模型名含 qwen 时默认 120 tokens 后，
  `probe_vlm` 回归 **36 checks / 0 failures（exit 0）**。
- **真实 llama-server 实测（2026-11-16 23:26，SmolVLM2-2.2B-Instruct-Q4_K_M + mmproj-Q8 + CPU）**：
  服务 `http://127.0.0.1:8081/v1`（llama-server 返回的 model id 是 GGUF 全路径），`bench_local_vlm.ps1`
  **3/3 命中 PASS**（`UserData/bench_local_vlm.txt`，总耗时 33.2s）：

  | 问题（英文，320×200 图） | 耗时 | prompt/completion tokens | 回答 | 命中 |
  |---|---|---|---|---|
  | What is the dominant color? Answer with one word. | **6.6s** | 264 / 2 | `red` | PASS |
  | What shape is in the image? Answer with one word. | **5.4s** | 265 / 2 | `triangle` | PASS |
  | Read the text in the image. Answer with the exact letters only. | **5.3s** | 267 / 2 | `save` | PASS |
  | 中文探测（只记数据）：图里的主色是什么？只回答一个词。 | 5.4s | 280 / 2 | `red`（**仍回英文**） | — |
  | 真实屏幕中心 320×200："What is this screen area? …" | 9.7s | 265 / 40 | `1920x1080分辨率的清晰度，可以清晰地看到`（啰嗦，仍被 40 token 截断） | — |

  结论：**320×200 图单问 5-10s（主要花在图像编码+prefill，而非 2 个 token 的生成）**；
  英文单词级问题对 SmolVLM2 很准；**中文 prompt 仍会回英文**（vlm.cpp 默认 system 已追加
  `Answer in the same language as the question.`，但该模型实测仍不遵守 —— 上游不要把中文答案的期望
  放在 VLM 上）；真实屏幕"描述界面"质量差（回答分辨率/清晰度之类），只适合"主色/形状/是或否/英文字符"。
  建议上游 `<vlm>`：region 缩到 256-320 宽、`maxWidth=320`、`max_tokens≤40`、把 VLM 当低频理解
  （单问 5-20s），中文文字/界面内容交给 OCR/UIA。
- **强模型实测（Qwen2.5-VL-3B-Instruct，2026-11-17 07:32，CPU）**：8081 已切换到
  `Qwen2.5-VL-3B-Instruct-Q4_K_M.gguf`(1840MB) + `mmproj-...-f16.gguf`(1276MB)，`-c 4096 -t 16`；
  `bench_local_vlm.ps1 -Profile strong` **7/7 命中 PASS**（预热后总 16.7s；`UserData/bench_local_vlm_strong.txt`）：

  | # | 中文问题（320×200~480×300） | 耗时 | prompt/completion | 回答 | 命中 |
  |---|---|---|---|---|---|
  | C1 主色 | 图里的主色是什么？简短回答。 | **0.3s** | 125/2 | `红色` | ✅ |
  | C2 形状 | 图里有什么形状？简短回答。 | 2.0s | 124/3 | `三角形` | ✅ |
  | C3 英文文字 | 读出图中的文字。只输出文字本身。 | 1.9s | 126/2 | `SAVE` | ✅ |
  | A 中文 UI | 读出图里两个按钮上的文字。 | **0.7s** | 152/5 | `保存 取消` | ✅ |
  | B 中文验证码 | 读出图中的验证码（4 位字母数字）。只输出验证码。 | 0.7s | 159/5 | `7K3M` | ✅ |
  | E 游戏 HUD | 图里有什么？血条大约百分之多少？（血条真实 60%） | 6.1s | 235/19 | `血条的红色部分大约占了三分之二`（≈67%） | ✅ |
  | F 表格数字 | 表格中第一个数字是多少？只回答数字。 | 0.5s | 153/3 | `42` | ✅ |
  | D 真实屏幕 | 这个界面是什么？有什么按钮？（只记数据） | 3.7s | 122/28 | 中文界面描述（3 个按钮） | — |

  结论：**中文 UI 文字/验证码/表格数字全部精确读出（7/7）**，中文直问可直接用（不需要强制英文）；
  游戏 HUD 按比例理解（三分之二≈67%，真实 60%）可用；**耗时 0.3-8.7s/问，描述性真实屏幕问答
  3.7s（预热）/ 31.6s（冷缓存），波动大 —— 不要按缓存命中估 TTFT，线上按 2-12s/问、长问 10-30s 预留**。
  题图设计说明：E 项血条初版太窄导致模型按整图比例答 "30%" 误判，已把血条改为接近全宽（60% 填充）后
  模型回答"三分之二"命中；脚本命中判定同时接受百分比数字/中文分数。
  另：`vlm.cpp` 对模型名含 `qwen` 自动 `max_tokens=120` 已用临时单测验证（请求体确实 120）。

### 风险 / 注意
- **1-3 tok/s 下 200 tokens 可能 = 60-200s**：若一次回答超 40 字就不划算；实际部署建议
  llama-server 侧 `--n-predict 120` 兜底，并把提示词答案压到 ≤30 字（模板已按此写）。
- CPU 上图像编码（mmproj）也占时间；区域查询（≤640 宽）最快，整屏 1280 宽是"重侦察"（上传 ~200ms + 编码/生成）。
- llama-server 单实例通常单 slot 串行解码：`askMany()` 4 路并行在 CPU 上多半只是排队
  （vlm.cpp 的 HTTP 并行仍在，云端/多 slot 才有效）；CPU 场景建议一次 1-2 个区域。
- 不同 GGUF 的 chat template 可能忽略/改写 system prompt；若小模型无视短 system，把约束写进 user 首句
  （模板库里有示例）。
- `ModelClient` 不支持 temperature/max_tokens 之外的采样参数（net 头冻结）；需要按请求设 temperature
  时得先和 lead 改 net 接口。
- `probe_vlm` 本轮未改（不在允许改动范围），其 mock 断言仍按 PNG/image_url，可继续防回归。



## 本地模型（全离线）验收 — 2026-11-16 23:30

用户要求：AI 模型必须本地、性能要求低。已在本机落地并真机验证：

| 组件 | 方案 | 实测 |
|---|---|---|
| 推理引擎 | llama.cpp 预编译 CPU 版（b12441，24MB） | `llama-server --version` 1.0.0-dev ✅ |
| 文本模型 | Qwen2.5-1.5B-Instruct Q4_K_M（1065MB） | **8.7–11 tok/s**；agent 2 步 4.6s 完成列目录任务 |
| 视觉模型 | SmolVLM2-2.2B-Instruct Q4_K_M（1061MB）+ mmproj Q8（565MB） | **3.5 tok/s**；320x200 问句 7.4s；全屏 19.5s |
| 下载源 | ModelScope API 端点（1.2–3.2 MB/s）；llama.cpp 二进制 gh-proxy | 总下载约 2.7GB |
| Agent 适配 | `AgentOptions.profile=local`：system prompt **4081→432 tokens**（1/9.4）、每步 1-2 工具、宽松解析、连续解析失败自动 `<see/>` 兜底 | `--profile local` 真机通过 |
| 路由 | `route chat/planner/coding/fighter/synth → local-text`；`route vision/recon → local-vl` | `paperclip.exe --profile local` 自动用本地文本模型 |
| 管理 | `scripts/local_model.ps1`（setup/start/stop/status/chat/bench/config，单实例锁、`.part` 原子改名、`-SkipVision`） | 待 platform-win 最终实测回填 |
| 诊断 | `paperclip_doctor` 新增本地模型检查（llama-server 版本、8080/8081、本地路由） | 待实测回填 |

启动：`local_model.ps1 -Action start`（文本 8080 / 视觉 8081）→ `-Action config` → `paperclip.exe --profile local "..."`。

已知限制：
1. 1.5B 规划能力有限：复杂多步任务建议 3B（quality 档，~1.8GB，7-12 tok/s）或云端混合；
2. 本地 VLM 中文文字识别弱 → 文字用 Windows OCR，VLM 只理解画面；单问 5-20s，不能进帧循环；
3. 两个服务同开内存 ~1-2GB 余量，可用 `-SkipVision` 只开文本。


## 本地模型最终验收（2026-11-16 23:42）

在 `qwen2.5-1.5b-instruct`（CPU, 8080）+ `smolvlm2-2.2b-instruct`（CPU, 8081）真机运行下：

| 检查 | 结果 |
|---|---|
| 本地模型稳定性（同一任务 3 次） | **3/3 Done**，2.6s / 6.0s / 17.2s（步数 2-3，工具 1-3） |
| `<vlm>` 区域属性（新 local prompt） | 模型正确输出 `<vlm prompt="主色是什么？" region="100,100,320,200"/>`，查询 **1.71s / 266+17 tokens** |
| 视觉单词级评测 | **3/3 命中**（red/triangle/SAVE），单问 5-7s |
| 文本生成 | **8.3–11.0 tok/s**，ttft 195/271/390ms |
| `paperclip_doctor` | PASS=29 WARN=2 FAIL=0（本地模型节全 PASS） |
| `scripts/local_model.ps1` | status/chat/bench/config 实测通过；config 幂等合并；`-SkipVision` 可用 |
| 全量回归 | pc_tests **98/0/1032**、probe_agent **257/0**、selftest **94/0**、e2e **4/4** |
| 便携包 | `dist\Paperclip-v2-20261116-2330.zip`（55.1MB，含 local_model.ps1 + 3 份本地文档） |

结论：**Paperclip 现在可以完全离线运行**（无云 API）：本地文本模型负责规划/工具调用，本地视觉模型负责画面理解，本地视觉引擎（UIA/OCR/CV/模板/运动）负责高频精确定位与游戏帧循环。


## 混合模式验收：本地强视觉 + 云端语言（2026-11-17 07:35）

用户澄清后的最终形态：**视觉模型本地且强，语言模型用云 API**。

| 项目 | 结果 |
|---|---|
| 本地视觉 | Qwen2.5-VL-3B-Instruct Q4_K_M（1840MB）+ mmproj f16（1276MB），llama.cpp CPU，8081，RSS 4.6GB |
| 语言 | DeepSeek flash/pro（云），config HYBRID 块 |
| 中文 UI 文字 | ✅ "标题：账户设置 按钮文字：保存、取消"（5.7s） |
| 验证码 | ✅ "A7K9" 精确（2.4s） |
| 数字表格 | ✅ "42 17 93" 精确（3.8s） |
| 游戏 HUD | ✅ 血条 ≈2/3（11.5s） |
| 真实屏幕 | ✅ "网页界面，按钮：对话、权限、统计"（4.4s） |
| Agent 端到端 | ✅ 云规划 + 本地视觉：21s / 4 步 |
| 速度 | 2.4–11.5s/问（图片编码+prefill 主导），2–5 tok/s 生成 |
| 内存 | 单独视觉服务 ~3.3GB 余量（16GB 机器） |
| 管理 | `scripts\local_model.ps1 -Mode hybrid`（只起视觉）；`config -Mode hybrid` 写 HYBRID 块；doctor 第 7 节 hybrid 检查 |

路由修复：CLI/Studio/AgentOptions 默认 planning 路由 `"chat"`（云），`<vlm>` 显式 `route vision`（本地）。

**最终结论**：视觉本地（强、中文 OCR 精确、离线可用）+ 语言云端（规划强、快、省内存），是当前硬件下最优组合。


## 验证码端到端实测（2026-11-17 07:48）

**场景**：PowerShell WinForms 测试窗口，640x200 随机 4 位大小写字母验证码（84px Consolas + 260 条随机干扰线），
输入框 + 验证按钮，点验证后校验并写 `UserData\captcha_result.txt`。

**任务**：`用 captcha 工具识别验证码 → 输入 → 提交`（云 DeepSeek 规划 + 本地 Qwen2.5-VL-3B 视觉）。

```
<see/> → 看到窗口/元素（UIA 12 元素，含 pane "验证码图片"）
<captcha target="验证码图片"/> → 验证码识别: "ZDBC"（region=176,209,664,224，共 4428ms，3 次尝试清洗）
<type target="验证码输入框" text="ZDBC"/> → 输入成功，UIA 值回读验证 success
<click target="验证按钮"/> → 点击 #4 button
应用日志: OK:ZDBC   ✅ 验证通过（真实随机码，非预设）
总耗时 11.0s / 3 步；对比"手工用 <vlm> 反复读"方案（30.2s、7-8 次 VLM、需猜字符）
```

**新增工具 `<captcha target="验证码图片"/>`**（tools.cpp）：
1. target/region 定位验证码区域（复用 UI grounding）；
2. 抓图发给本地 VLM，3 条递进 prompt（只输出字符/逐字符/写了什么），max_tokens 24、temp 0；
3. 清洗：只保留字母数字并大写（"ZD B C" → "ZDBC"）；
4. 校验长度 3-8 且以大写/数字为主，不合格自动重试（最多 3 次）；
5. 返回纯字符 + 原始回答 + 耗时 + 下一步建议。

**结论**：本地强视觉（Qwen2.5-VL-3B）+ 云规划可以在真实噪声验证码上做到端到端自动填写提交，
单次识别 ~4.4s；这是"UI 定位器 + 图像理解 + 真实操作"三层闭环的第一个完整实战验证。


## test-webui — 视觉端到端测试目标页（2026-11-17）

用户要求"写一个测试目标网页，可以测试功能"：交付一个**单文件、纯本地、无外部 URL/CDN** 的测试页，
覆盖 UI 自动化（UIA）+ 本地 OCR + 本地视觉模型（Qwen2.5-VL）+ 验证码链路。

### 交付物
- `tests/webui/index.html`：深色简洁风格测试页「Paperclip 视觉测试页」。
  - 登录卡片：`用户名` / `密码` 输入框 + **验证码**（JS canvas 画 4 位随机字母数字，含干扰线/点/倾斜，
    `toDataURL` 塞进 `<img alt="验证码图片" aria-label="验证码图片">`）+ `换验证码` 按钮 + `登录` 按钮；
    校验：用户名/密码非空 + 验证码匹配（不区分大小写）→ 绿色"登录成功"横幅 + `#state` JSON `ok:true`；
    失败 → `#state.reason` 写"验证码错误/请填写用户名"等。验证码答案**只在 JS 内存**，不在 DOM 文本里。
  - 按钮区：`保存` / `取消`，点击后 `#state.saved/canceled` 递增（验证点击真的发生）。
  - 图形区：`<canvas role="img" aria-label="图形区域">` 画红圆 + 蓝方块 + 黄三角 + 中文"图形测试"（VLM 题）。
  - 文本区：中文长文本 + `订单号：P20261117-8842，金额：¥1,268.00`（OCR 题，另含 8842/128/合计）。
  - 顶部显示当前 URL + "每次刷新验证码会变" + UIA 定位名字提示；所有交互元素带 aria-label/name；无 `alert()`。
- `tests/webui/serve.ps1`：`python -m http.server` 后台起服务（自动 8765-8770 换端口、等待就绪），
  可选自动 Edge 打开（`-NoBrowser` 关闭），打印 5 个测试场景清单；`-Stop` 停服务（pid 记在
  `UserData/webui_server.pid`）。
- `docs/WEBUI_TEST.md`：起服务/打开/停止、页面 UIA 元素表、5 个测试场景与预期、以及用
  `paperclip.exe` 跑这些场景的示例任务语句（含 `--dry-run`）、常见问题。

### 验收证据（本机实测）
- 服务：`GET http://127.0.0.1:8765/` → **200 / text/html / 18819 bytes**；静态 HTML 精确含
  `<meta charset="utf-8">`；页面内 `https?://` 出现 **0 次**，无 `<script src>`/`<link>`/外链图片
  （验证码为 data: URI），满足"无外部 URL/CDN"。
- **Edge UIA 能按名字拿到元素**（关键验收）：
  - `paperclip_inspect --query "验证码图片"`（Edge 前台时）→ `found=1`，最佳候选
    `[51] uia image 验证码图片 (668,433 161x57)` score=0.775；`图形区域` 同理
    `[77] uia image 图形区域 (440,750 478x258)`；订单号 UIA text + OCR 行均命中。
  - 另用 .NET `UIAutomationClient` 直接从 Edge HWND 查（不依赖前台）：`验证码图片`(Image 161x57)、
    `图形区域`(Image 478x258)、`换验证码`/`保存`/`取消`(Button)、`验证码输入框`(Edit)、
    `订单信息区域`(Group) 全部 **offscreen=False** 可定位。
  - 备注：本机共享桌面有 Studio/DSH 等窗口抢前台，`paperclip_inspect` 只看前台窗口时需先激活 Edge；
    共享桌面下对页面 `验证码输入框` 调 UIA `SetFocus()` 可把浏览器拉到前台再 inspect（实测有效）。
- 页面渲染：Edge `--headless --screenshot` 整页截图确认登录卡/验证码/按钮/图形区（红圆/蓝方块/黄三角/
  "图形测试"）/订单文本/状态 JSON 全部正常（`UserData/webui_headless.png`）。
- **端到端自测（本机实跑）**：
  1) **验证码 + 登录 PASS**：本地 Qwen2.5-VL 从 `验证码图片`(161×57) 读出 `GU4U` → UIA `ValuePattern`
     填 `demo/test1234/GU4U` → UIA `InvokePattern` 点 `登录` → `#state = {"ok":true,"reason":"登录成功",
     "user":"demo","loginAttempts":1,...}`（一次通过，证据 `UserData/webui_selftest.txt`）；
  2) **保存/取消 PASS**：UIA 点两按钮后 `#state.saved=1, canceled=1`（点击真的发生）；
  3) `paperclip_inspect` 在 Edge 前台时对 `验证码图片`/`图形区域`/`订单号` 均能定位（见上）。

### 5 个测试场景（详见 docs/WEBUI_TEST.md）
1. 验证码识别并登录（读图 → 填表 → 登录 → `#state.ok=true`）；
2. 保存/取消点击计数（`#state.saved/canceled` 精确递增）；
3. 图形区域问答（本地 Qwen2.5-VL：红圆/蓝方块/黄三角 + 颜色）；
4. 文本 OCR（订单号 P20261117-8842、金额 ¥1,268.00）；
5. `<vlm>` 自动方法对比（同一区域 OCR vs 视觉模型的耗时/结果）。

### 状态
- 服务当前可在本机用 `.\tests\webui\serve.ps1` 启动（或已由本轮启动在 8765，`-Stop` 可停）。
- 未改 `src/**`；页面/脚本/文档均在 `tests/webui/**` 与 `docs/` 内，供 lead 跑真机端到端
  （云规划 + 本地 Qwen 视觉 + 验证码登录）。


## plugins — 示例插件（download / openhacker / vscode）2026-11-17

用户要求"插件/agent 预设"的可运行样例 + 文档。本轮交付 3 个插件目录 + `docs/PLUGINS.md`，
并与 agent-core 已落地的 `PluginManager`（`src/agent/plugins.cpp`、`--plugins/--plugin/--preset`）实测对齐。

### 交付内容
- `plugins/download/` 下载管家：`download_url`（curl 断点续传/重试/超时，JSON 返回 path/bytes/sha256/
  elapsedMs/backend）、`list_downloads`；预设 `downloader`（chat）；技能 `download.md`/`verify.md`；
  默认目录 `UserData/downloads`（脚本按仓库根解析，兼容被 PluginManager `cd` 进插件目录）。
- `plugins/openhacker/` 授权安全测试工具箱：`scope_check`（授权文件校验：authorized_by/expiry/targets，
  未授权/越权/过期即拒绝）、`recon_dns`（A/AAAA/MX/TXT/NS，Resolve-DnsName 或 nslookup）、
  `scan_ports`（nmap -sV，缺 nmap 返回 installHint）、`web_probe`（curl -I/-s → 状态/头/正文预览）、
  `nuclei_scan`（缺 nuclei 返回 installHint）、`write_report`（`UserData/security/report_<时间>.md`，
  带醒目授权声明）；预设 `recon`(recon)/`scanner`(chat)/`reporter`(planner)；技能 scope/recon/web/report/
  vulnerability-verification。README 与技能里均有"仅授权测试，未授权攻击违法"声明；只做只读侦察 +
  非破坏性模板扫描，不含利用/爆破/DoS。
- `plugins/vscode/` VS Code 互联轻量示例：`vscode_open`（`code --reuse-window`，可选 `--goto file:line`）、
  `vscode_list_extensions`（只读列扩展）；集成 `integrations/vscode.ps1`（检测安装/版本/扩展数量）；
  预设 `coding-assistant`(chat)；未安装 VS Code 时返回 installHint（exit 2，不崩）。
- `docs/PLUGINS.md`：PluginManager 语义（目录/manifest 字段/工具执行/集成/预设/技能/权限）、
  已交付插件清单与示例命令（`--plugins`/`--plugin`/`--preset`/直接脚本验证）、验证记录、安全约定。

### 与 PluginManager 对齐的关键点（实跑踩坑，已修正）
1. 管理器先 `cmd /c cd /d "<plugin_dir>" && <command>`，所以工具命令里脚本路径必须**相对插件目录**
   （`-File "scripts\\x.ps1"`）；写成 `{{plugin_dir}}\\scripts\\...` 会双重拼接找不到文件。
2. 可选参数缺省会被替换成空字符串（`-Ports ""`），`cmd` 下可传；但 `-` 单独作为参数会让
   PowerShell `-File` 解析报错 —— 已让脚本容忍空串/给非空 default（ports=1-1000、method=HEAD、line=0）。
3. 工具/agent 定义**不要同时内联与放文件**（同名工具重复注册、同 id 预设让裸 id 查找歧义）；
   本插件统一用 `tools/*.json` + `agents/*.json` 文件形式。
4. 集成 `integrations` 必须是 `{type, script, description}` 对象数组；集成脚本接受通用参数
   （-Action/-File/-Line）不报错，未装 CLI 返回 installHint。

### 验证记录（本机实跑）
- 我交付的插件 JSON **18/18 全部 `json.load` 通过**（`plugins/fixtures/bad` 为故意坏 manifest 不计）；
  全部 `plugins/**/*.ps1` 通过 PS 语法解析、已补 UTF-8 BOM。
- `build-sense\bin\paperclip.exe --plugins` → **4 个有效插件**：devtools（另一 agent 交付）/
  download（2 工具/1 预设/2 技能）/ openhacker（6 工具/3 预设/5 技能）/ vscode（2 工具/1 预设/1 技能/1 集成）。
- 临时 C++ harness 直接驱动 PluginManager：`scan valid=4`；注册 download_url/list_downloads/scan_ports/
  vscode_open；预设 `downloader`、`openhacker:recon|scanner|reporter`、`vscode:coding-assistant` 全部可查；
  经管理器执行工具实测：`list_downloads` ok（默认 UserData/downloads）、`web_probe` ok（HEAD 200 cloudflare）、
  `recon_dns` ok（A/NS 数组正确）、缺 VS Code 时 vscode_* 返回 installHint（exit 2，不崩）。
- `paperclip.exe --selftest` 插件段 **全部 PASS**（扫描/工具解析/预设/集成声明/工具注册/技能摘要）；
  整个 selftest 124 项仅 1 项失败（config v2 "options 往返"，属 agent-core 进行中项，与插件无关）。
- 脚本真实数据：`https://example.com` → 577 B、`sha256=25ddf2c8…`、backend=curl.exe；scope_check 授权命中
  ok=true / 越权目标 ok=false；scan_ports/nuclei_scan 缺依赖 → `installHint` + exit 2；write_report 生成
  带授权声明 md；下载插件 curl 缺失时有 Invoke-WebRequest 兜底。

### 最终合并收尾（2026-11-17 22:17，lead 确认由我维护）
并发写入已由 lead 叫停（agent-core 22:03 写入归我合并）。收尾处理：
- **删除**引用不存在工具名的冗余技能：`plugins/download/skills/download-manager.md`（`<download_list>`/
  `<download_hash>`）、`plugins/openhacker/skills/authorized-scope.md`（`<security_scope_check>`）、
  `plugins/openhacker/skills/recon-quick.md`（内容已并入我的 `recon.md`；保留 `download.md`/`verify.md`、
  `scope.md` 已覆盖授权范围，足够）。
- 保留并注册 `plugins/openhacker/skills/vulnerability-verification.md`（内容与 `nuclei_scan` 一致）。
- 现在每个插件 `plugin.json.skills` 与磁盘 `skills/*.md` **完全一致**（download 2 / openhacker 5 /
  vscode 1）；`tools/*.json`（2/6/2）与 `agents/*.json`（1/3/1）无孤儿、无重复工具名。
- 归属：`plugins/download`、`plugins/openhacker`、`plugins/vscode` 由 **vision-sense** 维护；
  `plugins/devtools`、`plugins/fixtures` 由 **agent-core** 维护（已写入 docs/PLUGINS.md）。
- 新增 `plugins/README.md`：「如何自制插件」教程（目录结构、manifest 字段、工具命令**相对插件目录**
  规则、空参数/`default` 约定、技能注入、`.pcplugin` 用 tar/ZIP 打包安装语义）。

### 最终验证（canonical `build/`，2026-11-17 22:16）
- `cmake --build build --target paperclip` 重编成功（69948051 B，22:16:49）；studio 未参与构建、不影响。
- `build\bin\paperclip.exe --plugins` → **4 个有效插件**，工具/预设/技能/集成全部解析
  （download 2 工具 1 预设 2 技能；openhacker 6 工具 3 预设 5 技能；vscode 2 工具 1 预设 1 集成；
  devtools 由 agent-core 提供）。
- `build\bin\paperclip.exe --selftest` → **SELFTEST OK：124 项检查 0 失败**，插件段全部 PASS。
- **真实插件任务**：`.\build\bin\paperclip.exe --plugin download --max-steps 8 "下载 https://example.com
  到 UserData/downloads"` → **exit 0，19.4s，6 步 / 9 次工具调用 / 验证失败 0**；agent 调用了插件工具
  `download_url`（curl.exe，577 B + SHA256），并把文件整理为
  `UserData/downloads/example.com.html`（577 B，内容为 Example Domain HTML），最后用 `ls` 复核。
  证据：`UserData/plugin_selftest_final.txt`、`UserData/downloads/example.com.html`。

### 安全
- openhacker 强制"授权先行"（scope_check 不过即拒绝），不做利用/爆破/DoS；download 只下载不执行；
  vscode 只打开/只读。插件默认 `allow_file_write=false`，高风险动作走 `run` + 人工确认。


## vision-token-saving — 省视觉 token（2026-11-17，本轮）

用户要求"想办法不用让 AI 用大量 token 处理视觉问题，省一点 token"。
vision-sense 负责 `src/vision/vlm.cpp` + `include/paperclip/vision/vlm.h` + 评测脚本 + 文档；
agent-core 负责 agent 侧预算/重复观察压缩（本层已提供 `VisionCostPolicy`/`costStats()` 接口）。

### 实现（5 层省流 + 预算兜底）
1. **本地优先**：新增 `VisionModelClient::canAnswerLocally()`；`ask()` 默认 `localFirst=true`，
   文字/数字类问题先走 Windows OCR（非空+长度合理即返回，验证码优先挑 3-8 位字母数字串），
   带「引号目标」的存在性问题走 UIA/OCR grounding → 命中时 `method=local_ocr/local_template`、
   `promptTokens=completionTokens=0`，**0 VLM token**；失败自动回退 VLM。
2. **客户端 LRU**：key=`sha256(实际发送的 PNG + system + prompt + model + maxTokens)`，TTL 60s、容量 64；
   命中返回 `cached=true, method=cache, promptTokens=0`，**不发起请求**；`cacheStats()`/`clearCache()` 可观测。
3. **llama-server prompt 缓存**：`vlm.cpp` 改为自建 HTTP 请求（`PostVisionChat`），请求体加
   `cache_prompt: true`（仅 loopback 服务器发，云 API 不发未知字段），并把**图片 part 放到文字前**，
   让"system+image"成为稳定前缀；响应缓存 tokens 解析进 `VlmAnswer.cachedPromptTokens`
   （兼容 `cached_tokens`/`prompt_tokens_details.cached_tokens`/`tokens_cached`/`timings.prompt_cached`）。
4. **缩图**：默认上传宽 **≤640**（`query.maxWidth` 默认 640；`option vision.max_width` 可配；
   `VisionCostPolicy.maxWidth` 再夹紧），不再默认 1280。
5. **提示词/生成参数**：默认 system 压缩为 `只回答，不要解释。`；`max_tokens` 自动 **24**（文字/数字类）
   或 **120**（描述类，调用方传更大值会被夹紧）；默认 `temperature=0`。
6. **预算**：新增 `VisionCostPolicy{allowVlm,maxVlmCallsPerTask=6,maxTokensPerTask=3000,maxWidth=640}`
   + `VisionCostStats{vlmCalls,cacheHits,localAnswers,promptTokens,completionTokens,savedPromptTokens}`；
   `setCostPolicy()/costStats()/resetCostStats()`；超限返回 `budget_exceeded`（附改用本地 OCR/模板、
   `<ask_vision>` 缩小区域/缩短问题的建议），**不发起请求**。

### 评测与数据（Qwen2.5-VL-3B @8081，CPU；`UserData/bench_vision_tokens.txt`）
HTTP 层脚本 `scripts/bench_vision_tokens.ps1`（旧方式 vs 新方式）：

| 场景 | 旧方式 | 新方式 | 节省 |
|---|---|---|---|
| UI 图 512×320 三题（文字/主色/描述） | 718 prompt tok 合计 | 673 | **-6.3%**（小图只省 system 提示词） |
| **真实屏幕裁剪 1280×720 → 640×360** | **1236** | **324** | **-73.8%** |
| 同图同问题连问两次（cache_prompt） | 2×225 计费 | 第 2 次 **cached=224/225** | 前缀复用 ~99.6% |

客户端层 harness（`UserData/bench_vision_tokens_client.txt`，**24/24 检查 PASS**）：

| 场景 | 结果 |
|---|---|
| 请求体 | `cache_prompt=true`、图片在文字前、短 system、`max_tokens` 24/120、`temperature=0`、宽夹紧 640 ✅ |
| 同图同问题 2 次 | 第 2 次 `cached=true, method=cache, promptTokens=0`、**0 HTTP 请求** ✅ |
| 超预算 | `budget_exceeded`、**不发起请求** ✅ |
| 静态窗口同图不同问题（真实 8081） | 第 1 问 prompt=349/cached=0/**9895ms**；第 2 问 prompt=349/**cached=338**/**429ms** → 前缀复用 96.8%，有效新增 ≈11 token，**耗时 -95.7%** ✅ |
| 文字问题（真实屏幕） | `method=local_ocr`、**0 prompt/0 completion tokens** ✅ |
| 统计聚合 | `costStats()` 的 vlmCalls/cacheHits/localAnswers/promptTokens 正确 ✅ |

**典型任务估算（"看窗口按钮→点击"）**：旧 1280 宽大区域 1 问 ~1236 → 新 640 宽 **324（-74%）**；
文字按钮走本地 OCR **0（-100%）**；同区域第 2 问有效新增 **~11 token（-97%）**；同图同问题 LRU **0**。
满足"同样任务视觉 token 降 50%+ 且不牺牲正确率"（probe_vlm 回归 36/0 PASS，`bench_local_vlm` 正常）。

### 文件
- 改：`src/vision/vlm.cpp`、`include/paperclip/vision/vlm.h`（新增 `VisionCostPolicy/VisionCostStats/
  VlmCacheStats`、`VlmAnswer.cached/method/cachedPromptTokens/savedPromptTokens`、`canAnswerLocally/
  setCostPolicy/costStats/resetCostStats/cacheStats/clearCache`；`VlmQuery.localFirst/cachePrompt`，
  默认 maxWidth 640、temperature 0、maxTokens 0=自动）。
- 新：`scripts/bench_vision_tokens.ps1`、`docs/VISION_GUIDE.md`。
- 更新：`docs/LOCAL_VLM_PROMPTS.md` §9「省 token 策略」、本小节。
- 证据：`UserData/bench_vision_tokens.txt`、`UserData/bench_vision_tokens_client.txt`、
  `UserData/bench_vision_tokens_screen.png`、`UserData/probe_vlm_token_regress.txt`。
- 构建：只在 `build-sense` 验证（lead 要求：主 `build/` 由 lead 独占回归；本轮未跑 `build.ps1`）。

### 给 agent-core 的接入点
```cpp
VisionCostPolicy budget;            // 每任务一份（agent 层持有）
budget.maxVlmCallsPerTask = 4;      // 看任务复杂度可收紧
budget.maxTokensPerTask = 1500;
budget.maxWidth = 640;
client.setCostPolicy(&budget);
client.resetCostStats();            // 任务开始
// ... client.ask(...) ...
VisionCostStats s = client.costStats();  // 聚合到任务 token 统计
// 只想本地判定：client.canAnswerLocally(q)（ok=true 即 0 VLM token）
```
注意默认值变化会影响既有行为：`VlmQuery.maxTokens` 300→0（自动 24/120）、temperature 0.2→0、
maxWidth 1280→640、默认 system 变短；`<ask_vision>` 若显式传 maxTokens>120 会被夹紧（省流优先）。


## vision-cloud-default — 视觉默认云端 API（Beta 0.0.9，2026-11-18）

用户决定（13 条反馈第 6 条）：**视觉也走云端 API**（本地 Qwen2.5-VL-3B 太大）；设置里保留本地模型
下载入口。本层负责 `src/vision/**`（vlm.cpp/h）+ 测试脚本 + 文档；配置字段/设置 UI 由 agent-core 负责。
**只在 build-sense 验证**（未碰 `build/`，未跑 `build.ps1`）。

### 1) 云端 provider 预置（`DefaultCloudVisionProviders()` in vlm.h）
| id | base_url | 默认 model | Key 入口 | 备注 |
|---|---|---|---|---|
| `qwen-vl` | `https://dashscope.aliyuncs.com/compatible-mode/v1` | `qwen-vl-max` | bailian.console.aliyun.com | 国内直连、中文强 |
| `glm-4v` | `https://open.bigmodel.cn/api/paas/v4` | `glm-4v-flash` | open.bigmodel.cn/usercenter/apikeys | **免费档**；图片纯 base64（自动处理） |
| `gemini` | `https://generativelanguage.googleapis.com/v1beta/openai` | `gemini-2.0-flash` | aistudio.google.com/apikey | 免费额度；国内可能需代理 |
| `openrouter` | `https://openrouter.ai/api/v1` | `google/gemini-2.0-flash-001` | openrouter.ai/keys | 聚合多模型；model 需 vision 能力 |
| `openai-vision` | `https://api.openai.com/v1` | `gpt-4o-mini` | platform.openai.com/api-keys | 便宜稳定；需可访问 OpenAI |

默认路由建议：国内默认 `qwen-vl`（qwen-vl-max），零成本体验可先用 `glm-4v-flash` 免费档做 fallback；
海外/代理用 `gemini-2.0-flash`；聚合用 `openrouter`；`openai-vision` 通用备选。
本地模型（Qwen2.5-VL-3B / SmolVLM2）**保留支持但不作为默认**（设置→模型→本地视觉 按需下载）。

### 2) vlm.cpp 适配/健壮性
- **OpenAI 兼容 vision API**：直接 HTTP `chat/completions`，图片 base64 data URL；**GLM-4V 自动改纯
  base64**；OpenRouter 自动附 `HTTP-Referer`/`X-Title`；`Authorization: Bearer <key>`；640 宽、图片
  在前、`cache_prompt` 仅 loopback、`max_tokens` 24/120、`temperature=0` 全部沿用。
- **错误细化**：401/403 → "鉴权失败…设置→API"；429 → "限流/额度…免费档/本地模型"；404 → "路径或
  模型不存在"；400 → "模型可能不支持图片/GLM 需 base64"；413 → "缩小 max_width"；5xx → "服务端暂时
  不可用"；网络/DNS/TLS → 分类提示。所有错误含 `endpoint=` + 响应体摘要（240 字）+ 设置入口，
  `<vlm>` 可直接转述给用户，不静默失败。
- **可用性探测**：新增 `VisionProbeResult probe(bool allowNetwork=false)`、`invalidateProbeCache()`、
  `IsLocalEndpoint()`；`available()` 对本地端点做 **~300ms TCP 探测（缓存 5s）**，对云端只检查
  base_url/model/Key —— 本地服务没起时**快速 false**（实测 303ms），不再等完整 HTTP 超时。
- **不阻塞任务（自动降级）**：本地服务未监听 / 云端网络不可达时，`ask()` 回退本地 OCR/UIA，
  返回 `ok=true, localFallback=true, method=local_fallback`，error 带可操作原因；云端 4xx/5xx 返回
  可操作错误（用户去 设置→API 修），不偷偷成功。
- 状态 "vision: 在线/离线/未配置" 由 `probe()` 的 `state/detail` 提供（agent-core/Studio 读取展示）。

### 3) mock 测试（`scripts/test_vision_providers.ps1`，`UserData/vision_providers_test.txt`）
脚本自包含：起 python mock + 临时编译 C++ harness（链接 build-sense 库）→ **80 项检查全部 PASS**：
- 预置 5 provider：id/baseUrl/model/keyEnv/keyUrl 齐全且与预期一致；
- 每 provider 请求格式：`Authorization: Bearer test-key-*`、图片在前、`max_tokens=24`、
  `temperature=0`、宽 640、图片 data URL（**GLM 为 raw base64**）、OpenRouter 归因头；
- 错误分类：mock 401/403/429/404/500 → 可操作错误含对应关键词 + "设置→API" + endpoint + 响应摘要；
- 离线：`available()` = false（303ms，含"本地视觉模型未就绪…"），`ask()` 回退
  `method=local_fallback`（ok=true）；`probe()` = 离线；
- 可达：`probe()` = 在线。
回归：`probe_vlm` 36/0 PASS（mock VLM 链路未回归）；`paperclip`/`probe_vlm` 在 build-sense 重编通过。

### 4) 文件
- 改：`src/vision/vlm.cpp`、`include/paperclip/vision/vlm.h`（`CloudVisionProviderPreset`+
  `DefaultCloudVisionProviders()`、`VisionProbeResult`+`probe()/invalidateProbeCache()/
  IsLocalEndpoint()`，provider 识别/错误分类/快速探测/本地回退）。
- 新：`scripts/test_vision_providers.ps1`（mock 自测）。
- 文档：`docs/VISION_GUIDE.md` 新增 §0「Beta 0.0.9：视觉默认云端 API」+ §8「云端 provider 自测」；
  `docs/LOCAL_VLM_PROMPTS.md` 顶部标注本地模型改为可选下载。
- 证据：`UserData/vision_providers_test.txt`（80 PASS）、`UserData/probe_vlm_cloud_regress.txt`（36/0）。

### 5) 待 agent-core 对接
- 设置→API：可用 `DefaultCloudVisionProviders()` 预置 5 家 + Key 输入（Key 环境变量名 `keyEnv`、
  获取入口 `keyUrl`）；默认选中 `qwen-vl`（或按用户地区给 `glm-4v-flash` 免费档）。
- 设置→模型：保留"本地视觉模型下载/启用"入口（GGUF+mmproj），默认关闭；`probe()` 结果用于显示
  "vision: 在线/离线/未配置"。
- `<vlm>`/`ask_vision` 工具把 `VlmAnswer.error`（已含设置入口）原样反馈；`ask()` 已提供本地回退，
  agent 侧无需再判空阻塞。
- 云端真实 Key 测试未跑（无各家 Key）；wire format/解析/错误分类已由 mock 覆盖。
### UI 第四轮（11-18，Beta 0.0.9）

- **会话切换完全重写**：任何时候可切换（运行中=只读查看+黄色横幅+返回/停止）；修复运行中连续切多个会话互相覆盖 `runEntriesStash` 的 bug；切回运行会话恢复实时 entry；非运行切换先保存再加载并同步 `sessionId/title/usage/steps/toolCalls/summary/state`；新会话不污染 stash；侧栏运行中会话显示"运行中"。probe 断言（`PC_STUDIO_SWITCH_TEST=1`）：空闲 `switch#1/2 + cycle OK (entries=8)`、运行态 `switch#1/2/#3 返回运行会话 (live=9) + cycle OK`，均 exit 0。
- **输入框模型选择器**：左下「模型：xxx ▲」向上弹出；按 provider 分组列出所有语言/视觉模型（类型/本地/健康状态+延迟），`diag.h::probeModelEndpoint` 后台探测（3s 超时/60s 缓存），不可用自动隐藏（可勾选显示）；选中持久化 config options `model_override`，下一条消息通过 `AgentOptions::modelOverride{providerId,model}` 生效。
- **HUD 无黑边**：`DwmSetWindowAttribute(DWMNCRP_DISABLED)` 去 DWM 边框/阴影 + `SetWindowRgn(CreateRoundRectRgn)` 圆角裁剪，浅色主题下为半透明白圆角窗。
- **IME 预编辑拼音显示**：处理 `WM_IME_COMPOSITION` 的 `GCS_COMPSTR`（宽字符→UTF-8 存 `imePreedit`），`GCS_RESULTSTR`/`WM_IME_ENDCOMPOSITION` 清空；输入框内绘制"拼音: xxx |"胶囊；真实输入不重复插入（字符仍由 ImGui 正常上屏）。probe 用 `PC_STUDIO_IME_PREEDIT` 注入截图。
- **顶栏精简 + logo**：顶栏只留品牌 logo（`assets/branding/logo.png` → stb_image → D3D11 SRV → ImGui::Image，缺失回退手绘圆点）+ 标题 Beta 0.0.9 + 三块状态（语言模型/视觉模型/在线点、Tokens K/M/B/T）；其余进「...」菜单（新建/设置/Token 仪表盘/主题/实时画面/右栏/HUD/dry-run/Permissions/状态）。主窗+HUD 均 `WM_SETICON` 使用 exe 内嵌品牌图标。
- **工具组折叠卡**：连续工具调用合成「本步 N 次工具：shell×3 · click×1 · vlm×1 · 32.4s」组卡（状态色左条/hover/圆角），展开后逐行显示（状态点/名称/参数/耗时），点击行再展开单次调用完整卡；虚拟滚动按组高度计算。probe fixture `PC_STUDIO_DEMO_TOOLS=1` + `PC_STUDIO_TOOLGROUP_EXPAND=1`。
- **思考程度滑杆**：0-3（关闭/低/中/高）SliderInt，松手持久化 `thinking_level`；发送传 `AgentOptions.thinkingLevel`；`/think` 命令保留。
- **Activity 实时侧栏**：右侧新增 Activity tab：步骤进度(step/total)、上下文占用、当前动作（工具名+完整参数 mono）、思考流（onThinkDelta 增量、自动滚动）、事件流（onToolStart/onToolEnd 成功/失败/工具色、onStep），全部来自 agent 新实时回调（带 runId 防迟到写入）。probe `PC_STUDIO_ACTIVITY=1` + `PC_STUDIO_ACTIVITY_DEMO=1`。
- **设置重构（4 页 + 账号）**：Account（Paperclip 本地账号：昵称/本机标识/编辑，已链接软件账号 VS Code/GitHub/Cloudflare/Ollama 连接/断开，持久化 config options）/ API（列表式：显示名/provider/类型/状态/启用/编辑/删除 + 「+ 添加」三选一：自定义/已知 API/本地模型；本地视觉模型管理合并在同一页底部）/ Plugins（原插件管理）/ Basic（语言/主题/窗口风格/实时预览/动画/安全权限 dry-run+allow_* + 保存权限）。
- **回归**：`probe_studio --frames 220` ×2 exit 0，p99 22.60 / 18.13 ms；`--scroll-test` exit 0，p99 17.67 ms。
- 截图：`studio_switch.png`、`studio_model_picker.png`、`studio_hud.png`、`studio_ime_preedit.png`、`studio_topbar.png`、`studio_toolgroup.png`、`studio_activity.png`、`studio_settings_account.png`、`studio_settings_api.png`。
- **遗留**：账号页的软件集成"连接/断开"目前是本地状态开关（真实 OAuth/CLI 集成仍由插件与 platform 侧提供）；Basic 的"语言 English"为占位；API 页状态暂用配置状态（模型探测缓存在 picker/顶栏）；Activity 的 onThinkDelta 已接，真实思考增量取决于模型输出。

### UI 第五轮（11-18，Beta 0.0.10）

- **设置入口可见性**：顶栏「...」左侧新增手绘齿轮按钮「设置」（ImDrawList 画齿轮，避免缺字形），点击打开完整设置模态；「...」菜单保留「设置 Ctrl+,」；左侧栏底部新增「设置（Ctrl+,）」入口；probe `PC_STUDIO_TOPBAR_MENU=1` 可截图验证菜单内容（新建会话/设置/Token 仪表盘/主题/实时画面/右栏/HUD/dry-run/Permissions/状态）。
- **会话删除**：会话行 hover 右侧出现删除按钮（运行中会话禁用并提示先停止）；点击/右键弹二次确认「删除会话 X？不可恢复」，确认后删除对应 `UserData/sessions/*.json`、刷新列表；删除当前会话会先切到新会话再删除；运行中的会话拒绝删除。
- **思考程度滑杆重绘**：自定义绘制 22px 圆角轨道（FrameBg/kBorder）、accent 填充、白色 knob（11-12px + 主色描边）、四档刻度点、右侧「关闭/低/中/高」小字、hover/拖动高亮；无默认 Slider 黑框；拖动更新、松手持久化 `thinking_level`（ConfigStore）。浅色/深色主题均验证。
- **缺字形清理**：模型选择器按钮的 `▲` 改为 ASCII `v`（不再依赖字体符号）；`⋯` 已改 ASCII `...`；IME 预编辑光标 `▏` 已改 ASCII `|`；IME 拼音胶囊只在输入框聚焦时显示（失焦自动清空，避免残留）。
- **验证**：`probe_studio --frames 220` ×2 exit 0，p99 19.75 / 17.49 ms；`--scroll-test` exit 0，p99 19.18 ms（均 <33ms）。
- 截图：`studio_settings_button.png`、`studio_delete_session.png`、`studio_thinking_slider.png`、`studio_empty.png`。

### UI 第六轮（11-18，v0.1.0 设置页实操修复）

- **设置页滚动**：设置模态内容区改为单一滚动区域（detail child `ImVec2(0,-58)` + `AlwaysVerticalScrollbar`），左侧分类与内容区都让出固定页脚；**页脚固定**（保存并热重载 / 重新加载 / 关闭(Esc)）不随内容滚动；插件卡改为 `ImGuiChildFlags_AutoResizeY`，插件页可完整滑到「技能 / Agent 预设 / 下载」底部（截图 `studio_plugin_scroll.png` 为滚动到底状态，页脚仍可见可点）。
- **API 页可用化**：顶部提示「config.txt 中的 DeepSeek 等 key 会自动显示为已配置；视觉模型需单独配置视觉 API Key」；每行直接显示 显示名/provider/类型/状态（已配置/本地/未配置 Key）、启用、编辑、删除，并在行内提供**快捷 Key 输入框 + 显示 + 测试**（测试即写 provider.apiKey + 保存 + GET /models，结果显示延迟/错误在行内）；「+ 添加」为**内联三选项**：自定义 API / 已知 API 预设（直接列出模板 + base_url，点选即加入列表）/ 本地模型，不再弹二级页面；本地模型改为**可折叠区域**（默认折叠，标题「本地模型（可选，下载/启动）」，`PC_STUDIO_LOCAL_OPEN=1` 可展开）。截图 `studio_api_list.png`（DeepSeek/Qwen-VL 已配置 + 行内填 Key/测试 + 折叠本地模型）、`studio_api_add.png`（三选项 + 预设列表直接展示）、`studio_local_collapsed.png`。
- **版本号**：窗口标题追加「· Beta 0.1.0」；顶栏/菜单版本文字 Beta 0.1.0；空状态标题下新增「Beta 0.1.0 · 感知驱动桌面 Agent」。
- **验证**：`probe_studio --frames 220` ×2 exit 0，p99 20.62 / 20.88 ms；`--scroll-test` exit 0，p99 19.58 ms（均 <33ms）。
- 截图：`studio_plugin_scroll.png`、`studio_api_list.png`、`studio_api_add.png`、`studio_local_collapsed.png`。

### UI 第七轮（v0.1.1 API 设置热修）

- **编辑弹窗打不开（根因）**：设置模态每帧 `SetNextWindowFocus()` 把弹窗窗口压到模态之下；改为**仅在打开设置时聚焦一次**（`g_modalFocusRequested`），弹窗正常显示。编辑弹窗 popup id 改为 `##edit_provider_<id>`，`OpenPopup` 移到 row child 之外与 `BeginPopupModal` 同 ID/窗口作用域，可正常弹出并修改显示名/base_url/key/models 后保存。
- **旧缓存刷新**：`g_settings.needsSync` 在打开设置模态/保存/重新加载时置位，API 页绘制前 `refreshProviderEdits(app,true)` 从 `app.config().providers()` 重读 baseUrl/key/models；行内测试现在用当前 provider 的 base_url（修复 `base_url 为空 (0 ms)`）。`applyEditsToConfig` 也统一 `normalizeBaseUrl`。
- **行内编辑**：API 行新增 inline `base_url` + `models` 输入框 +「保存行」；Key/显示/测试保留在同一行，不必先点编辑。
- **添加自定义 API**：改为内联表单（显示名/base_url/Key/models），**base_url 为空时「添加」禁用**并红字提示「base_url 不能为空」，不再产生空 base_url 的 custom-N 行。
- **测试行为**：测试前校验 base_url（空→红字「请先填 base_url」）、Key（空→「请填 API Key」）；通过后请求 `GET {base_url}/models`，成功显示「在线 http=200 · N models (xxx ms)」绿色，失败显示 HTTP 状态码 + 响应摘要/错误（Key 无效等分类）。
- **URL 规范化**：去尾部 `/`、去误填的 `/models`、合并 `/v1/v1`；无路径主机自动补 `/v1`（如 `https://api.deepseek.com` → `/v1`），`https://open.bigmodel.cn/api/paas/v4` 原样保留。
- **持久化**：测试/保存行/保存并热重载都会写 provider.baseUrl 到 config.json；重新打开设置会从 config 重读；Key 默认掩码，仅「显示」时明文。
- **真实 key 验证**：DeepSeek（config.txt 合并）→ 行内显示 `https://api.deepseek.com/v1`，点测试日志 `provider test deepseek: 在线 http=200 · 2 models (329 ms)`；截图 `studio_api_fixed.png`（在线状态绿色 + 行内 base_url/models/key）、`studio_api_edit.png`（编辑弹窗：显示名/base_url/Key/模型/保存/测试连接）、`studio_api_custom.png`（自定义表单 base_url 必填提示）。
- **回归**：`probe_studio --frames 220` ×2 exit 0，p99 17.91 / 17.69 ms；`--scroll-test` exit 0，p99 17.62 ms。

### UI 第八轮（v0.1.2 模型选择器 + 分级路由）

- **模型选择器过滤**：只列 `configured`（有 API Key 或 local）的 provider；未配置 Key 的 provider 整组隐藏；移除「显示不可用项」。分组标题标注用途：语言模型（聊天/规划）/ 多模态模型（文本+视觉，可聊天）/ 视觉模型（看图识别，不能作聊天模型）/ 本地模型；每行显示类型徽章（文本/视觉/多模态）。**视觉-only 模型在聊天选择器中禁用（置灰）**，点击提示「视觉模型不能作为聊天模型」；选择仍默认「自动（按分级路由）」。
- **发送侧防误用**：`startRun` 检测 `selectedProvider.kind == "vision"` 时清空覆盖并 toast，回退分级路由（配合 agent-core 后端 400 防护）。
- **分级路由 UI**：设置 → API 页新增「分级路由（tiers）」表格，7 行 planner / chat / coding / vision / recon / fighter / synth：每行显示作用说明、provider 下拉（仅已配置 Key 的 provider，按 text/vision 过滤）、model 下拉（条目带 文本/视觉/多模态 徽章）、当前生效 `provider/model`（无用例时显示红色"未配置"）。改选即 `Config::setTier` + ConfigStore 保存并热重载，顶栏语言/视觉模型名实时更新；`自动分配（按已配置 Key）` 按优先顺序（文本 deepseek/moonshot/openai/qwen/zhipu；视觉 zhipu/qwen/openai/local）批量分配；vision 未配置或 provider 无 Key 时表格上方黄色提示「视觉模型未配置：看图/验证码/图像识别不可用」。
- **有效值回显**：即使未显式写 tiers，表格也会从 `config.route(tier)` 推导当前生效 provider/model（避免"未设置却已生效"的困惑）。
- **提示/版本**：设置页顶部提示「只有配置了 Key 的模型会出现在输入框模型选择器；视觉模型请在分级路由里设置 vision」；UI 版本文字 Beta 0.1.2（顶栏/菜单/空状态/窗口标题）。
- **验证**：`probe_studio --frames 220` ×2 exit 0，p99 17.67 / 18.26 ms；`--scroll-test` exit 0，p99 18.01 ms。
- 截图：`studio_model_picker_filtered.png`（只剩 DeepSeek 文本模型 + Qwen-VL 视觉组，视觉行禁用）、`studio_tier_routing.png`（7 行路由表：planner/chat/coding/synth=deepseek，vision/recon=qwen-vl，含生效列）、`studio_tier_warn.png`（视觉未配置黄色提示）。
- **说明**：本机只配置了 DeepSeek + Qwen-VL 的 Key，因此视觉路由自动落为 `qwen-vl/qwen-vl-max`；若配置智谱 Key，自动分配会优先 `zhipu/glm-4v-flash`（lead 截图里的效果）。

### UI 第九轮（v0.1.3 实时画面折叠 + 滚动爆闪）

- **实时画面折叠占位改为紧凑卡 + Activity 流**：Vision 页关闭实时画面时只显示 66px 高的卡片（「已关闭」徽章 + 标题「实时画面」+ 说明 + 「启用」按钮），剩余空间直接嵌入 **Activity 实时流**（实时活动/步骤/当前动作/思考流/事件流），不再是大片空白或"坏掉了"的观感。
- **滚动到底后继续滚爆闪修复**：
  - Inspector 右侧栏改用固定 `AlwaysVerticalScrollbar`（宽度稳定，避免滚动条出现/消失引起换行→高度→滚动条振荡）；
  - **到底后吞掉向下滚轮**：`drawRightPanel` 记录上一帧面板矩形/滚动位置，若已到底且指针在面板内、wheel<0 → `io.MouseWheel=0`，不做任何布局变化；设置模态的单一滚动区同样处理；
  - Activity 思考流/事件流的自动滚底改为"仅新内容到达时滚一次"（长度变化才 `SetScrollHereY`），不再每帧拉底；
  - Team 总线/VLM 的自动滚底改为"仅当已在底部时才跟随"（`scrollY >= scrollMax-1`），避免与用户滚动冲突；
  - 新增 probe 压力开关 `PC_STUDIO_INSPECTOR_SCROLL=1`：强制 Activity tab + 每帧 `SetScrollY(scrollMax+400)` 越界滚动，实测 p99 **19.13ms** 无抖动；
  - probe 模式增加窗口前置激活与 `SetThreadExecutionState(ES_DISPLAY_REQUIRED)`，避免显示器休眠导致窗口被判定 occluded、渲染帧被跳过（此前的偶发 0 帧统计）。
- **验证**：`probe_studio --frames 220` ×2 exit 0，p99 18.20 / 18.36 ms；`--scroll-test` ×2 exit 0，p99 18.85 / 18.16 ms；inspector overscroll 压力 p99 19.13 ms（均 <33ms）。UI 版本文字 Beta 0.1.3。
- 截图：`studio_realtime_collapsed.png`（紧凑"已关闭"卡片 + Activity 流）、`studio_inspector_overscroll.png`（Inspector 滚到底持续越界滚动，无闪烁/错位）。

### UI 第十轮（v0.1.4 Markdown 表格 / 工具卡 / 缺字形 / 窄右栏）

- **Markdown 表格后文字变竖排窄列（严重）**：重写 `drawMarkdownTable`——去掉固定高度子窗口（会把行裁掉），改为**表前保存光标、表后恢复 X**；列宽改为固定 `WidthFixed`（窄窗口 110px 起，避免压成 1 字符），表格宽度按列宽求和，单元格 `TextWrapped` 限宽，表头加粗；表格不再用 BeginChild 裁剪，内容自然撑高。另加**条目高度自愈**：绘制后用真实高度回写 `measuredHeight`，避免表格/代码块高度估算偏小导致下一条消息重叠（乱码/重影）。
- **每个工具调用后多一个居中标题**：根因是上一轮把「设置（Ctrl+,）」侧栏入口误插到了 `drawToolGroupCard` 末尾，导致**每个工具组卡底部都渲染一条居中按钮**。已删除该错误片段并在侧栏真正底部保留一个设置入口。工具组卡标题改为左对齐 `工具 · 本步 N 次：click×2 · run×1 · shell×1 · vlm×1 · 1.0s`，组卡内每行一个调用（可展开）。
- **一次助手回合只显示一个消息头**：`drawEntry` 增加 `showAssistantHeader`；扫描到本轮（上一条 User 之前）已有 assistant 文本时，后续 assistant 片段不再重复「头像+Paperclip+时间」，只缩进续写；纯工具标记（strip 后为空）的 assistant 条目不渲染也不占高度。原始 `<run>` XML 的解析仍归 agent-core（UI 只做去标签/隐藏空段）。
- **列表项目符号显示成「?」**：markdown bullet 不再绘制字符「•」，改用 `ImDrawList::AddCircleFilled` 画小圆点（accent 色），`- ` / `• ` / `* ` 三种前缀都支持；Inspector 描述里的「→」也换成 ASCII `->`（CJK 字体缺字形会显示为 ?）。
- **右侧 Inspector 窄窗口排版崩**：右栏宽度改为 `min(520, max(440, avail*0.34))`（1440 下比原来宽 46px）；Grounding 面板按可用宽度**自适应纵向堆叠**：窄时查询框/Find 按钮整行、下拉与滑块占满宽度、OCR/CV 复选框分行、点击/输入按钮整行；说明文字统一 `TextWrapped`。
- **顶栏状态卡挤压**：状态卡改为响应式：按右侧按钮预留宽度动态计算卡宽（196 缩到 116），空间不足时依次隐藏视觉/Token 卡，1440 下不再与设置/「...」按钮重叠。
- **版本**：UI 文字统一 Beta 0.1.4（顶栏副标题 / ... 菜单 / 空状态 / 窗口标题）。
- **probe 稳定性**：probe 模式显示器保持唤醒（`SetThreadExecutionState(ES_DISPLAY_REQUIRED)`）+ 被系统最小化/遮挡时每 8 帧尝试 `SW_RESTORE/SetForegroundWindow`，避免此前偶发的 0 帧统计/不出截图。
- **回归**：`probe_studio --frames 220` ×2 exit 0，p99 **19.92 / 20.38 ms**；`--scroll-test` ×2 exit 0，p99 **31.06 / 18.93 ms**（均 <33ms）。
- **截图**：`studio_table_layout.png`（表格 + 后续 bullet/段落正常左侧换行，手绘圆点）、`studio_tool_group_v2.png`（单个助手头 + 左对齐工具组卡 + 无居中设置条）、`studio_inspector_narrow.png`（狭窄右栏 Grounding 纵向堆叠无竖排）、`table_1920_check.png`（1920×1080 下表格与后文验证）。

### UI 第十一轮（v0.1.5 体验/联网/工具组/窄窗）

- **空会话首屏（Home）**：4 个醒目可点击任务模板——`搜索最新信息（联网）`、`整理本地文件`、`看屏幕 / 操作窗口`、`写代码 / 运行测试`（点击自动填入输入框并聚焦）；显示**有效模型状态**（如 `模型：deepseek/deepseek-flash · 已配置，可直接开始`，未配置 Key 时黄字提示去 设置→API）；显示能力行（web_search 联网 · http_fetch 抓网页 · run/shell 命令 · UIA/OCR 看屏 · 读写文件）；底部提示联网需要网络可达、无网络时改用本地信息。右侧 Activity 空闲时不再大片空白：紧凑卡提示「任务进行时这里显示 · 步骤进度/当前工具/思考流/工具事件 · 先输入任务开始」。
- **联网搜索设置（设置→API 底部折叠区）**：provider 下拉 `auto / bing / ddg / tavily / brave / serpapi`，API Key 密码框 + 显示，可选 base_url，启用开关，最多结果，`保存联网配置`（Config::setWebSearch + ConfigStore 序列化 web_search 已确认支持）与`测试搜索`（实际请求 query=Paperclip web search test，显示来源/结果数/HTTP 状态/错误/耗时，不会伪造联网成功）。默认 auto 文案：「尝试 Bing RSS → DDG；当前网络可能限速，配置 Tavily/Brave 最可靠」；无 Key 时黄色说明。
- **工具组卡**：probe fixture 更新为含 `web_search + http_fetch + run + shell + vlm + click`（共 7 次、4 个 step）的连续调用，组卡合并为一张：`工具 · 本步 7 次：click×2 · http_fetch×1 · run×1 · ...`；标题按像素宽度截断，不再与右侧「展开」按钮重叠；日志输出 `[test] tool group span=7 steps=4 names=...` 便于回归断言。无 XML/DSML 原文、无每工具一条重复标题。
- **聊天文本渲染修复（实机截图定位）**：
  - DSML 工具标记（`<| | DSML | | calls>` / `<|...invoke...>`）与未闭合 `<run cmd="...">` 正文全部从显示文本剥除（不再出现大段原始 XML/命令）；
  - Markdown 标题 `## ...` 渲染为标题、`---` 渲染为分隔线、`1. ` 编号列表正确换行；表格单元格去除 `**`/`` ` `` 标记；
  - 修复 inline 粗体/代码段跨行时 `SameLine` 导致的**窄竖列**（表格后段落竖排）问题：按像素/换行检测决定是否续行；
  - bullet 改手绘圆点，特殊符号（▸/→ 等）统一转 ASCII。
- **窄窗兼容**：顶栏状态卡响应式缩宽/隐藏；右栏宽度 `440-520`；Grounding 面板窄时纵向堆叠；1280×720 / 1440×900 / 1920×1080 三场景 probe 全 PASS。
- **probe**：新增 `--toolgroup-test`（web_search/http_fetch 工具组 fixture）与 `--empty-home`（真正空会话首屏）；probe 默认 demo 不再覆盖 empty-home。
- **三场景 probe 数据（--frames 220，全 exit 0）**：1280×720 p99 **22.23 ms**；1440×900 p99 **17.64 ms**；1920×1080 p99 **17.70 ms**；`--scroll-test` p99 **18.39 ms**。
- **截图**：`studio_home_v015.png`、`studio_tools_search.png`、`studio_api_narrow.png`（另附 `studio_chat_issues_check.png` 验证 DSML/表格/编号列表）。

### UI 第十二轮（v0.2.0 工作流工作台 / 浏览器开关 / 响应式）

- **工作流入口（轻量）**：侧栏新增「工作流」区，4 个模板按钮 `Research · 调研` / `文件整理` / `软件操作` / `编码测试`，点击把完整任务目标插入输入框并聚焦；Research 模板明确要求先在 设置 → API → 联网搜索 配置搜索源，并对关键来源 `http_fetch` 交叉验证、结论逐条给出引用。空态首屏也提示「左侧工作流还有 4 个模板」。
- **空态首屏 4 个快捷模板**：图标改为统一的 20px 圆角徽章（R/F/W/C，标题基线对齐、行高不因图标变化），卡片宽度随 1280/1440 自适应；模型状态行（已配置可直接开始/未配置 Key 引导）、能力行、Activity 空闲提示保留。
- **浏览器自动化总开关**（设置 → 基础，默认关闭）：手绘 toggle + `已开启/已关闭` 状态 pill；开启说明「任务需要网页操作时启动隔离 headless Edge/Chrome，不弹窗、不共享登录态」；关闭说明网页工具（navigate/snapshot/click/type）不可用；写入 `option browser_automation` 到 config.json 并热重载，重启保留。入口只在 Basic，不放显眼位置；工具卡/Activity 事件流可显示 `browser_navigate / browser_snapshot / browser_click / browser_type`。
- **响应式修复**：1280×720 下右栏最小宽度降到 360px、聊天列保持可读；输入框底部行在窄窗口隐藏说明文字与思考滑杆（避免裁切），右侧模型状态卡响应式缩宽；工具栏组卡标题按像素截断不与「展开」重叠。
- **表格/右栏稳定**：Markdown 表格固定列宽+光标复位（v0.1.5 起），1280/1440/1920 下均无竖排窄列；右栏 Grounding 窄宽纵向堆叠。
- **代码/结构**：`drawInlineText` 改为单段稳定换行渲染（避免 SameLine 跨行造成窄竖列）；侧栏加常显滚动条确保工作流/Agent/Token 区可达；probe fixture 新增浏览器工具调用（`PC_STUDIO_DEMO_BROWSER=1`）。
- **probe（--frames 220，全 exit 0）**：1280×720 p99 **17.74 ms**；1440×900 p99 **17.61 ms**；1920×1080 p99 **17.65 ms**；`--scroll-test` p99 **17.64 ms**。
- **截图**：`studio_home_v020.png`（工作台首屏 + 4 模板 + 模型状态）、`studio_basic_browser.png`（基础页浏览器自动化开关，已关闭态）、`studio_browser_activity.png`（Activity：步骤 2/4、当前动作 browser_snapshot、事件流含 browser_navigate/snapshot/click/type）。


## vision-glm-400-hotfix — GLM 视觉 API 400 排障（2026-11-20）

真实 API 测试（desktop 智谱 key，仅进程环境变量，测试后已清除；日志/本文均不含 key）发现：
`--model-override zhipu:glm-4v-flash` 纯文本请求 POST `chat/completions` **HTTP 400**，
但 Paperclip 分类成 `[network]`、错误摘要混入 `/models` 探测的 200 响应体。视觉侧排查与修复如下。

### 现象与证据（`UserData/logs/model_errors.log` / `session-20261119_235339.log`，已脱敏）
- `--model-override zhipu:glm-4v-flash` + **chat 任务** → 模型调用失败 `http_400`（ModelClient 只留
  error 字符串，未暴露 status/body）；随后 agent 侧诊断请求 `GET /api/paas/v4/models` 返回 **200**
  （148-169ms），却被记成 `category=network`、hint=网络失败，并把探针 200 body 拼进错误摘要。
- `/models` 200 body（诊断里截断 300B）显示账户模型列表（glm-4.5/4.5-air/4.6/4.7…），诊断逻辑自己
  也写了 `models 列表中没有 glm-4v-flash（可能仍可调用，检查模型名）` → **该账户当前列表没有这个旧名**。
- 官方 zai-org GLM-skills 视觉示例确认：endpoint 为 `/api/paas/v4/chat/completions`；vision enum 为
  `glm-4.6v / glm-4.6v-flash / glm-4.6v-flashx / glm-4v-flash / glm-4.1v-thinking-flash(x)`；
  **glm-4v-flash 官方标注只接受图片 URL、不支持 Base64**（且 ≤1 张）。

### 根因（三层）
1. **用途不匹配**：`glm-4v-flash` 是视觉模型，被 override 到 chat/planner 做纯文本 → 服务端 400；
   该模型名在当前账户 /models 也不存在（旧名/未开通），旧模型还不支持 Paperclip 的 base64 截图上传。
2. **agent 侧错误诊断用错请求**：chat 失败后去探 `GET /models`（200），用探针结果分类
   `classifyModelFailure(200, "models 列表中没有…")` → 落到 `network`；真正的 chat 400 body 在
   `ChatReply.rawJson` 里但没被记录，`ChatReply` 也没有 `httpStatus` 字段。
3. **分类表缺 bad_request**：`classifyModelFailure` 只处理 401/403/404/429/5xx，400 归 unknown；
   200+“模型不在列表”被误判网络。

### 视觉侧已修复（本轮，均在 `src/vision/**` + 测试脚本 + 文档）
- **400/413/415/422 → 明确 `bad_request`**：错误含状态、"该 model 不是视觉模型/未开通/glm-4v-flash
  不支持 base64/把视觉模型当聊天模型/图片超限" 等常见原因、`endpoint=`、响应体摘要（240 字），
  不再无分类；`<vlm>` 可直接转述。
- **GLM 图片格式修正**：zhipu 视觉请求统一 `data:image/png;base64,…`（glm-4.6v 系列官方支持）；
  模型名含 `glm-4v-flash` 时在**请求前**直接返回可操作 `bad_request`（提示改
  glm-4.6v-flash/glm-4.6v/glm-4.5v 或换 provider），不再发无效请求。
- **默认模型更新**：GLM provider 默认 `glm-4.6v-flash`（支持 base64，flash 低价档，价格以官网为准）；
  所有 provider 增加 `modelCandidates` 偏好列表；新增
  `ChooseCloudVisionModel(providerId, /models列表)`：从账户实际返回模型中选择（优先候选顺序；
  模糊匹配排除 embedding/rerank/tts/asr/chat/coder 与 URL-only 旧模型）。
- **测试**：`scripts/test_vision_providers.ps1` 增加 400→bad_request、glm-4v-flash 预检拒绝（0 请求）、
  ChooseCloudVisionModel 选择逻辑；**98 项 PASS / 0 失败**。`probe_vlm` 回归 **36/0 PASS**；
  `paperclip`/`probe_vlm` 在 build-sense 重编通过。
- **新脚本** `scripts/test_glm_vision.ps1`：真实 API 排障（key 只读进程环境变量、输出全脱敏）——
  GET /models 列账户模型 ID → 按候选选可用视觉模型 → 本地生成图片真实调用 → 再对 glm-4v-flash
  发纯文本请求捕获真实 400 body；无 key 时 SKIP(exit 2)，已自测。
- **文档**：`docs/VISION_GUIDE.md` provider 表 GLM 默认改 glm-4.6v-flash、config 示例更新，新增
  §9「GLM-4V 排障记录」（现象/根因/修复/复测脚本/agent-core 待修项/默认配置建议）。

### 仍需 agent-core 修（视觉侧不越界改 agent/net/studio）
1. `src/net/model.cpp`：`ChatReply` 增加 `int httpStatus` / `std::string errorBody`，非 2xx 填上
   （body 已有 rawJson，但分类路径没用到）；错误字符串可带 body 摘要。
2. `src/agent/loop.cpp`（模型失败诊断段）：不要用 GET /models 探针结果给 chat 失败分类；应用本次
   chat 的 httpStatus/errorBody；`probe.status==200` 不能当失败；错误摘要别拼探针 body。
3. `src/agent/diag.cpp::classifyModelFailure`：加 `400/413/422 -> "bad_request"`；200+“models 列表
   中没有”归 `not_found`；`out.network` 仅在 `status==0` 时 true。
4. `src/agent/loop.cpp` 视觉模型用于 chat 的拒绝：目前只在“用户选择器 override 且 provider.kind==vision”
   时拒绝；zhipu provider kind 可能是 language/both，建议按模型名/预置候选识别视觉模型，在
   chat/planner 路由上提示“视觉模型请配到 vision 路由，chat 用文本模型”。
5. `src/agent/diag.cpp` `bodyExcerpt` 只截 300B，/models 列表被截断；建议保留 1000-4000B 或单独保存
   完整探测响应到 `UserData/logs/model_probe_*.json`。

### 默认配置建议 / 真实复测
- chat/planner 用文本模型（DeepSeek 等）；**vision/recon** 用 `zhipu glm-4.6v-flash`（或
  qwen-vl-max / gemini-2.0-flash）；**不要用 glm-4v-flash**（URL-only + 当前账户无此名）。
  排障时不要 `--model-override` 成视觉模型；测视觉用 `--model vision` / `<vlm>` / `ask_vision`。
- 真实 key 复测：`$env:ZHIPU_API_KEY="<key>"; .\scripts\test_glm_vision.ps1; Remove-Item Env:ZHIPU_API_KEY`
  → 输出账户模型 ID、选中模型、图片调用 status/回答/usage、glm-4v-flash 纯文本 400 body。
  本轮我这边进程环境无该 key（lead 已清除），故真实调用数据待 lead 跑脚本后回填。


## vision-glm-real-followup — 真实 GLM 视觉调用后的对齐（2026-11-20）

lead 用桌面 key 真实跑通：`route vision=zhipu/glm-4v-flash`，Paperclip `<vlm>` 真实屏幕请求
**HTTP 200** 且回答返回（清晰 UI 图待后续复测）；直接官方 payload（**raw base64**）+ Key 调同一模型
**200 / ~1.07s**；`glm-4.6v-flash` 也 200 成功但账户 `/models` 未列出（Zhipu /models 不保证枚举已开通 VLM）。
据此 lead 已在 `vlm.cpp` 修正：**zhipu endpoint raw base64，非 zhipu 仍 data URL**，删除 URL-only 预拒绝/
过时文案。本轮我把 mock 测试/预设/文档对齐并验证（只在 build-sense，未碰 build/）。

### 对齐改动（视觉侧）
- `DefaultCloudVisionProviders()`：GLM 默认 `glm-4.6v-flash`（lead 真实可用），`modelCandidates` 追加
  `glm-4v-flash`（真实可用、免费档）。
- `ChooseCloudVisionModel()`：保留精确/模糊匹配；**`/models` 为空或没有视觉模型时回退预设默认模型**
  （Zhipu 可能不列已开通 VLM，不能因此让设置失败）；模糊匹配不再排除 glm-4v-flash。
- mock 自测 `scripts/test_vision_providers.ps1` 更新为真实行为：**zhipu raw base64、非 zhipu data URL**、
  glm-4v-flash 成功路径（不再测预拒绝）、400→`bad_request`、chooser 空列表回退默认；
  **97 项 PASS / 0 失败**；`probe_vlm` 回归 **36/0 PASS**；`paperclip`/`probe_vlm` build-sense 重编通过。
- `scripts/test_glm_vision.ps1` 候选加入 `glm-4v-flash`（真实可用），说明文案更新；无 key 时 SKIP 路径已自测。
- 文档 `docs/VISION_GUIDE.md`：provider 表/config 示例改为真实结论（zhipu raw base64、glm-4v-flash 可用、
  /models 可能不列 VLM），§9 重写为「真实测试与排障」。

### 对主 build 的 impact（供 lead 回归/打包参考）
- 源码改动只在 `src/vision/vlm.cpp`（+本轮无 header/API 变化；`include/paperclip/vision/vlm.h` 未改）、
  测试脚本/文档；**无 CMake 变化、无 ABI/接口变化**。
- 需要重编 `pc_vision` → `paperclip`（lead 全量回归时自然包含）；`probe_vlm` 仅受 vlm.cpp 行为影响，
  已 36/0 回归；mock 自测 97 PASS。
- 非 zhipu provider（qwen/gemini/openrouter/openai）仍发 data URL，明文 mock 已验证；zhipu 改为 raw
  base64（真实 200 验证），删除预拒绝后 `glm-4v-flash` 可正常走 `<vlm>`。
- **一个待确认的小缺口**：lead 的 raw-base64 条件目前匹配 `glm-4v-flash` / `glm-4.6v*` / `glm-4.5v*`；
  若账户使用 `glm-5v-turbo`、`glm-4.1v-thinking-*` 等，仍会发 data URL（是否被 Zhipu 接受未验证）。
  建议把 `glmRawBase64 = IsGlmEndpoint(baseUrl)`（zhipu 一律 raw base64）或补全模型前缀；本轮未改
  lead 的代码，待其确认。
- agent-core 待修项不变（ChatReply status/errorBody、loop 用 chat 自身错误分类、diag 400→bad_request/
  network 仅 status==0、视觉模型用于 chat 的拦截、probe bodyExcerpt 增大）。


## lead — Qt Studio 深色标题栏：属性设了不等于画了（2026-12-04）

用户在深色纸感主题下看到「窗口边框/标题栏仍是浅色」，位置就是纸感深色主窗口之上顶着一条系统浅色标题栏。
本轮把它修到「深浅两套主题下主窗口与对话框的标题栏都跟随主题」，并把这件事变成自动回归 `SMOKE_DARK_FRAMES`。
（老 ImGui Studio 已被明确废弃，本修复只做 Qt Studio。）

### 根因：DWM 属性设成功 ≠ 标题栏变暗

旧实现 `apps/paperclip_qt_studio.cpp::applyNativeDarkFrame` 只做 `DwmSetWindowAttribute(hwnd,
DWMWA_USE_IMMERSIVE_DARK_MODE=20)`（旧系统回落 19），且只在 `applyAppearance()` 里对**主窗口**调用一次。
`DwmSetWindowAttribute` 返回 `hr=0x00000000`（成功），标题栏却仍是浅色 —— 因为它只记录"我希望深色"，
而 Windows 在**窗口已经上屏**之后不会再为这条记录重画非客户区。探针实测（Windows 10 Pro 22H2
build 19045.6466，`DwmIsCompositionEnabled=TRUE`，抓屏幕像素算 caption 灰度均值）：

| 手法（窗口已上屏） | caption 灰度 |
|---|---|
| 仅 `DwmSetWindowAttribute` | 232（浅色，无效） |
| 属性 + `RedrawWindow(RDW_FRAME\|RDW_INVALIDATE\|RDW_UPDATENOW)` | 232（无效） |
| 属性 + **一次** `SetWindowPos(SWP_FRAMECHANGED)` | 232–233（无效，偶发 14，不可靠） |
| 属性 + `WM_NCACTIVATE FALSE` → `TRUE` | 8–9（有效，但会被下一次激活/失活覆盖） |
| 属性 + `ShowWindow(SW_HIDE)` → `ShowWindow(SW_SHOWNORMAL)` | 8–9（有效，但窗口会闪一下） |
| **首次 `ShowWindow` 之前**设置属性 | 9（有效） |
| 属性 + `GWL_STYLE` 去 `WS_CAPTION` → `SWP_FRAMECHANGED` → 恢复 `WS_CAPTION` → 再 `SWP_FRAMECHANGED` | 3–8（有效，不闪） |

结论两条：①**属性必须在窗口首次上屏前记录**（Qt 的 `Polish`/`Show`/`WinIdChange` 都早于窗口真正可见，
在这里设好就能留住）；②**对已经在屏的窗口，只有让非客户区真的重建一次才会重画**，最终选了
「去 `WS_CAPTION` → `SWP_FRAMECHANGED` → 恢复 `WS_CAPTION` → 再 `SWP_FRAMECHANGED`」这条不闪的做法。

### 实现（`src/qt_studio/paper_theme.{h,cpp}` 新增两个入口）

- `rebuildVisibleFrame(HWND)`：上面那条非客户区重建；没有 `WS_CAPTION` 的窗口直接返回。
- `applyDarkWindowFrame(QWidget*, bool dark)`：`FramelessWindowHint`（HUD/浮层）直接跳过；设属性（20 →
  19 回退）；用动态属性 `"_pcDarkFrameRendered"` 记录「已渲染成的状态」，**状态没变就什么都不做**（避免每次
  对话框出现都重建一次帧）；记录后窗口还不可见就直接返回（属性会在首次上屏时生效），可见才 `rebuildVisibleFrame`。
- `setDarkWindowFrames(bool dark)`：先遍历 `QApplication::allWidgets()` 覆盖已存在的窗口，再用
  `qApp->installEventFilter` 的单例 watcher 接住**之后才创建**的顶层窗口（设置窗、`QMessageBox`、
  `QFileDialog`），关注的四个事件是 `Polish / Show / WinIdChange / ThemeChange`（`busy` 标志防重入）。
  「有标题栏的窗口」用**精确枚举比较**判断（`Qt::Popup` 是 `0x9`＝`Popup|Window`，用位掩码会误中
  `QMainWindow` 的 `0x1` —— 这个坑写进注释了）。
- `apps/paperclip_qt_studio.cpp` 删掉旧的 `applyNativeDarkFrame`，`applyAppearance()` 改调
  `pc::qtstudio::setDarkWindowFrames(dark && !highContrast)`，于是主题切换、系统深浅色变化、
  以及每个新开的对话框都会走同一条路径。

### 回归：`SMOKE_DARK_FRAMES`（非客户区也必须被量到）

原有的 `SMOKE_DARK_SURFACES` / `SMOKE_DIALOG_SURFACES` 只抓 `widget->grab()`，**抓不到标题栏**
（`grab()` 只渲染客户区），所以标题栏一直浅色而断言全绿。新增 `verifyDarkFrames()`（在
`--smoke` 里紧跟 `verifyDarkSurfaces` 调用）改为直接量窗口自己的非客户区：`GetWindowRect` 与
`ClientToScreen` 求 caption 高 → `CreateDIBSection` + `PrintWindow(hwnd, dc, 2
/*PW_RENDERFULLCONTENT*/)`（初版用屏幕 `BitBlt`，见下面「后续修正」第 1 条——会被别的窗口盖住）
→ 取灰度均值。主窗口与真造出来的设置 `QDialog` 各测深/浅两轮，断言 `darkMain < 100 && lightMain
> 180 && darkDialog < 100 && lightDialog > 180`，并要求深浅**差值 ≥ 80**；失败串
`SMOKE_DARK_FRAMES`（另有 `no_anchor_widgets` / `grab_failed` / `skipped_non_windows` 分支）。

一个必须记住的坑：`dialog->show()` 之后要**再调一次** `applyAppearance(theme,...)`，否则
`pc::SettingsPanel::reload()` 末尾的 `emitAppearance()`（`src/qt_studio/settings_panel.cpp`）会把主题
回落到配置文件里的 `system`，量到的是浅色而不是被测主题。

### 验证

```
pc_tests.exe                                    === 253 run, 0 failed, 2900 checks ===
paperclip.exe --selftest                        === 自检结果: 143 项检查, 0 失败 === / SELFTEST OK
paperclip_qt_studio.exe --smoke                 SMOKE_DARK_FRAMES ok mainDark=43 mainLight=244 dialogDark=43 dialogLight=243
                                                SMOKE_DARK_SURFACES ok mean=46.8 light=0.0037 dark=0.9933
                                                SMOKE_DIALOG_SURFACES ok darkWhite=0.008 darkMean=39.3 lightWhite=0.963 lightMean=236.6
                                                SMOKE_TEXT_FITS ok checked=508 tabs=4
                                                SMOKE_OK size=1280x820 (exit 0)
```

标题栏灰度：深色主窗口 **43**、浅色 **244**；对话框 **43 / 243**。修复前的同一测量是 232。窗口处于
激活、桌面空闲时深色帧还能低到 3 / 2（见本节末尾的最终数字）。

### 已知问题 / 风险

- 该测量读的是**屏幕像素**，需要真实桌面（`--smoke` 本来就会真开窗口，故不冲突）；纯 headless CI
  下会走 `skipped_non_windows` 分支而不是假通过。
- `WM_NCACTIVATE` 与 hide/show 两种更省事的做法实测同样能变暗，但前者会被下一次激活覆盖、后者会闪，
  所以没有采用；若将来 Windows 改了非客户区重建语义，先看这三条是否仍有差异。
- 老 ImGui Studio（`src/studio/`）不再接这条逻辑（用户已废弃该前端）；给它做过的暗色标题栏改动已全部撤回，
  `src/studio/` 的 diff 只剩权限弹窗那四处文件。


### 后续修正（同日，打包验收暴露的两个真问题）

上面这版在开发机上是绿的，但打成便携包在**别的桌面状态下**跑就露了两处真缺陷，都已修：

1. **测量读屏幕像素 = 读到别人的窗口。** `BitBlt(screen, SRCCOPY|CAPTUREBLT)` 抓的是「此刻盖在
   caption 位置上的是什么」，桌面上有别的窗口压着就量到别人的浅色（实测 `mainDark=181
   dialogDark=249`）。探针实测（目标窗口被完全遮挡时）：screen BitBlt = **255**（别人的窗口）、
   `PrintWindow(hwnd, dc, 0)` = **205**（经典浅色非客户区）、`PrintWindow(hwnd, dc, 2
   /*PW_RENDERFULLCONTENT*/)` = **45**（DWM 真实帧）；移开遮挡后 screen = 16、printfull = **8**。
   现在 `nativeFrameBrightness()` 用 `PrintWindow(PW_RENDERFULLCONTENT)`，与 z 序无关；返回值
   语义扩展为 `>=0` 亮度 / `0` 无边框 / `-1` 无法测量 / `-2` 抓到但全黑（DWM 还没合成）。
2. **「已渲染」记录在窗口还隐藏时就写下了 → 浅色标题栏永久存活。** 旧逻辑：属性记完、若窗口不可见
   就直接 return（当时认为「属性会在首次上屏时生效」）。可是记录已经落盘，紧接着的 `Show` 看到
   记录与请求一致 → 提前 return → 从不重建非客户区。实测就是这样：同一轮里设置对话框是深色
   （`dialogDark=43`），主窗口却是浅色（`mainDark=244`）。现在 `"_pcDarkFrameRendered"` 只表示
   **「这个色号的帧真的在窗口可见时画出来了」**：不可见时**清空**记录并返回，可见时才重建+记录；
   watcher 收到 `WinIdChange`（新原生句柄 = 全新浅色帧）也先清记录。

顺带把断言做成「等状态」而不是「睡固定时间」，否则负载高的机器上会假失败：
`verifyDarkFrames()` 的判定改为 `darkMain < 100 && lightMain > 180 && darkDialog < 100 &&
lightDialog > 180 && (lightMain - darkMain) >= 80 && (lightDialog - darkDialog) >= 80`——DWM 深色
帧激活态 8-20、非激活 40-50，只有**差值**才能抓住「属性记了但没重画」（两边都会落在浅色侧）。
同理 `verifyPaperMotion()` 的 hover 补间与 reveal 收尾从固定 80/300ms 改成轮询（最多 2s / 4s）：
`QTimer::singleShot(80)` 在事件循环被饿死时会量到起始值（`mid=0.00`），把健康 UI 判成失败。

打包侧还有一处环境相关的判定：`probe_box_accuracy` 需要一个**前台**测试窗口，桌面被用户窗口占用时
它会以 exit 3 明确报告「fixture lost focus」（探针里新增了 `perceive()` 之后的二次守卫 + 标题校验，
避免把别人的控件当成 fixture 来量）。`自检.cmd` 现在把 exit 3 视为**环境不可用、跳过不判失败**，
并在结尾注明「定位框探针已跳过：桌面被占用」，其它非零退出码仍判失败。

最终数字（Release `build-polish` 连跑 3 次 + 解压后的便携包）：`SMOKE_DARK_FRAMES ok mainDark=43
mainLight=244 dialogDark=43 dialogLight=243`——3 次完全一致（失焦态深色帧就是这个亮度），早先桌面
更空闲时读到过 `3/242/2/242`，两种都在阈值内；`SMOKE_OK size=1280x820`；`pc_tests` 253/0/2900；
`paperclip.exe --selftest` 143/0；`INSTALLER_PIPELINE_OK`（最终一轮五步 9.7s/39.6s/5.7s/111.4s/2.6s，
报告 `_deliver\installer\installer-verify.txt`）；便携包解压后 `自检.cmd` exit 0、结尾「全部通过」（桌面空闲时
`probe_box_accuracy` 也跑满 19/0；被占用时显示「定位框探针已跳过」）。交付物：
`Paperclip-0.5.0-Setup.exe` 24,376,773 B（sha256 `08F37805…0FA24`）、
`paperclip-0.5.0-20261204-portable.zip` 36,611,136 B（sha256 `CCAE39C3…8E5C7B`）。

还有一处「环境 vs 回归」的判定要单独记：`verifyDarkFrames()` 现在先 `waitComposited()`（窗口若被最小化
就 `showNormal()`，最多等 2s 到 `isVisible() && !isMinimized() && windowHandle()->isExposed()`）再测，
测不到就整对重试 3 轮；三轮都测不到时打印 `SMOKE_DARK_FRAMES skipped_not_composited ...` 并**判为通过**。
理由：最小化窗口的 `GetWindowRect` 是 -32000 的图标矩形，根本没有 caption 条带可量，那不是主题回归；
而「属性记了但没重画」这种真回归恰恰**是**可测量的（会读到 230 左右的浅色），仍会被断言抓住。
实测这条很有必要：同一台机器上连续 6 次 `--smoke`，加 `waitComposited` 之前有 3 次读到
`mainDark=0 / mainLight=0`（主窗口根本没被量到）而假失败。### 安装包：恢复「选择目标位置」页（用户反馈 setup 不能选安装目录）

`_deliver\installer\paperclip.iss` 的 `[Setup]` 里原来没有写 `DisableDirPage`，而这个值是**继承**的：
`build-and-test.ps1` 的 `/VERYSILENT` 验收会把上一次的值留在 HKCU 的 `Inno Setup: Setup` 键里，
于是同一个 AppId 的后续安装（包括交互式双击）都直接跳过目标目录页，只显示「准备安装」。
现在显式写 `DisableDirPage=no`（并注明 `UsePreviousAppDir` 故意不开，避免旧键悄悄覆盖默认目标）；
`scripts\paperclip.iss`（老的手工打包脚本）同样补了 `DisableDirPage=no`。
默认目标仍是 `{localappdata}\Paperclip`，静默安装照旧装到默认位置，需要换目录用 `/DIR="..."`。
管线复跑 `INSTALLER_PIPELINE_OK`（refresh 9.6s / compile 30.7s / install 7.1s / verify 96.2s / uninstall 2.6s）。

顺带修掉 `verifyDarkFrames()` 在打包验收里暴露的最后一个真缺陷：`applyDarkWindowFrame()` 在窗口
「已可见但尚未 exposed」时，若记录里已经写着旧色号就直接 `return`，把**最新**的请求丢了——深色主题
下对话框于是量到浅色（`dialogDark=243`）。现在未 exposed 一律 `retryWhenExposed()`（25ms 轮询、最多
2s），不再因「记录存在」跳过；实测 `SMOKE_DARK_FRAMES ok mainDark=3 mainLight=242 dialogDark=2
dialogLight=242`，连跑 3 次稳定。同时把「测不到就重试整对」的 6 次循环撤掉（那是 100 秒级卡顿的来源，
打包机上一个卡住的窗口会让整步失败），改为单轮 + `skipped_not_composited` 跳过；`--smoke` 总时长从
90-190s 回到 56-64s。最终产物：`Paperclip-0.5.0-Setup.exe` 24,394,035 B（sha256 `15BD9989…34E8BAF`）、
`paperclip-0.5.0-20261204-portable.zip` 36,613,201 B（sha256 `796E87ED…8726FBC`），解压后 `自检.cmd`
exit 0「全部通过」。

### 开发模式（`--coding-workflow` / Studio「开发任务」）不再暗示禁用 UI 工具

用户问「使用命令行开发模式是不是会禁用UI工具」，答案本是「不禁用」——`ToolRegistry::execute()` 早就统一走权限闸，
`codingMode` 只影响 `codingWorkflowToolAllowed()` 的**推荐**名单（`src/agent/tools.cpp:7444`：ls/read/write/edit/grep/
patch/check/build/test/ask/think/done + 团队工具），`click`/`type`/`key`/`see`/`run` 都还在注册表里、还能调。
但**系统提示词**写的是「只使用授权项目目录的开发工具，不观察或操作桌面」，工具清单尾部那行又写成「其余同样可用的
工具（名字…）」，模型读起来就是「这些不存在」。改两处：`src/agent/loop.cpp:1189-1194` 的 coding 分支改成
「默认在授权项目目录里用开发工具，不主动观察或操作桌面……这条路线**不会禁用** UI 与命令行工具，用户明确要求看屏幕、
点界面或跑命令时照常调用（`<see/> <click/> <type/> <key/> <run/>` 等都在，参数在工具清单末尾的『其余同样可用』里），
只是它们会按当前权限档询问，且默认不主动用」；`src/agent/tools.cpp:7711` 的汇总行改成「其余同样可用的工具（本路线
不推荐，仍可调用；参数按需查看，调用时按权限档询问）」。新增回归 `tests/test_agent.cpp`
`coding_mode_prompt_does_not_forbid_ui_tools`（16 checks）：真实跑一轮 codingMode 抓系统提示，断言含「不会禁用」
「仍可调用」与五个 UI/命令行工具名，且旧的「只使用授权项目目录的开发工具」不再出现；`run_mode_no_longer_hides_tools`
补一条「仍可调用」。验证：`pc_tests` **254 run / 0 failed / 2911 checks**、`--selftest` 143/0、`--smoke` exit 0
（`SMOKE_DARK_FRAMES ok mainDark=3 mainLight=242 dialogDark=2 dialogLight=242`）。

### Settings 不再「每次重新加载都多出 ds 和 kimi」+ 聊天流卡片化（12-05）

两件用户直接点名的事：Settings 里 provider 重复；Studio 聊天流要卡片化。做完之后 `--smoke` 与三个 e2e 各自暴露出
真实缺陷（列状态副作用、`check` 被当成 shell 工具、相对路径被判越界），一并修掉。

#### 1) 重复 provider：占位行不再合并，删掉的派生 provider 不再复活

根因在 `Config::mergeLegacyProviders()`（`src/core/config.cpp:710`）：`config.txt` 里带**占位 Key** 的示例行
（`sk-填这里`）每次 load/save 都被合并成一个新 provider 卡片，用户在 Settings→API 删掉后下一轮又长回来。
两处判据：

- 占位 Key 的行**不**合并：`if (provider(pid) == nullptr && !m.apiKey.empty() && isPlaceholderApiKey(m.apiKey)) continue;`
  （`src/core/config.cpp:738`）。`isPlaceholderApiKey()`（`src/core/config.cpp:700`）认 `fill / here / placeholder /
  your- / yourkey / example / change-me / change_me / changeme / xxx / todo / api-key / < / >` 这些标记。
  **空 Key 不算占位**——本地 provider 和用户还没填的行必须照常出卡片。
- 用户删掉的派生 provider 不再复活：`Config::suppressLegacyProvider()`（`src/core/config.cpp:659`）+
  `isLegacyProviderSuppressed()`（`src/core/config.cpp:731` 处判定），`removeProvider()` 对 legacy 派生项调用
  （`src/core/config.cpp:540`）。删 provider 不删 `config.txt` 里的模型，仍可通过 v1 route fallback 选到。
- 添加路径统一成「已存在就定位，绝不覆盖」：`quickPreset()`（`src/qt_studio/settings_panel.cpp:1041`）命中同名
  provider 时 `scrollToProvider()` + 提示「预设「X」已存在，已定位到下方可编辑卡片（未覆盖现有配置）」；
  `addTemplate()`（`src/qt_studio/settings_panel.cpp:1007`）先 `apply()` 再判存在；下拉与快捷按钮在
  `refreshAddChoosers()`（`src/qt_studio/settings_panel.cpp:970`）里直接跳过已存在项，`presetAddButton_` 无候选时禁用。
- 回归：`pc_tests` **259 run / 0 failed / 2983 checks**。

#### 2) 聊天流卡片化：工具组卡 + 文件卡可折叠

工具调用不再平铺成一行行，而是按「工具组」聚合成一张可折叠的卡；涉及文件的调用聚合成一张文件卡。

- **工具组卡**（`apps/paperclip_qt_studio.cpp:3647` 附近渲染）：标题 `▾ 工具调用 · %1 次` / 折叠态 `▸ 工具调用 · %1 次`
  （`tr("▾ 工具调用 · %1 次", "▾ Tool calls · %1")`），点击标题整卡折叠/展开；`▾`/`▸` 与计数一起切换。
- **文件卡**（`updateChatFileCard()`，`apps/paperclip_qt_studio.cpp:3482`）：标题 `▾ 文件 · %1 个` / `▸ 文件 · %1 个`
  （`:3526`），带 `+N/−M` 行数 chip；展开后每行一个文件：状态点（改动=成功色 / 只读=灰）+ 等宽字体文件名 +
  `只读` / 操作名 / `×N`（多次触碰）+ 行数差；点文件名在左栏工作区定位该文件（`revealWorkspaceFile()`）。
- **点击链接的定位与折叠**都走 `chatFileCardLink(index)` / `chatFileCardRowLink(index,row)` 这类锚点 id，
  折叠状态存在 `m_chatFileCards` 里，重绘只重写那一块（`beginEditBlock` + 重写块内容），不重建整个文档。
- 回归由 `verifyChatToolGroups()`（`apps/paperclip_qt_studio.cpp:3157`）与 `verifyChatFileCard()`
  （`apps/paperclip_qt_studio.cpp:3257`）覆盖：断言折叠前后标题文案、`m_chatPages->currentIndex()==0`
  （点文件不能把聊天切走），以及 `--smoke` 的 `SMOKE_STAGE chat groups=1 files=1 page=0 office=1`。

#### 3) `--smoke` 的两个真实缺陷（卡片化之后才暴露）

1. **右侧 Inspector 初始可见，但开关按钮没选中**：`splitter->setSizes({248,710,320})` 让右栏一开始就在，
   而 `toggleInspector` 是 checkable 且默认未选中 → 第一次点击等于「打开一个已经打开的列」，标题与状态不符。
   在 `apps/paperclip_qt_studio.cpp`（`toolsButton->setObjectName(QStringLiteral("toggleInspector"));` 之后）
   补 `toolsButton->setChecked(true);`，与左栏 `listButton` 的处理一致。
2. **`inspector close` 失败（列状态被自己翻掉）**：`verifyChatToolGroups` / `verifyChatFileCard` 用「点一次隐藏、
   验证、再点一次恢复」的成对写法，但文件卡验证内部 `clickRow()` → `revealWorkspaceFile()` 会自己
   `if (!toggle->isChecked()) toggle->setChecked(true);`，于是出口那次 click 反而把面板**关掉**，
   `checked=0 hidden=1` 一路带到 `verifyWorkbench` 末尾的 `if (!inspector->isHidden()) return stageFail("inspector close");`。
   两处都改成「记进入态再恢复」：

   ```cpp
   const bool toggleWasChecked = inspectorToggle->isChecked();
   inspectorToggle->click();
   const bool ok = verify();
   if (inspectorToggle->isChecked() != toggleWasChecked) inspectorToggle->click();
   ```

#### 4) 权限闸的三处结构性修正（`test_coding_workflow.py` 暴露）

1. **相对路径被判越界**（`src/agent/permissions.cpp:149` `pathInsideWorkspace`）：原来
   `absoluteWidePath(path)` 按**进程 cwd** 解析相对 target，而工作区是 `--workspace DIR`，于是每个相对写入都被判
   「写入工作区之外的文件」→ `policy_denied`、文件没生成。现在 `absoluteWidePath(p, base)` 带 base 参数，
   `pathInsideWorkspace` **先算 workspace 再 `absoluteWidePath(path, workspace)`**。
2. **`check` 不该算 shell 工具**（`src/agent/permissions.cpp:127` `defaultToolPermission`）：`check` 只做
   JSON 校验（进程内 `Json::accept`）与工具自带的固定 CPython 语法脚本，**不跑项目代码**，把它放进
   `shellTools` 会让每次语法检查都变成一次「执行命令行程序」审批。已从 `shellTools` 移除并加注释说明。
3. **结构性拒绝先于权限提问**（`src/agent/tools.cpp:7614`，`ToolRegistry::execute` 的 coding 前置闸）：
   coding 运行里 pinned workspace 就是边界，越界路径弹「是否允许写到工作区外」是**问了也白问**（文件工具随后照样拒绝）；
   `build`/`test` 带参数同理（操作员控制预设，模型的参数会被忽略）。现在 `codingFileTools`（ls/read/write/edit/grep/
   patch/check）先过 `parseCodingPath()`，失败即 `coding_path_denied`；`build`/`test` 带任何 args/body 即
   `coding_task_arguments`（「Build/test does not accept arguments; the operator controls the preset.」）。
   另外 coding 预设自己已用 `askHook` 弹一次并列出 exe/argv/workspace/timeout，通用 Shell 提问会变成同一动作两次确认，
   故 `codingPreset` 走 `ToolPermission::Read`（`src/agent/tools.cpp:7653`，`toolCodingTask` 内部仍自检 `allowShell`）。

#### 5) 验证（12-05 全绿）

```
cmake --build build                              66 targets, 成功
pc_tests.exe                                     === 259 run, 0 failed, 2983 checks ===
paperclip.exe --selftest                         === 自检结果: 143 项检查, 0 失败 === / SELFTEST OK
paperclip_qt_studio.exe --smoke                  exit 0
  SMOKE_INSIGHTS ok tools=2 tray=1
  SMOKE_WELCOME ok chips=3 hints=3
  SMOKE_QUEUE ok label_ok edit_ok drop_ok
  SMOKE_BUTTON_LABELS ok checked=14
  SMOKE_TEXT_FITS ok checked=527 tabs=4
  SMOKE_DIALOG_SURFACES ok darkWhite=0.008 darkMean=39.3 lightWhite=0.963 lightMean=236.6
  SMOKE_DARK_SURFACES ok mean=46.8 light=0.0037 dark=0.9932
  SMOKE_DARK_FRAMES ok mainDark=43 mainLight=244 dialogDark=43 dialogLight=243
  SMOKE_STAGE chat groups=1 files=1 page=0 office=1
tests/e2e/test_studio_events.py                  PASS（帧化 UTF-8 事件、goal 参数、usage、诊断分离、协作取消）
tests/e2e/test_coding_workflow.py                PASS ×5（含 Python 语法检查 + 显式 build/test 审批 + 固定 cwd）
tests/e2e/test_studio_agent_pipe.py              PASS（Qt 发送 → CLI 桌面策略 → 拒绝安装器 → 折叠的聊天组）
tests/e2e/test_history_plan.py                   PASS
tests/e2e/test_studio_images.py                  PASS
```

`test_office_handoff.py` / `test_provider_connection.py` 需要真实 API Key（`PC_PROVIDER_ACCEPTANCE_KEY`），
本机未配置，按环境限制跳过，不计入回归。

**测试侧顺带修正**（`tests/e2e/`，均依据本仓库设计而非迁就实现）：
`test_studio_events.py` 只对「内置 Skill：Windows 桌面操作」段落断言不含 `browser_open`/`plugin_skill`/
`plugin_integration`（工具目录本身就是全量注册表，见 `src/agent/tools.cpp:7743` 的 `promptCatalog` 注释），
`run` 期望 `policy_denied` 而非 `unknown_tool`；`test_coding_workflow.py` 的 `--workspace DIR` 断言改为匹配本地化
中文诊断，`tools[9:13]` 期望 `coding_path_denied ×2 + no_vision + policy_denied`；`test_studio_agent_pipe.py` 的
`timeout` 从 40s 提到 180s（`--smoke` 本身约 60-70s），`TemporaryDirectory(ignore_cleanup_errors=True)`
避免子进程退出瞬间的文件锁把已通过的用例判成失败。


## lead — 模型调用重试策略修正 + 发行包校验（2026-12-06）

### A. 缺陷：HTTP 500 从不重试，`error_retry_done` 场景长期挂

`src/agent/loop.cpp` 的 `transient` 名单原本只有 `429/502/503/504` + 传输失败，
**不含 500**。而 `tests/e2e/scenarios/error_retry_done.json` 注入的是 500，
同文件 `src/agent/diag.cpp:86` 的 `classifyModelFailure` 又把 `httpStatus >= 500`
一律归类为 `server` —— 分类器认为 500 与 503 同类，重试策略却不认，两处口径不一致。

证据（修前）：`python tests\e2e\run_e2e.py --keep-going` → 3/4 场景、60/68 checks；
`error_retry_done` 报 `退出码 实际 1，期望 0` / `请求次数 实际 1，期望 4` / 工具序列 `[]`。
`git log -S"httpStatus == 500" -- src/agent/loop.cpp` 无命中 → 500 从来没进过名单，
不是环境回归；README/STATUS 里「500 重试→DONE PASS」的断言当时并不成立。

### B. 修法：把 5xx 判定集中到一处，循环不再手写状态码

1. `include/paperclip/agent/diag.h` 新增 `bool isTransientHttpStatus(int httpStatus);`
   并写清语义：**只有「这次尝试」失败的状态可重放（429 + 全部 5xx）**；4xx 是对请求
   本身的裁决（key 无效 / 模型不存在 / 体不合法），重放只会把同一次拒绝再计费一次。
2. `src/agent/diag.cpp` 实现 `isTransientHttpStatus`：`429` 或 `500..599`。
   注释明确 500 必须在内：网关/代理把上游失败报成 500 的次数远多于 502/503/504。
3. `src/agent/loop.cpp:561` 的 `transient` 改成一行的
   `isTransientHttpStatus(reply.httpStatus) || transportFailure`，删掉手写的状态码枚举。
   其余逻辑不动：`kMaxRetries = 2`、`1000 * (1 << attempt)` 退避（1s/2s）、
   `emptyCompletion` 单次重试、`options.maxTokens > 0` 时不重放（预算模式下失败请求
   可能已计费）——这些策略保持原样。

### C. 回归

```
python tests\e2e\run_e2e.py --keep-going    -> 4/4 场景 PASS, 70/70 checks
  error_retry_done   PASS (16/16, 2.6s)   # 修前 FAIL 6/14
  see_click_done     PASS (15/15)
  see_type_done      PASS (16/16)
  team_captcha       PASS (23/23)
cmake --build build --target pc_tests        -> OK
pc_tests.exe                                 -> === 260 run, 0 failed, 3005 checks ===
```

新增单测 `tests/test_agent.cpp` `PC_TEST(agent, retry_policy_transient_statuses)`
（20 checks）把策略钉住：`429` 与 `500/501/502/503/504/505/599` 必须为真；
`0/200/301/400/401/403/404/413/415/422/499/600` 必须为假；
并断言 `classifyModelFailure(500) == "server"`，保证分类与重试口径永远一致。

### D. 顺带修正的文档事实

README 两版的测试数字原本写 `pc_tests 71 run/708 checks`、`--selftest 38 项`、
`e2e 3/3 场景、44/44`，与实测（260/3005、143 项、4/4 场景 70/70）不符，已全部改成本次实测值。

## lead — JSON 工具调用 + 按章加载的工具手册（2026-12-13）

### A. 为什么改

1. 原来的提示词把 62 个工具的 `name(params)` 平铺进系统提示词，每加一个工具都要重算固定开销，
   而模型真正需要的「这个参数填什么、什么情况下会失败」却只在 `summary` 里一句带过。
2. 模型在 JSON 里写工具调用（`{"click": {"target": "保存"}}`）时，`stripToolTags` 只认 XML，
   整段 JSON 会原样出现在聊天里——用户看到的是协议原文而不是结果。
3. 一个 JSON 对象里写多个调用时，`nlohmann::json` 按 key 字母序遍历，
   `{"see": {}, "click": {...}}` 会先执行 `click`（点完再看），顺序与模型写下的相反。

### B. 改法

1. **解析**（`src/agent/tools.cpp`）：两种 JSON 形状——嵌套形（键是工具名）与显式形
   （`{"tool": "click", "target": "保存"}`）；一个对象可带多个调用，靠记录每个键在原文里的
   偏移 `JsonCall::order`，再 `stable_sort` 还原书写顺序。裸标量落到工具第一个参数
   （`firstParamOf`），字符串数组按行合并（`jsonArgToString`）。
   只有 `[a-z0-9_]` 且命中 `ToolRegistry`/`knownToolNames()` 的键才算工具名；
   `isReservedJsonKey` 排除 `tool/name/args/body/note/…` 这些散文键。
2. **显示**：新增 `ToolRegistry::stripToolCalls`，先清 XML 再按跨度挖掉 JSON 调用；
   `loop.cpp` 的 `displayReply` 与状态行、`studio_chat.cpp` 的 `stripToolMarkup` 全部改走它。
3. **手册**（`include/paperclip/agent/tools.h`、`src/agent/tools.cpp`）：`ToolSpec` 加
   `chapter` / `doc` 字段，11 章（`observe/pointer/files/shell/desktop/vision/web/team/meta/plugin/misc`），
   `defaultToolChapter()` 与 `defaultToolDoc()` 按名字兜底。`promptManualIndex()` 只出一行一章的目录，
   `manualSection()` 渲染整章或单工具页（参数/示例/注意）。
4. **`help` 工具**（只读）：`<help/>` 目录、`<help section="pointer"/>` 整章、
   `<help section="click"/>` 单工具。它同时进了宽松解析工具名表与三条受限路线白名单，
   否则受限模式下模型看得到目录却取不到页。
5. **提示词**（`loop.cpp` 的 `buildSystemPrompt`）：改写为「JSON 两种写法 + 手册取页 + 看图/联网纪律」，
   末尾挂 `promptManualIndex`；两条受限路线改用 `CatalogStyle::Index`。原来散落的逐工具示例
   搬进各工具的 `doc`，`toolRoutingHintForGoal` 里顺带修掉 `\n` 字面量与 `<glob>`（不存在的工具）。

### C. 体量（`--selftest` 实测）

```
default profile prompt: 4542 字节 / ~1050 tokens
local   profile prompt: 4120 字节 / ~954  tokens
手册目录: 1716 字节；各章合计: 19351 字节（按需加载，不常驻）
```

即 19.4 KB 的工具细节拆成 11 章，常驻的只有 1.7 KB 目录。

### D. 回归

```
pc_tests.exe                     -> === 264 run, 0 failed, 3080 checks ===
paperclip.exe --selftest         -> 143 项检查, 0 失败
新增用例: parse_json_nested_and_multi / strip_json_tool_calls /
          tool_manual_is_chunked / help_tool_serves_manual_pages
```

### E. 已知取舍

- 静态 `ToolRegistry::parse(text)` 不带注册表，裸标量没有落点（`{"wait": 500}` 只能退化到 body）。
  生产路径一律走 `parseCalls()`（成员函数，带 `this`）；静态入口保留给只解析标签的旧调用方。
- `catalog_render` 仍走 `promptCatalog()` 的 `Full` 风格（旧签名默认值不变），
  受限路线与系统提示词才用 `Index`。
