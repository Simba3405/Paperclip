// paperclip/tests/probes/probe_box_accuracy.cpp
// Quantitative accuracy benchmark for reported UI boxes ("UI 定位器乱框" work).
//
// It launches the real fixture app (paperclip_uitarget.exe), takes the ground
// truth from Win32 (GetDlgItem + GetWindowRect = desktop physical pixels, the
// same space UIA reports), then measures what the engine reports:
//
//   * raw snapshot elements  (UIA / Win32 / CV / OCR)
//   * resolver grounding      (what "点击保存" would actually use)
//
// per element: IoU, centre offset, width/height error, and whether the box is
// inside the captured frame at all. It also re-measures after the target window
// is moved, which exposes stale-cache shifts (a moved window keeping its old
// boxes).
//
// Exit code 0 = every mandatory assertion passed.
#include <windows.h>

#include <algorithm>
#include <cstdio>
#include <string>
#include <vector>

#include "paperclip/core/config.h"
#include "paperclip/core/log.h"
#include "paperclip/core/util.h"
#include "paperclip/platform/process.h"
#include "paperclip/platform/screen.h"
#include "paperclip/vision/engine.h"
#include "paperclip/vision/image.h"
#include "paperclip/vision/resolver.h"

using namespace pc;

namespace {

int g_checks = 0;
int g_fails = 0;

std::string targetReady() { return resolveAppPath("UserData/uitarget_ready"); }
std::string targetStop() { return resolveAppPath("UserData/uitarget_stop"); }

struct Truth {
    const char* label;  // query text
    int controlId;      // 0 = locate by text
    Role role;
};

const Truth kTruths[] = {
    {"保存", 2001, Role::Button},
    {"取消", 2002, Role::Button},
    {"设置", 2003, Role::Button},
    {"", 2010, Role::Edit},       // 用户名 edit
    {"", 2011, Role::Edit},       // 密码 edit
    {"", 2020, Role::List},       // list box
    {"账户登录", 0, Role::Text},
    {"用户名", 0, Role::Text},
    {"密码", 0, Role::Text},
};

void check(bool ok, const std::string& what, const std::string& detail = "") {
    g_checks++;
    if (!ok) g_fails++;
    printf("  [%s] %-46s %s\n", ok ? "ok  " : "FAIL", what.c_str(), detail.c_str());
    fflush(stdout);
}

std::string wideToUtf8Local(const wchar_t* w) {
    if (!w) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
    std::string out(n > 0 ? n - 1 : 0, '\0');
    if (n > 1) WideCharToMultiByte(CP_UTF8, 0, w, -1, out.data(), n, nullptr, nullptr);
    return out;
}

RectI windowRectOf(HWND hwnd) {
    RECT r{};
    if (!hwnd || !GetWindowRect(hwnd, &r)) return RectI();
    return RectI((int)r.left, (int)r.top, (int)(r.right - r.left), (int)(r.bottom - r.top));
}

bool launchTarget() {
    deleteIfExists(targetReady());
    deleteIfExists(targetStop());
    const std::string exe = resolveAppPath("paperclip_uitarget.exe");
    if (!fileExists(exe)) {
        printf("[FATAL] target exe not found: %s\n", exe.c_str());
        return false;
    }
    platform::launchDetached("\"" + exe + "\"", moduleDir());
    for (int i = 0; i < 300; i++) {
        if (fileExists(targetReady())) {
            const std::string state = trim(readTextFile(targetReady()));
            if (state != "ready") {
                printf("[FATAL] target failed to start: %s\n", state.c_str());
                return false;
            }
            return true;
        }
        sleepMs(50);
    }
    printf("[FATAL] target did not become ready in 15s\n");
    return false;
}

void stopTarget() { writeTextFile(targetStop(), "stop"); }

// Ground truth in desktop physical pixels.
RectI truthRect(HWND main, const Truth& t) {
    if (t.controlId != 0) {
        HWND child = GetDlgItem(main, t.controlId);
        return windowRectOf(child);
    }
    // Locate a STATIC by its text.
    struct Ctx {
        const char* want;
        RectI rect;
    } ctx{t.label, RectI()};
    EnumChildWindows(
        main,
        [](HWND child, LPARAM lp) -> BOOL {
            auto* c = reinterpret_cast<Ctx*>(lp);
            wchar_t buf[256] = {0};
            GetWindowTextW(child, buf, 255);
            if (wideToUtf8Local(buf) == c->want) {
                c->rect = windowRectOf(child);
                return FALSE;
            }
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&ctx));
    return ctx.rect;
}

double centreDx(const RectI& a, const RectI& b) {
    return (a.x + a.w / 2.0) - (b.x + b.w / 2.0);
}
double centreDy(const RectI& a, const RectI& b) {
    return (a.y + a.h / 2.0) - (b.y + b.h / 2.0);
}

const Element* bestMatch(const Snapshot& snap, const RectI& truth) {
    const Element* best = nullptr;
    float bestIou = 0.0f;
    for (const auto& e : snap.elements) {
        if (e.screenBounds.empty()) continue;
        const float iou = rectIoU(e.screenBounds, truth);
        if (iou > bestIou) {
            bestIou = iou;
            best = &e;
        }
    }
    return best;
}

struct Measure {
    bool found = false;
    float iou = 0.0f;
    double dx = 0.0;
    double dy = 0.0;
    int dw = 0;
    int dh = 0;
    RectI rect;
    std::string who;
};

Measure measure(const Snapshot& snap, const RectI& truth) {
    Measure m;
    const Element* hit = bestMatch(snap, truth);
    if (!hit) return m;
    m.found = true;
    m.rect = hit->screenBounds;
    m.iou = rectIoU(m.rect, truth);
    m.dx = centreDx(m.rect, truth);
    m.dy = centreDy(m.rect, truth);
    m.dw = m.rect.w - truth.w;
    m.dh = m.rect.h - truth.h;
    char buf[160];
    snprintf(buf, sizeof(buf), "#%d %s \"%s\"", hit->id, roleName(hit->role), hit->text.substr(0, 24).c_str());
    m.who = buf;
    return m;
}

void report(const char* tag, const char* label, const RectI& truth, const Measure& m, float minIou,
            double maxOffset, bool& allOk) {
    if (!m.found) {
        check(false, std::string(tag) + " " + label + " found", "no element");
        allOk = false;
        return;
    }
    char detail[320];
    snprintf(detail, sizeof(detail),
             "iou=%.3f dx=%+.1f dy=%+.1f dw=%+d dh=%+d truth=(%d,%d %dx%d) got=(%d,%d %dx%d) %s",
             m.iou, m.dx, m.dy, m.dw, m.dh, truth.x, truth.y, truth.w, truth.h, m.rect.x, m.rect.y,
             m.rect.w, m.rect.h, m.who.c_str());
    const bool ok = m.iou >= minIou && std::abs(m.dx) <= maxOffset && std::abs(m.dy) <= maxOffset &&
                    std::abs(m.dw) <= maxOffset && std::abs(m.dh) <= maxOffset;
    if (!ok) allOk = false;
    check(ok, std::string(tag) + " " + label, detail);
}

// How many reported boxes fall outside the captured frame (the "乱框" symptom:
// boxes drawn over empty desktop space).
int countOutsideFrame(const Snapshot& snap) {
    const RectI frame = snap.frame.bounds();
    int n = 0;
    for (const auto& e : snap.elements) {
        if (e.screenBounds.empty()) continue;
        const RectI inFrame(e.screenBounds.x - snap.screenOrigin.x, e.screenBounds.y - snap.screenOrigin.y,
                            e.screenBounds.w, e.screenBounds.h);
        if (frame.intersect(inFrame).empty() && e.source != ElementSource::Uia) n++;
    }
    return n;
}

}  // namespace

int main() {
    SetConsoleOutputCP(CP_UTF8);
    SetConsoleCP(CP_UTF8);
    setvbuf(stdout, nullptr, _IONBF, 0);
    platform::enableDpiAwareness();
    ensureDir("UserData/logs");
    Logger::instance().initialize("UserData/logs", LogLevel::Warn);

    // A fixture left over from an interrupted run keeps the same window class and
    // silently answers the ground-truth lookups with stale coordinates, which shows up
    // as "every resolver case returns a 0x0 box". Close them before launching ours.
    {
        std::vector<HWND> stale;
        for (HWND w = FindWindowW(L"PaperclipUITarget", nullptr); w && stale.size() < 8;
             w = FindWindowExW(nullptr, w, L"PaperclipUITarget", nullptr))
            stale.push_back(w);
        for (HWND w : stale) PostMessageW(w, WM_CLOSE, 0, 0);
        if (!stale.empty()) {
            printf("probe_box_accuracy: closing %zu stale fixture window(s)\n", stale.size());
            for (int i = 0; i < 30 && FindWindowW(L"PaperclipUITarget", nullptr); i++) sleepMs(100);
            if (FindWindowW(L"PaperclipUITarget", nullptr))
                printf("probe_box_accuracy: [warn] a stale fixture is still alive\n");
        }
    }

    printf("probe_box_accuracy: launching fixture\n");
    if (!launchTarget()) return 2;

    HWND main = nullptr;
    for (int i = 0; i < 100 && !main; i++) {
        main = FindWindowW(L"PaperclipUITarget", nullptr);
        if (!main) sleepMs(50);
    }
    if (!main) {
        printf("[FATAL] fixture window not found\n");
        stopTarget();
        return 2;
    }
    platform::activateWindow(main);
    // Perception follows the foreground window, so a competing window (an editor, a
    // chat app that grabs focus while the probe runs) silently turns every measured box
    // into someone else's control. Fail loudly instead of reporting 18 phantom failures.
    {
        HWND fg = nullptr;
        for (int i = 0; i < 40; i++) {
            fg = static_cast<HWND>(platform::rootWindow(GetForegroundWindow()));
            if (fg == main) break;
            platform::activateWindow(main);
            sleepMs(50);
        }
        if (fg != main) {
            printf("[FATAL] fixture is not the foreground window; close competing windows "
                   "or rerun\n");
            stopTarget();
            return 3;
        }
    }
    sleepMs(400);

    VisionEngine engine;
    VisionConfig vcfg;
    vcfg.enableOcr = false;
    vcfg.enableCv = true;
    vcfg.enableUia = true;
    if (!engine.initialize(vcfg)) {
        printf("[FATAL] engine initialize failed\n");
        stopTarget();
        return 2;
    }
    sleepMs(250);
    PerceiveOptions opts;
    opts.wantOcr = false;  // OCR boxes are line boxes, not control boxes; measured separately
    Snapshot snap = engine.perceive(opts);

    const RectI fgRect = windowRectOf(main);
    const RectI fgFrame = snap.frame.bounds();
    printf("frame: %dx%d origin=(%d,%d) elements=%zu ocr=%zu\n", fgFrame.w, fgFrame.h, snap.screenOrigin.x,
           snap.screenOrigin.y, snap.elements.size(), snap.ocrLines.size());
    printf("fixture window: (%d,%d %dx%d) foreground=\"%s\"\n", fgRect.x, fgRect.y, fgRect.w, fgRect.h,
           snap.foregroundTitle.c_str());

    // Focus can still be stolen between the guard above and this perceive() (a chat app
    // or office document that pops to the front). Then every measured box belongs to
    // someone else's window and the probe reports a wall of phantom failures that look
    // like a perception regression. Detect it and say so.
    {
        HWND nowForeground = static_cast<HWND>(platform::rootWindow(GetForegroundWindow()));
        if (nowForeground != main) {
            printf("[FATAL] foreground changed during perception (fixture lost focus); "
                   "close competing windows or rerun\n");
            stopTarget();
            return 3;
        }
        // The fixture's caption is "Paperclip UITarget - events: N"; anything else means
        // perceive() looked at a different window.
        if (!snap.foregroundTitle.empty() &&
            snap.foregroundTitle.find("Paperclip") == std::string::npos) {
            printf("[FATAL] perception captured \"%s\" instead of the fixture; "
                   "close competing windows or rerun\n",
                   snap.foregroundTitle.c_str());
            stopTarget();
            return 3;
        }
    }

    bool allOk = true;

    // 1. The foreground window container itself.
    {
        const Measure m = measure(snap, fgRect);
        report("window", "container", fgRect, m, 0.85f, 12.0, allOk);
    }

    // 2. Every fixture control.
    for (const Truth& t : kTruths) {
        const RectI truth = truthRect(main, t);
        if (truth.empty()) {
            check(false, std::string("truth ") + (t.label[0] ? t.label : "control"), "no truth rect");
            allOk = false;
            continue;
        }
        const Measure m = measure(snap, truth);
        const float minIou = (t.role == Role::Edit || t.role == Role::List) ? 0.90f : 0.75f;
        report("box", t.label[0] ? t.label : roleName(t.role), truth, m, minIou, 3.0, allOk);
    }

    // 3. What the resolver would actually use for a click.
    {
        // Control experiment with a hand-built snapshot: proves whether the
        // matching itself is wrong or the perception fed it the wrong labels.
        Snapshot synthetic;
        synthetic.screenOrigin = RectI(0, 0, 0, 0);
        synthetic.screenW = 1920;
        synthetic.screenH = 1080;
        const char* labels[] = {"账户登录", "用户名", "保存", "密码"};
        int id = 0;
        for (const char* label : labels) {
            Element e;
            e.id = id++;
            e.source = ElementSource::Uia;
            e.role = Role::Text;
            e.text = label;
            e.bounds = RectI(10 + id * 120, 10, 100, 22);
            e.screenBounds = e.bounds;
            synthetic.elements.push_back(e);
        }
        Resolver resolver;
        for (const char* q : {"用户名", "密码"}) {
            const GroundResult gr = resolver.ground(synthetic, q, GroundOptions{});
            printf("      synthetic query=%s found=%d best=\"%s\" score=%.2f\n", q, gr.found ? 1 : 0,
                   gr.found ? gr.best.element.text.c_str() : "-", gr.found ? gr.best.score : 0.0f);
        }
    }
    struct GroundCase {
        const char* query;
        int controlId;       // the control the resolver must land on
        bool textInputOnly;  // typing semantics: must resolve to an editable field
    };
    const GroundCase kGroundCases[] = {
        {"保存", 2001, false}, {"取消", 2002, false}, {"设置", 2003, false},
        {"用户名", 2010, false}, {"密码", 2011, false},
        {"用户名 输入框", 2010, true}, {"密码 输入框", 2011, true},
    };
    for (const GroundCase& gc : kGroundCases) {
        const char* query = gc.query;
        GroundOptions gopt;
        gopt.wantTextInput = gc.textInputOnly;
        const GroundResult gr = engine.find(query, gopt);
        if (gr.found) {
            const Element& ce = gr.best.element;
            printf("      detail: src=%s role=%s text=\"%s\" value=\"%s\" bounds=(%d,%d %dx%d) screen=(%d,%d %dx%d)\n",
                   elementSourceName(ce.source), roleName(ce.role), ce.text.substr(0, 24).c_str(),
                   ce.value.substr(0, 16).c_str(), ce.bounds.x, ce.bounds.y, ce.bounds.w, ce.bounds.h,
                   ce.screenBounds.x, ce.screenBounds.y, ce.screenBounds.w, ce.screenBounds.h);
        } else {
            printf("      not found (%s); top candidates:\n", gr.explanation.substr(0, 80).c_str());
            if (!gr.candidates.empty()) {
                printf("      reason: %s\n", gr.candidates[0].reason.c_str());
                for (const auto& b : gr.candidates[0].boosts) printf("        boost %s\n", b.c_str());
            }
            for (size_t i = 0; i < gr.candidates.size() && i < 4; i++) {
                const Element& ce = gr.candidates[i].element;
                printf("        #%zu score=%.3f src=%s role=%s text=\"%s\" clickable=%d screen=(%d,%d %dx%d)\n", i,
                       gr.candidates[i].score, elementSourceName(ce.source), roleName(ce.role),
                       ce.text.substr(0, 20).c_str(), ce.clickable() ? 1 : 0, ce.screenBounds.x, ce.screenBounds.y,
                       ce.screenBounds.w, ce.screenBounds.h);
            }
        }
        const RectI got = gr.found ? gr.best.element.screenBounds : RectI();
        const RectI truth = windowRectOf(GetDlgItem(main, gc.controlId));
        if (truth.empty()) {
            check(false, std::string("ground truth for ") + query, "control not found");
            allOk = false;
            continue;
        }
        char detail[260];
        snprintf(detail, sizeof(detail), "score=%.2f conf=%.2f box=(%d,%d %dx%d) iou=%.3f", gr.best.score,
                 gr.confidence, got.x, got.y, got.w, got.h, gr.found ? rectIoU(got, truth) : 0.0f);
        const bool ok = gr.found && rectIoU(got, truth) >= 0.75f &&
                        std::abs(centreDx(got, truth)) <= 4.0 && std::abs(centreDy(got, truth)) <= 4.0;
        if (!ok) allOk = false;
        check(ok, std::string("ground ") + query, detail);
    }

    // 4. No element may be reported wildly outside the captured frame.
    {
        const int outside = countOutsideFrame(snap);
        char detail[120];
        snprintf(detail, sizeof(detail), "outside-frame elements=%d (total %zu)", outside, snap.elements.size());
        check(outside == 0, "geometry outside captured frame", detail);
        if (outside != 0) allOk = false;
    }

    // 5. Move the window, then re-perceive WITHOUT any forced cache flush: a
    //    stale UIA cache keeps the old boxes and every element shifts.
    {
        const int shiftX = 140, shiftY = 90;
        SetWindowPos(main, HWND_TOPMOST, fgRect.x + shiftX, fgRect.y + shiftY, 0, 0,
                     SWP_NOSIZE | SWP_SHOWWINDOW);
        sleepMs(450);
        const RectI moved = windowRectOf(main);
        Snapshot after = engine.perceive(opts);
        const RectI truth = truthRect(main, kTruths[0]);  // 保存
        const Measure m = measure(after, truth);
        char detail[260];
        snprintf(detail, sizeof(detail), "moved to (%d,%d) iou=%.3f dx=%+.1f dy=%+.1f %s", moved.x, moved.y, m.iou,
                 m.dx, m.dy, m.who.c_str());
        const bool ok = m.found && m.iou >= 0.75f && std::abs(m.dx) <= 4.0 && std::abs(m.dy) <= 4.0;
        if (!ok) allOk = false;
        check(ok, "box follows window move", detail);
        // Put it back for a repeatable state.
        SetWindowPos(main, HWND_TOPMOST, fgRect.x, fgRect.y, 0, 0, SWP_NOSIZE | SWP_SHOWWINDOW);
        sleepMs(300);
    }

    stopTarget();
    printf("probe_box_accuracy: %d checks, %d failed\n", g_checks, g_fails);
    return allOk && g_fails == 0 ? 0 : 1;
}
