# Paperclip v0.4.4 (Windows x64)

- Desktop runs show a distinct blue AI cursor at the last dispatched mouse location until the run ends. This is an input-transparent overlay, not a second Windows input device; desktop actions still use native mouse input.
- Chat groups adjacent tool calls into expandable rows, collapsed by default during a run and when reopening a session. The separate inspector remains available.
- Desktop mode blocks named installer, download, and executable results and does not use coordinate clicks or keyboard confirmation for Windows Search. It stops if Windows reports an unavailable input desktop or if desktop capture repeatedly fails.
- When the user names a desktop shortcut, Desktop mode can double-click the exact visible icon after checking its local `.lnk` target and live hit point. If the icon is covered, it asks for the desktop to be shown instead of falling back to a search result.
- Desktop CLI runs default to a 24,000-token cumulative planning budget unless a positive token budget is configured. The working history is compacted more aggressively. There is still no fixed step limit by default.

The standard distribution does not include model weights or private API keys.
