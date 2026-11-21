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
    b.close();
    PC_CHECK(!b.running());
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, (DWORD)pid);
    PC_CHECK(h == nullptr);  // browser process tree is gone
    if (h) CloseHandle(h);

    // Double close is safe; restart after close works (fresh isolated profile).
    b.close();
    PC_CHECK(b.start(&err));
    PC_CHECK(b.open("about:blank", &err));
    b.close();
}
