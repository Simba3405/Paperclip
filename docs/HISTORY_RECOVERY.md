# 任务检查点与恢复计划

显式传入 `--history-archive PATH` 时，CLI 会记录任务检查点。中断后先查看检查点：

```powershell
paperclip.exe --history-archive session.sqlite3 --history-inspect 0
```

`0` 表示最新检查点。`dispatch_pending` 表示派发前记录已落盘，但中断后无法判断工具是否执行或是否产生了外部变化。即使是 `tool_returned`，也不代表期望的外部状态已达成。先独立核实当前状态。启用归档时，自动观察也会记录检查点；失败的 UI 动作不会自动换候选重试。

然后可以用明确的检查点 ID、确认后的当前目标和刚观察到的事实，请模型生成供人审阅的计划：

```powershell
paperclip.exe --history-plan 1 --history-archive session.sqlite3 --current-goal "只查看联系人搜索结果" --current-evidence "刚核实：联系人列表中显示没有匹配结果"
```

- `--history-plan` 必须是第一个参数，ID 必须大于零。三个命名参数均必填。
- 该命令向配置中的 `chat` 文本模型发送一次请求。输入包含当前目标、用户报告的当前证据、所选检查点的元数据和旧目标摘录。模型若在云端，这些内容会离开本机；不要输入密钥或无关个人信息。
- 命令不会自行核实当前状态，也不会发送截图、召回其他归档内容、执行工具或更改检查点。返回的 JSON 中 `executed` 始终为 `false`；`plan` 是模型原文，可能有误，不可直接执行。
- 要继续实际任务，请审阅计划并提交新的明确任务；本命令不会自动续跑。

## 回归测试

```powershell
python tests/e2e/test_history_plan.py build/bin/paperclip.exe
```

测试使用合成联系人场景、临时配置和回环模拟模型，覆盖缺少当前证据、无效或不存在的检查点、单次请求、归档隔离以及模型返回工具语法时不派发。
