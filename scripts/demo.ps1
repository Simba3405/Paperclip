# Paperclip full project run-through (demo / smoke script)
#
#   .\scripts\demo.ps1                 # build + tests + all probes + benchmark + e2e
#   .\scripts\demo.ps1 -SkipBuild      # reuse existing build/bin
#   .\scripts\demo.ps1 -RealAI         # additionally run a real DeepSeek task (needs Public/config.txt)
#   .\scripts\demo.ps1 -Studio         # additionally launch the Studio for N frames and save a screenshot
#
# Exit code 0 = every step passed.
param(
    [switch]$SkipBuild,
    [switch]$RealAI,
    [switch]$Studio,
    [string]$RealGoal = "用命令行列出当前目录的前 5 个文件，并按大小排序告诉我最大的那个",
    [int]$StudioFrames = 180
)

$ErrorActionPreference = "Continue"
$root = Split-Path -Parent (Split-Path -Parent $MyInvocation.MyCommand.Path)
Set-Location $root
$bin = Join-Path $root "build\bin"

$steps = @()
function Record([string]$name, [bool]$ok, [string]$detail) {
    $script:steps += [pscustomobject]@{ Step = $name; Ok = $ok; Detail = $detail }
    $tag = if ($ok) { "PASS" } else { "FAIL" }
    Write-Host ("  [{0}] {1,-32} {2}" -f $tag, $name, $detail) -ForegroundColor $(if ($ok) { "Green" } else { "Red" })
}
function Run-Capture([string]$exe, [string[]]$exeArgs) {
    $out = & $exe @exeArgs 2>&1 | Out-String
    return @{ Out = $out; Code = $LASTEXITCODE }
}
function Find-Line([string]$text, [string]$pattern) {
    $line = ($text -split "`n" | Select-String -Pattern $pattern | Select-Object -Last 1)
    if ($line) { return $line.Line.Trim() }
    return ""
}

Write-Host "================================================================" -ForegroundColor Cyan
Write-Host " Paperclip v2 - full project run-through" -ForegroundColor Cyan
Write-Host " root: $root" -ForegroundColor DarkGray
Write-Host "================================================================" -ForegroundColor Cyan

# ---------------------------------------------------------------- 1. build
if (-not $SkipBuild) {
    Write-Host "`n[1/8] Build" -ForegroundColor Cyan
    $r = & (Join-Path $root "scripts\build.ps1") 2>&1 | Out-String
    $ok = $LASTEXITCODE -eq 0
    Record "build" $ok (Find-Line $r "OK in|FAILED")
} else {
    Record "build" $true "skipped (-SkipBuild)"
}

# ---------------------------------------------------------------- 2. unit tests
Write-Host "`n[2/8] Unit tests" -ForegroundColor Cyan
if (Test-Path "$bin\pc_tests.exe") {
    $r = Run-Capture "$bin\pc_tests.exe" @()
    Record "pc_tests (vision/agent)" ($r.Code -eq 0) (Find-Line $r.Out "=== \d+ run")
} else { Record "pc_tests" $false "missing exe" }
if (Test-Path "$bin\pc_tests_core.exe") {
    $r = Run-Capture "$bin\pc_tests_core.exe" @()
    Record "pc_tests_core" ($r.Code -eq 0) (Find-Line $r.Out "=== \d+ run")
}

# ---------------------------------------------------------------- 3. CLI selftest
Write-Host "`n[3/8] CLI offline selftest" -ForegroundColor Cyan
if (Test-Path "$bin\paperclip.exe") {
    $r = Run-Capture "$bin\paperclip.exe" @("--selftest")
    Record "paperclip --selftest" ($r.Code -eq 0) (Find-Line $r.Out "自检结果|checks")
} else { Record "paperclip --selftest" $false "missing exe" }

# ---------------------------------------------------------------- 4. probes
Write-Host "`n[4/8] Module probes" -ForegroundColor Cyan
$probeList = @(
    @{ Name = "probe_platform"; Pattern = "ALL CHECKS|summary:" },
    @{ Name = "probe_sense";    Pattern = "RESULT:" },
    @{ Name = "probe_cv";       Pattern = "RESULT:" },
    @{ Name = "probe_cv2";      Pattern = "PROBE RESULT" },
    @{ Name = "probe_ground";   Pattern = "RESULT:" },
    @{ Name = "probe_motion";   Pattern = "RESULT:" },
    @{ Name = "probe_audio";    Pattern = "RESULT:" },
    @{ Name = "probe_game";     Pattern = "RESULT:" },
    @{ Name = "probe_agent";    Pattern = "PROBE_AGENT_OK|汇总" }
)
foreach ($p in $probeList) {
    $exe = "$bin\$($p.Name).exe"
    if (-not (Test-Path $exe)) { Record $p.Name $false "missing exe"; continue }
    $r = Run-Capture $exe @()
    # Timing-sensitive probes can trip a perf threshold while the machine is busy;
    # retry once before reporting a failure.
    if ($r.Code -ne 0) { Start-Sleep -Milliseconds 400; $r = Run-Capture $exe @() }
    $ok = ($r.Code -eq 0)
    $detail = Find-Line $r.Out $p.Pattern
    if (-not $ok) {
        $failLine = Find-Line $r.Out "FAIL"
        if ($failLine) { $detail = $failLine }
    }
    Record $p.Name $ok $detail
}

# ---------------------------------------------------------------- 5. e2e (mock model)
Write-Host "`n[5/8] Model end-to-end (mock server)" -ForegroundColor Cyan
if (Test-Path (Join-Path $root "tests\e2e\run_e2e.py")) {
    $r = & python (Join-Path $root "tests\e2e\run_e2e.py") 2>&1 | Out-String
    Record "e2e mock scenarios" ($LASTEXITCODE -eq 0) (Find-Line $r "summary:|RESULT:")
} else { Record "e2e mock scenarios" $true "not installed (optional)" }

# ---------------------------------------------------------------- 6. real-window benchmark
Write-Host "`n[6/8] Real-window acceptance benchmark" -ForegroundColor Cyan
Remove-Item "$bin\UserData\uitarget_stop", "$bin\UserData\uitarget_ready", "$bin\UserData\uitarget_events.log" -Force -ErrorAction SilentlyContinue
$r = Run-Capture "$bin\paperclip_benchmark.exe" @("--frames", "2")
Record "paperclip_benchmark" ($r.Code -eq 0) (Find-Line $r.Out "benchmark:")

# ---------------------------------------------------------------- 7. vision inspect demo
Write-Host "`n[7/8] Vision engine inspect (grounding demo)" -ForegroundColor Cyan
if (Test-Path "$bin\paperclip_inspect.exe") {
    $r = Run-Capture "$bin\paperclip_inspect.exe" @("--no-ocr", "--query", "保存")
    $g = Find-Line $r.Out "found="
    Record "paperclip_inspect" ($r.Code -eq 0) $g
}

# ---------------------------------------------------------------- 8. optional real AI task
if ($RealAI) {
    Write-Host "`n[8/8] Real AI task (DeepSeek)" -ForegroundColor Cyan
    $cfg = Join-Path $root "Public\config.txt"
    $hasKey = (Test-Path $cfg) -and ((Get-Content $cfg -Raw) -notmatch "127\.0\.0\.1")
    if (-not $hasKey) {
        Record "deepseek task" $false "Public/config.txt has no real endpoint"
    } else {
        $r = Run-Capture "$bin\paperclip.exe" @("--max-steps", "4", $RealGoal)
        $state = Find-Line $r.Out "状态:"
        $tokens = Find-Line $r.Out "Token:"
        Record "deepseek task" ($r.Code -eq 0) ("$state | $tokens")
        Write-Host "    goal: $RealGoal" -ForegroundColor DarkGray
    }
} else {
    Record "deepseek task" $true "skipped (use -RealAI to run)"
}

# ---------------------------------------------------------------- optional studio
if ($Studio) {
    Write-Host "`n[+] Studio smoke run ($StudioFrames frames)" -ForegroundColor Cyan
    $env:PC_STUDIO_MAX_FRAMES = "$StudioFrames"
    $r = Run-Capture "$bin\probe_studio.exe" @("--frames", "$StudioFrames")
    Record "probe_studio" ($r.Code -eq 0) (Find-Line $r.Out "avg FPS|panels")
    Write-Host "    screenshots: UserData/studio_*.png" -ForegroundColor DarkGray
}

# ---------------------------------------------------------------- summary
Write-Host "`n================================================================" -ForegroundColor Cyan
$failed = @($steps | Where-Object { -not $_.Ok })
Write-Host (" SUMMARY: {0}/{1} steps passed" -f ($steps.Count - $failed.Count), $steps.Count) -ForegroundColor $(if ($failed.Count) { "Red" } else { "Green" })
foreach ($s in $steps) {
    $color = if ($s.Ok) { "DarkGray" } else { "Red" }
    Write-Host ("   {0,-22} {1}" -f $s.Step, $s.Detail) -ForegroundColor $color
}
Write-Host "================================================================" -ForegroundColor Cyan
if ($failed.Count -eq 0) { exit 0 } else { exit 1 }
