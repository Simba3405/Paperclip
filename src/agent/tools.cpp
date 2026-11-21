// paperclip/src/agent/tools.cpp
// Tool protocol (forgiving XML + JSON), tool registry and the built-in tool set
// that wraps the local vision engine and the runtime hooks.
#include "paperclip/agent/tools.h"

#include <windows.h>

#include <algorithm>
#include <cctype>
#include <charconv>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <direct.h>
#include <map>
#include <regex>
#include <set>
#include <sstream>
#include <string>
#include <vector>

#include "json.hpp"
#include "agent_internal.h"
#include "paperclip/agent/browser_tools.h"
#include "paperclip/agent/bus.h"
#include "paperclip/agent/container.h"
#include "paperclip/agent/file_tools.h"
#include "paperclip/agent/loop.h"
#include "paperclip/audio/listen.h"
#include "paperclip/vision/cv.h"
#include "paperclip/vision/game_loop.h"
#include "paperclip/core/log.h"
#include "paperclip/core/util.h"
#include "paperclip/net/http.h"
#include "paperclip/platform/input.h"
#include "paperclip/platform/process.h"
#include "paperclip/platform/screen.h"
#include "paperclip/vision/engine.h"
#include "paperclip/vision/vlm.h"

namespace pc {

namespace {

using Json = nlohmann::json;

// ------------------------------------------------------------------ basics
bool isSpaceChar(unsigned char c) {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\f' || c == '\v';
}
bool isNameStartChar(unsigned char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' || c == '-';
}
bool isNameChar(unsigned char c) {
    return isNameStartChar(c) || (c >= '0' && c <= '9');
}

std::string lowerAscii(std::string s) {
    for (auto& c : s) c = (char)tolower((unsigned char)c);
    return s;
}

size_t findCI(const std::string& hay, const std::string& needle, size_t from = 0) {
    if (needle.empty()) return from <= hay.size() ? from : std::string::npos;
    if (needle.size() > hay.size()) return std::string::npos;
    for (size_t i = from; i + needle.size() <= hay.size(); i++) {
        size_t k = 0;
        while (k < needle.size() &&
               tolower((unsigned char)hay[i + k]) == tolower((unsigned char)needle[k]))
            k++;
        if (k == needle.size()) return i;
    }
    return std::string::npos;
}

ToolResult makeResult(bool ok, std::string obs, std::string error = std::string()) {
    ToolResult r;
    r.ok = ok;
    r.observation = std::move(obs);
    r.error = std::move(error);
    return r;
}
ToolResult fail(const std::string& msg, const std::string& error = "tool_failed") {
    return makeResult(false, msg, error);
}
ToolResult dryRunResult(const std::string& what) {
    return makeResult(true, "[dry-run] 未执行真实操作: " + what);
}
ToolResult noVision() {
    return makeResult(false,
                      "视觉引擎未连接（--no-vision 或初始化失败），该工具当前不可用。"
                      "可用: run/wait/ask/think/done/spawn/delegate/stats。",
                      "no_vision");
}

// ------------------------------------------------------------------ tag scanning
struct TagParse {
    std::string name;
    std::map<std::string, std::string> args;
    std::string body;
    size_t start = 0;
    size_t end = 0;
    bool selfClosed = true;
};

// Tags that are almost certainly markdown/HTML noise, not tool calls.
bool looksLikeHtmlNoise(const std::string& name) {
    static const std::set<std::string> kNoise = {
        "b",    "i",   "u",   "s",    "br",   "p",    "div",  "span", "a",    "img",
        "strong", "em", "li", "ul",  "ol",   "table", "tr",  "td",   "th",   "h1",
        "h2",   "h3",  "h4",  "h5",   "h6",   "code", "pre",  "hr",   "sub",  "sup",
        "font", "html", "body", "head", "style", "script", "meta", "link", "blockquote",
        "tbody", "thead", "caption", "label", "input", "button", "details", "summary"};
    return kNoise.count(name) != 0;
}

// Parse one tag starting at s[pos] == '<'. Returns false when this is not a tag
// (or is a closing tag). Tolerant of single quotes, bare values, Chinese keys and
// line breaks inside the tag.
// Models sometimes HTML-escape characters inside tool attributes, e.g.
// <run cmd="dir *.cpp 2&gt;nul | find /c &quot;x&quot;"/>. Decode the standard
// XML entities so the shell/UI receives the intended text.
std::string decodeXmlEntities(const std::string& in) {
    std::string out;
    out.reserve(in.size());
    for (size_t i = 0; i < in.size(); i++) {
        if (in[i] != '&') {
            out.push_back(in[i]);
            continue;
        }
        const size_t semi = in.find(';', i + 1);
        if (semi == std::string::npos || semi - i > 10) {
            out.push_back(in[i]);
            continue;
        }
        const std::string ent = in.substr(i + 1, semi - i - 1);
        bool handled = true;
        if (ent == "amp") out.push_back('&');
        else if (ent == "lt") out.push_back('<');
        else if (ent == "gt") out.push_back('>');
        else if (ent == "quot") out.push_back('"');
        else if (ent == "apos") out.push_back('\'');
        else if (!ent.empty() && ent[0] == '#') {
            long code = 0;
            bool ok = true;
            if (ent.size() > 1 && (ent[1] == 'x' || ent[1] == 'X')) {
                for (size_t k = 2; k < ent.size(); k++) {
                    const char ch = ent[k];
                    if (ch >= '0' && ch <= '9') code = code * 16 + (ch - '0');
                    else if (ch >= 'a' && ch <= 'f') code = code * 16 + (ch - 'a' + 10);
                    else if (ch >= 'A' && ch <= 'F') code = code * 16 + (ch - 'A' + 10);
                    else { ok = false; break; }
                }
            } else {
                for (size_t k = 1; k < ent.size(); k++) {
                    const char ch = ent[k];
                    if (ch >= '0' && ch <= '9') code = code * 10 + (ch - '0');
                    else { ok = false; break; }
                }
            }
            if (!ok || code <= 0 || code >= 0x110000) {
                handled = false;
            } else if (code < 0x80) {
                out.push_back((char)code);
            } else if (code < 0x800) {
                out.push_back((char)(0xC0 | (code >> 6)));
                out.push_back((char)(0x80 | (code & 0x3F)));
            } else if (code < 0x10000) {
                out.push_back((char)(0xE0 | (code >> 12)));
                out.push_back((char)(0x80 | ((code >> 6) & 0x3F)));
                out.push_back((char)(0x80 | (code & 0x3F)));
            } else {
                out.push_back((char)(0xF0 | (code >> 18)));
                out.push_back((char)(0x80 | ((code >> 12) & 0x3F)));
                out.push_back((char)(0x80 | ((code >> 6) & 0x3F)));
                out.push_back((char)(0x80 | (code & 0x3F)));
            }
        } else {
            handled = false;
        }
        if (!handled) out.append(in, i, semi - i + 1);
        i = semi;
    }
    return out;
}

// A quote inside an attribute value is only the CLOSING quote when the tag really
// ends right after it (optionally spaces then "/>" or ">"). Unescaped quotes inside
// e.g. <run cmd="dir "C:\Program Files (x86)" 2>nul"/> are treated as literal text.
bool isAttributeClosingQuote(const std::string& s, size_t quotePos) {
    size_t p = quotePos + 1;
    while (p < s.size() && isSpaceChar((unsigned char)s[p])) p++;
    if (p >= s.size()) return true;
    if (s[p] == '>') return true;
    if (s[p] == '/' && p + 1 < s.size() && s[p + 1] == '>') return true;
    // Another attribute follows ("name"\"x\" role=...): a closing quote followed by
    // `key=` is structural, while an inner quote followed by shell text (2>nul, (echo))
    // is literal. Keep the tag structure intact for multi-attribute tags.
    if (isNameChar((unsigned char)s[p])) {
        size_t q = p;
        while (q < s.size() && isNameChar((unsigned char)s[q])) q++;
        while (q < s.size() && isSpaceChar((unsigned char)s[q])) q++;
        if (q < s.size() && s[q] == '=') return true;
    }
    return false;
}

bool parseTagAt(const std::string& s, size_t pos, TagParse& out) {
    size_t p = pos + 1;
    if (p >= s.size()) return false;
    if (s[p] == '/') return false;  // closing tag: consumed by its pair
    size_t nameStart = p;
    while (p < s.size() && isNameChar((unsigned char)s[p])) p++;
    if (p == nameStart) return false;
    out.name = s.substr(nameStart, p - nameStart);
    out.start = pos;

    bool sawSlashClose = false;
    bool closed = false;
    while (p < s.size()) {
        while (p < s.size() && isSpaceChar((unsigned char)s[p])) p++;
        if (p >= s.size()) break;
        if (s[p] == '>') {
            p++;
            closed = true;
            break;
        }
        if (s[p] == '/' && p + 1 < s.size() && s[p + 1] == '>') {
            p += 2;
            closed = true;
            sawSlashClose = true;
            break;
        }
        // Attribute key: everything up to space / '=' / '>' / '/'.
        size_t keyStart = p;
        while (p < s.size() && !isSpaceChar((unsigned char)s[p]) && s[p] != '=' && s[p] != '>' &&
               s[p] != '/')
            p++;
        if (p == keyStart) {
            p++;  // stray character, skip to stay in sync
            continue;
        }
        std::string key = trim(s.substr(keyStart, p - keyStart));
        std::string value = "true";
        // Optional whitespace before '='
        size_t afterKey = p;
        while (afterKey < s.size() && isSpaceChar((unsigned char)s[afterKey])) afterKey++;
        if (afterKey < s.size() && s[afterKey] == '=') {
            p = afterKey + 1;
            while (p < s.size() && isSpaceChar((unsigned char)s[p])) p++;
            if (p < s.size() && (s[p] == '"' || s[p] == '\'')) {
                char quote = s[p++];
                // Command-line tools legitimately contain the quote character
                // (find /c /v "" on Windows). Allow \" and doubled "" inside the
                // value instead of terminating the attribute early.
                std::string raw;
                while (p < s.size()) {
                    if (s[p] == '\\' && p + 1 < s.size() && s[p + 1] == quote) {
                        raw.push_back(quote);
                        p += 2;
                        continue;
                    }
                    if (s[p] == quote) {
                        // Doubled quote -> one literal quote.
                        if (p + 1 < s.size() && s[p + 1] == quote) {
                            raw.push_back(quote);
                            p += 2;
                            continue;
                        }
                        // Only a quote that is immediately followed by the tag end is
                        // the closing quote; other quotes are literal (cmd="dir "C:\\x"").
                        if (isAttributeClosingQuote(s, p)) break;
                        raw.push_back(quote);
                        p++;
                        continue;
                    }
                    raw.push_back(s[p]);
                    p++;
                }
                value = decodeXmlEntities(raw);
                if (p < s.size()) p++;  // closing quote
            } else {
                size_t vStart = p;
                while (p < s.size() && !isSpaceChar((unsigned char)s[p]) && s[p] != '>') p++;
                value = decodeXmlEntities(s.substr(vStart, p - vStart));
                // <wait ms=500/> : the '/' belongs to the tag, not the value.
                if (!value.empty() && value.back() == '/' && p < s.size() && s[p] == '>' &&
                    p > vStart) {
                    value.pop_back();
                    sawSlashClose = true;
                }
            }
        }
        if (!key.empty()) {
            const bool editLiteral = out.name == "edit" &&
                (key == "old" || key == "find" || key == "new" || key == "replace");
            out.args[key] = editLiteral ? value : trim(value);
        }
    }
    if (!closed) return false;
    out.end = p;
    out.selfClosed = sawSlashClose;

    if (!sawSlashClose) {
        // Look for a matching </name>; body is everything between.
        const std::string closeTag = "</" + out.name;
        size_t closePos = findCI(s, closeTag, p);
        if (closePos != std::string::npos) {
            size_t closeEnd = s.find('>', closePos);
            out.body = decodeXmlEntities(s.substr(p, closePos - p));
            out.end = (closeEnd == std::string::npos) ? s.size() : closeEnd + 1;
            out.selfClosed = false;
        }
    }
    return true;
}

void scanTags(const std::string& s, std::vector<TagParse>& out) {
    size_t i = 0;
    while (i < s.size()) {
        size_t lt = s.find('<', i);
        if (lt == std::string::npos) break;
        TagParse tp;
        if (parseTagAt(s, lt, tp) && !looksLikeHtmlNoise(lowerAscii(tp.name))) {
            out.push_back(std::move(tp));
            i = out.back().end > lt ? out.back().end : lt + 1;
        } else {
            i = lt + 1;
        }
    }
}

// ------------------------------------------------------------------ json scanning
struct JsonCall {
    std::string name;
    std::map<std::string, std::string> args;
    std::string body;
    size_t start = 0;
    size_t end = 0;
};

size_t matchBrace(const std::string& s, size_t openPos) {
    int depth = 0;
    bool inString = false;
    bool escaped = false;
    for (size_t i = openPos; i < s.size(); i++) {
        char c = s[i];
        if (inString) {
            if (escaped) escaped = false;
            else if (c == '\\') escaped = true;
            else if (c == '"') inString = false;
            continue;
        }
        if (c == '"') {
            inString = true;
        } else if (c == '{') {
            depth++;
        } else if (c == '}') {
            depth--;
            if (depth == 0) return i;
        }
    }
    return std::string::npos;
}

std::string jsonScalarToString(const Json& v) {
    if (v.is_string()) return v.get<std::string>();
    if (v.is_boolean()) return v.get<bool>() ? "true" : "false";
    if (v.is_number_integer()) return std::to_string(v.get<long long>());
    if (v.is_number_unsigned()) return std::to_string(v.get<unsigned long long>());
    if (v.is_number_float()) return v.dump();
    if (v.is_null()) return "";
    return v.dump();
}

void flattenJsonArgs(const Json& args, std::map<std::string, std::string>& out) {
    if (args.is_object()) {
        for (auto it = args.begin(); it != args.end(); ++it) out[it.key()] = jsonScalarToString(it.value());
        return;
    }
    if (args.is_string()) {
        // OpenAI style: "arguments" carries a JSON string.
        const std::string raw = args.get<std::string>();
        Json inner = Json::parse(raw.begin(), raw.end(), nullptr, false);
        if (!inner.is_discarded() && inner.is_object()) {
            for (auto it = inner.begin(); it != inner.end(); ++it)
                out[it.key()] = jsonScalarToString(it.value());
        }
    }
}

bool extractJsonCall(const Json& j, JsonCall& out) {
    if (!j.is_object()) return false;
    std::string name;
    bool hasToolKey = false;
    if (j.contains("tool") && j["tool"].is_string()) {
        name = j["tool"].get<std::string>();
        hasToolKey = true;
    } else if (j.contains("name") && j["name"].is_string()) {
        name = j["name"].get<std::string>();
    } else if (j.contains("tool_name") && j["tool_name"].is_string()) {
        name = j["tool_name"].get<std::string>();
    }
    if (name.empty()) return false;
    bool hasArgs = j.contains("args") || j.contains("arguments") || j.contains("parameters");
    if (!hasToolKey && !hasArgs) return false;  // {"name":"x"} alone is not a call

    out.name = name;
    if (j.contains("args")) flattenJsonArgs(j["args"], out.args);
    if (j.contains("arguments")) flattenJsonArgs(j["arguments"], out.args);
    if (j.contains("parameters")) flattenJsonArgs(j["parameters"], out.args);
    // Flat form: {"tool":"click","target":"保存"}.
    for (auto it = j.begin(); it != j.end(); ++it) {
        const std::string key = it.key();
        if (key == "tool" || key == "name" || key == "tool_name" || key == "args" ||
            key == "arguments" || key == "parameters" || key == "body" || key == "thought")
            continue;
        if (it.value().is_primitive() && out.args.count(key) == 0)
            out.args[key] = jsonScalarToString(it.value());
    }
    for (const char* bodyKey : {"body", "goal", "task"}) {
        if (j.contains(bodyKey) && j[bodyKey].is_string()) {
            out.body = j[bodyKey].get<std::string>();
            break;
        }
    }
    return true;
}

void scanJsonCalls(const std::string& s, const std::vector<TagParse>& tagRanges,
                   std::vector<JsonCall>& out) {
    size_t i = 0;
    while (true) {
        i = s.find('{', i);
        if (i == std::string::npos) break;
        // Do not re-parse JSON that lives inside a matched tag body.
        bool insideTag = false;
        for (auto& t : tagRanges) {
            if (i >= t.start && i < t.end) {
                insideTag = true;
                break;
            }
        }
        if (insideTag) {
            i++;
            continue;
        }
        size_t end = matchBrace(s, i);
        if (end == std::string::npos) {
            i++;
            continue;
        }
        Json j = Json::parse(s.begin() + (long)i, s.begin() + (long)(end + 1), nullptr, false);
        JsonCall call;
        if (!j.is_discarded() && extractJsonCall(j, call)) {
            call.start = i;
            call.end = end + 1;
            out.push_back(std::move(call));
            i = end + 1;
        } else {
            i++;
        }
    }
}

// ------------------------------------------------------------------ loose dialect (small models)
// Small local models frequently drop the angle brackets ("click target=保存"),
// prefix a tool line with prose, or emit tool words without any tag syntax. This
// scanner recovers those calls from plain lines. It only fires on lines that do
// not already contain a well-formed tag / JSON call.
const std::set<std::string>& knownToolNames() {
    static const std::set<std::string> kNames = {
        "see",         "find",        "click",       "dclick",     "rclick",
        "type",        "key",         "scroll",      "hover",      "wait",
        "run",         "ls",          "read",        "write",      "edit",
        "grep",        "ocr",         "uia",         "verify",     "learn",
        "record",      "replay",      "activate",    "spawn",      "delegate",
        "send",        "inbox",       "board_set",   "board_get",  "board_list",
        "team",        "ask",         "think",       "done",       "stats",
        "screenshot",  "watch",       "describe",    "template_save", "template_list",
        "template_match", "rule",     "play",        "listen",     "sound_level",
        "vlm",         "vlm_team"};
    return kNames;
}

// key=value pairs from a bare tool line; quoted and unquoted values both work.
void parseLooseAttrs(const std::string& s, std::map<std::string, std::string>& out) {
    size_t p = 0;
    while (p < s.size()) {
        while (p < s.size() && (isSpaceChar((unsigned char)s[p]) || s[p] == ',' || s[p] == ';')) p++;
        if (p >= s.size()) break;
        const size_t keyStart = p;
        while (p < s.size() && !isSpaceChar((unsigned char)s[p]) && s[p] != '=' && s[p] != ',') p++;
        std::string key = trim(s.substr(keyStart, p - keyStart));
        while (p < s.size() && isSpaceChar((unsigned char)s[p])) p++;
        if (key.empty()) {
            p++;
            continue;
        }
        if (p >= s.size() || s[p] != '=') {
            if (out.count(key) == 0) out[key] = "true";
            continue;
        }
        p++;  // '='
        while (p < s.size() && isSpaceChar((unsigned char)s[p])) p++;
        std::string value;
        if (p < s.size() && (s[p] == '"' || s[p] == '\'')) {
            const char quote = s[p++];
            const size_t vs = p;
            while (p < s.size() && s[p] != quote) p++;
            value = s.substr(vs, p - vs);
            if (p < s.size()) p++;
        } else {
            const size_t vs = p;
            while (p < s.size() && !isSpaceChar((unsigned char)s[p]) && s[p] != ',') p++;
            value = s.substr(vs, p - vs);
        }
        value = trim(value);
        // Trailing punctuation from prose / self-closing slashes.
        while (!value.empty()) {
            const char c = value.back();
            if (c == '/' || c == ';' || c == ',' || c == '.') {
                value.pop_back();
                continue;
            }
            if (endsWith(value, "。") || endsWith(value, "，") || endsWith(value, "、")) {
                value = value.substr(0, value.size() - 3);  // UTF-8 CJK punctuation = 3 bytes
                continue;
            }
            break;
        }
        if (!key.empty()) out[key] = value;
    }
}

std::vector<std::string> splitLinesWithOffsets(const std::string& text, std::vector<size_t>& offsets) {
    std::vector<std::string> lines;
    offsets.clear();
    size_t start = 0;
    for (size_t i = 0; i <= text.size(); i++) {
        if (i == text.size() || text[i] == '\n') {
            lines.push_back(text.substr(start, i - start));
            offsets.push_back(start);
            start = i + 1;
        }
    }
    if (!lines.empty() && lines.back().empty()) {
        lines.pop_back();
        offsets.pop_back();
    }
    return lines;
}

std::vector<ToolCall> scanLooseCalls(const std::string& text,
                                     const std::set<int>& occupiedLines) {
    std::vector<ToolCall> out;
    std::vector<size_t> offsets;
    const std::vector<std::string> lines = splitLinesWithOffsets(text, offsets);
    for (size_t li = 0; li < lines.size(); li++) {
        if (occupiedLines.count((int)li)) continue;
        std::string line = lines[li];
        // Strip markdown bullets / numbering / leading punctuation.
        size_t begin = 0;
        while (begin < line.size() &&
               (isSpaceChar((unsigned char)line[begin]) || line[begin] == '-' || line[begin] == '*' ||
                line[begin] == '>' || line[begin] == '#' || line[begin] == '`' || line[begin] == ':'))
            begin++;
        if (begin >= line.size()) continue;
        const std::string body = line.substr(begin);
        if (body.empty() || body[0] == '<' || body[0] == '{' || body[0] == '[') continue;

        size_t bestPos = std::string::npos;
        std::string bestName;
        for (auto& name : knownToolNames()) {
            size_t p = 0;
            while ((p = findCI(body, name, p)) != std::string::npos) {
                const bool leftOk =
                    p == 0 || (!isalnum((unsigned char)body[p - 1]) && body[p - 1] != '_');
                const size_t after = p + name.size();
                const bool rightOk = after >= body.size() ||
                                     (!isalnum((unsigned char)body[after]) && body[after] != '_');
                if (!leftOk || !rightOk) {
                    p = after;
                    continue;
                }
                std::string rest = trim(body.substr(after));
                while (!rest.empty()) {
                    if (rest[0] == ':' || rest[0] == '-') {
                        rest = trim(rest.substr(1));
                        continue;
                    }
                    if (startsWith(rest, "：")) {
                        rest = trim(rest.substr(3));  // UTF-8 full-width colon
                        continue;
                    }
                    break;
                }
                // Structured evidence: attributes with '=', self-closing tail, or a
                // bare no-argument tool word on its own line.
                const bool hasAttrs = rest.find('=') != std::string::npos;
                const bool bare = rest.empty() || rest == "/>" || rest == "/";
                const bool trailingTag = rest == "/>" || rest == "/";
                if (!(hasAttrs || bare || trailingTag)) {
                    p = after;
                    continue;
                }
                if (bestPos == std::string::npos || p < bestPos ||
                    (p == bestPos && name.size() > bestName.size())) {
                    bestPos = p;
                    bestName = name;
                }
                break;
            }
        }
        if (bestPos == std::string::npos) continue;
        ToolCall call;
        call.name = bestName;
        parseLooseAttrs(body.substr(bestPos + bestName.size()), call.args);
        call.raw = line;
        call.offset = offsets[li] + begin + bestPos;
        out.push_back(std::move(call));
    }
    return out;
}

// ------------------------------------------------------------------ done-marker plumbing
// Blanks out every XML/HTML tag span (attributes AND paired bodies), so a literal
// "DONE" inside a command string, an attribute value or a <think>/<type> body can
// never be mistaken for the task-completion marker.
std::string stripTagSpans(const std::string& s) {
    std::string out = s;
    size_t i = 0;
    while (i < out.size()) {
        const size_t lt = out.find('<', i);
        if (lt == std::string::npos) break;
        size_t p = lt + 1;
        if (p >= out.size()) break;
        if (out[p] == '/') {  // closing tag: blank just the tag itself
            const size_t close = out.find('>', p);
            if (close == std::string::npos) break;
            for (size_t k = lt; k <= close; k++) out[k] = ' ';
            i = close + 1;
            continue;
        }
        size_t nameStart = p;
        while (p < out.size() && isNameChar((unsigned char)out[p])) p++;
        if (p == nameStart) {  // not a tag ("a < b"): keep scanning after '<'
            i = lt + 1;
            continue;
        }
        const std::string name = lowerAscii(out.substr(nameStart, p - nameStart));
        char quote = 0;
        size_t tagEnd = std::string::npos;
        for (size_t q = p; q < out.size(); q++) {
            const char c = out[q];
            if (quote) {
                if (c == quote) quote = 0;
                continue;
            }
            if (c == '"' || c == '\'') {
                quote = c;
                continue;
            }
            if (c == '>') {
                tagEnd = q;
                break;
            }
        }
        if (tagEnd == std::string::npos) break;
        size_t back = tagEnd;
        while (back > lt && isSpaceChar((unsigned char)out[back - 1])) back--;
        const bool selfClosed = back > lt && out[back - 1] == '/';
        size_t spanEnd = tagEnd + 1;
        if (!selfClosed) {
            const size_t closePos = findCI(out, "</" + name, spanEnd);
            if (closePos != std::string::npos) {
                const size_t closeEnd = out.find('>', closePos);
                if (closeEnd != std::string::npos) spanEnd = closeEnd + 1;
            }
        }
        for (size_t k = lt; k < spanEnd && k < out.size(); k++) out[k] = ' ';
        i = spanEnd;
    }
    return out;
}

// Standalone uppercase DONE token in already tag-stripped plain text.
bool hasPlainDoneToken(const std::string& text) {
    size_t pos = 0;
    while ((pos = text.find("DONE", pos)) != std::string::npos) {
        const bool leftOk = pos == 0 || (!isalnum((unsigned char)text[pos - 1]) &&
                                          text[pos - 1] != '_');
        const size_t after = pos + 4;
        const bool rightOk = after >= text.size() ||
                             (!isalnum((unsigned char)text[after]) && text[after] != '_');
        if (leftOk && rightOk) return true;
        pos = after;
    }
    return false;
}

// ------------------------------------------------------------------ shared tool session// One agent loop runs on one thread, so the "last snapshot / last grounding" cache
// is per-thread. It lets click/target reuse the elements that find just ranked.
struct ToolSession {
    Snapshot snapshot;
    double snapshotMs = -1;
    GroundResult ground;
    std::string groundQuery;
    double groundMs = -1;
    ActionResult lastAction;
    std::string lastActionName;
    bool hasAction = false;
    int verifyNoChangeStreak = 0;
    int shots = 0;
};
ToolSession& session() {
    static thread_local ToolSession s;
    return s;
}

// ---------------------------------------------------------------- vision offline (P1-2)
// When the vision API is missing/unreachable we never let one VLM failure block a
// task: answer with an actionable hint and continue with local OCR/UIA.
std::string visionOfflineHint(const ToolContext& ctx) {
    std::string why = ctx.runtime ? ctx.runtime->visionOfflineReason() : std::string();
    if (why.empty()) why = "视觉 API 未配置或不可达";
    return "视觉不可用（" + why +
           "）。已自动降级本地 OCR/UIA：可用 <ask_vision target=\"...\"/>（本地优先）、> <ocr region=\"...\"/>、"
           "<find target=\"...\"/>、<describe/>；要启用 VLM 请到 设置→API 添加视觉 API"
           "（模板：qwen-vl / glm-4v / gemini / openrouter / openai-vision）。";
}

// ---------------------------------------------------------------- P1: vision token saving
// Every VLM call consumes one unit of the per-task vision budget; the refusal text
// points the model back to the free local tools.
bool visionBudgetAllows(ToolContext& ctx) {
    if (!ctx.runtime) return true;
    return ctx.runtime->consumeVisionCall();
}
ToolResult visionBudgetExceeded(ToolContext& ctx) {
    const std::string msg =
        "视觉预算已用完：本任务已达到 VLM 调用上限（" +
        std::to_string(ctx.runtime ? ctx.runtime->visionCalls() : 0) +
        " 次）。请改用本地免费方法：<ask_vision target=\"...\"/>（自动 OCR/模板优先）、"
        "<ocr region=\"...\"/>、<find target=\"...\"/> 或 <describe/>；"
        "确认必要时可调大配置 option vision_budget。";
    return makeResult(false, msg, "vision_budget_exhausted");
}
void reportVlmUsage(ToolContext& ctx, const std::string& tool, const VlmAnswer& a, bool cacheHit) {
    if (!ctx.runtime) return;
    const std::string method = a.method;
    const bool localAnswer = a.localFallback || method.rfind("local", 0) == 0;
    const bool servedFromCache = cacheHit || a.cached || method == "cache";
    UsageEvent ev;
    ev.kind = "vlm";
    ev.modelId = a.model;
    ev.task = "vision";
    ev.toolName = tool;
    ev.promptTokens = (localAnswer || servedFromCache) ? 0 : a.promptTokens;
    ev.completionTokens = (localAnswer || servedFromCache) ? 0 : a.completionTokens;
    ev.cachedTokens = a.cachedPromptTokens;
    ev.latencyMs = servedFromCache ? 0 : a.latencyMs;
    ev.cacheHit = servedFromCache;
    ev.local = localAnswer;
    ctx.runtime->reportUsage(ev);
}
void reportLocalUsage(ToolContext& ctx, const std::string& tool, double latencyMs) {
    if (!ctx.runtime) return;
    UsageEvent ev;
    ev.kind = "local";
    ev.toolName = tool;
    ev.latencyMs = latencyMs;
    ev.local = true;
    ctx.runtime->reportUsage(ev);
}

std::string fmtRect(const RectI& r) {
    char buf[96];
    snprintf(buf, sizeof(buf), "(%d,%d %dx%d)", r.x, r.y, r.w, r.h);
    return buf;
}
std::string fmtPoint(const PointI& p) {
    char buf[64];
    snprintf(buf, sizeof(buf), "(%d,%d)", p.x, p.y);
    return buf;
}
std::string shortText(const std::string& s, size_t maxBytes) {
    std::string t = replaceAll(s, "\r", " ");
    t = replaceAll(t, "\n", " ");
    t = trim(t);
    if (t.size() > maxBytes) t = utf8Truncate(t, maxBytes);
    return t;
}
std::string quoteText(const std::string& s) { return "\"" + s + "\""; }

// ------------------------------------------------------------------ workspace / filesystem
double numArgOf(const ToolCall& call, const std::string& key, double fallback) {
    const std::string v = ToolRegistry::argOf(call, key, "");
    if (v.empty()) return fallback;
    char* end = nullptr;
    const double d = strtod(v.c_str(), &end);
    return end == v.c_str() ? fallback : d;
}

std::string currentDirPath() {
    char buf[4096];
    if (_getcwd(buf, (int)sizeof(buf)) == nullptr) return std::string();
    return buf;
}

bool isAbsolutePath(const std::string& p) {
    if (p.empty()) return false;
    if (p[0] == '\\' || p[0] == '/') return true;
    return p.size() > 1 && p[1] == ':';
}

std::string normalizeSlashes(std::string p) {
    for (auto& c : p)
        if (c == '/') c = '\\';
    return p;
}

// CLI-first file tools resolve relative paths against the *current working
// directory* (the workspace the user launched us from), not the exe directory.
std::string absolutePath(const std::string& p, bool* wasRelative = nullptr) {
    const std::string clean = normalizeSlashes(trim(p.empty() ? std::string(".") : p));
    if (clean.empty() || clean == ".") {
        if (wasRelative) *wasRelative = true;
        return currentDirPath();
    }
    if (isAbsolutePath(clean)) {
        if (wasRelative) *wasRelative = false;
        return clean;
    }
    std::string dir = currentDirPath();
    if (dir.empty()) return clean;
    if (dir.back() != '\\') dir += '\\';
    if (wasRelative) *wasRelative = true;
    return dir + clean;
}

std::string pathNote(bool wasRelative) {
    return wasRelative ? "（相对路径，按当前工作目录解析）" : "（绝对路径）";
}

std::string outsideWorkspaceNote(const std::string& abs) {
    std::string cwd = toLower(normalizeSlashes(currentDirPath()));
    std::string target = toLower(normalizeSlashes(abs));
    if (cwd.empty()) return "";
    if (target == cwd) return "";
    if (target.size() > cwd.size() && target.compare(0, cwd.size() + 1, cwd + "\\") == 0) return "";
    return " ⚠ 该路径在工作区外，已按用户请求执行，请确认符合意图。";
}

std::string formatFileTime(const FILETIME& ft) {
    SYSTEMTIME utc, local;
    if (!FileTimeToSystemTime(&ft, &utc)) return "?";
    SystemTimeToTzSpecificLocalTime(nullptr, &utc, &local);
    char buf[40];
    snprintf(buf, sizeof(buf), "%04d-%02d-%02d %02d:%02d", local.wYear, local.wMonth, local.wDay,
             local.wHour, local.wMinute);
    return buf;
}

std::string formatFileSize(uint64_t bytes) {
    if (bytes < 1024) return std::to_string(bytes) + "B";
    char buf[32];
    if (bytes < 1024 * 1024) snprintf(buf, sizeof(buf), "%.1fKB", (double)bytes / 1024.0);
    else snprintf(buf, sizeof(buf), "%.1fMB", (double)bytes / (1024.0 * 1024.0));
    return buf;
}

struct DirEntryInfo {
    std::string name;
    bool dir = false;
    uint64_t size = 0;
    FILETIME mtime{};
};

bool listDirectory(const std::string& dirAbs, std::vector<DirEntryInfo>& out, std::string& error) {
    out.clear();
    const std::string dir = normalizeSlashes(dirAbs);
    std::wstring pattern = utf8ToWide(dir);
    if (!pattern.empty() && pattern.back() != L'\\') pattern += L'\\';
    pattern += L'*';
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(pattern.c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) {
        error = "无法列出目录（不存在或权限不足, err=" +
                std::to_string((long long)GetLastError()) + "）: " + dir;
        return false;
    }
    do {
        std::string name = wideToUtf8(fd.cFileName);
        if (name == "." || name == "..") continue;
        DirEntryInfo e;
        e.name = name;
        e.dir = (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
        e.size = e.dir ? 0 : (((uint64_t)fd.nFileSizeHigh << 32) | fd.nFileSizeLow);
        e.mtime = fd.ftLastWriteTime;
        out.push_back(std::move(e));
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    std::sort(out.begin(), out.end(), [](const DirEntryInfo& a, const DirEntryInfo& b) {
        if (a.dir != b.dir) return a.dir && !b.dir;
        return toLower(a.name) < toLower(b.name);
    });
    return true;
}

// Reads a text file with a hard cap; rejects binaries (NUL bytes).
bool readTextCapped(const std::string& abs, size_t maxBytes, std::string& out, std::string& why) {
    WIN32_FILE_ATTRIBUTE_DATA attr;
    if (!GetFileAttributesExW(utf8ToWide(abs).c_str(), GetFileExInfoStandard, &attr)) {
        why = "文件不存在或无法访问（err=" + std::to_string((long long)GetLastError()) + "）: " + abs;
        return false;
    }
    if (attr.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
        why = "这是目录不是文件（用 <ls path=\"...\"/> 列目录）: " + abs;
        return false;
    }
    const uint64_t size = ((uint64_t)attr.nFileSizeHigh << 32) | attr.nFileSizeLow;
    if (size > (uint64_t)maxBytes) {
        why = "文件 " + formatFileSize(size) + " 超过读取上限 " + formatFileSize(maxBytes) +
              "；请用 offset/limit 分段读取，或改用 <run cmd=\"findstr ...\"/>。";
        return false;
    }
    out = readTextFile(abs);
    const size_t probe = out.size() < 8192 ? out.size() : 8192;
    for (size_t i = 0; i < probe; i++) {
        if (out[i] == '\0') {
            why = "疑似二进制文件（含 NUL 字节），拒绝按文本读取: " + abs +
                  "；可改用 <run cmd=\"certutil -dump \\\"path\\\"\"/> 或其它工具。";
            return false;
        }
    }
    return true;
}

bool globMatch(const std::string& pattern, const std::string& name) {
    if (pattern.empty() || pattern == "*") return true;
    const std::string pat = lowerAscii(pattern);
    const std::string txt = lowerAscii(name);
    size_t p = 0, n = 0, star = std::string::npos, match = 0;
    while (n < txt.size()) {
        if (p < pat.size() && (pat[p] == '?' || pat[p] == txt[n])) {
            p++;
            n++;
        } else if (p < pat.size() && pat[p] == '*') {
            star = p++;
            match = n;
        } else if (star != std::string::npos) {
            p = star + 1;
            n = ++match;
        } else {
            return false;
        }
    }
    while (p < pat.size() && pat[p] == '*') p++;
    return p == pat.size();
}

// Make PowerShell write UTF-8 instead of the OEM code page: redirected stdout
// otherwise arrives as GBK bytes and Chinese observations become mojibake.
std::string utf8PreambleForPowerShell(const std::string& cmd) {
    const std::string lower = lowerAscii(cmd);
    if (lower.find("powershell") == std::string::npos) return cmd;
    const std::string ps = "[Console]::OutputEncoding=[System.Text.Encoding]::UTF8;";
    const size_t pos = lower.find("-command");
    if (pos == std::string::npos) return cmd;
    size_t q = pos + 8;
    while (q < cmd.size() && cmd[q] == ' ') q++;
    std::string out = cmd;
    if (q < out.size() && (out[q] == '"' || out[q] == '\'')) {
        out.insert(q + 1, ps);
    } else {
        out.insert(q, ps);
    }
    return out;
}

// `run` is shell-semantic: wrap in cmd /c and optionally change directory first.
// /u makes cmd builtins write UTF-16LE to pipes, which decodeToUtf8() recognises
// reliably (cmd's ANSI output is ambiguous: some GBK byte pairs are also valid
// UTF-8, which used to leak mojibake into observations).
std::string shellCommand(const std::string& cmd, const std::string& cwd) {
    const std::string raw = utf8PreambleForPowerShell(trim(cmd));
    if (raw.empty()) return raw;
    std::string inner = raw;
    if (!trim(cwd).empty()) {
        std::string dir = normalizeSlashes(trim(cwd));
        dir = replaceAll(dir, "\"", "");
        inner = "cd /d \"" + dir + "\" && " + raw;
    }
    return "cmd /u /c " + inner;
}

bool compileRegex(const std::string& pattern, bool ignoreCase, std::regex& out) {
    try {
        out = ignoreCase ? std::regex(pattern, std::regex::ECMAScript | std::regex::icase)
                         : std::regex(pattern, std::regex::ECMAScript);
        return true;
    } catch (...) {
        return false;
    }
}

bool skipGrepDir(const std::string& name) {
    const std::string low = lowerAscii(name);
    if (low == ".git" || low == ".svn" || low == ".hg" || low == "node_modules" || low == "third_party" ||
        low == "legacy" || low == "userdata" || low == "__pycache__" || low == ".vs")
        return true;
    if (low.compare(0, 5, "build") == 0) return true;  // build / build-agent / build-xxx
    return false;
}

struct GrepHit {
    std::string file;
    int line = 0;
    std::string text;
};void grepWalk(const std::string& dirAbs, const std::string& relPrefix, const std::regex& re,
              const std::string& glob, std::vector<GrepHit>& hits, int limit, int& filesScanned,
              int depth) {
    if (depth > 12 || (int)hits.size() >= limit || filesScanned > 20000) return;
    std::vector<DirEntryInfo> entries;
    std::string error;
    if (!listDirectory(dirAbs, entries, error)) return;
    const std::string prefix = normalizeSlashes(dirAbs);
    for (auto& e : entries) {
        if ((int)hits.size() >= limit) return;
        const std::string childAbs = prefix + (prefix.back() == '\\' ? "" : "\\") + e.name;
        if (e.dir) {
            if (skipGrepDir(e.name)) continue;
            grepWalk(childAbs, relPrefix + e.name + "/", re, glob, hits, limit, filesScanned, depth + 1);
            continue;
        }
        if (!globMatch(glob, e.name)) continue;
        if (e.size > 1024 * 1024) continue;  // skip big files
        std::string content, why;
        if (!readTextCapped(childAbs, 1024 * 1024, content, why)) continue;
        filesScanned++;
        std::vector<std::string> lines = split(content, '\n');
        for (size_t i = 0; i < lines.size(); i++) {
            std::string line = lines[i];
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (!std::regex_search(line, re)) continue;
            GrepHit hit;
            hit.file = relPrefix + e.name;
            hit.line = (int)i + 1;
            hit.text = line.size() > 300 ? utf8Truncate(line, 300) : line;
            hits.push_back(std::move(hit));
            if ((int)hits.size() >= limit) return;
        }
    }
}

std::string elementLine(const Element& e, float score, bool withScore) {
    std::ostringstream os;
    os << "#" << e.id << " " << roleName(e.role);
    if (!e.text.empty()) os << " " << quoteText(shortText(e.text, 48));
    else if (!e.value.empty()) os << " " << quoteText(shortText(e.value, 48));
    os << " @(" << e.screenBounds.x << "," << e.screenBounds.y << ")";
    if (!e.screenBounds.empty()) os << " " << e.screenBounds.w << "x" << e.screenBounds.h;
    os << " 来源=" << elementSourceName(e.source);
    if (!e.enabled) os << " [disabled]";
    if (!e.visible) os << " [hidden]";
    if (e.focused) os << " [focused]";
    if (e.checked) os << " [checked]";
    if (!e.automationId.empty()) os << " id=" << shortText(e.automationId, 24);
    if (withScore) os << " score=" << score;
    return os.str();
}

std::string candidatesBlock(const GroundResult& gr, int maxLines) {
    std::ostringstream os;
    int shown = 0;
    for (auto& c : gr.candidates) {
        if (maxLines > 0 && shown >= maxLines) break;
        os << "  " << elementLine(c.element, c.score, true);
        if (!c.reason.empty()) os << "  // " << shortText(c.reason, 60);
        os << "\n";
        shown++;
    }
    return os.str();
}

// Last element list from the cached snapshot (cheap, no re-capture).
std::string interestingElementsBlock(const Snapshot& snap, int maxLines) {
    std::ostringstream os;
    int shown = 0;
    for (auto& e : snap.elements) {
        if (shown >= maxLines) break;
        if (!e.visible || e.offscreen) continue;
        if (!(e.clickable() || e.textInput() || !e.text.empty())) continue;
        os << "  " << elementLine(e, e.score, false) << "\n";
        shown++;
    }
    return os.str();
}

int countBySource(const Snapshot& snap, ElementSource src) {
    int n = 0;
    for (auto& e : snap.elements)
        if (e.source == src) n++;
    return n;
}

std::string targetOf(const ToolCall& call) {
    std::string t = ToolRegistry::argOf(call, "target");
    if (t.empty()) t = ToolRegistry::argOf(call, "query");
    if (t.empty()) t = ToolRegistry::argOf(call, "element");
    if (t.empty()) t = ToolRegistry::argOf(call, "text");
    if (t.empty()) t = trim(call.body);
    return t;
}

bool hasCoordArg(const ToolCall& call) {
    return !ToolRegistry::argOf(call, "x").empty() && !ToolRegistry::argOf(call, "y").empty();
}

std::string roleHintArg(const ToolCall& call) {
    return lowerAscii(ToolRegistry::argOf(call, "role"));
}

Role roleFromName(const std::string& name) {
    static const std::map<std::string, Role> kMap = {
        {"button", Role::Button},   {"link", Role::Link},       {"edit", Role::Edit},
        {"textbox", Role::Edit},    {"input", Role::Edit},      {"combo", Role::ComboBox},
        {"checkbox", Role::Checkbox}, {"radio", Role::Radio},   {"menuitem", Role::MenuItem},
        {"tab", Role::TabItem},     {"listitem", Role::ListItem}, {"treeitem", Role::TreeItem},
        {"cell", Role::Cell},       {"icon", Role::Icon},       {"text", Role::Text},
        {"label", Role::Label},     {"heading", Role::Heading}, {"toggle", Role::ToggleButton},
    };
    auto it = kMap.find(lowerAscii(trim(name)));
    return it == kMap.end() ? Role::Unknown : it->second;
}

// Ground `query`, reusing the previous ranking when it is fresh and about the same
// target. Stores the snapshot so click-by-element can address it by id.
// `roi` restricts the search (sub-agent focus region); empty = whole screen.
GroundResult resolveTarget(ToolContext& ctx, const std::string& query, int maxResults,
                           bool wantTextInput, const std::string& roleHint,
                           const RectI& roi = RectI()) {
    ToolSession& ss = session();
    const double now = nowMs();
    const bool reusable = !query.empty() && ss.groundQuery == query && ss.groundMs > 0 &&
                          (now - ss.groundMs) < 4000.0 && !ss.ground.candidates.empty();
    if (reusable) return ss.ground;

    GroundOptions go;
    go.maxResults = maxResults > 0 ? maxResults : 8;
    go.roleHint = roleFromName(roleHint);
    go.wantTextInput = wantTextInput;
    go.roi = roi;
    GroundResult gr = ctx.vision->find(query, go);
    ss.ground = gr;
    ss.groundQuery = query;
    ss.groundMs = now;
    Snapshot last = ctx.vision->lastSnapshot();
    if (!last.frame.empty()) {
        ss.snapshot = std::move(last);
        ss.snapshotMs = now;
    }
    return gr;
}

const Candidate* pickCandidate(GroundResult& gr, int rank) {
    if (gr.candidates.empty()) return nullptr;
    int idx = rank < 0 ? 0 : rank;
    if (idx >= (int)gr.candidates.size()) idx = (int)gr.candidates.size() - 1;
    return &gr.candidates[(size_t)idx];
}

// Append the verification verdict to an observation.
std::string verifySuffix(const ActionResult& ar) {
    std::ostringstream os;
    if (ar.verification.status != VerifyStatus::Unknown) {
        os << " 验证:" << verifyStatusName(ar.verification.status);
        if (!ar.verification.changedRegions.empty())
            os << " 变化区域" << ar.verification.changedRegions.size();
        if (!ar.verification.summary.empty()) os << " 摘要=" << shortText(ar.verification.summary, 80);
    }
    return os.str();
}

std::string actionDescription(const ActionResult& ar) {
    std::ostringstream os;
    const Element& e = ar.used.element;
    if (e.id >= 0) {
        os << "#" << e.id << " " << quoteText(shortText(e.text.empty() ? e.value : e.text, 40)) << " ("
           << roleName(e.role) << ") @" << fmtPoint(e.screenBounds.center());
    }
    return os.str();
}

// Human readable suggestion appended to failed actions.
std::string retryHint(const GroundResult& gr) {
    if (gr.candidates.empty())
        return "建议: 先 <see/> 确认窗口/状态，或换个更短的关键词再 <find query=\"...\"/>。";
    if (gr.candidates.size() > 1) {
        std::ostringstream os;
        os << "建议: 换次优候选 <click rank=\"1\" target=\"" << gr.candidates[1].element.text
           << "\"/>，或用 <find query=\"...\"/> 查看完整候选列表。";
        return os.str();
    }
    return "建议: 先 <see/> 检查目标是否已出现/被遮挡，再 <find query=\"...\"/> 重新定位。";
}

// ------------------------------------------------------------------ builtin: CLI-first file tools
ToolResult toolLs(const ToolCall& call, ToolContext& ctx) {
    std::string path = ToolRegistry::argOf(call, "path");
    if (path.empty()) path = ToolRegistry::argOf(call, "dir", ".");
    const int limit = std::max(1, std::min(2000, ToolRegistry::intArgOf(call, "limit", 200)));
    bool wasRelative = false;
    const std::string abs = absolutePath(path, &wasRelative);
    if (ctx.dryRun) return dryRunResult("列目录 " + abs + " " + pathNote(wasRelative));
    std::vector<DirEntryInfo> entries;
    std::string error;
    if (!listDirectory(abs, entries, error)) return fail(error, "ls_failed");

    std::ostringstream os;
    os << "目录 " << abs << " " << pathNote(wasRelative) << " 共 " << entries.size() << " 项";
    if ((int)entries.size() > limit) os << "（显示前 " << limit << " 项）";
    os << "\n";
    int dirs = 0, files = 0;
    uint64_t totalBytes = 0;
    int shown = 0;
    for (auto& e : entries) {
        if (e.dir) dirs++;
        else {
            files++;
            totalBytes += e.size;
        }
        if (shown >= limit) continue;
        os << "  [" << (e.dir ? "DIR " : "FILE") << "] " << e.name;
        if (e.dir) os << "\\";
        else os << "  " << formatFileSize(e.size);
        os << "  " << formatFileTime(e.mtime) << "\n";
        shown++;
    }
    os << "统计: 目录 " << dirs << " 个 / 文件 " << files << " 个 / 合计 " << formatFileSize(totalBytes);
    ToolResult r = makeResult(true, os.str());
    Json data;
    data["path"] = abs;
    data["entries"] = (int)entries.size();
    data["dirs"] = dirs;
    data["files"] = files;
    r.dataJson = data.dump();
    return r;
}

ToolResult toolRead(const ToolCall& call, ToolContext& ctx) {
    std::string path = ToolRegistry::argOf(call, "path");
    if (path.empty()) path = ToolRegistry::argOf(call, "file");
    if (path.empty()) return fail("read 需要 path 参数，例如 <read path=\"src/main.cpp\"/>");
    const int offset = std::max(1, ToolRegistry::intArgOf(call, "offset", 1));
    const int limit = std::max(1, std::min(5000, ToolRegistry::intArgOf(call, "limit", 200)));
    bool wasRelative = false;
    const std::string abs = absolutePath(path, &wasRelative);
    if (ctx.dryRun) return dryRunResult("读取文件 " + abs + " 第 " + std::to_string(offset) + ".." +
                                        std::to_string(offset + limit - 1) + " 行");
    std::string content, why;
    if (!readTextCapped(abs, 2 * 1024 * 1024, content, why)) return fail(why, "read_failed");

    std::vector<std::string> lines = split(content, '\n');
    if (!lines.empty() && lines.back().empty()) lines.pop_back();
    const int total = (int)lines.size();
    std::ostringstream os;
    os << "文件 " << abs << " " << pathNote(wasRelative) << outsideWorkspaceNote(abs) << "\n"
       << "共 " << total << " 行 / " << formatFileSize(content.size()) << "，显示第 " << offset << "-"
       << (offset + limit - 1) << " 行:\n";
    int printed = 0;
    for (int i = offset - 1; i < total && printed < limit; i++, printed++) {
        std::string line = lines[(size_t)i];
        if (!line.empty() && line.back() == '\r') line.pop_back();
        char num[16];
        snprintf(num, sizeof(num), "%5d| ", i + 1);
        os << num << line << "\n";
    }
    if (printed == 0) os << "（offset 超出文件末尾）\n";
    if (offset - 1 + printed < total)
        os << "…（还有 " << (total - offset + 1 - printed) << " 行，用 offset="
           << (offset + printed) << " 继续）";
    return makeResult(true, os.str());
}

ToolResult toolWrite(const ToolCall& call, ToolContext& ctx) {
    std::string path = ToolRegistry::argOf(call, "path");
    if (path.empty()) path = ToolRegistry::argOf(call, "file");
    if (path.empty()) return fail("write 需要 path 参数，例如 <write path=\"notes.txt\">内容</write>");
    std::string content = ToolRegistry::argOf(call, "content");
    if (content.empty()) content = call.body;
    if (content.size() > 4 * 1024 * 1024) return fail("写入内容超过 4MB 上限，请分块写入。", "write_too_big");
    bool wasRelative = false;
    const std::string abs = absolutePath(path, &wasRelative);
    if (ctx.dryRun)
        return dryRunResult("写入 " + abs + "（" + formatFileSize(content.size()) + "）");
    if (!ctx.policy.allowFileWrite)
        return fail("文件写入被权限策略禁用（allowFileWrite=false）。", "policy_denied");
    ensureParentDir(abs);
    if (!writeTextFile(abs, content))
        return fail("写入失败（路径不可写？）: " + abs, "write_failed");
    std::ostringstream os;
    os << "已写入 " << abs << " " << pathNote(wasRelative) << " 共 " << content.size() << " 字节 / "
       << (split(content, '\n').size()) << " 行。" << outsideWorkspaceNote(abs);
    ToolResult r = makeResult(true, os.str());
    Json data;
    data["path"] = abs;
    data["bytes"] = (long long)content.size();
    r.dataJson = data.dump();
    return r;
}

ToolResult toolEdit(const ToolCall& call, ToolContext& ctx) {
    std::string path = ToolRegistry::argOf(call, "path");
    if (path.empty()) path = ToolRegistry::argOf(call, "file");
    const auto literalArg = [&](const char* key) -> const std::string* {
        const auto exact = call.args.find(key);
        if (exact != call.args.end()) return &exact->second;
        for (const auto& kv : call.args)
            if (lowerAscii(kv.first) == key) return &kv.second;
        return nullptr;
    };
    const auto* oldArg = literalArg("old");
    if (!oldArg) oldArg = literalArg("find");
    const auto* newArg = literalArg("new");
    if (!newArg) newArg = literalArg("replace");
    const std::string oldText = oldArg ? *oldArg : std::string();
    const std::string newText = newArg ? *newArg : call.body;
    if (path.empty()) return fail("edit 需要 path 参数。");
    if (oldText.empty()) return fail("edit 需要 old 参数（要替换的原文）。");
    const bool replaceAllMatches = ToolRegistry::boolArgOf(call, "replace_all", false);
    bool wasRelative = false;
    const std::string abs = absolutePath(path, &wasRelative);
    if (ctx.dryRun)
        return dryRunResult("编辑 " + abs + "：替换 " + quoteText(shortText(oldText, 60)) +
                            (replaceAllMatches ? "（替换全部匹配）" : "（唯一匹配才执行）"));
    if (!ctx.policy.allowFileWrite)
        return fail("文件写入被权限策略禁用（allowFileWrite=false）。", "policy_denied");
    std::string content, why;
    if (!readTextCapped(abs, 4 * 1024 * 1024, content, why)) return fail(why, "edit_failed");

    size_t first = content.find(oldText);
    if (first == std::string::npos)
        return fail("未找到要替换的文本（old 参数不匹配）。请先用 <read> 确认原文再重试。", "edit_not_found");
    const size_t second = content.find(oldText, first + oldText.size());
    if (second != std::string::npos && !replaceAllMatches)
        return fail("old 文本匹配多处，不唯一。请提供更长的唯一上下文；确需全部替换时显式指定 replace_all=true。",
                    "edit_ambiguous");
    size_t count = 0;
    size_t cursor = 0;
    std::string edited;
    constexpr size_t maxBytes = 4 * 1024 * 1024;
    for (size_t pos = first; pos != std::string::npos;
         pos = replaceAllMatches ? content.find(oldText, cursor) : std::string::npos) {
        if (pos - cursor + newText.size() > maxBytes - edited.size())
            return fail("编辑结果超过 4MB 上限，文件未修改。", "edit_too_big");
        edited.append(content, cursor, pos - cursor);
        edited.append(newText);
        cursor = pos + oldText.size();
        ++count;
    }
    if (content.size() - cursor > maxBytes - edited.size())
        return fail("编辑结果超过 4MB 上限，文件未修改。", "edit_too_big");
    edited.append(content, cursor, std::string::npos);
    if (!writeTextFile(abs, edited)) return fail("写入失败: " + abs, "edit_write_failed");
    std::ostringstream os;
    os << "已编辑 " << abs << " " << pathNote(wasRelative) << "：替换 " << count << " 处（原 "
       << utf8Length(oldText) << " 字符 -> " << utf8Length(newText) << " 字符）。"
       << outsideWorkspaceNote(abs);
    return makeResult(true, os.str());
}

ToolResult toolGrep(const ToolCall& call, ToolContext& ctx) {
    std::string pattern = ToolRegistry::argOf(call, "pattern");
    if (pattern.empty()) pattern = ToolRegistry::argOf(call, "query");
    if (pattern.empty()) pattern = trim(call.body);
    if (pattern.empty()) return fail("grep 需要 pattern 参数，例如 <grep pattern=\"TODO\" path=\"src\"/>");
    std::string path = ToolRegistry::argOf(call, "path", ".");
    std::string glob = ToolRegistry::argOf(call, "glob", "*");
    const int limit = std::max(1, std::min(500, ToolRegistry::intArgOf(call, "limit", 50)));
    const bool icase = ToolRegistry::boolArgOf(call, "icase", false);
    bool wasRelative = false;
    const std::string abs = absolutePath(path, &wasRelative);
    if (ctx.dryRun)
        return dryRunResult("正则搜索 " + quoteText(pattern) + " in " + abs + " glob=" + glob);
    std::regex re;
    if (!compileRegex(pattern, icase, re))
        return fail("正则表达式无效: " + quoteText(pattern) + "（ECMAScript 语法）", "bad_regex");

    std::vector<GrepHit> hits;
    int filesScanned = 0;
    if (dirExists(abs)) {
        grepWalk(abs, "", re, glob, hits, limit, filesScanned, 0);
    } else if (fileExists(abs)) {
        std::string content, why;
        if (readTextCapped(abs, 2 * 1024 * 1024, content, why)) {
            filesScanned = 1;
            std::vector<std::string> lines = split(content, '\n');
            for (size_t i = 0; i < lines.size() && (int)hits.size() < limit; i++) {
                std::string line = lines[i];
                if (!line.empty() && line.back() == '\r') line.pop_back();
                if (std::regex_search(line, re)) {
                    hits.push_back({fileName(abs), (int)i + 1,
                                    line.size() > 300 ? utf8Truncate(line, 300) : line});
                }
            }
        }
    } else {
        return fail("路径不存在: " + abs, "grep_failed");
    }

    std::ostringstream os;
    os << "grep " << quoteText(pattern) << " in " << abs << " glob=" << glob
       << "（跳过 build*/third_party/legacy/UserData/.git）扫描 " << filesScanned << " 个文件，命中 "
       << hits.size() << " 条" << ((int)hits.size() >= limit ? "（已达上限）" : "") << ":\n";
    for (auto& h : hits) os << "  " << h.file << ":" << h.line << ": " << h.text << "\n";
    if (hits.empty()) os << "（没有命中；可换关键词或把 glob 放宽为 *）";
    ToolResult r = makeResult(true, os.str());
    Json data;
    data["hits"] = (int)hits.size();
    data["filesScanned"] = filesScanned;
    r.dataJson = data.dump();
    return r;
}

// ------------------------------------------------------------------ focus region / screen areas
// A sub-agent is told "your observation area is x,y,w,h" through a goal marker
// "[focus region=x,y,w,h; model=recon]" (see container.cpp). The loop parses the
// marker once and stores the region per worker thread; tools whose model call does
// not pass an explicit region default to it, so a recon agent only inspects its
// own slice of the screen instead of competing for the whole desktop.
thread_local RectI g_threadFocusRegion;

std::string rectToArgs(const RectI& r) {
    if (r.empty()) return std::string();
    char buf[96];
    snprintf(buf, sizeof(buf), "%d,%d,%d,%d", r.x, r.y, r.w, r.h);
    return buf;
}

// Parses "x,y,w,h" (commas, spaces or semicolons; also "x y w h").
bool parseRectString(const std::string& text, RectI* out) {
    if (!out) return false;
    std::vector<std::string> parts;
    std::string cur;
    for (char c : text) {
        if (c == ',' || c == ';' || c == ' ' || c == '\t' || c == '|' || c == '/') {
            if (!cur.empty()) parts.push_back(cur);
            cur.clear();
        } else {
            cur.push_back(c);
        }
    }
    if (!cur.empty()) parts.push_back(cur);
    if (parts.size() < 4) return false;
    int v[4] = {0, 0, 0, 0};
    for (int i = 0; i < 4; i++) {
        char* end = nullptr;
        const long parsed = strtol(parts[(size_t)i].c_str(), &end, 10);
        if (end == parts[(size_t)i].c_str()) return false;
        v[i] = (int)parsed;
    }
    RectI r(v[0], v[1], v[2], v[3]);
    if (r.w <= 0 || r.h <= 0) return false;
    *out = r;
    return true;
}

// Region for a tool call: explicit region="x,y,w,h" > x/y/w/h attrs > agent focus region.
RectI regionFromCall(const ToolCall& call, bool fallbackToFocus = true) {
    RectI r;
    const std::string rs = ToolRegistry::argOf(call, "region");
    if (!rs.empty() && parseRectString(rs, &r)) return r;
    if (!ToolRegistry::argOf(call, "w").empty()) {
        RectI q(ToolRegistry::intArgOf(call, "x", 0), ToolRegistry::intArgOf(call, "y", 0),
                ToolRegistry::intArgOf(call, "w", 0), ToolRegistry::intArgOf(call, "h", 0));
        if (!q.empty()) return q;
    }
    if (fallbackToFocus) return g_threadFocusRegion;
    return RectI();
}

void implSetFocus(const RectI& region) { g_threadFocusRegion = region; }
RectI implGetFocus() { return g_threadFocusRegion; }

std::string implBuildMarker(const RectI& region, const std::string& modelTask) {
    if (region.empty() && modelTask.empty()) return std::string();
    std::ostringstream os;
    os << "[focus";
    if (!region.empty()) os << " region=" << rectToArgs(region);
    if (!modelTask.empty()) os << " model=" << modelTask;
    os << "]";
    return os.str();
}

bool implParseMarker(const std::string& goal, RectI* region, std::string* modelTask,
                     std::string* cleanGoal) {
    if (cleanGoal) *cleanGoal = goal;
    size_t pos = goal.find("[focus");
    if (pos == std::string::npos) return false;
    size_t end = goal.find(']', pos);
    if (end == std::string::npos) return false;
    const std::string inner = goal.substr(pos + 6, end - pos - 6);
    const size_t rp = inner.find("region=");
    if (rp != std::string::npos) {
        const size_t e = inner.find_first_of(" ;]", rp + 7);
        const std::string rs = inner.substr(rp + 7, (e == std::string::npos ? inner.size() : e) - rp - 7);
        RectI parsed;
        if (parseRectString(rs, &parsed) && region) *region = parsed;
    }
    const size_t mp = inner.find("model=");
    if (mp != std::string::npos) {
        const size_t e = inner.find_first_of(" ;]", mp + 6);
        const std::string ms = trim(inner.substr(mp + 6, (e == std::string::npos ? inner.size() : e) - mp - 6));
        if (!ms.empty() && modelTask) *modelTask = ms;
    }
    if (cleanGoal) {
        std::string text = goal.substr(0, pos);
        if (end + 1 < goal.size()) text += " " + goal.substr(end + 1);
        text = replaceAll(text, "  ", " ");
        *cleanGoal = trim(text);
    }
    return true;
}

// ------------------------------------------------------------------ builtin: dynamic vision / hearing

ToolResult toolDescribe(const ToolCall& call, ToolContext& ctx) {
    const RectI region = regionFromCall(call);
    if (ctx.dryRun)
        return dryRunResult("描述画面（颜色/亮度/细节/运动）" +
                            (region.empty() ? std::string() : " region=" + rectToArgs(region)));
    if (!ctx.vision) return fail("视觉引擎不可用", "no_vision");
    const bool motion = ToolRegistry::intArgOf(call, "motion", 1) != 0;
    VisualDescription d = ctx.vision->describe(region, motion);
    if (!d.ok) return fail("画面描述失败: " + d.error, "describe_failed");
    std::ostringstream os;
    if (!region.empty()) os << "（观察区域 region=" << rectToArgs(region) << "）\n";
    os << "画面描述: " << d.text << "\n";
    os << "主色: ";
    for (int i = 0; i < 3; i++) {
        if (d.dominantName[i].empty()) continue;
        char hex[16];
        snprintf(hex, sizeof(hex), "#%06X", (unsigned)(d.dominantColor[i] & 0xFFFFFF));
        os << d.dominantName[i] << "(" << (int)(d.dominantShare[i] * 100) << "% " << hex << ") ";
    }
    os << "\n亮度=" << (int)(d.brightness * 100) << "% 细节密度=" << (int)(d.edgeDensity * 1000) / 10.0
       << "% 变化率=" << (int)(d.changedRatio * 1000) / 10.0 << "%";
    if (d.flat) os << "（画面平坦：纯色/加载中/视频黑屏）";
    os << "\n提示: 画面很花但不是 UI 元素时（游戏/视频/canvas），用 <template_save/> 记住局部画面，"
          "再用 <rule>/<play> 做实时反应；需要真正「看懂」图像请把 vision 模型配成多模态（见 docs）。";
    ToolResult r = makeResult(true, os.str());
    Json data;
    data["brightness"] = d.brightness;
    data["edgeDensity"] = d.edgeDensity;
    data["changedRatio"] = d.changedRatio;
    data["flat"] = d.flat;
    r.dataJson = data.dump();
    return r;
}

ToolResult toolWatch(const ToolCall& call, ToolContext& ctx) {
    const double seconds = std::max(0.2, std::min(20.0, numArgOf(call, "seconds", 3.0)));
    const double fps = std::max(1.0, std::min(60.0, numArgOf(call, "fps", 15.0)));
    const RectI region = regionFromCall(call);
    if (ctx.dryRun)
        return dryRunResult("动态观察 " + std::to_string(seconds) + "s @" + std::to_string(fps) + "fps" +
                            (region.empty() ? std::string() : " region=" + rectToArgs(region)));
    if (!ctx.vision)
        return fail("动态视力不可用：视觉引擎未连接（--no-vision 或初始化失败）。", "no_vision");
    WatchResult wr = ctx.vision->watch(seconds, fps, region);
    if (!wr.ok && !wr.error.empty()) return fail("动态观察失败: " + wr.error, "watch_failed");

    std::ostringstream os;
    if (!region.empty()) os << "（观察区域 region=" << rectToArgs(region) << "）\n";
    os << "动态观察: " << (wr.summary.empty() ? "（无摘要）" : wr.summary) << "\n"
       << "帧数=" << wr.frames << " 时长=" << (int)wr.durationMs << "ms 平均变化率="
       << (int)(wr.avgChangedRatio * 1000) / 10.0 << "% 峰值="
       << (int)(wr.peakChangedRatio * 1000) / 10.0 << "% 场景切换=" << wr.sceneChanges << "\n";
    os << "主要运动: ";
    if (wr.tracks.empty()) {
        os << "无（画面基本静止）\n";
        os << "提示: 画面静止通常说明界面已加载完成；可以继续 <click>/<find> 操作目标。";
    } else {
        os << "\n";
        int shown = 0;
        for (auto& t : wr.tracks) {
            if (shown >= 3) break;
            os << "  #" << t.id << " box=(" << t.box.x << "," << t.box.y << "," << t.box.w << ","
               << t.box.h << ") 速度=" << (int)t.velocityPxPerSec << "px/s 方向=" << (int)t.directionDeg
               << "° 能量=" << (int)(t.energy * 100) / 100.0 << " age=" << t.ageFrames << "帧\n";
            shown++;
        }
        os << "提示: 若画面在动但目标静止 → 先 <see/> 确认；若运动停止可继续点击。";
    }
    ToolResult r = makeResult(true, os.str());
    Json data;
    data["frames"] = wr.frames;
    data["durationMs"] = wr.durationMs;
    data["avgChangedRatio"] = wr.avgChangedRatio;
    data["peakChangedRatio"] = wr.peakChangedRatio;
    data["sceneChanges"] = wr.sceneChanges;
    data["tracks"] = (int)wr.tracks.size();
    r.dataJson = data.dump();
    return r;
}


// ------------------------------------------------ builtin: fast local game loop
GameState& gameStateOf(ToolContext& ctx) {
    if (!ctx.game) ctx.game = std::make_shared<GameState>();
    return *ctx.game;
}

ToolResult toolTemplateSave(const ToolCall& call, ToolContext& ctx) {
    std::string name = trim(ToolRegistry::argOf(call, "name"));
    if (name.empty()) name = "tpl_" + std::to_string((long long)(ctx.step + 1));
    // Template names are also used as PNG file names: allow CJK (small local
    // models write Chinese names) but strip path separators / reserved chars.
    std::string safe;
    for (size_t i = 0; i < name.size(); i++) {
        const unsigned char c = (unsigned char)name[i];
        if (c == '/' || c == '\\' || c == ':' || c == '*' || c == '?' || c == '"' || c == '<' ||
            c == '>' || c == '|')
            continue;
        safe.push_back((char)c);
    }
    if (safe.size() > 80) safe = utf8Truncate(safe, 80);
    if (safe.empty()) return fail("模板名无效: " + name);
    name = safe;
    if (!ctx.vision) return fail("视觉引擎不可用，无法学习模板。", "no_vision");
    RectI region(ToolRegistry::intArgOf(call, "x", 0), ToolRegistry::intArgOf(call, "y", 0),
                 ToolRegistry::intArgOf(call, "w", 0), ToolRegistry::intArgOf(call, "h", 0));
    Frame frame;
    const bool got = region.empty() ? ctx.vision->capture().grab(frame, 0)
                                    : ctx.vision->capture().grabRegion(frame, region, 0);
    if (!got || frame.image.empty()) return fail("模板截图失败", "template_capture_failed");
    GameTemplate tmpl;
    tmpl.name = name;
    tmpl.image = frame.image;
    tmpl.sourceRect = RectI(frame.screenOrigin.x, frame.screenOrigin.y, frame.image.width(),
                            frame.image.height());
    tmpl.threshold = std::max(0.5, std::min(0.999, numArgOf(call, "threshold", 0.82)));
    // Persist for later sessions / inspection.
    const std::string dir = "UserData/templates";
    ensureDir(dir);
    const std::string path = dir + "/" + name + ".png";
    const bool saved = writeBinaryFile(path, tmpl.image.encodePng());
    // Replace an existing template with the same name.
    bool replaced = false;
    for (auto& existing : gameStateOf(ctx).templates) {
        if (existing.name == name) {
            existing = tmpl;
            replaced = true;
            break;
        }
    }
    if (!replaced) gameStateOf(ctx).templates.push_back(tmpl);
    std::ostringstream os;
    os << "已" << (replaced ? "更新" : "学习") << "模板 \"" << name << "\" "
       << tmpl.sourceRect.x << "," << tmpl.sourceRect.y << " " << tmpl.sourceRect.w << "x"
       << tmpl.sourceRect.h << " 阈值=" << tmpl.threshold << (saved ? ("，已保存 " + path) : "（PNG 保存失败）")
       << "\n提示: 用 <rule template=\"" << name << "\" action=\"click\"/> 把它变成自动反应规则，再 "
          "<play seconds=\"10\"/> 跑本地实时环。";
    ToolResult r = makeResult(true, os.str());
    Json data;
    data["name"] = name;
    data["w"] = tmpl.sourceRect.w;
    data["h"] = tmpl.sourceRect.h;
    data["saved"] = saved;
    r.dataJson = data.dump();
    return r;
}

ToolResult toolTemplateList(const ToolCall& call, ToolContext& ctx) {
    (void)call;
    std::ostringstream os;
    if (gameStateOf(ctx).templates.empty()) {
        os << "还没有模板。用 <template_save name=\"开始按钮\" x=\"..\" y=\"..\" w=\"..\" h=\"..\"/> "
              "学习一个。";
    } else {
        os << "已学习模板 " << gameStateOf(ctx).templates.size() << " 个:\n";
        for (const auto& t : gameStateOf(ctx).templates) {
            os << "  - " << t.name << " " << t.image.width() << "x" << t.image.height()
               << " 阈值=" << t.threshold << "\n";
        }
        os << "规则 " << gameStateOf(ctx).rules.size() << " 条（<rule .../>），用 <play seconds=\"10\"/> 执行。";
    }
    return makeResult(true, os.str());
}

ToolResult toolTemplateMatch(const ToolCall& call, ToolContext& ctx) {
    std::string name = trim(ToolRegistry::argOf(call, "name"));
    const GameTemplate* tmpl = nullptr;
    for (const auto& t : gameStateOf(ctx).templates)
        if (t.name == name) tmpl = &t;
    if (!tmpl) return fail("没有名为 \"" + name + "\" 的模板（先 <template_save/>）。", "no_template");
    if (!ctx.vision) return fail("视觉引擎不可用", "no_vision");
    Frame frame;
    if (!ctx.vision->capture().grab(frame, 0) || frame.image.empty())
        return fail("采集失败", "capture_failed");
    auto matches = cv::matchTemplate(frame.image, tmpl->image, 0.4f, 5);
    std::ostringstream os;
    if (matches.empty()) {
        os << "模板 \"" << name << "\" 当前未出现在画面上。";
    } else {
        const auto& best = matches[0];
        const PointI center = frame.toScreen(PointI(best.box.x + best.box.w / 2, best.box.y + best.box.h / 2));
        os << "模板 \"" << name << "\" 命中: 分数=" << best.score << " 屏幕坐标=(" << center.x << ","
           << center.y << ") 大小=" << best.box.w << "x" << best.box.h
           << (best.score >= tmpl->threshold ? "（超过阈值，可点击）" : "（低于阈值，画面可能只是相似）");
        for (size_t i = 1; i < matches.size() && i < 4; i++)
            os << "\n  备选: " << matches[i].score << " @ (" << matches[i].box.x + matches[i].box.w / 2
               << "," << matches[i].box.y + matches[i].box.h / 2 << ")";
    }
    ToolResult r = makeResult(true, os.str());
    Json data;
    data["matches"] = (int)matches.size();
    if (!matches.empty()) {
        data["score"] = matches[0].score;
        data["x"] = matches[0].box.x;
        data["y"] = matches[0].box.y;
    }
    r.dataJson = data.dump();
    return r;
}

ToolResult toolRule(const ToolCall& call, ToolContext& ctx) {
    GameRule rule;
    rule.name = trim(ToolRegistry::argOf(call, "name"));
    if (rule.name.empty()) rule.name = "rule_" + std::to_string((long long)gameStateOf(ctx).rules.size() + 1);
    rule.templateName = trim(ToolRegistry::argOf(call, "template"));
    if (!rule.templateName.empty()) {
        bool known = false;
        for (const auto& t : gameStateOf(ctx).templates)
            if (t.name == rule.templateName) known = true;
        if (!known)
            return fail("模板 \"" + rule.templateName +
                        "\" 不存在；先用 <template_save/> 学习，或 <template_list/> 查看。",
                        "no_template");
    }
    const std::string action = trim(ToolRegistry::argOf(call, "action"));
    if (action == "click") rule.action = GameRule::ActionKind::Click;
    else if (action == "keypress" || action == "key") rule.action = GameRule::ActionKind::KeyPress;
    else if (action == "keydown" || action == "hold") rule.action = GameRule::ActionKind::KeyDown;
    else if (action == "keyup" || action == "release") rule.action = GameRule::ActionKind::KeyUp;
    else if (!rule.templateName.empty()) rule.action = GameRule::ActionKind::Click;
    else return fail("rule 需要 action=\"click|keypress|keydown|keyup\"");
    rule.key = trim(ToolRegistry::argOf(call, "key"));
    if ((rule.action == GameRule::ActionKind::KeyPress || rule.action == GameRule::ActionKind::KeyDown ||
         rule.action == GameRule::ActionKind::KeyUp) &&
        rule.key.empty())
        return fail("按键规则需要 key，例如 key=\"w\" / key=\"space\" / key=\"ctrl+s\"。");
    rule.threshold = std::max(0.5, std::min(0.999, numArgOf(call, "threshold", 0.82)));
    rule.cooldownMs = std::max(0, ToolRegistry::intArgOf(call, "cooldown", 300));
    rule.minDelayMs = std::max(0, ToolRegistry::intArgOf(call, "delay", 0));
    rule.maxTriggers = std::max(0, ToolRegistry::intArgOf(call, "max_triggers", 0));
    rule.offsetX = ToolRegistry::intArgOf(call, "offset_x", 0);
    rule.offsetY = ToolRegistry::intArgOf(call, "offset_y", 0);
    rule.minMotion = std::max(0.0, std::min(1.0, numArgOf(call, "motion", 0.0)));
    const int rx = ToolRegistry::intArgOf(call, "x", 0);
    const int ry = ToolRegistry::intArgOf(call, "y", 0);
    const int rw = ToolRegistry::intArgOf(call, "w", 0);
    const int rh = ToolRegistry::intArgOf(call, "h", 0);
    if (rw > 0 && rh > 0) rule.searchRegion = RectI(rx, ry, rw, rh);
    gameStateOf(ctx).rules.push_back(rule);
    std::ostringstream os;
    os << "已添加规则 \"" << rule.name << "\": ";
    if (rule.templateName.empty())
        os << "当画面变化超过 " << rule.minMotion;
    else
        os << "当模板 \"" << rule.templateName << "\" 匹配分 >= " << rule.threshold;
    os << " → " << (rule.action == GameRule::ActionKind::Click
                        ? "点击命中处"
                        : (rule.action == GameRule::ActionKind::KeyPress ? "按键 " + rule.key
                                                                        : (rule.action == GameRule::ActionKind::KeyDown
                                                                               ? "按住 " + rule.key
                                                                               : "松开 " + rule.key)))
       << "，冷却 " << rule.cooldownMs << "ms" << (rule.maxTriggers > 0
                                                       ? ("，最多 " + std::to_string(rule.maxTriggers) + " 次")
                                                       : "")
       << "\n现在共 " << gameStateOf(ctx).rules.size() << " 条规则，用 <play seconds=\"10\" fps=\"30\"/> 开始实时反应。";
    return makeResult(true, os.str());
}

ToolResult toolPlay(const ToolCall& call, ToolContext& ctx) {
    const double seconds = std::max(0.5, std::min(120.0, numArgOf(call, "seconds", 10.0)));
    const double fps = std::max(1.0, std::min(120.0, numArgOf(call, "fps", 30.0)));
    const int maxActions = std::max(0, ToolRegistry::intArgOf(call, "max_actions", 0));
    if (gameStateOf(ctx).rules.empty())
        return fail("还没有规则。先 <template_save/> 学模板 + <rule .../> 定义反应，再 <play/>。",
                    "no_rules");
    if (ctx.dryRun)
        return dryRunResult("运行本地实时环 " + std::to_string(seconds) + "s @" + std::to_string(fps) + "fps，" +
                            std::to_string(gameStateOf(ctx).rules.size()) + " 条规则");
    if (!ctx.vision) return fail("视觉引擎不可用", "no_vision");
    GameLoop loop;
    loop.clearTemplates();
    for (const auto& t : gameStateOf(ctx).templates) loop.addTemplate(t);
    loop.clearRules();
    for (const auto& r : gameStateOf(ctx).rules) loop.addRule(r);

    GameLoopConfig cfg;
    cfg.fps = fps;
    cfg.maxSeconds = seconds;
    cfg.maxActions = maxActions;
    cfg.dryRun = false;
    GameLoopStats st = loop.run(&ctx.vision->capture(), cfg);

    std::ostringstream os;
    os << "本地实时环结束: " << st.summary() << "\n";
    if (!st.events.empty()) {
        os << "最近动作:\n";
        int shown = 0;
        for (size_t i = st.events.size(); i > 0 && shown < 5; i--) {
            const auto& ev = st.events[i - 1];
            os << "  +" << (int)ev.tMs << "ms " << ev.rule << " → " << ev.action << " @("
               << ev.screenPoint.x << "," << ev.screenPoint.y << ") score=" << ev.score << "\n";
            shown++;
        }
    }
    if (st.actions == 0)
        os << "没有触发任何规则：可能是模板没出现（画面不匹配/区域选错），或缩短冷却/降低阈值再试。";
    ToolResult r = makeResult(st.ok, os.str(), st.ok ? "" : "play_failed");
    Json data;
    data["frames"] = st.frames;
    data["fps"] = st.actualFps;
    data["actions"] = st.actions;
    data["matches"] = st.matches;
    data["firstActionMs"] = st.firstActionMs;
    data["avgMatchMs"] = st.avgMatchMs;
    r.dataJson = data.dump();
    return r;
}

ToolResult toolListen(const ToolCall& call, ToolContext& ctx) {
    const double seconds = std::max(0.2, std::min(10.0, numArgOf(call, "seconds", 3.0)));
    if (ctx.dryRun) return dryRunResult("听 " + std::to_string(seconds) + "s 并识别语音");
    if (!ctx.audio)
        return fail("听力不可用：音频引擎未初始化（CLI 加 --audio，或检查 src/audio 后端）。", "no_audio");
    ListenResult lr = ctx.audio->listen(seconds);
    std::ostringstream os;
    os << "听力 backend=" << (lr.backend.empty() ? "none" : lr.backend) << " 时长=" << (int)lr.durationMs
       << "ms 平均响度=" << (int)(lr.rmsAvg * 100) / 100.0 << " 峰值=" << (int)(lr.rmsPeak * 100) / 100.0
       << " 有声音=" << (lr.heardSound ? 1 : 0) << "\n";
    if (!lr.transcript.empty()) os << "识别文本: " << quoteText(lr.transcript);
    else if (lr.heardSound) os << "识别文本: （有声音但没有识别出文字）";
    else os << "识别文本: （静音）";
    if (!lr.error.empty()) os << "\n错误: " << lr.error;
    if (!lr.wavPath.empty()) os << "\n音频已保存: " << lr.wavPath;
    ToolResult r = makeResult(lr.ok, os.str(), lr.ok ? "" : "listen_failed");
    Json data;
    data["ok"] = lr.ok;
    data["transcript"] = lr.transcript;
    data["rmsAvg"] = lr.rmsAvg;
    data["rmsPeak"] = lr.rmsPeak;
    data["heardSound"] = lr.heardSound;
    data["backend"] = lr.backend;
    r.dataJson = data.dump();
    return r;
}

ToolResult toolSoundLevel(const ToolCall& call, ToolContext& ctx) {
    const int ms = std::max(20, std::min(2000, ToolRegistry::intArgOf(call, "ms", 120)));
    if (ctx.dryRun) return dryRunResult("探测 " + std::to_string(ms) + "ms 的环境响度");
    if (!ctx.audio) return fail("听力不可用：音频引擎未初始化（CLI 加 --audio）。", "no_audio");
    AudioLevel level = ctx.audio->probeLevel(ms);
    std::ostringstream os;
    os << "当前响度: rms=" << (int)(level.rms * 100) / 100.0 << " peak=" << (int)(level.peak * 100) / 100.0
       << " 有声音=" << (level.heardSound ? 1 : 0) << "（采样 " << ms << "ms）";
    if (!level.heardSound) os << "\n提示: 静音环境下无法用声音判断状态，改用 <see/> 或 <watch/>。";
    return makeResult(true, os.str());
}

// ------------------------------------------------------------------ builtin: see / screenshot
ToolResult toolSee(const ToolCall& call, ToolContext& ctx) {
    if (!ctx.vision) {
        if (ctx.dryRun) {
            ToolResult r = makeResult(
                true, "[dry-run] 截图+感知（视觉引擎未连接，离线模式返回占位观察；真实运行时这里会返回元素列表）");
            r.needScreenshot = true;
            return r;
        }
        return noVision();
    }
    PerceiveOptions opts;
    opts.wantFrame = true;
    opts.wantUia = ctx.vision->config().enableUia;
    opts.wantOcr = ctx.vision->config().enableOcr && ToolRegistry::boolArgOf(call, "ocr", false);
    opts.wantCv = ctx.vision->config().enableCv;
    opts.roi = regionFromCall(call);  // sub-agent focus region (empty = whole desktop)
    Snapshot snap = ctx.vision->perceive(opts);
    ToolSession& ss = session();
    ss.snapshot = snap;
    ss.snapshotMs = nowMs();

    if (snap.frame.empty() && snap.elements.empty())
        return makeResult(false, "截图失败: 采集/感知未返回任何数据（检查 DXGI/GDI 采集与桌面会话）。",
                          "see_failed");

    const int uia = countBySource(snap, ElementSource::Uia);
    const int ocr = countBySource(snap, ElementSource::Ocr);
    const int cvCount = countBySource(snap, ElementSource::Cv);
    std::ostringstream os;
    os << "截图 " << snap.frame.width() << "x" << snap.frame.height() << "（屏幕 " << snap.screenW
       << "x" << snap.screenH << "，原点 " << fmtPoint(PointI(snap.screenOrigin.x, snap.screenOrigin.y))
       << "）";
    if (!snap.foregroundTitle.empty())
        os << " 前台窗口: " << quoteText(shortText(snap.foregroundTitle, 80));
    if (!snap.foregroundProcess.empty()) os << " [" << snap.foregroundProcess << "]";
    os << "\n元素 " << snap.elements.size() << "（UIA " << uia << " / OCR " << ocr << " / CV " << cvCount
       << "）";
    if (!snap.ocrLines.empty()) os << " OCR 行 " << snap.ocrLines.size();
    os << " | 耗时 capture=" << (int)snap.captureMs << "ms uia=" << (int)snap.uiaMs << "ms ocr="
       << (int)snap.ocrMs << "ms cv=" << (int)snap.cvMs << "ms total=" << (int)snap.totalMs << "ms";
    if (snap.cursorVisible) os << " 光标 " << fmtPoint(snap.cursor);
    const int obsCap = ctx.runtime ? std::max(4, ctx.runtime->observationMaxElements()) : 12;
    os << "\n可见可交互元素（前 " << obsCap << " 个，用 target 定位即可，无需换算像素）:\n";
    os << interestingElementsBlock(snap, obsCap);
    reportLocalUsage(ctx, "see", snap.totalMs);
    os << "提示: 点按钮/菜单/输入框优先 <click target=\"文本\"/>；找不到时用 <find query=\"...\"/> 看候选。";

    ToolResult r = makeResult(true, os.str());
    r.needScreenshot = true;
    Json data;
    data["elements"] = (int)snap.elements.size();
    data["ocrLines"] = (int)snap.ocrLines.size();
    data["foreground"] = snap.foregroundTitle;
    data["totalMs"] = snap.totalMs;
    r.dataJson = data.dump();
    return r;
}

ToolResult toolScreenshot(const ToolCall& call, ToolContext& ctx) {
    const std::string name = ToolRegistry::argOf(call, "name", "shot");
    if (ctx.dryRun) return dryRunResult("保存截图到 UserData/shots/" + name + "_*.png");
    if (!ctx.vision) return noVision();
    int maxWidth = ToolRegistry::intArgOf(call, "width", ctx.vision->config().agentShotWidth);
    std::vector<uint8_t> png = ctx.vision->screenshotPng(maxWidth);
    if (png.empty()) return fail("截图失败: PNG 编码为空（采集是否成功？）", "shot_failed");
    ensureDir("UserData/shots");
    ToolSession& ss = session();
    ss.shots++;
    char stamp[64];
    snprintf(stamp, sizeof(stamp), "%.0f_%d", wallClockMs(), ss.shots);
    const std::string path = "UserData/shots/" + lowerAscii(shortText(name, 24)) + "_" + stamp + ".png";
    if (!writeBinaryFile(path, png)) return fail("写文件失败: " + path, "shot_write_failed");
    std::ostringstream os;
    os << "已保存截图 " << path << "（" << formatBytes(png.size())
       << "，模型输入宽度上限 " << maxWidth << "px）。";
    ToolResult r = makeResult(true, os.str());
    Json data;
    data["path"] = path;
    data["bytes"] = (long long)png.size();
    r.dataJson = data.dump();
    return r;
}

// ------------------------------------------------------------------ builtin: find / click family
ToolResult toolFind(const ToolCall& call, ToolContext& ctx) {
    // `find` is read-only: it must work in dry-run mode too (the agent uses it to
    // inspect candidates before deciding on a real action).
    if (!ctx.vision) return noVision();
    std::string query = targetOf(call);
    if (query.empty()) return fail("find 需要 query/target 参数，例如 <find query=\"保存\"/>");
    const int maxResults = ToolRegistry::intArgOf(call, "max", 8);
    const bool wantInput = ToolRegistry::boolArgOf(call, "input", false);
    GroundResult gr = resolveTarget(ctx, query, maxResults, wantInput, roleHintArg(call),
                                    regionFromCall(call));

    std::ostringstream os;
    os << "find " << quoteText(query) << " -> 候选 " << gr.candidates.size() << " 个, found="
       << (gr.found ? 1 : 0) << " 置信度=" << (int)(gr.confidence * 100) / 100.0 << "\n";
    {
        const RectI roi = regionFromCall(call);
        if (!roi.empty()) os << "（搜索区域 region=" << rectToArgs(roi) << "）\n";
    }
    os << candidatesBlock(gr, 10);
    if (!gr.explanation.empty()) os << "解释: " << shortText(gr.explanation, 160) << "\n";
    if (gr.candidates.empty()) {
        os << "未找到匹配元素。" << retryHint(gr);
        return makeResult(false, os.str(), "not_found");
    }
    os << "建议: <click target=\"" << query << "\"/> 直接点最佳候选；或 <click rank=\"1\" target=\""
       << query << "\"/> 试次优候选。";
    ToolResult r = makeResult(true, os.str());
    Json data;
    data["found"] = gr.found;
    data["confidence"] = gr.confidence;
    data["candidates"] = Json::array();
    for (auto& c : gr.candidates) {
        Json cj;
        cj["id"] = c.element.id;
        cj["role"] = roleName(c.element.role);
        cj["text"] = c.element.text;
        cj["score"] = c.score;
        cj["x"] = c.element.screenBounds.x;
        cj["y"] = c.element.screenBounds.y;
        data["candidates"].push_back(cj);
    }
    r.dataJson = data.dump();
    return r;
}

// A scoped click posts only to a verified client area; it never uses SendInput.
ToolResult clickWithWindowEvidence(const ToolCall& call, ToolContext& ctx) {
    const auto evidence = std::move(ctx.windowEvidence);
    if (!evidence)
        return fail("没有可用的窗口证据；先用 <vlm window=.../> 重新观察。", "window_evidence_required");
    const auto parse = [&](const char* key, int& out) {
        const auto value = ToolRegistry::argOf(call, key);
        const auto end = value.data() + value.size();
        const auto result = std::from_chars(value.data(), end, out);
        return result.ec == std::errc{} && result.ptr == end;
    };
    POINT pt{};
    int x = 0, y = 0;
    if (!parse("x", x) || !parse("y", y) || !evidence->region.contains(PointI(x, y)))
        return fail("点击坐标必须是证据区域内的整数；请重新观察。", "window_point_outside");
    pt.x = x;
    pt.y = y;
    constexpr double maxEvidenceAgeMs = 15000;
    if (VisionModelClient::verifyWindowEvidence(*evidence, maxEvidenceAgeMs) != WindowEvidenceCheck::Match)
        return fail("窗口证据已变化、过期或不可用；未点击，请重新观察。", "window_evidence_stale");
    const HWND root = static_cast<HWND>(evidence->handle);
    const HWND receiver = WindowFromPoint(pt);
    DWORD pid = 0;
    if (!receiver || GetAncestor(receiver, GA_ROOT) != root ||
        !GetWindowThreadProcessId(receiver, &pid) || pid != evidence->pid || !IsWindowEnabled(receiver))
        return fail("落点被遮挡或不属于证据窗口；未点击。", "window_point_blocked");
    RECT window{}, client{};
    if (!GetWindowRect(root, &window) || !ScreenToClient(receiver, &pt) ||
        !GetClientRect(receiver, &client) || !PtInRect(&client, pt) ||
        pt.x > SHRT_MAX || pt.y > SHRT_MAX ||
        !(evidence->windowBounds == RectI(window.left, window.top, window.right - window.left,
                                          window.bottom - window.top)))
        return fail("窗口位置已变，或落点不在客户区；未点击。", "window_point_blocked");
    if (ctx.runtime && (ctx.runtime->cancelRequested() || ctx.runtime->stopRequested()))
        return fail("运行已停止；未点击。", "cancelled");
    const LPARAM lp = MAKELPARAM(pt.x, pt.y);
    if (!PostMessageW(receiver, WM_LBUTTONDOWN, MK_LBUTTON, lp))
        return fail("窗口拒绝点击派发。", "window_dispatch_failed");
    if (!PostMessageW(receiver, WM_LBUTTONUP, 0, lp))
        return fail("仅派发了按下；结果不明，请检查窗口，不要重试。", "window_dispatch_partial");
    auto result = makeResult(true, "已向证据窗口排队投递左键消息；尚未验证应用是否处理，请重新观察。");
    result.dataJson = nlohmann::json{{"pointer", {{"x", x}, {"y", y}, {"method", "window_message"}}}}.dump();
    return result;
}

enum class ClickKind { Left, Double, Right };

ToolResult doClick(const ToolCall& call, ToolContext& ctx, ClickKind kind) {
    const char* label = kind == ClickKind::Left ? "click" : (kind == ClickKind::Double ? "dclick" : "rclick");
    std::string target = targetOf(call);
    const bool coord = hasCoordArg(call);
    if (target.empty() && !coord) return fail(std::string(label) + " 需要 target 或 x,y 参数。");
    if (ctx.dryRun) {
        std::ostringstream os;
        os << label << " target=\"" << target << "\"";
        if (coord) os << " @(" << ToolRegistry::argOf(call, "x") << "," << ToolRegistry::argOf(call, "y") << ")";
        if (kind != ClickKind::Left) os << " count=" << (kind == ClickKind::Double ? 2 : 1);
        return dryRunResult(os.str());
    }
    if (ctx.scopedCoordinateClicks && (call.args.count("x") || call.args.count("y"))) {
        if (kind != ClickKind::Left || !target.empty()) {
            ctx.windowEvidence.reset();
            return fail("窗口证据只支持单次坐标左键，不可混用 target。", "invalid_scope");
        }
        return clickWithWindowEvidence(call, ctx);
    }
    ctx.windowEvidence.reset();
    if (ctx.backgroundMode && (coord || kind != ClickKind::Left))
        return fail("后台模式只支持按控件执行单次左键；窗口坐标点击请先获取窗口证据。未发送鼠标输入。",
                    "background_unsupported");
    if (!ctx.vision) return noVision();

    ActionResult ar;
    GroundResult gr;
    int rank = ToolRegistry::intArgOf(call, "rank", 0);
    if (coord && target.empty()) {
        PointI pt(ToolRegistry::intArgOf(call, "x", 0), ToolRegistry::intArgOf(call, "y", 0));
        ar = ctx.vision->clickPoint(pt, kind == ClickKind::Double ? 2 : 1);
        // Right click at a point: fall back to a second click with the right button.
        if (kind == ClickKind::Right && ar.ok) {
            // engine clickPoint is left-only; note it so the model knows.
            ar.observation += "（像素坐标右键请改用 target）";
        }
    } else {
        const bool wantInput = false;
        gr = resolveTarget(ctx, target, 8, wantInput, roleHintArg(call));
        const Candidate* best = pickCandidate(gr, rank);
        if (!best) {
            std::ostringstream os;
            os << label << " 失败: 未找到可点击的元素 " << quoteText(target) << "。\n";
            os << candidatesBlock(gr, 6);
            os << retryHint(gr);
            return makeResult(false, os.str(), "not_found");
        }
        ToolSession& ss = session();
        // Candidates coming from OCR/CV/memory live in the resolver's view, not in
        // the snapshot element array; those must be clicked by geometry instead of
        // by element id (a UIA element additionally gets the pattern-invoke path).
        const bool elementInSnapshot =
            !ss.snapshot.frame.empty() && best->element.id >= 0 &&
            ss.snapshot.element(best->element.id) != nullptr;
        if (ctx.backgroundMode) {
            // An OCR/CV match has no control identity. Never dispatch an unscoped
            // coordinate click when UIA cannot invoke the observed control.
            const bool ok = elementInSnapshot && best->element.source == ElementSource::Uia &&
                            (best->element.caps & CapInvoke) && ctx.vision->uia().ready() &&
                            ctx.vision->uia().invoke(best->element.id);
            ar.ok = ok;
            ar.observation = ok ? "后台模式 UIA Invoke 已派发，请重新观察确认结果。"
                                : "后台模式无法调用该控件；未回退到鼠标输入。可重新观察或使用窗口证据。";
            if (!ok) ar.error = "background_failed";
            ar.action.kind = ActionRecord::Click;
            ar.action.elementId = best->element.id;
            ar.action.region = best->element.screenBounds;
            ar.action.screenPoint = best->element.screenBounds.center();
            ar.action.startedMs = nowMs();
            ar.action.durationMs = nowMs() - ar.action.startedMs;
        } else if (elementInSnapshot && kind == ClickKind::Left) {
            ar = ctx.vision->clickElement(ss.snapshot, best->element.id);
        } else if (kind == ClickKind::Left && !best->element.screenBounds.empty()) {
            ar = ctx.vision->clickPoint(best->element.screenBounds.center(), 1);
        } else if (kind == ClickKind::Double) {
            ar = ctx.vision->doubleClick(best->element.text.empty() ? target : best->element.text);
        } else if (kind == ClickKind::Right) {
            ar = ctx.vision->rightClick(best->element.text.empty() ? target : best->element.text);
        } else {
            ar = ctx.vision->click(target);
        }
    }

    ToolSession& ss = session();
    ss.lastAction = ar;
    ss.lastActionName = label;
    ss.hasAction = true;

    std::ostringstream os;
    if (ar.ok) {
        os << "已" << (kind == ClickKind::Left ? "点击" : (kind == ClickKind::Double ? "双击" : "右键点击"));
        if (!gr.candidates.empty()) {
            const Candidate* used = pickCandidate(gr, rank);
            if (used) os << " " << elementLine(used->element, used->score, false);
        } else if (coord) {
            os << " @(" << ToolRegistry::argOf(call, "x") << "," << ToolRegistry::argOf(call, "y") << ")";
        }
        if (rank > 0) os << "（候选 rank=" << rank << "）";
        if (!ar.observation.empty() && ar.observation.find("已") == std::string::npos)
            os << " | " << shortText(ar.observation, 120);
        os << verifySuffix(ar);
        const std::string used = actionDescription(ar);
        if (!used.empty()) os << " 实际命中=" << used;
    } else {
        os << label << " 失败: " << (ar.error.empty() ? "动作未执行" : ar.error);
        if (!ar.observation.empty()) os << " | " << shortText(ar.observation, 160);
        os << "\n";
        os << candidatesBlock(gr, 6);
        os << retryHint(gr);
    }
    ToolResult r = makeResult(ar.ok, os.str(), ar.ok ? "" : "action_failed");
    if (ar.ok) {
        r.needScreenshot = false;
        r.dataJson = nlohmann::json{{"pointer", {{"x", ar.action.screenPoint.x},
            {"y", ar.action.screenPoint.y}, {"method", ctx.backgroundMode ? "uia" : "desktop"}}}}.dump();
    }
    return r;
}

ToolResult toolClick(const ToolCall& call, ToolContext& ctx) { return doClick(call, ctx, ClickKind::Left); }
ToolResult toolDoubleClick(const ToolCall& call, ToolContext& ctx) { return doClick(call, ctx, ClickKind::Double); }
ToolResult toolRightClick(const ToolCall& call, ToolContext& ctx) { return doClick(call, ctx, ClickKind::Right); }

// ------------------------------------------------------------------ builtin: type / key / scroll / hover
ToolResult toolType(const ToolCall& call, ToolContext& ctx) {
    std::string target = targetOf(call);
    std::string text = ToolRegistry::argOf(call, "text");
    if (text.empty()) text = call.body;
    if (text.empty()) return fail("type 需要 text 参数，例如 <type target=\"搜索框\" text=\"paperclip\"/>");
    if (target == text) target.clear();  // targetOf() falls back to text
    const bool clearFirst = ToolRegistry::boolArgOf(call, "clear", true);
    if (ctx.dryRun)
        return dryRunResult("type " + (target.empty() ? std::string("焦点元素") : quoteText(target)) +
                            " text=" + quoteText(shortText(text, 60)) + (clearFirst ? " (先清空)" : ""));
    if (!ctx.vision) return noVision();

    ActionResult ar;
    if (target.empty()) {
        // Nothing to ground on: type into whatever holds focus, like a human would.
        platform::typeUnicode(text);
        ar.ok = true;
        ar.observation = "已向焦点元素输入 " + std::to_string(utf8Length(text)) + " 个字符";
    } else {
        ar = ctx.vision->typeText(target, text, clearFirst);
    }
    ToolSession& ss = session();
    ss.lastAction = ar;
    ss.lastActionName = "type";
    ss.hasAction = true;

    std::ostringstream os;
    if (ar.ok) {
        os << "已在 " << (target.empty() ? std::string("焦点元素") : quoteText(target)) << " 输入 "
           << utf8Length(text) << " 个字符";
        if (!ar.observation.empty() && ar.observation.find("已") == std::string::npos)
            os << " | " << shortText(ar.observation, 120);
        os << verifySuffix(ar);
    } else {
        os << "输入失败: " << (ar.error.empty() ? "目标不可编辑或未找到" : ar.error);
        if (!ar.observation.empty()) os << " | " << shortText(ar.observation, 160);
        GroundResult gr = resolveTarget(ctx, target, 6, true, "edit");
        os << "\n可编辑候选:\n" << candidatesBlock(gr, 6);
        os << "建议: 先用 <find input=\"true\" query=\"" << target << "\"/> 确认输入框，或先 <click> 聚焦后再 <type text=\"...\"/>。";
    }
    return makeResult(ar.ok, os.str(), ar.ok ? "" : "type_failed");
}

ToolResult toolKey(const ToolCall& call, ToolContext& ctx) {
    std::string combo = ToolRegistry::argOf(call, "text");
    if (combo.empty()) combo = ToolRegistry::argOf(call, "key");
    if (combo.empty()) combo = ToolRegistry::argOf(call, "combo");
    if (combo.empty()) combo = trim(call.body);
    if (combo.empty()) return fail("key 需要 text 参数，例如 <key text=\"ctrl+s\"/>");
    if (ctx.dryRun) return dryRunResult("key " + quoteText(combo));
    if (!ctx.vision) return noVision();
    ActionResult ar = ctx.vision->keyPress(combo);
    ToolSession& ss = session();
    ss.lastAction = ar;
    ss.lastActionName = "key";
    ss.hasAction = true;
    std::ostringstream os;
    if (ar.ok) {
        os << "已按键 " << quoteText(combo) << verifySuffix(ar);
    } else {
        os << "按键失败 " << quoteText(combo) << ": " << (ar.error.empty() ? "未知按键组合" : ar.error);
        os << "\n建议: 键名用 vk 名称（enter, esc, tab, ctrl+s, alt+f4, f5, win, 空格用 space）。";
    }
    return makeResult(ar.ok, os.str(), ar.ok ? "" : "key_failed");
}

ToolResult toolScroll(const ToolCall& call, ToolContext& ctx) {
    std::string target = targetOf(call);
    int dy = ToolRegistry::intArgOf(call, "dy", ToolRegistry::intArgOf(call, "ticks", -3));
    if (dy == 0) dy = -3;
    int dx = ToolRegistry::intArgOf(call, "dx", 0);
    if (ctx.dryRun)
        return dryRunResult("scroll " + (target.empty() ? std::string("光标处") : quoteText(target)) + " dy=" +
                            std::to_string(dy) + " dx=" + std::to_string(dx));
    if (!ctx.vision) return noVision();
    ActionResult ar;
    if (target.empty() && hasCoordArg(call)) {
        platform::mouseMoveAbs(ToolRegistry::intArgOf(call, "x", 0), ToolRegistry::intArgOf(call, "y", 0));
        platform::mouseScroll(dy);
        ar.ok = true;
    } else if (target.empty()) {
        platform::mouseScroll(dy);
        ar.ok = true;
    } else {
        ar = ctx.vision->scroll(target, dy);
    }
    ToolSession& ss = session();
    ss.lastAction = ar;
    ss.lastActionName = "scroll";
    ss.hasAction = true;
    std::ostringstream os;
    if (ar.ok) os << "已滚动 " << (target.empty() ? std::string("焦点/光标处") : quoteText(target)) << " dy=" << dy
                  << verifySuffix(ar);
    else os << "滚动失败: " << (ar.error.empty() ? "目标不可滚动" : ar.error)
            << "\n建议: 先 <click> 聚焦目标面板，或改用 <key text=\"pagedown\"/>。";
    return makeResult(ar.ok, os.str(), ar.ok ? "" : "scroll_failed");
}

ToolResult toolHover(const ToolCall& call, ToolContext& ctx) {
    std::string target = targetOf(call);
    if (ctx.dryRun) return dryRunResult("hover " + (target.empty() ? std::string("(x,y)") : quoteText(target)));
    if (!ctx.vision) return noVision();
    ActionResult ar;
    if (target.empty() && hasCoordArg(call)) {
        platform::mouseMoveAbs(ToolRegistry::intArgOf(call, "x", 0), ToolRegistry::intArgOf(call, "y", 0));
        ar.ok = true;
    } else {
        ar = ctx.vision->hover(target);
    }
    std::ostringstream os;
    if (ar.ok) os << "已悬停 " << quoteText(target) << verifySuffix(ar);
    else os << "悬停失败: " << (ar.error.empty() ? "未找到目标" : ar.error);
    return makeResult(ar.ok, os.str(), ar.ok ? "" : "hover_failed");
}

// ------------------------------------------------------------------ builtin: wait / run / ask / think / done
ToolResult toolWaitAgent(const ToolCall& call, ToolContext& ctx);

ToolResult toolWait(const ToolCall& call, ToolContext& ctx) {
    // <wait name="recon1" timeout="20000"/> waits for a teammate; <wait ms="500"/> sleeps.
    const std::string teammate = ToolRegistry::argOf(call, "name");
    const std::string to = ToolRegistry::argOf(call, "to");
    if (!teammate.empty() || !to.empty()) return toolWaitAgent(call, ctx);
    int ms = ToolRegistry::intArgOf(call, "ms", ToolRegistry::intArgOf(call, "duration", 500));
    if (ms < 0) ms = 0;
    if (ms > 120000) ms = 120000;
    if (ctx.dryRun) return dryRunResult("wait " + std::to_string(ms) + "ms");
    sleepMs(ms);
    return makeResult(true, "已等待 " + std::to_string(ms) + "ms");
}

ToolResult toolRun(const ToolCall& call, ToolContext& ctx) {
    std::string cmd = ToolRegistry::argOf(call, "cmd");
    if (cmd.empty()) cmd = ToolRegistry::argOf(call, "command");
    if (cmd.empty()) cmd = trim(call.body);
    if (cmd.empty()) return fail("run 需要 cmd 参数，例如 <run cmd=\"dir\"/>");
    std::string cwd = ToolRegistry::argOf(call, "cwd");
    bool cwdRelative = false;
    std::string cwdAbs;
    if (!cwd.empty()) {
        cwdAbs = absolutePath(cwd, &cwdRelative);
        if (!dirExists(cwdAbs)) return fail("cwd 目录不存在: " + cwdAbs, "run_bad_cwd");
    }
    if (ctx.dryRun) {
        std::ostringstream os;
        os << "执行命令 " << quoteText(shortText(cmd, 120));
        if (!cwdAbs.empty()) os << " (cwd=" << cwdAbs << ")";
        return dryRunResult(os.str());
    }
    if (!ctx.policy.allowShell)
        return fail("shell 执行被权限策略禁用（allowShell=false）。", "policy_denied");
    const int timeoutMs = std::max(1000, std::min(600000, ToolRegistry::intArgOf(call, "timeout", 30000)));
    const std::string full = shellCommand(cmd, cwdAbs);
    platform::ProcessResult pr = platform::runCommand(full, timeoutMs, 64 * 1024, [&ctx] {
        return ctx.runtime && (ctx.runtime->cancelRequested() || ctx.runtime->stopRequested());
    });
    std::ostringstream os;
    os << "命令 " << quoteText(shortText(cmd, 160));
    if (!cwdAbs.empty()) os << " (cwd=" << cwdAbs << ")";
    os << " 退出码=" << pr.exitCode << " 用时=" << (int)pr.durationMs << "ms";
    if (pr.cancelled) os << " [已取消]";
    if (pr.timedOut) os << " [超时]";
    if (!pr.error.empty()) os << " 错误=" << pr.error;
    if (!pr.stdoutText.empty()) os << "\nSTDOUT:\n" << utf8Truncate(pr.stdoutText, 4000);
    else os << "\nSTDOUT: （空）";
    if (!pr.stderrText.empty()) os << "\nSTDERR:\n" << utf8Truncate(pr.stderrText, 800);
    if (pr.cancelled) return makeResult(false, os.str(), "cancelled");
    if (pr.timedOut) return makeResult(false, os.str(), "timeout");
    if (pr.launched && pr.exitCode != 0) os << "\n提示: 命令退出码非 0，检查参数/路径/权限后再重试。";
    return makeResult(pr.launched && pr.exitCode == 0, os.str(),
                      pr.launched ? (pr.exitCode == 0 ? "" : "nonzero_exit") : "run_failed");
}

ToolResult toolAsk(const ToolCall& call, ToolContext& ctx) {
    std::string question = trim(call.body);
    if (question.empty()) question = ToolRegistry::argOf(call, "question");
    if (question.empty()) question = ToolRegistry::argOf(call, "text");
    if (question.empty()) return fail("ask 需要在标签体内写问题，例如 <ask>保存到哪个目录?</ask>");
    if (question.size() > 1000) question = utf8Truncate(question, 1000);
    if (ctx.runtime && ctx.runtime->askHook()) {
        std::string answer = ctx.runtime->askHook()(question);
        if (answer.empty()) answer = "（用户未回答）";
        return makeResult(true, "用户回答: " + answer);
    }
    if (ctx.dryRun) return dryRunResult("向用户提问 " + quoteText(shortText(question, 80)));
    return makeResult(true,
                      "（当前没有接用户问答通道；请基于已有信息自行决策并继续，不要反复询问。）");
}

ToolResult toolThink(const ToolCall& call, ToolContext& ctx) {
    std::string body = trim(call.body);
    std::ostringstream os;
    os << "（已记录思考";
    if (!body.empty()) os << ": " << shortText(body, 160);
    os << "）";
    return makeResult(true, os.str());
}

ToolResult toolDone(const ToolCall& call, ToolContext& ctx) {
    std::string body = trim(call.body);
    if (body.empty()) body = ToolRegistry::argOf(call, "summary");
    ToolResult r = makeResult(true, body.empty() ? "任务完成（DONE），停止执行。" : "任务完成: " + body);
    r.done = true;
    return r;
}

// ------------------------------------------------------------------ builtin: ocr / uia / verify / learn
ToolResult toolOcr(const ToolCall& call, ToolContext& ctx) {
    if (ctx.dryRun) return dryRunResult("对当前帧运行 OCR");
    if (!ctx.vision) return noVision();
    ToolSession& ss = session();
    if (ss.snapshot.ocrLines.empty() || (nowMs() - ss.snapshotMs) > 2000.0) {
        PerceiveOptions opts;
        opts.wantUia = false;
        opts.wantCv = false;
        opts.wantOcr = true;
        ss.snapshot = ctx.vision->perceive(opts);
        ss.snapshotMs = nowMs();
    }
    const auto& lines = ss.snapshot.ocrLines;
    std::ostringstream os;
    os << "OCR 语言=" << ctx.vision->ocr().language() << " 行数=" << lines.size()
       << " 耗时=" << (int)ctx.vision->ocr().lastRecognizeMs() << "ms\n";
    int shown = 0;
    for (auto& line : lines) {
        if (shown >= 40) break;
        os << "  " << quoteText(shortText(line.text, 70)) << " @(" << line.bounds.x << ","
           << line.bounds.y << ")";

        if (!line.words.empty()) os << " words=" << line.words.size();
        os << "\n";
        shown++;
    }
    if (lines.empty()) os << "（当前帧没有识别到文字；可能目标窗口已最小化或画面无文本）";
    return makeResult(!lines.empty(), os.str(), lines.empty() ? "ocr_empty" : "");
}

ToolResult toolUia(const ToolCall& call, ToolContext& ctx) {
    if (ctx.dryRun) return dryRunResult("导出 UIA 元素列表");
    if (!ctx.vision) return noVision();
    UiaOptions opts;
    const std::string scope = lowerAscii(ToolRegistry::argOf(call, "scope", "foreground"));
    opts.foregroundOnly = (scope != "desktop");
    opts.fullDesktop = !opts.foregroundOnly;
    opts.maxElements = ToolRegistry::intArgOf(call, "max", 3000);
    const int count = ctx.vision->uia().refresh(opts);
    std::ostringstream os;
    os << "UIA 元素 " << count << " 个（" << (opts.foregroundOnly ? "前台窗口" : "全桌面") << ", 耗时 "
       << (int)ctx.vision->uia().lastRefreshMs() << "ms）\n";
    const auto& elems = ctx.vision->uia().elements();
    int shown = 0;
    for (auto& e : elems) {
        if (shown >= 40) break;
        if (!e.visible) continue;
        os << "  " << elementLine(e, e.score, false) << "\n";
        shown++;
    }
    return makeResult(count > 0, os.str(), count > 0 ? "" : "uia_empty");
}

ToolResult toolVerify(const ToolCall& call, ToolContext& ctx) {
    if (ctx.dryRun) return dryRunResult("验证上一次动作");
    if (!ctx.vision) return noVision();
    ActionExpectation exp;
    const std::string expect = lowerAscii(ToolRegistry::argOf(call, "expect", "change"));
    exp.expectAnyChange = true;
    if (expect == "gone") exp.expectElementGone = true;
    else if (expect == "text") exp.expectValueChange = true;
    else if (expect == "focus") exp.expectFocusChange = true;
    else if (expect == "window") exp.expectWindowChange = true;
    else if (expect == "toggle") exp.expectToggle = true;
    else if (expect == "none") exp.expectAnyChange = false;
    exp.expectedTextContains = ToolRegistry::argOf(call, "text");
    exp.targetElementId = ToolRegistry::intArgOf(call, "id", -1);
    exp.settleMs = ToolRegistry::intArgOf(call, "settle", 250);

    VerifyResult vr = ctx.vision->verifyLast(exp);
    ToolSession& ss = session();
    std::ostringstream os;
    os << "验证结果: " << verifyStatusName(vr.status) << "（" << shortText(vr.summary, 120) << "）"
       << " 变化区域=" << vr.changedRegions.size() << " 耗时=" << (int)vr.durationMs << "ms";
    if (!vr.evidence.empty()) {
        os << "\n证据:";
        int shown = 0;
        for (auto& ev : vr.evidence) {
            if (shown++ >= 5) break;
            os << "\n  [" << ev.kind << "] " << shortText(ev.detail, 100);
            if (!ev.region.empty()) os << " " << fmtRect(ev.region);
        }
    }
    if (!vr.ok())
        os << "\n结论: 动作可能未生效。" << (ss.lastActionName.empty() ? "" : " 上次动作=" + ss.lastActionName)
           << "。建议换候选/换策略，或先 <see/> 看看当前屏幕。";
    ToolResult r = makeResult(vr.ok(), os.str(), vr.ok() ? "" : "verify_failed");
    Json data;
    data["status"] = verifyStatusName(vr.status);
    data["changedRegions"] = (int)vr.changedRegions.size();
    data["durationMs"] = vr.durationMs;
    r.dataJson = data.dump();
    return r;
}

ToolResult toolLearn(const ToolCall& call, ToolContext& ctx) {
    std::string verdict = lowerAscii(ToolRegistry::argOf(call, "result"));
    bool success = ToolRegistry::boolArgOf(call, "success", true);
    if (verdict == "fail" || verdict == "failed" || verdict == "false" || verdict == "no")
        success = false;
    if (verdict == "success" || verdict == "ok" || verdict == "true" || verdict == "yes")
        success = true;
    if (ctx.dryRun)
        return dryRunResult(std::string("记录 grounding 反馈 success=") + (success ? "true" : "false"));
    if (!ctx.vision) return noVision();
    ctx.vision->feedback(success);
    std::ostringstream os;
    os << "已记录 grounding 反馈: " << (success ? "成功（提高该元素置信度）" : "失败（降低该元素置信度）");
    ToolSession& ss = session();
    if (!ss.lastActionName.empty()) os << "，对象=上次 " << ss.lastActionName;
    if (!ss.groundQuery.empty()) os << " 查询=" << quoteText(ss.groundQuery);
    return makeResult(true, os.str());
}

// ------------------------------------------------------------------ builtin: record / replay
ToolResult toolRecord(const ToolCall& call, ToolContext& ctx) {
    std::string action = lowerAscii(ToolRegistry::argOf(call, "action"));
    if (ctx.dryRun) return dryRunResult(std::string("录制控制 action=") + (action.empty() ? "toggle" : action));
    if (!ctx.vision) return noVision();
    if (action.empty()) action = ctx.vision->recorder().recording() ? "stop" : "start";
    if (action == "start" || action == "begin") {
        RecordOptions ro;
        ro.name = ToolRegistry::argOf(call, "name", "macro");
        ro.sampleHz = ToolRegistry::intArgOf(call, "hz", 120);
        if (!ctx.vision->recorder().start(ro))
            return fail("录制启动失败（可能已有录制在进行）", "record_failed");
        return makeResult(true, "开始录制宏 " + quoteText(ro.name) +
                                    "。用户操作桌面时会被记录；再次 <record action=\"stop\"/> 停止并保存。");
    }
    if (!ctx.vision->recorder().recording()) return fail("当前没有进行中的录制", "record_failed");
    Macro macro = ctx.vision->recorder().stop();
    if (macro.name.empty()) macro.name = ToolRegistry::argOf(call, "name", "macro");
    ctx.vision->memory().saveMacro(macro);
    std::ostringstream os;
    os << "已停止录制宏 " << quoteText(macro.name) << ": 事件 " << macro.events.size()
       << " 个，时长 " << (int)macro.durationMs << "ms，已保存到宏库。";
    return makeResult(true, os.str());
}

ToolResult toolReplay(const ToolCall& call, ToolContext& ctx) {
    std::string name = ToolRegistry::argOf(call, "name");
    if (name.empty()) name = trim(call.body);
    if (name.empty()) return fail("replay 需要 name 参数，例如 <replay name=\"macro\"/>");
    if (ctx.dryRun) return dryRunResult("回放宏 " + quoteText(name));
    if (!ctx.vision) return noVision();
    ReplayOptions ro;
    ro.speed = 1.0;
    ro.verifyCheckpoints = ToolRegistry::boolArgOf(call, "verify", true);
    ro.stopOnUserInput = ToolRegistry::boolArgOf(call, "stop_on_input", true);
    MacroPlayer player(ctx.vision);
    ReplayResult rr = player.playByName(ctx.vision->memory(), name, ro);
    std::ostringstream os;
    os << "回放宏 " << quoteText(name) << ": " << (rr.completed ? "完成" : "未完成")
       << " 步数=" << rr.stepsPlayed << " 用时=" << (int)rr.elapsedMs << "ms";
    if (rr.abortedByUser) os << " [用户中断]";
    if (rr.checkpointFailed) os << " [校验点不匹配]";
    if (!rr.failureReason.empty()) os << " 原因=" << shortText(rr.failureReason, 120);
    ToolSession& ss = session();
    ss.lastActionName = "replay";
    ss.hasAction = true;
    return makeResult(rr.completed, os.str(), rr.completed ? "" : "replay_failed");
}

// ------------------------------------------------------------------ builtin: spawn / delegate
ToolResult toolSpawn(const ToolCall& call, ToolContext& ctx) {
    std::string name = ToolRegistry::argOf(call, "name", "sub");
    std::string role = ToolRegistry::argOf(call, "role", "worker");
    std::string goal = trim(call.body);
    if (goal.empty()) goal = ToolRegistry::argOf(call, "goal");
    if (goal.empty()) goal = name;
    bool ui = ToolRegistry::boolArgOf(call, "ui", true);
    if (!ctx.runtime || !ctx.runtime->spawnHook())
        return fail("spawn 不可用：当前没有 Agent 容器（在 CLI 主 Agent 或 Studio 中运行才支持子 Agent）",
                    "no_container");
    // Optional focus region + model route: encoded into the goal marker so the
    // existing 4-argument spawn hook stays compatible.
    RectI region;
    const std::string regionText = ToolRegistry::argOf(call, "region");
    if (!regionText.empty() && !parseRectString(regionText, &region))
        return fail("spawn 的 region 格式应为 \"x,y,w,h\"（屏幕像素），收到: " + quoteText(regionText));
    const std::string modelTask = ToolRegistry::argOf(call, "model");
    if (ctx.dryRun)
        return dryRunResult("spawn 子 Agent " + quoteText(name) + " role=" + role + " model=" +
                            (modelTask.empty() ? "(按角色映射)" : modelTask) + " ui=" + (ui ? "1" : "0") +
                            (region.empty() ? "" : " region=" + rectToArgs(region)));
    std::string composedGoal = goal + implBuildMarker(region, modelTask);
    std::string info = ctx.runtime->spawnHook()(name, role, composedGoal, ui);
    std::ostringstream os;
    os << "已 spawn 子 Agent " << quoteText(name) << "（role=" << role
       << "，model=" << (modelTask.empty() ? "按角色映射" : modelTask) << "，ui=" << (ui ? 1 : 0);
    if (!region.empty()) os << "，region=" << rectToArgs(region);
    os << "）\n" << info;
    os << "\n子 Agent 已异步启动；用 <wait name=\"" << name
       << "\" timeout=\"20000\"/> 等结果，或 <send to=\"" << name
       << "\">...</send> 沟通；团队进度用 <team/> 看。";
    return makeResult(true, os.str());
}

ToolResult toolDelegate(const ToolCall& call, ToolContext& ctx) {
    std::string to = ToolRegistry::argOf(call, "to");
    if (to.empty()) to = ToolRegistry::argOf(call, "name");
    if (to.empty()) to = ToolRegistry::argOf(call, "agent");
    std::string task = trim(call.body);
    if (task.empty()) task = ToolRegistry::argOf(call, "task");
    if (to.empty()) return fail("delegate 需要 to 参数，例如 <delegate to=\"worker\">整理日志</delegate>");
    if (!ctx.runtime || !ctx.runtime->delegateHook())
        return fail("delegate 不可用：当前没有 Agent 容器", "no_container");
    if (ctx.dryRun) return dryRunResult("delegate 给 " + quoteText(to) + ": " + shortText(task, 80));
    std::string result = ctx.runtime->delegateHook()(to, task);
    return makeResult(true, "子 Agent " + quoteText(to) + " 执行结果:\n" + result);
}

// ------------------------------------------------------------------ builtin: workflow
// Systematized "common task" playbooks. Deterministic: returns the ordered tool
// sequence + a completion checklist; the model then executes the real tools.
ToolResult toolWorkflow(const ToolCall& call, ToolContext& ctx) {
    (void)ctx;
    const std::string kind = lowerAscii(trim(ToolRegistry::argOf(call, "kind")));
    const std::string goal = ToolRegistry::argOf(call, "goal");
    std::ostringstream os;
    os << "workflow=" << (kind.empty() ? "?" : kind);
    if (!goal.empty()) os << " goal=" << quoteText(shortText(goal, 120));
    os << "\n";
    if (kind == "research" || kind == "search" || kind == "web") {
        os << "研究/联网信息工作流（Research）:\n"
              "1) <web_search query=\"...\"/> 搜 1-2 组关键词（中英各一组更稳）。\n"
              "2) 对 1-3 个可靠来源（官方文档/官网/权威媒体）<http_fetch url=\"...\"/> 读正文。\n"
              "3) 提炼答案：3-5 条要点；每条标注来源；最后列出 **URL + 日期**。\n"
              "4) 网络不可用/无 key/结果为空：明确说明（Bing RSS/DuckDuckGo 可能超时/限速），"
              "给出配置 Tavily/Brave key 的位置；不得编造结果。\n"
              "完成验证 checklist: [ ] 至少一个可点击 URL [ ] 有日期/时间范围 [ ] 未凭记忆冒充最新 "
              "[ ] 结论与来源一致\n";
    } else if (kind == "files" || kind == "file") {
        os << "文件整理工作流（Files）:\n"
              "1) <ls path=\"...\"/> 看清目录；必要时 <glob pattern=\"...\"/>。\n"
              "2) 需要内容时 <read path=\"...\"/>；大文件先 <grep pattern=\"...\"/> 定位。\n"
              "3) 复制/移动/重命名用 <run cmd=\"...\"/>（先 dry-run 或 echo 验证路径/引号）。\n"
              "4) 写入用 <write path=\"...\" text=\"...\"/> 或 <edit path=\"...\"/>，写完 <read/> 复核。\n"
              "完成验证 checklist: [ ] 目标文件存在且大小/内容正确 [ ] 无意外覆盖 [ ] 源目录清理情况确认\n";
    } else if (kind == "software" || kind == "ui" || kind == "desktop") {
        os << "软件/桌面操作工作流（Software）:\n"
              "1) <activate title=\"...\"/> 聚焦目标窗口；<see/> 看界面。\n"
              "2) <find query=\"...\"/> 定位元素；用 <click target=\"...\"/> / <type target=\"...\" text=\"...\"/> / <key text=\"...\"/>。\n"
              "3) 每个动作后看验证结果；NoChange 时不要重复同一动作，换候选(rank=1)/快捷键/CLI。\n"
              "4) 命令行能完成的优先用 <run cmd=\"...\"/>；界面操作仅用于没有 CLI 的情况。\n"
              "完成验证 checklist: [ ] <see/> 或 <find/> 确认目标状态已改变 [ ] 无重复无效点击 [ ] 结果符合用户要求\n";
    } else if (kind == "coding" || kind == "code") {
        os << "代码任务工作流（Coding）:\n"
              "1) <ls/> + <grep pattern=\"...\"/> + <read path=\"...\"/> 定位相关文件与调用点。\n"
              "2) 小改动用 <edit path=\"...\" old=\"...\" new=\"...\"/>；新文件用 <write/>。\n"
              "3) <run cmd=\"...\"/> 跑构建/测试（失败先读完整报错，再最小修改）。\n"
              "4) 汇总改动文件与验证结果；不要重复同一失败命令，先分析原因。\n"
              "完成验证 checklist: [ ] 构建/测试通过 [ ] 改动最小且覆盖需求 [ ] 列出修改文件与验证命令\n";
    } else {
        return fail("workflow 需要 kind=research|files|software|coding（可带 goal），"
                    "例如 <workflow kind=\"research\" goal=\"最新 AI 新闻\"/>");
    }
    os << "\n执行方式: 按上面步骤调用真实工具（不要只复述计划）；完成前逐条核对 checklist。";
    ToolResult r = makeResult(true, os.str());
    return r;
}

// Common tool-error hints: turn failures into actionable next steps instead of
// letting the model retry the same failing call.
std::string actionableErrorHint(const std::string& tool, const std::string& error,
                                const std::string& observation) {
    const std::string e = lowerAscii(error);
    if (e == "not_found")
        return "建议: 换 target 关键词/加 rank=1，或先 <find query=\"...\"/> / <see/> 看候选；不要重复同一 target。";
    if (e == "no_vision")
        return "建议: 视觉不可用时改用 run/ls/read 等 CLI 工具完成任务。";
    if (e == "policy_denied")
        return "建议: 权限被设置禁用（设置→权限）；不要重复尝试，换不需要该权限的方案。";
    if (e == "web_search_failed" || e == "vlm_failed" || e == "no_config")
        return "建议: 检查 设置→API（key/base_url/网络）；不要用相同参数重试，可以先 <run cmd=\\\"...\\\"/> 验证网络。";
    if (e == "capture_failed" || e == "see_failed")
        return "建议: 稍后重试或指定 region；仍失败时用 run/CLI 收集信息。";
    if (e == "cancelled") return {};
    if (e == "timeout" || (tool != "run" && (observation.find("超时") != std::string::npos ||
                                              observation.find("timeout") != std::string::npos)))
        return "建议: 超时 → 缩小范围/加超时/换方法；不要原样重试。";
    if (tool == "run")
        return "建议: 检查命令是否存在/路径/引号（cmd 里双引号用 &quot; 转义），或改用单引号/PowerShell；"
               "不要原样重试。";
    return "建议: 不要再重复相同调用；换工具/参数，或先 <see/> / <ls/> / <run/> 收集信息。";
}

// ------------------------------------------------------------------ builtin: web search / fetch
std::string urlEncode(const std::string& in) {
    static const char* hex = "0123456789ABCDEF";
    std::string out;
    for (unsigned char c : in) {
        if (isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~')
            out.push_back((char)c);
        else {
            out.push_back('%');
            out.push_back(hex[c >> 4]);
            out.push_back(hex[c & 0xF]);
        }
    }
    return out;
}

std::string decodePercent(const std::string& in) {
    std::string out;
    for (size_t i = 0; i < in.size(); i++) {
        if (in[i] == '%' && i + 2 < in.size() && isxdigit((unsigned char)in[i + 1]) &&
            isxdigit((unsigned char)in[i + 2])) {
            auto hv = [](char c) -> int {
                if (c >= '0' && c <= '9') return c - '0';
                return 10 + (tolower((unsigned char)c) - 'a');
            };
            out.push_back((char)(hv(in[i + 1]) * 16 + hv(in[i + 2])));
            i += 2;
        } else if (in[i] == '+') {
            out.push_back(' ');
        } else {
            out.push_back(in[i]);
        }
    }
    return out;
}

struct WebResult {
    std::string title;
    std::string url;
    std::string snippet;
};

std::string stripHtmlToText(const std::string& html) {
    std::string out;
    bool inTag = false;
    bool inScript = false;
    std::string low = lowerAscii(html);
    for (size_t i = 0; i < html.size(); i++) {
        if (!inScript && low.compare(i, 7, "<script") == 0) {
            inScript = true;
            i += 6;
            continue;
        }
        if (inScript) {
            const size_t close = low.find("</script", i);
            if (close == std::string::npos) break;
            i = close + 8;
            inScript = false;
            continue;
        }
        const char c = html[i];
        if (inTag) {
            if (c == '>') inTag = false;
            continue;
        }
        if (c == '<') {
            inTag = true;
            continue;
        }
        out.push_back(c);
    }
    return trim(replaceAll(decodeXmlEntities(out), "  ", " "));
}

bool parseJsonResults(const std::string& body, std::vector<WebResult>& out) {
    Json j = Json::parse(body.begin(), body.end(), nullptr, false);
    if (j.is_discarded()) return false;
    const Json* arr = nullptr;
    if (j.contains("results") && j["results"].is_array()) arr = &j["results"];
    else if (j.contains("organic_results") && j["organic_results"].is_array()) arr = &j["organic_results"];
    else if (j.contains("web") && j["web"].is_object() && j["web"].contains("results") &&
             j["web"]["results"].is_array())
        arr = &j["web"]["results"];
    if (!arr) return false;
    for (const auto& item : *arr) {
        if (!item.is_object()) continue;
        WebResult r;
        r.title = item.value("title", item.value("name", ""));
        r.url = item.value("url", item.value("link", ""));
        r.snippet = item.value("content", item.value("snippet", item.value("description", "")));
        if (r.url.empty()) continue;
        out.push_back(std::move(r));
    }
    return true;
}

std::string rssField(const std::string& item, const std::string& tag) {
    const std::string open = "<" + tag;
    const size_t s = item.find(open);
    if (s == std::string::npos) return std::string();
    const size_t gt = item.find('>', s);
    if (gt == std::string::npos) return std::string();
    const size_t close = item.find("</" + tag, gt);
    if (close == std::string::npos) return std::string();
    std::string value = item.substr(gt + 1, close - gt - 1);
    value = replaceAll(replaceAll(value, "<![CDATA[", ""), "]]>", "");
    return trim(stripHtmlToText(decodeXmlEntities(value)));
}

// Bing RSS search results: <rss><channel><item><title><link><description>...
bool parseBingRss(const std::string& xml, std::vector<WebResult>& out) {
    size_t pos = 0;
    while ((pos = xml.find("<item", pos)) != std::string::npos) {
        const size_t end = xml.find("</item>", pos);
        if (end == std::string::npos) break;
        const std::string item = xml.substr(pos, end - pos);
        WebResult r;
        r.title = rssField(item, "title");
        r.url = rssField(item, "link");
        r.snippet = rssField(item, "description");
        pos = end + 7;
        if (r.url.empty()) continue;
        out.push_back(std::move(r));
    }
    return !out.empty();
}

// One search request against the configured provider / mock endpoint.
bool performSearch(const WebSearchConfig& cfg, const std::string& provider, const std::string& query,
                   int maxResults, std::vector<WebResult>& results, std::string& source,
                   std::string& error) {
    const bool mock = !cfg.baseUrl.empty();
    const int timeoutSec = std::max(1, cfg.timeoutMs / 1000);
    std::string base = cfg.baseUrl;
    if (base.empty()) {
        if (provider == "tavily") base = "https://api.tavily.com/search";
        else if (provider == "brave") base = "https://api.search.brave.com/res/v1/web/search";
        else if (provider == "serpapi") base = "https://serpapi.com/search.json";
        else base = "https://api.duckduckgo.com/";
    }
    if (mock) {
        // Mock/test endpoint: simple JSON contract {"results":[{title,url,snippet}]}.
        std::string url = base;
        url += (url.find('?') == std::string::npos ? "?" : "&");
        url += "q=" + urlEncode(query) + "&max=" + std::to_string(maxResults);
        HttpResponse resp = Http::get(url, {"User-Agent: Paperclip/1.0"}, timeoutSec);
        source = "mock";
        if (!resp.error.empty()) {
            error = "搜索请求失败: " + resp.error;
            return false;
        }
        if (resp.status < 200 || resp.status >= 300) {
            error = "搜索服务返回 HTTP " + std::to_string(resp.status) + "：" +
                    shortText(resp.body, 160);
            return false;
        }
        if (resp.body.find("<rss") != std::string::npos ||
            resp.body.find("<item") != std::string::npos) {
            source = "mock-rss";
            parseBingRss(resp.body, results);
        } else {
            parseJsonResults(resp.body, results);
        }
        return true;
    }
    if (provider == "tavily") {
        source = "tavily";
        if (cfg.apiKey.empty()) {
            error = "Tavily 需要 API key（设置→API→联网搜索，或 option web_search_key）。";
            return false;
        }
        Json body;
        body["api_key"] = cfg.apiKey;
        body["query"] = query;
        body["max_results"] = maxResults;
        body["include_answer"] = false;
        HttpResponse resp = Http::postJson(base, body.dump(),
                                           {"Content-Type: application/json"}, timeoutSec);
        if (!resp.error.empty()) {
            error = "Tavily 请求失败: " + resp.error;
            return false;
        }
        if (resp.status < 200 || resp.status >= 300) {
            error = "Tavily 返回 HTTP " + std::to_string(resp.status) + "：" + shortText(resp.body, 160);
            return false;
        }
        parseJsonResults(resp.body, results);
        return true;
    }
    if (provider == "brave") {
        source = "brave";
        if (cfg.apiKey.empty()) {
            error = "Brave Search 需要 API key（设置→API→联网搜索，或 option web_search_key）。";
            return false;
        }
        const std::string url = base + (base.find('?') == std::string::npos ? "?" : "&") +
                                "q=" + urlEncode(query) + "&count=" + std::to_string(maxResults);
        HttpResponse resp = Http::get(url,
                                      {"Accept: application/json",
                                       "X-Subscription-Token: " + cfg.apiKey},
                                      timeoutSec);
        if (!resp.error.empty()) {
            error = "Brave 请求失败: " + resp.error;
            return false;
        }
        if (resp.status < 200 || resp.status >= 300) {
            error = "Brave 返回 HTTP " + std::to_string(resp.status) + "：" + shortText(resp.body, 160);
            return false;
        }
        parseJsonResults(resp.body, results);
        return true;
    }
    if (provider == "serpapi") {
        source = "serpapi";
        if (cfg.apiKey.empty()) {
            error = "SerpAPI 需要 API key（设置→API→联网搜索，或 option web_search_key）。";
            return false;
        }
        const std::string url = base + (base.find('?') == std::string::npos ? "?" : "&") +
                                "engine=google&q=" + urlEncode(query) + "&api_key=" +
                                urlEncode(cfg.apiKey) + "&num=" + std::to_string(maxResults);
        HttpResponse resp = Http::get(url, {"User-Agent: Paperclip/1.0"}, timeoutSec);
        if (!resp.error.empty()) {
            error = "SerpAPI 请求失败: " + resp.error;
            return false;
        }
        if (resp.status < 200 || resp.status >= 300) {
            error = "SerpAPI 返回 HTTP " + std::to_string(resp.status) + "：" +
                    shortText(resp.body, 160);
            return false;
        }
        parseJsonResults(resp.body, results);
        return true;
    }
    if (provider == "bing") {
        source = "bing-rss";
        const std::string url = base + (base.find('?') == std::string::npos ? "?" : "&") +
                                "format=rss&q=" + urlEncode(query) + "&count=" +
                                std::to_string(maxResults);
        HttpResponse resp = Http::get(url,
                                      {"User-Agent: Mozilla/5.0 (Windows NT 10.0) Paperclip/1.0",
                                       "Accept: application/rss+xml,application/xml,text/xml"},
                                      timeoutSec);
        if (!resp.error.empty()) {
            error = "Bing RSS 请求失败: " + resp.error;
            return false;
        }
        if (resp.status < 200 || resp.status >= 300) {
            error = "Bing RSS 返回 HTTP " + std::to_string(resp.status) + "（可能被 WAF/代理拦截）";
            return false;
        }
        if (!parseBingRss(resp.body, results) && results.empty())
            error = "Bing RSS 没有返回可解析结果（页面改版或被拦截）";
        return !results.empty();
    }
    // DuckDuckGo anonymous fallback: Instant Answer API, then HTML results.
    source = "duckduckgo";
    const std::string iaUrl = "https://api.duckduckgo.com/?q=" + urlEncode(query) +
                              "&format=json&no_html=1&skip_disambig=1";
    HttpResponse ia = Http::get(iaUrl, {"User-Agent: Paperclip/1.0"}, timeoutSec);
    if (ia.error.empty() && ia.status >= 200 && ia.status < 300) {
        Json j = Json::parse(ia.body.begin(), ia.body.end(), nullptr, false);
        if (!j.is_discarded()) {
            const std::string abstractText = j.value("AbstractText", "");
            const std::string abstractUrl = j.value("AbstractURL", "");
            if (!abstractText.empty() && !abstractUrl.empty())
                results.push_back({j.value("Heading", query), abstractUrl, abstractText});
            if (j.contains("RelatedTopics") && j["RelatedTopics"].is_array()) {
                for (const auto& t : j["RelatedTopics"]) {
                    if ((int)results.size() >= maxResults) break;
                    if (t.is_object() && t.contains("FirstURL") && t.contains("Text"))
                        results.push_back({query, t.value("FirstURL", ""), t.value("Text", "")});
                    else if (t.is_object() && t.contains("Topics") && t["Topics"].is_array()) {
                        for (const auto& s2 : t["Topics"]) {
                            if ((int)results.size() >= maxResults) break;
                            if (s2.is_object() && s2.contains("FirstURL"))
                                results.push_back(
                                    {query, s2.value("FirstURL", ""), s2.value("Text", "")});
                        }
                    }
                }
            }
        }
    }
    if (!results.empty()) return true;
    // HTML endpoint (tolerant regex; may be rate-limited).
    const std::string htmlUrl = "https://html.duckduckgo.com/html/?q=" + urlEncode(query);
    HttpResponse html = Http::get(htmlUrl, {"User-Agent: Mozilla/5.0 (Windows NT 10.0) Paperclip"},
                                  timeoutSec);
    if (!html.error.empty()) {
        error = "DuckDuckGo 请求失败（匿名兜底可能限速）: " + html.error +
                "。可配置搜索 API key 提升稳定性。";
        return false;
    }
    if (html.status < 200 || html.status >= 300) {
        error = "DuckDuckGo 返回 HTTP " + std::to_string(html.status) +
                "（匿名兜底限速），可配置搜索 API key。";
        return false;
    }
    try {
        std::regex linkRe(
            "<a[^>]*class=\"result__a\"[^>]*href=\"([^\"]+)\"[^>]*>(.*?)</a>",
            std::regex::icase);
        std::regex snipRe("<a[^>]*class=\"result__snippet\"[^>]*>(.*?)</a>", std::regex::icase);
        std::sregex_iterator it(html.body.begin(), html.body.end(), linkRe), end;
        std::vector<std::string> snippets;
        std::sregex_iterator sit(html.body.begin(), html.body.end(), snipRe);
        for (; sit != std::sregex_iterator(); ++sit) snippets.push_back((*sit)[1].str());
        size_t idx = 0;
        for (; it != end && (int)results.size() < maxResults; ++it, ++idx) {
            std::string href = (*it)[1].str();
            const size_t uddg = href.find("uddg=");
            if (uddg != std::string::npos) {
                const size_t amp = href.find('&', uddg);
                href = decodePercent(href.substr(uddg + 5, amp == std::string::npos
                                                            ? std::string::npos
                                                            : amp - uddg - 5));
            }
            if (href.rfind("http", 0) != 0) continue;
            WebResult r;
            r.url = href;
            r.title = trim(stripHtmlToText((*it)[2].str()));
            if (idx < snippets.size()) r.snippet = trim(stripHtmlToText(snippets[idx]));
            results.push_back(std::move(r));
        }
    } catch (...) {
        error = "DuckDuckGo 结果解析失败（匿名兜底限速或页面改版）。";
        return false;
    }
    return true;
}

std::string resolveWebProvider(const WebSearchConfig& cfg) {
    std::string p = lowerAscii(trim(cfg.provider));
    if (p.empty() || p == "auto") {
        const std::string base = lowerAscii(cfg.baseUrl);
        if (base.find("tavily") != std::string::npos) return "tavily";
        if (base.find("brave") != std::string::npos) return "brave";
        if (base.find("serpapi") != std::string::npos) return "serpapi";
        if (!cfg.apiKey.empty()) return "tavily";
        return "bing";  // no-key default: Bing RSS first, DuckDuckGo as fallback
    }
    if (p == "duckduckgo") return "ddg";
    return p;
}

ToolResult toolWebSearch(const ToolCall& call, ToolContext& ctx) {
    std::string query = ToolRegistry::argOf(call, "query");
    if (query.empty()) query = trim(call.body);
    if (query.empty()) return fail("web_search 需要 query，例如 <web_search query=\"最新 AI 新闻\"/>");
    if (!ctx.config) return fail("web_search 不可用：缺少配置指针", "no_config");
    WebSearchConfig cfg = ctx.config->webSearch();
    if (!cfg.enabled) return fail("web_search 已在设置中禁用（web_search_enabled=0）。");
    const int maxResults = std::max(1, std::min(10, ToolRegistry::intArgOf(call, "max", cfg.maxResults)));
    const std::string provider = resolveWebProvider(cfg);
    if (ctx.dryRun)
        return dryRunResult("联网搜索 provider=" + provider + " query=" + quoteText(shortText(query, 90)) +
                            " max=" + std::to_string(maxResults));
    // Browser-first (opt-in): when the headless browser is enabled, use its public
    // search result page; on failure fall back to the normal provider below.
    std::string browserFallbackNote;
    if (ctx.config->browserEnabled()) {
        std::vector<BrowserSearchItem> browserItems;
        std::string browserSource, browserError;
        if (browserSearch(*ctx.config, query, maxResults, browserItems, browserSource,
                          browserError)) {
            std::ostringstream bos;
            bos << "web_search " << quoteText(shortText(query, 120)) << "（数据源=" << browserSource
                << "，浏览器公开结果页，" << browserItems.size() << " 条）\n";
            for (size_t i = 0; i < browserItems.size(); i++) {
                bos << (i + 1) << ". " << shortText(browserItems[i].title, 160) << "\n   "
                    << browserItems[i].url << "\n";
                if (!browserItems[i].snippet.empty())
                    bos << "   " << shortText(browserItems[i].snippet, 300) << "\n";
            }
            bos << "下一步: <browser_open url=\"...\"/> 或 <http_fetch url=\"...\"/> 读来源；回答附链接。\n"
                   "范围: 仅公开搜索结果页；不登录、不绕过 CAPTCHA/反爬。\n";
            ToolResult br = makeResult(true, bos.str());
            Json bdata;
            bdata["source"] = browserSource;
            bdata["count"] = (int)browserItems.size();
            bdata["browser"] = true;
            bdata["results"] = Json::array();
            for (auto& it : browserItems) {
                Json o;
                o["title"] = it.title;
                o["url"] = it.url;
                o["snippet"] = it.snippet;
                bdata["results"].push_back(o);
            }
            br.dataJson = bdata.dump();
            return br;
        }
        browserFallbackNote = "（浏览器搜索失败: " + shortText(browserError, 160) + "；已回退 " +
                              provider + "）";
    }
    std::vector<WebResult> results;
    std::string source, err;
    bool ok = performSearch(cfg, provider, query, maxResults, results, source, err);
    std::string fallbackNote;
    // No-key default: Bing RSS first; if it fails/unavailable, try DuckDuckGo HTML.
    if (!ok && provider == "bing" && cfg.ddgFallback && cfg.baseUrl.empty()) {
        std::vector<WebResult> ddgResults;
        std::string ddgSource, ddgErr;
        if (performSearch(cfg, "ddg", query, maxResults, ddgResults, ddgSource, ddgErr)) {
            results = std::move(ddgResults);
            source = ddgSource + "(bing-fallback)";
            ok = true;
            fallbackNote = "Bing RSS 不可用，已回退 DuckDuckGo 匿名搜索（可能限速/结果不全）。";
        } else {
            err += "；DuckDuckGo 也失败: " + ddgErr;
        }
    }
    if (!ok) {
        std::ostringstream os;
        os << "联网搜索失败（provider=" << provider << "）：" << err << "\n";
        if (provider == "bing" || provider == "ddg")
            os << "原因判断: 当前网络/代理无法访问搜索源（Bing RSS / DuckDuckGo 匿名均可能被限速或被 WAF 拦截）。\n";
        os << "下一步: 在 设置→API→联网搜索 配置 Tavily/Brave/SerpAPI key（option web_search_provider "
              "tavily / brave / serpapi + option web_search_key <KEY>），或检查代理后重试。\n"
              "绝不编造搜索结果或链接。";
        return fail(os.str(), "web_search_failed");
    }
    ToolResult outResult = {{}};
    std::ostringstream os;
    os << "web_search " << quoteText(shortText(query, 120)) << "（数据源=" << source << "，"
       << results.size() << " 条）\n";
    if (!browserFallbackNote.empty()) os << browserFallbackNote << "\n";
    if (results.empty()) {
        os << "没有找到结果。可以换关键词、缩小/扩大范围，或直接 <run cmd=\"curl ...\"/> 访问已知站点；"
              "请勿编造结果。\n";
    }
    for (size_t i = 0; i < results.size(); i++) {
        os << (i + 1) << ". " << shortText(results[i].title, 160) << "\n";
        os << "   " << results[i].url << "\n";
        if (!results[i].snippet.empty()) os << "   " << shortText(results[i].snippet, 300) << "\n";
    }
    if (!results.empty())
        os << "下一步: 用 <http_fetch url=\"...\"/> 读取可靠来源正文；答复时附上链接。\n";
    if (source.rfind("bing", 0) == 0)
        os << "注意: 来源 Bing RSS（覆盖范围可能少于网页版；无 key 网络受限时可能被拦截，"
              "失败会回退 DuckDuckGo，两者都可能限速）。配置 Tavily/Brave key 更稳定。\n";
    else if (source.rfind("duckduckgo", 0) == 0)
        os << "注意: DuckDuckGo 匿名兜底可能限速/结果不全（当前网络/代理受限时可能超时）；"
              "配置搜索 API key 更稳定。\n";
    ToolResult r = makeResult(true, os.str());
    Json data;
    data["source"] = source;
    data["query"] = query;
    data["count"] = (int)results.size();
    data["results"] = Json::array();
    for (auto& x : results) {
        Json o;
        o["title"] = x.title;
        o["url"] = x.url;
        o["snippet"] = x.snippet;
        data["results"].push_back(o);
    }
    r.dataJson = data.dump();
    if (ctx.runtime) {
        UsageEvent ev;
        ev.kind = "local";
        ev.toolName = "web_search";
        ev.latencyMs = 0;
        ctx.runtime->reportUsage(ev);
    }
    return r;
}

ToolResult toolHttpFetch(const ToolCall& call, ToolContext& ctx) {
    std::string url = ToolRegistry::argOf(call, "url");
    if (url.empty()) url = trim(call.body);
    if (url.empty()) return fail("http_fetch 需要 url，例如 <http_fetch url=\"https://example.com\"/>");
    const std::string low = lowerAscii(url);
    if (low.rfind("http://", 0) != 0 && low.rfind("https://", 0) != 0)
        return fail("http_fetch 只支持 http(s) URL（不支持 file:// / 本地路径）。");
    if (ctx.dryRun) return dryRunResult("抓取网页 " + quoteText(shortText(url, 120)));
    const int maxChars = std::max(500, std::min(40000, ToolRegistry::intArgOf(call, "max_chars", 6000)));
    HttpResponse resp = Http::get(url, {"User-Agent: Mozilla/5.0 (Windows NT 10.0) Paperclip/1.0"}, 20);
    if (!resp.error.empty())
        return fail("网页抓取失败: " + resp.error +
                        "\n建议: 检查 URL/网络/代理；或用 <web_search> 换来源。",
                    "http_fetch_failed");
    if (resp.status < 200 || resp.status >= 300) {
        std::ostringstream os;
        os << "网页返回 HTTP " << resp.status << "（" << shortText(url, 120) << "）";
        if (!resp.body.empty()) os << "，响应开头: " << shortText(resp.body, 200);
        return fail(os.str(), "http_fetch_http_error");
    }
    std::string title;
    {
        const std::string lowBody = lowerAscii(resp.body);
        const size_t t0 = lowBody.find("<title");
        if (t0 != std::string::npos) {
            const size_t gt = lowBody.find('>', t0);
            const size_t t1 = lowBody.find("</title", gt == std::string::npos ? t0 : gt);
            if (gt != std::string::npos && t1 != std::string::npos && t1 > gt)
                title = stripHtmlToText(resp.body.substr(gt + 1, t1 - gt - 1));
        }
    }
    const std::string text = stripHtmlToText(resp.body);
    std::ostringstream os;
    if (!title.empty()) os << "标题: " << shortText(title, 200) << "\n";
    os << "URL: " << url << "\n";
    os << "正文（" << text.size() << " 字符，已提取纯文本";
    if ((int)text.size() > maxChars) os << "，截断到 " << maxChars;
    os << "）:\n";
    os << ((int)text.size() > maxChars ? text.substr(0, maxChars) : text) << "\n";
    ToolResult r = makeResult(true, os.str());
    Json data;
    data["url"] = url;
    data["status"] = (int)resp.status;
    data["title"] = title;
    data["chars"] = (int)text.size();
    r.dataJson = data.dump();
    return r;
}

// ------------------------------------------------------------------ builtin: stats
ToolResult toolStats(const ToolCall& call, ToolContext& ctx) {
    std::ostringstream os;
    if (!ctx.vision) {
        os << "视觉引擎未连接。Agent 运行时统计: 步数=" << ctx.step;
        return makeResult(true, os.str());
    }
    EngineStats st = ctx.vision->stats();
    const VisionConfig& vc = ctx.vision->config();
    os << "引擎: 截图=" << st.snapshots << " 动作=" << st.actions << " 验证成功=" << st.verifiedOk
       << " 验证失败=" << st.verifiedFail << "\n"
       << "平均耗时: perceive=" << (int)st.avgPerceiveMs << "ms uia=" << (int)st.avgUiaMs
       << "ms ocr=" << (int)st.avgOcrMs << "ms cv=" << (int)st.avgCvMs << "ms capture="
       << (int)st.avgCaptureMs << "ms\n"
       << "后端: capture=" << st.captureBackend << " ocr=" << st.ocrBackend
       << " uia=" << (st.uiaAvailable ? "yes" : "no") << " 线程=" << ctx.vision->workerThreads()
       << "\n配置: shot_width=" << vc.agentShotWidth << " ocr_on_demand=" << (vc.ocrOnDemand ? 1 : 0)
       << " capture_fps=" << vc.captureFps << " 记忆条目=" << ctx.vision->memory().entryCount();
    if (ctx.runtime) {
        os << "\nAgent: 当前步=" << ctx.step << " 日志行=" << ctx.runtime->recentLog(1).size();
    }
    return makeResult(true, os.str());
}

// ------------------------------------------------------------------ builtin: team bus / blackboard
// Names that always mean "the main/planner agent" (CLI uses "lead", older paths "main").
bool isLeadAlias(const std::string& name) {
    const std::string n = lowerAscii(trim(name));
    return n == "lead" || n == "main" || n == "planner" || n == "boss" || n == "主agent" ||
           n == "mainagent" || n == "lead-agent";
}

ToolResult toolSend(const ToolCall& call, ToolContext& ctx) {
    if (!ctx.bus) return fail("团队总线不可用：当前是单 Agent 模式（没有 AgentContainer）。", "no_bus");
    std::string to = ToolRegistry::argOf(call, "to");
    if (to.empty()) to = ToolRegistry::argOf(call, "agent");
    if (to.empty()) to = ToolRegistry::argOf(call, "name");
    std::string text = trim(call.body);
    if (text.empty()) text = ToolRegistry::argOf(call, "text");
    if (text.empty()) return fail("send 需要消息内容，例如 <send to=\"recon\">敌人在左上角</send>");
    if (text.size() > 2000) text = utf8Truncate(text, 2000);
    const std::string from = ctx.agentName.empty() ? "agent" : ctx.agentName;

    std::string note;
    // "lead" / "main" are one canonical planner inbox: messages addressed to an
    // unknown teammate fall back there instead of failing (a lost report is worse
    // than a slightly misrouted one — the planner still sees it).
    if (isLeadAlias(to)) {
        to = "lead";
        if (!isLeadAlias(from)) note = "（已送达主 Agent lead）";
        else note = "（lead 收件箱；主 Agent 可稍后 <inbox/> 查看）";
    } else if (!to.empty()) {
        AgentContainer* container = activeContainer();
        bool known = false;
        if (container) {
            for (auto& a : container->list())
                if (a.name == to) known = true;
        }
        if (container && !known) {
            note = "（没有名为 " + quoteText(to) + " 的队友，已转投主 Agent lead 的收件箱）";
            to = "lead";
        }
    }
    ctx.bus->send(from, to, text);
    std::ostringstream os;
    if (to.empty()) os << "已广播给全队: " << shortText(text, 140);
    else os << "已发送给 " << quoteText(to) << ": " << shortText(text, 140) << note;
    if (!to.empty()) os << "\n对方下一步会收到（它可以用 <inbox/> 读取）。";
    return makeResult(true, os.str());
}

ToolResult toolInbox(const ToolCall& call, ToolContext& ctx) {
    if (!ctx.bus) return fail("团队总线不可用：当前是单 Agent 模式。", "no_bus");
    const std::string me = ctx.agentName.empty() ? "agent" : ctx.agentName;
    const int maxMessages = std::max(1, std::min(100, ToolRegistry::intArgOf(call, "max", 20)));
    std::vector<BusMessage> msgs = ctx.bus->take(me, maxMessages);
    if (msgs.empty()) return makeResult(true, "收件箱为空（暂无队友消息）。");
    std::ostringstream os;
    os << "收到 " << msgs.size() << " 条消息（已从收件箱取出）:\n";
    for (auto& m : msgs)
        os << "  [" << (int)m.tMs << "ms] " << m.from << " -> "
           << (m.to.empty() ? "(广播)" : m.to) << ": " << shortText(m.text, 240) << "\n";
    return makeResult(true, os.str());
}

ToolResult toolBoardSet(const ToolCall& call, ToolContext& ctx) {
    if (!ctx.bus) return fail("团队黑板不可用：当前是单 Agent 模式。", "no_bus");
    std::string key = ToolRegistry::argOf(call, "key");
    std::string value = ToolRegistry::argOf(call, "value");
    if (value.empty()) value = ToolRegistry::argOf(call, "text");
    if (value.empty()) value = trim(call.body);
    if (key.empty())
        return fail("board_set 需要 key，例如 <board_set key=\"recon.enemy\" text=\"骑士 (980,420)\"/>");
    if (value.empty()) return fail("board_set 需要 text/value（要写入的内容）。");
    if (!key.empty() && key.find('.') == std::string::npos && trim(call.body).empty())
        (void)0;  // key format is free-form; "area.field" is the recommended convention
    const std::string owner = ctx.agentName.empty() ? "agent" : ctx.agentName;
    ctx.bus->boardSet(key, value, owner);
    std::ostringstream os;
    os << "已写入黑板 " << quoteText(key) << " = " << shortText(value, 200) << "（owner=" << owner
       << "）";
    return makeResult(true, os.str());
}

ToolResult toolBoardGet(const ToolCall& call, ToolContext& ctx) {
    if (!ctx.bus) return fail("团队黑板不可用：当前是单 Agent 模式。", "no_bus");
    std::string key = ToolRegistry::argOf(call, "key");
    if (key.empty()) return fail("board_get 需要 key，例如 <board_get key=\"recon.enemy\"/>");
    std::string value, owner;
    if (!ctx.bus->boardGet(key, &value, &owner))
        return makeResult(false, "黑板里还没有 " + quoteText(key) + "（可能还没人写入）。", "board_miss");
    std::ostringstream os;
    os << "黑板 " << quoteText(key) << " = " << value << "（owner=" << owner << "）";
    return makeResult(true, os.str());
}

ToolResult toolBoardList(const ToolCall& call, ToolContext& ctx) {
    if (!ctx.bus) return fail("团队黑板不可用：当前是单 Agent 模式。", "no_bus");
    std::vector<BoardEntry> entries = ctx.bus->boardList();
    if (entries.empty()) return makeResult(true, "黑板是空的（还没有人写入）。");
    std::ostringstream os;
    os << "黑板 " << entries.size() << " 条:\n";
    int shown = 0;
    for (auto& e : entries) {
        if (shown++ >= 30) {
            os << "  …（其余省略）\n";
            break;
        }
        os << "  " << e.key << " = " << shortText(e.value, 160) << "  (by " << e.owner << ")\n";
    }
    return makeResult(true, os.str());
}

ToolResult toolTeam(const ToolCall& call, ToolContext& ctx) {
    (void)call;
    AgentContainer* container = activeContainer();
    if (!container)
        return fail("没有多智能体容器：当前是单 Agent 模式。团队功能需要 CLI/Studio 以容器方式运行。",
                    "no_container");
    const std::vector<SubAgentInfo> agents = container->list();
    AgentBus* bus = ctx.bus ? ctx.bus : &container->bus();
    std::ostringstream os;
    {
        AgentContainer* teamContainer = activeContainer();
        const int cap = teamContainer ? teamContainer->maxSubAgents() : 0;
        os << "团队 " << agents.size() << " 个成员（上限="
           << (cap > 0 ? std::to_string(cap) : std::string("不限")) << "）:\n";
    }
    for (auto& a : agents) {
        os << "  - " << a.name << " role=" << a.role
           << " model=" << (a.modelTask.empty() ? "?" : a.modelTask)
           << " state=" << agentStateName(a.state) << (a.busy ? "(busy)" : "");
        if (!a.region.empty()) os << " region=" << rectToArgs(a.region);
        os << " 未读=" << bus->pending(a.name) << " 消息=" << a.messages;
        os << "\n";
        if (!a.lastReport.empty())
            os << "      最近: " << shortText(a.lastReport, 140) << "\n";
    }
    if (agents.empty()) os << "（还没有创建子 Agent；用 <spawn .../> 组建团队）\n";
    const std::string me = ctx.agentName.empty() ? "agent" : ctx.agentName;
    os << "我的名字=" << me << " 未读消息=" << bus->pending(me);
    return makeResult(true, os.str());
}

ToolResult toolWaitAgent(const ToolCall& call, ToolContext& ctx) {
    std::string name = ToolRegistry::argOf(call, "name");
    if (name.empty()) name = ToolRegistry::argOf(call, "to");
    if (name.empty())
        return fail("wait 需要 name（队友名）或 ms（等待毫秒），例如 <wait name=\"recon1\" timeout=\"20000\"/>");
    AgentContainer* container = activeContainer();
    // Waiting is a coordination aid, not a task step: it must never break the run.
    // Unknown names / dry-run planning / single-agent mode all return ok with a
    // warning instead of failing the agent.
    if (!container)
        return makeResult(true, "（单 Agent 模式没有团队；<wait name=\"" + name +
                                    "\"/> 已跳过。需要团队请用 CLI/Studio 的容器模式运行。）");
    const std::vector<SubAgentInfo> agents = container->list();
    const SubAgentInfo* info = nullptr;
    for (auto& a : agents)
        if (a.name == name) info = &a;
    if (!info) {
        return makeResult(true, "没有找到队友 " + quoteText(name) +
                                    "（可能未创建、或已完成并被清理、或 dry-run 只做规划不真正起子 Agent）。"
                                    "\n按\"已完成\"继续；需要真实结果请关闭 dry-run 后重跑。用 <team/> 看当前成员。",
                          "wait_unknown");
    }
    if (ctx.dryRun) {
        std::ostringstream os;
        os << "dry-run：队友 " << quoteText(name) << " 处于规划模式（不真实运行），不阻塞等待。state="
           << agentStateName(info->state);
        if (!info->region.empty()) os << " region=" << rectToArgs(info->region);
        os << "\n按\"已完成（dry-run）\"继续。";
        return makeResult(true, os.str(), "wait_dryrun");
    }
    int timeoutMs = ToolRegistry::intArgOf(call, "timeout", 20000);
    if (timeoutMs < 100) timeoutMs = 100;
    if (timeoutMs > 300000) timeoutMs = 300000;
    const double t0 = nowMs();
    const bool finished = container->join(name, timeoutMs);
    const double waited = nowMs() - t0;
    // Re-read after the wait (state may have changed).
    const std::vector<SubAgentInfo> after = container->list();
    for (auto& a : after)
        if (a.name == name) info = &a;
    std::ostringstream os;
    os << "队友 " << quoteText(name) << "（role=" << info->role << "）";
    if (finished)
        os << "已完成，等待 " << (int)waited << "ms。state=" << agentStateName(info->state);
    else
        os << "还在运行（等待 " << (int)waited << "ms 超时）。state=" << agentStateName(info->state)
           << (info->busy ? " busy" : "");
    if (!info->region.empty()) os << " region=" << rectToArgs(info->region);
    os << "\n";
    if (!info->result.empty()) os << "结果: " << info->result << "\n";
    if (!info->lastReport.empty() && info->lastReport != info->result)
        os << "最近报告: " << shortText(info->lastReport, 240) << "\n";
    if (info->messages > 0) os << "消息数: " << info->messages << "\n";
    if (!finished)
        os << "建议: 先做别的事，稍后再 <wait name=\"" << name
           << "\"/>；或用 <send to=\"" << name << "\">...</send> 追问进展。";
    // Always ok: a timed-out wait is information, not a hard tool failure.
    return makeResult(true, os.str(), finished ? "" : "wait_timeout");
}

// ------------------------------------------------------------------ builtin: VLM (hierarchical vision)

// Small local models frequently type the rectangle into the prompt instead of the
// region attribute: "<vlm prompt="图里是什么？ x=100 y=100 w=320 h=200">".
// Recover such coordinates so the crop (and the speed) is what the model meant.
bool parseRegionFromPrompt(const std::string& prompt, RectI* out) {
    int vals[4] = {0, 0, 0, 0};
    const char* keys[4] = {"x", "y", "w", "h"};
    for (int k = 0; k < 4; k++) {
        const std::string key = std::string(keys[k]) + "=";
        size_t pos = 0;
        while ((pos = prompt.find(key, pos)) != std::string::npos) {
            const char before = pos == 0 ? ' ' : prompt[pos - 1];
            const bool asciiSep = before == ' ' || before == ',' || before == ';' || before == '(';
            const bool cjkSep = pos >= 3 && prompt.compare(pos - 3, 3, "，") == 0;
            if (!asciiSep && !cjkSep) {
                pos += key.size();
                continue;
            }
            size_t v = pos + key.size();
            while (v < prompt.size() && prompt[v] == ' ') v++;
            int num = 0;
            size_t digits = 0;
            while (v < prompt.size() && isdigit((unsigned char)prompt[v]) && digits < 5) {
                num = num * 10 + (prompt[v] - '0');
                v++;
                digits++;
            }
            if (digits > 0) {
                vals[k] = num;
                break;
            }
            pos += key.size();
        }
    }
    if (vals[2] < 16 || vals[3] < 16) return false;
    *out = RectI(vals[0], vals[1], vals[2], vals[3]);
    return true;
}

ToolResult toolVlm(const ToolCall& call, ToolContext& ctx) {
    ctx.windowEvidence.reset();
    if (call.args.count("window")) ctx.scopedCoordinateClicks = true;
    std::string prompt = ToolRegistry::argOf(call, "prompt");
    if (prompt.empty()) prompt = trim(call.body);
    if (prompt.empty())
        return fail("vlm 需要 prompt，例如 <vlm prompt=\"这个对话框显示了什么？\"/>");
    if (!ctx.config) return fail("VLM 不可用：缺少配置指针（ToolContext.config）。", "no_config");
    const std::string target = ToolRegistry::argOf(call, "target");
    const std::string window = trim(ToolRegistry::argOf(call, "window"));
    if (call.args.count("window") && window.empty())
        return fail("窗口标题为空；未截取桌面。", "invalid_scope");
    VlmQuery q;
    q.prompt = prompt;
    q.system = ToolRegistry::argOf(call, "system");
    q.region = regionFromCall(call, target.empty() && window.empty());
    if (!window.empty()) {
        if (!target.empty()) return fail("window 与 target 不可同时使用；请用 region 限定窗口内区域。", "invalid_scope");
        if (q.region.empty() && (!ToolRegistry::argOf(call, "region").empty() ||
                                !ToolRegistry::argOf(call, "w").empty()))
            return fail("窗口截图区域无效。", "invalid_scope");
        if (!ctx.dryRun) {
            const auto windows = platform::listWindows();
            for (const auto& candidate : windows) {
                if (candidate.title != window) continue;
                if (q.windowHandle) return fail("窗口标题不唯一；未截取桌面。", "window_ambiguous");
                q.windowHandle = candidate.hwnd;
                q.windowPid = candidate.pid;
            }
            if (!q.windowHandle || !q.windowPid)
                return fail("未找到指定窗口；未截取桌面。", "window_not_found");
        }
    }
    q.modelTask = ToolRegistry::argOf(call, "model", "vision");
    // Explicit VLM calls must reach the image model when configured.
    // OCR-first dispatch belongs to ask_vision, not to this tool.
    const bool tokensGiven = !ToolRegistry::argOf(call, "max_tokens").empty() ||
                             !ToolRegistry::argOf(call, "max").empty();
    q.maxTokens = tokensGiven
                      ? std::max(16, std::min(2000, ToolRegistry::intArgOf(call, "max_tokens",
                                                                         ToolRegistry::intArgOf(call, "max", 0))))
                      : 0;  // 0 = auto (24 text/number, 120 description)
    q.temperature = 0.0;
    q.maxWidth = std::min(640, ToolRegistry::intArgOf(call, "max_width", 640));
    q.localFirst = false;
    q.cachePrompt = true;
    // Recover a rectangle the model typed into the prompt (small-model ergonomics).
    if (q.region.empty() && target.empty() && window.empty()) {
        RectI recovered;
        if (parseRegionFromPrompt(prompt, &recovered)) q.region = recovered;
    }
    // <vlm target="保存" .../>: scope the capture to the located control.
    if (q.region.empty() && !target.empty() && !ctx.dryRun) {
        if (!ctx.vision) return fail("无法定位指定控件；未截取桌面。", "target_not_found");
        GroundResult gr = ctx.vision->find(target);
        if (gr.candidates.empty() || gr.candidates[0].element.screenBounds.empty())
            return fail("未找到指定控件；未截取桌面。", "target_not_found");
        q.region = gr.candidates[0].element.screenBounds.expanded(10);
    }
    q.includeElements = ToolRegistry::boolArgOf(call, "elements", false);
    q.includeMotion = ToolRegistry::boolArgOf(call, "motion", false);
    if (ctx.dryRun)
        return dryRunResult("视觉大模型查询 model=" + q.modelTask + " prompt=" + quoteText(shortText(prompt, 90)) +
                            (q.region.empty() ? std::string()
                                              : " region=" + rectToArgs(q.region)));

    if (!visionBudgetAllows(ctx)) return visionBudgetExceeded(ctx);

    if (ctx.runtime && ctx.runtime->visionOffline())
        return makeResult(false, visionOfflineHint(ctx), "vision_offline");
    VisionModelClient client(*ctx.config, ctx.vision);
    if (ctx.runtime) client.setCostPolicy(ctx.runtime->visionCostPolicy());
    VlmAnswer a = client.ask(q);
    if (!a.ok && !a.localFallback && a.error.find("http") == std::string::npos &&
        (a.error.find("connect") != std::string::npos ||
         a.error.find("timeout") != std::string::npos ||
         a.error.find("resolve") != std::string::npos) &&
        ctx.runtime) {
        ctx.runtime->markVisionOffline(a.error);
    }
    reportVlmUsage(ctx, "vlm", a, false);
    std::ostringstream os;
    os << "VLM 查询（model=" << (a.model.empty() ? q.modelTask : a.model)
       << " method=" << (a.method.empty() ? std::string("unknown") : a.method)
       << " region=" << (a.region.empty() ? std::string("未取得") : rectToArgs(a.region)) << "）\n";
    if (a.ok && !a.text.empty()) {
        const std::string answerText = shortText(a.text, 200);
        if (a.text.size() > 200) {
            os << "回答: " << answerText << "\n（已截断，原文 " << a.text.size() << " 字节）\n";
        } else {
            os << "回答: " << a.text << "\n";
        }
        os << "耗时=" << (int)a.latencyMs << "ms tokens=" << a.promptTokens << "/" << a.completionTokens;
        ToolResult r = makeResult(true, os.str());
        Json data;
        data["ok"] = true;
        data["text"] = a.text;
        data["model"] = a.model;
        data["latencyMs"] = a.latencyMs;
        data["promptTokens"] = a.promptTokens;
        data["completionTokens"] = a.completionTokens;
        if (a.windowEvidence.handle) {
            ctx.windowEvidence = std::make_shared<const WindowEvidence>(a.windowEvidence);
            const double ageMs = std::max(0.0, nowMs() - a.windowEvidence.capturedMs);
            r.observation += "\n证据来源：指定窗口截图（返回时已过去 " +
                std::to_string(static_cast<long long>(ageMs)) + "ms；不代表当前画面已复核）。"
                " 如需单次坐标左键，使用证据区域内的屏幕 x,y；过期或失败后重新观察。";
            data["windowEvidence"] = {{"region", rectToArgs(a.windowEvidence.region)},
                                      {"windowBounds", rectToArgs(a.windowEvidence.windowBounds)},
                                      {"ageMsAtReturn", ageMs}};
        }
        r.dataJson = data.dump();
        return r;
    }
    if (a.localFallback) {
        os << "⚠ 未配置可用视觉模型：以下为【本地视觉回退】文本，不是 VLM 的真实回答。\n";
        os << "本地视觉: " << (a.text.empty() ? "(本地引擎也没有可用信息)" : a.text) << "\n";
        os << "提示: 在 Public/config.txt 增加一个多模态模型并加 `route vision <名字>`；"
              "没有视觉模型时请用 <describe/>/<find/>/<ocr/> 等本地工具。";
        return makeResult(true, os.str());
    }
    os << "VLM 调用失败: " << (a.error.empty() ? "未知错误（未配置视觉模型？）" : a.error) << "\n";
    os << "提示: 检查 Public/config.txt 是否有多模态模型 + `route vision <名字>`；"
          "未配置时可退回 <describe/>/<find/>/<ocr/>。";
    return makeResult(false, os.str(), "vlm_failed");
}


// ---------------------------------------------------------------- captcha pipeline
// Shared by <captcha> and <ask_vision>: crop the region, ask the VLM three times
// with progressively simpler prompts, clean the answer and only accept something
// that looks like a real code (3-8 alnum chars).
struct CaptchaOutcome {
    bool ok = false;
    std::string code;
    std::string raw;
    std::string error;
    double latencyMs = 0;
    RectI region;
};

bool runCaptchaPipeline(ToolContext& ctx, const RectI& region, CaptchaOutcome& out) {
    out = CaptchaOutcome();
    if (!visionBudgetAllows(ctx)) {
        out.error = visionBudgetExceeded(ctx).observation;
        return false;
    }
    out.region = region;
    if (!ctx.vision) {
        out.error = "视觉引擎不可用";
        return false;
    }
    if (!ctx.config) {
        out.error = "VLM 不可用：缺少配置指针";
        return false;
    }
    auto cleanCode = [](const std::string& raw) {
        std::string outCode;
        for (unsigned char c : raw) {
            if (isalnum(c)) outCode.push_back((char)toupper(c));
        }
        return outCode;
    };
    auto looksLikeCode = [](const std::string& code, int minLen, int maxLen) {
        if (code.size() < (size_t)minLen || code.size() > (size_t)maxLen) return false;
        int ok = 0;
        for (unsigned char c : code)
            if (isupper(c) || isdigit(c)) ok++;
        return ok * 2 >= (int)code.size();
    };
    const char* prompts[] = {
        "读出图中的验证码字符。只输出字符本身，不要空格、标点或任何解释。",
        "逐字符读出这张验证码图片的内容。只输出 4-6 个字符，不要空格和解释。",
        "这张验证码图片写了什么字符？只回答字符。",
    };
    std::string best, rawShown;
    double totalMs = 0;
    for (int attempt = 0; attempt < 3; attempt++) {
        VlmQuery q;
        q.prompt = prompts[attempt];
        q.system = "你是验证码识别助手：只输出字符本身，不要任何多余文字。";
        q.region = region;
        q.maxTokens = 0;      // auto (short text answer)
        q.temperature = 0.0;
        q.maxWidth = 640;
        q.localFirst = false; // captcha needs the VLM; local-first can't read it
        VisionModelClient client(*ctx.config, ctx.vision);
        if (ctx.runtime) client.setCostPolicy(ctx.runtime->visionCostPolicy());
        const VlmAnswer a = client.ask(q);
        totalMs += a.latencyMs;
        if (!a.ok) continue;
        rawShown = a.text;
        const std::string code = cleanCode(a.text);
        if (looksLikeCode(code, 3, 8)) {
            best = code;
            break;
        }
        if (best.empty() || code.size() > best.size()) best = code;
    }
    out.latencyMs = totalMs;
    out.raw = rawShown;
    if (best.empty()) {
        out.error = "验证码识别失败（3 次尝试都没有得到纯字符答案）";
        return false;
    }
    out.ok = true;
    out.code = best;
    return true;
}

// ---------------------------------------------------------------- builtin: captcha
ToolResult toolCaptcha(const ToolCall& call, ToolContext& ctx) {
    const std::string target = ToolRegistry::argOf(call, "target");
    RectI region = regionFromCall(call);
    if (region.empty()) {
        RectI recovered;
        if (parseRegionFromPrompt(ToolRegistry::argOf(call, "prompt"), &recovered)) region = recovered;
    }
    if (!ctx.vision) return fail("视觉引擎不可用", "no_vision");
    if (region.empty() && !target.empty()) {
        GroundResult gr = ctx.vision->find(target);
        if (!gr.candidates.empty() && !gr.candidates[0].element.screenBounds.empty())
            region = gr.candidates[0].element.screenBounds.expanded(12);
    }
    if (region.empty())
        return fail("captcha 需要 target=\"验证码图片\" 或 region=\"x,y,w,h\"。", "no_region");
    if (!ctx.config) return fail("VLM 不可用：缺少配置指针", "no_config");
    if (ctx.dryRun) return dryRunResult("识别验证码 region=" + rectToArgs(region));

    CaptchaOutcome out;
    if (!runCaptchaPipeline(ctx, region, out)) {
        std::ostringstream os;
        os << out.error << "。原始回答: " << (out.raw.empty() ? "(空)" : out.raw)
           << "\n提示: 用 region 更精确地框住验证码图片，或先 <screenshot/> 后人工确认。";
        return makeResult(false, os.str(), "captcha_failed");
    }
    std::ostringstream os;
    os << "验证码识别: \"" << out.code << "\"（region=" << rectToArgs(region) << "，共 "
       << (int)out.latencyMs << "ms）";
    if (out.raw != out.code) os << "\n原始回答: " << out.raw;
    os << "\n下一步: 用 <type target=\"验证码输入框\" text=\"" << out.code
       << "\"/> 填入并点击提交按钮；如果站点区分大小写，按返回的字符原样输入。";
    ToolResult r = makeResult(true, os.str());
    Json data;
    data["code"] = out.code;
    data["raw"] = out.raw;
    data["region"] = rectToArgs(region);
    r.dataJson = data.dump();
    return r;
}

// ---------------------------------------------------------------- ask_vision helpers
// OCR the exact region: crop the live frame (fast, ~60-100ms) instead of running
// OCR over the whole desktop. Returns false when OCR is unavailable/empty.
bool ocrRegionText(ToolContext& ctx, const RectI& region, std::string& text, std::string& err,
                   double* latencyMs) {
    const double t0 = nowMs();
    text.clear();
    if (!ctx.vision) {
        err = "视觉引擎不可用";
        return false;
    }
    if (!ctx.vision->config().enableOcr && ctx.vision->ocr().ready() == false) {
        err = "OCR 未启用（config vision.ocr=0）";
        return false;
    }
    Image crop;
    // Prefer a direct GDI grab of the region: DXGI duplication can return a stale
    // frame when the desktop is not producing new frames (seen on some VMs), which
    // would make region OCR read content from an older window and return nothing.
    if (!region.empty()) crop = platform::captureGdi(region);
    if (crop.empty()) {
        Frame frame;
        bool got = false;
        if (!region.empty()) got = ctx.vision->capture().grabRegion(frame, region, 0);
        if (!got) got = ctx.vision->capture().grab(frame, 0);
        if (!got || frame.image.empty()) {
            err = "采集失败，无法 OCR 该区域";
            return false;
        }
        crop = frame.image;
        if (!region.empty() && !frame.screenOrigin.empty()) {
            // grabRegion already returns the crop; grab() returns the full screen.
            RectI local(region.x - frame.screenOrigin.x, region.y - frame.screenOrigin.y, region.w,
                        region.h);
            if (!frame.image.bounds().contains(local)) local = frame.image.bounds();
            if (local.x != 0 || local.y != 0 || local.w != frame.image.width() ||
                local.h != frame.image.height())
                crop = frame.image.crop(local);
        }
    }
    if (crop.empty()) {
        err = "采集失败，无法 OCR 该区域";
        return false;
    }
    std::vector<OcrLine> lines = ctx.vision->ocr().recognize(crop);
    if (latencyMs) *latencyMs = nowMs() - t0;
    if (lines.empty()) {
        err = "OCR 没有识别到文字";
        return false;
    }
    std::vector<std::string> parts;
    for (auto& line : lines) {
        const std::string t = trim(line.text);
        if (!t.empty()) parts.push_back(t);
    }
    text = join(parts, " ");
    if (text.empty()) {
        err = "OCR 没有识别到文字";
        return false;
    }
    return true;
}

// Ask the VLM about one region (kept generic for ask_vision).
bool vlmAskRegion(ToolContext& ctx, const std::string& prompt, const RectI& region, int maxTokens,
                  std::string& answer, std::string& err, double* latencyMs,
                  bool* localFallback, std::string* modelUsed) {
    const double t0 = nowMs();
    answer.clear();
    if (!ctx.config) {
        err = "VLM 不可用：缺少配置指针";
        return false;
    }
    VlmQuery q;
    q.prompt = prompt;
    q.region = region;
    q.modelTask = "vision";
    q.maxTokens = std::max(16, std::min(600, maxTokens));
    q.temperature = 0.2;
    // Vision-sense defaults: 640px upload, temperature 0, local-first OCR.
    q.maxWidth = 640;
    q.temperature = 0.0;
    q.localFirst = true;
    q.cachePrompt = true;
    VisionModelClient client(*ctx.config, ctx.vision);
    if (ctx.runtime) client.setCostPolicy(ctx.runtime->visionCostPolicy());
    const VlmAnswer a = client.ask(q);
    if (latencyMs) *latencyMs = a.latencyMs > 0 ? a.latencyMs : (nowMs() - t0);
    if (modelUsed) *modelUsed = a.model;
    if (localFallback) *localFallback = a.localFallback;
    if (a.ok && !a.text.empty()) {
        answer = a.text;
        return true;
    }
    if (a.localFallback) {
        answer = a.text.empty() ? "(本地视觉无可用结论)" : a.text;
        return false;
    }
    err = a.error.empty() ? "VLM 调用失败（未配置视觉模型？）" : a.error;
    return false;
}

// Region for ask_vision: explicit region > target grounding (bounds + 10px) >
// region typed inside the query text. Empty means "no scoped area".
RectI resolveVisionRegion(ToolContext& ctx, const ToolCall& call, const std::string& query,
                          std::string* how) {
    RectI region = regionFromCall(call);
    if (!region.empty()) {
        if (how) *how = "region 参数";
        return region;
    }
    RectI typed;
    if (parseRegionFromPrompt(query, &typed)) {
        if (how) *how = "query 里的坐标";
        return typed;
    }
    const std::string target = ToolRegistry::argOf(call, "target");
    if (!target.empty() && ctx.vision) {
        GroundResult gr = ctx.vision->find(target);
        if (!gr.candidates.empty() && !gr.candidates[0].element.screenBounds.empty()) {
            if (how) *how = "UI 定位器: " + target;
            return gr.candidates[0].element.screenBounds.expanded(10);
        }
        if (how) *how = "target 未定位到（" + target + "）";
    }
    return RectI();
}

ToolResult askVisionResult(const std::string& method, const std::string& answer, double latencyMs,
                           const RectI& region, const std::string& query, int intent,
                           bool cached) {
    std::ostringstream os;
    os << "答案: " << (answer.empty() ? "(无)" : answer) << "\n";
    os << "方法=" << method << " 耗时=" << (int)latencyMs << "ms";
    if (!region.empty()) os << " 区域=" << rectToArgs(region);
    if (cached) os << " (3s 内缓存命中)";
    if (intent >= 0) os << " 意图=" << visionIntentName((VisionIntent)intent);
    ToolResult r = makeResult(true, os.str());
    Json data;
    data["method"] = method;
    data["latencyMs"] = latencyMs;
    data["region"] = rectToArgs(region);
    data["answer"] = answer;
    data["query"] = query;
    data["cached"] = cached;
    if (intent >= 0) data["intent"] = visionIntentName((VisionIntent)intent);
    r.dataJson = data.dump();
    return r;
}

// ---------------------------------------------------------------- builtin: ask_vision
ToolResult toolAskVision(const ToolCall& call, ToolContext& ctx) {
    std::string query = ToolRegistry::argOf(call, "query");
    if (query.empty()) query = ToolRegistry::argOf(call, "prompt");
    if (query.empty()) query = trim(call.body);
    if (query.empty())
        return fail("ask_vision 需要 query，例如 <ask_vision query=\"按钮上写的是什么\" target=\"保存\"/>");
    if (!ctx.vision) return fail("视觉引擎不可用（--no-vision 或初始化失败）", "no_vision");

    const VisionIntent intent = classifyVisionIntent(query);
    const std::string prefer = lowerAscii(
        ToolRegistry::argOf(call, "prefer", "auto"));
    std::string how;
    RectI region = resolveVisionRegion(ctx, call, query, &how);

    // Never send a full-screen image to a VLM: with no target/region, answer from
    // the local visual description instead (cheap) and tell the model how to scope.
    if (region.empty()) {
        if (ctx.dryRun)
            return dryRunResult("ask_vision 无 target/region，将用本地 <describe/> 结论（不发全屏 VLM）");
        VisualDescription d = ctx.vision->describe(RectI(), false);
        std::ostringstream ans;
        ans << (d.ok ? d.text : "(本地描述失败)");
        ToolResult r = askVisionResult("describe", ans.str(), 0, RectI(), query, (int)intent, false);
        r.observation += "\n提示: 没有 target/region，只能给本地画面描述；"
                         "要精确答案请加 target=\"元素文字\" 或 region=\"x,y,w,h\"。";
        return r;
    }

    if (ctx.dryRun) {
        std::string planned = "ocr";
        if (prefer == "vlm") planned = "vlm";
        else if (prefer == "template") planned = "template";
        else if (prefer == "ocr") planned = "ocr";
        else if (intent == VisionIntent::Captcha) planned = "captcha";
        else if (intent == VisionIntent::Scene) planned = "vlm";
        else if (intent == VisionIntent::Presence) planned = "grounding/ocr";
        std::ostringstream os;
        os << "[dry-run] ask_vision 将自动选方法: " << planned << "（意图="
           << visionIntentName(intent) << "）\n区域=" << rectToArgs(region)
           << " 来源=" << (how.empty() ? "?" : how);
        return makeResult(true, os.str());
    }

    const double t0 = nowMs();
    std::string method;
    std::string answer;
    std::string err;
    bool ok = false;
    bool localFallback = false;
    std::string modelUsed;
    const bool hasTarget = !ToolRegistry::argOf(call, "target").empty();
    const std::string target = ToolRegistry::argOf(call, "target");

    auto doOcr = [&]() -> bool {
        double ms = 0;
        std::string text;
        if (ocrRegionText(ctx, region, text, err, &ms)) {
            // Prefer the line that contains obvious query keywords, else all text.
            answer = text;
            method = "ocr";
            return true;
        }
        return false;
    };
    auto doVlm = [&](const std::string& prompt, int maxTokens) -> bool {
        double ms = 0;
        if (ctx.runtime && ctx.runtime->visionOffline()) {
            method = "local";
            answer = visionOfflineHint(ctx);
            return false;
        }
        if (!visionBudgetAllows(ctx)) {
            method = "budget";
            answer = visionBudgetExceeded(ctx).observation;
            return false;
        }
        if (vlmAskRegion(ctx, prompt, region, maxTokens, answer, err, &ms, &localFallback,
                         &modelUsed)) {
            VlmAnswer usage;
            usage.model = modelUsed;
            usage.promptTokens = 0;
            usage.completionTokens = 0;
            usage.latencyMs = ms;
            usage.localFallback = localFallback;
            reportVlmUsage(ctx, "ask_vision", usage, false);
            method = "vlm";
            return true;
        }
        if (localFallback) {
            answer = "[本地视觉回退] " + answer;
            method = "describe";
        }
        return false;
    };
    auto vlmReallyAvailable = [&]() -> bool {
        if (!ctx.config) return false;
        VisionModelClient probe(*ctx.config, ctx.vision);
        return probe.available();
    };
    auto doGrounding = [&]() -> bool {
        if (target.empty()) return false;
        GroundResult gr = ctx.vision->find(target);
        if (!gr.candidates.empty()) {
            const Element& e = gr.candidates[0].element;
            std::ostringstream os;
            os << "找到了 \"" << target << "\"：" << roleName(e.role) << " "
               << quoteText(shortText(e.text.empty() ? e.value : e.text, 40)) << " @("
               << e.screenBounds.x << "," << e.screenBounds.y << ") 分数=" << gr.candidates[0].score;
            answer = os.str();
        } else {
            answer = "没有找到 \"" + target + "\"（本地 grounding 未命中）";
        }
        method = "grounding";
        return gr.found;
    };
    auto doTemplate = [&]() -> bool {
        const std::string tmplName = ToolRegistry::argOf(call, "template");
        if (tmplName.empty()) return false;
        const GameTemplate* tmpl = nullptr;
        for (const auto& t : gameStateOf(ctx).templates)
            if (t.name == tmplName) tmpl = &t;
        if (!tmpl) return false;
        Frame frame;
        if (!ctx.vision->capture().grab(frame, 0) || frame.image.empty()) return false;
        auto matches = cv::matchTemplate(frame.image, tmpl->image, 0.4f, 3);
        if (matches.empty()) {
            answer = "模板 \"" + tmplName + "\" 当前没有命中";
            method = "template";
            return false;
        }
        const auto& best = matches[0];
        std::ostringstream os;
        os << "模板 \"" << tmplName << "\" 命中，分数=" << best.score << " 屏幕坐标=("
           << frame.screenOrigin.x + best.box.x + best.box.w / 2 << ","
           << frame.screenOrigin.y + best.box.y + best.box.h / 2 << ")";
        answer = os.str();
        method = "template";
        return true;
    };

    if (prefer == "ocr") {
        ok = doOcr();
        if (!ok && intent != VisionIntent::Text && vlmReallyAvailable()) ok = doVlm(query, 160);
    } else if (prefer == "vlm") {
        ok = doVlm(query, 160);
    } else if (prefer == "template") {
        ok = doTemplate();
        if (!ok && err.empty()) err = "没有模板参数或模板未命中";
    } else if (intent == VisionIntent::Captcha) {
        CaptchaOutcome cap;
        if (runCaptchaPipeline(ctx, region, cap)) {
            answer = cap.code;
            method = "captcha";
            ok = true;
        } else {
            err = cap.error;
            // Language-model fallback: ask the VLM directly what the image says.
            ok = doVlm("读出这个区域里的字符，只输出字符本身。", 48);
        }
    } else if (intent == VisionIntent::Text) {
        ok = doOcr();
        if (!ok) {
            // Do NOT let a "local vision fallback" description mask an OCR miss:
            // only a real configured VLM may answer a text question.
            if (vlmReallyAvailable()) {
                ok = doVlm("读出这个区域里的文字，只输出文字本身。", 120);
            } else {
                method = "ocr";
                answer = "OCR 没有从该区域读到文字（可能文字太小、区域不准，或图里是图形验证码）";
            }
        }
    } else if (intent == VisionIntent::Presence) {
        if (hasTarget) ok = doGrounding();
        if (!ok && err.empty()) {
            std::string ocrErr;
            double ms = 0;
            std::string text;
            if (ocrRegionText(ctx, region, text, ocrErr, &ms)) {
                // "有没有 X" -> look for the quoted/keyword text in OCR output.
                std::string keyword;
                const size_t q1 = query.find('"');
                const size_t q2 = q1 == std::string::npos ? std::string::npos : query.find('"', q1 + 1);
                if (q1 != std::string::npos && q2 != std::string::npos)
                    keyword = query.substr(q1 + 1, q2 - q1 - 1);
                if (!keyword.empty()) {
                    const bool found = text.find(keyword) != std::string::npos;
                    answer = std::string(found ? "是" : "否") + "，OCR 结果: " + shortText(text, 200);
                    method = "ocr";
                    ok = found;
                }
            }
            if (!ok) ok = doVlm(query + "（只回答是或否，并给一句理由）", 60);
        }
    } else if (intent == VisionIntent::Scene) {
        ok = doVlm(query, 120);
        if (!ok && method != "describe") {
            // No VLM: fall back to the local visual description (never pretend).
            VisualDescription d = ctx.vision->describe(region, true);
            if (d.ok) {
                answer = d.text;
                method = "describe";
            }
        }
    } else {
        ok = doOcr();
        if (!ok) {
            if (vlmReallyAvailable()) {
                ok = doVlm(query, 160);
            } else {
                method = "ocr";
                answer = "OCR 没有从该区域读到文字（未配置视觉模型，无法进一步理解画面）";
            }
        }
    }

    const double elapsed = nowMs() - t0;
    if (!ok && answer.empty()) {
        std::ostringstream os;
        os << "ask_vision 未能得到答案（方法=" << (method.empty() ? "?" : method)
           << "，意图=" << visionIntentName(intent) << "）";
        if (!err.empty()) os << "\n原因: " << err;
        if (intent == VisionIntent::Text)
            os << "\n建议: OCR 没读到文字时，图里可能是图形/验证码 → 试 <ask_vision prefer=\"vlm\"> 或 <captcha>。";
        else if (intent == VisionIntent::Scene && method == "describe")
            os << "\n建议: 未配置可用视觉模型，只能给本地画面描述；配好 vision 路由后可得到语义答案。";
        else
            os << "\n建议: 提供更精确的 target 或更小的 region，或换 prefer=\"ocr|vlm|template\" 重试。";
        return makeResult(false, os.str(), "ask_vision_failed");
    }

    if (!ok && intent == VisionIntent::Text && method == "ocr" && !answer.empty())
        answer += "；建议: 先用 <describe/> 确认区域，或 <ask_vision prefer=\"vlm\"> 让视觉模型读图。";

    return askVisionResult(method, answer, elapsed, region, query, (int)intent, false);
}

ToolResult toolVlmTeam(const ToolCall& call, ToolContext& ctx) {
    std::string prompt = ToolRegistry::argOf(call, "prompt");
    if (prompt.empty()) prompt = trim(call.body);
    if (prompt.empty())
        return fail("vlm_team 需要 prompt，例如 <vlm_team regions=\"0,0,960,540;960,0,960,540\" prompt=\"看到了什么？\"/>");
    if (!ctx.config) return fail("VLM 不可用：缺少配置指针（ToolContext.config）。", "no_config");
    std::vector<std::string> regionTexts;
    std::string rs = ToolRegistry::argOf(call, "regions");
    if (rs.empty()) rs = ToolRegistry::argOf(call, "region");
    {
        std::string cur;
        for (char c : rs) {
            if (c == ';' || c == '|' || c == '\n') {
                if (!trim(cur).empty()) regionTexts.push_back(trim(cur));
                cur.clear();
            } else {
                cur.push_back(c);
            }
        }
        if (!trim(cur).empty()) regionTexts.push_back(trim(cur));
    }
    if (regionTexts.empty()) {
        const RectI focus = implGetFocus();
        if (!focus.empty()) regionTexts.push_back(rectToArgs(focus));
    }
    if (regionTexts.empty())
        return fail("vlm_team 需要 regions=\"x,y,w,h;x,y,w,h;...\"（每块区域一个 query）");

    std::vector<VlmQuery> queries;
    std::vector<RectI> rects;
    std::string system = ToolRegistry::argOf(call, "system");
    const std::string modelTask = ToolRegistry::argOf(call, "model", "vision");
    const int maxTokens = std::max(16, std::min(1000, ToolRegistry::intArgOf(call, "max_tokens", 200)));
    for (auto& text : regionTexts) {
        RectI r;
        if (!parseRectString(text, &r))
            return fail("regions 里的区域格式不对: " + quoteText(text) + "（应为 x,y,w,h）");
        VlmQuery q;
        q.prompt = prompt;
        q.system = system;
        q.region = r;
        q.modelTask = modelTask;
        q.maxTokens = maxTokens;
        q.temperature = numArgOf(call, "temperature", 0.2);
        q.maxWidth = ToolRegistry::intArgOf(call, "max_width", ctx.config->agent().vlmMaxWidth);
        q.includeElements = ToolRegistry::boolArgOf(call, "elements", false);
        q.includeMotion = ToolRegistry::boolArgOf(call, "motion", false);
        queries.push_back(q);
        rects.push_back(r);
    }
    if (ctx.dryRun)
        return dryRunResult("并行 VLM 查询 " + std::to_string(queries.size()) + " 块区域 prompt=" +
                            quoteText(shortText(prompt, 80)));

    VisionModelClient client(*ctx.config, ctx.vision);
    const std::vector<VlmAnswer> answers = client.askMany(queries);
    std::ostringstream os;
    os << "VLM 团队并行查询 " << answers.size() << " 块区域（model=" << modelTask << "）回答:\n";
    int okCount = 0;
    for (size_t i = 0; i < answers.size(); i++) {
        const VlmAnswer& a = answers[i];
        os << "[" << (i + 1) << "] region=" << rectToArgs(rects[i]) << " ";
        if (a.ok && !a.text.empty()) {
            okCount++;
            os << "model=" << (a.model.empty() ? modelTask : a.model) << " " << (int)a.latencyMs << "ms\n  "
               << a.text << "\n";
        } else if (a.localFallback) {
            os << "（本地视觉回退）\n  " << (a.text.empty() ? "(本地引擎无可用信息)" : a.text) << "\n";
        } else {
            os << "失败: " << (a.error.empty() ? "未知错误" : a.error) << "\n";
        }
    }
    os << "成功 " << okCount << "/" << answers.size() << " 块。";
    return makeResult(okCount > 0, os.str(), okCount > 0 ? "" : "vlm_team_failed");
}

}  // namespace

// ---- agent_internal.h helpers (shared with the other agent TUs) ----
const char* visionIntentName(VisionIntent intent) {
    switch (intent) {
        case VisionIntent::Captcha: return "captcha";
        case VisionIntent::Text: return "text";
        case VisionIntent::Presence: return "presence";
        case VisionIntent::Scene: return "scene";
        case VisionIntent::Unknown: break;
    }
    return "unknown";
}

VisionIntent classifyVisionIntent(const std::string& query) {
    const std::string q = lowerAscii(trim(query));
    if (q.empty()) return VisionIntent::Unknown;
    auto has = [&q](const char* kw) { return q.find(kw) != std::string::npos; };

    // 1) CAPTCHA: dedicated pipeline (crop + progressive prompts + code cleanup).
    for (const char* kw : {"验证码", "校验码", "识别码", "人机验证", "安全验证", "captcha",
                           "verification code", "not a robot", "robot check"})
        if (has(kw)) return VisionIntent::Captcha;

    // 2) TEXT: read glyphs/labels ("按钮上写的什么字", "标题是什么").
    for (const char* kw : {"读", "文字", "写着", "写了", "按钮上", "标题", "标签", "文本",
                           "内容是什么", "显示什么", "什么字", "说了什么", "写的什么",
                           "read", "label", "caption", "title", "written", "what does it say"})
        if (has(kw)) return VisionIntent::Text;

    // 3) PRESENCE: yes/no questions about something being there.
    for (const char* kw : {"有没有", "是否", "出现", "找到", "在不在", "存在", "看得到",
                           "看得见", "有没有出现", "is there", "are there", "does it appear",
                           "can you see", "whether"})
        if (has(kw)) return VisionIntent::Presence;

    // 4) SCENE: understand the picture itself (colour/shape/icon/game state).
    for (const char* kw : {"什么画面", "画面是", "颜色", "色彩", "长什么样", "图标", "形状",
                           "敌人", "血条", "生命值", "游戏", "场景", "地图", "道具", "怪物",
                           "color", "colour", "icon", "enemy", "health bar", "scene",
                           "what is in the image", "what does the image show"})
        if (has(kw)) return VisionIntent::Scene;

    return VisionIntent::Unknown;
}


void setThreadFocusRegion(const RectI& region) { implSetFocus(region); }
RectI threadFocusRegion() { return implGetFocus(); }
std::string focusMarker(const RectI& region, const std::string& modelTask) {
    return implBuildMarker(region, modelTask);
}
bool parseFocusMarker(const std::string& goal, RectI* region, std::string* modelTask,
                      std::string* cleanGoal) {
    return implParseMarker(goal, region, modelTask, cleanGoal);
}

// ================================================================== ToolRegistry
void ToolRegistry::add(ToolSpec spec) {
    if (spec.name.empty()) return;
    for (auto& existing : specs_) {
        if (existing.name == spec.name) {
            existing = std::move(spec);
            return;
        }
    }
    specs_.push_back(std::move(spec));
}

bool ToolRegistry::remove(const std::string& name) {
    for (auto it = specs_.begin(); it != specs_.end(); ++it) {
        if (it->name == name) {
            specs_.erase(it);
            return true;
        }
    }
    return false;
}

const ToolSpec* ToolRegistry::find(const std::string& name) const {
    for (auto& s : specs_)
        if (s.name == name) return &s;
    const std::string lower = lowerAscii(name);
    for (auto& s : specs_)
        if (lowerAscii(s.name) == lower) return &s;
    return nullptr;
}

ToolResult ToolRegistry::execute(const ToolCall& call, ToolContext& context) const {
    const ToolSpec* spec = find(call.name);
    if (!spec) {
        std::ostringstream os;
        os << "未知工具 <" << call.name << ">。可用工具: ";
        for (size_t i = 0; i < specs_.size(); i++) {
            if (i) os << ", ";
            os << specs_[i].name;
        }
        return makeResult(false, os.str(), "unknown_tool");
    }
    if (!spec->handler) return makeResult(false, "工具 <" + spec->name + "> 没有实现", "no_handler");

    // ---- permission / safety gate (Studio Permissions panel, CLI config) ----
    const ToolPolicy& policy = context.policy;
    const std::string lowerName = lowerAscii(call.name);
    auto refuse = [&spec](const std::string& why) {
        return makeResult(false, "工具 <" + spec->name + "> 被拒绝: " + why, "policy_denied");
    };
    if (policy.denied.count(call.name) || policy.denied.count(lowerName))
        return refuse("该工具在拒绝列表（denied）中。");
    if (spec->touchesUi && !policy.allowUi)
        return refuse("UI 动作已禁用（allowUi=false）；请改用命令行/文件工具完成任务。");
    if (lowerName == "run" && !policy.allowShell)
        return refuse("shell 命令已禁用（allowShell=false）。");
    if ((lowerName == "write" || lowerName == "edit") && !policy.allowFileWrite)
        return refuse("文件写入已禁用（allowFileWrite=false）。");
    const bool needsApproval = (spec->touchesUi && policy.requireApprovalForUi) ||
                               (lowerName == "run" && policy.requireApprovalForShell);
    if (needsApproval) {
        if (!context.runtime || !context.runtime->askHook())
            return refuse("需要用户审批，但当前没有审批通道（requireApproval*=true）。");
        const std::string answer =
            context.runtime->askHook()("是否允许执行工具 " + spec->name + "？(y/n)");
        const std::string a = lowerAscii(trim(answer));
        const bool allowed =
            a == "y" || a == "yes" || a == "是" || a == "允许" || a == "ok";
        if (!allowed) return refuse("用户拒绝了本次操作。");
    }

    if (spec->touchesUi && lowerName != "click" && lowerName != "dclick" && lowerName != "rclick")
        context.windowEvidence.reset();
    ToolResult r = spec->handler(call, context);
    if (r.observation.empty()) {
        if (!r.ok && !r.error.empty()) r.observation = "工具失败: " + r.error;
        else r.observation = "（" + spec->name + " 无额外观察）";
    }
    if (!r.ok && r.observation.find("建议:") == std::string::npos) {
        const std::string hint = actionableErrorHint(spec->name, r.error, r.observation);
        if (!hint.empty()) r.observation += "\n" + hint;
    }
    return r;
}

std::string ToolRegistry::promptCatalog() const {
    std::ostringstream os;
    for (auto& s : specs_) {
        os << "- " << s.name;
        if (!s.params.empty()) {
            os << "(";
            for (size_t i = 0; i < s.params.size(); i++) {
                if (i) os << ", ";
                os << s.params[i];
            }
            os << ")";
        }
        os << " : " << s.summary;
        if (s.touchesUi) os << " [UI]";
        if (s.heavy) os << " [慢]";
        if (!s.usage.empty()) os << "  例: " << s.usage;
        os << "\n";
    }
    return os.str();
}

std::string ToolRegistry::stripToolTags(const std::string& text) const {
    std::string out;
    size_t i = 0;
    while (i < text.size()) {
        const size_t lt = text.find('<', i);
        if (lt == std::string::npos) {
            out.append(text, i, std::string::npos);
            break;
        }
        out.append(text, i, lt - i);
        size_t p = lt + 1;
        const bool closing = p < text.size() && text[p] == '/';
        if (closing) p++;
        const size_t nameStart = p;
        while (p < text.size() && isNameChar((unsigned char)text[p])) p++;
        const std::string name = text.substr(nameStart, p - nameStart);
        const bool known = !name.empty() && find(name) != nullptr;
        if (!known) {
            out.push_back('<');
            i = lt + 1;
            continue;
        }
        // Find the end of this tag ('>' respecting quoted attribute values).
        size_t q = p;
        char quote = 0;
        size_t tagEnd = std::string::npos;
        while (q < text.size()) {
            const char c = text[q];
            if (quote) {
                if (c == '\\' && q + 1 < text.size()) {
                    q += 2;
                    continue;
                }
                if (c == quote && (q + 1 >= text.size() || text[q + 1] == '>' ||
                                   (text[q + 1] == '/' && q + 2 < text.size() &&
                                    text[q + 2] == '>') || isSpaceChar((unsigned char)text[q + 1])))
                    quote = 0;
                q++;
                continue;
            }
            if (c == '"' || c == '\'') {
                quote = c;
                q++;
                continue;
            }
            if (c == '>') {
                tagEnd = q;
                break;
            }
            q++;
        }
        if (tagEnd == std::string::npos) {
            out.push_back('<');
            i = lt + 1;
            continue;
        }
        size_t consumedEnd = tagEnd + 1;
        if (!closing) {
            // Completion text is user-facing; strip its wrapper but still scan
            // the body for nested tool markup. Other tool bodies stay hidden.
            const bool selfClosed = tagEnd > 0 && text[tagEnd - 1] == '/';
            if (!selfClosed && lowerAscii(name) != "done") {
                std::string close = "</" + lowerAscii(name);
                const size_t closePos = findCI(text, close, consumedEnd);
                if (closePos != std::string::npos) {
                    const size_t closeEnd = text.find('>', closePos);
                    consumedEnd = closeEnd == std::string::npos ? text.size() : closeEnd + 1;
                }
            }
        }
        // Skip the whole span (raw tool source is hidden from the user).
        i = consumedEnd;
    }
    return out;
}

std::vector<ToolCall> ToolRegistry::parse(const std::string& modelOutput, int maxCalls) {
    std::vector<ToolCall> calls;
    std::vector<TagParse> tags;
    scanTags(modelOutput, tags);
    std::vector<JsonCall> jsons;
    scanJsonCalls(modelOutput, tags, jsons);

    // Loose dialect: lines that a small model wrote without angle brackets
    // ("click target=保存"). Lines already covered by a tag / JSON call are skipped.
    std::set<int> occupiedLines;
    auto markLines = [&modelOutput, &occupiedLines](size_t start, size_t end) {
        int line = 0;
        for (size_t i = 0; i < start && i < modelOutput.size(); i++)
            if (modelOutput[i] == '\n') line++;
        for (size_t i = start; i < end && i < modelOutput.size(); i++) {
            occupiedLines.insert(line);
            if (modelOutput[i] == '\n') line++;
        }
        occupiedLines.insert(line);
    };
    for (auto& t : tags) markLines(t.start, t.end);
    for (auto& j : jsons) markLines(j.start, j.end);
    const std::vector<ToolCall> loose = scanLooseCalls(modelOutput, occupiedLines);

    for (auto& t : tags) {
        ToolCall c;
        c.name = t.name;
        c.args = t.args;
        c.body = t.body;
        c.raw = modelOutput.substr(t.start, t.end - t.start);
        c.offset = t.start;
        calls.push_back(std::move(c));
    }
    for (auto& j : jsons) {
        ToolCall c;
        c.name = j.name;
        c.args = j.args;
        c.body = j.body;
        c.raw = modelOutput.substr(j.start, j.end - j.start);
        c.offset = j.start;
        calls.push_back(std::move(c));
    }
    for (auto& l : loose) calls.push_back(l);
    std::stable_sort(calls.begin(), calls.end(),
                     [](const ToolCall& a, const ToolCall& b) { return a.offset < b.offset; });
    if (maxCalls > 0 && calls.size() > (size_t)maxCalls) calls.resize((size_t)maxCalls);
    return calls;
}

bool ToolRegistry::hasDoneMarker(const std::string& modelOutput) {
    if (modelOutput.empty()) return false;

    // 1) Explicit completion tool call in any dialect: <done/>, <done>总结</done>,
    //    {"tool":"done","args":{}} ... Parse-based so it can never match text inside
    //    an attribute value or another tool's body.
    const std::vector<ToolCall> calls = parse(modelOutput, 32);
    for (auto& c : calls) {
        if (lowerAscii(c.name) == "done") return true;
    }

    // 2) Only plain text OUTSIDE every tag span can carry the marker: tool
    //    attributes, paired bodies (<think>/<type>/<run>...) are ignored, so a
    //    "DONE" that happens to sit inside a shell command is not a finish signal.
    const std::string plain = stripTagSpans(modelOutput);
    if (plain.empty()) return false;

    // Chinese completion phrases (avoid the bare "已完成" which is common mid-step).
    for (const char* kw : {"任务完成", "任务已完成", "目标已完成", "目标完成", "全部完成",
                           "已完成所有", "搞定收工"}) {
        if (plain.find(kw) != std::string::npos) return true;
    }
    // Standalone uppercase DONE token in plain text only.
    return hasPlainDoneToken(plain);
}

std::string ToolRegistry::argOf(const ToolCall& call, const std::string& key,
                                const std::string& fallback) {
    auto it = call.args.find(key);
    if (it != call.args.end()) return trim(it->second);
    const std::string lower = lowerAscii(key);
    for (auto& kv : call.args) {
        if (lowerAscii(kv.first) == lower) return trim(kv.second);
    }
    return fallback;
}

int ToolRegistry::intArgOf(const ToolCall& call, const std::string& key, int fallback) {
    const std::string v = argOf(call, key, "");
    if (v.empty()) return fallback;
    const char* start = v.c_str();
    while (*start && isspace((unsigned char)*start)) start++;
    char* end = nullptr;
    long parsed = strtol(start, &end, 10);
    if (end == start) return fallback;
    if (parsed < INT_MIN) parsed = INT_MIN;
    if (parsed > INT_MAX) parsed = INT_MAX;
    return (int)parsed;
}

bool ToolRegistry::boolArgOf(const ToolCall& call, const std::string& key, bool fallback) {
    std::string v = lowerAscii(argOf(call, key, ""));
    if (v.empty()) return fallback;
    if (v == "1" || v == "true" || v == "yes" || v == "on" || v == "y" || v == "是") return true;
    if (v == "0" || v == "false" || v == "no" || v == "off" || v == "n" || v == "否") return false;
    return fallback;
}

// ================================================================== builtins
// ------------------------------------------------------------------ builtin: activate window
// Focus an existing window by (partial) title. Real tasks usually live in a
// window that is not foreground; the agent can bring it forward instead of
// blindly clicking at stale coordinates.
ToolResult toolActivate(const ToolCall& call, ToolContext& ctx) {
    std::string title = ToolRegistry::argOf(call, "title");
    if (title.empty()) title = ToolRegistry::argOf(call, "window");
    if (title.empty()) title = targetOf(call);
    if (title.empty()) return fail("activate 需要 title 参数，例如 <activate title=\"记事本\"/>");
    const std::string needle = lowerAscii(title);
    std::vector<platform::WindowInfo> windows = platform::listWindows();
    const platform::WindowInfo* best = nullptr;
    for (const auto& w : windows) {
        if (!w.visible || w.title.empty()) continue;
        if (lowerAscii(w.title).find(needle) == std::string::npos) continue;
        if (!best || (best->minimized && !w.minimized)) best = &w;
    }
    if (!best) {
        std::ostringstream os;
        os << "未找到标题包含 " << quoteText(title) << " 的窗口。当前可见窗口:\n";
        int n = 0;
        for (const auto& w : windows) {
            if (!w.visible || w.title.empty()) continue;
            if (++n > 12) break;
            os << "  - " << shortText(w.title, 60) << " [" << w.processName << "]\n";
        }
        return makeResult(false, os.str(), "window_not_found");
    }
    if (ctx.dryRun) return dryRunResult("activate " + quoteText(best->title));
    const bool ok = platform::activateWindow(best->hwnd);
    if (ok) sleepMs(220);
    std::ostringstream os;
    os << (ok ? "已激活窗口 " : "激活失败 ") << quoteText(best->title) << " [" << best->processName << "]";
    if (ctx.vision) os << "；可继续 <see/> 确认前台窗口与元素";
    return makeResult(ok, os.str(), ok ? "" : "activate_failed");
}
void ToolRegistry::registerBuiltins(ToolRegistry& registry) {
    auto add = [&registry](ToolSpec spec) { registry.add(std::move(spec)); };

    {
        ToolSpec s;
        s.name = "see";
        s.summary = "截图 + 本地感知（UIA 元素树/OCR/CV），返回前台窗口、元素列表和截图；每步开始先用它。";
        s.usage = "<see/>";
        s.params = {"ocr:bool=可选, 是否附带 OCR"};
        s.heavy = true;
        s.handler = toolSee;
        add(s);
    }
    {
        ToolSpec s;
        s.name = "find";
        s.summary = "本地 grounding：把\"保存按钮\"这类描述变成带 id/坐标/分数的候选元素列表。找不到时看候选再决定。";
        s.usage = "<find query=\"保存\"/>";
        s.params = {"query:string", "max:int=8", "input:bool=找输入框", "role:string=角色提示"};
        s.handler = toolFind;
        add(s);
    }
    {
        ToolSpec s;
        s.name = "click";
        s.summary = "点击元素（优先 target 文本，本地元素级定位）或像素坐标 x,y。";
        s.usage = "<click target=\"保存\"/>  <click x=\"800\" y=\"640\"/>";
        s.params = {"target:string", "x:int", "y:int", "rank:int=换第N个候选", "count:int=1"};
        s.touchesUi = true;
        s.handler = toolClick;
        add(s);
    }
    {
        ToolSpec s;
        s.name = "dclick";
        s.summary = "双击元素。";
        s.usage = "<dclick target=\"文件.txt\"/>";
        s.params = {"target:string", "rank:int"};
        s.touchesUi = true;
        s.handler = toolDoubleClick;
        add(s);
    }
    {
        ToolSpec s;
        s.name = "rclick";
        s.summary = "右键点击元素（打开上下文菜单）。";
        s.usage = "<rclick target=\"文件.txt\"/>";
        s.params = {"target:string", "rank:int"};
        s.touchesUi = true;
        s.handler = toolRightClick;
        add(s);
    }
    {
        ToolSpec s;
        s.name = "type";
        s.summary = "向输入框输入文本（中文/emoji OK）。target 为空时输入到当前焦点。";
        s.usage = "<type target=\"搜索框\" text=\"你好世界\"/>";
        s.params = {"target:string=可空", "text:string", "clear:bool=true=先清空"};
        s.touchesUi = true;
        s.handler = toolType;
        add(s);
    }
    {
        ToolSpec s;
        s.name = "key";
        s.summary = "按下按键组合，如 ctrl+s / enter / alt+f4 / f5。";
        s.usage = "<key text=\"ctrl+s\"/>";
        s.params = {"text:string=组合键"};
        s.touchesUi = true;
        s.handler = toolKey;
        add(s);
    }
    {
        ToolSpec s;
        s.name = "scroll";
        s.summary = "滚动目标区域或光标处；dy 正数向上，负数向下。";
        s.usage = "<scroll target=\"列表\" dy=\"-5\"/>";
        s.params = {"target:string=可空", "dy:int=-3", "dx:int=0"};
        s.touchesUi = true;
        s.handler = toolScroll;
        add(s);
    }
    {
        ToolSpec s;
        s.name = "hover";
        s.summary = "把鼠标移动到元素上（触发悬停菜单/tooltip）。";
        s.usage = "<hover target=\"开始菜单\"/>";
        s.params = {"target:string", "x:int", "y:int"};
        s.touchesUi = true;
        s.handler = toolHover;
        add(s);
    }
    {
        ToolSpec s;
        s.name = "wait";
        s.summary = "等待：ms 毫秒（等加载/动画），或 name=队友名 等待其完成并拿结果。";
        s.usage = "<wait ms=\"800\"/>  或  <wait name=\"recon1\" timeout=\"20000\"/>";
        s.params = {"ms:int=500", "name:string=队友名", "timeout:int=20000"};
        s.handler = toolWait;
        add(s);
    }
    {
        ToolSpec s;
        s.name = "run";
        s.summary = "执行命令行命令（cmd /c 语义），返回 stdout/stderr/退出码；支持 cwd。CLI 能做的事优先用它。";
        s.usage = "<run cmd=\"dir\" cwd=\"D:\\work\"/>";
        s.params = {"cmd:string", "cwd:string=可空", "timeout:int=30000"};
        s.heavy = true;
        s.handler = toolRun;
        add(s);
    }
    {
        ToolSpec s;
        s.name = "ls";
        s.summary = "列目录（类型/大小/修改时间）。写代码、找文件、确认构建产物优先用命令行工具。";
        s.usage = "<ls path=\".\" limit=\"100\"/>";
        s.params = {"path:string=.", "limit:int=200"};
        s.handler = toolLs;
        add(s);
    }
    {
        ToolSpec s;
        s.name = "read";
        s.summary = "读文本文件（带行号，offset/limit 分段）。二进制文件会被拒绝。";
        s.usage = "<read path=\"src/main.cpp\" offset=\"1\" limit=\"200\"/>";
        s.params = {"path:string", "offset:int=1", "limit:int=200"};
        s.heavy = true;
        s.handler = toolRead;
        add(s);
    }
    {
        ToolSpec s;
        s.name = "write";
        s.summary = "写文件（覆盖，自动建父目录）。改代码/配置首选；受文件写入权限策略控制。";
        s.usage = "<write path=\"notes.txt\">文件内容</write>";
        s.params = {"path:string", "content:string=可写在标签体内"};
        s.handler = toolWrite;
        add(s);
    }
    {
        ToolSpec s;
        s.name = "edit";
        s.summary = "精确替换文件文本，默认要求唯一匹配；仅显式 replace_all=true 时替换全部。";
        s.usage = "<edit path=\"a.cpp\" old=\"旧代码\" new=\"新代码\"/>";
        s.params = {"path:string", "old:string", "new:string", "replace_all:bool=false"};
        s.handler = toolEdit;
        add(s);
    }
    {
        ToolSpec s;
        s.name = "grep";
        s.summary = "正则搜索文件内容，返回 file:line:text（跳过 build/third_party/legacy）。";
        s.usage = "<grep pattern=\"TODO\" path=\"src\" glob=\"*.cpp\"/>";
        s.params = {"pattern:string", "path:string=.", "glob:string=*", "limit:int=50", "icase:bool"};
        s.heavy = true;
        s.handler = toolGrep;
        add(s);
    }
    // Auditable file tools live in file_tools.cpp; registration only here.
    registerFileTools(registry);
    {
        ToolSpec s;
        s.name = "ocr";
        s.summary = "对当前帧做本地 OCR，返回识别到的文本行与坐标。";
        s.usage = "<ocr/>";
        s.params = {"无"};
        s.heavy = true;
        s.handler = toolOcr;
        add(s);
    }
    {
        ToolSpec s;
        s.name = "uia";
        s.summary = "导出 Windows UIA 元素列表（id/角色/文本/坐标），用于精确操作或排查。";
        s.usage = "<uia scope=\"foreground\"/>";
        s.params = {"scope:string=foreground|desktop", "max:int=3000"};
        s.heavy = true;
        s.handler = toolUia;
        add(s);
    }
    {
        ToolSpec s;
        s.name = "verify";
        s.summary = "验证上一次动作是否真的生效（像素/元素/窗口变化）。";
        s.usage = "<verify/>  <verify expect=\"gone\"/>";
        s.params = {"expect:string=change|gone|text|focus|window|toggle|none", "text:string"};
        s.heavy = true;
        s.handler = toolVerify;
        add(s);
    }
    {
        ToolSpec s;
        s.name = "learn";
        s.summary = "对上一次 grounding 给反馈（成功/失败），让本地记忆越用越准。";
        s.usage = "<learn success=\"true\"/>";
        s.params = {"success:bool", "result:string=success|fail"};
        s.handler = toolLearn;
        add(s);
    }
    {
        ToolSpec s;
        s.name = "record";
        s.summary = "开始/停止录制用户操作成宏（回放用）。";
        s.usage = "<record action=\"start\" name=\"login\"/>  <record action=\"stop\"/>";
        s.params = {"action:string=start|stop", "name:string", "hz:int=120"};
        s.handler = toolRecord;
        add(s);
    }
    {
        ToolSpec s;
        s.name = "replay";
        s.summary = "按名字回放已录制的宏（默认校验检查点）。";
        s.usage = "<replay name=\"login\"/>";
        s.params = {"name:string", "verify:bool=true"};
        s.touchesUi = true;
        s.heavy = true;
        s.handler = toolReplay;
        add(s);
    }
    {
        ToolSpec s;
        s.name = "activate";
        s.summary = "把标题包含指定文字的窗口切到前台（操作别的窗口前先用它）。";
        s.usage = "<activate title=\"记事本\"/>";
        s.params = {"title:string=窗口标题(子串匹配)"};
        s.touchesUi = true;
        s.handler = toolActivate;
        add(s);
    }    {
        ToolSpec s;
        s.name = "spawn";
        s.summary = "异步创建子 Agent（写在标签体内的是目标）。可用 region 限定它的观察区域、model 指定模型路由。";
        s.usage = "<spawn name=\"recon1\" role=\"recon\" region=\"0,0,960,540\" model=\"recon\">盯着左上角，报告敌人</spawn>";
        s.params = {"name:string", "role:string=worker", "ui:bool=true=是否操作桌面",
                    "region:string=x,y,w,h=观察区域", "model:string=路由(recon/chat/vision...)"};
        s.handler = toolSpawn;
        add(s);
    }
    {
        ToolSpec s;
        s.name = "send";
        s.summary = "给队友发消息（to 为空=广播全队）。子 Agent 汇报必须用 send/board_set，不要只写在正文里。";
        s.usage = "<send to=\"recon\">报告敌人在哪</send>  <send>全队注意，开始进攻</send>";
        s.params = {"to:string=队友名(空=广播)"};
        s.handler = toolSend;
        add(s);
    }
    {
        ToolSpec s;
        s.name = "inbox";
        s.summary = "读取并清空自己的收件箱（队友消息）。每个子 Agent 一有空闲就先看收件箱。";
        s.usage = "<inbox/>";
        s.params = {"max:int=20"};
        s.handler = toolInbox;
        add(s);
    }
    {
        ToolSpec s;
        s.name = "board_set";
        s.summary = "写共享黑板（队伍共享发现：敌人在哪、验证码答案、当前计划）。";
        s.usage = "<board_set key=\"recon.enemy\" text=\"骑士 (980,420)\"/>";
        s.params = {"key:string=建议 area.field", "text:string=内容"};
        s.handler = toolBoardSet;
        add(s);
    }
    {
        ToolSpec s;
        s.name = "board_get";
        s.summary = "读共享黑板上的某个键（看队友的最新发现）。";
        s.usage = "<board_get key=\"recon.enemy\"/>";
        s.params = {"key:string"};
        s.handler = toolBoardGet;
        add(s);
    }
    {
        ToolSpec s;
        s.name = "board_list";
        s.summary = "列出黑板所有条目（快速了解队伍当前掌握的信息）。";
        s.usage = "<board_list/>";
        s.params = {};
        s.handler = toolBoardList;
        add(s);
    }
    {
        ToolSpec s;
        s.name = "team";
        s.summary = "查看团队：每个 agent 的名字/角色/模型/状态/区域/未读消息/最近报告。";
        s.usage = "<team/>";
        s.params = {};
        s.handler = toolTeam;
        add(s);
    }
    {
        ToolSpec s;
        s.name = "vlm";
        s.summary = "查询指定窗口或屏幕区域的画面。一次问一件事。";
        s.usage = "<vlm prompt=\"对话框显示了什么？\" window=\"完整窗口标题\"/>";
        s.params = {"prompt:string", "window:string=完整窗口标题", "target:string=控件(与窗口参数互斥)",
                    "region:string=x,y,w,h=屏幕坐标",
                    "model:string=vision|recon|synth", "max_tokens:int=300",
                    "elements:bool=附本地元素提示", "motion:bool=附运动摘要"};
        s.heavy = true;
        s.handler = toolVlm;
        add(s);
    }
    {
        ToolSpec s;
        s.name = "captcha";
        s.summary = "识别验证码：自动裁剪验证码图片区域、uppercase 清洗、3 次重试，返回纯字符（适合登录/注册验证码）。";
        s.usage = "<captcha target=\"验证码图片\"/>";
        s.params = {"target:string=元素名", "x/y/w/h:int=或直接给区域"};
        s.heavy = true;
        s.handler = toolCaptcha;
        add(s);
    }
    {
        ToolSpec s;
        s.name = "ask_vision";
        s.summary = "自动视觉路由：按问题类型自动选 OCR/模板/grounding/VLM 中最快可靠的一种，并告诉你用了哪种方法。";
        s.usage = "<ask_vision query=\"按钮上写的什么字？\" target=\"保存\"/>  "
                  "<ask_vision query=\"这个区域是什么颜色\" region=\"0,0,640,360\"/>";
        s.params = {"query:string", "target:string=元素文字(自动裁剪)", "region:string=x,y,w,h",
                    "prefer:string=auto|ocr|vlm|template", "template:string=模板名"};
        s.heavy = true;
        s.handler = toolAskVision;
        add(s);
    }
    {
        ToolSpec s;
        s.name = "vlm_team";
        s.summary = "并行问多块区域（多个便宜视觉模型同时看不同区域），一次返回 4 段结果。";
        s.usage = "<vlm_team regions=\"0,0,960,540;960,0,960,540;0,540,960,540;960,540,960,540\" prompt=\"这个区域有什么？\"/>";
        s.params = {"regions:string=用;分隔的 x,y,w,h", "prompt:string", "model:string=vision"};
        s.heavy = true;
        s.handler = toolVlmTeam;
        add(s);
    }
    {
        ToolSpec s;
        s.name = "delegate";
        s.summary = "给子 Agent 派任务并等结果（写在标签体内的是任务）。";
        s.usage = "<delegate to=\"worker\">把日志按时间排序</delegate>";
        s.params = {"to:string=子Agent名"};
        s.heavy = true;
        s.handler = toolDelegate;
        add(s);
    }
    {
        ToolSpec s;
        s.name = "ask";
        s.summary = "信息不足时询问用户（写在标签体内的是问题）。尽量少用。";
        s.usage = "<ask>要保存到哪个目录?</ask>";
        s.params = {"无(问题写在标签体内)"};
        s.handler = toolAsk;
        add(s);
    }
    {
        ToolSpec s;
        s.name = "think";
        s.summary = "记录一步推理，不产生任何动作。";
        s.usage = "<think>先看屏幕状态</think>";
        s.params = {"无(内容写在标签体内)"};
        s.handler = toolThink;
        add(s);
    }
    {
        ToolSpec s;
        s.name = "done";
        s.summary = "任务完成，停止循环。也可以直接输出 DONE。";
        s.usage = "<done/>  或  <done>已保存并关闭窗口</done>  或  DONE";
        s.params = {"无(可带总结)"};
        s.handler = toolDone;
        add(s);
    }
    {
        ToolSpec s;
        s.name = "workflow";
        s.summary = "常见任务工作流模板（research/files/software/coding）：返回步骤、工具顺序与完成验证 checklist。"
                    "任务复杂/不知道下一步时先调用它。";
        s.usage = "<workflow kind=\"research\" goal=\"最新 AI 新闻\"/>";
        s.params = {"kind:string=research|files|software|coding", "goal:string=可空"};
        s.handler = toolWorkflow;
        add(s);
    }
    {
        ToolSpec s;
        s.name = "web_search";
        s.summary = "联网搜索：返回标题/URL/摘要（Brave/Tavily/SerpAPI 可配置，无 key 时 DuckDuckGo 匿名兜底）。"
                    "需要最新或外部信息时先用它，再用 http_fetch 读来源；不要编造结果。";
        s.usage = "<web_search query=\"2026 最新 AI 新闻\"/>";
        s.params = {"query:string", "max:int=5"};
        s.heavy = true;
        s.handler = toolWebSearch;
        add(s);
    }
    {
        ToolSpec s;
        s.name = "http_fetch";
        s.summary = "抓取网页正文（http/https），提取纯文本与标题；用于读 web_search 结果或已知 URL。";
        s.usage = "<http_fetch url=\"https://example.com\" max_chars=\"6000\"/>";
        s.params = {"url:string=必填", "max_chars:int=6000"};
        s.heavy = true;
        s.handler = toolHttpFetch;
        add(s);
    }
    {
        ToolSpec s;
        s.name = "stats";
        s.summary = "查看视觉引擎/Agent/记忆库的运行统计（排查性能问题）。";
        s.usage = "<stats/>";
        s.params = {"无"};
        s.handler = toolStats;
        add(s);
    }
    {
        ToolSpec s;
        s.name = "screenshot";
        s.summary = "保存当前屏幕 PNG 到 UserData/shots/（给用户/Studio 留证据）。";
        s.usage = "<screenshot name=\"after_save\"/>";
        s.params = {"name:string=shot", "width:int=配置截图宽度"};
        s.heavy = true;
        s.handler = toolScreenshot;
        add(s);
    }
    {
        ToolSpec s;
        s.name = "watch";
        s.summary = "动态视力：观察屏幕/区域 N 秒，返回运动轨迹、速度、方向、场景切换（判断动画/视频/游戏状态）。";
        s.usage = "<watch seconds=\"3\" fps=\"15\"/>";
        s.params = {"seconds:double=3", "fps:double=15", "x/y/w/h:int=可选区域"};
        s.heavy = true;
        s.handler = toolWatch;
        add(s);
    }
    {
        ToolSpec s;
        s.name = "describe";
        s.summary = "画面描述（看画面而非只看 UI）：主色/亮度/细节密度/运动，适合游戏、视频、canvas 界面。";
        s.usage = "<describe/> 或 <describe x=\"0\" y=\"0\" w=\"1280\" h=\"720\"/>";
        s.params = {"x/y/w/h:int=可选区域", "motion:int=1=附带 120ms 运动检测"};
        s.heavy = true;
        s.handler = toolDescribe;
        add(s);
    }
    {
        ToolSpec s;
        s.name = "template_save";
        s.summary = "学习一块画面作为模板（游戏按钮/怪物/血条），之后可高速匹配触发动作。";
        s.usage = "<template_save name=\"开始按钮\" x=\"100\" y=\"200\" w=\"160\" h=\"48\"/>";
        s.params = {"name:string", "x/y/w/h:int=屏幕坐标（空=全屏）", "threshold:double=0.82"};
        s.heavy = true;
        s.handler = toolTemplateSave;
        add(s);
    }
    {
        ToolSpec s;
        s.name = "template_list";
        s.summary = "列出已学习的模板和已登记的规则。";
        s.usage = "<template_list/>";
        s.params = {};
        s.handler = toolTemplateList;
        add(s);
    }
    {
        ToolSpec s;
        s.name = "template_match";
        s.summary = "立即在画面上匹配已学习模板，返回分数与屏幕坐标（可当'看见了吗'用）。";
        s.usage = "<template_match name=\"开始按钮\"/>";
        s.params = {"name:string"};
        s.heavy = true;
        s.handler = toolTemplateMatch;
        add(s);
    }
    {
        ToolSpec s;
        s.name = "rule";
        s.summary = "登记一条实时反应规则：模板命中或画面变化 → 点击/按键（游戏自动化的核心）。";
        s.usage = "<rule template=\"开始按钮\" action=\"click\" cooldown=\"500\"/>";
        s.params = {"name:string=可选", "template:string=可空", "action:string=click|keypress|keydown|keyup",
                    "key:string=按键", "threshold:double=0.82", "cooldown:int=300", "delay:int=0",
                    "max_triggers:int=0", "motion:double=0=变化率触发", "x/y/w/h:int=搜索区域"};
        s.handler = toolRule;
        add(s);
    }
    {
        ToolSpec s;
        s.name = "play";
        s.summary = "运行本地实时环 N 秒：30-60fps 视觉反应（模板/运动触发），不经过模型，适合游戏串行任务。";
        s.usage = "<play seconds=\"10\" fps=\"30\"/>";
        s.params = {"seconds:double=10", "fps:double=30", "max_actions:int=0"};
        s.heavy = true;
        s.handler = toolPlay;
        add(s);
    }
    {
        ToolSpec s;
        s.name = "listen";
        s.summary = "听力：采集系统/麦克风声音 N 秒并本地语音识别，返回听到的话和响度。";
        s.usage = "<listen seconds=\"3\"/>";
        s.params = {"seconds:double=3"};
        s.heavy = true;
        s.handler = toolListen;
        add(s);
    }
    {
        ToolSpec s;
        s.name = "sound_level";
        s.summary = "探测当前环境响度（有没有声音），不跑语音识别。";
        s.usage = "<sound_level ms=\"120\"/>";
        s.params = {"ms:int=120"};
        s.handler = toolSoundLevel;
        add(s);
    }

    PC_LOGI("agent", "ToolRegistry: 注册 %d 个内置工具", (int)registry.specs().size());
}

}  // namespace pc
