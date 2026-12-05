# Packaging

The Windows installer (Inno Setup 6, per-user, unsigned) is produced by two
scripts that live in this repository:

    .\scripts\package.ps1 -SkipProbes      # stage dist\Paperclip-v0.5.0
    .\scripts\paperclip.iss                # compile with Inno Setup 6 (ISCC.exe)

## 1. Stage the portable package

    .\scripts\build.ps1
    .\scripts\package.ps1 -SkipProbes

This writes `dist\Paperclip-v0.5.0\` (add `-Zip` for a timestamped zip, or
`-BundleModels` for the ~3.2 GB offline variant). The script:

* copies the release binaries from `<BuildDir>\bin` and stages the Qt 6 runtime
  with `windeployqt` (auto-detected from `<BuildDir>\CMakeCache.txt`; override
  with `-QtSdkDir` / `-WindeployQt`);
* adds the MinGW runtime DLLs so the folder is copy-and-run on a clean Windows
  10/11 x64 machine;
* **always sanitizes `Public\config.txt`**: every real API key becomes a
  placeholder, `config.txt.example` is used as the template;
* copies the user-facing docs listed in `$docFiles` and the built-in plugins.

Nothing in the package is built by the packaging step — run the build first.

## 2. Compile the installer

    & "<path-to>\Inno Setup 6\ISCC.exe" scripts\paperclip.iss

`scripts\paperclip.iss` reads `MyAppVersion` (currently `0.5.0`) and derives
`DistDir` and the setup file name from it, so bumping the version there and in
`CMakeLists.txt` is enough. Output lands in `dist\Paperclip-v<version>-Setup.exe`.

## Verification checklist

Run these against the staged folder before calling a release done:

| Step | Command | Pass condition |
|---|---|---|
| Unit tests | `build\bin\pc_tests.exe` | exit 0, `0 failed` |
| CLI self-check | `build\bin\paperclip.exe --selftest` | exit 0 |
| UI smoke | `build\bin\paperclip_qt_studio.exe --smoke` | exit 0, prints `SMOKE_OK` |
| Version identity | `build\bin\paperclip.exe --version` | `Paperclip 0.5.0` |
| Events e2e | `python -X utf8 tests\e2e\test_studio_events.py build\bin\paperclip.exe` | exit 0 |
| Coding e2e | `python -X utf8 tests\e2e\test_coding_workflow.py build\bin\paperclip.exe` | exit 0 |

`paperclip_qt_studio.exe --smoke` writes to stderr; capture both streams and
check the exit code (`0` = pass, `2` = a `SMOKE_*_FAILED` stage).

Silent install / uninstall for a manual check:

    dist\Paperclip-v0.5.0-Setup.exe /SILENT /LOG=install-log.txt
    "%LOCALAPPDATA%\Paperclip\unins000.exe" /SILENT

## Notes

* The installer is per-user (`%LOCALAPPDATA%\Paperclip`) and unsigned, so
  Windows SmartScreen will warn on first run.
* The PowerShell scripts stay pure ASCII so Windows PowerShell 5.1 parses them
  correctly regardless of the console code page; user-facing Chinese text lives
  in the Qt resources and the `.isl` overlay.
* `scripts\package.ps1` refuses to finish if a real-looking `sk-...` key is still
  present in the staged `Public\config.txt`.
