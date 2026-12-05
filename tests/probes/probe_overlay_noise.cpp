// paperclip/tests/probes/probe_overlay_noise.cpp
//
// Regression probe for the "乱框" (stray rectangles) complaint: the vision overlay used to draw
// every CV contour candidate, which floods the canvas with hundreds of meaningless boxes on a real
// desktop. This probe feeds a synthetic Snapshot full of CV noise into pc::qtstudio::VisionPanel,
// repaints it offscreen, and asserts on the boxes the overlay actually painted (counters exposed by
// drawnUiaBoxes()/drawnCvBoxes()).
//
// Build: cmake --build build-polish --target probe_overlay_noise
// Run:   QT_QPA_PLATFORM=offscreen probe_overlay_noise

#include <QApplication>
#include <QPixmap>

#include <cstdio>
#include <string>

#include "paperclip/vision/image.h"
#include "qt_studio/vision_panel.h"

namespace {

int g_failures = 0;
int g_checks = 0;

void check(bool ok, const std::string& what, const std::string& detail = std::string()) {
    ++g_checks;
    if (ok) {
        std::printf("  [ok  ] %-42s %s\n", what.c_str(), detail.c_str());
        return;
    }
    ++g_failures;
    std::printf("  [FAIL] %-42s %s\n", what.c_str(), detail.c_str());
}

pc::Element makeElement(int id, pc::ElementSource source, pc::Role role, pc::RectI bounds,
                        const std::string& text = std::string()) {
    pc::Element element;
    element.id = id;
    element.source = source;
    element.role = role;
    element.bounds = bounds;
    element.screenBounds = pc::RectI(bounds.x + 120, bounds.y + 90, bounds.w, bounds.h);
    element.text = text;
    return element;
}

// One realistic-but-noisy CV pass: tiny specks, pieces of real controls, huge page-sized blobs and a
// handful of plausible standalone boxes.
struct NoisePlan {
    int tiny = 400;
    int insideControls = 100;
    int huge = 60;
    int plausible = 40;
};

}  // namespace

int main(int argc, char** argv) {
    qputenv("QT_QPA_PLATFORM", "offscreen");
    QApplication app(argc, argv);

    pc::Snapshot snapshot;
    snapshot.frame = pc::Image::create(1280, 800, pc::PixelFormat::BGRA8);
    snapshot.screenOrigin = pc::RectI(0, 0, 1280, 800);
    snapshot.screenW = 1280;
    snapshot.screenH = 800;
    snapshot.screenSeq = 7;
    snapshot.foregroundTitle = "Paperclip overlay noise fixture";

    int nextId = 0;
    snapshot.elements.push_back(
        makeElement(nextId++, pc::ElementSource::Uia, pc::Role::Window, pc::RectI(40, 30, 1200, 700), "样例窗口"));

    // Twelve real controls, laid out on a grid. CV noise will duplicate some of them.
    std::vector<pc::RectI> controlRects;
    for (int row = 0; row < 3; ++row) {
        for (int col = 0; col < 4; ++col) {
            const pc::RectI rect(120 + col * 260, 140 + row * 120, 200, 44);
            controlRects.push_back(rect);
            snapshot.elements.push_back(makeElement(nextId++, pc::ElementSource::Uia,
                                                    row == 2 ? pc::Role::Edit : pc::Role::Button, rect,
                                                    "控件" + std::to_string(row * 4 + col + 1)));
        }
    }

    const NoisePlan plan;

    // 1. Tiny specks: edges, text fragments, icon pixels.
    for (int i = 0; i < plan.tiny; ++i) {
        const int w = 6 + (i * 7) % 9;
        const int h = 5 + (i * 5) % 7;
        snapshot.elements.push_back(
            makeElement(nextId++, pc::ElementSource::Cv, pc::Role::Unknown, pc::RectI(70 + (i * 37) % 1100, 60 + (i * 53) % 680, w, h)));
    }

    // 2. Duplicates of real controls: UIA already describes these, so CV must not draw them again.
    for (int i = 0; i < plan.insideControls; ++i) {
        const pc::RectI& owner = controlRects[static_cast<size_t>(i) % controlRects.size()];
        const pc::RectI inner(owner.x + 4 + (i % 5) * 3, owner.y + 4 + (i % 3) * 4, owner.w / 3, owner.h / 3);
        snapshot.elements.push_back(makeElement(nextId++, pc::ElementSource::Cv, pc::Role::Unknown, inner));
    }

    // 3. Page-sized blobs (panels, images, backgrounds).
    for (int i = 0; i < plan.huge; ++i) {
        snapshot.elements.push_back(makeElement(nextId++, pc::ElementSource::Cv, pc::Role::Unknown,
                                                pc::RectI(0, 0, 900 + (i % 7) * 40, 500 + (i % 5) * 50)));
    }

    // 4. Plausible standalone candidates in empty space: these ARE worth showing.
    std::vector<pc::RectI> plausibleRects;
    for (int i = 0; i < plan.plausible; ++i) {
        const pc::RectI rect(100 + (i % 10) * 115, 640 + (i / 10) * 44, 72, 26);
        plausibleRects.push_back(rect);
        snapshot.elements.push_back(makeElement(nextId++, pc::ElementSource::Cv, pc::Role::Unknown, rect));
    }

    pc::qtstudio::VisionPanel panel;
    panel.resize(1000, 760);
    panel.setPreviewSnapshot(snapshot);
    panel.show();
    QApplication::processEvents();

    // --- default state: CV is a hint layer, so it must not be on just because UIA is on ---------
    panel.grab();
    QApplication::processEvents();
    panel.grab();
    check(panel.overlayUia(), "uia overlay on by default", "");
    check(!panel.overlayCv(), "cv overlay off by default", "");
    check(panel.drawnUiaBoxes() == static_cast<int>(snapshot.elements.size()) - plan.tiny - plan.insideControls - plan.huge - plan.plausible,
          "default view draws every UIA box", "uia=" + std::to_string(panel.drawnUiaBoxes()));
    check(panel.drawnCvBoxes() == 0, "default view draws no cv box", "cv=" + std::to_string(panel.drawnCvBoxes()));

    // --- CV explicitly enabled: noise filtered, plausible candidates kept, hard cap honoured ----
    panel.setOverlays(true, true, true, true, true, true);
    QApplication::processEvents();
    panel.grab();
    check(panel.drawnCvBoxes() == plan.plausible,
          "cv layer keeps only plausible candidates", "cv=" + std::to_string(panel.drawnCvBoxes()) + " want=" + std::to_string(plan.plausible));
    check(panel.drawnCvBoxes() <= 150, "cv layer stays under its cap", "cv=" + std::to_string(panel.drawnCvBoxes()));
    check(panel.drawnUiaBoxes() == static_cast<int>(snapshot.elements.size()) - plan.tiny - plan.insideControls - plan.huge - plan.plausible,
          "uia boxes unaffected by cv filtering", "uia=" + std::to_string(panel.drawnUiaBoxes()));

    // --- huge CV blobs must never be drawn even when CV is on ----------------------------------
    bool hugeDrawn = false;
    for (const pc::Element& element : snapshot.elements) {
        if (element.source != pc::ElementSource::Cv) continue;
        if (element.bounds.area() <= 1280 * 800 / 3) continue;
        hugeDrawn = true;
        break;
    }
    check(hugeDrawn && panel.drawnCvBoxes() == plan.plausible, "page-sized cv blobs suppressed",
          "huge candidates present=" + std::string(hugeDrawn ? "1" : "0"));

    // --- UIA-only view (cv off again) still shows the controls for normal work -----------------
    panel.setOverlays(true, false, true, true, true, true);
    QApplication::processEvents();
    panel.grab();
    check(panel.drawnCvBoxes() == 0 && panel.drawnUiaBoxes() > 0, "uia-only view restored", "");

    std::printf("probe_overlay_noise: %d checks, %d failed\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
