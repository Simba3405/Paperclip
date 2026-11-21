# paperclip/scripts/e2e.ps1
# 一条命令跑完 Paperclip 端到端验收：编译 paperclip 目标 + mock 模型服务器 + 全部 e2e 场景。
#
# 用法:
#   .\scripts\e2e.ps1                  # 编译 paperclip + 跑 tests/e2e/scenarios/*.json
#   .\scripts\e2e.ps1 -SelfTest        # 不编译，只自测 mock 服务器（不需要 paperclip.exe）
#   .\scripts\e2e.ps1 -NoBuild         # 跳过编译，直接跑场景
#   .\scripts\e2e.ps1 -Scenario tests/e2e/scenarios/error_retry_done.json
#   .\scripts\e2e.ps1 -RequireVision   # 视觉引擎不可用时截图断言记为失败
#
# 退出码: 0=全部通过; 1=有失败; 2=环境缺失(paperclip.exe 没构建出来)。
# 安全说明: 所有 Agent 运行都带 --dry-run，绝不注入真实鼠标键盘输入。

param(
    [switch]$SelfTest,
    [string[]]$Scenario = @(),
    [switch]$NoBuild,
    [switch]$RequireVision,
    [switch]$Clean,
    [switch]$Verbose,
    [int]$TimeoutSec = 240
)

$ErrorActionPreference = 'Stop'
$repo = Split-Path -Parent $PSScriptRoot
Push-Location $repo
try {
    Write-Host ""
    Write-Host "=== Paperclip e2e ===" -ForegroundColor Cyan
    Write-Host "repo: $repo"
    Write-Host "python: $((python --version 2>&1))"
    Write-Host ""

    if (-not $SelfTest -and -not $NoBuild) {
        Write-Host "[1/2] 编译 paperclip 目标 ..." -ForegroundColor Cyan
        & cmake --build build --target paperclip -j ([Environment]::ProcessorCount)
        if ($LASTEXITCODE -ne 0) {
            Write-Host ""
            Write-Host "[e2e] paperclip 构建失败（可能有其他模块还没完成）。" -ForegroundColor Yellow
            Write-Host "      框架仍可用 -SelfTest 验证；构建成功后重跑本脚本。" -ForegroundColor Yellow
        }
    } else {
        Write-Host "[1/2] 跳过编译（-SelfTest / -NoBuild）" -ForegroundColor DarkGray
    }

    Write-Host ""
    Write-Host "[2/2] 运行 e2e ..." -ForegroundColor Cyan
    $pyArgs = @("tests/e2e/run_e2e.py")
    if ($SelfTest) { $pyArgs += "--self-test" }
    foreach ($s in $Scenario) { $pyArgs += @("--scenario", $s) }
    if ($RequireVision) { $pyArgs += "--require-vision" }
    if ($Clean) { $pyArgs += "--clean-runs" }
    if ($Verbose) { $pyArgs += "--verbose" }
    $pyArgs += @("--timeout", "$TimeoutSec")

    & python @pyArgs
    $code = $LASTEXITCODE

    Write-Host ""
    Write-Host "=== e2e 结果摘要（tests/e2e/report.txt 末尾）===" -ForegroundColor Cyan
    if (Test-Path "tests/e2e/report.txt") {
        Get-Content "tests/e2e/report.txt" -Encoding utf8 | Select-Object -Last 30
    } else {
        Write-Host "（缺少 tests/e2e/report.txt）" -ForegroundColor Yellow
    }
    Write-Host ""
    if ($code -eq 0) {
        Write-Host "e2e: PASS (exit 0)" -ForegroundColor Green
    } elseif ($code -eq 2) {
        Write-Host "e2e: WAITING (exit 2) - paperclip.exe 未构建" -ForegroundColor Yellow
    } else {
        Write-Host "e2e: FAIL (exit $code)" -ForegroundColor Red
    }
    exit $code
}
finally {
    Pop-Location
}
