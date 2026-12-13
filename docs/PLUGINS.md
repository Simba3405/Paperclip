# Paperclip 插件系统与示例插件（PLUGINS）

> 本文由 vision-sense 起草（2026-11-17），与 agent-core 的 `PluginManager`
> （`include/paperclip/agent/plugins.h` / `src/agent/plugins.cpp`）对齐；agent-core 可合并/改名。
> 已实现能力：`paperclip.exe --plugins`（列出）、`--plugin <id>`（只启用某插件跑任务）、
> `--preset <id>`（跑插件 agent 预设）、`plugin_skill` / `plugin_integration` 通用工具、`.pcplugin` ZIP 安装。
>
> **维护归属**：`plugins/download/`、`plugins/openhacker/`、`plugins/vscode/` 由 **vision-sense** 维护；
> `plugins/devtools/`、`plugins/fixtures/` 由 **agent-core** 维护。自制插件请新建独立目录，不要改别人的。
> 手把手自制插件教程见 [`plugins/README.md`](../plugins/README.md)。

---

## 1. 目录结构（每个插件一个目录）

```
plugins/<id>/
  plugin.json          # manifest（必需；PluginManager 只扫描含这个文件的子目录）
  README.md            # 说明（可选，给人看）
  skills/*.md          # 技能文档（插件技能摘要会注入 system prompt；可用 plugin_skill 读全文）
  agents/*.json        # agent 预设（每个文件一个预设；也可内联在 manifest.agents）
  tools/*.json         # 工具定义（每个文件一个工具或数组；也可内联在 manifest.tools）
  scripts/*.ps1|*.py   # 工具/集成脚本实现
  integrations/*.ps1   # 第三方软件互联脚本（VS Code / GitHub / Cloudflare …）
  data/                # 可选：授权文件示例、模板等
```

PluginManager 解析顺序：`plugin.json` → `tools/*.json` / `agents/*.json` → `integrations`；
`skills` 若 manifest 没写就自动收集 `skills/*.md`。

### ⚠️ 不要同时内联和放文件（实测行为）
- **工具**：内联 + `tools/*.json` 同名会注册两次（后写覆盖，功能不坏但目录里会重复，不推荐）。
- **Agent 预设**：内联 + `agents/*.json` 同 id 会让"裸 id"查找变歧义（`findPreset` 返回 nullptr）；
  必须二选一（本仓库示例插件用 `agents/*.json` 文件形式）。

## 2. manifest 字段

| 字段 | 类型 | 说明 |
|---|---|---|
| `id` | string | 插件 id（缺省用目录名；非法字符会被替换为 `_`） |
| `name` | string | 显示名 |
| `version` | string | 版本（默认 0.0.0） |
| `description` | string | 一句话描述（`--plugins` 里显示） |
| `author` | string | 作者 |
| `capabilities` | string[] | 能力标签（下载/安全/IDE…），会进技能摘要 |
| `skills` | string[] | 技能 md 相对路径（如 `skills/download.md`；空则自动扫描） |
| `integrations` | object[] | `{type, script, description}`（见 §4） |
| `permissions` | object | `{"allow_shell": bool, "allow_file_write": bool}`，默认 shell=true、写文件=false |
| `tools` | object[] | 工具定义（可选，见 §3；本仓库示例放 `tools/*.json`） |
| `agents` | object[] | agent 预设（可选，见 §5；本仓库示例放 `agents/*.json`） |
| `warning`/`license` 等 | 其它 | 解析器忽略未知字段，可安全用于文档/Studio 展示 |

## 3. 工具（tool）定义

```json
{
  "name": "download_url",
  "description": "用 curl.exe 下载 URL 到指定目录 …",
  "command": "powershell -NoProfile -ExecutionPolicy Bypass -File \"scripts\\download_url.ps1\" -Url \"{{url}}\" -Dest \"{{dest}}\"",
  "args": [
    {"name": "url", "required": true, "description": "URL"},
    {"name": "dest", "required": false, "default": "-", "description": "目录"}
  ],
  "timeout_ms": 600000
}
```

执行语义（`PluginManager::registerTools` 实测）：
1. 工具注册进 ToolRegistry（带 `summary`/`usage`，归入 `plugin` 章；模型用
   `{"download_url": {"url": "..."}}` 或旧的 `<download_url url="..."/>` 调用；手册里用
   `<help section="plugin"/>` 查看整章）。
2. 执行时：`args` 里 `required` 缺参 → 直接返回错误提示（不会跑命令）；
   必填参数值等于空字符串也会被视为缺参。
3. `command` 展开：`{{plugin_dir}}` → 插件目录；`{{arg名}}` → 参数值（**不做 shell 转义**，
   值里不要带双引号/换行；可选参数缺省时会变成空字符串）。
4. 实际执行：`cmd /c cd /d "<plugin_dir>" && <command>`，带 `timeout_ms`。
5. **重要（实测踩坑）**：因为管理器先 `cd` 进插件目录，命令里的脚本路径应写**相对插件目录**
   （`-File "scripts\\download_url.ps1"`）。写成 `{{plugin_dir}}\\scripts\\...` 会变成
   `<plugin_dir>\<plugin_dir>\scripts\...` 找不到文件。
6. 可选参数建议：要么给非空 `default`，要么让脚本容忍空字符串（`cmd` 下空串可以传，
   但 `-` 单独一个参数会被 PowerShell `-File` 解析报错，别用 `-` 当哨兵）。
7. 权限：插件 `allow_shell=false` 或运行策略 `allowShell=false` 时工具被拒绝；
   插件工具同样走四档权限（`plugin_integration` 属命令行类，`plugin_skill` 属只读类），
   档位不足时会先请求授权而不是直接失败；`--dry-run` 只打印将要执行的命令。

通用工具（PluginManager 自动注册，所有插件可用）：
- `<plugin_skill plugin="download" path="skills/download.md"/>`：读技能全文；不传 path 列出技能。
- `<plugin_integration plugin="vscode" type="vscode" file="src/main.cpp"/>`：跑 `integrations/<script>`，
  调用参数以 `-参数名 值` 追加给脚本。

## 4. 集成（integration）脚本

```json
"integrations": [
  {"type": "vscode", "script": "integrations/vscode.ps1", "description": "检测 VS Code 是否可用"}
]
```
调用：`<plugin_integration plugin="vscode" type="vscode"/>` → 执行
`powershell -File "<plugin_dir>/integrations/vscode.ps1" -<调用参数>`。
集成脚本最好接受 `-Action/-File/-Line` 等通用参数（至少 `param()` 别让未知参数报错），
返回一行 JSON 并带 `installHint`（未安装第三方 CLI 时给建议，不崩溃）。

## 5. Agent 预设

```json
{
  "id": "recon", "name": "侦察兵", "role": "recon",
  "goal": "在已授权范围内做侦察 …",
  "system_prompt": "你是 …（规则/边界）",
  "model_tier": "recon",
  "tools": ["scope_check", "recon_dns", "scan_ports", "web_probe", "write_report"],
  "ui": false
}
```
- `model_tier` 是模型路由键（`planner/vision/recon/fighter/synth/chat`），决定用哪个模型。
- `--preset <id>` 支持 `plugin:agent` 或全局唯一的裸 id；**同名/同 id 重复会导致裸 id 歧义**。
- `tools` 是该预设"允许做什么"的提示（doc），实际工具仍由 PluginManager 注册。

## 6. 已交付示例插件（本仓库）

```
plugins/
  download/       下载管家      工具 2 个    预设 1 个    技能 2 个
  openhacker/     安全测试工具箱 工具 6 个    预设 3 个    技能 5 个   （仅授权使用）
  vscode/         VS Code 互联  工具 2 个    预设 1 个    技能 1 个    集成 1 个
  devtools/       （agent-core 交付）IDE/GitHub/Cloudflare 互联，工具 4 个 / 预设 1 个 / 集成 3 个
  fixtures/       （agent-core 交付）selftest 夹具（echo/bad/preset）
  README.md       “如何自制插件”教程（目录/manifest/工具相对路径规则/.pcplugin 打包）
```

### download（下载管家）
- 工具：`download_url`（curl 断点续传/重试/超时，返回 JSON：path/bytes/sha256/elapsedMs/backend）、
  `list_downloads`（列目录 JSON）。
- 预设：`downloader`（chat tier）；技能：`skills/download.md`、`skills/verify.md`。
- 验证：真实下载 `https://example.com` → `{"ok":true,"bytes":577,"sha256":"25dd…","backend":"curl.exe"}`。

### openhacker（授权安全测试工具箱）⚠️
> **仅用于授权渗透测试/自有资产。未授权扫描或攻击他人系统可能违法。**
> 测试前必须取得书面授权，并在 `UserData/security/authorization.txt` 填 `authorized_by/expiry/targets`；
> 每次先 `scope_check` 确认范围。只做只读侦察 + 非破坏性模板扫描，不含漏洞利用/爆破/DoS。
- 工具：`scope_check`（授权校验）、`recon_dns`（A/AAAA/MX/TXT/NS）、`scan_ports`（nmap -sV，
  缺 nmap 返回安装建议）、`web_probe`（curl -I/-s）、`nuclei_scan`（缺 nuclei 返回安装建议）、
  `write_report`（写 `UserData/security/report_<时间>.md`，带授权声明）。
- 预设：`recon`(recon tier) / `scanner`(chat) / `reporter`(planner)；
  技能：`skills/scope.md`、`skills/recon.md`、`skills/web.md`、`skills/report.md`、
  `skills/vulnerability-verification.md`（漏洞验证边界与报告结构）。
- 验证：授权文件命中 `ok=true`、越权目标拒绝；nmap/nuclei 缺失时返回 `installHint`（exit 2，不崩溃）。

### vscode（VS Code 互联，轻量示例）
- 工具：`vscode_open`（`code --reuse-window`，可选 `--goto file:line`）、
  `vscode_list_extensions`（只读列扩展）；集成：`integrations/vscode.ps1`（检测安装/版本/扩展数）。
- 预设：`coding-assistant`（chat）；技能：`skills/vscode.md`。
- 本机未装 VS Code：工具返回 `installHint`（winget install Microsoft.VisualStudioCode），不崩溃。

## 7. 示例命令

```powershell
# 列出插件（manifest 解析 + 工具/预设/技能/集成）
.\build\bin\paperclip.exe --plugins

# 只启用 download 插件跑任务
.\build\bin\paperclip.exe --plugin download "下载 https://example.com 到 UserData/downloads 并校验大小和 SHA256"

# 只启用 openhacker（先授权再侦察）
.\build\bin\paperclip.exe --plugin openhacker "先确认 UserData/security/authorization.txt 授权范围，再对 example.com 做 DNS 侦察并写报告"

# 用插件预设跑子 agent（plugin:agent 或全局唯一裸 id）
.\build\bin\paperclip.exe --preset download:downloader "把 URL 列表下载并归档"
.\build\bin\paperclip.exe --preset openhacker:recon "对已授权目标做侦察摘要"

# 不经过 agent，直接跑脚本验证（等价于插件工具内部命令）
powershell -NoProfile -ExecutionPolicy Bypass -File .\plugins\download\scripts\download_url.ps1 -Url "https://example.com" -Dest "$env:TEMP\dl_test"
powershell -NoProfile -ExecutionPolicy Bypass -File .\plugins\openhacker\scripts\scope_check.ps1 -Target example.com -ScopeFile plugins\openhacker\data\authorization.example.txt
powershell -NoProfile -ExecutionPolicy Bypass -File .\plugins\vscode\integrations\vscode.ps1
```

## 8. 验证记录（2026-11-17，vision-sense 实跑）

| 项目 | 结果 |
|---|---|
| JSON 合法性 | `python -c "json.load"` 全部 18 个插件 JSON 通过（`plugins/fixtures/bad` 是故意坏 manifest，不计） |
| PowerShell 兼容 | 所有 `plugins/**/*.ps1` 带 UTF-8 BOM（Windows PowerShell 5.1 中文解析必需） |
| `--plugins` | 扫描出 4 个有效插件：devtools/download/openhacker/vscode（工具/预设/技能/集成全部解析） |
| PluginManager 直接测试 | 临时 C++ harness：`scan valid=4`；注册 `download_url/list_downloads/scan_ports/vscode_open`；预设 `downloader`、`openhacker:recon/scanner/reporter`、`vscode:coding-assistant` 均可查找 |
| 工具执行（经 PluginManager） | `list_downloads` ok / `web_probe` ok（HEAD 200 cloudflare）/ `recon_dns` ok（A/NS 记录）/ `download_url` ok（577B + sha256）/ `vscode_*` 缺 VS Code 时返回 installHint |
| `--selftest` | **SELFTEST OK：124 项检查 0 失败**（插件段扫描/工具解析/预设/集成声明/工具注册/技能摘要全部 PASS） |
| 真实插件任务 | `paperclip.exe --plugin download "下载 https://example.com 到 UserData/downloads"` → **exit 0，19.4s，6 步/9 次工具调用**，最终生成 `UserData/downloads/example.com.html`（577 B，内容校验为 Example Domain） |
| 目录一致性 | 每个插件 `plugin.json.skills` 与磁盘 `skills/*.md` **完全一致**；`tools/*.json`、`agents/*.json` 无重复/孤儿（并发写入的多余技能文件已清理） |
| download 脚本真实下载 | `https://example.com` → 577 B，`sha256=25ddf2c8…`，`elapsedMs≈2.9-4.0s`（首次 DNS/TLS 慢） |
| openhacker 脚本 | scope_check 授权命中/越权拒绝；recon_dns 返回 JSON 数组；web_probe HEAD/GET 正常；scan_ports/nuclei_scan 缺依赖 → `installHint` + exit 2；write_report 生成带授权声明的 md |
| vscode 脚本 | 未安装时 `{installed:false, installHint}`（exit 2），不崩溃 |

## 9. 安全与权限

- 插件默认 `allow_shell=true, allow_file_write=false`；高风险动作（删文件/执行下载物）应走 `run` + 人工确认。
  插件工具类别由 `defaultToolPermission` 判定，因此它们和内置工具共用同一套四档授权与同一个授权对话框。
- openhacker 必须"授权先行"：没有 `authorization.txt` 或目标不在列表 → `scope_check` 拒绝，**不得绕过**。
- download 只下载不执行；不要自动运行下载来的 exe/脚本。
- vscode 只读/打开文件，不改源码。
- 插件输出统一的"一行 JSON + `installHint`"约定，方便 agent 解析与向用户给安装建议。

## 9.5 插件自带外挂程序（manifest `mcp` 块 / 任意语言可执行）

插件可以直接"外挂一个程序"：在 `plugin.json` 加可选 `mcp` 块，PluginManager 会启动该
子进程（MCP stdio JSON-RPC），把工具注册成 `mcp__<pluginId>__<tool>`，并在插件停用 /
reload / 进程退出时停止它。失败只影响该插件的 MCP 工具（`PluginInfo.mcpError` 可见），不崩。

```json
{
  "id": "mydb",
  "mcp": {
    "command": "python",
    "args": ["server.py"],
    "env": { "DB_PATH": "data/app.db" },
    "autoStart": true,
    "timeoutMs": 20000
  }
}
```

- `command` 可为任意可执行程序：`.exe`、`python`、`node`、`.bat`，也可 `uvx`/`npx` 拉起现成 MCP server；
- `args` 里的 `{{plugin_dir}}` 与相对路径（如 `server.py`、`../../tools/x.py`）会解析成绝对路径；
- 示例插件：`plugins/fixtures/plugin-mcp/`（指向 `tests/fixtures/fake_mcp_server.py`，提供 echo/add）；
- 普通插件工具（`tools[].command`）同样可以调用任意 exe/脚本，适合一次性命令；`mcp` 块适合
  需要常驻会话/多工具/状态的外部程序；
- `autoStart=false` 时仅在启用/`registerTools` 后启动；`PluginManager::report()` 会显示
  `外挂程序(MCP): 状态=运行中，工具 N 个` 或启动错误。

## 10. MCP 第三方插件（Model Context Protocol，stdio）

MCP 是 Anthropic 提出的开放协议：第三方 MCP server 通过 **stdin/stdout** 暴露工具，Paperclip 作为
**stdio 客户端**连接并把工具注册成自己的工具（名字 `mcp__<server>__<tool>`），agent 可直接调用。
与"插件（plugin.json）"互补：插件是 Paperclip 自己的目录格式；MCP 是生态标准，能直接接入现成 server。

### 10.1 配置（`Public/config.json` 顶部）

```json
{
  "mcp_servers": [
    {
      "name": "filesystem",
      "command": "npx",
      "args": ["-y", "@modelcontextprotocol/server-filesystem", "D:/work"],
      "env": { "NODE_OPTIONS": "--max-old-space-size=512" },
      "timeoutMs": 30000,
      "enabled": true
    },
    {
      "name": "fetch",
      "command": "uvx",
      "args": ["mcp-server-fetch"],
      "timeoutMs": 60000
    }
  ]
}
```

- 字段：`name`（唯一，决定工具名前缀）、`command`（可执行）、`args`（数组）、`env`（额外环境变量，其余继承）、
  `timeoutMs`（单次请求超时，默认 30000）、`enabled`（默认 true）。
- v1 文本配置兜底（`Public/config.txt`）：
  `option mcp_servers_json [{"name":"filesystem","command":"npx","args":["-y","@modelcontextprotocol/server-filesystem","D:/work"]}]`
- **坏配置容错**：缺 name/command、JSON 语法错误的条目会被跳过，不影响其它 server，也不会让程序崩溃；
  启动失败只标记该 server 不可用（`--mcp-status` 里显示 `[FAIL] 原因`）。
- 示例文件：`tests/fixtures/mcp_config_example.json`（可直接拷进 `Public/config.json` 的 `mcp_servers`）。

### 10.2 常用 MCP server（示例）

| server | 启动命令 | 用途 |
|---|---|---|
| filesystem | `npx -y @modelcontextprotocol/server-filesystem D:/work` | 读写指定目录（务必限定目录） |
| fetch | `uvx mcp-server-fetch` | 抓网页转 markdown |
| git | `uvx mcp-server-git --repository D:/repo` | git log/diff/status 等只读操作 |
| sqlite | `uvx mcp-server-sqlite --db-path D:/data/app.db` | 查询本地 SQLite |
| puppeteer | `npx -y @modelcontextprotocol/server-puppeteer` | 浏览器自动化（需 Chrome，较重） |
| memory | `npx -y @modelcontextprotocol/server-memory` | 简单知识图谱记忆 |

- Node 系：`npx -y <pkg>`（首次会自动下载包）；Python 系：`uvx <pkg>`（需要 uv）或 `python -m <module>`。
- **国内镜像**：npm `npm config set registry https://registry.npmmirror.com`；pip `pip config set global.index-url https://pypi.tuna.tsinghua.edu.cn/simple`；
  uv 可设 `UV_DEFAULT_INDEX=https://pypi.tuna.tsinghua.edu.cn/simple`。首次 `npx/uvx` 拉包慢多半是网络问题，先在终端手动跑一遍预热缓存。
- 某些 server 需要 API key：写进 `env`（例如 `"GITHUB_TOKEN": "..."`）；**不要把带密钥的 config.json 提交到仓库**。

### 10.3 使用

```powershell
# 一次性查看所有 MCP server 状态/协议版本/工具数（含 JSON，便于自动化）
paperclip.exe --mcp-status

# 正常跑任务（启动时自动连接并注册 mcp__* 工具；agent 可像内置工具一样调用）
paperclip.exe "用 mcp__filesystem__read_file 读取 D:/work/readme.txt 并总结"

# 交互模式里管理（不退出 CLI）
> /mcp status      # 打印每个 server 状态/工具
> /mcp reload      # 重新扫描配置并重启所有 server（改 config.json 后无需重启 CLI）
```

- 协议：JSON-RPC 2.0 over stdio；默认按行分隔 JSON；兼容 LSP 风格 `Content-Length: N\r\n\r\n{...}` 帧。
- 握手：`initialize`（protocolVersion 2024-11-05，clientInfo paperclip/2.0.0）→ `notifications/initialized` → `tools/list`；
  调用：`tools/call`（`arguments` 透传；`isError:true` 返回失败；`content[].text`/resource.text 拼接成观察文本）。
- stderr 被单独收集（最多 8KB 尾部），启动/调用失败时会带进错误信息，方便排查。
- 超时/崩溃：请求超时返回错误（默认 30s，可用 `timeoutMs` 调整）；server 进程退出会被检测到并标记不可用，
  后续调用立即失败而不是卡住；`/mcp reload` 或 `--mcp-status` 可重新拉起。
- 服务生命周期随 CLI 会话：退出时关闭 stdin 并结束子进程；不会残留后台 server。

### 10.4 安全提醒（重要）

- **MCP 工具能执行任意命令/读写文件**（由 server 实现决定）——只接入你信任的 server；优先用官方/知名实现，
  接入前看一下 server 的源码与其声明的工具列表。
- 给 filesystem/git 等 server 传**最小权限的目录**，不要直接给 `C:/` 或用户主目录；`env` 里只放必要的 key。
- 高风险工具（删文件、执行下载物、shell）建议保持 agent 的权限策略（`allow_shell`/`deny_tools`/批准模式），
  或按需在 config 里 `"enabled": false` 临时禁用。
- 不要自动运行从网上下载后未校验的 server 二进制；`npx -y`/`uvx` 会执行包代码，等同于信任该包。
- `--mcp-status` 只做握手 + `tools/list`，不会实际调用工具（无副作用）。

### 10.5 测试与验收

- fake server：`tests/fixtures/fake_mcp_server.py`（纯 Python 标准库，提供 `echo`/`add`/`slow`/`fail`，
  支持 `--crash` 模拟崩溃、`--lsp` 输出 Content-Length 帧、`env.PC_FAKE_MCP_PREFIX` 验证环境变量透传）。
- 单元/集成测试：`tests/test_mcp.cpp`（配置解析/容错、启动/握手/工具列表、echo/add/fail 调用、超时（sleep 2s + timeout 300ms）、
  崩溃检测、env 透传、LSP 帧、Manager 注册+执行+reload+禁用），`pc_tests --filter mcp` 全绿。
- `paperclip.exe --selftest` 含 MCP 段（用 fake server 验证启动/握手/tools/call/超时/崩溃/注册/执行/report）；
  `probe_agent` 含 MCP 冒烟（注册 4 个工具并真实执行 `mcp__fake__add` 返回 42）。
- 真机示例（本机实测）：`--mcp-status` → `[OK] fake pid=… protocol=2024-11-05 tools=4`；
  `mcp__fake__add` 经 ToolRegistry.execute 返回 `10`；agent 一步任务可调用 MCP 工具。
