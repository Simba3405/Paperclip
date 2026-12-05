// Window inventory probe: prints platform::listWindows() so we can tell whether a
// freshly launched app is really invisible to the product, or merely filtered out.
#include <cstdio>

#include "paperclip/platform/screen.h"

int main(int argc, char** argv) {
    pc::platform::enableDpiAwareness();
    const auto windows = pc::platform::listWindows();
    const std::string needle = argc > 1 ? argv[1] : std::string();
    printf("windows=%zu\n", windows.size());
    int shown = 0;
    for (const auto& w : windows) {
        if (!needle.empty() && w.title.find(needle) == std::string::npos) continue;
        ++shown;
        printf("  %-10s %-24s title=\"%s\" pid=%u bounds=(%d,%d %dx%d) fg=%d min=%d\n",
               w.visible ? "visible" : "hidden", w.processName.c_str(), w.title.c_str(), w.pid,
               w.bounds.x, w.bounds.y, w.bounds.w, w.bounds.h, w.foreground ? 1 : 0,
               w.minimized ? 1 : 0);
    }
    if (!needle.empty()) printf("matches=%d\n", shown);
    return 0;
}
