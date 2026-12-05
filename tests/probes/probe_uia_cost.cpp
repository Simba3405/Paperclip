// paperclip/tests/probes/probe_uia_cost.cpp
// Per-property cost breakdown of one UIA tree walk (read-only).
//
// The engine log line "[uia] refresh ... [fromHandle .. findAll .. props ..]" only
// says how much time the property phase took in total. This probe repeats the same
// walk with raw COM and times *each* get_Current* call separately, so an
// optimisation can target the property that actually dominates instead of guessing.
//
// Usage: probe_uia_cost.exe [--hwnd N | --title <substring>]
#include <windows.h>
#include <oleauto.h>
#include <uiautomation.h>

#include <cstdio>
#include <cstring>
#include <string>

namespace {

std::wstring Widen(const std::string& s) {
    if (s.empty()) return std::wstring();
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0);
    std::wstring w((size_t)n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), &w[0], n);
    return w;
}

std::string Narrow(const std::wstring& w) {
    if (w.empty()) return std::string();
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), nullptr, 0, nullptr,
                                      nullptr);
    std::string s((size_t)n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), &s[0], n, nullptr, nullptr);
    return s;
}

struct Found {
    HWND hwnd = nullptr;
    std::wstring title;
};

BOOL CALLBACK enumProc(HWND hwnd, LPARAM lp) {
    auto* out = reinterpret_cast<Found*>(lp);
    wchar_t title[512] = {0};
    GetWindowTextW(hwnd, title, 511);
    if (title[0] == 0) return TRUE;
    if (std::wstring(title).find(out->title) == std::wstring::npos) return TRUE;
    out->hwnd = hwnd;
    return FALSE;
}

double NowMs() {
    static LARGE_INTEGER freq = {0};
    if (freq.QuadPart == 0) QueryPerformanceFrequency(&freq);
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    return (double)c.QuadPart * 1000.0 / (double)freq.QuadPart;
}

struct Bucket {
    const char* name;
    double ms = 0;
    int n = 0;
    int failures = 0;
};

}  // namespace

int main(int argc, char** argv) {
    std::string title;
    unsigned long long hwndArg = 0;
    for (int i = 1; i < argc; i++) {
        if (!std::strcmp(argv[i], "--title") && i + 1 < argc) title = argv[++i];
        else if (!std::strcmp(argv[i], "--hwnd") && i + 1 < argc) hwndArg = _strtoui64(argv[++i], nullptr, 10);
    }
    if (!hwndArg && title.empty()) {
        std::printf("usage: probe_uia_cost [--hwnd N | --title <substring>]\n");
        return 2;
    }
    Found found;
    found.title = Widen(title);
    if (hwndArg) found.hwnd = reinterpret_cast<HWND>((uintptr_t)hwndArg);
    else EnumWindows(enumProc, reinterpret_cast<LPARAM>(&found));
    if (!found.hwnd || !IsWindow(found.hwnd)) {
        std::printf("target window not found\n");
        return 2;
    }
    wchar_t wt[512] = {0};
    GetWindowTextW(found.hwnd, wt, 511);
    std::printf("target hwnd=%p title=%s\n", (void*)found.hwnd, Narrow(wt).c_str());

    HRESULT hrCo = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (FAILED(hrCo)) {
        std::printf("CoInitializeEx failed 0x%08lX\n", (unsigned long)hrCo);
        return 3;
    }
    IUIAutomation* uia = nullptr;
    HRESULT hr = CoCreateInstance(__uuidof(CUIAutomation), nullptr, CLSCTX_INPROC_SERVER,
                                  __uuidof(IUIAutomation), (void**)&uia);
    if (FAILED(hr) || !uia) {
        std::printf("CoCreateInstance(CUIAutomation) failed 0x%08lX\n", (unsigned long)hr);
        return 3;
    }

    const double t0 = NowMs();
    IUIAutomationElement* root = nullptr;
    hr = uia->ElementFromHandle(found.hwnd, &root);
    const double tFromHandle = NowMs() - t0;
    if (FAILED(hr) || !root) {
        std::printf("ElementFromHandle failed 0x%08lX\n", (unsigned long)hr);
        return 3;
    }
    IUIAutomationCondition* cond = nullptr;
    uia->CreateTrueCondition(&cond);
    IUIAutomationElementArray* arr = nullptr;
    const double t1 = NowMs();
    hr = root->FindAll(TreeScope_Subtree, cond, &arr);
    const double tFindAll = NowMs() - t1;
    root->Release();
    if (cond) cond->Release();
    if (FAILED(hr) || !arr) {
        std::printf("FindAll failed 0x%08lX\n", (unsigned long)hr);
        return 3;
    }
    int count = 0;
    arr->get_Length(&count);
    std::printf("fromHandle=%.2fms findAll=%.2fms elements=%d\n", tFromHandle, tFindAll, count);

    Bucket bType{"controlType"}, bName{"name"}, bRect{"boundingRect"}, bOff{"isOffscreen"},
        bEnabled{"isEnabled"}, bPassword{"isPassword"}, bPid{"processId"}, bFocus{"hasFocus"},
        bAid{"automationId"}, bClass{"className"}, bPattern{"pattern(invoke)"},
        bTreeWalker{"treeWalker(control)"};
    Bucket* all[] = {&bType, &bName,     &bRect,    &bOff,  &bEnabled, &bPassword,
                     &bPid,  &bFocus,    &bAid,     &bClass, &bPattern};

    for (int i = 0; i < count; i++) {
        IUIAutomationElement* el = nullptr;
        if (FAILED(arr->GetElement(i, &el)) || !el) continue;
        double a = 0;
        CONTROLTYPEID ct = 0;
        a = NowMs(); bType.failures += FAILED(el->get_CurrentControlType(&ct)) ? 1 : 0; bType.ms += NowMs() - a; bType.n++;
        BSTR name = nullptr;
        a = NowMs();
        if (FAILED(el->get_CurrentName(&name))) bName.failures++;
        else if (name) SysFreeString(name);
        bName.ms += NowMs() - a; bName.n++;
        RECT r = {0, 0, 0, 0};
        a = NowMs(); bRect.failures += FAILED(el->get_CurrentBoundingRectangle(&r)) ? 1 : 0; bRect.ms += NowMs() - a; bRect.n++;
        WINBOOL off = FALSE;
        a = NowMs(); bOff.failures += FAILED(el->get_CurrentIsOffscreen(&off)) ? 1 : 0; bOff.ms += NowMs() - a; bOff.n++;
        WINBOOL en = TRUE;
        a = NowMs(); bEnabled.failures += FAILED(el->get_CurrentIsEnabled(&en)) ? 1 : 0; bEnabled.ms += NowMs() - a; bEnabled.n++;
        WINBOOL pw = FALSE;
        a = NowMs(); bPassword.failures += FAILED(el->get_CurrentIsPassword(&pw)) ? 1 : 0; bPassword.ms += NowMs() - a; bPassword.n++;
        int pid = 0;
        a = NowMs(); bPid.failures += FAILED(el->get_CurrentProcessId(&pid)) ? 1 : 0; bPid.ms += NowMs() - a; bPid.n++;
        WINBOOL foc = FALSE;
        a = NowMs(); bFocus.failures += FAILED(el->get_CurrentHasKeyboardFocus(&foc)) ? 1 : 0; bFocus.ms += NowMs() - a; bFocus.n++;
        BSTR aid = nullptr;
        a = NowMs();
        if (FAILED(el->get_CurrentAutomationId(&aid))) bAid.failures++;
        else if (aid) SysFreeString(aid);
        bAid.ms += NowMs() - a; bAid.n++;
        BSTR cls = nullptr;
        a = NowMs();
        if (FAILED(el->get_CurrentClassName(&cls))) bClass.failures++;
        else if (cls) SysFreeString(cls);
        bClass.ms += NowMs() - a; bClass.n++;
        IUnknown* pat = nullptr;
        a = NowMs();
        if (FAILED(el->GetCurrentPattern(UIA_InvokePatternId, &pat))) bPattern.failures++;
        else if (pat) pat->Release();
        bPattern.ms += NowMs() - a; bPattern.n++;
        el->Release();
    }
    arr->Release();

    // Cost of walking the tree through the control-view TreeWalker (the alternative
    // to FindAll that the engine rejected as too slow).
    {
        IUIAutomationTreeWalker* walker = nullptr;
        if (SUCCEEDED(uia->get_ControlViewWalker(&walker)) && walker) {
            IUIAutomationElement* root2 = nullptr;
            if (SUCCEEDED(uia->ElementFromHandle(found.hwnd, &root2)) && root2) {
                const double a = NowMs();
                int visited = 0;
                IUIAutomationElement* cur = root2;
                cur->AddRef();
                while (cur && visited < 2000) {
                    IUIAutomationElement* child = nullptr;
                    if (FAILED(walker->GetFirstChildElement(cur, &child)) || !child) {
                        IUIAutomationElement* sib = nullptr;
                        if (FAILED(walker->GetNextSiblingElement(cur, &sib)) || !sib) {
                            cur->Release();
                            cur = nullptr;
                            break;
                        }
                        cur->Release();
                        cur = sib;
                        continue;
                    }
                    cur->Release();
                    cur = child;
                    visited++;
                }
                if (cur) cur->Release();
                bTreeWalker.ms = NowMs() - a;
                bTreeWalker.n = visited;
                root2->Release();
            }
            walker->Release();
        }
    }

    std::printf("\n%-22s %10s %8s %8s %10s\n", "property", "totalMs", "calls", "us/call", "failures");
    auto dump = [](const Bucket& b) {
        std::printf("%-22s %10.2f %8d %8.1f %10d\n", b.name, b.ms, b.n,
                    b.n ? b.ms * 1000.0 / b.n : 0.0, b.failures);
    };
    for (Bucket* b : all) dump(*b);
    dump(bTreeWalker);
    double sum = 0;
    for (Bucket* b : all) sum += b->ms;
    std::printf("%-22s %10.2f (properties only)\n", "TOTAL", sum);

    uia->Release();
    CoUninitialize();
    return 0;
}
