// paperclip/include/paperclip/vision/verifier.h
// Closes the action loop: after a click/type, decide from local evidence whether
// it actually worked (element state change, region pixels changed, window changed).
#pragma once

#include <string>
#include <vector>

#include "paperclip/vision/elements.h"

namespace pc {

enum class VerifyStatus : int {
    Unknown = 0,
    NoChange = 1,     // nothing observable happened (likely missed)
    Changed = 2,      // pixels changed but expectation unclear
    Success = 3,      // expected change observed
    Failed = 4,       // expected change explicitly contradicted
    Ambiguous = 5,    // mixed signals
};

const char* verifyStatusName(VerifyStatus status);

struct ChangeEvidence {
    std::string kind;        // "pixels" | "element-state" | "window" | "focus" | "text"
    std::string detail;
    RectI region;
    double magnitude = 0;    // normalized 0..1
};

struct VerifyResult {
    VerifyStatus status = VerifyStatus::Unknown;
    std::vector<ChangeEvidence> evidence;
    std::vector<RectI> changedRegions;
    std::string summary;
    double durationMs = 0;
    bool ok() const { return status == VerifyStatus::Success || status == VerifyStatus::Changed; }
};

// What the action promised to happen.
struct ActionExpectation {
    int targetElementId = -1;
    RectI watchRegion;                 // empty = derive from target element bounds
    bool expectAnyChange = true;       // action should cause *something*
    bool expectElementGone = false;    // e.g. dialog closed
    bool expectValueChange = false;    // edit text changed
    bool expectFocusChange = false;
    bool expectWindowChange = false;
    bool expectToggle = false;         // checkbox switched
    std::string expectedTextContains;  // after typing: value contains this
    double settleMs = 250;             // wait this long before final observation
};

// Verification compares a "before" snapshot with an "after" snapshot.
class Verifier {
public:
    struct Options {
        int lumaThreshold = 24;
        double minChangedRatio = 0.002;
        int minChangedPixels = 40;
        bool useUiaEvents = true;
    };

    VerifyResult verify(const Snapshot& before, const Snapshot& after,
                        const ActionExpectation& expectation = {});

    Options& options() { return options_; }

    // Element diffing helpers (exposed for tests).
    static std::vector<RectI> changedRegions(const Snapshot& before, const Snapshot& after,
                                             int lumaThreshold = 24);
    static bool elementChanged(const Element& before, const Element& after);
    static const Element* matchElement(const Snapshot& snapshot, const Element& reference);

private:
    Options options_;
};

}  // namespace pc
