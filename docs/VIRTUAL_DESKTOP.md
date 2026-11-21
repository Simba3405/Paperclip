# 虚拟桌面 / 后台操作可行性报告（P0，Beta 0.0.9）

> 目标：agent 操作时不抢用户鼠标、不弹窗打扰。本报告给出 Win32 多桌面、DXGI/GDI、UIA、
> Windows Sandbox 的结论 + 本机实测证据 + 已交付的最小实现与推荐路线。
>
> 实测脚本（可复现）：`scripts\desktop_isolation.ps1`
> - `-Test BackgroundClick`：后台点击证明（PostMessage/BM_CLICK，**光标/前台不变**）
> - `-Test IsolatedDesktop`：CreateDesktop 创建/进程启动/清理 + 活动桌面截图不受影响
> - `-Action OpenDesktop "notepad.exe"`：在隔离桌面跑一个程序（实验性）
> - `-Action ListDesktops`：列出当前窗口站的桌面
> 报告输出：`UserData\logs\desktop_isolation_report.json`

## 1. 实测结论（本机 Win10 19045，普通用户会话）

| 项 | 结果 | 说明 |
|---|---|---|
| `CreateDesktop` / `CloseDesktop` | ✅ 可用 | 普通用户可创建 `WinSta0\PaperclipTest-*` 桌面，创建/关闭均成功 |
| 在隔离桌面 `CreateProcess(lpDesktop)` | ⚠️ 部分 | 子进程能启动（返回 PID），但本机探针里子进程未按预期回报（WinForms/GDI 初始化/桌面权限需继续排查） |
| 隔离桌面清理 | ✅ 无残留 | 子进程被终止、桌面关闭后 `OpenDesktop` 失败（桌面已消失），用户桌面无残留窗口 |
| 用户桌面会被打扰吗 | ❌ **会** | 探针里子进程未正确隔离到隐藏桌面时，窗口会出现在用户桌面（前台/光标被改变）——**没有可靠隔离就不应默认开启** |
| 隔离桌面 GDI 截图 | ⚠️ 理论可行/待完善 | 在**该桌面内的进程**调用 `GetDC(NULL)` 得到的是该桌面的表面（可 BitBlt）；宿主进程无法截图别的桌面 |
| DXGI 桌面复制 | ❌ 不可用 | DXGI Desktop Duplication 绑定**活动输出**；非活动桌面没有输出帧（会 access-lost/黑屏）。切换桌面才可截，但会闪屏打扰用户 |
| UIA 跨桌面 | ❌ 不支持（公开 API 范围） | UIAutomation 客户端只能枚举**自己所在桌面**的窗口；宿主进程看不到隔离桌面的窗口（探针 `FindWindow` 返回 0） |
| 输入注入 | ❌ **是会话级，不是桌面级** | `SendInput`/鼠标键盘注入进的是**当前活动输入桌面**；agent 进程即使在隔离桌面，注入仍会打到用户桌面（除非 `SwitchDesktop` 把隔离桌面切成活动桌面→用户会看到）。这是 `CreateDesktop` 无法做到"完全静默操作"的根本原因 |
| Windows Sandbox（Win10 Pro） | ✅ 可作真正隔离环境 | 独立会话/独立桌面，宿主完全无感；支持 `.wsb` 共享文件夹（默认只读，可配 ReadOnly=false）、网络走 vEthernet；无 GPU/DXGI，视觉只能用 GDI/软件渲染；启动约 10-30s，需 4GB+ 内存；建议作为"高风险任务/全隔离"方案，而非日常静默路线 |
| Hyper-V VM | ✅ 可隔离但成本高 | 需启用 Hyper-V（Win10 Pro）、为 VM 分配 4-8GB 内存、维护镜像；适合服务端/测试，不适合普通用户日常 |

**结论**：`CreateDesktop` 能做"隐藏桌面 + 独立进程/窗口"，但**不能让输入静默**（输入是会话级），
也拿不到 DXGI；UIA 跨桌面不可用。因此**不建议**用它实现"agent 静默操作"。

## 2. 推荐路线（已按此交付最小实现）

### 2.1 P0 交付：后台操作模式（推荐，不改桌面/不抢鼠标）
- UI 定位用 **UIA**（`InvokePattern`/`ValuePattern`/`ExpandCollapse` 等）——后台调用，不需要鼠标；
- 必须点像素/无 UIA 时用 **PostMessage/SendMessage 到目标窗口**（`WM_LBUTTONDOWN/UP`、`BM_CLICK`、`WM_SETTEXT`），
  **不调用 SendInput**；必要时先保存/恢复鼠标位置与前台窗口（`GetCursorPos`/`SetCursorPos`、`GetForegroundWindow`/`SetForegroundWindow`）；
- 实测证明（`scripts\desktop_isolation.ps1 -Test BackgroundClick`）：
  ```
  [PASS] PostMessage 点击已投递（WM_LBUTTONDOWN/UP + BM_CLICK）
  [PASS] 按钮收到后台点击（Click 事件触发）
  [PASS] 鼠标位置未变 (200,200 -> 200,200)
  [PASS] 前台窗口未变 (fg=66710 -> 66710)
  ```
  该测试把光标钉在 (200,200)、记录前台窗口，后台点击一个可见但未激活的窗口，点击生效且光标/前台分毫未动。
- 局限（如实标注）：后台点击只对**标准 Win32 控件/接受 window message 的窗口**可靠；Electron/Chromium/canvas 游戏、
  部分 UWP/自绘控件可能忽略 PostMessage，此时需 `SwitchDesktop`/前台点击或退回人工确认。

### 2.2 实验性隔离桌面（仅验证，不默认开启）
`scripts\desktop_isolation.ps1` 提供：
- `-Test IsolatedDesktop`：创建桌面 → 在隔离桌面启动子进程 → 验证用户鼠标/前台不变 → 清理（无残留进程/桌面）；
- `-Action OpenDesktop "notepad.exe"`：在隔离桌面运行程序（用户看不到窗口，Press Enter 结束并清理）。
限制（代码注释与报告已写明）：
- 隔离桌面上的窗口用户看不到，**宿主截图/DXGI/UIA 也拿不到**；截图必须由隔离桌面内的进程自己 GDI 抓（`GetDC(NULL)`），
  再把结果通过共享文件/管道传回；
- `SendInput` 仍是会话级；隔离桌面需要 `SwitchDesktop` 才能接收真实输入（会打扰用户）；
- 因此定位为"跑无 UI/无人值守任务"的实验能力，**不接入 CLI 默认流程**（失败自动回退普通模式）。

### 2.3 全隔离：Windows Sandbox（后续方案，命令示例）
```powershell
# 启用（管理员，一次性）：Windows 功能 → 勾选 "Windows 沙盒" / 或：
Enable-WindowsOptionalFeature -Online -FeatureName "Containers-DisposableClientVM" -All

# 共享文件夹 + 启动脚本（.wsb）：把 dist 共享给沙盒，沙盒内跑 paperclip.exe
<Configuration>
  <MappedFolders>
    <MappedFolder>
      <HostFolder>D:\Paperclip</HostFolder>
      <SandboxFolder>C:\Paperclip</SandboxFolder>
      <ReadOnly>false</ReadOnly>
    </MappedFolder>
  </MappedFolders>
  <LogonCommand>
    <Command>powershell -ExecutionPolicy Bypass -File C:\Paperclip\run_cli.bat "..."</Command>
  </LogonCommand>
</Configuration>
# 运行：WindowsSandbox.exe D:\paperclip.wsb
```
- 沙盒内没有用户桌面干扰；共享文件夹默认**只读**，写回要 `ReadOnly=false`（有风险，只共享工作目录）；
- 无 GPU/DXGI，视觉走 GDI/软件渲染；模型/网络按需配置（默认有网络，可禁）；
- 成本：Win10 Pro、4GB+ 内存、启动 10-30s；适合高风险任务，不适合每次交互。

## 3. 结论摘要（给产品/用户）
1. **不能**用 `CreateDesktop` 做到"agent 静默操作"——输入是会话级，且截图/UIA 跨桌面不可用。
2. 推荐 **后台操作模式**：UIA 后台调用 + PostMessage 点击/输入 + 光标/前台保存恢复（已交付脚本证明光标/前台不变）。
3. 需要真正隔离时用 **Windows Sandbox**（独立会话、无打扰；有启动/资源/无 GPU 成本）；Hyper-V VM 成本更高。
4. 实验性 `CreateDesktop` 能力保留在 `scripts\desktop_isolation.ps1 -Action OpenDesktop`，**不默认启用**。

## 4. 后续建议
- agent-core 侧把 `<click>`/`<type>` 等优先走 UIA/后台消息，前台注入作为 fallback（需 UI 线程/焦点时自动恢复光标与前台）；
- 给用户设置项："静默操作（后台）"/"正常操作（会占用鼠标）"，默认静默；
- 高风险/多开场景提供 Windows Sandbox 打包脚本（`paperclip-sandbox.ps1` + `.wsb` 模板）。
