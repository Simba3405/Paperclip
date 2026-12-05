# Paperclip v0.4.3 (Windows x64)

- Desktop mode now launches applications through Windows desktop controls, not shell jobs that terminate their child processes on exit. Named mouse clicks require a unique exact accessible label and a verified foreground hit. QQ launch and persistence after the agent exited were verified without signing in.
- Studio shows grouped tool calls, arguments, results, errors, and target application. Desktop runs show a progress and stop overlay with a click indicator. Chat supports Markdown, keeps user and assistant messages on opposite sides, and carries recent context into follow-up runs.
- The provider connection button now sends a request to the selected model. Integration tests cover HTTP 200 and 401 and reject redirects without forwarding credentials.
- Desktop and command-line workflows use separate instructions and tool sets. Runs have no default fixed step limit and can still be cancelled.

Standard packages do not include model weights or private API keys. Configure your provider in Studio after installation; local model downloads remain optional.
