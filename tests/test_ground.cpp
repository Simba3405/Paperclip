// paperclip/tests/test_ground.cpp
// Unit tests for the grounding resolver and action verifier (no real input,
// no desktop access: every snapshot is synthetic).
#include "test_framework.h"

#include <cmath>
#include <cstring>
#include <string>
#include <vector>

#include "paperclip/vision/resolver.h"
#include "paperclip/vision/verifier.h"

using namespace pc;

namespace {

Image solidImage(int width, int height, uint8_t value) {
    Image img = Image::create(width, height, PixelFormat::GRAY8);
    if (img.empty()) return img;
    for (int y = 0; y < height; y++) {
        uint8_t* row = img.row(y);
        std::memset(row, value, (size_t)width);
    }
    return img;
}

void fillRect(Image& img, const RectI& r, uint8_t value) {
    if (img.empty()) return;
    const RectI box = r.intersect(img.bounds());
    if (box.empty()) return;
    for (int y = box.y; y < box.bottom(); y++) std::memset(img.row(y) + box.x, value, (size_t)box.w);
}

Element makeElement(int id, ElementSource source, Role role, const std::string& text, int x, int y,
                    int w, int h, const std::string& automationId = std::string()) {
    Element e;
    e.id = id;
    e.source = source;
    e.role = role;
    e.bounds = RectI(x, y, w, h);
    e.screenBounds = e.bounds;
    e.text = text;
    e.automationId = automationId;
    e.enabled = true;
    e.visible = true;
    switch (role) {
        case Role::Button:
        case Role::Link:
        case Role::MenuItem:
            e.caps = CapInvoke;
            break;
        case Role::Checkbox:
            e.caps = CapToggle | CapInvoke;
            break;
        case Role::TabItem:
        case Role::ListItem:
            e.caps = CapSelect;
            break;
        case Role::Edit:
            e.caps = CapSetValue | CapFocus;
            break;
        case Role::Text:
            e.caps = CapText;
            break;
        default:
            e.caps = CapNone;
            break;
    }
    return e;
}

Snapshot makeSnapshot() {
    Snapshot s;
    s.frame = solidImage(400, 300, 200);
    s.screenOrigin = RectI(0, 0, 0, 0);
    s.screenW = 400;
    s.screenH = 300;
    s.foregroundTitle = "测试窗口";
    s.foregroundProcess = "test.exe";
    s.foregroundWindow = RectI(0, 0, 400, 300);

    s.elements.push_back(makeElement(0, ElementSource::Uia, Role::Button, "保存", 20, 20, 80, 30, "btnSave"));
    s.elements.push_back(makeElement(1, ElementSource::Uia, Role::Button, "保存并关闭", 110, 20, 100, 30));
    s.elements.push_back(makeElement(2, ElementSource::Uia, Role::Button, "取消", 220, 20, 80, 30));
    s.elements.push_back(makeElement(3, ElementSource::Uia, Role::Edit, "用户名", 20, 70, 180, 28, "userEdit"));
    s.elements.push_back(makeElement(4, ElementSource::Uia, Role::Edit, "密码", 20, 110, 180, 28, "pwdEdit"));
    s.elements.push_back(makeElement(5, ElementSource::Uia, Role::Checkbox, "记住我", 20, 150, 100, 24));
    s.elements.push_back(makeElement(6, ElementSource::Uia, Role::MenuItem, "文件", 20, 190, 80, 26));
    s.elements.push_back(makeElement(7, ElementSource::Uia, Role::TabItem, "设置", 120, 190, 80, 26));
    s.elements.push_back(makeElement(8, ElementSource::Uia, Role::Link, "帮助", 220, 190, 60, 24));
    s.elements.push_back(makeElement(9, ElementSource::Uia, Role::Text, "用户名", 20, 240, 180, 20));
    s.elements.push_back(makeElement(10, ElementSource::Uia, Role::Button, "确定", 20, 265, 60, 26));
    s.elements.push_back(makeElement(11, ElementSource::Uia, Role::Button, "确定", 320, 265, 60, 26));
    s.elements[3].value = "alice";
    s.elements[4].value.clear();
    s.reindex();

    OcrLine line;
    line.bounds = RectI(60, 80, 100, 24);
    line.text = "保存成功";
    line.confidence = 0.93f;
    s.ocrLines.push_back(line);
    return s;
}

Snapshot makeEmptySnapshot(int w = 120, int h = 80) {
    Snapshot s;
    s.frame = solidImage(w, h, 64);
    s.screenOrigin = RectI(0, 0, 0, 0);
    s.screenW = w;
    s.screenH = h;
    s.foregroundTitle = "空白窗口";
    s.foregroundProcess = "blank.exe";
    s.foregroundWindow = RectI(0, 0, w, h);
    return s;
}

Snapshot makeEditSnapshot(const std::string& value) {
    Snapshot s = makeEmptySnapshot(160, 80);
    Element e = makeElement(0, ElementSource::Uia, Role::Edit, "用户名", 10, 10, 120, 24, "editUser");
    e.value = value;
    s.elements.push_back(e);
    s.reindex();
    return s;
}

bool containsKind(const VerifyResult& r, const char* kind) {
    for (const auto& ev : r.evidence)
        if (ev.kind == kind) return true;
    return false;
}

const Candidate* findCandidate(const std::vector<Candidate>& cs, int id) {
    for (const auto& c : cs)
        if (c.element.id == id) return &c;
    return nullptr;
}

}  // namespace

// ===========================================================================
// Text similarity
// ===========================================================================
PC_TEST(resolver, text_similarity_exact_normalized) {
    PC_CHECK_NEAR(Resolver::textSimilarity("保存", "保存"), 1.0, 1e-4);
    PC_CHECK_NEAR(Resolver::textSimilarity("ＳＡＶＥ", "save"), 1.0, 1e-4);
    PC_CHECK_NEAR(Resolver::textSimilarity("  Save   File  ", "save file"), 1.0, 1e-4);
}

PC_TEST(resolver, text_similarity_contains) {
    PC_CHECK_NEAR(Resolver::textSimilarity("保存", "保存按钮"), 0.85, 1e-4);
    PC_CHECK_NEAR(Resolver::textSimilarity("保存按钮", "保存"), 0.85, 1e-4);
    PC_CHECK_NEAR(Resolver::textSimilarity("save", "save as"), 0.85, 1e-4);
}

PC_TEST(resolver, text_similarity_typo) {
    const float sim = Resolver::textSimilarity("保村", "保存");
    PC_CHECK_NEAR(sim, 0.5, 0.02);
    PC_CHECK(sim < 0.85f);  // a typo must rank below an exact/contained hit
}

PC_TEST(resolver, text_similarity_english_tokens) {
    const float sim = Resolver::textSimilarity("save file", "save button");
    PC_CHECK(sim >= 0.6f);
    PC_CHECK(sim <= 0.8f);
    PC_CHECK(sim < 0.85f);
}

PC_TEST(resolver, text_similarity_unrelated) {
    PC_CHECK(Resolver::textSimilarity("保存", "取消") < 0.2f);
    PC_CHECK(Resolver::textSimilarity("", "保存") == 0.0f);
    PC_CHECK(Resolver::textSimilarity("保存", "") == 0.0f);
}

// ===========================================================================
// Ranking
// ===========================================================================
PC_TEST(resolver, rank_exact_button_first) {
    Resolver r;
    Snapshot s = makeSnapshot();
    auto cs = r.rank(s, "保存");
    PC_CHECK(!cs.empty());
    PC_CHECK(cs[0].element.text == "保存");
    PC_CHECK(cs[0].element.id == 0);
    PC_CHECK(cs[0].score > 0.7f);
    PC_CHECK(cs[0].element.score == cs[0].score);
    PC_CHECK(cs[0].boosts.size() == 10);
}

PC_TEST(resolver, exact_desktop_action_rejects_decoys_and_duplicates) {
    Resolver resolver;
    Snapshot s;
    GroundOptions options;
    options.exactUiaAction = true;
    options.maxResults = 1;
    const std::string label = "Example, app, open options";
    s.elements.push_back(makeElement(0, ElementSource::Uia, Role::ListItem,
        "ExampleSetup.exe, app, open options", 10, 10, 120, 30));
    s.elements.back().helpText = label;
    s.elements.push_back(makeElement(1, ElementSource::Ocr, Role::ListItem, label, 10, 44, 120, 30));
    PC_CHECK(!resolver.ground(s, label, options).found);
    s.elements.push_back(makeElement(2, ElementSource::Uia, Role::ListItem, label, 10, 80, 120, 30));
    auto ground = resolver.ground(s, label, options);
    PC_CHECK(ground.found);
    PC_CHECK(ground.best.element.id == 2);
    s.elements.push_back(makeElement(3, ElementSource::Uia, Role::ListItem, label, 10, 120, 120, 30));
    ground = resolver.ground(s, label, options);
    PC_CHECK(!ground.found);
    PC_CHECK(ground.candidates.size() == 2);
    s.elements.back().offscreen = true;
    PC_CHECK(resolver.ground(s, label, options).found);
}

PC_TEST(resolver, exact_desktop_edit_without_invoke) {
    Resolver resolver;
    Snapshot s;
    GroundOptions options;
    options.exactUiaAction = true;
    options.roleHint = Role::Edit;
    s.elements.push_back(makeElement(0, ElementSource::Uia, Role::Edit, "搜索", 10, 10, 120, 30));
    s.elements.back().caps = CapSetValue;
    PC_CHECK(!s.elements.back().clickable());
    s.elements.push_back(makeElement(1, ElementSource::Uia, Role::Button, "搜索", 10, 50, 120, 30));
    auto hit = resolver.ground(s, "搜索", options);
    PC_CHECK(hit.found);
    PC_CHECK(hit.best.element.id == 0);
    options.roleHint = Role::Unknown;
    PC_CHECK(!resolver.ground(s, "搜索", options).found);
    options.roleHint = Role::Edit;
    s.elements.front().enabled = false;
    PC_CHECK(!resolver.ground(s, "搜索", options).found);
}

PC_TEST(resolver, rank_role_inference_edit) {
    Resolver r;
    Snapshot s = makeSnapshot();
    auto cs = r.rank(s, "用户名输入框");
    PC_CHECK(!cs.empty());
    PC_CHECK(cs[0].element.role == Role::Edit);
    PC_CHECK(cs[0].element.id == 3);
    // The same text as passive Text must rank lower.
    for (size_t i = 1; i < cs.size(); i++) {
        if (cs[i].element.id == 9) PC_CHECK(cs[i].score < cs[0].score);
    }
}

PC_TEST(resolver, rank_want_text_input) {
    Resolver r;
    Snapshot s = makeSnapshot();
    GroundOptions opt;
    opt.wantTextInput = true;
    auto cs = r.rank(s, "用户名", opt);
    PC_CHECK(!cs.empty());
    PC_CHECK(cs[0].element.role == Role::Edit);
}

PC_TEST(resolver, rank_label_of_filled_edit) {
    // A classic Win32 EDIT keeps its caption in the neighbouring STATIC and, once it has any
    // text, no longer matches the label itself. The label used to outrank the field, so the
    // click landed on the label and the keystrokes went to whatever held focus.
    Resolver r;
    Snapshot s = makeEmptySnapshot(500, 300);
    s.elements.push_back(makeElement(0, ElementSource::Uia, Role::Text, "用户名", 20, 60, 80, 22));
    auto edit = makeElement(1, ElementSource::Uia, Role::Edit, "", 118, 60, 320, 28);
    edit.value = "alice";
    edit.helpText = "用户名";
    edit.caps = CapSetValue;
    s.elements.push_back(edit);
    GroundOptions opt;
    opt.wantTextInput = true;
    auto cs = r.rank(s, "用户名", opt);
    PC_CHECK(!cs.empty());
    PC_CHECK(cs[0].element.id == 1);
    auto ground = r.ground(s, "用户名", opt);
    PC_CHECK(ground.found);
    PC_CHECK(ground.best.element.id == 1);
}

PC_TEST(resolver, rank_wide_edit_beats_label) {
    // Same pairing, but the field is very wide (aspect >= 5): it must still win.
    Resolver r;
    Snapshot s = makeEmptySnapshot(900, 400);
    s.elements.push_back(makeElement(0, ElementSource::Uia, Role::Text, "密码", 24, 104, 80, 22));
    auto edit = makeElement(1, ElementSource::Uia, Role::Edit, "", 118, 102, 700, 28);
    edit.helpText = "密码";
    edit.caps = CapSetValue;
    s.elements.push_back(edit);
    GroundOptions opt;
    opt.wantTextInput = true;
    auto cs = r.rank(s, "密码", opt);
    PC_CHECK(!cs.empty());
    PC_CHECK(cs[0].element.id == 1);
}


PC_TEST(resolver, skips_disabled_and_offscreen) {
    // A greyed-out twin and an off-screen twin must never out-rank the one that can be clicked.
    Resolver r;
    Snapshot s = makeEmptySnapshot(900, 400);
    auto disabled = makeElement(0, ElementSource::Uia, Role::Button, "保存", 118, 152, 110, 36);
    disabled.enabled = false;
    disabled.caps = CapInvoke;
    s.elements.push_back(disabled);
    auto offscreen = makeElement(1, ElementSource::Uia, Role::Button, "保存", -1400, 152, 110, 36);
    offscreen.offscreen = true;
    offscreen.caps = CapInvoke;
    s.elements.push_back(offscreen);
    auto live = makeElement(2, ElementSource::Uia, Role::Button, "保存", 358, 152, 110, 36);
    live.caps = CapInvoke;
    s.elements.push_back(live);
    GroundOptions opt;
    auto cs = r.rank(s, "保存", opt);
    PC_CHECK(!cs.empty());
    PC_CHECK(cs[0].element.id == 2);
    for (const auto& c : cs) PC_CHECK(c.element.id != 0 && c.element.id != 1);
}

PC_TEST(resolver, rank_ocr_candidates) {
    Resolver r;
    Snapshot s = makeSnapshot();
    auto cs = r.rank(s, "保存成功");
    PC_CHECK(!cs.empty());
    bool sawOcr = false;
    for (const auto& c : cs) {
        if (c.element.source == ElementSource::Ocr) {
            sawOcr = true;
            PC_CHECK(c.element.id >= (int)s.elements.size());
            PC_CHECK(c.element.text == "保存成功");
        }
    }
    PC_CHECK(sawOcr);
}

PC_TEST(resolver, rank_roi_filter) {
    Resolver r;
    Snapshot s = makeSnapshot();
    GroundOptions opt;
    opt.roi = RectI(0, 0, 205, 120);
    auto cs = r.rank(s, "保存", opt);
    PC_CHECK(!cs.empty());
    for (const auto& c : cs) {
        PC_CHECK(!c.element.bounds.intersect(opt.roi).empty());
        PC_CHECK(c.element.bounds.x < 205);
    }
}

PC_TEST(resolver, rank_max_results) {
    Resolver r;
    Snapshot s = makeSnapshot();
    GroundOptions opt;
    opt.maxResults = 3;
    auto cs = r.rank(s, "确定", opt);
    PC_CHECK(cs.size() <= 3);
    PC_CHECK(!cs.empty());
}

PC_TEST(resolver, rank_smaller_area_tiebreak) {
    Resolver r;
    Snapshot s = makeEmptySnapshot(500, 300);
    s.elements.push_back(makeElement(0, ElementSource::Uia, Role::Button, "复制", 20, 20, 40, 30));
    s.elements.push_back(makeElement(1, ElementSource::Uia, Role::Button, "复制", 200, 20, 80, 40));
    s.reindex();
    auto cs = r.rank(s, "复制");
    PC_CHECK(cs.size() >= 2);
    PC_CHECK(cs[0].score >= cs[1].score);
    PC_CHECK(cs[0].element.bounds.area() <= cs[1].element.bounds.area());
}

PC_TEST(resolver, rank_near_point) {
    Resolver r;
    Snapshot s = makeSnapshot();
    GroundOptions opt;
    opt.nearPoint = PointI(340, 278);  // next to the second 确定 button
    auto cs = r.rank(s, "确定", opt);
    PC_CHECK(!cs.empty());
    PC_CHECK(cs[0].element.id == 11);
}

PC_TEST(resolver, boosts_and_reason) {
    Resolver r;
    Snapshot s = makeSnapshot();
    auto cs = r.rank(s, "保存按钮");
    PC_CHECK(!cs.empty());
    PC_CHECK(cs[0].boosts.size() == 10);
    bool hasText = false, hasProduct = false;
    for (const auto& b : cs[0].boosts) {
        if (b.rfind("text=", 0) == 0) {
            hasText = true;
            PC_CHECK(b.find('*') != std::string::npos);
            PC_CHECK(b.find('=') != std::string::npos);
        }
        if (b.find('*') != std::string::npos && b.find('=') != std::string::npos) hasProduct = true;
    }
    PC_CHECK(hasText);
    PC_CHECK(hasProduct);
    PC_CHECK(!cs[0].reason.empty());
    printf("DEBUG top=#%d '%s' reason=%s\n", cs[0].element.id, cs[0].element.text.c_str(),
           cs[0].reason.c_str());
    PC_CHECK(cs[0].reason.find("保存") != std::string::npos);
}

PC_TEST(resolver, merge_duplicates_ocr) {
    std::vector<Candidate> cs;
    Candidate uia;
    uia.element = makeElement(0, ElementSource::Uia, Role::Button, "保存", 10, 10, 100, 30);
    uia.score = 0.80f;
    Candidate ocr;
    ocr.element = makeElement(1, ElementSource::Ocr, Role::Text, "保存", 12, 11, 98, 29);
    ocr.score = 0.90f;
    Candidate other;
    other.element = makeElement(2, ElementSource::Ocr, Role::Text, "取消", 300, 10, 80, 30);
    other.score = 0.50f;
    cs.push_back(ocr);
    cs.push_back(other);
    cs.push_back(uia);

    Resolver::mergeDuplicates(cs);
    PC_CHECK(cs.size() == 2);
    const Candidate* keeper = findCandidate(cs, 0);
    PC_CHECK(keeper != nullptr);
    if (keeper) {
        PC_CHECK_NEAR(keeper->score, 0.82, 1e-4);
        PC_CHECK(keeper->element.source == ElementSource::Uia);
    }
    PC_CHECK(findCandidate(cs, 1) == nullptr);
    PC_CHECK(findCandidate(cs, 2) != nullptr);
}

PC_TEST(resolver, ground_found_explanation) {
    Resolver r;
    Snapshot s = makeSnapshot();
    GroundResult g = r.ground(s, "保存");
    PC_CHECK(g.found);
    PC_CHECK(g.best.element.id == 0);
    PC_CHECK(g.confidence > 0.5f);
    PC_CHECK(g.confidence <= 1.0f);
    PC_CHECK(!g.explanation.empty());
    PC_CHECK(g.explanation.find("第二名") != std::string::npos);
}

PC_TEST(resolver, ground_ambiguous) {
    Resolver r;
    Snapshot s = makeSnapshot();
    Element dup = makeElement(12, ElementSource::Uia, Role::Button, "保存", 20, 20, 80, 30);
    s.elements.push_back(dup);
    s.reindex();
    GroundResult g = r.ground(s, "保存");
    PC_CHECK(!g.candidates.empty());
    PC_CHECK(g.candidates.size() >= 2);
    PC_CHECK_NEAR(g.candidates[0].score, g.candidates[1].score, 1e-4);
    PC_CHECK(!g.found);
    PC_CHECK(g.explanation.find("第二名") != std::string::npos);
}

// ===========================================================================
// Verifier: pixel / element / window / text
// ===========================================================================
PC_TEST(verifier, pixel_change) {
    Verifier v;
    Snapshot before = makeEmptySnapshot();
    Snapshot after = before;
    after.frame = solidImage(120, 80, 192);
    ActionExpectation exp;  // expectAnyChange defaults to true
    VerifyResult r = v.verify(before, after, exp);
    PC_CHECK(r.status == VerifyStatus::Changed);
    PC_CHECK(r.ok());
    PC_CHECK(containsKind(r, "pixels"));
    PC_CHECK(!r.changedRegions.empty());
    PC_CHECK(r.changedRegions.size() <= 8);
    PC_CHECK(!r.summary.empty());
}

PC_TEST(verifier, no_change) {
    Verifier v;
    Snapshot before = makeEditSnapshot("alice");
    Snapshot after = before;
    VerifyResult r = v.verify(before, after, ActionExpectation{});
    PC_CHECK(r.status == VerifyStatus::NoChange);
    PC_CHECK(!r.ok());
    PC_CHECK(r.changedRegions.empty());
}

PC_TEST(verifier, window_title_change_named) {
    // Live trial regression: a click that only bumped the window title (counter in the
    // caption) was reported as "像素 0.00%，0 个变化区域，窗口变化（无明确预期）", which
    // reads as a contradiction and sent the model into a re-verification loop.
    Verifier v;
    Snapshot before = makeEmptySnapshot();
    Snapshot after = before;
    before.foregroundTitle = "Paperclip UITarget - events: 9";
    before.foregroundProcess = "paperclip_uitarget.exe";
    after.foregroundTitle = "Paperclip UITarget - events: 12";
    after.foregroundProcess = "paperclip_uitarget.exe";
    VerifyResult r = v.verify(before, after, ActionExpectation{});
    PC_CHECK(r.status == VerifyStatus::Changed);
    PC_CHECK(r.summary.find("窗口标题") != std::string::npos);
    PC_CHECK(r.summary.find("events: 12") != std::string::npos);
    PC_CHECK(r.summary.find("像素无变化") != std::string::npos);
}

PC_TEST(verifier, password_value_not_compared) {
    // Live trial 3: the agent filled 密码 correctly, read back "" from the masked edit
    // and typed it again. A password element must never be judged by its value.
    Verifier v;
    Snapshot before = makeEditSnapshot("");
    Snapshot after = makeEditSnapshot("");
    before.elements[0].password = true;
    after.elements[0].password = true;
    ActionExpectation exp;
    exp.targetElementId = 0;
    exp.expectValueChange = true;
    exp.expectAnyChange = false;
    VerifyResult r = v.verify(before, after, exp);
    PC_CHECK(r.status == VerifyStatus::Success);
    PC_CHECK(r.summary.find("密码框") != std::string::npos);
    PC_CHECK(r.summary.find("value '") == std::string::npos);

    Snapshot shiftedBefore = makeEditSnapshot("abc");
    Snapshot shiftedAfter = makeEditSnapshot("xyz");
    shiftedBefore.elements[0].password = true;
    shiftedAfter.elements[0].password = true;
    PC_CHECK(!Verifier::elementChanged(shiftedBefore.elements[0], shiftedAfter.elements[0]));
}

PC_TEST(verifier, element_value_success) {
    Verifier v;
    Snapshot before = makeEditSnapshot("alice");
    Snapshot after = makeEditSnapshot("bob");
    ActionExpectation exp;
    exp.targetElementId = 0;
    exp.expectValueChange = true;
    exp.expectAnyChange = false;
    VerifyResult r = v.verify(before, after, exp);
    PC_CHECK(r.status == VerifyStatus::Success);
    PC_CHECK(r.ok());
    PC_CHECK(containsKind(r, "element-state"));
}

PC_TEST(verifier, element_value_failed) {
    Verifier v;
    Snapshot before = makeEditSnapshot("alice");
    Snapshot after = before;
    ActionExpectation exp;
    exp.targetElementId = 0;
    exp.expectValueChange = true;
    VerifyResult r = v.verify(before, after, exp);
    PC_CHECK(r.status == VerifyStatus::Failed);
    PC_CHECK(!r.ok());
    PC_CHECK(!r.summary.empty());
}

PC_TEST(verifier, toggle_success) {
    Verifier v;
    Snapshot before = makeEditSnapshot("");
    Snapshot after = before;
    before.elements[0].role = Role::Checkbox;
    before.elements[0].checked = false;
    after.elements[0].role = Role::Checkbox;
    after.elements[0].checked = true;
    ActionExpectation exp;
    exp.targetElementId = 0;
    exp.expectToggle = true;
    VerifyResult r = v.verify(before, after, exp);
    PC_CHECK(r.status == VerifyStatus::Success);
}

PC_TEST(verifier, text_expectation) {
    Verifier v;
    Snapshot before = makeEmptySnapshot();
    Snapshot after = before;
    OcrLine line;
    line.bounds = RectI(10, 10, 100, 20);
    line.text = "保存成功";
    after.ocrLines.push_back(line);
    ActionExpectation exp;
    exp.expectedTextContains = "保存成功";
    VerifyResult r = v.verify(before, after, exp);
    PC_CHECK(r.status == VerifyStatus::Success);
    PC_CHECK(containsKind(r, "text"));
}

PC_TEST(verifier, window_change) {
    Verifier v;
    Snapshot before = makeEmptySnapshot();
    Snapshot after = before;
    after.foregroundTitle = "另一个窗口";
    after.foregroundProcess = "other.exe";
    ActionExpectation exp;
    exp.expectWindowChange = true;
    VerifyResult r = v.verify(before, after, exp);
    PC_CHECK(r.status == VerifyStatus::Success);
    PC_CHECK(containsKind(r, "window"));
}

PC_TEST(verifier, element_gone) {
    Verifier v;
    Snapshot before = makeEditSnapshot("alice");
    Snapshot after = before;
    after.elements.clear();
    ActionExpectation exp;
    exp.targetElementId = 0;
    exp.expectElementGone = true;
    VerifyResult r = v.verify(before, after, exp);
    PC_CHECK(r.status == VerifyStatus::Success);
    PC_CHECK(containsKind(r, "element-state"));
}

PC_TEST(verifier, element_gone_failed) {
    Verifier v;
    Snapshot before = makeEditSnapshot("alice");
    Snapshot after = before;
    ActionExpectation exp;
    exp.targetElementId = 0;
    exp.expectElementGone = true;
    VerifyResult r = v.verify(before, after, exp);
    PC_CHECK(r.status == VerifyStatus::Failed);
}

PC_TEST(verifier, element_changed_rules) {
    Element a = makeElement(0, ElementSource::Uia, Role::Button, "保存", 10, 10, 100, 30, "btn");
    Element b = a;
    b.bounds.x += 2;
    b.bounds.y += 2;
    PC_CHECK(!Verifier::elementChanged(a, b));
    b.bounds.x += 1;  // total 3px jitter -> changed
    PC_CHECK(Verifier::elementChanged(a, b));
    Element c = a;
    c.value = "new";
    PC_CHECK(Verifier::elementChanged(a, c));
    Element d = a;
    d.checked = true;
    PC_CHECK(Verifier::elementChanged(a, d));
    Element e = a;
    e.enabled = false;
    PC_CHECK(Verifier::elementChanged(a, e));
}

PC_TEST(verifier, match_element_id_and_iou) {
    Snapshot after = makeEditSnapshot("alice");
    Element reference = makeElement(0, ElementSource::Uia, Role::Button, "完全不同", 10, 10, 120, 24, "editUser");
    const Element* byId = Verifier::matchElement(after, reference);
    PC_CHECK(byId != nullptr);
    if (byId) PC_CHECK(byId->automationId == "editUser");

    Snapshot geo = makeEmptySnapshot();
    Element target = makeElement(0, ElementSource::Uia, Role::Unknown, "", 20, 20, 60, 30);
    geo.elements.push_back(target);
    geo.reindex();
    Element ref;
    ref.bounds = RectI(22, 22, 60, 30);  // IoU high, no id/text
    const Element* byIou = Verifier::matchElement(geo, ref);
    PC_CHECK(byIou != nullptr);
    PC_CHECK(byIou == &geo.elements[0]);
}

PC_TEST(verifier, changed_regions_cap) {
    Snapshot before = makeEmptySnapshot(400, 300);
    Snapshot after = before;
    after.frame = solidImage(400, 300, 64);
    for (int i = 0; i < 10; i++) {
        const int x = (i % 5) * 70;
        const int y = (i / 5) * 100;
        fillRect(after.frame, RectI(x, y, 8, 8), 255);
    }
    auto regions = Verifier::changedRegions(before, after, 24);
    PC_CHECK(regions.size() == 8);  // capped at 8
    // A single changed block yields exactly one region.
    Snapshot one = before;
    one.frame = solidImage(400, 300, 64);
    fillRect(one.frame, RectI(30, 30, 8, 8), 255);
    auto regionsOne = Verifier::changedRegions(before, one, 24);
    PC_CHECK(regionsOne.size() == 1);
}

PC_TEST(verifier, status_names) {
    PC_CHECK_STR_EQ(verifyStatusName(VerifyStatus::Success), "success");
    PC_CHECK_STR_EQ(verifyStatusName(VerifyStatus::Failed), "failed");
    PC_CHECK_STR_EQ(verifyStatusName(VerifyStatus::Changed), "changed");
    PC_CHECK_STR_EQ(verifyStatusName(VerifyStatus::NoChange), "nochange");
    PC_CHECK(verifyStatusName(VerifyStatus::Unknown) != nullptr);
}
