# paperclip/plugins/vscode/scripts/vscode_list_extensions.ps1
# 只读：列出 VS Code 已安装扩展（code --list-extensions --show-versions）。未安装时返回安装建议。
#
# 用法：
#   powershell -NoProfile -ExecutionPolicy Bypass -File vscode_list_extensions.ps1
#
# 输出一行 JSON：{ok,backend,count,extensions:[{id,version}],elapsedMs,error,installHint}
# 退出码：0=成功；1=失败；2=未找到 VS Code（附安装建议）。
param()

$ErrorActionPreference = "Stop"
try { [Console]::OutputEncoding = New-Object System.Text.UTF8Encoding($false) } catch { }

$sw = [System.Diagnostics.Stopwatch]::StartNew()
$result = [ordered]@{
    ok = $false; backend = ""; count = 0; extensions = @(); elapsedMs = 0; error = ""
    installHint = "未找到 VS Code 命令行。安装 VS Code 后把 bin 目录加入 PATH；winget install Microsoft.VisualStudioCode"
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
if (-not $code) {
    $result.error = "VS Code CLI (code) not found"
    $result.elapsedMs = [Math]::Round($sw.Elapsed.TotalMilliseconds)
    $result | ConvertTo-Json -Compress -Depth 6
    exit 2
}
$result.backend = $code

try {
    $out = & $code --list-extensions --show-versions 2>&1
    $exit = $LASTEXITCODE
    $exts = @()
    foreach ($line in $out) {
        $t = ([string]$line).Trim()
        if (-not $t) { continue }
        if ($t -match '^([^@]+)@(.+)$') {
            $exts += [ordered]@{ id = $Matches[1]; version = $Matches[2] }
        } else {
            $exts += [ordered]@{ id = $t; version = "" }
        }
    }
    $result.extensions = @($exts)
    $result.count = $exts.Count
    $result.ok = ($exit -eq 0)
    if (-not $result.ok) { $result.error = "code exit=$exit : " + (($out | Out-String).Trim()) }
} catch {
    $result.error = $_.Exception.Message
}

$sw.Stop()
$result.elapsedMs = [Math]::Round($sw.Elapsed.TotalMilliseconds)
$result | ConvertTo-Json -Compress -Depth 6
if ($result.ok) { exit 0 } else { exit 1 }
