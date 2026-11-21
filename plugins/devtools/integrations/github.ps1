param(
    [string]$action = "list",
    [string]$repo = "",
    [string]$title = "Paperclip 变更"
)

# GitHub bridge via the `gh` CLI (never installs anything).
$gh = Get-Command gh -ErrorAction SilentlyContinue
if (-not $gh) {
    Write-Output "未找到 GitHub CLI (gh)。安装提示: winget install GitHub.cli 或 https://cli.github.com/"
    exit 2
}

$repoArgs = @()
if ($repo -ne "") { $repoArgs = @("--repo", $repo) }

switch ($action) {
    "create" {
        & $gh.Source pr create --title $title --fill @repoArgs
    }
    "view" {
        & $gh.Source pr view @repoArgs
    }
    "list" {
        & $gh.Source pr list @repoArgs
    }
    default {
        & $gh.Source repo view @repoArgs
    }
}
exit $LASTEXITCODE
