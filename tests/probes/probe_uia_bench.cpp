// paperclip/tests/probes/probe_uia_bench.cpp
// Micro-benchmark for UiaModel::refresh() on a real window (read-only; it never
// clicks, types or moves the pointer).
//
// Why: the log line "[uia] refresh ... total=...ms [fromHandle .. findAll .. props
// ..]" tells us the *bucket* split, but comparing two builds needs the same target
// window and a cold cache. This probe targets one hwnd, bypasses the incremental
// cache, and prints per-run timings plus how many raw nodes were dropped as
// offscreen (the population an early IsOffscreen check can skip cheaply).
//
// Usage: probe_uia_bench.exe [--title <substring>] [--hwnd N] [--runs N]
#include <windows.h>

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "paperclip/vision/uia.h"

namespace {

struct Found {
    HWND hwnd = nullptr;
    std::wstring title;
};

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

BOOL CALLBACK enumProc(HWND hwnd, LPARAM lp) {
    auto* out = reinterpret_cast<Found*>(lp);
    wchar_t title[512] = {0};
    GetWindowTextW(hwnd, title, 511);
    if (title[0] == 0) return TRUE;
    if (out->title.empty()) return TRUE;
    if (std::wstring(title).find(out->title) == std::wstring::npos) return TRUE;
    out->hwnd = hwnd;
    return FALSE;  // first match wins
}

}  // namespace

int main(int argc, char** argv) {
    std::string title;
    unsigned long long hwndArg = 0;
    int runs = 6;
    for (int i = 1; i < argc; i++) {
        if (!std::strcmp(argv[i], "--title") && i + 1 < argc) title = argv[++i];
        else if (!std::strcmp(argv[i], "--hwnd") && i + 1 < argc) hwndArg = _strtoui64(argv[++i], nullptr, 10);
        else if (!std::strcmp(argv[i], "--runs") && i + 1 < argc) runs = atoi(argv[++i]);
    }
    Found found;
    found.title = Widen(title);
    if (hwndArg) {
        found.hwnd = reinterpret_cast<HWND>((uintptr_t)hwndArg);
    } else {
        if (found.title.empty()) {
            std::printf("usage: probe_uia_bench [--title <substring>] [--hwnd N] [--runs N]\n");
            return 2;
        }
        EnumWindows(enumProc, reinterpret_cast<LPARAM>(&found));
    }
    if (!found.hwnd || !IsWindow(found.hwnd)) {
        std::printf("target window not found\n");
        return 2;
    }
    wchar_t wt[512] = {0};
    GetWindowTextW(found.hwnd, wt, 511);
    wchar_t wc[256] = {0};
    GetClassNameW(found.hwnd, wc, 255);
    std::printf("target hwnd=%p class=%s title=%s\n", (void*)found.hwnd, Narrow(wc).c_str(),
                Narrow(wt).c_str());

    pc::UiaModel model;
    if (!model.initialize()) {
        std::printf("UIA initialize failed: %s\n", model.lastError().c_str());
        return 3;
    }

    pc::UiaOptions opts;
    opts.foregroundOnly = true;
    opts.targetHwnd = found.hwnd;
    opts.bypassSnapshotCache = true;
    opts.includeOffscreen = false;

    // One offscreen-inclusive pass: tells us how much of the raw population is
    // dropped (the work an early offscreen check can skip).
    pc::UiaOptions wide = opts;
    wide.includeOffscreen = true;
    const int wideCount = model.refresh(wide);
    const double wideMs = model.lastRefreshMs();
    int offscreen = 0, noRect = 0;
    for (const auto& e : model.elements()) {
        if (e.offscreen) offscreen++;
        if (e.screenBounds.empty()) noRect++;
    }
    std::printf("[wide] includeOffscreen elems=%d ms=%.2f offscreen=%d emptyRect=%d\n", wideCount,
                wideMs, offscreen, noRect);

    // Timed passes: the visible-only configuration the agent actually uses.
    std::vector<double> totals;
    int lastCount = 0;
    for (int i = 0; i < runs; i++) {
        lastCount = model.refresh(opts);
        const double ms = model.lastRefreshMs();
        totals.push_back(ms);
        std::printf("[run %d] elems=%d total=%.2fms\n", i, lastCount, ms);
    }
    if (!totals.empty()) {
        double sum = 0, best = totals[0];
        for (double v : totals) {
            sum += v;
            if (v < best) best = v;
        }
        std::printf("[avg] %.2fms over %d runs (best %.2fms), elems=%d\n", sum / totals.size(),
                    (int)totals.size(), best, lastCount);
    }

    // find() / candidatePoints() are in-memory lookups; measure them anyway so the
    // "find" bucket of the desktop loop is attributed correctly.
    if (lastCount > 0) {
        const double t0 = (double)GetTickCount64();
        int hits = 0;
        for (int i = 0; i < 2000; i++) {
            if (model.find(i % lastCount)) hits++;
        }
        const double dt = (double)GetTickCount64() - t0;
        std::printf("[find] 2000 lookups in %.2fms (%.3fus each, hits=%d)\n", dt, dt * 1000.0 / 2000.0,
                    hits);
    }
    return 0;
}
