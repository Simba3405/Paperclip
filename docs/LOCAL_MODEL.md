# Paperclip 本地模型模式（CPU 推理：hybrid 混合 / 全本地）

> **推荐模式：hybrid** —— 语言规划/对话走云 API（DeepSeek flash/pro，强且快），视觉理解走**本地强视觉模型**
> （Qwen2.5-VL-3B，中文 OCR/UI/游戏画面理解强，省 token、隐私好、断网也能识别画面），内存只占约 4GB。
> 完全离线（不依赖云 API）的全本地模式仍然支持（`-Mode full-local`，文本+视觉都本地，RAM 约 5.8GB）。
> 本机参考配置：Xeon E5-2673 v4（20C/40T @2.3GHz）、16GB RAM、GTX 660 2GB（无现代 CUDA，走 CPU）。

---

## 0. 推荐：hybrid（本地强视觉 + 云端语言）

**为什么 hybrid 是最佳平衡**：
- 云 LLM（DeepSeek flash/pro）规划/写代码远强于 1.5B-3B 小模型，且几乎不占本机内存/CPU；
- 视觉理解（截图/UI/游戏画面）交本地 Qwen2.5-VL-3B：**截图不出网（隐私）**、不花 vision token、
  断网也能"看"；比 SmolVLM2-2.2B 强很多（尤其中文界面/复杂画面）；
- 双服务变单服务：RAM 从 ~5.8GB 降到 **~4GB**，16GB 机器很宽松。

```powershell
# 首次（下载 llama.cpp 预编译 + Qwen2.5-VL-3B ≈3.1GB；下载默认关闭，必须显式 -Download）
.\scripts\local_model.ps1 -Action setup -Mode hybrid -Download
.\scripts\local_model.ps1 -Action start -Mode hybrid      # 只起视觉 8081
.\scripts\local_model.ps1 -Action config -Mode hybrid     # vision/recon -> local-vl；语言 -> 云 flash/pro
.\scripts\local_model.ps1 -Action status
.\scripts\local_model.ps1 -Action bench -Mode hybrid      # 视觉 ttft/tok/s（640x360 + 1280x720 全屏尺寸）
```

- 语言模型仍需云 API key（`Public\config.txt` 的 `text flash/pro`）；本地视觉行用 `no-key`。
- **路由对齐**：CLI/Studio/AgentOptions 默认 planning 路由 = `chat`（云 DeepSeek），`<vlm>` 工具显式用 `route vision`
  （本地视觉）——所以 hybrid 块把 `chat/planner/coding` 指向云、`vision/recon` 指向 `local-vl`，与代码默认完全一致。
- 模式缩写：`-Mode vision-only` 与 hybrid 启动部分相同（只起视觉）；`-Mode cloud` 纯云（删除本地路由块）；
  `-Mode full-local` 文本+视觉都本地。
- 常用变体：`-ModelSet tiny`（SmolVLM2-500M 视觉，更省更快）、`-ModelSet vl7b`（Qwen2.5-VL-7B，RAM ~10GB，更强但吃内存）。

---

## 1. 为什么本地小模型够用

Paperclip 的架构本身就是为"弱模型 + 本地视觉"设计的（见 `docs/VISION_GUIDE.md`）：

| 层 | 谁来做 | 模型需求 |
|---|---|---|
| L0 本地视觉引擎（UIA/OCR/CV/模板/运动） | C++，**不是模型** | 无 |
| L1 视觉理解（"图里是什么"） | 小 VLM（2B 级） | 看图说短句，**不需要强推理** |
| L2 子 Agent（侦察/验证码/走位） | 小文本模型 | 拆解 + 汇报，短输出 |
| L3 主规划（planner） | 小文本模型（1.5B-3B） | 规划 + 工具调用，**慢一点没关系** |

关键：**高频、精确定位交给本地引擎（0.5–150ms）；模型只做低频规划与理解（1–3s 也能接受）**。
所以 1.5B 文本 + 2B 视觉模型就能跑完整流程，代价是规划更慢、复杂任务需要更多步。

---

## 2. 推荐模型组合

| 档位 / 模式 | 文本模型 | 视觉模型 | 磁盘 | 运行内存 | 说明 |
|---|---|---|---|---|---|
| **hybrid（推荐）** | 走云 API（DeepSeek flash/pro） | **Qwen2.5-VL-3B Q4_K_M + mmproj F16** | ~3.1GB | **~4GB** | 只起视觉 8081；语言用云，视觉本地强 |
| **full-local / vl3b** | Qwen2.5-1.5B-Instruct Q4_K_M | Qwen2.5-VL-3B Q4_K_M + mmproj F16 | ~4.2GB | ~5.5GB | 离线可用：文本+强视觉都在本地 |
| **full-local / balanced** | Qwen2.5-1.5B-Instruct Q4_K_M | SmolVLM2-2.2B Q4 + mmproj Q8 | ~2.6GB | ~5.8GB | 旧的轻量全本地组合 |
| **tiny** | Qwen2.5-0.5B-Instruct Q4 | SmolVLM2-500M Q8 + mmproj | ~0.7GB | ~1.2GB | 最省内存/最快，能力弱 |
| **quality** | Qwen2.5-3B-Instruct Q4_K_M | Qwen2.5-VL-3B Q4 + mmproj F16 | ~5GB | ~6GB | 3B 文本 + 3B 视觉 |
| **vl7b（可选）** | Qwen2.5-3B-Instruct Q4_K_M | Qwen2.5-VL-7B Q4 + mmproj F16 | ~5.7GB | ~10GB | 最强视觉，16GB 机器很吃紧，不默认下载 |

> 全部用 llama.cpp GGUF（CPU AVX2）；模型下载走 ModelScope API 端点（国内快，~1.2-3.2MB/s），hf-mirror 兜底。
> 视觉模型需要两个文件：主模型 GGUF + `mmproj`（视觉投影器，Qwen2.5-VL-3B 用 **f16 版** 1276MB 质量最好）。
> `Qwen2.5-VL-7B` 上游存在（ggml-org/Qwen2.5-VL-7B-Instruct-GGUF），需要时 `-ModelSet vl7b -Download`。

---

## 3. 一键部署

```powershell
# 1) 下载 llama.cpp（优先预编译 zip）+ 模型（首次 15-30 分钟，取决于网速）
#    注意：下载默认关闭（防误触发），首次部署必须显式加 -Download；
#    hybrid 只需视觉模型（Qwen2.5-VL-3B，约 3.1GB）；full-local 才需要文本模型。
.\scripts\local_model.ps1 -Action setup -Mode hybrid -Download      # 推荐：只下载视觉模型
# .\scripts\local_model.ps1 -Action setup -Mode full-local -Download  # 全本地：文本+视觉

# 2) 启动服务（hybrid 只起视觉 8081；full-local 起文本 8080 + 视觉 8081）
.\scripts\local_model.ps1 -Action start -Mode hybrid
# .\scripts\local_model.ps1 -Action start -Mode full-local

# 3) 写路由（hybrid：vision/recon->本地，语言->云；full-local：全部本地）
.\scripts\local_model.ps1 -Action config -Mode hybrid
# .\scripts\local_model.ps1 -Action config -Mode full-local
# .\scripts\local_model.ps1 -Action config -Mode cloud       # 纯云：删除本地路由块

# 4) 验证
.\scripts\local_model.ps1 -Action status
.\build\bin\paperclip_doctor.exe
.\build\bin\paperclip.exe --profile local "用命令行列出当前目录文件"
```

停止 / 查看：

```powershell
.\scripts\local_model.ps1 -Action stop
.\scripts\local_model.ps1 -Action status
.\scripts\local_model.ps1 -Action bench     # 测 tok/s / ttft
```

---

## 4. 手动配置（等价于 `-Action config`）

`Public/config.txt` 末尾追加：

```ini
# 本地模型（llama-server，OpenAI 兼容）
text   local-text  http://127.0.0.1:8080/v1  no-key  qwen2.5-1.5b-instruct
vision local-vl    http://127.0.0.1:8081/v1  no-key  smolvlm2-2.2b-instruct

route chat    local-text
route planner local-text
route coding  local-text
route vision  local-vl
route recon   local-vl      # 侦察子 Agent 的视觉模型
route fighter local-text
route synth   local-text
```

手动启动服务（脚本等价命令）：

```powershell
# 文本
llama-server -m models\qwen2.5-1.5b-instruct-q4_k_m.gguf -c 4096 -t 16 `
  --host 127.0.0.1 --port 8080 --no-webui
# 视觉（多模态需要 mmproj）
llama-server -m models\smolvlm2-2.2b-instruct-q4_k_m.gguf `
  --mmproj models\mmproj-smolvlm2-2.2b-q8_0.gguf `
  -c 4096 -t 16 --host 127.0.0.1 --port 8081 --no-webui
```

`-t 16` 是推理线程数：经验值 = 物理核数（20）的 60–80%，太多反而慢。
RAM 紧张时先只开文本服务（视觉走本地回退：describe/OCR/模板）。

---

## 5. 速度预期与取舍

### 本机实测（Xeon E5-2673 v4 20C/40T，CPU only，-t 16）

| 项目 | 实测 |
|---|---|
| 文本 Qwen2.5-1.5B Q4_K_M | **8.7–11.0 tok/s**（16 tok 1.8s / 44 tok 4.5s / 200 tok 18.2s）；prefill ≈ 300-400 tok/s |
| 视觉 SmolVLM2-2.2B Q4 + mmproj Q8 | **3.5 tok/s**；320x200 问题 7.4s（215+26 tokens）；全屏问一句 ≈ 19.5s（692+16） |
| 内存占用 | 文本服务 RSS ~1.2–1.9GB + 视觉服务 RSS ~3.9–4.0GB；**两个都开共 ~5.2–5.8GB**，16GB 本机只剩 0.3–0.9GB 可用（`status` 会在 <1GB 时 WARN） |
| 启动时间 | llama-server 文本 4s 就绪 / 视觉 6s 就绪 |
| Agent 真机 | `--profile local` + 本地路由：`用命令行列目录` → **2 步 / 4.6s / Done** |

> 视觉模型中文文字识别弱（"保存"→"汉桑"）：**中文文字用本地 Windows OCR**，VLM 只做"画面理解"（是什么/几个/在哪），问句建议用英文短问题。

CPU 推理（Q4_K_M，40 线程）参考：

| 模型 | prefill | 生成 | 一句 30 字回答耗时 |
|---|---|---|---|
| Qwen2.5-1.5B | 300–600 tok/s | 12–20 tok/s | ~2–4s |
| Qwen2.5-3B | 150–300 tok/s | 7–12 tok/s | ~4–7s |
| SmolVLM2-2.2B | 图片编码 200–600ms | 3–6 tok/s | 一张 320x200 图 + 30 字 ≈ 5–12s |

**所以**：
- 规划步（1.5B）约 2–6s/步——比云 API 慢，但可接受；
- 视觉查询一次 5–12s——**绝不要放进游戏帧循环**；游戏高频动作用 `<rule>/<play>` 本地环（30–60fps，不经过模型）；
- 子 Agent 并行查询能摊薄延迟（4 路视觉查询 ≈ 单路 × 1.3）。

### hybrid 视觉实测（Qwen2.5-VL-3B，2026-11-17 真机）

`-Action bench -Mode hybrid` 用 640x360 + 1280x720（全屏尺寸）合成图，每用例一张**不同**图片（避免视觉缓存），
ttft 取 llama-server `timings.prompt_ms`（含图片编码）：

| 用例（Qwen2.5-VL-3B Q4_K_M + mmproj f16） | prompt_tokens | ttft | completion | tok/s |
|---|---|---|---|---|
| 640x360 英文描述（≤60 tok） | 327 | **5988 ms** | 33 | 2.7 |
| 640x360 文字+颜色（≤40 tok） | 331 | **6012 ms** | 32 | 4.1 |
| 1280x720 全屏尺寸（≤60 tok） | 1224 | **25768 ms** | 39 | 7.2 |

对照（同机 hybrid，SmolVLM2-2.2B）：640x360 冷图 ttft 6.37/6.56s、生成 11.5/11.7 tok/s；1280x720 ttft 15.17s。
→ **Qwen2.5-VL-3B 理解/中文强很多，但生成更慢（2.7–7.2 tok/s）；图片编码成本随分辨率陡增**。

lead 直接 HTTP 实测（中文，全部正确）：

| 图 | 问题 | 回答 | 耗时 |
|---|---|---|---|
| 中文 UI | 标题+按钮文字 | "标题：账户设置 按钮文字：保存、取消" | 5.7s |
| 验证码 A7K9 | 读出字符 | "A7K9" | 2.4s |
| 游戏 HUD（血条 70%） | 有什么+血条百分比 | "…血条长度大约占了红色部分的三分之二" | 11.5s |
| 数字表格 | 第一行三个数字 | "42 17 93" | 3.8s |
| 真实屏幕 640x400 | 是什么界面/按钮 | "网页界面，按钮：对话、权限、统计" | 4.4s |

Agent 端到端（hybrid）：规划模型 `deepseek-flash`（云）+ `<vlm model=qwen2.5-vl-3b>`（本地）→ **21s 完成**。

> **关键优化：`option vlm_max_width`**。0.9.7 默认 1280 时，CPU 上 1280x720 冷图编码/预填约 **26s**；
> 截到 640–800 宽时 <vlm> 一次约 **5–7s**（且识别中文 UI/验证码已经够用）。建议 hybrid + CPU 机器把
> `Public\config.txt` 的 `option vlm_max_width` 调到 **640~800**；真实使用每张截图都不同，请按"冷图片"估算 ttft，
> 不要按缓存命中后的几十 ms 估算。高频视觉仍走本地 CV/OCR（毫秒级），<vlm> 只做低频"画面理解"。



- `--profile local`（AgentOptions.localProfile）：**精简 system prompt（≤1200 tokens）+ 每步 1 个工具调用 + 短思考**；
- 视觉问题要短、要具体、要限制回答长度（模板见 `docs/LOCAL_VLM_PROMPTS.md`）；
- 长任务用 `<board_set>` 把中间结论外置，避免模型"忘记"；
- 需要高质量画面理解时，临时切回云端模型（`route vision flash`），或换 quality 档位。

---

## 6. 常见问题

| 现象 | 原因 / 处理 |
|---|---|
| `llama-server` 启动即退出 | 看 `UserData\logs\local_model_*.log`；常见：模型路径错、`-c` 超过模型训练上下文、RAM 不足（关掉浏览器） |
| `available()` 返回 false | `route vision` 没指向 vision 类型模型；`config.txt` 里必须写 `vision` 类型行 |
| `<vlm>` 返回本地回退 | 视觉服务未启动/端口不通：`local_model.ps1 -Action status` |
| hybrid 模式语言还是走本地/报错 | config 里还有 `route chat local-text`：`-Action config -Mode hybrid` 会清掉并让语言走云 |
| hybrid 模式视觉没生效 | `route vision local-vl` 是否写了 / 8081 是否在跑：`-Action status` + `-Action config -Mode hybrid` |
| bench 测不了（文本服务没起） | hybrid 没有本地文本服务，`-Action bench -Mode hybrid` 会自动改测**本地视觉**；全本地才测文本 |
| 视觉很慢（一张截图 5-15s） | CPU 图片编码是主要耗时（640x360≈6s，1280x720≈15s）；复杂高频视觉改用本地 CV/OCR 或云视觉 |
| 模型下载 404 | 镜像 URL 变更；更新 `scripts\local_model.ps1` 里的 URL 表，或用 `-ModelSet tiny` 先跑通 |
| CPU 占用 100% 但很慢 | 线程数太高（>物理核数）会争抢；`-Threads 12~16`；关掉其他重负载 |
| 回答夹杂英文/格式乱 | 小模型通病：`--profile local` + 短问题；视觉问句建议英文短句；必要时 quality 档位 |
| AVX2 不支持的老 CPU | 编译时加 `-DGGML_AVX=ON -DGGML_AVX2=OFF`，或换 tiny 模型 |

---

## 7. 与云 API 的关系

- 本地是**默认离线路径**；配置里保留云模型（DeepSeek 等）时，可随时用路由切换：
  - 全本地：`lc config`（脚本写入本地路由）
  - 混合（推荐游戏）：规划/复杂理解用云，侦察高频用本地小模型——省钱且快
- 没有本地模型、也没有云 key 时：Paperclip 仍可运行（本地视觉引擎 + 本地回退），但规划不可用；`paperclip_doctor` 会明确提示。

---

## 8. 本机部署记录（2026-11-16，Windows 10 / Xeon E5-2673 v4 20C/40T / 16GB / 纯 CPU）

### 8.1 网络/镜像实测（决定下载耗时）

| 源 | 实测速度 | 用途 |
|---|---|---|
| **modelscope.cn** | 单连接 **~1.3–2.0 MB/s** | **模型首选**（Qwen 0.5/1.5/3B、SmolVLM2-2.2B/500M、Qwen2.5-VL-3B 的 GGUF 全都有） |
| hf-mirror.com | ~100 KB/s（且多次卡在 0 字节） | 模型兜底 |
| codeload.github.com | ~20 KB/s（41MB 源码 ≈ 35 分钟；不支持 Range 断点） | 源码编译兜底（很慢） |
| **gh-proxy.com**（llama.cpp 预编译 zip） | ~46–49 KB/s（24MB ≈ 9 分钟） | **llama.cpp 二进制首选** |

**关键坑**：不要多个大文件并发下载——本机实测 3–4 个 curl 并发时每个被压到 ~50 KB/s，总吞吐反而低于单连接顺序下载。
`local_model.ps1 -Action setup` 用**顺序下载**（单个文件内支持 `.part` 断点续传；服务器不支持 Range 时自动从头重下）。

### 8.2 实际部署组合（b12441 预编译 + ModelScope 模型）

- llama.cpp：`llama-b12441-bin-win-cpu-x64.zip`（CPU 版，含 AVX2 运行时调度，24MB）解压到
  `D:\paperclip_project\local_ai\bin\`（`llama-server.exe` + 依赖 DLL）。**优先用预编译，源码编译只作最后兜底**
  （`local_model.ps1 -Action setup` 的检测顺序：`bin\llama-server.exe` 已存在 → 复用预编译 zip（含 lead 下好的
  `local_ai\dl\llama-cpu.zip`）→ gh-proxy 预编译下载 → 最后才 codeload 源码 + cmake 编译）。
- 模型（`D:\paperclip_project\local_ai\models\`）：
  - **hybrid（推荐）**：`Qwen2.5-VL-3B-Instruct-Q4_K_M.gguf`（约 1840MB，视觉主模型，上游大写命名）
    + `mmproj-Qwen2.5-VL-3B-Instruct-f16.gguf`（约 1276MB，视觉投影器 f16 质量最好）
  - 全本地/旧组合：`qwen2.5-1.5b-instruct-q4_k_m.gguf`（约 1066MB，文本）、
    `smolvlm2-2.2b-instruct-q4_k_m.gguf`（约 1061MB，视觉）、`mmproj-smolvlm2-2.2b-q8_0.gguf`（约 565MB）
  - 可选更强：`Qwen2.5-VL-7B-Instruct-Q4_K_M.gguf`（4466MB）+ `mmproj-Qwen2.5-VL-7B-Instruct-f16.gguf`（1291MB），
    RAM ~10GB，`-ModelSet vl7b` 才下载，不默认。
- 启动参数（脚本等价）：

```powershell
# hybrid（推荐）：只起视觉 8081，语言走云 API
llama-server -m models\Qwen2.5-VL-3B-Instruct-Q4_K_M.gguf `
  --mmproj models\mmproj-Qwen2.5-VL-3B-Instruct-f16.gguf -c 4096 -t 16 `
  --host 127.0.0.1 --port 8081 --no-webui

# full-local 文本 8080（-t 16 = min(16, 逻辑核/2)，-c 4096）
llama-server -m models\qwen2.5-1.5b-instruct-q4_k_m.gguf -c 4096 -t 16 `
  --host 127.0.0.1 --port 8080 --no-webui --metrics
```

- 不使用 GPU（GTX 660 2GB 无现代 CUDA 支持）；全部 CPU 推理。
- RAM：hybrid 只占视觉 ≈4GB（16GB 机器宽松）；full-local 文本+视觉 ≈5.8GB（16GB 机器只剩 0.3-0.9GB）。
  RAM 紧张时用 `-Mode hybrid` 只起视觉，或 full-local 下 `-Action start -SkipVision` 只起文本。

### 8.3 运行时文件与端口

| 内容 | 路径 |
|---|---|
| 文本服务日志 | `UserData\logs\local_model_text.log` / `.err.log` |
| 视觉服务日志 | `UserData\logs\local_model_vision.log` / `.err.log` |
| PID / 元数据 | `UserData\local_model\{text,vision}.pid` + `.json`（pid/端口/模型/启动时间） |
| 基准结果 | `UserData\bench_local_llm.txt` |
| 端口 | 文本 `127.0.0.1:8080`、视觉 `127.0.0.1:8081`（仅本机） |
| 配置块 | `Public\config.txt` 末尾：hybrid 用 `# === HYBRID: LOCAL VISION + CLOUD LLM === ... # === END HYBRID ===`；full-local 用 `# === LOCAL MODELS ... # === END LOCAL MODELS ===`（`-Action config` 维护，先备份 `.bak_local`） |

### 8.4 脚本动作速查

| 动作 | 作用 |
|---|---|
| `setup` | 缺什么补什么（llama.cpp 二进制 → 模型），幂等；`-Mode hybrid` 只装视觉模型、`-Mode full-local` 装文本+视觉；**默认不联网**，首次部署必须显式 `-Download` |
| `start` | 按 `-Mode` 启动：hybrid 只起视觉 8081（`-SkipText` 等价）、full-local 起文本 8080+视觉 8081；`-SkipVision` 只起文本；已就绪则跳过（幂等） |
| `stop` | 按 pid 文件结束 + 兜底清理监听 8080/8081 的 llama-server |
| `status` | 端口健康/模型名/RSS/系统可用内存/模型文件/**配置模式（hybrid/full-local/cloud）**；内存 <1GB 会 WARN |
| `chat` | 单次 `/v1/chat/completions`（**仅 full-local**：hybrid 没有本地文本服务） |
| `bench` | full-local：文本 10/50/200 token 基准；**hybrid：自动改测本地视觉**（640x360 + 1280x720 冷图片，ttft/tok-s），写 `UserData\bench_local_llm.txt` |
| `config` | 幂等维护配置路由块：`-Mode hybrid`（视觉本地+语言云）/`-Mode full-local`（全本地）/`-Mode cloud`（删除块，纯云）；先备份 `config.txt.bak_local`；同步 `build\bin` 副本 |

### 8.5 本机补充实测（2026-11-16 23:2x，双服务同时加载）

| 项目 | 实测 |
|---|---|
| `-Action chat`（"用一句话说明你能做什么"，max_tokens=100） | 总耗时 **1895ms**，completion 17 tok → **≈9.0 tok/s**；回答为中文且切题 |
| `-Action bench`（`-t 16 -c 4096`，视觉服务同时占用 4GB） | ttft **195 / 271 / 390 ms**；10/50/200 token 用例生成 **8.3 / 8.6 / 7.2 tok/s**（200 token 用例模型提前 EOS，实测 94 tok/13.0s） |
| `-Action status` | 文本 8080 `qwen2.5-1.5b-instruct-q4_k_m.gguf` RSS **1199MB**；视觉 8081 `smolvlm2-2.2b…` RSS **4040MB**；总 RSS **5239MB**；可用内存 **0.9GB → WARN** |
| `paperclip_doctor.exe` | **PASS=29 WARN=2 FAIL=0**；第 7 节本地模型：llama-server 版本 OK、balanced 模型 3/3、8080/8081 就绪、配置已切本地 |
| 高负载说明 | 双服务同时加载时可用内存 <1GB，速度比只开文本时低 10–25%（7.2 vs 11.0 tok/s）；跑 bench/评测建议先 `-Action start -SkipVision` 或停掉视觉服务 |

### 8.6 交付物（便携包）
`.\scripts\package.ps1 -SkipProbes -Zip` 生成的 dist **已包含**本地模型相关文件：
`scripts\local_model.ps1`（用户拿到包可直接起本地模型）、`docs\LOCAL_MODEL.md`、`docs\VISION_GUIDE.md`、`docs\LOCAL_VLM_PROMPTS.md`；
`Public\config.txt` 脱敏后仍保留本地路由块（`local-text/local-vl` + `route`，key 为 `no-key` 不脱敏），
只有云模型行的真实 key 被替换成 `sk-REPLACE_ME`。打包脚本会校验并打印
`dist config keeps local routing block (route vision local-vl, no-key)`。




---

## 9. 推荐模式实测：本地强视觉 + 云端语言（hybrid，2026-11-17）

**Qwen2.5-VL-3B-Instruct**（Q4_K_M 1840MB + mmproj f16 1276MB）在 CPU 上跑 8081，
语言模型继续用云 API（DeepSeek flash/pro）。

### 直接测试（中文提问，全部正确）

| 图片 | 问题 | 回答 | 耗时 / tokens | 速度 |
|---|---|---|---|---|
| 中文 UI（账户设置/保存/取消） | 读出标题和按钮文字 | "标题：账户设置 按钮文字：保存、取消" | 5.7s / 234+12 | 2.1 tok/s |
| 验证码（A7K9） | 读出 4 位字符 | **"A7K9"**（精确） | 2.4s / 121+5 | 2.05 tok/s |
| 游戏 HUD（血条 70%） | 有什么+血条百分比 | "…血条长度大约占了红色部分的三分之二"（≈66%） | 11.5s / 239+56 | 4.9 tok/s |
| 数字表格 | 第一行三个数字 | **"42 17 93"**（精确） | 3.8s / 161+9 | 2.4 tok/s |
| 真实屏幕 640×400 | 是什么界面/按钮 | "网页界面，按钮：对话、权限、统计"（真实 UI 中文识别） | 4.4s / 124+19 | — |

### 关键提速技巧：`<vlm target="元素">`（实测 701ms）

问"某个按钮上写什么"时，不要传全屏/大区域，传 `target` 让本地 UI 定位器裁剪：

```xml
<vlm prompt="按钮上写的什么字？" target="保存"/>
→ 定位到 button "保存" @(751,438 130x56) → 只把 130x56 裁给 Qwen → 回答 "保存" / 701ms / 52+2 tokens
```
对比：同一问题 `region="0,0,1280,720"` → 6-8s 且常答"不确定"。**元素级问题一律用 target；只有整块画面/游戏/验证码图才用 region（≤640 宽）。**

### Agent 端到端（hybrid）

```
paperclip.exe "用 vlm 看屏幕左上角区域 0,0,640,400，告诉我是什么界面、有什么按钮"
→ 规划模型: deepseek-flash（云）
→ <vlm> model=qwen2.5-vl-3b → "这个区域是一个网页界面。可见的按钮文字有：对话、权限、统计。"（4.4s）
→ 全程 21s / 4 步
```

### 资源与速度

| 项目 | 数值 |
|---|---|
| 视觉服务 RSS | **4.6GB**（模型 1.8G + mmproj 1.3G + KV/运行时） |
| 启动时间 | 5s 就绪 |
| 单问延迟 | **2.4–11.5s**（图片编码+prefill 主导，2-5 tok/s 生成） |
| 可用内存（16GB 机器，仅视觉服务） | ~3.3GB |
| 语言模型 | 云 API（DeepSeek flash/pro），不占本地内存 |

### 与 SmolVLM2-2.2B 对比

| 能力 | SmolVLM2-2.2B | **Qwen2.5-VL-3B** |
|---|---|---|
| 中文 UI 文字 | ❌（"保存"→"汉桑"） | ✅ 精确 |
| 英文/数字 | ✅ | ✅ |
| 中文回答 | ❌ 基本回英文 | ✅ 中文自然 |
| 游戏画面理解 | 一般 | ✅ 可用（血条/元素） |
| 单问延迟（320×200） | 5-7s | 2-6s（图片更大时 10s+） |
| 内存 | 3.8GB | 4.6GB |

**结论**：视觉用本地 Qwen2.5-VL-3B（强、中文好、可离线），语言用云端强模型（快、规划强、省钱省内存）——这是本机 16GB / 无现代 GPU 条件下体验最好的组合。

---

## 9. 便携包内置模型（Paperclip-v2-full，开箱即用）

用户要求"所有模型开箱即用、不需要再下载任何东西"：`.\scripts\package.ps1 -BundleModels -SkipProbes`
产出 `dist\Paperclip-v2-full\`（约 **3.35GB**，50 文件），把 **llama.cpp 运行时 + Qwen2.5-VL-3B 视觉模型**直接打进包里：

```
Paperclip-v2-full\
  paperclip*.exe, libcurl-x64.dll, Public\config.txt（HYBRID 路由，云 key 脱敏，vlm_max_width 800）
  local_ai\bin\      llama-server.exe + **整个 bin 目录的全部 DLL**（llama*.dll / mtmd.dll / ggml*.dll / libomp.dll 等，30+ 文件约 90MB）
  local_ai\models\   Qwen2.5-VL-3B-Instruct-Q4_K_M.gguf (1840MB) + mmproj-Qwen2.5-VL-3B-Instruct-f16.gguf (1276MB)
  scripts\local_model.ps1, docs\..., run_cli.bat / run_studio.bat / run_doctor.bat, README-运行说明.txt
  .package_ready    （JSON：生成时间/文件数/总大小/localAiBinFiles/localAiModels——用于确认包完整）
```

- **原子打包**：`package.ps1` 先写入 `dist\.staging-<name>-<rand>\`，全部校验通过后才 `Move-Item` 成正式目录，
  最后写 `.package_ready`。别人在打包过程中复制也不会拿到半成品（旧 staging 目录下次运行自动清理）。
- `scripts\local_model.ps1` 的 `LocalAiDir` 默认 = **脚本所在目录的上一级 `local_ai`**（便携包 → `<dist>\local_ai`；
  开发机 → `<repo>\..\local_ai`），包内 `start/status/bench/setup` 都用内置模型；**setup 检测到模型齐全时完全不联网**。
- `run_cli.bat` / `run_studio.bat` 先探测 `http://127.0.0.1:8081/v1/models`：未启动则用**绝对路径**
  `%SystemRoot%\System32\WindowsPowerShell\v1.0\powershell.exe` 调用 `scripts\local_model.ps1 -Action start -Mode hybrid`
  （内置模型，~5–10s 加载；PATH 精简也不受影响），再启动 CLI/Studio；CLI bat 先 `paperclip.exe --selftest`，
  通过后无参数进交互、有参数直接执行。
- 手动控制：
  ```powershell
  .\scripts\local_model.ps1 -Action start -Mode hybrid   # 只起视觉 8081（内置模型）
  .\scripts\local_model.ps1 -Action status               # 模型/RSS/内存/配置模式
  .\scripts\local_model.ps1 -Action stop                 # 停止
  .\scripts\local_model.ps1 -Action bench -Mode hybrid   # 内置 Qwen 视觉基准（冷图片 ttft/tok-s）
  ```
- `paperclip_doctor.exe` 第 7 节识别"**内置模型**"：`检测到内置本地视觉模型（便携包自带 local_ai\models，无需下载）` 并 PASS。
- 体积：local_ai ≈ 3.1GB（模型 3.04GB + 运行时 ~90MB）；**默认不生成 zip**（3.2GB 压缩慢、收益低），直接拷文件夹；
  确实要 zip 时加 `-Zip`（会提示较慢）。不含 SmolVLM2/Qwen1.5B（省 ~2GB）；full-local 文本小模型需另行
  `-Action setup -Mode full-local -Download`。
- 干净环境验收（`%TEMP%\pc-full-test2`，PATH 只留 system32/Windows）：`run_cli.bat` 自动启动内置 8081 + selftest 通过、
  `Invoke-RestMethod http://127.0.0.1:8081/v1/models` 返回 Qwen2.5-VL-3B、`paperclip.exe` 真机 `<vlm>` 请求成功
  （语言走云需临时拷真实 key，验证后 restore 脱敏 config，dist 内不留 key）、`paperclip.exe --selftest` 通过。

---

## 10. 按电脑性能选择视觉档位（用户可选）

内置包默认 **vl3b（Qwen2.5-VL-3B）**；其他档位用 `-Action download-models` 按需下载（只下载不启动），
`-Action list-models` 可查看已下载状态、文件大小、建议内存与速度。

| 档位 | 视觉模型 | 文件大小 | 建议内存 | 速度（CPU） | 适用 |
|---|---|---|---|---|---|
| tiny | SmolVLM2-500M Q8 + mmproj | ~0.5GB | ≥2GB | 最快，单问 2–4s | 老机器/简单画面 |
| balanced | SmolVLM2-2.2B Q4 + mmproj | ~1.6GB | ≥3GB | 单问 5–10s | 轻量省内存 |
| **vl3b（默认/内置）** | Qwen2.5-VL-3B Q4 + mmproj f16 | ~3.0GB | ≥6GB | 实测 2–12s（RSS 4.6GB） | 中文 UI/验证码/表格/游戏画面 |
| quality | 同 vl3b 视觉 + 本地 3B 文本 | ~6.1GB | ≥8GB | 视觉同 vl3b（仅 full-local） | 完全离线 |
| vl7b | Qwen2.5-VL-7B Q4 + mmproj f16 | ~5.6GB | ≥12GB（建议总内存 ≥16GB） | 约 1.5–2x 慢 | 更强画面理解 |
| minicpm | MiniCPM-V 2.6 Q4 + mmproj f16 | ~5.3GB | ≥10GB | 10–30s（8B 很慢） | 仅标注/离线 OCR（OCR 强） |

```powershell
.\scripts\local_model.ps1 -Action list-models                      # 档位表 + 已下载/内置/建议内存
.\scripts\local_model.ps1 -Action download-models -ModelSet vl7b   # 只下载不启动
.\scripts\local_model.ps1 -Action stop
.\scripts\local_model.ps1 -Action start -Mode hybrid -ModelSet vl7b
.\scripts\local_model.ps1 -Action status                           # 当前档位/建议内存（不足会 WARN）
```

- 下载走 **ModelScope API 端点** `https://modelscope.cn/api/v1/models/<owner>/<repo>/repo?Revision=master&FilePath=<file>`
  （单连接顺序下载、`.part` 原子改名、单实例锁；**不用 `-C -`**，签名 URL 不支持 Range）。
- ModelScope 仓库：Qwen2.5-VL-7B=`ggml-org/Qwen2.5-VL-7B-Instruct-GGUF`，
  MiniCPM-V 2.6=`OpenBMB/MiniCPM-V-2_6-gguf`（文件 `ggml-model-Q4_K_M.gguf` + `mmproj-model-f16.gguf`，
  本地保存为 `minicpm-v-2_6-q4_k_m.gguf` + `mmproj-minicpm-v-2_6-f16.gguf`）。
- 内置包会显示 `内置（无需下载）`；内存不足时 `status`/`list-models`/`doctor` 都会 WARN 并建议换小档位。
- vl7b/minicpm 在 16GB CPU 机器上很慢/吃紧，**不建议默认**；内置包只带 vl3b。
