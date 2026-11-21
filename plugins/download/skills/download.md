# 技能：下载（download）

## 何时用
用户给出一个或多个 URL，要求"下载 / 保存 / 抓一个文件 / 存到本地"时。

## 标准流程
1. **确认 URL 与目标目录**：默认 `UserData/downloads`；用户指定目录才覆盖 `dest`。
2. **调用 `download_url`**（不要用浏览器点下载按钮）：
   - 插件工具调用（agent-core 的约定，二选一，按实际注册方式）：
     - `<plugin_tool name="download_url" url="https://example.com/a.zip" dest="UserData/downloads"/>`
     - 或 `<download_url url="https://example.com/a.zip"/>`
   - 没有插件工具时的兜底（等价命令）：
     ```powershell
     powershell -NoProfile -ExecutionPolicy Bypass -File plugins\download\scripts\download_url.ps1 `
         -Url "https://example.com/a.zip" -Dest "UserData\downloads"
     ```
   - CLI 示例（插件模式）：
     ```powershell
     .\build\bin\paperclip.exe --plugin download "把 https://example.com/a.zip 下载到 UserData/downloads 并校验大小"
     ```
3. **校验返回值**（一行 JSON）：
   ```json
   {"ok":true,"url":"...","path":"...","file":"a.zip","bytes":1048576,"size":"1.00 MB",
    "sha256":"...","elapsedMs":1234,"attempts":1,"backend":"curl.exe","resumed":false,"error":""}
   ```
   - `ok=true` 且 `bytes>0` 才算成功；
   - 用户给了预期大小/哈希时对比 `bytes` / `sha256`；
   - `path` 是最终绝对路径，报告里给用户。
4. **失败处理**：`ok=false` → 看 `error` / `backend`：
   - `curl exit=...`：网络/证书/404；换官方镜像或让用户确认 URL；
   - 超时：加大 `-TimeoutSec` 或稍后重试（脚本已内置 3 次重试 + 断点续传）；
   - 需要登录态：说明需要 cookie/token，本工具不带鉴权头。
5. **归档 + 报告**：下载完后用 `list_downloads` 列目录，按类型分组说明：

   | 类型 | 扩展名 | 建议 |
   |---|---|---|
   | 压缩包 | zip, 7z, rar, tar, gz, xz | 解压前先报告大小/哈希 |
   | 安装包 | exe, msi, msix, dmg | 只下载不执行（除非用户明确要求安装） |
   | 图片 | png, jpg, jpeg, webp, gif, bmp | 可直接给用户路径/尺寸 |
   | 文档 | pdf, docx, xlsx, pptx, md, txt | 可继续用 OCR/读取工具处理 |
   | 其他 | bin, iso, 未知 | 报告类型未知，请用户确认 |

## 注意
- **不要**删除用户已有文件；同名文件会覆盖（脚本先写 `.part` 再改名，失败不会留下半成品）。
- **不要**下载来源不明的 exe 后自动运行；执行属于高风险动作，需用户明确同意。
- 大文件（>500MB）建议先告诉用户预计耗时/磁盘占用。
- 需要断点续传时，保留 `.part` 文件即可（再次调用自动 `--continue-at -`）。
