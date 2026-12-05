# Paperclip portable distribution builder (v0.5.0: Qt 6 Widgets Studio).
#
# Produces dist\Paperclip-v0.5.0\ (or -full) that can be copied as a whole folder to any
# Windows 10/11 x64 machine. Our own exes statically link the MinGW runtime; the Qt
# release additionally ships the Qt 6 runtime DLLs/plugins staged by the SDK's
# windeployqt. Public/config.txt is ALWAYS sanitized: every real API key becomes
# sk-REPLACE_ME, and the script aborts if a real-looking key would leak.
#
# Usage:
#   .\scripts\package.ps1                 # build dist\Paperclip-v0.5.0 (Qt Studio default)
#   .\scripts\package.ps1 -Zip            # + dist\Paperclip-v0.5.0-<yyyyMMdd-HHmm>.zip
#   .\scripts\package.ps1 -SkipProbes     # do not copy probe_*.exe
#   .\scripts\package.ps1 -BundleModels   # build dist\Paperclip-v0.5.0-full: also bundles
#                                         #   local_ai\{bin,models} (Qwen2.5-VL-3B, ~3.2GB)
#                                         #   so users never download anything; zip is off by
#                                         #   default (pass -Zip explicitly if really needed).
#   .\scripts\package.ps1 -BuildDir build
#
# Qt runtime staging:
#   windeployqt is auto-detected from <BuildDir>\CMakeCache.txt. Override with
#     -QtSdkDir "<path-to>\Qt\6.8.3\mingw_64"
#     -WindeployQt "<path-to>\Qt\6.8.3\mingw_64\bin\windeployqt.exe"
#   -SkipQt            package the legacy ImGui Studio only (paperclip_studio.exe)
#   -WithLegacyStudio  also ship the legacy ImGui Studio exe (opt-in; the default
#                      release is Qt Studio only once feature parity is reached)
#
# Run .\scripts\build.ps1 first (this script only packages existing binaries).
param(
    [string]$BuildDir = "build",
    [string]$DistRoot = "dist",
    [string]$Name = "Paperclip-v0.5.0",
    [switch]$Zip,
    [switch]$SkipProbes,
    [switch]$BundleModels,
    [string]$QtSdkDir = "",
    [string]$WindeployQt = "",
    [switch]$SkipQt,
    [switch]$WithLegacyStudio
)

# Bundled package gets its own folder name (dist\Paperclip-v2-full) unless the
# caller passed -Name explicitly.
if ($BundleModels -and $Name -eq "Paperclip-v0.5.0") { $Name = "Paperclip-v0.5.0-full" }

$ErrorActionPreference = "Stop"
$root = Split-Path -Parent (Split-Path -Parent $MyInvocation.MyCommand.Path)
Set-Location $root
$binDir = $BuildDir
if (-not [System.IO.Path]::IsPathRooted($binDir)) { $binDir = Join-Path $root $binDir }
$binDir = Join-Path $binDir "bin"
$buildDirPath = Split-Path -Parent $binDir
$distBase = Join-Path $root $DistRoot
$finalDist = Join-Path $distBase $Name
# Build into a temp staging dir and atomically rename to the final name at the very
# end. A 3.2GB package takes a while to write; without this, someone copying
# dist\Paperclip-v2-full mid-build gets a half-written folder. Stale staging dirs
# from killed runs are removed on the next start.
$stagingName = ".staging-" + $Name + "-" + ([guid]::NewGuid().ToString("N").Substring(0, 8))
$dist = Join-Path $distBase $stagingName
$utf8NoBom = New-Object System.Text.UTF8Encoding($false)

function Write-Step([string]$msg) { Write-Host ("[package] " + $msg) -ForegroundColor Cyan }
function Fail([string]$msg) { Write-Host ("[package] ERROR: " + $msg) -ForegroundColor Red; exit 1 }

if (-not (Test-Path -LiteralPath $binDir)) { Fail ("build output not found: " + $binDir + " (run .\scripts\build.ps1 first)") }
if (-not (Get-Command objdump -ErrorAction SilentlyContinue)) { Fail "objdump not found in PATH (need MinGW-w64 bin)" }

# ---------------------------------------------------------------- binaries
# v0.5.0 default: the Qt Studio is the shipped frontend. The legacy ImGui Studio
# (~132MB) is an explicit opt-in while feature parity is being reached.
$qtExeName = "paperclip_qt_studio.exe"
$legacyStudioExe = "paperclip_studio.exe"
$hasQtStudio = Test-Path -LiteralPath (Join-Path $binDir $qtExeName)
$hasLegacyStudio = Test-Path -LiteralPath (Join-Path $binDir $legacyStudioExe)

if ($SkipQt) {
    if (-not $hasLegacyStudio) {
        Fail ("-SkipQt needs " + $legacyStudioExe + " in " + $binDir + " (build with PC_BUILD_STUDIO=ON)")
    }
    $includeLegacyStudio = $true
    Write-Step "Qt deployment skipped (-SkipQt): packaging the legacy ImGui Studio only"
} else {
    if (-not $hasQtStudio) {
        Fail ("missing " + $qtExeName + " in " + $binDir + " -- configure with -DPC_BUILD_QT_STUDIO=ON and -DCMAKE_PREFIX_PATH=<Qt 6 mingw_64>, or pass -SkipQt for a legacy-only package")
    }
    $includeLegacyStudio = $false
    if ($WithLegacyStudio) {
        if (-not $hasLegacyStudio) {
            Fail ("-WithLegacyStudio needs " + $legacyStudioExe + " in " + $binDir + " (build with PC_BUILD_STUDIO=ON)")
        }
        $includeLegacyStudio = $true
    } elseif ($hasLegacyStudio) {
        Write-Step ("Qt-only release: legacy " + $legacyStudioExe + " found in build but not shipped (pass -WithLegacyStudio to include it)")
    }
}

$shipExes = New-Object System.Collections.Generic.List[string]
foreach ($exe in @("paperclip.exe", "paperclip_inspect.exe", "paperclip_doctor.exe", "paperclip_uitarget.exe")) {
    $shipExes.Add($exe)
}
if (-not $SkipQt) { $shipExes.Add($qtExeName) }
if ($includeLegacyStudio) { $shipExes.Add($legacyStudioExe) }
foreach ($exe in $shipExes) {
    if (-not (Test-Path -LiteralPath (Join-Path $binDir $exe))) {
        Fail ("missing " + $exe + " in " + $binDir + " (run .\scripts\build.ps1)")
    }
}

Write-Step ("staging " + $dist + "  (final: " + $finalDist + ")")
if (Test-Path -LiteralPath $distBase) {
    Get-ChildItem -LiteralPath $distBase -Directory -Filter ".staging-*" -ErrorAction SilentlyContinue | ForEach-Object {
        Write-Step ("removing stale staging dir " + $_.Name)
        Remove-Item -LiteralPath $_.FullName -Recurse -Force
    }
}
New-Item -ItemType Directory -Path $dist -Force | Out-Null
New-Item -ItemType Directory -Path (Join-Path $dist "Public") | Out-Null
New-Item -ItemType Directory -Path (Join-Path $dist "UserData") | Out-Null
New-Item -ItemType File -Path (Join-Path $dist "UserData\.gitkeep") | Out-Null

$manifest = New-Object System.Collections.Generic.List[object]
foreach ($exe in $shipExes) {
    $src = Join-Path $binDir $exe
    Copy-Item -LiteralPath $src -Destination (Join-Path $dist $exe) -Force
    $manifest.Add([pscustomobject]@{ name = $exe; size = (Get-Item -LiteralPath $src).Length; kind = "app" })
    Write-Step ("copied " + $exe)
}
if (-not $SkipProbes) {
    $probes = @(Get-ChildItem -LiteralPath $binDir -Filter "probe_*.exe")
    foreach ($p in $probes) {
        Copy-Item -LiteralPath $p.FullName -Destination (Join-Path $dist $p.Name) -Force
        $manifest.Add([pscustomobject]@{ name = $p.Name; size = $p.Length; kind = "probe" })
    }
    Write-Step ("copied " + $probes.Count + " probe exe(s)")
}

# ------------------------------------------------------ Qt 6 runtime (windeployqt)
# Stage Qt DLLs + plugins (platforms/styles/imageformats/...) next to the exe.
# Qt ships prebuilt MinGW binaries, so its DLLs import the MinGW compiler runtime;
# windeployqt copies those too. Our own exes keep their static runtime.
$qtDeployed = $false
$qtVersion = ""
$qtBinDir = ""
$windeployqtPath = ""
$qtPluginDirs = @()
$qtCompilerRuntime = @("libgcc_s_seh-1.dll", "libstdc++-6.dll", "libwinpthread-1.dll")
if (-not $SkipQt) {
    function Resolve-WindeployQt([string]$CacheBuildDir, [string]$SdkDir) {
        $candidates = New-Object System.Collections.Generic.List[string]
        if ($SdkDir) {
            $candidates.Add((Join-Path $SdkDir "bin\windeployqt.exe"))
            $candidates.Add((Join-Path $SdkDir "windeployqt.exe"))
        }
        $cache = Join-Path $CacheBuildDir "CMakeCache.txt"
        if (Test-Path -LiteralPath $cache) {
            foreach ($line in [System.IO.File]::ReadAllLines($cache)) {
                if ($line -match '^WINDEPLOYQT_EXECUTABLE:FILEPATH=(.+)$') {
                    $candidates.Add($Matches[1].Trim())
                } elseif ($line -match '^CMAKE_PREFIX_PATH:UNINITIALIZED=(.+)$') {
                    foreach ($entry in ($Matches[1] -split ';')) {
                        if ($entry.Trim()) { $candidates.Add((Join-Path $entry.Trim() "bin\windeployqt.exe")) }
                    }
                }
            }
        }
        if ($env:QTDIR) { $candidates.Add((Join-Path $env:QTDIR "bin\windeployqt.exe")) }
        $onPath = Get-Command "windeployqt.exe" -ErrorAction SilentlyContinue
        if ($onPath) { $candidates.Add($onPath.Source) }
        foreach ($candidate in $candidates) {
            if ($candidate -and (Test-Path -LiteralPath $candidate)) { return (Resolve-Path -LiteralPath $candidate).Path }
        }
        return $null
    }

    Write-Step ("staging Qt 6 runtime with windeployqt for " + $qtExeName)
    if ($WindeployQt) {
        if (-not (Test-Path -LiteralPath $WindeployQt)) { Fail ("-WindeployQt file not found: " + $WindeployQt) }
        $windeployqtPath = (Resolve-Path -LiteralPath $WindeployQt).Path
    } else {
        $windeployqtPath = Resolve-WindeployQt -CacheBuildDir $buildDirPath -SdkDir $QtSdkDir
    }
    if (-not $windeployqtPath) {
        Fail ("windeployqt.exe not found. Pass -QtSdkDir <Qt\6.x\mingw_64> or -WindeployQt <path>, or configure the build with CMAKE_PREFIX_PATH so CMakeCache.txt records WINDEPLOYQT_EXECUTABLE. Use -SkipQt for a legacy-only package.")
    }
    $qtBinDir = Split-Path -Parent $windeployqtPath
    $qtExeInDist = Join-Path $dist $qtExeName
    $deployArgs = @("--release", "--no-translations", "--no-system-d3d-compiler", "--no-opengl-sw", "--dir", $dist, $qtExeInDist)
    $deployCode = 1
    $deployLog = @()
    $savedEap = $ErrorActionPreference
    try {
        $ErrorActionPreference = "Continue"
        $deployLog = @(& $windeployqtPath @deployArgs 2>&1)
        $deployCode = $LASTEXITCODE
        $versionLog = @(& $windeployqtPath --version 2>&1)
        foreach ($line in $versionLog) {
            if (($line.ToString()) -match '(\d+\.\d+\.\d+)') { $qtVersion = $Matches[1]; break }
        }
    } catch {
        $deployLog = @($_.Exception.Message)
    } finally {
        $ErrorActionPreference = $savedEap
    }
    if ($deployCode -ne 0) {
        $tail = ($deployLog | Select-Object -Last 12 | ForEach-Object { $_.ToString() }) -join "`r`n"
        Fail ("windeployqt failed (exit " + $deployCode + "):`r`n" + $tail)
    }
    foreach ($line in $deployLog) { Write-Step ("  [windeployqt] " + $line.ToString()) }

    # A Qt Widgets app cannot start without the platform plugin.
    $qtRequiredFiles = @("Qt6Core.dll", "Qt6Gui.dll", "Qt6Widgets.dll", "platforms\qwindows.dll")
    $missingQt = @()
    foreach ($rel in $qtRequiredFiles) {
        if (-not (Test-Path -LiteralPath (Join-Path $dist $rel))) { $missingQt += $rel }
    }
    if ($missingQt.Count -gt 0) {
        Fail ("windeployqt did not stage required Qt files: " + ($missingQt -join ", ") + " (does windeployqt match the Qt used to build " + $qtExeName + "?)")
    }

    # Qt is prebuilt with MinGW and needs the compiler runtime DLLs; ensure they are
    # shipped even if windeployqt could not find them on this machine's PATH.
    $mingwBin = ""
    $gppCmd = Get-Command "g++.exe" -ErrorAction SilentlyContinue
    if ($gppCmd) { $mingwBin = Split-Path -Parent $gppCmd.Source }
    foreach ($runtimeDll in $qtCompilerRuntime) {
        $dst = Join-Path $dist $runtimeDll
        if (Test-Path -LiteralPath $dst) { continue }
        $src = Join-Path $binDir $runtimeDll
        if (-not (Test-Path -LiteralPath $src) -and $mingwBin) { $src = Join-Path $mingwBin $runtimeDll }
        if (Test-Path -LiteralPath $src) {
            Copy-Item -LiteralPath $src -Destination $dst -Force
            Write-Step ("staged Qt compiler runtime: " + $runtimeDll)
        }
    }
    $missingRuntime = @($qtCompilerRuntime | Where-Object { -not (Test-Path -LiteralPath (Join-Path $dist $_)) })
    if ($missingRuntime.Count -gt 0) {
        Fail ("Qt needs the MinGW compiler runtime DLL(s) " + ($missingRuntime -join ", ") + " but they were not found (windeployqt could not copy them; also not in build\bin or MinGW bin)")
    }

    $qtPluginDirs = @(Get-ChildItem -LiteralPath $dist -Directory |
        Where-Object { $_.Name -in @("platforms", "styles", "imageformats", "tls", "networkinformation", "generic") } |
        ForEach-Object { $_.Name })
    $pluginCount = @(Get-ChildItem -LiteralPath $dist -Recurse -File -Filter "*.dll" |
        Where-Object { $_.DirectoryName -ne $dist }).Count
    $qtVersionLabel = if ($qtVersion) { $qtVersion } else { "6.x" }
    Write-Step ("Qt " + $qtVersionLabel + " runtime staged: " + ($qtRequiredFiles -join ", ") + "; plugin dirs: " + ($qtPluginDirs -join ", ") + " (" + $pluginCount + " plugin DLLs); windeployqt=" + $windeployqtPath)
    if (-not ($qtPluginDirs -contains "styles")) {
        Write-Host "[package] WARN: no Qt styles plugin staged; widgets fall back to the built-in Fusion style" -ForegroundColor Yellow
    }
    if (-not ($qtPluginDirs -contains "imageformats")) {
        Write-Host "[package] WARN: no Qt imageformats plugins staged; PNG/JPEG icons may not load" -ForegroundColor Yellow
    }
    $qtDeployed = $true
}

# ---------------------------------------------------------- config template
function Protect-ConfigText([string]$Text) {
    $lines = $Text -split "`r?`n"
    $out = New-Object System.Collections.Generic.List[string]
    foreach ($line in $lines) {
        $trimmed = $line.Trim()
        if ($trimmed -match '^(vision|text)\s+') {
            $parts = @($trimmed -split '\s+')
            if ($parts.Count -ge 5) {
                # Keep `no-key` intact: local llama.cpp models need no API key,
                # only real cloud keys must be replaced with the template value.
                if ($parts[3] -notmatch '^(?i:no-key|nokey|none|local)$') { $parts[3] = "sk-REPLACE_ME" }
            } elseif ($parts.Count -eq 4) {
                if ($parts[2] -notmatch '^(?i:no-key|nokey|none|local)$') { $parts[2] = "sk-REPLACE_ME" }
            } else {
                for ($i = 1; $i -lt $parts.Count; $i++) {
                    if ($parts[$i] -match '^sk-') { $parts[$i] = "sk-REPLACE_ME" }
                }
            }
            $out.Add(($parts -join "  "))
        } else {
            # comments / options: redact any key-looking token anywhere
            $out.Add(($line -replace 'sk-[^\s]+', 'sk-REPLACE_ME'))
        }
    }
    return ($out -join "`r`n")
}

$configSource = Join-Path $root "Public\config.txt"
if (-not (Test-Path -LiteralPath $configSource)) {
    $configSource = Join-Path $root "Public\config.txt.example"
}
if (-not (Test-Path -LiteralPath $configSource)) { Fail "no Public/config.txt or config.txt.example to build a template from" }

$headerPath = Join-Path $PSScriptRoot "templates\config_header.txt"
$header = ""
if (Test-Path -LiteralPath $headerPath) {
    $header = [System.IO.File]::ReadAllText($headerPath, [System.Text.Encoding]::UTF8)
}
$rawConfig = [System.IO.File]::ReadAllText($configSource, [System.Text.Encoding]::UTF8)
$cleanConfig = Protect-ConfigText $rawConfig

# Hard safety gate: never ship a real-looking API key.
$secretPattern = 'sk-(?!REPLACE_ME)[A-Za-z0-9._\-]{12,}'
if ($cleanConfig -match $secretPattern) {
    Fail "sanitize failed: a real-looking API key is still present in Public/config.txt"
}
if ($rawConfig -match 'sk-(?!REPLACE_ME)[A-Za-z0-9._\-]{12,}' -and
    -not ($cleanConfig -match 'sk-REPLACE_ME')) {
    Fail "sanitize failed: source contained a key but template has no placeholder"
}
$finalConfig = $header.TrimEnd() + "`r`n`r`n" + $cleanConfig.TrimEnd() + "`r`n"
$configOut = Join-Path $dist "Public\config.txt"
[System.IO.File]::WriteAllText($configOut, $finalConfig, $utf8NoBom)
$manifest.Add([pscustomobject]@{ name = "Public\config.txt"; size = (Get-Item -LiteralPath $configOut).Length; kind = "config" })
Write-Step "wrote sanitized Public/config.txt (keys replaced with sk-REPLACE_ME)"

if ($BundleModels) {
    # CPU 上 1280 宽截图视觉编码 ~26s/次；内置包默认调低到 800（~5-7s/次）。
    $cfgText = [System.IO.File]::ReadAllText($configOut, [System.Text.Encoding]::UTF8)
    if ($cfgText -match '(?m)^[ \t]*option[ \t]+vlm_max_width[ \t]+\d+') {
        $cfgText = [regex]::Replace($cfgText, '(?m)^([ \t]*option[ \t]+vlm_max_width[ \t]+)\d+', '${1}800')
        [System.IO.File]::WriteAllText($configOut, $cfgText, $utf8NoBom)
        Write-Step "bundled config: option vlm_max_width 800 (keeps CPU <vlm> latency ~5-7s)"
    } else {
        Write-Step "WARN: bundled config has no option vlm_max_width; leaving as-is"
    }
}

$exampleSource = Join-Path $root "Public\config.txt.example"
if (Test-Path -LiteralPath $exampleSource) {
    $exampleText = [System.IO.File]::ReadAllText($exampleSource, [System.Text.Encoding]::UTF8)
    $exampleText = $exampleText -replace 'sk-[^\s]+', 'sk-REPLACE_ME'
    $exampleOut = Join-Path $dist "Public\config.txt.example"
    [System.IO.File]::WriteAllText($exampleOut, $exampleText, $utf8NoBom)
}
$brokerSrc = Join-Path $root "Public\broker"
if (Test-Path -LiteralPath $brokerSrc) {
    Copy-Item -LiteralPath $brokerSrc -Destination (Join-Path $dist "Public\broker") -Recurse -Force
    Write-Step "copied Public\broker (OCR fallback worker)"
}

# Validate that offline local/hybrid routing survived sanitization: local models
# use `no-key` and do not need any cloud key, so the block must stay usable.
$distConfigText = [System.IO.File]::ReadAllText($configOut, [System.Text.Encoding]::UTF8)
$hasHybridBlock = $distConfigText -match '(?m)^\s*# === HYBRID'
$hasLocalBlock = $distConfigText -match '(?m)^\s*# === LOCAL MODELS'
if (($distConfigText -match 'route\s+vision\s+local-vl') -and ($distConfigText -match 'no-key')) {
    $modeLabel = if ($hasHybridBlock -and -not $hasLocalBlock) { 'hybrid (local vision + cloud language)' }
    elseif ($hasLocalBlock) { 'full-local' }
    else { 'local vision route' }
    Write-Step ("dist config keeps {0} routing block (route vision local-vl + no-key)" -f $modeLabel)
} else {
    Write-Host "[package] WARN: dist Public\config.txt has no local vision routing (route vision local-vl / no-key); hybrid users run scripts\local_model.ps1 -Action config -Mode hybrid" -ForegroundColor Yellow
}
if ($hasHybridBlock -and ($distConfigText -match '(?m)^\s*route\s+chat\s+local-text')) {
    Write-Host "[package] WARN: dist config has a HYBRID block but also route chat local-text (hybrid should keep language on cloud)" -ForegroundColor Yellow
}
if ($distConfigText -notmatch 'no-key') {
    Write-Host "[package] WARN: dist Public\config.txt has no local 'no-key' model lines (local/hybrid mode needs scripts\local_model.ps1 -Action config)" -ForegroundColor Yellow
}

# ---- local model manager + local-AI docs (portable offline mode) ----
$distScripts = Join-Path $dist "scripts"
New-Item -ItemType Directory -Path $distScripts -Force | Out-Null
$localModelScript = Join-Path $root "scripts\local_model.ps1"
if (Test-Path -LiteralPath $localModelScript) {
    Copy-Item -LiteralPath $localModelScript -Destination (Join-Path $distScripts "local_model.ps1") -Force
    Write-Step "copied scripts\local_model.ps1 (local model manager)"
} else {
    Write-Host "[package] WARN: scripts\local_model.ps1 not found, portable package has no local-model manager" -ForegroundColor Yellow
}
$distDocs = Join-Path $dist "docs"
New-Item -ItemType Directory -Path $distDocs -Force | Out-Null
$docFiles = @(Get-ChildItem -LiteralPath (Join-Path $root "docs") -Filter "*.md" -File |
    Sort-Object Name | Select-Object -ExpandProperty Name)
$copiedDocs = @()
foreach ($doc in $docFiles) {
    $docSrc = Join-Path $root ("docs\" + $doc)
    if (Test-Path -LiteralPath $docSrc) {
        Copy-Item -LiteralPath $docSrc -Destination (Join-Path $distDocs $doc) -Force
        $copiedDocs += $doc
    }
}
Write-Step ("copied docs: " + ($copiedDocs -join ", "))

# ---- repo-level release documents (bilingual README, licence, notices) ----
# The README images point at assets\branding\ which is copied further below, so the
# Markdown renders straight from the portable folder; the links into docs\ resolve
# because every docs\*.md above ships with it.
$rootDocFiles = @("README.md", "README.en.md", "LICENSE", "THIRD_PARTY_NOTICES.md", "CONTRIBUTING.md")
$copiedRootDocs = @()
foreach ($doc in $rootDocFiles) {
    $docSrc = Join-Path $root $doc
    if (Test-Path -LiteralPath $docSrc) {
        Copy-Item -LiteralPath $docSrc -Destination (Join-Path $dist $doc) -Force
        $copiedRootDocs += $doc
        $manifest.Add([pscustomobject]@{ name = $doc; size = (Get-Item -LiteralPath $docSrc).Length; kind = "doc" })
    } else {
        Write-Host ("[package] WARN: " + $doc + " missing, release folder is incomplete") -ForegroundColor Yellow
    }
}
Write-Step ("copied release documents: " + ($copiedRootDocs -join ", "))

# ---- plugins (optional): copy repo\plugins if present; always ship plugins\ with a
#      README placeholder so users can drop .pcplugin directories in later.
$pluginsSrc = Join-Path $root "plugins"
$distPlugins = Join-Path $dist "plugins"
New-Item -ItemType Directory -Path $distPlugins -Force | Out-Null
foreach ($plugin in @('download', 'vscode', 'devtools')) {
    $pluginSrc = Join-Path $pluginsSrc $plugin
    if (Test-Path -LiteralPath $pluginSrc -PathType Container) {
        Copy-Item -LiteralPath $pluginSrc -Destination $distPlugins -Recurse -Force
    }
}
$pluginFiles = @(Get-ChildItem -LiteralPath $distPlugins -Recurse -File -ErrorAction SilentlyContinue)
if ($pluginFiles.Count -eq 0) {
    $pluginReadme = @(
        "plugins\ 目录（可选）",
        "=====================",
        "",
        "把 Paperclip 插件（.pcplugin 解压后的目录，或包含 plugin.json/pcplugin.json 的目录）",
        "放到本目录下，程序启动时会自动扫描加载；没有插件不影响正常使用。",
        "",
        "插件目录结构示例：",
        "  plugins\\my-plugin\\",
        "    pcplugin.json      （插件清单：name/version/entry 等）",
        "    ...",
        "",
        "内置本地视觉模型（local_ai\）不属于插件，请勿混放。"
    ) -join "`r`n"
    [System.IO.File]::WriteAllText((Join-Path $distPlugins "README.txt"), $pluginReadme + "`r`n", $utf8NoBom)
    $pluginFiles = @(Get-ChildItem -LiteralPath $distPlugins -Recurse -File)
    Write-Step "bundled plugins: placeholder README.txt (repo\plugins not found / empty)"
} else {
    Write-Step ("bundled plugins: " + $pluginFiles.Count + " files from repo\plugins")
}

# ------------------------------------------------------- readme + launchers
# Both runtime notes ship: the Chinese one is the primary, the English one is what
# users who do not read Chinese open first. Names are explicit rather than globbed
# so adding another language cannot silently replace this one.
$readmeTemplates = @("README-运行说明.txt", "README-EN.txt")
foreach ($readmeName in $readmeTemplates) {
    $readmeSrc = Join-Path $PSScriptRoot ("templates\" + $readmeName)
    if (-not (Test-Path -LiteralPath $readmeSrc)) {
        Fail ("scripts\templates missing: " + $readmeName)
    }
    $readmeOut = Join-Path $dist $readmeName
    Copy-Item -LiteralPath $readmeSrc -Destination $readmeOut -Force
    $manifest.Add([pscustomobject]@{ name = $readmeName; size = (Get-Item -LiteralPath $readmeOut).Length; kind = "doc" })
    Write-Step ("wrote " + $readmeName)
}

# ---- branding assets (logo for window/top bar; icon already embedded in exes) ----
$brandSrc = Join-Path $root "assets\branding"
if (Test-Path -LiteralPath $brandSrc) {
    $brandDst = Join-Path $dist "assets\branding"
    New-Item -ItemType Directory -Path $brandDst -Force | Out-Null
    foreach ($f in @("logo.png", "logo_256.png", "logo.ico", "logo_1024.png")) {
        $src = Join-Path $brandSrc $f
        if (Test-Path -LiteralPath $src) { Copy-Item -LiteralPath $src -Destination (Join-Path $brandDst $f) -Force }
    }
    Write-Step "copied branding assets (assets\branding)"
}

function Write-Launcher([string]$FileName, [string[]]$Lines) {
    $text = ($Lines -join "`r`n") + "`r`n"
    [System.IO.File]::WriteAllText((Join-Path $dist $FileName), $text, [System.Text.Encoding]::ASCII)
    $manifest.Add([pscustomobject]@{ name = $FileName; size = $text.Length; kind = "launcher" })
}
Write-Launcher "run_cli.bat" @(
    '@echo off',
    'chcp 65001 >nul',
    'cd /d "%~dp0"',
    'set "PS=%SystemRoot%\System32\WindowsPowerShell\v1.0\powershell.exe"',
    'rem --- bundled local vision (Qwen2.5-VL-3B): auto-start on 8081 if not listening ---',
    'if exist "%~dp0local_ai\bin\llama-server.exe" if exist "%~dp0scripts\local_model.ps1" (',
    '  curl.exe -s -o nul --max-time 2 "http://127.0.0.1:8081/v1/models" >nul 2>&1',
    '  if errorlevel 1 (',
    '    echo Starting bundled local vision model ^(Qwen2.5-VL-3B, port 8081^)...',
    '    "%PS%" -NoProfile -ExecutionPolicy Bypass -File "%~dp0scripts\local_model.ps1" -Action start -Mode hybrid',
    '    if errorlevel 1 echo [WARN] local vision service failed to start; ^<vlm^> will fall back to local CV/OCR.',
    '  )',
    ')',
    'echo === Paperclip CLI self test (offline) ===',
    'paperclip.exe --selftest',
    'if errorlevel 1 (',
    '  echo [WARN] selftest failed. Run run_doctor.bat to diagnose.',
    '  pause',
    '  exit /b 1',
    ')',
    'if "%~1"=="" (',
    '  echo.',
    '  echo === Interactive CLI ^(type exit to quit^) ===',
    '  paperclip.exe',
    ') else (',
    '  paperclip.exe %*',
    ')',
    'pause'
)
Write-Launcher "run_studio.bat" @(
    '@echo off',
    'chcp 65001 >nul',
    'cd /d "%~dp0"',
    'set "PS=%SystemRoot%\System32\WindowsPowerShell\v1.0\powershell.exe"',
    'rem --- bundled local vision (Qwen2.5-VL-3B): auto-start on 8081 if not listening ---',
    'if exist "%~dp0local_ai\bin\llama-server.exe" if exist "%~dp0scripts\local_model.ps1" (',
    '  curl.exe -s -o nul --max-time 2 "http://127.0.0.1:8081/v1/models" >nul 2>&1',
    '  if errorlevel 1 (',
    '    echo Starting bundled local vision model ^(Qwen2.5-VL-3B, port 8081^)...',
    '    "%PS%" -NoProfile -ExecutionPolicy Bypass -File "%~dp0scripts\local_model.ps1" -Action start -Mode hybrid',
    '  )',
    ')',
    'if exist "%~dp0paperclip_qt_studio.exe" (',
    '  paperclip_qt_studio.exe %*',
    ') else (',
    '  echo [WARN] paperclip_qt_studio.exe not found; falling back to legacy paperclip_studio.exe',
    '  paperclip_studio.exe %*',
    ')'
)
if ($includeLegacyStudio) {
    Write-Launcher "run_studio_legacy.bat" @(
        '@echo off',
        'chcp 65001 >nul',
        'cd /d "%~dp0"',
        'set "PS=%SystemRoot%\System32\WindowsPowerShell\v1.0\powershell.exe"',
        'rem --- legacy ImGui Studio (shipped only with -WithLegacyStudio) ---',
        'if exist "%~dp0local_ai\bin\llama-server.exe" if exist "%~dp0scripts\local_model.ps1" (',
        '  curl.exe -s -o nul --max-time 2 "http://127.0.0.1:8081/v1/models" >nul 2>&1',
        '  if errorlevel 1 (',
        '    echo Starting bundled local vision model ^(Qwen2.5-VL-3B, port 8081^)...',
        '    "%PS%" -NoProfile -ExecutionPolicy Bypass -File "%~dp0scripts\local_model.ps1" -Action start -Mode hybrid',
        '  )',
        ')',
        'paperclip_studio.exe %*'
    )
}
Write-Launcher "run_doctor.bat" @(
    '@echo off',
    'chcp 65001 >nul',
    'cd /d "%~dp0"',
    'paperclip_doctor.exe %*',
    'pause'
)
Write-Launcher "download_models.bat" @(
    '@echo off',
    'chcp 65001 >nul',
    'cd /d "%~dp0"',
    'set "PS=%SystemRoot%\System32\WindowsPowerShell\v1.0\powershell.exe"',
    'echo === 本地视觉模型：档位 / 下载 / 启动 ===',
    'echo 完整版（-full）已内置 Qwen2.5-VL-3B，无需下载；标准版可在此下载。',
    'echo 可用档位: tiny / balanced / vl3b / vl7b / minicpm',
    'echo.',
    '"%PS%" -NoProfile -ExecutionPolicy Bypass -File "%~dp0scripts\local_model.ps1" -Action list-models',
    'echo.',
    'echo 下载示例: download_models.bat vl7b   （等价 local_model.ps1 -Action download-models -ModelSet vl7b）',
    'if not "%~1"=="" (',
    '  "%PS%" -NoProfile -ExecutionPolicy Bypass -File "%~dp0scripts\local_model.ps1" -Action download-models -ModelSet %~1',
    ')',
    'echo.',
    'echo 启动: run_studio.bat / run_cli.bat（会自动启动已下载的内置档位）',
    'pause'
)
$launcherDesc = if ($SkipQt) { "legacy run_studio.bat" } elseif ($includeLegacyStudio) { "run_studio.bat (Qt default) + run_studio_legacy.bat" } else { "run_studio.bat (Qt default)" }
Write-Step ("wrote run_cli.bat / " + $launcherDesc + " / run_doctor.bat / download_models.bat (auto-start bundled vision on 8081)")
if (-not $SkipQt) {
    $studioLauncher = [System.IO.File]::ReadAllText((Join-Path $dist "run_studio.bat"))
    if ($studioLauncher -notmatch 'paperclip_qt_studio') {
        Fail "run_studio.bat does not launch the Qt Studio (paperclip_qt_studio.exe)"
    }
}
if ($includeLegacyStudio) {
    if (-not (Test-Path -LiteralPath (Join-Path $dist "run_studio_legacy.bat"))) {
        Fail "run_studio_legacy.bat was not written for the -WithLegacyStudio package"
    }
}

# ----------------------------------------------------- dependency collection
# Scan every shipped PE (exe + dll) with objdump, copy every non-system import
# next to the binaries. The white-list is exactly what we expect to ship
# (libcurl-x64.dll); anything else must be found and staged or packaging fails.
$systemDir = Join-Path $env:WINDIR "System32"
$allowShipped = @("libcurl-x64.dll")
$dllSourceDirs = @(
    $binDir,
    (Join-Path $root "third_party\curl\lib")
)
if ($qtDeployed -and $qtBinDir) { $dllSourceDirs += $qtBinDir }

function Get-PeDllImports([string]$Path) {
    $output = & objdump -p $Path 2>$null
    if ($LASTEXITCODE -ne 0) { throw ("objdump failed: " + $Path) }
    $names = New-Object System.Collections.Generic.List[string]
    foreach ($line in $output) {
        if ($line -match 'DLL Name:\s*(\S+)') { $names.Add($matches[1]) }
    }
    return $names
}
function Test-SystemDll([string]$DllName) {
    if ($DllName -match '^(api-ms-win-|ext-ms-win-)') { return $true }
    if (Test-Path -LiteralPath (Join-Path $systemDir $DllName)) { return $true }
    return $false
}

$stagedDlls = New-Object System.Collections.Generic.List[string]
for ($round = 0; $round -lt 8; $round++) {
    $pes = @()
    $pes += @(Get-ChildItem -LiteralPath $dist -Filter "*.exe" | ForEach-Object { $_.FullName })
    $pes += @(Get-ChildItem -LiteralPath $dist -Filter "*.dll" | ForEach-Object { $_.FullName })
    $needed = @{}
    foreach ($pe in $pes) {
        foreach ($dllName in (Get-PeDllImports $pe)) {
            if (Test-SystemDll $dllName) { continue }
            $needed[$dllName] = $true
        }
    }
    $added = 0
    $missing = @()
    foreach ($dllName in @($needed.Keys)) {
        if (Test-Path -LiteralPath (Join-Path $dist $dllName)) { continue }
        $source = $null
        foreach ($dir in $dllSourceDirs) {
            $candidate = Join-Path $dir $dllName
            if (Test-Path -LiteralPath $candidate) { $source = $candidate; break }
        }
        if ($source) {
            Copy-Item -LiteralPath $source -Destination (Join-Path $dist $dllName) -Force
            $manifest.Add([pscustomobject]@{ name = $dllName; size = (Get-Item -LiteralPath $source).Length; kind = "dll" })
            $stagedDlls.Add($dllName)
            $added++
        } else {
            $missing += $dllName
        }
    }
    if ($missing.Count -gt 0) { Fail ("cannot find non-system dependency DLL(s): " + ($missing -join ", ")) }
    if ($added -eq 0) { break }
}
if (-not (Test-Path -LiteralPath (Join-Path $dist "libcurl-x64.dll"))) {
    Fail "libcurl-x64.dll was not staged (is it present in build\bin or third_party\curl\lib?)"
}
Write-Step ("staged non-system DLL(s): " + ($stagedDlls -join ", "))

# ------------------------------------------------- bundled local AI (optional)
# -BundleModels copies llama.cpp runtime + Qwen2.5-VL-3B vision model into
# dist\Paperclip-v2-full\local_ai so the portable package works with ZERO downloads.
# (smolvlm2 / qwen1.5b are intentionally NOT bundled to save ~1.6GB.)
if ($BundleModels) {
    Write-Step "bundling local AI (llama.cpp runtime + Qwen2.5-VL-3B) - copying ~3.2GB..."

    $localAiSrc = $null
    $aiCandidates = @()
    if ($env:PAPERCLIP_LOCAL_AI_DIR) { $aiCandidates += $env:PAPERCLIP_LOCAL_AI_DIR }
    $aiCandidates += [System.IO.Path]::GetFullPath((Join-Path $root "..\local_ai"))
    $aiCandidates += [System.IO.Path]::GetFullPath((Join-Path $root "local_ai"))
    foreach ($candidate in $aiCandidates) {
        if ($candidate -and (Test-Path -LiteralPath (Join-Path $candidate "bin\llama-server.exe"))) {
            $localAiSrc = $candidate
            break
        }
    }
    if (-not $localAiSrc) {
        Fail "-BundleModels: local_ai\bin\llama-server.exe not found (set PAPERCLIP_LOCAL_AI_DIR or keep repo\..\local_ai)"
    }
    Write-Step ("local AI source: " + $localAiSrc)

    $bundleRoot = Join-Path $dist "local_ai"
    $bundleBin = Join-Path $bundleRoot "bin"
    $bundleModelsDir = Join-Path $bundleRoot "models"
    New-Item -ItemType Directory -Path $bundleBin, $bundleModelsDir -Force | Out-Null

    # 1) llama.cpp runtime: llama-server.exe + every DLL (skip other dev CLIs ~15MB)
    $srcBin = Join-Path $localAiSrc "bin"
    # 直接复制整个 bin 目录最稳：llama-server.exe 依赖同目录的 llama*.dll / ggml*.dll /
    # libomp.dll / allreduce 等运行时（多带几个无关 CLI exe 约 40MB，可接受）。
    Copy-Item -Path (Join-Path $srcBin "*") -Destination $bundleBin -Recurse -Force
    $keptFiles = @(Get-ChildItem -LiteralPath $bundleBin -File | ForEach-Object { $_.Name })
    $binBytes = (Get-ChildItem -LiteralPath $bundleBin -File | Measure-Object -Property Length -Sum).Sum
    Write-Step ("bundled llama.cpp runtime: " + $keptFiles.Count + " files, " + ("{0:N1}" -f ($binBytes / 1MB)) + " MB")

    # 2) dependency check: every bundled PE import must be a system DLL or shipped in local_ai\bin
    $missingImports = @()
    foreach ($pe in @(Get-ChildItem -LiteralPath $bundleBin -File | Where-Object { $_.Extension -in @(".exe", ".dll") })) {
        foreach ($dllName in (Get-PeDllImports $pe.FullName)) {
            if (Test-SystemDll $dllName) { continue }
            if (Test-Path -LiteralPath (Join-Path $bundleBin $dllName)) { continue }
            $missingImports += ($pe.Name + " -> " + $dllName)
        }
    }
    if ($missingImports.Count -gt 0) {
        Fail ("bundled llama.cpp runtime is missing non-system DLL(s): " + (($missingImports | Select-Object -Unique) -join "; "))
    }
    Write-Step "bundled llama.cpp runtime dependencies OK (system DLLs + shipped runtime only)"

    # 3) vision model + mmproj (Qwen2.5-VL-3B only; SmolVLM2/Qwen1.5B not bundled)
    $modelSpecs = @(
        @{ name = "Qwen2.5-VL-3B-Instruct-Q4_K_M.gguf"; minMB = 1600 },
        @{ name = "mmproj-Qwen2.5-VL-3B-Instruct-f16.gguf"; minMB = 1100 }
    )
    $modelsBytes = 0
    foreach ($spec in $modelSpecs) {
        $src = Join-Path $localAiSrc ("models\" + $spec.name)
        if (-not (Test-Path -LiteralPath $src)) {
            Fail ("-BundleModels: missing model " + $src + " (download first: .\scripts\local_model.ps1 -Action setup -Mode hybrid -Download)")
        }
        $sizeMB = [Math]::Round((Get-Item -LiteralPath $src).Length / 1MB, 1)
        if ($sizeMB -lt $spec.minMB) {
            Fail ("-BundleModels: model too small " + $spec.name + " (" + $sizeMB + " MB, expected >= " + $spec.minMB + " MB) - download incomplete?")
        }
        Copy-Item -LiteralPath $src -Destination (Join-Path $bundleModelsDir $spec.name) -Force
        $modelsBytes += (Get-Item -LiteralPath $src).Length
        Write-Step ("bundled model: " + $spec.name + "  " + $sizeMB + " MB")
    }

    # 4) verify bundled runtime runs + config is hybrid + manager script is present
    $bundleServer = Join-Path $bundleBin "llama-server.exe"
    # llama-server --version 把版本写到 stderr；PS 5.1 在 $ErrorActionPreference=Stop 下
    # 会把 native stderr 当成终止错误，这里临时放宽并只取文本。
    $verText = ""
    $savedEap = $ErrorActionPreference
    try {
        $ErrorActionPreference = "Continue"
        $verOut = @(& $bundleServer --version 2>&1)
        $verText = (($verOut | ForEach-Object { $_.ToString() } | Select-Object -First 2) -join " ").Trim()
    } catch {
        $verText = ""
    } finally {
        $ErrorActionPreference = $savedEap
    }
    if ([string]::IsNullOrWhiteSpace($verText)) { Fail "bundled llama-server.exe --version returned nothing (missing DLL?)" }
    Write-Step ("bundled llama-server: " + $verText)
    if (-not ($distConfigText -match "(?m)^\s*# === HYBRID")) {
        Fail "-BundleModels: dist Public\config.txt must contain the HYBRID routing block (run: .\scripts\local_model.ps1 -Action config -Mode hybrid)"
    }
    $bundleScript = Join-Path $dist "scripts\local_model.ps1"
    if (-not (Test-Path -LiteralPath $bundleScript)) { Fail "-BundleModels: scripts\local_model.ps1 missing from dist" }
    $bundleScriptText = [System.IO.File]::ReadAllText($bundleScript, [System.Text.Encoding]::UTF8)
    if (($bundleScriptText -notmatch "local_ai") -or ($bundleScriptText -notmatch "Action")) {
        Fail "-BundleModels: bundled scripts\local_model.ps1 looks invalid"
    }
    Write-Step "bundled local AI verified: runtime + Qwen2.5-VL-3B models + hybrid config + manager script OK (no download needed)"

    $bundleBytes = (Get-ChildItem -LiteralPath $bundleRoot -Recurse -File | Measure-Object -Property Length -Sum).Sum
    Write-Step ("bundled local_ai total: " + ("{0:N2}" -f ($bundleBytes / 1GB)) + " GB (" + $modelSpecs.Count + " model files " + ("{0:N2}" -f ($modelsBytes / 1GB)) + " GB + runtime " + ("{0:N0}" -f ($binBytes / 1MB)) + " MB)")
}

# Final verification:
#  - our own exes (CLI, probes, legacy Studio) must NOT import the MinGW runtime
#    (they are built with -static); a leak there is a packaging bug.
#  - Qt 6 DLLs are prebuilt with MinGW, so they do import libgcc/libstdc++/
#    libwinpthread; windeployqt ships those, which is expected and allowed.
#  - every other non-system import must already be staged in the dist root.
$runtimeLeaks = @()
$unexpected = @()
$qtDllPattern = '^Qt6[A-Za-z0-9]*\.dll$'
foreach ($pe in @(Get-ChildItem -LiteralPath $dist -Filter "*.exe") + @(Get-ChildItem -LiteralPath $dist -Filter "*.dll")) {
    $isQtDll = ($pe.Name -match $qtDllPattern)
    # The MinGW runtime DLLs shipped for Qt import each other (libstdc++ -> libgcc ->
    # libwinpthread); that is expected for the Qt runtime itself.
    $isQtRuntimeDll = ($qtDeployed -and ($qtCompilerRuntime -contains $pe.Name))
    foreach ($dllName in (Get-PeDllImports $pe.FullName)) {
        if (Test-SystemDll $dllName) { continue }
        if ($dllName -match '^(libwinpthread|libstdc\+\+|libgcc_s|libssp|libatomic)') {
            if ($isQtDll -or $isQtRuntimeDll) { continue }
            $runtimeLeaks += ($pe.Name + " -> " + $dllName)
            continue
        }
        if (Test-Path -LiteralPath (Join-Path $dist $dllName)) { continue }
        if ($allowShipped -contains $dllName) { continue }
        $unexpected += ($pe.Name + " -> " + $dllName)
    }
}
$runtimeLeaks = @($runtimeLeaks | Sort-Object -Unique)
$unexpected = @($unexpected | Sort-Object -Unique)
if ($runtimeLeaks.Count -gt 0) {
    Fail ("MinGW runtime DLL leak (must be static): " + ($runtimeLeaks -join ", ") + " -- rebuild with .\scripts\build.ps1")
}
if ($unexpected.Count -gt 0) {
    Fail ("unexpected non-system imports: " + ($unexpected -join ", "))
}
if ($qtDeployed) {
    Write-Step "dependency scan OK (own exes static; Qt 6 DLLs may load the staged MinGW runtime)"
} else {
    Write-Step "dependency scan OK (system DLLs + libcurl-x64.dll only)"
}

# ------------------------------------------------------------ secret re-scan
$textFiles = @(Get-ChildItem -LiteralPath $dist -Recurse -File |
    Where-Object { $_.Extension -in @(".txt", ".bat", ".md", ".config", ".ps1") })
foreach ($file in $textFiles) {
    $content = [System.IO.File]::ReadAllText($file.FullName, [System.Text.Encoding]::UTF8)
    if ($content -match $secretPattern) {
        Fail ("possible real API key found in dist file: " + $file.FullName)
    }
}
Write-Step "secret scan OK (no real API keys in the package)"

# ------------------------------------------------------- finalize (atomic)
# Only after everything is verified: swap staging -> final, then write the
# .package_ready sentinel so consumers can check completeness instead of
# copying a half-written folder.
Write-Step ("finalizing " + $finalDist + " (atomic rename)")
try {
    if (Test-Path -LiteralPath $finalDist) { Remove-Item -LiteralPath $finalDist -Recurse -Force }
    Move-Item -LiteralPath $dist -Destination $finalDist
} catch {
    Fail ("cannot replace " + $finalDist + ": " + $_.Exception.Message + " — a process (llama-server/paperclip) is probably running from that folder; stop it and retry. Staging dir kept for inspection: " + $dist)
}
$dist = $finalDist

$binCount = 0
$localBin = Join-Path $dist "local_ai\bin"
if (Test-Path -LiteralPath $localBin) { $binCount = @(Get-ChildItem -LiteralPath $localBin -File).Count }
$modelNames = @()
$localModels = Join-Path $dist "local_ai\models"
if (Test-Path -LiteralPath $localModels) {
    $modelNames = @(Get-ChildItem -LiteralPath $localModels -File | ForEach-Object { $_.Name })
}
$filesAll = @(Get-ChildItem -LiteralPath $dist -Recurse -File)
$bytesAll = 0
foreach ($f in $filesAll) { $bytesAll += [int64]$f.Length }
$launcher = if ($SkipQt) { $legacyStudioExe } else { $qtExeName }
$ready = [ordered]@{
    generatedAt  = (Get-Date).ToString("s")
    package      = $Name
    version      = "0.5.0"
    bundled      = [bool]$BundleModels
    launcher     = $launcher
    legacyStudio = [bool]$includeLegacyStudio
    files        = $filesAll.Count
    totalBytes   = $bytesAll
    totalMB      = [Math]::Round($bytesAll / 1MB, 1)
}
if ($BundleModels) {
    $ready["localAiBinFiles"] = $binCount
    $ready["localAiModels"] = $modelNames
}
$pluginDir = Join-Path $dist "plugins"
$pluginEntries = @(Get-ChildItem -LiteralPath $pluginDir -Recurse -File -ErrorAction SilentlyContinue |
        ForEach-Object { $_.FullName.Substring($pluginDir.Length + 1) })
$ready["pluginCount"] = $pluginEntries.Count
$ready["plugins"] = $pluginEntries
if ($qtDeployed) {
    $ready["qt"] = [ordered]@{
        deployed        = $true
        version         = $qtVersion
        plugins         = @($qtPluginDirs)
        compilerRuntime = @($qtCompilerRuntime)
    }
}
$readyPath = Join-Path $dist ".package_ready"
[System.IO.File]::WriteAllText($readyPath, (($ready | ConvertTo-Json -Depth 4) + "`r`n"), $utf8NoBom)
# 再统计一次（含 .package_ready 自身），保证 marker 里的文件数/总大小与实际目录一致。
$filesFinal = @(Get-ChildItem -LiteralPath $dist -Recurse -File)
$bytesFinal = 0
foreach ($f in $filesFinal) { $bytesFinal += [int64]$f.Length }
$ready["files"] = $filesFinal.Count
$ready["totalBytes"] = $bytesFinal
$ready["totalMB"] = [Math]::Round($bytesFinal / 1MB, 1)
[System.IO.File]::WriteAllText($readyPath, (($ready | ConvertTo-Json -Depth 4) + "`r`n"), $utf8NoBom)
Write-Step (".package_ready: " + (($ready | ConvertTo-Json -Depth 4 -Compress)))

# ------------------------------------------------------------------- summary
# Rebuild the manifest from what is actually on disk (includes .package_ready).
$manifest = @(Get-ChildItem -LiteralPath $dist -Recurse -File | ForEach-Object {
        $kind = "file"
        if ($_.Extension) { $kind = $_.Extension.TrimStart(".") }
        [pscustomobject]@{
            name = $_.FullName.Substring($dist.Length + 1)
            size = $_.Length
            kind = $kind
        }
    })
$totalBytes = 0
foreach ($item in $manifest) { $totalBytes += [int64]$item.size }
Write-Host ""
Write-Host ("=== " + $Name + " manifest (" + $manifest.Count + " files, " + ("{0:N1}" -f ($totalBytes / 1MB)) + " MB) ===") -ForegroundColor Green
foreach ($item in ($manifest | Sort-Object name)) {
    Write-Host ("  {0,-34} {1,10:N0} bytes  {2}" -f $item.name, $item.size, $item.kind)
}
Write-Host ("  dist folder: " + $dist) -ForegroundColor Green

if ($BundleModels -and -not $Zip) {
    Write-Host "[package] NOTE: bundled package is ~3.2GB; zip skipped by default (copy the folder). Pass -Zip explicitly only if a .zip is really needed (slow)." -ForegroundColor Yellow
}
if ($Zip) {
    if ($BundleModels) {
        Write-Host "[package] WARN: zipping ~3.2GB of model files is slow (~minutes) and hardly compresses; copying the folder is usually better." -ForegroundColor Yellow
    }
    $stamp = Get-Date -Format "yyyyMMdd-HHmm"
    $zipPath = Join-Path $distBase ($Name + "-" + $stamp + ".zip")
    if (Test-Path -LiteralPath $zipPath) { Remove-Item -LiteralPath $zipPath -Force }
    Write-Step ("creating zip " + $zipPath)
    Compress-Archive -Path $dist -DestinationPath $zipPath -CompressionLevel Optimal
    $zipSize = (Get-Item -LiteralPath $zipPath).Length
    Write-Host ("[package] ZIP: " + $zipPath + "  (" + ("{0:N1}" -f ($zipSize / 1MB)) + " MB)") -ForegroundColor Green
}

Write-Host "[package] DONE. Copy the whole folder (not just the exe) to the target machine." -ForegroundColor Green
exit 0
