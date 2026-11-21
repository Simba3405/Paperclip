# Paperclip per-agent build helper.
#
# Why: several agents compile in parallel. Sharing one Ninja build directory
# causes build.ninja regeneration races ("failed recompaction: Permission
# denied"). Every agent therefore owns a private build directory.
#
# Usage:
#   .\scripts\abuild.ps1 -Dir platform -Target pc_platform
#   .\scripts\abuild.ps1 -Dir studio -Target probe_studio -Jobs 16
#   .\scripts\abuild.ps1 -Dir cv-a                     # default: build all it can
#
# The private build directory is `build-<Dir>` and binaries land in
# `build-<Dir>\bin`. Configure is automatic and cached.
param(
    [Parameter(Mandatory = $true)][string]$Dir,
    [string]$Target = "",
    [int]$Jobs = 8,
    [string]$BuildType = "RelWithDebInfo",
    [switch]$Reconfigure
)

$ErrorActionPreference = "Continue"
$root = Split-Path -Parent (Split-Path -Parent $MyInvocation.MyCommand.Path)
Set-Location $root

$buildDir = "build-$Dir"
if ($Reconfigure -and (Test-Path $buildDir)) { Remove-Item -Recurse -Force $buildDir }

if (-not (Test-Path "$buildDir/CMakeCache.txt")) {
    Write-Host "[abuild] configure $buildDir" -ForegroundColor Cyan
    cmake -G Ninja -B $buildDir -S . `
        "-DCMAKE_BUILD_TYPE=$BuildType" `
        -DCMAKE_C_COMPILER=gcc -DCMAKE_CXX_COMPILER=g++ 2>&1 | Select-Object -Last 3
    if ($LASTEXITCODE -ne 0) { Write-Host "[abuild] CONFIGURE FAILED" -ForegroundColor Red; exit 1 }
}

$args = @("--build", $buildDir, "-j", "$Jobs")
if ($Target -ne "") { $args += @("--target", $Target) }

cmake @args 2>&1
$code = $LASTEXITCODE
if ($code -eq 0) {
    Write-Host "[abuild] OK ($buildDir)" -ForegroundColor Green
} else {
    Write-Host "[abuild] FAILED (exit $code, $buildDir)" -ForegroundColor Red
}
exit $code
