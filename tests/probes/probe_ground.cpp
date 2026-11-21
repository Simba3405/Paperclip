// paperclip/tests/probes/probe_ground.cpp
// Grounding / verification / memory probe (no screen, no network needed).
//
// Builds synthetic snapshots that look like a small login dialog, then exercises
//   - Resolver::ground          (ranked candidates + reasons)
//   - Verifier::verify          (success / changed / no-change / element gone)
//   - Memory                    (SQLite :memory: round-trip)
// and prints the evidence. Exit code 0 = all assertions passed.
#include <windows.h>

#include <cstdio>
#include <string>
#include <vector>

#include "paperclip/core/util.h"
#include "paperclip/vision/elements.h"
#include "paperclip/vision/memory.h"
#include "paperclip/vision/resolver.h"
#include "paperclip/vision/verifier.h"

using namespace pc;

namespace {

int g_checks = 0;
int g_fails = 0;

void check(bool ok, const std::string& what, const std::string& detail = "") {
    g_checks++;
    if (!ok) g_fails++;
    printf("  [%s] %-52s %s\n", ok ? "ok  " : "FAIL", what.c_str(), detail.c_str());
    fflush(stdout);
}

Element makeElement(int id, ElementSource src, Role role, const std::string& text, int x, int y, int w,
                    int h) {
    Element e;
    e.id = id;
    e.source = src;
    e.role = role;
    e.text = text;
    e.bounds = RectI(x, y, w, h);
    e.screenBounds = RectI(x + 100, y + 60, w, h);  // pretend a (100,60) screen origin
    e.enabled = true;
    e.visible = true;
    if (role == Role::Button) e.caps = CapInvoke | CapFocus;
    if (role == Role::Edit) e.caps = CapSetValue | CapText | CapFocus;
    return e;
}

Snapshot makeLoginSnapshot() {
    Snapshot s;
    s.screenOrigin = RectI(100, 60, 0, 0);
    s.screenW = 1920;
    s.screenH = 1080;
    s.foregroundTitle = "TestLogin";
    s.foregroundProcess = "probe_ground.exe";
    s.foregroundWindow = RectI(100, 60, 800, 600);
    s.elements.push_back(makeElement(0, ElementSource::Win32, Role::Dialog, "TestLogin", 0, 0, 800, 600));
    s.elements.push_back(makeElement(1, ElementSource::Win32, Role::Text, "账户登录", 220, 40, 200, 28));
    s.elements.push_back(makeElement(2, ElementSource::Win32, Role::Text, "用户名", 20, 100, 80, 22));
    s.elements.push_back(makeElement(3, ElementSource::Win32, Role::Edit, "用户名", 110, 98, 320, 28));
    s.elements.push_back(makeElement(4, ElementSource::Win32, Role::Text, "密码", 20, 140, 80, 22));
    s.elements.push_back(makeElement(5, ElementSource::Win32, Role::Edit, "密码", 110, 138, 320, 28));
    s.elements.push_back(makeElement(6, ElementSource::Win32, Role::Button, "保存", 110, 188, 110, 36));
    s.elements.push_back(makeElement(7, ElementSource::Win32, Role::Button, "取消", 230, 188, 110, 36));
    s.elements.push_back(makeElement(8, ElementSource::Win32, Role::Button, "设置", 350, 188, 110, 36));
    s.elements.push_back(makeElement(9, ElementSource::Win32, Role::List, "", 20, 240, 580, 200));
    // An OCR duplicate of "保存" (common in practice) to exercise dedup/merge.
    s.elements.push_back(makeElement(10, ElementSource::Ocr, Role::Text, "保 存", 150, 196, 28, 16));
    // A CV line the UIA tree cannot see (canvas-drawn label).
    s.elements.push_back(makeElement(11, ElementSource::Cv, Role::Text, "记住我", 120, 300, 60, 18));
    return s;
}

Snapshot snapshotWithValue(const Snapshot& base, int elementId, const std::string& value) {
    Snapshot s = base;
    for (auto& e : s.elements)
        if (e.id == elementId) e.value = value;
    return s;
}

Snapshot snapshotWithout(const Snapshot& base, int elementId) {
    Snapshot s = base;
    std::vector<Element> kept;
    for (auto& e : s.elements)
        if (e.id != elementId) kept.push_back(e);
    s.elements = std::move(kept);
    return s;
}

std::string bestDescription(const Candidate* c) {
    if (!c) return "(none)";
    std::string text = c->element.text.empty() ? std::string("-") : c->element.text;
    return std::string(roleName(c->element.role)) + "#" + std::to_string(c->element.id) + " [" + text + "]";
}

}  // namespace

int main() {
    SetConsoleOutputCP(CP_UTF8);
    printf("=== probe_ground: resolver / verifier / memory ===\n");

    const Snapshot snap = makeLoginSnapshot();
    Resolver resolver;
    Verifier verifier;

    // ---------------------------------------------------------------- resolver
    printf("\n-- resolver --\n");
    struct Query {
        const char* q;
        const char* want;
        bool wantInput;
    } queries[] = {
        {"保存", "保存", false},
        {"保存按钮", "保存", false},
        {"取消按钮", "取消", false},
        {"设置", "设置", false},
        {"用户名输入框", "用户名", true},
        {"密码", "密码", false},
        {"记住我", "记住我", false},
    };
    int hits = 0;
    for (const auto& item : queries) {
        GroundOptions opts;
        opts.maxResults = 4;
        opts.wantTextInput = item.wantInput;
        GroundResult gr = resolver.ground(snap, item.q, opts);
        const Candidate* best = gr.candidates.empty() ? nullptr : &gr.candidates[0];
        const std::string wantNorm = normalizeForMatch(item.want);
        bool hit = false;
        if (best) {
            const std::string textNorm = normalizeForMatch(best->element.text);
            hit = textNorm.find(wantNorm) != std::string::npos ||
                  normalizeForMatch(best->element.value).find(wantNorm) != std::string::npos;
        }
        if (hit) hits++;
        printf("  \"%s\" -> %-28s score=%.2f conf=%.2f found=%d %s\n", item.q,
               bestDescription(best).c_str(), best ? best->score : 0.0f, gr.confidence, (int)gr.found,
               hit ? "OK" : "MISS");
        if (best) printf("      reason: %s\n", best->reason.c_str());
        for (size_t i = 1; i < gr.candidates.size() && i < 3; i++)
            printf("      alt %-28s %.2f\n", bestDescription(&gr.candidates[i]).c_str(),
                   gr.candidates[i].score);
    }
    check(hits >= 6, "resolver hit >= 6/7", std::to_string(hits) + "/7");

    GroundOptions inputOpts;
    inputOpts.wantTextInput = true;
    inputOpts.roleHint = Role::Edit;
    GroundResult inputGround = resolver.ground(snap, "密码", inputOpts);
    check(!inputGround.candidates.empty() && inputGround.candidates[0].element.role == Role::Edit,
          "role hint picks the edit field", bestDescription(
              inputGround.candidates.empty() ? nullptr : &inputGround.candidates[0]));

    // ---------------------------------------------------------------- verifier
    printf("\n-- verifier --\n");
    {
        Snapshot after = snapshotWithValue(snap, 3, "hello_ground");
        ActionExpectation exp;
        exp.targetElementId = 3;
        exp.expectValueChange = true;
        exp.watchRegion = RectI(110, 98, 320, 28);
        VerifyResult r = verifier.verify(snap, after, exp);
        check(r.status == VerifyStatus::Success || r.status == VerifyStatus::Changed,
              "value change detected", std::string(verifyStatusName(r.status)) + " | " + r.summary);

        ActionExpectation expNone;
        expNone.targetElementId = 3;
        expNone.expectAnyChange = false;
        VerifyResult rNone = verifier.verify(snap, snap, expNone);
        check(rNone.status == VerifyStatus::NoChange, "identical snapshot -> NoChange",
              verifyStatusName(rNone.status));

        ActionExpectation expGone;
        expGone.targetElementId = 6;
        expGone.expectElementGone = true;
        expGone.watchRegion = RectI(110, 188, 110, 36);
        VerifyResult rGone = verifier.verify(snap, snap, expGone);
        check(rGone.status == VerifyStatus::Failed || rGone.status == VerifyStatus::NoChange,
              "element still present -> Failed/NoChange", verifyStatusName(rGone.status));

        Snapshot afterGone = snapshotWithout(snap, 6);
        VerifyResult rGone2 = verifier.verify(snap, afterGone, expGone);
        check(rGone2.ok(), "element removed -> ok",
              std::string(verifyStatusName(rGone2.status)) + " | " + rGone2.summary);
    }

    // ---------------------------------------------------------------- memory
    printf("\n-- memory (sqlite :memory:) --\n");
    {
        Memory memory;
        const bool ok = memory.initialize(":memory:");
        check(ok, "memory initialize(:memory:)");
        if (ok) {
            const Element save = snap.elements[6];
            const RectI windowRect = RectI(100, 60, 800, 600);
            memory.recordAttempt("TestLogin|probe_ground.exe", "保存", save, true, windowRect);
            memory.recordAttempt("TestLogin|probe_ground.exe", "保存", save, true, windowRect);
            memory.recordAttempt("TestLogin|probe_ground.exe", "保存", save, false, windowRect);
            auto hints = memory.lookup("TestLogin|probe_ground.exe", "保存", 4);
            check(!hints.empty(), "lookup returns a hint", std::to_string(hints.size()) + " hint(s)");
            if (!hints.empty()) {
                check(hints[0].successes == 2 && hints[0].failures == 1, "success/failure counters",
                      std::to_string(hints[0].successes) + "/" + std::to_string(hints[0].failures));
                check(hints[0].confidence() > 0.5, "laplace confidence above 0.5",
                      std::to_string(hints[0].confidence()));
            }
            Macro m;
            m.name = "probe_macro";
            m.appContext = "TestLogin";
            m.durationMs = 1234;
            m.createdMs = 5678;
            MacroEvent ev;
            ev.tMs = 0;
            ev.type = MacroEvent::MouseMove;
            ev.x = 10;
            ev.y = 20;
            m.events.push_back(ev);
            memory.saveMacro(m);
            Macro loaded;
            const bool got = memory.loadMacro("probe_macro", loaded);
            check(got && loaded.name == "probe_macro" && loaded.events.size() == 1,
                  "macro save/load round-trip",
                  got ? (loaded.name + " events=" + std::to_string(loaded.events.size())) : "not found");
            auto names = memory.listMacros();
            check(!names.empty(), "listMacros", std::to_string(names.size()) + " macro(s)");
            printf("  stats: %s\n", memory.statsJson().c_str());
            memory.shutdown();
        }
    }

    printf("\n===== probe_ground summary: %d checks, %d failures =====\n", g_checks, g_fails);
    printf("%s\n", g_fails == 0 ? "RESULT: PASS" : "RESULT: FAIL");
    return g_fails == 0 ? 0 : 1;
}
