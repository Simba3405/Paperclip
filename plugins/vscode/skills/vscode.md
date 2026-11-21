# 技能：VS Code 互联（vscode）

## 何时用
用户说"在 VS Code 里打开 / 定位到某行 / 看看装了什么扩展"时。

## 工具
| 工具 | 作用 | 示例 |
|---|---|---|
| `vscode_open` | 打开文件/目录（复用窗口），可定位行 | `vscode_open -Path "D:\proj\src\main.cpp" -Line 42` |
| `vscode_list_extensions` | 只读列已安装扩展 | `vscode_list_extensions` |

插件工具调用（按 agent-core 注册方式）：
```
<plugin_tool name="vscode_open" path="D:\proj\src\main.cpp" line="42"/>
```
没有插件工具时的等价兜底：
```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File plugins\vscode\scripts\vscode_open.ps1 `
    -Path "D:\proj\src\main.cpp" -Line 42
# 输出：{"ok":true,"path":"...","line":42,"backend":"...code.cmd","command":"code --reuse-window --goto ...","elapsedMs":...}
```

## 快速验证
```powershell
# 检测是否安装（未安装返回安装建议，exit 2）
powershell -NoProfile -ExecutionPolicy Bypass -File plugins\vscode\integrations\vscode.ps1

# 列扩展（只读）
powershell -NoProfile -ExecutionPolicy Bypass -File plugins\vscode\scripts\vscode_list_extensions.ps1

# 打开本插件 README 并定位到第 1 行
powershell -NoProfile -ExecutionPolicy Bypass -File plugins\vscode\scripts\vscode_open.ps1 `
    -Path "D:\paperclip_project\paperclip\plugins\vscode\README.md" -Line 1
```

## 注意
- `code` 必须在 PATH；未安装时工具返回 `installHint`（winget install Microsoft.VisualStudioCode），**不要崩溃**。
- 只做打开/定位/读扩展；**不修改源码、不执行构建命令**（用户明确要求并走 run 工具除外）。
- 路径用绝对路径；相对路径由调用方先解析。
```
