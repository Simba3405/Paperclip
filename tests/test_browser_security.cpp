// paperclip/tests/test_browser_security.cpp
// Security / robustness review probes for platform::browser::Browser.
// Verifies: URL scheme handling, script-injection escaping, snapshot caps,
// timeout behaviour, and close() cleanup (process killed). Live tests skip when no
// Edge/Chrome is installed. Findings are summarised in docs/BROWSER_SECURITY_REVIEW.md.
#include "test_framework.h"

#include <windows.h>

#include <cstdio>
#include <string>

#include "paperclip/core/util.h"
#include "paperclip/platform/browser.h"

using namespace pc;
using namespace pc::browser;

namespace {

bool browserAvailable() { return !Browser::findInstalledBrowser().empty(); }

std::string tmpPath(const char* name) {
    char buf[MAX_PATH * 2] = {0};
    GetTempPathA((DWORD)sizeof(buf), buf);
    std::string dir = buf;
    return dir + "paperclip_sec_" + name;
}

constexpr DWORD kBrowserShutdownTimeoutMs = 10000;

// Pin the launched browser's process object *before* close(): OpenProcess()
// absence checks race with asynchronous TerminateProcess/taskkill and process
// teardown (and a reused PID would resolve to the wrong process). The pinned
// handle observes this exact process and can be waited on until signaled.
HANDLE pinBrowserProcess(int pid, DWORD* openError) {
    HANDLE h = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, (DWORD)pid);
    if (!h && openError) *openError = GetLastError();
    return h;
}

// True only once the pinned process object is signaled (fully exited). A timeout
// means a leaked/live browser: fail instead of masking it.
bool waitForPinnedExit(HANDLE process, DWORD timeoutMs) {
    return WaitForSingleObject(process, timeoutMs) == WAIT_OBJECT_0;
}

}  // namespace

PC_TEST(browser_security, url_scheme_handling_and_file_access) {
    if (!browserAvailable()) {
        printf("  [SKIP] 未安装 Edge/Chrome\n");
        return;
    }
    Browser b;
    std::string err;
    PC_CHECK(b.start(&err));
    PC_CHECK(b.open("about:blank", &err));
    PC_CHECK(b.evaluate("document.title='safe'", nullptr, &err));

    // javascript: navigation must be blocked by the browser (no script injection).
    const bool jsOpen = b.open("javascript:document.title='pwn'", &err);
    const PageSnapshot afterJs = b.snapshot(500, 10, 0, &err);
    printf("  [INFO] javascript: open=%d title='%s' err='%s'\n", (int)jsOpen,
           afterJs.title.c_str(), err.c_str());
    PC_CHECK(!jsOpen || afterJs.title != "pwn");

    // file:// is accepted by this API (documented HIGH risk: local file read via snapshot).
    const std::string file = tmpPath("secret.txt");
    pc::writeTextFile(file, "SECRET_TOKEN=DO_NOT_LEAK");
    std::string url = "file:///" + pc::replaceAll(file, "\\", "/");
    const bool fileOpen = b.open(url, &err);
    const PageSnapshot fs = b.snapshot(2000, 10, 0, &err);
    printf("  [INFO] file:// open=%d text='%.48s'\n", (int)fileOpen, fs.text.c_str());
    PC_CHECK(fileOpen);
    PC_CHECK(fs.text.find("SECRET_TOKEN") != std::string::npos);  // proves the risk exists
    pc::deleteIfExists(file);
    b.close();
}

PC_TEST(browser_security, injection_escaping_and_limits) {
    if (!browserAvailable()) {
        printf("  [SKIP] 未安装 Edge/Chrome\n");
        return;
    }
    Browser b;
    std::string err;
    PC_CHECK(b.start(&err));
    PC_CHECK(b.open("about:blank", &err));
    PC_CHECK(b.evaluate("document.body.innerHTML='<div id=\"x\"></div><input id=\"i\"><a href=\"https://a.example/\">A</a>'",
                        nullptr, &err));

    // Quotes / JS fragments in text must be data, never code (JSON-escaped).
    const std::string payload = "a\"; throw new Error('pwn'); //";
    PC_CHECK(b.type("#i", payload, false, &err));
    std::string value;
    PC_CHECK(b.evaluate("document.querySelector('#i').value", &value, &err));
    printf("  [INFO] typed value='%s'\n", value.c_str());
    PC_CHECK(value == payload);

    // Malicious-looking selector is passed as data: no code execution.
    PC_CHECK(!b.click("div[title='\"]'; throw new Error('pwn')]", &err));
    std::string marker;
    PC_CHECK(b.evaluate("!!globalThis.__pwn", &marker, &err) && marker == "false");
    PC_CHECK(b.evaluate("1+1", nullptr, &err));  // page still responsive

    // Snapshot caps are enforced (no unbounded memory/observation).
    std::string big(200000, 'A');
    std::string escaped;
    escaped.reserve(big.size());
    for (char c : big) escaped.push_back(c);
    PC_CHECK(b.evaluate("document.body.innerText='" + escaped + "'", nullptr, &err));
    const PageSnapshot snap = b.snapshot(100, 5, 0, &err);
    PC_CHECK(snap.text.size() <= 100);
    PC_CHECK(snap.links.size() <= 5);
    b.close();
}

PC_TEST(browser_security, timeout_and_close_cleanup) {
    if (!browserAvailable()) {
        printf("  [SKIP] 未安装 Edge/Chrome\n");
        return;
    }
    BrowserOptions opts;
    opts.actionTimeoutMs = 400;   // short CDP timeout
    opts.loadTimeoutMs = 1500;
    opts.startTimeoutMs = 20000;
    Browser b(opts);
    std::string err;
    PC_CHECK(b.start(&err));

    // Unreachable URL: must return promptly (no infinite wait).
    const ULONGLONG t0 = GetTickCount64();
    const bool opened = b.open("http://127.0.0.1:1/", &err);
    const ULONGLONG dt = GetTickCount64() - t0;
    printf("  [INFO] unreachable open=%d in %llums err='%s'\n", (int)opened,
           (unsigned long long)dt, err.c_str());
    PC_CHECK(dt < 10000);

    // Busy JS must hit the CDP timeout instead of hanging forever.
    std::string out;
    const bool evalOk = b.evaluate("while(true){}", &out, &err);
    printf("  [INFO] busy-eval ok=%d err='%s'\n", (int)evalOk, err.c_str());
    PC_CHECK(!evalOk);
    PC_CHECK(err.find("timeout") != std::string::npos);

    const int pid = b.pid();
    PC_CHECK(pid > 0);
    DWORD pinError = ERROR_SUCCESS;
    HANDLE process = pinBrowserProcess(pid, &pinError);
    // Only "no such process" is an acceptable pin failure; anything else fails
    // loudly rather than skipping the leak check.
    PC_CHECK(process != nullptr || pinError == ERROR_INVALID_PARAMETER);

    b.close();
    PC_CHECK(!b.running());
    if (process) {
        const bool exited = waitForPinnedExit(process, kBrowserShutdownTimeoutMs);
        if (!exited)
            printf("  [FAIL] browser pid %d still alive >%lums after close()\n", pid,
                   (unsigned long)kBrowserShutdownTimeoutMs);
        PC_CHECK(exited);  // browser process tree is gone
        CloseHandle(process);
    } else {
        printf("  [INFO] browser pid %d had already exited before close()\n", pid);
    }

    // Double close is safe; restart after close works (fresh isolated profile).
    b.close();
    PC_CHECK(b.start(&err));
    PC_CHECK(b.open("about:blank", &err));
    b.close();
}
