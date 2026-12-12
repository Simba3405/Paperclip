# Third-party notices

Paperclip itself is MIT-licensed (see [LICENSE](LICENSE)). It bundles or links the
components below. Each keeps its own license; this file records what is shipped and
where the full text lives.

## Vendored source (`third_party/`)

| Component | Version | License | Shipped as |
| --- | --- | --- | --- |
| [curl](https://curl.se/) | 8.21.0 | curl (MIT-like) | headers + `libcurl-x64.dll` + import lib |
| [Dear ImGui](https://github.com/ocornut/imgui) | 1.90.1 | MIT | source |
| [JSON for Modern C++](https://github.com/nlohmann/json) | 3.11.3 | MIT | header only |
| [SQLite](https://sqlite.org/) | 3.53.2 | Public domain | amalgamation source |
| [stb_image / stb_image_write](https://github.com/nothings/stb) | 2.32 | Public domain (MIT alternative) | headers |

## Runtime dependencies (not vendored in this repository)

| Component | Version | License | Notes |
| --- | --- | --- | --- |
| [Qt 6](https://www.qt.io/) Widgets, Gui, Core, Network | 6.5+ (built with 6.8.x) | LGPL-3.0 (or commercial) | **Dynamically linked.** Only the Qt Studio frontend needs it. Release packages ship the Qt DLLs staged by `windeployqt`; if you redistribute them you must also comply with the LGPL (keep the DLLs replaceable, ship the license text). |
| Windows SDK / UIAutomation, DXGI, DWM, GDI+ | system | Microsoft | OS components, not redistributed |

The console and CLI executables (`paperclip.exe`, probes) do not need Qt; they link the
MinGW runtime statically and only require `libcurl-x64.dll` next to the binary.

The Qt DLLs staged by `windeployqt` are themselves prebuilt with MinGW, so they import
`libgcc_s_seh-1.dll` / `libstdc++-6.dll` / `libwinpthread-1.dll` and they also import each
other. Those three therefore ship in the release package even though none of our own
executables imports them. This is the LGPL-3.0 relinking situation described above: the Qt
DLLs stay replaceable as plain files next to the executable.

## Full license texts

- curl: `third_party/curl/include/curl/curlver.h` carries the license header; the full
  text is at <https://curl.se/docs/copyright.html>.
- Dear ImGui: header block of `third_party/imgui/imgui.cpp`; full text at
  <https://github.com/ocornut/imgui/blob/master/LICENSE.txt>.
- JSON for Modern C++: `SPDX-License-Identifier: MIT` in `third_party/json/json.hpp`;
  full text at <https://github.com/nlohmann/json/blob/develop/LICENSE.MIT>.
- SQLite: blessing notice at the top of `third_party/sqlite/sqlite3.h`; details at
  <https://sqlite.org/copyright.html>.
- stb: header block of `third_party/stb/stb_image.h`; full text at
  <https://github.com/nothings/stb/blob/master/LICENSE>.
- LGPL-3.0: <https://www.gnu.org/licenses/lgpl-3.0.html>.

## Icons and branding

`assets/branding/` is original artwork for this project and is covered by the same MIT
license. No third-party icon sets are bundled.
