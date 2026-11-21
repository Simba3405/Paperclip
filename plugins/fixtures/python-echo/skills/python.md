# Python 插件示例

manifest 的 `tools[].command` 可以是**任意命令**（python/node/自定义 CLI）：

```json
{
  "name": "python_echo",
  "command": "python \"{{plugin_dir}}/scripts/echo.py\" \"{{text}}\"",
  "args": [{ "name": "text", "required": true }]
}
```

- `{{plugin_dir}}` 会被替换成插件目录的绝对路径；
- `{{text}}` 等占位符来自工具参数（必填参数缺失会被拒绝）；
- 子进程工作目录 = 插件目录，超时取 `timeout_ms`；
- 权限继承 `permissions.allow_shell` + ToolPolicy（`allow_shell=0` 时拒绝执行）。
