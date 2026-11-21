# paperclip/plugins/download/scripts/download_url.ps1
# 用 curl.exe 下载 URL 到指定目录：支持断点续传、重试、超时、进度抑制，
# 输出**一行 JSON**（便于 agent/PluginManager 解析）：最终路径、字节数、SHA256、耗时。
#
# 用法：
#   powershell -NoProfile -ExecutionPolicy Bypass -File download_url.ps1 `
#       -Url "https://example.com/file.zip" -Dest "UserData/downloads"
# 可选：
#   -FileName "自定义文件名"   -Retries 3   -TimeoutSec 0（0=curl 默认）
#   -NoResume（默认：目标 .part 存在时自动续传）
#
# 退出码：0=成功；1=下载失败；2=环境缺 curl 且 PowerShell 兜底也失败。
param(
    [Parameter(Mandatory = $true)][string]$Url,
    [string]$Dest = "",
    [string]$FileName = "",
    [int]$Retries = 3,
    [int]$TimeoutSec = 0,
    [switch]$NoResume
)

$ErrorActionPreference = "Stop"
try { [Console]::OutputEncoding = New-Object System.Text.UTF8Encoding($false) } catch { }

function Write-Json($obj, [int]$exitCode) {
    $json = $obj | ConvertTo-Json -Compress -Depth 6
    [Console]::Out.WriteLine($json)
    exit $exitCode
}

function New-Result {
    return [ordered]@{
        ok = $false; url = $Url; path = ""; file = ""; bytes = 0; size = "0 B"
        sha256 = ""; elapsedMs = 0; attempts = 0; backend = ""; resumed = $false
        error = ""
    }
}

function Format-Size([long]$bytes) {
    if ($bytes -ge 1GB) { return ("{0:N2} GB" -f ($bytes / 1GB)) }
    if ($bytes -ge 1MB) { return ("{0:N2} MB" -f ($bytes / 1MB)) }
    if ($bytes -ge 1KB) { return ("{0:N1} KB" -f ($bytes / 1KB)) }
    return ("$bytes B")
}

# ---- 解析目标目录与文件名 ------------------------------------------------
if ([string]::IsNullOrWhiteSpace($Dest) -or $Dest -eq "-") {
    # 默认 UserData/downloads：相对仓库根目录（脚本位于 plugins/<id>/scripts）
    $repoRoot = (Resolve-Path (Join-Path $PSScriptRoot "..\..\..")).Path
    $Dest = Join-Path $repoRoot "UserData/downloads"
}
try {
    [void][System.IO.Directory]::CreateDirectory(([System.IO.Path]::GetFullPath($Dest)))
} catch {
    $r = New-Result; $r.error = "cannot create dest dir: $Dest ($($_.Exception.Message))"
    Write-Json $r 1
}
$destAbs = [System.IO.Path]::GetFullPath($Dest)

if ([string]::IsNullOrWhiteSpace($FileName)) {
    try {
        $uri = [System.Uri]$Url
        $FileName = [System.IO.Path]::GetFileName($uri.AbsolutePath)
    } catch { $FileName = "" }
    if ([string]::IsNullOrWhiteSpace($FileName)) { $FileName = "download.bin" }
    $FileName = $FileName -replace '[\\/:*?"<>|]', '_'
}
$targetPath = Join-Path $destAbs $FileName
$partPath = "$targetPath.part"

$sw = [System.Diagnostics.Stopwatch]::StartNew()
$lastError = ""
$attempts = 0
$resumed = $false

# ---- curl.exe 优先；没有则用 Invoke-WebRequest 兜底 ---------------------
$curl = Get-Command curl.exe -ErrorAction SilentlyContinue
if (-not $curl) {
    # Windows 10+ 自带 curl.exe；没有时退回 PowerShell，仍不崩。
    $backend = "invoke-webrequest"
    $iwrOk = $false
    try {
        $tmpIwr = "$targetPath.iwr.part"
        Invoke-WebRequest -Uri $Url -OutFile $tmpIwr -UseBasicParsing -TimeoutSec 300
        Move-Item -Force $tmpIwr $targetPath
        $iwrOk = $true
        $attempts = 1
    } catch {
        $lastError = "curl.exe not found and Invoke-WebRequest failed: $($_.Exception.Message)"
    }
    if (-not $iwrOk) {
        $r = New-Result
        $r.error = $lastError + " ; install curl: Windows 10+ has C:\Windows\System32\curl.exe, or 'winget install curl.curl'"
        $r.elapsedMs = [Math]::Round($sw.Elapsed.TotalMilliseconds)
        Write-Json $r 2
    }
} else {
    $backend = "curl.exe"
    for ($attempt = 1; $attempt -le [Math]::Max(1, $Retries); $attempt++) {
        $attempts = $attempt
        $resumeNow = (-not $NoResume) -and (Test-Path $partPath) -and ((Get-Item $partPath).Length -gt 0)
        if ($resumeNow) { $resumed = $true }
        $curlArgs = @(
            "--fail", "--location", "--silent", "--show-error", "--no-progress-meter",
            "--connect-timeout", "20",
            "--retry", "2", "--retry-delay", "2"
        )
        if ($TimeoutSec -gt 0) { $curlArgs += @("--max-time", "$TimeoutSec") }
        if ($resumeNow) { $curlArgs += @("--continue-at", "-") }
        $curlArgs += @("--output", $partPath, $Url)

        $curlErr = ""
        try {
            $out = & $curl.Source @curlArgs 2>&1
            $code = $LASTEXITCODE
            if ($out) { $curlErr = ($out | Out-String).Trim() }
        } catch {
            $code = -1
            $curlErr = $_.Exception.Message
        }
        if ($code -eq 0 -and (Test-Path $partPath)) {
            Move-Item -Force $partPath $targetPath
            $lastError = ""
            break
        }
        $lastError = "curl exit=$code"
        if ($curlErr) { $lastError += " | $curlErr" }
        if ($attempt -lt $Retries) { Start-Sleep -Seconds ([Math]::Min(5, $attempt * 2)) }
    }
}

$sw.Stop()
if (-not (Test-Path $targetPath)) {
    $r = New-Result
    $r.error = if ($lastError) { $lastError } else { "download failed (no output file)" }
    $r.elapsedMs = [Math]::Round($sw.Elapsed.TotalMilliseconds)
    $r.attempts = $attempts
    $r.backend = $backend
    Write-Json $r 1
}

$fi = Get-Item $targetPath
$hash = ""
try { $hash = (Get-FileHash -Algorithm SHA256 -Path $targetPath).Hash.ToLowerInvariant() } catch { }
$result = New-Result
$result.ok = $true
$result.path = $fi.FullName
$result.file = $fi.Name
$result.bytes = [long]$fi.Length
$result.size = Format-Size ([long]$fi.Length)
$result.sha256 = $hash
$result.elapsedMs = [Math]::Round($sw.Elapsed.TotalMilliseconds)
$result.attempts = $attempts
$result.backend = $backend
$result.resumed = $resumed
Write-Json $result 0
