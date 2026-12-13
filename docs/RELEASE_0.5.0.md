# Paperclip v0.5.0

Windows 10/11 x64 版本，默认前端为 Qt 6 Studio。标准包提供便携目录和 Inno Setup 安装包。

## 权限模型：四档 + 弹窗申请

这一版把「权限」从「按运行模式互斥」改成「按动作类别放行」。旧版选择命令行 / 开发工作流后，点击、打字、
屏幕观察这些工具会被直接从注册表里剔除，于是同一个任务里「先跑命令再点一下界面」做不到；现在运行模式只
决定**这些动作要不要先问你**，工具本身始终在。

档位（Studio 权限按钮四选一，CLI `--permission`）：

| 档位 | 直接执行 | 先询问 |
|---|---|---|
| 只读 `read-only` | 观察屏幕、读文件、联网 | 写文件、命令、桌面动作 |
| 工作区内 `workspace` | 上面全部 + 工作区内的写入 | 命令、桌面动作、工作区之外的写入 |
| 自动审查 `auto`（默认） | 上面全部 + 桌面动作 | 命令、工作区之外的写入 |
| 完全权限 `full` | 全部 | 无 |

- 被询问时 Studio 弹出「拒绝 / 允许一次 / 一直允许」的对话框，对话框写明**具体目标**（例如
  `写入文件 · write → D:\Projects\Snake\main.cpp`）和当前档位；CLI 打印同样的三选一。
- 「一直允许」只在本进程内有效，不写配置文件；切换工作区或开始下一次运行会回到默认档，
  所以一次放宽不会带到下一次任务。
- 子 Agent 与主 Agent 共用同一个授权通道，子 Agent 缺权限时弹的是同一个框，而不是失败退出。
- `--dry-run` 下不弹框（不会有动作真的执行）；确实没有审批通道时明确拒绝并在结果里说明原因。

配置：

```ini
option permission_mode auto       # read-only | workspace | full | auto
```

旧的 `allow_ui / allow_shell / allow_file_write / require_approval_*` 仍然有效，含义变为**附加限制**：
它们只会让事情更严，不会被档位放宽。`--allow-workspace-write` 保留为 `--permission workspace` 的旧写法。

## 深色标题栏：属性设了不等于画了

旧版在深色主题下给主窗口调用 `DwmSetWindowAttribute(DWMWA_USE_IMMERSIVE_DARK_MODE)` 就结束了，但那个调用
返回成功并不代表标题栏会变暗——Windows 在窗口已经上屏之后不会为这条记录重画非客户区。实测同一段代码的
标题栏灰度是 232（浅色）。现在：

- 对已经可见的窗口（主题热切换、系统深浅色变化、之后新开的对话框），做一次非客户区重建
  （`GWL_STYLE` 去 `WS_CAPTION` → `SWP_FRAMECHANGED` → 恢复 → 再 `SWP_FRAMECHANGED`），这是探针里唯一
  「有效且不闪」的做法（hide/show 会闪，`WM_NCACTIVATE` 往返会被下一次激活覆盖，单次 frame-change 不可靠）；
- 用一个事件过滤器接住之后创建的顶层窗口，设置窗 / `QMessageBox` / `QFileDialog` 都跟随主题；无边框浮层跳过；
- 「这个色号的帧已经画出来了」这条记录只在窗口**可见时重建完**才写下。早先版本在窗口还隐藏时就写下记录，
  随后的 `Show` 便认为已经对了而跳过重建，主窗口于是永久顶着浅色标题栏（实测同一轮里设置窗深色
  `dialogDark=43`、主窗口浅色 `mainDark=244`）。

结果：深色主窗口标题栏灰度 **3**、浅色 **242**，对话框 **2 / 242**（修复前 232；窗口失焦时深色帧读到
40-50，两种都在阈值内）。

新增回归 `SMOKE_DARK_FRAMES`：旧的 `SMOKE_DARK_SURFACES` / `SMOKE_DIALOG_SURFACES` 用 `widget->grab()`
只渲染客户区、**抓不到标题栏**，所以标题栏一直浅色而断言全绿；新断言量窗口自己的非客户区
（`PrintWindow(PW_RENDERFULLCONTENT)` 抓 caption 条带给灰度均值——**不能用屏幕 `BitBlt`**，桌面被别的
窗口压住时会量到别人的浅色窗口，实测深色读出 181/249）。主窗口与真开的设置窗各测深浅两轮，深色要求 < 100、
浅色要求 > 180，且要求差值 ≥ 80（深色帧在失焦时是 40-50，只有差值才抓得住「属性记了但没重画」）。
这条断言只判「能测量的窗口」：窗口被最小化时先 `showNormal()` 并等最多 1s 到 `isExposed()`，
仍测不到就报 `SMOKE_DARK_FRAMES skipped_not_composited`、判为通过（最小化窗口的 `GetWindowRect`
是 -32000 的图标矩形，压根没有 caption 条带，那不是主题回归；而「属性记了但没重画」的窗口是可测量的，
读到 230 左右的浅色，照样会被断言抓住）。

## 开源

- 仓库以 **MIT** 协议发布（`LICENSE`，版权人 `Paperclip contributors`）；第三方组件许可见
  `THIRD_PARTY_NOTICES.md`，其中 Qt 6 是动态链接的 LGPL-3.0，随包分发的 DLL 必须保持可替换。
- 新增 `CONTRIBUTING.md`：环境要求、四条合并门槛（构建 / `pc_tests` / `--selftest` / `--smoke`）、
  代码约定与安全改动要求。
- 仓库整理：删掉历次临时构建目录与运行产物（`build-*`、`dist`、`_smoke`、`tests/e2e/_runs`、
  恢复期的脚本与日志），`.gitignore` / `.gitattributes` 重写，源码与文档里的本机绝对路径
  （开发机上的仓库目录、用户主目录名）全部改成相对写法或环境变量，
  测试里的一条真实 API Key 换成合成值。

### 双语说明与发行包内容

- `README.md`（简体中文）与 `README.en.md`（English）并行维护，两版顶部的语言切换行互相指向。
  英文版按段落 1:1 对照翻译：标题层级、代码块、列表、表格行列、链接与所有数字都与中文版一致，
  代码块只翻译注释，可复制的命令和程序真实输出保持原文。围栏里仍保留少量中文，那是真实的界面
  文案、OCR 结果和 `paperclip.exe "用中文任务描述"` 这类示例命令——照抄才能跑通。
- 发行包现在带**全部**说明文档：`docs\` 下 27 个 Markdown 全部随包分发（由 `scripts\package.ps1`
  扫描 `docs\*.md` 得到，不再是手写白名单），根目录另有 `README.md`、`README.en.md`、
  `LICENSE`、`THIRD_PARTY_NOTICES.md`、`CONTRIBUTING.md`。
- 两份开箱即用的运行说明：`README-运行说明.txt`（简体中文，主用）与 `README-EN.txt`（English）。
  两者章节编号、命令行、模型档位数字完全一致；打包时缺任一即失败，不再用通配符取第一个文件。
- 安装包向导提供**简体中文 / English** 两种语言（`scripts\ChineseSimplified.isl` 取自 Inno Setup
  上游官方翻译）；`LicenseFile` 指向 `LICENSE`，安装前显示 MIT 协议页；开始菜单新增
  `README-运行说明（简体中文）`、`README - Runtime notes (English)`、`README（完整说明，简体中文）`、
  `README (English)`、`LICENSE（MIT 协议）`、`THIRD_PARTY_NOTICES（第三方许可）`、
  `文档目录 docs（离线阅读）` 七个入口（中英各一套文案，随向导语言切换）。
- Logo 出现在向导的两个位置：大图（欢迎页/完成页）按 164x314、246x471、328x628 三档 DPI 提供，
  小图（页眉）按 55x55、83x83、110x110 三档，均由 `assets\branding\logo_1024.png` 等比缩放生成，
  文件名遵循 Inno Setup 6 的 `@1.5x` / `@2x` 约定，`WizardImageFile` / `WizardSmallImageFile`
  可用逗号列出多档。
- `README.md` 里还有两处死链失效，一并修好：Platform 徽章的锚点原来指向不存在的
  `#22-运行环境`（现指向「依赖清单与检查」），「开源与致谢」与「文档索引」原来都编号为 `## 8`
  （后者改为 `## 9`）。英文版同步。
- 「工程结构」里列的 `spikes/` 与 `legacy/v1/` 从基线起就不在仓库里，指向它们的三条探针链接
  全是死链；现在改为真实存在的 `tests/probes/probe_uia_bench.cpp`、`tests/probes/diag_ocr.cpp`、
  `src/vision/capture_dxgi.cpp` 与 `tests/probes/probe_studio.cpp`。中英两版共 52 条链接逐条校验，
  无缺失目标。

## 工具协议：JSON 优先，手册按章加载

模型现在用 JSON 指名工具，旧 XML 标签继续兼容；两种写法可混在一条回复里，按出现位置执行。

- **两种形状**：嵌套形 `{"click": {"target": "保存"}}`（键是工具名，值是参数对象）与显式形
  `{"tool": "click", "target": "保存"}`（`tool` 指名，同级键是参数）。一个对象可带多个调用，
  `{"see": {}, "click": {"target": "保存"}}` 按写入顺序执行——不是 JSON 库的字母序
  （`click` 排在 `see` 前，直接照字母序会先点后看）。
- **标量有落点**：`{"wait": 500}` → `ms`，`{"run": "dir"}` → `cmd`；字符串数组按行合并为正文
  （`{"write": {"path": "a.txt", "content": ["第一行", "第二行"]}}`）。
- **只有注册表里的工具名算调用**：散文里的 `{"note": …}`、`{"temperature": 0.7}`、协议回显
  `{"name": "click"}` 一律不执行；名字还必须落在 `[a-z0-9_]` 内。这条闸门是「更直观」不等于
  「更危险」的分界。
- **调用不再漏进聊天**：`displayReply` 与 Studio 的 `stripToolMarkup` 原来只清洗 XML，模型发 JSON
  会把整段调用原文显示给用户。现在 `ToolRegistry::stripToolCalls` 先清标签、再按跨度挖掉 JSON 调用，
  状态行与聊天正文都走它。

工具手册拆成 11 章（`observe`/`pointer`/`files`/`shell`/`desktop`/`vision`/`web`/`team`/`meta`/
`plugin`/`misc`）：

- 系统提示词只带**目录**（1,716 字节）：每章一行，列出章内工具名与一句适用范围。
  69 个工具的参数、示例和注意事项合计 19,351 字节，需要时按页取，不常驻上下文。
- 新增 `help` 工具（只读权限）：`<help/>` 目录、`<help section="pointer"/>` 整章、
  `<help section="click"/>` 单工具页（参数、示例、`注意:` 行）。返回结果作为观测进入历史，
  取过的页留在本次对话里，不必重复取。
- 每个工具新增 `doc` 字段（易错工具才有，例如 `edit` 要求唯一匹配、`grep` 跳过 `build/third_party/legacy`、
  `run` 退出码非 0 即失败），由 `defaultToolDoc()` 按名字兜底填充。
- `help` 同时进了宽松解析的工具名表与三条受限路线（桌面 / 编码 / 指针窗口）的白名单，
  否则受限模式下模型能看见目录却取不到页。
- 固定开销：默认档系统提示词 4,542 字节 / 约 1,050 tokens，本地档 4,120 字节 / 约 954 tokens
  （原来 62 个工具的 name(params) 平铺换来这份目录 + 按需章节）。

## 修复

- `permissions.cpp`：`pathInsideWorkspace()` 原来按**进程 cwd** 解析相对路径 target，而工作区来自
  `--workspace DIR`，于是每个相对写入都被判成「写到工作区之外」而 `policy_denied`。现在相对路径
  先拼到工作区再解析。
- `check` 工具不再归入 shell 权限：它只做 JSON / Python 语法校验（`.py` 走工具自带的固定解释器脚本），
  不执行项目代码，之前会让编码工作流在无审批通道时直接失败。
- 编码模式下「越界路径 / 参数非法」这类结构性拒绝先于权限提问，不再给用户一个答了也没用的弹窗；
  `build` / `test` 不再被弹两次确认。
- Studio 右侧工具面板的开关按钮初始态与实际可见性不一致，导致 `--smoke` 的 `inspector close`
  断言失败；两处「点开关 → 验证 → 再点回来」的检查改为记录进入态后恢复，不再依赖被检查代码
  是否顺手改了开关。

## 其它

- 新增离线回归：档位别名与路径边界（`permission_mode_names_round_trip`）、逐档询问行为
  （`permission_modes_decide_ask_instead_of_hiding`）、运行模式不再隐藏工具（`run_mode_no_longer_hides_tools`）、
  开发模式提示词不暗示禁用 UI 工具（`coding_mode_prompt_does_not_forbid_ui_tools`）。
- `pc_tests`：264 用例 / 3080 断言全绿；CLI `--selftest` 143 项全绿；Studio `--smoke` 全绿（含权限档路由与
  深色标题栏断言）。
- 「开发任务 / 命令行开发模式」**不禁用** UI 与命令行工具：`click`/`type`/`key`/`see`/`run` 仍在工具清单里，
  只是默认不主动用、按权限档询问。之前提示词写成「只使用授权项目目录的开发工具」，读起来像禁用，已改写。
- 交付物：
  - 便携目录 `dist\Paperclip-v0.5.0`（92 个文件 / 约 284 MB），整个文件夹拷走即可运行。
    默认构建（带探针）是 107 个文件 / 约 842 MB；探针占 584 MB，发版用 `-SkipProbes`。
  - 便携包 `dist\Paperclip-v0.5.0-portable.zip`（约 88 MB）。
  - 安装包 `dist\Paperclip-v0.5.0-Setup.exe`（约 77 MB），Inno Setup 6 编译。
    `/VERYSILENT /DIR=<dir>` 安装后 `paperclip.exe --version` 输出 `Paperclip 0.5.0`、
    `paperclip_qt_studio.exe --smoke` exit 0；卸载后安装目录与开始菜单项均已移除，
    只保留程序运行时自己创建的 `UserData\`（会话历史与记忆库，卸载不清用户数据）。
  - **精确字节数与哈希不写在本文件里**：本文件本身会被打进便携目录和安装包，写死数字
    必然自相矛盾。权威数据在包外：
    - `dist\SHA256SUMS.txt` — `sha256sum -c` 可直接校验的清单（纯 `hash  name` 行，无行尾尾巴）。
    - `dist\SHA256SUMS-bytes.txt` — 每个产物的精确字节数与 MB。
    - 两份都由 `scripts\package.ps1 -Sums` 生成，随包一起重生成。
  - `scripts\verify_release.ps1` 重新算出上面全部结论（只读，不打包）：11 项检查覆盖产物哈希与字节、
    包内 27 项必需文件、6 个 Qt 插件目录、`docs\` 与仓库逐文件一致、根目录 5 份文档、
    两套运行说明的版本横幅、zip 内容与目录双向一致、`.package_ready` 清单、密钥泄漏、
    `UserData` 必须为空、以及「安装包是否比清单新」（防止改完文档忘了重编）。
  - 包内 `Public\config.txt` 的 key 全部为 `sk-REPLACE_ME`；`UserData` 只保留空目录
    （早期构建曾把开发机的 `paperclip.db` 带进包内，已修）。
- 安装向导恢复「选择目标位置」页（`DisableDirPage=no`），可以装到别的盘/目录；静默安装仍装到默认位置，
  换目录用 `/DIR="..."`。
- 老 ImGui Studio（`src/studio/`）已被废弃，本版不再维护它的界面；它保留的只有权限审批弹窗。

