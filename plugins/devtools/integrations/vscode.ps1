param(
    [string]$action = "open",
    [string]$file = ".",
    [int]$line = 0
)

# VS Code bridge: prefers the `code` CLI, falls back to common install paths.
$code = Get-Command code -ErrorAction SilentlyContinue
if (-not $code) {
    $candidates = @(
        "$env:LOCALAPPDATA\Programs\Microsoft VS Code\bin\code.cmd",
        "$env:ProgramFiles\Microsoft VS Code\bin\code.cmd"
    )
    foreach ($c in $candidates) {
        if (Test-Path $c) { $code = Get-Item $c; break }
    }
}
if (-not $code) {
    Write-Output "未找到 VS Code 的 code 命令。安装提示: winget install Microsoft.VisualStudioCode 或 https://code.visualstudio.com/"
    exit 2
}

switch ($action) {
    "goto" {
        if ($line -gt 0) {
            & $code.Source -g "$file`:$line"
        } else {
            & $code.Source -g $file
        }
    }
    default {
        & $code.Source --reuse-window $file
    }
}
Write-Output "VS Code: $action $file$(if ($line -gt 0) { ":$line" } else { "" })"
exit $LASTEXITCODE
