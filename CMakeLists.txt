cmake_minimum_required(VERSION 3.20)
project(paperclip VERSION 0.5.0 LANGUAGES C CXX)

# Windows resources: app icon + version info (windres)
enable_language(RC)
set(CMAKE_RC_FLAGS "${CMAKE_RC_FLAGS} -I${CMAKE_SOURCE_DIR}/assets/branding")
set(PC_BRANDING_RC "${CMAKE_SOURCE_DIR}/assets/branding/branding.rc")

# ----------------------------------------------------------------------------
# Paperclip build (Windows / MinGW-w64 GCC). No MSVC required.
#   cmake -G Ninja -B build -DCMAKE_BUILD_TYPE=RelWithDebInfo
#   cmake --build build
# ----------------------------------------------------------------------------

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_C_STANDARD 11)

if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE RelWithDebInfo CACHE STRING "" FORCE)
endif()

set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/lib)
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)

option(PC_BUILD_STUDIO "Build the legacy ImGui Studio application" ON)
option(PC_BUILD_QT_STUDIO "Build the Qt 6 Widgets Studio application" OFF)
option(PC_BUILD_TESTS  "Build unit/integration tests" ON)
option(PC_STRICT_WARNINGS "Treat warnings as errors" OFF)

# ---------------------------------------------------------------- toolchain
if(MINGW OR CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
    add_compile_options(-Wall -Wno-unused-parameter -Wno-missing-field-initializers)
    add_compile_options(-finput-charset=UTF-8 -fexec-charset=UTF-8)
    if(PC_STRICT_WARNINGS)
        add_compile_options(-Werror)
    endif()
    # Static-link the MinGW C/C++ runtime *and* winpthread: the portable build
    # must run on machines without MinGW installed. Only third-party DLLs that
    # we explicitly ship (libcurl-x64.dll) stay dynamic; Windows system DLLs are
    # import libraries and are unaffected by -static.
    add_link_options(-static-libgcc -static-libstdc++ -static)
    set(PC_MINGW TRUE)
else()
    set(PC_MINGW FALSE)
endif()

add_compile_definitions(
    UNICODE _UNICODE
    WIN32_LEAN_AND_MEAN NOMINMAX
    _WIN32_WINNT=0x0A00
    PC_VERSION="${PROJECT_VERSION}"
)

# ---------------------------------------------------------------- third_party
add_library(pc_json INTERFACE)
target_include_directories(pc_json INTERFACE ${CMAKE_SOURCE_DIR}/third_party/json)
target_compile_definitions(pc_json INTERFACE JSON_NOEXCEPTION=1)

add_library(pc_curl INTERFACE)
target_include_directories(pc_curl INTERFACE ${CMAKE_SOURCE_DIR}/third_party/curl/include)
target_link_libraries(pc_curl INTERFACE ${CMAKE_SOURCE_DIR}/third_party/curl/lib/libcurl.dll.a)

add_library(pc_sqlite STATIC third_party/sqlite/sqlite3.c)
target_include_directories(pc_sqlite PUBLIC ${CMAKE_SOURCE_DIR}/third_party/sqlite)
target_compile_definitions(pc_sqlite PRIVATE
    SQLITE_THREADSAFE=1 SQLITE_OMIT_LOAD_EXTENSION=1 SQLITE_DEFAULT_MEMSTATUS=0
    SQLITE_OMIT_DEPRECATED=1 SQLITE_DQS=0 SQLITE_USE_ALLOCA=1 SQLITE_ENABLE_FTS5=1)

add_library(pc_imgui STATIC
    third_party/imgui/imgui.cpp
    third_party/imgui/imgui_draw.cpp
    third_party/imgui/imgui_tables.cpp
    third_party/imgui/imgui_widgets.cpp
    third_party/imgui/imgui_demo.cpp
    third_party/imgui/backends/imgui_impl_win32.cpp
    third_party/imgui/backends/imgui_impl_dx11.cpp
)

# 32-bit ImWchar: needed for CJK Ext-B / emoji (surrogate pairs) in InputText and
# font atlases. Propagated PUBLIC so every consumer (studio) agrees on ImWchar.
target_compile_definitions(pc_imgui PUBLIC IMGUI_USE_WCHAR32)
target_include_directories(pc_imgui PUBLIC
    ${CMAKE_SOURCE_DIR}/third_party/imgui
    ${CMAKE_SOURCE_DIR}/third_party/imgui/backends)
target_link_libraries(pc_imgui PUBLIC d3d11 dxgi d3dcompiler imm32)

# ---------------------------------------------------------------- helpers
# Collect sources for a module; keeps an empty placeholder so configuration does
# not break while modules are still being filled in.
function(pc_module_sources out_var dir)
    file(GLOB_RECURSE _srcs CONFIGURE_DEPENDS
        ${CMAKE_SOURCE_DIR}/${dir}/*.cpp
        ${CMAKE_SOURCE_DIR}/${dir}/*.c)
    if(NOT _srcs)
        set(_stub ${CMAKE_BINARY_DIR}/stubs/${dir})
        file(MAKE_DIRECTORY ${_stub})
        set(_stub_file ${_stub}/empty.cpp)
        if(NOT EXISTS ${_stub_file})
            file(WRITE ${_stub_file} "// placeholder for ${dir}\n")
        endif()
        set(_srcs ${_stub_file})
    endif()
    set(${out_var} ${_srcs} PARENT_SCOPE)
endfunction()

set(PC_PUBLIC_INCLUDE ${CMAKE_SOURCE_DIR}/include)
set(PC_COMMON_LIBS
    ole32 oleaut32 uuid shell32 shlwapi version user32 gdi32 advapi32
    psapi dwmapi winmm ws2_32 comdlg32 comctl32 uxtheme)

# ---------------------------------------------------------------- pc_core
find_package(Threads REQUIRED)
pc_module_sources(PC_CORE_SRC src/core)
add_library(pc_core STATIC ${PC_CORE_SRC} src/net/base64.cpp src/vision/image.cpp)
target_include_directories(pc_core PUBLIC ${PC_PUBLIC_INCLUDE} ${CMAKE_SOURCE_DIR}/third_party/stb)
target_link_libraries(pc_core PUBLIC pc_json Threads::Threads ${PC_COMMON_LIBS})

# ---------------------------------------------------------------- pc_net
pc_module_sources(PC_NET_SRC src/net)
add_library(pc_net STATIC ${PC_NET_SRC})
target_include_directories(pc_net PUBLIC ${PC_PUBLIC_INCLUDE})
target_link_libraries(pc_net PUBLIC pc_core pc_curl gdiplus)

# ---------------------------------------------------------------- pc_platform
pc_module_sources(PC_PLATFORM_SRC src/platform)
pc_module_sources(PC_AUDIO_SRC src/audio)
add_library(pc_platform STATIC ${PC_PLATFORM_SRC} ${PC_AUDIO_SRC})
target_include_directories(pc_platform PUBLIC ${PC_PUBLIC_INCLUDE})
target_link_libraries(pc_platform PUBLIC pc_core windowsapp runtimeobject
    winhttp
    d3d11 dxgi d3dcompiler ksuser avrt winmm)

# ---------------------------------------------------------------- pc_vision
pc_module_sources(PC_VISION_SRC src/vision)
add_library(pc_vision STATIC ${PC_VISION_SRC})
target_include_directories(pc_vision PUBLIC ${PC_PUBLIC_INCLUDE})
target_link_libraries(pc_vision PUBLIC pc_core pc_platform pc_net pc_sqlite
    d3d11 dxgi d3dcompiler uiautomationcore windowsapp)

# ---------------------------------------------------------------- pc_agent
pc_module_sources(PC_AGENT_SRC src/agent)
add_library(pc_agent STATIC ${PC_AGENT_SRC})
target_include_directories(pc_agent PUBLIC ${PC_PUBLIC_INCLUDE})
target_link_libraries(pc_agent PUBLIC pc_core pc_net pc_vision)

# ---------------------------------------------------------------- pc_studio
if(PC_BUILD_STUDIO)
    pc_module_sources(PC_STUDIO_SRC src/studio)
    add_library(pc_studio STATIC ${PC_STUDIO_SRC})
    target_include_directories(pc_studio PUBLIC ${PC_PUBLIC_INCLUDE})
    target_link_libraries(pc_studio PUBLIC pc_agent pc_imgui d3d11 dxgi d3dcompiler dwmapi)
endif()

# ---------------------------------------------------------------- apps
add_executable(paperclip apps/paperclip_cli.cpp)
target_sources(paperclip PRIVATE ${PC_BRANDING_RC})
target_link_libraries(paperclip PRIVATE pc_agent)

add_executable(paperclip_inspect apps/paperclip_inspect.cpp)
target_sources(paperclip_inspect PRIVATE ${PC_BRANDING_RC})
target_link_libraries(paperclip_inspect PRIVATE pc_vision)

# Phase-1 acceptance benchmark: creates a real Win32 window with standard
# controls and exercises capture -> perceive -> ground -> act -> verify.
add_executable(paperclip_benchmark apps/paperclip_benchmark.cpp)
target_link_libraries(paperclip_benchmark PRIVATE pc_vision)

# The external "victim" application driven by the benchmark (a real computer-use
# scenario: Paperclip must drive another process's window).
add_executable(paperclip_uitarget apps/paperclip_uitarget.cpp)
target_sources(paperclip_uitarget PRIVATE ${PC_BRANDING_RC})
target_link_libraries(paperclip_uitarget PRIVATE pc_core)

# Portability self-check for the portable dist: OS/DLLs/vision/audio/config/write
# access with PASS-WARN-FAIL output and fix suggestions (scripts/package.ps1 ships it).
add_executable(paperclip_doctor apps/paperclip_doctor.cpp)
target_sources(paperclip_doctor PRIVATE ${PC_BRANDING_RC})
target_link_libraries(paperclip_doctor PRIVATE pc_vision)

if(PC_BUILD_STUDIO)
    add_executable(paperclip_studio apps/paperclip_studio.cpp)
target_sources(paperclip_studio PRIVATE ${PC_BRANDING_RC})
    target_link_libraries(paperclip_studio PRIVATE pc_studio pc_agent pc_imgui)
endif()

if(PC_BUILD_QT_STUDIO)
    find_package(Qt6 6.5 REQUIRED COMPONENTS Widgets Network)
    qt_add_executable(paperclip_qt_studio WIN32 apps/paperclip_qt_studio.cpp
        src/qt_studio/workspace_panel.cpp
        src/qt_studio/settings_panel.cpp
        src/qt_studio/session_panel.cpp
        src/qt_studio/diagnostics_panel.cpp
        src/qt_studio/team_panel.cpp
        src/qt_studio/vision_panel.cpp
        src/qt_studio/run_overlay.cpp
        src/qt_studio/paper_theme.cpp
    src/qt_studio/i18n.cpp
    src/qt_studio/interaction_extras.cpp
    src/qt_studio/markdown_render.cpp
        src/qt_studio/run_insights.cpp
        src/qt_studio/image_attachments.cpp
        src/qt_studio/paper_office_panel.cpp ${PC_BRANDING_RC})
    qt_add_resources(paperclip_qt_studio paper_brand
        PREFIX "/paperclip" BASE "${CMAKE_CURRENT_SOURCE_DIR}/assets/branding"
        FILES assets/branding/logo_256.png)
    target_include_directories(paperclip_qt_studio PRIVATE src src/qt_studio)
    target_link_libraries(paperclip_qt_studio PRIVATE Qt6::Widgets Qt6::Network pc_agent dwmapi)
    add_dependencies(paperclip_qt_studio paperclip)

    add_executable(probe_qt_run_overlay EXCLUDE_FROM_ALL
        tests/probes/probe_qt_run_overlay.cpp src/qt_studio/run_overlay.cpp)
    target_include_directories(probe_qt_run_overlay PRIVATE src/qt_studio)
    target_link_libraries(probe_qt_run_overlay PRIVATE Qt6::Widgets user32 gdi32 dwmapi)
endif()

# ---------------------------------------------------------------- probes
# Per-module smoke test executables. Each owner implements its own probe and
# must produce runnable evidence (see docs/ARCHITECTURE.md).
add_executable(probe_platform tests/probes/probe_platform.cpp)
target_link_libraries(probe_platform PRIVATE pc_platform pc_vision pc_net)

# cv sources are added explicitly so probe_cv links even before every module
# file exists (they are also globbed into pc_vision; duplicate TUs are fine).
set(PC_PROBE_CV_SRCS tests/probes/probe_cv.cpp)
foreach(_cv_src src/vision/cv_basic.cpp src/vision/cv_binary.cpp)
    if(EXISTS ${CMAKE_SOURCE_DIR}/${_cv_src})
        list(APPEND PC_PROBE_CV_SRCS ${_cv_src})
    endif()
endforeach()
add_executable(probe_cv ${PC_PROBE_CV_SRCS})
target_link_libraries(probe_cv PRIVATE pc_core)

add_executable(probe_cv2 tests/probes/probe_cv2.cpp)
target_link_libraries(probe_cv2 PRIVATE pc_vision)

add_executable(probe_sense tests/probes/probe_sense.cpp)
target_link_libraries(probe_sense PRIVATE pc_vision)

add_executable(probe_ground tests/probes/probe_ground.cpp)
target_link_libraries(probe_ground PRIVATE pc_vision)

# Quantitative box-accuracy benchmark against the Win32 fixture app.
add_executable(probe_box_accuracy tests/probes/probe_box_accuracy.cpp)
target_link_libraries(probe_box_accuracy PRIVATE pc_vision pc_platform)
add_dependencies(probe_box_accuracy paperclip_uitarget)

# Overlay noise regression: the vision workbench must never paint hundreds of stray CV boxes.
add_executable(probe_overlay_noise tests/probes/probe_overlay_noise.cpp src/qt_studio/vision_panel.cpp src/qt_studio/i18n.cpp)
target_include_directories(probe_overlay_noise PRIVATE src)
target_link_libraries(probe_overlay_noise PRIVATE Qt6::Widgets pc_vision)

# Window inventory: does the product see a window that really exists on the desktop?
add_executable(probe_windows tests/probes/probe_windows.cpp)
target_link_libraries(probe_windows PRIVATE pc_platform)

# Vision-language model query layer (multimodal screen crops).
add_executable(probe_vlm tests/probes/probe_vlm.cpp)
target_link_libraries(probe_vlm PRIVATE pc_agent)

# Fast local perception-action loop (games / continuous serial tasks).
add_executable(probe_game tests/probes/probe_game.cpp)
target_link_libraries(probe_game PRIVATE pc_vision pc_platform pc_core)

add_executable(probe_agent tests/probes/probe_agent.cpp)
target_link_libraries(probe_agent PRIVATE pc_agent)

add_executable(probe_history_scale EXCLUDE_FROM_ALL tests/probes/probe_history_scale.cpp)
target_link_libraries(probe_history_scale PRIVATE pc_agent)

if(PC_BUILD_STUDIO)
    add_executable(probe_studio tests/probes/probe_studio.cpp)
    target_link_libraries(probe_studio PRIVATE pc_studio pc_agent pc_imgui)
endif()

add_executable(probe_audio tests/probes/probe_audio.cpp)
target_link_libraries(probe_audio PRIVATE pc_platform)

add_executable(probe_motion tests/probes/probe_motion.cpp)
target_link_libraries(probe_motion PRIVATE pc_vision)

# Runtime dependency staging: libcurl next to every executable.
add_custom_target(pc_stage_runtime ALL
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        ${CMAKE_SOURCE_DIR}/third_party/curl/lib/libcurl-x64.dll
        ${CMAKE_BINARY_DIR}/bin/libcurl-x64.dll
    COMMENT "Staging runtime DLLs")
add_dependencies(paperclip pc_stage_runtime)
add_dependencies(paperclip_inspect pc_stage_runtime)
add_dependencies(paperclip_doctor pc_stage_runtime)
add_dependencies(probe_platform pc_stage_runtime)
add_dependencies(probe_sense pc_stage_runtime)
add_dependencies(probe_ground pc_stage_runtime)
add_dependencies(probe_agent pc_stage_runtime)
if(PC_BUILD_STUDIO)
    add_dependencies(paperclip_studio pc_stage_runtime)
endif()

# ---------------------------------------------------------------- tests
if(PC_BUILD_TESTS)
    # Core/network/image tests link only the low level libraries so they stay
    # buildable while the higher layers are still in progress.
    add_executable(pc_tests_core tests/main.cpp tests/test_core.cpp)
    target_include_directories(pc_tests_core PRIVATE ${CMAKE_SOURCE_DIR}/tests ${PC_PUBLIC_INCLUDE})
    target_link_libraries(pc_tests_core PRIVATE pc_net)

    pc_module_sources(PC_TEST_SRC tests)
    # tests/probes/* build their own executables and each has a main().
    list(FILTER PC_TEST_SRC EXCLUDE REGEX "/probes/")
    add_executable(pc_tests ${PC_TEST_SRC})
    target_include_directories(pc_tests PRIVATE ${CMAKE_SOURCE_DIR}/tests ${PC_PUBLIC_INCLUDE})
    target_link_libraries(pc_tests PRIVATE pc_agent)
    add_test(NAME pc_tests COMMAND pc_tests)
    enable_testing()
endif()

# ---------------------------------------------------------------- runtime files
add_custom_command(TARGET paperclip POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        ${CMAKE_SOURCE_DIR}/third_party/curl/lib/libcurl-x64.dll
        $<TARGET_FILE_DIR:paperclip>)
if(PC_BUILD_STUDIO)
    add_custom_command(TARGET paperclip_studio POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            ${CMAKE_SOURCE_DIR}/third_party/curl/lib/libcurl-x64.dll
            $<TARGET_FILE_DIR:paperclip_studio>)
endif()
add_custom_command(TARGET paperclip_inspect POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        ${CMAKE_SOURCE_DIR}/third_party/curl/lib/libcurl-x64.dll
        $<TARGET_FILE_DIR:paperclip_inspect>)
add_custom_command(TARGET paperclip_doctor POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        ${CMAKE_SOURCE_DIR}/third_party/curl/lib/libcurl-x64.dll
        $<TARGET_FILE_DIR:paperclip_doctor>)

# Seed config/public assets next to the binaries on first build only.
# Never clobber an existing Public/config.txt: the build tree copy holds the user's
# keys / routes / options, and the old copy_if_different wiped it on every relink.
foreach(asset_file Public/config.txt Public/config.txt.example)
    if(EXISTS ${CMAKE_SOURCE_DIR}/${asset_file})
        add_custom_command(TARGET paperclip POST_BUILD
            COMMAND ${CMAKE_COMMAND}
                -DSRC=${CMAKE_SOURCE_DIR}/${asset_file}
                -DDST=${CMAKE_BINARY_DIR}/bin/${asset_file}
                -P ${CMAKE_SOURCE_DIR}/cmake/seed_asset.cmake)
    endif()
endforeach()
