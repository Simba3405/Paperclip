# 技能：校验与整理报告（verify）

## 何时用
每次下载完成之后；用户要求"校验 / 对一下哈希 / 整理一下下载目录"时。

## 校验清单
1. **存在性**：`ok=true` 且返回的 `path` 文件存在；
2. **大小**：`bytes > 0`；用户给了预期大小（如 `1048576`）时对比是否一致；差异 >1% 要报告；
3. **哈希**：`sha256` 已由 `download_url` 计算；用户给了官方 SHA256 时逐字符比对（忽略大小写）；
   ```powershell
   # 手动复核（等价）
   powershell -NoProfile -ExecutionPolicy Bypass -File plugins\download\scripts\download_url.ps1 -Url ... -Dest ...
   # 或
   (Get-FileHash -Algorithm SHA256 "UserData\downloads\a.zip").Hash.ToLower()
   ```
4. **可打开性**（可选）：压缩包可用 `tar -tf`/7z 列表验证；图片可读文件头；PDF 看 `%PDF` 头。

## 整理报告模板（中文 markdown）
```markdown
## 下载整理报告
- 时间：2026-11-17 22:00
- 目录：D:\paperclip_project\paperclip\UserData\downloads
- 文件数：2，总大小：12.4 MB

| 文件 | 类型 | 大小 | SHA256（前 16 位） | 状态 |
|---|---|---|---|---|
| a.zip | 压缩包 | 10.0 MB | 3f2a9c... | 校验通过 |
| b.png | 图片 | 2.4 MB | 88d1e0... | 校验通过 |

### 归档建议
- 压缩包 → `downloads/archives/`（解压前确认来源）
- 图片 → `downloads/images/`
- 安装包 → `downloads/installers/`（未安装，等待用户确认）
```

## 失败时的报告要点
- URL、HTTP 状态/curl 退出码、错误原文（JSON 的 `error` 字段）；
- 已重试次数（`attempts`）、是否用了断点续传（`resumed`）；
- 建议：换镜像 / 检查网络 / 需要登录态 / 提供正确 URL。
