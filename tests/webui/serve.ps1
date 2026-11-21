# paperclip/tests/webui/serve.ps1
# 启动 Paperclip 视觉测试页的本地 HTTP 服务（python -m http.server），等待就绪，
# 可选打开 Edge。端口被占用时自动在 8765-8770 之间换端口。
#
# 用法：
#   .\tests\webui\serve.ps1                 # 起服务 + 自动打开 Edge
#   .\tests\webui\serve.ps1 -NoBrowser      # 只起服务，打印 URL
#   .\tests\webui\serve.ps1 -Port 8766      # 指定端口
#   .\tests\webui\serve.ps1 -Stop           # 停掉上次由本脚本启动的服务
#
# 退出码：0=服务已就绪；1=失败。
param(
    [int]$Port = 0,
    [switch]$NoBrowser,
    [switch]$Stop
)

$ErrorActionPreference = "Stop"
try {
    [Console]::OutputEncoding = New-Object System.Text.UTF8Encoding($false)
} catch { }

$root = Split-Path -Parent (Split-Path -Parent (Split-Path -Parent $MyInvocation.MyCommand.Path))
if (-not (Test-Path (Join-Path $root "tests\webui\index.html"))) {
    # 允许在仓库根直接运行：$root 可能已经是对的
    $root = (Get-Location).Path
}
$webDir = Join-Path $root "tests\webui"
$pidFile = Join-Path $root "UserData\webui_server.pid"

if ($Stop) {
    if (Test-Path $pidFile) {
        try {
            $info = Get-Content $pidFile -Raw | ConvertFrom-Json
            if ($info.pid) {
                Stop-Process -Id ([int]$info.pid) -Force -ErrorAction SilentlyContinue
                Write-Host "[webui] stopped server pid=$($info.pid) port=$($info.port)"
            }
        } catch { }
        Remove-Item $pidFile -Force -ErrorAction SilentlyContinue
    } else {
        Write-Host "[webui] no pid file ($pidFile), nothing to stop"
    }
    exit 0
}

if (-not (Test-Path (Join-Path $webDir "index.html"))) {
    Write-Host "[webui] FAILED: $webDir\index.html not found (run from the repo root)" -ForegroundColor Red
    exit 1
}
$python = Get-Command python -ErrorAction SilentlyContinue
if (-not $python) {
    Write-Host "[webui] FAILED: python not found in PATH" -ForegroundColor Red
    exit 1
}

function Test-PortFree([int]$p) {
    $listener = $null
    try {
        $listener = [System.Net.Sockets.TcpListener]::new([System.Net.IPAddress]::Loopback, $p)
        $listener.Start()
        return $true
    } catch {
        return $false
    } finally {
        if ($listener) { try { $listener.Stop() } catch { } }
    }
}

# 选端口
$chosen = 0
if ($Port -gt 0) {
    if (-not (Test-PortFree $Port)) {
        Write-Host "[webui] port $Port is busy" -ForegroundColor Yellow
    } else {
        $chosen = $Port
    }
}
if ($chosen -eq 0) {
    foreach ($p in 8765..8770) {
        if (Test-PortFree $p) { $chosen = $p; break }
    }
}
if ($chosen -eq 0) {
    Write-Host "[webui] FAILED: no free port in 8765-8770" -ForegroundColor Red
    exit 1
}

# 起服务（后台、无窗口）
$args = @("-m", "http.server", "$chosen", "--bind", "127.0.0.1", "--directory", $webDir)
$proc = Start-Process -FilePath $python.Source -ArgumentList $args -PassThru -WindowStyle Hidden
$url = "http://127.0.0.1:$chosen/"

# 等待就绪
$ready = $false
for ($i = 0; $i -lt 100; $i++) {
    Start-Sleep -Milliseconds 200
    try {
        $resp = Invoke-WebRequest -Uri $url -UseBasicParsing -TimeoutSec 2
        if ($resp.StatusCode -eq 200) { $ready = $true; break }
    } catch { }
    if ($proc.HasExited) { break }
}
if (-not $ready) {
    Write-Host "[webui] FAILED: server did not become ready (pid=$($proc.Id))" -ForegroundColor Red
    try { Stop-Process -Id $proc.Id -Force } catch { }
    exit 1
}

# 记录 pid，便于 -Stop
[void][System.IO.Directory]::CreateDirectory((Split-Path -Parent $pidFile))
@{ pid = $proc.Id; port = $chosen; url = $url; dir = $webDir; startedAt = (Get-Date).ToString("s") } |
    ConvertTo-Json -Compress | Set-Content -Path $pidFile -Encoding UTF8

Write-Host ""
Write-Host "================================================================" -ForegroundColor Cyan
Write-Host " Paperclip 视觉测试页 已就绪" -ForegroundColor Green
Write-Host "================================================================" -ForegroundColor Cyan
Write-Host " URL    : $url"
Write-Host " 目录   : $webDir"
Write-Host " 进程   : python http.server pid=$($proc.Id) (后台)"
Write-Host " 停止   : .\tests\webui\serve.ps1 -Stop   或   Stop-Process -Id $($proc.Id)"
Write-Host " 浏览器 : Edge 打开 $url （不自动开可加 -NoBrowser）"
Write-Host ""
Write-Host "可用测试场景（详见 docs/WEBUI_TEST.md）："
Write-Host '  1) 验证码识别并登录：读「验证码图片」4 位字符 → 填用户名/密码/验证码 → 点「登录」 → 状态 JSON ok=true'
Write-Host '  2) 按钮点击计数：点「保存」/「取消」 → #state 的 saved/canceled 递增'
Write-Host '  3) 图形区域问答：对 aria-label=「图形区域」 的 canvas 问「有什么形状/颜色」 → 红圆/蓝方块/黄三角'
Write-Host '  4) 文本 OCR：读订单号 P20261117-8842 与金额 ¥1,268.00'
Write-Host '  5) <vlm> 工具对比：同一区域分别用 OCR 与本地 Qwen2.5-VL 提问，对比耗时与结果'
Write-Host ""

if (-not $NoBrowser) {
    $edgeCandidates = @(
        "$env:ProgramFiles\Microsoft\Edge\Application\msedge.exe",
        "${env:ProgramFiles(x86)}\Microsoft\Edge\Application\msedge.exe",
        "$env:LOCALAPPDATA\Microsoft\Edge\Application\msedge.exe"
    )
    $edge = $null
    foreach ($c in $edgeCandidates) { if ($c -and (Test-Path $c)) { $edge = $c; break } }
    if ($edge) {
        Start-Process -FilePath $edge -ArgumentList @("--new-window", $url)
        Write-Host "[webui] Edge 已打开: $url" -ForegroundColor Green
    } else {
        Write-Host "[webui] 未找到 Edge，请手动打开: $url" -ForegroundColor Yellow
    }
}
exit 0
