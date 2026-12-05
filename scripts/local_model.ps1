# Paperclip 本地模型管理器（llama.cpp / CPU 推理 / 全离线）
#
# 为什么需要它：用户要求"模型全部本地化、性能要求低"。本脚本负责
#   1) setup  : 下载 llama.cpp 源码 → cmake/Ninja 编译 llama-server → 复制到 local_ai\bin
#               并按档位下载 GGUF 模型（断点续传、镜像回退）
#   2) start  : 启动文本(默认 8080) + 视觉(默认 8081) 两个 llama-server，写日志/PID
#   3) stop   : 优雅停止 + 兜底清理监听 8080/8081 的 llama-server
#   4) status : 端口健康 / 模型名 / RSS / 系统可用内存
#   5) chat   : 用一次真实请求验证（打印耗时、tokens、tok/s）
#   6) bench  : 3 个短 prompt 测 ttft / tok/s，写 UserData\bench_local_llm.txt
#   7) config : 幂等改写 Public\config.txt 的本地模型路由块（先备份 .bak_local）
#
# 设计要点：
#   * 整个流程幂等：已编译/已下载/已启动的内容自动跳过，可反复执行。
#   * 下载优先 modelscope.cn（本机实测 ~1.3MB/s），失败回退 hf-mirror.com（~100KB/s）。
#   * 模型文件先写 .part，校验大小后再改名，避免半成品被当成可用模型。
#   * 线程数默认 min(16, 逻辑核/2)，可用 -Threads 覆盖；全程 CPU，不使用 GPU。
#
# 用法示例：
#   .\scripts\local_model.ps1 -Action setup -ModelSet balanced
#   .\scripts\local_model.ps1 -Action start
#   .\scripts\local_model.ps1 -Action config
#   .\scripts\local_model.ps1 -Action status
#   .\scripts\local_model.ps1 -Action bench
#   .\scripts\local_model.ps1 -Action chat -Prompt "你好"
#   .\scripts\local_model.ps1 -Action stop
#
# 退出码：0 = 成功；1 = 失败（输出可执行的修复建议）。

[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)]
    [ValidateSet('setup', 'start', 'stop', 'status', 'chat', 'bench', 'config', 'download-models', 'list-models')]
    [string]$Action,

    # 运行模式（推荐默认 hybrid：本地强视觉 + 云端语言）：
    #   hybrid      = 只起本地视觉 8081；语言模型走云 API（DeepSeek）——推荐
    #   full-local  = 文本 8080 + 视觉 8081 都本地（旧的"全本地"行为）
    #   vision-only = 与 hybrid 的启动部分相同（只起视觉）
    #   cloud       = 纯云：config 会删除本地路由块，也不启动任何本地服务
    [ValidateSet('hybrid', 'full-local', 'vision-only', 'cloud')]
    [string]$Mode = 'hybrid',

    # auto: hybrid/vision-only→vl3b（Qwen2.5-VL-3B 强视觉）；full-local→balanced（旧默认）
    # 用户可按电脑性能选：tiny（最省）/ balanced（轻量）/ vl3b（默认）/ vl7b（更强，需 16GB+）/ minicpm（OCR 强但慢）
    [ValidateSet('auto', 'tiny', 'balanced', 'vl3b', 'quality', 'vl7b', 'minicpm')]
    [string]$ModelSet = 'auto',

    [int]$Port = 8080,
    [int]$VisionPort = 8081,
    [int]$Threads = 0,                 # 0 = 自动 (min(16, 逻辑核/2))
    [int]$Context = 4096,
    [string]$Prompt = '用一句话介绍你自己。',
    [int]$MaxTokens = 128,
    [int]$StartupTimeoutSec = 120,
    [switch]$SkipText,                 # start: 强制不起文本服务（等价 -Mode vision-only/hybrid）
    [switch]$SkipVision,               # start: 只启动文本服务（视觉走本地回退）
    [string]$Proxy = '',               # 可选：--proxy 传给 curl，如 http://127.0.0.1:7890
    [string]$PrebuiltUrl = '',         # 可选：自定义预编译 llama.cpp zip URL（默认用 gh-proxy 镜像）
    [string]$LocalAiDir = '',           # 默认: 脚本所在目录的上一级\local_ai（便携包内置；开发机=仓库父目录）
    [string]$ConfigPath = '',          # 默认 <repo>\Public\config.txt
    [switch]$Force,                    # setup: 强制重新下载/编译
    [bool]$Download = $false,          # setup: 默认不联网（防误触发下载）；首次部署请显式加 -Download
    [switch]$Quiet
)

$ErrorActionPreference = 'Continue'
$ProgressPreference = 'SilentlyContinue'

# ---------------------------------------------------------------- 路径与常量
$script:RepoRoot = Split-Path -Parent (Split-Path -Parent $MyInvocation.MyCommand.Path)
if (-not $script:RepoRoot) { $script:RepoRoot = (Get-Location).Path }
$script:ScriptDir = Split-Path -Parent $MyInvocation.MyCommand.Path
# LocalAiDir：便携包 = <dist>\local_ai（脚本在 <dist>\scripts\ 下）；开发机 = <repo>\..\local_ai。
# 两者都满足 "$PSScriptRoot\..\local_ai"，所以默认优先相对路径；环境变量
# PAPERCLIP_LOCAL_AI_DIR 可显式指定别的目录。
$script:RelLocalAi = [System.IO.Path]::GetFullPath((Join-Path $script:ScriptDir '..\local_ai'))
if (-not $LocalAiDir) {
    $envLocalAi = $env:PAPERCLIP_LOCAL_AI_DIR
    if ($envLocalAi -and (Test-Path (Join-Path $envLocalAi 'bin'))) { $LocalAiDir = $envLocalAi }
    elseif (Test-Path (Join-Path $script:RelLocalAi 'bin')) { $LocalAiDir = $script:RelLocalAi }
    else { $LocalAiDir = $script:RelLocalAi }
}
# 内置包判定：local_ai 就在脚本旁边（便携包）→ 模型算“已内置”，无需下载。
$script:IsBundledLocalAi = ($LocalAiDir.TrimEnd('\') -eq $script:RelLocalAi.TrimEnd('\'))
$script:BinDir = Join-Path $LocalAiDir 'bin'
$script:ModelsDir = Join-Path $LocalAiDir 'models'
$script:SrcDir = Join-Path $LocalAiDir 'src'
$script:BuildDir = Join-Path $LocalAiDir 'build'
$script:SrcZip = Join-Path $LocalAiDir 'llama-src.zip'
$script:UserData = Join-Path $script:RepoRoot 'UserData'
$script:LogDir = Join-Path $script:UserData 'logs'
$script:PidDir = Join-Path $script:UserData 'local_model'
$script:ServerExe = Join-Path $script:BinDir 'llama-server.exe'
if (-not $ConfigPath) { $ConfigPath = Join-Path $script:RepoRoot 'Public\config.txt' }
$script:ConfigPath = $ConfigPath

$script:LlamaSourceUrl = 'https://codeload.github.com/ggml-org/llama.cpp/zip/refs/heads/master'
# 预编译优先：lead 已验证 gh-proxy 镜像可达（24MB，~9 分钟），拿到就有 llama-server.exe，
# 不必等 41MB 源码（codeload 实测 ~20KB/s）再编译。源码编译只作最后兜底。
$script:LlamaPrebuiltZipUrl = 'https://gh-proxy.com/https://github.com/ggml-org/llama.cpp/releases/download/b12441/llama-b12441-bin-win-cpu-x64.zip'
$script:LlamaPrebuiltUrls = @(
    'https://gh-proxy.com/https://github.com/ggml-org/llama.cpp/releases/download/b12441/llama-b12441-bin-win-cpu-x64.zip',
    'https://github.com/ggml-org/llama.cpp/releases/download/b12441/llama-b12441-bin-win-cpu-x64.zip'
)
$script:TextModelId = 'qwen2.5-1.5b-instruct'
$script:VisionModelId = 'smolvlm2-2.2b-instruct'

# ---------------------------------------------------------------- 输出小工具
function Write-Info([string]$msg) { if (-not $Quiet) { Write-Host $msg -ForegroundColor Cyan } }
function Write-Ok([string]$msg) { Write-Host ("[OK]   " + $msg) -ForegroundColor Green }
function Write-Warn2([string]$msg) { Write-Host ("[WARN] " + $msg) -ForegroundColor Yellow }
function Write-Err([string]$msg) { Write-Host ("[FAIL] " + $msg) -ForegroundColor Red }
function Fail([string]$msg, [string]$hint = '') {
    Write-Err $msg
    if ($hint) { Write-Host ("       -> " + $hint) -ForegroundColor Yellow }
    exit 1
}
function Write-Section([string]$title) {
    Write-Host ''
    Write-Host ("=== " + $title + " ===") -ForegroundColor White
}

# ---------------------------------------------------------------- 模型目录表
# expectedMB 用于断点续传完成后的大小校验（约值，按 0.90 容差）。
# 下载顺序：先 modelscope.cn，失败再 hf-mirror.com。
# ModelScope 用 **API 端点**（比 resolve 链接快 ~3 倍，服务端直接回文件）：
#   https://modelscope.cn/api/v1/models/<owner>/<repo>/repo?Revision=master&FilePath=<file>
# 注意：API 端点是签名重定向，**不支持 Range**，因此这些 URL 不做 -C - 续传（脚本已自动判断）。
$script:ModelFiles = @{
    'qwen2.5-0.5b-instruct-q4_k_m.gguf' = @{
        expectedMB = 397
        urls = @(
            'https://modelscope.cn/api/v1/models/Qwen/Qwen2.5-0.5B-Instruct-GGUF/repo?Revision=master&FilePath=qwen2.5-0.5b-instruct-q4_k_m.gguf',
            'https://hf-mirror.com/bartowski/Qwen2.5-0.5B-Instruct-GGUF/resolve/main/Qwen2.5-0.5B-Instruct-Q4_K_M.gguf'
        )
    }
    'qwen2.5-1.5b-instruct-q4_k_m.gguf' = @{
        expectedMB = 1065
        urls = @(
            'https://modelscope.cn/api/v1/models/Qwen/Qwen2.5-1.5B-Instruct-GGUF/repo?Revision=master&FilePath=qwen2.5-1.5b-instruct-q4_k_m.gguf',
            'https://hf-mirror.com/bartowski/Qwen2.5-1.5B-Instruct-GGUF/resolve/main/Qwen2.5-1.5B-Instruct-Q4_K_M.gguf'
        )
    }
    'qwen2.5-3b-instruct-q4_k_m.gguf' = @{
        expectedMB = 1914
        urls = @(
            'https://modelscope.cn/api/v1/models/Qwen/Qwen2.5-3B-Instruct-GGUF/repo?Revision=master&FilePath=qwen2.5-3b-instruct-q4_k_m.gguf',
            'https://hf-mirror.com/bartowski/Qwen2.5-3B-Instruct-GGUF/resolve/main/Qwen2.5-3B-Instruct-Q4_K_M.gguf'
        )
    }
    'smolvlm2-500m-video-instruct-q8_0.gguf' = @{
        expectedMB = 417
        urls = @(
            'https://modelscope.cn/api/v1/models/ggml-org/SmolVLM2-500M-Video-Instruct-GGUF/repo?Revision=master&FilePath=SmolVLM2-500M-Video-Instruct-Q8_0.gguf',
            'https://hf-mirror.com/ggml-org/SmolVLM2-500M-Video-Instruct-GGUF/resolve/main/SmolVLM2-500M-Video-Instruct-Q8_0.gguf'
        )
    }
    'mmproj-smolvlm2-500m-video-instruct-q8_0.gguf' = @{
        expectedMB = 104
        urls = @(
            'https://modelscope.cn/api/v1/models/ggml-org/SmolVLM2-500M-Video-Instruct-GGUF/repo?Revision=master&FilePath=mmproj-SmolVLM2-500M-Video-Instruct-Q8_0.gguf',
            'https://hf-mirror.com/ggml-org/SmolVLM2-500M-Video-Instruct-GGUF/resolve/main/mmproj-SmolVLM2-500M-Video-Instruct-Q8_0.gguf'
        )
    }
    'smolvlm2-2.2b-instruct-q4_k_m.gguf' = @{
        expectedMB = 1061
        urls = @(
            'https://modelscope.cn/api/v1/models/ggml-org/SmolVLM2-2.2B-Instruct-GGUF/repo?Revision=master&FilePath=SmolVLM2-2.2B-Instruct-Q4_K_M.gguf',
            'https://hf-mirror.com/ggml-org/SmolVLM2-2.2B-Instruct-GGUF/resolve/main/SmolVLM2-2.2B-Instruct-Q4_K_M.gguf'
        )
    }
    'mmproj-smolvlm2-2.2b-q8_0.gguf' = @{
        expectedMB = 565
        urls = @(
            'https://modelscope.cn/api/v1/models/ggml-org/SmolVLM2-2.2B-Instruct-GGUF/repo?Revision=master&FilePath=mmproj-SmolVLM2-2.2B-Instruct-Q8_0.gguf',
            'https://hf-mirror.com/ggml-org/SmolVLM2-2.2B-Instruct-GGUF/resolve/main/mmproj-SmolVLM2-2.2B-Instruct-Q8_0.gguf'
        )
    }
    # ---- 强视觉：Qwen2.5-VL-3B（hybrid 默认，中文 OCR/UI/游戏画面都比 SmolVLM2 强很多）----
    # 文件名沿用上游（ModelScope GGUF）+ 小写两种写法都识别（lead 下载的是上游大写名）。
    'Qwen2.5-VL-3B-Instruct-Q4_K_M.gguf' = @{
        expectedMB = 1840
        urls = @(
            'https://modelscope.cn/api/v1/models/ggml-org/Qwen2.5-VL-3B-Instruct-GGUF/repo?Revision=master&FilePath=Qwen2.5-VL-3B-Instruct-Q4_K_M.gguf',
            'https://hf-mirror.com/ggml-org/Qwen2.5-VL-3B-Instruct-GGUF/resolve/main/Qwen2.5-VL-3B-Instruct-Q4_K_M.gguf'
        )
    }
    'mmproj-Qwen2.5-VL-3B-Instruct-f16.gguf' = @{
        expectedMB = 1276
        urls = @(
            'https://modelscope.cn/api/v1/models/ggml-org/Qwen2.5-VL-3B-Instruct-GGUF/repo?Revision=master&FilePath=mmproj-Qwen2.5-VL-3B-Instruct-f16.gguf',
            'https://hf-mirror.com/ggml-org/Qwen2.5-VL-3B-Instruct-GGUF/resolve/main/mmproj-Qwen2.5-VL-3B-Instruct-f16.gguf'
        )
    }
    # ---- 可选更强：Qwen2.5-VL-7B（-ModelSet vl7b，约 5.7GB 文件、RAM ~9-10GB，不默认下载）----
    'Qwen2.5-VL-7B-Instruct-Q4_K_M.gguf' = @{
        expectedMB = 4466
        urls = @(
            'https://modelscope.cn/api/v1/models/ggml-org/Qwen2.5-VL-7B-Instruct-GGUF/repo?Revision=master&FilePath=Qwen2.5-VL-7B-Instruct-Q4_K_M.gguf',
            'https://hf-mirror.com/ggml-org/Qwen2.5-VL-7B-Instruct-GGUF/resolve/main/Qwen2.5-VL-7B-Instruct-Q4_K_M.gguf'
        )
    }
    'mmproj-Qwen2.5-VL-7B-Instruct-f16.gguf' = @{
        expectedMB = 1291
        urls = @(
            'https://modelscope.cn/api/v1/models/ggml-org/Qwen2.5-VL-7B-Instruct-GGUF/repo?Revision=master&FilePath=mmproj-Qwen2.5-VL-7B-Instruct-f16.gguf',
            'https://hf-mirror.com/ggml-org/Qwen2.5-VL-7B-Instruct-GGUF/resolve/main/mmproj-Qwen2.5-VL-7B-Instruct-f16.gguf'
        )
    }
    # ---- 可选：MiniCPM-V 2.6（OCR 很强但 8B 很慢，仅标注用；-ModelSet minicpm）----
    'minicpm-v-2_6-q4_k_m.gguf' = @{
        expectedMB = 4464
        urls = @(
            'https://modelscope.cn/api/v1/models/OpenBMB/MiniCPM-V-2_6-gguf/repo?Revision=master&FilePath=ggml-model-Q4_K_M.gguf',
            'https://hf-mirror.com/openbmb/MiniCPM-V-2_6-gguf/resolve/main/ggml-model-Q4_K_M.gguf'
        )
    }
    'mmproj-minicpm-v-2_6-f16.gguf' = @{
        expectedMB = 996
        urls = @(
            'https://modelscope.cn/api/v1/models/OpenBMB/MiniCPM-V-2_6-gguf/repo?Revision=master&FilePath=mmproj-model-f16.gguf',
            'https://hf-mirror.com/openbmb/MiniCPM-V-2_6-gguf/resolve/main/mmproj-model-f16.gguf'
        )
    }
}

# 档位 → 文本模型 / 视觉模型 / 视觉投影器（数组 = 文件名候选，第一个是下载用的规范名）
# 视觉：vl3b/quality 用 Qwen2.5-VL-3B（强）；tiny/balanced 保留 SmolVLM2（小/旧）。
$script:ModelSets = @{
    tiny = @{
        label = 'tiny（0.5B 文本 + SmolVLM2-500M 视觉，最快/最省内存）'
        textFiles = @('qwen2.5-0.5b-instruct-q4_k_m.gguf')
        textId = 'qwen2.5-0.5b-instruct'
        visionFiles = @('smolvlm2-500m-video-instruct-q8_0.gguf')
        visionId = 'smolvlm2-500m-video-instruct'
        mmprojFiles = @('mmproj-smolvlm2-500m-video-instruct-q8_0.gguf')
        ramGB = '~1.2'
    }
    balanced = @{
        label = 'balanced（1.5B 文本 + SmolVLM2-2.2B 视觉；full-local 默认）'
        textFiles = @('qwen2.5-1.5b-instruct-q4_k_m.gguf')
        textId = 'qwen2.5-1.5b-instruct'
        visionFiles = @('smolvlm2-2.2b-instruct-q4_k_m.gguf')
        visionId = 'smolvlm2-2.2b-instruct'
        mmprojFiles = @('mmproj-smolvlm2-2.2b-q8_0.gguf')
        ramGB = '~5.8'
    }
    vl3b = @{
        label = 'vl3b（Qwen2.5-VL-3B 强视觉；hybrid/vision-only 默认，语言走云 API）'
        textFiles = @('qwen2.5-1.5b-instruct-q4_k_m.gguf')
        textId = 'qwen2.5-1.5b-instruct'
        visionFiles = @('Qwen2.5-VL-3B-Instruct-Q4_K_M.gguf', 'qwen2.5-vl-3b-instruct-q4_k_m.gguf')
        visionId = 'qwen2.5-vl-3b'
        mmprojFiles = @('mmproj-Qwen2.5-VL-3B-Instruct-f16.gguf', 'mmproj-qwen2.5-vl-3b-f16.gguf')
        ramGB = '~4（视觉）'
    }
    quality = @{
        label = 'quality（3B 文本 + Qwen2.5-VL-3B 强视觉，full-local 更准/更慢）'
        textFiles = @('qwen2.5-3b-instruct-q4_k_m.gguf')
        textId = 'qwen2.5-3b-instruct'
        visionFiles = @('Qwen2.5-VL-3B-Instruct-Q4_K_M.gguf', 'qwen2.5-vl-3b-instruct-q4_k_m.gguf')
        visionId = 'qwen2.5-vl-3b'
        mmprojFiles = @('mmproj-Qwen2.5-VL-3B-Instruct-f16.gguf', 'mmproj-qwen2.5-vl-3b-f16.gguf')
        ramGB = '~6'
    }
    vl7b = @{
        label = 'vl7b（可选：Qwen2.5-VL-7B 视觉，更强但 RAM ~9-10GB，16GB 机器吃紧）'
        textFiles = @('qwen2.5-3b-instruct-q4_k_m.gguf')
        textId = 'qwen2.5-3b-instruct'
        visionFiles = @('Qwen2.5-VL-7B-Instruct-Q4_K_M.gguf')
        visionId = 'qwen2.5-vl-7b'
        mmprojFiles = @('mmproj-Qwen2.5-VL-7B-Instruct-f16.gguf')
        ramGB = '~10（视觉）'
    }
    minicpm = @{
        label = 'minicpm（MiniCPM-V 2.6 8B：OCR/中英文很强，但 CPU 很慢，仅标注用）'
        textFiles = @('qwen2.5-3b-instruct-q4_k_m.gguf')
        textId = 'qwen2.5-3b-instruct'
        visionFiles = @('minicpm-v-2_6-q4_k_m.gguf')
        visionId = 'minicpm-v-2.6'
        mmprojFiles = @('mmproj-minicpm-v-2_6-f16.gguf')
        ramGB = '~8（视觉）'
    }
}

# 档位附加信息（status / list-models / 文档用）：内存需求(GB)、速度预期、适用场景。
$script:TierInfo = @{
    tiny     = @{ ramNeedGB = 2;  speed = '最快：单问约 2–4s（SmolVLM2-500M Q8）'; use = '老机器/简单画面识别' }
    balanced = @{ ramNeedGB = 3;  speed = '较快：单问约 5–10s（SmolVLM2-2.2B Q4）'; use = '轻量日常/省内存' }
    vl3b     = @{ ramNeedGB = 6;  speed = '实测单问 2–12s（RSS 4.6GB；中文 UI/验证码/表格准确）'; use = '推荐（内置默认）' }
    quality  = @{ ramNeedGB = 8;  speed = '视觉同 vl3b + 本地 3B 文本（仅 full-local）'; use = '完全离线' }
    vl7b     = @{ ramNeedGB = 12; speed = '约 1.5–2x 于 3B，单问约 5–20s（CPU 很慢，≥16GB 内存再选）'; use = '更强画面理解' }
    minicpm  = @{ ramNeedGB = 10; speed = 'CPU 很慢：单问约 10–30s（8B，OCR 很强）'; use = '仅标注/离线 OCR' }
}

function Get-TierInfo([string]$name) {
    if ($script:TierInfo.ContainsKey($name)) { return $script:TierInfo[$name] }
    return @{ ramNeedGB = 4; speed = '未知'; use = '' }
}

# 返回生效模式（vision-only 归一为 hybrid 的语义，但保留区分用于提示）
function Get-EffectiveMode() {
    if ($Mode -eq 'vision-only') { return 'hybrid' }
    return $Mode
}

# -ModelSet auto → 按模式选档位：hybrid/vision-only 用 vl3b，full-local 用 balanced。
function Resolve-ModelSetName() {
    if ($ModelSet -ne 'auto') { return $ModelSet }
    if ((Get-EffectiveMode) -eq 'full-local') { return 'balanced' }
    return 'vl3b'
}

function Get-ModelSet([string]$name) {
    if (-not $script:ModelSets.ContainsKey($name)) { Fail ("未知档位: " + $name) }
    return $script:ModelSets[$name]
}

# 在候选文件名里找已存在的模型文件；返回路径或 ''（兼容上游大写/脚本小写两种命名）。
function Resolve-ModelPath([string[]]$names) {
    foreach ($n in $names) {
        $p = Join-Path $script:ModelsDir $n
        if (Test-Path $p) { return $p }
    }
    return ''
}

function Get-EffectiveThreads() {
    if ($Threads -gt 0) { return $Threads }
    $logical = [Environment]::ProcessorCount
    $t = [int]([Math]::Floor($logical / 2))
    if ($t -gt 16) { $t = 16 }
    if ($t -lt 2) { $t = 2 }
    return $t
}

function Test-Cmd([string]$name) {
    return [bool](Get-Command $name -ErrorAction SilentlyContinue)
}

# llama-server 的 /v1/models 返回的是模型文件的绝对路径；显示时只取文件名。
function Get-FriendlyModel([string]$id) {
    if (-not $id) { return '' }
    if ($id -match '[\\/]') {
        try { return (Split-Path $id -Leaf) } catch { return $id }
    }
    return $id
}

# ---------------------------------------------------------------- 下载锁
# 防止多个 local_model.ps1 实例同时下载（并发会互相抢带宽并写坏 .part）。
# 锁文件: local_ai\dl\.download.lock（JSON: pid/started/action）；失效锁（PID 不在）自动清理。
function Get-DownloadLockPath() { return (Join-Path (Join-Path $LocalAiDir 'dl') '.download.lock') }

function Enter-DownloadLock() {
    $dlDir = Join-Path $LocalAiDir 'dl'
    New-Item -ItemType Directory -Force $dlDir | Out-Null
    $lock = Get-DownloadLockPath
    if (Test-Path $lock) {
        $ownerPid = 0
        $started = ''
        try {
            $info = Get-Content $lock -Raw -Encoding UTF8 | ConvertFrom-Json
            if ($info.pid) { $ownerPid = [int]$info.pid }
            if ($info.started) { $started = [string]$info.started }
        } catch {}
        $alive = $false
        if ($ownerPid -gt 0) { $alive = [bool](Get-Process -Id $ownerPid -ErrorAction SilentlyContinue) }
        $ageMin = ((Get-Date) - (Get-Item $lock).LastWriteTime).TotalMinutes
        if ($alive -and $ageMin -lt 120) {
            Fail ("另一个 local_model.ps1 正在下载（锁: " + $lock + "，PID=" + $ownerPid + "，开始于 " + $started + "）") `
                "等它结束；确认没有下载进程后可删除该锁文件再重试"
        }
        Write-Warn2 ("清理失效下载锁（PID=" + $ownerPid + " 已不存在）")
        Remove-Item $lock -Force -ErrorAction SilentlyContinue
    }
    try {
        $fs = [System.IO.File]::Open($lock, [System.IO.FileMode]::CreateNew,
            [System.IO.FileAccess]::Write, [System.IO.FileShare]::None)
        $sw = New-Object System.IO.StreamWriter($fs)
        $sw.WriteLine((@{ pid = $PID; started = (Get-Date).ToString('s'); action = $Action } | ConvertTo-Json -Compress))
        $sw.Flush()
        $sw.Close()
        $fs.Close()
    } catch {
        Fail ("无法创建下载锁: " + $lock) "确认 local_ai 目录可写，或删除锁文件后重试"
    }
    return $lock
}

function Exit-DownloadLock([string]$lockPath) {
    if ($lockPath -and (Test-Path $lockPath)) { Remove-Item $lockPath -Force -ErrorAction SilentlyContinue }
}

# ---------------------------------------------------------------- 通用下载
# 注意：下载必须单文件顺序进行（本机实测多个 curl 并发时每个被压到 ~50KB/s，
# 且多写者会写坏同一个 .part 文件）。下面所有下载都用 .part 临时文件，校验大小后才改名。
function Get-CurlArgs([string]$url, [string]$outFile, [bool]$resume) {
    $args = @('-L', '--fail', '--retry', '8', '--retry-delay', '2', '--connect-timeout', '30', '-sS', '-o', $outFile)
    if ($resume) { $args += @('-C', '-') }
    if ($Proxy) { $args += @('--proxy', $Proxy) }
    $args += $url
    return $args
}

# 下载一个文件（支持断点续传 + 进度显示；服务器不支持 Range 时自动从头重下一次）。
function Invoke-Download([string]$url, [string]$dest, [int64]$minBytes, [string]$label) {
    $part = $dest + '.part'
    # ModelScope API 端点是签名重定向、不支持 Range：不做 -C - 续传（会 403/416），直接从头下。
    $isSignedApi = $url -match '/api/v1/models/'
    if ($isSignedApi -and (Test-Path $part)) {
        Remove-Item $part -Force -ErrorAction SilentlyContinue
    }
    if (Test-Path $dest) {
        if ((Get-Item $dest).Length -ge $minBytes) { return $true }
        Remove-Item $dest -Force -ErrorAction SilentlyContinue
    }
    $errFile = $part + '.err'
    for ($try = 0; $try -lt 2; $try++) {
        $resume = ($try -eq 0) -and (-not $isSignedApi) -and (Test-Path $part) -and ((Get-Item $part).Length -gt 0)
        Write-Host ("      下载 " + $label + " ..." + $(if ($resume) { '（续传）' } else { '' }))
        $curlArgs = Get-CurlArgs -url $url -outFile $part -resume $resume
        $proc = Start-Process -FilePath 'curl.exe' -ArgumentList $curlArgs -PassThru -WindowStyle Hidden `
            -RedirectStandardError $errFile
        $lastSize = 0
        $lastTime = Get-Date
        $sw = [System.Diagnostics.Stopwatch]::StartNew()
        while (-not $proc.HasExited) {
            Start-Sleep -Milliseconds 1500
            $size = 0
            if (Test-Path $part) { $size = (Get-Item $part).Length }
            $now = Get-Date
            $dt = ($now - $lastTime).TotalSeconds
            if ($dt -gt 0 -and -not $Quiet) {
                $inst = (($size - $lastSize) / 1MB) / $dt
                $avg = ($size / 1MB) / [Math]::Max($sw.Elapsed.TotalSeconds, 0.001)
                Write-Host ("`r      {0:N0} MB  ({1:N1} MB/s 瞬时 / {2:N1} MB/s 平均)      " -f ($size / 1MB), $inst, $avg) -NoNewline
            }
            $lastSize = $size
            $lastTime = $now
            if ($proc.HasExited) { break }
        }
        if (-not $Quiet) { Write-Host '' }
        $code = $proc.ExitCode
        $finalSize = 0
        if (Test-Path $part) { $finalSize = (Get-Item $part).Length }
        if ($code -eq 0 -and $finalSize -ge $minBytes) {
            Move-Item $part $dest -Force -ErrorAction SilentlyContinue
            Remove-Item $errFile -Force -ErrorAction SilentlyContinue
            Write-Ok ("已下载 " + $label + "（" + [Math]::Round($finalSize / 1MB, 1) + " MB）")
            return $true
        }
        $tail = ''
        if (Test-Path $errFile) { $tail = ((Get-Content $errFile -Tail 2 -ErrorAction SilentlyContinue) -join ' | ') }
        if ($try -eq 0 -and $resume) {
            # codeload / gh-proxy 等不支持 Range：续传会报 curl(33)，从头重下一次
            Write-Warn2 ("续传失败（服务器可能不支持断点续传），从头重新下载: " + $tail)
            Remove-Item $part -Force -ErrorAction SilentlyContinue
            continue
        }
        Write-Warn2 ("下载失败（exit=" + $code + " size=" + $finalSize + "）：" + $tail)
        return $false
    }
    return $false
}

# 依次尝试镜像 URL；全部失败时给出可执行的修复建议。
function Get-ModelFile([string]$fileName) {
    $def = $script:ModelFiles[$fileName]
    if (-not $def) { Fail ("模型目录表中没有文件: " + $fileName) }
    $dest = Join-Path $script:ModelsDir $fileName
    $minBytes = [int64]($def.expectedMB * 0.90 * 1MB)
    if ((Test-Path $dest) -and ((Get-Item $dest).Length -ge $minBytes)) {
        Write-Ok ("模型已存在: " + $fileName + "（" + [Math]::Round((Get-Item $dest).Length / 1MB, 1) + " MB）")
        return $true
    }
    if (-not $Download) {
        Write-Err ("缺少模型且已禁用下载: " + $fileName)
        Write-Host ("       -> 去掉 -Download:`$false 让脚本下载，或手动放到: " + $dest) -ForegroundColor Yellow
        return $false
    }
    if ($Force -and (Test-Path $dest)) { Remove-Item $dest -Force -ErrorAction SilentlyContinue }
    foreach ($url in $def.urls) {
        $host2 = ([Uri]$url).Host
        Write-Info ("  尝试镜像: " + $host2)
        if (Invoke-Download -url $url -dest $dest -minBytes $minBytes -label $fileName) { return $true }
        Write-Warn2 ("镜像失败，换下一个: " + $url)
    }
    Write-Err ("无法下载模型: " + $fileName)
    Write-Host ("       -> 手动下载后放到: " + $dest) -ForegroundColor Yellow
    Write-Host ("       -> 或用更小档位先跑通: .\scripts\local_model.ps1 -Action setup -ModelSet tiny") -ForegroundColor Yellow
    Write-Host ("       -> 国内网络建议保持 modelscope.cn 优先（脚本已内置）") -ForegroundColor Yellow
    return $false
}

# ---------------------------------------------------------------- llama.cpp
function Get-LlamaVersion([string]$exePath) {
    if (-not (Test-Path $exePath)) { return '' }
    try {
        $out = & $exePath --version 2>&1
        $line = @($out | Where-Object { "$_".Trim() -ne '' } | Select-Object -First 3) -join ' | '
        return $line.Trim()
    } catch {
        return ''
    }
}

function Find-LlamaSourceDir() {
    if (-not (Test-Path $script:SrcDir)) { return '' }
    # 常见的解压结果：src\llama.cpp-master\CMakeLists.txt
    $direct = Join-Path $script:SrcDir 'CMakeLists.txt'
    if (Test-Path $direct) { return $script:SrcDir }
    $candidates = @(Get-ChildItem $script:SrcDir -Directory -ErrorAction SilentlyContinue |
        Where-Object { Test-Path (Join-Path $_.FullName 'CMakeLists.txt') } |
        Sort-Object Name)
    if ($candidates.Count -gt 0) { return $candidates[0].FullName }
    return ''
}

function Install-LlamaCpp() {
    Write-Section "llama.cpp（本地推理引擎）"
    $ver = Get-LlamaVersion $script:ServerExe
    if ($ver -and -not $Force) {
        Write-Ok ("llama-server 已存在，跳过安装/编译: " + $ver)
        return $true
    }
    # 顺序：预编译 zip（快）→ 源码编译（慢，最后兜底）。
    if (-not $Force) {
        $preVer = Install-LlamaCppPrebuilt
        if ($preVer) { return $true }
    }
    Write-Info "预编译不可用，改为从源码编译（41MB 源码 + 3-10 分钟编译）..."
    foreach ($tool in @('curl.exe', 'tar.exe', 'cmake', 'ninja', 'g++')) {
        if (-not (Test-Cmd $tool)) {
            Fail ("缺少构建工具: " + $tool,
                "setup 需要 curl/tar/cmake/ninja/g++（MinGW）在 PATH；本仓库开发机直接可用")
        }
    }
    New-Item -ItemType Directory -Force $script:BinDir, $script:ModelsDir, $script:SrcDir | Out-Null

    # 1) 源码 zip
    $needSource = -not (Test-Path $script:SrcZip) -or $Force
    if ($needSource) {
        if (-not $Download) {
            Fail "缺少 llama.cpp 二进制/源码，且已禁用下载（-Download:`$false）" `
                ("手动放置预编译 zip 到 " + (Join-Path $LocalAiDir 'dl\llama-cpu.zip') + "，或去掉 -Download:`$false")
        }
        $ok = $false
        for ($attempt = 1; $attempt -le 2 -and -not $ok; $attempt++) {
            $ok = Invoke-Download -url $script:LlamaSourceUrl -dest $script:SrcZip -minBytes ([int64](20 * 1MB)) -label 'llama.cpp master 源码 zip'
            if (-not $ok -and (Test-Path ($script:SrcZip + '.part'))) {
                # 直接下载源很慢（实测 ~20KB/s），提示可手动放置
                Write-Warn2 ("源码下载较慢/失败（实测 codeload ~20KB/s，41MB 约 35 分钟）")
            }
        }
        if (-not $ok) {
            Fail "llama.cpp 源码下载失败",
                ("可手动下载后放到: " + $script:SrcZip + "（或解压到 " + $script:SrcDir + "），然后重跑 -Action setup")
        }
    } else {
        Write-Ok ("源码 zip 已存在: " + $script:SrcZip)
    }

    # 2) 解压
    $srcRoot = Find-LlamaSourceDir
    if (-not $srcRoot) {
        Write-Info "解压源码 ..."
        if (Test-Path $script:SrcDir) { Remove-Item $script:SrcDir -Recurse -Force -ErrorAction SilentlyContinue }
        New-Item -ItemType Directory -Force $script:SrcDir | Out-Null
        $tarErr = & tar.exe -xf $script:SrcZip -C $script:SrcDir 2>&1
        if ($LASTEXITCODE -ne 0) {
            Fail "源码解压失败（zip 可能损坏）" ("$tarErr；删除 " + $script:SrcZip + " 后重跑 -Action setup")
        }
        $srcRoot = Find-LlamaSourceDir
        if (-not $srcRoot) { Fail "解压后找不到 CMakeLists.txt" ("检查 " + $script:SrcDir) }
    }
    Write-Ok ("源码目录: " + $srcRoot)

    # 3) cmake 配置 + 编译
    Write-Info ("cmake 配置（Release, AVX2, 静态库, 无 curl）...")
    $cfgArgs = @(
        '-S', $srcRoot,
        '-B', $script:BuildDir,
        '-G', 'Ninja',
        '-DCMAKE_BUILD_TYPE=Release',
        '-DLLAMA_CURL=OFF',
        '-DGGML_NATIVE=OFF',
        '-DGGML_AVX2=ON',
        '-DGGML_AVX=ON',
        '-DBUILD_SHARED_LIBS=OFF'
    )
    $cfgOut = & cmake @cfgArgs 2>&1
    if ($LASTEXITCODE -ne 0) {
        $tail = (@($cfgOut | Select-Object -Last 15) -join "`n")
        Fail ("cmake 配置失败") ($tail + "`n       -> 检查 g++/ninja/cmake 版本；或删除 " + $script:BuildDir + " 后重试")
    }
    $jobs = [Math]::Max(4, [Environment]::ProcessorCount - 2)
    Write-Info ("编译 llama-server / llama-cli / llama-mtmd-cli（-j " + $jobs + "，首次约 3-10 分钟）...")
    $buildArgs = @('--build', $script:BuildDir, '-j', "$jobs", '--target', 'llama-server', 'llama-cli', 'llama-mtmd-cli')
    $buildOut = & cmake @buildArgs 2>&1
    if ($LASTEXITCODE -ne 0) {
        # 部分 llama.cpp 版本没有 llama-mtmd-cli 目标，退化为只编译 server + cli
        Write-Warn2 "首次编译失败（可能缺少 llama-mtmd-cli 目标），改为只编译 llama-server / llama-cli"
        $buildArgs = @('--build', $script:BuildDir, '-j', "$jobs", '--target', 'llama-server', 'llama-cli')
        $buildOut = & cmake @buildArgs 2>&1
        if ($LASTEXITCODE -ne 0) {
            $tail = (@($buildOut | Select-Object -Last 20) -join "`n")
            Fail "llama.cpp 编译失败" ($tail + "`n       -> 删 " + $script:BuildDir + " 重跑；或手动按 docs\LOCAL_MODEL.md 编译后放到 " + $script:BinDir)
        }
    }

    # 4) 收集 exe + 依赖 DLL 到 bin
    New-Item -ItemType Directory -Force $script:BinDir | Out-Null
    $found = @()
    foreach ($name in @('llama-server.exe', 'llama-cli.exe', 'llama-mtmd-cli.exe')) {
        $hit = @(Get-ChildItem $script:BuildDir -Recurse -File -Filter $name -ErrorAction SilentlyContinue | Select-Object -First 1)
        if ($hit.Count -gt 0) {
            Copy-Item $hit[0].FullName (Join-Path $script:BinDir $name) -Force
            $found += $name
            # 同目录的运行时 DLL 一起带上（BUILD_SHARED_LIBS=OFF 时通常没有）
            Get-ChildItem $hit[0].DirectoryName -File -Filter '*.dll' -ErrorAction SilentlyContinue | ForEach-Object {
                Copy-Item $_.FullName (Join-Path $script:BinDir $_.Name) -Force
            }
        }
    }
    if (-not (Test-Path $script:ServerExe)) {
        Fail "编译完成但找不到 llama-server.exe" ("请检查 " + $script:BuildDir + "\bin")
    }
    $ver = Get-LlamaVersion $script:ServerExe
    if (-not $ver) { $ver = '(版本号读取失败，但 exe 已就绪)' }
    Write-Ok ("llama.cpp 就绪: " + $ver)
    Write-Ok ("已复制: " + ($found -join ', '))
    return $true
}

# ---------------------------------------------------------------- 模型下载
function Install-Models([string]$setName, [bool]$needText = $true, [bool]$needVision = $true) {
    $set = Get-ModelSet $setName
    Write-Section ("准备模型档位: " + $set.label)
    New-Item -ItemType Directory -Force $script:ModelsDir | Out-Null
    $jobs = @()
    if ($needText) { $jobs += @{ role = '文本'; files = $set.textFiles } }
    if ($needVision) {
        $jobs += @{ role = '视觉'; files = $set.visionFiles }
        $jobs += @{ role = 'mmproj'; files = $set.mmprojFiles }
    }
    $totalMB = 0
    foreach ($job in $jobs) {
        $def = $script:ModelFiles[$job.files[0]]
        if ($def) { $totalMB += $def.expectedMB }
    }
    Write-Info ("本次需要 " + $jobs.Count + " 个文件，合计约 " + [Math]::Round($totalMB / 1024, 1) + " GB（已存在的会跳过）")
    foreach ($job in $jobs) {
        $resolved = Resolve-ModelPath $job.files
        if ($resolved) {
            Write-Ok ("模型已存在（" + $job.role + "）: " + (Split-Path $resolved -Leaf) + "  " + [Math]::Round((Get-Item $resolved).Length / 1MB, 1) + " MB")
            continue
        }
        if (-not $Download) {
            Fail ("缺少" + $job.role + "模型且已禁用下载: " + (Join-Path $script:ModelsDir $job.files[0])) `
                "去掉 -Download:`$false（即显式加 -Download），或手动把模型放到 models 目录后重试"
        }
        if (-not (Get-ModelFile $job.files[0])) {
            Fail ("模型下载未完成（" + $job.role + "）: " + $job.files[0])
        }
    }
    Write-Ok ("档位 " + $setName + " 的模型已就绪")
    return $true
}

# ---------------------------------------------------------------- 进程/健康
function Get-Health([int]$p) {
    $result = [pscustomobject]@{ ok = $false; models = @(); error = '' }
    try {
        $resp = Invoke-RestMethod -Uri ("http://127.0.0.1:" + $p + "/v1/models") -TimeoutSec 3 -UseBasicParsing -ErrorAction Stop
        $result.ok = $true
        $ids = @()
        foreach ($d in @($resp.data)) { if ($d -and $d.id) { $ids += [string]$d.id } }
        $result.models = $ids
    } catch {
        $result.error = $_.Exception.Message
    }
    return $result
}

function Get-ListeningPid([int]$p) {
    $conn = Get-NetTCPConnection -LocalPort $p -State Listen -ErrorAction SilentlyContinue | Select-Object -First 1
    if ($conn) { return [int]$conn.OwningProcess }
    return 0
}

function Get-MetaPath([string]$kind) { return (Join-Path $script:PidDir ($kind + '.json')) }
function Get-PidPath([string]$kind) { return (Join-Path $script:PidDir ($kind + '.pid')) }

function Read-Meta([string]$kind) {
    $path = Get-MetaPath $kind
    if (-not (Test-Path $path)) { return $null }
    try { return (Get-Content $path -Raw -Encoding UTF8 | ConvertFrom-Json) } catch { return $null }
}

function Save-Meta([string]$kind, [int]$procId, [string]$exe, [int]$p, [string]$modelFile, [string]$logPath) {
    New-Item -ItemType Directory -Force $script:PidDir | Out-Null
    $meta = [ordered]@{
        kind = $kind
        pid = $procId
        port = $p
        exe = $exe
        model = $modelFile
        modelSet = (Resolve-ModelSetName)
        startedAt = (Get-Date).ToString('s')
        log = $logPath
    }
    ($meta | ConvertTo-Json) | Set-Content -Path (Get-MetaPath $kind) -Encoding UTF8
    ("$procId") | Set-Content -Path (Get-PidPath $kind) -Encoding ASCII
}

function Remove-Meta([string]$kind) {
    Remove-Item (Get-MetaPath $kind) -Force -ErrorAction SilentlyContinue
    Remove-Item (Get-PidPath $kind) -Force -ErrorAction SilentlyContinue
}

# ---------------------------------------------------------------- setup
# setup 阶段 4：把源码/编译工具、模型、版本信息汇总打印出来。
function Invoke-Setup() {
    $effMode = Get-EffectiveMode
    $setName = Resolve-ModelSetName
    $set = Get-ModelSet $setName
    $needText = ($effMode -eq 'full-local')
    $needVision = ($effMode -ne 'cloud')
    Write-Section ("Paperclip 本地模型部署（模式: " + $Mode + "，档位: " + $setName + "）")
    Write-Info ("local_ai 目录: " + $LocalAiDir)
    Write-Info ("档位说明: " + $set.label)
    Write-Info ("预计内存: " + $set.ramGB)
    if ($effMode -eq 'cloud') {
        Write-Ok "cloud 模式不需要本地模型/llama.cpp（语言与视觉都走云 API）；如要 hybrid 请用 -Mode hybrid"
        exit 0
    }
    Write-Info ("本模式需要: " + $(if ($needText) { '文本 + 视觉（full-local）' } else { '视觉 8081（hybrid：语言走云）' }))
    Write-Info "下载镜像优先级: modelscope.cn API 端点（实测 1.2-3.2MB/s） → hf-mirror.com（~100KB/s）"
    New-Item -ItemType Directory -Force $LocalAiDir, $script:BinDir, $script:ModelsDir, $script:SrcDir, $script:LogDir, $script:PidDir | Out-Null

    $lockPath = $null
    if ($Download) {
        $lockPath = Enter-DownloadLock
        Write-Info "下载策略: 单文件顺序下载（单连接）；多文件并发会互相抢带宽并写坏 .part（已加锁，防多实例）"
    } else {
        Write-Warn2 "默认不联网下载（-Download 未开启）：只检测已有文件（缺文件会失败并提示）"
    }
    if (-not (Install-LlamaCpp)) { exit 1 }
    if (-not (Install-Models $setName $needText $needVision)) { exit 1 }
    if ($lockPath) { Exit-DownloadLock $lockPath }

    Write-Section "setup 完成"
    $ver = Get-LlamaVersion $script:ServerExe
    Write-Host ("  llama-server : " + $ver)
    Write-Host ("  bin 目录     : " + $script:BinDir)
    $summaryFiles = @()
    if ($needText) { $summaryFiles += $set.textFiles }
    if ($needVision) { $summaryFiles += $set.visionFiles; $summaryFiles += $set.mmprojFiles }
    $seenPaths = @{}
    foreach ($names in $summaryFiles) {
        $p = Resolve-ModelPath $names
        if ($p -and -not $seenPaths.ContainsKey($p)) {
            $seenPaths[$p] = $true
            Write-Host ("  模型         : " + (Split-Path $p -Leaf) + "  " + [Math]::Round((Get-Item $p).Length / 1MB, 1) + " MB")
        }
    }
    Write-Host ''
    Write-Host "下一步：" -ForegroundColor Cyan
    Write-Host ("  .\scripts\local_model.ps1 -Action start -Mode " + $(if ($needText) { 'full-local' } else { 'hybrid' }) + "   # 启动本地" + $(if ($needText) { '文本+视觉' } else { '视觉' }) + "服务")
    Write-Host ("  .\scripts\local_model.ps1 -Action config -Mode " + $(if ($needText) { 'full-local' } else { 'hybrid' }) + "  # 写配置路由（先备份）")
    Write-Host "  .\scripts\local_model.ps1 -Action status   # 查看状态"
    exit 0
}

# ---------------------------------------------------------------- 预编译兜底
function Install-LlamaCppPrebuilt() {
    Write-Info "尝试预编译 llama.cpp（CPU 版，含 AVX2 运行时调度；约 24MB）..."
    # 优先复用已经下好的 zip（lead 的后台下载放在 local_ai\dl\llama-cpu.zip）
    $zipPath = Join-Path $LocalAiDir 'llama-prebuilt.zip'
    $existing = @(
        (Join-Path $LocalAiDir 'dl\llama-cpu.zip'),
        $zipPath
    )
    $reused = $false
    foreach ($z in $existing) {
        if ((Test-Path $z) -and ((Get-Item $z).Length -gt (15 * 1MB))) {
            if ($z -ne $zipPath) { Copy-Item $z $zipPath -Force }
            Write-Ok ("复用已有预编译包: " + $z + "（" + [Math]::Round((Get-Item $z).Length / 1MB, 1) + " MB）")
            $reused = $true
            break
        }
    }
    if (-not $reused) {
        if (-not $Download) {
            Write-Warn2 "已禁用下载（-Download:`$false），且没有可复用的预编译 zip，跳过"
            return ''
        }
        $urls = $script:LlamaPrebuiltUrls
        if ($PrebuiltUrl) { $urls = @($PrebuiltUrl) }
        $ok = $false
        foreach ($url in $urls) {
            $host2 = ''
            try { $host2 = ([Uri]$url).Host } catch {}
            Write-Info ("  预编译镜像: " + $host2)
            if (Invoke-Download -url $url -dest $zipPath -minBytes ([int64](15 * 1MB)) -label 'llama.cpp 预编译 zip') {
                $ok = $true
                break
            }
        }
        if (-not $ok -or -not (Test-Path $zipPath)) { return '' }
    }
    $tmp = Join-Path $LocalAiDir 'prebuilt-tmp'
    Remove-Item $tmp -Recurse -Force -ErrorAction SilentlyContinue
    New-Item -ItemType Directory -Force $tmp | Out-Null
    $tarOut = & tar.exe -xf $zipPath -C $tmp 2>&1
    if ($LASTEXITCODE -ne 0) {
        Write-Warn2 ("预编译包解压失败: " + ($tarOut -join ' '))
        return ''
    }
    New-Item -ItemType Directory -Force $script:BinDir | Out-Null
    $copied = 0
    Get-ChildItem $tmp -Recurse -File -ErrorAction SilentlyContinue |
        Where-Object { $_.Extension -eq '.exe' -or $_.Extension -eq '.dll' } |
        ForEach-Object {
            Copy-Item $_.FullName (Join-Path $script:BinDir $_.Name) -Force
            $copied++
        }
    Remove-Item $tmp -Recurse -Force -ErrorAction SilentlyContinue
    $ver = Get-LlamaVersion $script:ServerExe
    if ($ver) {
        Write-Ok ("预编译 llama.cpp 就绪: " + $ver + "（复制 " + $copied + " 个文件到 " + $script:BinDir + "）")
        return $ver
    }
    Write-Warn2 "预编译包中没找到可用的 llama-server.exe，继续源码编译兜底"
    return ''
}

# ---------------------------------------------------------------- 启动服务
function Assert-ModelFile([string[]]$names, [string]$role) {
    $canonical = $names[0]
    $def = $script:ModelFiles[$canonical]
    if (-not $def) { Fail ("内部错误：模型表缺少 " + $canonical) }
    $resolved = Resolve-ModelPath $names
    $minBytes = [int64]($def.expectedMB * 0.90 * 1MB)
    if (-not $resolved) {
        Fail ("模型文件缺失（" + $role + "）: " + (Join-Path $script:ModelsDir $canonical)) `
            ("先运行: .\scripts\local_model.ps1 -Action setup -ModelSet " + (Resolve-ModelSetName))
    }
    $size = (Get-Item $resolved).Length
    if ($size -lt $minBytes) {
        Fail ("模型文件不完整（" + $role + "）: " + $resolved + "（" + [Math]::Round($size / 1MB, 1) + " MB，至少 " + [Math]::Round($minBytes / 1MB, 1) + " MB）") `
            ("重新运行: .\scripts\local_model.ps1 -Action setup -ModelSet " + (Resolve-ModelSetName) + "（支持断点续传）")
    }
    return $resolved
}

function Rotate-Log([string]$path) {
    if (Test-Path $path) {
        $size = (Get-Item $path).Length
        if ($size -gt (10 * 1MB)) {
            $bak = $path + '.' + (Get-Date -Format 'yyyyMMdd-HHmmss') + '.old'
            Move-Item $path $bak -Force -ErrorAction SilentlyContinue
        }
    }
}

function Start-OneServer([string]$kind, [int]$p, [string[]]$argList, [string]$modelFile, [string]$modelId) {
    New-Item -ItemType Directory -Force $script:LogDir, $script:PidDir | Out-Null
    $stdout = Join-Path $script:LogDir ("local_model_" + $kind + ".log")
    $stderr = Join-Path $script:LogDir ("local_model_" + $kind + ".err.log")
    Rotate-Log $stdout
    Rotate-Log $stderr
    $proc = Start-Process -FilePath $script:ServerExe -ArgumentList $argList -PassThru -WindowStyle Hidden `
        -RedirectStandardOutput $stdout -RedirectStandardError $stderr
    if (-not $proc) { Fail ("启动失败: " + $kind) ("检查 " + $script:ServerExe) }
    Save-Meta -kind $kind -procId $proc.Id -exe $script:ServerExe -p $p -modelFile $modelFile -logPath $stdout
    Write-Info ("  已启动 " + $kind + " 服务 PID=" + $proc.Id + " 端口=" + $p + "，等待加载模型（最多 " + $StartupTimeoutSec + "s）...")
    $deadline = (Get-Date).AddSeconds($StartupTimeoutSec)
    $state = 'timeout'
    while ((Get-Date) -lt $deadline) {
        if ($proc.HasExited) { $state = 'exited'; break }
        $h = Get-Health $p
        if ($h.ok) { $state = 'ok'; break }
        Start-Sleep -Milliseconds 1500
    }
    if ($state -eq 'ok') {
        $h = Get-Health $p
        $realModel = $modelId
        if ($h.models.Count -gt 0) { $realModel = Get-FriendlyModel $h.models[0] }
        Write-Ok ("  " + $kind + " 服务就绪: http://127.0.0.1:" + $p + "/v1  模型=" + $realModel + "  PID=" + $proc.Id)
        return $proc
    }
    # 失败：打印日志尾部并清理进程
    $tail = @()
    if (Test-Path $stderr) { $tail = @(Get-Content $stderr -Tail 12 -ErrorAction SilentlyContinue) }
    if ($tail.Count -eq 0 -and (Test-Path $stdout)) { $tail = @(Get-Content $stdout -Tail 12 -ErrorAction SilentlyContinue) }
    if (-not $proc.HasExited) { Stop-Process -Id $proc.Id -Force -ErrorAction SilentlyContinue }
    Remove-Meta $kind
    Write-Err ("  " + $kind + " 服务启动失败（" + $state + "，端口 " + $p + "）")
    if ($tail.Count -gt 0) { Write-Host ("      日志尾部: " + (($tail -join ' | '))) -ForegroundColor DarkYellow }
    Write-Host ("      -> 完整日志: " + $stdout + " / " + $stderr) -ForegroundColor Yellow
    Write-Host ("      -> 常见原因：模型文件不完整、RAM 不足、端口被占用、--mmproj 路径错；可用 -ModelSet tiny 降配") -ForegroundColor Yellow
    Fail ("本地 " + $kind + " 服务启动失败")
}

function Invoke-Start() {
    $effMode = Get-EffectiveMode
    $setName = Resolve-ModelSetName
    $set = Get-ModelSet $setName
    $startText = ($effMode -eq 'full-local')
    $startVision = ($effMode -ne 'cloud')
    if ($SkipText) { $startText = $false }
    if ($SkipVision) { $startVision = $false }
    if ($effMode -eq 'cloud') {
        Fail "cloud 模式不启动任何本地服务" "需要本地视觉请用 -Mode hybrid；纯云直接运行 paperclip.exe 即可"
    }
    if (-not $startText -and -not $startVision) {
        Fail "没有需要启动的服务（-SkipText 与 -SkipVision 同时生效）" "hybrid 只起视觉 8081；full-local 起文本+视觉"
    }
    Write-Section ("启动本地模型服务（模式: " + $Mode + "，档位: " + $setName + "，CPU 推理）")
    if (-not (Test-Path $script:ServerExe)) {
        Fail ("找不到 " + $script:ServerExe) "先运行: .\scripts\local_model.ps1 -Action setup -Mode hybrid -Download"
    }
    $textPath = ''
    $visionPath = ''
    $mmprojPath = ''
    if ($startText) { $textPath = Assert-ModelFile $set.textFiles '文本' }
    if ($startVision) {
        $visionPath = Assert-ModelFile $set.visionFiles '视觉'
        $mmprojPath = Assert-ModelFile $set.mmprojFiles 'mmproj'
    }
    $threads = Get-EffectiveThreads

    # 幂等：所需服务已经健康就跳过
    $textHealth = Get-Health $Port
    $visionHealth = Get-Health $VisionPort
    $textNeededReady = (-not $startText) -or $textHealth.ok
    $visionNeededReady = (-not $startVision) -or $visionHealth.ok
    if ($textNeededReady -and $visionNeededReady) {
        $parts = @()
        if ($startText) { $parts += ("文本 " + $Port) }
        if ($startVision) { $parts += ("视觉 " + $VisionPort) }
        Write-Ok ("所需本地服务已在运行，跳过启动：" + ($parts -join ' + '))
        Write-Host ("  如需重启：.\scripts\local_model.ps1 -Action stop 然后 -Action start -Mode " + $Mode) -ForegroundColor Cyan
        exit 0
    }
    if ((-not $startText) -and $textHealth.ok) {
        Write-Warn2 ("检测到本地文本服务 8080 仍在运行（" + $Mode + " 模式不需要它，会白占 ~1.3GB 内存）；" +
            "如需释放: .\scripts\local_model.ps1 -Action stop 然后 -Action start -Mode " + $Mode)
    }

    $ver = Get-LlamaVersion $script:ServerExe
    Write-Info ("llama-server: " + $ver)
    Write-Info ("线程数: -t " + $threads + "（min(16, 逻辑核/2)，可 -Threads 覆盖）；上下文: -c " + $Context)
    $textArgs = $null
    if ($startText) {
        Write-Info ("文本模型: " + $textPath)
        if (-not $textHealth.ok) {
            $textArgs = @(
                '-m', $textPath, '-c', "$Context", '-t', "$threads",
                '--host', '127.0.0.1', '--port', "$Port", '--no-webui', '--metrics'
            )
            Start-OneServer -kind 'text' -p $Port -argList $textArgs -modelFile (Split-Path $textPath -Leaf) -modelId $set.textId | Out-Null
        } else {
            Write-Ok ("文本服务已在运行（端口 " + $Port + "），跳过")
        }
    } else {
        Write-Info "文本服务: 不启动（hybrid 模式：语言模型走云 API）"
    }
    if ($startVision) {
        Write-Info ("视觉模型: " + $visionPath + "  +  mmproj: " + $mmprojPath)
        if (-not $visionHealth.ok) {
            $visionArgs = @(
                '-m', $visionPath, '--mmproj', $mmprojPath,
                '-c', "$Context", '-t', "$threads",
                '--host', '127.0.0.1', '--port', "$VisionPort", '--no-webui'
            )
            Start-OneServer -kind 'vision' -p $VisionPort -argList $visionArgs -modelFile (Split-Path $visionPath -Leaf) -modelId $set.visionId | Out-Null
        } else {
            Write-Ok ("视觉服务已在运行（端口 " + $VisionPort + "），跳过")
        }
    } else {
        Write-Warn2 "视觉服务不启动（-SkipVision；<vlm> 走本地 CV/OCR 回退）"
    }

    Write-Section "本地服务已就绪"
    if ($startText) {
        Write-Host ("  文本: http://127.0.0.1:" + $Port + "/v1   model=" + $set.textId + "  (no-key)")
    } else {
        Write-Host "  文本: 未启动（语言模型走云 API）" -ForegroundColor Yellow
    }
    if ($startVision) {
        Write-Host ("  视觉: http://127.0.0.1:" + $VisionPort + "/v1   model=" + $set.visionId + "  (no-key)")
    } else {
        Write-Host "  视觉: 未启动（<vlm> 走本地 CV/OCR 回退）" -ForegroundColor Yellow
    }
    Write-Host ''
    Write-Host "下一步：" -ForegroundColor Cyan
    $cfgMode = if ($startText) { 'full-local' } else { 'hybrid' }
    Write-Host ("  .\scripts\local_model.ps1 -Action config -Mode " + $cfgMode + "   # 写配置路由（先备份）")
    Write-Host "  .\scripts\local_model.ps1 -Action status   # 查看端口/模型/RSS/内存"
    if ($startVision) { Write-Host "  .\scripts\local_model.ps1 -Action bench -Mode $Mode   # 视觉 ttft / tok/s 基准" }
    exit 0
}

# ---------------------------------------------------------------- 停止服务
function Invoke-Stop() {
    Write-Section "停止本地模型服务"
    $stopped = @()
    foreach ($kind in @('text', 'vision')) {
        $meta = Read-Meta $kind
        if ($meta -and $meta.pid) {
            $procId = [int]$meta.pid
            $proc = Get-Process -Id $procId -ErrorAction SilentlyContinue
            if ($proc -and $proc.ProcessName -like 'llama-server*') {
                # 先尝试优雅结束（taskkill 不带 /F，发送关闭请求），3 秒不退再强杀
                & taskkill.exe /PID $procId /T 2>&1 | Out-Null
                for ($i = 0; $i -lt 15; $i++) {
                    Start-Sleep -Milliseconds 200
                    if (-not (Get-Process -Id $procId -ErrorAction SilentlyContinue)) { break }
                }
                if (Get-Process -Id $procId -ErrorAction SilentlyContinue) {
                    & taskkill.exe /PID $procId /T /F 2>&1 | Out-Null
                }
                $stopped += ($kind + ":" + $procId)
            }
            Remove-Meta $kind
        }
    }
    # 兜底：任何监听 8080/8081 或命令行带这些端口的 llama-server
    $fallback = 0
    foreach ($p in @($Port, $VisionPort)) {
        $listenPid = Get-ListeningPid $p
        if ($listenPid -gt 0) {
            $proc = Get-Process -Id $listenPid -ErrorAction SilentlyContinue
            if ($proc -and $proc.ProcessName -like 'llama-server*') {
                Stop-Process -Id $listenPid -Force -ErrorAction SilentlyContinue
                $fallback++
                $stopped += ("listen" + $p + ":" + $listenPid)
            }
        }
    }
    foreach ($proc in @(Get-CimInstance Win32_Process -Filter "Name='llama-server.exe'" -ErrorAction SilentlyContinue)) {
        if ($proc.CommandLine -match ('--port\s+(' + $Port + '|' + $VisionPort + ')\b')) {
            Stop-Process -Id $proc.ProcessId -Force -ErrorAction SilentlyContinue
            $fallback++
            $stopped += ("cmdline:" + $proc.ProcessId)
        }
    }
    if ($stopped.Count -gt 0) {
        Write-Ok ("已停止: " + ($stopped -join ', '))
    } else {
        Write-Info "没有正在运行的本地模型服务"
    }
    exit 0
}

# ---------------------------------------------------------------- 状态
function Get-ProcRssMB([int]$procId) {
    $p = Get-Process -Id $procId -ErrorAction SilentlyContinue
    if ($p) { return [Math]::Round($p.WorkingSet64 / 1MB, 0) }
    return 0
}

function Invoke-Status() {
    Write-Section "本地模型状态（llama.cpp / CPU）"
    $ver = Get-LlamaVersion $script:ServerExe
    if ($ver) {
        Write-Host ("  llama-server: " + $ver)
        Write-Host ("  路径        : " + $script:ServerExe)
    } else {
        Write-Warn2 ("llama-server 未安装或不可运行: " + $script:ServerExe)
        Write-Host ("      -> 运行: .\scripts\local_model.ps1 -Action setup") -ForegroundColor Yellow
    }
    $totalRss = 0
    $ports = @{ text = $Port; vision = $VisionPort }
    foreach ($kind in @('text', 'vision')) {
        $p = [int]$ports[$kind]
        $meta = Read-Meta $kind
        $listenPid = Get-ListeningPid $p
        $health = Get-Health $p
        $label = if ($kind -eq 'text') { '文本' } else { '视觉' }
        if ($health.ok) {
            $model = (($health.models | ForEach-Object { Get-FriendlyModel $_ }) -join ', ')
            $rss = if ($listenPid -gt 0) { Get-ProcRssMB $listenPid } else { 0 }
            $totalRss += $rss
            $logPath = if ($meta) { $meta.log } else { '' }
            Write-Host ("  [" + $label + "] http://127.0.0.1:" + $p + "/v1  状态=OK  模型=" + $model + "  PID=" + $listenPid + "  RSS=" + $rss + " MB") -ForegroundColor Green
            if ($meta -and $meta.startedAt) { Write-Host ("         启动时间=" + $meta.startedAt + "  档位=" + $meta.modelSet + "  日志=" + $logPath) -ForegroundColor DarkGray }
        } else {
            $why = if ($health.error) { $health.error } else { '端口未监听' }
            Write-Host ("  [" + $label + "] http://127.0.0.1:" + $p + "/v1  状态=未运行（" + $why + "）") -ForegroundColor Yellow
            $startMode = if ($kind -eq 'text') { 'full-local' } else { 'hybrid' }
            Write-Host ("         启动: .\scripts\local_model.ps1 -Action start -Mode " + $startMode) -ForegroundColor Yellow
        }
    }
    $os = Get-CimInstance Win32_OperatingSystem -ErrorAction SilentlyContinue
    if ($os) {
        $totalGB = [Math]::Round($os.TotalVisibleMemorySize / 1MB, 1)
        $freeGB = [Math]::Round($os.FreePhysicalMemory / 1MB, 1)
        Write-Host ("  系统内存    : 总 " + $totalGB + " GB / 可用 " + $freeGB + " GB")
        if ($freeGB -lt 1.0) {
            Write-Warn2 ("可用内存仅 " + $freeGB + " GB（<1GB）：本地模型加载会吃紧，系统可能变卡；" +
                "hybrid 只需视觉服务（约 4GB），若文本 8080 也在跑可 -Action stop 后 -Action start -Mode hybrid 释放 ~1.3GB")
        }
        $needGB = (Get-TierInfo (Resolve-ModelSetName)).ramNeedGB
        if ($freeGB -lt $needGB) {
            Write-Warn2 ("可用内存 " + $freeGB + " GB 低于当前档位建议的 ≥" + $needGB + " GB：可能卡顿/OOM；" +
                "换小档位见 -Action list-models（tiny/balanced 更省）")
        }
    }
    Write-Host ("  llama-server 总 RSS: " + $totalRss + " MB")
    Write-Host ("  模型目录    : " + $script:ModelsDir)
    $resolvedSetName = Resolve-ModelSetName
    $set = Get-ModelSet $resolvedSetName
    $tierInfo = Get-TierInfo $resolvedSetName
    $tierStatus = Get-TierStatus $resolvedSetName
    $haveText = if ($tierStatus.present -eq 2) { $(if ($script:IsBundledLocalAi) { '内置' } else { '已下载' }) } else { "缺 " + (2 - $tierStatus.present) + "/2" }
    Write-Host ("  当前档位    : " + $resolvedSetName + "（" + $haveText + "）；建议内存 ≥" + $tierInfo.ramNeedGB + " GB")
    Write-Host ("  档位说明    : " + $set.label)
    Write-Host ("  速度预期    : " + $tierInfo.speed)
    $allFiles = @()
    $allFiles += @{ role = '文本'; names = $set.textFiles }
    $allFiles += @{ role = '视觉'; names = $set.visionFiles }
    $allFiles += @{ role = 'mmproj'; names = $set.mmprojFiles }
    foreach ($entry in $allFiles) {
        $fp = Resolve-ModelPath $entry.names
        if ($fp) {
            Write-Host ("    [" + $entry.role + "] " + (Split-Path $fp -Leaf) + "  " + [Math]::Round((Get-Item $fp).Length / 1MB, 1) + " MB")
        } else {
            Write-Host ("    [" + $entry.role + "] （缺失，运行 -Action setup -Mode " + $Mode + " -Download）") -ForegroundColor DarkYellow
        }
    }
    # 配置路由模式推断（hybrid / full-local / cloud）
    $cfgMode = 'cloud'
    if (Test-Path $script:ConfigPath) {
        $cfgText = [System.IO.File]::ReadAllText($script:ConfigPath, [System.Text.Encoding]::UTF8)
        if ($cfgText -match '(?m)^[ \t]*# === HYBRID') { $cfgMode = 'hybrid' }
        elseif ($cfgText -match '(?m)^[ \t]*# === LOCAL MODELS') { $cfgMode = 'full-local' }
        if ($cfgMode -eq 'cloud') {
            Write-Warn2 "Public\config.txt 当前是纯云模式（没有本地/混合路由块）"
            Write-Host ("      -> 推荐: .\scripts\local_model.ps1 -Action config -Mode hybrid（本地强视觉+云语言，先备份 config.txt）") -ForegroundColor Yellow
        } else {
            Write-Ok ("Public\config.txt 路由模式: " + $cfgMode)
        }
        if ($cfgMode -ne 'full-local' -and $totalRss -gt 0) {
            $textHealth = Get-Health $Port
            if ($textHealth.ok) {
                Write-Warn2 ("文本本地服务 8080 在运行，但配置模式是 " + $cfgMode + "（语言走云）；会白占内存，可 -Action stop 后 -Action start -Mode hybrid")
            }
        }
        # 配置期望的视觉模型 vs 8081 实际运行模型（切换/过渡期会有差异）
        $m = [regex]::Match($cfgText, '(?m)^[ \t]*vision[ \t]+local-vl[ \t]+\S+[ \t]+\S+[ \t]+(\S+)')
        if ($m.Success) {
            $expectedVision = $m.Groups[1].Value
            $vh = Get-Health $VisionPort
            if ($vh.ok -and $vh.models.Count -gt 0) {
                $runningName = Get-FriendlyModel $vh.models[0]
                if ($runningName -notmatch [regex]::Escape($expectedVision)) {
                    Write-Warn2 ("配置期望视觉模型 " + $expectedVision + "，但 8081 实际运行 " + $runningName + "（过渡期正常；切换完成后应一致）")
                }
            }
        }
    }
    exit 0
}

# ---------------------------------------------------------------- 推理请求
function Invoke-ChatCompletion([int]$p, [string]$model, [string]$text, [int]$maxTokens) {
    $payload = @{
        model = $model
        messages = @(@{ role = 'user'; content = $text })
        max_tokens = $maxTokens
        temperature = 0.7
        stream = $false
    } | ConvertTo-Json -Depth 8 -Compress
    $tmp = Join-Path $env:TEMP ('pc_local_llm_' + [guid]::NewGuid().ToString('N') + '.json')
    $errFile = $tmp + '.err'
    [System.IO.File]::WriteAllText($tmp, $payload, (New-Object System.Text.UTF8Encoding($false)))
    $url = "http://127.0.0.1:$p/v1/chat/completions"
    $sw = [System.Diagnostics.Stopwatch]::StartNew()
    $raw = & curl.exe -sS --max-time 900 -X POST -H 'Content-Type: application/json' --data-binary ("@" + $tmp) $url 2>$errFile
    $code = $LASTEXITCODE
    $sw.Stop()
    Remove-Item $tmp -Force -ErrorAction SilentlyContinue
    $errText = ''
    if (Test-Path $errFile) { $errText = (Get-Content $errFile -Raw -ErrorAction SilentlyContinue); Remove-Item $errFile -Force -ErrorAction SilentlyContinue }
    $result = [pscustomobject]@{
        ok = $false; elapsedMs = $sw.Elapsed.TotalMilliseconds; text = ''
        promptTokens = 0; completionTokens = 0; error = ''
        promptMs = 0.0; predictedMs = 0.0; predictedN = 0; promptN = 0
    }
    if ($code -ne 0) { $result.error = "curl exit=$code " + $errText; return $result }
    try {
        $json = ($raw -join "`n") | ConvertFrom-Json
        if ($json.error) { $result.error = [string]$json.error.message; return $result }
        if ($json.choices -and $json.choices.Count -gt 0) {
            $result.text = [string]$json.choices[0].message.content
            $result.ok = $true
        } else {
            $result.error = '响应中没有 choices'
            return $result
        }
        if ($json.usage) {
            $result.promptTokens = [int]$json.usage.prompt_tokens
            $result.completionTokens = [int]$json.usage.completion_tokens
        }
        # llama-server 的 timings 比"1-token 探测"更准（prompt_ms 含图片编码/prefill）。
        if ($json.timings) {
            $result.promptMs = [double]$json.timings.prompt_ms
            $result.predictedMs = [double]$json.timings.predicted_ms
            $result.predictedN = [int]$json.timings.predicted_n
            $result.promptN = [int]$json.timings.prompt_n
        }
    } catch {
        $result.error = '响应解析失败: ' + $_.Exception.Message + ' raw=' + (($raw -join ' ').Substring(0, [Math]::Min(200, ($raw -join ' ').Length)))
    }
    return $result
}

function Get-TextModelForBench() {
    $h = Get-Health $Port
    if (-not $h.ok) {
        Fail ("文本模型服务未运行（127.0.0.1:" + $Port + "）") `
            ("本地文本只在 full-local 模式启动：.\scripts\local_model.ps1 -Action start -Mode full-local；" +
             "hybrid 模式（推荐）语言走云 API，请用 -Action bench 测本地视觉")
    }
    if ($h.models.Count -gt 0) { return $h.models[0] }
    return (Get-ModelSet (Resolve-ModelSetName)).textId
}

function Invoke-Chat() {
    Write-Section "本地模型对话测试（文本服务）"
    $model = Get-TextModelForBench
    Write-Info ("模型=" + (Get-FriendlyModel $model) + "  prompt=" + $Prompt + "  max_tokens=" + $MaxTokens)
    $r = Invoke-ChatCompletion -p $Port -model $model -text $Prompt -maxTokens $MaxTokens
    if (-not $r.ok) {
        Fail ("对话请求失败: " + $r.error) "检查 -Action status；或看 UserData\logs\local_model_text.err.log"
    }
    $tokPerSec = 0.0
    if ($r.elapsedMs -gt 0 -and $r.completionTokens -gt 0) { $tokPerSec = $r.completionTokens / ($r.elapsedMs / 1000.0) }
    Write-Ok ("请求成功：总耗时 " + [Math]::Round($r.elapsedMs, 0) + " ms，completion=" + $r.completionTokens + " tokens，速度约 " + [Math]::Round($tokPerSec, 1) + " tok/s")
    Write-Host ("  prompt_tokens=" + $r.promptTokens + "  completion_tokens=" + $r.completionTokens)
    Write-Host ''
    Write-Host "回答：" -ForegroundColor Cyan
    Write-Host $r.text
    exit 0
}

function Invoke-Bench() {
    $textHealth = Get-Health $Port
    $visionHealth = Get-Health $VisionPort
    if (-not $textHealth.ok -and $visionHealth.ok) {
        # hybrid / vision-only：只起了本地视觉服务 → 跑视觉基准
        return Invoke-VisionBench $visionHealth
    }
    Write-Section "本地模型基准测试（CPU，3 个短 prompt）"
    $model = Get-TextModelForBench
    $threads = Get-EffectiveThreads
    $os = Get-CimInstance Win32_OperatingSystem -ErrorAction SilentlyContinue
    $cpuName = (Get-CimInstance Win32_Processor -ErrorAction SilentlyContinue | Select-Object -First 1).Name
    $ver = Get-LlamaVersion $script:ServerExe
    Write-Info ("模型=" + (Get-FriendlyModel $model) + "  线程=" + $threads + "  上下文=" + $Context)

    $cases = @(
        @{ name = '短回答（目标 10 token）'; prompt = '用一句话回答：1+1 等于几？'; max = 10 },
        @{ name = '中等回答（目标 50 token）'; prompt = '列出 3 个常用的 Windows 快捷键，每行一个，不要解释。'; max = 50 },
        @{ name = '长回答（目标 200 token）'; prompt = '用中文简要说明什么是 UI Automation，它在电脑自动操作中起什么作用。'; max = 200 }
    )
    $lines = New-Object System.Collections.Generic.List[string]
    $lines.Add("=== Paperclip 本地模型基准 " + (Get-Date -Format 'yyyy-MM-dd HH:mm:ss') + " ===")
    $lines.Add("llama-server: " + $ver)
    $lines.Add("模型: " + (Get-FriendlyModel $model) + "   线程: " + $threads + "   上下文: " + $Context + "   CPU: " + $cpuName)
    if ($os) { $lines.Add("系统内存: 总 " + [Math]::Round($os.TotalVisibleMemorySize / 1MB, 1) + " GB / 可用 " + [Math]::Round($os.FreePhysicalMemory / 1MB, 1) + " GB") }
    $lines.Add("")
    $lines.Add(("| 用例 | prompt_tokens | ttft(ms, prompt) | completion_tokens | 总耗时(ms) | tok/s |").Replace('|', '|'))
    $lines.Add("|---|---|---|---|---|---|")
    foreach ($case in $cases) {
        $r = Invoke-ChatCompletion -p $Port -model $model -text $case.prompt -maxTokens $case.max
        if (-not $r.ok) {
            Write-Err ("用例失败: " + $case.name + " -> " + $r.error)
            $lines.Add("| " + $case.name + " | - | - | - | - | FAILED: " + $r.error + " |")
            continue
        }
        # ttft：优先用 llama-server timings.prompt_ms（含 prefill；视觉请求含图片编码）；否则用 1-token 探测近似
        $ttft = 0.0
        if ($r.promptMs -gt 0) {
            $ttft = $r.promptMs
        } else {
            $probe = Invoke-ChatCompletion -p $Port -model $model -text $case.prompt -maxTokens 1
            if ($probe.ok) { $ttft = $probe.elapsedMs }
        }
        $tokPerSec = 0.0
        if ($r.predictedMs -gt 0 -and $r.predictedN -gt 0) {
            $tokPerSec = $r.predictedN / ($r.predictedMs / 1000.0)
        } elseif ($r.elapsedMs -gt 0 -and $r.completionTokens -gt 0) {
            $tokPerSec = $r.completionTokens / ($r.elapsedMs / 1000.0)
        }
        Write-Host ("  " + $case.name)
        Write-Host ("    ttft≈" + [Math]::Round($ttft, 0) + " ms   completion=" + $r.completionTokens + " tokens   总耗时=" + [Math]::Round($r.elapsedMs, 0) + " ms   速度≈" + [Math]::Round($tokPerSec, 1) + " tok/s")
        $lines.Add("| " + $case.name + " | " + $r.promptTokens + " | " + [Math]::Round($ttft, 0) + " | " + $r.completionTokens + " | " + [Math]::Round($r.elapsedMs, 0) + " | " + [Math]::Round($tokPerSec, 1) + " |")
    }
    $lines.Add("")
    $lines.Add("说明：ttft = llama-server timings.prompt_ms（含 prefill；无 timings 时用 1-token 探测近似）；tok/s = predicted_n / predicted_ms。")
    New-Item -ItemType Directory -Force $script:UserData | Out-Null
    $benchFile = Join-Path $script:UserData 'bench_local_llm.txt'
    Add-Content -Path $benchFile -Value ($lines -join "`r`n") -Encoding UTF8
    Write-Ok ("基准结果已写入: " + $benchFile)
    exit 0
}

# ---------------------------------------------------------------- 视觉基准
# hybrid 模式没有本地文本服务，bench 自动改测本地视觉：生成 640x360 合成图（PNG；
# System.Drawing 不可用时退回纯色 BMP），走 OpenAI vision 格式（image_url data URI）请求。
function New-VisionBenchImage([string]$path, [int]$variant = 0, [int]$w = 640, [int]$h = 360) {
    # variant/尺寸不同 + 每次随机小噪点 → 图片像素唯一，避免 llama-server 视觉缓存命中
    # （真实使用每张截图都不同，冷图片编码成本才是用户实际感受到的 ttft）。
    $label = if ($variant % 2 -eq 0) { 'HELLO 123' } else { 'WORLD 456' }
    try {
        Add-Type -AssemblyName System.Drawing -ErrorAction Stop
        $bg = if ($variant % 2 -eq 0) { [System.Drawing.Color]::FromArgb(30, 90, 160) } else { [System.Drawing.Color]::FromArgb(40, 120, 70) }
        $shape1 = if ($variant % 2 -eq 0) { [System.Drawing.Color]::FromArgb(220, 60, 60) } else { [System.Drawing.Color]::FromArgb(230, 140, 40) }
        $bmp = New-Object System.Drawing.Bitmap($w, $h)
        $g = [System.Drawing.Graphics]::FromImage($bmp)
        $g.Clear($bg)
        $red = New-Object System.Drawing.SolidBrush($shape1)
        $yellow = New-Object System.Drawing.SolidBrush([System.Drawing.Color]::FromArgb(250, 210, 60))
        $white = New-Object System.Drawing.SolidBrush([System.Drawing.Color]::White)
        # 每次随机噪点（保证图片唯一，冷编码）
        $rnd = New-Object System.Random ([guid]::NewGuid().GetHashCode())
        for ($k = 0; $k -lt 6; $k++) {
            $c = [System.Drawing.Color]::FromArgb(($rnd.Next(64, 255)), ($rnd.Next(64, 255)), ($rnd.Next(64, 255)))
            $br = New-Object System.Drawing.SolidBrush($c)
            $g.FillRectangle($br, $rnd.Next(0, $w - 40), $rnd.Next(0, $h - 40), $rnd.Next(20, 40), $rnd.Next(20, 40))
            $br.Dispose()
        }
        if ($variant % 2 -eq 0) {
            $g.FillEllipse($red, [int]($w * 0.12), [int]($h * 0.25), [int]($h * 0.44), [int]($h * 0.44))
            $g.FillRectangle($yellow, [int]($w * 0.50), [int]($h * 0.28), [int]($w * 0.37), [int]($h * 0.17))
            $textX = [int]($w * 0.47)
        } else {
            $g.FillEllipse($red, [int]($w * 0.62), [int]($h * 0.28), [int]($h * 0.42), [int]($h * 0.42))
            $g.FillRectangle($yellow, [int]($w * 0.14), [int]($h * 0.30), [int]($w * 0.36), [int]($h * 0.17))
            $textX = [int]($w * 0.14)
        }
        $fontSize = [Math]::Max(14, [int]($h / 10))
        $font = New-Object System.Drawing.Font('Arial', $fontSize, [System.Drawing.FontStyle]::Bold)
        $g.DrawString($label, $font, $white, $textX, [int]($h * 0.58))
        $g.Dispose()
        $bmp.Save($path, [System.Drawing.Imaging.ImageFormat]::Png)
        $bmp.Dispose()
        return [pscustomobject]@{ ok = $true; mime = 'image/png'; path = $path; w = $w; h = $h }
    } catch {
        # 退路：手写 24bit BMP（纯色块，无文字；VLM 仍可描述颜色/形状）
        try {
            $w = 640
            $h = 360
            $rowBytes = [int]([Math]::Floor(($w * 3 + 3) / 4) * 4)
            $pixelBytes = $rowBytes * $h
            $fs = [System.IO.File]::Create($path)
            $bw = New-Object System.IO.BinaryWriter($fs)
            $bw.Write([byte][char]'B'); $bw.Write([byte][char]'M')
            $bw.Write([int](54 + $pixelBytes)); $bw.Write([int]0); $bw.Write([int]54)
            $bw.Write([int]40); $bw.Write([int]$w); $bw.Write([int]$h)
            $bw.Write([int16]1); $bw.Write([int16]24); $bw.Write([int]0); $bw.Write([int]$pixelBytes)
            $bw.Write([int]2835); $bw.Write([int]2835); $bw.Write([int]0); $bw.Write([int]0)
            $row = New-Object byte[] $rowBytes
            for ($y = 0; $y -lt $h; $y++) {
                for ($x = 0; $x -lt $w; $x++) {
                    $i = $x * 3
                    $row[$i] = 40; $row[$i + 1] = 80; $row[$i + 2] = 200
                }
                $bw.Write($row)
            }
            $bw.Close()
            $fs.Close()
            return [pscustomobject]@{ ok = $true; mime = 'image/bmp'; path = $path }
        } catch {
            return [pscustomobject]@{ ok = $false; mime = ''; path = $path }
        }
    }
}

function Invoke-VisionCompletion([int]$p, [string]$model, [string]$imageB64, [string]$mime,
    [string]$text, [int]$maxTokens) {
    $payload = @{
        model = $model
        messages = @(@{
                role = 'user'
                content = @(
                    @{ type = 'text'; text = $text },
                    @{ type = 'image_url'; image_url = @{ url = ('data:' + $mime + ';base64,' + $imageB64) } }
                )
            })
        max_tokens = $maxTokens
        temperature = 0.2
        stream = $false
    } | ConvertTo-Json -Depth 12 -Compress
    $tmp = Join-Path $env:TEMP ('pc_local_vlm_' + [guid]::NewGuid().ToString('N') + '.json')
    $errFile = $tmp + '.err'
    [System.IO.File]::WriteAllText($tmp, $payload, (New-Object System.Text.UTF8Encoding($false)))
    $url = "http://127.0.0.1:$p/v1/chat/completions"
    $sw = [System.Diagnostics.Stopwatch]::StartNew()
    $raw = & curl.exe -sS --max-time 900 -X POST -H 'Content-Type: application/json' --data-binary ("@" + $tmp) $url 2>$errFile
    $code = $LASTEXITCODE
    $sw.Stop()
    Remove-Item $tmp -Force -ErrorAction SilentlyContinue
    $errText = ''
    if (Test-Path $errFile) { $errText = (Get-Content $errFile -Raw -ErrorAction SilentlyContinue); Remove-Item $errFile -Force -ErrorAction SilentlyContinue }
    $result = [pscustomobject]@{
        ok = $false; elapsedMs = $sw.Elapsed.TotalMilliseconds; text = ''
        promptTokens = 0; completionTokens = 0; error = ''
        promptMs = 0.0; predictedMs = 0.0; predictedN = 0; promptN = 0
    }
    if ($code -ne 0) { $result.error = "curl exit=$code " + $errText; return $result }
    try {
        $json = ($raw -join "`n") | ConvertFrom-Json
        if ($json.error) { $result.error = [string]$json.error.message; return $result }
        if ($json.choices -and $json.choices.Count -gt 0) {
            $result.text = [string]$json.choices[0].message.content
            $result.ok = $true
        } else {
            $result.error = '响应中没有 choices'
            return $result
        }
        if ($json.usage) {
            $result.promptTokens = [int]$json.usage.prompt_tokens
            $result.completionTokens = [int]$json.usage.completion_tokens
        }
        if ($json.timings) {
            $result.promptMs = [double]$json.timings.prompt_ms
            $result.predictedMs = [double]$json.timings.predicted_ms
            $result.predictedN = [int]$json.timings.predicted_n
            $result.promptN = [int]$json.timings.prompt_n
        }
    } catch {
        $result.error = '响应解析失败: ' + $_.Exception.Message
    }
    return $result
}

function Invoke-VisionBench([object]$visionHealth) {
    $set = Get-ModelSet (Resolve-ModelSetName)
    $model = if ($visionHealth.models.Count -gt 0) { $visionHealth.models[0] } else { $set.visionId }
    Write-Section "本地视觉模型基准（hybrid：本地强视觉 + 云语言）"
    $imgPathBase = Join-Path $env:TEMP ('pc_vlm_bench_' + [guid]::NewGuid().ToString('N'))
    $threads = Get-EffectiveThreads
    $os = Get-CimInstance Win32_OperatingSystem -ErrorAction SilentlyContinue
    $cpuName = (Get-CimInstance Win32_Processor -ErrorAction SilentlyContinue | Select-Object -First 1).Name
    $ver = Get-LlamaVersion $script:ServerExe
    Write-Info ("模型=" + (Get-FriendlyModel $model) + "   图片=640x360 PNG（每用例一张不同图，避免视觉缓存）   线程=" + $threads + " 上下文=" + $Context)
    $cases = @(
        @{ name = '640x360 英文描述（≤60 token）'; prompt = 'Describe this image in one sentence.'; max = 60; w = 640; h = 360 },
        @{ name = '640x360 文字+颜色（≤40 token）'; prompt = 'What text and colors do you see? Answer briefly.'; max = 40; w = 640; h = 360 },
        @{ name = '1280x720 全屏尺寸描述（≤60 token）'; prompt = 'Describe this screen in one sentence.'; max = 60; w = 1280; h = 720 }
    )
    $lines = New-Object System.Collections.Generic.List[string]
    $lines.Add("=== Paperclip 本地视觉模型基准 " + (Get-Date -Format 'yyyy-MM-dd HH:mm:ss') + " ===")
    $lines.Add("llama-server: " + $ver + "   模式: hybrid（本地视觉 + 云语言）")
    $lines.Add("模型: " + (Get-FriendlyModel $model) + "   图片: 640x360 PNG（每用例不同）   线程: " + $threads + "   上下文: " + $Context + "   CPU: " + $cpuName)
    if ($os) { $lines.Add("系统内存: 总 " + [Math]::Round($os.TotalVisibleMemorySize / 1MB, 1) + " GB / 可用 " + [Math]::Round($os.FreePhysicalMemory / 1MB, 1) + " GB") }
    $lines.Add("")
    $lines.Add("| 用例 | prompt_tokens | ttft(ms, prompt) | completion_tokens | 总耗时(ms) | tok/s |")
    $lines.Add("|---|---|---|---|---|---|")
    for ($ci = 0; $ci -lt $cases.Count; $ci++) {
        $case = $cases[$ci]
        $imgPath = $imgPathBase + '_' + $ci + '.png'
        $img = New-VisionBenchImage $imgPath $ci $case.w $case.h
        if (-not $img.ok) {
            Write-Err ("用例失败（生成图片失败）: " + $case.name)
            continue
        }
        $bytes = [System.IO.File]::ReadAllBytes($img.path)
        $b64 = [Convert]::ToBase64String($bytes)
        $r = Invoke-VisionCompletion -p $VisionPort -model $model -imageB64 $b64 -mime $img.mime -text $case.prompt -maxTokens $case.max
        if (-not $r.ok) {
            Write-Err ("用例失败: " + $case.name + " -> " + $r.error)
            $lines.Add("| " + $case.name + " | - | - | - | - | FAILED: " + $r.error + " |")
            continue
        }
        $ttft = 0.0
        if ($r.promptMs -gt 0) {
            $ttft = $r.promptMs
        } else {
            $probe = Invoke-VisionCompletion -p $VisionPort -model $model -imageB64 $b64 -mime $img.mime -text $case.prompt -maxTokens 1
            if ($probe.ok) { $ttft = $probe.elapsedMs }
        }
        $tokPerSec = 0.0
        if ($r.predictedMs -gt 0 -and $r.predictedN -gt 0) {
            $tokPerSec = $r.predictedN / ($r.predictedMs / 1000.0)
        } elseif ($r.elapsedMs -gt 0 -and $r.completionTokens -gt 0) {
            $tokPerSec = $r.completionTokens / ($r.elapsedMs / 1000.0)
        }
        Write-Host ("  " + $case.name)
        Write-Host ("    ttft≈" + [Math]::Round($ttft, 0) + " ms   prompt=" + $r.promptTokens + " tok   completion=" + $r.completionTokens + " tok   总耗时=" + [Math]::Round($r.elapsedMs, 0) + " ms   ≈" + [Math]::Round($tokPerSec, 1) + " tok/s")
        Write-Host ("    回答: " + $r.text)
        $lines.Add("| " + $case.name + " | " + $r.promptTokens + " | " + [Math]::Round($ttft, 0) + " | " + $r.completionTokens + " | " + [Math]::Round($r.elapsedMs, 0) + " | " + [Math]::Round($tokPerSec, 1) + " |")
        Remove-Item $imgPath -Force -ErrorAction SilentlyContinue
    }
    $lines.Add("")
    $lines.Add("说明：ttft = llama-server timings.prompt_ms（视觉请求含图片编码；每用例图片不同，避免缓存；无 timings 时用 1-token 探测近似）；tok/s = predicted_n / predicted_ms。")
    New-Item -ItemType Directory -Force $script:UserData | Out-Null
    $benchFile = Join-Path $script:UserData 'bench_local_llm.txt'
    Add-Content -Path $benchFile -Value ($lines -join "`r`n") -Encoding UTF8
    Write-Ok ("视觉基准结果已写入: " + $benchFile)
    exit 0
}

# ---------------------------------------------------------------- 档位/下载
# 档位下载状态：视觉模型 + mmproj 两个文件的已存在情况。
function Get-TierStatus([string]$tier) {
    $set = Get-ModelSet $tier
    $present = 0
    $bytes = [int64]0
    $found = @()
    foreach ($group in @($set.visionFiles, $set.mmprojFiles)) {
        $p = Resolve-ModelPath $group
        if ($p) {
            $present++
            $bytes += (Get-Item -LiteralPath $p).Length
            $found += (Split-Path $p -Leaf)
        }
    }
    return [pscustomobject]@{ tier = $tier; present = $present; total = 2; bytes = $bytes; files = $found }
}

function Invoke-ListModels() {
    Write-Section "本地视觉模型档位（按电脑性能选择；数字为视觉模型部分）"
    $resolved = Resolve-ModelSetName
    $os = Get-CimInstance Win32_OperatingSystem -ErrorAction SilentlyContinue
    if ($os) {
        Write-Host ("  本机内存: 总 " + [Math]::Round($os.TotalVisibleMemorySize / 1MB, 1) + " GB / 可用 " + [Math]::Round($os.FreePhysicalMemory / 1MB, 1) + " GB")
    }
    if ($script:IsBundledLocalAi) {
        Write-Host "  当前为内置包（local_ai 就在程序目录，内置档位无需下载）"
    } else {
        Write-Host ("  当前为脚本/开发模式，模型目录: " + $script:ModelsDir)
    }
    Write-Host ''
    Write-Host ('-' * 96)
    Write-Host ("{0,-9} {1,-31} {2,6} {3,8} {4,9} {5}" -f '档位', '视觉模型', '文件', '磁盘', '建议内存', '状态')
    Write-Host ('-' * 96)
    $order = @('tiny', 'balanced', 'vl3b', 'quality', 'vl7b', 'minicpm')
    $details = @()
    foreach ($tier in $order) {
        $set = Get-ModelSet $tier
        $info = Get-TierInfo $tier
        $st = Get-TierStatus $tier
        $sizeGB = $st.bytes / 1GB
        if ($st.present -eq 0) {
            $est = 0
            $est += $script:ModelFiles[$set.visionFiles[0]].expectedMB
            $est += $script:ModelFiles[$set.mmprojFiles[0]].expectedMB
            $sizeGB = $est / 1024
        }
        $state = if ($st.present -eq $st.total) { '已下载' } elseif ($st.present -gt 0) { '部分 ' + $st.present + '/2' } else { '未下载' }
        if ($st.present -eq $st.total -and $script:IsBundledLocalAi) { $state = '内置（无需下载）' }
        if ($tier -eq $resolved) { $state += ' ★当前' }
        $modelName = Split-Path $set.visionFiles[0] -Leaf
        $sizeText = '{0:N2}GB' -f $sizeGB
        Write-Host ("{0,-9} {1,-31} {2,6} {3,8} {4,9} {5}" -f $tier, $modelName, ($st.present.ToString() + '/2'), $sizeText, ('≥' + $info.ramNeedGB + 'GB'), $state)
        $details += ("  " + $tier.PadRight(9) + $info.speed + "；适用: " + $info.use)
    }
    Write-Host ('-' * 96)
    Write-Host ''
    Write-Host '速度/适用（同序）：' -ForegroundColor Cyan
    $details | ForEach-Object { Write-Host $_ }
    Write-Host ''
    Write-Host '说明：' -ForegroundColor Cyan
    Write-Host '  - 档位越大越准、但越慢越吃内存；hybrid 默认 vl3b（内置包已自带，无需下载）。'
    Write-Host '  - 下载某档位: .\scripts\local_model.ps1 -Action download-models -ModelSet <tier>（只下载不启动）'
    Write-Host '  - 切换档位: 先 download-models，然后 -Action stop + -Action start -Mode hybrid -ModelSet <tier>'
    Write-Host '  - 详细速度/RAM 见 docs\LOCAL_MODEL.md §2/§5；quality 档位的文本模型只在 full-local 用。'
    if ($os -and $resolved) {
        $need = (Get-TierInfo $resolved).ramNeedGB
        $free = [Math]::Round($os.FreePhysicalMemory / 1MB, 1)
        if ($free -lt $need) {
            Write-Warn2 ("可用内存 " + $free + " GB 低于当前档位 " + $resolved + " 建议的 ≥" + $need + " GB，可能卡顿/OOM；可换更小档位（见上表）")
        }
    }
    exit 0
}

function Invoke-DownloadModels() {
    $setName = Resolve-ModelSetName
    $set = Get-ModelSet $setName
    $info = Get-TierInfo $setName
    $needMB = $script:ModelFiles[$set.visionFiles[0]].expectedMB + $script:ModelFiles[$set.mmprojFiles[0]].expectedMB
    Write-Section ("下载视觉模型（档位: " + $setName + "，只下载不启动）")
    Write-Info ("模型: " + $set.label)
    Write-Info ("预计磁盘约 " + [Math]::Round($needMB / 1024, 2) + " GB；建议内存 ≥" + $info.ramNeedGB + " GB；速度: " + $info.speed)
    Write-Info "源: ModelScope API 端点（https://modelscope.cn/api/v1/models/<owner>/<repo>/repo?Revision=master&FilePath=<file>）；失败回退 hf-mirror.com"
    Write-Info "下载策略: 单连接顺序下载 + .part 原子改名 + 单实例锁（不用 -C -，签名 URL 不支持 Range）"
    if ($script:IsBundledLocalAi -and (Get-TierStatus $setName).present -eq 2) {
        Write-Ok ("档位 " + $setName + " 的模型已存在（内置包自带），无需下载")
        exit 0
    }
    # download-models 的语义就是联网下载：临时覆盖全局默认 -Download:$false。
    $Download = $true
    $lockPath = $null
    try {
        $lockPath = Enter-DownloadLock
        if (-not (Install-Models $setName $false $true)) { exit 1 }
    } finally {
        if ($lockPath) { Exit-DownloadLock $lockPath }
    }
    $st = Get-TierStatus $setName
    Write-Ok ("下载完成: " + $setName + "（" + $st.present + "/2 文件，" + [Math]::Round($st.bytes / 1GB, 2) + " GB）")
    Write-Host ''
    Write-Host "下一步：" -ForegroundColor Cyan
    Write-Host "  .\scripts\local_model.ps1 -Action stop"
    Write-Host ("  .\scripts\local_model.ps1 -Action start -Mode hybrid -ModelSet " + $setName)
    Write-Host "  .\scripts\local_model.ps1 -Action status"
    exit 0
}

# ---------------------------------------------------------------- 配置路由
function Invoke-Config() {
    # config 支持三种模式：hybrid（推荐）/ full-local / cloud；vision-only 等同于 hybrid 的视觉部分。
    $cfgMode = if ($Mode -eq 'full-local') { 'full-local' } elseif ($Mode -eq 'cloud') { 'cloud' } else { 'hybrid' }
    $setName = Resolve-ModelSetName
    $set = Get-ModelSet $setName
    Write-Section ("写入模型路由（模式: " + $cfgMode + "，档位: " + $setName + "）")
    if (-not (Test-Path $script:ConfigPath)) {
        Fail ("找不到配置文件: " + $script:ConfigPath) "确认这是 Paperclip 仓库根目录（Public\config.txt）"
    }
    $configDir = Split-Path -Parent $script:ConfigPath
    $bak = Join-Path $configDir 'config.txt.bak_local'
    if (-not (Test-Path $bak)) {
        Copy-Item $script:ConfigPath $bak -Force
        Write-Ok ("已备份原配置: " + $bak)
    } else {
        Write-Info ("已有备份（不覆盖）: " + $bak)
    }

    $text = [System.IO.File]::ReadAllText($script:ConfigPath, [System.Text.Encoding]::UTF8)
    $hasFlash = $text -match '(?m)^[ \t]*text[ \t]+flash[ \t]'
    $hasPro = $text -match '(?m)^[ \t]*text[ \t]+pro[ \t]'

    $hybridBegin = '# === HYBRID: LOCAL VISION + CLOUD LLM ==='
    $hybridEnd = '# === END HYBRID ==='
    $localBegin = '# === LOCAL MODELS (managed by scripts\local_model.ps1) ==='
    $localEnd = '# === END LOCAL MODELS ==='

    $block = $null
    if ($cfgMode -eq 'cloud') {
        Write-Info "cloud 模式：删除配置中的本地模型/混合路由块（纯云 API）"
    } elseif ($cfgMode -eq 'hybrid') {
        $blockLines = @(
            $hybridBegin,
            '# 语言模型走云 API（DeepSeek flash/pro），视觉理解走本地强模型（Qwen2.5-VL-3B）。',
            ("vision local-vl  http://127.0.0.1:" + $VisionPort + "/v1  no-key  " + $set.visionId),
            'route vision  local-vl',
            'route recon   local-vl'
        )
        if ($hasFlash -and $hasPro) {
            $blockLines += @(
                'route chat    flash', 'route planner pro', 'route coding  pro',
                'route fighter flash', 'route synth   pro'
            )
        } else {
            Write-Warn2 "配置里没有 flash/pro 云模型行：语言路由沿用原配置（未显式写 route chat/planner 等）"
        }
        $blockLines += $hybridEnd
        $block = ($blockLines -join "`r`n")
    } else {
        $blockLines = @(
            $localBegin,
            ("text local-text  http://127.0.0.1:" + $Port + "/v1  no-key  " + $set.textId),
            ("vision local-vl  http://127.0.0.1:" + $VisionPort + "/v1  no-key  " + $set.visionId),
            'route chat local-text', 'route planner local-text', 'route coding local-text',
            'route fighter local-text', 'route synth local-text',
            'route vision local-vl', 'route recon local-vl',
            $localEnd
        )
        $block = ($blockLines -join "`r`n")
    }

    # 兼容历史块（LOCAL MODELS / HYBRID 手写/脚本写的各种标记），统一替换为 0 或 1 个块（幂等）。
    $pattern = '(?m)^[ \t]*# === (?:LOCAL MODELS|HYBRID)[^\r\n]*\r?\n[\s\S]*?^[ \t]*# === END (?:LOCAL MODELS|HYBRID) ===[^\r\n]*'
    $matches = [regex]::Matches($text, $pattern)
    if ($matches.Count -gt 0) {
        $sb = New-Object System.Text.StringBuilder
        $cursor = 0
        for ($i = 0; $i -lt $matches.Count; $i++) {
            $m = $matches[$i]
            [void]$sb.Append($text.Substring($cursor, $m.Index - $cursor))
            if ($i -eq 0 -and $block) { [void]$sb.Append($block) }
            $cursor = $m.Index + $m.Length
        }
        [void]$sb.Append($text.Substring($cursor))
        $newText = $sb.ToString()
        $newText = [regex]::Replace($newText, '(\r?\n){3,}', "`r`n`r`n")
        if ($block) {
            if ($matches.Count -eq 1) { Write-Info "已存在本地/混合路由块，替换为最新内容" }
            else { Write-Info ("发现 " + $matches.Count + " 个本地/混合路由块，已合并为唯一一个") }
        } else {
            Write-Info ("已删除 " + $matches.Count + " 个本地/混合路由块")
        }
    } else {
        if ($block) {
            $newText = $text.TrimEnd() + "`r`n`r`n" + $block + "`r`n"
            Write-Info "追加路由块到配置末尾（后面的 route 覆盖前面的路由）"
        } else {
            $newText = $text
            Write-Info "配置里本来就没有本地路由块"
        }
    }
    [System.IO.File]::WriteAllText($script:ConfigPath, $newText, (New-Object System.Text.UTF8Encoding($false)))

    # 校验：块数量符合模式 + 关键 route 正确
    $check = [System.IO.File]::ReadAllText($script:ConfigPath, [System.Text.Encoding]::UTF8)
    $hybridCount = ([regex]::Matches($check, '(?m)^[ \t]*# === HYBRID')).Count
    $localCount = ([regex]::Matches($check, '(?m)^[ \t]*# === LOCAL MODELS')).Count
    $localRouteLines = ([regex]::Matches($check, '(?m)^[ \t]*route[ \t]+\w+[ \t]+local-')).Count
    if ($cfgMode -eq 'cloud') {
        if ($hybridCount -ne 0 -or $localCount -ne 0 -or $localRouteLines -ne 0) {
            Fail ("cloud 模式清理不干净（hybrid=$hybridCount local=$localCount localRoutes=$localRouteLines）") `
                ("用备份恢复: Copy-Item " + $bak + " " + $script:ConfigPath + " -Force")
        }
        if (-not ($check -match '(?m)^[ \t]*route[ \t]+chat[ \t]+')) {
            Write-Warn2 "配置里没有 route chat（云语言模型可能未配置完整），请检查 Public\config.txt"
        }
    } elseif ($cfgMode -eq 'hybrid') {
        if ($hybridCount -ne 1 -or $localCount -ne 0) {
            Fail ("hybrid 模式路由块数量异常（hybrid=$hybridCount local=$localCount）") ("用备份恢复: Copy-Item " + $bak + " " + $script:ConfigPath + " -Force")
        }
        foreach ($needle in @('route vision', 'route recon')) {
            if ($check -notmatch ([regex]::Escape($needle) + '\s+local-vl')) { Fail ("配置缺少关键路由: " + $needle + " local-vl") }
        }
        if ($check -match '(?m)^[ \t]*route[ \t]+\w+[ \t]+local-text') {
            Fail "hybrid 模式不应有 local-text 语言路由（语言走云）"
        }
    } else {
        if ($localCount -ne 1 -or $hybridCount -ne 0) {
            Fail ("full-local 模式路由块数量异常（local=$localCount hybrid=$hybridCount）") ("用备份恢复: Copy-Item " + $bak + " " + $script:ConfigPath + " -Force")
        }
        foreach ($needle in @('route chat local-text', 'route planner local-text', 'route coding local-text',
                'route fighter local-text', 'route synth local-text', 'route vision local-vl', 'route recon local-vl')) {
            if ($check -notmatch [regex]::Escape($needle)) { Fail ("配置缺少关键路由: " + $needle) }
        }
    }

    Write-Ok ("路由已写入: " + $script:ConfigPath + "（模式 " + $cfgMode + "）")
    if ($cfgMode -eq 'hybrid') {
        Write-Host ("  视觉（本地）: local-vl -> http://127.0.0.1:" + $VisionPort + "/v1  (" + $set.visionId + ", no-key)")
        Write-Host "  route       : vision/recon -> local-vl ; 语言 chat/planner/coding/fighter/synth -> 云 API（flash/pro）"
    } elseif ($cfgMode -eq 'full-local') {
        Write-Host ("  文本（本地）: local-text -> http://127.0.0.1:" + $Port + "/v1  (" + $set.textId + ", no-key)")
        Write-Host ("  视觉（本地）: local-vl   -> http://127.0.0.1:" + $VisionPort + "/v1  (" + $set.visionId + ", no-key)")
        Write-Host "  route       : chat/planner/coding/fighter/synth -> local-text ; vision/recon -> local-vl"
    } else {
        Write-Host "  纯云模式：视觉/语言均走云 API（本地模型路由块已移除）"
    }
    # 开发机常直接跑 build\bin 里的 exe（它会读 moduleDir\Public\config.txt），顺手同步一份。
    # 只在操作仓库默认 Public\config.txt 时同步，避免 -ConfigPath 测试污染 build/bin。
    $buildCfg = Join-Path $script:RepoRoot 'build\bin\Public\config.txt'
    $defaultCfg = Join-Path $script:RepoRoot 'Public\config.txt'
    if (($script:ConfigPath -eq $defaultCfg) -and (Test-Path (Split-Path -Parent $buildCfg))) {
        [System.IO.File]::WriteAllText($buildCfg, $newText, (New-Object System.Text.UTF8Encoding($false)))
        Write-Ok ("已同步到 build\bin 副本: " + $buildCfg)
    }
    Write-Host ("  备份     : " + $bak) -ForegroundColor DarkGray
    Write-Host ''
    Write-Host "提示：正在运行的 paperclip/studio 需要重启才会重新读取 config.txt。" -ForegroundColor Yellow
    Write-Host "      验证: .\build\bin\paperclip_doctor.exe  /  .\build\bin\paperclip.exe --selftest" -ForegroundColor Yellow
    exit 0
}

# ---------------------------------------------------------------- 入口分发
try {
    switch ($Action) {
        'setup' { Invoke-Setup }
        'start' { Invoke-Start }
        'stop' { Invoke-Stop }
        'status' { Invoke-Status }
        'chat' { Invoke-Chat }
        'bench' { Invoke-Bench }
        'config' { Invoke-Config }
        'download-models' { Invoke-DownloadModels }
        'list-models' { Invoke-ListModels }
    }
} catch {
    Write-Err ("未捕获异常: " + $_.Exception.Message)
    Write-Host ($_.ScriptStackTrace) -ForegroundColor DarkGray
    exit 1
}
exit 0
