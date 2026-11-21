# Paperclip 本地视觉引擎（Local Vision Engine）设计

> 目标：不依赖云端多模态"猜坐标"，在本地把「自然语言目标」变成「精确元素 + 可验证动作」。
> 全部本地计算、无网络依赖、单次感知 1080p 约 100–300ms（quick 模式 7ms）。

## 1. 为什么需要本地视觉引擎

v1 的做法：截图发给多模态模型 → 模型输出 `(x, y)` → SendInput 点击。
问题：

| 问题 | 后果 |
|---|---|
| 模型看不到精确像素坐标（图像被缩放、有 token 限制） | 点击位置靠猜，偏移几十像素很常见 |
| 每次点击都要一次网络往返 + 图片上传 | 单步 2–5 秒，跑 60 步就是几分钟 |
| 无法确认动作是否生效 | 失败后盲目重试，越点越乱 |
| 无法做高频串行任务 | 玩游戏/连续操作完全不可行 |

v2 的答案：**本地感知给元素、模型给意图**。
模型只需要说"点击保存按钮"，本地引擎负责找出"保存按钮"到底在哪、用最可靠的方式点它、并验证结果。

## 2. 感知流水线（`VisionEngine::perceive`）

```
ScreenCapture (DXGI Desktop Duplication / GDI fallback)     ~1-14ms
   │  BGRA8 frame + screenOrigin + cursor
   ▼
Snapshot 元数据（前台窗口标题/进程/矩形、光标）                <1ms
   │
   ├─→ UIA 元素树（IUIAutomation）                         ~50-230ms
   │     源 1：可访问性树，权威 bounds + Name + Invoke pattern
   ├─→ Win32 子窗口枚举（EnumChildWindows）                  <1ms
   │     源 2：经典控件（Button/Edit/Static/ListBox…）精确矩形+标题
   ├─→ OCR（Windows.Media.Ocr，native in-process）          ~190ms
   │     源 3：前台窗口裁剪 + 2x 放大 → 文本行/词 + 词框 → 坐标还原
   └─→ 自研 CV（矩形检测 / SWT 文本行）                      ~80-100ms
         源 4：像素层，补 UIA/OCR 都覆盖不到的自绘 UI/游戏
   ▼
合并去重（IoU>0.6 的 CV 元素丢弃、OCR 行与 UIA 重叠时 UIA 优先）
   ▼
坐标归一化（全部换算到帧内坐标，reindex 生成 screenBounds 与稳定 id）
   ▼
Snapshot { frame, elements[], ocrLines[], cursor, foreground…, timings }
```

### 2.1 采集层（`vision/capture.h` / `src/vision/capture_dxgi.cpp`）

- **DXGI Desktop Duplication**：GPU 上直接拿桌面纹理，`AcquireNextFrame` 增量帧，静止画面零拷贝复用上一帧（0.1ms）；有变化时 `CopyResource → staging → CPU BGRA`（1080p ~8-14ms）。
- **光标合成**：Desktop Duplication 不含光标，用 `GetCursorInfo + DrawIconEx` 手工 alpha 混合（模型和 CV 都需要看到光标）。
- **GDI 兜底**：`BitBlt` 到 DIB。用于非 WDDM 环境、首帧、以及 UAC/安全桌面切换后的恢复。
- **区域采集**：`grabRegion` 供游戏/串行任务只抓变化区域。

### 2.2 元素源（优先级与用途）

| 源 | 精度 | 速度 | 适用 | 能力 |
|---|---|---|---|---|
| UIA (`ElementSource::Uia`) | 像素级（DPI aware） | 慢 | 现代 UI/浏览器/Electron | Invoke/Value/Toggle/Select/Scroll/Text，**完全不需要坐标** |
| Win32 (`ElementSource::Win32`) | 像素级 | <1ms | 经典 Win32 程序、游戏启动器 | 精确 rect + 标题 + 控件类 → 可靠坐标点击 |
| OCR (`ElementSource::Ocr`) | 文本行框 | ~190ms | 自绘 UI、图片文字、游戏 HUD | 文本可读 → 按文字 grounding |
| CV (`ElementSource::Cv`) | 几何框 | ~80ms | 无文本的图标/按钮/面板 | 按形状/位置/外观 grounding |
| Memory (`ElementSource::Memory`) | 历史记录 | 查询级 | 重复任务 | 历史成功元素直接高置信度 |

**设计要点**：四个源互相补位而不是互斥。UIA 挂了就靠 Win32+OCR；OCR 不认识图标就靠 CV；
三者都不确定时 resolver 用历史记忆和外观哈希兜底。引擎初始化时对 UIA 做一次**校准**，
如果前台窗口刷新 >700ms 就自动降级（避免拖慢每一步），并把降级信息写进日志与 stats。

### 2.3 自研 CV 层（`vision/cv.h`，无 OpenCV 依赖）

全部为手写实现，SSE2 基线指令集 + 标量回退，1080p 单遍控制在 20ms 内：

| 类别 | 函数 | 用途 |
|---|---|---|
| 基础 | `Integral`、`otsuThreshold`、`thresholdAdaptive`、`boxBlur`、`gaussianBlur`、`medianBlur`、`dilate/erode` | 预处理、二值化、去噪 |
| 边缘 | `sobel`、`gradientMagnitude`、`canny`、`edgeOrientationEnergy` | 轮廓、边框检测 |
| 结构 | `connectedComponents`、`labelComponents`、`groupIntoRows/Columns` | 连通域聚类、文本行/列表行分组 |
| 检测 | `detectRectangles`（线段组合 + 预算保护）、`detectTextLines`（SWT 笔画宽度变换） | 按钮/卡片/输入框、文字行定位 |
| 匹配 | `matchTemplate`（粗到精 NCC + NMS）、`regionSimilarity`、`regionHash`、`hammingSimilarity` | 模板复用、记忆外观、录制回放检查点 |
| 变化 | `frameDiff`、`changedRatio`、`DiffResult::significant` | 动作验证、游戏帧差 |
| 辅助 | `areaDownscale`、`cleanBinary`、`dominantColor`、`isFlatRegion`、`saliencyMap` | OCR 预处理、平坦区判定、显著性 |

`detectRectangles` 的工程细节（来自真实桌面调优）：
- 硬预算：线段 ≤1500、配对 ≤26 万、每帧统计 ≤800、墙钟 ≤14ms，超限截断（真实桌面文本密集时线段会暴涨）。
- 线段按长度降序配对（真实容器/面板优先于文字碎片）。
- >1.5M 像素先 1/2 降采样检测再坐标×2，误差 ±2px（不影响点击）。
- 边缘阈值 Otsu 夹紧到 [20,48]，否则浅色 1px 边框（`#D0D0D4` on `#F3F3F3`）会漏检。

### 2.4 OCR 层（`vision/ocr.h` / `src/vision/ocr_win.cpp`）

- **原生优先**：`Windows.Media.Ocr` 通过**手写 WinRT ABI** 在 MinGW GCC 进程内调用
  （`RoGetActivationFactory` + IInspectable vtable + `IAsyncOperation<T>` 手写完成回调），
  不依赖 C++/WinRT、不需要 Windows SDK。系统语言 `zh-Hans-CN`，中文/英文混排可用。
- **坐标还原**：识别前把前台窗口裁出来并 **2x 放大**（Windows OCR 对 12px 以下字形准确率骤降），
  识别后按缩放比例 + 裁剪偏移还原到全帧坐标。
- **后端回退链**：`winrt-native` → `powershell` 常驻 worker（同一 WinRT 引擎，JSON-lines 协议）→ `none`。
  通过 `PC_OCR_BACKEND=native|powershell|none` 可强制，便于排障与压测。
- 线程安全：同一引擎对象被多线程调用时内部加锁（WinRT 引擎不保证线程安全）。

## 3. Grounding（`vision/resolver.h` / `src/vision/resolver.cpp`）

把查询（"保存按钮"、"用户名输入框"、"设置"）映射成排序候选。**纯本地、确定性、可单测**。

### 3.1 打分项（`ResolverWeights` 可调）

| 特征 | 权重 | 说明 |
|---|---|---|
| text | 0.55 | `textSimilarity(query, text/value/automationId/helpText)` 取最大 |
| role | 0.12 | 查询里的角色词（按钮/输入框/复选框…）→ 匹配 1.0，兼容角色 0.6 |
| source | 0.08 | Uia 1.0 / Win32 0.9 / Memory 0.85 / Ocr 0.8 / Cv 0.55 |
| clickable | 0.06 | 可点击/可输入偏好 |
| size | 0.05 | 合理点击目标大小；大容器/碎片降权 |
| position | 0.05 | ROI 限制、nearPoint 距离衰减 |
| foreground | 0.04 | 是否在前台窗口内 |
| enabled | 0.03 | 禁用元素降权 |
| memory | 0.12 | 历史命中的成功率先验 |
| appearance | 0.05 | 与记忆外观哈希的汉明相似度 |

`textSimilarity` 的关键实现：
1. `normalizeForMatch`：全角→半角、大小写、空白压缩、**去掉 CJK 字符之间的空格**（OCR 常输出"设 置"，必须能与"设置"匹配）；
2. 完全相等 1.0 / 互相包含 0.85 / token 交集 0.6-0.8 / CJK bigram Jaccard / Levenshtein 归一化兜底。

### 3.2 输出

```cpp
GroundResult {
  bool found;              // best.score >= minScore && margin >= 0.06
  float confidence;        // 0.7*best + 0.3*min(1, margin*3)
  Candidate best;          // element{id,role,text,bounds,screenBounds,caps} + score + reason
  vector<Candidate> candidates;   // 有序，含每项分数贡献 boosts 与人读 reason
  string explanation;      // "最佳候选 #6 按钮'保存'，score 1.00，第二名 …"
}
```

实测（benchmark 窗口）：`保存`→1.00、`保存按钮`→0.95、`取消按钮`→0.86、`设置`→0.95、
`用户名输入框`→0.79、`密码`→0.88，全部命中正确控件。

## 4. 动作与验证（`vision/engine.h` + `vision/verifier.h`）

### 4.1 动作优先级（可靠性从高到低）

1. **UIA pattern**：`Invoke / SetValue / Toggle / Select / Scroll / Focus` —— 不需要坐标，不会点偏。
2. **精确坐标点击**：元素 `screenBounds` 中心 + `mouseClickSmooth`（8–12 点缓动移动再点击，抗抖动、游戏友好）。
3. **键盘路径**：先 focus（pattern 或点击）→ `ctrl+a`/`delete` 清空 → Unicode 逐字符输入。

dry-run（`platform::InputGuard::setDryRun(true)`）下只记录不注入，用于测试与演示。

### 4.2 动作后验证

每次 UI 动作后自动 `perceiveQuick()` + `Verifier::verify(before, after, expectation)`：

| 证据 | 实现 |
|---|---|
| 像素 | `cv::frameDiff` 在目标元素区域 ±6px 上算变化率与变化区域 |
| 元素状态 | 按 automationId→text+role→IoU 匹配元素，比较消失/value/checked/selected/bounds |
| 窗口 | 前台窗口标题/进程是否变化 |
| 文本 | 输入后读回 value/OCR 文本包含预期内容 |

判定：`Success / Changed / NoChange / Failed / Ambiguous` + 中文 summary。
失败 → 自动尝试次优候选（最多 3 个），并把失败反馈写入记忆。

## 5. 记忆与学习（`vision/memory.h`）

SQLite（`UserData/paperclip.db`）：

- `grounding(app_context, query, element_text, automation_id, role, rel_bounds, appearance_hash, successes, failures, last_used)`：
  同一 app + 同一查询的历史成功元素；查询时按拉普拉斯平滑成功率排序，作为 resolver 的 `memory` 特征。
- `macros(name, app_context, duration, created, json)`：录制的输入序列（串行任务/游戏例行）。
- `macro_outcomes`：回放结果，用于策略选择。

反馈来源：动作验证成功/失败、agent 的 `<learn>` 工具、回放结果。
效果：重复任务第二次开始，grounding 直接命中历史元素（score 提升、前 1 候选更稳）。

## 6. 串行任务 / 游戏模式

- **视觉循环**：`VisionEngine::runVisionLoop(region, fps, maxFrames, tick)` —— 只采集变化区域，
  以指定帧率把 `Frame` 交给回调做状态机决策（`quick` 感知 7ms，可跑 30–60fps）。
- **录制/回放**：`Recorder` 轮询采样光标/按键（不装低层钩子，避免拖慢系统），
  `MacroPlayer` 按时间轴回放，支持速度倍率、检查点（区域 dHash 比对）、用户输入打断、紧急停止。
- 已知局限：输入法中文输入、滚轮事件无法从轮询中可靠重建（已在 `recorder.cpp` 注释与 STATUS 记录）。

## 7. 性能与调优

| 场景 | 目标 | 实测 |
|---|---|---|
| quick 感知（采集+UIA） | <40ms | 7ms（UIA 降级时） |
| 全量感知（1080p） | <300ms | 285ms（capture 14 / cv 83 / ocr 187） |
| 区域视觉循环 | 30–60fps | 采集 0.1–1ms/帧 |
| grounding 排序 | <15ms（2000 元素） | ~2ms（10–250 元素） |

调优入口：
- `Public/config.json` → `vision.{uia,ocr,cv,shot_width,ocr_max_width,capture_fps}`；
- `VisionConfig` 里 `ocrOnDemand`（只在需要时初始化 OCR）、`workerThreads`；
- `ResolverWeights` 可通过 Studio 面板/配置文件调整（不同 app 可保存不同权重）。

## 7.1 自排除（工具自身窗口）

截屏类工具（Studio）会把自己也画进画面里。`VisionEngine::setSelfExcludedHwnd(hwnd)` 让感知
"看穿自己"：当前台是自身窗口时，改用上一次真实应用前台窗口作为 `snapshot.foreground*`，
并把该 HWND 传给 UIA（`UiaOptions.targetHwnd`），因此元素表 / grounding / OCR 裁剪都针对真实应用。
调用时会清空 UIA 缓存并强制重扫一次。

## 8. 扩展点

1. **新元素源**：实现一个函数把任意感知结果转成 `vector<Element>` 后在 `engine.cpp` 合并即可（例：DWM 缩略图、UIA TextPattern 全文、Chrome DevTools a11y）。
2. **新 CV 算子**：`cv.h` 加声明 + 新建 `src/vision/cv_xxx.cpp`（CMake glob 自动拾取），probe 里加对拍照与断言。
3. **新工具**：`ToolRegistry::registerBuiltins` 里加 `ToolSpec`（handler 内用 `ctx.vision`），系统提示词目录自动更新。
4. **本地小模型**：`Resolver::appearance` 可换成本地视觉嵌入相似度（例如 SigLIP/CLIP ONNX），
   接口不变：给 `Element.appearanceHash` 填入 embedding 的量化结果即可。
