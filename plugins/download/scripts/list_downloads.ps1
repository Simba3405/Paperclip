# paperclip/plugins/download/scripts/list_downloads.ps1
# 列出下载目录里的文件（名称/大小/时间），输出一行 JSON 供 agent 解析。
#
# 用法：
#   powershell -NoProfile -ExecutionPolicy Bypass -File list_downloads.ps1
#   ... -Dir "UserData/downloads" -Hash（同时算 SHA256，大文件会慢）
param(
    [string]$Dir = "",
    [switch]$Hash,
    [int]$Limit = 200
)

$ErrorActionPreference = "Stop"
try { [Console]::OutputEncoding = New-Object System.Text.UTF8Encoding($false) } catch { }

function Format-Size([long]$bytes) {
    if ($bytes -ge 1GB) { return ("{0:N2} GB" -f ($bytes / 1GB)) }
    if ($bytes -ge 1MB) { return ("{0:N2} MB" -f ($bytes / 1MB)) }
    if ($bytes -ge 1KB) { return ("{0:N1} KB" -f ($bytes / 1KB)) }
    return ("$bytes B")
}

if ([string]::IsNullOrWhiteSpace($Dir) -or $Dir -eq "-") {
    # 默认 UserData/downloads：相对仓库根目录（脚本位于 plugins/<id>/scripts）
    $repoRoot = (Resolve-Path (Join-Path $PSScriptRoot "..\..\..")).Path
    $Dir = Join-Path $repoRoot "UserData/downloads"
}
$result = [ordered]@{ ok = $true; dir = ""; count = 0; totalBytes = 0; totalSize = "0 B"; files = @(); error = "" }

try {
    if (-not (Test-Path $Dir)) {
        $result.dir = $Dir
        $result | ConvertTo-Json -Compress -Depth 6
        exit 0
    }
    $dirAbs = [System.IO.Path]::GetFullPath($Dir)
    $result.dir = $dirAbs
    $items = Get-ChildItem -File -Path $dirAbs | Sort-Object LastWriteTime -Descending | Select-Object -First $Limit
    $files = @()
    $total = 0L
    foreach ($f in $items) {
        $entry = [ordered]@{
            name = $f.Name; path = $f.FullName; bytes = [long]$f.Length
            size = Format-Size ([long]$f.Length)
            mtime = $f.LastWriteTime.ToString("yyyy-MM-dd HH:mm:ss")
            ageMinutes = [Math]::Round(((Get-Date) - $f.LastWriteTime).TotalMinutes, 1)
        }
        if ($Hash) {
            try { $entry.sha256 = (Get-FileHash -Algorithm SHA256 -Path $f.FullName).Hash.ToLowerInvariant() } catch { $entry.sha256 = "" }
        }
        $files += $entry
        $total += [long]$f.Length
    }
    $result.count = $files.Count
    $result.totalBytes = $total
    $result.totalSize = Format-Size $total
    $result.files = $files
} catch {
    $result.ok = $false
    $result.error = $_.Exception.Message
}

$result | ConvertTo-Json -Compress -Depth 8
