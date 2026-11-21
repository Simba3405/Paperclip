# Paperclip E2E（端到端验收）框架

不花钱、可重复的 Agent 端到端回归：用**本地 mock 模型服务器**冒充 OpenAI 兼容接口，
驱动 `build/bin/paperclip.exe --dry-run` 跑完 "see → click/type → DONE" 闭环，
并用剧本断言工具调用序列、请求次数、截图请求、错误重试等。**绝不注入真实鼠标键盘输入。**

## 快速开始

```powershell
# 只自测 mock 服务器（不需要 paperclip.exe，秒级）
python tests/e2e/run_e2e.py --self-test

# 一条命令：编译 paperclip + 跑全部场景（推荐）
.\scripts\e2e.ps1

# 只跑场景（已构建好）
python tests/e2e/run_e2e.py

# 跑单个场景
python tests/e2e/run_e2e.py --scenario tests/e2e/scenarios/error_retry_done.json

# 纯文本模式（视觉引擎不可用时）：跳过截图断言
python tests/e2e/run_e2e.py --no-vision

# 严格模式：视觉不可用时截图断言记为失败
python tests/e2e/run_e2e.py --require-vision
```

退出码：`0`=全部通过；`1`=有失败；`2`=环境缺失（`build/bin/paperclip.exe` 未构建）。

## 组成

| 文件 | 作用 |
|---|---|
| `mock_model_server.py` | OpenAI 兼容 mock HTTP 服务器（标准库 `http.server`），随机端口、剧本驱动、请求统计 |
| `run_e2e.py` | 编排器：起 mock → 临时配置 → 跑 `paperclip.exe --dry-run` → 断言 → `report.txt` |
| `scenarios/*.json` | 场景剧本（mock 剧本 + 期望断言），至少覆盖 see→click→DONE、see→type→DONE、500 重试→DONE |
| `report.txt` | 最近一次运行的完整报告（PASS/FAIL 逐项 + 摘要） |
| `last_server.log` / `last_requests.jsonl` / `last_port.txt` | mock 服务器副作用文件（`--self-test` 与全量运行都会刷新） |
| `_runs/<序号_场景>/` | 每个场景的运行产物：child stdout/stderr、server 日志、请求统计、checks.txt、meta.json |

## 场景 JSON 格式

场景文件同时被 mock 服务器和编排器使用：

```json
{
  "name": "see_click_done",
  "description": "人类可读说明",
  "goal": "传给 paperclip.exe 的任务目标（中文/英文都可）",
  "max_steps": 8,
  "fallback_reply": "DONE",
  "steps": [
    {"match": {"contains": "保存"}, "reply": "<see/>"},
    {"reply": "<click target=\"保存\"/>", "screenshot": true},
    {"reply": "DONE"}
  ],
  "expect": {
    "exit_code": 0,
    "done": true,
    "tool_sequence": ["see", "click"],
    "request_count": 3,
    "screenshot_requests": [1, 2, 3],
    "min_screenshots": 2,
    "min_server_errors": 0,
    "request_contains": ["保存"]
  }
}
```

### `steps[i]`（mock 服务器按请求顺序消费）

| 字段 | 说明 |
|---|---|
| `reply` | 返回给 Agent 的 assistant 文本（`<see/>`、`<click target="..."/>`、`DONE` ...） |
| `match.contains` | 断言该请求体里出现该子串（例如目标关键词），结果进 `last_requests.jsonl` |
| `screenshot` | 期望该请求带 `image_url`（记录 expected/actual，编排器会校验） |
| `status` | 注入 HTTP 错误码（如 `500`，用于测试 Agent 重试） |
| `delay_ms` | 响应前延迟（模拟慢模型/超时） |
| `note` | 仅日志用 |

### `expect.*`（编排器断言，全部可选）

| 键 | 说明 |
|---|---|
| `exit_code` | `paperclip.exe` 期望退出码（0 = Done） |
| `done` | 是否要求日志出现 `检测到完成标记（DONE）` / `状态: Done` |
| `tool_sequence` | 期望的工具调用顺序（按子序列匹配，`see`→`click`→`type`...） |
| `request_count` / `min_requests` / `max_requests` | 模型请求次数断言 |
| `screenshot_requests` | 需要带 `image_url` 的请求序号列表（1-based） |
| `min_screenshots` | CLI 至少抓了几次截图（`[截图] ... bytes base64` 行数） |
| `min_server_errors` | 至少注入过几个 HTTP 错误（验证重试场景确实发生） |
| `request_contains` | 至少有一个请求包含该子串 |

## 实现要点 / 注意

1. **不动仓库根 `Public/config.txt`**：CLI 目前没有 `--config`，编排器会临时替换
   `build/bin/Public/config.txt`（构建目录，非源码），结束后 `finally` 恢复；
   如果以后 CLI 支持 `--config`（`--help` 里出现），会自动改用参数方式。
2. **dry-run 安全**：CLI 收到 `--dry-run` 后 `InputGuard::setDryRun(true)`，所有输入注入被拦下。
   测试只做截图/感知/规划，不碰真实桌面输入。
3. **截图断言与视觉引擎**：每个模型请求通常都带最近 1–2 张截图（初始截图 + `<see/>` 后的新截图）。
   若本机视觉引擎初始化失败（如无交互桌面），`--no-vision`/自动退化时截图断言记为 **SKIP**；
   加 `--require-vision` 可改为 FAIL。
4. **隔离**：每次场景都在 `_runs/<场景>/` 下当工作目录运行，`UserData/logs`、DB 都落在该目录，
   不污染仓库根 `UserData/`。
5. **并发注意**：配置替换窗口很短，但同一时间**不要**并行跑两个 `run_e2e.py`。
6. mock 服务器纯标准库实现，禁止安装任何第三方依赖。

## 视觉模型 & 多智能体团队场景（新增）

mock 服务器同时可以充当 **vision 模型**：请求 `content` 里带
`{"type":"image_url","image_url":{"url":"data:image/png;base64,..."}}` 时，服务器会解码图片并统计：

- `last_requests.jsonl` 每条记录增加 `image_bytes_len`（解码后字节数）、`image_sha256`、
  `image_mime`、`vision_request`（是否真是视觉请求）；
- 响应 `usage.prompt_tokens` 对视觉请求更大（图片固定 token 成本 + 字节数），便于断言"模型确实收到了图"；
- `last_server.log` 每行追加 `vision=true/false`、`image_bytes=`、`sha=`、`img=ok/FAIL`。

场景 step 可声明视觉断言（失败计入 checks）：

```json
{"reply": "<vlm prompt=\"...\" model=\"vision\"/>", "expect_image": true, "image_min_bytes": 5000}
```

- `expect_image`：该请求必须带 `image_url`（`screenshot` 的显式别名）
- `image_min_bytes`：解码后的图片字节数下限（1080p 截图通常 100KB+）

`expect` 块还支持：

| 键 | 说明 |
|---|---|
| `expect_image_requests` | 需要是视觉请求（带图且字节数 ≥ `image_min_bytes`）的请求序号列表 |
| `image_min_bytes` | 与上面列表配对的总字节数下限 |
| `tools_must_succeed` | 这些工具必须**真的实现并成功执行**（未知工具会打印"失败"，仅看序列会误判通过） |
| `stdout_contains` | 运行输出里必须出现的证据串（消息到达/黑板写入等） |

### `team_captcha.json`（团队协作 + 视觉模型）

模拟目标交互范式：主 Agent 规划 → 派 recon 子 Agent（限定观察区域）→ 子 Agent 用廉价视觉模型读验证码 →
通过消息总线把结论发回 lead → 主 Agent 写黑板并收尾（全程 `--dry-run`）：

```
describe + vlm  →  spawn recon1 + wait  →  [子] vlm  →  [子] send → lead  →  [主] board_set + done
```

断言：工具调用序列、`vlm` 请求都带图（≥5KB）、`红绿灯` 结论出现在主 Agent 后续请求 /
运行输出、`captcha.answer` 黑板写入出现在运行输出。

> 该场景依赖 agent-core 的 `<vlm>` / `<send>` / `<board_set>` 团队工具。工具未落地时
> `run_e2e.py` 会 **FAIL**（`tools_must_succeed` 检查明确列出缺失工具），这是预期行为；
> 工具落地后重跑应 PASS。场景里的 `waiting_on` 字段会写进 `report.txt` 说明等待项。

```powershell
python tests/e2e/run_e2e.py --self-test                              # mock 服务器自测（29 checks）
python tests/e2e/run_e2e.py --scenario tests/e2e/scenarios/team_captcha.json
```

