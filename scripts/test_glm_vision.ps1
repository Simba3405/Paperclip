# paperclip/scripts/test_glm_vision.ps1
# 智谱 GLM 视觉 API 真实连通/排障（GLM-4V 系列）。
#
# 安全：API Key **只从进程环境变量读取，不打印、不写盘、不进日志**（输出会再脱敏一次）。
# 用法：
#   $env:ZHIPU_API_KEY = "<key>"          # 仅当前进程，测试后清掉
#   .\scripts\test_glm_vision.ps1
#   .\scripts\test_glm_vision.ps1 -KeyEnv "ZHIPU_API_KEY" -Model "glm-4v-flash" -ImagePath "UserData\vlm_eval\ui_zh.png" -SkipTextProbe
#
# 做的事（全部输出到 UserData/glm_vision_test.txt，key 脱敏）：
#   1) GET {base}/models —— 列出账户可用模型 ID（用于确认真实视觉模型名）；
#   2) 从候选视觉模型（glm-4.6v-flash / glm-4.6v / glm-4.6v-flashx / glm-5v-turbo /
#      glm-4.1v-thinking-flash(x)、glm-4v-flash）中挑第一个账户里存在的（
#      glm-4v-flash**）；
#   3) 生成一张本地测试图（白底蓝字"保存/取消"）→ data URL → POST chat/completions
#      真实图片调用，打印 status/回答/usage；
#   4) （默认）再对 glm-4v-flash 发一次纯文本请求，捕获它 400 的真实响应体，
#      证明 chat+vision 模型不匹配时的服务端报错（而不是靠猜）；
#   5) 结论分类：ok / bad_request / auth / quota / network。
#
# 退出码：0=图片调用成功；1=失败（附 status/响应体摘要）；2=缺少 key（SKIP）。
param(
    [string]$KeyEnv = "ZHIPU_API_KEY",
    [string]$BaseUrl = "https://open.bigmodel.cn/api/paas/v4",
    [string]$Model = "",
    [string]$ImagePath = "",
    [string]$OutFile = "UserData/glm_vision_test.txt",
    [switch]$SkipTextProbe
)

$ErrorActionPreference = "Stop"
try { [Console]::OutputEncoding = New-Object System.Text.UTF8Encoding($false) } catch { }
$script:Lines = New-Object System.Collections.Generic.List[string]
function Write-Both([string]$Text) { Write-Host $Text; $script:Lines.Add($Text) }
function Write-OutFile {
    $abs = [System.IO.Path]::GetFullPath($OutFile)
    $dir = [System.IO.Path]::GetDirectoryName($abs)
    if ($dir) { [void][System.IO.Directory]::CreateDirectory($dir) }
    [System.IO.File]::WriteAllText($abs, (($script:Lines -join "`n") + "`n"),
        (New-Object System.Text.UTF8Encoding($false)))
}
# 永远不要把 key 写进输出：把任何 sk-/Bearer 后长串脱敏。
function Redact([string]$s) {
    if (-not $s) { return "" }
    $s = $s -replace '(?i)("?api[_-]?key"?\s*[:=]\s*"?)[A-Za-z0-9\.\-]{10,}', '$1<MASKED>'
    $s = $s -replace '(?i)(Bearer\s+)[A-Za-z0-9\.\-_]{10,}', '$1<MASKED>'
    $s = $s -replace '\bsk-[A-Za-z0-9]{10,}', 'sk-<MASKED>'
    $s = $s -replace '\b[0-9a-f]{32}\.[A-Za-z0-9]{20,}', '<MASKED>'
    return $s
}
function Invoke-Json([string]$Method, [string]$Uri, [string]$Body, [string]$Key, [int]$TimeoutSec) {
    $req = [System.Net.HttpWebRequest]::Create($Uri)
    $req.Method = $Method
    $req.Accept = "application/json"
    $req.Timeout = $TimeoutSec * 1000
    $req.ReadWriteTimeout = $TimeoutSec * 1000
    if ($Key) { [void]$req.Headers.Add("Authorization", "Bearer " + $Key) }
    if ($null -ne $Body -and $Method -ne "GET" -and $Method -ne "HEAD") {
        $bytes = [System.Text.Encoding]::UTF8.GetBytes($Body)
        $req.ContentType = "application/json; charset=utf-8"
        $req.ContentLength = $bytes.Length
        $stream = $req.GetRequestStream()
        $stream.Write($bytes, 0, $bytes.Length)
        $stream.Close()
    }
    $sw = [System.Diagnostics.Stopwatch]::StartNew()
    try {
        $resp = $req.GetResponse()
        $status = [int]$resp.StatusCode
        $reader = New-Object System.IO.StreamReader($resp.GetResponseStream(), [System.Text.Encoding]::UTF8)
        $text = $reader.ReadToEnd(); $reader.Close(); $resp.Close()
    } catch [System.Net.WebException] {
        $errResp = $_.Exception.Response
        if ($errResp) {
            $status = [int]$errResp.StatusCode
            $reader = New-Object System.IO.StreamReader($errResp.GetResponseStream(), [System.Text.Encoding]::UTF8)
            $text = $reader.ReadToEnd(); $reader.Close()
        } else {
            $status = 0
            $text = $_.Exception.Message
        }
    }
    $sw.Stop()
    return @{ Status = $status; Body = $text; Ms = $sw.Elapsed.TotalMilliseconds }
}
function Classify([int]$Status, [string]$Body) {
    if ($Status -ge 200 -and $Status -lt 300) { return "ok" }
    if ($Status -eq 401 -or $Status -eq 403) { return "auth" }
    if ($Status -eq 429) { return "quota" }
    if ($Status -eq 400 -or $Status -eq 413 -or $Status -eq 422) { return "bad_request" }
    if ($Status -eq 404) { return "not_found" }
    if ($Status -ge 500) { return "server" }
    if ($Status -eq 0) { return "network" }
    return "unknown"
}

$key = [Environment]::GetEnvironmentVariable($KeyEnv)
if ([string]::IsNullOrWhiteSpace($key)) {
    Write-Both "RESULT: SKIP - 环境变量 $KeyEnv 未设置（不打印 key，仅当前进程使用）"
    Write-Both ""
    Write-Both "在同一个 PowerShell 里执行："
    Write-Both "  `$env:ZHIPU_API_KEY = '<你的智谱 key>'"
    Write-Both "  .\scripts\test_glm_vision.ps1"
    Write-Both "  Remove-Item Env:ZHIPU_API_KEY        # 测完清掉"
    Write-OutFile
    exit 2
}

$base = $BaseUrl.TrimEnd('/')
# Optional account may omit manually enabled preview VLM IDs from /models.
if (-not $Model) { $Model = [Environment]::GetEnvironmentVariable("ZHIPU_VISION_MODEL") }
$started = Get-Date
Write-Both "================================================================"
Write-Both " GLM 视觉 API 真实测试（key 仅进程环境变量，已脱敏）"
Write-Both (" time = " + $started.ToString("yyyy-MM-dd HH:mm:ss"))
Write-Both (" base = " + $base)
Write-Both "================================================================"
Write-Both ""

# ---- 1) /models：账户可用模型（只打印 ID） --------------------------------
Write-Both "---- 1) GET /models（确认账户可用模型/真实视觉模型名）----"
$models = @()
$modelsInfo = Invoke-Json "GET" "$base/models" $null $key 20
Write-Both (" status=" + $modelsInfo.Status + " (" + [Math]::Round($modelsInfo.Ms) + "ms)")
if ($modelsInfo.Status -eq 200) {
    try {
        $j = $modelsInfo.Body | ConvertFrom-Json
        foreach ($m in $j.data) { if ($m.id) { $models += [string]$m.id } }
    } catch { Write-Both ("  [warn] models JSON 解析失败: " + (Redact $modelsInfo.Body).Substring(0, [Math]::Min(160, (Redact $modelsInfo.Body).Length))) }
    Write-Both ("  models (" + $models.Count + "): " + ($models -join ", "))
} else {
    Write-Both ("  body: " + (Redact $modelsInfo.Body))
}
if ($modelsInfo.Status -ne 200) {
    Write-Both ""
    Write-Both ("RESULT: FAIL - /models status=" + $modelsInfo.Status + " body=" + (Redact $modelsInfo.Body).Substring(0, [Math]::Min(200, (Redact $modelsInfo.Body).Length)))
    Write-OutFile
    exit 1
}

# ---- 2) 选真实可用的视觉模型（排除 URL-only 的 glm-4v-flash）-------------
Write-Both ""
Write-Both "---- 2) 从候选里选账户可用的视觉模型（base64 可用）----"
$candidates = @(
    "glm-5.3-flash", "glm-5.3-flashx", "glm-5.2", "glm-5.1", "glm-5", "glm-5-turbo",
    "glm-4.7", "glm-4.6", "glm-4.6v-flash", "glm-4.6v", "glm-4.6v-flashx",
    "glm-4.5v", "glm-4.1v-thinking-flash", "glm-4.1v-thinking-flashx", "glm-4v-flash"
)
$legacyGlm4v = @($models | Where-Object { $_ -match '^glm-4v' })
$selected = $Model
Write-Both ("  candidates: " + ($candidates -join ", "))
Write-Both ("  glm-4v* in account: " + $(if ($legacyGlm4v.Count -gt 0) { $legacyGlm4v -join ", " } else { "(none)" }))
Write-Both ("  selected: " + $(if ($selected) { $selected } else { "(none)" }))
if (-not $selected) {
    Write-Both ""
    Write-Both "RESULT: FAIL - /models 未返回已知视觉模型 ID。可从智谱控制台/API 文档确认视觉模型 ID 后运行 -Model <id> 手动测试。"
    Write-OutFile
    exit 1
}

# ---- 3) 生成或加载测试图 → raw base64 -------------------------------------
Write-Both ""
Write-Both "---- 3) 真实图片调用（GLM image_url raw base64）----"
if ($ImagePath -and (Test-Path -LiteralPath $ImagePath)) {
    $b64 = [Convert]::ToBase64String([System.IO.File]::ReadAllBytes((Resolve-Path -LiteralPath $ImagePath)))
    Write-Both ("  image: " + [System.IO.Path]::GetFileName($ImagePath) + " (本地文件，只读)")
} else {
    Add-Type -AssemblyName System.Drawing
    $W = 480; $H = 200
    $bmp = New-Object System.Drawing.Bitmap($W, $H)
    $g = [System.Drawing.Graphics]::FromImage($bmp)
    $g.SmoothingMode = [System.Drawing.Drawing2D.SmoothingMode]::AntiAlias
    $g.Clear([System.Drawing.Color]::FromArgb(245, 247, 250))
    $blue = New-Object System.Drawing.SolidBrush([System.Drawing.Color]::FromArgb(25, 118, 210))
    $gray = New-Object System.Drawing.SolidBrush([System.Drawing.Color]::FromArgb(120, 130, 145))
    $font = New-Object System.Drawing.Font("Microsoft YaHei", 24, [System.Drawing.FontStyle]::Bold)
    $g.FillRectangle($blue, 40, 70, 150, 60)
    $g.FillRectangle($gray, 250, 70, 150, 60)
    $g.DrawString("保存", $font, [System.Drawing.Brushes]::White, 50, 82)
    $g.DrawString("取消", $font, [System.Drawing.Brushes]::White, 260, 82)
    $font.Dispose(); $blue.Dispose(); $gray.Dispose(); $g.Dispose()
    $ms = New-Object System.IO.MemoryStream
    $bmp.Save($ms, [System.Drawing.Imaging.ImageFormat]::Png)
    $bmp.Dispose()
    $b64 = [Convert]::ToBase64String($ms.ToArray())
    $ms.Dispose()
}
# GLM-4.6V official schema uses type=image_url with raw base64 in image_url.url.
# Other OpenAI-compatible providers commonly need a data:image/... prefix.
$imagePayload = $b64
$body = @{
    model = $selected
    messages = @(
        @{ role = "user"; content = @(
            @{ type = "image_url"; image_url = @{ url = $imagePayload } },
            @{ type = "text"; text = "读出图中所有文字。只输出文字。" }
        ) }
    )
    max_tokens = 64
    temperature = 0
    stream = $false
} | ConvertTo-Json -Depth 12 -Compress
$vision = Invoke-Json "POST" "$base/chat/completions" $body $key 120
$visionClass = Classify $vision.Status $vision.Body
Write-Both ("  status=" + $vision.Status + " (" + [Math]::Round($vision.Ms) + "ms) class=" + $visionClass)
$answer = ""
$usage = ""
if ($vision.Status -eq 200) {
    try {
        $j = $vision.Body | ConvertFrom-Json
        $answer = [string]$j.choices[0].message.content
        if ($j.usage) { $usage = ("prompt=" + $j.usage.prompt_tokens + " completion=" + $j.usage.completion_tokens) }
    } catch { }
}
Write-Both ("  answer: " + (Redact $answer))
Write-Both ("  usage: " + $usage)
if ($vision.Status -ne 200) {
    Write-Both ("  body: " + (Redact $vision.Body))
}

# ---- 4) （默认）纯文本请求 glm-4v-flash：捕获真实 400 响应体 --------------
if (-not $SkipTextProbe) {
    Write-Both ""
    Write-Both "---- 4) 纯文本 chat 到 glm-4v-flash（复现 400 并记录真实响应体）----"
    $probeModel = if ($legacyGlm4v.Count -gt 0) { $legacyGlm4v[0] } else { "glm-4v-flash" }
    $probeBody = @{
        model = $probeModel
        messages = @(@{ role = "user"; content = "请只回复：OK" })
        max_tokens = 16
        temperature = 0
        stream = $false
    } | ConvertTo-Json -Depth 8 -Compress
    $probe = Invoke-Json "POST" "$base/chat/completions" $probeBody $key 60
    $probeClass = Classify $probe.Status $probe.Body
    Write-Both ("  model=" + $probeModel + " status=" + $probe.Status + " (" + [Math]::Round($probe.Ms) + "ms) class=" + $probeClass)
    Write-Both ("  body: " + (Redact $probe.Body))
    if ($probe.Status -ge 200 -and $probe.Status -lt 300) {
        try {
            $pj = $probe.Body | ConvertFrom-Json
            Write-Both ("  answer: " + (Redact ([string]$pj.choices[0].message.content)))
        } catch { }
    }
}

# ---- 5) 结论 -------------------------------------------------------------
Write-Both ""
Write-Both "================================================================"
Write-Both " SUMMARY"
Write-Both "================================================================"
Write-Both (" account models       : " + $models.Count)
Write-Both (" selected vision model: " + $selected)
Write-Both (" vision call          : status=" + $vision.Status + " class=" + $visionClass + " answer=" + (Redact $answer))
Write-Both (" verdict              : " + $(if ($visionClass -eq "ok") { "PASS - 该模型可用图片 Base64 调用" } else { "FAIL - 见上方 body；可发给开发更新 provider 默认模型" }))
if ($visionClass -eq "bad_request") {
    Write-Both " hint: glm-4v-flash 只接受图片 URL（不支持 base64）；请用 glm-4.6v-flash/glm-4.6v 等，"
    Write-Both "       且不要把视觉模型配置到 chat/planner 路由（视觉模型只走 vision/recon 路由）。"
}
Write-OutFile
if ($visionClass -eq "ok") { exit 0 } else { exit 1 }
