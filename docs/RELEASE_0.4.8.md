# Paperclip v0.4.8

Windows 10/11 x64 版本，默认前端为 Qt 6 Studio。标准包提供便携目录和 Inno Setup 安装包；本地模型不随标准包分发。

## 开发模式

- Studio 的「自动」模式会把明确的开发请求交给开发工作流，也可显式选择「命令行 / 开发」。开发任务始终绑定一个项目工作区，不采集桌面、不发送桌面输入。
- 内置开发工具支持按行读取、在项目内搜索、写入和精确编辑；`patch` 默认只预览，`apply=true` 时才重新检查唯一匹配并写入。工作区限制针对内置文件工具，**不是操作系统沙箱**。
- `check` 支持 JSON 和 Python 语法检查，不执行项目源码。Python 检查需要在启动前设置 `PAPERCLIP_PYTHON_EXE`，指向项目外可信的本地 CPython 3.11+；未配置或版本不符时明确返回「未检查」。
- 构建和测试默认没有可执行预设。操作者在项目外维护 JSON，并通过 `PAPERCLIP_CODING_TASKS` 指向它；模型只能请求其中的 `<build/>` 或 `<test/>`，不能修改程序、参数或工作目录，每次实际运行前仍需人工确认。构建/测试会以当前用户权限执行项目代码。
- 命令行入口：

```powershell
.\paperclip.exe --coding-workflow --workspace "D:\Projects\Snake" --goal "创建贪吃蛇，运行可用的检查"
```

## 象牙色界面与工具调用折叠

- 浅色纸张主题使用象牙色桌面、纸页和深墨色文字，保留深色主题；颜色通过 `PaperTheme` 统一生成，并遵守系统高对比度设置。
- 一轮任务中的多次工具调用会合并为「工具调用 · N 次」的可折叠行。默认收起，展开后显示每次调用的名称与成功/失败状态；可点选单次调用查看对应结果，避免长结果占满对话区。
- Studio 冒烟用例覆盖分组折叠与展开、单条结果切换、会话重新打开，以及纸张过渡和布局。

## 桌面操作与验证

- 桌面操作 Skill 随程序编译，只提供静态操作顺序和失败恢复建议，不注册新工具，也不改变执行权限。
- 「桌面鼠标」模式使用系统鼠标，支持点击、输入、拖拽选中、删除选区、定点滚动和右击；一次观察只用于一个动作，画面过期、目标被遮挡或拖拽跨越控件时不发送输入。
- 「独立指针」模式只针对指定窗口中的受支持 Win32 按钮，不移动系统鼠标，也不会回退成桌面坐标点击。
- 建议在冻结后按顺序验证，并记录每条命令的实际输出：
  1. `.\scripts\build.ps1`
  2. `.\build\bin\paperclip.exe --selftest`
  3. `.\build\bin\paperclip_qt_studio.exe --smoke --shot UserData\qt_studio_smoke.png`
  4. 桌面任务 dry-run：`paperclip.exe --desktop-workflow --goal "<目标>" --dry-run`
  5. 独立指针 dry-run：`paperclip.exe --pointer-window "<精确窗口标题>" --goal "<目标>" --dry-run`

### 限制

- 开发工作区限制只约束内置文件工具，不能阻止项目中的构建/测试脚本访问系统其他位置；只批准可信项目和工具预设。
- Python 语法检查依赖外部 CPython，未配置时不会给出检查结论。
- 桌面手势要求目标窗口可见且证据未过期；遮挡、动态布局和跨控件拖拽会拒绝执行，需要重新观察。
- 独立指针并非支持所有应用，仅限可核对的 Win32 控件；不支持时不会伪装成功或改用系统鼠标。
- 默认只发布 Qt Studio。旧版 ImGui Studio 仅在显式传入 `-WithLegacyStudio` 时进入包内。
- QQ 联系人点击依赖当前版本的可访问性信息。用 `<find scope="qq-chat" query="联系人名"/>` 只读核对聊天标题；若未核实，不应重试点击或把派发回执当成已打开。打开聊天不会发送消息。

## 标准打包

在 仓库根目录 中执行：

```powershell
.\scripts\package.ps1 -BuildDir build-044 -SkipProbes -Zip
& "D:\Code\Inno Setup 6\ISCC.exe" "scripts\paperclip.iss"
```

产物：

- 便携目录：`dist\Paperclip-v0.4.8`
- 安装包：`D:\Paperclip-v0.4.8-Setup.exe`
- 可选 ZIP：在第一条命令追加 `-Zip`，生成 `dist\Paperclip-v0.4.8-<yyyyMMdd-HHmm>.zip`

标准包只复制白名单内容，不复制整个仓库：

- 不包含 `tests/`、开发探针（`-SkipProbes`）、`plugins/openhacker`、`plugins/fixtures`、`docs/STATUS.md` 或任何仓库 `UserData` 会话数据。
- 插件只复制 `plugins/download`、`plugins/vscode`、`plugins/devtools`；其余目录不进入标准包。
- `Public/config.txt` 会统一脱敏为 `sk-REPLACE_ME`，并在复制前和打包后扫描真实密钥样式；发现疑似真实密钥会中止打包。本地模型的 `no-key` 行保持不变。
- 标准包不包含模型权重和 `local_ai/`；只有显式 `-BundleModels` 才生成 `dist\Paperclip-v0.4.8-full` 并复制 Qwen2.5-VL-3B。安装包默认引用标准目录。
- 包内 `UserData` 是新建的空目录（仅 `.gitkeep`），不包含用户配置、日志或会话。

## 临时安装/解压冒烟

以下命令在冻结后使用独立目录 `<仓库>\..\_smoke\v0.4.8`，不会覆盖已有安装或 `dist` 产物。执行前先确认 `$smoke` 解析到该独立目录。

```powershell
$smoke = '<仓库>\..\_smoke\v0.4.8'
if (-not $smoke.StartsWith('<仓库>\..\_smoke\')) { throw 'unexpected smoke path' }
New-Item -ItemType Directory -Force -Path $smoke | Out-Null

# 静默安装到独立目录（AppId 为 Paperclip-v0.4.8，不影响 0.4.7 安装）
$installDir = Join-Path $smoke 'install'
Start-Process -FilePath 'D:\Paperclip-v0.4.8-Setup.exe' -Wait -ArgumentList @(
  '/VERYSILENT', '/SUPPRESSMSGBOXES', '/NORESTART', '/SP-',
  "/DIR=$installDir", "/LOG=$(Join-Path $smoke 'install.log')"
)

# 只读验证
& (Join-Path $installDir 'paperclip.exe') --version
& (Join-Path $installDir 'paperclip.exe') --selftest
Get-Content -LiteralPath (Join-Path $installDir '.package_ready') -Raw | ConvertFrom-Json |
  Select-Object package, version, files, totalMB, launcher, bundled

# ZIP 解压冒烟（仅在生成 ZIP 后执行）
$zip = Get-ChildItem -LiteralPath 'dist' -Filter 'Paperclip-v0.4.8-*.zip' |
  Sort-Object LastWriteTime -Descending | Select-Object -First 1
$extract = Join-Path $smoke 'extract'
Expand-Archive -LiteralPath $zip.FullName -DestinationPath $extract
& (Join-Path $extract 'Paperclip-v0.4.8\paperclip.exe') --selftest

# 清理：先静默卸载，再删除独立冒烟目录
$unins = Get-ChildItem -LiteralPath $installDir -Filter 'unins*.exe' | Select-Object -First 1
if ($unins) {
  Start-Process -FilePath $unins.FullName -Wait -ArgumentList @('/VERYSILENT', '/SUPPRESSMSGBOXES', '/NORESTART')
}
Remove-Item -LiteralPath $smoke -Recurse -Force
```

安装包和便携目录都保留 Qt 6 运行库；`paperclip.exe --version` 应显示 `Paperclip 0.4.8`。若版本、文件清单或自检任一不符，停止发布并保留 `$smoke\install.log`。
