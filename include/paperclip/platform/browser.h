// paperclip/include/paperclip/platform/browser.h
// Controlled browser automation (platform layer only; no agent/tools coupling).
//
// Strategy: drive the *already installed* Microsoft Edge / Google Chrome through
// the DevTools Protocol (CDP) over a loopback WebSocket. The browser is launched
// headless with an isolated temporary user-data-dir, so it never touches the
// user's profile/windows and is fully cleaned up on close().
//
// No external Node/Playwright dependency: the CDP websocket client is implemented
// here with WinSock. If a browser cannot be launched (sandbox/policy), callers get
// a clear error instead of a crash.
//
// Public API: open/navigate, snapshot (title/url/text/html/links), click, type,
// search (Bing/Google/DuckDuckGo HTML result page -> titles/urls/snippets + citations).
//
// Security scope: page automation and public search pages only; no account login,
// captcha bypass or anti-bot circumvention. Docs: docs/BROWSER.md
#pragma once

#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace pc {
namespace browser {

struct SearchResult {
    std::string title;
    std::string url;
    std::string snippet;
    std::string citation;  // "[n] title — url" (ready for model output)
};

struct PageControl {
    std::string kind;
    std::string label;
    std::string selector;
    bool disabled = false;
};

struct PageSnapshot {
    bool ok = false;
    std::string url;
    std::string title;
    std::string text;   // visible innerText (truncated)
    std::string html;   // documentElement.outerHTML (truncated)
    std::vector<std::pair<std::string, std::string>> links;  // (text, absolute url)
    std::string error;
    std::vector<PageControl> controls;
};

struct BrowserOptions {
    std::string executable;      // empty = auto-detect Edge/Chrome (or PC_BROWSER_PATH)
    bool headless = true;        // headless=new by default
    int width = 1280;
    int height = 800;
    std::string userDataDir;     // empty = %TEMP%\paperclip_browser_<pid>_<rand>
    bool keepProfile = false;    // true = do not delete the temp profile on close
    int startTimeoutMs = 20000;  // wait for the DevTools endpoint
    int actionTimeoutMs = 15000; // per CDP request
    int loadTimeoutMs = 20000;   // wait for document.readyState == complete
    std::vector<std::string> extraArgs;  // extra browser flags
};

class Browser {
public:
    explicit Browser(BrowserOptions options = BrowserOptions());
    ~Browser();
    Browser(const Browser&) = delete;
    Browser& operator=(const Browser&) = delete;

    // Launch the isolated headless browser and connect to its page target.
    bool start(std::string* error = nullptr);
    // Close page/browser and kill the process tree; deletes the temp profile.
    void close();
    bool running() const;
    int pid() const;
    const std::string& lastError() const;

    // Navigation (also usable for the very first page).
    bool open(const std::string& url, std::string* error = nullptr);
    bool navigate(const std::string& url, std::string* error = nullptr) {
        return open(url, error);
    }

    // Snapshot of the current page: title/url/visible text/HTML (truncated)/links.
    PageSnapshot snapshot(int maxTextChars = 8000, int maxLinks = 100,
                          int maxHtmlChars = 60000, std::string* error = nullptr);

    // DOM interaction through JS (no real mouse/keyboard; user desktop untouched).
    bool click(const std::string& cssSelector, std::string* error = nullptr);
    bool type(const std::string& cssSelector, const std::string& text, bool submit = false,
              std::string* error = nullptr);

    // Search via the selected engine's public result page (bing|google|duckduckgo).
    std::vector<SearchResult> search(const std::string& query, const std::string& engine = "duckduckgo",
                                     int maxResults = 8, std::string* error = nullptr);

    // Raw JS evaluation in the page (JSON-serializable return value).
    bool evaluate(const std::string& expression, std::string* jsonOut,
                  std::string* error = nullptr);

    // Helpers (static, also used by tests).
    static std::string findInstalledBrowser();
    static std::string urlEncode(const std::string& text);
    static std::string searchUrl(const std::string& engine, const std::string& query);
    static bool engineSupported(const std::string& engine);
    static std::vector<std::string> supportedEngines();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace browser
}  // namespace pc
