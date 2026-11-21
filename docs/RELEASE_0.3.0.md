# Paperclip 0.3.0 for Windows

This release keeps the existing Studio runtime and refreshes its light/dark theme, live canvas status, and inspection details. Successful agent click dispatches can show a blue pointer and ripple on the live canvas; this is feedback about the dispatch, not proof of an application state change. The target application's state should be observed separately. Qt Widgets is the proposed migration path; Qt is not required or included in this release.

File tools now include `stat`, `mkdir`, and `copy_file`. Directory creation is one level only. Copying is bounded (8 MiB by default, 64 MiB maximum), and replacing an existing destination requires explicit `overwrite="true"`. Write permission and dry-run settings still apply. Application tool rules are not operating-system sandboxing.

## Visual acceptance

An isolated Win32 fixture was tested with a real local Qwen2.5-VL-3B server. The agent observed the target, issued a scoped click, and separately recognized the saved state before stopping. The full agent fixture took about 26 seconds; this is not a game frame loop benchmark. The same workflow using the optional cloud planner was not verified because the provider rejected authentication. No QQ conversation was tested or modified.

See [Practical acceptance](PRACTICAL_ACCEPTANCE.md) for the representative DSH comparisons using synthetic files, browser and native fixtures, and cancellation. These do not establish full DSH parity.

The standard payload ships without model weights or real API credentials. The local-model download path remains available, and a valid provider credential is required for cloud model calls. The 0.3.0 installer uses a separate app ID and default directory from older versions.
