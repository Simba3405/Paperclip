# 插件外挂程序（MCP stdio）

manifest 里的 `mcp` 块让插件自带一个**外部程序**，PluginManager 会：

1. 用 `command` + `args` 启动子进程（`{{plugin_dir}}` 与相对路径会自动解析成绝对路径）；
2. 通过 stdin/stdout 做 MCP JSON-RPC 握手（`initialize` → `tools/list`）；
3. 把工具注册成 `mcp__<plugin-id>__<tool>`（agent 可以像内置工具一样调用）；
4. 插件停用 / reload / 退出时停止该子进程。

```json
{
  "mcp": {
    "command": "python",
    "args": ["../../../tests/fixtures/fake_mcp_server.py"],
    "env": { "PC_FAKE_MCP_PREFIX": "" },
    "autoStart": true,
    "timeoutMs": 20000
  }
}
```

- 任何可执行程序都行：`.exe`、`node`、`python`、`bat`；也支持 `uvx`/`npx` 启动现成 MCP server。
- 启动失败只影响该插件的 MCP 工具：`PluginInfo.mcpError` 可见，任务继续用其它工具。
- `autoStart=false` 时只在手动启用/调用 `registerTools` 后启动。
- 也可以用普通插件工具（`tools[].command`）直接调任意 exe/脚本，效果等价但走一次性子进程。
