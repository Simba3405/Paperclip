// paperclip/src/vision/elements.cpp
// Unified UI element model: enum names, UIA control-type mapping and snapshot
// helpers. Kept dependency-free so every module (and every test) can use it.
#include "paperclip/vision/elements.h"

#include <algorithm>
#include <cstdio>

namespace pc {

const char* elementSourceName(ElementSource s) {
    switch (s) {
        case ElementSource::Uia: return "uia";
        case ElementSource::Win32: return "win32";
        case ElementSource::Ocr: return "ocr";
        case ElementSource::Cv: return "cv";
        case ElementSource::Memory: return "memory";
        case ElementSource::Unknown: break;
    }
    return "unknown";
}

const char* roleName(Role r) {
    switch (r) {
        case Role::Window: return "window";
        case Role::Dialog: return "dialog";
        case Role::Pane: return "pane";
        case Role::Group: return "group";
        case Role::Toolbar: return "toolbar";
        case Role::StatusBar: return "statusbar";
        case Role::MenuBar: return "menubar";
        case Role::Menu: return "menu";
        case Role::MenuItem: return "menuitem";
        case Role::Tab: return "tab";
        case Role::TabItem: return "tabitem";
        case Role::List: return "list";
        case Role::ListItem: return "listitem";
        case Role::TreeItem: return "treeitem";
        case Role::Table: return "table";
        case Role::Cell: return "cell";
        case Role::Header: return "header";
        case Role::Button: return "button";
        case Role::ToggleButton: return "togglebutton";
        case Role::SplitButton: return "splitbutton";
        case Role::Link: return "link";
        case Role::Edit: return "edit";
        case Role::ComboBox: return "combobox";
        case Role::Checkbox: return "checkbox";
        case Role::Radio: return "radio";
        case Role::Slider: return "slider";
        case Role::ScrollBar: return "scrollbar";
        case Role::ProgressBar: return "progressbar";
        case Role::Spinner: return "spinner";
        case Role::Text: return "text";
        case Role::Label: return "label";
        case Role::Heading: return "heading";
        case Role::Icon: return "icon";
        case Role::Image: return "image";
        case Role::Canvas: return "canvas";
        case Role::Document: return "document";
        case Role::Tooltip: return "tooltip";
        case Role::Other: return "other";
        case Role::Unknown: break;
    }
    return "unknown";
}

// UIA ControlType ids (UIA_ControlTypePropertyId values). Kept numeric so this
// file does not need the UIAutomation headers.
Role roleFromUia(int uiaControlTypeId) {
    switch (uiaControlTypeId) {
        case 50000: return Role::Button;
        case 50001: return Role::Other;         // Calendar
        case 50002: return Role::Checkbox;
        case 50003: return Role::ComboBox;
        case 50004: return Role::Edit;
        case 50005: return Role::Link;
        case 50006: return Role::Image;
        case 50007: return Role::ListItem;
        case 50008: return Role::List;
        case 50009: return Role::Menu;
        case 50010: return Role::MenuBar;
        case 50011: return Role::MenuItem;
        case 50012: return Role::ProgressBar;
        case 50013: return Role::Radio;
        case 50014: return Role::ScrollBar;
        case 50015: return Role::Slider;
        case 50016: return Role::Spinner;
        case 50017: return Role::StatusBar;
        case 50018: return Role::Tab;
        case 50019: return Role::TabItem;
        case 50020: return Role::Text;
        case 50021: return Role::Toolbar;
        case 50022: return Role::Tooltip;
        case 50023: return Role::List;          // Tree
        case 50024: return Role::TreeItem;
        case 50025: return Role::Other;         // Custom
        case 50026: return Role::Group;
        case 50027: return Role::Other;         // Thumb
        case 50028: return Role::Table;
        case 50029: return Role::Cell;
        case 50030: return Role::Document;
        case 50031: return Role::SplitButton;
        case 50032: return Role::Window;
        case 50033: return Role::Pane;
        case 50034: return Role::Header;
        case 50035: return Role::Header;
        case 50036: return Role::Table;
        case 50037: return Role::Header;        // TitleBar
        case 50038: return Role::Other;         // Separator
        case 50039: return Role::Group;         // SemanticZoom
        case 50040: return Role::Toolbar;       // AppBar
        default: break;
    }
    return Role::Unknown;
}

std::string Element::describe() const {
    char buf[512];
    const char* textOrDash = text.empty() ? "-" : text.c_str();
    snprintf(buf, sizeof(buf), "#%d %s/%s \"%s\" %s caps=0x%x%s%s%s", id, elementSourceName(source),
             roleName(role), textOrDash, screenBounds.toString().c_str(), caps,
             enabled ? "" : " DISABLED", focused ? " FOCUSED" : "", selected ? " SELECTED" : "");
    return buf;
}

Element OcrLine::toElement(int id) const {
    Element e;
    e.id = id;
    e.source = ElementSource::Ocr;
    e.role = Role::Text;
    e.bounds = bounds;
    e.text = text;
    e.caps = CapNone;  // OCR text is not directly actionable
    e.sourceConfidence = confidence;
    e.visible = true;
    e.context = "ocr";
    return e;
}

const Element* Snapshot::element(int id) const {
    for (auto& e : elements)
        if (e.id == id) return &e;
    return nullptr;
}

const Element* Snapshot::elementAtScreen(const PointI& screenPoint) const {
    // Smallest element containing the point wins (most specific hit).
    const Element* best = nullptr;
    for (auto& e : elements) {
        if (!e.screenBounds.contains(screenPoint)) continue;
        if (!best || e.screenBounds.area() < best->screenBounds.area()) best = &e;
    }
    return best;
}

std::vector<const Element*> Snapshot::elementsByRole(Role role) const {
    std::vector<const Element*> out;
    for (auto& e : elements)
        if (e.role == role) out.push_back(&e);
    return out;
}

std::string Snapshot::summary() const {
    char buf[512];
    snprintf(buf, sizeof(buf),
             "snapshot#%llu %dx%d elements=%zu ocr=%zu fg=\"%s\" (%s) t=%.1fms "
             "[cap %.1f uia %.1f cv %.1f ocr %.1f]",
             (unsigned long long)screenSeq, frame.width(), frame.height(), elements.size(),
             ocrLines.size(), foregroundTitle.c_str(), foregroundProcess.c_str(), totalMs,
             captureMs, uiaMs, cvMs, ocrMs);
    return buf;
}

void Snapshot::reindex() {
    for (size_t i = 0; i < elements.size(); i++) {
        Element& e = elements[i];
        e.id = (int)i;
        e.screenBounds = RectI(e.bounds.x + screenOrigin.x, e.bounds.y + screenOrigin.y,
                               e.bounds.w, e.bounds.h);
    }
}

}  // namespace pc
