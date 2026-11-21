# Paperclip 常见任务工作流（Agent）

Agent 通过 `<workflow kind="research|files|software|coding" goal="..."/>` 获取**可执行步骤 + 完成验证 checklist**，
而不是只凭记忆行动。系统 prompt 也会按用户目标自动把相关工具置顶（“本任务的工具优先级”）。

## Research（研究 / 联网 / 最新信息）
1. `<web_search query="..."/>`（中英关键词各一组更稳；默认 auto = Bing RSS → DuckDuckGo 兜底）
2. 对 1-3 个可靠来源 `<http_fetch url="..."/>` 读正文
3. 提炼 3-5 条要点；**回答必须带引用 URL + 日期**
4. 网络不可用/无 key：明确说明（Bing RSS/DuckDuckGo 可能超时/限速），提示配置 Tavily/Brave/SerpAPI key；
   **不得编造搜索结果**。

验证 checklist：至少 1 个可点击 URL；有日期/时间范围；未凭记忆冒充最新；结论与来源一致。

## Files（文件整理）
`ls/glob` 看目录 → `read/grep` 读内容 → `run` 复制/移动/重命名（先确认路径）→ `write/edit` 修改 → 复核。
checklist：目标存在且内容正确；无意外覆盖；源目录清理情况确认。

## Software（软件 / 桌面操作）
`activate` 聚焦 → `see` 看界面 → `find` 定位 → `click/type/key` 操作 → 每步看验证结果（NoChange 不重复同动作）。
命令行能完成的优先 `run`。checklist：界面状态确实变化；无重复无效动作；结果符合要求。

## Coding（代码任务）
`ls/grep/read` 定位 → `edit/write` 小步修改 → `run` 构建/测试（失败先读完整报错）→ 汇总改动文件与验证命令。
checklist：构建/测试通过；改动最小且覆盖需求；列出修改文件。

## 失败处理
- 相同工具+参数的失败调用**只执行一次**：agent 会跳过重复失败并给提示；
- 工具错误附“建议: …”（换关键词/rank、检查权限、检查 设置→API、命令引号等）；
- 工具输出过长会自动摘要（>4000 字节），避免上下文被单次结果淹没；
- 完成前按上面的 checklist 逐条核对。

## Browser（网页任务，需在 设置→基本 开启浏览器）

开关：`browser.enabled`（默认关闭，ConfigStore JSON `"browser":{"enabled":true}`）。
开启后 Agent 使用隔离的 headless Edge/Chrome（`platform::Browser`，CDP）：

1. `<browser_search query="..."/>` 或 `<browser_open url="https://..."/>`
2. `<browser_snapshot/>` 读标题/正文/链接（点击/输入前必须先 snapshot）
3. `<browser_click selector="..."/>` / `<browser_type selector="..." text="..." submit="true"/>`
4. `<browser_close/>`（或 runtime 结束时自动关闭并清理临时 profile）

**安全限制（工具层强制）**
- `browser_open` 只允许 **http/https**；拒绝 file:/javascript:/data:/vbscript:/
  chrome:/edge:/view-source:/UNC、协议相对 `//host`、userinfo `user@host`、控制字符/空白、
  以及 `%66ile:` 这类编码绕过。`about:blank` 仅平台内部测试可用，不暴露给模型。
- 不注册 `browser_evaluate`（JS 执行只留给平台内部/测试）。
- 不绕过 CAPTCHA/登录/反爬；遇到验证或登录页必须让用户手动处理。
- 关闭开关时所有 `browser_*` 工具明确拒绝（提示 设置→基本）。

**web_search 优先级**：`browser.enabled` 时 `<web_search>` 先用浏览器公开搜索结果页；
失败自动回退现有 provider（Bing RSS → DuckDuckGo），观察里标注“已回退”和数据源。
