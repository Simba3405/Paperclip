// paperclip/include/paperclip/vision/elements.h
// Unified UI element model. UIA elements, OCR words, CV rectangles and learned
// memory entries are all normalized into this struct so the resolver, verifier
// and agent tools work against one representation.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "paperclip/vision/image.h"

namespace pc {

enum class ElementSource : uint8_t {
    Unknown = 0,
    Uia = 1,        // Windows UI Automation (authoritative)
    Win32 = 2,      // EnumChildWindows / window hierarchy
    Ocr = 3,        // recognized text line
    Cv = 4,         // pixel/geometry derived
    Memory = 5,     // learned from previous successful interactions
};

const char* elementSourceName(ElementSource s);

enum class Role : uint8_t {
    Unknown = 0,
    Window, Dialog, Pane, Group, Toolbar, StatusBar, MenuBar, Menu, MenuItem,
    Tab, TabItem, List, ListItem, TreeItem, Table, Cell, Header,
    Button, ToggleButton, SplitButton, Link,
    Edit, ComboBox, Checkbox, Radio, Slider, ScrollBar, ProgressBar, Spinner,
    Text, Label, Heading, Icon, Image, Canvas, Document, Tooltip, Other,
};

const char* roleName(Role r);
Role roleFromUia(int uiaControlTypeId);

// Capabilities (bit flags). UIA exposes real patterns; CV/OCR elements stay 0.
enum Cap : uint32_t {
    CapNone = 0,
    CapInvoke = 1u << 0,        // can be clicked/invoked programmatically
    CapSetValue = 1u << 1,      // value/text can be set
    CapText = 1u << 2,          // exposes text content
    CapToggle = 1u << 3,        // checkbox/switch state
    CapSelect = 1u << 4,        // selectable list/tab item
    CapExpand = 1u << 5,        // menu/combo expansion
    CapScroll = 1u << 6,        // scrollable container
    CapFocus = 1u << 7,         // can receive keyboard focus
    CapRange = 1u << 8,         // has numeric range (slider/progress)
};

struct Element {
    int id = -1;                       // unique within a Snapshot
    ElementSource source = ElementSource::Unknown;
    Role role = Role::Unknown;
    RectI bounds;                      // image coordinates of the snapshot frame
    RectI screenBounds;                // desktop coordinates (bounds + origin)

    std::string text;                  // visible/accessible label
    std::string value;                 // current value (edit/label)
    std::string automationId;          // stable id for replay
    std::string className;
    std::string helpText;

    int parent = -1;
    int depth = 0;
    bool enabled = true;
    bool visible = true;
    bool focused = false;
    bool selected = false;
    bool checked = false;
    bool offscreen = false;
    bool password = false;             // UIA IsPassword: value never readable back
    int pid = 0;                       // owning process id (0 = unknown): injected input
                                       // must land in a window of THIS process, otherwise
                                       // an overlapping app would swallow the click
    uint32_t caps = CapNone;

    float sourceConfidence = 1.0f;     // how much to trust the detector
    uint64_t appearanceHash = 0;       // dHash of the cropped region (memory/templates)
    std::string context;               // e.g. "Chrome - 设置" window title or app hint

    // Filled by the resolver for a given query.
    float score = 0.0f;

    bool clickable() const {
        switch (role) {
            case Role::Button: case Role::ToggleButton: case Role::SplitButton:
            case Role::Link: case Role::MenuItem: case Role::ListItem: case Role::TabItem:
            case Role::Checkbox: case Role::Radio: case Role::TreeItem: case Role::Cell:
            case Role::Icon:
                return true;
            default:
                return (caps & (CapInvoke | CapSelect | CapToggle | CapExpand)) != 0;
        }
    }
    bool textInput() const {
        return role == Role::Edit || role == Role::ComboBox || (caps & CapSetValue) != 0;
    }
    std::string describe() const;      // one-line human readable form
};

// A plain-text line produced by OCR (kept next to elements for tooling).
struct OcrWord {
    RectI bounds;
    std::string text;
    float confidence = 1.0f;
};

struct OcrLine {
    RectI bounds;
    std::string text;
    std::vector<OcrWord> words;
    float confidence = 1.0f;
    // Convert to an Element for uniform handling by the resolver.
    Element toElement(int id) const;
};

// Everything perceived at one instant.
struct Snapshot {
    Image frame;
    RectI screenOrigin;           // desktop coordinate of frame(0,0)
    int screenW = 0;
    int screenH = 0;

    std::vector<Element> elements;
    std::vector<OcrLine> ocrLines;

    PointI cursor;
    bool cursorVisible = false;
    uint64_t screenSeq = 0;
    double timestampMs = 0;

    std::string foregroundTitle;  // window title
    std::string foregroundClass;
    std::string foregroundProcess;
    RectI foregroundWindow;

    // Per-phase timings in ms (for Studio/debugging).
    double captureMs = 0;
    double uiaMs = 0;
    double cvMs = 0;
    double ocrMs = 0;
    double totalMs = 0;

    const Element* element(int id) const;
    const Element* elementAtScreen(const PointI& screenPoint) const;
    std::vector<const Element*> elementsByRole(Role role) const;
    std::string summary() const;
    void reindex();               // recalc screenBounds from screenOrigin
};

}  // namespace pc
