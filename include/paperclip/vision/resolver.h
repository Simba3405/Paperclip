// paperclip/include/paperclip/vision/resolver.h
// Grounding engine: turns a natural-language target ("保存按钮", "用户名输入框")
// into a ranked list of concrete UI elements. Fuses UIA names, OCR text, CV
// geometry and learned memory instead of asking a remote model to guess pixels.
#pragma once

#include <functional>
#include <string>
#include <vector>

#include "paperclip/vision/elements.h"

namespace pc {

class Memory;  // forward declaration (vision/memory.h)

struct GroundOptions {
    Role roleHint = Role::Unknown;
    RectI roi;                       // restrict search (image coords); empty = whole frame
    int maxResults = 8;
    float minScore = 0.18f;
    bool includeOcr = true;
    bool includeCv = true;
    bool preferClickable = true;
    bool preferForeground = true;
    // For typing targets prefer editable elements.
    bool wantTextInput = false;
    // Match a current, actionable accessibility label without fuzzy fallback.
    bool exactUiaAction = false;
    // Spatial hint: "the one near (x,y)" (image coords); zero weight when negative.
    PointI nearPoint{-100000, -100000};
};

struct Candidate {
    Element element;
    float score = 0.0f;
    std::string reason;              // human readable why it ranked here
    std::vector<std::string> boosts; // individual scoring contributions
};

struct GroundResult {
    bool found = false;
    float confidence = 0.0f;         // 0..1, combines score + margin over runner-up
    Candidate best;
    std::vector<Candidate> candidates;
    std::string explanation;
};

// Weights are exposed so they can be tuned from config / Studio sliders.
struct ResolverWeights {
    float text = 0.55f;
    float role = 0.12f;
    float source = 0.08f;
    float clickable = 0.06f;
    float size = 0.05f;
    float position = 0.05f;
    float foreground = 0.04f;
    float enabled = 0.03f;
    float memory = 0.12f;
    float appearance = 0.05f;
};

class Resolver {
public:
    Resolver();
    ~Resolver();

    ResolverWeights& weights() { return weights_; }
    const ResolverWeights& weights() const { return weights_; }

    // Rank all elements against a query. Deterministic, pure function of input
    // (memory lookup optional and only used when attached).
    std::vector<Candidate> rank(const Snapshot& snapshot, const std::string& query,
                                const GroundOptions& options = {}) const;

    GroundResult ground(const Snapshot& snapshot, const std::string& query,
                        const GroundOptions& options = {}) const;

    void attachMemory(const Memory* memory) { memory_ = memory; }

    // Text similarity helpers (exposed for tests and other tools).
    // Returns 0..1 combining exact/prefix/contains/token and CJK bigram overlap.
    static float textSimilarity(const std::string& query, const std::string& candidate);

    // Re-usable candidate dedup: merges OCR lines that coincide with UIA elements.
    static void mergeDuplicates(std::vector<Candidate>& candidates);

private:
    ResolverWeights weights_;
    const Memory* memory_ = nullptr;
};

}  // namespace pc
