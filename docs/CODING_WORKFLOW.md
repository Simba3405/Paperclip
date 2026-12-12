# 开发工作流

Studio 中先选工作区，再选权限档。工作区决定「工作区内」这一档的写入边界，权限档决定哪些动作要先问你；切换目录或开始下一次运行都会回到默认档，聊天中的同意不会修改工作区或权限。

默认「自动」会把明确的开发请求交给开发工作流，不把「在桌面上开发」解释为允许发送桌面输入。只想检查时不选「工作区内」档（只读档连工作区内写入也要先问）；CLI 中相应地去掉 `--allow-workspace-write`。

```powershell
.\paperclip.exe --coding-workflow --workspace 'D:\Projects\Snake' --permission workspace --goal '创建贪吃蛇，运行可用的检查'
```

工作流仍然不采集桌面，但**工具不再被路线藏起来**：同一句 `--coding-workflow --workspace …` 里，模型如需看屏幕或跑命令，会按权限档向你申请一次（弹窗 / 命令行三选一），而不是报「此工具在 coding 模式下被禁用」。可以按行读取、在项目内搜索、写入和精确编辑。`patch` 默认只预览，`apply=true` 时才重新检查唯一匹配并写入。工作区限制针对内置文件工具，不是系统沙箱。

## 结构性拒绝 vs 权限提问

工作区就是这条路线上的边界，所以**越界不会变成一次可以答「是」的提问**——那样等于先给你一个承诺，文件工具紧接着又拒绝。两类情况直接返回明确错误码：

| 情形 | 错误码 | 说明 |
| --- | --- | --- |
| 文件工具的路径跑出工作区 | `coding_path_denied` | `ls`/`read`/`write`/`edit`/`grep`/`patch`/`check` 先解析路径；`../outside.txt` 这类越界直接拒，不弹窗 |
| `<build …/>` / `<test …/>` 带任何参数 | `coding_task_arguments` | 预设（exe/argv/cwd/timeout）由操作者维护，模型只能请求，不能改 |

相对路径按**工作区**解析（不是进程启动目录），所以 `write notes.txt` 落在项目里，与你用 `--workspace` 指定的目录一致。

## 语法检查

`check` 支持 JSON 和 Python，**不执行项目源码**：JSON 在进程内校验，Python 只跑工具自带的固定语法脚本。因此它不算「命令行」权限档，不会为每次语法检查弹一次审批。Python 需要在启动前由操作者设置 `PAPERCLIP_PYTHON_EXE`，指向项目外可信的本地 CPython 3.11+ 安装中的 `python.exe`。未配置或运行时不符合要求会明确返回未检查。

## 构建与测试

构建和测试默认没有可执行预设。要启用，在项目外放一份由操作者维护的 JSON，并在启动前将 `PAPERCLIP_CODING_TASKS` 指向它。以下是示例，路径与参数需匹配实际工具链和项目：

```json
{
  "workspace": "D:\\Projects\\Snake",
  "build": {
    "exe": "C:\\Tools\\CMake\\bin\\cmake.exe",
    "argv": ["--build", "build"],
    "timeout_ms": 60000
  },
  "test": {
    "exe": "C:\\Tools\\CMake\\bin\\ctest.exe",
    "argv": ["--test-dir", "build", "--output-on-failure"],
    "timeout_ms": 60000
  }
}
```

至少提供一个预设。模型只可请求 `<build/>` 或 `<test/>`，不能修改程序、参数或工作目录；每次实际运行前都需人工确认一次（预设工具自己弹的那一次，列出 exe / argv / 工作区 / 超时），不会再叠加一次通用的「执行命令行程序」询问。任务受进程权限设置、超时、取消及日志上限约束。**构建和测试可执行项目代码，拥有当前用户权限。只批准信任的项目与工具。**
