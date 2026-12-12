# Paperclip release verifier (read-only).
#
# Checks the artifacts in dist\ against the repository, so "is this release
# good?" is a command instead of a memory of what someone did by hand last
# time. Nothing here writes to dist\ or the working tree.
#
#   .\scripts\verify_release.ps1                 # verify dist\Paperclip-v0.5.0
#   .\scripts\verify_release.ps1 -Quiet          # only failures and the summary
#   .\scripts\verify_release.ps1 -Zip dist\Paperclip-v0.5.0-portable.zip
#
# What it checks
#   1. artifacts   Setup.exe / portable zip / SHA256SUMS.txt present
#   2. sums        SHA256SUMS.txt is in GNU format, and every hash verifies
#                  (uses sha256sum when available, otherwise Get-FileHash)
#   3. sizes       SHA256SUMS-bytes.txt agrees with the files on disk
#   4. layout      the portable folder holds the files a release must ship
#   5. docs        every repo doc is in the package, byte for byte
#   6. roots       README.md / README.en.md / LICENSE / notices / CONTRIBUTING
#                  in the package are byte-identical to the repository
#   7. readmes     the runtime notes match scripts\templates\
#   8. zip         the zip holds the same tree as the portable folder
#   9. marker      .package_ready counts match reality
#  10. secrets     no real API key leaked into the package
#  11. stale       the installer is not older than the package it installs
#
# Exit code 0 = every check passed, 1 = at least one FAIL. WARN does not fail:
# those are things a human should read, not things that make the release wrong.
param(
    [string]$DistRoot = "dist",
    [string]$Name = "Paperclip-v0.5.0",
    [string]$SumsPath = "",
    [string]$Zip = "",
    [switch]$Quiet
)

$ErrorActionPreference = "Stop"
$root = Split-Path -Parent (Split-Path -Parent $MyInvocation.MyCommand.Path)
Set-Location $root

$script:fails = @()
$script:warns = @()
function Pass([string]$msg) { if (-not $Quiet) { Write-Host ("  PASS  " + $msg) -ForegroundColor Green } }
function Warn([string]$msg) { $script:warns += $msg; Write-Host ("  WARN  " + $msg) -ForegroundColor Yellow }
function Fail2([string]$msg) { $script:fails += $msg; Write-Host ("  FAIL  " + $msg) -ForegroundColor Red }
function Section([string]$msg) { if (-not $Quiet) { Write-Host ""; Write-Host ("=== " + $msg + " ===") -ForegroundColor Cyan } }

$dist = Join-Path $root $DistRoot
$pkgDir = Join-Path $dist $Name
if (-not (Test-Path -LiteralPath $pkgDir)) {
    Write-Host ("[verify] no package at " + $pkgDir + " (run .\scripts\package.ps1 first)") -ForegroundColor Red
    exit 1
}

# sha256sum from Git for Windows verifies the manifest the same way a Linux
# user would. Without it we fall back to Get-FileHash and do the compare here.
$shaTool = $null
$cand = Join-Path (Split-Path -Parent (Split-Path -Parent (Get-Command git -ErrorAction SilentlyContinue).Source)) "usr\bin\sha256sum.exe"
foreach ($p in @($cand, "C:\Program Files\Git\usr\bin\sha256sum.exe")) {
    if ($p -and (Test-Path -LiteralPath $p)) { $shaTool = $p; break }
}
if (-not $shaTool) {
    $cmd = Get-Command sha256sum -ErrorAction SilentlyContinue
    if ($cmd) { $shaTool = $cmd.Source }
}

# ------------------------------------------------------------------ 1. artifacts
Section "artifacts"
$setupName = $Name + "-Setup.exe"
$setupPath = Join-Path $dist $setupName
foreach ($p in @($setupPath)) {
    if (Test-Path -LiteralPath $p) { Pass ((Split-Path -Leaf $p) + "  " + ("{0:N0}" -f (Get-Item $p).Length) + " bytes") }
    else { Fail2 ("missing artifact: " + $p) }
}
if (-not $Zip) {
    $guesses = @(Get-ChildItem -LiteralPath $dist -Filter ($Name + "-portable.zip") -File -ErrorAction SilentlyContinue)
    if ($guesses.Count -eq 0) {
        $guesses = @(Get-ChildItem -LiteralPath $dist -Filter ($Name + "-*.zip") -File -ErrorAction SilentlyContinue | Sort-Object LastWriteTime -Descending)
    }
    if ($guesses.Count -gt 0) { $Zip = $guesses[0].FullName }
}
if ($Zip) {
    if (Test-Path -LiteralPath $Zip) { Pass ((Split-Path -Leaf $Zip) + "  " + ("{0:N0}" -f (Get-Item $Zip).Length) + " bytes") }
    else { Fail2 ("zip not found: " + $Zip) }
} else {
    Warn ("no portable zip in " + $dist + " (portable-only releases are allowed, but release notes must say so)")
}
if (-not $SumsPath) { $SumsPath = Join-Path $dist "SHA256SUMS.txt" }
$sidePath = Join-Path $dist ((Split-Path -Leaf $SumsPath).Replace(".txt", "-bytes.txt"))

# ---------------------------------------------------------------------- 2. sums
Section "checksums"
if (-not (Test-Path -LiteralPath $SumsPath)) {
    Fail2 ("missing checksum manifest " + $SumsPath + " (release runs: .\scripts\package.ps1 -Zip -Sums)")
} else {
    $sumLines = @(Get-Content -LiteralPath $SumsPath | Where-Object { $_ -notmatch '^\s*(#|$)' })
    if ($sumLines.Count -eq 0) {
        Fail2 "checksum manifest has no hash lines"
    } else {
        $listed = @()
        $malformed = 0
        foreach ($line in $sumLines) {
            # GNU format is exactly: 64 lowercase hex chars, two spaces, name.
            # Anything after the name (the old "  (80953017 bytes)" column)
            # becomes part of the name, and sha256sum -c then reports
            # "No such file or directory" instead of a useful verdict.
            if ($line -notmatch '^([0-9a-f]{64})  (.+)$') {
                Fail2 ("malformed checksum line: " + $line)
                $malformed++
                continue
            }
            $tail = $Matches[2]
            if ($tail -match '\s{2}\(' -or $tail -match '\)\s*$') {
                Fail2 ("checksum line carries extra columns: " + $tail)
                $malformed++
                continue
            }
            $listed += [pscustomobject]@{ hash = $Matches[1]; file = $tail }
        }
        if ($malformed -gt 0) {
            # Further checks would only restate the same defect.
            Warn ("skipped hash verification: " + $malformed + " malformed line(s)")
        } else {
            if ($shaTool) {
                # $ErrorActionPreference is "Stop" and PowerShell 5.1 promotes a
                # native command's stderr to a terminating error. sha256sum writes
                # its verdicts to stderr, so widen it around this one call.
                Push-Location $dist
                $savedEap = $ErrorActionPreference
                try {
                    $ErrorActionPreference = "Continue"
                    $out = @(& $shaTool -c (Split-Path -Leaf $SumsPath) 2>&1)
                    $code = $LASTEXITCODE
                    $bad = @($out | Where-Object { $_ -match 'FAILED|No such file|cannot' })
                    if ($code -eq 0 -and $bad.Count -eq 0) {
                        Pass ("sha256sum -c: " + $listed.Count + " file(s) OK")
                    } else {
                        foreach ($one in $bad) { Fail2 ("sha256sum: " + $one) }
                        if ($bad.Count -eq 0) { Fail2 ("sha256sum -c exited " + $code) }
                    }
                } finally {
                    $ErrorActionPreference = $savedEap
                    Pop-Location
                }
            } else {
                Warn "sha256sum not available; comparing with Get-FileHash instead"
            }
            # Always re-derive the hashes here as well: this is the only check
            # when sha256sum is missing, and it catches a manifest that still
            # lists a file which has since been removed.
            foreach ($e in $listed) {
                $f = Join-Path $dist $e.file
                if (-not (Test-Path -LiteralPath $f)) { Fail2 ("checksum lists a missing file: " + $e.file); continue }
                $actual = (Get-FileHash -LiteralPath $f -Algorithm SHA256).Hash.ToLower()
                if ($actual -ne $e.hash) { Fail2 ("hash mismatch: " + $e.file) }
                else { Pass ("hash " + $e.file + " ok") }
            }
            # An artifact missing from the manifest is shipped unverified.
            $sumLeaf = Split-Path -Leaf $SumsPath
            $sideLeaf = Split-Path -Leaf $sidePath
            $shipped = @(Get-ChildItem -LiteralPath $dist -File |
                Where-Object { $_.Name -ne $sumLeaf -and $_.Name -ne $sideLeaf } |
                Where-Object { $_.Extension -in @(".exe", ".zip", ".msi") })
            $covered = @($listed | ForEach-Object { $_.file })
            $uncovered = @($shipped | Where-Object { $_.Name -notin $covered })
            if ($uncovered.Count -gt 0) {
                foreach ($u in $uncovered) { Fail2 ("artifact not covered by the checksum manifest: " + $u.Name) }
            } else {
                Pass ("every artifact in " + (Split-Path -Leaf $dist) + " is in the manifest")
            }
        }
    }
}

# --------------------------------------------------------------------- 3. sizes
Section "byte counts"
if (-not (Test-Path -LiteralPath $sidePath)) {
    Warn ("no byte-count companion " + (Split-Path -Leaf $sidePath) + " (regenerate with -Sums)")
} else {
    $n = 0
    foreach ($line in @(Get-Content -LiteralPath $sidePath | Where-Object { $_ -notmatch '^\s*(#|$)' })) {
        if ($line -notmatch '^(.+?)  (\d+) bytes') { Warn ("unparsed size line: " + $line); continue }
        $fname = $Matches[1]; $bytes = [int64]$Matches[2]
        $f = Join-Path $dist $fname
        if (-not (Test-Path -LiteralPath $f)) { Fail2 ("size line for a missing file: " + $fname); continue }
        $actual = (Get-Item -LiteralPath $f).Length
        if ($actual -ne $bytes) { Fail2 ("size mismatch " + $fname + ": manifest " + $bytes + ", disk " + $actual) }
        else { Pass ("size " + $fname + " = " + ("{0:N0}" -f $actual) + " bytes"); $n++ }
    }
    if ($n -eq 0) { Fail2 "byte-count file lists nothing" }
}

# -------------------------------------------------------------------- 4. layout
Section "package layout"
$required = @(
    "paperclip.exe", "paperclip_inspect.exe", "paperclip_doctor.exe", "paperclip_uitarget.exe",
    "paperclip_qt_studio.exe", "libcurl-x64.dll",
    "Qt6Core.dll", "Qt6Gui.dll", "Qt6Widgets.dll", "Qt6Network.dll",
    "run_cli.bat", "run_studio.bat", "run_doctor.bat", "download_models.bat",
    "README.md", "README.en.md", "README-运行说明.txt", "README-EN.txt",
    "LICENSE", "THIRD_PARTY_NOTICES.md", "CONTRIBUTING.md",
    "Public\config.txt", "Public\config.txt.example",
    "scripts\local_model.ps1", ".package_ready"
)
foreach ($r in $required) {
    $p = Join-Path $pkgDir $r
    if (Test-Path -LiteralPath $p) { Pass ("present: " + $r) } else { Fail2 ("missing from package: " + $r) }
}
foreach ($sub in @("platforms", "styles", "imageformats", "tls", "generic", "networkinformation")) {
    $d = Join-Path $pkgDir $sub
    $cnt = @(Get-ChildItem -LiteralPath $d -File -ErrorAction SilentlyContinue).Count
    if ($cnt -gt 0) { Pass ("Qt plugin dir " + $sub + ": " + $cnt + " file(s)") }
    else { Fail2 ("Qt plugin dir empty or missing: " + $sub) }
}
$legacy = Join-Path $pkgDir "paperclip_studio.exe"
if (Test-Path -LiteralPath $legacy) { Warn "legacy ImGui Studio is in the package (opt-in -WithLegacyStudio)" }
else { Pass "legacy ImGui Studio not shipped (Qt Studio is the default frontend)" }

# ---------------------------------------------------------------------- 5. docs
Section "documents"
$repoDocs = Join-Path $root "docs"
$pkgDocs = Join-Path $pkgDir "docs"
if (-not (Test-Path -LiteralPath $pkgDocs)) {
    Fail2 "package has no docs\ folder"
} else {
    $repoMd = @(Get-ChildItem -LiteralPath $repoDocs -Filter "*.md" -File | Sort-Object Name)
    $pkgMd = @(Get-ChildItem -LiteralPath $pkgDocs -Filter "*.md" -File | Sort-Object Name)
    if ($repoMd.Count -eq 0) { Fail2 "no markdown in docs\ (nothing would be shipped)" }
    $missing = @($repoMd | Where-Object { $_.Name -notin @($pkgMd | ForEach-Object { $_.Name }) })
    if ($missing.Count -gt 0) { foreach ($m in $missing) { Fail2 ("doc not shipped: docs\" + $m.Name) } }
    else { Pass ("all " + $repoMd.Count + " repo documents are in the package") }
    $diff = @()
    foreach ($r in $repoMd) {
        $pf = Join-Path $pkgDocs $r.Name
        if (-not (Test-Path -LiteralPath $pf)) { continue }
        if ((Get-FileHash -LiteralPath $r.FullName -Algorithm SHA256).Hash -ne
            (Get-FileHash -LiteralPath $pf -Algorithm SHA256).Hash) { $diff += $r.Name }
    }
    if ($diff.Count -gt 0) { foreach ($d in $diff) { Fail2 ("doc differs from the repository: docs\" + $d) } }
    elseif ($missing.Count -eq 0) { Pass "shipped documents are byte-identical to the repository" }
    $extra = @($pkgMd | Where-Object { $_.Name -notin @($repoMd | ForEach-Object { $_.Name }) })
    if ($extra.Count -gt 0) { foreach ($x in $extra) { Warn ("doc in the package but not in the repository: docs\" + $x.Name) } }
}

# ----------------------------------------------------------- 6. root documents
Section "root documents"
$rootDocs = @("README.md", "README.en.md", "LICENSE", "THIRD_PARTY_NOTICES.md", "CONTRIBUTING.md")
foreach ($rd in $rootDocs) {
    $src = Join-Path $root $rd
    $dst = Join-Path $pkgDir $rd
    if (-not (Test-Path -LiteralPath $src)) { Warn ("repository has no " + $rd + " (cannot compare)"); continue }
    if (-not (Test-Path -LiteralPath $dst)) { Fail2 ("package is missing " + $rd); continue }
    if ((Get-FileHash -LiteralPath $src -Algorithm SHA256).Hash -ne
        (Get-FileHash -LiteralPath $dst -Algorithm SHA256).Hash) { Fail2 ($rd + " differs from the repository") }
    else { Pass ($rd + " identical to the repository") }
}

# --------------------------------------------------------------- 7. readmes
Section "runtime notes"
$templates = @{
    "README-运行说明.txt" = "README-运行说明.txt";
    "README-EN.txt"       = "README-EN.txt"
}
foreach ($k in $templates.Keys) {
    $tpl = Join-Path $root ("scripts\templates\" + $templates[$k])
    $dst = Join-Path $pkgDir $k
    if (-not (Test-Path -LiteralPath $tpl)) { Warn ("template missing: scripts\templates\" + $templates[$k]); continue }
    if (-not (Test-Path -LiteralPath $dst)) { Fail2 ("package is missing " + $k); continue }
    $a = [System.IO.File]::ReadAllBytes($tpl)
    $b = [System.IO.File]::ReadAllBytes($dst)
    if ($a.Length -ne $b.Length) { Fail2 ($k + " size differs from its template"); continue }
    $same = $true
    for ($i = 0; $i -lt $a.Length; $i++) { if ($a[$i] -ne $b[$i]) { $same = $false; break } }
    if ($same) { Pass ($k + " identical to scripts\templates\" + $templates[$k]) }
    else { Fail2 ($k + " differs from its template") }
}
foreach ($t in @("README-运行说明.txt", "README-EN.txt")) {
    $dst = Join-Path $pkgDir $t
    if (-not (Test-Path -LiteralPath $dst)) { continue }
    # Only the banner matters. Both notes legitimately list historical release
    # notes ("0.2.3 / 0.3.0 / 0.4.3 - 0.4.8") further down, so scanning the whole
    # file for "0.4." would flag a correct file.
    $head = ([System.IO.File]::ReadAllText($dst, [System.Text.Encoding]::UTF8) -split "`r?`n" | Select-Object -First 12) -join "`n"
    if ($head -notmatch [regex]::Escape("v0.5.0")) {
        Fail2 ($t + " banner does not announce v0.5.0")
    } elseif ($head -match "v0\.4\.") {
        Fail2 ($t + " banner still announces a 0.4.x version")
    } else {
        Pass ($t + " banner announces v0.5.0")
    }
}

# ---------------------------------------------------------------------- 8. zip
Section "portable zip"
if (-not $Zip -or -not (Test-Path -LiteralPath $Zip)) {
    Warn "zip contents not checked (no zip)"
} else {
    Add-Type -AssemblyName System.IO.Compression.FileSystem
    $base = (Split-Path -Leaf $Name)
    $z = [System.IO.Compression.ZipFile]::OpenRead((Resolve-Path -LiteralPath $Zip).Path)
    try {
        $entries = @($z.Entries | Where-Object { $_.Name -ne "" })
        $entryNames = @($entries | ForEach-Object {
            $n = $_.FullName.Replace("/", "\")
            if ($n.StartsWith($base + "\")) { $n.Substring($base.Length + 1) } else { $n }
        })
        $diskNames = @(Get-ChildItem -LiteralPath $pkgDir -Recurse -File -Force | ForEach-Object {
            $_.FullName.Substring($pkgDir.Length + 1)
        })
        $notInZip = @($diskNames | Where-Object { $_ -notin $entryNames })
        $notOnDisk = @($entryNames | Where-Object { $_ -notin $diskNames })
        if ($notInZip.Count -gt 0) { foreach ($n in $notInZip) { Fail2 ("not in the zip: " + $n) } }
        if ($notOnDisk.Count -gt 0) { foreach ($n in $notOnDisk) { Fail2 ("in the zip but not in the folder: " + $n) } }
        if ($notInZip.Count -eq 0 -and $notOnDisk.Count -eq 0) {
            Pass ("zip tree matches the portable folder (" + $entryNames.Count + " files)")
        }
        # Same total bytes: a truncated zip usually shows up here first.
        $zipBytes = 0
        foreach ($e in $entries) { $zipBytes += [int64]$e.Length }
        $diskBytes = ((Get-ChildItem -LiteralPath $pkgDir -Recurse -File -Force | Measure-Object -Property Length -Sum).Sum)
        if ($zipBytes -eq $diskBytes) { Pass ("zip uncompressed total matches: " + ("{0:N0}" -f $zipBytes) + " bytes") }
        else { Fail2 ("zip total " + $zipBytes + " bytes != folder " + $diskBytes + " bytes") }
    } finally { $z.Dispose() }
}

# ------------------------------------------------------------------- 9. marker
Section ".package_ready marker"
$marker = Join-Path $pkgDir ".package_ready"
if (Test-Path -LiteralPath $marker) {
    $ready = [System.IO.File]::ReadAllText($marker, [System.Text.Encoding]::UTF8) | ConvertFrom-Json
    $files = @(Get-ChildItem -LiteralPath $pkgDir -Recurse -File -Force)
    $bytes = ($files | Measure-Object -Property Length -Sum).Sum
    if ($ready.files -eq $files.Count) { Pass ("marker file count agrees: " + $files.Count) }
    else { Fail2 ("marker says " + $ready.files + " files, folder has " + $files.Count) }
    if ([int64]$ready.totalBytes -eq [int64]$bytes) { Pass ("marker byte total agrees: " + ("{0:N0}" -f $bytes)) }
    else { Fail2 ("marker says " + $ready.totalBytes + " bytes, folder has " + $bytes) }
    if ($ready.package -ne $Name) { Warn ("marker names package '" + $ready.package + "', expected '" + $Name + "'") }
} else {
    Fail2 "no .package_ready marker (the folder may be half-written)"
}

# ------------------------------------------------------------------ 10. secrets
Section "secrets"
$secretPattern = 'sk-(?!REPLACE_ME)[A-Za-z0-9._\-]{12,}'
$textExt = @(".txt", ".bat", ".md", ".config", ".ps1", ".json")
$leaks = @()
foreach ($f in @(Get-ChildItem -LiteralPath $pkgDir -Recurse -File | Where-Object { $_.Extension -in $textExt })) {
    $c = [System.IO.File]::ReadAllText($f.FullName, [System.Text.Encoding]::UTF8)
    if ($c -match $secretPattern) { $leaks += $f.FullName.Substring($pkgDir.Length + 1) }
}
if ($leaks.Count -gt 0) { foreach ($l in $leaks) { Fail2 ("possible real API key in " + $l) } }
else { Pass "no real-looking API key in the package" }
$cfg = Join-Path $pkgDir "Public\config.txt"
if (Test-Path -LiteralPath $cfg) {
    if (-not ([System.IO.File]::ReadAllText($cfg, [System.Text.Encoding]::UTF8) -match 'sk-REPLACE_ME')) {
        Fail2 "Public\config.txt has no sk-REPLACE_ME placeholder (users cannot tell where the key goes)"
    } else { Pass "Public\config.txt carries the sk-REPLACE_ME placeholder" }
}

# ------------------------------------------------------- 11. user data + stale
Section "user data"
$ud = Join-Path $pkgDir "UserData"
if (Test-Path -LiteralPath $ud) {
    $files = @(Get-ChildItem -LiteralPath $ud -Recurse -File -Force | Where-Object { $_.Name -ne ".gitkeep" })
    if ($files.Count -gt 0) {
        foreach ($f in $files) { Fail2 ("developer runtime data leaked into the package: UserData\" + $f.Name + " (" + $f.Length + " bytes)") }
    } else { Pass "UserData is empty (only .gitkeep)" }
} else {
    Fail2 "package has no UserData\ folder (the program creates it, but it must exist and be empty)"
}

Section "freshness"
if (Test-Path -LiteralPath $setupPath) {
    $readyT = (Get-Item -LiteralPath $marker -ErrorAction SilentlyContinue).LastWriteTime
    $setupT = (Get-Item -LiteralPath $setupPath).LastWriteTime
    if ($readyT -and $setupT -lt $readyT) {
        Warn ("Setup.exe is older than .package_ready (" + $setupT + " vs " + $readyT + ") - was the installer recompiled after packaging?")
    } else {
        Pass "installer is newer than the package marker"
    }
} else {
    Warn "cannot compare installer freshness (no Setup.exe)"
}

# ------------------------------------------------------------------- summary
Write-Host ""
if ($script:fails.Count -eq 0) {
    Write-Host ("=== VERIFY OK: " + $Name + "  (" + $script:warns.Count + " warning(s)) ===") -ForegroundColor Green
    foreach ($w in $script:warns) { Write-Host ("  warn: " + $w) -ForegroundColor Yellow }
    if (-not $Quiet) {
        Write-Host ""
        Write-Host ("package : " + $pkgDir) -ForegroundColor Green
        Write-Host ("files   : " + (@(Get-ChildItem -LiteralPath $pkgDir -Recurse -File -Force)).Count)
        Write-Host ("bytes   : " + ("{0:N0}" -f ((Get-ChildItem -LiteralPath $pkgDir -Recurse -File -Force | Measure-Object -Property Length -Sum).Sum)))
    }
    exit 0
}
Write-Host ("=== VERIFY FAILED: " + $script:fails.Count + " problem(s), " + $script:warns.Count + " warning(s) ===") -ForegroundColor Red
foreach ($f in $script:fails) { Write-Host ("  fail: " + $f) -ForegroundColor Red }
foreach ($w in $script:warns) { Write-Host ("  warn: " + $w) -ForegroundColor Yellow }
exit 1
