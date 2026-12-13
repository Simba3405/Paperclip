# Paperclip · Local-vision-first Windows computer-use AI

<p align="left">
  <img src="assets/branding/logo_256.png" width="88" alt="Paperclip">
</p>

**English** | [简体中文](README.md)

[![License: MIT](https://img.shields.io/badge/license-MIT-yellow.svg)](LICENSE)
[![Platform](https://img.shields.io/badge/platform-Windows%2010%2F11%20x64-blue.svg)](#dependency-list-and-checks)
[![C++20](https://img.shields.io/badge/C%2B%2B-20-informational.svg)](#21-build)

> Current version **v0.5.0**. This document is aimed at users and at future developers; for technical details see the [architecture document](docs/ARCHITECTURE.md) and the [vision engine design](docs/VISION_ENGINE.md).

Paperclip is open source under the **MIT license** — see [LICENSE](LICENSE); third-party component licenses are listed in [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md). If you want to join development, read [CONTRIBUTING.md](CONTRIBUTING.md) first.

---

## 1. What it is

Paperclip lets an AI operate Windows the way a person does: look at the screen, find the control, click, type, verify the result.
The biggest difference from other computer-use approaches: **the click position is not "guessed", it is computed by the local vision engine**.

```
User goal
   │
   ▼
┌────────────────────── Agent layer (LLM) ──────────────────────┐
│  Autonomous loop: perceive → decide → act → verify → learn    │
│  24 tools / lenient parsing / context compression / sub-Agent │
└──────────────┬────────────────────────────────────────────────┘
               │ Element-level command ("click #6 Save button")
               ▼
┌───────── Local vision engine (offline, purely local) ─────────┐
│  DXGI capture → UIA element tree + Win32 controls + OCR + CV  │
│  → grounding ranking → exact action → pixel/state verify      │
│  → memory learning / record & replay (serial tasks, games)    │
└───────────────────────────────────────────────────────────────┘
```

### Core features

| Capability | Implementation |
|---|---|
| **Exact element targeting** | UIA element tree (Invokable, no coordinates needed) + Win32 child-window enumeration (exact rectangles/titles) |
| **Visual fallback** | In-house CV (thresholding/edges/connected components/rectangle detection/SWT text lines) + local OCR (Windows.Media.Ocr, Chinese and English) |
| **Post-click verification** | Three-way evidence: pixel diff + element state + window change; on failure it automatically retries other candidates |
| **More accurate the more you use it** | SQLite memory: once the same query for the same app hits a successful element, that element is reused directly with high confidence |
| **Serial tasks/games** | Input record/replay macros + high-frame-rate vision loop (`runVisionLoop`) |
| **CLI-first** | 33 tools: coding tools such as `ls/read/write/edit/grep/run`; the policy is **use the CLI whenever possible instead of clicking the UI** |
| **Dynamic vision** | Motion detection at 1080p **0.49-0.64ms/frame** (frame diff + tracking + speed/direction/scene change); high-frame-rate region capture at 640x480 **1-2ms**, **60fps** sustained; `<watch/>` tool |
| **Hearing** | WASAPI loopback/microphone capture + loudness + WAV + local STT (SAPI offline recognition, Chinese transcript); `<listen/>` tool |
| **Chat workbench** | DSH-style Studio: sessions / Agent creation / token statistics / workspace / permissions / vision debugging |
| **Zero extra dependencies** | Buildable with C++17 + MinGW GCC alone; OCR uses the engine built into the system |

---

## 2. Quick start

### 2.1 Build

```powershell
git clone <this-repo> paperclip; cd paperclip
.\scripts\build.ps1            # full build (about 12 s incremental / about 60 s the first time)
```
Artifacts land in `build\bin\`. Requirements: `g++` (MinGW-w64 GCC 13+), `cmake`, `ninja` on PATH.

Build a single module (fast iteration):
```powershell
.\scripts\abuild.ps1 -Dir mywork -Target pc_vision   # standalone build directory, avoids conflicts between people/tasks
```

### 2.2 Configure models

`Public/config.txt` (compatible with the v1 format). **Key design point**: text models work too — visual information is turned into a textual element list by the local engine,
so pointing `route vision` at a text model still operates the UI precisely (screenshots are then automatically not attached).

```
# Text model (recommended: cheap, fast; the local vision engine does the "looking")
text  flash  https://api.deepseek.com/v1  sk-xxx  deepseek-flash
text  pro    https://api.deepseek.com/v1  sk-xxx  deepseek-v4-pro
route vision  flash
route chat    flash
route coding  pro

# If you have a multimodal model that supports images, declare it as type vision and the engine will attach screenshots automatically
# vision main https://api.moonshot.cn/v1 sk-xxx moonshot-v1-8k-vision-preview
# route  vision main
option max_steps 30
option shot_width 1280
```

`Public/config.json` is supported as well (v2, it can override vision/Agent/Studio parameters).

### 2.2.4 Unified entry point: the chat workbench (recommended)

```
build\bin\paperclip_studio.exe
```
What opens is a DSH-style chat workbench: write the goal in the input box at the bottom, press **Enter** to send it, and the Agent executes directly on this machine (CLI first, UI when necessary), with progress and results shown live in the chat stream:

| Area | Purpose |
|---|---|
| Left sidebar | workspace directory tree, session list (auto save/restore/rename), Agent list, token statistics |
| Middle | chat stream: user messages / assistant replies / thinking blocks / tool cards (expandable to see the full command and output) |
| Right | live Vision view + element overlay, Files, Elements, OCR, Grounding, Log, Recorder, Benchmark, **Permissions** |
| Bottom | multi-line input (Enter sends, Shift+Enter for a newline), dry-run toggle, send/stop; `!command` runs a shell command directly |

Common launch commands:

```powershell
.\build\bin\paperclip_studio.exe                                  # normal launch
.\build\bin\paperclip_studio.exe --ask "统计当前目录有多少个 .cpp 文件"  # start and converse immediately
.\build\bin\paperclip_studio.exe --dry-run                        # plan only, no real actions (safe demo)
```

You can also keep using the command line (the same Agent):

```powershell
.\build\bin\paperclip.exe "用命令行统计 src 目录下有多少个 .cpp 文件"   # CLI: count how many .cpp files are under src
.\build\bin\paperclip.exe --audio "听一下现在有没有声音"                # listen for whether there is sound right now
.\build\bin\paperclip.exe --dry-run "打开设置页面并关掉高对比度"        # plan only: open Settings and turn off high contrast
```

### 2.2.45 Long tasks and real-time/game mode (no step cap)

**There is no hard step cap anymore** (`max_steps 0` = unlimited); long tasks are covered by a budget: `max_tokens` (total tokens) and
`max_minutes` (total duration). Reaching the budget ends the run as `Stopped` together with the reason. `--max-steps N` can still limit it manually.

**One model round takes 1-3 seconds, so reacting per frame is impossible**, which is why a **local real-time loop** is built in: the model only does strategy, while the local side perceives and acts at 30-60fps:

| Tool | Purpose |
|---|---|
| `<describe/>` | look at the **picture** (not just UI elements): dominant colors/brightness/detail density/120ms motion — it can "see" games, video and canvas too |
| `<template_save name="x" x=".." y=".." w=".." h=".."/>` | remember a screen region as a template (button/monster/health bar), stored in `UserData/templates/` |
| `<rule template="x" action="click|keypress|keydown|keyup" cooldown="300"/>` | define a "hit means act" reaction rule; a `motion="0.02"` picture-change trigger is supported as well |
| `<play seconds="10" fps="30"/>` | run the local real-time loop: on a template/motion hit it clicks/presses immediately and returns the frame rate, action count and time to first reaction |

Measured (`probe_game`, all 14 assertions passed):
- synthetic 640x480 frames: **55fps**, template matching **13ms**, **first reaction 15ms**
- real desktop 640x480: **~26-30fps**, capture 0.7ms, matching 5.6ms, per-frame work 14.5ms
- motion-triggered rule: triggers stably at 60fps

> Genuinely "understanding the picture content" needs a multimodal model: replace the `vision` model in `Public/config.txt` with an
> OpenAI-compatible VLM that supports images (Qwen-VL / GLM-4V / GPT etc.) and point `route vision <name>` at it; the Agent will attach screenshots automatically.
> Under DeepSeek text models, picture information comes from the local textification of `describe`/OCR/UIA/template.

### 2.2.46 Layered vision + multi-agent team (games/CAPTCHA/complex operations)

A single model doing "screenshot → recognize → act" every step has a latency of 1-3 seconds, which neither keeps up with game tempo nor suits "looking at every part of the whole screen".
Paperclip's answer is **layered vision + team collaboration**:

```
L3 main Agent (planner, strong model)     plan / split tasks / synthesize / final action
        │  spawn / send / board_set / wait
L2 sub-Agent team (parallel)              recon scout · captcha-reader reads the CAPTCHA · fighter combat · inputs movement
        │  <vlm> region screenshot → cheap vision model
L1 vision VLM (cheap/free, configurable)  "what is in this image / what does the CAPTCHA want / where is the enemy"
        │  only called when content must be understood (1-3s), not in the frame loop
L0 local engine (0.5-150ms)               UIA element / OCR / CV / template matching / motion detection / describe
```

- The **L0 local engine** handles "find the button, read the text, find the same pattern, watch the motion" — precise, verifiable, nearly free, and the game frame loop relies on it (30-60fps).
- The **L1 vision large model** only answers **understanding questions** such as "what is in the picture"; images are cropped by region and uploaded (≤1280 wide by default), one question at a time.
- Each **L2 sub-Agent** owns one region or one responsibility, can message the others and write to a shared blackboard; they run in parallel (UI actions stay serialized).
- The **L3 main Agent** only plans and synthesizes, it does not watch the screen itself.

#### Human verification (CAPTCHA) flow
```xml
<!-- main Agent sees a CAPTCHA → dispatch a recon scout -->
<spawn name="recon1" role="recon" region="0,0,1920,600">read the page hint text and what the CAPTCHA asks for</spawn>
<wait name="recon1"/>
<!-- the sub-Agent, internally: -->
<vlm prompt="what does this CAPTCHA ask me to click? which elements are in the image?" region="640,120,640,480" model="vision"/>
<send to="lead" text="asked to click the image containing the traffic light; 9 candidates, the traffic light is bottom-left"/>
<!-- main Agent acts after synthesizing -->
<board_set key="captcha.answer" text="traffic light"/>
<click x="820" y="420"/>
```

#### Minecraft combat (game) flow
```xml
<!-- main Agent: plans + dispatches, does not perform high-frequency actions itself -->
<spawn name="recon" role="recon" region="700,120,1100,760">continuously watch enemy position/HP, write to the blackboard</spawn>
<spawn name="combat" role="fighter" model="fighter">decide attack/retreat from the blackboard, write blackboard plan.*</spawn>
<spawn name="inputs" role="inputs">execute movement/weapon-switch keypresses, read blackboard plan.*</spawn>
<!-- recon, every 1-2 seconds: -->
<template_save name="enemy_hp" x="820" y="140" w="240" h="10"/>
<describe region="700,120,1100,760"/>
<board_set key="combat.enemy" text="knight @ (980,420), HP about 70%"/>
<!-- inputs run in the local real-time loop (30-60fps, no model involved): -->
<rule template="sword_ready" action="keypress" key="1" cooldown="500"/>
<play seconds="8" fps="30"/>
```

#### Configuration (cheap/free vision models)
```ini
# Pick any OpenAI-compatible multimodal endpoint (Qwen-VL / GLM-4V / Gemini Flash etc. all have free quota)
vision qwen-vl  https://dashscope.aliyuncs.com/compatible-mode/v1  sk-your-key  qwen-vl-max
route vision qwen-vl      # visual understanding
route recon  qwen-vl      # recon sub-Agent (can use a cheaper one)
route planner pro         # main Agent uses a strong model
```
With no vision model configured, `<vlm>` automatically returns the **local vision fallback** (describe/OCR/element summary) and states so explicitly — it never pretends to have seen the image.

> Design principle: **the model does the "thinking", the local side does the "looking and doing"**. The 1-3 seconds of each model round are spent only on strategy and understanding; pixel-level reactions are handed to the local engine (30-60fps). That way it keeps up with games and still genuinely "understands the picture".

### 2.2.47 Full local model mode (CPU, no cloud API)

**Without depending on any cloud API**, small models run on the CPU of an ordinary machine (default: Qwen2.5-1.5B text + SmolVLM2-2.2B vision):

```powershell
.\scripts\local_model.ps1 -Action setup -ModelSet balanced   # download llama.cpp + models (first time only, about 10-20 minutes)
.\scripts\local_model.ps1 -Action start                      # text :8080 / vision :8081
.\scripts\local_model.ps1 -Action config                     # switch routing to local (config.txt is backed up automatically)
.\scripts\local_model.ps1 -Action status
.\build\bin\paperclip.exe --profile local "用命令行统计当前目录文件数"   # CLI: count the files in the current directory
```

| Tier | Text | Vision | Runtime RAM | CPU speed |
|---|---|---|---|---|
| tiny | Qwen2.5-0.5B Q4 | SmolVLM2-500M | ~1.2GB | 20-35 tok/s |
| **balanced (default)** | Qwen2.5-1.5B Q4 | SmolVLM2-2.2B + mmproj | ~3.5GB | 12-20 tok/s |
| quality | Qwen2.5-3B Q4 | Qwen2.5-VL-3B + mmproj | ~6GB | 7-12 tok/s |

- `--profile local` (or config `option profile local`): one tool call per step, no long chapters and no team protocol; the system prompt measures **~954 tokens** (default ~1,050 - the difference is the collaboration rules, not the manual index), so even a weak model executes reliably;
- high-frequency actions (games/repeated clicking) still go through the `<rule>/<play>` local real-time loop (30-60fps) and never touch the model;
- visual understanding goes through the local VLM (`<vlm>`); when it is not configured/not started, the local fallback returns automatically (describe/OCR/template);
- details (model choice, the speed budget, troubleshooting, manual configuration): [docs/LOCAL_MODEL.md](docs/LOCAL_MODEL.md).

### 2.2.5 Run the whole pipeline in one shot (recommended first run)

```powershell
.\scripts\demo.ps1                    # build + unit tests + self-test + 8 probes + e2e + real-window acceptance
.\scripts\demo.ps1 -RealAI            # additionally run one real DeepSeek task
.\scripts\demo.ps1 -RealAI -Studio    # additionally run a Studio smoke test + screenshot
```
Every step prints PASS/FAIL and a summary comes last; exit code 0 = everything passed.

### 2.3 Run

```powershell
# 1) local self-test (fully offline, no network, no desktop operations)
.\build\bin\paperclip.exe --selftest

# 2) vision engine inspection (no API key needed)
.\build\bin\paperclip_inspect.exe                      # capture + UIA/OCR/CV overview
.\build\bin\paperclip_inspect.exe --query "保存"        # see the grounding candidate ranking
.\build\bin\paperclip_inspect.exe --bench 10           # perception performance benchmark

# 3) end-to-end acceptance (builds its own target program, verifies the real click/type/verify loop)
.\build\bin\paperclip_benchmark.exe --frames 3

# 4) visual workbench
.\build\bin\paperclip_studio.exe

# 5) run a real task
.\build\bin\paperclip.exe "打开记事本，输入 Hello Paperclip，保存到桌面"            # open Notepad, type Hello Paperclip, save to the desktop
.\build\bin\paperclip.exe --dry-run "打开设置页面"      # dry run: plan only, no actions
.\build\bin\paperclip.exe --dry-run --max-steps 3 "用命令行查看当前目录有哪些文件"  # CLI: list the files in the current directory
.\build\bin\paperclip.exe --audio "听一下现在有没有会议声音，再看画面是否在动"      # listen for meeting audio, then check whether the screen is moving
```

### 2.3.1 CLI options

| Option | Description |
|---|---|
| `<target>` | Task goal (Chinese or English, may contain spaces; with no target it enters interactive input mode) |
| `--permission LEVEL` | Permission profile: `read-only` / `workspace` / `full` / `auto` (inferred from the run mode by default). The profile only decides which actions must ask you first, not whether a tool exists |
| `--workspace DIR` | Development/file workspace directory (also used as the write boundary of the workspace profile) |
| `--allow-workspace-write` | The old write-permission switch; equivalent to `--permission workspace`, kept only for compatibility |
| `--dry-run` | Dry run: no mouse/keyboard injection, no UI actions, only the plan and "actions about to be taken" are printed |
| `--no-vision` | Text-only mode: the local vision engine is not initialized (only CLI/file/hearing tools remain available) |
| `--audio` | Enable hearing (system sound/microphone + local speech recognition, tools `<listen>`/`<sound_level>`); off by default |
| `--max-steps N` | Maximum steps (defaults to `option max_steps`, 60 when unset) |
| `--model TASK` | Model routing key (default `vision`, may point at a `text` model for purely textual decisions) |
| `--inspect` | Print the vision engine overview (screen/elements/OCR/engine statistics), without running the Agent |
| `--selftest` | Fully offline self-test (parser/context/config/tool catalog/autonomous loop/file tools/DONE regression), no network, no desktop operations |
| `--help` | Help |

Permission profiles: actions on the same machine fall into four categories (read information / write files / command line / operate the desktop / access the network); the profile decides which categories can be done directly and
which must ask you first — **no profile makes a tool disappear**, so one task can look at the screen, run commands and modify files at the same time.

| Profile | Executes directly | Asks first |
|---|---|---|
| `read-only` | observe the screen, read files, network | write files, commands, desktop actions |
| `workspace` (inside the workspace) | all of the above + writes inside the workspace | commands, desktop actions, writes outside the workspace |
| `auto` (automatic review, default) | all of the above + desktop actions | commands, writes outside the workspace |
| `full` | everything | nothing |

When asked, a dialog pops up (Studio) or it prints a three-way choice (CLI): **allow once / always allow / deny**; "always allow" is valid for the current process only and is not persisted.
Under `--dry-run` nothing is asked (no action would really execute).

Configuration file syntax (inside `option` in `Public/config.txt`, shared by Studio and CLI):

```ini
option permission_mode auto       # read-only | workspace | full | auto (inferred from the run mode when omitted)
```

Hard additional restrictions still apply and stack with the profile:

```ini
option deny_tools run,key          # disable certain tools outright
option allow_ui 0                  # forbid UI actions (command line/files only)
option allow_shell 0               # forbid run
option allow_file_write 0          # forbid write/edit
option require_approval_ui 1       # ask before every UI action
option require_approval_shell 1    # ask before every shell command
option cli_first 0                 # turn off the "CLI-first" policy
```

---

## Portable runtime (across machines)

Copy the whole folder to **any Windows 10/11 x64** machine and it runs, **with no need to install MinGW or a build environment**:
The package ships 8 DLLs in three groups (`objdump -p` over all 22 PEs, measured):

- `libcurl-x64.dll` — **the only third-party DLL our C++ binaries need**; `paperclip.exe`,
  `paperclip_doctor.exe` and `paperclip_qt_studio.exe` all import it.
- `Qt6Core/Gui/Widgets/Network.dll` — needed only by the Qt Studio frontend; imported by
  `paperclip_qt_studio.exe` and the Qt plugins.
- `libgcc_s_seh-1.dll` / `libstdc++-6.dll` / `libwinpthread-1.dll` — **dragged in by Qt's own
  prebuilt binaries** (Qt is built with MinGW), not by our exes.

Our own exes (probes included) link the MinGW runtime **statically**: `objdump -p paperclip.exe`
imports no `libwinpthread-1.dll` / `libstdc++-6.dll` / `libgcc_s_*.dll`. The other names objdump
reports — `UxTheme.dll` / `d3d9.dll` / `SHCORE.dll` / `Normaliz.dll` — all live in
`C:\Windows\System32`, i.e. they ship with Win10/11 and are never bundled. This is enforced:
`scripts\check_deps.ps1` and the dependency scan in `package.ps1` fail the build if one of our
own exes starts importing the MinGW runtime.

**The folder cannot be split**: copying only the exe leaves the Qt Studio frontend unable to open
a window (missing `Qt6*.dll` or `platforms\qwindows.dll`). For the plain command line,
`paperclip.exe` + `libcurl-x64.dll` is enough.

### Packaging

```powershell
.\scripts\build.ps1                 # build (with the statically linked MinGW runtime)
.\scripts\package.ps1 -Zip          # produce dist\Paperclip-v0.5.0\ + dist\Paperclip-v0.5.0-<yyyyMMdd-HHmm>.zip
```

`package.ps1` will: recursively scan the imports of every exe/dll with `objdump` and automatically collect "non-system32 DLLs" into the package (the whitelist is only
`libcurl-x64.dll`; any other non-system dependency or leaked MinGW runtime makes it fail outright); **automatically sanitize** `Public/config.txt`
(real cloud API key → `sk-REPLACE_ME`; if a real key is detected it aborts, so keys never end up inside the package; `no-key` for local models stays unchanged,
and local routing blocks are kept and validated); ship `scripts\local_model.ps1` (the local model manager) and the local-model/vision documents under `docs\`;
generate run instructions and 3 bat launchers.

- **Out-of-the-box package (models included, zero download for the user)**: `.\scripts\package.ps1 -BundleModels -SkipProbes` produces
  `dist\Paperclip-v0.5.0-full\` (about **3.2GB**): additionally bundling `local_ai\bin\` (llama.cpp runtime, objdump dependency check)
  + `local_ai\models\` (Qwen2.5-VL-3B Q4 1840MB + mmproj f16 1276MB), with a HYBRID routing config (vision/recon→local-vl).
  `run_cli.bat` / `run_studio.bat` automatically run `-Action start -Mode hybrid` when 8081 is not up. By default only the folder is produced (zip is slow and low-value,
  only an explicit `-Zip` packages it).

```
dist\Paperclip-v0.5.0\        # -SkipProbes build: 92 files / 284MB
  paperclip.exe  paperclip_inspect.exe  paperclip_doctor.exe  paperclip_uitarget.exe
  paperclip_qt_studio.exe      # Qt 6 visual workbench (the default frontend)
  probe_*.exe                  # optional probes (shipped by default, 584MB; -SkipProbes leaves 92 files / 284MB)
  libcurl-x64.dll              # the only third-party DLL our own exes need
  Qt6Core.dll  Qt6Gui.dll  Qt6Widgets.dll  Qt6Network.dll
  libgcc_s_seh-1.dll  libstdc++-6.dll  libwinpthread-1.dll
                               # the 7 DLLs above and the 6 plugin dirs below are deployed by windeployqt (Qt is not statically linked)
  platforms\  styles\  imageformats\  tls\  generic\  networkinformation\
  Public\config.txt            # sanitized template: replace sk-REPLACE_ME with your own key (local model blocks use no-key, so they work offline)
  Public\broker\ocr_worker.ps1 # OCR fallback worker (optional path)
  scripts\local_model.ps1      # local model manager (full offline mode: setup/start/stop/status/chat/bench/config)
  docs\                        # 27 Markdown files (local model / vision / plugins / measured acceptance)
  assets\branding\             # logo (installer wizard, about page)
  plugins\                     # devtools / download / vscode, 22 files
  UserData\                    # runtime data (logs/memory/screenshots), empty on first run
  README.md  README.en.md      # full documentation (Simplified Chinese / English)
  README-运行说明.txt  README-EN.txt # ready-to-use runtime notes (Chinese / English)
  LICENSE  THIRD_PARTY_NOTICES.md  CONTRIBUTING.md
  .package_ready               # packaging manifest: file count and byte total, to check a copy is complete
  run_cli.bat  run_studio.bat  run_doctor.bat  download_models.bat
```

### Usage

1. Unzip the whole zip (**you must copy the entire directory, copying only the exe is not enough**).
2. Edit `Public\config.txt` and replace `sk-REPLACE_ME` with your API key (it also runs the local self-test without one).
3. Double-click `run_cli.bat` (offline self-test) / `run_studio.bat` (visual workbench);
   if it will not open or you suspect the environment is missing something, double-click `run_doctor.bat` (equivalent to `paperclip_doctor.exe`).

### Dependency list and checks

| Category | Contents |
|---|---|
| Bundled DLLs (8 total) | `libcurl-x64.dll` (HTTP, 3.4MB) + `Qt6Core`/`Qt6Gui`/`Qt6Widgets`/`Qt6Network.dll` for the Qt frontend + `libgcc_s_seh-1`/`libstdc++-6`/`libwinpthread-1.dll` dragged in by Qt |
| MinGW runtime | **statically linked** into our own exes (objdump has verified there is no `libwinpthread-1.dll`/`libstdc++-6.dll`/`libgcc_s_*.dll`); the three shipped files are for the Qt DLLs only |
| System DLLs (shipped with Win10/11) | `d3d11` / `dxgi` / `d3dcompiler_47` (capture + Studio), `uiautomationcore` (UIA), `ksuser`/`winmm` (audio), `bcrypt`/`crypt32` (TLS), `runtimeobject`/`windowsapp` (WinRT, optional) |
| System requirements | Windows 10/11 x64; Win10 recommended for DXGI; OCR needs Win10 1809+ |

```powershell
.\scripts\check_deps.ps1      # reusable self-check: objdump scan of build\bin\*.exe
                              # exits 1 when a MinGW runtime leak/un-whitelisted non-system DLL is found
```

`paperclip_doctor.exe` reports **PASS / WARN / FAIL + repair advice** item by item (system/DLL/capture/UIA/OCR/audio/config/write permission);
exit code `0` = no FAIL (WARN is allowed, e.g. "key not filled in"), `1` = there is a FAIL; `--quick` skips the slower UIA/OCR/audio probes.

### Measured (this machine, simulating a clean machine: `PATH=C:\Windows\System32;C:\Windows`)

| Check | Result |
|---|---|
| `objdump -p paperclip.exe` non-system dependencies | **only `libcurl-x64.dll`** (no libwinpthread/libstdc++/libgcc) |
| `paperclip.exe --selftest` (dist / clean PATH) | **68 checks, 0 failed**, exit 0 |
| `paperclip_doctor.exe` (dist / clean PATH) | **PASS=23 WARN=3 FAIL=0**, exit 0 (WARN: template key, optional WinRT DLLs) |
| `paperclip_studio.exe --frames 60` (dist / clean PATH) | **exit 0** (exits automatically after 60 frames) |
| selftest again after unzipping the zip | **68 checks, 0 failed**, exit 0 |
| Package size | 107 files / 842MB by default (zip 250MB); 92 files / 284MB with `-SkipProbes` (zip 88MB), installer 77MB |

### Common errors

| Symptom | Cause / Fix |
|---|---|
| `libcurl-x64.dll` missing | only the exe was copied; **copy the whole directory / unzip the complete package again** (the DLL must sit next to the exe) |
| `Qt6Core.dll` / `libwinpthread-1.dll` / `libstdc++-6.dll` / `libgcc_s_*.dll` missing | only the exe was copied instead of the whole folder, or the exe is an old build (not statically linked). **Copy the whole directory / unzip again** and do not mix in old files |
| UIA unavailable / grounding gets slow | UIAutomation ships with Win10/11; if doctor reports it missing, upgrade/repair the system. The engine degrades to Win32 child windows + CV + OCR |
| OCR initialization failed | Settings → Time & Language → Language → Add a language → Chinese (Simplified); restart the program after installing |
| `UserData` not writable / configuration cannot be saved | do not put it in Program Files; move it to a writable directory such as `D:\Paperclip` (doctor will tell you) |
| DXGI capture unavailable in Remote Desktop/a VM | it automatically falls back to GDI screenshots (lower frame rate, but usable) |
| SmartScreen / antivirus interception | the program is unsigned; choose "More info → Run anyway" or add a trust rule |

> Security reminder: `Public/config.txt` holds your API key, **do not** send it out on its own. Packages produced by `package.ps1` are sanitized automatically;
> when you copy a package by hand, re-fill the template as well, and do not hand a `config.txt` from the development directory to anyone else.

---

## Recommended: strong local vision + cloud language (hybrid)

In one sentence: **planning/conversation on the cloud API (DeepSeek flash/pro, strong and fast), visual understanding on a strong local model (Qwen2.5-VL-3B)**.
The cloud LLM does the "thinking", the local VLM does the "looking" — saves tokens (screenshots never leave the machine), better privacy, and the picture can be recognized even offline;
Chinese OCR/UI/game frames are much better than SmolVLM2 (for Chinese text itself, local Windows OCR is still preferable).

```powershell
# First time (downloads the prebuilt llama.cpp + Qwen2.5-VL-3B model ≈3.1GB; downloads are off by default, -Download is mandatory)
.\scripts\local_model.ps1 -Action setup -Mode hybrid -Download
.\scripts\local_model.ps1 -Action start -Mode hybrid     # start vision 8081 only (no ~1.3GB RAM spent on the text model)
.\scripts\local_model.ps1 -Action config -Mode hybrid    # vision/recon -> local-vl; language -> cloud flash/pro
.\scripts\local_model.ps1 -Action status                 # ports/models/RSS/available memory/config mode
.\scripts\local_model.ps1 -Action bench -Mode hybrid     # local vision ttft/tok/s (including the 1280x720 full-screen size)

# Normal runs afterwards (language goes to the cloud, vision stays local; paperclip must restart to re-read the config)
paperclip.exe "用命令行列出当前目录里的文件"  # CLI: list the files in the current directory
paperclip.exe "看一下屏幕上是什么"            # look at what is on the screen
```

- The language model still needs a DeepSeek (or other) API key in `Public\config.txt`; local vision uses `no-key` (llama-server does not check authentication).
- **Routing aligned with the code**: the default planning route of CLI/Studio/AgentOptions is `chat` (goes to the cloud DeepSeek), while `<vlm>`/vision recon explicitly use
  `route vision` (the local Qwen2.5-VL-3B). `-Action config -Mode hybrid` writes its block exactly by this convention:
  `chat/planner/coding/fighter/synth → cloud flash/pro`, `vision/recon → local-vl` (it never mistakenly switches language to the local small model).
- Memory: vision Qwen2.5-VL-3B ≈ **4.6-4.9GB** (measured RSS 4850MB; still ~1GB less than running both "text + vision" services fully locally), comfortable on a 16GB machine.
- Vision measurements (Qwen2.5-VL-3B, CPU `-t 16`, cold images): 640x360 cold image ttft **≈6.0s**, generation 2.7-4.1 tok/s;
  1280x720 full-screen cold image ttft **≈25.8s**, 7.2 tok/s; Chinese UI 5.7s / CAPTCHA 2.4s / HUD 11.5s / numeric table 3.8s / real screen 4.4s (all correct).
  Agent end-to-end: cloud `deepseek-flash` planning + local `qwen2.5-vl-3b` vision → **finished in 21s**.
- **Important optimization**: on a CPU machine, drop `option vlm_max_width` in `Public\config.txt` from 1280 to **640-800**,
  and one `<vlm>` call goes from ~26s down to **5-7s** (enough for Chinese UI/CAPTCHA); use local CV/OCR (millisecond level) for high-frequency vision and let `<vlm>` do low-frequency picture understanding only.
- Want smaller and faster: `-ModelSet tiny` (SmolVLM2-500M vision); want stronger: `-ModelSet vl7b` (Qwen2.5-VL-7B, RAM ~10GB, tight on a 16GB machine).
- Fully offline / no cloud key wanted: use the "full local mode" below.
- Switch back to pure cloud: `-Action config -Mode cloud` (removes the local routing block, after backing up first).

---

## Full local mode (CPU, no cloud API, optional)

Use **llama.cpp + small models (pure CPU inference, no GPU)** to run the whole pipeline on an ordinary machine, **fully offline, without any cloud API key**.
Paperclip's architecture was designed for a "weak model + local vision engine" in the first place: high-frequency, precise targeting is delegated to the L0 local engine (UIA/OCR/CV, 0.5-150ms),
and the model only does low-frequency planning and picture understanding (1-3s is acceptable). That is why a 1.5B text model + a 2B vision model is enough.

### One-click deployment (15-30 minutes the first time, almost all of it download time)

```powershell
.\scripts\local_model.ps1 -Action setup -Mode full-local -Download   # first time: download llama.cpp (prebuilt preferred) + text/vision models; no network by default, -Download is mandatory
.\scripts\local_model.ps1 -Action start -Mode full-local    # start two llama-server instances: text 127.0.0.1:8080 + vision 127.0.0.1:8081
.\scripts\local_model.ps1 -Action config -Mode full-local   # switch model routing to local (backs up Public\config.txt → config.txt.bak_local first)
.\scripts\local_model.ps1 -Action status    # port health / model names / RSS / system available memory
.\scripts\local_model.ps1 -Action bench     # text ttft / tok/s benchmark → UserData\bench_local_llm.txt
.\scripts\local_model.ps1 -Action chat -Prompt "你好"   # single-turn conversation measurement
.\scripts\local_model.ps1 -Action stop      # stop (graceful shutdown by PID + fallback cleanup of llama-server listening on 8080/8081)
```

- Everything is idempotent: already downloaded/started/compiled steps are skipped automatically; model downloads are renamed only after completing as `.part`, and a download lock is built in (preventing concurrent instances from corrupting files).
- **Offline by default** (it only downloads when `-Download` is added, to avoid accidental triggering); download mirrors: the **API endpoint** of `modelscope.cn` for models
  (measured **1.2-3.2MB/s** on this machine, about 3× faster than resolve links), falling back to `hf-mirror.com` (~100KB/s);
  llama.cpp comes from a `gh-proxy` prebuilt zip (24MB ≈ 9 minutes), and only builds from source when that is unavailable (codeload is very slow, the last resort).
- After starting the services, `paperclip.exe` / `paperclip_studio.exe` **must be restarted** to re-read the config.

### Model tiers (`-ModelSet tiny|balanced|quality`, balanced by default)

| Tier | Text model | Vision model | Disk | Runtime RAM | CPU speed (measured on this machine / reference) | Suitable for |
|---|---|---|---|---|---|---|
| **tiny** | Qwen2.5-0.5B-Instruct Q4 | SmolVLM2-500M Q8 + mmproj | ~0.7GB | ~1.2GB | about 20-35 tok/s (reference) | old machines/simple tasks |
| **balanced (default)** | Qwen2.5-1.5B-Instruct Q4_K_M | SmolVLM2-2.2B Q4 + mmproj Q8 | ~2.6GB | ~3.5GB | text **8.3-11.0 tok/s (measured)**; vision **≈3.5 tok/s (measured)** | daily use: UI/CAPTCHA/light games |
| **quality** | Qwen2.5-3B-Instruct Q4_K_M | Qwen2.5-VL-3B Q4 + mmproj Q8 | ~5GB | ~6GB | about 7-12 tok/s (reference) | complex picture understanding |

Measured on this machine (Xeon E5-2673 v4 20C/40T, 16GB, Win10) (llama.cpp b12441 CPU, `-t 16 -c 4096`):
- text Qwen2.5-1.5B Q4_K_M: **8.3-11.0 tok/s** (`-Action bench` ttft ≈ **0.20 / 0.27 / 0.39s**; 10/50/200 token cases);
  a 30-character answer takes about 2-4s; on a real machine the agent task "list the directory from the command line" took **2 steps / 4.6s / Done**.
- vision SmolVLM2-2.2B + mmproj Q8: **≈3.5 tok/s**; 320x200 question 7.4s (215+26 tok), full-screen question 19.5s (692+16 tok).
  Chinese character recognition is weak ("保存" comes back as "汉桑") → use local Windows OCR for text and let the VLM do picture understanding only.
- Memory: text RSS 1.2-1.9GB + vision 3.9-4.0GB ≈ **5.2-5.8GB**; with both running on this 16GB machine only **0.3-0.9GB** is left
  (`-Action status` WARNs below 1GB) → if RAM is tight use `-Action start -SkipVision`, or a machine with 16GB+ RAM.
- Full data in [docs/LOCAL_MODEL.md](docs/LOCAL_MODEL.md) §5/§8 and `docs/STATUS.md`.

### Offline, safety and hybrid use

- Fully offline: llama-server listens on `127.0.0.1` only and makes no external requests; local models use the placeholder key `no-key` in the config (llama-server does not check authentication).
- Hybrid (recommended for games): keep the cloud model lines in `Public/config.txt`, `route` can be switched back to the cloud at any time; `-Action config` only replaces the marked block
  (`# === LOCAL MODELS ... # === END LOCAL MODELS ===`), it does not delete cloud configuration, and it backs up `config.txt.bak_local` first.
- No local model and no cloud key: Paperclip still runs (local vision engine + CV/OCR/template fallback), but the planning model is unavailable;
  `paperclip_doctor.exe` WARNs clearly and gives the `setup/start/config` commands.
- A vision query takes 5-12s, **never put it inside a game frame loop**: high-frequency action uses the local engine's `<rule>/<play>` loop (30-60fps, never through the model).

### FAQ

| Symptom | Handling |
|---|---|
| `llama-server` exits right after starting | look at `UserData\logs\local_model_*.log/.err.log`: incomplete model file, not enough RAM, port already in use |
| Model download 404 / stuck | the script already prefers ModelScope; if it still fails, download manually and put it into `<repo>\local_ai\models\` (or `%USERPROFILE%\Paperclip\local_ai\models\`) and rerun setup |
| `-Action status` says it is not running | run `-Action start` first; when the port is taken by another program change ports with `-Port/-VisionPort` (do not change them while the config uses the default ports) |
| Switch to a smaller/larger model | `-Action setup -ModelSet tiny|quality -Download`, then `stop` → `start` (only files of the same tier are used) |
| System slows down / available memory <1GB | loading both local services takes about 5.2-5.8GB; use `-Action start -SkipVision` to start text only, or move to a machine with 16GB+ RAM |
| doctor reports `127.0.0.1:8080 has no service` | the config already points locally but the service is not up: `-Action start` (or point the route back to the cloud) |

> Details (llama.cpp build flags, thread/context tuning, mirror sources, troubleshooting) are in [docs/LOCAL_MODEL.md](docs/LOCAL_MODEL.md).

---

## 3. Measured data (this machine: i7-class 40 threads / 16GB / GTX 660 / 1920x1080 / Win10)

### 3.1 End-to-end acceptance (`paperclip_benchmark.exe`, driving a real external window)

```
=== benchmark: 13/13 checks passed ===
cold-start perceive: 4.5s (one-off UIA/OCR warm-up)
steady-state perceive: 219ms (71ms when the screen is static / with cache hits UIA+OCR are both 0ms)
quick mode: 7ms
per layer: capture 0.1-14ms / UIA 223ms / CV 72ms / OCR 281ms
grounding 6/6:  "保存"→#6 button score 1.00 | "保存按钮" 0.95 | "取消按钮" 0.86
                "设置" 0.95 | "用户名输入框" 0.79 | "密码" 0.88
click:         hit the target program's WM_COMMAND, locally verified changed (pixels/element state/window: three independent proofs)
typing:        typed hello_paperclip, cross-process read-back matched, verified changed
UIA invoke:    button triggered directly through InvokePattern (no coordinates needed)
e2e:           mock model 5/5 scenarios, 84/84 assertions passed (see→click→DONE / JSON→click→DONE / see→type→DONE / 500 retries→DONE / multi-agent acceptance)
```
What is verified: a self-built `paperclip_uitarget.exe` (a standard Win32 control window) acts as the "victim program";
Paperclip finds the controls through screenshots + the element tree, performs a real click and real typing, and proves with the target program's own event log that the action really arrived.

### 3.2 Unit tests

```
pc_tests.exe      === 264 run, 0 failed, 3080 checks ===  (core/net/vision/agent)
pc_tests_core.exe === 18 run, 0 failed, 318 checks ===
paperclip.exe --selftest   143 checks, 0 failed (offline)
tests/e2e/run_e2e.py       5/5 scenarios, 84/84 assertions (mock model, no spend)
probe_agent / probe_cv / probe_cv2 / probe_sense / probe_platform / probe_ground / probe_studio 全部 PASS
```

### 3.3 Vision engine per-layer performance (1080p)

| Stage | Time | Notes |
|---|---|---|
| DXGI capture | 0.1-14 ms | still frames reuse the previous frame; cursor compositing included |
| Win32 control enumeration | <1 ms | every child control of the foreground window, exact rectangles |
| UIA element tree | 231 ms (483 elements, full desktop) / <50 ms (single window, optimization in progress) | authoritative Invokable elements |
| OCR (native) | 187 ms | foreground window crop + 2x upscale + coordinate restoration |
| CV rectangle detection | 21 ms | 1280-wide input, real desktop |
| CV text line detection | 16 ms | SWT stroke width transform |
| Frame diff | 6.4 ms | used by the verifier |
| **Full perception of a still frame** | **71 ms** | UIA/OCR hit the frame.seq cache, only capture + CV remain |

### 3.3.1 Real DeepSeek API end-to-end (measured 2026-11-15)

With a real API key (deepseek-flash, a text model) + the local vision engine, driving an external Win32 target program:

```
Goal: click the "Save" button inside the Paperclip UITarget window
  <see/>   → foreground window Paperclip UITarget, 176 elements (UIA 21 / CV 155)
  <click target="保存"/> → clicked #6 button "保存" (UIA id=2001), verified changed
  <verify/> → changed, DONE
target program event log: click save total=1        ← the real click reached the app

Goal: type paperclip_ok into the username input box
  <type target="用户名" text="paperclip_ok"/> → UIA value read-back confirmed (success)
target program event log: edit 2010 text=paperclip_ok   ← the real typing reached the app character by character
```
The model takes 0.9-2.2s per step, and the task completes in 3-4 steps (8.8-12.8s).

### 3.3.2 Chat workbench (DSH style)

`paperclip_studio.exe` has been upgraded from a "debug console" to a "chat-style Agent workbench":

- **Left column**: workspace directory tree, session list (new/switch/rename/delete, persisted to `UserData/sessions/*.json`), Agent list (state/step count), token statistics
- **Middle column**: the chat stream — user bubbles, assistant messages (markdown-lite), thinking blocks (collapsible), tool call cards (name/arguments/status/time/expandable full observation), auto-scroll
- **Right column**: Inspector tabs (live Vision view + element overlay / Elements / OCR / Grounding / Log / Recorder / Benchmark / Permissions / Settings)
- **Bottom**: multi-line input box (Enter sends, Shift+Enter inserts a newline, `!command` runs a shell command directly and inserts the result), dry-run toggle, model picker, send/stop
- **Top bar**: session name / model / permission mode / cumulative tokens / run state (capsule labels)

### 3.4 Studio

`probe_studio.exe`: 1456x939 window, DX11, ImGui 1.90.1, 8 panels, Chinese font, **50 FPS**, real-time perception on a background thread.

---

## 4. Project structure

```
paperclip/
├─ CMakeLists.txt              # modular build (core/net/platform/vision/agent/studio/apps/tests)
├─ include/paperclip/          # frozen public interfaces (layered, no circular dependencies)
│  ├─ core/    log util config
│  ├─ net/     http model base64 png
│  ├─ platform/ screen input process
│  ├─ vision/  image capture cv uia ocr elements resolver verifier engine memory recorder
│  ├─ agent/   tools context loop container
│  └─ studio/  app
├─ src/                        # implementation (one directory per module; probes/unit tests kept separate)
├─ apps/                       # paperclip(CLI) / studio / inspect / benchmark / uitarget
├─ tests/                      # unit tests + module probes under probes/
├─ third_party/                # imgui 1.90.1 / curl / sqlite3 / nlohmann json / stb
├─ Public/                     # config.txt / config.json (runtime configuration)
├─ UserData/                   # logs / screenshots / database / recorded macros
├─ docs/                       # ARCHITECTURE / VISION_ENGINE / STATUS
└─ scripts/                    # build.ps1 / abuild.ps1 / ...
```

Layered dependencies (one-directional):

```
apps → pc_agent → pc_vision → {pc_platform, pc_net} → pc_core
apps → pc_studio → pc_agent/pc_vision + imgui
```

---

## 4.5 CLI-first

Tasks follow the "**command line/file tools first, UI as fallback**" policy by default (`AgentOptions::cliFirst = true`):

| Category | Tools |
|---|---|
| Files/code | `ls` `read` `write` `edit` `grep` |
| Command execution | `run cmd="..." cwd="..."` (cmd /c semantics + timeout + stdout/stderr/exit code) |
| UI operations | `see` `find` `click` `type` `key` `scroll` `hover` `activate` |
| Dynamic perception | `watch seconds="2"` (motion regions/speed/direction/scene change) |
| Hearing | `listen seconds="2"` (loudness/recognized text), `sound_level` |
| Other | `record` `replay` `ocr` `uia` `screenshot` `verify` `spawn` `delegate` `ask` `done` … |

The system prompt states it explicitly: writing code/changing config/building/testing/batch operations/querying processes etc. **prefer the command line**, and only GUI-exclusive operations use the UI tools.
Measured (DeepSeek, real task "list the current directory files from the command line"): the model finished with `run cmd="dir"` directly, in 2 steps, without using any UI tool.

## 5. Tool protocol (available to the model)

The model names a tool in JSON on every step; the older XML tags still work. Both dialects may appear
in one reply and run in the order they are written. Tool calls are never echoed to the user: the chat
shows the cleaned answer plus the tool results.

```json
{"see": {}}
{"find": {"query": "Save", "role": "button"}}
{"click": {"target": "Save"}}
{"type": {"target": "username", "text": "hello"}}
{"key": {"text": "ctrl+s"}}
{"run": {"cmd": "dir"}}
{"see": {}, "click": {"target": "Save"}}     // one object may carry several calls, in written order
{"tool": "click", "target": "Save"}          // explicit form: tool names the call, sibling keys are arguments
```

- In the nested form the key is the tool name and its value is the argument object; in the explicit form
  `tool` names the call and the sibling keys are the arguments.
- A bare scalar lands on the tool's first parameter: `{"wait": 500}` → `ms`, `{"run": "dir"}` → `cmd`.
  An array of strings is joined into one body, one line per item
  (`{"write": {"path": "a.txt", "content": ["first line", "second line"]}}`).
- Argument names match the old XML attributes (`target`/`text`/`cmd`/`path`/`query`/`region`…).
- Only names that really exist in the registry count as calls: arbitrary JSON in prose (`{"note": …}`,
  `{"temperature": 0.7}`) is never executed.

The XML dialect remains available (`<see/>`, `<click target="Save"/>`, `<write path="a.txt">body</write>`)
for older prompts and hand-written scripts.

**The manual loads by chapter.** The system prompt carries only the table of contents; parameters, examples
and caveats are not resident in the context. Fetch a page when needed — fetched pages stay in the conversation:

```json
{"help": {}}                       the table of contents only (same list as the system prompt)
{"help": {"section": "pointer"}}   the whole "pointer" chapter
{"help": {"section": "click"}}     one tool: parameters, examples, caveats
<help section="click"/>            the old XML form, same effect
```

Chapters: `observe` perception and locating, `pointer` clicking and typing, `files` files, `shell` commands,
`desktop` desktop and recording, `vision` vision, `web` web and network, `team` multi-agent,
`meta` self-check and wrap-up, `plugin` plugins and MCP.

Agent-layer features: lenient parsing (double quotes/single quotes/no quotes/nested JSON and multi-call),
automatic verification after actions, automatic candidate retry on failure, context token budget and
compression, sub-Agent container (UI sub-Agents are serialized by an exclusive screen lock).

## 6. Current status and next steps

### Done ✅
- Modular refactor (v1 single file → layered libraries + 7 executables), full build in 12 seconds
- Local vision engine: DXGI capture / UIA / Win32 controls / in-house CV / native local OCR / grounding / verification / memory / record & replay
- Agent layer: 69 tools (including the chapter-loaded `help` manual and 6 browser tools), JSON-first lenient protocol, autonomous loop, sub-Agent container, CLI (`--selftest` 143/143)
- ImGui Studio: window + live view + element overlay + status bar + 8-panel skeleton (50 FPS)
- End-to-end acceptance 5/5 scenarios with 84/84 assertions, unit tests 264 cases / 3,080 assertions passing, every module probe has runnable evidence

### In progress 🚧
- **UIA performance**: the full desktop with 483 elements/231ms is usable, but a foreground single-window refresh was measured at 1-2.4s (anomalous); the engine degrades automatically;
  optimization is under way (batch properties, pattern whitelist, per-window caching). In the degraded state Win32+OCR+CV already covers most scenarios.
- **Studio panel contents**: the skeleton and the live view are done, the concrete interactions of the 8 panels are being filled in.
- **Deeper CV detection**: icon/checkbox state recognition, list row segmentation, game frame element recognition.

### Roadmap 📍
1. UIA foreground refresh <50ms; OCR down to <80ms (native batching + size adaptation)
2. Game mode: region capture >30fps, frame-diff state machine, template matching driving continuous actions
3. Grounding learning closed-loop self-evaluation (success-rate statistics + replay of failure samples)
4. Local small-model integration (vision embedding matching for grounding, replacing/strengthening OCR text matching)
5. Multi-monitor / high DPI / UAC-elevated window adaptation; virtual-desktop isolation for sub-Agents

---

## 7. Security notes

Paperclip has full local machine control (mouse/keyboard/commands). Please:
- First watch its plan in `--dry-run` mode; `paperclip_benchmark` only operates on its own self-built window.
- Do not let the Agent run freely on a machine holding sensitive data; prefer a VM/isolated environment.
- Any real input injection can be intercepted through the `InputGuard` in the config/code (dry-run / emergency stop).

## 8. Documentation index

Every document under [docs/](docs/) ships with the release (portable folder, zip and the installer), so it can be
read offline right after installation. The Start Menu also has a "文档目录 docs（离线阅读）" entry pointing at the folder.

**Design and architecture**

- [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md) — layered architecture, module responsibilities, build conventions, collaboration rules
- [docs/VISION_ENGINE.md](docs/VISION_ENGINE.md) — vision engine design: capture/element sources/grounding scoring/verification/memory
- [docs/VISION_GUIDE.md](docs/VISION_GUIDE.md) — vision engine guide with per-layer measured performance
- [docs/LOCAL_VLM_PROMPTS.md](docs/LOCAL_VLM_PROMPTS.md) — local VLM prompt design and tuning
- [docs/BROWSER.md](docs/BROWSER.md) — browser automation and CDP integration
- [docs/WORKFLOWS.md](docs/WORKFLOWS.md) — long tasks and workflow orchestration
- [docs/VIRTUAL_DESKTOP.md](docs/VIRTUAL_DESKTOP.md) — virtual desktop isolation
- [docs/HISTORY_RECOVERY.md](docs/HISTORY_RECOVERY.md) / [docs/HISTORY_SCALE.md](docs/HISTORY_SCALE.md) — session history recovery and scale

**Usage and models**

- [docs/LOCAL_MODEL.md](docs/LOCAL_MODEL.md) — local models: tiers, mirrors, memory, tuning, common errors
- [docs/PLUGINS.md](docs/PLUGINS.md) — plugins and MCP integration
- [docs/CODING_WORKFLOW.md](docs/CODING_WORKFLOW.md) — coding workflow: permission levels, workspace, structural rejection vs permission prompts
- [docs/DESKTOP_OPERATION_SKILL.md](docs/DESKTOP_OPERATION_SKILL.md) — the desktop-operation Skill's scope and how to write one

**Testing and acceptance**

- [docs/IME_TEST.md](docs/IME_TEST.md) — Chinese IME (input method) test manual
- [docs/WEBUI_TEST.md](docs/WEBUI_TEST.md) — Web UI test manual
- [docs/PRACTICAL_ACCEPTANCE.md](docs/PRACTICAL_ACCEPTANCE.md) — field acceptance checklist

**Status and release notes**

- [docs/STATUS.md](docs/STATUS.md) — the complete development record (very long, split by date)
- [docs/RELEASE_0.5.0.md](docs/RELEASE_0.5.0.md) — current release: changes, deliverables and installer behaviour
- Earlier releases: [0.4.8](docs/RELEASE_0.4.8.md) · [0.4.7](docs/RELEASE_0.4.7.md) · [0.4.6](docs/RELEASE_0.4.6.md) ·
  [0.4.5](docs/RELEASE_0.4.5.md) · [0.4.4](docs/RELEASE_0.4.4.md) · [0.4.3](docs/RELEASE_0.4.3.md) ·
  [0.4.0 RC1](docs/RELEASE_0.4.0_RC1.md) · [0.3.0](docs/RELEASE_0.3.0.md) · [0.2.3](docs/RELEASE-0.2.3.md)

**Probes and measurement reports (repository only, not shipped)**

- [tests/probes/probe_uia_bench.cpp](tests/probes/probe_uia_bench.cpp) — UIA capability measurement
  (483 elements / 231ms; the event and Pattern conclusions are in [docs/STATUS.md](docs/STATUS.md))
- [tests/probes/diag_ocr.cpp](tests/probes/diag_ocr.cpp) — WinRT OCR ABI probe (the origin of the native OCR)
- [src/vision/capture_dxgi.cpp](src/vision/capture_dxgi.cpp) — the DXGI desktop-duplication capture implementation
- [tests/probes/probe_studio.cpp](tests/probes/probe_studio.cpp) — ImGui + DX11 workbench reference implementation

---

## 9. Open source and acknowledgements

- **License**: [MIT](LICENSE) — free to use, modify, distribute and commercialize, as long as the copyright notice is kept.
- **Third-party components**: [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md) lists what is distributed with the repository —
  curl / Dear ImGui / nlohmann json / SQLite / stb, plus the dynamically linked Qt 6 (LGPL-3.0) at runtime.
- **Contributing**: [CONTRIBUTING.md](CONTRIBUTING.md) has the environment requirements, the four merge gates and the code conventions
  (in particular: do not write `.cpp` files through PowerShell text pipelines — the GBK round trip turns Chinese literals into `?`).
- **Safety**: this is a program that really operates your desktop. The default permission profile only "asks before acting", but please
  try new models/new plugins in a VM or an isolated environment. **Do not commit a `Public\config.txt` carrying a real API key
  into the repository** — `.gitignore` already blocks it, and an example configuration is at `Public\config.txt.example`.

### Directory at a glance

```
apps/          executables (CLI / Qt Studio / probes)
src/           engine implementation: vision / agent / net / core / platform / qt_studio
include/       public headers (same layout as src)
tests/         unit tests (pc_tests), e2e scripts, probes
plugins/       built-in plugins (download / vscode / devtools) and test fixtures
third_party/   vendored third-party sources and the curl runtime
docs/          architecture, vision engine, workflows, and release notes for each version
scripts/       build.ps1 / package.ps1 / local model management / installer
```

### Version

Currently `0.5.0`. Historical release notes are in [docs/RELEASE_0.5.0.md](docs/RELEASE_0.5.0.md) and
`docs/RELEASE_*.md`.

**English** | [简体中文](README.md)
