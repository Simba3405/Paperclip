# paperclip/scripts/bench_vision_tokens.ps1
# 视觉 token 省流对比（HTTP 层，直连 llama-server / OpenAI 兼容 VLM）。
#
# 对比"旧请求方式"与"省 token 新方式"在同一批图片/问题上的 prompt tokens：
#   旧：长 system + 文字在前图片在后 + max_tokens=120 + temperature=0.1 + 无 cache_prompt + 不缩图
#   新：短 system"只回答，不要解释。" + **图片在前** + max_tokens 24/120 自动 + temperature=0
#       + cache_prompt=true + 宽 <= 640
# 另测：同图同问题连问两次（llama-server prompt cache 是否命中）与真实屏幕大图裁剪节省。
#
# 用法：
#   .\scripts\bench_vision_tokens.ps1
#   .\scripts\bench_vision_tokens.ps1 -BaseUrl http://127.0.0.1:8081/v1 -OutFile UserData/bench_vision_tokens.txt
#
# 退出码：0=完成；2=服务器不可达（SKIP）。
param(
    [string]$BaseUrl = "http://127.0.0.1:8081/v1",
    [string]$Model = "auto",
    [string]$ImagesDir = "UserData/vlm_eval",
    [string]$OutFile = "UserData/bench_vision_tokens.txt",
    [int]$TimeoutSec = 300,
    [switch]$SkipScreen
)

$ErrorActionPreference = "Stop"
try { [Console]::OutputEncoding = New-Object System.Text.UTF8Encoding($false) } catch { }

$script:Lines = New-Object System.Collections.Generic.List[string]
function Write-Both([string]$Text) {
    Write-Host $Text
    $script:Lines.Add($Text)
}
function Write-OutFile {
    try {
        $abs = [System.IO.Path]::GetFullPath($OutFile)
        $dir = [System.IO.Path]::GetDirectoryName($abs)
        if ($dir) { [void][System.IO.Directory]::CreateDirectory($dir) }
        [System.IO.File]::WriteAllText($abs, (($script:Lines -join "`n") + "`n"),
            (New-Object System.Text.UTF8Encoding($false)))
    } catch { Write-Host "[warn] cannot write $OutFile : $($_.Exception.Message)" }
}

function Read-ResponseText($Response) {
    $reader = New-Object System.IO.StreamReader($Response.GetResponseStream(), [System.Text.Encoding]::UTF8)
    $text = $reader.ReadToEnd(); $reader.Close(); $Response.Close(); return $text
}
function Post-Json([string]$Uri, [string]$BodyText, [int]$Timeout) {
    $request = [System.Net.HttpWebRequest]::Create($Uri)
    $request.Method = "POST"
    $request.ContentType = "application/json; charset=utf-8"
    $request.Accept = "application/json"
    $request.Timeout = $Timeout * 1000
    $request.ReadWriteTimeout = $Timeout * 1000
    $bytes = [System.Text.Encoding]::UTF8.GetBytes($BodyText)
    $request.ContentLength = $bytes.Length
    $stream = $request.GetRequestStream()
    $stream.Write($bytes, 0, $bytes.Length); $stream.Close()
    $sw = [System.Diagnostics.Stopwatch]::StartNew()
    $response = $request.GetResponse()
    $text = Read-ResponseText $response
    $sw.Stop()
    return @{ Json = ($text | ConvertFrom-Json); Raw = $text; Ms = $sw.Elapsed.TotalMilliseconds }
}

function Get-Models([string]$Base) {
    $request = [System.Net.HttpWebRequest]::Create("$Base/models")
    $request.Method = "GET"; $request.Timeout = 10000; $request.Accept = "application/json"
    $response = $request.GetResponse()
    $text = Read-ResponseText $response
    return ($text | ConvertFrom-Json)
}

function Get-ImageBase64([string]$Path) {
    return [Convert]::ToBase64String([System.IO.File]::ReadAllBytes($Path))
}

# Resize PNG (GDI+) to width; returns base64 + dims. Keeps aspect ratio.
function Get-ScaledPngBase64([string]$Path, [int]$MaxWidth) {
    Add-Type -AssemblyName System.Drawing
    $img = [System.Drawing.Image]::FromFile($Path)
    try {
        $w = $img.Width; $h = $img.Height
        if ($MaxWidth -gt 0 -and $w -gt $MaxWidth) {
            $h = [int]([Math]::Round($h * $MaxWidth / [double]$w)); $w = $MaxWidth
        }
        $bmp = New-Object System.Drawing.Bitmap($w, $h)
        $g = [System.Drawing.Graphics]::FromImage($bmp)
        $g.InterpolationMode = [System.Drawing.Drawing2D.InterpolationMode]::HighQualityBicubic
        $g.DrawImage($img, 0, 0, $w, $h)
        $g.Dispose()
        $ms = New-Object System.IO.MemoryStream
        try {
            $bmp.Save($ms, [System.Drawing.Imaging.ImageFormat]::Png)
            return @{ B64 = [Convert]::ToBase64String($ms.ToArray()); W = $w; H = $h }
        } finally { $ms.Dispose(); $bmp.Dispose() }
    } finally { $img.Dispose() }
}

function Parse-Reply($Post) {
    $j = $Post.Json
    $text = ""
    if ($j.choices -and $j.choices.Count -gt 0) {
        $c = $j.choices[0].message.content
        if ($c -is [string]) { $text = $c }
        elseif ($c -is [array]) { foreach ($p in $c) { if ($p.text) { $text += [string]$p.text } } }
    }
    $pt = 0; $ct = 0
    if ($j.usage) {
        if ($j.usage.prompt_tokens) { $pt = [int]$j.usage.prompt_tokens }
        if ($j.usage.completion_tokens) { $ct = [int]$j.usage.completion_tokens }
    }
    # cached-prompt indicators from llama-server (field names vary by version)
    $cached = 0
    if ($j.usage.cached_tokens) { $cached = [int]$j.usage.cached_tokens }
    if ($j.usage.prompt_tokens_details -and $j.usage.prompt_tokens_details.cached_tokens) {
        $cached = [Math]::Max($cached, [int]$j.usage.prompt_tokens_details.cached_tokens)
    }
    if ($j.tokens_cached) { $cached = [Math]::Max($cached, [int]$j.tokens_cached) }
    $promptMs = 0.0
    if ($j.timings -and $j.timings.prompt_ms) { $promptMs = [double]$j.timings.prompt_ms }
    return @{ Text = ($text -replace "`r", " " -replace "`n", " ").Trim(); PromptTokens = $pt
              CompletionTokens = $ct; Cached = $cached; PromptMs = $promptMs; Ms = $Post.Ms
              Raw = $Post.Raw }
}

function Build-Body([string]$Mode, [string]$Question, [string]$B64, [int]$MaxTokens) {
    if ($Mode -eq "old") {
        $sys = '你是视觉问答助手。只根据图片回答，答案准确、简洁；不确定就说"不确定"。'
        $content = @(
            @{ type = "text"; text = $Question },
            @{ type = "image_url"; image_url = @{ url = "data:image/png;base64,$B64" } }
        )
        $body = @{
            model = $script:Model; max_tokens = 120; temperature = 0.1; stream = $false
            messages = @(
                @{ role = "system"; content = $sys },
                @{ role = "user"; content = $content }
            )
        }
    } else {
        $sys = '只回答，不要解释。'
        $content = @(
            @{ type = "image_url"; image_url = @{ url = "data:image/png;base64,$B64" } },
            @{ type = "text"; text = $Question }
        )
        $body = @{
            model = $script:Model; max_tokens = $MaxTokens; temperature = 0.0; stream = $false
            cache_prompt = $true
            messages = @(
                @{ role = "system"; content = $sys },
                @{ role = "user"; content = $content }
            )
        }
    }
    return ($body | ConvertTo-Json -Depth 12 -Compress)
}

function Run-Question([string]$Mode, [string]$Question, [string]$B64, [int]$MaxTokens) {
    $body = Build-Body $Mode $Question $B64 $MaxTokens
    $post = Post-Json "$base/chat/completions" $body $TimeoutSec
    $r = Parse-Reply $post
    return @{ Mode = $Mode; Question = $Question; Prompt = $r.PromptTokens
              Completion = $r.CompletionTokens; Cached = $r.Cached; PromptMs = $r.PromptMs
              Ms = $r.Ms; Text = $r.Text }
}

$base = $BaseUrl.TrimEnd('/')
$startedAt = Get-Date
Write-Both "================================================================"
Write-Both " bench_vision_tokens - local VLM token saving comparison"
Write-Both (" time  = " + $startedAt.ToString("yyyy-MM-dd HH:mm:ss"))
Write-Both (" url   = " + $base)
Write-Both "================================================================"

try { $modelsResp = Get-Models $base } catch {
    Write-Both ""
    Write-Both " RESULT: SKIP - VLM server not reachable at $base"
    Write-Both (" reason: " + $_.Exception.Message)
    Write-Both " Start llama-server (needs --mmproj for Qwen2.5-VL):"
    Write-Both "   llama-server -m <Qwen2.5-VL-3B-Q4_K_M.gguf> --mmproj <mmproj-f16.gguf> \"
    Write-Both "                --host 127.0.0.1 --port 8081 -c 4096 -t 16"
    Write-OutFile
    exit 2
}
$modelIds = @()
if ($modelsResp -and $modelsResp.data) { foreach ($m in $modelsResp.data) { if ($m.id) { $modelIds += [string]$m.id } } }
Write-Both (" available models: " + (($modelIds -join ", ") -replace '^$', "(none)"))
if ($Model -eq "auto") { if ($modelIds.Count -gt 0) { $Model = $modelIds[0] } else { $Model = "local-vlm" } }
Write-Both (" using model     : " + $Model)

Write-Both " warmup (first request loads the vision encoder; excluded from comparison):"
try {
    $warmPath = Join-Path $ImagesDir "ui_zh.png"
    if (Test-Path $warmPath) {
        $warmImg = Get-ScaledPngBase64 $warmPath 640
        $w = Run-Question "new" "图中有什么？" $warmImg.B64 120
        Write-Both (" warmup done: prompt=" + $w.Prompt + " tok / " + [Math]::Round($w.Ms) + "ms")
    }
} catch { Write-Both (" warmup failed (continue): " + $_.Exception.Message) }
Write-Both ""
Write-Both ""

if (-not (Test-Path $ImagesDir)) {
    Write-Both " RESULT: SKIP - ImagesDir not found: $ImagesDir"
    Write-OutFile
    exit 2
}

# ---------------------------------------------------------------------------
# 1) 3 questions on the same images: OLD style vs NEW (token-saving) style
# ---------------------------------------------------------------------------
$cases = @(
    @{ Name = "short_text";   Image = "ui_zh.png";     Q = "读出图中的文字。"; MaxTokens = 24 },
    @{ Name = "short_color";  Image = "game_hud.png";  Q = "图里的主色是什么？"; MaxTokens = 24 },
    @{ Name = "describe";     Image = "game_hud.png";  Q = "图里有什么？"; MaxTokens = 120 }
)

Write-Both "---- 1) 同图不同问题：旧方式 vs 省 token 方式（prompt tokens）----"
$oldTotal = 0; $newTotal = 0
$rows = @()
foreach ($case in $cases) {
    $path = Join-Path $ImagesDir $case.Image
    if (-not (Test-Path $path)) { Write-Both (" [skip] missing image: " + $path); continue }
    $oldImg = Get-ScaledPngBase64 $path 1280      # old: 原图（不主动缩）
    $newImg = Get-ScaledPngBase64 $path 640       # new: 宽 <= 640
    $old = Run-Question "old" $case.Q $oldImg.B64 120
    $new = Run-Question "new" $case.Q $newImg.B64 $case.MaxTokens
    $oldTotal += $old.Prompt; $newTotal += $new.Prompt
    $rows += [pscustomobject]@{ Name = $case.Name; Old = $old.Prompt; New = $new.Prompt
                                OldMs = $old.Ms; NewMs = $new.Ms; Text = $new.Text }
    $saved = if ($old.Prompt -gt 0) { [Math]::Round(100.0 * ($old.Prompt - $new.Prompt) / $old.Prompt, 1) } else { 0 }
    $msg = " [{0,-11}] old: {1,4} prompt tok / {2,6:N0}ms    new: {3,4} prompt tok / {4,6:N0}ms    saved {5}%" -f $case.Name, $old.Prompt, $old.Ms, $new.Prompt, $new.Ms, $saved
    Write-Both $msg
    Write-Both ("               new answer: " + $new.Text)
}
$totalSaved = if ($oldTotal -gt 0) { [Math]::Round(100.0 * ($oldTotal - $newTotal) / $oldTotal, 1) } else { 0 }
Write-Both (" total: old " + $oldTotal + " prompt tokens -> new " + $newTotal + " prompt tokens (saved " + $totalSaved + "%)")
Write-Both ""

# ---------------------------------------------------------------------------
# 2) same image + same question twice (llama-server prompt cache)
# ---------------------------------------------------------------------------
Write-Both "---- 2) 同图同问题连问两次（cache_prompt=true，服务端前缀缓存）----"
$img = Get-ScaledPngBase64 (Join-Path $ImagesDir "ui_zh.png") 640
$q = "读出图中的文字。"
$r1 = Run-Question "new" $q $img.B64 24
Start-Sleep -Milliseconds 300
$r2 = Run-Question "new" $q $img.B64 24
Write-Both (" 1st: prompt={0} tok completion={1} {2:N0}ms prompt_ms={3:N1}" -f $r1.Prompt, $r1.Completion, $r1.Ms, $r1.PromptMs)
Write-Both (" 2nd: prompt={0} tok completion={1} {2:N0}ms prompt_ms={3:N1} cached_indicator={4}" -f $r2.Prompt, $r2.Completion, $r2.Ms, $r2.PromptMs, $r2.Cached)
Write-Both (" (客户端 LRU 同图同问题命中时 0 请求、0 token，由 probe/bench_vision_tokens 客户端测试单独记录)")
Write-Both ""

# ---------------------------------------------------------------------------
# 3) real screen crop 1280x720: old (1280 wide) vs new (640 wide, describe)
# ---------------------------------------------------------------------------
if (-not $SkipScreen) {
    Write-Both "---- 3) 真实屏幕大图裁剪 1280x720：旧(1280宽) vs 新(640宽) ----"
    try {
        Add-Type -AssemblyName System.Windows.Forms
        Add-Type -AssemblyName System.Drawing
        $bounds = [System.Windows.Forms.Screen]::PrimaryScreen.Bounds
        $cw = [Math]::Min(1280, $bounds.Width); $ch = [Math]::Min(720, $bounds.Height)
        $bmp = New-Object System.Drawing.Bitmap($cw, $ch)
        $g = [System.Drawing.Graphics]::FromImage($bmp)
        $g.CopyFromScreen($bounds.X + [int](($bounds.Width - $cw) / 2), $bounds.Y + [int](($bounds.Height - $ch) / 2), 0, 0, [System.Drawing.Size]::new($cw, $ch))
        $g.Dispose()
        $ms = New-Object System.IO.MemoryStream
        $bmp.Save($ms, [System.Drawing.Imaging.ImageFormat]::Png); $bmp.Dispose()
        $pngBytes = $ms.ToArray(); $ms.Dispose()
        $tmpPng = Join-Path (Get-Location) "UserData/bench_vision_tokens_screen.png"
        [System.IO.File]::WriteAllBytes($tmpPng, $pngBytes)
        $oldImg = Get-ScaledPngBase64 $tmpPng 1280
        $newImg = Get-ScaledPngBase64 $tmpPng 640
        $old = Run-Question "old" "图里有什么？" $oldImg.B64 120
        $new = Run-Question "new" "图里有什么？" $newImg.B64 120
        $saved = if ($old.Prompt -gt 0) { [Math]::Round(100.0 * ($old.Prompt - $new.Prompt) / $old.Prompt, 1) } else { 0 }
        $msg2 = " [{0}x{1} -> {2}x{3}] old: {4} prompt tok / {5:N0}ms    new: {6} prompt tok / {7:N0}ms    saved {8}%" -f $oldImg.W, $oldImg.H, $newImg.W, $newImg.H, $old.Prompt, $old.Ms, $new.Prompt, $new.Ms, $saved
        Write-Both $msg2
        Write-Both (" new answer: " + $new.Text)
    } catch { Write-Both (" [skip] screen crop failed: " + $_.Exception.Message) }
    Write-Both ""
}

# ---------------------------------------------------------------------------
Write-Both "================================================================"
Write-Both " SUMMARY"
Write-Both "================================================================"
Write-Both (" question set   : old " + $oldTotal + " -> new " + $newTotal + " prompt tokens (saved " + $totalSaved + "%)")
Write-Both " note: 旧方式=长 system+文字在前+无 cache_prompt+不缩图; 新方式=短 system+图片在前+cache_prompt+宽640+auto max_tokens"
Write-Both " 客户端层（LRU 0 请求 / 本地 OCR 0 token / 预算拦截）由 probe/客户端 harness 测试，见 UserData/bench_vision_tokens_client.txt"
Write-Both " RESULT: DONE"
Write-Both "================================================================"
Write-OutFile
Write-Host ""
Write-Host ("[bench] full log written to " + $OutFile)
exit 0
