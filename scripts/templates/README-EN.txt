Paperclip v0.5.0 (Qt 6 visual workbench + cloud vision API + plugins/MCP)
=========================================================================

Paperclip portable edition v2 — runtime instructions
====================================================

By default Paperclip uses the cloud vision API (Settings → API: add a DeepSeek or any other
OpenAI-compatible key and you can view images / read the screen).
The local vision model is an optional download: double-click download_models.bat, or download and
switch tiers in Settings → Local Model.
Since v0.5.0 the desktop workbench defaults to the Qt 6 build (paperclip_qt_studio.exe); the legacy
ImGui workbench is bundled only with -WithLegacyStudio packaging (run_studio_legacy.bat); normal
release packages do not include it.

  The installer wizard lets you choose Simplified Chinese or English (the language dropdown shown
  during setup); the bundled documentation is available in both languages.

[MOST IMPORTANT] Copy the whole folder together — do not copy the exe alone!
  Required contents: paperclip*.exe + Public\config.txt + UserData\ + the other DLLs/subfolders
  (the Qt UI also needs Qt6Core/Qt6Gui/Qt6Widgets.dll and platforms\qwindows.dll etc.;
  windeployqt puts all of them into this package; without these files the UI will not open).
  The main program statically links the MinGW runtime (libwinpthread/libstdc++/libgcc are built in),
  while the Qt UI's Qt DLLs need libgcc_s_seh-1.dll / libstdc++-6.dll / libwinpthread-1.dll shipped
  with the package; these are already inside as well — do not delete them separately.
  If it will not open or reports missing DLLs: double-click run_doctor.bat; the same check
  is available from the command line as paperclip_doctor.exe — it verifies every
  dependency and suggests fixes.

Licence and documentation (all bundled in this package, readable offline)
  LICENSE                Full MIT licence text (Paperclip is open source under MIT)
  THIRD_PARTY_NOTICES.md Third-party component licences: curl / Dear ImGui / nlohmann
                         json / SQLite / stb, plus the LGPL-3.0 dynamic linking notes for
                         Qt 6 (the Qt DLLs stay replaceable)
  CONTRIBUTING.md        Development process, build environment, and the four merge gates
  README.md              Simplified Chinese full manual (features, measured data,
                         project structure, tool protocol)
  README.en.md           English (this document's full version)
  docs\                  All technical documentation, grouped by topic:
    RELEASE_0.5.0.md                    Changes and deliverables of this release
    RELEASE_0.4.8.md etc.               Release notes of earlier versions (0.2.3 / 0.3.0 /
                                        0.4.0_RC1 / 0.4.3 - 0.4.8)
    LOCAL_MODEL.md                      Local models: tiers, mirrors, tuning, common errors
    VISION_GUIDE.md                     Vision engine and per-layer performance
    VISION_ENGINE.md                    Vision engine design
    LOCAL_VLM_PROMPTS.md                Local VLM prompts and tuning
    PLUGINS.md                          Plugins and MCP integration
    CODING_WORKFLOW.md                  Coding workflow: permission profiles, workspaces,
                                        structural refusals
    DESKTOP_OPERATION_SKILL.md          Desktop operation Skill
    ARCHITECTURE.md                     Architecture overview and layering
    BROWSER.md                          Browser automation
    WORKFLOWS.md                        Long tasks / workflow orchestration
    HISTORY_RECOVERY.md / HISTORY_SCALE.md
                                        Session history and scale
    VIRTUAL_DESKTOP.md                  Virtual desktop
    IME_TEST.md / WEBUI_TEST.md / PRACTICAL_ACCEPTANCE.md
                                        Test and acceptance manuals
    STATUS.md                           The complete development status log (very long, by date)

  The documents above match the repository docs\ folder; all of them are
  bundled in this package and can be read offline.

0) Ready to use out of the box (Paperclip-v0.5.0-full, the built-in model edition)
   This package already contains the complete local vision model (Qwen2.5-VL-3B + mmproj, about
   3.1GB) and the llama.cpp runtime, **so nothing has to be downloaded — copy it and it works**:
   - On first run, run_cli.bat / run_studio.bat start the local vision service automatically
     (port 8081, about 4.6GB of memory, first load about 5-10s);
   - Language (planning/chat) still goes through the cloud API; just edit Public\config.txt and
     replace sk-REPLACE_ME with your own key;
   - Offline use is also possible: visual understanding runs on the built-in Qwen2.5-VL-3B
     (<vlm>), and high-frequency UI grounding runs on local CV/OCR (millisecond level);
   - The extra local_ai\ folder is the built-in model (local_ai\bin\llama-server.exe and all its
     runtime DLLs + local_ai\models\Qwen2.5-VL-3B...); do not delete it. Manual control:
     scripts\local_model.ps1 -Action start -Mode hybrid / status / stop (run in PowerShell).
   - The built-in package already sets `option vlm_max_width` to 800 (one <vlm> call takes about
     5-7s on a CPU; 1280 would take ~26s).
   - For fully offline use (no cloud key): the small text model has to be downloaded as well, see
     section 7) below.
   - Vision tiers can be switched to suit the machine (the built-in default is Qwen2.5-VL-3B): see
     section 8).

8) Vision model tiers (choose by machine performance; the built-in package defaults to Qwen2.5-VL-3B)
   This package ships the recommended tier ("our pick"); users may switch to a more memory-friendly
   or stronger vision model:
     powershell -ExecutionPolicy Bypass -File scripts\local_model.ps1 -Action list-models
     powershell -ExecutionPolicy Bypass -File scripts\local_model.ps1 -Action download-models -ModelSet vl7b
     powershell -ExecutionPolicy Bypass -File scripts\local_model.ps1 -Action stop
     powershell -ExecutionPolicy Bypass -File scripts\local_model.ps1 -Action start -Mode hybrid -ModelSet vl7b
   Tiers (the sizes describe the vision model part only):
     tiny      SmolVLM2-500M   about 0.5GB   RAM ≥2GB        fastest; only for simple scenes
     balanced  SmolVLM2-2.2B   about 1.6GB   RAM ≥3GB        lightweight, low memory
     vl3b      Qwen2.5-VL-3B   about 3.0GB   RAM ≥6GB        ★default (built-in) / Chinese UI / accurate CAPTCHAs
     vl7b      Qwen2.5-VL-7B   about 5.6GB   RAM ≥12GB       stronger but slower; total RAM ≥16GB recommended
     minicpm   MiniCPM-V 2.6   about 5.3GB   RAM ≥10GB       annotation / offline OCR only (very slow on CPU)
   `-Action download-models` only downloads, it does not start anything (ModelScope fast mirror for
   China, atomic .part rename, single-instance lock);
   `-Action status`/`list-models` display "built-in / downloaded / not downloaded" and the recommen-
   ded memory, and raise a WARN when memory is insufficient.

9) Plugin folder (plugins\, optional)
   Put Paperclip plugins (the unpacked .pcplugin folder, or any folder containing pcplugin.json)
   under plugins\; the program scans and loads them automatically at startup. The bundled plugins\
   folder initially holds only a README.txt placeholder; having no plugins does not affect use.

1) First use
   - Edit Public\config.txt: replace sk-REPLACE_ME with your own API key.
     (DeepSeek console https://platform.deepseek.com/ , or any OpenAI-compatible endpoint)
   - Without a key you can still use run_cli.bat for an offline self-check; local vision and Office
     tools need no key.
   - Never post config.txt to a public repository or group chat (it contains the key).

2) Running
   - run_cli.bat                  command-line self-check (paperclip.exe --selftest, offline, no network)
   - run_studio.bat               Qt 6 visual workbench (default; on-screen preview needs a GPU with D3D11,
                                  without a discrete GPU it falls back to software rendering)
   - run_studio_legacy.bat        legacy ImGui workbench (only when paperclip_studio.exe is
                                  bundled in the package)
   - paperclip.exe --help         show all command-line options
   - paperclip.exe "帮我做的事"   run a real task (needs an API key)
   - paperclip_doctor.exe         environment self-check (PASS/WARN/FAIL + suggested fixes)
   - paperclip_benchmark.exe      end-to-end acceptance (creates its own target window,
                                  never clicks the real desktop)

3) Common problems
   - Reports a missing libcurl-x64.dll:
     the copy is incomplete. Unzip the whole archive again and make sure libcurl-x64.dll sits in
     the same folder as paperclip.exe.
   - Double-clicking run_studio.bat reports missing Qt6Core.dll / Qt6Gui.dll / Qt6Widgets.dll,
     or the error "could not find or load the Qt platform plugin windows":
     the Qt build must keep the Qt6*.dll files plus the platforms\, styles\, imageformats\ and tls\
     subfolders; unzip the whole folder again, never copy only the exe and never move the
     subfolders away.
   - Reports missing libwinpthread-1.dll / libstdc++-6.dll / libgcc_s_*.dll:
     the Qt UI in this package really does need these three runtime DLLs (they ship with the
     package and serve Qt6*.dll); if they are missing, only the exe was copied instead of the whole
     folder. Unzip the whole folder again, do not copy only the exe.
   - Cannot find Public/config.txt, or it fails to parse:
     make sure the whole Public folder sits next to the exe; the format is one
     `text <alias> <base_url> <api_key> <model_id>` line per entry.
   - UIA unavailable (grounding gets slower / degrades):
     Windows 10/11 includes UIAutomation; if doctor reports it missing, upgrade the OS or repair the
     system files. The engine falls back to Win32 child windows + CV + OCR by itself and can still
     operate classic applications normally.
   - OCR unavailable:
     Settings → Time and language → Language → Add a language → Chinese (Simplified); restart the
     program after installing it.
   - Cannot write UserData when placed under Program Files:
     put the whole folder in a user-writable directory (for example D:\Paperclip), not in Program
     Files.
   - SmartScreen / antivirus blocking: the program is unsigned — choose "More info → Run anyway",
     or add a trust exception.
   - DXGI capture unavailable in a Remote Desktop / VM session: it falls back to GDI screenshots
     automatically (lower frame rate but still usable).

4) System requirements
   - Windows 10 / 11, 64-bit (x64)
   - DXGI desktop duplication needs Win8+ (Win10 recommended); OCR needs Win10 1809+
   - A GPU supporting D3D11 for Studio; it also works without a discrete GPU (falls back to
     WARP/GDI)

5) Folder reference
   Public\config.txt         configuration (put the API key here)
   UserData\                 runtime data: logs, memory database, screenshots, recorded
                             scripts (can be migrated with the package)
   libcurl-x64.dll           HTTP library (the only third-party DLL the command-line
                             programs need)
   Qt6Core/Gui/Widgets.dll   Qt 6 runtime (required by the Qt workbench; Qt6Network.dll
                             is used by plugins)
   libgcc_s_seh-1.dll / libstdc++-6.dll / libwinpthread-1.dll
                             MinGW runtime required by the Qt UI
   platforms\                Qt platform plugins (qwindows.dll, required by the Qt build; the
                             UI will not open without it)
   styles\ imageformats\ tls\ generic\ networkinformation\
                             Qt plugin folders (generated by windeployqt)
   scripts\local_model.ps1   local model manager (start/stop/status/bench/route switch)
   docs\LOCAL_MODEL.md       local model guide (tiers/mirrors/tuning/common errors)
   local_ai\bin\             built-in llama.cpp runtime (Paperclip-v0.5.0-full complete
                             package only; llama-server.exe + DLLs)
   local_ai\models\          built-in vision model (complete package only;
                             Qwen2.5-VL-3B-Instruct-Q4_K_M + mmproj f16, about 3.1GB)

6) Recommended: strong local vision + cloud language (hybrid mode)
   Why: language planning/chat uses a cloud large model (DeepSeek flash/pro) — stronger and faster;
   visual understanding uses a strong local model (Qwen2.5-VL-3B) — saves tokens, keeps privacy and
   still recognises the screen offline (Chinese OCR/UI/game screens). Only about 4GB of memory is
   needed.

   First deployment (needs network access to download the prebuilt llama.cpp package + the
   Qwen2.5-VL-3B model, about 3.1GB; downloads are off by default, so -Download must be given
   explicitly):
     powershell -ExecutionPolicy Bypass -File scripts\local_model.ps1 -Action setup -Mode hybrid -Download
     powershell -ExecutionPolicy Bypass -File scripts\local_model.ps1 -Action start -Mode hybrid
     powershell -ExecutionPolicy Bypass -File scripts\local_model.ps1 -Action config -Mode hybrid

   Note: **the Paperclip-v0.5.0-full complete package already contains the model and runtime above,
   so the download step is not needed** — go straight to:
     powershell -ExecutionPolicy Bypass -File scripts\local_model.ps1 -Action start -Mode hybrid
     powershell -ExecutionPolicy Bypass -File scripts\local_model.ps1 -Action config -Mode hybrid
   (run_cli.bat / run_studio.bat also start it for you when 8081 is not running, so nothing has to
   be done by hand).

   Afterwards run as usual (language goes to the cloud; the DeepSeek key must be set in
   Public\config.txt):
     paperclip.exe "用命令行列出当前目录里的文件"
     paperclip.exe --profile local "看一下屏幕上是什么"
     scripts\local_model.ps1 -Action status        (port/model/RSS/available memory/config mode)
     scripts\local_model.ps1 -Action bench -Mode hybrid   (local vision ttft / tok/s benchmark)
     scripts\local_model.ps1 -Action stop          (stop the local vision service)

   Cloud only / fully local:
     -Action config -Mode cloud       drop the local routing block (cloud API only)
     -Action start -Mode full-local + -Action config -Mode full-local
                                      text + vision both local (about 5.8GB of RAM)

7) Fully local mode (no cloud API, optional, for complete offline use)
   Replace the cloud API with llama.cpp (CPU inference) + small models (text Qwen2.5-1.5B +
   vision SmolVLM2-2.2B, about 5.8GB of RAM):
     powershell -ExecutionPolicy Bypass -File scripts\local_model.ps1 -Action setup -Mode full-local -Download
     powershell -ExecutionPolicy Bypass -File scripts\local_model.ps1 -Action start -Mode full-local
     powershell -ExecutionPolicy Bypass -File scripts\local_model.ps1 -Action config -Mode full-local
     paperclip.exe --profile local "用命令行列出当前目录里的文件"

   Notes:
   - When memory is tight, start only the text service (vision queries then fall back to local
     CV/OCR automatically):
       powershell -ExecutionPolicy Bypass -File scripts\local_model.ps1 -Action start -Mode full-local -SkipVision
   - -Action config backs up Public\config.txt → config.txt.bak_local first and then replaces only
     the marked block; local models run as no-key (no API key needed) and the cloud model lines stay
     in place so you can switch back at any time.
   - Small models have limited ability: planning is slower and complex tasks need more steps. For
     Chinese text recognition use local OCR (very accurate); the VLM is better at answering "what is
     in the picture". See docs\LOCAL_MODEL.md for details.

Local vision model download entry
------------------------------------
- The built-in edition (Paperclip-v0.5.0-full) already ships Qwen2.5-VL-3B and works out of the box.
- Standard edition / want a stronger tier: double-click download_models.bat to view the tiers and
  download them (tiny/balanced/vl3b/vl7b/minicpm).
- Or choose a tier and click download/start in Studio "Settings → Vision Model (Local)"; the top
  bar also has the "Vision Model" and "Vision API" entries.
