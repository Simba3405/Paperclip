# Paperclip · 本地视觉优先的 Windows 电脑操作 AI

<p align="left">
  <img src="assets/branding/logo_256.png" width="88" alt="Paperclip">
</p>

**简体中文** | [English](README.en.md)

[![License: MIT](https://img.shields.io/badge/license-MIT-yellow.svg)](LICENSE)
[![Platform](https://img.shields.io/badge/platform-Windows%2010%2F11%20x64-blue.svg)](#依赖清单与检查)
[![C++20](https://img.shields.io/badge/C%2B%2B-20-informational.svg)](#21-编译)

> 当前版本 **v0.5.0**。本文档面向使用者与后续开发者；技术细节见 [架构文档](docs/ARCHITECTURE.md) 与 [视觉引擎设计](docs/VISION_ENGINE.md)。

Paperclip 以 **MIT 协议**开源 —— 见 [LICENSE](LICENSE)，第三方组件许可见
[THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md)。想参与开发先读 [CONTRIBUTING.md](CONTRIBUTING.md)。

---

## 1. 它是什么

Paperclip 让 AI 像人一样操作 Windows：看屏幕、找控件、点击、打字、验证结果。
与其他 computer-use 方案最大的区别是：**点击位置不是"猜"的，而是本地视觉引擎算出来的**。

```
用户目标
   │
   ▼
┌───────────── Agent 层（LLM）─────────────┐
│  自主循环：感知 → 决策 → 动作 → 验证 → 学习 │
│  24 个工具 / 宽容解析 / 上下文压缩 / 子Agent  │
└──────────────┬──────────────────────────┘
               │ 元素级指令（"点击 #6 保存按钮"）
               ▼
┌──────── 本地视觉引擎（无网络，纯本地）────────┐
│  DXGI 采集 → UIA 元素树 + Win32 控件 + OCR + CV │
│  → grounding 排序 → 精确动作 → 像素/状态验证     │
│  → 记忆学习 / 录制回放（串行任务、游戏）          │
└────────────────────────────────────────────┘
```

### 核心特性

| 能力 | 实现 |
|---|---|
| **精确元素定位** | UIA 元素树（可 Invoke，无需坐标）+ Win32 子窗口枚举（精确矩形/标题） |
| **视觉兜底** | 自研 CV（阈值/边缘/连通域/矩形检测/SWT 文本行）+ 本地 OCR（Windows.Media.Ocr，中英文） |
| **点击后验证** | 像素差异 + 元素状态 + 窗口变化三路证据，失败自动换候选重试 |
| **越用越准** | SQLite 记忆：同一 app 的同一查询命中成功元素后直接高置信度复用 |
| **串行任务/游戏** | 输入录制/回放宏 + 高帧率视觉循环（`runVisionLoop`） |
| **命令行优先** | 33 个工具：`ls/read/write/edit/grep/run` 等编码工具；策略上**能用 CLI 就不点界面** |
| **动态视力** | 运动检测 1080p **0.49-0.64ms/帧**（帧差+跟踪+速度/方向/场景切换）；高帧率区域采集 640x480 **1-2ms**、**60fps** sustained；`<watch/>` 工具 |
| **听力** | WASAPI 环回/麦克风采集 + 响度 + WAV + 本地 STT（SAPI 离线识别，中文 transcript）；`<listen/>` 工具 |
| **聊天工作台** | DSH 风格 Studio：会话 / Agent 创建 / token 统计 / 工作区 / 权限 / 视觉调试 |
| **零额外依赖** | C++17 + MinGW GCC 即可构建；OCR 用系统自带引擎 |

---

## 2. 快速开始

### 2.1 编译

```powershell
git clone <this-repo> paperclip; cd paperclip
.\scripts\build.ps1            # 全量构建（约 12 秒增量 / 首次约 60 秒）
```
产物在 `build\bin\`。要求：`g++`（MinGW-w64 GCC 13+）、`cmake`、`ninja` 在 PATH。

单独构建某个模块（快速迭代）：
```powershell
.\scripts\abuild.ps1 -Dir mywork -Target pc_vision   # 独立构建目录，避免多人/多任务冲突
```

### 2.2 配置模型

`Public/config.txt`（兼容 v1 格式）。**关键设计**：文本模型也能用 —— 视觉信息由本地引擎转成文本元素列表，
所以 `route vision` 指向文本模型同样能精确操作 UI（会自动不附加截图）。

```
# 文本模型（推荐：便宜、快；本地视觉引擎负责"看"）
text  flash  https://api.deepseek.com/v1  sk-xxx  deepseek-flash
text  pro    https://api.deepseek.com/v1  sk-xxx  deepseek-v4-pro
route vision  flash
route chat    flash
route coding  pro

# 如果有支持图片的多模态模型，把它声明成 vision 类型，引擎会自动附加截图
# vision main https://api.moonshot.cn/v1 sk-xxx moonshot-v1-8k-vision-preview
# route  vision main
option max_steps 30
option shot_width 1280
```

也支持 `Public/config.json`（v2，可覆盖视觉/Agent/Studio 参数）。

### 2.2.4 统一入口：聊天工作台（推荐）

```
build\bin\paperclip_studio.exe
```
打开后就是 DSH 风格的聊天工作台：在底部输入框写下目标，按 **Enter** 发送，Agent 会直接在这台电脑上执行（命令行优先，必要时操作界面），过程与结果实时显示在聊天流里：

| 区域 | 作用 |
|---|---|
| 左侧栏 | 工作区目录树、会话列表（自动保存/恢复/改名）、Agent 列表、token 统计 |
| 中间 | 聊天流：用户消息 / 助手回复 / 思考块 / 工具卡片（可展开看完整命令与输出） |
| 右侧 | Vision 实时画面 + 元素叠加、Files、Elements、OCR、Grounding、Log、Recorder、Benchmark、**权限** |
| 底部 | 多行输入（Enter 发送、Shift+Enter 换行）、dry-run 开关、发送/停止；`!命令` 直接执行 shell |

常用启动方式：

```powershell
.\build\bin\paperclip_studio.exe                                  # 正常打开
.\build\bin\paperclip_studio.exe --ask "统计当前目录有多少个 .cpp 文件"  # 启动即对话
.\build\bin\paperclip_studio.exe --dry-run                        # 只规划不真实操作（安全演示）
```

也可以继续用命令行（同一套 Agent）：

```powershell
.\build\bin\paperclip.exe "用命令行统计 src 目录下有多少个 .cpp 文件"
.\build\bin\paperclip.exe --audio "听一下现在有没有声音"
.\build\bin\paperclip.exe --dry-run "打开设置页面并关掉高对比度"
```

### 2.2.45 长任务与实时/游戏模式（无步数上限）

**没有硬性步数上限**了（`max_steps 0` = 无限），长任务由预算兜底：`max_tokens`（总 token）与
`max_minutes`（总时长），到达预算会以 `Stopped` 结束并给出原因。仍然可以 `--max-steps N` 手动限制。

**模型一轮 1-3 秒，按帧反应做不到**，所以内置了**本地实时环**：模型只做策略，本地以 30-60fps 感知+动作：

| 工具 | 作用 |
|---|---|
| `<describe/>` | 看**画面**（不是只看 UI 元素）：主色/亮度/细节密度/120ms 运动 —— 游戏、视频、canvas 也能"看" |
| `<template_save name="x" x=".." y=".." w=".." h=".."/>` | 把一块画面记成模板（按钮/怪物/血条），存 `UserData/templates/` |
| `<rule template="x" action="click|keypress|keydown|keyup" cooldown="300"/>` | 定义"命中即动作"的反应规则；也支持 `motion="0.02"` 画面变化触发 |
| `<play seconds="10" fps="30"/>` | 跑本地实时环：命中模板/运动就立刻点击/按键，返回帧率、动作数、首次反应耗时 |

实测（`probe_game`，14 项断言全过）：
- 合成画面 640x480：**55fps**，模板匹配 **13ms**，**首次反应 15ms**
- 真实桌面 640x480：**~26-30fps**，采集 0.7ms，匹配 5.6ms，单帧工作 14.5ms
- 运动触发规则：60fps 稳定触发

> 真正"理解画面内容"需要多模态模型：把 `Public/config.txt` 的 `vision` 模型换成支持图片的
> OpenAI 兼容 VLM（Qwen-VL / GLM-4V / GPT 等），`route vision <name>` 指过去即可，Agent 会自动附截图。
> DeepSeek 文本模型下，画面信息来自 `describe`/OCR/UIA/template 的本地文字化。

### 2.2.46 分层视觉 + 多智能体团队（游戏/验证码/复杂操作）

单模型"每步截图 → 识别 → 操作"的延迟是 1–3 秒，跟不上游戏节奏，也不适合"看整屏各处"。
Paperclip 的解法是**分层视觉 + 团队协作**：

```
L3 主 Agent（planner，强模型）        规划 / 拆任务 / 综合 / 最终动作
        │  spawn / send / board_set / wait
L2 子 Agent 团队（并行）             recon 侦察 · captcha-reader 读验证码 · fighter 战斗 · inputs 走位
        │  <vlm> 区域截图 → 廉价视觉模型
L1 视觉大模型（可配置廉价/免费 VLM）   "这张图里是什么/验证码要求什么/敌人在哪"
        │  只在需要理解内容时调用（1-3s），不放进帧循环
L0 本地引擎（0.5-150ms）             UIA 元素 / OCR / CV / 模板匹配 / 运动检测 / describe
```

- **L0 本地引擎**处理"找按钮、读文字、找相同图案、看运动"——精确、可验证、几乎免费，游戏帧循环靠它（30–60fps）。
- **L1 视觉大模型**只回答"图里是什么"这类**理解类问题**；按区域裁剪后上传（默认 ≤1280 宽），一次问一件事。
- **L2 子 Agent**每人负责一块区域/一个职责，可以互发消息、写共享黑板；彼此并行（UI 动作仍串行）。
- **L3 主 Agent**只做规划和综合，不亲自盯画面。

#### 人机验证（CAPTCHA）流程
```xml
<!-- 主 Agent 看到验证码 → 派侦察兵 -->
<spawn name="recon1" role="recon" region="0,0,1920,600">看页面提示文字和验证码要求</spawn>
<wait name="recon1"/>
<!-- 子 Agent 在内部： -->
<vlm prompt="这个验证码要求点击什么？图片里有哪些元素？" region="640,120,640,480" model="vision"/>
<send to="lead" text="要求点击包含红绿灯的图片；候选 9 张，红绿灯在左下"/>
<!-- 主 Agent 综合后行动 -->
<board_set key="captcha.answer" text="红绿灯"/>
<click x="820" y="420"/>
```

#### Minecraft 战斗（游戏）流程
```xml
<!-- 主 Agent：规划 + 派发，自己不做高频动作 -->
<spawn name="recon" role="recon" region="700,120,1100,760">持续观察敌人方位/血量，写黑板</spawn>
<spawn name="combat" role="fighter" model="fighter">根据黑板决定攻击/撤退，写黑板 plan.*</spawn>
<spawn name="inputs" role="inputs">执行走位/切武器按键，读黑板 plan.*</spawn>
<!-- recon 每 1-2 秒： -->
<template_save name="enemy_hp" x="820" y="140" w="240" h="10"/>
<describe region="700,120,1100,760"/>
<board_set key="combat.enemy" text="骑士 @ (980,420)，血量约 70%"/>
<!-- inputs 在本地实时环里执行（30-60fps，不经模型）： -->
<rule template="sword_ready" action="keypress" key="1" cooldown="500"/>
<play seconds="8" fps="30"/>
```

#### 配置（便宜/免费视觉模型）
```ini
# 任选一个 OpenAI 兼容的多模态端点（Qwen-VL / GLM-4V / Gemini Flash 等都有免费额度）
vision qwen-vl  https://dashscope.aliyuncs.com/compatible-mode/v1  sk-你的key  qwen-vl-max
route vision qwen-vl      # 视觉理解
route recon  qwen-vl      # 侦察子 Agent（可再用更便宜的）
route planner pro         # 主 Agent 用强模型
```
没配视觉模型时，`<vlm>` 自动返回**本地视觉回退**（describe/OCR/元素摘要），并明确标注，不会假装看到。

> 设计原则：**模型负责"想"，本地负责"看和做"**。模型每轮 1–3 秒只用于策略与理解；像素级反应交给本地引擎（30–60fps）。这样既跟得上游戏，又能真正"看懂画面"。

### 2.2.47 全本地模型模式（CPU，无云 API）

**不依赖任何云 API**，在普通电脑上用 CPU 跑小模型（默认 Qwen2.5-1.5B 文本 + SmolVLM2-2.2B 视觉）：

```powershell
.\scripts\local_model.ps1 -Action setup -ModelSet balanced   # 下 llama.cpp + 模型（仅首次，约 10-20 分钟）
.\scripts\local_model.ps1 -Action start                      # 文本 :8080 / 视觉 :8081
.\scripts\local_model.ps1 -Action config                     # 路由切到本地（自动备份 config.txt）
.\scripts\local_model.ps1 -Action status
.\build\bin\paperclip.exe --profile local "用命令行统计当前目录文件数"
```

| 档位 | 文本 | 视觉 | 运行内存 | CPU 速度 |
|---|---|---|---|---|
| tiny | Qwen2.5-0.5B Q4 | SmolVLM2-500M | ~1.2GB | 20–35 tok/s |
| **balanced（默认）** | Qwen2.5-1.5B Q4 | SmolVLM2-2.2B + mmproj | ~3.5GB | 12–20 tok/s |
| quality | Qwen2.5-3B Q4 | Qwen2.5-VL-3B + mmproj | ~6GB | 7–12 tok/s |

- `--profile local`（或 config `option profile local`）：每次只输出 1 个工具调用、去掉长章节与团队协议；system prompt 实测 **~954 tokens**（默认档 ~1,050，差距主要在协作协议而不是手册目录），弱模型也能稳定执行；
- 高频动作（游戏/连点）仍走 `<rule>/<play>` 本地实时环（30–60fps），不经过模型；
- 视觉理解走本地 VLM（`<vlm>`），没配/没启动时自动返回本地回退（describe/OCR/模板）；
- 详细说明（模型选择、速度账、排错、手动配置）：[docs/LOCAL_MODEL.md](docs/LOCAL_MODEL.md)。

### 2.2.5 一键跑全流程（推荐先跑这个）

```powershell
.\scripts\demo.ps1                    # 构建 + 单测 + 自检 + 8 个探针 + e2e + 真实窗口验收
.\scripts\demo.ps1 -RealAI            # 额外跑一个真实 DeepSeek 任务
.\scripts\demo.ps1 -RealAI -Studio    # 再额外跑 Studio 冒烟 + 截图
```
每步打印 PASS/FAIL，最后汇总；exit code 0 = 全部通过。

### 2.3 运行

```powershell
# 1) 本地自检（完全离线，不联网、不操作桌面）
.\build\bin\paperclip.exe --selftest

# 2) 视觉引擎检查（不需要 API key）
.\build\bin\paperclip_inspect.exe                      # 采集 + UIA/OCR/CV 概览
.\build\bin\paperclip_inspect.exe --query "保存"        # 看 grounding 候选排序
.\build\bin\paperclip_inspect.exe --bench 10           # 感知性能基准

# 3) 端到端验收（自建目标程序，验证真实点击/输入/验证闭环）
.\build\bin\paperclip_benchmark.exe --frames 3

# 4) 可视化工作台
.\build\bin\paperclip_studio.exe

# 5) 执行真实任务
.\build\bin\paperclip.exe "打开记事本，输入 Hello Paperclip，保存到桌面"
.\build\bin\paperclip.exe --dry-run "打开设置页面"      # 干跑：只规划不操作
.\build\bin\paperclip.exe --dry-run --max-steps 3 "用命令行查看当前目录有哪些文件"
.\build\bin\paperclip.exe --audio "听一下现在有没有会议声音，再看画面是否在动"
```

### 2.3.1 CLI 参数表

| 参数 | 说明 |
|---|---|
| `<目标>` | 任务目标（中英文均可，可含空格；不带目标时进入交互输入模式） |
| `--permission LEVEL` | 权限档：`read-only` / `workspace` / `full` / `auto`（默认按运行模式推断）。档位只决定「哪些动作要先问你」，不决定工具存不存在 |
| `--workspace DIR` | 开发/文件工作区目录（同时把该目录作为 workspace 档的写入边界） |
| `--allow-workspace-write` | 旧的写权限开关；等价于 `--permission workspace`，仅为兼容保留 |
| `--dry-run` | 干跑：不注入鼠标键盘、不执行 UI 动作，只输出规划与"将要执行的动作" |
| `--no-vision` | 纯文本模式：不初始化本地视觉引擎（只剩命令行/文件/耳朵工具可用） |
| `--audio` | 启用听力（系统声音/麦克风 + 本地语音识别，工具 `<listen>`/`<sound_level>`）；默认关闭 |
| `--max-steps N` | 最大步数（默认取 `option max_steps`，缺省 60） |
| `--model TASK` | 模型路由键（默认 `vision`，可指向 `text` 模型走纯文本决策） |
| `--inspect` | 打印视觉引擎概览（屏幕/元素/OCR/引擎统计），不跑 Agent |
| `--selftest` | 完全离线自检（解析器/上下文/配置/工具目录/自主循环/文件工具/DONE 回归），不联网、不操作桌面 |
| `--help` | 帮助 |

权限档：同一台机器上的动作分四类（读信息 / 写文件 / 命令行 / 操作桌面 / 访问网络），档位决定哪些类可以直接做、
哪些要先问你——**任何档位都不会让工具消失**，所以一个任务可以同时看屏、跑命令、改文件。

| 档位 | 直接执行 | 先询问 |
|---|---|---|
| `read-only` 只读 | 观察屏幕、读文件、联网 | 写文件、命令、桌面动作 |
| `workspace` 工作区内 | 上面全部 + 工作区内的写入 | 命令、桌面动作、工作区之外的写入 |
| `auto` 自动审查（默认） | 上面全部 + 桌面动作 | 命令、工作区之外的写入 |
| `full` 完全权限 | 全部 | 无 |

被问到时会弹窗（Studio）或打印三选一（CLI）：**允许一次 / 一直允许 / 拒绝**；「一直允许」在当前进程内有效，不落盘。
`--dry-run` 下不询问（没有动作真的会执行）。

配置文件写法（`Public/config.txt` 的 `option` 里，Studio 与 CLI 共用）：

```ini
option permission_mode auto       # read-only | workspace | full | auto（不写则按运行模式推断）
```

强制的附加限制仍然生效，与档位叠加：

```ini
option deny_tools run,key          # 直接禁用某些工具
option allow_ui 0                  # 禁止 UI 动作（只能命令行/文件）
option allow_shell 0               # 禁止 run
option allow_file_write 0          # 禁止 write/edit
option require_approval_ui 1       # 每个 UI 动作前都询问
option require_approval_shell 1    # 每条 shell 命令前都询问
option cli_first 0                 # 关闭"命令行优先"策略
```

---

## 便携运行（跨电脑）

把整个文件夹拷到**任意 Windows 10/11 x64** 机器即可运行，**不需要安装 MinGW/编译环境**：
随包 DLL 一共 8 个，按用途分三组（`objdump -p` 实测，22 个 PE 全扫过）：

- `libcurl-x64.dll` — **唯一给 C++ 主程序用的第三方 DLL**，`paperclip.exe` /
  `paperclip_doctor.exe` / `paperclip_qt_studio.exe` 都导入它。
- `Qt6Core/Gui/Widgets/Network.dll` — Qt 版工作台专用，只有 `paperclip_qt_studio.exe`
  和 Qt 插件导入。
- `libgcc_s_seh-1.dll` / `libstdc++-6.dll` / `libwinpthread-1.dll` — **Qt 官方预编译二进制
  自己带出来的** MinGW 运行时（Qt 用 MinGW 编译），不是我们的 exe 需要。

我们自己的 exe（含探针）把 MinGW 运行时**静态链接**进主体：`objdump -p paperclip.exe` 的
导入表里没有 `libwinpthread-1.dll` / `libstdc++-6.dll` / `libgcc_s_*.dll`。`objdump` 另外报的
`UxTheme.dll` / `d3d9.dll` / `SHCORE.dll` / `Normaliz.dll` 都在 `C:\Windows\System32` 里，
是 Win10/11 自带，不需要随包。这条线有守卫：`scripts\check_deps.ps1` 与 `package.ps1` 的
依赖扫描发现我们自己的 exe 引入 MinGW 运行时就**直接打包失败**。

**整个文件夹不能拆**：只拷 exe 会让 Qt 版工作台开不了界面（缺 `Qt6*.dll` 或
`platforms\qwindows.dll`）。只跑纯命令行的话，`paperclip.exe` + `libcurl-x64.dll` 就够。

### 打包

```powershell
.\scripts\build.ps1                 # 构建（含静态链接 MinGW 运行时）
.\scripts\package.ps1 -Zip          # 产出 dist\Paperclip-v0.5.0\ + dist\Paperclip-v0.5.0-<yyyyMMdd-HHmm>.zip
```

`package.ps1` 会：用 `objdump` 递归扫描所有 exe/dll 的导入，把"非 system32 的 DLL"自动收集进包（白名单只有
`libcurl-x64.dll`，出现其它非系统依赖或 MinGW 运行时泄漏会直接失败）；**自动脱敏** `Public/config.txt`
（真实云 API key → `sk-REPLACE_ME`，若检测到真 key 会中止，不会把 key 打进包；本地模型的 `no-key` 保持不变，
本地路由块会保留并校验）；附送 `scripts\local_model.ps1`（本地模型管理器）与 `docs\` 下的本地模型/视觉文档；
生成运行说明与 3 个 bat 启动器。

- **开箱即用包（内置模型，用户零下载）**：`.\scripts\package.ps1 -BundleModels -SkipProbes` 产出
  `dist\Paperclip-v0.5.0-full\`（约 **3.2GB**）：额外内置 `local_ai\bin\`（llama.cpp 运行时，objdump 依赖校验）
  + `local_ai\models\`（Qwen2.5-VL-3B Q4 1840MB + mmproj f16 1276MB），config 为 HYBRID 路由（vision/recon→local-vl）。
  `run_cli.bat` / `run_studio.bat` 会在 8081 未启动时自动 `-Action start -Mode hybrid`。默认只出文件夹（zip 慢且收益低，
  显式 `-Zip` 才打包）。

```
dist\Paperclip-v0.5.0\        # -SkipProbes 产物：92 个文件 / 284MB
  paperclip.exe  paperclip_inspect.exe  paperclip_doctor.exe  paperclip_uitarget.exe
  paperclip_qt_studio.exe      # Qt 6 可视化工作台（默认前端）
  probe_*.exe                  # 可选探针（默认随包，占 584MB；-SkipProbes 去掉后 92 文件 / 284MB）
  libcurl-x64.dll              # 唯一给我们自己的 exe 用的第三方 DLL
  Qt6Core.dll  Qt6Gui.dll  Qt6Widgets.dll  Qt6Network.dll
  libgcc_s_seh-1.dll  libstdc++-6.dll  libwinpthread-1.dll
                               # 上面 7 个 DLL 与下面 6 个插件目录由 windeployqt 部署（Qt 不走静态链接）
  platforms\  styles\  imageformats\  tls\  generic\  networkinformation\
  Public\config.txt            # 脱敏模板：把 sk-REPLACE_ME 换成你自己的 key（本地模型块用 no-key，可离线）
  Public\broker\ocr_worker.ps1 # OCR 兜底 worker（可选路径）
  scripts\local_model.ps1      # 本地模型管理器（全离线模式：setup/start/stop/status/chat/bench/config）
  docs\                        # 27 个 Markdown（本地模型 / 视觉 / 插件 / 实测验收等）
  assets\branding\             # logo（安装向导、关于页）
  plugins\                     # devtools / download / vscode，共 22 个文件
  UserData\                    # 运行数据（日志/记忆/截图），首次为空
  README.md  README.en.md      # 完整说明（简体中文 / English）
  README-运行说明.txt  README-EN.txt # 开箱即用运行说明（中文 / English）
  LICENSE  THIRD_PARTY_NOTICES.md  CONTRIBUTING.md
  .package_ready               # 打包清单：文件数与总字节，用来判断一个拷贝是否完整
  run_cli.bat  run_studio.bat  run_doctor.bat  download_models.bat
```

### 使用

1. 解压整个 zip（**必须整目录拷贝，不能只拷 exe**）。
2. 编辑 `Public\config.txt`，把 `sk-REPLACE_ME` 替换成你的 API key（不填也能跑本地自检）。
3. 双击 `run_cli.bat`（离线自检）/ `run_studio.bat`（可视化工作台）；
   打不开或怀疑环境缺东西时双击 `run_doctor.bat`（等价 `paperclip_doctor.exe`）。

### 依赖清单与检查

| 类别 | 内容 |
|---|---|
| 随包 DLL（共 8 个） | `libcurl-x64.dll`（HTTP，3.4MB）＋ Qt 版专用 `Qt6Core`/`Qt6Gui`/`Qt6Widgets`/`Qt6Network.dll` ＋ Qt 自带的 `libgcc_s_seh-1`/`libstdc++-6`/`libwinpthread-1.dll` |
| MinGW 运行时 | 我们自己的 exe **静态链接**（objdump 已验证无 `libwinpthread-1.dll`/`libstdc++-6.dll`/`libgcc_s_*.dll`）；随包那三个只供 Qt DLL 用 |
| 系统 DLL（Win10/11 自带） | `d3d11` / `dxgi` / `d3dcompiler_47`（采集+Studio）、`uiautomationcore`（UIA）、`ksuser`/`winmm`（音频）、`bcrypt`/`crypt32`（TLS）、`runtimeobject`/`windowsapp`（WinRT，可选） |
| 系统要求 | Windows 10/11 x64；DXGI 建议 Win10；OCR 需 Win10 1809+ |

```powershell
.\scripts\check_deps.ps1      # 可复用自检：objdump 扫描 build\bin\*.exe
                              # 发现 MinGW 运行时泄漏/未白名单非系统 DLL 时 exit 1
```

`paperclip_doctor.exe` 逐项输出 **PASS / WARN / FAIL + 修复建议**（系统/DLL/采集/UIA/OCR/音频/配置/写权限），
退出码 `0` = 无 FAIL（WARN 允许，如"未填 key"），`1` = 有 FAIL；`--quick` 跳过较慢的 UIA/OCR/音频探测。

### 实测（本机，模拟干净机器：`PATH=C:\Windows\System32;C:\Windows`）

| 检查 | 结果 |
|---|---|
| `objdump -p paperclip.exe` 非系统依赖 | **只有 `libcurl-x64.dll`**（无 libwinpthread/libstdc++/libgcc） |
| `paperclip.exe --selftest`（dist / 干净 PATH） | **68 项检查 0 失败**，exit 0 |
| `paperclip_doctor.exe`（dist / 干净 PATH） | **PASS=23 WARN=3 FAIL=0**，exit 0（WARN：模板 key、WinRT 可选 DLL） |
| `paperclip_studio.exe --frames 60`（dist / 干净 PATH） | **exit 0**（60 帧后自动退出） |
| zip 解压后再跑 selftest | **68 项 0 失败**，exit 0 |
| 包大小 | 默认 107 文件 / 842MB（zip 250MB）；`-SkipProbes` 后 92 文件 / 284MB（zip 88MB），安装包 77MB |

### 常见报错

| 现象 | 原因 / 解法 |
|---|---|
| 缺少 `libcurl-x64.dll` | 只拷了 exe；**整目录拷贝/重新解压完整包**（DLL 必须和 exe 同级） |
| 缺少 `Qt6Core.dll` / `libwinpthread-1.dll` / `libstdc++-6.dll` / `libgcc_s_*.dll` | 只拷了 exe、没拷整目录；或用的是旧版（未静态链接）exe。**整目录拷贝/重新解压**，别混用旧文件 |
| UIA 不可用 / grounding 变慢 | Win10/11 自带 UIAutomation；doctor 报缺失则升级/修复系统。引擎会降级到 Win32 子窗口+CV+OCR |
| OCR 初始化失败 | 设置 → 时间和语言 → 语言 → 添加语言 → 中文(简体)；装完重启程序 |
| `UserData 不可写` / 配置无法保存 | 别放 Program Files，移到 `D:\Paperclip` 等可写目录（doctor 会提示） |
| 远程桌面/虚拟机里 DXGI 采集不可用 | 自动回退 GDI 截图（帧率低但可用） |
| SmartScreen / 杀软拦截 | 程序未签名，选"更多信息 → 仍要运行"或加信任 |

> 安全提醒：`Public/config.txt` 里有你的 API key，**不要**把它单独发出去。`package.ps1` 生成的包会自动脱敏；
> 自己手动拷包时也请用模板重新填，不要直接把开发目录里的 config.txt 发给别人。

---

## 推荐：本地强视觉 + 云端语言（hybrid）

一句话：**规划/对话用云 API（DeepSeek flash/pro，强且快），视觉理解用本地强模型（Qwen2.5-VL-3B）**。
云 LLM 负责"想"，本地 VLM 负责"看"——省 token（截图不出网）、隐私好、断网也能识别画面，
中文 OCR/UI/游戏画面比 SmolVLM2 强很多（中文文字仍建议优先用本地 Windows OCR）。

```powershell
# 首次（下载 llama.cpp 预编译 + Qwen2.5-VL-3B 模型 ≈3.1GB；下载默认关闭，必须显式 -Download）
.\scripts\local_model.ps1 -Action setup -Mode hybrid -Download
.\scripts\local_model.ps1 -Action start -Mode hybrid     # 只起视觉 8081（不占文本模型 ~1.3GB 内存）
.\scripts\local_model.ps1 -Action config -Mode hybrid    # vision/recon -> local-vl；语言 -> 云 flash/pro
.\scripts\local_model.ps1 -Action status                 # 端口/模型/RSS/可用内存/配置模式
.\scripts\local_model.ps1 -Action bench -Mode hybrid     # 本地视觉 ttft/tok/s（含 1280x720 全屏尺寸）

# 之后正常运行（语言走云、视觉走本地，paperclip 需重启才会重新读 config）
paperclip.exe "用命令行列出当前目录里的文件"
paperclip.exe "看一下屏幕上是什么"
```

- 语言模型仍需在 `Public\config.txt` 填 DeepSeek（或其它）API key；本地视觉用 `no-key`（llama-server 不校验鉴权）。
- **路由与代码对齐**：CLI/Studio/AgentOptions 的默认 planning 路由是 `chat`（走云 DeepSeek），`<vlm>`/视觉侦察显式走
  `route vision`（本地 Qwen2.5-VL-3B）。`-Action config -Mode hybrid` 正是按这个约定写块：
  `chat/planner/coding/fighter/synth → 云 flash/pro`，`vision/recon → local-vl`（不会把语言误切到本地小模型）。
- 内存：视觉 Qwen2.5-VL-3B ≈ **4.6–4.9GB**（实测 RSS 4850MB；比全本地"文本+视觉"双服务还省 ~1GB），16GB 机器宽松。
- 视觉实测（Qwen2.5-VL-3B，CPU `-t 16`，冷图片）：640x360 冷图 ttft **≈6.0s**、生成 2.7–4.1 tok/s；
  1280x720 全屏冷图 ttft **≈25.8s**、7.2 tok/s；中文 UI 5.7s / 验证码 2.4s / HUD 11.5s / 数字表格 3.8s / 真实屏幕 4.4s（全部正确）。
  Agent 端到端：云 `deepseek-flash` 规划 + 本地 `qwen2.5-vl-3b` 视觉 → **21s 完成**。
- **重要优化**：CPU 机器建议把 `Public\config.txt` 的 `option vlm_max_width` 从 1280 调到 **640–800**，
  `<vlm>` 一次从 ~26s 降到 **5–7s**（识别中文 UI/验证码够用）；高频视觉用本地 CV/OCR（毫秒级），`<vlm>` 只做低频画面理解。
- 想更小更快：`-ModelSet tiny`（SmolVLM2-500M 视觉）；想更强：`-ModelSet vl7b`（Qwen2.5-VL-7B，RAM ~10GB，16GB 机器吃紧）。
- 完全离线/不想用云 key：用下面的「全本地模式」。
- 切回纯云：`-Action config -Mode cloud`（删除本地路由块，先备份）。

---

## 全本地模式（CPU，无云 API，可选）

用 **llama.cpp + 小模型（纯 CPU 推理，不用 GPU）** 在普通电脑上跑完整流程，**完全离线、不需要任何云 API key**。
Paperclip 的架构本来就是为"弱模型 + 本地视觉引擎"设计的：高频、精确定位交给 L0 本地引擎（UIA/OCR/CV，0.5–150ms），
模型只做低频的规划与画面理解（1–3s 也可接受）。所以 1.5B 文本 + 2B 视觉模型就够用。

### 一键部署（首次 15–30 分钟，耗时基本都在下载）

```powershell
.\scripts\local_model.ps1 -Action setup -Mode full-local -Download   # 首次：下载 llama.cpp（预编译优先）+ 文本/视觉模型；默认不联网，必须显式 -Download
.\scripts\local_model.ps1 -Action start -Mode full-local    # 启动 文本 127.0.0.1:8080 + 视觉 127.0.0.1:8081 两个 llama-server
.\scripts\local_model.ps1 -Action config -Mode full-local   # 把模型路由切到本地（先备份 Public\config.txt → config.txt.bak_local）
.\scripts\local_model.ps1 -Action status    # 端口健康 / 模型名 / RSS / 系统可用内存
.\scripts\local_model.ps1 -Action bench     # 文本 ttft / tok/s 基准 → UserData\bench_local_llm.txt
.\scripts\local_model.ps1 -Action chat -Prompt "你好"   # 单次对话实测
.\scripts\local_model.ps1 -Action stop      # 停止（按 PID 优雅结束 + 兜底清理监听 8080/8081 的 llama-server）
```

- 全部幂等：已下载/已启动/已编译的自动跳过；模型下载用 `.part` 完成才改名，并内置下载锁（防多实例并发写坏文件）。
- **默认不联网**（只有加 `-Download` 才下载，避免误触发）；下载镜像：模型 `modelscope.cn` 的 **API 端点**
  （本机实测 **1.2–3.2MB/s**，比 resolve 链接快 ~3 倍），失败回退 `hf-mirror.com`（~100KB/s）；
  llama.cpp 用 `gh-proxy` 预编译 zip（24MB ≈ 9 分钟），拿不到才源码编译（codeload 很慢，最后兜底）。
- 起服务后 `paperclip.exe` / `paperclip_studio.exe` **需重启**才会重新读 config。

### 模型档位（`-ModelSet tiny|balanced|quality`，默认 balanced）

| 档位 | 文本模型 | 视觉模型 | 磁盘 | 运行 RAM | CPU 速度（本机实测 / 参考） | 适用 |
|---|---|---|---|---|---|---|
| **tiny** | Qwen2.5-0.5B-Instruct Q4 | SmolVLM2-500M Q8 + mmproj | ~0.7GB | ~1.2GB | 约 20–35 tok/s（参考） | 老机器/简单任务 |
| **balanced（默认）** | Qwen2.5-1.5B-Instruct Q4_K_M | SmolVLM2-2.2B Q4 + mmproj Q8 | ~2.6GB | ~3.5GB | 文本 **8.3–11.0 tok/s（实测）**；视觉 **≈3.5 tok/s（实测）** | 日常使用：UI/验证码/轻游戏 |
| **quality** | Qwen2.5-3B-Instruct Q4_K_M | Qwen2.5-VL-3B Q4 + mmproj Q8 | ~5GB | ~6GB | 约 7–12 tok/s（参考） | 复杂画面理解 |

本机（Xeon E5-2673 v4 20C/40T、16GB、Win10）实测（llama.cpp b12441 CPU，`-t 16 -c 4096`）：
- 文本 Qwen2.5-1.5B Q4_K_M：**8.3–11.0 tok/s**（`-Action bench` ttft ≈ **0.20 / 0.27 / 0.39s**；10/50/200 token 用例）；
  一句 30 字回答约 2–4s；agent 真机「用命令行列目录」**2 步 / 4.6s / Done**。
- 视觉 SmolVLM2-2.2B + mmproj Q8：**≈3.5 tok/s**；320x200 问句 7.4s（215+26 tok），全屏问一句 19.5s（692+16 tok）。
  中文文字识别弱（"保存"→"汉桑"）→ 文字请用本地 Windows OCR，VLM 只做画面理解。
- 内存：文本 RSS 1.2–1.9GB + 视觉 3.9–4.0GB ≈ **5.2–5.8GB**；16GB 本机两个都开只剩 **0.3–0.9GB** 可用
  （`-Action status` 在 <1GB 时 WARN）→ RAM 紧张用 `-Action start -SkipVision` 或 16GB+ 内存。
- 完整数据见 [docs/LOCAL_MODEL.md](docs/LOCAL_MODEL.md) §5/§8 与 `docs/STATUS.md`。

### 离线、安全与混合使用

- 全离线：llama-server 只监听 `127.0.0.1`，不发外网请求；本地模型在 config 里用占位 key `no-key`（llama-server 不校验鉴权）。
- 混合（推荐游戏）：`Public/config.txt` 里保留云模型行，`route` 可随时改回云端；`-Action config` 只替换标记块
  （`# === LOCAL MODELS ... # === END LOCAL MODELS ===`），不删除云端配置，且先备份 `config.txt.bak_local`。
- 没有本地模型也没有云 key：Paperclip 仍可运行（本地视觉引擎 + CV/OCR/模板回退），但规划模型不可用；
  `paperclip_doctor.exe` 会明确 WARN 并给出 `setup/start/config` 命令。
- 视觉查询一次 5–12s，**绝不要放进游戏帧循环**：高频动作用本地引擎的 `<rule>/<play>` 环（30–60fps，不经过模型）。

### 常见问题

| 现象 | 处理 |
|---|---|
| `llama-server` 启动即退出 | 看 `UserData\logs\local_model_*.log/.err.log`：模型文件不完整、RAM 不足、端口被占用 |
| 模型下载 404 / 卡住 | 脚本已内置 ModelScope 优先；仍失败可手动下载放到 `<仓库>\local_ai\models\`（或 `%USERPROFILE%\Paperclip\local_ai\models\`）后重跑 setup |
| `-Action status` 显示未运行 | 先 `-Action start`；端口被别的程序占用时用 `-Port/-VisionPort` 换端口（config 用默认端口时别换） |
| 换更小/更大模型 | `-Action setup -ModelSet tiny|quality -Download`，再 `stop` → `start`（同一档位的文件才会被使用） |
| 系统变卡 / 可用内存 <1GB | 两个本地服务同时加载约占 5.2–5.8GB；用 `-Action start -SkipVision` 只起文本，或换 16GB+ 内存的机器 |
| doctor 报 `127.0.0.1:8080 没有服务` | config 已指向本地但服务没起：`-Action start`（或把 route 改回云端） |

> 细节（llama.cpp 编译参数、线程/上下文调优、镜像源、故障排查）见 [docs/LOCAL_MODEL.md](docs/LOCAL_MODEL.md)。

---

## 3. 实测数据（本机：i7 级 40 线程 / 16GB / GTX 660 / 1920x1080 / Win10）

### 3.1 端到端验收（`paperclip_benchmark.exe`，驱动外部真实窗口）

```
=== benchmark: 13/13 checks passed ===
cold-start perceive: 4.5s（一次性 UIA/OCR 激活）
steady-state perceive: 219ms（屏幕静止时 71ms / 缓存命中 UIA+OCR 均为 0ms）
quick 模式: 7ms
各层: capture 0.1-14ms / UIA 223ms / CV 72ms / OCR 281ms
grounding 6/6:  "保存"→#6 button score 1.00 | "保存按钮" 0.95 | "取消按钮" 0.86
                "设置" 0.95 | "用户名输入框" 0.79 | "密码" 0.88
click:         命中目标程序 WM_COMMAND，本地验证 changed（像素/元素状态/窗口三路证据）
typing:        输入 hello_paperclip，跨进程读回一致，验证 changed
UIA invoke:    通过 InvokePattern 直接触发按钮（不需要坐标）
e2e:           mock 模型 5/5 场景、84/84 断言通过（see→click→DONE / JSON→click→DONE / see→type→DONE / 500重试→DONE / 多智能体验收）
```
验收内容：自建 `paperclip_uitarget.exe`（标准 Win32 控件窗口）作为"受害者程序"，
Paperclip 通过截屏+元素树找到控件、真实点击、真实输入，并用目标程序自己的事件日志证明动作确实到达。

### 3.2 单元测试

```
pc_tests.exe      === 264 run, 0 failed, 3080 checks ===  (core/net/vision/agent)
pc_tests_core.exe === 18 run, 0 failed, 318 checks ===
paperclip.exe --selftest   143 项检查，0 失败（离线）
tests/e2e/run_e2e.py       5/5 场景，84/84 断言（mock 模型，不花钱）
probe_agent / probe_cv / probe_cv2 / probe_sense / probe_platform / probe_ground / probe_studio 全部 PASS
```

### 3.3 视觉引擎各层性能（1080p）

| 阶段 | 耗时 | 说明 |
|---|---|---|
| DXGI 采集 | 0.1–14 ms | 静止画面复用上一帧；含光标合成 |
| Win32 控件枚举 | <1 ms | 前台窗口全部子控件，精确矩形 |
| UIA 元素树 | 231 ms（全桌面 483 元素）/ <50 ms（单窗口，优化中） | 可 Invoke 的权威元素 |
| OCR（native） | 187 ms | 前台窗口裁剪 + 2x 放大 + 坐标还原 |
| CV 矩形检测 | 21 ms | 1280 宽输入，真实桌面 |
| CV 文本行检测 | 16 ms | SWT 笔画宽度变换 |
| 画面差异 diff | 6.4 ms | 验证器用 |
| **静止画面全量感知** | **71 ms** | UIA/OCR 按 frame.seq 缓存命中，只剩捕获+CV |

### 3.3.1 真实 DeepSeek API 端到端（2026-11-15 实测）

用真实 API key（deepseek-flash，文本模型）+ 本地视觉引擎，驱动外部 Win32 目标程序：

```
目标: 点击 Paperclip UITarget 窗口里的「保存」按钮
  <see/>   → 前台窗口 Paperclip UITarget，元素 176（UIA 21 / CV 155）
  <click target="保存"/> → 已点击 #6 button "保存"（UIA id=2001），验证 changed
  <verify/> → changed，DONE
目标程序事件日志: click save total=1        ← 真实点击到达应用

目标: 在「用户名」输入框里输入 paperclip_ok
  <type target="用户名" text="paperclip_ok"/> → UIA 值回读确认（success）
目标程序事件日志: edit 2010 text=paperclip_ok   ← 真实输入逐字符到达应用
```
模型每步 0.9–2.2s，任务 3–4 步完成（8.8–12.8s）。

### 3.3.2 聊天工作台（DSH 风格）

`paperclip_studio.exe` 已从"调试台"升级为"聊天式 Agent 工作台"：

- **左栏**：工作区目录树、会话列表（新建/切换/重命名/删除，持久化到 `UserData/sessions/*.json`）、Agent 列表（状态/步数）、token 统计
- **中栏**：聊天流 —— 用户气泡、助手消息（markdown-lite）、思考块（可折叠）、工具调用卡片（名称/参数/状态/耗时/完整观察可展开）、自动滚动
- **右栏**：Inspector tabs（Vision 实时画面+元素叠加 / Elements / OCR / Grounding / Log / Recorder / Benchmark / 权限 / Settings）
- **底部**：多行输入框（Enter 发送、Shift+Enter 换行、`!命令` 直接执行 shell 并插入结果）、dry-run 开关、模型选择、发送/停止
- **顶栏**：会话名 / 模型 / 权限模式 / token 累计 / 运行状态（胶囊标签）

### 3.4 Studio

`probe_studio.exe`：1456x939 窗口、DX11、ImGui 1.90.1、8 个面板、中文字体、**50 FPS**、实时感知后台线程。

---

## 4. 工程结构

```
paperclip/
├─ CMakeLists.txt              # 模块化构建（core/net/platform/vision/agent/studio/apps/tests）
├─ include/paperclip/          # 冻结的公共接口（分层，无循环依赖）
│  ├─ core/    log util config
│  ├─ net/     http model base64 png
│  ├─ platform/ screen input process
│  ├─ vision/  image capture cv uia ocr elements resolver verifier engine memory recorder
│  ├─ agent/   tools context loop container
│  └─ studio/  app
├─ src/                        # 实现（按模块分目录，探针/单测与实现分离）
├─ apps/                       # paperclip(CLI) / studio / inspect / benchmark / uitarget
├─ tests/                      # 单元测试 + probes/ 各模块探针
├─ third_party/                # imgui 1.90.1 / curl / sqlite3 / nlohmann json / stb
├─ Public/                     # config.txt / config.json（运行时配置）
├─ UserData/                   # 日志 / 截图 / 数据库 / 录制的宏
├─ docs/                       # ARCHITECTURE / VISION_ENGINE / STATUS
└─ scripts/                    # build.ps1 / abuild.ps1 / ...
```

分层依赖（单向）：

```
apps → pc_agent → pc_vision → {pc_platform, pc_net} → pc_core
apps → pc_studio → pc_agent/pc_vision + imgui
```

---

## 4.5 命令行优先（CLI-first）

任务默认走"**命令行/文件工具优先，UI 兜底**"的策略（`AgentOptions::cliFirst = true`）：

| 类别 | 工具 |
|---|---|
| 文件/代码 | `ls` `read` `write` `edit` `grep` |
| 命令执行 | `run cmd="..." cwd="..."`（cmd /c 语义 + 超时 + stdout/stderr/退出码） |
| 界面操作 | `see` `find` `click` `type` `key` `scroll` `hover` `activate` |
| 动态感知 | `watch seconds="2"`（运动区域/速度/方向/场景切换） |
| 听觉 | `listen seconds="2"`（响度/识别文本）、`sound_level` |
| 其他 | `record` `replay` `ocr` `uia` `screenshot` `verify` `spawn` `delegate` `ask` `done` … |

系统提示词里明确：写代码/改配置/构建/测试/批量操作/查进程等**优先命令行**，只有 GUI 专属操作才用 UI 工具。
实测（DeepSeek，真实任务"用命令行列出当前目录文件"）：模型直接用 `run cmd="dir"` 完成任务，2 步完成，未使用任何 UI 工具。

## 5. 工具协议（模型可用）

模型每步用 JSON 指名工具，旧 XML 标签仍然兼容；两种写法可混在一条回复里，按出现位置依次执行。
工具调用本身不会显示在聊天里，用户只看到清洗后的回答和工具结果。

```json
{"see": {}}
{"find": {"query": "保存", "role": "button"}}
{"click": {"target": "保存"}}
{"type": {"target": "用户名", "text": "hello"}}
{"key": {"text": "ctrl+s"}}
{"run": {"cmd": "dir"}}
{"see": {}, "click": {"target": "保存"}}     // 一个对象可带多个调用，按出现顺序执行
{"tool": "click", "target": "保存"}          // 显式形：tool 指名，其余键是参数
```

- 嵌套形的键就是工具名，值是该工具的参数对象；显式形用 `tool` 指名，同级键即参数。
- 标量落到工具的第一个参数：`{"wait": 500}` → `ms`，`{"run": "dir"}` → `cmd`；字符串数组按行合并为正文
  （`{"write": {"path": "a.txt", "content": ["第一行", "第二行"]}}`）。
- 参数名与旧 XML 属性名一致（`target`/`text`/`cmd`/`path`/`query`/`region`…）。
- 只有注册表里真实存在的工具名才算调用：散文里出现的任意 JSON（`{"note": …}`、`{"temperature": 0.7}`）
  不会被当成动作。

旧 XML 写法仍然可用（例如 `<see/>`、`<click target="保存"/>`、`<write path="a.txt">内容</write>`），
用于兼容旧提示词与手写脚本。

**手册按章加载。** 系统提示词只带一份章节目录，参数、示例和注意事项不常驻上下文；需要时取一页，取过的页会留在本次对话里：

```json
{"help": {}}                       只列章节目录（与系统提示词里的目录相同）
{"help": {"section": "pointer"}}   加载「点击与输入」整章
{"help": {"section": "click"}}     单个工具：参数、示例、注意事项
<help section="click"/>            旧 XML 写法，效果相同
```

章节目录：`observe` 观察与定位、`pointer` 点击与输入、`files` 文件、`shell` 命令、
`desktop` 桌面与录制、`vision` 视觉、`web` 网页与网络、`team` 多智能体、
`meta` 自省与收尾、`plugin` 插件与 MCP。

Agent 层特性：宽容解析（双引号/单引号/无引号/JSON 嵌套与多调用）、动作后自动验证、失败自动换候选重试、
上下文 token 预算与压缩、子 Agent 容器（UI 子 Agent 用屏幕互斥锁串行）。

## 6. 当前状态与下一步

### 已完成 ✅
- 模块化重构（v1 单文件 → 分层库 + 7 个可执行程序），全量构建 12 秒
- 本地视觉引擎：DXGI 采集 / UIA / Win32 控件 / 自研 CV / 本地原生 OCR / grounding / 验证 / 记忆 / 录制回放
- Agent 层：69 个工具（含按章加载的 `help` 手册、6 个浏览器工具）、JSON 优先的宽容协议、自主循环、子 Agent 容器、CLI（`--selftest` 143 项全过）
- ImGui Studio：窗口+实时画面+元素叠加+状态栏+8 面板框架（50 FPS）
- 端到端验收 5/5 场景 84/84 断言、单元测试 264 用例 / 3,080 断言全过、各模块探针有可运行证据

### 进行中 🚧
- **UIA 性能**：全桌面 483 元素/231ms 可用，但前台单窗口刷新实测 1–2.4s（异常），引擎已自动降级；
  正在优化（批量属性、pattern 白名单、按窗口缓存）。降级时 Win32+OCR+CV 已能覆盖多数场景。
- **Studio 面板内容**：框架与实时画面完成，8 个面板的具体交互正在填充。
- **OCV 更深检测**：图标/复选框状态识别、列表行切分、游戏画面元素识别。

### 路线图 📍
1. UIA 前台刷新 <50ms；OCR 降至 <80ms（原生批量 + 尺寸自适应）
2. 游戏模式：区域采集 >30fps、帧差状态机、模板匹配驱动连续动作
3. Grounding 学习闭环自评（成功率统计 + 失败样本回放）
4. 本地小模型接入（视觉嵌入匹配 grounding，替代/补强 OCR 文本匹配）
5. 多显示器 / 高 DPI / UAC 提权窗口适配；虚拟桌面隔离子 Agent

---

## 7. 安全提醒

Paperclip 拥有完整的本机操作能力（鼠标/键盘/命令）。请：
- 先在 `--dry-run` 模式下观察它的规划；`paperclip_benchmark` 只操作自建窗口。
- 不要在有敏感数据的机器上让 Agent 自由运行；优先用虚拟机/隔离环境。
- 任何真实输入注入都可通过配置/代码中的 `InputGuard`（dry-run / emergency stop）拦截。

## 8. 文档索引

仓库 [docs/](docs/) 下的全部文档都会随发行包（便携目录、zip、安装包）一起附带，装好后可直接离线阅读；
开始菜单里也有「文档目录 docs（离线阅读）」入口。

**设计与架构**

- [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md) —— 分层架构、模块职责、构建约定、协作规则
- [docs/VISION_ENGINE.md](docs/VISION_ENGINE.md) —— 视觉引擎设计：采集/元素源/grounding 打分/验证/记忆
- [docs/VISION_GUIDE.md](docs/VISION_GUIDE.md) —— 视觉引擎使用指南与各层性能实测
- [docs/LOCAL_VLM_PROMPTS.md](docs/LOCAL_VLM_PROMPTS.md) —— 本地 VLM 提示词设计与调优
- [docs/BROWSER.md](docs/BROWSER.md) —— 浏览器自动化与 CDP 接入
- [docs/WORKFLOWS.md](docs/WORKFLOWS.md) —— 长任务与工作流编排
- [docs/VIRTUAL_DESKTOP.md](docs/VIRTUAL_DESKTOP.md) —— 虚拟桌面隔离
- [docs/HISTORY_RECOVERY.md](docs/HISTORY_RECOVERY.md) / [docs/HISTORY_SCALE.md](docs/HISTORY_SCALE.md) —— 会话历史的恢复与规模

**使用与模型**

- [docs/LOCAL_MODEL.md](docs/LOCAL_MODEL.md) —— 本地模型：档位、镜像、内存、调优、常见错误
- [docs/PLUGINS.md](docs/PLUGINS.md) —— 插件与 MCP 接入
- [docs/CODING_WORKFLOW.md](docs/CODING_WORKFLOW.md) —— 编码工作流：权限档、工作区、结构性拒绝与权限提问的边界
- [docs/DESKTOP_OPERATION_SKILL.md](docs/DESKTOP_OPERATION_SKILL.md) —— 桌面操作 Skill 的能力边界与写法

**测试与验收**

- [docs/IME_TEST.md](docs/IME_TEST.md) —— 中文输入法（IME）测试手册
- [docs/WEBUI_TEST.md](docs/WEBUI_TEST.md) —— Web UI 测试手册
- [docs/PRACTICAL_ACCEPTANCE.md](docs/PRACTICAL_ACCEPTANCE.md) —— 实战验收清单

**状态与发布说明**

- [docs/STATUS.md](docs/STATUS.md) —— 完整的开发状态记录（很长，按日期分节）
- [docs/RELEASE_0.5.0.md](docs/RELEASE_0.5.0.md) —— 当前版本变更、交付物与安装包行为
- 历史版本：[0.4.8](docs/RELEASE_0.4.8.md) · [0.4.7](docs/RELEASE_0.4.7.md) · [0.4.6](docs/RELEASE_0.4.6.md) ·
  [0.4.5](docs/RELEASE_0.4.5.md) · [0.4.4](docs/RELEASE_0.4.4.md) · [0.4.3](docs/RELEASE_0.4.3.md) ·
  [0.4.0 RC1](docs/RELEASE_0.4.0_RC1.md) · [0.3.0](docs/RELEASE_0.3.0.md) · [0.2.3](docs/RELEASE-0.2.3.md)

**探针与实测报告（不在发行包内，仅仓库）**

- [tests/probes/probe_uia_bench.cpp](tests/probes/probe_uia_bench.cpp) —— UIA 能力实测
  （483 元素 / 231ms；事件与 Pattern 结论见 [docs/STATUS.md](docs/STATUS.md)）
- [tests/probes/diag_ocr.cpp](tests/probes/diag_ocr.cpp) —— WinRT OCR ABI 探针（原生 OCR 的来源）
- [src/vision/capture_dxgi.cpp](src/vision/capture_dxgi.cpp) —— DXGI 桌面复制采集实现
- [tests/probes/probe_studio.cpp](tests/probes/probe_studio.cpp) —— ImGui + DX11 工作台参考实现

---

## 9. 开源与致谢

- **协议**：[MIT](LICENSE) —— 可自由使用、修改、分发与商用，保留版权声明即可。
- **第三方组件**：[THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md) 列出随仓库分发的
  curl / Dear ImGui / nlohmann json / SQLite / stb，以及运行时动态链接的 Qt 6（LGPL-3.0）。
- **参与开发**：[CONTRIBUTING.md](CONTRIBUTING.md) 有环境要求、四条合并门槛和代码约定
  （尤其：不要用 PowerShell 文本管道写 `.cpp`，GBK 往返会把中文字面量变成 `?`）。
- **安全**：这是一个会真实操作你桌面的程序。默认权限档位只会「先问再做」，但请务必
  在虚拟机或隔离环境里试新模型/新插件。**不要把带真实 API Key 的 `Public\config.txt`
  提交进仓库**——`.gitignore` 已经挡住它，示例配置见 `Public\config.txt.example`。

### 目录速览

```
apps/          可执行程序（CLI / Qt Studio / 探针）
src/           引擎实现：vision / agent / net / core / platform / qt_studio
include/       对外头文件（与 src 同构）
tests/         单元测试（pc_tests）、e2e 脚本、探针
plugins/       内置插件（download / vscode / devtools）与测试夹具
third_party/   随仓库分发的第三方源码与 curl 运行库
docs/          架构、视觉引擎、工作流与各版本发布说明
scripts/       build.ps1 / package.ps1 / 本地模型管理 / 安装包
```

### 版本

当前 `0.5.0`。历史发布说明见 [docs/RELEASE_0.5.0.md](docs/RELEASE_0.5.0.md) 及
`docs/RELEASE_*.md`。
