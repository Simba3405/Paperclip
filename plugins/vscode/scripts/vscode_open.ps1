# paperclip/plugins/vscode/scripts/vscode_open.ps1
# 用 VS Code 打开文件/目录/定位到行（--reuse-window / --goto）。未安装时返回安装建议。
#
# 用法：
#   powershell -NoProfile -ExecutionPolicy Bypass -File vscode_open.ps1 -Path "D:\proj\src\main.cpp" -Line 42
#   ... -Path "D:\proj" -NewWindow
#
# 输出一行 JSON：{ok,path,line,backend,command,elapsedMs,error,installHint}
# 退出码：0=成功；1=失败；2=未找到 VS Code（附安装建议）。
param(
    [Parameter(Mandatory = $true)][string]$Path,
    [string]$Line = "0",
    [switch]$NewWindow
)

$ErrorActionPreference = "Stop"
try { [Console]::OutputEncoding = New-Object System.Text.UTF8Encoding($false) } catch { }

# 插件工具调用时 -Line 可能是空字符串：安全解析
$lineNo = 0
[void][int]::TryParse(([string]$Line).Trim(), [ref]$lineNo)
if ($lineNo -lt 0) { $lineNo = 0 }

$sw = [System.Diagnostics.Stopwatch]::StartNew()
$result = [ordered]@{
    ok = $false; path = $Path; line = $lineNo; backend = ""; command = ""
    elapsedMs = 0; error = ""
    installHint = "未找到 VS Code 命令行。安装 VS Code 后把 bin 目录加入 PATH（或使用默认安装路径）；winget install Microsoft.VisualStudioCode；安装器里勾选 'Add to PATH'"
}

# 定位 code.cmd
$code = $null
$cmd = Get-Command code.cmd -ErrorAction SilentlyContinue
if ($cmd) { $code = $cmd.Source }
if (-not $code) { $cmd = Get-Command code -ErrorAction SilentlyContinue; if ($cmd) { $code = $cmd.Source } }
if (-not $code) {
    $candidates = @(
        "$env:LOCALAPPDATA\Programs\Microsoft VS Code\bin\code.cmd",
        "$env:ProgramFiles\Microsoft VS Code\bin\code.cmd",
        "${env:ProgramFiles(x86)}\Microsoft VS Code\bin\code.cmd"
    )
    foreach ($c in $candidates) { if ($c -and (Test-Path $c)) { $code = $c; break } }
}
if (-not $code) {
    $result.error = "VS Code CLI (code) not found"
    $result.elapsedMs = [Math]::Round($sw.Elapsed.TotalMilliseconds)
    $result | ConvertTo-Json -Compress -Depth 6
    exit 2
}
$result.backend = $code

if (-not (Test-Path $Path)) {
    $result.error = "path not found: $Path"
    $result.elapsedMs = [Math]::Round($sw.Elapsed.TotalMilliseconds)
    $result | ConvertTo-Json -Compress -Depth 6
    exit 1
}
$abs = (Get-Item $Path).FullName
$result.path = $abs

$vArgs = @()
if ($NewWindow) { $vArgs += "--new-window" } else { $vArgs += "--reuse-window" }
$target = $abs
if ($lineNo -gt 0 -and -not (Test-Path $abs -PathType Container)) {
    $target = "${abs}:$lineNo"
    $vArgs += @("--goto", $target)
} else {
    $vArgs += $target
}
$result.command = "code " + ($vArgs -join " ")

try {
    & $code @vArgs 2>&1 | Out-Null
    $exit = $LASTEXITCODE
    $result.ok = ($exit -eq 0)
    if (-not $result.ok) { $result.error = "code exit=$exit" }
} catch {
    $result.error = $_.Exception.Message
}

$sw.Stop()
$result.elapsedMs = [Math]::Round($sw.Elapsed.TotalMilliseconds)
$result | ConvertTo-Json -Compress -Depth 6
if ($result.ok) { exit 0 } else { exit 1 }
