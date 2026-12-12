# paperclip/scripts/bench_local_vlm.ps1
# Owner: vision-sense. Benchmark for LOCAL vision-language models (llama.cpp /
# llama-server, OpenAI-compatible /v1/chat/completions, CPU inference).
#
# Two profiles:
#   -Profile weak   : SmolVLM2-2.2B-Instruct (English word-level questions,
#                     max_tokens 40, one-word answers).
#   -Profile strong : Qwen2.5-VL-3B-Instruct (Chinese questions straight away,
#                     max_tokens 120, can read Chinese UI text / captcha / game HUD).
#
# Images are generated locally with GDI+ (no network), scored by keywords, and
# the full log is written to UserData/bench_local_vlm_<profile>.txt.
#
# Usage:
#   .\scripts\bench_local_vlm.ps1 -Profile strong                 # 8081 + Qwen2.5-VL-3B
#   .\scripts\bench_local_vlm.ps1 -Profile strong -SkipScreen
#   .\scripts\bench_local_vlm.ps1 -Profile weak                   # old SmolVLM2 profile
#   .\scripts\bench_local_vlm.ps1 -Profile strong -BaseUrl http://127.0.0.1:8081/v1 -Model auto
#
# Exit codes: 0 = all scored questions hit; 1 = some missed; 2 = SKIP (server down).
#
# Start the server first (Qwen2.5-VL-3B, needs the mmproj / vision projector):
#   llama-server -m <Qwen2.5-VL-3B-Instruct-Q4_K_M.gguf> --mmproj <mmproj-f16.gguf> `
#                --host 127.0.0.1 --port 8081 -c 4096 -t 8 --temp 0.2
param(
    [ValidateSet("weak", "strong")]
    [string]$Profile = "weak",
    [string]$BaseUrl = "http://127.0.0.1:8081/v1",
    [string]$Model = "auto",
    [string]$OutFile = "",
    [int]$MaxTokens = 0,
    [int]$TimeoutSec = 1200,
    [switch]$SkipScreen
)

$ErrorActionPreference = "Stop"
try {
    [Console]::OutputEncoding = New-Object System.Text.UTF8Encoding($false)
    [Console]::InputEncoding = New-Object System.Text.UTF8Encoding($false)
} catch { }

if (-not $OutFile) {
    if ($Profile -eq "strong") { $OutFile = "UserData/bench_local_vlm_strong.txt" }
    else { $OutFile = "UserData/bench_local_vlm.txt" }
}
if ($MaxTokens -le 0) { if ($Profile -eq "strong") { $MaxTokens = 120 } else { $MaxTokens = 40 } }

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
        $enc = New-Object System.Text.UTF8Encoding($false)
        [System.IO.File]::WriteAllText($abs, ($script:Lines -join "`n") + "`n", $enc)
    } catch {
        Write-Host "[warn] cannot write $OutFile : $($_.Exception.Message)"
    }
}

# ---------------------------------------------------------------------------
# HTTP helpers: decode responses as UTF-8 explicitly (Windows PowerShell 5.1's
# Invoke-RestMethod decodes charset-less application/json as ISO-8859-1 -> mojibake).
# ---------------------------------------------------------------------------
function Read-ResponseText($Response) {
    $stream = $Response.GetResponseStream()
    $reader = New-Object System.IO.StreamReader($stream, [System.Text.Encoding]::UTF8)
    $text = $reader.ReadToEnd()
    $reader.Close()
    $Response.Close()
    return $text
}
function Get-Json([string]$Uri, [int]$Timeout) {
    $request = [System.Net.HttpWebRequest]::Create($Uri)
    $request.Method = "GET"
    $request.Timeout = $Timeout * 1000
    $request.ReadWriteTimeout = $Timeout * 1000
    $request.Accept = "application/json"
    $response = $request.GetResponse()
    return ((Read-ResponseText $response) | ConvertFrom-Json)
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
    $stream.Write($bytes, 0, $bytes.Length)
    $stream.Close()
    $sw = [System.Diagnostics.Stopwatch]::StartNew()
    $response = $request.GetResponse()
    $text = Read-ResponseText $response
    $sw.Stop()
    return @{ Json = ($text | ConvertFrom-Json); RawText = $text; Ms = $sw.Elapsed.TotalMilliseconds }
}

if ($Profile -eq "strong") {
    # Qwen2.5-VL: strong on Chinese; a neutral, short system prompt is enough.
    $systemPrompt = '你是视觉问答助手。仔细看图，用中文准确、简洁地回答；不确定就说"不确定"。'
} else {
    # SmolVLM2 (2.2B): short English-ish instructions, one-word answers.
    $systemPrompt = '你是视觉问答助手。只根据图片回答，答案简短（≤40字），不确定就说"不确定"。Answer in the same language as the question.'
}

$base = $BaseUrl.TrimEnd('/')
$startedAt = Get-Date

Write-Both "================================================================"
Write-Both " paperclip bench_local_vlm - local VLM benchmark (CPU)"
Write-Both (" profile = " + $Profile + "   (" + $(if ($Profile -eq "strong") { "Qwen2.5-VL-3B-Instruct, Chinese questions" } else { "SmolVLM2-2.2B, English word-level" }) + ")")
Write-Both (" time    = " + $startedAt.ToString("yyyy-MM-dd HH:mm:ss"))
Write-Both (" url     = " + $base)
Write-Both (" model   = " + $Model + "   maxTokens=" + $MaxTokens)
Write-Both "================================================================"

# ---------------------------------------------------------------------------
# 1) server reachability
# ---------------------------------------------------------------------------
$modelsResp = $null
try {
    $modelsResp = Get-Json "$base/models" 10
} catch {
    Write-Both ""
    Write-Both " RESULT: SKIP - llama-server not reachable at $base"
    Write-Both (" reason: " + $_.Exception.Message)
    Write-Both ""
    Write-Both " How to start it (CPU inference, llama.cpp, Qwen2.5-VL-3B):"
    Write-Both '   llama-server -m <Qwen2.5-VL-3B-Instruct-Q4_K_M.gguf> --mmproj <mmproj-f16.gguf> `'
    Write-Both '                --host 127.0.0.1 --port 8081 -c 4096 -t 8 --temp 0.2'
    Write-Both " Then re-run: .\scripts\bench_local_vlm.ps1 -Profile $Profile"
    Write-Both ""
    Write-Both " NOTE: the server must load a vision projector (--mmproj), otherwise"
    Write-Both "       image_url requests fail or are ignored."
    Write-OutFile
    exit 2
}

$modelIds = @()
if ($modelsResp -and $modelsResp.data) {
    foreach ($m in $modelsResp.data) { if ($m.id) { $modelIds += [string]$m.id } }
}
Write-Both (" available models: " + (($modelIds -join ", ") -replace '^$', "(none reported)"))
if ($Model -eq "auto") { if ($modelIds.Count -gt 0) { $Model = $modelIds[0] } else { $Model = "local-vlm" } }
Write-Both (" using model      : " + $Model)
Write-Both ""

# ---------------------------------------------------------------------------
# 2) test images (GDI+, deterministic, local)
# ---------------------------------------------------------------------------
$imgDir = Join-Path (Get-Location) "UserData/bench_local_vlm"
[void][System.IO.Directory]::CreateDirectory($imgDir)
try {
    Add-Type -AssemblyName System.Drawing
} catch {
    Write-Both " RESULT: FAIL - System.Drawing unavailable: $($_.Exception.Message)"
    Write-OutFile
    exit 1
}

function New-Canvas([int]$Width, [int]$Height) {
    $bmp = New-Object System.Drawing.Bitmap($Width, $Height)
    $g = [System.Drawing.Graphics]::FromImage($bmp)
    $g.SmoothingMode = [System.Drawing.Drawing2D.SmoothingMode]::AntiAlias
    $g.TextRenderingHint = [System.Drawing.Text.TextRenderingHint]::AntiAlias
    return @{ Bitmap = $bmp; Graphics = $g; W = $Width; H = $Height }
}
# GDI+ can fail with "A generic error occurred in GDI+" for relative paths,
# forward slashes or a missing parent dir. Encode to a MemoryStream and write
# the bytes to an absolute path ourselves: bullet-proof on any host.
function Save-Png($Canvas, [string]$Name) {
    try { if ($Canvas.Graphics) { $Canvas.Graphics.Dispose() } } catch { }
    $abs = [System.IO.Path]::GetFullPath((Join-Path $imgDir $Name))
    $dir = [System.IO.Path]::GetDirectoryName($abs)
    if ($dir) { [void][System.IO.Directory]::CreateDirectory($dir) }
    $ms = New-Object System.IO.MemoryStream
    try {
        $Canvas.Bitmap.Save($ms, [System.Drawing.Imaging.ImageFormat]::Png)
        [System.IO.File]::WriteAllBytes($abs, $ms.ToArray())
    } finally {
        $ms.Dispose()
        $Canvas.Bitmap.Dispose()
    }
    return (Get-Item $abs).Length
}
$centerFmt = New-Object System.Drawing.StringFormat
$centerFmt.Alignment = [System.Drawing.StringAlignment]::Center
$centerFmt.LineAlignment = [System.Drawing.StringAlignment]::Center
function Draw-Centered($Canvas, [string]$Text, $Font, $Brush) {
    $rect = [System.Drawing.RectangleF]::new(0, 0, [float]$Canvas.W, [float]$Canvas.H)
    $Canvas.Graphics.DrawString($Text, $Font, $Brush, $rect, $centerFmt)
}

$fontCache = @{}
function Get-Font([string]$Family, [int]$Size, [bool]$Bold = $true) {
    $key = "$Family|$Size|$Bold"
    if (-not $fontCache.ContainsKey($key)) {
        $style = if ($Bold) { [System.Drawing.FontStyle]::Bold } else { [System.Drawing.FontStyle]::Regular }
        $fontCache[$key] = New-Object System.Drawing.Font($Family, $Size, $style)
    }
    return $fontCache[$key]
}
function Get-Brush([int]$R, [int]$G, [int]$B) {
    return New-Object System.Drawing.SolidBrush([System.Drawing.Color]::FromArgb($R, $G, $B))
}

# ---- shared images (weak + strong) ----
$c = New-Canvas 320 200; $c.Graphics.Clear([System.Drawing.Color]::FromArgb(198, 40, 40))
Draw-Centered $c "保存" (Get-Font "Microsoft YaHei" 48) (Get-Brush 255 255 255)
$imgColor = Join-Path $imgDir "01_red_save.png"; $szColor = Save-Png $c "01_red_save.png"

$c = New-Canvas 320 200; $c.Graphics.Clear([System.Drawing.Color]::FromArgb(21, 101, 192))
$tri = @([System.Drawing.Point]::new(160, 40), [System.Drawing.Point]::new(70, 160), [System.Drawing.Point]::new(250, 160))
$c.Graphics.FillPolygon((Get-Brush 255 214 0), $tri)
$imgShape = Join-Path $imgDir "02_blue_triangle.png"; $szShape = Save-Png $c "02_blue_triangle.png"

$c = New-Canvas 320 200; $c.Graphics.Clear([System.Drawing.Color]::White)
$rand = New-Object System.Random(20261116)
$penNoise = New-Object System.Drawing.Pen([System.Drawing.Color]::FromArgb(120, 120, 120), 2)
for ($i = 0; $i -lt 14; $i++) {
    $c.Graphics.DrawLine($penNoise, $rand.Next(0, 320), $rand.Next(0, 200), $rand.Next(0, 320), $rand.Next(0, 200))
}
$brushBlack = Get-Brush 0 0 0
for ($i = 0; $i -lt 200; $i++) { $c.Graphics.FillEllipse($brushBlack, $rand.Next(0, 320), $rand.Next(0, 200), 2, 2) }
$state = $c.Graphics.Save()
$c.Graphics.TranslateTransform(160.0, 100.0)
$c.Graphics.RotateTransform(-6)
$rect = [System.Drawing.RectangleF]::new(-160.0, -100.0, 320.0, 200.0)
$c.Graphics.DrawString("SAVE", (Get-Font "Microsoft YaHei" 56), $brushBlack, $rect, $centerFmt)
$c.Graphics.Restore($state)
$imgText = Join-Path $imgDir "03_captcha_save.png"; $szText = Save-Png $c "03_captcha_save.png"

# ---- strong-profile images ----
$imgUI = ""; $szUI = 0
$imgCode = ""; $szCode = 0
$imgGame = ""; $szGame = 0
$imgNumbers = ""; $szNumbers = 0
if ($Profile -eq "strong") {
    # (a) Chinese UI: two blue buttons with white Chinese labels
    $c = New-Canvas 420 200; $c.Graphics.Clear([System.Drawing.Color]::FromArgb(245, 247, 250))
    $c.Graphics.FillRectangle((Get-Brush 25 118 210), 40, 70, 150, 60)
    $c.Graphics.FillRectangle((Get-Brush 120 130 145), 230, 70, 150, 60)
    $fBtn = Get-Font "Microsoft YaHei" 28
    $c.Graphics.DrawString("保存", $fBtn, (Get-Brush 255 255 255), 40.0, 70.0)
    $c.Graphics.DrawString("取消", $fBtn, (Get-Brush 255 255 255), 230.0, 70.0)
    $imgUI = Join-Path $imgDir "10_ui_buttons.png"; $szUI = Save-Png $c "10_ui_buttons.png"

    # (b) captcha-style 4-char alphanumeric code
    $c = New-Canvas 420 200; $c.Graphics.Clear([System.Drawing.Color]::White)
    $rand2 = New-Object System.Random(778899)
    $pen2 = New-Object System.Drawing.Pen([System.Drawing.Color]::FromArgb(90, 90, 90), 2)
    for ($i = 0; $i -lt 18; $i++) {
        $c.Graphics.DrawLine($pen2, $rand2.Next(0, 420), $rand2.Next(0, 200), $rand2.Next(0, 420), $rand2.Next(0, 200))
    }
    $brushDark = Get-Brush 20 20 20
    for ($i = 0; $i -lt 260; $i++) { $c.Graphics.FillEllipse($brushDark, $rand2.Next(0, 420), $rand2.Next(0, 200), 2, 2) }
    $c.Graphics.DrawString("7K3M", (Get-Font "Consolas" 64), $brushDark, 100.0, 55.0)
    $imgCode = Join-Path $imgDir "11_captcha_code.png"; $szCode = Save-Png $c "11_captcha_code.png"

    # (e) game-style HUD: dark bg + big HP bar (60% filled) + character block + minimap
    # The bar spans almost the full width so "what is left" is unambiguous for the model.
    $c = New-Canvas 480 300; $c.Graphics.Clear([System.Drawing.Color]::FromArgb(24, 26, 38))
    $c.Graphics.DrawString("HP", (Get-Font "Segoe UI" 14), (Get-Brush 240 240 240), 20.0, 6.0)
    $c.Graphics.FillRectangle((Get-Brush 70 70 80), 20, 26, 440, 26)           # bar background
    $c.Graphics.FillRectangle((Get-Brush 220 40 40), 20, 26, 264, 26)          # HP = 60% of bar
    $c.Graphics.DrawRectangle((New-Object System.Drawing.Pen([System.Drawing.Color]::FromArgb(220, 220, 220), 2)), 20, 26, 440, 26)
    $c.Graphics.FillRectangle((Get-Brush 60 200 90), 230, 170, 42, 64)         # character
    $c.Graphics.DrawRectangle((New-Object System.Drawing.Pen([System.Drawing.Color]::FromArgb(230, 200, 60), 2)), 380, 230, 80, 56)  # minimap
    $c.Graphics.FillEllipse((Get-Brush 230 200 60), 400, 245, 8, 8)
    $c.Graphics.FillEllipse((Get-Brush 230 200 60), 430, 260, 8, 8)
    $imgGame = Join-Path $imgDir "12_game_hud.png"; $szGame = Save-Png $c "12_game_hud.png"

    # (f) table with numbers, first one is 42
    $c = New-Canvas 420 200; $c.Graphics.Clear([System.Drawing.Color]::White)
    $gridPen = New-Object System.Drawing.Pen([System.Drawing.Color]::FromArgb(60, 60, 60), 2)
    $c.Graphics.DrawRectangle($gridPen, 30, 50, 360, 100)
    for ($i = 1; $i -lt 3; $i++) { $c.Graphics.DrawLine($gridPen, 30 + $i * 120, 50, 30 + $i * 120, 150) }
    $fNum = Get-Font "Consolas" 30
    $brushNum = Get-Brush 10 10 10
    $c.Graphics.DrawString("42", $fNum, $brushNum, 70.0, 85.0)
    $c.Graphics.DrawString("17", $fNum, $brushNum, 190.0, 85.0)
    $c.Graphics.DrawString("93", $fNum, $brushNum, 310.0, 85.0)
    $imgNumbers = Join-Path $imgDir "13_table_numbers.png"; $szNumbers = Save-Png $c "13_table_numbers.png"
}

Write-Both " test images (local, generated now):"
Write-Both ("   01 red/save       " + $szColor + " B")
Write-Both ("   02 blue/triangle  " + $szShape + " B")
Write-Both ("   03 captcha SAVE   " + $szText + " B")
if ($Profile -eq "strong") {
    Write-Both ("   10 UI 保存/取消    " + $szUI + " B")
    Write-Both ("   11 captcha 7K3M   " + $szCode + " B")
    Write-Both ("   12 game HUD       " + $szGame + " B")
    Write-Both ("   13 table numbers  " + $szNumbers + " B")
}
Write-Both ""

# ---------------------------------------------------------------------------
# 3) ask helper
# ---------------------------------------------------------------------------
function Ask-Image([string]$ImagePath, [string]$Question) {
    $b64 = [Convert]::ToBase64String([System.IO.File]::ReadAllBytes($ImagePath))
    $body = @{
        model       = $script:Model
        messages    = @(
            @{ role = "system"; content = $systemPrompt },
            @{
                role    = "user"
                content = @(
                    @{ type = "text"; text = $Question },
                    @{ type = "image_url"; image_url = @{ url = "data:image/png;base64,$b64" } }
                )
            }
        )
        max_tokens  = $MaxTokens
        temperature = 0.1
        stream      = $false
    } | ConvertTo-Json -Depth 12 -Compress
    $sw = [System.Diagnostics.Stopwatch]::StartNew()
    $post = Post-Json "$base/chat/completions" $body $TimeoutSec
    $sw.Stop()
    $resp = $post.Json
    $text = ""
    if ($resp -and $resp.choices -and $resp.choices.Count -gt 0) {
        $content = $resp.choices[0].message.content
        if ($content -is [string]) { $text = $content }
        elseif ($content -is [array]) {
            foreach ($part in $content) {
                if ($part.text) { $text += [string]$part.text }
                elseif ($part.type -eq "text") { $text += [string]$part }
            }
        }
    }
    $pt = 0; $ct = 0
    if ($resp -and $resp.usage) {
        if ($resp.usage.prompt_tokens) { $pt = [int]$resp.usage.prompt_tokens }
        if ($resp.usage.completion_tokens) { $ct = [int]$resp.usage.completion_tokens }
    }
    $clean = ($text -replace "`r", " " -replace "`n", " ").Trim()
    $hasCjk = $clean -match '[\u4e00-\u9fff]'
    $tps = 0
    if ($post.Ms -gt 0 -and $ct -gt 0) { $tps = [Math]::Round($ct / ($post.Ms / 1000.0), 2) }
    return @{ Text = $clean; Ms = $sw.Elapsed.TotalMilliseconds; HttpMs = $post.Ms;
              PromptTokens = $pt; CompletionTokens = $ct; HasCjk = $hasCjk; Tps = $tps }
}

function First-Int([string]$Text) {
    $m = [regex]::Match($Text, '(\d{1,4})')
    if ($m.Success) { return [int]$m.Groups[1].Value }
    return -1
}

# ---------------------------------------------------------------------------
# 4) profile-specific question flow
# ---------------------------------------------------------------------------
$pass = 0; $totalScored = 0; $totalCompletionTokens = 0.0; $totalMs = 0.0
$profileNotes = New-Object System.Collections.Generic.List[string]

function Run-Scored([string]$Name, [string]$Image, [string]$Question, [scriptblock]$HitTest) {
    $script:totalScored++
    try {
        $r = Ask-Image $Image $Question
        $hit = [bool](& $HitTest $r)
        if ($hit) { $script:pass++ }
        $script:totalCompletionTokens += $r.CompletionTokens
        $script:totalMs += $r.Ms
        Write-Both (" [{0}] {1,-16} {2,7:N1}s  tokens {3}/{4}  ~{5} tok/s  cjk={6}  hit={7}" -f `
                ($(if ($hit) { "PASS" } else { "MISS" })), $Name, ($r.Ms / 1000.0), `
                $r.PromptTokens, $r.CompletionTokens, $r.Tps, ($(if ($r.HasCjk) { "Y" } else { "N" })), `
                ($(if ($hit) { "YES" } else { "NO" })))
        Write-Both ("         Q: " + $Question)
        Write-Both ("         A: " + $r.Text)
        return $r
    } catch {
        Write-Both (" [FAIL] {0,-16} {1}" -f $Name, $_.Exception.Message)
        return $null
    }
}

if ($Profile -eq "strong") {
    Write-Both "---- strong profile: Chinese questions (Qwen2.5-VL-3B) ----"
    # (c) old shape/color tests, now asked in Chinese
    Run-Scored "C1_color" $imgColor "图里的主色是什么？简短回答。" { param($r) $r.Text -match "红|red" } | Out-Null
    Run-Scored "C2_shape" $imgShape "图里有什么形状？简短回答。" { param($r) $r.Text -match "三角|triangle" } | Out-Null
    Run-Scored "C3_text" $imgText "读出图中的文字。只输出文字本身。" { param($r) $r.Text -match "save|SAVE" } | Out-Null
    # (a) Chinese UI text
    Run-Scored "A_ui_text" $imgUI "读出图里两个按钮上的文字。" { param($r) ($r.Text -match "保存") -and ($r.Text -match "取消") } | Out-Null
    # (b) captcha code
    Run-Scored "B_captcha" $imgCode "读出图中的验证码（4 位字母数字）。只输出验证码。" {
        param($r)
        $t = $r.Text.ToUpper()
        if ($t -match "7K3M") { return $true }
        $ok = 0
        foreach ($ch in @("7", "K", "3", "M")) { if ($t.Contains($ch)) { $ok++ } }
        return ($ok -ge 3)
    } | Out-Null
    # (e) game HUD: accept a percentage OR a Chinese fraction ("三分之二")
    Run-Scored "E_game_hud" $imgGame "图里有什么？血条大约百分之多少？" {
        param($r)
        $t = $r.Text
        $hasHp = $t -match "血|HP|生命"
        $num = First-Int $t
        if ($num -lt 0) {
            if ($t -match "三分之二|2/3|三分二") { $num = 67 }
            elseif ($t -match "三分之一") { $num = 33 }
            elseif ($t -match "四分之三") { $num = 75 }
            elseif ($t -match "一半|1/2") { $num = 50 }
        }
        return ($hasHp -and $num -ge 40 -and $num -le 80)
    } | Out-Null
    # (f) first number in a table
    Run-Scored "F_number" $imgNumbers "表格中第一个数字是多少？只回答数字。" { param($r) (First-Int $r.Text) -eq 42 } | Out-Null
} else {
    Write-Both "---- weak profile: English word-level questions (SmolVLM2) ----"
    Run-Scored "C1_color" $imgColor "What is the dominant color? Answer with one word." { param($r) $r.Text -match "red|红" } | Out-Null
    Run-Scored "C2_shape" $imgShape "What shape is in the image? Answer with one word." { param($r) $r.Text -match "triangle|三角" } | Out-Null
    Run-Scored "C3_text" $imgText "Read the text in the image. Answer with the exact letters only." { param($r) $r.Text -match "save|sav" } | Out-Null
    Write-Both ""
    Write-Both "---- Chinese-prompt probe (data only) ----"
    try {
        $rCN = Ask-Image $imgColor "图里的主色是什么？只回答一个词。"
        Write-Both (" [data] {0:N1}s tokens {1}/{2} cjk={3} answer=""{4}""" -f ($rCN.Ms / 1000.0), $rCN.PromptTokens, $rCN.CompletionTokens, ($(if ($rCN.HasCjk) { "Y" } else { "N" })), $rCN.Text)
    } catch {
        Write-Both (" [data] SKIP Chinese probe: " + $_.Exception.Message)
    }
}

# ---------------------------------------------------------------------------
# 5) real screen crop (data only)
# ---------------------------------------------------------------------------
$screenInfo = ""
if (-not $SkipScreen) {
    Write-Both ""
    Write-Both "---- real screen crop 320x200 (data only, no pass/fail) ----"
    try {
        Add-Type -AssemblyName System.Windows.Forms
        $bounds = [System.Windows.Forms.Screen]::PrimaryScreen.Bounds
        $cw = 320; $ch = 200
        $cx = [int](($bounds.Width - $cw) / 2); $cy = [int](($bounds.Height - $ch) / 2)
        $bmp = New-Object System.Drawing.Bitmap($cw, $ch)
        $g = [System.Drawing.Graphics]::FromImage($bmp)
        $g.CopyFromScreen($bounds.X + $cx, $bounds.Y + $cy, 0, 0, [System.Drawing.Size]::new($cw, $ch))
        $g.Dispose()
        $screenPng = Join-Path $imgDir "20_screen_crop.png"
        $ms = New-Object System.IO.MemoryStream
        try {
            $bmp.Save($ms, [System.Drawing.Imaging.ImageFormat]::Png)
            [System.IO.File]::WriteAllBytes($screenPng, $ms.ToArray())
        } finally {
            $ms.Dispose(); $bmp.Dispose()
        }
        $q = if ($Profile -eq "strong") { "这个界面是什么？有什么按钮？" } else { "What is this screen area? Answer in one short sentence." }
        $r = Ask-Image $screenPng $q
        $screenInfo = ("{0:N1}s tokens {1}/{2} cjk={3} answer=""{4}""" -f ($r.Ms / 1000.0), $r.PromptTokens, $r.CompletionTokens, ($(if ($r.HasCjk) { "Y" } else { "N" })), $r.Text)
        Write-Both (" [data] " + $screenInfo)
        Write-Both ("        crop saved: " + $screenPng)
    } catch {
        Write-Both (" [data] SKIP real screen crop: " + $_.Exception.Message)
    }
}

# ---------------------------------------------------------------------------
# 6) summary
# ---------------------------------------------------------------------------
$avgTps = 0
if ($totalMs -gt 0 -and $totalCompletionTokens -gt 0) { $avgTps = [Math]::Round($totalCompletionTokens / ($totalMs / 1000.0), 2) }
$elapsed = ((Get-Date) - $startedAt).TotalSeconds
Write-Both ""
Write-Both "================================================================"
Write-Both " SUMMARY"
Write-Both "================================================================"
Write-Both (" profile        : " + $Profile + "   model=" + $Model)
Write-Both (" keyword hits   : " + $pass + "/" + $totalScored)
Write-Both (" vision decode  : " + $avgTps + " tok/s (completion tokens / wall time)")
Write-Both (" wall time      : " + [Math]::Round($elapsed, 1) + " s (incl. image encode + HTTP)")
if ($screenInfo) { Write-Both (" screen query   : " + $screenInfo) }
Write-Both (" RESULT: " + $(if ($pass -eq $totalScored -and $totalScored -gt 0) { "PASS" } else { "FAIL" }))
Write-Both "================================================================"
Write-OutFile
Write-Host ""
Write-Host ("[bench] full log written to " + $OutFile)
if ($pass -eq $totalScored -and $totalScored -gt 0) { exit 0 } else { exit 1 }
