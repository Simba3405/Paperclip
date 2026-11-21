// paperclip/include/paperclip/agent/browser_tools.h
// Agent-side browser automation tools (platform::Browser / CDP headless).
//
// Opt-in: Config::browser().enabled (default false, written by the Studio Basic
// switch). When disabled every browser_* tool refuses with an actionable message.
// One shared headless browser per process; closed by browserShutdown() when the
// last AgentRuntime is destroyed (or by the browser_close tool).
#pragma once

#include <string>
#include <vector>

#include "paperclip/core/config.h"

namespace pc {

class ToolRegistry;

struct BrowserSearchItem {
    std::string title;
    std::string url;
    std::string snippet;
    std::string citation;
};

// Register browser_open / browser_search / browser_snapshot / browser_click /
// browser_type / browser_close (idempotent).
void registerBrowserTools(ToolRegistry& registry);

// Browser-first web search for <web_search> when browser.enabled: navigates the
// configured engine's public result page. Returns false with an actionable error
// on failure so the caller can fall back to the normal search provider.
bool browserSearch(const Config& config, const std::string& query, int maxResults,
                   std::vector<BrowserSearchItem>& out, std::string& source, std::string& error);

// Lifecycle helpers (called by AgentRuntime).
bool browserRunning();
void browserShutdown();

}  // namespace pc
