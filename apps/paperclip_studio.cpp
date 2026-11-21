// paperclip/apps/paperclip_studio.cpp
// Paperclip Studio entry point (ImGui + DX11). Parses command line options,
// creates the StudioApp and runs the message loop.
//
// Usage: paperclip_studio.exe [--width N] [--height N] [--title TEXT]
//                             [--frames N] [--shot PATH] [--stats PATH]
//                             [--hidden] [--borderless] [--no-capture]
//
// --frames/--shot/--stats switch the app into probe mode (auto-exit + backbuffer
// PNG + stats JSON) without touching the frozen public StudioOptions API.
#include <windows.h>
#include <shellapi.h>  // CommandLineToArgvW: UTF-16 argv -> UTF-8 (Chinese goals)

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include "paperclip/core/log.h"
#include "paperclip/core/util.h"
#include "paperclip/studio/app.h"

namespace {

void setEnvInt(const char* name, int value) {
    char buf[32];
    snprintf(buf, sizeof(buf), "%d", value);
    SetEnvironmentVariableA(name, buf);
}

void printUsage() {
    printf(
        "Paperclip Studio (ImGui + DX11)\n"
        "  --width N --height N      window size (default 1440x900)\n"
        "  --title TEXT              window title\n"
        "  --hidden                  start hidden (use ctrl+alt+p to toggle)\n"
        "  --borderless              borderless window\n"
        "  --no-capture              do not start perception automatically\n"
        "  --ask \"<goal>\"             auto-start a conversation with this goal at launch\n"
        "  --dry-run                 start with actions in dry-run (no real input)\n"
        "  --frames N                auto-exit after N frames (probe mode)\n"
        "  --shot PATH               save a backbuffer screenshot to PATH\n"
        "  --stats PATH              save a stats JSON to PATH\n"
        "  -h, --help                this help\n");
}

}  // namespace

int main(int argc, char** argv) {
    // Windows narrow argv is in the ANSI code page; re-read as UTF-16 so Chinese
    // goals/titles arrive intact.
    std::vector<std::string> utf8Args;
    {
        int wideArgc = 0;
        LPWSTR* wideArgv = CommandLineToArgvW(GetCommandLineW(), &wideArgc);
        if (wideArgv) {
            for (int i = 1; i < wideArgc; i++) utf8Args.push_back(pc::wideToUtf8(wideArgv[i]));
            LocalFree(wideArgv);
        }
    }
    if (utf8Args.empty()) utf8Args.assign(argv + 1, argv + argc);
    // Rebuild argv including argv[0] so `for (i = 1; i < argc; i++)` still sees
    // every user argument (dropping argv[0] would skip the last option).
    static std::string programName = "paperclip_studio.exe";
    std::vector<char*> argvBuf;
    argvBuf.push_back(const_cast<char*>(programName.c_str()));
    for (auto& s : utf8Args) argvBuf.push_back(const_cast<char*>(s.c_str()));
    argc = (int)argvBuf.size();
    argv = argvBuf.data();
    SetConsoleOutputCP(CP_UTF8);
    SetProcessDPIAware();
    pc::Logger::instance().initialize("UserData/logs", pc::LogLevel::Debug);
    pc::ensureDir("UserData");

    pc::StudioOptions options;
    std::string title = "Paperclip Studio - Agent 工作台";
    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        auto value = [&]() -> std::string { return (i + 1 < argc) ? std::string(argv[++i]) : std::string(); };
        if (arg == "--width") {
            options.width = std::max(320, std::atoi(value().c_str()));
        } else if (arg == "--height") {
            options.height = std::max(240, std::atoi(value().c_str()));
        } else if (arg == "--title") {
            title = value();
        } else if (arg == "--hidden") {
            options.startHidden = true;
        } else if (arg == "--borderless") {
            options.borderless = true;
        } else if (arg == "--no-capture") {
            options.captureOnStart = false;
        } else if (arg == "--dry-run") {
        SetEnvironmentVariableA("PC_STUDIO_DRYRUN", "1");
    } else if (arg == "--ask") {
        // Auto-start a conversation: the chat workbench sends this as the first goal.
        std::string goal = value();
        if (!goal.empty()) pc::setEnv("PC_STUDIO_ASK", goal);
    } else if (arg == "--frames") {
            setEnvInt("PC_STUDIO_MAX_FRAMES", std::atoi(value().c_str()));
        } else if (arg == "--shot") {
            SetEnvironmentVariableA("PC_STUDIO_SHOT_PATH", value().c_str());
        } else if (arg == "--stats") {
            SetEnvironmentVariableA("PC_STUDIO_STATS_PATH", value().c_str());
        } else if (arg == "-h" || arg == "--help") {
            printUsage();
            return 0;
        } else {
            printf("[studio] ignoring unknown argument: %s\n", arg.c_str());
        }
    }
    options.title = title;

    printf("=== Paperclip Studio ===\n");
    pc::StudioApp app;
    if (!app.initialize(options)) {
        fprintf(stderr, "[studio] FAILED to initialize window/DX11/ImGui\n");
        return 1;
    }
    int code = app.run();
    app.shutdown();
    printf("=== Paperclip Studio exited (rc=%d) ===\n", code);
    pc::Logger::instance().shutdown();
    return code;
}
