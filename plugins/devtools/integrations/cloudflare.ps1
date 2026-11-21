param(
    [string]$action = "whoami",
    [string]$path = "."
)

# Cloudflare bridge via the `wrangler` CLI (never installs anything).
$wrangler = Get-Command wrangler -ErrorAction SilentlyContinue
if (-not $wrangler) {
    $wrangler = Get-Command npx -ErrorAction SilentlyContinue
    if ($wrangler) {
        Write-Output "wrangler 未全局安装，尝试 npx wrangler（只读操作）..."
        Push-Location $path
        try { & $wrangler.Source wrangler whoami; exit $LASTEXITCODE } finally { Pop-Location }
    }
    Write-Output "未找到 wrangler。安装提示: npm i -g wrangler 或 https://developers.cloudflare.com/workers/wrangler/"
    exit 2
}

Push-Location $path
try {
    switch ($action) {
        "deploy" { & $wrangler.Source deploy }
        "tail"   { & $wrangler.Source tail }
        default  { & $wrangler.Source whoami }
    }
    exit $LASTEXITCODE
} finally {
    Pop-Location
}
