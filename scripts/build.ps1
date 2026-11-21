# Paperclip build script (Windows, MinGW-w64 GCC + Ninja)
# Usage:
#   .\scripts\build.ps1                 # configure (cached) + build everything
#   .\scripts\build.ps1 -Clean          # wipe build dir first
#   .\scripts\build.ps1 -Target paperclip_studio
#   .\scripts\build.ps1 -ConfigureOnly
param(
    [switch]$Clean,
    [switch]$ConfigureOnly,
    [string]$Target = "",
    [string]$BuildType = "RelWithDebInfo",
    [string]$BuildDir = "build",
    [string]$QtSdkDir = $env:PAPERCLIP_QT_SDK,
    [switch]$SkipQt
)

$ErrorActionPreference = "Continue"
$root = Split-Path -Parent (Split-Path -Parent $MyInvocation.MyCommand.Path)
Set-Location $root

$gpp = Get-Command g++ -ErrorAction SilentlyContinue
if (-not $gpp) { Write-Host "[build] ERROR: g++ not found in PATH (need MinGW-w64)" -ForegroundColor Red; exit 1 }
$ninja = Get-Command ninja -ErrorAction SilentlyContinue
$generator = if ($ninja) { "Ninja" } else { "MinGW Makefiles" }

if ($Clean -and (Test-Path $BuildDir)) {
    Write-Host "[build] removing $BuildDir" -ForegroundColor Yellow
    Remove-Item -Recurse -Force $BuildDir
}

# Always (re)configure: CMake is cheap when cached and this makes CONFIGURE_DEPENDS
# glob changes (new source files, new apps) reliable. Relying on Ninja's in-build
# "GLOB mismatch" re-run is fragile: its stderr aborts scripts that use $ErrorActionPreference=Stop.
Write-Host "[build] configuring ($generator, g++, $BuildType)" -ForegroundColor Cyan
$configureArgs = @(
    "-G", $generator,
    "-B", $BuildDir,
    "-S", ".",
    "-DCMAKE_BUILD_TYPE=$BuildType",
    "-DCMAKE_C_COMPILER=gcc",
    "-DCMAKE_CXX_COMPILER=g++"
)
if ($SkipQt -and $QtSdkDir) { Write-Host '[build] -SkipQt and -QtSdkDir are mutually exclusive'; exit 1 }
if ($SkipQt) {
    $configureArgs += '-DPC_BUILD_QT_STUDIO=OFF'
} elseif ($QtSdkDir) {
    if (!(Test-Path -LiteralPath (Join-Path $QtSdkDir 'lib/cmake/Qt6/Qt6Config.cmake') -PathType Leaf)) {
        Write-Host '[build] Invalid Qt SDK: expected lib/cmake/Qt6/Qt6Config.cmake'; exit 1
    }
    $sdk = (Resolve-Path -LiteralPath $QtSdkDir).Path
    $configureArgs += @('-DPC_BUILD_QT_STUDIO=ON', "-DQt6_ROOT=$sdk")
}
$configureOut = & cmake @configureArgs 2>&1
$configureCode = $LASTEXITCODE
if ($configureOut) { $configureOut | ForEach-Object { Write-Host $_ } }
if ($configureCode -ne 0) {
    Write-Host "[build] cmake configure FAILED" -ForegroundColor Red
    exit $configureCode
}
if ($ConfigureOnly) { Write-Host "[build] configure only"; exit 0 }

$jobs = [Math]::Max(4, [Environment]::ProcessorCount - 2)
$buildArgs = @("--build", $BuildDir, "-j", "$jobs")
if ($Target -ne "") { $buildArgs += @("--target", $Target) }

Write-Host "[build] building: cmake $($buildArgs -join ' ')" -ForegroundColor Cyan
$sw = [System.Diagnostics.Stopwatch]::StartNew()
$buildOut = & cmake @buildArgs 2>&1
$code = $LASTEXITCODE
if ($buildOut) { $buildOut | ForEach-Object { Write-Host $_ } }
$sw.Stop()
if ($code -ne 0) {
    Write-Host "[build] FAILED in $([int]$sw.Elapsed.TotalSeconds)s" -ForegroundColor Red
    exit $code
}
Write-Host "[build] OK in $([int]$sw.Elapsed.TotalSeconds)s -> $BuildDir/bin" -ForegroundColor Green
Get-ChildItem "$BuildDir/bin" -Filter *.exe -ErrorAction SilentlyContinue |
    ForEach-Object { Write-Host ("  {0,-28} {1,10:N0} bytes  {2:HH:mm:ss}" -f $_.Name, $_.Length, $_.LastWriteTime) }
