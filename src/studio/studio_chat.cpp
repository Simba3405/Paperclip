// paperclip/src/studio/studio_chat.cpp
// DSH-style chat workbench: conversation model + AgentRuntime driver + sessions +
// token usage + permissions + workspace preview, plus the custom ImGui rendering
// (top bar, sidebar, message stream with markdown-lite, tool cards, input dock).
#include "studio_chat.h"
#include "studio_extras.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <chrono>
#include <cstring>
#include <ctime>
#include <fstream>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "json.hpp"

#include "paperclip/agent/settings.h"
#include "paperclip/agent/diag.h"
#include "paperclip/core/log.h"
#include "paperclip/core/util.h"
#include "paperclip/platform/process.h"
#include "paperclip/vision/engine.h"

#include "imgui_internal.h"
#include "studio_backend.h"
#include "studio_team.h"
#include "studio_theme.h"
#include "studio_ui.h"

using nlohmann::json;

namespace pc {
namespace {

// agent-core is adding AgentOptions::modelOverride; compile against either version.
template <typename T, typename = void>
struct HasModelOverride : std::false_type {};
template <typename T>
struct HasModelOverride<T, std::void_t<decltype(std::declval<T&>().modelOverride)>>
    : std::true_type {};

double chatNowMs() {
    using namespace std::chrono;
    return duration<double, std::milli>(steady_clock::now().time_since_epoch()).count();
}

std::string envStr(const char* name) {
    std::wstring wide = utf8ToWide(name);
    DWORD needed = GetEnvironmentVariableW(wide.c_str(), nullptr, 0);
    if (needed == 0) return std::string();
    std::wstring value(needed, L'\0');
    DWORD written = GetEnvironmentVariableW(wide.c_str(), &value[0], needed);
    if (written == 0) return std::string();
    value.resize(written);
    return wideToUtf8(value);
}

std::string sessionsDir() { return "UserData/sessions"; }
std::string currentDirUtf8() {
    wchar_t buf[MAX_PATH * 2] = {0};
    DWORD len = GetCurrentDirectoryW((DWORD)(sizeof(buf) / sizeof(buf[0])), buf);
    if (len == 0) return ".";
    return wideToUtf8(std::wstring(buf, len));
}

std::string makeSessionId() {
    time_t now = time(nullptr);
    struct tm lt {};
    localtime_s(&lt, &now);
    char buf[64];
    snprintf(buf, sizeof(buf), "s_%04d%02d%02d_%02d%02d%02d", lt.tm_year + 1900, lt.tm_mon + 1,
             lt.tm_mday, lt.tm_hour, lt.tm_min, lt.tm_sec);
    return buf;
}

std::string nowClock() {
    time_t now = time(nullptr);
    struct tm lt {};
    localtime_s(&lt, &now);
    char buf[16];
    snprintf(buf, sizeof(buf), "%02d:%02d", lt.tm_hour, lt.tm_min);
    return buf;
}

const char* chatRoleTag(ChatRole role) {
    switch (role) {
        case ChatRole::User: return "user";
        case ChatRole::Assistant: return "assistant";
        case ChatRole::Tool: return "tool";
        case ChatRole::Think: return "think";
        case ChatRole::System: return "system";
        case ChatRole::Error: return "error";
        case ChatRole::Command: return "command";
    }
    return "system";
}

ChatRole chatRoleFromTag(const std::string& tag) {
    if (tag == "user") return ChatRole::User;
    if (tag == "assistant") return ChatRole::Assistant;
    if (tag == "tool") return ChatRole::Tool;
    if (tag == "think") return ChatRole::Think;
    if (tag == "error") return ChatRole::Error;
    if (tag == "command") return ChatRole::Command;
    return ChatRole::System;
}

// ------------------------------------------------------------ markdown ----
std::string sanitizeGlyphs(const std::string& text) {
    // Characters that CJK fonts often lack render as "?" (bullet lists used to show
    // "• ? 安装..."). Transliterate the ones the model likes to emit.
    static const std::pair<const char*, const char*> kMap[] = {
        {"\u25b8", "-"},  {"\u25b6", "-"}, {"\u25ba", "-"}, {"\u2023", "-"},
        {"\u25cb", "-"},  {"\u25c6", "-"}, {"\u2022", "-"},
        {"\u2192", "->"}, {"\u2190", "<-"}, {"\u2191", "^"}, {"\u2193", "v"},
        {"\u2713", "[x]"}, {"\u2714", "[x]"}, {"\u2717", "[!]"}, {"\u2718", "[!]"},
        {"\u2716", "[!]"}, {"\u00b7", "-"},
    };
    std::string out;
    out.reserve(text.size() + 8);
    for (size_t i = 0; i < text.size();) {
        bool replaced = false;
        for (const auto& pair : kMap) {
            const size_t len = std::strlen(pair.first);
            if (text.compare(i, len, pair.first) == 0) {
                out += pair.second;
                i += len;
                replaced = true;
                break;
            }
        }
        if (!replaced) out.push_back(text[i++]);
    }
    return out;
}

std::string stripEmphasis(const std::string& text) {
    // Table cells are drawn with TextWrapped (no inline parser), so drop the
    // markdown markers instead of leaking "**GTX 660**" into the cell.
    std::string out;
    out.reserve(text.size());
    for (size_t i = 0; i < text.size();) {
        if (text.compare(i, 2, "**") == 0) {
            i += 2;
            continue;
        }
        if (text[i] == '`') {
            ++i;
            continue;
        }
        out.push_back(text[i++]);
    }
    return out;
}

void drawInlineText(const std::string& rawText) {
    // Stable paragraph renderer: one wrapped run. The previous per-segment
    // SameLine rendering could leave following segments in a narrow vertical
    // strip when a segment wrapped at the right edge.
    const std::string text = stripEmphasis(sanitizeGlyphs(rawText));
    if (text.empty()) return;
    ImGui::TextUnformatted(text.c_str());
}

void drawCodeBlock(const std::string& code, int id) {
    ImGui::PushID(id);
    float lineHeight = ImGui::GetTextLineHeightWithSpacing();
    int lineCount = (int)std::count(code.begin(), code.end(), '\n') + 1;
    float height = std::max(lineHeight, lineCount * lineHeight) + 14.0f;
    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImGui::ColorConvertU32ToFloat4(theme::kBg));
    ImGui::BeginChild("##codeblock", ImVec2(0.0f, height), ImGuiChildFlags_Border,
                      ImGuiWindowFlags_HorizontalScrollbar);
    ImGui::PushFont(theme::fonts().mono);
    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(theme::kTextDim));
    ImGui::TextUnformatted(code.c_str());
    ImGui::PopStyleColor();
    ImGui::PopFont();
    ImGui::EndChild();
    ImGui::PopStyleColor();
    ImGui::PopID();
}

std::vector<std::string> splitTableRow(const std::string& line) {
    std::vector<std::string> cells;
    std::string text = trim(line);
    if (!text.empty() && text.front() == '|') text.erase(text.begin());
    if (!text.empty() && text.back() == '|') text.pop_back();
    size_t start = 0;
    while (true) {
        size_t separator = text.find('|', start);
        cells.push_back(trim(text.substr(start, separator == std::string::npos
                                                    ? std::string::npos
                                                    : separator - start)));
        if (separator == std::string::npos) break;
        start = separator + 1;
    }
    return cells;
}

bool isTableSeparatorRow(const std::vector<std::string>& cells) {
    if (cells.empty()) return false;
    for (const std::string& raw : cells) {
        const std::string cell = trim(raw);
        if (cell.size() < 3) return false;
        size_t i = 0;
        if (i < cell.size() && cell[i] == ':') ++i;
        bool hasDash = false;
        while (i < cell.size() && cell[i] == '-') {
            hasDash = true;
            ++i;
        }
        if (i < cell.size() && cell[i] == ':') ++i;
        if (i != cell.size() || !hasDash) return false;
    }
    return true;
}

// Markdown table: header row + |---| separator + data rows. Wrapped cells so CJK
// never falls into a one-character-per-line column; wide tables scroll
// horizontally inside a child window while the header row stays frozen.
void drawMarkdownTable(std::vector<std::vector<std::string>> rows, int tableId) {
    if (rows.size() < 2) return;
    rows.erase(rows.begin() + 1);  // drop the |---| separator row
    int columns = 0;
    for (const auto& row : rows) columns = std::max(columns, (int)row.size());
    if (columns < 2) return;
    const float avail = std::max(220.0f, ImGui::GetContentRegionAvail().x);
    const ImVec2 tableStart = ImGui::GetCursorPos();
    // Fixed column widths (never squeeze a CJK column to one character); if the
    // sum still exceeds the column, ScrollX lets the user pan instead of wrapping
    // every glyph onto its own line.
    const float colWidth = std::min(300.0f, std::max(110.0f, (avail - 12.0f) / (float)columns));
    const float tableWidth = colWidth * (float)columns;
    ImGui::PushID(tableId);
    const ImGuiTableFlags flags = ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg |
                                  ImGuiTableFlags_SizingFixedFit;
    if (ImGui::BeginTable("##md_table", columns, flags, ImVec2(tableWidth, 0.0f))) {
        ImGui::TableSetupScrollFreeze(0, 1);
        for (int c = 0; c < columns; ++c)
            ImGui::TableSetupColumn(("col" + std::to_string(c)).c_str(),
                                    ImGuiTableColumnFlags_WidthFixed, colWidth);
        ImGui::TableNextRow(ImGuiTableRowFlags_Headers);
        for (int c = 0; c < columns; ++c) {
            ImGui::TableSetColumnIndex(c);
            ImGui::PushFont(theme::fonts().title);
            ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(theme::kAccent));
            ImGui::TextWrapped("%s", sanitizeGlyphs(stripEmphasis(c < (int)rows[0].size() ? rows[0][(size_t)c].c_str() : "")).c_str());
            ImGui::PopStyleColor();
            ImGui::PopFont();
        }
        for (int r = 1; r < (int)rows.size(); ++r) {
            ImGui::TableNextRow();
            for (int c = 0; c < columns; ++c) {
                ImGui::TableSetColumnIndex(c);
                ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + colWidth - 8.0f);
                ImGui::TextWrapped("%s", sanitizeGlyphs(stripEmphasis(c < (int)rows[r].size() ? rows[r][(size_t)c].c_str() : "")).c_str());
                ImGui::PopTextWrapPos();
            }
        }
        ImGui::EndTable();
    }
    ImGui::PopID();
    // Without restoring X here, the following markdown lines could inherit the
    // last table column and render as a narrow vertical strip.
    ImGui::SetCursorPos(ImVec2(tableStart.x, ImGui::GetCursorPosY()));
    ImGui::Dummy(ImVec2(0.0f, 6.0f));
}

void drawMarkdown(const std::string& text) {
    // Split into lines, render fenced code blocks, tables and bullet lists.
    bool inCode = false;
    std::string code;
    std::string paragraph;
    int blockId = 0;
    auto flushParagraph = [&]() {
        if (paragraph.empty()) return;
        drawInlineText(paragraph);
        paragraph.clear();
    };
    size_t start = 0;
    while (start <= text.size()) {
        size_t end = text.find('\n', start);
        std::string line =
            end == std::string::npos ? text.substr(start) : text.substr(start, end - start);
        bool lastLine = end == std::string::npos;
        const std::string trimmed = trim(line);
        if (line.compare(0, 3, "```") == 0) {
            if (inCode) {
                drawCodeBlock(code, blockId++);
                code.clear();
                inCode = false;
            } else {
                flushParagraph();
                inCode = true;
            }
        } else if (inCode) {
            code += line;
            code += '\n';
        } else if (trimmed.size() >= 2 && trimmed.front() == '|') {
            // Try to parse a markdown table starting at this line.
            std::vector<std::vector<std::string>> rows;
            size_t scan = start;
            while (scan <= text.size()) {
                size_t rowEnd = text.find('\n', scan);
                std::string rowLine = rowEnd == std::string::npos
                                          ? text.substr(scan)
                                          : text.substr(scan, rowEnd - scan);
                const std::string rowTrimmed = trim(rowLine);
                if (rowTrimmed.size() < 2 || rowTrimmed.front() != '|') break;
                rows.push_back(splitTableRow(rowLine));
                if (rowEnd == std::string::npos) {
                    scan = text.size() + 1;
                    break;
                }
                scan = rowEnd + 1;
            }
            if (rows.size() >= 2 && rows[0].size() >= 2 && isTableSeparatorRow(rows[1])) {
                flushParagraph();
                drawMarkdownTable(rows, blockId++);
                if (scan > text.size()) break;
                start = scan;
                continue;
            }
            // Not a valid table (single stray '|' line): keep it as prose.
            if (!paragraph.empty()) paragraph += ' ';
            paragraph += line;
        } else if (!trimmed.empty() && trimmed.front() == '#') {
            // Markdown heading: the model writes "## 关于 ..." a lot; render it as a
            // title instead of leaking the literal hashes into the chat.
            flushParagraph();
            size_t hashes = 0;
            while (hashes < trimmed.size() && trimmed[hashes] == '#') ++hashes;
            const std::string titleText = trim(trimmed.substr(hashes));
            if (!titleText.empty()) {
                ImGui::PushFont(hashes <= 2 ? theme::fonts().title : theme::fonts().body);
                ImGui::PushStyleColor(ImGuiCol_Text,
                                      ImGui::ColorConvertU32ToFloat4(theme::kText));
                ImGui::PushTextWrapPos(0.0f);
                ImGui::TextUnformatted(sanitizeGlyphs(titleText).c_str());
                ImGui::PopTextWrapPos();
                ImGui::PopStyleColor();
                ImGui::PopFont();
                ImGui::Dummy(ImVec2(0.0f, 2.0f));
            }
        } else if (trimmed == "---" || trimmed == "***" || trimmed == "___") {
            flushParagraph();
            ImGui::Dummy(ImVec2(0.0f, 2.0f));
            ImGui::Separator();
            ImGui::Dummy(ImVec2(0.0f, 2.0f));
        } else if (!trimmed.empty() && std::isdigit((unsigned char)trimmed[0]) &&
                   trimmed.find(". ") != std::string::npos &&
                   trimmed.find(". ") <= 3) {
            // Numbered list item ("1. ...") — draw the number in accent colour and
            // wrap the body like a bullet row.
            flushParagraph();
            const size_t dot = trimmed.find(". ");
            const std::string number = trimmed.substr(0, dot + 1);
            const std::string body = trim(trimmed.substr(dot + 2));
            ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(theme::kAccent));
            ImGui::TextUnformatted(sanitizeGlyphs(number).c_str());
            ImGui::PopStyleColor();
            ImGui::SameLine(0.0f, 8.0f);
            drawInlineText(body);
            if (lastLine) break;
            start = end + 1;
            continue;
        } else if (line.compare(0, 2, "- ") == 0 || line.compare(0, 3, "• ") == 0 ||
                   line.compare(0, 3, "* ") == 0) {
            flushParagraph();
            std::string bulletText = line.compare(0, 2, "- ") == 0 ? line.substr(2)
                                     : line.compare(0, 3, "• ") == 0 ? line.substr(3)
                                                                     : line.substr(2);
            bulletText = sanitizeGlyphs(trim(bulletText));
            while (!bulletText.empty() && (bulletText[0] == '-' || bulletText[0] == '>' ||
                                           bulletText[0] == '*')) {
                if (bulletText.size() > 1 && bulletText[1] == ' ') bulletText = bulletText.substr(2);
                else break;
            }
            const char* bullet = bulletText.c_str();
            // Bullet is hand-drawn: CJK fonts lack "•"/"▸" in some weights, which used
            // to show up as a "?" glyph in front of every list row.
            const ImVec2 bpos = ImGui::GetCursorScreenPos();
            const float by = bpos.y + ImGui::GetTextLineHeight() * 0.5f;
            ImGui::GetWindowDrawList()->AddCircleFilled(ImVec2(bpos.x + 3.5f, by), 2.6f,
                                                        theme::kAccent);
            ImGui::Dummy(ImVec2(11.0f, ImGui::GetTextLineHeight()));
            ImGui::SameLine(0.0f, 6.0f);
            drawInlineText(bullet);
        } else if (trimmed.empty()) {
            flushParagraph();
            ImGui::Dummy(ImVec2(0.0f, 4.0f));
        } else {
            if (!paragraph.empty()) paragraph += ' ';
            paragraph += line;
        }
        if (lastLine) break;
        start = end + 1;
    }
    if (!code.empty()) drawCodeBlock(code, blockId++);
    flushParagraph();
}

}  // namespace

// ============================================================ studio chat ====
StudioChat& studioChat() {
    static StudioChat chat;
    return chat;
}

void studioDrawAgentPointer(ImDrawList* draw, ImVec2 origin, float zoom,
                            PointI screenOrigin, int width, int height) {
    auto& chat = studioChat();
    PointI point;
    double started;
    {
        std::lock_guard<std::mutex> lock(chat.mutex);
        started = chat.agentPointerAt;
        point = chat.agentPointer;
    }
    const double age = chatNowMs() - started;
    if (!started || age < 0) return;
    const int x = point.x - screenOrigin.x, y = point.y - screenOrigin.y;
    if (x < 0 || y < 0 || x >= width || y >= height) return;
    const ImVec2 p(origin.x + x * zoom, origin.y + y * zoom);
    const float fade = age < 1400 ? 1.0f : float(std::max(0.8, (2400 - age) / 1000));
    const float pulse = float(std::min(1.0, age / 650));
    if (pulse < 1.0f) draw->AddCircle(p, 6 + 25 * pulse,
        IM_COL32(59, 130, 246, int(220 * (1 - pulse))), 24, 2.3f);
    ImVec2 arrow[] = {p, {p.x + 2, p.y + 20}, {p.x + 7, p.y + 14}, {p.x + 15, p.y + 13}};
    draw->AddConvexPolyFilled(arrow, 4, IM_COL32(37, 99, 235, int(255 * fade)));
    draw->AddPolyline(arrow, 4, IM_COL32(255, 255, 255, int(240 * fade)), ImDrawFlags_Closed, 1.2f);
}

namespace {

void appendEntry(const ChatEntry& entry) {
    StudioChat& chat = studioChat();
    std::lock_guard<std::mutex> lock(chat.mutex);
    const bool viewingOther = chat.running.load() && !chat.runSessionId.empty() &&
                              chat.sessionId != chat.runSessionId;
    if (viewingOther) {
        // The run must keep writing to ITS session, never into the session the
        // user switched to while watching the task.
        chat.runEntriesStash.push_back(entry);
    } else {
        chat.entries.push_back(entry);
        if (!chat.demoMode) chat.scrollToBottomRequested = true;
    }
}

ChatEntry makeEntry(ChatRole role, const std::string& text) {
    ChatEntry entry;
    entry.role = role;
    entry.text = text;
    entry.expanded = (role == ChatRole::Think);  // thinking blocks start expanded
    entry.timestampMs = wallClockMs();
    return entry;
}

// Split <think>...</think> blocks out of assistant output.

// The model replies with tool markup mixed into prose. Tool calls already render
// as dedicated cards (plus their observation), so the raw markup must not leak
// into the chat as a giant block of XML — strip it and keep only the prose.
// <done>/<final>/<answer> bodies are the model's conclusion, so keep those.
std::string stripToolMarkup(const std::string& in) {
    static const char* kKeepBody[] = {"done", "final", "answer", "summary", "report"};
    static const char* kKnownTools[] = {"run",  "see",   "write", "click", "vlm",  "shell",
                                        "move", "type",  "key",   "wait",  "scroll", "capture",
                                        "board", "spawn", "send", "play",  "invoke", "calls",
                                        "agent", "goal", "xml",  "parallel"};
    auto isKnownTool = [&](const std::string& name) {
        for (const char* tool : kKnownTools)
            if (name == tool) return true;
        return false;
    };
    // 1) DeepSeek DSML special tokens: "<| | DSML | | calls>" / "<|...|>".
    std::string text;
    text.reserve(in.size());
    for (size_t i = 0; i < in.size();) {
        if (in.compare(i, 2, "<|") == 0) {
            const size_t gt = in.find('>', i + 2);
            if (gt == std::string::npos) break;  // unterminated special token: drop the rest
            i = gt + 1;
            continue;
        }
        text.push_back(in[i++]);
    }
    // 2) XML-ish tool markup. Unclosed known tool tags must drop their body: the
    //    model sometimes emits "<run cmd=\"...\">" without a closing tag and the
    //    whole shell command used to leak into the chat as a giant raw block.
    std::string out;
    out.reserve(text.size());
    size_t i = 0;
    while (i < text.size()) {
        const size_t lt = text.find('<', i);
        if (lt == std::string::npos) {
            out.append(text, i, std::string::npos);
            break;
        }
        out.append(text, i, lt - i);
        size_t p = lt + 1;
        if (p < text.size() && text[p] == '/') {
            const size_t gt = text.find('>', p);
            if (gt == std::string::npos) break;
            i = gt + 1;
            continue;
        }
        const size_t nameStart = p;
        while (p < text.size() && (isalnum((unsigned char)text[p]) || text[p] == '_' ||
                                   text[p] == '-' || text[p] == '|'))
            p++;
        if (p == nameStart) {
            out.push_back(text[lt]);
            i = lt + 1;
            continue;
        }
        const std::string name = text.substr(nameStart, p - nameStart);
        size_t q = p;
        char quote = 0;
        while (q < text.size()) {
            const char c = text[q];
            if (quote) {
                if (c == quote) quote = 0;
            } else if (c == '"' || c == '\'') {
                quote = c;
            } else if (c == '>') {
                break;
            }
            q++;
        }
        if (q >= text.size()) {
            // No closing '>': drop the tag fragment (and, for tools, the payload).
            if (isKnownTool(name)) break;
            out.append(text, lt, std::string::npos);
            break;
        }
        const bool selfClose = q > 0 && text[q - 1] == '/';
        i = q + 1;
        if (selfClose) continue;
        const std::string closeTag = "</" + name;
        const size_t close = text.find(closeTag, i);
        if (close == std::string::npos) {
            if (isKnownTool(name)) break;  // tool body is a command/payload: drop it
            continue;                      // prose tag: keep the body
        }
        bool keepBody = false;
        for (const char* k : kKeepBody)
            if (name == k) keepBody = true;
        if (keepBody) out.append(text, i, close - i);
        const size_t gt = text.find('>', close);
        i = (gt == std::string::npos) ? text.size() : gt + 1;
    }
    // 3) Drop leftover DSL fragments like "invoke name=..." / "calls>" lines.
    std::string cleaned;
    cleaned.reserve(out.size());
    size_t lineStart = 0;
    while (lineStart <= out.size()) {
        size_t lineEnd = out.find('\n', lineStart);
        const std::string line = lineEnd == std::string::npos
                                     ? out.substr(lineStart)
                                     : out.substr(lineStart, lineEnd - lineStart);
        const std::string trimmedLine = trim(line);
        const bool dsl = trimmedLine.rfind("invoke ", 0) == 0 ||
                         trimmedLine.rfind("calls>", 0) == 0 ||
                         trimmedLine.rfind("DSML", 0) == 0 ||
                         trimmedLine.rfind("| |", 0) == 0;
        if (!dsl) {
            cleaned += line;
            if (lineEnd != std::string::npos) cleaned += '\n';
        }
        if (lineEnd == std::string::npos) break;
        lineStart = lineEnd + 1;
    }
    return cleaned;
}

void appendAssistantOutput(const std::string& text) {
    std::string remaining = text;
    while (true) {
        size_t open = remaining.find("<think>");
        size_t close = remaining.find("</think");
        if (open == std::string::npos) break;
        size_t innerEnd = close != std::string::npos && close > open ? close : std::string::npos;
        std::string before = remaining.substr(0, open);
        if (!trim(before).empty()) appendEntry(makeEntry(ChatRole::Assistant, trim(before)));
        std::string thinkText =
            innerEnd == std::string::npos
                ? remaining.substr(open + 7)
                : remaining.substr(open + 7, innerEnd - open - 7);
        if (!trim(thinkText).empty()) appendEntry(makeEntry(ChatRole::Think, trim(thinkText)));
        if (innerEnd == std::string::npos) {
            remaining.clear();
            break;
        }
        size_t after = remaining.find('>', innerEnd);
        remaining = after == std::string::npos ? std::string() : remaining.substr(after + 1);
    }
    const std::string cleaned = stripToolMarkup(remaining);
    if (!trim(cleaned).empty()) appendEntry(makeEntry(ChatRole::Assistant, trim(cleaned)));
}

namespace {
// One blocking bridge for every agent thread in the Studio: the main runtime and
// every sub-agent share the same modal, so a sub-agent cannot act without the same
// approval the operator gives the main run.
AgentRuntime::PermissionAskFn studioPermissionAskHook() {
    return [](const PermissionRequest& request) -> std::string {
        StudioChat& c = studioChat();
        {
            std::lock_guard<std::mutex> lock(c.askMutex);
            c.permissionRequest = request;
            c.permissionAnswer.clear();
            c.permissionPending = true;
        }
        std::unique_lock<std::mutex> lock(c.askMutex);
        c.askCv.wait_for(lock, std::chrono::seconds(300), [&c] {
            return !c.permissionPending || c.stopRequested.load();
        });
        std::string answer = c.permissionAnswer;
        c.permissionPending = false;
        c.permissionRequest = PermissionRequest{};
        // No answer (stop pressed, window closing, timeout) must leave the tool blocked.
        return answer.empty() ? "deny" : answer;
    };
}
}  // namespace

void startRun(StudioApp& app, const std::string& goal) {
    StudioChat& chat = studioChat();
    if (chat.running.load()) {
        theme::toast("Agent 正在运行，先停止或等待完成", false);
        return;
    }
    // /think off|low|medium|high changes the level without starting a run.
    if (goal.rfind("/think", 0) == 0) {
        const std::string arg = trim(goal.substr(6));
        if (arg == "off" || arg == "low" || arg == "medium" || arg == "high") {
            chat.thinkingLevel = arg;
            StudioChat& self = studioChat();
            self.hudGoal = "思考程度已切换为 " + arg;
            appendEntry(makeEntry(ChatRole::System, "思考程度已切换为 " + arg));
        } else {
            appendEntry(makeEntry(ChatRole::System,
                                  "用法: /think off|low|medium|high（当前 " + chat.thinkingLevel + "）"));
        }
        return;
    }
    if (!chat.tools) {
        chat.tools = std::make_unique<ToolRegistry>();
        ToolRegistry::registerBuiltins(*chat.tools);
    }
    // Plugin tools must land in the registry before the container/runtime snapshots it.
    studioPluginsRegisterTools(*chat.tools, app.visionOrNull());
    chat.runtime = std::make_unique<AgentRuntime>(app.config(), *chat.tools, app.visionOrNull());
    chat.state = AgentState::Running;
    chat.steps = 0;
    chat.toolCalls = 0;
    chat.summary.clear();
    chat.hasResult = false;
    chat.stopRequested.store(false);
    chat.cancelRequested.store(false);
    chat.finished.store(false);
    chat.running.store(true);
    const unsigned long long myRunId = ++chat.runId;
    chat.stopping = false;
    chat.stoppingSinceMs = 0.0;
    chat.runSessionId = chat.sessionId;
    chat.runSessionTitle = chat.sessionTitle;
    chat.runEntriesStash.clear();
    {
        std::lock_guard<std::mutex> lock(chat.mutex);
        chat.activityStep = 0;
        chat.activityTotalSteps = 0;
        chat.activityTool.clear();
        chat.activityToolArgs.clear();
        chat.activityThinking.clear();
        chat.activityEvents.clear();
        chat.agentPointerAt = 0;
        chat.agentPointerMethod.clear();
        chat.activityContextTokens = 0;
        chat.activityContextBudget = 0;
    }
    chat.startedMs = chatNowMs();
    chat.lastToolStartedMs = chat.startedMs;

    AgentRuntime* runtime = chat.runtime.get();
    runtime->toolContext().policy = chat.permissions.policy;
    if (envStr("PC_STUDIO_FAKE_MODEL") == "1") {
        // Regression fixture: a slow model call so "stop while running" and
        // "switch session while running" can be exercised without a real API key.
        runtime->setChatHook([](const std::vector<ChatMessage>&) -> std::string {
            std::this_thread::sleep_for(std::chrono::milliseconds(6000));
            return "<done>模拟完成（fake model）</done>";
        });
        PC_LOGI("studio", "[test] fake slow model enabled (6s per call)");
    }

    runtime->callbacks().onMessage = [myRunId](const std::string& role, const std::string& text) {
        if (studioChat().runId.load() != myRunId) return;
        StudioChat& c = studioChat();
        if (role == "assistant") {
            appendAssistantOutput(text);
        } else if (role == "user") {
            appendEntry(makeEntry(ChatRole::User, text));
        } else if (role == "tool") {
            appendEntry(makeEntry(ChatRole::System, text));
        } else {
            appendEntry(makeEntry(ChatRole::System, text));
        }
        std::lock_guard<std::mutex> lock(c.mutex);
        c.scrollToBottomRequested = true;
    };
    runtime->callbacks().onTool = [myRunId](int step, const ToolCall& call, const ToolResult& result) {
        if (studioChat().runId.load() != myRunId) return;
        StudioChat& c = studioChat();
        ChatEntry entry;
        entry.role = ChatRole::Tool;
        entry.toolName = call.name;
        entry.step = step;
        entry.ok = result.ok;
        entry.args = call.args;
        entry.dataJson = result.dataJson;
        entry.observation = result.observation.empty() ? result.error : result.observation;
        std::string args;
        for (const auto& kv : call.args) {
            if (kv.first == "target" || kv.first == "text" || kv.first == "command" ||
                kv.first == "path" || kv.first == "app" || kv.first == "name" ||
                kv.first == "role" || kv.first == "region" || kv.first == "prompt" ||
                kv.first == "key" || kv.first == "value") {
                if (!args.empty()) args += "  ";
                args += kv.first + "=" + truncateUtf8(kv.second, 70);
            }
        }
        if (args.empty() && !call.body.empty()) args = truncateUtf8(call.body, 100);
        entry.argsSummary = args;
        entry.timestampMs = wallClockMs();
        entry.durationMs = std::max(0.0, chatNowMs() - c.lastToolStartedMs);
        c.lastToolStartedMs = chatNowMs();
        {
            char hudLine[256];
            std::string summary = entry.observation.empty() ? entry.argsSummary : entry.observation;
            snprintf(hudLine, sizeof(hudLine), "%s %s  %s", entry.toolName.c_str(),
                     entry.ok ? "ok" : "fail", truncateUtf8(summary, 80).c_str());
            c.hudLastTwo = c.hudLastOne;
            c.hudLastOne = hudLine;
        }
        studioTeamOnToolCall(call, result);
        appendEntry(entry);
        const auto data = result.ok && (call.name == "click" || call.name == "dclick" || call.name == "rclick")
            ? json::parse(result.dataJson, nullptr, false) : json();
        std::lock_guard<std::mutex> lock(c.mutex);
        if (data.is_object() && data.contains("pointer")) {
            const auto& p = data["pointer"];
            if (p.is_object() && p.contains("x") && p["x"].is_number_integer() &&
                p.contains("y") && p["y"].is_number_integer() &&
                p.contains("method") && p["method"].is_string()) {
                c.agentPointer = PointI(p["x"].get<int>(), p["y"].get<int>());
                c.agentPointerAt = chatNowMs();
                c.agentPointerMethod = p["method"].get<std::string>();
            }
        }
        ++c.toolCalls;
        if (step > c.steps) c.steps = step;
    };
    runtime->callbacks().onUsage = [myRunId](int promptTokens, int completionTokens, double latencyMs) {
        if (studioChat().runId.load() != myRunId) return;
        StudioChat& c = studioChat();
        std::lock_guard<std::mutex> lock(c.mutex);
        c.sessionUsage.prompt += promptTokens;
        c.sessionUsage.completion += completionTokens;
        c.sessionUsage.requests++;
        c.sessionUsage.lastLatencyMs = latencyMs;
        c.todayUsage.prompt += promptTokens;
        c.todayUsage.completion += completionTokens;
        c.todayUsage.requests++;
        c.todayUsage.lastLatencyMs = latencyMs;
    };
    runtime->callbacks().onUsageEvent = [myRunId](const UsageEvent& event) {
        if (studioChat().runId.load() != myRunId) return;
        StudioChat& c = studioChat();
        std::lock_guard<std::mutex> lock(c.mutex);
        c.usageTotal.add(event.promptTokens, event.completionTokens, event.cachedTokens,
                         event.latencyMs, event.costUsd);
        c.lastCostUsd = event.costUsd;
        const std::string modelKey = event.modelId.empty() ? (event.local ? "local" : "unknown")
                                                           : event.modelId;
        c.usageByModel[modelKey].add(event.promptTokens, event.completionTokens,
                                     event.cachedTokens, event.latencyMs, event.costUsd);
        const std::string taskKey = event.task.empty() ? event.kind : event.task;
        c.usageByTask[taskKey].add(event.promptTokens, event.completionTokens,
                                   event.cachedTokens, event.latencyMs, event.costUsd);
        if (!event.toolName.empty())
            c.usageByTool[event.toolName].add(event.promptTokens, event.completionTokens,
                                              event.cachedTokens, event.latencyMs, event.costUsd);
    };
    runtime->callbacks().onStep = [myRunId](int step, int totalSteps) {
        if (studioChat().runId.load() != myRunId) return;
        StudioChat& c = studioChat();
        std::lock_guard<std::mutex> lock(c.mutex);
        c.activityStep = step;
        c.activityTotalSteps = totalSteps;
        c.activityDirty = true;
        char line[96];
        snprintf(line, sizeof(line), "第 %d%s 步开始", step,
                 totalSteps > 0 ? (" / " + std::to_string(totalSteps)).c_str() : "");
        c.activityEvents.push_back(line);
        if (c.activityEvents.size() > 120) c.activityEvents.erase(c.activityEvents.begin());
    };
    runtime->callbacks().onToolStart = [myRunId](const std::string& toolName,
                                                 const std::string& argsSummary) {
        if (studioChat().runId.load() != myRunId) return;
        StudioChat& c = studioChat();
        std::lock_guard<std::mutex> lock(c.mutex);
        c.activityTool = toolName;
        c.activityToolArgs = argsSummary;
        c.activityDirty = true;
        c.activityEvents.push_back("> " + toolName + " " + truncateUtf8(argsSummary, 120));
        if (c.activityEvents.size() > 120) c.activityEvents.erase(c.activityEvents.begin());
    };
    runtime->callbacks().onToolEnd = [myRunId](const std::string& toolName, bool ok,
                                               double latencyMs,
                                               const std::string& observationSummary) {
        if (studioChat().runId.load() != myRunId) return;
        StudioChat& c = studioChat();
        std::lock_guard<std::mutex> lock(c.mutex);
        char line[360];
        snprintf(line, sizeof(line), "%s %s  %.0fms  %s", ok ? "[ok]" : "[fail]",
                 toolName.c_str(), latencyMs, truncateUtf8(observationSummary, 140).c_str());
        c.activityEvents.push_back(line);
        if (c.activityEvents.size() > 120) c.activityEvents.erase(c.activityEvents.begin());
        c.activityTool.clear();
        c.activityToolArgs.clear();
        c.activityDirty = true;
    };
    runtime->callbacks().onThinkDelta = [myRunId](const std::string& text) {
        if (studioChat().runId.load() != myRunId) return;
        StudioChat& c = studioChat();
        std::lock_guard<std::mutex> lock(c.mutex);
        c.activityThinking += text;
        if (c.activityThinking.size() > 16000)
            c.activityThinking.erase(0, c.activityThinking.size() - 16000);
        c.activityDirty = true;
    };
    runtime->callbacks().onContextUsage = [myRunId](int tokens, int budget) {
        if (studioChat().runId.load() != myRunId) return;
        StudioChat& c = studioChat();
        std::lock_guard<std::mutex> lock(c.mutex);
        c.activityContextTokens = tokens;
        c.activityContextBudget = budget;
        c.activityDirty = true;
    };
    runtime->callbacks().onState = [myRunId](AgentState state, const std::string& note) {
        if (studioChat().runId.load() != myRunId) return;
        StudioChat& c = studioChat();
        std::lock_guard<std::mutex> lock(c.mutex);
        c.state = state;
        c.lastStatus = note;
    };
    runtime->callbacks().onStatus = [myRunId](const std::string& line) {
        if (studioChat().runId.load() != myRunId) return;
        StudioChat& c = studioChat();
        std::lock_guard<std::mutex> lock(c.mutex);
        c.lastStatus = line;
    };
    runtime->callbacks().shouldStop = []() { return studioChat().stopRequested.load(); };
    runtime->setAskHook([](const std::string& question) -> std::string {
        StudioChat& c = studioChat();
        {
            std::lock_guard<std::mutex> lock(c.askMutex);
            c.askQuestion = question;
            c.askPending = true;
            c.askAnswer.clear();
        }
        std::unique_lock<std::mutex> lock(c.askMutex);
        c.askCv.wait_for(lock, std::chrono::seconds(180),
                         [&c] { return !c.askPending || c.stopRequested.load(); });
        std::string answer = c.askAnswer;
        c.askPending = false;
        c.askQuestion.clear();
        return answer.empty() ? "(no answer / timeout)" : answer;
    });
    // Tool permissions ask through the structured hook, so the operator gets three
    // buttons instead of having to type "y".
    runtime->setPermissionAskHook(studioPermissionAskHook());
    chat.hudGoal = goal;

    AgentOptions options;
    {
        std::lock_guard<std::mutex> lock(chat.mutex);
        bool currentSeen = false;
        for (auto it = chat.entries.rbegin(); it != chat.entries.rend(); ++it) {
            if (it->role != ChatRole::User) continue;
            if (!currentSeen) {
                currentSeen = true;
                continue;
            }
            // Do not silently truncate an instruction and change its scope.
            if (it->text.size() > 1536) break;
            options.recentUserTurns.push_back(it->text);
            if (options.recentUserTurns.size() == 3) break;
        }
        std::reverse(options.recentUserTurns.begin(), options.recentUserTurns.end());
    }
    options.maxSteps = chat.maxSteps > 0 ? chat.maxSteps : 0;   // 0 = unlimited
    options.maxTokens = app.config().agent().maxTokens;
    options.maxRunSeconds = app.config().agent().maxRunSeconds;
    options.dryRun = chat.dryRun;
    options.autoVerify = chat.autoVerify;
    options.cancelFlag = &chat.cancelRequested;      // cooperative cancellation
    options.thinkingLevel = chat.thinkingLevel;      // P3: off/low/medium/high
    options.useLocalVision = true;
    options.useGrounding = true;
    options.role = app.config().agent().defaultRole;
    if (!chat.selectedModel.empty()) {
        const Provider* selectedProvider = app.config().provider(chat.selectedProvider);
        if (selectedProvider != nullptr && selectedProvider->kind == "vision") {
            theme::toast("视觉模型不能作为聊天模型，本条消息改用分级路由", true);
            chat.selectedProvider.clear();
            chat.selectedModel.clear();
        }
    }
    if (!chat.selectedModel.empty() && HasModelOverride<AgentOptions>::value) {
        if constexpr (HasModelOverride<AgentOptions>::value) {
            options.modelOverride.providerId = chat.selectedProvider;
            options.modelOverride.model = chat.selectedModel;
            PC_LOGI("studio", "model override for this message: %s", chat.selectedModel.c_str());
        }
    }

    chat.perceptionWasRunning = studioUi().perceptionRunning;
    studioUi().agentBusy = true;
    studioSetPerceptionPaused(app, true);
    PC_LOGI("studio", "chat run start: \"%s\" (dryRun=%d maxSteps=%d)", goal.c_str(),
            chat.dryRun ? 1 : 0, chat.maxSteps);

    StudioApp* appPtr = &app;
    if (chat.thread.joinable()) chat.thread.join();  // previous run finished (running==false)
    chat.thread = std::thread([&chat, runtime, goal, options, appPtr, myRunId]() {
        AgentRunResult result;
        {
            std::lock_guard<std::mutex> engineLock(studioEngineMutex());
            result = runtime->run(goal, options);
        }
        if (chat.runId.load() != myRunId) return;  // forcibly stopped: drop late writes
        {
            std::lock_guard<std::mutex> lock(chat.mutex);
            chat.result = result;
            chat.hasResult = true;
            chat.state = result.state;
            chat.summary = result.summary;
        }
        chat.running.store(false);
        chat.finished.store(true);
        PC_LOGI("studio", "[test] run finished: state=%s cancelled=%d",
                agentStateName(chat.state), result.cancelled ? 1 : 0);
        studioUi().agentBusy = false;
        if (chat.perceptionWasRunning) studioSetPerceptionPaused(*appPtr, false);
    });
}

void runShellCommand(const std::string& command) {
    StudioChat& chat = studioChat();
    if (chat.running.load()) {
        theme::toast("有任务正在运行，先停止再执行 shell 命令", true);
        return;
    }
    ChatEntry entry;
    entry.role = ChatRole::Command;
    entry.toolName = "run";
    entry.argsSummary = command;
    entry.pending = true;
    entry.timestampMs = wallClockMs();
    entry.durationMs = 0;
    entry.expanded = false;
    appendEntry(entry);
    size_t entryIndex = 0;
    {
        std::lock_guard<std::mutex> lock(chat.mutex);
        entryIndex = chat.entries.size() - 1;
    }
    // Use a detached worker but keep it joinable through the chat std::thread so
    // shutdown can wait for it.
    if (chat.thread.joinable()) chat.thread.join();
    chat.running.store(true);
    // runCommand() feeds the raw string to CreateProcess, so route everything
    // through the shell (built-in commands like echo/type need cmd.exe).
    std::string commandLine = command;
    std::string lowered = toLower(trim(command));
    if (!startsWith(lowered, "cmd ") && !startsWith(lowered, "cmd.exe") &&
        !startsWith(lowered, "powershell") && !startsWith(lowered, "pwsh")) {
        commandLine = "cmd /c " + command;
    }
    if (chat.thread.joinable()) chat.thread.join();  // previous shell command finished
    chat.thread = std::thread([entryIndex, command, commandLine]() {
        StudioChat& c = studioChat();
        double t0 = chatNowMs();
        platform::ProcessResult result = platform::runCommand(commandLine, 20000);
        std::lock_guard<std::mutex> lock(c.mutex);
        if (entryIndex < c.entries.size()) {
            ChatEntry& target = c.entries[entryIndex];
            target.pending = false;
            target.ok = result.exitCode == 0;
            target.durationMs = chatNowMs() - t0;
            std::string output = result.stdoutText;
            if (!result.stderrText.empty()) {
                if (!output.empty()) output += "\n";
                output += result.stderrText;
            }
            std::string body = output.empty() ? "(no output)" : truncateUtf8(output, 8000);
            char header[128];
            snprintf(header, sizeof(header), "exit=%d  %.0fms", result.exitCode, target.durationMs);
            target.observation = std::string(header) + "\n" + body;
        }
        c.running.store(false);
        if (!c.demoMode) c.scrollToBottomRequested = true;
    });
}

void persistEntriesToSessionFile(const StudioChat& chat, const std::string& id,
                                 const std::string& title,
                                 const std::vector<ChatEntry>& entries);

void tickFinishedRun(StudioApp& app) {
    StudioChat& chat = studioChat();
    // Cancel watchdog: the worker may be stuck in a blocking HTTP/UIA call. After
    // 3s we detach it, invalidate its runId (late writes dropped) and free the UI.
    if (chat.stopping && chat.running.load() &&
        chatNowMs() - chat.stoppingSinceMs > 3000.0) {
        PC_LOGW("studio", "stop watchdog: worker did not cancel in 3s, detaching");
        if (chat.thread.joinable()) chat.thread.detach();
        ++chat.runId;
        chat.running.store(false);
        chat.stopping = false;
        chat.stoppingSinceMs = 0.0;
        chat.state = AgentState::Stopped;
        chat.hasResult = false;
        studioUi().agentBusy = false;
        studioSetPerceptionPaused(app, chat.perceptionWasRunning);
        appendEntry(makeEntry(ChatRole::System, "任务已停止（超时强制中止，后台线程已丢弃）"));
        studioChatRefreshSessions();
        return;
    }
    if (!chat.finished.exchange(false)) return;
    if (chat.thread.joinable()) chat.thread.join();
    chat.stopping = false;
    chat.stoppingSinceMs = 0.0;
    // If the user watched another session while the run finished, the live entries
    // are in the stash: persist them into the run's session file, keep the stash so
    // switching back shows the full progress.
    if (!chat.runSessionId.empty() && chat.sessionId != chat.runSessionId) {
        persistEntriesToSessionFile(chat, chat.runSessionId, chat.runSessionTitle,
                                        chat.runEntriesStash);
        studioChatRefreshSessions();
    }
    if (chat.hasResult) {
        ChatEntry entry = makeEntry(ChatRole::System,
                                    std::string(chat.result.cancelled ? "任务已取消（用户停止）" :
                                                                      "任务结束") +
                                        " state=" + std::string(agentStateName(chat.state)) +
                                        " steps=" + std::to_string(chat.result.steps) +
                                        " 工具=" + std::to_string(chat.result.toolCalls) +
                                        (chat.result.summary.empty() ? "" : " · " + chat.result.summary));
        appendEntry(entry);
    }
    if (!chat.demoMode) studioChatSaveSession();
    chat.runSessionId.clear();
    chat.runSessionTitle.clear();
    studioChatRefreshSessions();
}
json chatEntryToJson(const ChatEntry& entry) {
    json item;
    item["role"] = chatRoleTag(entry.role);
    item["text"] = entry.text;
    item["ts"] = entry.timestampMs;
    if (entry.role == ChatRole::Tool || entry.role == ChatRole::Command) {
        item["tool"] = entry.toolName;
        item["args"] = entry.argsSummary;
        item["observation"] = entry.observation;
        item["ok"] = entry.ok;
        item["durationMs"] = entry.durationMs;
        item["step"] = entry.step;
        if (!entry.args.empty()) {
            json args = json::object();
            for (const auto& kv : entry.args) args[kv.first] = kv.second;
            item["toolArgs"] = std::move(args);
        }
        if (!entry.dataJson.empty()) item["dataJson"] = entry.dataJson;
    }
    return item;
}
void persistEntriesToSessionFile(const StudioChat& chat, const std::string& id,
                                 const std::string& title,
                                 const std::vector<ChatEntry>& entries) {
    json j;
    j["id"] = id;
    j["title"] = title.empty() ? "会话" : title;
    j["createdMs"] = wallClockMs();
    long long prompt = 0, completion = 0;
    int requests = 0;
    json messages = json::array();
    for (const ChatEntry& entry : entries) {
        messages.push_back(chatEntryToJson(entry));
        if (entry.role == ChatRole::Assistant || entry.role == ChatRole::Tool) ++requests;
    }
    j["messages"] = std::move(messages);
    j["tokens"] = (int)(chat.sessionUsage.prompt + chat.sessionUsage.completion);
    j["usage"] = {{"prompt", prompt},
                  {"completion", completion},
                  {"requests", requests},
                  {"lastLatencyMs", chat.sessionUsage.lastLatencyMs}};
    ensureDir(sessionsDir());
    writeTextFile(sessionsDir() + "/" + id + ".json", j.dump(2));
}



}  // namespace

void studioChatRefreshSessions() {
    StudioChat& chat = studioChat();
    chat.sessions.clear();
    ensureDir(sessionsDir());
    std::vector<std::string> files = listFiles(sessionsDir(), "json");
    for (const std::string& file : files) {
        std::string path = sessionsDir() + "/" + file;
        std::string text = readTextFile(path);
        if (text.empty()) continue;
        try {
            json j = json::parse(text);
            // Sessions that never got a message (created during automated runs) only
            // clutter the sidebar: drop them from the list and from disk.
            const bool hasMessages = j.contains("messages") && j["messages"].is_array() &&
                                     !j["messages"].empty();
            if (!hasMessages) {
                DeleteFileA(path.c_str());
                continue;
            }
            SessionMeta meta;
            meta.id = j.value("id", fileStem(file));
            meta.title = j.value("title", "会话");
            meta.createdMs = j.value("createdMs", 0.0);
            meta.tokens = j.value("tokens", 0);
            if (meta.title.empty() || meta.title == "未命名会话") {
                // Derive a readable title from the first user message.
                try {
                    for (const auto& m : j["messages"]) {
                        if (m.value("role", "") == "user") {
                            std::string t = m.value("text", "");
                            if (!t.empty()) meta.title = truncateUtf8(t, 18);
                            break;
                        }
                    }
                } catch (...) {
                }
            }
            chat.sessions.push_back(meta);
        } catch (...) {
            continue;
        }
    }
    std::sort(chat.sessions.begin(), chat.sessions.end(),
              [](const SessionMeta& a, const SessionMeta& b) { return a.createdMs > b.createdMs; });
    bool hasCurrent = false;
    for (const SessionMeta& meta : chat.sessions)
        if (meta.id == chat.sessionId) hasCurrent = true;
    if (!hasCurrent) {
        chat.sessions.insert(chat.sessions.begin(),
                             SessionMeta{chat.sessionId, chat.sessionTitle, wallClockMs(),
                                         (int)(chat.sessionUsage.prompt +
                                               chat.sessionUsage.completion)});
    }
    chat.sessionsLoaded = true;
}

void studioChatSaveSession() {
    StudioChat& chat = studioChat();
    if (chat.sessionId.empty()) return;
    ensureDir(sessionsDir());
    json j;
    j["id"] = chat.sessionId;
    j["title"] = chat.sessionTitle;
    {
        std::lock_guard<std::mutex> lock(chat.mutex);
        j["createdMs"] = chat.entries.empty() ? wallClockMs() : chat.entries.front().timestampMs;
        j["tokens"] = (int)(chat.sessionUsage.prompt + chat.sessionUsage.completion);
        j["usage"] = {{"prompt", chat.sessionUsage.prompt},
                      {"completion", chat.sessionUsage.completion},
                      {"requests", chat.sessionUsage.requests}};
        json messages = json::array();
        for (const ChatEntry& entry : chat.entries) messages.push_back(chatEntryToJson(entry));
        j["messages"] = std::move(messages);
    }
    std::string path = sessionsDir() + "/" + chat.sessionId + ".json";
    try {
        if (!writeTextFile(path, j.dump(2))) PC_LOGW("studio", "session save failed: %s", path.c_str());
    } catch (...) {
        PC_LOGW("studio", "session serialise failed");
    }
}

void studioChatNewSession(StudioApp& app, const std::string& title) {
    (void)app;
    StudioChat& chat = studioChat();
    const bool running = chat.running.load();
    const bool viewingRun =
        running && !chat.runSessionId.empty() && chat.sessionId == chat.runSessionId;
    if (viewingRun) {
        // Stash the live run entries; the background task keeps writing to its session.
        std::lock_guard<std::mutex> lock(chat.mutex);
        chat.runEntriesStash = std::move(chat.entries);
        chat.entries.clear();
        theme::toast("已新建会话；原会话仍在后台运行，可从横幅返回，停止后输入框恢复");
    } else {
        // Not running, or already viewing another session (read-only): the current
        // session is just a saved file, so persist it normally.
        studioChatSaveSession();
        std::lock_guard<std::mutex> lock(chat.mutex);
        chat.entries.clear();
    }
    {
        std::lock_guard<std::mutex> lock(chat.mutex);
        chat.sessionUsage = ChatUsage();
    }
    chat.sessionId = makeSessionId();
    chat.sessionTitle = title.empty() ? "新会话" : title;
    chat.state = AgentState::Idle;
    chat.hasResult = false;
    chat.steps = 0;
    chat.toolCalls = 0;
    chat.summary.clear();
    chat.scrollToBottomRequested = true;
    chat.userScrollPaused = false;
    studioChatSaveSession();
    studioChatRefreshSessions();
    PC_LOGI("studio", "new session: %s (running=%d)", chat.sessionId.c_str(), running ? 1 : 0);
}

// Replace the visible transcript with a saved session (never touches the run stash).
namespace {

void loadSessionView(StudioChat& chat, const std::string& id) {
    std::string path = sessionsDir() + "/" + id + ".json";
    std::string text = readTextFile(path);
    if (text.empty()) {
        theme::toast("会话文件不存在: " + id, true);
        return;
    }
    try {
        json j = json::parse(text);
        std::vector<ChatEntry> entries;
        for (const json& item : j.value("messages", json::array())) {
            ChatEntry entry;
            entry.role = chatRoleFromTag(item.value("role", "system"));
            entry.text = item.value("text", "");
            entry.timestampMs = item.value("ts", 0.0);
            entry.toolName = item.value("tool", "");
            entry.argsSummary = item.value("args", "");
            entry.observation = item.value("observation", "");
            entry.ok = item.value("ok", true);
            entry.durationMs = item.value("durationMs", 0.0);
            entry.step = item.value("step", 0);
            if (item.contains("toolArgs") && item["toolArgs"].is_object()) {
                for (auto it = item["toolArgs"].begin(); it != item["toolArgs"].end(); ++it)
                    if (it.value().is_string())
                        entry.args[it.key()] = it.value().get<std::string>();
            }
            entry.dataJson = item.value("dataJson", "");
            entry.expanded = false;
            entries.push_back(entry);
        }
        std::lock_guard<std::mutex> lock(chat.mutex);
        chat.entries = std::move(entries);
        chat.sessionId = j.value("id", id);
        chat.sessionTitle = j.value("title", "会话");
        chat.sessionUsage = ChatUsage();
        if (j.contains("usage")) {
            chat.sessionUsage.prompt = j["usage"].value("prompt", (long long)0);
            chat.sessionUsage.completion = j["usage"].value("completion", (long long)0);
            chat.sessionUsage.requests = j["usage"].value("requests", 0);
            chat.sessionUsage.lastLatencyMs = j["usage"].value("lastLatencyMs", 0.0);
        }
        chat.hasResult = false;
        chat.steps = j.value("steps", 0);
        chat.toolCalls = j.value("toolCalls", 0);
        chat.summary = j.value("summary", "");
        chat.state = AgentState::Idle;
        chat.scrollToBottomRequested = true;
        chat.userScrollPaused = false;
        chat.lastScrollY = -1.0f;
        // Session switch must invalidate cached row heights of the previous transcript.
        for (ChatEntry& entry : chat.entries) entry.measureWidth = -1.0f;
    } catch (...) {
        theme::toast("会话解析失败", true);
    }
    PC_LOGI("studio", "switched session: %s", id.c_str());
}

}  // namespace

void studioChatSwitchSession(StudioApp& app, const std::string& id) {
    (void)app;
    StudioChat& chat = studioChat();
    if (id == chat.sessionId) return;
    const bool running = chat.running.load();
    const bool viewingRun =
        running && !chat.runSessionId.empty() && chat.sessionId == chat.runSessionId;
    const bool targetIsRun = running && !chat.runSessionId.empty() && id == chat.runSessionId;

    if (targetIsRun) {
        // Return to the session that owns the running task: restore its live entries.
        {
            std::lock_guard<std::mutex> lock(chat.mutex);
            chat.entries = std::move(chat.runEntriesStash);
            chat.runEntriesStash.clear();
            chat.sessionId = chat.runSessionId;
            chat.sessionTitle = chat.runSessionTitle;
            chat.scrollToBottomRequested = true;
            chat.userScrollPaused = false;
            chat.lastScrollY = -1.0f;
            for (ChatEntry& entry : chat.entries) entry.measureWidth = -1.0f;
        }
        PC_LOGI("studio", "switched back to running session: %s (live=%d)", id.c_str(),
                (int)chat.entries.size());
        return;
    }

    if (viewingRun) {
        // Leaving the running session: stash the live transcript (do NOT save the file
        // yet, the worker keeps appending until the run ends).
        std::lock_guard<std::mutex> lock(chat.mutex);
        chat.runEntriesStash = std::move(chat.entries);
        chat.entries.clear();
        theme::toast("已切换到其他会话查看；原会话仍在运行（上方横幅可返回/停止）");
    } else if (!running) {
        studioChatSaveSession();
    }
    // Viewing another (non-run) session while running is read-only, so switching again
    // simply loads the next file — the run stash must stay untouched.
    loadSessionView(chat, id);
}

void studioChatDeleteSession(StudioApp& app, const std::string& id) {
    StudioChat& chat = studioChat();
    if (chat.running.load() && id == chat.runSessionId) {
        theme::toast("该会话正在运行，请先停止任务再删除", true);
        return;
    }
    if (id == chat.sessionId) {
        // Deleting the session currently on screen: switch to a fresh session first
        // (this also saves the old transcript once, then we remove its file).
        studioChatNewSession(app, "");
    }
    const std::string path = sessionsDir() + "/" + id + ".json";
    deleteIfExists(path);
    studioChatRefreshSessions();
    theme::toast("会话已删除");
    PC_LOGI("studio", "deleted session %s", id.c_str());
}

// --------------------------------------------------------- permissions ----
void studioPermissionsLoad() {
    StudioChat& chat = studioChat();
    chat.permissions = StudioPermissions();
    StudioBackend* backend = studioBackend();
    if (!backend || !backend->app) return;
    Config& config = backend->app->config();
    // agent-core ConfigStore already merged the "permissions" block into options.
    chat.permissions.policy.allowUi = config.optBool("allow_ui", true);
    chat.permissions.policy.allowShell = config.optBool("allow_shell", true);
    chat.permissions.policy.allowFileWrite = config.optBool("allow_file_write", true);
    chat.permissions.requireApprovalForUi = config.optBool("require_approval_ui", false);
    chat.permissions.requireApprovalForShell = config.optBool("require_approval_shell", false);
    // The level decides what asks first; the switches above can only tighten it.
    chat.permissions.policy.mode = defaultPermissionMode();
    const std::string modeText = trim(config.optStr("permission_mode", ""));
    if (!modeText.empty()) parsePermissionMode(modeText, &chat.permissions.policy.mode);
    chat.permissions.policy.denied.clear();
    for (const std::string& name : split(config.optStr("deny_tools"), ',')) {
        std::string entry = trim(name);
        if (!entry.empty()) chat.permissions.policy.denied.insert(entry);
    }
    chat.dryRun = config.agent().dryRun;
    PC_LOGI("studio", "permissions loaded: ui=%d shell=%d file=%d denied=%d dry-run=%d",
            chat.permissions.policy.allowUi ? 1 : 0,
            chat.permissions.policy.allowShell ? 1 : 0,
            chat.permissions.policy.allowFileWrite ? 1 : 0,
            (int)chat.permissions.policy.denied.size(), chat.dryRun ? 1 : 0);
}

void studioPermissionsSave(std::string* error) {
    StudioChat& chat = studioChat();
    StudioBackend* backend = studioBackend();
    if (!backend || !backend->app) {
        if (error) *error = "Studio 后端未就绪";
        return;
    }
    Config& config = backend->app->config();
    config.setOption("allow_ui", chat.permissions.policy.allowUi ? "1" : "0");
    config.setOption("allow_shell", chat.permissions.policy.allowShell ? "1" : "0");
    config.setOption("allow_file_write", chat.permissions.policy.allowFileWrite ? "1" : "0");
    config.setOption("require_approval_ui", chat.permissions.requireApprovalForUi ? "1" : "0");
    config.setOption("require_approval_shell",
                     chat.permissions.requireApprovalForShell ? "1" : "0");
    config.setOption("permission_mode", permissionModeName(chat.permissions.policy.mode));
    std::string denied;
    for (const std::string& name : chat.permissions.policy.denied) {
        if (!denied.empty()) denied += ",";
        denied += name;
    }
    config.setOption("deny_tools", denied);
    config.agent().dryRun = chat.dryRun;
    ConfigStore store(config);   // agent-core backend: atomic config.json write
    if (!store.save()) {
        if (error) *error = "保存失败: " + store.lastError();
        return;
    }
    PC_LOGI("studio", "permissions saved through ConfigStore (%s)", store.path().c_str());
}

// ------------------------------------------------------------ workspace ----
void studioWorkspaceRefresh() {
    StudioChat& chat = studioChat();
    chat.workspaceDirs.clear();
    chat.workspaceFiles.clear();
    if (chat.workspace.empty()) chat.workspace = currentDirUtf8();
    std::wstring pattern = utf8ToWide(chat.workspace + "\\*");
    WIN32_FIND_DATAW data{};
    HANDLE handle = FindFirstFileW(pattern.c_str(), &data);
    if (handle == INVALID_HANDLE_VALUE) {
        chat.workspaceLoaded = true;
        return;
    }
    do {
        std::wstring name(data.cFileName);
        if (name == L"." || name == L"..") continue;
        std::string utf8 = wideToUtf8(name);
        if (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            if (chat.workspaceDirs.size() < 60) chat.workspaceDirs.push_back(utf8);
        } else {
            if (chat.workspaceFiles.size() < 200) chat.workspaceFiles.push_back(utf8);
        }
    } while (FindNextFileW(handle, &data));
    FindClose(handle);
    std::sort(chat.workspaceDirs.begin(), chat.workspaceDirs.end());
    std::sort(chat.workspaceFiles.begin(), chat.workspaceFiles.end());
    chat.workspaceLoaded = true;
}

void studioWorkspaceOpen(const std::string& path) {
    StudioChat& chat = studioChat();
    chat.previewPath = path;
    chat.previewText.clear();
    chat.previewError.clear();
    std::string text = readTextFile(path);
    if (text.empty()) {
        chat.previewError = "无法读取（空文件或不存在）";
        return;
    }
    if (text.size() > 64 * 1024) {
        text = text.substr(0, 64 * 1024) + "\n... (truncated at 64KB)";
    }
    chat.previewText = text;
}

void studioChatSeedDemo() {
    StudioChat& chat = studioChat();
    if (chat.demoSeeded) return;
    chat.demoSeeded = true;
    chat.demoMode = true;
    chat.sessionTitle = "DSH 工作台演示";
    chat.sessionUsage.prompt = 8421;
    chat.sessionUsage.completion = 1876;
    chat.sessionUsage.requests = 7;
    chat.todayUsage.prompt = 24117;
    chat.todayUsage.completion = 6520;
    chat.todayUsage.requests = 21;
    auto push = [](ChatRole role, const std::string& text) {
        appendEntry(makeEntry(role, text));
    };
    push(ChatRole::User, "帮我把 Edge 里的高对比度关掉，然后截一张当前桌面给我看");
    push(ChatRole::Think,
         "先看一下前台窗口和可访问元素。当前前台是 Edge，UIA 可用，优先按元素点击而不是猜坐标。");
    push(ChatRole::Assistant,
         "好的，我会按 **先感知 → 再定位 → 动作后验证** 的顺序来做：\n"
         "- 用 UIA 找 `设置` 入口\n"
         "- 关闭高对比度开关\n"
         "- 截屏确认结果\n\n"
         "先尝试打开设置面板。");
    ChatEntry tool;
    tool.role = ChatRole::Tool;
    tool.toolName = "click";
    tool.argsSummary = "target=\"设置\"  role=button";
    tool.observation = "[dry-run] 未注入真实输入 → would click #37 button \"设置\"\n"
                       "候选: #37 button \"设置\" score=0.91 · #42 menuitem \"设置和其他\" score=0.42";
    tool.ok = true;
    tool.durationMs = 42.0;
    tool.step = 1;
    tool.expanded = false;  // collapsed by default; details in the Details tab
    tool.timestampMs = wallClockMs();
    appendEntry(tool);
    push(ChatRole::Assistant,
         "已定位到 `设置` 条目（score 0.91）。由于当前是 **dry-run** 模式，动作只记录不注入。\n\n"
         "```\n"
         "vision.perceive()      capture 13.4ms  uia 58.2ms  cv 11.8ms  ocr 41.2ms\n"
         "resolver.ground(\"设置\") -> 8 candidates, best #37 (0.91)\n"
         "```\n\n"
         "本轮任务完成。");
    if (envStr("PC_STUDIO_DEMO_NOTABLE") != "1") {
    if (envStr("PC_STUDIO_DEMO_BROWSER") == "1") {
        push(ChatRole::User, "用浏览器打开 Rockstar 官网，查 GTA6 支持的平台并记下来");
        struct BrowserCall {
            const char* tool;
            const char* args;
            const char* observation;
            double ms;
        };
        const BrowserCall browserCalls[] = {
            {"browser_navigate", "url=https://www.rockstargames.com/VI",
             "headless Edge 已打开页面 · title=Grand Theft Auto VI - Rockstar Games", 1240.0},
            {"browser_snapshot", "selector=main",
             "捕获 42 个可交互元素（按钮/链接/标题）", 380.0},
            {"browser_click", "selector=button[aria-label=\"Platforms\"]",
             "点击 Platforms 展开平台列表", 220.0},
            {"browser_type", "selector=input[name=q] text=\"GTA6 PC\"",
             "输入并筛选出 3 条结果", 180.0},
        };
        for (const BrowserCall& call : browserCalls) {
            ChatEntry tool;
            tool.role = ChatRole::Tool;
            tool.toolName = call.tool;
            tool.argsSummary = call.args;
            tool.observation = call.observation;
            tool.ok = true;
            tool.durationMs = call.ms;
            tool.step = 1;
            tool.timestampMs = wallClockMs();
            appendEntry(tool);
        }
        push(ChatRole::Assistant,
             "浏览器里看到：GTA6 目前公布平台为 PS5 / Xbox Series X|S，官网未列 PC 版。"
             "\n\n- 已记录来源：rockstargames.com/VI（headless 会话，未使用你的登录态）");
        {
            std::lock_guard<std::mutex> lock(chat.mutex);
            chat.activityStep = 2;
            chat.activityTotalSteps = 4;
            chat.activityTool = "browser_snapshot";
            chat.activityToolArgs = "selector=main  (headless Edge, isolated profile)";
            chat.activityThinking = "先 navigate 到官网，再 snapshot 找平台区块，点击 Platforms 后截图确认。";
            chat.activityEvents = {
                "第 1 步开始",
                "> browser_navigate url=https://www.rockstargames.com/VI",
                "[ok] browser_navigate  1240ms  title=Grand Theft Auto VI",
                "> browser_snapshot selector=main",
                "[ok] browser_snapshot  380ms  42 个可交互元素",
                "> browser_click selector=button[aria-label=\"Platforms\"]",
                "[ok] browser_click  220ms  Platforms 列表展开",
                "> browser_type selector=input[name=q] text=\"GTA6 PC\"",
                "[ok] browser_type  180ms  筛选出 3 条结果",
            };
            chat.activityDirty = true;
        }
        if (envStr("PC_STUDIO_PANEL") == "Activity") chat.pendingRightTab = "Activity";
    }
    if (envStr("PC_STUDIO_DEMO_ISSUES") == "1") {
        // Reproduction fixture for the user-reported chat problems:
        // DSML/XML tool markup leak, literal "##"/"---", numbered list wrapping,
        // missing-glyph bullet prefixes and a long "路 1/路 2" paragraph after a table.
        push(ChatRole::User, "请帮我安装 GTA6，顺便联网查一下配置要求");
        const std::string raw =
            "<| | DSML | | calls> <| | DSML | | invoke name=\"see\"/> "
            "<| | DSML | | invoke name=\"run\" cmd=\"echo hello from agent\"/>\n\n"
            "你好！我在。当前屏幕前台是记事本窗口「*密钥.txt」，命令行也正常（echo 返回 hello from agent）。\n\n"
            "## 关于「GTA6 PC 移植版」\n\n"
            "1. 官方 PC 版不存在。Rockstar 只出了 PS5 / Xbox 版，PC 版连发售日都没公布。"
            "所以任何“PC 版下载”在事实层面就是假的。\n"
            "2. 硬件不达标。GTX 660 2GB 只有 2GB 显存，低于 GTA6 需求约三代。\n\n"
            "---\n\n"
            "路 1: 装正版 GTA5 先玩（Steam 上这台机器低画质能跑，打折时约 60-90 元）\n"
            "路 2: 把这台机器配置整理成一份报告，报考你升级到能跑 GTA6 大概要换什么、花多少钱\n\n"
            "我先确认一下你机器上有没有装 Steam/Epic，然后按你选的路走：\n"
            "- ▸ 安装正版 Steam 并打开 GTA5 商店页\n"
            "- ▸ 输出「升级到可跑 GTA6」的硬件清单与预算报告\n"
            "<run cmd=\"if exist C:\\Program Files (x86)\\Steam\\steam.exe\">\n"
            "if exist \"C:\\Program Files (x86)\\Steam\\steam.exe\" echo STEAM_X86_FOUND\n"
            "else echo STEAM_X86_NONE\n";
        appendAssistantOutput(raw);
    }
    // Markdown table rendering fixture (also used for the studio_table.png shot).
    push(ChatRole::Assistant,
         "当前挂载的模型与角色分工如下：\n\n"
         "| 角色 | 当前挂载的模型 | 端点 | 能力 |\n"
         "|---|---|---|---|\n"
         "| planner（我，做规划/决策） | deepseek-v4-pro（别名 pro） | api.deepseek.com/v1 | 规划/综合/决策 |\n"
         "| chat（对话/快速反应） | deepseek-flash（同上） | 同上 | 快速对话 |\n"
         "| vision（看图/验证码） | qwen2.5-vl-3b | 127.0.0.1:8081 | 图像理解/OCR |\n\n"
         "每个角色都可以在设置 → 分级路由里改 provider 与模型。");
    }
    if (envStr("PC_STUDIO_DEMO_TABLE") == "1") {
        // Regression fixture for the "table pushes following prose into a narrow
        // vertical column" bug: table + bullet list + paragraph in one message.
        push(ChatRole::User, "看看这台机器的配置，然后装好 Steam。");
        push(ChatRole::Assistant,
             "这台机器的硬件信息如下：\n\n"
             "| 项目 | 型号 |\n"
             "|---|---|\n"
             "| CPU | Intel(R) Core(TM) i7-12700H |\n"
             "| 显卡 | NVIDIA GeForce RTX 3060 Laptop GPU |\n"
             "| 内存 | 32 GB DDR5 4800MHz |\n"
             "| 显示适配器 | Intel(R) UHD Graphics |\n\n"
             "接下来按顺序安装并验证：\n"
             "- 安装正版 Steam 客户端\n"
             "- 安装 NVIDIA 驱动\n"
             "- 运行一次 dxdiag 验证显示适配器\n"
             "- 重新打开设置检查高对比度已关闭\n\n"
             "这些都完成后，把桌面的对比度情况截图发我，我再做一次感知确认。");
    }
    if (envStr("PC_STUDIO_DEMO_TOOLS") == "1") {
        // Regression fixture: a burst of consecutive tool calls renders as one group card.
        struct DemoCall {
            const char* tool;
            const char* args;
            const char* observation;
            double ms;
            int step;
        };
        const DemoCall calls[] = {
            {"web_search", "query=\"GTA6 PC 版 官方\"", "3 条结果 · rockstargames.com / pcgamer.com / ign.com",
             840.0, 1},
            {"http_fetch", "url=\"https://www.rockstargames.com/VI\"", "HTTP 200 · 摘要 2.1KB · 含平台信息",
             410.0, 1},
            {"run", "dir /b *.cpp", "agent.cpp\nconfig.cpp\nmain.cpp", 182.0, 2},
            {"shell", "git status --short", " M src/studio/studio_chat.cpp\n M docs/STATUS.md",
             94.0, 2},
            {"click", "target=\"保存\" role=button", "[dry-run] would click #42 button 保存", 41.0,
             3},
            {"vlm", "prompt=\"这个对话框里有什么按钮？\"", "确定 / 取消 / 应用（3 个按钮）", 620.0, 4},
            {"click", "target=\"应用\" role=button", "[dry-run] would click #44 button 应用", 38.0,
             5},
        };
        for (const DemoCall& call : calls) {
            ChatEntry tool;
            tool.role = (std::string(call.tool) == "run" || std::string(call.tool) == "shell")
                            ? ChatRole::Command
                            : ChatRole::Tool;
            tool.toolName = call.tool;
            tool.argsSummary = call.args;
            tool.observation = call.observation;
            tool.ok = true;
            tool.durationMs = call.ms;
            tool.step = call.step;
            tool.timestampMs = wallClockMs();
            appendEntry(tool);
        }
        push(ChatRole::System, "工具组演示：5 次连续工具调用已折叠为一组");
    }
    if (envStr("PC_STUDIO_ACTIVITY_DEMO") == "1") {
        std::lock_guard<std::mutex> lock(chat.mutex);
        chat.activityStep = 3;
        chat.activityTotalSteps = 7;
        chat.activityTool = "run";
        chat.activityToolArgs = "powershell -NoProfile -Command \"Get-ChildItem -Recurse -Filter *.cpp | Measure-Object\"";
        chat.activityThinking =
            "当前目录有多个子项目，先数一下 .cpp 文件数量。用 PowerShell Measure-Object 比较稳，"
            "避免手写循环。输出只看 count，不需要完整列表，省 token。";
        chat.activityContextTokens = 34821;
        chat.activityContextBudget = 120000;
        chat.activityEvents = {
            "第 1 步开始", "第 2 步开始", "第 3 步开始",
            "> run powershell -NoProfile -Command Get-ChildItem ...",
            "[ok] run  182ms  Count=47",
            "> click target=\"设置\" role=button",
            "[ok] click  41ms  关闭高对比度开关",
            "> vlm prompt=\"这个页面里有什么按钮？\"",
            "[ok] vlm  620ms  确定 / 取消 / 应用（3 个按钮）",
        };
        chat.activityDirty = true;
    }
    push(ChatRole::System, "任务结束 state=Done steps=3 工具=2 · dry-run 演示");
    {
        std::lock_guard<std::mutex> lock(chat.mutex);
        chat.scrollToBottomRequested = false;
        chat.stickToBottom = false;  // demo screenshot shows the conversation top
        chat.demoScrollTopFrames = 10;
    }
    // Two demo sessions on disk so the session list (switch/resume) is visible.
    auto writeDemoSession = [](const char* id, const char* title, const char* userText,
                               const char* assistantText, int tokens) {
        std::string path = sessionsDir() + "/" + id + ".json";
        if (fileExists(path)) return;
        ensureDir(sessionsDir());
        json j;
        j["id"] = id;
        j["title"] = title;
        j["createdMs"] = wallClockMs() - 3600000.0;
        j["tokens"] = tokens;
        j["usage"] = {{"prompt", tokens - 254}, {"completion", 254}, {"requests", 3}};
        json messages = json::array();
        messages.push_back({{"role", "user"}, {"text", userText}, {"ts", wallClockMs() - 3600000.0}});
        messages.push_back(
            {{"role", "assistant"}, {"text", assistantText}, {"ts", wallClockMs() - 3590000.0}});
        j["messages"] = std::move(messages);
        writeTextFile(path, j.dump(2));
    };
    writeDemoSession("demo_ci", "修复 CI 失败", "构建挂了，帮我看看日志里第一个 error",
                     "`error: undefined reference` 是链接顺序问题：把 `pc_core` 放到 `pc_vision` "
                     "之后即可。已修复并重新构建通过。",
                     1284);
    writeDemoSession("demo_files", "整理下载目录", "把下载目录里 30 天没动的安装包删掉",
                     "已扫描 128 个文件，43 个安装包超过 30 天，合计 2.1GB。当前 dry-run，"
                     "只列出不删除。",
                     968);
    studioChatRefreshSessions();
    // Demo `!command` path (verifies shell cards without a model round-trip).
    std::string demoCommand = envStr("PC_STUDIO_DEMO_CMD");
    if (!demoCommand.empty()) {
        if (demoCommand[0] == '!') demoCommand = demoCommand.substr(1);
        runShellCommand(demoCommand);
    }
}

void studioChatInit(StudioApp& app) {
    StudioChat& chat = studioChat();
    chat.workspace = currentDirUtf8();
    chat.sessionId = makeSessionId();
    chat.sessionTitle = "未命名会话";
    chat.demoMode = envStr("PC_STUDIO_DEMO_CHAT") == "1";
    chat.dryRun = envStr("PC_STUDIO_DRYRUN") == "1";
    if (chat.hudGoal.empty()) chat.hudGoal = envStr("PC_STUDIO_HUD_GOAL");
    if (envStr("PC_STUDIO_INPUT_FOCUS") == "1") chat.inputFocusRequested = true;
    if (envStr("PC_STUDIO_TOKEN_DASH") == "1") chat.showTokenDashboard = true;
    if (envStr("PC_STUDIO_ACTIVITY") == "1") chat.pendingRightTab = "Activity";
    if (!envStr("PC_STUDIO_THINKING").empty()) chat.thinkingLevel = envStr("PC_STUDIO_THINKING");
    if (!envStr("PC_STUDIO_AUTO_SEND").empty()) {
        // Regression fixture: simulate an active-input Enter send and verify the
        // input box is empty afterwards (studio_send_after.png).
        snprintf(chat.autoSendText, sizeof(chat.autoSendText), "%s",
                 envStr("PC_STUDIO_AUTO_SEND").c_str());
        chat.autoSendRequested = true;
        chat.inputFocusRequested = true;
    }
    if (envStr("PC_STUDIO_CHAT_BOTTOM") == "1") {
        std::lock_guard<std::mutex> lock(chat.mutex);
        chat.scrollToBottomRequested = true;
        chat.demoScrollTopFrames = 0;
        chat.stickToBottom = true;
    }
    const std::string tab = envStr("PC_STUDIO_PANEL");
    if (!tab.empty()) chat.pendingRightTab = tab;
    studioPermissionsLoad();
    {
        if (StudioBackend* backend = studioBackend()) {
            if (backend->app) {
                const std::string saved = backend->app->config().optStr("model_override", "");
                if (!saved.empty()) {
                    const size_t slash = saved.find('/');
                    if (slash != std::string::npos) {
                        chat.selectedProvider = saved.substr(0, slash);
                        chat.selectedModel = saved.substr(slash + 1);
                    } else {
                        chat.selectedModel = saved;
                    }
                }
                if (!envStr("PC_STUDIO_MODEL_SELECT").empty()) {
                    const std::string sel = envStr("PC_STUDIO_MODEL_SELECT");
                    const size_t slash = sel.find('/');
                    if (slash != std::string::npos) {
                        chat.selectedProvider = sel.substr(0, slash);
                        chat.selectedModel = sel.substr(slash + 1);
                    } else {
                        chat.selectedModel = sel;
                    }
                }
            }
        }
    }
    studioChatRefreshSessions();
    studioWorkspaceRefresh();
    {
        std::lock_guard<std::mutex> lock(chat.mutex);
        chat.entries.clear();
    }
    chat.sessionsLoaded = true;
    // Multi-agent workbench: tool registry + container + team state up-front so
    // the Team panel shows the roster/bus as soon as agent-core lands them.
    studioTeamInit(app);
    if (auto* backend = studioBackend()) {
        if (!backend->inputText.empty())
            snprintf(chat.input, sizeof(chat.input), "%s", backend->inputText.c_str());
    }
    if (!chat.tools) {
        chat.tools = std::make_unique<ToolRegistry>();
        ToolRegistry::registerBuiltins(*chat.tools);
    }
    if (!chat.container && app.visionOrNull()) {
        chat.container = std::make_unique<AgentContainer>(app.config(), *chat.tools,
                                                          app.visionOrNull());
        chat.container->setPermissionAskHook(studioPermissionAskHook());
    }
    PC_LOGI("studio", "chat workbench ready (workspace=%s, session=%s, demo=%d)",
            chat.workspace.c_str(), chat.sessionId.c_str(), chat.demoMode ? 1 : 0);
    if (chat.demoMode) {
        studioChatSeedDemo();
        studioTeamSeedDemo(app);
        if (envStr("PC_STUDIO_CHAT_BOTTOM") == "1") {
            // Screenshot fixture: show the newest entries (markdown table demo).
            std::lock_guard<std::mutex> lock(chat.mutex);
            chat.scrollToBottomRequested = true;
            chat.demoScrollTopFrames = 0;
            chat.stickToBottom = true;
            chat.userScrollPaused = false;
        }
    }
    // `paperclip_studio.exe --ask "<goal>"` auto-starts a conversation at launch,
    // so the workbench is usable the moment the window opens (and automatable).
    const std::string autoAsk = envStr("PC_STUDIO_ASK");
    if (!autoAsk.empty() && !chat.demoMode) {
        PC_LOGI("studio", "auto-ask from command line (%zu chars)", autoAsk.size());
        studioChatSend(app, autoAsk);
    } else if (!chat.demoMode && envStr("PC_STUDIO_EMPTY_CHAT") != "1") {
        ChatEntry hint;
        hint.role = ChatRole::System;
        hint.text = "输入目标后按 Enter，Agent 会直接在这台电脑上执行。试试：";
        appendEntry(hint);
        ChatEntry tips[3];
        tips[0].role = ChatRole::System;
        tips[0].text = "  \"用命令行统计当前目录有多少个 .cpp 文件\"";
        tips[1].role = ChatRole::System;
        tips[1].text = "  \"打开记事本，输入 Hello Paperclip 并保存到桌面\"";
        tips[2].role = ChatRole::System;
        tips[2].text = "  \"!dir\"（以 ! 开头直接执行 shell，不调用模型）";
        for (auto& t : tips) appendEntry(t);
    }
    (void)app;
}

void studioChatShutdown(StudioApp& app) {
    StudioChat& chat = studioChat();
    chat.stopRequested.store(true);
    if (chat.runtime) chat.runtime->requestStop();
    if (chat.thread.joinable()) {
        // Pump messages while waiting so the engine's cross-thread UIA queries
        // (which need the window thread) do not deadlock against us.
        double deadline = chatNowMs() + 8000.0;
        MSG msg = {};
        while (chat.running.load() && chatNowMs() < deadline) {
            while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
                if (msg.message == WM_QUIT) continue;
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
            Sleep(10);
        }
        chat.thread.join();
    }
    chat.running.store(false);
    if (!chat.demoMode) studioChatSaveSession();
    studioTeamShutdown(app);
    (void)app;
}

void studioChatSend(StudioApp& app, const std::string& rawText) {
    StudioChat& chat = studioChat();
    std::string text = trim(rawText);
    if (text.empty()) return;
    if (text[0] == '!') {
        std::string command = trim(text.substr(1));
        if (command.empty()) return;
        runShellCommand(command);
        return;
    }
    // approval gate: per-task confirmation when policy asks for it
    if (chat.permissions.requireApprovalForUi || chat.permissions.requireApprovalForShell) {
        appendEntry(makeEntry(ChatRole::System,
                              "权限策略要求确认：本次任务将允许 UI/Shell 动作" +
                                  std::string(chat.permissions.requireApprovalForUi
                                                  ? "（UI）"
                                                  : "") +
                                  (chat.permissions.requireApprovalForShell ? "（Shell）" : "")));
    }
    ChatEntry userEntry = makeEntry(ChatRole::User, text);
    userEntry.thinkingLevel = studioChat().thinkingLevel;
    appendEntry(userEntry);
    startRun(app, text);
}

void studioDrawTokenDashboard(StudioApp& app) {
    StudioChat& chat = studioChat();
    if (!chat.showTokenDashboard) return;
    ImGui::SetNextWindowSize(ImVec2(760.0f, 560.0f), ImGuiCond_Appearing);
    if (!ImGui::Begin("Token 仪表盘##token_dashboard", &chat.showTokenDashboard,
                      ImGuiWindowFlags_NoCollapse)) {
        ImGui::End();
        return;
    }
    auto drawAggTable = [](const char* id, const char* firstColumn,
                           const std::map<std::string, StudioChat::UsageAgg>& data) -> void {
        if (data.empty()) return;
        std::vector<std::pair<std::string, StudioChat::UsageAgg>> rows(data.begin(), data.end());
        std::sort(rows.begin(), rows.end(), [](const auto& a, const auto& b) {
            return a.second.total() > b.second.total();
        });
        if (!ImGui::BeginTable(id, 7,
                               ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg |
                                   ImGuiTableFlags_SizingStretchProp,
                               ImVec2(0.0f, 0.0f)))
            return;
        ImGui::TableSetupColumn(firstColumn);
        ImGui::TableSetupColumn("调用");
        ImGui::TableSetupColumn("输入");
        ImGui::TableSetupColumn("输出");
        ImGui::TableSetupColumn("缓存");
        ImGui::TableSetupColumn("平均延迟");
        ImGui::TableSetupColumn("估算费用");
        ImGui::TableHeadersRow();
        for (const auto& row : rows) {
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(row.first.c_str());
            ImGui::TableNextColumn();
            ImGui::Text("%lld", row.second.requests);
            ImGui::TableNextColumn();
            ImGui::Text("%lld", row.second.prompt);
            ImGui::TableNextColumn();
            ImGui::Text("%lld", row.second.completion);
            ImGui::TableNextColumn();
            if (row.second.prompt > 0)
                ImGui::Text("%.0f%%", row.second.cacheRate() * 100.0);
            else
                ImGui::TextDisabled("-");
            ImGui::TableNextColumn();
            ImGui::Text("%.0fms", row.second.avgLatency());
            ImGui::TableNextColumn();
            ImGui::Text("$%.4f", row.second.costUsd);
        }
        ImGui::EndTable();
    };

    const long long sessionTotal = (long long)(chat.sessionUsage.prompt + chat.sessionUsage.completion);
    const long long todayTotal = (long long)(chat.todayUsage.prompt + chat.todayUsage.completion);
    theme::pill("实时聚合 AgentCallbacks::onUsageEvent", theme::kTextDim);
    ImGui::Separator();
    ImGui::Text("本会话  %lld 输入 + %lld 输出 = %lld tokens · %lld 次调用",
                chat.sessionUsage.prompt, chat.sessionUsage.completion, sessionTotal,
                (long long)chat.usageTotal.requests);
    ImGui::Text("今日    %lld 输入 + %lld 输出 = %lld tokens · %lld 次调用",
                chat.todayUsage.prompt, chat.todayUsage.completion, todayTotal,
                (long long)chat.todayUsage.requests);
    ImGui::Text("平均延迟 %.0fms · 缓存命中率 %.1f%% · 估算费用 $%.4f",
                chat.usageTotal.avgLatency(), chat.usageTotal.cacheRate() * 100.0,
                chat.usageTotal.costUsd);
    // context budget bar
    const int limit = chat.contextLimitTokens > 0 ? chat.contextLimitTokens : 120000;
    const float used = std::min(1.0f, (float)chat.sessionUsage.prompt / (float)limit);
    char overlay[96];
    snprintf(overlay, sizeof(overlay), "上下文 %lld / %d tokens (%.1f%%)",
             (long long)chat.sessionUsage.prompt, limit, used * 100.0);
    ImGui::PushStyleColor(ImGuiCol_PlotHistogram, ImGui::ColorConvertU32ToFloat4(
                                                      used > 0.85f ? theme::kDanger
                                                                   : theme::kPrimary));
    ImGui::ProgressBar(used, ImVec2(-1.0f, 18.0f), overlay);
    ImGui::PopStyleColor();
    ImGui::Separator();
    if (chat.usageTotal.requests == 0) {
        ImGui::TextDisabled("还没有 usage 事件。运行一次任务后，这里会显示每模型 / 每任务 / 每工具明细。");
    } else {
        if (ImGui::BeginTabBar("##usage_tabs")) {
            if (ImGui::BeginTabItem("每模型")) {
                drawAggTable("##by_model", "模型", chat.usageByModel);
                ImGui::EndTabItem();
            }
            if (ImGui::BeginTabItem("每任务")) {
                drawAggTable("##by_task", "任务", chat.usageByTask);
                ImGui::EndTabItem();
            }
            if (ImGui::BeginTabItem("每工具")) {
                drawAggTable("##by_tool", "工具", chat.usageByTool);
                ImGui::EndTabItem();
            }
            if (ImGui::BeginTabItem("每模型条形图")) {
                for (const auto& entry : chat.usageByModel) {
                    const float fraction =
                        chat.usageTotal.total() > 0
                            ? (float)entry.second.total() / (float)chat.usageTotal.total()
                            : 0.0f;
                    ImGui::Text("%s", entry.first.c_str());
                    ImGui::SameLine(220.0f);
                    ImGui::ProgressBar(fraction, ImVec2(300.0f, 14.0f));
                    ImGui::SameLine();
                    ImGui::Text("%lld", entry.second.total());
                }
                ImGui::EndTabItem();
            }
            ImGui::EndTabBar();
        }
    }
    ImGui::Separator();
    ImGui::TextDisabled("费用按 config.json 的 pricing（USD / 1M tokens）估算；缓存命中来自 10s 内同 region+prompt 复用。");
    ImGui::End();
}

void studioChatSubmitAsk(const std::string& answer) {
    StudioChat& chat = studioChat();
    {
        std::lock_guard<std::mutex> lock(chat.askMutex);
        chat.askAnswer = answer;
        chat.askPending = false;
    }
    chat.askCv.notify_all();
    PC_LOGI("studio", "ask answered: %s", truncateUtf8(answer, 80).c_str());
}

void studioChatSubmitPermission(const std::string& answer) {
    StudioChat& chat = studioChat();
    const std::string normalized = trim(answer);
    const std::string effective =
        normalized == "allow" || normalized == "allow-always" ? normalized : std::string("deny");
    {
        std::lock_guard<std::mutex> lock(chat.askMutex);
        chat.permissionAnswer = effective;
        chat.permissionPending = false;
    }
    chat.askCv.notify_all();
    PC_LOGI("studio", "permission answered: %s", effective.c_str());
}

void studioChatStop(StudioApp& app) {
    (void)app;
    StudioChat& chat = studioChat();
    if (!chat.running.load()) return;
    chat.stopRequested.store(true);
    chat.cancelRequested.store(true);                // AgentOptions::cancelFlag
    if (chat.runtime) {
        chat.runtime->requestCancel();               // cooperative cancel (reported as Cancelled)
        chat.runtime->requestStop();                 // belt-and-braces for older code paths
    }
    chat.stopping = true;
    chat.stoppingSinceMs = chatNowMs();
    chat.scrollToBottomRequested = true;
    PC_LOGI("studio", "chat run stop requested (waiting for the agent thread to cancel)");
}

bool studioChatBusy() {
    StudioChat& chat = studioChat();
    return chat.running.load();
}

// ================================================================ drawing ====
namespace {

void drawAvatar(ImU32 color, const char* letter, float radius) {
    ImVec2 pos = ImGui::GetCursorScreenPos();
    float y = pos.y + radius;
    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->AddCircleFilled(ImVec2(pos.x + radius, y), radius, color);
    ImFont* font = theme::fonts().body;
    float size = radius * 1.05f;
    ImVec2 ts = font->CalcTextSizeA(size, FLT_MAX, 0.0f, letter);
    dl->AddText(font, size, ImVec2(pos.x + radius - ts.x * 0.5f, y - ts.y * 0.5f),
                IM_COL32(255, 255, 255, 235), letter);
    ImGui::Dummy(ImVec2(radius * 2.0f, radius * 2.0f));
}

void drawUserEntry(const ChatEntry& entry) {
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const float avail = ImGui::GetContentRegionAvail().x;
    const float maxBubble = std::min(avail * 0.78f, 760.0f);
    ImVec2 textSize = ImGui::CalcTextSize(entry.text.c_str(), nullptr, false, maxBubble - 28.0f);
    float bubbleWidth = std::min(textSize.x + 28.0f, maxBubble);
    float bubbleHeight = textSize.y + 26.0f;
    float x = ImGui::GetCursorPosX() + avail - bubbleWidth - 4.0f;
    ImGui::SetCursorPosX(x);
    ImVec2 pos = ImGui::GetCursorScreenPos();
    if (!entry.thinkingLevel.empty() && entry.thinkingLevel != "medium") {
        const char* badge = entry.thinkingLevel == "high" ? "HIGH"
                            : entry.thinkingLevel == "low" ? "LOW"
                                                          : "OFF";
        ImFont* mono = theme::fonts().mono;
        float small = ImGui::GetFontSize() * 0.72f;
        ImVec2 ts = mono->CalcTextSizeA(small, FLT_MAX, 0.0f, badge);
        dl->AddRectFilled(ImVec2(pos.x - ts.x - 12.0f, pos.y + 2.0f),
                          ImVec2(pos.x - 4.0f, pos.y + ts.y + 6.0f),
                          theme::withAlpha(theme::kAccent, 40), 6.0f);
        dl->AddText(mono, small, ImVec2(pos.x - ts.x - 8.0f, pos.y + 3.0f), theme::kAccent, badge);
    }
    dl->AddRectFilled(pos, ImVec2(pos.x + bubbleWidth, pos.y + bubbleHeight),
                      theme::kUserBubble, 12.0f);
    dl->AddRectFilled(ImVec2(pos.x + bubbleWidth - 14.0f, pos.y + bubbleHeight - 10.0f),
                      ImVec2(pos.x + bubbleWidth - 2.0f, pos.y + bubbleHeight - 2.0f),
                      theme::kUserBubble, 6.0f);
    ImGui::SetCursorScreenPos(ImVec2(pos.x + 14.0f, pos.y + 12.0f));
    ImGui::PushTextWrapPos(pos.x + bubbleWidth - 14.0f);
    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1, 1, 1, 1));
    ImGui::TextUnformatted(entry.text.c_str());
    ImGui::PopStyleColor();
    ImGui::PopTextWrapPos();
    // timestamp below, right aligned
    ImGui::SetCursorPosY(ImGui::GetCursorPosY() + 3.0f);
    std::string time = entry.timestampMs > 0 ? clockString(entry.timestampMs).substr(0, 5) : "";
    if (!time.empty()) {
        ImGui::SetCursorPosX(ImGui::GetCursorPosX() + bubbleWidth - ImGui::CalcTextSize(time.c_str()).x);
        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(theme::kTextFaint));
        ImGui::TextUnformatted(time.c_str());
        ImGui::PopStyleColor();
    }
    ImGui::Dummy(ImVec2(0.0f, 4.0f));
}

void drawAssistantEntry(const ChatEntry& entry, bool showHeader) {
    if (trim(entry.text).empty()) return;  // tool-markup-only step: no empty header/bubble
    ImVec2 start = ImGui::GetCursorScreenPos();
    if (showHeader) {
        drawAvatar(theme::kPrimaryDim, "P", 11.0f);
        ImGui::SameLine(0.0f, 10.0f);
        ImGui::BeginGroup();
        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(theme::kText));
        ImGui::TextUnformatted("Paperclip");
        ImGui::PopStyleColor();
        ImGui::SameLine();
        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(theme::kTextFaint));
        ImGui::TextUnformatted(entry.timestampMs > 0
                                   ? clockString(entry.timestampMs).substr(0, 5).c_str()
                                   : "");
        ImGui::PopStyleColor();
    } else {
        // Continuation of the same assistant turn: no second avatar/title.
        ImGui::SetCursorPosX(ImGui::GetCursorPosX() + 34.0f);
        ImGui::BeginGroup();
    }
    float wrap = std::min(ImGui::GetContentRegionAvail().x - 34.0f, 1120.0f);
    ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + wrap);
    drawMarkdown(entry.text);
    ImGui::PopTextWrapPos();
    ImGui::EndGroup();
    (void)start;
    ImGui::Dummy(ImVec2(0.0f, 6.0f));
}

void drawThinkEntry(ChatEntry& entry) {
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const float x = ImGui::GetCursorPosX() + 34.0f;
    ImGui::SetCursorPosX(x);
    float width = ImGui::GetContentRegionAvail().x;
    bool hovered = false;
    bool clicked = false;
    if (entry.expanded) {
        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(theme::kTextFaint));
        ImGui::PushStyleColor(ImGuiCol_ChildBg, ImGui::ColorConvertU32ToFloat4(theme::kPanel));
        ImGui::PushStyleColor(ImGuiCol_Border, ImGui::ColorConvertU32ToFloat4(theme::kBorder));
        float height = ImGui::CalcTextSize(entry.text.c_str(), nullptr, false, width - 40.0f).y +
                       46.0f;
        ImVec2 thinkPos = ImGui::GetCursorScreenPos();
        ImGui::BeginChild("##think", ImVec2(width, height), ImGuiChildFlags_Border,
                          ImGuiWindowFlags_NoScrollbar);
        ImGui::GetWindowDrawList()->AddRectFilled(
            thinkPos, ImVec2(thinkPos.x + 3.0f, thinkPos.y + height),
            IM_COL32(120, 126, 140, 160), 2.0f);
        ImGui::PushFont(theme::fonts().body);
        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(theme::kTextDim));
        ImGui::TextUnformatted("思考");
        ImGui::SameLine();
        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(theme::kTextFaint));
        int thinkChars = 0;
        for (unsigned char c : entry.text)
            if ((c & 0xC0) != 0x80) ++thinkChars;
        ImGui::Text("· %d 字", thinkChars);
        ImGui::PopStyleColor();
        ImGui::SameLine();
        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(theme::kTextFaint));
        if (ImGui::SmallButton("收起")) entry.expanded = false;
        ImGui::PopStyleColor();
        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(theme::kTextFaint));
        ImGui::PushTextWrapPos(0.0f);
        ImGui::TextUnformatted(entry.text.c_str());
        ImGui::PopTextWrapPos();
        ImGui::PopStyleColor();
        ImGui::PopStyleColor();
        ImGui::PopFont();
        ImGui::EndChild();
        ImGui::PopStyleColor(3);
    } else {
        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(theme::kTextFaint));
        if (ImGui::SmallButton("展开思考过程")) entry.expanded = false;
        ImGui::PopStyleColor();
    }
    (void)hovered;
    (void)clicked;
    (void)dl;
    ImGui::Dummy(ImVec2(0.0f, 4.0f));
}

// Rich cards for the multi-agent / VLM tool calls (spawn / send / board_set /
// vlm / play). Falls back to the generic tool card when not matched.
void drawRichCard(ChatEntry& entry, const char* badge, ImU32 accent, const std::string& title,
                  const std::vector<std::pair<std::string, std::string>>& lines,
                  const std::string& body) {
    ImGui::PushID((int)(intptr_t)&entry);
    const float x = ImGui::GetCursorPosX() + 34.0f;
    ImGui::SetCursorPosX(x);
    const float width = ImGui::GetContentRegionAvail().x;
    float bodyHeight = 0.0f;
    if (entry.expanded && !body.empty()) {
        bodyHeight = ImGui::CalcTextSize(body.c_str(), nullptr, false, width - 28.0f).y + 18.0f;
    }
    float linesHeight =
        entry.expanded ? (float)lines.size() * ImGui::GetTextLineHeightWithSpacing() : 0.0f;
    float totalHeight = 32.0f + linesHeight + bodyHeight + 12.0f;
    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImGui::ColorConvertU32ToFloat4(theme::kCard));
    ImGui::BeginChild("##rich_card", ImVec2(width, totalHeight), ImGuiChildFlags_Border,
                      ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
    ImDrawList* dl = ImGui::GetWindowDrawList();
    ImVec2 pos = ImGui::GetCursorScreenPos();
    dl->AddRectFilled(pos, ImVec2(pos.x + 4.0f, pos.y + totalHeight - 16.0f), accent, 2.0f);
    ImGui::SetCursorScreenPos(ImVec2(pos.x + 12.0f, pos.y + 2.0f));
    ImGui::PushFont(theme::fonts().mono);
    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(accent));
    ImGui::TextUnformatted(badge);
    ImGui::PopStyleColor();
    ImGui::PopFont();
    ImGui::SameLine(0.0f, 8.0f);
    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(theme::kText));
    ImGui::TextUnformatted(truncateUtf8(title, 110).c_str());
    ImGui::PopStyleColor();
    ImGui::SameLine(ImGui::GetWindowContentRegionMax().x - 108.0f);
    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(theme::kTextFaint));
    ImGui::Text("%.0fms #%d", entry.durationMs, entry.step);
    ImGui::PopStyleColor();
    ImGui::SameLine();
    if (ImGui::SmallButton(entry.expanded ? "collapse" : "expand")) entry.expanded = !entry.expanded;
    if (entry.expanded) {
        for (const auto& line : lines) {
            ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(theme::kTextFaint));
            ImGui::TextUnformatted(line.first.c_str());
            ImGui::PopStyleColor();
            ImGui::SameLine(0.0f, 8.0f);
            ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(theme::kTextDim));
            ImGui::PushTextWrapPos(0.0f);
            ImGui::TextUnformatted(truncateUtf8(line.second, 500).c_str());
            ImGui::PopTextWrapPos();
            ImGui::PopStyleColor();
        }
        if (!body.empty()) {
            ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(theme::kTextDim));
            ImGui::PushTextWrapPos(0.0f);
            ImGui::TextUnformatted(truncateUtf8(body, 3000).c_str());
            ImGui::PopTextWrapPos();
            ImGui::PopStyleColor();
        }
    }
    ImGui::EndChild();
    ImGui::PopStyleColor();
    ImGui::Dummy(ImVec2(0.0f, 5.0f));
    ImGui::PopID();
}

std::string argOf(const ChatEntry& entry, const char* key) {
    auto it = entry.args.find(key);
    return it == entry.args.end() ? std::string() : it->second;
}

bool drawSpecialToolCard(ChatEntry& entry) {
    const std::string& name = entry.toolName;
    ImU32 accent = entry.ok ? theme::kAccent : theme::kDanger;
    if (name == "spawn") {
        std::string agentName = argOf(entry, "name");
        std::string role = argOf(entry, "role");
        std::string region = argOf(entry, "region");
        std::string title = "+ 创建 agent " + (agentName.empty() ? std::string("sub-agent") : agentName) +
                            " (" + (role.empty() ? "recon" : role) + ")";
        if (!region.empty()) title += "  区域 " + region;
        std::vector<std::pair<std::string, std::string>> lines;
        if (!argOf(entry, "goal").empty()) lines.push_back({"goal", argOf(entry, "goal")});
        if (!argOf(entry, "model").empty()) lines.push_back({"model", argOf(entry, "model")});
        if (!argOf(entry, "ui").empty()) lines.push_back({"ui", argOf(entry, "ui")});
        drawRichCard(entry, "spawn", theme::kPrimary, title, lines, entry.observation);
        return true;
    }
    if (name == "send") {
        std::string from = argOf(entry, "from");
        std::string to = argOf(entry, "to");
        std::string text = argOf(entry, "text");
        if (text.empty()) text = entry.observation;
        std::string title = (from.empty() ? "agent" : from) + " -> " +
                            (to.empty() ? std::string("broadcast") : to);
        drawRichCard(entry, "send", theme::kAccent, title, {}, text);
        return true;
    }
    if (name == "board_set") {
        std::string key = argOf(entry, "key");
        std::string value = argOf(entry, "value");
        drawRichCard(entry, "board", theme::kSuccess, "board_set " + key,
                     {{"value", value}}, entry.observation);
        return true;
    }
    if (name == "vlm") {
        std::string model = argOf(entry, "model");
        std::string region = argOf(entry, "region");
        double latency = 0;
        int promptTokens = 0;
        int completionTokens = 0;
        bool localFallback = false;
        if (!entry.dataJson.empty()) {
            try {
                nlohmann::json data = nlohmann::json::parse(entry.dataJson);
                if (model.empty()) model = data.value("model", std::string());
                latency = data.value("latency_ms", 0.0);
                promptTokens = data.value("prompt_tokens", 0);
                completionTokens = data.value("completion_tokens", 0);
                localFallback = data.value("local_fallback", false);
            } catch (...) {
            }
        }
        if (model.empty()) model = localFallback ? "local" : "qwen-vl";
        char title[320];
        snprintf(title, sizeof(title), "VLM[%s]  %.0fms  %d+%d tok%s%s%s", model.c_str(), latency,
                 promptTokens, completionTokens, localFallback ? "  local-fallback" : "",
                 region.empty() ? "" : "  区域 ", region.c_str());
        std::vector<std::pair<std::string, std::string>> lines;
        std::string prompt = argOf(entry, "prompt");
        if (prompt.empty()) prompt = entry.argsSummary;
        if (!prompt.empty()) lines.push_back({"prompt", prompt});
        drawRichCard(entry, "VLM", localFallback ? theme::kWarn : theme::kAccent, title, lines,
                     entry.observation);
        return true;
    }
    if (name == "play") {
        std::string fps = argOf(entry, "fps");
        std::string actions = argOf(entry, "actions");
        std::string first = argOf(entry, "first_reaction_ms");
        std::string title = "play 序列";
        if (!fps.empty()) title += "  fps=" + fps;
        if (!actions.empty()) title += "  actions=" + actions;
        if (!first.empty()) title += "  首次反应=" + first + "ms";
        drawRichCard(entry, "play", theme::kWarn, title, {}, entry.observation);
        return true;
    }
    if (name == "wait") {
        drawRichCard(entry, "wait", theme::kTextDim,
                     "wait " + argOf(entry, "until") + " " + argOf(entry, "timeout_ms"), {},
                     entry.observation);
        return true;
    }
    return false;
}

void drawToolEntry(ChatEntry& entry) {
    if (drawSpecialToolCard(entry)) return;
    ImGui::PushID((int)(intptr_t)&entry);
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const float x = ImGui::GetCursorPosX() + 34.0f;
    ImGui::SetCursorPosX(x);
    float width = ImGui::GetContentRegionAvail().x;
    ImU32 stateColor = entry.pending ? theme::kWarn : (entry.ok ? theme::kSuccess : theme::kDanger);
    float headerHeight = 26.0f;
    float bodyHeight = 0.0f;
    float obsWidth = width - 28.0f;
    if (entry.expanded && !entry.observation.empty()) {
        ImGui::PushFont(theme::fonts().mono);
        bodyHeight = ImGui::CalcTextSize(entry.observation.c_str(), nullptr, false, obsWidth).y +
                     34.0f;
        ImGui::PopFont();
    }
    float totalHeight = headerHeight + bodyHeight + 16.0f;
    ImVec2 cardPos = ImGui::GetCursorScreenPos();
    const bool cardHovered =
        ImGui::IsMouseHoveringRect(cardPos, ImVec2(cardPos.x + width, cardPos.y + totalHeight));
    ImGui::PushStyleColor(ImGuiCol_ChildBg,
                          ImGui::ColorConvertU32ToFloat4(cardHovered ? theme::kCardHover
                                                                    : theme::kCard));
    ImGui::PushStyleColor(ImGuiCol_Border,
                          ImGui::ColorConvertU32ToFloat4(
                              entry.ok ? (entry.pending ? theme::kWarn
                                                        : IM_COL32(52, 70, 58, 255))
                                       : IM_COL32(96, 48, 48, 255)));
    ImGui::BeginChild("##toolcard", ImVec2(width, totalHeight), ImGuiChildFlags_Border,
                      ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
    ImVec2 pos = ImGui::GetCursorScreenPos();
    dl->AddRectFilled(ImVec2(pos.x, pos.y), ImVec2(pos.x + 4.0f, pos.y + totalHeight - 16.0f),
                      stateColor, 2.0f);
    dl->AddCircleFilled(ImVec2(pos.x + 12.0f, pos.y + 8.0f), 4.0f, stateColor);
    // header row
    ImGui::SetCursorScreenPos(ImVec2(pos.x + 18.0f, pos.y));
    ImGui::PushFont(theme::fonts().mono);
    char header[256];
    snprintf(header, sizeof(header), "%s", entry.toolName.empty() ? "tool" : entry.toolName.c_str());
    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(theme::kText));
    ImGui::TextUnformatted(header);
    ImGui::PopStyleColor();
    ImGui::PopFont();
    ImGui::SameLine();
    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(stateColor));
    ImGui::TextUnformatted(entry.pending ? "running" : (entry.ok ? "ok" : "fail"));
    ImGui::PopStyleColor();
    if (!entry.argsSummary.empty()) {
        ImGui::SameLine();
        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(theme::kTextFaint));
        ImGui::PushFont(theme::fonts().mono);
        ImGui::TextUnformatted(truncateUtf8(entry.argsSummary, 90).c_str());
        ImGui::PopFont();
        ImGui::PopStyleColor();
    }
    // right side: duration + expand toggle
    char right[64];
    snprintf(right, sizeof(right), "%.0fms #%d", entry.durationMs, entry.step);
    ImGui::SameLine(ImGui::GetWindowContentRegionMax().x - 116.0f);
    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(theme::kTextFaint));
    ImGui::TextUnformatted(right);
    ImGui::PopStyleColor();
    ImGui::SameLine();
    if (ImGui::SmallButton(entry.expanded ? "collapse" : "expand")) entry.expanded = !entry.expanded;
    if (entry.expanded && !entry.observation.empty()) {
        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(theme::kTextDim));
        ImGui::PushFont(theme::fonts().mono);
        ImGui::PushTextWrapPos(0.0f);
        ImGui::TextUnformatted(entry.observation.c_str());
        ImGui::PopTextWrapPos();
        ImGui::PopFont();
        ImGui::PopStyleColor();
    }
    ImGui::EndChild();
    ImGui::PopStyleColor(2);
    ImGui::Dummy(ImVec2(0.0f, 7.0f));
    ImGui::PopID();
}

void drawSystemEntry(const ChatEntry& entry) {
    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(theme::kTextFaint));
    ImVec2 pos = ImGui::GetCursorScreenPos();
    float width = ImGui::GetContentRegionAvail().x;
    float textWidth = ImGui::CalcTextSize(entry.text.c_str()).x;
    if (textWidth < width - 40.0f) {
        ImGui::SetCursorPosX(ImGui::GetCursorPosX() + (width - textWidth) * 0.5f);
    }
    ImGui::PushTextWrapPos(0.0f);
    ImGui::TextUnformatted(entry.text.c_str());
    ImGui::PopTextWrapPos();
    ImGui::PopStyleColor();
    (void)pos;
    ImGui::Dummy(ImVec2(0.0f, 3.0f));
}

void drawEntry(ChatEntry& entry, bool showAssistantHeader) {
    switch (entry.role) {
        case ChatRole::User: drawUserEntry(entry); break;
        case ChatRole::Assistant: drawAssistantEntry(entry, showAssistantHeader); break;
        case ChatRole::Think: drawThinkEntry(entry); break;
        case ChatRole::Tool:
        case ChatRole::Command: drawToolEntry(entry); break;
        case ChatRole::Error:
            ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(theme::kDanger));
            ImGui::PushTextWrapPos(0.0f);
            ImGui::TextUnformatted(entry.text.c_str());
            ImGui::PopTextWrapPos();
            ImGui::PopStyleColor();
            break;
        case ChatRole::System: drawSystemEntry(entry); break;
    }
}

void drawEmptyState(StudioApp& app) {
    ImVec2 avail = ImGui::GetContentRegionAvail();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const float blockWidth = std::min(std::max(360.0f, avail.x - 60.0f), 620.0f);
    const float blockX = ImGui::GetCursorPosX() + std::max(0.0f, (avail.x - blockWidth) * 0.5f);
    ImGui::Dummy(ImVec2(0.0f, std::max(10.0f, avail.y * 0.06f)));
    ImGui::SetCursorPosX(blockX + blockWidth * 0.5f - 30.0f);
    const ImVec2 logoCenter(ImGui::GetCursorScreenPos().x + 30.0f,
                            ImGui::GetCursorScreenPos().y + 30.0f);
    dl->AddCircleFilled(logoCenter, 28.0f,
                        theme::withAlpha(theme::kPrimary, theme::isLight() ? 230 : 120));
    dl->AddCircle(logoCenter, 28.0f, theme::withAlpha(theme::kPrimary, 220), 40, 2.0f);
    ImFont* font = theme::fonts().title;
    ImVec2 ts = font->CalcTextSizeA(26.0f, FLT_MAX, 0.0f, "P");
    dl->AddText(font, 26.0f, ImVec2(logoCenter.x - ts.x * 0.5f, logoCenter.y - ts.y * 0.5f),
                IM_COL32(255, 255, 255, 235), "P");
    ImGui::Dummy(ImVec2(0.0f, 66.0f));
    auto centeredText = [&](ImFont* f, float size, ImU32 color, const char* text) {
        ImVec2 t = f->CalcTextSizeA(size, FLT_MAX, 0.0f, text);
        ImGui::SetCursorPosX(ImGui::GetCursorPosX() + std::max(0.0f, (avail.x - t.x) * 0.5f));
        ImGui::PushFont(f);
        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(color));
        ImGui::TextUnformatted(text);
        ImGui::PopStyleColor();
        ImGui::PopFont();
    };
    centeredText(theme::fonts().title, 20.0f, theme::kText, "Paperclip Agent 工作台");
    centeredText(theme::fonts().body, 14.0f, theme::kTextFaint, "Beta " PC_VERSION " · 工作流工作台");
    centeredText(theme::fonts().body, 15.0f, theme::kTextDim,
                 "看屏幕 · 操作窗口 · 执行命令 · 读写文件 · 联网搜索");
    {
        // Effective model status: users should see whether the agent can actually
        // answer before typing a goal.
        std::string providerId;
        std::string modelId;
        bool hasKey = false;
        if (const ModelConfig* routed = app.config().route("chat")) {
            modelId = routed->model;
            for (const auto& kv : app.config().providers()) {
                for (const std::string& candidate : kv.second.models) {
                    if (candidate == routed->model) {
                        providerId = kv.first;
                        hasKey = !kv.second.apiKey.empty() || kv.second.local;
                        break;
                    }
                }
                if (!providerId.empty()) break;
            }
        }
        std::string line;
        ImU32 color = theme::kWarn;
        if (!modelId.empty() && hasKey) {
            line = "模型：" + (providerId.empty() ? modelId : providerId + "/" + modelId) +
                   " · 已配置，可直接开始";
            color = theme::kSuccess;
        } else if (!modelId.empty()) {
            line = "模型：" + modelId + " · 未配置 Key（设置 → API 填入 Key 后再试）";
        } else {
            line = "模型未配置：打开 设置 → API 填入 Key（如 DeepSeek）后开始";
        }
        centeredText(theme::fonts().body, 13.0f, color, line.c_str());
        centeredText(theme::fonts().body, 12.5f, theme::kTextFaint,
                     "能力：web_search 联网 · http_fetch 抓网页 · run/shell 命令 · UIA/OCR 看屏 · 读写文件");
    }
    ImGui::Dummy(ImVec2(0.0f, 12.0f));

    // Clickable task templates: users should not have to guess what the agent can do.
    struct HomeTemplate {
        const char* icon;   // single ASCII glyph inside a 22px rounded badge
        const char* title;
        const char* desc;
        const char* prompt;
    };
    static const HomeTemplate kTemplates[] = {
        {"R", "搜索最新信息（联网）", "联网搜索并给出带来源链接的总结", 
         "请联网搜索「最新 AI 新闻」，给出带来源链接的 5 条要点总结。"},
        {"F", "整理本地文件", "列出下载目录并给出归类建议（不会直接动文件）",
         "帮我整理下载文件夹：列出最新的 20 个文件，并按类型给出归类建议（先不要移动文件）。"},
        {"W", "看屏幕 / 操作窗口", "读取当前窗口元素并执行点击/输入",
         "看一下当前前台窗口，列出可操作元素，并帮我打开设置关闭高对比度。"},
        {"C", "写代码 / 运行测试", "定位问题、改代码并运行测试",
         "在项目里找一个小 bug 并修复，然后运行相关单元测试，把结果告诉我。"},
    };
    float y = ImGui::GetCursorPosY();
    for (int i = 0; i < (int)(sizeof(kTemplates) / sizeof(kTemplates[0])); ++i) {
        const HomeTemplate& item = kTemplates[i];
        ImGui::SetCursorPos(ImVec2(blockX, y));
        ImGui::PushID(i);
        ImGui::PushStyleColor(ImGuiCol_NavHighlight, IM_COL32(0, 0, 0, 0));
        const ImVec2 cardPos = ImGui::GetCursorScreenPos();
        const bool clicked = ImGui::InvisibleButton("##template", ImVec2(blockWidth, 50.0f));
        const bool hovered = ImGui::IsItemHovered();
        dl->AddRectFilled(cardPos, ImVec2(cardPos.x + blockWidth, cardPos.y + 50.0f),
                          hovered ? theme::kCardHover : theme::kCard, 8.0f);
        dl->AddRect(cardPos, ImVec2(cardPos.x + blockWidth, cardPos.y + 50.0f),
                    theme::kBorder, 8.0f);
        // 22px icon badge, vertically centred with the title line so rows keep
        // their height and icons never look oversized/off-baseline.
        const float iconSize = 20.0f;
        const float iconX = cardPos.x + 13.0f;
        const float iconY = cardPos.y + 8.0f;
        dl->AddRectFilled(ImVec2(iconX, iconY), ImVec2(iconX + iconSize, iconY + iconSize),
                          hovered ? theme::kAccent : theme::withAlpha(theme::kPrimary, 200), 6.0f);
        ImFont* iconFont = theme::fonts().title;
        const ImVec2 iconTextSize = iconFont->CalcTextSizeA(12.0f, FLT_MAX, 0.0f, item.icon);
        dl->AddText(iconFont, 12.0f,
                    ImVec2(iconX + (iconSize - iconTextSize.x) * 0.5f,
                           iconY + (iconSize - iconTextSize.y) * 0.5f - 0.5f),
                    IM_COL32(255, 255, 255, 255), item.icon);
        const float textX = iconX + iconSize + 10.0f;
        dl->AddText(theme::fonts().body, 15.0f, ImVec2(textX, cardPos.y + 7.0f), theme::kText,
                    item.title);
        dl->AddText(theme::fonts().body, 12.5f, ImVec2(textX, cardPos.y + 27.0f),
                    theme::kTextDim, item.desc);
        if (clicked) {
            snprintf(studioChat().input, sizeof(studioChat().input), "%s", item.prompt);
            studioChat().inputFocusRequested = true;
        }
        ImGui::PopID();
        y += 56.0f;
    }
    ImGui::SetCursorPosY(y + 2.0f);
    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(theme::kTextFaint));
    ImGui::PushTextWrapPos(blockX + blockWidth);
    ImGui::SetCursorPosX(blockX);
    ImGui::TextUnformatted("点上面的模板会直接填入输入框；也可以直接输入任务。Enter 发送 / Shift+Enter 换行。");
    ImGui::SetCursorPosX(blockX);
    ImGui::TextUnformatted("联网搜索需要模型可用且网络可达；无网络时 Agent 会改用本地信息并说明。");
    ImGui::SetCursorPosX(blockX);
    ImGui::TextUnformatted("左侧「工作流」还有 Research / 文件整理 / 软件操作 / 编码测试 4 个模板。");
    ImGui::PopTextWrapPos();
    ImGui::PopStyleColor();
    (void)app;
}

// ------------------------------------------------------------ top bar ----
}  // namespace

// ---------------------------------------------------- composer model picker --
// Lists every configured model (language + vision, grouped by provider) with a
// cached health probe (diag.h). Uncallable models are hidden, with a toggle to
// show them so the list never goes empty on an offline machine.
struct ModelHealthCache {
    std::mutex mutex;
    std::map<std::string, ModelProbeResult> results;   // "provider/model" -> result
    std::atomic<bool> probing{false};
    double checkedMs = 0;
};
ModelHealthCache g_modelHealth;

bool modelProbeFresh() { return chatNowMs() - g_modelHealth.checkedMs < 120000.0; }

void startModelHealthProbe(StudioApp& app) {
    if (g_modelHealth.probing.load() || modelProbeFresh()) return;
    g_modelHealth.probing.store(true);
    g_modelHealth.checkedMs = chatNowMs();
    struct Entry {
        std::string provider;
        std::string model;
    };
    std::vector<Entry> entries;
    for (const auto& kv : app.config().providers()) {
        for (const std::string& model : kv.second.models) entries.push_back({kv.first, model});
    }
    if (entries.size() > 16) entries.resize(16);  // keep the probe cheap
    Config configCopy = app.config();
    std::thread([entries, configCopy]() {
        for (const Entry& entry : entries) {
            ModelProbeResult result =
                probeModelEndpoint(configCopy, entry.provider, entry.model, 3);
            std::lock_guard<std::mutex> lock(g_modelHealth.mutex);
            g_modelHealth.results[entry.provider + "/" + entry.model] = result;
        }
        g_modelHealth.probing.store(false);
        PC_LOGI("studio", "model health probe finished (%d models)", (int)entries.size());
    }).detach();
}

std::string modelHealthLabel(const ModelProbeResult* result, ImU32* color) {
    if (result == nullptr || !result->checked) {
        *color = theme::kTextFaint;
        return "未验证";
    }
    if (result->ok) {
        char buffer[64];
        snprintf(buffer, sizeof(buffer), "可用 · %.0fms", result->latencyMs);
        *color = theme::kSuccess;
        return buffer;
    }
    char buffer[96];
    snprintf(buffer, sizeof(buffer), "不可用 · %s",
             result->category.empty() ? "error" : result->category.c_str());
    *color = theme::kDanger;
    return buffer;
}

void saveThemePreference(StudioApp& app, theme::ThemeMode mode) {
    theme::setThemeMode(mode);
    Config& config = app.config();
    config.setOption("studio_theme", mode == theme::ThemeMode::Light
                                         ? "light"
                                         : (mode == theme::ThemeMode::Dark ? "dark" : "system"));
    ConfigStore store(config);
    if (!store.save()) PC_LOGW("studio", "theme preference save failed");
    theme::toast(std::string("主题: ") + theme::themeModeName(mode));
}

std::string formatTokenCount(long long total) {
    char buffer[40];
    if (total >= 1000000000000LL) {
        snprintf(buffer, sizeof(buffer), "%.1fT", (double)total / 1e12);
    } else if (total >= 1000000000LL) {
        snprintf(buffer, sizeof(buffer), "%.1fB", (double)total / 1e9);
    } else if (total >= 1000000LL) {
        snprintf(buffer, sizeof(buffer), "%.1fM", (double)total / 1e6);
    } else if (total >= 1000LL) {
        snprintf(buffer, sizeof(buffer), "%.1fk", (double)total / 1e3);
    } else {
        snprintf(buffer, sizeof(buffer), "%lld", total);
    }
    return buffer;
}

std::pair<std::string, std::string> topbarResolveModel(StudioApp& app, const std::string& task) {
    std::pair<std::string, std::string> result{"", ""};
    auto tier = app.config().tiers().find(task);
    if (tier != app.config().tiers().end() && tier->second.valid()) {
        result.first = tier->second.providerId;
        result.second = tier->second.model;
        return result;
    }
    const ModelConfig* model = app.config().route(task);
    if (model == nullptr && task == "vision") model = app.config().anyVision();
    if (model == nullptr && task == "chat") model = app.config().anyText();
    if (model != nullptr) {
        result.second = model->model;
        for (const auto& kv : app.config().providers()) {
            for (const std::string& candidate : kv.second.models) {
                if (candidate == model->model) {
                    result.first = kv.first;
                    break;
                }
            }
            if (!result.first.empty()) break;
        }
    }
    return result;
}

ImU32 topbarModelDot(const std::string& provider, const std::string& model) {
    if (model.empty()) return theme::kDanger;
    std::lock_guard<std::mutex> lock(g_modelHealth.mutex);
    auto it = g_modelHealth.results.find(provider + "/" + model);
    if (it == g_modelHealth.results.end() || !it->second.checked) return theme::kTextFaint;
    return it->second.ok ? theme::kSuccess : theme::kDanger;
}

void drawTopbarStatusChip(ImDrawList* dl, ImVec2 pos, float width, const char* label,
                          const char* value, ImU32 dotColor, const char* tooltip) {
    ImGui::SetCursorScreenPos(pos);
    ImGui::InvisibleButton((std::string("##chip_") + label).c_str(), ImVec2(width, 30.0f));
    const bool hovered = ImGui::IsItemHovered();
    dl->AddRectFilled(pos, ImVec2(pos.x + width, pos.y + 30.0f),
                      hovered ? theme::kCardHover : theme::kCard, 8.0f);
    dl->AddRect(pos, ImVec2(pos.x + width, pos.y + 30.0f), theme::kBorder, 8.0f);
    dl->AddCircleFilled(ImVec2(pos.x + 12.0f, pos.y + 15.0f), 4.0f, dotColor);
    ImFont* font = theme::fonts().body;
    float small = ImGui::GetFontSize() * 0.78f;
    dl->AddText(font, small, ImVec2(pos.x + 21.0f, pos.y + 4.0f), theme::kTextFaint, label);
    dl->AddText(font, ImGui::GetFontSize() * 0.86f, ImVec2(pos.x + 21.0f, pos.y + 12.0f),
                theme::kText, value);
    if (tooltip != nullptr && hovered) ImGui::SetTooltip("%s", tooltip);
}

// Hand-drawn gear icon button (avoids missing-glyph tofu for ⚙).
bool drawGearButton(const char* label, ImVec2 size) {
    ImVec2 pos = ImGui::GetCursorScreenPos();
    const bool clicked = ImGui::InvisibleButton("##gear_settings", size);
    const bool hovered = ImGui::IsItemHovered();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->AddRectFilled(pos, ImVec2(pos.x + size.x, pos.y + size.y),
                      hovered ? theme::kCardHover : theme::kCard, 8.0f);
    dl->AddRect(pos, ImVec2(pos.x + size.x, pos.y + size.y), theme::kBorder, 8.0f);
    const ImVec2 center(pos.x + 16.0f, pos.y + size.y * 0.5f);
    const ImU32 color = hovered ? theme::kAccent : theme::kTextDim;
    dl->AddCircle(center, 6.0f, color, 16, 1.6f);
    dl->AddCircleFilled(center, 2.0f, color, 10);
    for (int i = 0; i < 8; ++i) {
        const float angle = (float)i * 3.14159265f / 4.0f;
        const ImVec2 inner(center.x + std::cos(angle) * 6.5f, center.y + std::sin(angle) * 6.5f);
        const ImVec2 outer(center.x + std::cos(angle) * 9.5f, center.y + std::sin(angle) * 9.5f);
        dl->AddLine(inner, outer, color, 1.6f);
    }
    ImFont* font = theme::fonts().body;
    dl->AddText(font, ImGui::GetFontSize() * 0.92f,
                ImVec2(pos.x + 28.0f, pos.y + (size.y - ImGui::GetFontSize() * 0.92f) * 0.5f),
                hovered ? theme::kText : theme::kTextDim, label);
    return clicked;
}

void drawStudioTopBar(StudioApp& app) {
    StudioChat& chat = studioChat();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    ImVec2 pos = ImGui::GetCursorScreenPos();
    const float height = 52.0f;
    const float width = ImGui::GetContentRegionAvail().x;
    dl->AddRectFilled(pos, ImVec2(pos.x + width, pos.y + height), theme::kPanel);
    dl->AddLine(ImVec2(pos.x, pos.y + height), ImVec2(pos.x + width, pos.y + height),
                theme::kBorder, 1.0f);
    // --- identity: branding logo + title/subtitle -----------------------------
    {
        StudioBackend* backend = studioBackend();
        const ImTextureID logoTex =
            backend != nullptr ? (ImTextureID)(intptr_t)backend->logoSrv : (ImTextureID)nullptr;
        if (logoTex != nullptr) {
            ImGui::SetCursorScreenPos(ImVec2(pos.x + 10.0f, pos.y + 10.0f));
            ImGui::Image(logoTex, ImVec2(32.0f, 32.0f));
        } else {
            dl->AddCircleFilled(ImVec2(pos.x + 24.0f, pos.y + 26.0f), 14.0f,
                                theme::withAlpha(theme::kPrimary, theme::isLight() ? 42 : 150));
            dl->AddCircleFilled(ImVec2(pos.x + 24.0f, pos.y + 26.0f), 6.0f, theme::kPrimary);
        }
    }
    dl->AddCircleFilled(ImVec2(pos.x + 36.0f, pos.y + 15.0f), 3.5f,
                        chat.running.load() ? theme::kAccent
                                            : (chat.state == AgentState::Failed ? theme::kDanger
                                                                                : theme::kSuccess));
    ImGui::SetCursorScreenPos(ImVec2(pos.x + 46.0f, pos.y + 5.0f));
    ImGui::PushFont(theme::fonts().title);
    ImGui::TextUnformatted(chat.sessionTitle.c_str());
    ImGui::PopFont();
    ImGui::SetCursorScreenPos(ImVec2(pos.x + 46.0f, pos.y + 31.0f));
    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(theme::kTextFaint));
    ImGui::TextUnformatted("Paperclip Studio · Beta " PC_VERSION);
    ImGui::PopStyleColor();

    // Health probes are cheap/cached; kick them off once so the dots are useful.
    static bool probesStarted = false;
    if (!probesStarted) {
        probesStarted = true;
        startModelHealthProbe(app);
    }

    // --- three status chips: language model / vision model / tokens -----------
    const auto language = chat.selectedModel.empty() ? topbarResolveModel(app, "chat")
                                                    : std::make_pair(chat.selectedProvider,
                                                                     chat.selectedModel);
    const auto vision = topbarResolveModel(app, "vision");
    char languageLabel[96];
    snprintf(languageLabel, sizeof(languageLabel), "%s",
             language.second.empty() ? "未配置" : truncateUtf8(language.second, 18).c_str());
    char visionLabel[96];
    snprintf(visionLabel, sizeof(visionLabel), "%s",
             vision.second.empty() ? "未配置" : truncateUtf8(vision.second, 18).c_str());
    const long long sessionTokens =
        (long long)(chat.sessionUsage.prompt + chat.sessionUsage.completion);
    const std::string tokenLabel = formatTokenCount(sessionTokens);
    char languageTip[320];
    snprintf(languageTip, sizeof(languageTip), "语言模型: %s / %s%s（点 ... 菜单 → 模型覆盖 可切换）",
             language.first.empty() ? "auto" : language.first.c_str(), language.second.c_str(),
             chat.selectedModel.empty() ? "（分级路由）" : "（手动覆盖）");
    char visionTip[256];
    snprintf(visionTip, sizeof(visionTip), "视觉模型: %s / %s", vision.first.c_str(),
             vision.second.c_str());
    char tokenTip[256];
    snprintf(tokenTip, sizeof(tokenTip),
             "本会话 tokens: %lld（输入 %lld + 输出 %lld）\n今日: %lld", sessionTokens,
             chat.sessionUsage.prompt, chat.sessionUsage.completion,
             (long long)(chat.todayUsage.prompt + chat.todayUsage.completion));
    // Chips are responsive: at 1440px they must never slide under the settings /
    // overflow buttons on the right.
    const float chipGap = 8.0f;
    float rightReserve = 12.0f + 44.0f + chipGap + 88.0f + chipGap + 100.0f;
    if (chat.running.load()) rightReserve += 64.0f;
    const float chipsStart = pos.x + 340.0f;
    const float chipsLimit = pos.x + width - rightReserve;
    const float chipsSpace = std::max(0.0f, chipsLimit - chipsStart);
    float chipWidth = std::min(196.0f, std::max(116.0f, (chipsSpace - 132.0f - chipGap * 2.0f) * 0.5f));
    const bool showVisionChip = chipsSpace >= chipWidth * 2.0f + 132.0f + chipGap * 2.0f;
    const bool showTokenChip = chipsSpace >= chipWidth + 132.0f + chipGap;
    float chipX = chipsStart;
    drawTopbarStatusChip(dl, ImVec2(chipX, pos.y + 11.0f), chipWidth, "语言模型", languageLabel,
                         topbarModelDot(language.first, language.second), languageTip);
    chipX += chipWidth + chipGap;
    if (showVisionChip) {
        drawTopbarStatusChip(dl, ImVec2(chipX, pos.y + 11.0f), chipWidth, "视觉模型", visionLabel,
                             topbarModelDot(vision.first, vision.second), visionTip);
        chipX += chipWidth + chipGap;
    }
    if (showTokenChip)
        drawTopbarStatusChip(dl, ImVec2(chipX, pos.y + 11.0f), 132.0f, "Tokens",
                             tokenLabel.c_str(), theme::kPrimary, tokenTip);

    // --- right side: compact stop (only while running) + overflow menu --------
    float rightX = pos.x + width - 12.0f;
    ImGui::SetCursorScreenPos(ImVec2(rightX - 44.0f, pos.y + 12.0f));
    if (theme::ghostButton("...", ImVec2(44.0f, 28.0f))) ImGui::OpenPopup("##topbar_more");
    if (envStr("PC_STUDIO_TOPBAR_MENU") == "1") ImGui::OpenPopup("##topbar_more");
    rightX -= 52.0f;
    ImGui::SetCursorScreenPos(ImVec2(rightX - 92.0f, pos.y + 12.0f));
    if (drawGearButton("设置", ImVec2(88.0f, 28.0f))) studioOpenSettingsModal(1);
    if (ImGui::IsItemHovered()) ImGui::SetTooltip("更多：设置 / 主题 / 状态 / 权限");
    rightX -= 100.0f;
    if (chat.running.load()) {
        ImGui::SetCursorScreenPos(ImVec2(rightX - 76.0f, pos.y + 12.0f));
        if (theme::primaryButton(chat.stopping ? "停止中" : "停止", ImVec2(76.0f, 28.0f),
                                 !chat.stopping)) {
            studioChatStop(app);
        }
    }
    if (ImGui::BeginPopup("##topbar_more")) {
        ImGui::PushFont(theme::fonts().title);
        ImGui::TextUnformatted("Paperclip Studio");
        ImGui::PopFont();
        ImGui::SameLine();
        ImGui::TextDisabled("Beta " PC_VERSION);
        ImGui::Separator();
        if (ImGui::MenuItem("新建会话", "Ctrl+N")) studioChatNewSession(app, "");
        if (ImGui::MenuItem("设置", "Ctrl+,")) studioOpenSettingsModal(1);
        if (ImGui::MenuItem("Token 仪表盘")) chat.showTokenDashboard = true;
        ImGui::Separator();
        {
            const theme::ThemeMode mode = theme::themeMode();
            const std::string themeLabel =
                std::string("主题: ") + theme::themeModeName(mode) + "（点击切换）";
            if (ImGui::MenuItem(themeLabel.c_str())) {
                const theme::ThemeMode next =
                    mode == theme::ThemeMode::System
                        ? theme::ThemeMode::Dark
                        : (mode == theme::ThemeMode::Dark ? theme::ThemeMode::Light
                                                          : theme::ThemeMode::System);
                saveThemePreference(app, next);
            }
        }
        ImGui::MenuItem("实时画面", nullptr, &studioUi().showVisionLive);
        ImGui::MenuItem("显示右栏", nullptr, &chat.showRightPanel);
        ImGui::MenuItem("悬浮 HUD", nullptr, &chat.hudEnabled);
        ImGui::MenuItem("dry-run（不注入真实输入）", nullptr, &chat.dryRun);
        if (ImGui::MenuItem("打开 Permissions 面板")) {
            chat.pendingRightTab = "Permissions";
            chat.showRightPanel = true;
        }
        ImGui::Separator();
        const char* stateName = chat.running.load() ? "运行中" : agentStateName(chat.state);
        ImGui::TextDisabled("状态: %s · 步骤 %d · 工具 %d", stateName, chat.steps, chat.toolCalls);
        ImGui::TextDisabled("权限: %s · VLM: %s", chat.dryRun ? "dry-run" : "可写桌面",
                            vision.second.empty() ? "未配置" : "已配置");
        ImGui::TextDisabled("%s", chat.lastStatus.empty() ? "" : chat.lastStatus.c_str());
        ImGui::EndPopup();
    }
    ImGui::SetCursorScreenPos(ImVec2(pos.x, pos.y + height));
}
void drawStudioSidebar(StudioApp& app) {
    StudioChat& chat = studioChat();
    ImGui::Dummy(ImVec2(0.0f, 2.0f));
    theme::sectionTitle("工作区");
    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(theme::kTextDim));
    ImGui::PushFont(theme::fonts().mono);
    ImGui::PushTextWrapPos(0.0f);
    ImGui::TextUnformatted(truncateUtf8(chat.workspace, 120).c_str());
    ImGui::PopTextWrapPos();
    ImGui::PopFont();
    ImGui::PopStyleColor();
    ImGui::SameLine();
    if (ImGui::SmallButton("刷新")) studioWorkspaceRefresh();
    // workspace tree (dirs collapsed + first files)
    if (ImGui::CollapsingHeader("目录")) {
        for (size_t i = 0; i < chat.workspaceDirs.size() && i < 12; ++i) {
            ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(theme::kTextDim));
            ImGui::TextUnformatted(("+ " + chat.workspaceDirs[i]).c_str());
            ImGui::PopStyleColor();
        }
        for (size_t i = 0; i < chat.workspaceFiles.size() && i < 12; ++i) {
            const std::string& file = chat.workspaceFiles[i];
            if (ImGui::Selectable(file.c_str(), chat.previewPath == chat.workspace + "\\" + file)) {
                studioWorkspaceOpen(chat.workspace + "\\" + file);
            }
        }
    }
    theme::separatorY(4.0f);

    theme::sectionTitle("会话");
    ImGui::SameLine(ImGui::GetContentRegionMax().x - 34.0f);
    if (theme::ghostButton("+", ImVec2(28.0f, 22.0f))) studioChatNewSession(app, "");
    // Keep the session list compact so the Agent roster stays visible.
    ImGui::BeginChild("##session_list", ImVec2(0.0f, 168.0f), ImGuiChildFlags_None,
                      ImGuiWindowFlags_NoScrollbar);
    static bool deleteConfirmSeeded = false;
    for (const SessionMeta& session : chat.sessions) {
        bool active = session.id == chat.sessionId;
        const bool runningSession = chat.running.load() && session.id == chat.runSessionId;
        char sub[96];
        if (runningSession)
            snprintf(sub, sizeof(sub), "运行中 · %d tokens", session.tokens);
        else
            snprintf(sub, sizeof(sub), "%s · %d tokens", active ? "当前" : "已保存", session.tokens);
        const ImVec2 rowPos = ImGui::GetCursorScreenPos();
        const float rowWidth = ImGui::GetContentRegionAvail().x;
        const float rowHeight = 46.0f;
        const ImVec2 deleteMin(rowPos.x + rowWidth - 30.0f, rowPos.y + rowHeight * 0.5f - 9.0f);
        const bool mouseOnDelete =
            ImGui::IsMouseHoveringRect(deleteMin, ImVec2(deleteMin.x + 24.0f, deleteMin.y + 18.0f));
        if (theme::sidebarItem((session.title.empty() ? session.id : session.title).c_str(), active,
                               sub, nullptr) &&
            !mouseOnDelete) {
            studioChatSwitchSession(app, session.id);
        }
        if (ImGui::IsItemHovered()) {
            // hover toolbar: delete (disabled while this session is running)
            ImGui::SetCursorScreenPos(deleteMin);
            ImGui::PushStyleColor(ImGuiCol_Text,
                                  ImGui::ColorConvertU32ToFloat4(
                                      runningSession ? theme::kTextFaint : theme::kDanger));
            const bool clicked = ImGui::Button(runningSession ? "x" : "x", ImVec2(24.0f, 18.0f));
            ImGui::PopStyleColor();
            if (ImGui::IsItemHovered())
                ImGui::SetTooltip(runningSession ? "运行中，请先停止任务" : "删除会话");
            if (clicked) {
                if (runningSession) {
                    theme::toast("该会话正在运行，请先停止任务再删除", true);
                } else {
                    chat.pendingDeleteSession = session.id;
                    chat.pendingDeleteTitle =
                        session.title.empty() ? session.id : session.title;
                    chat.deleteConfirmOpen = true;
                }
            }
            if (ImGui::IsMouseClicked(ImGuiMouseButton_Right)) {
                if (runningSession) {
                    theme::toast("该会话正在运行，请先停止任务再删除", true);
                } else {
                    chat.pendingDeleteSession = session.id;
                    chat.pendingDeleteTitle =
                        session.title.empty() ? session.id : session.title;
                    chat.deleteConfirmOpen = true;
                }
            }
        }
        if (envStr("PC_STUDIO_DELETE_CONFIRM") == "1" && !deleteConfirmSeeded &&
            !runningSession && !active) {
            deleteConfirmSeeded = true;
            chat.pendingDeleteSession = session.id;
            chat.pendingDeleteTitle = session.title.empty() ? session.id : session.title;
            chat.deleteConfirmOpen = true;
        }
    }
    ImGui::EndChild();
    theme::separatorY(4.0f);

    // ---- lightweight workflow templates -----------------------------------
    theme::sectionTitle("工作流");
    {
        struct WorkflowEntry {
            const char* label;
            const char* hint;
            const char* goal;
        };
        static const WorkflowEntry kWorkflows[] = {
            {"Research · 调研",
             "联网检索 + 多来源交叉验证，结论带引用",
             "请做一次 Research 调研：1) 先列出要回答的子问题；2) 使用 web_search 搜索最新资料"
             "（需要先在 设置 → API → 联网搜索 配置搜索源，如 Tavily/Brave；没配 Key 时 Bing/DDG "
             "可能超时）；3) 对关键来源用 http_fetch 读取并交叉验证；4) 输出结论，逐条给出来源链接引用，"
             "并标注不确定的信息。"},
            {"文件整理",
             "扫描目录 → 分类方案 → 确认后执行",
             "请整理本地文件：先扫描目标目录（默认下载文件夹），列出文件类型/大小/时间统计，"
             "给出分层归类与命名方案；保留原文件、先不删除，等我确认后再执行移动/重命名。"},
            {"软件操作",
             "看屏 → 定位元素 → 点击/输入 → 验证",
             "请操作当前桌面软件：先读取前台窗口与可操作元素，说明你看到的控件与当前状态；"
             "然后逐步点击/输入，每一步后验证界面变化；遇到删除、支付、权限等风险操作先停下确认。"
             "目标：打开系统设置并关闭高对比度。"},
            {"编码测试",
             "定位 → 最小修复 → 跑测试 → 报告",
             "请在工作区做一次编码任务：定位相关文件与失败测试，先给出最小修复方案；"
             "然后修改代码并运行对应测试，输出修改文件列表、测试命令与通过/失败结果。"},
        };
        for (const WorkflowEntry& entry : kWorkflows) {
            if (theme::ghostButton(entry.label, ImVec2(-1.0f, 22.0f))) {
                snprintf(chat.input, sizeof(chat.input), "%s", entry.goal);
                chat.inputFocusRequested = true;
                theme::toast(std::string("已填入工作流目标：") + entry.label);
            }
            if (ImGui::IsItemHovered())
                ImGui::SetTooltip("%s\n\n点击填入输入框，可修改后发送。", entry.hint);
        }
    }
    theme::separatorY(4.0f);

    theme::sectionTitle("Agent");
    ImGui::SameLine(ImGui::GetContentRegionMax().x - 34.0f);
    if (theme::ghostButton("+", ImVec2(28.0f, 22.0f))) {
        chat.showAgentDialog = true;
    }
    {
        char sub[128];
        snprintf(sub, sizeof(sub), "主 Agent · %s · 步 %d",
                 chat.running.load() ? "运行中" : agentStateName(chat.state), chat.steps);
        theme::sidebarItem("agent-build", true, sub, nullptr);
    }
    drawAgentListRows(app);
    if (!studioTeam().selectedAgent.empty()) {
        if (theme::ghostButton("查看 Agent transcript", ImVec2(-1.0f, 24.0f))) {
            studioTeam().showAgentDetail = true;
        }
    }
    theme::separatorY(4.0f);

    // token stats block at the bottom
    ImGui::Dummy(ImVec2(0.0f, 2.0f));
    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImGui::ColorConvertU32ToFloat4(theme::kCard));
    ImGui::BeginChild("##token_stats", ImVec2(0.0f, 78.0f), ImGuiChildFlags_Border);
    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(theme::kTextDim));
    ImGui::TextUnformatted("Token 统计");
    ImGui::PopStyleColor();
    ImGui::PushFont(theme::fonts().mono);
    ImGui::Text("会话  %lld + %lld", (long long)(chat.sessionUsage.prompt),
                (long long)(chat.sessionUsage.completion));
    ImGui::Text("今日  %lld + %lld", (long long)(chat.todayUsage.prompt),
                (long long)(chat.todayUsage.completion));
    ImGui::PopFont();
    ImGui::TextDisabled("%d 次请求 · last %.0fms", chat.sessionUsage.requests,
                        chat.sessionUsage.lastLatencyMs);
    if (theme::ghostButton("打开 Token 仪表盘", ImVec2(150.0f, 22.0f)))
        chat.showTokenDashboard = true;
    ImGui::EndChild();
    ImGui::PopStyleColor();
    theme::separatorY(4.0f);
    if (theme::ghostButton("设置（Ctrl+,）", ImVec2(-1.0f, 26.0f)))
        studioOpenSettingsModal(1);
    (void)app;
}

// --------------------------------------------------- chat list virtualization
// 每帧对所有消息做 CalcTextSize 会在长会话里把 CPU 打满（滚动卡顿的主因）。
// 这里按"当前内容宽度"缓存每条消息的高度，只对可见区域 ± 一屏做真正绘制。
float estimateEntryHeight(ChatEntry& entry, float contentWidth) {
    if (entry.measureWidth == contentWidth && entry.measuredHeight > 0.0f)
        return entry.measuredHeight;
    const float wrap = std::max(120.0f, contentWidth - 34.0f);
    float height = 0.0f;
    switch (entry.role) {
        case ChatRole::User: {
            ImVec2 ts = ImGui::CalcTextSize(entry.text.c_str(), nullptr, false,
                                            std::min(contentWidth * 0.78f, 760.0f) - 28.0f);
            height = ts.y + 46.0f;
            break;
        }
        case ChatRole::Assistant: {
            ImVec2 ts = ImGui::CalcTextSize(entry.text.c_str(), nullptr, false, wrap);
            int fences = 0;
            for (size_t i = 0; i + 2 < entry.text.size(); ++i)
                if (entry.text.compare(i, 3, "```") == 0) ++fences;
            height = ts.y + 36.0f + (float)(fences / 2) * 26.0f;
            if (trim(entry.text).empty()) height = 0.0f;
            break;
        }
        case ChatRole::Think:
            height = entry.expanded
                         ? ImGui::CalcTextSize(entry.text.c_str(), nullptr, false, wrap).y + 46.0f
                         : 26.0f;
            break;
        case ChatRole::Tool:
        case ChatRole::Command: {
            height = 40.0f;
            if (entry.expanded && !entry.observation.empty()) {
                height += ImGui::CalcTextSize(entry.observation.c_str(), nullptr, false,
                                              wrap - 10.0f)
                              .y +
                          30.0f;
            }
            break;
        }
        case ChatRole::Error:
        case ChatRole::System:
        default: {
            height = ImGui::CalcTextSize(entry.text.c_str(), nullptr, false, wrap).y + 8.0f;
            break;
        }
    }
    entry.measureWidth = contentWidth;
    entry.measuredHeight = height <= 0.0f ? 0.0f : std::max(24.0f, height);
    return entry.measuredHeight;
}

// ---------------------------------------------------------- tool groups ------
// Consecutive collapsed tool calls render as one "本步 N 次工具" card; expanding
// it reveals one compact row per call (each row can expand the full card).
bool isToolEntry(const ChatEntry& entry) {
    return entry.role == ChatRole::Tool || entry.role == ChatRole::Command;
}

int toolGroupSpanAt(const std::vector<ChatEntry>& entries, int index) {
    if (index < 0 || index >= (int)entries.size()) return 1;
    if (!isToolEntry(entries[(size_t)index]) || entries[(size_t)index].expanded) return 1;
    int span = 1;
    while (index + span < (int)entries.size() &&
           isToolEntry(entries[(size_t)(index + span)]) &&
           !entries[(size_t)(index + span)].expanded) {
        ++span;
    }
    return span;
}

std::map<double, bool>& toolGroupExpandedState() {
    static std::map<double, bool> state;
    return state;
}

float estimateToolGroupHeight(std::vector<ChatEntry>& entries, int first, int span,
                              float contentWidth) {
    const bool expanded = toolGroupExpandedState()[entries[(size_t)first].timestampMs];
    if (!expanded) return 54.0f;
    float height = 58.0f;
    for (int i = first; i < first + span; ++i) {
        ChatEntry& entry = entries[(size_t)i];
        height += 30.0f;
        if (entry.expanded) height += estimateEntryHeight(entries[(size_t)i], contentWidth) + 4.0f;
    }
    return height;
}

void drawToolGroupCard(std::vector<ChatEntry>& entries, int first, int span) {
    const ChatEntry& head = entries[(size_t)first];
    bool& expanded = toolGroupExpandedState()[head.timestampMs];
    if (envStr("PC_STUDIO_TOOLGROUP_EXPAND") == "1") expanded = true;
    std::map<std::string, int> counts;
    double totalMs = 0.0;
    bool anyFailed = false;
    for (int i = first; i < first + span; ++i) {
        counts[entries[(size_t)i].toolName.empty() ? "tool" : entries[(size_t)i].toolName]++;
        totalMs += entries[(size_t)i].durationMs;
        if (!entries[(size_t)i].ok) anyFailed = true;
    }
    std::string summary;
    for (const auto& kv : counts) {
        if (!summary.empty()) summary += " · ";
        summary += kv.first + "×" + std::to_string(kv.second);
    }
    // Keep the title short enough for the left-aligned header + the right-side
    // 展开 button; measure in pixels because CJK/ASCII widths differ wildly.
    const float titleLimit =
        std::max(160.0f, ImGui::GetContentRegionAvail().x - 34.0f - 96.0f);
    std::string shortSummary = summary;
    char title[420];
    auto buildTitle = [&]() {
        snprintf(title, sizeof(title), "工具 · 本步 %d 次：%s · %.1fs", span,
                 shortSummary.c_str(), totalMs / 1000.0);
    };
    auto titlePixelWidth = [&]() {
        ImGui::PushFont(theme::fonts().mono);  // title is drawn with the mono font
        const float w = ImGui::CalcTextSize(title).x;
        ImGui::PopFont();
        return w;
    };
    buildTitle();
    while (titlePixelWidth() > titleLimit && shortSummary.size() > 8) {
        size_t cut = shortSummary.size() - 1;
        while (cut > 0 && (shortSummary[cut] & 0xC0) == 0x80) --cut;
        shortSummary.erase(cut);
        shortSummary += "...";
        buildTitle();
        if (shortSummary.size() > 3 && shortSummary.compare(shortSummary.size() - 3, 3, "...") == 0)
            shortSummary.erase(shortSummary.size() - 3);
    }
    {
        static std::set<double> loggedGroups;
        if (loggedGroups.insert(head.timestampMs).second) {
            PC_LOGI("studio", "[test] tool group span=%d steps=%d names=%s", span,
                    entries[(size_t)(first + span - 1)].step - head.step, summary.c_str());
        }
    }
    const float width = std::max(120.0f, ImGui::GetContentRegionAvail().x - 34.0f);
    ImGui::SetCursorPosX(ImGui::GetCursorPosX() + 34.0f);
    const float height = estimateToolGroupHeight(entries, first, span, width);
    ImVec2 cardPos = ImGui::GetCursorScreenPos();
    const bool hovered =
        ImGui::IsMouseHoveringRect(cardPos, ImVec2(cardPos.x + width, cardPos.y + 46.0f));
    ImGui::PushStyleColor(ImGuiCol_ChildBg,
                          ImGui::ColorConvertU32ToFloat4(hovered ? theme::kCardHover : theme::kCard));
    ImGui::PushStyleColor(
        ImGuiCol_Border,
        ImGui::ColorConvertU32ToFloat4(anyFailed ? IM_COL32(96, 48, 48, 255)
                                                 : theme::kBorder));
    ImGui::BeginChild("##tool_group", ImVec2(width, height), ImGuiChildFlags_Border,
                      ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
    ImDrawList* dl = ImGui::GetWindowDrawList();
    ImVec2 pos = ImGui::GetCursorScreenPos();
    const ImU32 stateColor = anyFailed ? theme::kDanger : theme::kSuccess;
    dl->AddRectFilled(ImVec2(pos.x, pos.y + 4.0f),
                      ImVec2(pos.x + 4.0f, pos.y + height - 14.0f), stateColor, 2.0f);
    dl->AddCircleFilled(ImVec2(pos.x + 14.0f, pos.y + 13.0f), 4.0f, stateColor);
    ImGui::SetCursorScreenPos(ImVec2(pos.x + 24.0f, pos.y + 2.0f));
    ImGui::PushFont(theme::fonts().mono);
    ImGui::TextUnformatted(title);
    ImGui::PopFont();
    ImGui::SameLine(ImGui::GetWindowContentRegionMax().x - 64.0f);
    if (theme::ghostButton(expanded ? "收起" : "展开", ImVec2(58.0f, 20.0f))) {
        expanded = !expanded;
        if (expanded) {
            // rows are compact until the user asks for one card's details
        }
    }
    if (expanded) {
        ImGui::Dummy(ImVec2(0.0f, 2.0f));
        for (int i = first; i < first + span; ++i) {
            ChatEntry& entry = entries[(size_t)i];
            ImGui::PushID((int)(intptr_t)&entry);
            const ImU32 dot = entry.pending ? theme::kWarn
                                            : (entry.ok ? theme::kSuccess : theme::kDanger);
            ImVec2 rowPos = ImGui::GetCursorScreenPos();
            dl->AddCircleFilled(ImVec2(rowPos.x + 8.0f, rowPos.y + 10.0f), 3.5f, dot);
            char row[360];
            snprintf(row, sizeof(row), "%s  %s  %.0fms",
                     entry.toolName.empty() ? "tool" : entry.toolName.c_str(),
                     truncateUtf8(entry.argsSummary, 60).c_str(), entry.durationMs);
            ImGui::SetCursorScreenPos(ImVec2(rowPos.x + 18.0f, rowPos.y));
            if (ImGui::Selectable(row, entry.expanded,
                                  ImGuiSelectableFlags_AllowDoubleClick,
                                  ImVec2(ImGui::GetContentRegionAvail().x - 18.0f, 24.0f))) {
                entry.expanded = !entry.expanded;
            }
            if (ImGui::IsItemHovered())
                ImGui::SetTooltip("点击展开/收起这条调用的完整参数与输出");
            if (entry.expanded) drawToolEntry(entry);
            ImGui::PopID();
        }
    }
    ImGui::EndChild();
    ImGui::PopStyleColor(2);
    ImGui::Dummy(ImVec2(0.0f, 7.0f));
}

void drawSessionDeleteConfirm(StudioApp& app);

void drawStudioChatArea(StudioApp& app) {
    drawSessionDeleteConfirm(app);
    StudioChat& chat = studioChat();
    StudioBackend* backend = studioBackend();
    tickFinishedRun(app);
    if (backend != nullptr) {
        static bool stopTestFired = false;
        static bool switchTestFired = false;
        if (!stopTestFired && chat.running.load() &&
            envStr("PC_STUDIO_STOP_TEST") == "1" && backend->frameCount > 90) {
            stopTestFired = true;
            PC_LOGI("studio", "[test] stop requested at frame %d", backend->frameCount);
            studioChatStop(app);
        }
        static int switchStage = 0;
        if (envStr("PC_STUDIO_SWITCH_TEST") == "1") {
            const int frame = backend->frameCount;
            const bool running = chat.running.load();
            if (chat.sessions.size() < 2) studioChatRefreshSessions();
            std::vector<std::string> candidates;
            for (const SessionMeta& session : chat.sessions) {
                if (session.id != chat.sessionId) candidates.push_back(session.id);
            }
            if (switchStage == 0 && frame > 40 && !candidates.empty()) {
                PC_LOGI("studio", "[test] switch#1 -> %s (entries=%d session=%s)",
                        candidates[0].c_str(), (int)chat.entries.size(),
                        chat.sessionId.c_str());
                studioChatSwitchSession(app, candidates[0]);
                switchStage = 1;
            } else if (switchStage == 1 && frame > 80) {
                // second switch (while running: exercises "read-only among many sessions")
                std::string target;
                for (const SessionMeta& session : chat.sessions) {
                    if (session.id != chat.sessionId && session.id != chat.runSessionId) {
                        target = session.id;
                        break;
                    }
                }
                if (!target.empty()) {
                    PC_LOGI("studio", "[test] switch#2 -> %s (entries=%d)", target.c_str(),
                            (int)chat.entries.size());
                    studioChatSwitchSession(app, target);
                }
                switchStage = 2;
            } else if (switchStage == 2 && frame > 120) {
                if (running && !chat.runSessionId.empty()) {
                    studioChatSwitchSession(app, chat.runSessionId);
                    PC_LOGI("studio", "[test] switch#3 back to running session (entries=%d)",
                            (int)chat.entries.size());
                }
                switchStage = 3;
            } else if (switchStage == 3 && frame > 160) {
                int live = (int)chat.entries.size();
                bool ok = live > 0;
                PC_LOGI("studio", "[test] session switch cycle %s (entries=%d session=%s)",
                        ok ? "OK" : "FAIL", live, chat.sessionId.c_str());
                switchStage = 4;
            }
            (void)running;
        }
    }
    const bool viewingOtherRun = chat.running.load() && !chat.runSessionId.empty() &&
                                 chat.sessionId != chat.runSessionId;
    const float inputHeight = 108.0f;
    if (viewingOtherRun) {
        ImGui::PushStyleColor(ImGuiCol_ChildBg, ImGui::ColorConvertU32ToFloat4(theme::kPanel));
        ImGui::PushStyleColor(ImGuiCol_Border, ImGui::ColorConvertU32ToFloat4(theme::kWarn));
        ImGui::BeginChild("##run_banner", ImVec2(0.0f, 46.0f), ImGuiChildFlags_Border,
                          ImGuiWindowFlags_NoScrollbar);
        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(theme::kWarn));
        ImGui::Text("会话「%s」正在运行（当前是只读查看，不会污染本会话）",
                    truncateUtf8(chat.runSessionTitle, 28).c_str());
        ImGui::PopStyleColor();
        ImGui::SameLine();
        if (theme::ghostButton("返回运行会话", ImVec2(108.0f, 24.0f)))
            studioChatSwitchSession(app, chat.runSessionId);
        ImGui::SameLine();
        if (theme::ghostButton(chat.stopping ? "正在停止…" : "停止", ImVec2(72.0f, 24.0f),
                              !chat.stopping))
            studioChatStop(app);
        ImGui::EndChild();
        ImGui::PopStyleColor(2);
    }
    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImGui::ColorConvertU32ToFloat4(theme::kBg));
    ImGui::BeginChild("##chat_scroll", ImVec2(0.0f, -inputHeight), ImGuiChildFlags_None,
                      ImGuiWindowFlags_None);
    const float contentWidth = ImGui::GetContentRegionAvail().x;
    const double measureStart = chatNowMs();
    const float scrollY = ImGui::GetScrollY();
    const float viewHeight = ImGui::GetWindowHeight();
    float totalHeight = 0.0f;
    std::vector<int> groupSpan;
    {
        std::lock_guard<std::mutex> lock(chat.mutex);
        groupSpan.assign(chat.entries.size(), 0);
        for (int i = 0; i < (int)chat.entries.size(); ++i) {
            if (groupSpan[(size_t)i] != 0) continue;  // part of a previous group
            const int span = toolGroupSpanAt(chat.entries, i);
            groupSpan[(size_t)i] = span;
            for (int j = i + 1; j < i + span; ++j) groupSpan[(size_t)j] = -1;
            totalHeight += span > 1 ? estimateToolGroupHeight(chat.entries, i, span, contentWidth)
                                    : estimateEntryHeight(chat.entries[(size_t)i], contentWidth);
        }
    }
    const float overscan = viewHeight + 200.0f;
    if (chat.entries.empty()) {
        drawEmptyState(app);
        totalHeight = std::max(totalHeight, viewHeight);
    } else {
        std::lock_guard<std::mutex> lock(chat.mutex);
        float y = 0.0f;
        int first = 0;
        for (int i = 0; i < (int)chat.entries.size(); ++i) {
            if (groupSpan[(size_t)i] == -1) continue;
            const int span = std::max(1, groupSpan[(size_t)i]);
            float h = span > 1 ? estimateToolGroupHeight(chat.entries, i, span, contentWidth)
                               : estimateEntryHeight(chat.entries[(size_t)i], contentWidth);
            if (y + h >= scrollY - 80.0f) {
                first = i;
                break;
            }
            y += h;
        }
        ImGui::SetCursorPosY(y);
        float drawnBottom = y;
        for (int i = first; i < (int)chat.entries.size(); ++i) {
            if (y > scrollY + overscan) break;
            int span = groupSpan[(size_t)i];
            if (span == -1) continue;
            span = std::max(1, span);
            if (span > 1) {
                drawToolGroupCard(chat.entries, i, span);
                y += estimateToolGroupHeight(chat.entries, i, span, contentWidth);
                i += span - 1;
            } else {
                // One "Paperclip / time" header per assistant turn; tool and think
                // rows between two assistant blocks do not restart the turn.
                bool showAssistantHeader = true;
                if (chat.entries[(size_t)i].role == ChatRole::Assistant) {
                    showAssistantHeader = true;
                    for (int j = i - 1; j >= 0; --j) {
                        const ChatRole role = chat.entries[(size_t)j].role;
                        if (role == ChatRole::User) break;
                        if (role == ChatRole::Assistant) {
                            showAssistantHeader = false;
                            break;
                        }
                        if (role == ChatRole::System) break;
                    }
                }
                const float yBefore = ImGui::GetCursorPosY();
                drawEntry(chat.entries[(size_t)i], showAssistantHeader);
                // Self-heal the height cache with the real drawn height: markdown
                // tables/code blocks wrap unpredictably, and an underestimate makes
                // the next entry overlap the previous one (garbled text).
                ChatEntry& drawnEntry = chat.entries[(size_t)i];
                const float drawnHeight = ImGui::GetCursorPosY() - yBefore;
                if (drawnHeight > drawnEntry.measuredHeight + 1.0f) {
                    drawnEntry.measuredHeight = drawnHeight;
                    drawnEntry.measureWidth = contentWidth;
                }
                y += estimateEntryHeight(drawnEntry, contentWidth);
            }
            drawnBottom = y;
        }        if (chat.running.load()) {
            ImGui::Dummy(ImVec2(0.0f, 2.0f));
            ImGui::SetCursorPosX(ImGui::GetCursorPosX() + 34.0f);
            ImGui::PushStyleColor(ImGuiCol_Text,
                                  ImGui::ColorConvertU32ToFloat4(theme::kAccent));
            ImGui::TextUnformatted("正在思考...");
            ImGui::PopStyleColor();
            drawnBottom = ImGui::GetCursorPosY();
        }
        const float pad = totalHeight - drawnBottom;
        if (pad > 0.0f) ImGui::Dummy(ImVec2(0.0f, pad));
    }
    backend->lastChatDrawMs = chatNowMs() - measureStart;

    if (const std::string pct = envStr("PC_STUDIO_CHAT_SCROLL_PCT"); !pct.empty()) {
        const float fraction = std::min(1.0f, std::max(0.0f, (float)atof(pct.c_str())));
        ImGui::SetScrollY(ImGui::GetScrollMaxY() * fraction);
    }
    // ---- scroll policy: never fight the user ----
    ImGuiIO& io = ImGui::GetIO();
    const bool hovered = ImGui::IsWindowHovered(ImGuiHoveredFlags_ChildWindows);
    if (hovered && io.MouseWheel != 0.0f) {
        chat.stickToBottom = false;
        chat.userScrollPaused = true;
        chat.scrollToBottomRequested = false;
    }
    if (chat.lastScrollY >= 0.0f && std::fabs(ImGui::GetScrollY() - chat.lastScrollY) > 0.5f &&
        !chat.scrollToBottomRequested && !backend->scrollStress && chat.demoScrollTopFrames <= 0) {
        chat.userScrollPaused = true;
        chat.stickToBottom = false;
    }
    if (backend->scrollStress) {
        // Regression probe: keep the list scrolling so frame times are measured
        // during real scrolling work.
        const float maxScroll = ImGui::GetScrollMaxY();
        if (maxScroll > 10.0f) {
            const float t = (float)backend->scrollStressFrame * 0.06f;
            ImGui::SetScrollY((0.5f + 0.5f * sinf(t)) * maxScroll);
        }
        chat.userScrollPaused = false;
    } else if (chat.demoScrollTopFrames > 0) {
        --chat.demoScrollTopFrames;
        ImGui::SetScrollY(0.0f);
        chat.stickToBottom = false;
    } else if (chat.scrollToBottomRequested) {
        ImGui::SetScrollHereY(1.0f);
        chat.scrollToBottomRequested = false;
        chat.stickToBottom = true;
        chat.userScrollPaused = false;
    } else if (chat.userScrollPaused) {
        ImGui::SetCursorPos(ImVec2(ImGui::GetWindowWidth() - 134.0f,
                                   ImGui::GetWindowHeight() - 40.0f));
        if (theme::ghostButton("回到底部", ImVec2(118.0f, 26.0f))) {
            chat.stickToBottom = true;
            chat.userScrollPaused = false;
            chat.scrollToBottomRequested = true;
        }
    }
    chat.lastScrollY = ImGui::GetScrollY();
    chat.lastEntryCount = chat.entries.size();
    ImGui::EndChild();
    ImGui::PopStyleColor();
    drawStudioChatInput(app);
}

// Custom drawn thinking-level slider: rounded 22px track, accent fill, knob.
void drawThinkingSlider(StudioChat& chat) {
    static const char* levelNames[] = {"关闭", "低", "中", "高"};
    static const char* levelValues[] = {"off", "low", "medium", "high"};
    int level = 2;
    for (int i = 0; i < 4; ++i)
        if (chat.thinkingLevel == levelValues[i]) level = i;
    const float width = 150.0f;
    const float height = 22.0f;
    ImVec2 pos = ImGui::GetCursorScreenPos();
    ImGui::InvisibleButton("##thinking_slider", ImVec2(width, height));
    const bool hovered = ImGui::IsItemHovered();
    const bool active = ImGui::IsItemActive();
    if (active) {
        float frac = (ImGui::GetIO().MousePos.x - pos.x - 11.0f) / (width - 22.0f);
        frac = std::max(0.0f, std::min(1.0f, frac));
        const int newLevel = (int)std::lround(frac * 3.0f);
        if (newLevel != level) {
            level = newLevel;
            chat.thinkingLevel = levelValues[level];
        }
    }
    if (ImGui::IsItemDeactivated()) {
        if (StudioBackend* backend = studioBackend()) {
            if (backend->app) {
                backend->app->config().setOption("thinking_level", chat.thinkingLevel);
                ConfigStore store(backend->app->config());
                store.save();
            }
        }
    }
    if (hovered) {
        ImGui::SetTooltip("思考程度：%s（拖动 0-3，松手保存；发送时传给 Agent）\n"
                          "也可输入 /think off|low|medium|high",
                          levelNames[level]);
    }
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const float trackCenterY = pos.y + height * 0.5f;
    const ImVec2 trackMin(pos.x, trackCenterY - 5.0f);
    const ImVec2 trackMax(pos.x + width, trackCenterY + 5.0f);
    dl->AddRectFilled(trackMin, trackMax,
                      ImGui::ColorConvertFloat4ToU32(
                          ImGui::GetStyleColorVec4(ImGuiCol_FrameBg)), 5.0f);
    dl->AddRect(trackMin, trackMax, theme::kBorder, 5.0f);
    const float knobX = pos.x + 11.0f + (width - 22.0f) * ((float)level / 3.0f);
    dl->AddRectFilled(trackMin, ImVec2(knobX, trackMax.y),
                      theme::withAlpha(theme::kAccent, active ? 235 : 195), 5.0f);
    const ImU32 knobFill = theme::isLight() ? IM_COL32(255, 255, 255, 255)
                                            : IM_COL32(236, 241, 249, 255);
    dl->AddCircleFilled(ImVec2(knobX, trackCenterY), active ? 12.0f : 11.0f, knobFill, 28);
    dl->AddCircle(ImVec2(knobX, trackCenterY), 11.0f,
                  hovered || active ? theme::kAccent : theme::kPrimary, 28, 1.5f);
    // small tick dots for the four levels
    for (int i = 0; i < 4; ++i) {
        const float tickX = pos.x + 11.0f + (width - 22.0f) * ((float)i / 3.0f);
        dl->AddCircleFilled(ImVec2(tickX, trackCenterY), 1.6f,
                            i <= level ? theme::kAccent : theme::kTextFaint, 8);
    }
    // level label to the right of the track
    ImFont* font = theme::fonts().body;
    dl->AddText(font, ImGui::GetFontSize() * 0.86f, ImVec2(pos.x + width + 8.0f, pos.y + 3.0f),
                hovered || active ? theme::kAccent : theme::kTextDim, levelNames[level]);
    ImGui::Dummy(ImVec2(width + 40.0f, 0.0f));
}

void drawSessionDeleteConfirm(StudioApp& app) {
    StudioChat& chat = studioChat();
    if (!chat.deleteConfirmOpen) return;
    ImGui::OpenPopup("##delete_session_confirm");
    ImGui::SetNextWindowSize(ImVec2(420.0f, 0.0f), ImGuiCond_Appearing);
    if (!ImGui::BeginPopupModal("##delete_session_confirm", nullptr,
                                ImGuiWindowFlags_AlwaysAutoResize)) {
        return;
    }
    ImGui::PushFont(theme::fonts().title);
    ImGui::TextUnformatted("删除会话");
    ImGui::PopFont();
    ImGui::PushTextWrapPos(0.0f);
    ImGui::Text("确定删除「%s」？此操作不可恢复。",
                truncateUtf8(chat.pendingDeleteTitle.empty() ? chat.pendingDeleteSession
                                                             : chat.pendingDeleteTitle,
                             40)
                    .c_str());
    ImGui::PopTextWrapPos();
    const bool runningThis =
        chat.running.load() && chat.pendingDeleteSession == chat.runSessionId;
    if (runningThis) {
        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(theme::kWarn));
        ImGui::TextUnformatted("该会话正在运行，请先停止任务后再删除。");
        ImGui::PopStyleColor();
    }
    ImGui::Separator();
    if (theme::primaryButton(runningThis ? "删除（不可用）" : "删除", ImVec2(130.0f, 28.0f),
                             !runningThis)) {
        studioChatDeleteSession(app, chat.pendingDeleteSession);
        chat.deleteConfirmOpen = false;
        chat.pendingDeleteSession.clear();
        chat.pendingDeleteTitle.clear();
        ImGui::CloseCurrentPopup();
    }
    ImGui::SameLine();
    if (theme::ghostButton("取消", ImVec2(90.0f, 28.0f))) {
        chat.deleteConfirmOpen = false;
        chat.pendingDeleteSession.clear();
        chat.pendingDeleteTitle.clear();
        ImGui::CloseCurrentPopup();
    }
    ImGui::EndPopup();
}

void drawComposerModelPicker(StudioApp& app) {
    StudioChat& chat = studioChat();
    const std::string buttonLabel =
        chat.selectedModel.empty()
            ? "模型：自动（分级路由）v"
            : ("模型：" + truncateUtf8(chat.selectedModel, 20) + " v");
    bool openRequested = false;
    if (theme::ghostButton(buttonLabel.c_str(), ImVec2(190.0f, 24.0f))) openRequested = true;
    if (envStr("PC_STUDIO_MODEL_PICK") == "1") openRequested = true;
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip("选择本条消息使用的聊天模型（只列已配置 Key 的 provider；视觉模型请到分级路由配置）");
    if (openRequested) {
        startModelHealthProbe(app);
        ImGui::OpenPopup("##model_picker");
    }
    ImVec2 btnMin = ImGui::GetItemRectMin();
    ImGui::SetNextWindowPos(ImVec2(btnMin.x, std::max(40.0f, btnMin.y - 470.0f)));
    ImGui::SetNextWindowSize(ImVec2(440.0f, 440.0f), ImGuiCond_Appearing);
    if (!ImGui::BeginPopup("##model_picker")) return;

    auto applySelection = [&](const std::string& provider, const std::string& model) {
        chat.selectedProvider = provider;
        chat.selectedModel = model;
        const std::string saved = model.empty() ? "" : (provider + "/" + model);
        if (StudioBackend* backend = studioBackend()) {
            if (backend->app) {
                backend->app->config().setOption("model_override", saved);
                ConfigStore store(backend->app->config());
                store.save();
            }
        }
        theme::toast(model.empty() ? "模型覆盖已清除（跟随分级路由）"
                                   : ("下一条消息使用: " + provider + "/" + model));
    };

    ImGui::PushFont(theme::fonts().title);
    ImGui::TextUnformatted("选择模型");
    ImGui::PopFont();
    ImGui::SameLine();
    if (g_modelHealth.probing.load()) {
        ImGui::TextDisabled("健康检测中…");
    } else {
        ImGui::TextDisabled("只列已配置 Key 的模型 · 视觉模型仅作路由");
    }
// ---------------------------------------------------- composer model picker --
// Only configured providers (API key or local) are listed; vision-only models are
// shown disabled because they cannot serve chat requests.
    ImGui::Separator();
    struct Row {
        std::string provider;
        std::string label;
        std::string model;
        std::string kind;   // language | vision | both
        bool local = false;
    };
    std::vector<Row> rows;
    int configuredProviders = 0;
    for (const auto& kv : app.config().providers()) {
        const Provider& provider = kv.second;
        const bool configured = !provider.apiKey.empty() || provider.local;
        if (!configured) continue;
        ++configuredProviders;
        for (const std::string& model : provider.models) {
            Row row;
            row.provider = provider.id;
            row.label = provider.label.empty() ? provider.id : provider.label;
            row.model = model;
            row.kind = provider.kind;
            row.local = provider.local;
            rows.push_back(std::move(row));
        }
    }
    auto categoryOf = [](const Row& row) {
        if (row.local) return 3;
        if (row.kind == "vision") return 2;
        if (row.kind == "both") return 1;
        return 0;
    };
    std::sort(rows.begin(), rows.end(), [&](const Row& a, const Row& b) {
        const int ca = categoryOf(a), cb = categoryOf(b);
        if (ca != cb) return ca < cb;
        if (a.label != b.label) return a.label < b.label;
        return a.model < b.model;
    });
    std::map<std::string, ModelProbeResult> health;
    {
        std::lock_guard<std::mutex> lock(g_modelHealth.mutex);
        health = g_modelHealth.results;
    }
    const char* categoryTitles[] = {"语言模型（聊天/规划）", "多模态模型（文本+视觉，可聊天）",
                                    "视觉模型（看图识别，不能作聊天模型）", "本地模型（本地推理）"};
    int lastCategory = -1;
    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImGui::ColorConvertU32ToFloat4(theme::kPanel));
    ImGui::BeginChild("##model_list", ImVec2(0.0f, 0.0f), ImGuiChildFlags_None);
    for (const Row& row : rows) {
        const int category = categoryOf(row);
        if (category != lastCategory) {
            lastCategory = category;
            ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(theme::kPrimary));
            ImGui::TextUnformatted(categoryTitles[category]);
            ImGui::PopStyleColor();
        }
        const std::string key = row.provider + "/" + row.model;
        auto it = health.find(key);
        const ModelProbeResult* result = it == health.end() ? nullptr : &it->second;
        ImU32 statusColor = theme::kTextFaint;
        std::string status;
        if (result != nullptr && result->checked) {
            status = modelHealthLabel(result, &statusColor);
        } else {
            status = row.local ? "本地" : "已配置";
            statusColor = theme::kTextFaint;
        }
        const char* typeBadge = row.kind == "vision" ? "视觉"
                                : row.kind == "both" ? "多模态"
                                                     : "文本";
        const bool selected = chat.selectedProvider == row.provider &&
                              chat.selectedModel == row.model;
        const bool visionOnly = row.kind == "vision" && !row.local;
        char label[380];
        snprintf(label, sizeof(label), "   %-32s [%s] %s###%s", row.model.c_str(), typeBadge,
                 status.c_str(), key.c_str());
        if (visionOnly) {
            ImGui::BeginDisabled();
            ImGui::Selectable(label, false);
            ImGui::EndDisabled();
            if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
                ImGui::SetTooltip("视觉模型（看图识别）不能作为聊天模型；请在设置 → API 的分级路由里配置 vision。");
        } else if (ImGui::Selectable(label, selected)) {
            applySelection(row.provider, row.model);
            ImGui::CloseCurrentPopup();
        }
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
            const Provider* provider = app.config().provider(row.provider);
            ImGui::BeginTooltip();
            ImGui::Text("%s / %s（%s）", row.provider.c_str(), row.model.c_str(), typeBadge);
            if (provider != nullptr)
                ImGui::TextDisabled("base_url: %s", provider->baseUrl.c_str());
            ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(statusColor));
            ImGui::TextUnformatted(status.c_str());
            ImGui::PopStyleColor();
            if (result != nullptr && !result->error.empty())
                ImGui::TextWrapped("%s", truncateUtf8(result->error, 180).c_str());
            ImGui::EndTooltip();
        }
    }
    if (configuredProviders == 0) {
        ImGui::TextDisabled("还没有填 Key 的 provider。到 设置 → API 填 Key 后这里会列出可用模型。");
    }
    ImGui::EndChild();
    ImGui::PopStyleColor();
    ImGui::EndPopup();
}


void drawStudioChatInput(StudioApp& app) {
    StudioChat& chat = studioChat();
    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImGui::ColorConvertU32ToFloat4(theme::kCard));
    ImGui::BeginChild("##chat_input", ImVec2(0.0f, 100.0f), ImGuiChildFlags_Border);
    ImGuiIO& io = ImGui::GetIO();
    ImGui::PushStyleColor(ImGuiCol_FrameBg, ImGui::ColorConvertU32ToFloat4(theme::kPanel));
    if (chat.inputFocusRequested) {
        ImGui::SetKeyboardFocusHere();
        chat.inputFocusRequested = false;
    }
    bool submit = ImGui::InputTextMultiline("##chat_text", chat.input, sizeof(chat.input),
                                            ImVec2(-1.0f, 48.0f),
                                            ImGuiInputTextFlags_AllowTabInput);
    const bool chatInputActive = ImGui::IsItemActive();
    ImGui::PopStyleColor();
    {
        StudioBackend* backend = studioBackend();
        if (backend != nullptr && !chatInputActive) backend->imePreedit.clear();
        if (backend != nullptr && chatInputActive && !backend->imePreedit.empty()) {
            // IME composition string: the Win32 backend has no preedit support, so draw
            // the pinyin near the caret while the user is composing.
            ImVec2 rectMin = ImGui::GetItemRectMin();
            ImVec2 rectMax = ImGui::GetItemRectMax();
            const std::string chip = "拼音: " + backend->imePreedit + " |";
            ImVec2 textSize = ImGui::CalcTextSize(chip.c_str());
            ImVec2 chipMin(rectMin.x + 8.0f, rectMax.y - textSize.y - 10.0f);
            ImVec2 chipMax(chipMin.x + textSize.x + 14.0f, chipMin.y + textSize.y + 6.0f);
            ImDrawList* dl = ImGui::GetWindowDrawList();
            dl->AddRectFilled(chipMin, chipMax, theme::withAlpha(theme::kPrimary, 36), 6.0f);
            dl->AddRect(chipMin, chipMax, theme::withAlpha(theme::kPrimary, 150), 6.0f);
            dl->AddText(ImVec2(chipMin.x + 7.0f, chipMin.y + 3.0f), theme::kText, chip.c_str());
        }
    }
    if (chat.autoSendRequested) {
        chat.autoSendRequested = false;
        snprintf(chat.input, sizeof(chat.input), "%s", chat.autoSendText);
        std::string autoText = chat.input;
        chat.input[0] = '\0';
        studioChatSend(app, autoText);
        chat.scrollToBottomRequested = true;
        // Same clear path the real Enter-send uses: drop the InputText internal
        // buffer and re-focus so the sent text does not reappear.
        ImGui::ClearActiveID();
        chat.inputFocusRequested = true;
        PC_LOGI("studio", "auto-send test: sent %zu chars, input buffer cleared",
                autoText.size());
    }
    bool enterPressed = (ImGui::IsKeyPressed(ImGuiKey_Enter, false) ||
                         ImGui::IsKeyPressed(ImGuiKey_KeypadEnter, false)) &&
                        !io.KeyShift && !io.KeyAlt && io.WantTextInput && !studioImeComposing();
    const bool viewingOtherRun = chat.running.load() && !chat.runSessionId.empty() &&
                                 chat.sessionId != chat.runSessionId;
    bool canSend = trim(chat.input).size() > 0 && !chat.running.load() && !viewingOtherRun;
    // bottom row: model picker + hints (collapse secondary controls on narrow
    // windows so nothing is clipped at 1280px)
    const float composerRowWidth = ImGui::GetContentRegionAvail().x;
    const bool compactComposer = composerRowWidth < 720.0f;
    drawComposerModelPicker(app);
    ImGui::SameLine();
    ImGui::Checkbox("dry-run", &chat.dryRun);
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip("dry-run: Agent 只感知/推理，不向桌面注入输入（安全默认）");
    if (!compactComposer) {
        ImGui::SameLine();
        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(theme::kTextFaint));
        ImGui::TextUnformatted("Enter 发送 · Shift+Enter 换行 · !命令 执行 shell");
        ImGui::PopStyleColor();
        // thinking level slider (custom drawn: no default ImGui frame/border)
        ImGui::SameLine();
        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(theme::kTextDim));
        ImGui::TextUnformatted("思考");
        ImGui::PopStyleColor();
        ImGui::SameLine(0.0f, 4.0f);
        drawThinkingSlider(chat);
    }
    // right aligned action buttons
    if (viewingOtherRun) {
        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(theme::kWarn));
        ImGui::TextUnformatted("原会话正在运行：本会话只读，可返回或停止");
        ImGui::PopStyleColor();
        ImGui::SameLine();
        if (theme::ghostButton("返回运行会话", ImVec2(108.0f, 24.0f)))
            studioChatSwitchSession(app, chat.runSessionId);
        ImGui::SameLine();
        if (theme::ghostButton(chat.stopping ? "正在停止…" : "停止", ImVec2(72.0f, 24.0f),
                              !chat.stopping))
            studioChatStop(app);
    }
    float rightX = ImGui::GetWindowContentRegionMax().x - 96.0f;
    if (rightX > ImGui::GetCursorPosX()) ImGui::SameLine(rightX);
    if (chat.running.load()) {
        if (theme::ghostButton(chat.stopping ? "正在停止…" : "停止运行", ImVec2(96.0f, 26.0f),
                              !chat.stopping))
            studioChatStop(app);
    } else {
        if (theme::primaryButton("发送", ImVec2(96.0f, 26.0f), canSend) ||
            (enterPressed && canSend)) {
            std::string text = chat.input;
            chat.input[0] = '\0';
            studioChatSend(app, text);
            chat.scrollToBottomRequested = true;
            // The multiline input keeps its own active buffer while focused; clear
            // it and re-focus next frame so the sent question does not reappear.
            ImGui::ClearActiveID();
            chat.inputFocusRequested = true;
        }
    }
    ImGui::EndChild();
    ImGui::PopStyleColor();
}

void drawSubAgentDialog(StudioApp& app) {
    StudioChat& chat = studioChat();
    if (!chat.showAgentDialog) return;
    ImGui::OpenPopup("##subagent_dialog");
    ImGui::SetNextWindowSize(ImVec2(520.0f, 0.0f));
    if (ImGui::BeginPopupModal("##subagent_dialog", nullptr,
                               ImGuiWindowFlags_AlwaysAutoResize)) {
        ImGui::PushFont(theme::fonts().title);
        ImGui::TextUnformatted("创建子 Agent");
        ImGui::PopFont();
        ImGui::Separator();
        ImGui::TextUnformatted("名称");
        ImGui::SetNextItemWidth(-1.0f);
        ImGui::InputText("##agent_name", chat.agentName, sizeof(chat.agentName));
        ImGui::TextUnformatted("角色（role）");
        ImGui::SetNextItemWidth(-1.0f);
        ImGui::InputText("##agent_role", chat.agentRole, sizeof(chat.agentRole));
        ImGui::TextUnformatted("目标（goal）");
        ImGui::SetNextItemWidth(-1.0f);
        ImGui::InputTextMultiline("##agent_goal", chat.agentGoal, sizeof(chat.agentGoal),
                                  ImVec2(-1.0f, 72.0f));
        ImGui::Checkbox("允许操作 UI（否则纯文本子 agent）", &chat.agentUseUi);
        ImGui::Separator();
        if (theme::primaryButton("创建", ImVec2(100.0f, 28.0f))) {
            if (chat.agentName[0] == '\0') snprintf(chat.agentName, sizeof(chat.agentName), "agent-%d", (int)chat.agents.size() + 1);
            if (!chat.container) {
                if (!chat.tools) {
                    chat.tools = std::make_unique<ToolRegistry>();
                    ToolRegistry::registerBuiltins(*chat.tools);
                }
                chat.container = std::make_unique<AgentContainer>(app.config(), *chat.tools,
                                                                 app.visionOrNull());
                chat.container->setPermissionAskHook(studioPermissionAskHook());
            }
            std::string name = chat.agentName;
            std::string role = chat.agentRole[0] ? chat.agentRole : "build";
            std::string goal = chat.agentGoal[0] ? chat.agentGoal : "探索当前桌面";
            chat.container->spawn(name, role, goal, chat.agentUseUi);
            StudioChat::AgentRow row;
            row.name = name;
            row.role = role;
            row.goal = goal;
            row.state = AgentState::Running;
            row.startedMs = chatNowMs();
            chat.agents.push_back(row);
            studioTeamAddAgent(name, role, goal, chat.agentUseUi);
            studioTeam().selectedAgent = name;
            studioTeam().showAgentDetail = true;
            ChatEntry entry = makeEntry(ChatRole::System,
                                        "已创建子 Agent: " + name + "  role=" + role);
            appendEntry(entry);
            theme::toast("子 Agent 已创建: " + name);
            chat.showAgentDialog = false;
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine();
        if (theme::ghostButton("取消", ImVec2(80.0f, 28.0f))) {
            chat.showAgentDialog = false;
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }
}

// A pending tool permission blocks the agent thread, so this modal must be answered
// (or the run stopped). Closing it without answering denies: fail closed.
void drawPermissionDialog(StudioApp& app) {
    (void)app;
    StudioChat& chat = studioChat();
    if (!chat.permissionPending) {
        if (chat.askDialogOpen && ImGui::IsPopupOpen("##permission_dialog")) {
            ImGui::ClosePopupToLevel(0, false);
        }
        chat.askDialogOpen = false;
        return;
    }
    if (!chat.askDialogOpen) {
        ImGui::OpenPopup("##permission_dialog");
        chat.askDialogOpen = true;
    }
    ImGui::SetNextWindowSize(ImVec2(560.0f, 0.0f));
    const bool open = ImGui::BeginPopupModal("##permission_dialog", nullptr,
                                             ImGuiWindowFlags_AlwaysAutoResize |
                                                 ImGuiWindowFlags_NoSavedSettings);
    if (!open) {
        // The popup was dismissed from outside (Escape): treat it as a refusal.
        chat.askDialogOpen = false;
        studioChatSubmitPermission("deny");
        return;
    }
    const PermissionRequest request = chat.permissionRequest;
    ImGui::PushFont(theme::fonts().title);
    ImGui::TextUnformatted("Paperclip 需要你的授权");
    ImGui::PopFont();
    ImGui::Separator();
    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(theme::kWarn));
    ImGui::TextUnformatted((std::string(permissionKindName(request.kind)) + " · " +
                            request.tool)
                               .c_str());
    ImGui::PopStyleColor();
    if (!request.target.empty()) {
        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(theme::kTextDim));
        ImGui::PushTextWrapPos(0.0f);
        ImGui::TextUnformatted(("目标: " + truncateUtf8(request.target, 300)).c_str());
        ImGui::PopTextWrapPos();
        ImGui::PopStyleColor();
    }
    if (!request.reason.empty()) {
        ImGui::PushTextWrapPos(0.0f);
        ImGui::TextUnformatted(request.reason.c_str());
        ImGui::PopTextWrapPos();
    }
    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(theme::kTextDim));
    ImGui::TextUnformatted(("当前权限档: " + permissionModeName(request.mode)).c_str());
    ImGui::PopStyleColor();
    ImGui::Separator();
    if (theme::primaryButton("允许一次", ImVec2(120.0f, 30.0f))) {
        chat.askDialogOpen = false;
        studioChatSubmitPermission("allow");
        ImGui::CloseCurrentPopup();
    }
    ImGui::SameLine();
    if (theme::ghostButton("一直允许", ImVec2(120.0f, 30.0f))) {
        chat.askDialogOpen = false;
        studioChatSubmitPermission("allow-always");
        ImGui::CloseCurrentPopup();
    }
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip("本次运行内，同类动作不再询问（不会写入配置文件）");
    ImGui::SameLine();
    if (theme::ghostButton("拒绝", ImVec2(100.0f, 30.0f))) {
        chat.askDialogOpen = false;
        studioChatSubmitPermission("deny");
        ImGui::CloseCurrentPopup();
    }
    ImGui::EndPopup();
}

// =========================================================== right tabs ====

namespace {

class VisionPanel : public StudioPanels {
public:
    const char* name() const override { return "Vision"; }
    void draw(StudioApp& app) override {
        StudioUiState& ui = studioUi();
        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(theme::kTextDim));
        ImGui::Checkbox("实时画面", &ui.showVisionLive);
        ImGui::PopStyleColor();
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("开启后按快照更新（约 2-10fps），并限流到 10fps 重绘以省 GPU");
        if (ui.showVisionLive) {
            ImGui::SameLine();
            if (theme::ghostButton("Fit", ImVec2(44.0f, 22.0f))) studioFitView(app);
            ImGui::SameLine();
            ImGui::Checkbox("UIA", &ui.overlayUia);
            ImGui::SameLine();
            ImGui::Checkbox("CV", &ui.overlayCv);
            ImGui::SameLine();
            ImGui::Checkbox("OCR", &ui.overlayOcr);
            ImGui::SameLine();
            ImGui::Checkbox("候选", &ui.overlayGrounding);
            ImGui::SameLine();
            if (theme::ghostButton("F5", ImVec2(34.0f, 22.0f))) app.requestPerception(true);
            ImGui::BeginChild("##vision_view", ImVec2(0.0f, ImGui::GetContentRegionAvail().y));
            app.drawScreenView(ui.overlayUia, ui.overlayCv, ui.overlayOcr, ui.zoom);
            ImGui::EndChild();
        } else {
            // compact "closed" card (not a full-height empty placeholder)
            ImGui::PushStyleColor(ImGuiCol_ChildBg, ImGui::ColorConvertU32ToFloat4(theme::kCard));
            ImGui::BeginChild("##vision_off_card", ImVec2(0.0f, 66.0f), ImGuiChildFlags_Border,
                              ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
            theme::pill("已关闭", theme::kWarn);
            ImGui::SameLine();
            ImGui::PushFont(theme::fonts().title);
            ImGui::TextUnformatted("实时画面");
            ImGui::PopFont();
            ImGui::SameLine(ImGui::GetWindowContentRegionMax().x - 78.0f);
            if (theme::primaryButton("启用", ImVec2(70.0f, 24.0f))) {
                ui.showVisionLive = true;
                ui.viewInitialized = false;
                app.requestPerception(false);
                theme::toast("实时画面已开启（10fps 刷新，关闭可省 GPU）");
            }
            ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(theme::kTextDim));
            ImGui::TextUnformatted("默认关闭以省 GPU；下方是 Activity 实时流，运行任务时自动更新。");
            ImGui::PopStyleColor();
            ImGui::EndChild();
            ImGui::PopStyleColor();
            ImGui::Dummy(ImVec2(0.0f, 4.0f));
            studioDrawActivityContent(app);
        }
    }
};

class FilesPanelImpl : public StudioPanels {
public:
    const char* name() const override { return "Files"; }
    void draw(StudioApp& app) override {
        StudioChat& chat = studioChat();
        if (!chat.workspaceLoaded) studioWorkspaceRefresh();
        theme::sectionTitle("工作区文件");
        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(theme::kTextDim));
        ImGui::PushFont(theme::fonts().mono);
        ImGui::TextUnformatted(truncateUtf8(chat.workspace, 120).c_str());
        ImGui::PopFont();
        ImGui::PopStyleColor();
        if (theme::ghostButton("刷新目录", ImVec2(90.0f, 22.0f))) studioWorkspaceRefresh();
        ImGui::SameLine();
        if (theme::ghostButton("插入预览到对话", ImVec2(126.0f, 22.0f), !chat.previewPath.empty())) {
            std::string content = chat.previewText;
            if (content.size() > 3000) content = content.substr(0, 3000) + "\n...(truncated)";
            snprintf(chat.input, sizeof(chat.input),
                     "文件 `%s` 的内容：\n```\n%s\n```\n请分析这个文件。",
                     fileName(chat.previewPath).c_str(), content.c_str());
            chat.inputFocusRequested = true;
            theme::toast("文件内容已插入输入框");
        }
        ImGui::BeginChild("##file_tree", ImVec2(0.0f, 150.0f), ImGuiChildFlags_Border);
        for (const std::string& dir : chat.workspaceDirs) {
            ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(theme::kTextFaint));
            ImGui::TextUnformatted(("+ " + dir).c_str());
            ImGui::PopStyleColor();
        }
        for (const std::string& file : chat.workspaceFiles) {
            std::string full = chat.workspace + "\\" + file;
            if (ImGui::Selectable(file.c_str(), chat.previewPath == full)) {
                studioWorkspaceOpen(full);
            }
        }
        if (chat.workspaceFiles.empty() && chat.workspaceDirs.empty())
            ImGui::TextDisabled("目录为空或无法读取");
        ImGui::EndChild();
        ImGui::Separator();
        if (chat.previewPath.empty()) {
            ImGui::TextDisabled("点击上面的文件在右侧预览（最多读取 64KB）");
        } else {
            ImGui::PushFont(theme::fonts().mono);
            ImGui::TextUnformatted(truncateUtf8(chat.previewPath, 100).c_str());
            ImGui::PopFont();
            ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(theme::kTextDim));
            ImGui::PushTextWrapPos(0.0f);
            ImGui::TextUnformatted(chat.previewError.empty() ? "" : chat.previewError.c_str());
            ImGui::PopTextWrapPos();
            ImGui::PopStyleColor();
            ImGui::PushFont(theme::fonts().mono);
            ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(theme::kTextDim));
            ImGui::BeginChild("##file_preview", ImVec2(0.0f, ImGui::GetContentRegionAvail().y),
                              ImGuiChildFlags_Border);
            ImGui::PushTextWrapPos(0.0f);
            ImGui::TextUnformatted(chat.previewText.c_str());
            ImGui::PopTextWrapPos();
            ImGui::EndChild();
            ImGui::PopStyleColor();
            ImGui::PopFont();
        }
        (void)app;
    }
};

class PermissionsPanelImpl : public StudioPanels {
public:
    const char* name() const override { return "Permissions"; }
    void draw(StudioApp& app) override { drawPermissionsPanel(app); }
};

}  // namespace

std::unique_ptr<StudioPanels> createVisionPanel() { return std::make_unique<VisionPanel>(); }
std::unique_ptr<StudioPanels> createPermissionsPanel() {
    return std::make_unique<PermissionsPanelImpl>();
}
std::unique_ptr<StudioPanels> createFilesPanel() { return std::make_unique<FilesPanelImpl>(); }

// One axis, four levels. Labels say what the level asks about, because that is the
// only thing the level changes: it never removes a tool from the run.
void studioPermissionModeCombo() {
    StudioPermissions& permissions = studioChat().permissions;
    struct Entry {
        PermissionMode mode;
        const char* label;
    };
    static const Entry entries[] = {
        {PermissionMode::ReadOnly, "只读（写入/命令/点击都先问）"},
        {PermissionMode::Workspace, "工作区内（命令/点击/越界写入先问）"},
        {PermissionMode::AutoReview, "自动审查（只问命令和越界写入）"},
        {PermissionMode::Full, "完全权限（不询问）"},
    };
    const char* current = entries[2].label;
    for (const Entry& entry : entries) {
        if (permissions.policy.mode == entry.mode) current = entry.label;
    }
    ImGui::SetNextItemWidth(260.0f);
    if (ImGui::BeginCombo("##permission_mode", current)) {
        for (const Entry& entry : entries) {
            const bool selected = permissions.policy.mode == entry.mode;
            if (ImGui::Selectable(entry.label, selected)) permissions.policy.mode = entry.mode;
            if (selected) ImGui::SetItemDefaultFocus();
        }
        ImGui::EndCombo();
    }
    ImGui::SameLine();
    ImGui::TextDisabled("权限档");
}

void drawPermissionsPanel(StudioApp& app) {
    StudioChat& chat = studioChat();
    StudioPermissions& permissions = chat.permissions;
    theme::sectionTitle("工具权限");
    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(theme::kTextDim));
    ImGui::PushTextWrapPos(0.0f);
    ImGui::TextUnformatted("权限档决定哪些动作先问你，不让任何工具消失；下面的开关只能叠加更严格的限制。"
                           "设置保存到 Public/config.json 的 permissions 段。");
    ImGui::PopTextWrapPos();
    ImGui::PopStyleColor();
    studioPermissionModeCombo();
    ImGui::Checkbox("允许 UI 动作（点击/输入/滚动）", &permissions.policy.allowUi);
    ImGui::Checkbox("允许 Shell 命令（run）", &permissions.policy.allowShell);
    ImGui::Checkbox("允许写文件（write/edit/delete）", &permissions.policy.allowFileWrite);
    ImGui::Spacing();
    theme::sectionTitle("确认模式");
    ImGui::Checkbox("UI 动作前需要确认", &permissions.requireApprovalForUi);
    ImGui::Checkbox("Shell 命令前需要确认", &permissions.requireApprovalForShell);
    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(theme::kTextFaint));
    ImGui::PushTextWrapPos(0.0f);
    ImGui::TextUnformatted("确认模式当前在任务启动前提示（per-task approval）；逐动作确认需要 "
                           "agent-core 提供一个 approval 回调，接口就绪后再接。");
    ImGui::PopTextWrapPos();
    ImGui::PopStyleColor();
    ImGui::Spacing();
    theme::sectionTitle("denied 工具");
    if (!chat.tools) {
        chat.tools = std::make_unique<ToolRegistry>();
        ToolRegistry::registerBuiltins(*chat.tools);
    }
    float listHeight = std::min(240.0f, ImGui::GetContentRegionAvail().y - 120.0f);
    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImGui::ColorConvertU32ToFloat4(theme::kPanel));
    ImGui::BeginChild("##denied_tools", ImVec2(0.0f, listHeight), ImGuiChildFlags_Border);
    for (const ToolSpec& spec : chat.tools->specs()) {
        bool denied = permissions.policy.denied.count(spec.name) > 0;
        if (ImGui::Checkbox(spec.name.c_str(), &denied)) {
            if (denied) permissions.policy.denied.insert(spec.name);
            else permissions.policy.denied.erase(spec.name);
        }
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", spec.summary.c_str());
    }
    ImGui::EndChild();
    ImGui::PopStyleColor();
    ImGui::Spacing();
    if (theme::primaryButton("保存权限", ImVec2(110.0f, 28.0f))) {
        std::string error;
        studioPermissionsSave(&error);
        theme::toast(error.empty() ? "权限已保存到 Public/config.json" : error, !error.empty());
    }
    ImGui::SameLine();
    if (theme::ghostButton("重新加载", ImVec2(100.0f, 28.0f))) {
        studioPermissionsLoad();
        theme::toast("权限已重新加载");
    }
    ImGui::SameLine();
    if (theme::ghostButton(chat.dryRun ? "关闭 dry-run" : "开启 dry-run",
                           ImVec2(120.0f, 28.0f))) {
        chat.dryRun = !chat.dryRun;
        theme::toast(chat.dryRun ? "dry-run 已开启（安全）" : "dry-run 已关闭：动作会真实注入");
    }
    (void)app;
}

}  // namespace pc
