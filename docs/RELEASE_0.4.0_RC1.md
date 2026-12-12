# Paperclip v0.4.0-rc1 acceptance

## Live office handoff

The packaged CLI, using the official DeepSeek API (`deepseek-flash`) and the built-in isolated browser, handled a Chinese handoff note and three same-title tickets. It followed the latest instruction, selected the only open ticket for the East warehouse, filled three fields, saved once, read a per-run random receipt from the rendered page, and reported both the ticket and receipt. The harness checked the server's persisted record independently, including that neither decoy ticket received a submission. No human selected a ticket, filled a field, or clicked Save. All records were synthetic; no QQ or private content was used.

- First run: selected the correct ticket but reached the 24-step cap before saving. It also attempted unknown markup and a shell call that policy denied. No records were changed.
- After clarifying XML tool invocation in the task and setting a 40-step ceiling: 23.6 s, 20 steps, 17 tool calls, all acceptance checks passed.
- Repeat with a stricter final-answer assertion: 17.7 s, 15 steps, 13 tool calls, 7/7 checks passed. The 40-step ceiling was not reached.

Reproduce from the repository root with Python 3.9+, Edge or Chrome installed, an official DeepSeek test credential in the process-only `PC_PROVIDER_ACCEPTANCE_KEY` environment variable, and optionally `PAPERCLIP_ACCEPTANCE_MODEL` (default `deepseek-flash`):

```powershell
python -B tests/e2e/test_office_handoff.py dist/Paperclip-v0.4.0-rc1/paperclip.exe
```

This covers the runtime and browser, not a visual-model desktop workflow or a run initiated by interacting with the Qt UI. The candidate's Studio event pipe was separately verified for UTF-8, exact goal text, token usage, diagnostic separation, and cooperative cancellation against a loopback model stub.

## Package verification

- Portable ZIP: `Paperclip-v0.4.0-rc1-20261121-1148.zip` (75.4 MiB). SHA-256: `38D6CA330006DB2FA9DBF78F127879DC22FAB65152E34C17D7EDB9415FAF4A25`.
- Installable RC: `D:\Paperclip-v0.4.0-rc1-Setup.exe`. SHA-256: `67379A13980937E668CA55F260701CDBDD69296DB69644A6F908B00DE919AA7B`. Built with `ISCC.exe /DReleaseSuffix=-rc1 scripts/paperclip.iss`. The RC has its own application ID and uninstall entry; an isolated install and uninstall left the existing 0.3.0 registration intact.
- The portable folder and the isolated installed copy launched Qt Studio with only Windows directories on PATH and reported CLI version `0.4.0`. The payload includes the Qt 6.8.3 runtime, not model weights or configured API keys.
- Release backups and per-file SHA-256 inventories are under `%LOCALAPPDATA%\Paperclip\release-backups\v0.4.0-rc1-rollover`. Previous releases are archived as artifacts, not retroactively represented as Git commits.

## Remaining release gates

The practical workflow acceptance passed; full legacy Studio parity is not certified. The Team panel observes events but does not yet reproduce legacy team controls. The plugin panel is read-only. The Qt vision panel's live desktop path has not had a focused end-to-end acceptance run in this candidate, and several legacy preview behaviors (direct interaction, global screenshot shortcut, rich hover details) have not been migrated. The existing user installation was not replaced.
