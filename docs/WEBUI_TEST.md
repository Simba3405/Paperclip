# Paperclip 视觉端到端测试页（WEBUI_TEST）

一个**单文件、纯本地、无外部 URL/CDN** 的测试目标网页：用来验证
**UI 自动化（UIA）+ 本地 OCR + 本地视觉模型（Qwen2.5-VL）+ 验证码链路**。

- 页面：[`tests/webui/index.html`](../tests/webui/index.html)
- 服务脚本：[`tests/webui/serve.ps1`](../tests/webui/serve.ps1)

---

## 1. 怎么起服务 / 打开 / 停止

```powershell
# 起服务 + 自动用 Edge 打开（端口被占用时自动在 8765-8770 换）
.\tests\webui\serve.ps1

# 只起服务，手动打开 URL（CI / 无桌面环境）
.\tests\webui\serve.ps1 -NoBrowser

# 指定端口
.\tests\webui\serve.ps1 -Port 8766

# 停止本脚本上次启动的服务（pid 记录在 UserData/webui_server.pid）
.\tests\webui\serve.ps1 -Stop
```

默认地址：**http://127.0.0.1:8765/**（页面顶部会显示当前实际 URL）。

服务就是 `python -m http.server <port> --bind 127.0.0.1 --directory tests/webui`，
纯静态、不联网。直接双击 `index.html` 也能用，但推荐走 HTTP（更接近真实 Web UI，UIA 结构一致）。

---

## 2. 页面结构 & 可被 UIA 定位的元素

所有可交互元素都带 `aria-label` / `alt` / `role`，UIA（Chromium/Edge 无障碍树）实测可直接按名字定位：

| 元素 | UIA Name（按此查找） | 控件类型 | 说明 |
|---|---|---|---|
| 用户名输入框 | `用户名` | Edit | 非空校验 |
| 密码输入框 | `密码` | Edit（Password） | 非空校验 |
| 验证码输入框 | `验证码输入框` | Edit | 4 位字母数字 |
| 验证码图片 | **`验证码图片`** | **Image** | `<img alt="验证码图片" aria-label="验证码图片">`，canvas 绘制后 toDataURL 塞入；**正确答案只存在 JS 内存，不在 DOM 文本里** |
| 换一张按钮 | `换验证码` | Button | 重新生成验证码 |
| 登录按钮 | `登录` | Button | 成功后显示"登录成功"横幅，并写 `#state` JSON |
| 保存按钮 | `保存` | Button | `#state.saved += 1` |
| 取消按钮 | `取消` | Button | `#state.canceled += 1` |
| 图形区域 | `图形区域` | Image（canvas `role="img"`） | 红圆 + 蓝方块 + 黄三角 + 中文"图形测试" |
| 订单文本 | `订单号：P20261117-8842，金额：¥1,268.00` | Text | OCR 题 |
| 状态 JSON | `页面状态 JSON`（`<pre id="state">`） | Text | 单行 JSON，自动化断言用 |

**页面状态** `#state`（每次交互后自动更新，单行 JSON）：

```json
{"ok":false,"reason":"init","user":"","saved":0,"canceled":0,"loginAttempts":0,"captchaChanged":1}
```

登录成功时 `ok=true, reason="登录成功"`；失败时 `ok=false, reason` 为 `"验证码错误"` / `"请填写用户名"` / `"请填写密码"` / `"请填写验证码"`。

### UIA 探测实测（本机 Edge，`paperclip_inspect --query "验证码图片"`，Edge 在前台时）

```
foreground: "Paperclip 视觉测试页 - 用户配置 1 - Microsoft Edge" (msedge.exe)
-- grounding "验证码图片" found=1 confidence=0.62 --
  0.775  [  51] uia                  image      验证码图片                (668,433 161x57)
         reason: 文本精确匹配'验证码图片'(0.55) + UIA来源(0.08) + 尺寸适中(0.05)
```

用 .NET UIAutomation 直接按 HWND 查（不依赖前台）也能拿到全部元素：

```
验证码图片   ctrl=Image   bounds=(668,433 161x57)   offscreen=False
图形区域     ctrl=Image   bounds=(440,750 478x258)  offscreen=False
换验证码     ctrl=Button  bounds=(845,454 84x41)    offscreen=False
保存         ctrl=Button  bounds=(976,334 69x41)    offscreen=False
取消         ctrl=Button  bounds=(1054,334 69x41)   offscreen=False
验证码输入框 ctrl=Edit    bounds=(429,456 223x39)   offscreen=False
```

> 注意：`paperclip_inspect` 扫描的是**前台窗口**。如果你的桌面上还有其它程序抢焦点
> （本机有 Studio / DSH 在跑），先激活 Edge 再跑；共享桌面自动化里可以对页面的
> `验证码输入框` 调 UIA `SetFocus()` 把浏览器拉到前台，再跑 inspect（实测有效）。
> 元素坐标随窗口位置变化，**请按名字定位，不要写死坐标**。

---

## 3. 五个测试场景与预期

### 场景 1：验证码识别 → 登录成功（UIA + 本地视觉/OCR + 输入）
- 步骤：定位 `验证码图片` → 截图该元素 bounds（或整页裁剪）→ **OCR / Qwen2.5-VL 读出 4 位字符**
  → 填 `用户名`、`密码`、`验证码输入框` → 点 `登录`。
- 预期：出现绿色横幅"登录成功"，`#state` 中 `ok=true, reason="登录成功", loginAttempts>=1`。
- 失败态：错误验证码时 `ok=false, reason="验证码错误"，loginAttempts` 递增。
- note：正确答案不在 DOM（只有 canvas 像素），必须真正"看图识别"。

### 场景 2：按钮点击计数（验证点击真的发生）
- 步骤：点击 `保存` 1 次、`取消` 1 次（可再点几次）。
- 预期：`#state.saved` / `#state.canceled` 精确递增；按钮旁计数文本同步更新。
- 用途：验证 UI 自动化点击不是"点了但没生效"（配合 verifier 用状态变化证明）。

### 场景 3：图形区域问答（本地 Qwen2.5-VL）
- 步骤：对 `图形区域`（canvas，bounds 约 478×258）提问：
  `图里有什么形状？分别是什么颜色？`
- 预期：回答包含 **红色圆形 / 蓝色方形 / 黄色三角形**（几何+颜色都对），并可能读到"图形测试"。
- 这是考本地 VLM 的场景理解，不是 OCR。

### 场景 4：文本 OCR（中文 + 数字/金额）
- 步骤：对 `订单号：P20261117-8842，金额：¥1,268.00` 区域做 OCR。
- 预期：OCR 文本含 `P20261117-8842` 与 `1,268.00`（`¥` 可能识别为 `Y`/`￥`，允许近似）。
- 实测本机 OCR 行：`订 单 号 ： P20261117 一 8842 ， 全 额 ...`（Windows OCR 会给汉字加空格，属正常）。

### 场景 5：`<vlm>` 工具自动方法对比（OCR vs 视觉模型）
- 步骤：对**同一块区域**分别用 OCR 与 `<vlm>` 提问（如"读出图片里的文字" / "图里有什么"），
  记录耗时、tokens、结果差异。
- 预期：文字类 OCR 更快更准；场景理解/颜色形状类 VLM 更强；两者结果可互相验证。
- 本机 Qwen2.5-VL-3B 参考：中文 UI 文字 0.7-2.1s，图形/游戏类 2-13s（CPU，320-512 宽区域）。

---

## 4. 用 `paperclip.exe` 跑这些场景的示例任务语句

先确保：服务已启动（`.\tests\webui\serve.ps1`）、`Public/config.txt` 里云规划模型可用、
本地视觉 `http://127.0.0.1:8081/v1`（Qwen2.5-VL-3B）已启动。

```powershell
# 场景 1：验证码识别 + 登录（端到端：云规划 + UIA + 本地视觉/OCR + 输入）
.\build\bin\paperclip.exe "打开 http://127.0.0.1:8765/ 。读取『验证码图片』里的 4 位字符，用用户名 demo、密码 test1234、验证码登录，确认页面状态 JSON 里 ok 为 true"

# 场景 1 空跑（只看规划，不真正输入）
.\build\bin\paperclip.exe --dry-run "读取验证码图片并登录"

# 场景 2：点击保存/取消并验证计数
.\build\bin\paperclip.exe "在 http://127.0.0.1:8765/ 页面点击『保存』和『取消』各一次，然后读取页面状态 JSON，确认 saved=1 且 canceled=1"

# 场景 3：图形区域问答（本地 Qwen2.5-VL）
.\build\bin\paperclip.exe "用 vlm 工具看 http://127.0.0.1:8765/ 页面的『图形区域』，告诉我图里有什么形状、分别什么颜色"

# 场景 4：文本 OCR 读订单号与金额
.\build\bin\paperclip.exe "在 http://127.0.0.1:8765/ 页面上读取订单号（P20261117-8842）和金额（¥1,268.00），原样输出"

# 场景 5：同一区域 OCR vs VLM 对比
.\build\bin\paperclip.exe "对 http://127.0.0.1:8765/ 页面的订单区域，分别用 OCR 和 vlm 工具读出文字，比较两者耗时与结果"
```

建议加限制：`--max-steps 20`；不确定动作是否安全时先 `--dry-run`。
本地视觉/OCR 都可离线跑；只有云规划模型需要网络。

---

## 5. 验收记录（本机实测）

| 验收项 | 结果 |
|---|---|
| HTTP 服务 | `GET http://127.0.0.1:8765/` → **200**，`text/html`，18819 bytes |
| 编码 | 静态 HTML 含 **`<meta charset="utf-8">`**（精确匹配）；UTF-8 中文标题正常 |
| 无外部资源 | 页面内 `https?://` 出现 **0 次**；无 `<script src>` / `<link>` / 外链图片（验证码为 data: URI） |
| Edge UIA：验证码图片 | `paperclip_inspect --query "验证码图片"` → **found=1**，`uia image 验证码图片 (668,433 161x57)`；.NET UIA 亦确认 Image 且 `offscreen=False` |
| Edge UIA：其他元素 | `图形区域`(Image)、`换验证码`/`保存`/`取消`(Button)、`验证码输入框`(Edit)、`订单信息区域`(Group) 全部可按名字定位 |
| 页面渲染 | Edge headless 截图确认布局/图形（红圆/蓝方块/黄三角/中文"图形测试"）/验证码/状态 JSON 正常 |
| **端到端自测 1：验证码 + 登录** | **PASS**（本机实测）：本地 Qwen2.5-VL 从 `验证码图片`(161×57) 读出 **"GU4U"** → UIA `ValuePattern` 填 `用户名=demo / 密码=test1234 / 验证码输入框=GU4U` → UIA `InvokePattern` 点 `登录` → `#state = {"ok":true,"reason":"登录成功","user":"demo","loginAttempts":1,...}`（首次尝试即通过） |
| **端到端自测 2：保存/取消计数** | **PASS**：UIA 点 `保存` + `取消` 后 `#state.saved=1, canceled=1`（点击确实发生） |
| 停止 | `.\tests\webui\serve.ps1 -Stop` |

原始证据文件（本机）：
- `UserData/inspect_webui_final.txt`（验证码图片 grounding）
- `UserData/inspect_webui_graphics.txt`（图形区域 grounding）
- `UserData/inspect_webui_order.txt`（订单号 UIA + OCR）
- `UserData/webui_headless.png`（整页截图）
- `UserData/webui_selftest.txt`（端到端自测：VLM 读验证码 → UIA 填表 → 登录成功）

---

## 6. 常见问题

- **`paperclip_inspect` 找不到元素**：它只看前台窗口。先激活 Edge；共享桌面可对 `验证码输入框` 调
  UIA `SetFocus()` 强制激活浏览器后再跑。生产 agent 用 `engine.perceive()` 时同理以"当前前台窗口"为准。
- **验证码读错**：验证码有干扰线/倾斜，OCR 可先放大 2× 再识别；Qwen2.5-VL 直接读 160×56 图也通常可以。
  点 `换验证码` 会重新生成，重试是正常策略。
- **点击"登录"没反应**：请确认三个字段都已填（用户名/密码非空 + 验证码匹配），失败原因在 `#state.reason`。
- **端口被占用**：脚本自动换 8765-8770；也可 `-Port 8770`。
- **页面能打开但没有样式**：确认服务目录是 `tests/webui`（`--directory` 参数），别用 file:// 打开相对资源。
