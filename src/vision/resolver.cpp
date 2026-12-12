// paperclip/src/vision/resolver.cpp
// Grounding ranker: fuses UIA text/role with OCR, geometry, foreground context
// and (optional) learned memory into a deterministic candidate list.
#include "paperclip/vision/resolver.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

#include "paperclip/core/util.h"
#include "paperclip/vision/memory.h"

namespace pc {
namespace {

// ---------------------------------------------------------------------------
// UTF-8 helpers. Similarity is computed in codepoints so a Chinese character
// counts as one edit, not three bytes.
// ---------------------------------------------------------------------------
constexpr size_t kMaxCompareCodepoints = 256;

size_t utf8SequenceLength(unsigned char lead) {
    if ((lead & 0x80) == 0) return 1;
    if ((lead & 0xE0) == 0xC0) return 2;
    if ((lead & 0xF0) == 0xE0) return 3;
    if ((lead & 0xF8) == 0xF0) return 4;
    return 1;
}

uint32_t decodeCodepointAt(const std::string& s, size_t& i) {
    const unsigned char c = (unsigned char)s[i];
    const size_t len = utf8SequenceLength(c);
    if (len == 1 || i + len > s.size()) {
        i++;
        return c;
    }
    uint32_t cp = 0;
    switch (len) {
        case 2: cp = (uint32_t)(c & 0x1F); break;
        case 3: cp = (uint32_t)(c & 0x0F); break;
        default: cp = (uint32_t)(c & 0x07); break;
    }
    for (size_t k = 1; k < len; k++) {
        const unsigned char cc = (unsigned char)s[i + k];
        if ((cc & 0xC0) != 0x80) {  // malformed sequence: consume one byte
            i++;
            return c;
        }
        cp = (cp << 6) | (uint32_t)(cc & 0x3F);
    }
    i += len;
    return cp;
}

void decodeCodepoints(const std::string& s, std::vector<uint32_t>& out) {
    out.clear();
    out.reserve(std::min<size_t>(s.size(), kMaxCompareCodepoints));
    size_t i = 0;
    while (i < s.size() && out.size() < kMaxCompareCodepoints) {
        out.push_back(decodeCodepointAt(s, i));
    }
}

bool isCjk(uint32_t cp) {
    return (cp >= 0x4E00 && cp <= 0x9FFF) ||   // CJK Unified Ideographs
           (cp >= 0x3400 && cp <= 0x4DBF) ||   // Extension A
           (cp >= 0xF900 && cp <= 0xFAFF) ||   // Compatibility Ideographs
           (cp >= 0x3040 && cp <= 0x30FF);     // Hiragana / Katakana
}

void makeCjkBigrams(const std::vector<uint32_t>& cps, std::vector<uint64_t>& out) {
    out.clear();
    if (cps.size() < 2) return;
    out.reserve(cps.size() - 1);
    for (size_t i = 0; i + 1 < cps.size(); i++) {
        if (isCjk(cps[i]) && isCjk(cps[i + 1])) {
            out.push_back(((uint64_t)cps[i] << 32) | (uint64_t)cps[i + 1]);
        }
    }
}

void splitTokens(const std::string& s, std::vector<std::string>& out) {
    out.clear();
    size_t start = 0;
    for (size_t i = 0; i <= s.size(); i++) {
        if (i == s.size() || s[i] == ' ') {
            if (i > start) out.emplace_back(s, start, i - start);
            start = i + 1;
        }
    }
}

int editDistanceBounded(const std::vector<uint32_t>& a, const std::vector<uint32_t>& b,
                        int maxDist) {
    const int n = (int)a.size();
    const int m = (int)b.size();
    if (std::abs(n - m) > maxDist) return maxDist + 1;
    if (n == 0) return m;
    if (m == 0) return n;
    const int kInf = 0x3f3f3f3f;
    std::vector<int> prev((size_t)m + 1), cur((size_t)m + 1);
    for (int j = 0; j <= m; j++) prev[(size_t)j] = j;
    for (int i = 1; i <= n; i++) {
        cur[0] = i;
        const int jStart = std::max(1, i - maxDist);
        const int jEnd = std::min(m, i + maxDist);
        for (int j = 1; j <= m; j++) cur[(size_t)j] = kInf;
        int rowMin = cur[0];
        for (int j = jStart; j <= jEnd; j++) {
            const int cost = (a[(size_t)(i - 1)] == b[(size_t)(j - 1)]) ? 0 : 1;
            int best = prev[(size_t)j] + 1;                       // delete
            const int ins = cur[(size_t)(j - 1)] + 1;             // insert
            if (ins < best) best = ins;
            const int sub = prev[(size_t)(j - 1)] + cost;         // substitute
            if (sub < best) best = sub;
            cur[(size_t)j] = best;
            if (best < rowMin) rowMin = best;
        }
        if (rowMin > maxDist) return maxDist + 1;
        prev.swap(cur);
    }
    return prev[(size_t)m];
}

// Pre-normalized query with decoded forms so the 2000-element loop does not
// re-normalize / re-decode the query for every candidate.
struct TextQuery {
    std::string norm;
    std::vector<uint32_t> cps;
    std::vector<uint64_t> bigrams;
    std::vector<std::string> tokens;
    bool hasSpaces = false;
    bool valid = false;
};

void buildTextQuery(TextQuery& q, const std::string& raw) {
    q = TextQuery{};
    q.norm = normalizeForMatch(raw);
    q.valid = !q.norm.empty();
    if (!q.valid) return;
    q.hasSpaces = q.norm.find(' ') != std::string::npos;
    if (q.hasSpaces) splitTokens(q.norm, q.tokens);
    decodeCodepoints(q.norm, q.cps);
    makeCjkBigrams(q.cps, q.bigrams);
}

// 0..1; exact 1.0, containment 0.85, token overlap 0.6..0.8, CJK bigram
// Jaccard and normalized Levenshtein, whichever is strongest.
float similarityAgainst(const TextQuery& q, const std::string& candNorm) {
    if (!q.valid || candNorm.empty()) return 0.0f;
    if (q.norm == candNorm) return 1.0f;
    if (candNorm.size() >= q.norm.size()) {
        if (candNorm.find(q.norm) != std::string::npos) return 0.85f;
    } else if (q.norm.find(candNorm) != std::string::npos) {
        return 0.85f;
    }

    float best = 0.0f;

    // Token intersection for space-delimited (mostly English) labels.
    if (q.hasSpaces || candNorm.find(' ') != std::string::npos) {
        std::vector<std::string> ct;
        splitTokens(candNorm, ct);
        if (!q.tokens.empty() && !ct.empty()) {
            std::vector<char> used(ct.size(), 0);
            int inter = 0;
            for (const auto& qt : q.tokens) {
                for (size_t j = 0; j < ct.size(); j++) {
                    if (!used[j] && ct[j] == qt) {
                        used[j] = 1;
                        inter++;
                        break;
                    }
                }
            }
            if (inter > 0) {
                const int denom = (int)std::max(q.tokens.size(), ct.size());
                float s = 0.6f + 0.2f * ((float)inter / (float)denom);
                if (s > 0.8f) s = 0.8f;
                if (s > best) best = s;
            }
        }
    }

    std::vector<uint32_t> cc;
    decodeCodepoints(candNorm, cc);
    if (q.cps.empty() || cc.empty()) return best;

    // CJK bigram set Jaccard.
    std::vector<uint64_t> cbg;
    makeCjkBigrams(cc, cbg);
    if (!q.bigrams.empty() && !cbg.empty()) {
        std::vector<char> used(cbg.size(), 0);
        int inter = 0;
        for (uint64_t bg : q.bigrams) {
            for (size_t j = 0; j < cbg.size(); j++) {
                if (!used[j] && cbg[j] == bg) {
                    used[j] = 1;
                    inter++;
                    break;
                }
            }
        }
        const int uni = (int)(q.bigrams.size() + cbg.size()) - inter;
        if (uni > 0) {
            const float s = (float)inter / (float)uni;
            if (s > best) best = s;
        }
    }

    // Normalized Levenshtein, computed only when it can still beat `best`.
    const size_t maxLen = std::max(q.cps.size(), cc.size());
    if (maxLen > 0) {
        const double upper = 1.0 - (double)std::abs((long long)q.cps.size() - (long long)cc.size()) /
                                        (double)maxLen;
        if (upper > (double)best + 1e-6) {
            const int maxDist = (int)std::floor((1.0 - (double)best) * (double)maxLen);
            if (maxDist >= 1) {
                const int dist = editDistanceBounded(q.cps, cc, maxDist);
                if (dist <= maxDist) {
                    const float s = 1.0f - (float)dist / (float)maxLen;
                    if (s > best) best = s;
                }
            }
        }
    }
    return std::min(1.0f, std::max(0.0f, best));
}

float hammingSimilarity64(uint64_t a, uint64_t b) {
    if (a == 0 || b == 0) return 0.0f;
    const int dist = __builtin_popcountll(a ^ b);
    return 1.0f - (float)dist / 64.0f;
}

// ---------------------------------------------------------------------------
// Role recognition / compatibility.
// ---------------------------------------------------------------------------
bool keywordInQuery(const std::string& query, const char* kw) {
    const std::string k(kw);
    size_t pos = query.find(k);
    while (pos != std::string::npos) {
        const bool asciiStart = (unsigned char)k.front() < 0x80;
        const bool asciiEnd = (unsigned char)k.back() < 0x80;
        bool leftOk = true, rightOk = true;
        if (asciiStart && pos > 0) {
            const unsigned char c = (unsigned char)query[pos - 1];
            leftOk = !((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'));
        }
        const size_t end = pos + k.size();
        if (asciiEnd && end < query.size()) {
            const unsigned char c = (unsigned char)query[end];
            rightOk = !((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'));
        }
        if (leftOk && rightOk) return true;
        pos = query.find(k, pos + 1);
    }
    return false;
}

Role inferRoleFromQuery(const std::string& nq) {
    if (nq.empty()) return Role::Unknown;
    struct Keyword {
        const char* word;
        Role role;
    };
    // Longest / most specific words first.
    static const Keyword kKeywords[] = {
        {"菜单项", Role::MenuItem},   {"menuitem", Role::MenuItem},
        {"复选框", Role::Checkbox},   {"勾选框", Role::Checkbox},
        {"checkbox", Role::Checkbox}, {"单选框", Role::Radio},
        {"radio", Role::Radio},       {"搜索框", Role::Edit},
        {"输入框", Role::Edit},       {"编辑框", Role::Edit},
        {"文本框", Role::Edit},       {"edit", Role::Edit},
        {"下拉框", Role::ComboBox},   {"组合框", Role::ComboBox},
        {"combobox", Role::ComboBox}, {"dropdown", Role::ComboBox},
        {"标签页", Role::TabItem},    {"tabitem", Role::TabItem},
        {"tab", Role::TabItem},       {"列表项", Role::ListItem},
        {"listitem", Role::ListItem}, {"列表", Role::List},
        {"list", Role::List},         {"按钮", Role::Button},
        {"button", Role::Button},     {"菜单", Role::Menu},
        {"menu", Role::Menu},         {"链接", Role::Link},
        {"link", Role::Link},         {"图标", Role::Icon},
        {"icon", Role::Icon},         {"标题", Role::Heading},
        {"heading", Role::Heading},   {"表格", Role::Table},
        {"table", Role::Table},       {"滑块", Role::Slider},
        {"slider", Role::Slider},     {"进度条", Role::ProgressBar},
        {"progress", Role::ProgressBar}, {"滚动条", Role::ScrollBar},
        {"scrollbar", Role::ScrollBar},  {"文本", Role::Text},
        {"text", Role::Text},
    };
    for (const auto& kw : kKeywords) {
        if (keywordInQuery(nq, kw.word)) return kw.role;
    }
    return Role::Unknown;
}

bool rolesCompatible(Role a, Role b) {
    if (a == b) return true;
    auto pairIs = [a, b](Role x, Role y) { return (a == x && b == y) || (a == y && b == x); };
    if (pairIs(Role::Button, Role::ToggleButton) || pairIs(Role::Button, Role::SplitButton) ||
        pairIs(Role::ToggleButton, Role::SplitButton))
        return true;
    if (pairIs(Role::Edit, Role::ComboBox)) return true;
    if (pairIs(Role::Text, Role::Label) || pairIs(Role::Text, Role::Heading) ||
        pairIs(Role::Label, Role::Heading))
        return true;
    if (pairIs(Role::ListItem, Role::TreeItem) || pairIs(Role::ListItem, Role::Cell) ||
        pairIs(Role::TreeItem, Role::Cell))
        return true;
    if (pairIs(Role::Checkbox, Role::Radio)) return true;
    if (pairIs(Role::Menu, Role::MenuItem)) return true;
    if (pairIs(Role::Tab, Role::TabItem)) return true;
    return false;
}

int sourcePriority(ElementSource s) {
    switch (s) {
        case ElementSource::Uia: return 6;
        case ElementSource::Win32: return 5;
        case ElementSource::Memory: return 4;
        case ElementSource::Ocr: return 3;
        case ElementSource::Cv: return 2;
        case ElementSource::Unknown: break;
    }
    return 1;
}

float sourceScore(ElementSource s) {
    switch (s) {
        case ElementSource::Uia: return 1.0f;
        case ElementSource::Win32: return 0.9f;
        case ElementSource::Memory: return 0.85f;
        case ElementSource::Ocr: return 0.8f;
        case ElementSource::Cv: return 0.55f;
        case ElementSource::Unknown: break;
    }
    return 0.5f;
}

// ---------------------------------------------------------------------------
// Feature scoring.
// ---------------------------------------------------------------------------
enum Feature : int {
    FText = 0,
    FRole,
    FSource,
    FClickable,
    FSize,
    FPosition,
    FForeground,
    FEnabled,
    FMemory,
    FAppearance,
    FCount
};

const char* kFeatureKey[FCount] = {"text",     "role",    "source",    "clickable", "size",
                                   "position", "foreground", "enabled", "memory", "appearance"};

float weightOf(const ResolverWeights& w, int f) {
    switch (f) {
        case FText: return w.text;
        case FRole: return w.role;
        case FSource: return w.source;
        case FClickable: return w.clickable;
        case FSize: return w.size;
        case FPosition: return w.position;
        case FForeground: return w.foreground;
        case FEnabled: return w.enabled;
        case FMemory: return w.memory;
        case FAppearance: return w.appearance;
        default: break;
    }
    return 0.0f;
}

float sizeScore(const Element& e, double screenArea) {
    const int area = e.bounds.area();
    if (area <= 0) return 0.4f;
    const double aspect = e.bounds.aspect();
    // A wide edit is still a text field: penalising it as "thin edit / combo box" let a squat
    // STATIC label outrank the very field it describes when the two scored close together.
    if (e.textInput() && aspect >= 5.0) return 1.0f;
    if (area < 12 * 12) return 0.4f;
    if (screenArea > 0 && (double)area > screenArea * 0.4) return 0.2f;  // container
    if (aspect >= 20.0) return 0.2f;
    return 1.0f;
}

float positionScore(const RectI& bounds, const RectI& roi, const PointI& nearPoint) {
    if (!roi.empty()) {
        if (roi.contains(bounds)) return 1.0f;
        if (!bounds.intersect(roi).empty()) return 0.6f;
        return 0.0f;
    }
    if (nearPoint.x > -1000) {
        const PointI c = bounds.center();
        const double dx = (double)c.x - (double)nearPoint.x;
        const double dy = (double)c.y - (double)nearPoint.y;
        const double dist = std::sqrt(dx * dx + dy * dy);
        return (float)std::exp(-dist / 600.0);
    }
    return 0.5f;
}

RectI elementScreenBounds(const Element& e, const RectI& origin) {
    if (!e.screenBounds.empty()) return e.screenBounds;
    return RectI(e.bounds.x + origin.x, e.bounds.y + origin.y, e.bounds.w, e.bounds.h);
}

float foregroundScore(const Element& e, const Snapshot& snapshot, bool preferForeground) {
    if (!preferForeground) return 0.0f;
    const RectI fg = snapshot.foregroundWindow;
    if (fg.empty()) return 0.0f;
    const RectI sb = elementScreenBounds(e, snapshot.screenOrigin);
    if (sb.empty()) return 0.0f;
    const RectI ov = sb.intersect(fg);
    if (ov.empty()) return 0.0f;
    return (double)ov.area() * 2.0 >= (double)sb.area() ? 1.0f : 0.0f;
}

// ---------------------------------------------------------------------------
// Memory hints: normalized once per rank() call, then matched per element.
// ---------------------------------------------------------------------------
struct HintCache {
    std::string automationId;
    TextQuery text;
    uint64_t appearanceHash = 0;
    float confidence = 0.0f;
};

struct Scored {
    Candidate cand;
    float parts[FCount] = {0};
    float textSim = 0.0f;
    int textField = -1;          // 0 text, 1 value, 2 automationId, 3 helpText
    Role targetRole = Role::Unknown;
    Role elementRole = Role::Unknown;
};

std::string truncateLabel(const std::string& s) {
    if (s.size() <= 48) return s;
    return utf8Truncate(s, 48) + "...";
}

std::string matchedLabel(const Scored& s) {
    const Element& e = s.cand.element;
    switch (s.textField) {
        case 1: return e.value;
        case 2: return e.automationId;
        case 3: return e.helpText;
        default: return e.text;
    }
}

std::string textPhrase(const Scored& s) {
    std::string what;
    switch (s.textField) {
        case 1: what = "值"; break;
        case 2: what = "自动化ID"; break;
        case 3: what = "帮助文本"; break;
        default: what = "文本"; break;
    }
    std::string how;
    if (s.textSim >= 0.99f) how = "精确匹配";
    else if (s.textSim >= 0.84f) how = "包含匹配";
    else how = "相似匹配";
    return what + how + "'" + truncateLabel(matchedLabel(s)) + "'";
}

std::string rolePhrase(const Scored& s) {
    if (s.targetRole == Role::Unknown) return "角色未知";
    if (s.elementRole == s.targetRole) {
        return std::string("角色匹配(") + roleName(s.targetRole) + ")";
    }
    return std::string("角色兼容(") + roleName(s.elementRole) + "~" + roleName(s.targetRole) + ")";
}

std::string sourcePhrase(const Scored& s) {
    switch (s.cand.element.source) {
        case ElementSource::Uia: return "UIA来源";
        case ElementSource::Win32: return "Win32来源";
        case ElementSource::Memory: return "记忆来源";
        case ElementSource::Ocr: return "OCR来源";
        case ElementSource::Cv: return "CV来源";
        case ElementSource::Unknown: break;
    }
    return "未知来源";
}

std::string featurePhrase(const Scored& s, int f) {
    const Element& e = s.cand.element;
    const float v = s.parts[f];
    switch (f) {
        case FText: return textPhrase(s);
        case FRole: return rolePhrase(s);
        case FSource: return sourcePhrase(s);
        case FClickable:
            if (v >= 0.99f) return e.textInput() ? "可输入控件" : "可点击控件";
            if (v >= 0.5f) return "点击偏好中性";
            return "不可直接点击";
        case FSize:
            if (v >= 0.99f) return "尺寸适中";
            if (v >= 0.75f) return "细长输入框";
            if (v >= 0.35f) return "尺寸偏小";
            return "尺寸过大/容器";
        case FPosition:
            if (v >= 0.99f) return "位于指定区域";
            if (v >= 0.6f) return "与指定区域相交";
            if (v > 0.3f) return "靠近参考点";
            if (v > 0.0f) return "远离参考点";
            return "不在指定区域";
        case FForeground: return v >= 0.99f ? "前台窗口" : "非前台窗口";
        case FEnabled: return v >= 0.99f ? "元素可用" : "元素禁用";
        case FMemory: return v > 0.0f ? "历史记忆匹配" : "无记忆命中";
        case FAppearance: return v > 0.0f ? "外观相似" : "无外观记忆";
        default: break;
    }
    return "其他特征";
}

void fillBoosts(const Scored& s, const ResolverWeights& w, std::vector<std::string>& out) {
    out.clear();
    out.reserve(FCount);
    char buf[128];
    for (int f = 0; f < FCount; f++) {
        const float weight = weightOf(w, f);
        snprintf(buf, sizeof(buf), "%s=%.2f*%.2f=%.3f", kFeatureKey[f], s.parts[f], weight,
                 s.parts[f] * weight);
        out.emplace_back(buf);
    }
}

std::string buildReason(const Scored& s, const ResolverWeights& w) {
    struct Contribution {
        float amount;
        int feature;
    };
    Contribution list[FCount];
    for (int f = 0; f < FCount; f++) {
        list[f].amount = s.parts[f] * weightOf(w, f);
        list[f].feature = f;
    }
    std::stable_sort(list, list + FCount, [](const Contribution& a, const Contribution& b) {
        return a.amount > b.amount;
    });
    std::string reason;
    int shown = 0;
    char suffix[32];
    for (int i = 0; i < FCount && shown < 3; i++) {
        if (list[i].amount <= 1e-4f) break;
        if (!reason.empty()) reason += " + ";
        reason += featurePhrase(s, list[i].feature);
        snprintf(suffix, sizeof(suffix), "(%.2f)", weightOf(w, list[i].feature));
        reason += suffix;
        shown++;
    }
    if (reason.empty()) reason = "无明显匹配特征";
    return reason;
}

}  // namespace

// ===========================================================================
// Resolver
// ===========================================================================
Resolver::Resolver() = default;
Resolver::~Resolver() = default;

float Resolver::textSimilarity(const std::string& query, const std::string& candidate) {
    if (query.empty() || candidate.empty()) return 0.0f;
    TextQuery q;
    buildTextQuery(q, query);
    return similarityAgainst(q, normalizeForMatch(candidate));
}

std::vector<Candidate> Resolver::rank(const Snapshot& snapshot, const std::string& query,
                                      const GroundOptions& options) const {
    std::vector<Candidate> out;
    const ResolverWeights& w = weights_;

    // ---- normalize the query exactly once --------------------------------
    TextQuery q;
    buildTextQuery(q, query);
    const Role inferredRole =
        options.roleHint != Role::Unknown ? options.roleHint : inferRoleFromQuery(q.norm);

    const bool hasRoi = !options.roi.empty();
    const double screenArea = snapshot.screenW > 0 && snapshot.screenH > 0
                                  ? (double)snapshot.screenW * (double)snapshot.screenH
                                  : (snapshot.frame.empty()
                                         ? 1920.0 * 1080.0
                                         : (double)snapshot.frame.width() * (double)snapshot.frame.height());

    // ---- memory lookup once per rank (app context = title|process) -------
    std::vector<HintCache> hints;
    if (memory_) {
        const std::string appContext = snapshot.foregroundTitle + "|" + snapshot.foregroundProcess;
        std::vector<MemoryHint> found = memory_->lookup(appContext, query, 8);
        hints.reserve(found.size());
        for (const auto& h : found) {
            HintCache hc;
            hc.automationId = h.automationId;
            hc.appearanceHash = h.appearanceHash;
            hc.confidence = h.confidence();
            buildTextQuery(hc.text, h.elementText);
            hints.push_back(std::move(hc));
        }
    }

    // ---- candidate pool: UIA + CV + optional OCR -------------------------
    std::vector<Element> pool;
    pool.reserve(snapshot.elements.size() + snapshot.ocrLines.size());
    pool.assign(snapshot.elements.begin(), snapshot.elements.end());
    if (options.includeOcr) {
        for (size_t i = 0; i < snapshot.ocrLines.size(); i++) {
            pool.push_back(snapshot.ocrLines[i].toElement((int)(snapshot.elements.size() + i)));
        }
    }

    std::vector<Scored> scored;
    scored.reserve(pool.size());
    for (const Element& e : pool) {
        if (options.exactUiaAction &&
            (e.source != ElementSource::Uia || !e.visible || e.offscreen || !e.enabled ||
             (!e.clickable() && !e.textInput()) || e.bounds.empty() || e.text != query ||
             (options.roleHint != Role::Unknown && e.role != options.roleHint))) continue;
        if (!options.includeCv && e.source == ElementSource::Cv) continue;
        // A disabled or off-screen control cannot receive the action. Letting it compete for the
        // best match is how a click lands on a greyed-out twin while an enabled one sits next to it.
        if (e.source == ElementSource::Uia && (!e.enabled || e.offscreen)) continue;
        if (hasRoi && e.bounds.intersect(options.roi).empty()) continue;

        Scored s;
        s.cand.element = e;
        s.elementRole = e.role;
        s.targetRole = inferredRole;

        // text: max over visible text / value / automationId / helpText
        const bool needTextNorm = q.valid || !hints.empty();
        std::string nText;
        if (needTextNorm && !e.text.empty()) nText = normalizeForMatch(e.text);
        if (q.valid) {
            float best = 0.0f;
            int field = -1;
            if (!nText.empty()) {
                best = similarityAgainst(q, nText);
                field = 0;
            }
            const std::string* extras[3] = {&e.value, &e.automationId, &e.helpText};
            for (int k = 0; k < 3; k++) {
                if (extras[k]->empty()) continue;
                const float sim = similarityAgainst(q, normalizeForMatch(*extras[k]));
                if (sim > best) {
                    best = sim;
                    field = k + 1;
                }
            }
            s.textSim = best;
            s.textField = field;
        }
        s.parts[FText] = s.textSim;

        // role
        if (inferredRole != Role::Unknown) {
            if (e.role == inferredRole) s.parts[FRole] = 1.0f;
            else if (rolesCompatible(e.role, inferredRole)) s.parts[FRole] = 0.6f;
        }

        s.parts[FSource] = sourceScore(e.source);

        if (options.wantTextInput) {
            s.parts[FClickable] = e.textInput() ? 1.0f : 0.0f;
        } else {
            s.parts[FClickable] = options.preferClickable ? (e.clickable() ? 1.0f : 0.0f) : 0.5f;
        }

        s.parts[FSize] = sizeScore(e, screenArea);
        s.parts[FPosition] = positionScore(e.bounds, options.roi, options.nearPoint);
        s.parts[FForeground] = foregroundScore(e, snapshot, options.preferForeground);
        s.parts[FEnabled] = e.enabled ? 1.0f : 0.2f;

        // memory / appearance
        if (!hints.empty()) {
            float mem = 0.0f, appearance = 0.0f;
            for (const auto& h : hints) {
                bool hit = false;
                if (!h.automationId.empty() && h.automationId == e.automationId) {
                    hit = true;
                } else if (!nText.empty() && h.text.valid &&
                           similarityAgainst(h.text, nText) > 0.7f) {
                    hit = true;
                } else if (h.appearanceHash != 0 && h.appearanceHash == e.appearanceHash) {
                    hit = true;
                }
                if (hit && h.confidence > mem) mem = h.confidence;
                if (!nText.empty() && h.text.valid && h.text.norm == nText && h.appearanceHash != 0 &&
                    e.appearanceHash != 0) {
                    const float sim = hammingSimilarity64(h.appearanceHash, e.appearanceHash);
                    if (sim > appearance) appearance = sim;
                }
            }
            s.parts[FMemory] = mem;
            s.parts[FAppearance] = appearance;
        }

        float total = 0.0f;
        for (int f = 0; f < FCount; f++) total += s.parts[f] * weightOf(w, f);
        if (total <= 1e-6f) continue;
        s.cand.score = std::min(1.0f, total);
        scored.push_back(std::move(s));
    }

    // ---- label/control pair collapse ------------------------------------
    // A Win32/UIA label and its control expose the SAME text ("用户名" STATIC +
    // the EDIT beside it). Both then score almost equally, the margin rule at the
    // bottom of ground() fails, grounding reports "not found" for a perfectly
    // locatable control and the agent falls back to screenshot clicking - the
    // source of the mis-targeted clicks and stray boxes seen on screen.
    // Drop the passive label when an actionable control carrying the same text
    // sits right next to it.
    {
        const auto isActionable = [](const Element& e) { return e.clickable() || e.textInput(); };
        std::vector<Scored> kept;
        kept.reserve(scored.size());
        for (auto& s : scored) {
            bool drop = false;
            const Element& label = s.cand.element;
            if (!isActionable(label) && !label.bounds.empty()) {
                const std::string labelText = normalizeForMatch(label.text);
                if (!labelText.empty()) {
                    for (const auto& other : scored) {
                        const Element& control = other.cand.element;
                        if (&other == &s || !isActionable(control) || control.bounds.empty()) continue;
                        if (other.cand.score + 0.15f < s.cand.score) continue;
                        // Compare against helpText as well: a classic Win32 EDIT keeps its
                        // caption in the neighbouring STATIC, so once the field has any text
                        // its own text/value stops matching the label and the pairing failed —
                        // the label then won the ranking and clicks landed on the label.
                        if (normalizeForMatch(control.text) != labelText &&
                            normalizeForMatch(control.value) != labelText &&
                            normalizeForMatch(control.helpText) != labelText)
                            continue;
                        const int vOverlap = std::min(label.bounds.bottom(), control.bounds.bottom()) -
                                             std::max(label.bounds.y, control.bounds.y);
                        if (vOverlap < std::min(label.bounds.h, control.bounds.h) / 2) continue;
                        const int gapX = std::max(control.bounds.x - label.bounds.right(),
                                                  label.bounds.x - control.bounds.right());
                        if (gapX > 48) continue;
                        drop = true;
                        break;
                    }
                }
            }
            if (!drop) kept.push_back(std::move(s));
        }
        scored.swap(kept);
    }

    // score desc -> source priority -> smaller area first
    std::stable_sort(scored.begin(), scored.end(), [](const Scored& a, const Scored& b) {
        if (a.cand.score != b.cand.score) return a.cand.score > b.cand.score;
        const int pa = sourcePriority(a.cand.element.source);
        const int pb = sourcePriority(b.cand.element.source);
        if (pa != pb) return pa > pb;
        return a.cand.element.bounds.area() < b.cand.element.bounds.area();
    });

    size_t keep = scored.size();
    const int limit = options.exactUiaAction && options.maxResults == 1 ? 2 : options.maxResults;
    if (limit > 0 && keep > (size_t)limit) keep = (size_t)limit;

    out.reserve(keep);
    for (size_t i = 0; i < keep; i++) {
        Scored& s = scored[i];
        Candidate c;
        // Reason/boosts must be rendered BEFORE the element is moved out of `s`
        // (the phrases read the element's text/automationId).
        fillBoosts(s, w, c.boosts);
        c.reason = buildReason(s, w);
        c.element = std::move(s.cand.element);
        c.element.score = s.cand.score;
        c.score = s.cand.score;
        out.push_back(std::move(c));
    }
    return out;
}

GroundResult Resolver::ground(const Snapshot& snapshot, const std::string& query,
                              const GroundOptions& options) const {
    GroundResult result;
    result.candidates = rank(snapshot, query, options);
    if (result.candidates.empty()) {
        result.found = false;
        result.confidence = 0.0f;
        char buf[256];
        snprintf(buf, sizeof(buf), "未找到候选：查询'%s'在快照中没有可用元素（minScore=%.2f）",
                 truncateLabel(query).c_str(), options.minScore);
        result.explanation = buf;
        return result;
    }

    const Candidate& best = result.candidates[0];
    const float score0 = best.score;
    const float score1 = result.candidates.size() > 1 ? result.candidates[1].score : 0.0f;
    const float margin = score0 - score1;
    result.found = options.exactUiaAction ? result.candidates.size() == 1
                                          : score0 >= options.minScore && margin >= 0.06f;
    result.confidence =
        std::min(1.0f, std::max(0.0f, 0.7f * best.score + 0.3f * std::min(1.0f, margin * 3.0f)));
    result.best = best;

    char secondBuf[256];
    if (result.candidates.size() > 1) {
        const Candidate& second = result.candidates[1];
        snprintf(secondBuf, sizeof(secondBuf), "#%d %s「%s」score=%.2f", second.element.id,
                 roleName(second.element.role),
                 truncateLabel(second.element.text.empty() ? second.element.value : second.element.text)
                     .c_str(),
                 second.score);
    } else {
        snprintf(secondBuf, sizeof(secondBuf), "无第二候选");
    }
    char buf[768];
    snprintf(buf, sizeof(buf),
             "最佳候选 #%d %s「%s」score=%.2f；第二名 %s；领先 %.2f（阈值0.06）→ %s",
             best.element.id, roleName(best.element.role),
             truncateLabel(best.element.text.empty() ? best.element.value : best.element.text).c_str(),
             score0, secondBuf, margin, result.found ? "已定位" : "不确定");
    result.explanation = buf;
    return result;
}

void Resolver::mergeDuplicates(std::vector<Candidate>& candidates) {
    if (candidates.size() < 2) return;
    std::vector<char> drop(candidates.size(), 0);

    for (size_t i = 0; i < candidates.size(); i++) {
        if (candidates[i].element.source != ElementSource::Ocr) continue;
        int bestIndex = -1;
        double bestIou = 0.0;
        for (size_t j = 0; j < candidates.size(); j++) {
            if (i == j || drop[j]) continue;
            const ElementSource sj = candidates[j].element.source;
            if (sj != ElementSource::Uia && sj != ElementSource::Win32) continue;
            const double iou = rectIoU(candidates[i].element.bounds, candidates[j].element.bounds);
            if (iou <= 0.55) continue;
            if (textSimilarity(candidates[i].element.text, candidates[j].element.text) <= 0.5f) {
                continue;
            }
            if (bestIndex < 0 || iou > bestIou + 1e-9 ||
                (std::abs(iou - bestIou) <= 1e-9 && candidates[j].score > candidates[bestIndex].score)) {
                bestIndex = (int)j;
                bestIou = iou;
            }
        }
        if (bestIndex >= 0) {
            drop[i] = 1;
            Candidate& keeper = candidates[(size_t)bestIndex];
            keeper.score = std::min(1.0f, keeper.score + 0.02f);
            keeper.element.score = keeper.score;
        }
    }

    size_t write = 0;
    for (size_t i = 0; i < candidates.size(); i++) {
        if (!drop[i]) candidates[write++] = std::move(candidates[i]);
    }
    candidates.resize(write);
    // Keep the documented score-descending invariant after boosting keepers.
    std::stable_sort(candidates.begin(), candidates.end(), [](const Candidate& a, const Candidate& b) {
        if (a.score != b.score) return a.score > b.score;
        const int pa = sourcePriority(a.element.source);
        const int pb = sourcePriority(b.element.source);
        if (pa != pb) return pa > pb;
        return a.element.bounds.area() < b.element.bounds.area();
    });
}

}  // namespace pc
