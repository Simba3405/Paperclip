# 如何自制 Paperclip 插件

Paperclip 插件 = `plugins/<id>/` 目录（或打包成单个 `.pcplugin` 文件）。插件可以提供：
**工具**（跑命令行子进程）、**技能文档**（注入 prompt / 可被 `<plugin_skill>` 读取）、
**agent 预设**（`--preset` 直接跑）、**第三方软件集成脚本**（VS Code / GitHub / Cloudflare …）。

> 维护归属：`plugins/download/`、`plugins/openhacker/`、`plugins/vscode/` 由 vision-sense 维护；
> `plugins/devtools/`、`plugins/fixtures/` 由 agent-core 维护。自制插件请新建独立目录，避免改别人的。

---

## 1. 最小目录结构

```
plugins/my-plugin/
  plugin.json          # 必需：manifest
  skills/*.md          # 可选：技能文档（会被注入 prompt 摘要）
  tools/*.json         # 可选：工具定义（每个文件一个工具，或一个数组）
  agents/*.json        # 可选：agent 预设
  scripts/*.ps1|*.py   # 工具脚本实现
  integrations/*.ps1   # 可选：集成脚本
  README.md            # 推荐：给人看的说明
  data/                # 可选：模板/夹具
```

`PluginManager` 只扫描 `plugins/` 下**含 `plugin.json` 的子目录**。

## 2. plugin.json 字段

```json
{
  "id": "my-plugin",
  "name": "我的插件",
  "version": "0.1.0",
  "description": "一句话说明",
  "author": "your-name",
  "capabilities": ["demo", "utility"],
  "skills": ["skills/demo.md"],
  "integrations": [
    {"type": "vscode", "script": "integrations/vscode.ps1", "description": "打开文件"}
  ],
  "permissions": {"allow_shell": true, "allow_file_write": false}
}
```

| 字段 | 必需 | 说明 |
|---|---|---|
| `id` | 建议 | 插件 id（缺省用目录名；会做字符清洗） |
| `name`/`version`/`description`/`author` | 是 | `--plugins` 展示用 |
| `capabilities` | 否 | 能力标签，进技能摘要 |
| `skills` | 否 | 技能 md 相对路径；**留空则自动收集 `skills/*.md`** |
| `integrations` | 否 | `{type, script, description}` 对象数组 |
| `permissions` | 否 | `allow_shell`（默认 true）、`allow_file_write`（默认 false） |
| `tools`、`agents` | 否 | 也可内联，但**不要和 `tools/*.json`、`agents/*.json` 重复定义**（见 §4） |

## 3. 工具定义（tools/*.json）

```json
{
  "name": "demo_echo",
  "description": "回显一段文本（示例工具）",
  "command": "powershell -NoProfile -ExecutionPolicy Bypass -File \"scripts\\echo.ps1\" -Text \"{{text}}\"",
  "args": [
    {"name": "text", "required": true, "description": "要回显的文本"},
    {"name": "times", "required": false, "default": "1", "description": "重复次数"}
  ],
  "timeout_ms": 30000
}
```

执行语义：
- 模型用 `<demo_echo text="hello"/>` 调用（也兼容 JSON 工具调用）；`required` 缺参直接报错不执行。
- `command` 里 `{{plugin_dir}}` → 插件目录，`{{参数名}}` → 参数值（**不做 shell 转义**，值里别带双引号/换行）。
- 实际执行：`cmd /c cd /d "<plugin_dir>" && <command>`，超时按 `timeout_ms`。
- **脚本路径写相对插件目录**（`-File "scripts\\echo.ps1"`）——管理器已经 cd 进插件目录；
  写 `{{plugin_dir}}\\scripts\\echo.ps1` 会双重拼接导致找不到文件。
- 可选参数：缺省会替换成空字符串（`cmd` 下可传）；不要用 `-` 当哨兵（PowerShell `-File` 会解析报错）。
  建议给非空 `default`，或让脚本容忍空值。
- 脚本返回**一行 JSON** 最利于 agent 解析；失败时给 `error` + `installHint`（缺工具时给安装建议，别崩溃）。

## 4. 内联 vs 独立文件（不要重复）

manifest 里也可以直接写 `"tools": [...]`、`"agents": [...]`。但同一工具/预设**只能有一种形式**：
- 工具同名重复注册（后写覆盖，功能不坏但不推荐）；
- agent 预设同 id 重复会让"裸 id"查找变歧义（`findPreset` 返回 nullptr，只能 `plugin:agent` 精确查）。
本仓库约定：**工具放 `tools/*.json`、预设放 `agents/*.json`**。

## 5. agent 预设（agents/*.json）

```json
{
  "id": "helper", "name": "助手", "role": "worker",
  "goal": "把用户给的文本回显出来",
  "system_prompt": "你是…（角色/规则/边界）",
  "model_tier": "chat",
  "tools": ["demo_echo", "run", "ls"],
  "ui": false
}
```
- `model_tier`：模型路由键（`planner/vision/recon/fighter/synth/chat`）。
- `--preset my-plugin:helper`（或全局唯一的裸 id）跑子 agent。
- `tools` 是该预设"允许使用"的提示（doc）。

## 6. 技能文档（skills/*.md）

- 启用插件的技能**摘要**会进 system prompt（`enabledSkillsSummary()`）。
- 模型可用 `<plugin_skill plugin="my-plugin" path="skills/demo.md"/>` 读全文（不传 path 列出技能）。
- 建议写清：何时用、工具调用示例、失败处理、安全边界。

## 7. 集成脚本（integrations/*.ps1）

```json
"integrations": [{"type": "vscode", "script": "integrations/vscode.ps1", "description": "…"}]
```
调用：`<plugin_integration plugin="my-plugin" type="vscode" file="src/main.cpp"/>`
→ `powershell -File "<plugin_dir>/integrations/vscode.ps1" -file "src/main.cpp"`。
脚本应接受通用参数（`param()` 不要因未知参数报错），未安装第三方 CLI 时返回 `{ok:false, installHint}`。

## 8. 测试插件

```powershell
# 1) 只看插件是否被正确解析（工具/预设/技能/集成）
.\build\bin\paperclip.exe --plugins

# 2) 直接跑工具脚本（等价于插件工具内部命令，不经过模型）
powershell -NoProfile -ExecutionPolicy Bypass -File .\plugins\my-plugin\scripts\echo.ps1 -Text hello

# 3) 跑插件任务 / 预设
.\build\bin\paperclip.exe --plugin my-plugin "用 demo_echo 回显 hello"
.\build\bin\paperclip.exe --preset my-plugin:helper "回显 hello"
```

写入自己插件目录后无需重启；`--plugins` / `--plugin` 每次启动都会重新扫描。

## 9. 打包成 .pcplugin（单文件安装）

插件目录结构不变，用 `tar` 打 ZIP，命名为 `<id>.pcplugin`：

```powershell
# 方式 A：先打成 zip（插件目录在压缩包根或单层包装目录都可以）
Compress-Archive -Path plugins\my-plugin -DestinationPath my-plugin.zip -Force
Rename-Item my-plugin.zip my-plugin.pcplugin

# 方式 B：直接 tar（需要 Windows tar.exe，Windows 10+ 自带）
tar -a -cf my-plugin.pcplugin -C plugins my-plugin
```

安装（`PluginManager::installFromFile` 语义）：
1. 解压到 `plugins/.install_tmp`；
2. 找 `plugin.json`（压缩包根，或唯一的单层包装目录）；
3. id 取 manifest 的 `id`（没有则用文件名）；
4. 移动到 `plugins/<id>/`（同名目录会被替换！备份好你自己的插件）。

> CLI 目前未暴露 install 命令（后续会加）；现在可手动解压到 `plugins/<id>/` 达到同样效果。

## 10. 权限与安全

- 默认 `allow_shell=true`、`allow_file_write=false`；需要写文件请在 manifest 显式声明。
- 高风险动作（删除、执行下载物、系统设置）应在技能里要求用户确认；不要静默执行。
- 工具输出建议统一 JSON + `installHint`，便于 agent 判断"失败原因 / 缺什么"。
- 不要做未授权扫描/攻击（参考 `plugins/openhacker` 的授权文件模式）。
