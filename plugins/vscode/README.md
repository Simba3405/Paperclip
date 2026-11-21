# vscode（VS Code 互联）插件

轻量 IDE 互联示例：**用 VS Code 打开文件/目录、定位到指定行、只读列扩展**；未安装时返回安装建议而不是崩溃。
（VS / VS Code 互联是用户明确要的方向之一，这里是可用雏形，后续可扩展"打开解决方案/调试/任务"。）

> 依赖：本机安装 VS Code，且 `code` 在 PATH（安装器勾选 "Add to PATH"）。
> 检测：`powershell -NoProfile -ExecutionPolicy Bypass -File plugins\vscode\integrations\vscode.ps1`

## 目录

```
plugins/vscode/
  plugin.json                          # manifest
  README.md
  agents/coding-assistant.json         # agent 预设：代码编辑器助手
  skills/vscode.md                     # 技能：打开/定位/列扩展
  tools/vscode_open.json               # 工具定义（与 manifest.tools 一致）
  tools/vscode_list_extensions.json
  scripts/vscode_open.ps1              # code --reuse-window / --goto file:line
  scripts/vscode_list_extensions.ps1   # code --list-extensions --show-versions
  integrations/vscode.ps1              # 检测安装路径/版本/扩展数量
```

## 快速验证
```powershell
# 1) 检测是否安装（未安装：JSON ok=false + installHint，exit 2）
powershell -NoProfile -ExecutionPolicy Bypass -File .\plugins\vscode\integrations\vscode.ps1

# 2) 列扩展（只读）
powershell -NoProfile -ExecutionPolicy Bypass -File .\plugins\vscode\scripts\vscode_list_extensions.ps1

# 3) 打开 README 并定位第 1 行（已安装时）
powershell -NoProfile -ExecutionPolicy Bypass -File .\plugins\vscode\scripts\vscode_open.ps1 `
    -Path "$PWD\plugins\vscode\README.md" -Line 1
```

## 示例任务（CLI）
```powershell
.\build\bin\paperclip.exe --plugin vscode "用 VS Code 打开 D:\proj\src\main.cpp 并定位到第 42 行"
.\build\bin\paperclip.exe --plugin vscode "列出本机 VS Code 已安装的扩展，看看有没有 C++ 相关"
```
