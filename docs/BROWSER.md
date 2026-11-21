# 浏览器自动化 / 搜索浏览（BROWSER，v0.2.0）

目标：让 Paperclip 能**受控地使用已安装的浏览器**打开网页、抓 DOM、点击/输入、做网页搜索并输出引用，
而**不模拟鼠标键盘、不占用用户桌面**（独立 headless 实例 + 独立临时 profile）。

## 1. 可行性结论（本机实测 Win10 19045，Edge 157）

| 项 | 结果 |
|---|---|
| 已安装浏览器 | ✅ 本机 `C:\Program Files (x86)\Microsoft\Edge\Application\msedge.exe`（Chrome 同理自动探测） |
| `--headless=new` 启动 | ✅ 可用；`--remote-debugging-port=N` 约 1–3s 就绪 |
| CDP `/json/version`、`/json/list` | ✅ loopback HTTP 可访问 |
| **CDP over WebSocket** | ✅ 本层自实现 WinSock WebSocket 客户端（RFC6455 握手/掩码/分帧/ping-pong），**无 Node/Playwright 依赖** |
| `Page.navigate` + `Runtime.evaluate` | ✅ 可导航、执行 JS、取 DOM/链接 |
| 网络访问（Bing/DDG/示例站） | ✅ headless 浏览器可发起公网请求（具体站点可能受反爬/同意页影响） |
| 用户桌面影响 | ✅ 无：headless + 独立 profile + `CreateProcess(SW_HIDE)`，不弹窗、不动鼠标 |
| 清理 | ✅ `Browser.close()` 关闭 CDP、`taskkill /T` 杀进程树、删除临时 profile |
| 与 DSH sandbox 冲突 | 本会话内启动 Edge（CreateProcessW）与 loopback CDP 均正常；若宿主策略禁止创建浏览器进程，会返回明确错误（见 §7）。无需网络代理即可跑 loopback |

> 注意：本机**没有安装 Node/npx/Playwright**，因此实现刻意不依赖它们；若未来需要 Playwright 进阶能力，
> 见 §6 的"可选外部依赖"（不会静默安装）。

## 2. 设计

- 文件：`include/paperclip/platform/browser.h`、`src/platform/browser.cpp`（platform 层，不改 agent/tools/studio）。
- 每个 `Browser` 实例 = **一个独立 headless 浏览器进程 + 一个临时 user-data-dir**
  （`%TEMP%\paperclip_browser_<pid>_<rand>`），不读写用户浏览器资料/书签/登录态；`close()` 后删除。
- 通信：DevTools Protocol（CDP）JSON-RPC over loopback WebSocket；自带最小 WS 客户端（WinSock）。
- 全部动作通过 **CDP `Runtime.evaluate`（页面内 JS）** 完成：点击=`el.click()`、输入=设置 value+input/change 事件，
  **不使用 SendInput / 不移动系统鼠标**；搜索=浏览器打开搜索引擎结果页并提取 DOM 结果（标题/URL/摘要）。
- 安全边界：只做页面自动化与公开搜索页解析；**不登录账号、不破解验证码、不做反爬绕过**；
  遇到验证码/同意页时返回 0 结果 + 明确错误，由用户决定是否手动处理。

## 3. API（C++）

```cpp
#include "paperclip/platform/browser.h"
using namespace pc::browser;

Browser browser;                       // 默认自动选择 Edge/Chrome，headless、独立 profile
std::string err;
if (!browser.start(&err)) { /* err: 未安装浏览器 / 启动失败 / sandbox 阻止 */ }

browser.open("https://example.com", &err);          // 打开/导航（等待 document.readyState=complete）
PageSnapshot snap = browser.snapshot(8000, 100, 60000, &err);
// snap.title / snap.url / snap.text / snap.html / snap.links[(text,url)]
browser.click("#submit", &err);                      // CSS 选择器，页面内 click()
browser.type("#q", "paperclip ai", true, &err);      // 输入 + 可选提交（form.requestSubmit）
std::vector<SearchResult> rs = browser.search("paperclip ai", "duckduckgo", 8, &err);
// rs[i].title/url/snippet/citation（citation 形如 "[1] 标题 — https://..."）
browser.close();                                     // 杀进程树 + 删除临时 profile
```

静态工具（也用于测试/离线构造）：
- `Browser::findInstalledBrowser()`：`PC_BROWSER_PATH` → ProgramFiles(x86)/ProgramFiles/LocalAppData 下的 Edge/Chrome
- `Browser::urlEncode(text)`、`Browser::searchUrl(engine, query)`（`bing|google|duckduckgo`）
- `Browser::engineSupported(engine)`、`Browser::supportedEngines()`

## 4. 网页搜索与引用

- `search()` 用浏览器访问公开结果页（无 JS 注入绕过）：
  - DuckDuckGo：`https://duckduckgo.com/html/?q=...`（`.result__a` / `.result__snippet`）
  - Bing：`https://www.bing.com/search?q=...`（`li.b_algo`）
  - Google：`https://www.google.com/search?q=...`（可能先出同意页/验证码 → 返回 0 结果并提示，不做绕过）
- 每条结果含 `title/url/snippet/citation`；`citation` 可直接拼进模型回答做来源标注。
- 建议在 Agent 里这样用：先 `search(query, "duckduckgo")`，再对 1–3 条最相关结果 `open(url)` + `snapshot()` 取正文，
  回答时附 citation；不要批量抓站（尊重 robots/ToS、限速）。

## 5. 隔离与清理

- 独立 headless 进程（`--headless=new --disable-extensions --no-first-run --disable-sync ...`），
  独立临时 profile，`--user-data-dir` 指向 `%TEMP%`；**不接触用户已登录的浏览器配置**。
- `close()`：`Browser.close` CDP → `taskkill /F /T /PID` 杀整个进程树 → 删除临时目录；
  单测 `tests/test_browser.cpp` 验证 close 后进程消失。
- 并发：一个 `Browser` 实例对应一个页面 target；需要多页面/多任务可创建多个实例（各自独立 profile）。

## 6. 可选外部依赖（默认不需要）

- 本实现**不需要** Node/Playwright；仓库不新增 npm/pip 依赖，也不会静默安装。
- 若未来需要 Playwright 特性（多标签、网络拦截、复杂等待）：用户需自行安装 Node，然后
  `npm i -g playwright && npx playwright install chromium`（需要外网/镜像；**明确由用户执行**，不由程序自动安装）。
  可参考的镜像：`PLAYWRIGHT_DOWNLOAD_HOST=https://npmmirror.com/mirrors/playwright`。
- 备选简化：`msedge.exe --headless=new --dump-dom <url>` 一次性取 HTML（无交互能力，本层已用 CDP 覆盖）。

## 7. 构建、测试与 sandbox 说明

```powershell
# 独立构建目录（不要用 build/）
.\scripts\abuild.ps1 -Dir browser -Target pc_tests -Jobs 8
.\build-browser\bin\pc_tests.exe --filter browser
```

- `tests/test_browser.cpp`：离线跑 `about:blank` + 注入 DOM，验证 open/snapshot/click/type/清理；
  搜索测试为网络依赖的可选项（无结果时 `[SKIP]`，不判失败）。
- 与 DSH sandbox/网络：本会话内 Edge 启动、loopback CDP 正常。若某些环境禁止创建浏览器进程/监听端口：
  `Browser::start` 返回明确错误（"启动浏览器失败（CreateProcessW error N）"/"CDP 端口未就绪"），
  调用方应降级到普通 HTTP 抓取（`pc::Http::get`，无 JS）或提示用户手动打开页面；
  **最简替代实现**：仅用 `Http::get` + HTML 正则/文本抽取（无 JS、无搜索页动态渲染，适合静态页面）。
- 反爬边界：Google/Bing 可能出现同意页、验证码、限流；本层**不做**绕过，返回空结果 + 提示，
  可让用户换 DuckDuckGo/手动确认，或改用官方搜索 API。