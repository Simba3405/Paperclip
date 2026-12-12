# Practical acceptance on Windows

The comparisons below used synthetic files, a loopback form, and isolated native fixture windows. They did not change the installed Paperclip or the user's existing application session.

| Scenario | Evidence |
| --- | --- |
| Files and shell | DSH and Paperclip completed equivalent paged reads, searches, literal edits and shell checks. Paperclip `probe_agent --file-tools-only`: 17 checks passed, including unchanged bytes after ambiguous/oversized edits and a nonzero shell exit. |
| Browser form | DSH's isolated browser and Paperclip's isolated headless browser both submitted and observed `Saved: 测试 Alias 42`. `probe_agent --browser-form`: 10 checks passed after adding permission coverage. Serve `tests/fixtures` on loopback port 18749 for this probe. |
| Native window | Both systems invoked Save on separate instances of the same Win32 fixture. Each event log recorded exactly one save. Paperclip's UIA probe targeted a verified HWND/PID and the pointer stayed put. This exercises scoped UIA directly; it does not imply parity for all control types. |
| Real local vision | `probe_vlm --live-window` used the local Qwen2.5-VL-3B at port 18081 to identify the correct side, then independently recognized the saved state after clicking. The fixture driver, not a free-form planner, mapped the answer to coordinates. `probe_vlm --window-only`: 26 checks passed, including stale evidence, overlays, replay, and cross-window cases. |
| In-flight cancellation | Paperclip `probe_agent --shell-cancel`: 7 checks passed. A PowerShell descendant emitted a startup marker; cancellation returned in roughly 0.5 s from command start and its scheduled write did not occur. DSH `job_kill` likewise prevented a delayed write after startup. Delays differed, so this is outcome evidence, not a latency comparison. |
| Permission refusal | Paperclip `probe_agent --policy-only`: 17 checks passed, including shell refusal without marker creation and edit refusal without byte changes or backups. The isolated browser form remained unchanged after blocked input or submit. An explicit yes enabled the same shell action. These are dispatch gates, not OS sandbox guarantees; DSH's restricted modes have not yet been exercised in a separate session. |

CLI and Studio were rebuilt in the checkout. These tests do not demonstrate unrestricted DSH feature parity, a full free-form visual agent loop, or interruption of every blocking tool.
