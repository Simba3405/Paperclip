# paperclip/plugins/vscode/integrations/vscode.ps1
# 检测本机 VS Code 是否可用（PATH 或默认安装路径），输出 JSON；未安装给安装建议，不报错崩溃。
#
# 用法：
#   powershell -NoProfile -ExecutionPolicy Bypass -File integrations\vscode.ps1
#
# 输出一行 JSON：{installed,backend,version,extensionsCount,installHint}
# 退出码：0=已安装；2=未安装。
# 兼容 plugin_integration 传入的通用参数（-action/-file/-line 等会被忽略）。
param(
    [string]$Action = "",
    [string]$File = "",
    [string]$Line = ""
)

$ErrorActionPreference = "Stop"
try { [Console]::OutputEncoding = New-Object System.Text.UTF8Encoding($false) } catch { }

$result = [ordered]@{
    installed = $false; backend = ""; version = ""; extensionsCount = 0
    installHint = "安装 VS Code：winget install Microsoft.VisualStudioCode（安装时勾选 Add to PATH）；或从 https://code.visualstudio.com/ 下载"
}

$code = $null
$cmd = Get-Command code.cmd -ErrorAction SilentlyContinue
if ($cmd) { $code = $cmd.Source }
if (-not $code) { $cmd = Get-Command code -ErrorAction SilentlyContinue; if ($cmd) { $code = $cmd.Source } }
if (-not $code) {
    foreach ($c in @("$env:LOCALAPPDATA\Programs\Microsoft VS Code\bin\code.cmd",
                     "$env:ProgramFiles\Microsoft VS Code\bin\code.cmd",
                     "${env:ProgramFiles(x86)}\Microsoft VS Code\bin\code.cmd")) {
        if ($c -and (Test-Path $c)) { $code = $c; break }
    }
}

if ($code) {
    $result.installed = $true
    $result.backend = $code
    try { $result.version = ((& $code --version 2>&1 | Select-Object -First 1) | Out-String).Trim() } catch { }
    try {
        $exts = & $code --list-extensions 2>&1
        $result.extensionsCount = @($exts | Where-Object { ([string]$_).Trim() }).Count
    } catch { }
    $result | ConvertTo-Json -Compress -Depth 6
    exit 0
}

$result | ConvertTo-Json -Compress -Depth 6
exit 2
