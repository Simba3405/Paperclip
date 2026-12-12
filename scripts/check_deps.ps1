# Paperclip dependency scanner (objdump based).
#
# Verifies that every built .exe only imports Windows system DLLs plus the
# explicitly shipped third-party DLLs (libcurl-x64.dll). In particular it fails
# if the MinGW runtime (libwinpthread-1.dll / libstdc++-6.dll / libgcc_s_*.dll)
# leaked back in as a dynamic dependency, which is the #1 cause of
# "missing DLL" errors when the app is copied to another computer.
#
# Usage:
#   .\scripts\check_deps.ps1                          # scan build\bin\*.exe
#   .\scripts\check_deps.ps1 -BinDir build\bin -ListAll
#   .\scripts\check_deps.ps1 -Files build\bin\paperclip.exe,build\bin\libcurl-x64.dll
#   .\scripts\check_deps.ps1 -Json | ConvertFrom-Json   # machine readable
#
# Exit code: 0 = clean, 1 = MinGW runtime leak or unexpected non-system import.
param(
    [string]$BinDir = "build\bin",
    [string[]]$Files = @(),
    [string[]]$AllowShipped = @("libcurl-x64.dll"),
    [switch]$Json,
    [switch]$Quiet,
    [switch]$ListAll
)

$ErrorActionPreference = "Stop"
$root = Split-Path -Parent (Split-Path -Parent $MyInvocation.MyCommand.Path)
if (-not [System.IO.Path]::IsPathRooted($BinDir)) { $BinDir = Join-Path $root $BinDir }
$systemDir = Join-Path $env:WINDIR "System32"

# MinGW runtime DLLs that MUST be statically linked for portable builds.
$mingwRuntime = @(
    "libwinpthread-1.dll",
    "libstdc++-6.dll",
    "libgcc_s_seh-1.dll",
    "libgcc_s_dw2-1.dll",
    "libssp-0.dll",
    "libatomic-1.dll"
)

if (-not (Get-Command objdump -ErrorAction SilentlyContinue)) {
    Write-Error "objdump not found in PATH (need MinGW-w64 bin directory)"
}

function Get-PeDllImports([string]$Path) {
    $output = & objdump -p $Path 2>$null
    if ($LASTEXITCODE -ne 0) { throw ("objdump failed: " + $Path) }
    $names = New-Object System.Collections.Generic.List[string]
    foreach ($line in $output) {
        if ($line -match 'DLL Name:\s*(\S+)') { $names.Add($matches[1]) }
    }
    return $names
}

function Test-SystemDll([string]$Name) {
    if ($Name -match '^(api-ms-win-|ext-ms-win-)') { return $true }
    if (Test-Path -LiteralPath (Join-Path $systemDir $Name)) { return $true }
    return $false
}

$targets = @()
if ($Files.Count -gt 0) {
    foreach ($f in $Files) {
        $p = $f
        if (-not [System.IO.Path]::IsPathRooted($p)) { $p = Join-Path $root $p }
        if (-not (Test-Path -LiteralPath $p)) { Write-Error ("file not found: " + $p) }
        $targets += (Resolve-Path -LiteralPath $p).Path
    }
} else {
    if (-not (Test-Path -LiteralPath $BinDir)) { Write-Error ("BinDir not found: " + $BinDir) }
    # diag_*.exe are stale ad-hoc diagnostics that are not part of the product;
    # pass them explicitly with -Files if you want them checked.
    $targets = @(Get-ChildItem -LiteralPath $BinDir -Filter *.exe |
        Where-Object { $_.Name -notlike 'diag_*' } |
        ForEach-Object { $_.FullName })
}
if ($targets.Count -eq 0) { Write-Error "no PE files to scan" }

$allResults = New-Object System.Collections.Generic.List[object]
$violationCount = 0
$nonSystemSet = @{}

foreach ($exe in $targets) {
    $imports = @(Get-PeDllImports $exe)
    $nonSystem = New-Object System.Collections.Generic.List[string]
    $violations = New-Object System.Collections.Generic.List[string]
    foreach ($name in $imports) {
        if (Test-SystemDll $name) { continue }
        $nonSystem.Add($name)
        $nonSystemSet[$name] = $true
        if ($mingwRuntime -contains $name) {
            $violations.Add("MinGW runtime DLL must be statically linked: " + $name)
        } elseif ($AllowShipped -notcontains $name) {
            $violations.Add("non-system DLL is not in the shipped allow-list: " + $name)
        }
    }
    $violationCount += $violations.Count
    $allResults.Add([pscustomobject]@{
        file       = $exe
        imports    = $imports
        nonSystem  = @($nonSystem)
        violations = @($violations)
    })

    if (-not $Json -and -not $Quiet) {
        $rel = $exe
        if ($rel.StartsWith($root)) { $rel = $rel.Substring($root.Length).TrimStart('\', '/') }
        if ($violations.Count -eq 0) {
            $extra = ""
            if ($nonSystem.Count -gt 0) { $extra = " | shipped: " + ($nonSystem -join ", ") }
            Write-Host ("[OK]   {0}  ({1} imports{2})" -f $rel, $imports.Count, $extra) -ForegroundColor Green
        } else {
            Write-Host ("[FAIL] {0}" -f $rel) -ForegroundColor Red
            foreach ($v in $violations) { Write-Host ("       - " + $v) -ForegroundColor Red }
        }
        if ($ListAll) { foreach ($n in $imports) { Write-Host ("         " + $n) } }
    }
}

$uniqueNonSystem = @($nonSystemSet.Keys | Sort-Object)
$runtimeLeaks = @($uniqueNonSystem | Where-Object { $mingwRuntime -contains $_ })
$unexpected = @($uniqueNonSystem | Where-Object {
        $AllowShipped -notcontains $_ -and $mingwRuntime -notcontains $_
    })

if ($Json) {
    # NOTE: PS 5.1 throws "Argument types do not match" when wrapping a generic
    # List of pscustomobjects inside another [pscustomobject]@{}; a plain
    # hashtable + ToArray() is safe on both Windows PowerShell 5.1 and pwsh.
    $payload = @{
        ok           = (($violationCount -eq 0) -and ($runtimeLeaks.Count -eq 0) -and ($unexpected.Count -eq 0))
        root         = $root
        files        = $allResults.ToArray()
        nonSystem    = $uniqueNonSystem
        runtimeLeaks = $runtimeLeaks
        unexpected   = $unexpected
        violations   = $violationCount
    }
    ConvertTo-Json -InputObject $payload -Depth 6
    exit ([int](-not $payload.ok))
}

if (-not $Quiet) {
    Write-Host ""
    if ($uniqueNonSystem.Count -gt 0) {
        Write-Host ("Non-system imports (must be shipped): " + ($uniqueNonSystem -join ", "))
    } else {
        Write-Host "Non-system imports: none"
    }
    if ($runtimeLeaks.Count -gt 0) {
        Write-Host ("MinGW runtime leaks: " + ($runtimeLeaks -join ", ")) -ForegroundColor Red
    } else {
        Write-Host "MinGW runtime leaks: none (libwinpthread/libstdc++/libgcc are static)" -ForegroundColor Green
    }
    if ($unexpected.Count -gt 0) {
        Write-Host ("Unexpected non-system imports: " + ($unexpected -join ", ")) -ForegroundColor Red
    }
}

if ($violationCount -gt 0 -or $runtimeLeaks.Count -gt 0 -or $unexpected.Count -gt 0) { exit 1 }
exit 0
