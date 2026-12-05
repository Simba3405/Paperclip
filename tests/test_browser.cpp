// paperclip/tests/test_browser.cpp
// Unit + optional live tests for the controlled browser automation layer.
// Live tests are skipped when no Edge/Chrome is installed. They use about:blank +
// injected DOM (no network) to keep CI deterministic; one search test is
// network-dependent and only validates structure when results come back.
#include "test_framework.h"

#include <windows.h>

#include <string>
#include <vector>

#include "paperclip/platform/browser.h"

using namespace pc::browser;

PC_TEST(browser, helpers) {
    PC_CHECK(Browser::urlEncode("a b") == "a%20b");
    PC_CHECK(Browser::urlEncode("中文") == "%E4%B8%AD%E6%96%87");
    PC_CHECK(Browser::urlEncode("a-b_c.d~e") == "a-b_c.d~e");
    PC_CHECK(Browser::engineSupported("duckduckgo"));
    PC_CHECK(Browser::engineSupported("DDG"));
    PC_CHECK(Browser::engineSupported("bing"));
    PC_CHECK(Browser::engineSupported("google"));
    PC_CHECK(!Browser::engineSupported("baidu"));
    PC_CHECK(Browser::searchUrl("bing", "a b").find("q=a%20b") != std::string::npos);
    PC_CHECK(Browser::searchUrl("duckduckgo", "x").find("duckduckgo.com/html/") != std::string::npos);
    PC_CHECK(Browser::searchUrl("google", "x").find("google.com/search") != std::string::npos);
}

static bool browserAvailable() { return !Browser::findInstalledBrowser().empty(); }

namespace {

constexpr DWORD kBrowserShutdownTimeoutMs = 10000;

// Pin the launched browser's process object *before* driving shutdown. Windows
// keeps a PID resolvable until the process object is torn down, so calling
// OpenProcess() right after close() is racy (and a fast PID reuse could even open
// an unrelated process). A pinned handle observes exactly the process we launched
// and can be waited on until it is signaled.
HANDLE pinBrowserProcess(int pid, DWORD* openError) {
    HANDLE h = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, (DWORD)pid);
    if (!h && openError) *openError = GetLastError();
    return h;
}

// True only once the pinned process object is signaled (fully exited). A timeout
// means the browser leaked or shutdown is stuck: fail instead of masking it.
bool waitForPinnedExit(HANDLE process, DWORD timeoutMs) {
    return WaitForSingleObject(process, timeoutMs) == WAIT_OBJECT_0;
}

}  // namespace

PC_TEST(browser, live_dom_navigate_snapshot_click_type) {
    if (!browserAvailable()) {
        printf("  [SKIP] 未安装 Edge/Chrome\n");
        return;
    }
    Browser browser;
    std::string err;
    PC_CHECK(browser.start(&err));
    PC_CHECK(browser.running());
    PC_CHECK_STR_EQ(browser.findInstalledBrowser().empty() ? "x" : "ok", "ok");

    PC_CHECK(browser.open("about:blank", &err));
    // Build the test DOM with createElement (avoids tricky HTML/JS quoting).
    const char* setup =
        R"JS((()=>{document.title='T';const h=document.createElement('h1');h.textContent='Hello';document.body.appendChild(h);const d=document.createElement('div');d.id='out';d.textContent='none';document.body.appendChild(d);const a=document.createElement('a');a.href='https://example.com/x';a.textContent='L1';document.body.appendChild(a);const b=document.createElement('button');b.id='b';b.textContent='B';b.onclick=()=>{document.getElementById('out').textContent='clicked';};document.body.appendChild(b);const i=document.createElement('input');i.id='i';i.value='';document.body.appendChild(i);return 'OK';})() /*end*/)JS";
    printf("  setup expr=[%s]\n", setup);
    if (!browser.evaluate(setup, nullptr, &err)) printf("  setup eval err: %s\n", err.c_str());
    PC_CHECK(browser.evaluate(setup, nullptr, &err));

    PageSnapshot snap = browser.snapshot(4000, 20, 20000, &err);
    PC_CHECK(snap.ok);
    PC_CHECK_STR_EQ(snap.title, "T");
    PC_CHECK(snap.text.find("Hello") != std::string::npos);
    PC_CHECK(!snap.links.empty());
    bool foundLink = false;
    for (const auto& l : snap.links)
        if (l.second == "https://example.com/x") foundLink = true;
    PC_CHECK(foundLink);
    PC_CHECK(!snap.html.empty());

    PC_CHECK(browser.click("#b", &err));
    snap = browser.snapshot(4000, 20, 20000, &err);
    PC_CHECK(snap.text.find("clicked") != std::string::npos);

    PC_CHECK(browser.type("#i", "hello browser", false, &err));
    std::string value;
    PC_CHECK(browser.evaluate("document.querySelector('#i').value", &value, &err));
    PC_CHECK(value.find("hello browser") != std::string::npos);

    PC_CHECK(!browser.click("#missing", &err));
    PC_CHECK(err.find("未找到") != std::string::npos);

    const int pid = browser.pid();
    PC_CHECK(pid > 0);
    DWORD pinError = ERROR_SUCCESS;
    HANDLE process = pinBrowserProcess(pid, &pinError);
    // "No such process" is the only acceptable failure to pin (it had already
    // exited); access-denied or other errors must fail rather than skip the check.
    PC_CHECK(process != nullptr || pinError == ERROR_INVALID_PARAMETER);

    browser.close();
    PC_CHECK(!browser.running());
    // Verify the pinned browser process is signaled instead of polling
    // OpenProcess() for absence, which races with asynchronous TerminateProcess /
    // taskkill and process-object teardown.
    if (process) {
        const bool exited = waitForPinnedExit(process, kBrowserShutdownTimeoutMs);
        if (!exited)
            printf("  [FAIL] browser pid %d still alive >%lums after close()\n", pid,
                   (unsigned long)kBrowserShutdownTimeoutMs);
        PC_CHECK(exited);
        CloseHandle(process);
    } else {
        printf("  [INFO] browser pid %d had already exited before close()\n", pid);
    }
}

PC_TEST(browser, live_search_structure_optional) {
    if (!browserAvailable()) {
        printf("  [SKIP] 未安装 Edge/Chrome\n");
        return;
    }
    Browser browser;
    std::string err;
    if (!browser.start(&err)) {
        printf("  [SKIP] 浏览器启动失败: %s\n", err.c_str());
        return;
    }
    std::vector<SearchResult> results = browser.search("paperclip ai", "duckduckgo", 5, &err);
    browser.close();
    if (results.empty()) {
        // Network/anti-bot are outside this test's control; don't fail CI.
        printf("  [SKIP] 搜索无结果（网络/反爬）: %s\n", err.c_str());
        return;
    }
    PC_CHECK(results.size() <= 5);
    for (const auto& r : results) {
        PC_CHECK(r.url.rfind("http", 0) == 0);
        PC_CHECK(!r.citation.empty());
        PC_CHECK(r.citation.find(r.url) != std::string::npos);
    }
}
