# Paperclip 视觉 token 省流指南（VISION_GUIDE）

> 目标：同样的看屏幕任务，**视觉 token 降低 50%+ 且不牺牲正确率**。
> 实现层：`src/vision/vlm.cpp` + `include/paperclip/vision/vlm.h`（2026-11 改造）；
> 评测脚本：`scripts/bench_vision_tokens.ps1`（HTTP 层对比）+ 客户端 harness（LRU/OCR/预算）。
> agent 侧配合：agent-core 负责把 `VisionCostPolicy` 传进来、把 `VlmAnswer.method/tokens` 聚合进任务统计。

---

## 0. Beta 0.0.9：视觉默认走云端 API；本地模型保留为"可选下载"

用户决定：**视觉默认用云端 API**（本地 Qwen2.5-VL-3B 太大，不作为默认）。设置里保留"本地视觉模型"
下载/启用入口；不配置任何视觉 API 且未启用本地模型时，视觉能力回退到本地 OCR/UIA（0 token）。

预置 provider（`vlm.h` 的 `DefaultCloudVisionProviders()`，agent-core 可拿去填充 设置→API 列表；
所有端点都是 OpenAI 兼容 `chat/completions`，图片走 base64）：

| id | 名称 | base_url | 默认 model | Key 获取入口 | 备注 |
|---|---|---|---|---|---|
| `qwen-vl` | Qwen-VL（阿里云 DashScope） | `https://dashscope.aliyuncs.com/compatible-mode/v1` | `qwen-vl-max` | https://bailian.console.aliyun.com/ | 国内直连；`qwen2.5-vl-72b-instruct` 更便宜 |
| `glm-4v` | GLM-4V（智谱） | `https://open.bigmodel.cn/api/paas/v4` | `glm-4.6v-flash` | https://open.bigmodel.cn/usercenter/apikeys | **zhipu 图片用 raw base64**（真实 200 验证）；`glm-4v-flash` 也可用（真实 `<vlm>` 200，~1.07s，免费档）；注意 `/models` 可能不列出已开通的 VLM |
| `gemini` | Gemini（Google） | `https://generativelanguage.googleapis.com/v1beta/openai` | `gemini-2.0-flash` | https://aistudio.google.com/apikey | 有免费额度；国内可能需要代理 |
| `openrouter` | OpenRouter（聚合） | `https://openrouter.ai/api/v1` | `google/gemini-2.0-flash-001` | https://openrouter.ai/keys | 一个 Key 用多家模型；model 需选 vision 能力（如 `qwen/qwen2.5-vl-72b-instruct`） |
| `openai-vision` | OpenAI 视觉 | `https://api.openai.com/v1` | `gpt-4o-mini` | https://platform.openai.com/api-keys | 便宜稳定；需要可访问 OpenAI 的网络 |

**默认路由建议**：国内用户默认 `qwen-vl`（中文 UI/OCR 最强、国内直连）；零成本体验可先给
`glm-4v-flash`（免费档）作为 fallback；海外/代理环境用 `gemini-2.0-flash`；需要聚合/多模型时
`openrouter`；`openai-vision` 作为通用备选。**本地 llama-server（Qwen2.5-VL-3B / SmolVLM2）保留支持，
但不作为默认**：设置→模型→本地视觉 里按需下载/启动即可（下载入口仍在）。

`Public/config.txt` 示例（云端为默认，key 建议用环境变量 `PC_PROVIDER_<ID>_KEY` 或设置面板保存）：
```
vision qwen-vl https://dashscope.aliyuncs.com/compatible-mode/v1 <YOUR_KEY> qwen-vl-max
route vision qwen-vl
option vision.max_width 640
# 可选：本地模型（不填则不用）
# vision localsmol http://127.0.0.1:8081/v1 key Qwen2.5-VL-3B-Instruct
```
GLM 免费档：`vision glm-4v https://open.bigmodel.cn/api/paas/v4 <KEY> glm-4v-flash`（或 `glm-4.6v-flash`，两者真实调用均 200；zhipu 用 raw base64 上传截图）；
Gemini：`vision gemini https://generativelanguage.googleapis.com/v1beta/openai <KEY> gemini-2.0-flash`。

**视觉不可用时的行为（不阻塞任务）**
- `available()` 快速返回 false（本地服务：TCP 探测 ~300ms、缓存 5s，绝不等待完整 HTTP 超时；
  云端：只检查 base_url/model/Key）→ agent/`<vlm>` 得到可操作提示，例如
  "本地视觉模型未就绪…请启动 llama-server 或在 设置→API 添加云端视觉 API" /
  "视觉 API 未配置 Key…"。
- `ask()` 在**本地服务未监听**或**网络不可达**时自动回退本地 OCR/UIA（`ok=true,
  localFallback=true, method=local_fallback`，error 带原因），任务继续；HTTP 401/403/429/404/5xx
  返回可操作错误（含 `endpoint=`、`设置→API` 提示和响应体摘要），不静默失败。
- `probe(bool allowNetwork=false)` 返回 `VisionProbeResult{configured,online,state∈{在线,离线,未配置},
  model,endpoint,detail,latencyMs}`，供 agent-core/Studio 启动时探测并显示 "vision: 在线/离线/未配置"
  （云端默认只做配置检查，`allowNetwork=true` 时才 GET /models 真实探测）。

## 1. 省 token 的 5 层（从省得最多到最少）

| # | 层 | 做法 | 省 token | 适用 |
|---|---|---|---|---|
| 1 | **本地优先** | `canAnswerLocally()`：文字/数字类问题先走 Windows OCR（非空+长度合理就直接返回）；带引号的存在性问题走 UIA/OCR grounding | **100%**（0 VLM token） | "读出按钮文字/验证码/订单号"、"有没有『保存』" |
| 2 | **客户端 LRU** | key=`sha256(图片 PNG + system + 问题 + 模型 + maxTokens)`，TTL 60s、容量 64；命中直接返回 `cached=true`，**0 请求 0 token** | **100%** | 同一区域反复问同一个问题（轮询式观察） |
| 3 | **llama-server prompt 缓存** | 请求体加 `"cache_prompt": true`；**图片 part 放在文字之前**，让"系统+图片"成为稳定前缀；响应里的 cached tokens 记入 `VlmAnswer.cachedPromptTokens` | 第 2 问起 **~97% 前缀复用**（静态窗口实测 338/349） | 同一张图问多个不同问题 |
| 4 | **缩图** | 默认上传宽 **≤640**（`vision.max_width` 可配；不再默认 1280） | 1280 宽大图 **-73.8%** prompt tokens | 真实屏幕裁剪/整屏侦察 |
| 5 | **提示词/生成参数** | system 压缩成 `只回答，不要解释。`；`max_tokens` 自动 **24（文字/数字类）或 120（描述类）**；`temperature=0` | 每条 **-15 token**，且回答更短 | 所有请求 |

另有 **预算兜底**：`VisionCostPolicy`（调用数/提示 token 数/宽度上限），超限直接返回
`budget_exceeded` 并建议改用本地 OCR/模板。

## 2. API（vlm.h）

```cpp
struct VlmQuery {
    std::string prompt, system;
    RectI region;                    // 空 = 整屏
    std::string modelTask = "vision";
    int maxTokens = 0;               // 0 = 自动：文字/数字 24，描述 120
    double temperature = 0.0;        // 默认确定性
    int maxWidth = 640;              // 默认 640（会被 vision.max_width / 预算再次夹紧）
    bool includeElements = false, includeMotion = false;
    bool localFirst = true;          // 先本地 OCR/grounding
    bool cachePrompt = true;         // llama-server 前缀缓存
};

struct VlmAnswer {
    // ... 原有字段
    bool cached = false;             // LRU 命中（0 请求）
    std::string method;              // vlm | cache | local_ocr | local_template | local_fallback | budget
    int cachedPromptTokens = 0;      // 服务端缓存复用的 prompt tokens
    int savedPromptTokens = 0;       // 本次省下的 prompt tokens（LRU/本地估算）
};

struct VisionCostPolicy {           // 每个任务一份，agent 层持有
    bool allowVlm = true;
    int maxVlmCallsPerTask = 6;
    int maxTokensPerTask = 3000;     // prompt+completion，0=不限
    int maxWidth = 640;
};
struct VisionCostStats { int vlmCalls, cacheHits, localAnswers; long long promptTokens, completionTokens, savedPromptTokens; };
```

`VisionModelClient` 新增：`setCostPolicy(VisionCostPolicy*)`、`costStats()`、`resetCostStats()`、
`cacheStats()`、`clearCache()`、`canAnswerLocally(query)`（纯本地，0 请求）。

### agent 侧接入示例（agent-core）
```cpp
VisionModelClient vlm(config, vision);

VisionCostPolicy budget;                 // 每任务一份
budget.maxVlmCallsPerTask = 4;
budget.maxTokensPerTask = 1500;
budget.maxWidth = 640;
vlm.setCostPolicy(&budget);
// ... 任务开始前 vlm.resetCostStats();

VlmAnswer a = vlm.ask(q);                // 自动本地优先 + 缓存 + 预算 + 640 宽
// 聚合进任务 token 统计：
VisionCostStats s = vlm.costStats();     // s.promptTokens / s.cachedPromptTokens 等
```
若只想问"这个问题本地能不能答"：`vlm.canAnswerLocally(q)`，`ok=true` 时直接用
`method=local_ocr|local_template` 的文本，**不花 VLM token**。

## 3. 关键行为细节

- **本地优先判定**：问题含 文字/读/验证码/按钮/标题/数字/编号/金额/订单号/字母/字符（或英文
  text/read/captcha/button/number）→ 走 OCR；含 有没有/是否/在不在 且带「引号目标」→ 走 grounding。
  携带 `includeElements/includeMotion` 时**不**走本地捷径（调用方要的是元素提示）。
- **OCR 置信度**：非空 + UTF-8 长度 ≤200 + OCR 至少识别到内容；验证码类问题会优先挑 3-8 位字母数字串。
  识别不到就返回 `whyNot` 由 `ask()` 继续走 VLM（不会返回错误答案）。
- **缓存键**：图片是**编码后的 PNG 字节**（即实际发送给模型的图），所以屏幕像素一变缓存就失效；
  静态区域/文件图效果最好。TTL 60 秒，容量 64，LRU 淘汰。
- **cache_prompt 只发给 loopback**（127.0.0.1/localhost/[::1]）；严格云 API 不接受未知字段。
- **token 计费语义**：llama-server 的 `usage.prompt_tokens` 仍包含已缓存前缀（本地 CPU 的场景里
  真实成本是 **耗时**，命中缓存时第 2 问耗时从 ~9.9s 降到 ~0.43s）；"实际新增 tokens"≈
  `promptTokens - cachedPromptTokens`。
- **默认值变化**（调用方注意）：`VlmQuery.maxTokens` 默认 300 → 0（自动 24/120）；
  `temperature` 0.2 → 0；`maxWidth` 1280 → 640；默认 system 变为 `只回答，不要解释。`。
  调用方显式传更小 maxTokens 仍生效；显式传更大值会被自动上限夹紧（省流优先）。

## 4. 实测数据（2026-11-17，Qwen2.5-VL-3B @ 8081，CPU）

### 4.1 HTTP 层（`scripts/bench_vision_tokens.ps1`，`UserData/bench_vision_tokens.txt`）

| 场景 | 旧方式 | 新方式 | 节省 |
|---|---|---|---|
| UI 图 512×320："读出图中文字" | 240 prompt tok | **225** | -6.2% |
| UI 图 512×320："主色是什么" | 240 | **225** | -6.2% |
| 游戏图 512×320："图里有什么" | 238 | **223** | -6.3% |
| **真实屏幕裁剪 1280×720 → 640×360**："图里有什么" | **1236** | **324** | **-73.8%** |
| 同图同问题连问两次（cache_prompt） | 2×225 | 2×225 计费，**第 2 次 cached=224** | 前缀复用 ~99.6% |

> 小图（512 宽）本来就 ≤640，所以只省了 system 提示词（约 15 token）；**真实屏幕大图是主战场**。

### 4.2 客户端层（harness，`UserData/bench_vision_tokens_client.txt`，24/24 检查 PASS）

| 场景 | 结果 |
|---|---|
| 请求体字段 | `cache_prompt=true`、**图片在文字前**、system=`只回答，不要解释。`、`max_tokens=24`（文字题）/`120`（描述题）、`temperature=0`、宽夹紧到 **640** ✅ |
| 同图同问题连问 2 次 | 第 2 次 `cached=true, method=cache, promptTokens=0`，**0 次 HTTP 请求** ✅ |
| 超预算 | `budget_exceeded` + 建议文案，**不发起请求** ✅ |
| 静态窗口同图不同问题（真实 8081） | 第 1 问 prompt=349, cached=0, **9895ms**；第 2 问 prompt=349, **cached=338**, **429ms** → 前缀复用 96.8%，有效新 token ≈11，**耗时 -95.7%** ✅ |
| 文字问题（真实屏幕） | `method=local_ocr`，**promptTokens=0 / completionTokens=0** ✅ |
| 聚合统计 | `costStats()` 的 vlmCalls/cacheHits/localAnswers/promptTokens 正确累计 ✅ |

### 4.3 典型任务（"看窗口按钮 → 点击"）估算

| 方案 | 视觉 prompt tokens |
|---|---|
| 旧：1280 宽整屏/大区域问 1 次 | ~1236（或 640 宽区域 349，但旧方式会缩到 1280 → 更大） |
| 新：640 宽区域问 1 次 | **324**（-74%） |
| 新：文字按钮→本地 OCR | **0**（-100%） |
| 新：同区域第 2 个问题（服务端缓存） | 有效新增 **~11**（-97%） |
| 新：同图同问题重复（客户端 LRU） | **0** |

**结论：常见"看一次点一下"的任务从 ~1236 → 324（-74%）；文字/重复观察类 0 或 -97%，
整体满足"降低 50%+"。**

## 5. 复现命令

```powershell
# 1) HTTP 层 old vs new 对比（需要 8081 已起 Qwen2.5-VL-3B）
.\scripts\bench_vision_tokens.ps1
# 输出：UserData/bench_vision_tokens.txt

# 2) 客户端层（LRU/本地优先/预算/请求体）：临时 C++ harness（链接 build-sense 库）
#    源码在会话临时目录；结果 UserData/bench_vision_tokens_client.txt
```

## 6. 可调参数

`Public/config.txt`（v1）：
```
option vision.max_width 640      # 上传宽上限（默认 640；改成 512 可再省，但小字识别下降）
option vision.ocr_max_width 1600 # OCR 内部缩放（与上传无关）
```
`VisionCostPolicy` 里还可以按任务收紧：`maxVlmCallsPerTask`、`maxTokensPerTask`、`maxWidth`。

## 7. 已知限制 / 注意

- **本地优先只覆盖文字/数字/带引号存在性问题**；颜色/形状/按钮语义/游戏画面仍需 VLM（这些用 640 宽 + 缓存）。
- **LRU 键是像素精确的**：屏幕一直在动（视频/动画/光标）时缓存命中率低；静态 UI/文件图效果好。
  需要"容忍变化"的场景应交由 agent 侧用更粗的区域/降低频率来解决。
- `cachedPromptTokens` 依赖 llama-server 版本返回字段（`cached_tokens` / `tokens_cached` / `timings.prompt_cached`）；
  旧版本不返回时该字段为 0，但服务端仍可能已命中缓存（以耗时为证）。
- `max_tokens=24` 对极少数长答案（多行列表）可能截断；描述类问题用 120，调用方也可显式传更大值（会被 120 夹紧，
  如需更长请走 `includeElements` 让本地感知补上下文）。
- 本地 OCR 质量决定省流效果：中文小字/低对比度时可能识别失败 → 自动回退 VLM（不会给错答案）。

## 8. 云端 provider 自测（mock，Beta 0.0.9）

`scripts/test_vision_providers.ps1`：自动起 python mock + 编译临时 harness，验证

1. **预置列表**：5 个 provider（qwen-vl/glm-4v/gemini/openrouter/openai-vision）的 baseUrl/model/modelCandidates/
   keyEnv/keyUrl 齐全且与上表一致；
2. **请求格式**：每个 provider 的 `Authorization: Bearer <key>`、图片在文字前、640 宽、
   `max_tokens=24`（文字题）/`temperature=0`；图片默认为 `data:image/png;base64,…`，
   **GLM（zhipu）使用 raw base64**（真实 API 200 验证；非 zhipu 用 data URL）；OpenRouter 附带 `HTTP-Referer`/`X-Title`；
3. **错误分类**：mock 返回 401/403/429/404/500 时，`ask()` 返回可操作错误（含"鉴权失败/限流/
   路径或模型不存在/服务暂时不可用"+"设置→API"+endpoint+响应摘要）；
4. **离线健壮性**：本地端点不可达时 `available()` 300ms 内返回 false（含可操作原因），
   `ask()` 回退本地 OCR/UIA 而非阻塞；
5. **probe()**：端点可达 → `在线`；不可达 → `离线`。

```powershell
.\scripts\abuild.ps1 -Dir sense -Target pc_vision   # 首次/改动后
.\scripts\test_vision_providers.ps1                  # 结果写 UserData/vision_providers_test.txt
# 结果：RESULT: PASS (0 failures)
```

> 说明：云端真实调用需要各 provider 的 Key；本脚本用 mock 验证 wire format/解析/错误分类，
> 不发真实网络请求。本地模型路径仍由 `scripts/bench_local_vlm.ps1`（strong/weak）与
> `scripts/bench_vision_tokens.ps1` 覆盖。

## 9. GLM-4V 真实测试与排障（2026-11-20 更新）

### 真实 API 结果（desktop 智谱 key，仅进程环境变量、已清除；本文不含 key）
- 配置 `route vision = zhipu/glm-4v-flash`，Paperclip `<vlm>` 真实屏幕请求 **HTTP 200**，回答正常返回
  （真实桌面 OCR 有噪声属预期，后续用清晰 UI 图复测）。
- 直接官方图片 payload（**raw base64**）+ Key 调同一模型：**HTTP 200，约 1.07s**。
- `glm-4.6v-flash` 也 **HTTP 200 成功**，但账户 `/models` 列表**没有列出它**（Zhipu 的 /models 不保证
  枚举所有已开通 VLM）——因此"模型不在列表"不能当成不可用。

### wire format（按真实结果）
- **zhipu / bigmodel endpoint：`image_url.url` 用 raw base64**（`glm-4v-flash` / `glm-4.6v*` / `glm-4.5v*`
  均验证可用）；非 zhipu（OpenAI/DashScope/Gemini/OpenRouter）：`data:image/png;base64,…`。
- endpoint 仍是 `https://open.bigmodel.cn/api/paas/v4/chat/completions`，`Authorization: Bearer <key>`。
- 视觉模型**只走 vision/recon 路由**；把它配到 chat/planner 做纯文本会 400（不是 key 问题）。

### 之前 400/network 误判的根因（已修视觉侧；agent-core 待修）
1. 用 `--model-override zhipu:glm-4v-flash` 跑 **chat** 任务（视觉模型当聊天模型）→ 服务端 400。
2. `ModelClient` 非 2xx 只留 `http_400` 字符串，`ChatReply` 无 httpStatus/body；agent 失败诊断改去
   `GET /models`（200），却用该探针结果分类 → `network`，还把探针 200 body 拼进错误摘要。
3. `diag.classifyModelFailure` 缺 400→`bad_request`，且 200+"模型不在列表"被误判 network。
- 视觉侧保留：HTTP 400/413/415/422 → 明确 `bad_request` + 常见原因 + endpoint + 响应体摘要。
- agent-core 待修（同前一版）：`ChatReply` 加 status/errorBody、loop 用 chat 自身错误分类、diag 加
  bad_request/not_found、视觉模型用于 chat 的路由拦截、probe bodyExcerpt 增大。

### 默认模型/候选
- GLM provider 默认 **`glm-4.6v-flash`**（真实可用）；候选含 `glm-4v-flash`（真实可用、免费档）等。
- `ChooseCloudVisionModel(providerId, /models)`：先从列表精确/模糊匹配；**列表为空或没有视觉模型时
  回退到预设默认模型**（因为 Zhipu 可能不列已开通 VLM）。
  若预置模型都不可用，按 `modelCandidates` 逐个试；仍未成功再报错并提示检查账户权限。

### 复测命令（key 仅环境变量、输出脱敏）
```powershell
$env:ZHIPU_API_KEY = "<key>"
.\scripts\test_glm_vision.ps1          # GET /models 列 ID → 选模型 → 真实图片调用 → 纯文本 400 捕获
Remove-Item Env:ZHIPU_API_KEY
```
`scripts/test_vision_providers.ps1`（mock）覆盖：zhipu raw base64、非 zhipu data URL、400→bad_request、
glm-4v-flash 成功路径、`ChooseCloudVisionModel` 回退默认；结果 97 项 PASS / 0 失败。