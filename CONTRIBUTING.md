# 参与 Paperclip

感谢你有兴趣。这是一个 Windows 上的本地视觉优先电脑操作 AI：C++20 + CMake，Qt 6 Widgets 做 Studio 前端，控制台/CLI 部分不依赖 Qt。

## 环境

- Windows 10/11 x64
- CMake 3.20+、MinGW-w64（GCC 13+）或 MSVC 2022
- Qt 6.5+（仅 `paperclip_qt_studio` 需要；不装 Qt 就保持 `-DPC_BUILD_QT_STUDIO=OFF`，控制台部分照常构建）

```powershell
cmake -S . -B build -G "MinGW Makefiles" -DCMAKE_BUILD_TYPE=Release -DPC_BUILD_QT_STUDIO=ON
cmake --build build -j
.\build\bin\pc_tests.exe
```

Qt 路径通过 `-DCMAKE_PREFIX_PATH=<Qt>/6.8.x/mingw_64` 指定；打包脚本会从 `<build>/CMakeCache.txt` 里读 `WINDEPLOYQT_EXECUTABLE`。

## 提交前自检

这四条是合并的最低门槛，缺一条就别提 PR：

```powershell
cmake --build build                       # 必须零错误
.\build\bin\pc_tests.exe                  # 单元测试
.\build\bin\paperclip.exe --selftest      # 端到端自检
.\build\bin\paperclip_qt_studio.exe --smoke   # UI 冒烟（退出码 0）
```

涉及 Studio 或编码工作流时再跑：

```powershell
python -X utf8 tests\e2e\test_studio_events.py .\build\bin\paperclip.exe
python -X utf8 tests\e2e\test_coding_workflow.py .\build\bin\paperclip.exe
```

`tests\e2e\` 下的脚本是纯 `python`（不用 pytest），第一个参数是发行目录或可执行文件。

## 代码约定

- 源码 UTF-8。**不要用 PowerShell 的 `Set-Content` / `Out-File` 写 `.cpp`**：它们会按控制台代码页（GBK）往返，把中文字面量写成 `?` 且不可逆。用编辑器、`write`，或 `[System.IO.File]::WriteAllText($p, $s, (New-Object System.Text.UTF8Encoding($false)))`。
- 面向用户的字符串走 `pc::qtstudio::tr("中文", "English")`，中文在前英文在后；`.rodata` 里两者紧邻存放，方便对照。
- 平台相关代码放 `src/platform/win/`，`include/paperclip/platform/` 只放接口。
- 不要新增第三方依赖；确实需要时先开 issue 讨论，并在 `THIRD_PARTY_NOTICES.md` 登记。

## 安全相关

这个程序会真的操作你的桌面、读写文件、跑命令。改动权限闸（`src/agent/permissions.cpp`）或工具分发（`src/agent/tools.cpp`）时：

- 结构性拒绝（越界路径、非法参数）应当先于权限提问，别给用户一个答了也没用的弹窗。
- 任何新的「执行外部程序」路径都必须经过 `ToolPermission` 判定和 `askHook` 确认。
- PR 里说明为什么这个动作需要新权限，以及拒绝时会发生什么。

## 提交信息

一句话说清改了什么、为什么。中英文都行。一个提交一件事；重构和功能分开。

## 报告问题

请附上：版本（`paperclip.exe --version`）、Windows 版本、复现步骤、期望与实际行为，以及 `--selftest` 或 `--smoke` 的输出。日志默认在 `%LOCALAPPDATA%\Paperclip\`。**贴日志前先删掉 API Key 和截图里的隐私内容。**
