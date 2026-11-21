# IDE / GitHub / Cloudflare 互联技能

本插件只调用本机已有的命令行工具，**不安装任何软件**；缺少工具时返回安装提示。

## VS Code
- 打开文件/目录：`<dev_open_vscode file="src/main.cpp"/>`（等价 `code --reuse-window src/main.cpp`）；
- 跳转到报错行：`<dev_open_vscode_line file="src/main.cpp" line="42"/>`（等价 `code -g src/main.cpp:42`）；
- Visual Studio（`devenv`）与 VS Code 都可用时优先 VS Code（更快、可复用窗口）。

## GitHub（gh CLI）
- 查看 PR：`<github_pr action="list" repo="owner/repo"/>`；
- 创建 PR：`<github_pr action="create" repo="owner/repo" title="..."/>`（需要已 push 分支）；
- 未登录时会提示 `gh auth login`。

## Cloudflare（wrangler）
- 账号检查：`<cloudflare_deploy action="whoami"/>`；
- 部署：`<cloudflare_deploy action="deploy" path="workers/api"/>`；
- 未安装时提示 `npm i -g wrangler`，不要擅自全局安装。

## 纪律
- 每条命令后检查退出码；非 0 时先判断"未安装/未登录/路径错"再决定下一步；
- 不要在授权范围外操作别人的仓库或 Cloudflare 账号；
- 需要用户凭据时用 `<ask>` 询问，不要把 token 写进日志。
