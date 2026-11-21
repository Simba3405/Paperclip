# download（下载管家）插件

把 URL 稳定下载到本地：**curl.exe 断点续传 + 重试 + 超时**，校验大小与 SHA256，按类型归档并生成整理报告。

> 无需额外安装：Windows 10+ 自带 `C:\Windows\System32\curl.exe`。
> 插件本身不联网，只有在调用 `download_url` 时才会访问用户给出的 URL。

## 目录

```
plugins/download/
  plugin.json                 # manifest（PluginManager 读取）
  README.md                   # 本说明
  agents/downloader.json      # agent 预设：下载管家
  skills/download.md          # 技能：下载流程与失败处理
  skills/verify.md            # 技能：校验与整理报告
  tools/download_url.json     # 工具定义（与 manifest.tools 一致，供单独扫描/预览）
  tools/list_downloads.json
  scripts/download_url.ps1    # 实现：curl 下载 + JSON 结果
  scripts/list_downloads.ps1  # 实现：列目录 + JSON 结果
```

## 快速验证（不依赖 PluginManager）

```powershell
# 真实下载一个 200B 级小文件（example.com）
powershell -NoProfile -ExecutionPolicy Bypass -File .\plugins\download\scripts\download_url.ps1 `
    -Url "https://example.com" -Dest "$env:TEMP\dl_test"
# -> 一行 JSON：{"ok":true,...,"bytes":577,"sha256":"...","elapsedMs":...}

# 列目录
powershell -NoProfile -ExecutionPolicy Bypass -File .\plugins\download\scripts\list_downloads.ps1 `
    -Dir "$env:TEMP\dl_test"
```

## 工具返回格式（download_url）

```json
{"ok":true,"url":"https://example.com","path":"...\\download.bin","file":"download.bin",
 "bytes":577,"size":"577 B","sha256":"25dd...","elapsedMs":2924,"attempts":1,
 "backend":"curl.exe","resumed":false,"error":""}
```

失败时 `ok=false` + `error`（curl 退出码/错误原文）；`backend` 可能是 `curl.exe` 或
`invoke-webrequest`（系统无 curl 时的兜底）。

## 示例任务（CLI）

```powershell
# 单文件下载 + 校验
.\build\bin\paperclip.exe --plugin download "下载 https://example.com 到 UserData/downloads，校验大小与 SHA256"

# 批量下载 + 归档报告
.\build\bin\paperclip.exe --plugin download "把这三个 URL 下载到 UserData/downloads：https://a/1.zip https://a/2.png https://a/3.pdf ，按类型归档并输出整理报告"
```
