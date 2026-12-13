// paperclip/src/agent/tools.cpp
// Tool protocol (forgiving XML + JSON), tool registry and the built-in tool set
// that wraps the local vision engine and the runtime hooks.
#include "paperclip/agent/tools.h"

#include <windows.h>
#include <shlobj.h>
#include <winternl.h>

#include <algorithm>
#include <cctype>
#include <charconv>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <direct.h>
#include <functional>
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
#include "paperclip/agent/desktop_search.h"
#include "paperclip/agent/coding_syntax.h"
#include "paperclip/agent/coding_tasks.h"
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
#include "paperclip/platform/window_pointer.h"
#include "paperclip/vision/engine.h"
#include "paperclip/vision/uia.h"
#include "paperclip/vision/vlm.h"

namespace pc {

struct WindowPointerScope {
    HWND root = nullptr;
    DWORD processId = 0;
    DWORD threadId = 0;
    HANDLE process = nullptr;
    std::wstring exactTitle;
    std::string title;
    ~WindowPointerScope() { if (process) CloseHandle(process); }
};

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
            // New coding patches use literal arguments, including whitespace.
            const auto literalKey = lowerAscii(key);
            const bool patchLiteral = lowerAscii(out.name) == "patch" &&
                (literalKey == "old" || literalKey == "find" || literalKey == "new" || literalKey == "replace");
            out.args[key] = editLiteral || patchLiteral ? value : trim(value);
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

// A tag that requires content but was written empty (`<spawn></spawn>`, `<write></write>`)
// is a placeholder in an explanation, not an instruction. Executing it with default
// arguments used to spawn a screen-locking subagent or truncate a file.
bool tagNeedsTextArgument(const std::string& lowerName) {
    static const char* const kTextTools[] = {"write", "type", "paste", "append", "edit", "patch",
                                             "spawn", "send", "ask", "think", "done", "goal",
                                             "build", "test", "grep", "find", "read", "ls"};
    for (const char* name : kTextTools) {
        if (lowerName == name) return true;
    }
    return false;
}

bool scanTags(const std::string& s, std::vector<TagParse>& out,
              const ToolRegistry* strictRegistry, std::string* malformedTag) {
    size_t i = 0;
    while (i < s.size()) {
        size_t lt = s.find('<', i);
        if (lt == std::string::npos) break;
        TagParse tp;
        if (parseTagAt(s, lt, tp) && !looksLikeHtmlNoise(lowerAscii(tp.name))) {
            const std::string lowerName = lowerAscii(tp.name);
            if (!tp.selfClosed && tp.body.empty() && tp.args.empty() &&
                tagNeedsTextArgument(lowerName)) {
                i = tp.end > lt ? tp.end : lt + 1;
                continue;
            }
            out.push_back(std::move(tp));
            i = out.back().end > lt ? out.back().end : lt + 1;
        } else {
            if (strictRegistry && !tp.name.empty() && strictRegistry->find(lowerAscii(tp.name))) {
                if (malformedTag) *malformedTag = lowerAscii(tp.name);
                return false;
            }
            i = lt + 1;
        }
    }
    return true;
}

// ------------------------------------------------------------------ json scanning
const std::set<std::string>& knownToolNames();

struct JsonCall {
    std::string name;
    std::map<std::string, std::string> args;
    std::string body;
    size_t start = 0;
    size_t end = 0;
    // Source offset of the key that produced this call. The JSON object iterates in
    // alphabetical order, so two calls in one object would otherwise run in the wrong
    // order ({"see":{}, "click":{}} must click AFTER looking).
    size_t order = std::string::npos;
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

// Tool arguments are text: a JSON array of lines is one body joined by newlines
// ({"write":{"content":["第1行","第2行"]}}), not a compact ["…","…"] dump.
std::string jsonArgToString(const Json& v) {
    if (v.is_array()) {
        std::string out;
        for (const auto& item : v) {
            if (!out.empty()) out += '\n';
            out += jsonArgToString(item);
        }
        return out;
    }
    return jsonScalarToString(v);
}

void flattenJsonArgs(const Json& args, std::map<std::string, std::string>& out) {
    if (args.is_object()) {
        for (auto it = args.begin(); it != args.end(); ++it) out[it.key()] = jsonArgToString(it.value());
        return;
    }
    if (args.is_string()) {
        // OpenAI style: "arguments" carries a JSON string.
        const std::string raw = args.get<std::string>();
        Json inner = Json::parse(raw.begin(), raw.end(), nullptr, false);
        if (!inner.is_discarded() && inner.is_object()) {
            for (auto it = inner.begin(); it != inner.end(); ++it)
                out[it.key()] = jsonArgToString(it.value());
        }
    }
}

// Reserved keys describe a call; they are never the tool name itself.
bool isReservedJsonKey(const std::string& key) {
    static const std::set<std::string> kReserved = {
        "tool", "name", "tool_name", "args", "arguments", "parameters", "body", "content",
        "thought", "think", "say", "reason", "reasoning", "note", "notes", "result",
        "status", "ok", "error", "comment", "explain", "explanation"};
    return kReserved.count(key) != 0;
}

// A JSON key only counts as a tool name when the registry (or the builtin list)
// knows it. Arbitrary JSON in prose must never turn into an action.
bool nameLooksLikeTool(const std::string& lowerName, const ToolRegistry* known) {
    if (lowerName.empty()) return false;
    for (const char c : lowerName) {
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_')) return false;
    }
    if (known != nullptr && known->find(lowerName) != nullptr) return true;
    return knownToolNames().count(lowerName) != 0;
}

// First declared parameter of a tool, so a bare JSON scalar has a home:
// {"wait":500} -> ms, {"click":"保存"} -> target, {"find":"保存"} -> query.
std::string firstParamOf(const ToolRegistry* known, const std::string& name) {
    if (known == nullptr) return std::string();
    const ToolSpec* spec = known->find(name);
    if (spec == nullptr || spec->params.empty()) return std::string();
    const std::string& first = spec->params.front();
    const size_t colon = first.find(':');
    return colon == std::string::npos ? first : first.substr(0, colon);
}

void jsonValueToCall(const std::string& name, const Json& v, const ToolRegistry* known,
                     JsonCall& out) {
    out.name = name;
    if (v.is_object()) {
        flattenJsonArgs(v, out.args);
        return;
    }
    if (v.is_string()) {
        out.body = v.get<std::string>();
        const std::string param = firstParamOf(known, name);
        if (!param.empty() && out.args.count(param) == 0) out.args[param] = out.body;
        return;
    }
    if (v.is_number() || v.is_boolean()) {
        const std::string value = jsonScalarToString(v);
        const std::string param = firstParamOf(known, name);
        if (!param.empty()) out.args[param] = value;
        else out.body = value;
        return;
    }
    if (v.is_array()) {
        // {"write":["第1行","第2行"]} — a list of lines is the text body.
        for (const auto& item : v) {
            if (!item.is_string()) continue;
            if (!out.body.empty()) out.body += '\n';
            out.body += item.get<std::string>();
        }
    }
}

// Two shapes are accepted, in this order:
//   1) {"tool":"click","args":{...}}  /  {"tool":"click","target":"保存"}   (explicit)
//   2) {"click":{"target":"保存"}}    /  {"run":"dir"}  /  {"done":{}}       (the tool name is the key)
// Shape (2) may carry several calls in one object: {"see":{}, "click":{"target":"保存"}}.
// `source`/`sourceStart` (optional) let the calls record where their key appeared, so the
// caller can restore the order the model actually wrote them in.
bool extractJsonCalls(const Json& j, const ToolRegistry* known, std::vector<JsonCall>& out,
                      const std::string* source = nullptr, size_t sourceStart = 0) {
    if (!j.is_object()) return false;
    std::string explicitName;
    if (j.contains("tool") && j["tool"].is_string()) {
        explicitName = j["tool"].get<std::string>();
    } else if (j.contains("name") && j["name"].is_string()) {
        explicitName = j["name"].get<std::string>();
    } else if (j.contains("tool_name") && j["tool_name"].is_string()) {
        explicitName = j["tool_name"].get<std::string>();
    }
    if (!explicitName.empty()) {
        const bool hasToolKey = j.contains("tool");
        const bool hasArgs =
            j.contains("args") || j.contains("arguments") || j.contains("parameters");
        if (!hasToolKey && !hasArgs) return false;  // {"name":"x"} alone is not a call
        JsonCall call;
        call.name = explicitName;
        if (j.contains("args")) flattenJsonArgs(j["args"], call.args);
        if (j.contains("arguments")) flattenJsonArgs(j["arguments"], call.args);
        if (j.contains("parameters")) flattenJsonArgs(j["parameters"], call.args);
        // Flat form: {"tool":"click","target":"保存"}.
        for (auto it = j.begin(); it != j.end(); ++it) {
            const std::string key = it.key();
            if (key == "tool" || key == "name" || key == "tool_name" || key == "args" ||
                key == "arguments" || key == "parameters" || key == "body" || key == "thought")
                continue;
            if (it.value().is_primitive() && call.args.count(key) == 0)
                call.args[key] = jsonScalarToString(it.value());
        }
        for (const char* bodyKey : {"body", "goal", "task"}) {
            if (j.contains(bodyKey) && j[bodyKey].is_string()) {
                call.body = j[bodyKey].get<std::string>();
                break;
            }
        }
        out.push_back(std::move(call));
        return true;
    }
    bool any = false;
    for (auto it = j.begin(); it != j.end(); ++it) {
        const std::string key = lowerAscii(it.key());
        if (isReservedJsonKey(key) || !nameLooksLikeTool(key, known)) continue;
        const Json& v = it.value();
        if (!v.is_object() && !v.is_string() && !v.is_array() && !v.is_number() &&
            !v.is_boolean())
            continue;
        JsonCall call;
        jsonValueToCall(key, v, known, call);
        if (source != nullptr) {
            call.order = source->find("\"" + it.key() + "\"", sourceStart);
        }
        out.push_back(std::move(call));
        any = true;
    }
    return any;
}

void scanJsonCalls(const std::string& s, const std::vector<TagParse>& tagRanges,
                   const ToolRegistry* known, std::vector<JsonCall>& out) {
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
        const size_t end = matchBrace(s, i);
        if (end == std::string::npos) {
            i++;
            continue;
        }
        Json j = Json::parse(s.begin() + (long)i, s.begin() + (long)(end + 1), nullptr, false);
        std::vector<JsonCall> found;
        if (!j.is_discarded() && extractJsonCalls(j, known, found, &s, i)) {
            // One object, several calls: keep the order the model wrote them in, not
            // the JSON library's alphabetical key order.
            std::stable_sort(found.begin(), found.end(),
                             [](const JsonCall& a, const JsonCall& b) { return a.order < b.order; });
            for (auto& call : found) {
                call.start = i;
                call.end = end + 1;
                out.push_back(std::move(call));
            }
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
        "vlm",         "vlm_team",    "help",        "windows",    "workflow",
        "ask_vision",  "captcha"};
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

// The loose dialect exists for small models that write "click target=保存" instead of
// <click target="保存"/>. It has to stay locked to the attribute shape: prose that merely
// MENTIONS a tool name can contain a stray '=' — a markdown bullet like
// "`edit 2010 text=alice`：用户名已填好" was parsed as a real <edit> call in a live trial,
// and that phantom call then failed ("edit 需要 path 参数") and burned steps. Every token
// after the tool name must be key=value (optionally quoted) or a trailing "/>".
// Byte-level find_first_of over a UTF-8 punctuation set is wrong: lead/continuation bytes
// of ordinary CJK words collide with it (户 U+6237 = E6 88 B7 contains 0x88, the last byte
// of （), so "用户名" looked like punctuation. Compare whole tokens instead.
bool hasProsePunctuation(const std::string& s) {
    static const char* kTokens[] = {"`", "，", "。", "、", "：", "；", "（", "）",
                                    "！", "？", "!", "?"};
    for (const char* token : kTokens) {
        if (s.find(token) != std::string::npos) return true;
    }
    return false;
}

bool looksLikeAttributeList(const std::string& rest) {
    size_t p = 0;
    bool sawAttr = false;
    while (p < rest.size()) {
        while (p < rest.size() && isSpaceChar((unsigned char)rest[p])) p++;
        if (p >= rest.size()) break;
        if (rest.compare(p, 2, "/>") == 0) {
            p += 2;
            sawAttr = true;
            continue;
        }
        if (rest[p] == '/') {
            p++;
            continue;
        }
        const size_t keyStart = p;
        while (p < rest.size() && !isSpaceChar((unsigned char)rest[p]) && rest[p] != '=') p++;
        const std::string key = rest.substr(keyStart, p - keyStart);
        if (key.empty() || p >= rest.size() || rest[p] != '=') return false;
        if (hasProsePunctuation(key)) return false;
        p++;  // '='
        if (p < rest.size() && (rest[p] == '"' || rest[p] == '\'')) {
            const char quote = rest[p++];
            while (p < rest.size() && rest[p] != quote) p++;
            if (p >= rest.size()) return false;  // unterminated quote: prose, not a call
            p++;
        } else {
            const size_t valueStart = p;
            while (p < rest.size() && !isSpaceChar((unsigned char)rest[p])) p++;
            // An unquoted value that runs into punctuation is prose ("target=保存`，接下来…"
            // is a sentence quoting a call, not an attribute).
            const std::string unquoted = rest.substr(valueStart, p - valueStart);
            if (hasProsePunctuation(unquoted)) return false;
        }
        sawAttr = true;
    }
    return sawAttr;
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
                // Structured evidence: a strict attribute list, or a bare no-argument
                // tool word on its own line.
                const bool bare = rest.empty() || rest == "/>" || rest == "/";
                if (!(bare || looksLikeAttributeList(rest))) {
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
    // The application this session is working on. Other programs grab the foreground
    // constantly (Explorer pickers, installers, the user's browser); when that happens
    // we pull our own target back instead of failing every following click.
    int targetPid = 0;
    std::string targetWindowTitle;
    // Name of the thing the agent last opened (chat/contact/document). Typing is refused
    // while the current window no longer shows it, so a message cannot go to the wrong
    // conversation.
    std::string intentTarget;
};
ToolSession& session() {
    static thread_local ToolSession s;
    return s;
}

// Whitespace/letter-case tolerant form used by the typing guard: Electron and UIA hosts
// render the same name with different spaces ("文件 传输助手" vs "文件传输助手"), so a
// raw substring test would refuse typing into the very window the agent just opened.
std::string squashForMatch(const std::string& text) {
    std::string out;
    out.reserve(text.size());
    for (char ch : text) {
        if (ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n' || ch == 0x20 || ch == '\u3000') continue;
        out.push_back(ch >= 'A' && ch <= 'Z' ? static_cast<char>(ch - 'A' + 'a') : ch);
    }
    // drop UTF-8 encoded U+3000 (ideographic space) which is not a single byte
    std::string cleaned;
    cleaned.reserve(out.size());
    for (size_t i = 0; i < out.size(); ++i) {
        if (i + 2 < out.size() && out[i] == '\xe3' && out[i + 1] == '\x80' && out[i + 2] == '\x80') { i += 2; continue; }
        cleaned.push_back(out[i]);
    }
    return cleaned;
}

// ---------------------------------------------------- focus stealing recovery (P-focus)
// Every tool that acts on the desktop works on the app this session already activated.
// Other programs steal the foreground constantly (Explorer folder pickers, installers,
// the user's browser). Without this, one stolen focus turns into dozens of refused
// clicks: the actions are safe but the task never finishes.
bool restoreTargetForeground(std::string* note) {
    ToolSession& ss = session();
    if (ss.targetPid <= 0) return false;
    const auto fg = platform::foregroundWindow();
    if (fg.hwnd && fg.pid == ss.targetPid) return false;
    const platform::WindowInfo* best = nullptr;
    for (const auto& w : platform::listWindows()) {
        if (!w.visible || w.pid != ss.targetPid || w.minimized) continue;
        if (!best || w.bounds.w * w.bounds.h > best->bounds.w * best->bounds.h) best = &w;
    }
    if (!best) return false;
    platform::activateWindow(best->hwnd);
    sleepMs(220);
    const std::string thief = fg.processName.empty() ? std::string("其它程序") : fg.processName;
    const auto after = platform::foregroundWindow();
    if (after.hwnd && after.pid == ss.targetPid) {
        if (note) *note = "（前台被 " + thief + " 抢走，已把目标应用 " + best->title + " 提回前台）";
        return true;
    }
    if (note) *note = "（前台被 " + thief + " 抢走，尝试切回目标应用失败；可手动切换窗口后重试）";
    return false;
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
    const bool servedFromCache = cacheHit || method == "cache";
    UsageEvent ev;
    ev.kind = "vlm";
    ev.modelId = a.model;
    ev.task = "vision";
    ev.toolName = tool;
    ev.promptTokens = (localAnswer || servedFromCache) ? 0 : a.promptTokens;
    ev.completionTokens = (localAnswer || servedFromCache) ? 0 : a.completionTokens;
    ev.cachedTokens = (localAnswer || servedFromCache) ? 0 : a.cachedPromptTokens;
    ev.hasPromptTokens = ev.promptTokens > 0;
    ev.hasCompletionTokens = ev.completionTokens > 0;
    ev.hasCachedTokens = ev.cachedTokens > 0;
    ev.latencyMs = servedFromCache ? 0 : a.latencyMs;
    ev.cacheHit = servedFromCache || ev.hasCachedTokens;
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
    if (e.textInput()) os << " [可输入]";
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
    const auto key = lowerAscii(trim(name));
    for (int i = static_cast<int>(Role::Unknown) + 1; i <= static_cast<int>(Role::Other); ++i) {
        const auto role = static_cast<Role>(i);
        if (key == roleName(role)) return role;
    }
    auto it = kMap.find(key);
    return it == kMap.end() ? Role::Unknown : it->second;
}

bool isSystemSearch(const platform::WindowInfo& window);
bool looksLikeInstallerOrDownload(const std::string& label);

// Ground `query`, reusing the previous ranking when it is fresh and about the same
// target. Stores the snapshot so click-by-element can address it by id.
// `roi` restricts the search (sub-agent focus region); empty = whole screen.
GroundResult resolveTarget(ToolContext& ctx, const std::string& query, int maxResults,
                           bool wantTextInput, const std::string& roleHint,
                           const RectI& roi = RectI(), bool exactUiaAction = false,
                           bool qqContactOnly = false) {
    ToolSession& ss = session();
    const double now = nowMs();
    // Direct id targeting. Unnamed controls (an Electron chat composer, an icon-only
    // button) carry no text to match, but a listing shows them as "#N" — let the model
    // address exactly what it saw instead of guessing a description.
    if (query.size() > 1 && query[0] == '#') {
        bool digits = true;
        for (size_t k = 1; k < query.size(); k++) {
            if (query[k] < '0' || query[k] > '9') { digits = false; break; }
        }
        if (digits) {
            const int wantId = std::atoi(query.c_str() + 1);
            const Snapshot* snap = ss.snapshot.elements.empty() ? nullptr : &ss.snapshot;
            if (!snap && ctx.vision) {
                const Snapshot& last = ctx.vision->lastSnapshot();
                if (!last.elements.empty()) snap = &last;
            }
            if (snap) {
                for (const auto& e : snap->elements) {
                    if (e.id != wantId) continue;
                    GroundResult gr;
                    gr.found = true;
                    gr.confidence = 1.0f;
                    gr.best.element = e;
                    gr.best.score = 1.0f;
                    gr.best.reason = "按 #id 直接选中";
                    gr.candidates.push_back(gr.best);
                    gr.explanation = "按上一次观察里的元素编号 #" + std::to_string(wantId) + " 定位";
                    return gr;
                }
            }
        }
    }
    const bool reusable = !ctx.desktopWorkflow && !query.empty() && ss.groundQuery == query && ss.groundMs > 0 &&
                          (now - ss.groundMs) < 4000.0 && !ss.ground.candidates.empty();
    if (reusable) return ss.ground;

    GroundOptions go;
    go.maxResults = maxResults > 0 ? maxResults : 8;
    go.roleHint = roleFromName(roleHint);
    go.wantTextInput = wantTextInput;
    go.exactUiaAction = exactUiaAction;
    go.roi = roi;
    if (exactUiaAction && ctx.desktopWorkflow) {
        const auto fg = platform::foregroundWindow();
        if (!fg.hwnd || !fg.pid || fg.minimized || !ctx.vision->config().enableUia) return {};
        UiaOptions options;
        options.fullDesktop = false;
        options.foregroundOnly = true;
        options.targetHwnd = fg.hwnd;
        options.bypassSnapshotCache = true;
        auto& uia = ctx.vision->uia();
        if (!uia.refresh(options) || GetForegroundWindow() != fg.hwnd) return {};
        Snapshot snapshot;
        snapshot.foregroundWindow = fg.bounds;
        snapshot.elements = uia.elements(); // UIA bounds are in screen space; origin is zero.
        if (toLower(fg.processName) == "qq.exe") {
            snapshot.elements.erase(std::remove_if(snapshot.elements.begin(), snapshot.elements.end(),
                [qqContactOnly](const Element& element) {
                    if (!qqContactOnly) return qqRelatedSearchRow(element.className);
                    return element.role != Role::ListItem || qqContactName(element.text, element.className).empty();
                }), snapshot.elements.end());
        } else if (qqContactOnly) {
            return {};
        }
        if (isSystemSearch(fg)) {
            snapshot.elements.erase(std::remove_if(snapshot.elements.begin(), snapshot.elements.end(),
                [](const Element& element) {
                    if (element.role == Role::Edit || element.role == Role::ComboBox) return false;
                    const auto name = windowsSearchAppName(element.text);
                    return (element.role != Role::ListItem && element.role != Role::Button) ||
                           name.empty() || looksLikeInstallerOrDownload(name);
                }), snapshot.elements.end());
        }
        GroundResult gr = ctx.vision->findIn(snapshot, query, go);
        if (!gr.found && toLower(fg.processName) == "qq.exe" && !qqContactOnly) {
            // QQ's Electron chat list exposes rows as plain Text nodes whenever the
            // unread badge is inside the row name, so nothing looks actionable and a
            // perfectly clickable conversation is reported "not found". Promote those
            // rows inside the left list column and retry once; the click path still
            // re-classifies the point against the element before pressing.
            Snapshot promoted = snapshot;
            for (auto& element : promoted.elements) {
                if (element.role != Role::Text || element.screenBounds.empty()) continue;
                if (!fg.bounds.contains(PointI(element.screenBounds.x, element.screenBounds.y))) continue;
                if (element.screenBounds.x > fg.bounds.x + fg.bounds.w / 3) continue;
                element.caps |= CapSelect;
            }
            GroundResult retry = ctx.vision->findIn(promoted, query, go);
            if (retry.found) {
                ss.snapshot = promoted;
                return retry;
            }
        }
        return gr;
    }
    GroundResult gr = ctx.vision->find(query, go);
    // Same QQ promotion for the generic (non-desktop) path: `<find>` runs here when the
    // session is in background mode, and QQ's chat rows are plain Text nodes there too.
    if (!gr.found) {
        const auto fgNow = platform::foregroundWindow();
        if (toLower(fgNow.processName) == "qq.exe" && fgNow.hwnd) {
            Snapshot promoted = ctx.vision->lastSnapshot();
            if (!promoted.elements.empty()) {
                for (auto& element : promoted.elements) {
                    if (element.role != Role::Text || element.screenBounds.empty()) continue;
                    if (!fgNow.bounds.contains(PointI(element.screenBounds.x, element.screenBounds.y))) continue;
                    if (element.screenBounds.x > fgNow.bounds.x + fgNow.bounds.w / 3) continue;
                    element.caps |= CapSelect;
                }
                GroundResult retry = ctx.vision->findIn(promoted, query, go);
                if (retry.found) {
                    ss.snapshot = promoted;
                    ss.ground = retry;
                    ss.groundQuery = query;
                    ss.groundMs = now;
                    return retry;
                }
            }
        }
    }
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

// Coding file access uses directory handles as roots for single-component opens.
// A path check followed by ordinary Win32 pathname I/O would leave a link-swap
// window; do not route coding-mode data through the legacy pathname helpers.
struct CodingHandle {
    HANDLE value = INVALID_HANDLE_VALUE;
    CodingHandle() = default;
    explicit CodingHandle(HANDLE h) : value(h) {}
    CodingHandle(const CodingHandle&) = delete;
    CodingHandle& operator=(const CodingHandle&) = delete;
    ~CodingHandle() { reset(); }
    void reset(HANDLE h = INVALID_HANDLE_VALUE) {
        if (valid()) CloseHandle(value);
        value = h;
    }
    bool valid() const { return value != INVALID_HANDLE_VALUE; }
};

constexpr size_t kCodingFileLimit = 4 * 1024 * 1024;

bool codingPathEqual(const std::wstring& a, const std::wstring& b) {
    return CompareStringOrdinal(a.c_str(), static_cast<int>(a.size()), b.c_str(),
                                static_cast<int>(b.size()), TRUE) == CSTR_EQUAL;
}

std::wstring codingDosPath(std::wstring path) {
    if (path.compare(0, 8, L"\\\\?\\UNC\\") == 0) path.replace(0, 8, L"\\\\");
    else if (path.compare(0, 4, L"\\\\?\\") == 0) path.erase(0, 4);
    while (path.size() > 3 && path.back() == L'\\') path.pop_back();
    return path;
}

bool codingDriveAbsolute(const std::wstring& path) {
    return path.size() >= 3 && ((path[0] >= L'A' && path[0] <= L'Z') ||
                               (path[0] >= L'a' && path[0] <= L'z')) &&
           path[1] == L':' && path[2] == L'\\';
}

bool codingComponent(const std::wstring& part) {
    if (part.empty() || part.size() > 255 || part.back() == L'.' || part.back() == L' ' ||
        part.find_first_of(L"<>:\"/\\|?*") != std::wstring::npos ||
        std::any_of(part.begin(), part.end(), [](wchar_t c) { return c < 32; })) return false;
    auto base = part.substr(0, part.find(L'.'));
    while (!base.empty() && base.back() == L' ') base.pop_back();
    for (const wchar_t* device : {L"CON", L"PRN", L"AUX", L"NUL", L"CONIN$", L"CONOUT$"})
        if (codingPathEqual(base, device)) return false;
    if (base.size() == 4 && (codingPathEqual(base.substr(0, 3), L"COM") ||
                             codingPathEqual(base.substr(0, 3), L"LPT")) &&
        ((base[3] >= L'0' && base[3] <= L'9') || base[3] == L'\u00b9' ||
         base[3] == L'\u00b2' || base[3] == L'\u00b3')) return false;
    return true;
}

bool codingHandleInfo(HANDLE handle, BY_HANDLE_FILE_INFORMATION& info, std::string& why) {
    if (GetFileType(handle) != FILE_TYPE_DISK || !GetFileInformationByHandle(handle, &info)) {
        why = "Only ordinary workspace files and directories are supported.";
        return false;
    }
    if (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) {
        why = "Workspace symlinks, junctions and other reparse points are not followed.";
        return false;
    }
    if (!(info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && info.nNumberOfLinks != 1) {
        why = "Files with multiple hard links are not supported in coding mode.";
        return false;
    }
    return true;
}

// NtCreateFile is loaded from the already-loaded system ntdll (no build or PATH
// dependency). FILE_OPEN_REPARSE_POINT applies to the one component being opened.
using CodingNtCreateFile = NTSTATUS (NTAPI*)(PHANDLE, ACCESS_MASK, POBJECT_ATTRIBUTES,
    PIO_STATUS_BLOCK, PLARGE_INTEGER, ULONG, ULONG, ULONG, ULONG, PVOID, ULONG);

bool openCodingChild(HANDLE directory, const std::wstring& part, ACCESS_MASK access,
                     bool createDirectory, bool createFile, CodingHandle& out,
                     BY_HANDLE_FILE_INFORMATION& info, std::string& why) {
    static const auto open = reinterpret_cast<CodingNtCreateFile>(
        GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtCreateFile"));
    if (!open || !codingComponent(part)) {
        why = "Unsupported or invalid workspace path component.";
        return false;
    }
    const auto bytes = static_cast<USHORT>(part.size() * sizeof(wchar_t));
    UNICODE_STRING name{bytes, bytes, const_cast<PWSTR>(part.data())};
    OBJECT_ATTRIBUTES object{};
    object.Length = sizeof(object);
    object.RootDirectory = directory;
    object.ObjectName = &name;
    object.Attributes = OBJ_CASE_INSENSITIVE;
    IO_STATUS_BLOCK io{};
    HANDLE handle = INVALID_HANDLE_VALUE;
    const ULONG share = (access & FILE_WRITE_DATA) ? 0 : FILE_SHARE_READ | FILE_SHARE_WRITE;
    const ULONG options = FILE_OPEN_REPARSE_POINT | FILE_SYNCHRONOUS_IO_NONALERT |
        (createDirectory ? FILE_DIRECTORY_FILE : (createFile ? FILE_NON_DIRECTORY_FILE : 0));
    const NTSTATUS status = open(&handle, access | FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                                 &object, &io, nullptr, FILE_ATTRIBUTE_NORMAL, share,
                                 createDirectory || createFile ? FILE_OPEN_IF : FILE_OPEN,
                                 options, nullptr, 0);
    if (status < 0) {
        why = "Could not open workspace path component " + wideToUtf8(part) +
              " (NTSTATUS " + std::to_string(static_cast<long>(status)) + ").";
        return false;
    }
    out.reset(handle);
    return codingHandleInfo(handle, info, why);
}

struct CodingPath {
    std::wstring root;
    std::vector<std::wstring> parts;
    std::string display;
};

bool parseCodingPath(const ToolContext& ctx, const std::string& path, CodingPath& parsed,
                     std::string& why) {
    const auto decode = [](const std::string& text) {
        if (text.empty() || text.size() > 16384 || text.find('\0') != std::string::npos)
            return std::wstring();
        const auto utf8 = normalizeSlashes(text);
        const auto n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8.data(),
                                           static_cast<int>(utf8.size()), nullptr, 0);
        if (n <= 0) return std::wstring();
        std::wstring result(static_cast<size_t>(n), L'\0');
        MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8.data(),
                            static_cast<int>(utf8.size()), result.data(), n);
        return result;
    };
    parsed.root = codingDosPath(decode(ctx.codingWorkspace));
    const bool rootUnc = parsed.root.compare(0, 2, L"\\\\") == 0 && parsed.root.size() > 2 &&
                         parsed.root[2] != L'.' && parsed.root[2] != L'?';
    if ((!codingDriveAbsolute(parsed.root) && !rootUnc) ||
        parsed.root.find(L':', rootUnc ? 0 : 2) != std::wstring::npos) {
        why = "Coding mode requires a pinned absolute workspace directory.";
        return false;
    }
    auto relative = decode(path);
    if (relative.empty()) {
        why = "Invalid workspace path.";
        return false;
    }
    const std::wstring prefix = parsed.root.back() == L'\\' ? parsed.root : parsed.root + L'\\';
    if (codingPathEqual(relative, parsed.root)) relative.clear();
    else if (relative.size() >= prefix.size() &&
             codingPathEqual(relative.substr(0, prefix.size()), prefix)) relative.erase(0, prefix.size());
    else if (relative.front() == L'\\' || codingDriveAbsolute(relative)) {
        why = "Absolute paths must be inside the pinned coding workspace.";
        return false;
    }
    for (size_t pos = 0; pos < relative.size();) {
        const auto end = relative.find(L'\\', pos);
        auto part = relative.substr(pos, end == std::wstring::npos ? end : end - pos);
        if (!part.empty() && part != L".") {
            if (!codingComponent(part)) {
                why = "Invalid workspace path component; parent traversal, device names and streams are refused.";
                return false;
            }
            parsed.parts.push_back(std::move(part));
        }
        if (parsed.parts.size() > 128) {
            why = "Workspace path has too many components.";
            return false;
        }
        if (end == std::wstring::npos) break;
        pos = end + 1;
    }
    parsed.display = wideToUtf8(parsed.root);
    for (const auto& part : parsed.parts) {
        if (parsed.display.back() != '\\') parsed.display += '\\';
        parsed.display += wideToUtf8(part);
    }
    return true;
}

bool openCodingRoot(const std::wstring& root, CodingHandle& out, std::string& why) {
    const auto native = codingDriveAbsolute(root) ? L"\\\\?\\" + root : L"\\\\?\\UNC\\" + root.substr(2);
    out.reset(CreateFileW(native.c_str(), FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES,
                          FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                          FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
    if (!out.valid()) {
        why = "Could not open the pinned coding workspace directory.";
        return false;
    }
    BY_HANDLE_FILE_INFORMATION info{};
    if (!codingHandleInfo(out.value, info, why)) return false;
    std::wstring finalPath(32768, L'\0');
    const auto n = GetFinalPathNameByHandleW(out.value, finalPath.data(),
                                             static_cast<DWORD>(finalPath.size()), FILE_NAME_NORMALIZED);
    if (!(info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || !n || n >= finalPath.size()) {
        why = "Could not confirm the canonical coding workspace directory.";
        return false;
    }
    finalPath.resize(n);
    if (!codingPathEqual(codingDosPath(std::move(finalPath)), root)) {
        why = "The pinned coding workspace no longer resolves to its canonical path.";
        return false;
    }
    return true;
}

struct CodingObject {
    std::vector<std::unique_ptr<CodingHandle>> directories;
    CodingHandle leaf;
    BY_HANDLE_FILE_INFORMATION info{};
    HANDLE handle() const { return leaf.valid() ? leaf.value : directories.back()->value; }
    bool isDir() const { return (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0; }
};

bool openCodingPath(const CodingPath& path, ACCESS_MASK access, bool createFile,
                    CodingObject& obj, std::string& why) {
    obj.directories.push_back(std::make_unique<CodingHandle>());
    if (!openCodingRoot(path.root, *obj.directories.back(), why)) return false;
    if (path.parts.empty()) {
        if (access & FILE_WRITE_DATA) {
            why = "A file inside the workspace is required.";
            return false;
        }
        obj.info.dwFileAttributes = FILE_ATTRIBUTE_DIRECTORY;
        return true;
    }
    for (size_t i = 0; i + 1 < path.parts.size(); ++i) {
        auto directory = std::make_unique<CodingHandle>();
        BY_HANDLE_FILE_INFORMATION info{};
        if (!openCodingChild(obj.directories.back()->value, path.parts[i], FILE_TRAVERSE,
                             createFile, false, *directory, info, why)) return false;
        if (!(info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
            why = "A parent workspace path component is not a directory.";
            return false;
        }
        obj.directories.push_back(std::move(directory));
    }
    return openCodingChild(obj.directories.back()->value, path.parts.back(), access, false,
                           createFile, obj.leaf, obj.info, why);
}

bool readCodingText(HANDLE handle, size_t limit, std::string& content, std::string& why) {
    LARGE_INTEGER size{};
    if (!GetFileSizeEx(handle, &size) || size.QuadPart < 0 || size.QuadPart > static_cast<LONGLONG>(limit)) {
        why = "Cannot read this file within the " + formatFileSize(limit) + " text limit.";
        return false;
    }
    content.resize(static_cast<size_t>(size.QuadPart));
    DWORD read = 0;
    if ((!content.empty() && !ReadFile(handle, content.data(), static_cast<DWORD>(content.size()), &read, nullptr)) ||
        read != content.size()) {
        why = "Could not read the workspace file, or its size changed during the read.";
        return false;
    }
    if (content.find('\0') != std::string::npos ||
        (!content.empty() && !MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, content.data(),
                                                   static_cast<int>(content.size()), nullptr, 0))) {
        why = "Coding tools require UTF-8 text without NUL bytes.";
        return false;
    }
    return true;
}

bool writeCodingText(HANDLE handle, const std::string& content, std::string& why) {
    // Never truncate on open: first validate the reparse flag and link count.
    LARGE_INTEGER zero{};
    DWORD written = 0;
    if (!SetFilePointerEx(handle, zero, nullptr, FILE_BEGIN) ||
        (!content.empty() && !WriteFile(handle, content.data(), static_cast<DWORD>(content.size()), &written, nullptr)) ||
        written != content.size() || !SetEndOfFile(handle)) {
        why = "Writing the workspace file failed; re-read it before retrying (a partial write is possible).";
        return false;
    }
    return true;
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
    ToolResult r = makeResult(true, os.str());
    // No `lines` here on purpose: the uniform Studio file_change copies integer counters,
    // and a read must not look like it changed lines.
    r.dataJson = Json{{"path", abs}, {"totalLines", total}, {"offset", offset},
                      {"limit", limit}}.dump();
    return r;
}

// `<write path="x"><![CDATA[# body]]></write>` used to land the CDATA markers in the
// file. Trim the wrapper (and any stray edge markers) so the body is what the model meant.
std::string stripCdataWrapper(std::string text) {
    const auto trimSpaces = [](const std::string& value, bool front) {
        const char* ws = " \t\r\n";
        return front ? value.find_first_not_of(ws) : value.find_last_not_of(ws);
    };
    size_t start = trimSpaces(text, true);
    if (start != std::string::npos && text.compare(start, 9, "<![CDATA[") == 0)
        text.erase(start, 9);
    size_t end = trimSpaces(text, false);
    if (end != std::string::npos && end >= 2 && text.compare(end - 2, 3, "]]>") == 0)
        text.erase(end - 2, 3);
    return text;
}

// Logical line count: split on '\n' and ignore the empty tail a trailing newline
// produces, so "a\nb\n" is 2 lines and "" is 0.
int textLineCount(const std::string& text) {
    std::vector<std::string> lines = split(text, '\n');
    if (!lines.empty() && lines.back().empty()) lines.pop_back();
    return static_cast<int>(lines.size());
}

// 行级增删统计：先裁掉首尾相同的行，中间差异段就是 added/removed。
// 局部改动的 edit/patch 会得到精确结果；整文件重写会得到 "整段替换" 的诚实近似。
void lineDiffCounts(const std::string& before, const std::string& after, int* added, int* removed) {
    std::vector<std::string> beforeLines = split(before, '\n');
    std::vector<std::string> afterLines = split(after, '\n');
    if (!beforeLines.empty() && beforeLines.back().empty()) beforeLines.pop_back();
    if (!afterLines.empty() && afterLines.back().empty()) afterLines.pop_back();
    size_t prefix = 0;
    while (prefix < beforeLines.size() && prefix < afterLines.size() &&
           beforeLines[prefix] == afterLines[prefix]) {
        ++prefix;
    }
    size_t suffix = 0;
    // The suffix must not overlap the prefix, so a pure insertion/deletion stays inside
    // the middle segment instead of being counted twice.
    while (suffix < beforeLines.size() - prefix && suffix < afterLines.size() - prefix &&
           beforeLines[beforeLines.size() - 1 - suffix] == afterLines[afterLines.size() - 1 - suffix]) {
        ++suffix;
    }
    const long long addedCount = static_cast<long long>(afterLines.size()) -
                                 static_cast<long long>(prefix) - static_cast<long long>(suffix);
    const long long removedCount = static_cast<long long>(beforeLines.size()) -
                                   static_cast<long long>(prefix) - static_cast<long long>(suffix);
    if (added) *added = addedCount > 0 ? static_cast<int>(addedCount) : 0;
    if (removed) *removed = removedCount > 0 ? static_cast<int>(removedCount) : 0;
}

// Studio file cards speak in "lines before / lines after / added / removed". One helper
// keeps every file tool on the same convention.
void addLineStats(Json& data, const std::string& before, const std::string& after) {
    int added = 0, removed = 0;
    lineDiffCounts(before, after, &added, &removed);
    data["linesBefore"] = textLineCount(before);
    data["linesAfter"] = textLineCount(after);
    data["addedLines"] = added;
    data["removedLines"] = removed;
}

ToolResult toolWrite(const ToolCall& call, ToolContext& ctx) {
    std::string path = ToolRegistry::argOf(call, "path");
    if (path.empty()) path = ToolRegistry::argOf(call, "file");
    if (path.empty()) return fail("write 需要 path 参数，例如 <write path=\"notes.txt\">内容</write>");
    std::string content = ToolRegistry::argOf(call, "content");
    if (content.empty()) content = call.body;
    content = stripCdataWrapper(std::move(content));
    if (content.size() > 4 * 1024 * 1024) return fail("写入内容超过 4MB 上限，请分块写入。", "write_too_big");
    bool wasRelative = false;
    const std::string abs = absolutePath(path, &wasRelative);
    if (ctx.dryRun)
        return dryRunResult("写入 " + abs + "（" + formatFileSize(content.size()) + "）");
    if (!ctx.policy.allowFileWrite)
        return fail("文件写入被权限策略禁用（allowFileWrite=false）。", "policy_denied");
    ensureParentDir(abs);
    // Snapshot the previous text before the overwrite so the Studio card can show a
    // real "lines before -> after" delta. A missing file counts as zero lines; a file
    // too large to re-read is reported as zero too rather than pulling gigabytes in.
    std::string previous;
    if (fileExists(abs)) {
        std::string ignored;
        if (!readTextCapped(abs, 4 * 1024 * 1024, previous, ignored)) previous.clear();
    }
    if (!writeTextFile(abs, content))
        return fail("写入失败（路径不可写？）: " + abs, "write_failed");
    std::ostringstream os;
    os << "已写入 " << abs << " " << pathNote(wasRelative) << " 共 " << content.size() << " 字节 / "
       << (split(content, '\n').size()) << " 行。" << outsideWorkspaceNote(abs);
    ToolResult r = makeResult(true, os.str());
    Json data;
    data["path"] = abs;
    data["bytes"] = (long long)content.size();
    data["lines"] = split(content, '\n').size();
    addLineStats(data, previous, content);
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
    auto result = makeResult(true, os.str());
    Json data{{"path", abs}, {"replacements", count},
        {"bytesBefore", content.size()}, {"bytesAfter", edited.size()}};
    addLineStats(data, content, edited);
    result.dataJson = data.dump();
    return result;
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
    data["path"] = abs;
    data["hits"] = (int)hits.size();
    data["filesScanned"] = filesScanned;
    r.dataJson = data.dump();
    return r;
}

// ------------------------------------------------------------------ coding-mode file tools
const std::string* codingLiteralArg(const ToolCall& call, const char* key) {
    const auto exact = call.args.find(key);
    if (exact != call.args.end()) return &exact->second;
    for (const auto& kv : call.args)
        if (lowerAscii(kv.first) == key) return &kv.second;
    return nullptr;
}

bool codingText(const std::string& content) {
    return content.find('\0') == std::string::npos &&
           (content.empty() || MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, content.data(),
                                                   static_cast<int>(content.size()), nullptr, 0));
}

bool listCodingDirectory(HANDLE handle, std::vector<DirEntryInfo>& entries, bool& capped,
                         std::string& why) {
    constexpr size_t maxEntries = 4096;
    alignas(FILE_ID_BOTH_DIR_INFO) unsigned char buffer[32768];
    for (;;) {
        if (!GetFileInformationByHandleEx(handle, FileIdBothDirectoryInfo, buffer, sizeof(buffer))) {
            if (GetLastError() == ERROR_NO_MORE_FILES) break;
            why = "Could not list this workspace directory by handle.";
            return false;
        }
        for (DWORD offset = 0;;) {
            const auto& row = *reinterpret_cast<const FILE_ID_BOTH_DIR_INFO*>(buffer + offset);
            const std::wstring name(row.FileName, row.FileNameLength / sizeof(wchar_t));
            // Do not display or recurse into reparse targets.
            if (!(row.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) && codingComponent(name)) {
                if (entries.size() >= maxEntries) {
                    capped = true;
                    break;
                }
                entries.push_back({wideToUtf8(name), (row.FileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0,
                                   static_cast<uint64_t>(row.EndOfFile.QuadPart), row.LastWriteTime.QuadPart == 0
                                       ? FILETIME{} : FILETIME{row.LastWriteTime.LowPart,
                                                              static_cast<DWORD>(row.LastWriteTime.HighPart)}});
            }
            if (!row.NextEntryOffset) break;
            offset += row.NextEntryOffset;
        }
        if (capped) break;
    }
    std::sort(entries.begin(), entries.end(), [](const DirEntryInfo& a, const DirEntryInfo& b) {
        if (a.dir != b.dir) return a.dir && !b.dir;
        return toLower(a.name) < toLower(b.name);
    });
    return true;
}

struct CodingGrep {
    std::string needle;
    std::string glob;
    bool ignoreCase = false;
    size_t limit = 50;
    size_t visited = 0;
    size_t scanned = 0;
    size_t bytes = 0;
    bool capped = false;
    std::vector<GrepHit> hits;

    bool stop() const { return hits.size() >= limit || visited >= 20000 || bytes >= 32 * 1024 * 1024; }

    void scan(HANDLE handle, const std::string& name) {
        std::string text, why;
        if (!readCodingText(handle, 1024 * 1024, text, why)) return;
        ++scanned;
        bytes += text.size();
        int line = 1;
        for (size_t start = 0, end; start < text.size(); start = end + 1, ++line) {
            end = text.find('\n', start);
            auto row = text.substr(start, end == std::string::npos ? end : end - start);
            if (!row.empty() && row.back() == '\r') row.pop_back();
            const auto search = ignoreCase ? lowerAscii(row) : row;
            if (search.find(needle) != std::string::npos) {
                hits.push_back({name, line, utf8Truncate(row, 300)});
                if (hits.size() >= limit) break;
            }
            if (end == std::string::npos) break;
        }
    }

    bool walk(HANDLE directory, const std::string& prefix, int depth, std::string& why) {
        if (depth > 12 || stop()) {
            capped = true;
            return true;
        }
        std::vector<DirEntryInfo> entries;
        bool listingCapped = false;
        if (!listCodingDirectory(directory, entries, listingCapped, why)) return false;
        capped |= listingCapped;
        for (const auto& e : entries) {
            if (stop()) { capped = true; break; }
            ++visited;
            if (e.dir ? skipGrepDir(e.name) : (e.size > 1024 * 1024 || !globMatch(glob, e.name))) continue;
            CodingHandle child;
            BY_HANDLE_FILE_INFORMATION info{};
            std::string ignored;
            if (!openCodingChild(directory, utf8ToWide(e.name), FILE_READ_DATA, false, false,
                                 child, info, ignored)) continue;
            // Treat a concurrent type change as a skipped entry.
            if (e.dir != ((info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0)) continue;
            if (e.dir) {
                if (!walk(child.value, prefix + e.name + '/', depth + 1, ignored)) capped = true;
            } else scan(child.value, prefix + e.name);
        }
        return true;
    }
};

bool makeCodingReplacement(const std::string& text, const std::string& before, const std::string& after,
                           bool replaceAll, bool allowLegacyNonoverlap, std::string& result,
                           size_t& first, size_t& count, ToolResult& error) {
    first = text.find(before);
    if (first == std::string::npos) {
        error = fail("The exact old text was not found; read the file again.", "edit_not_found");
        return false;
    }
    if (!replaceAll && text.find(before, first + (allowLegacyNonoverlap ? before.size() : 1)) != std::string::npos) {
        error = fail("The old text is not unique; provide more surrounding text.", "edit_ambiguous");
        return false;
    }
    size_t cursor = 0;
    for (size_t pos = first; pos != std::string::npos; pos = replaceAll ? text.find(before, cursor) : std::string::npos) {
        if (pos - cursor + after.size() > kCodingFileLimit - result.size()) break;
        result.append(text, cursor, pos - cursor);
        result += after;
        cursor = pos + before.size();
        ++count;
        if ((!replaceAll || text.find(before, cursor) == std::string::npos) &&
            text.size() - cursor <= kCodingFileLimit - result.size()) {
            result.append(text, cursor, std::string::npos);
            return true;
        }
    }
    error = fail("The edited result exceeds the 4 MiB text limit; no changes made.", "edit_too_big");
    return false;
}

ToolResult toolCodingTask(const ToolCall& call, ToolContext& ctx, const std::string& name) {
    if (!call.args.empty() || !trim(call.body).empty())
        return fail("Build/test does not accept arguments; the operator controls the preset.", "coding_task_arguments");
    if (!ctx.policy.allowShell)
        return fail("Process execution is disabled by policy.", "policy_denied");
    if (ctx.dryRun) return dryRunResult("Request the configured " + name + " preset; no process started");
    if (!ctx.runtime || !ctx.runtime->askHook())
        return fail("Build/test requires a live approval channel.", "coding_task_approval");
    const auto kind = name == "build" ? CodingTaskKind::build : CodingTaskKind::test;
    const auto result = run_coding_task(std::filesystem::u8path(ctx.codingWorkspace), kind,
        [&](const std::filesystem::path& workspace, const CodingTaskPreset& preset) {
            const auto summary = Json{{"workspace", workspace.u8string()}, {"exe", preset.exe.u8string()},
                {"argv", preset.argv}, {"timeout_ms", preset.timeout.count()}}.dump(2);
            const auto answer = lowerAscii(trim(ctx.runtime->askHook()(
                "允许执行预设的 " + name + "？项目代码将以当前用户权限运行。答 yes 或 否。\n" + summary)));
            return answer == "yes" || answer == "y" || answer == "是" || answer == "允许";
        }, [&] { return ctx.runtime->cancelRequested() || ctx.runtime->stopRequested(); });
    if (result.cancelled) return fail("Build/test cancelled.", "cancelled");
    if (result.timed_out) return fail("Build/test timed out.", "coding_task_timeout");
    if (!result.started) return fail(result.error, result.approval_denied ? "coding_task_approval" : "coding_task_unavailable");
    std::string text = name + " exit code " + std::to_string(result.exit_code);
    if (!result.output.empty()) text += "\n" + utf8Truncate(result.output, 3400);
    if (result.output_truncated || result.output.size() > 3400) text += "\n(Output truncated.)";
    auto reply = makeResult(result.exit_code == 0, std::move(text), result.exit_code == 0 ? "" : "nonzero_exit");
    reply.dataJson = Json{{"exitCode", result.exit_code}}.dump();
    return reply;
}

ToolResult toolCodingFiles(const ToolCall& call, ToolContext& ctx, const std::string& name) {
    const bool list = name == "ls", grep = name == "grep", patch = name == "patch";
    const bool write = name == "write", edit = name == "edit", check = name == "check";
    const bool mutate = write || edit || (patch && ToolRegistry::boolArgOf(call, "apply", false));
    if (mutate && !ctx.policy.allowFileWrite)
        return fail("Workspace writes are disabled by policy (allowFileWrite=false).", "policy_denied");
    auto path = ToolRegistry::argOf(call, "path");
    if (path.empty()) path = ToolRegistry::argOf(call, list ? "dir" : "file", (list || grep) ? "." : "");
    if (path.empty()) return fail(name + " requires path.", "missing_path");
    CodingPath parsed;
    std::string why;
    if (!parseCodingPath(ctx, path, parsed, why)) return fail(why, "coding_path_denied");
    const auto extension = check && !parsed.parts.empty()
        ? lowerAscii(std::filesystem::path(parsed.parts.back()).extension().u8string()) : std::string{};
    if (check && extension != ".json" && extension != ".py")
        return fail("check supports .json and .py syntax only; no project code was run.", "check_unsupported");
    if (ctx.dryRun && mutate) return dryRunResult(name + " " + parsed.display);

    std::string replacement;
    const std::string* before = nullptr;
    if (patch || edit) {
        before = codingLiteralArg(call, "old");
        if (!before) before = codingLiteralArg(call, "find");
        const auto* after = codingLiteralArg(call, "new");
        if (!after) after = codingLiteralArg(call, "replace");
        replacement = after ? *after : call.body;
        if (!before || before->empty()) return fail(name + " requires nonempty old text.", "missing_old_text");
        if (before->size() > kCodingFileLimit || !codingText(*before))
            return fail("The old text must be UTF-8, without NUL bytes and at most 4 MiB.", "edit_bad_text");
    } else if (write) {
        const auto* content = codingLiteralArg(call, "content");
        replacement = content ? *content : call.body;
    }
    if (replacement.size() > kCodingFileLimit || !codingText(replacement))
        return fail("Replacement content must be UTF-8, without NUL bytes and at most 4 MiB.", "write_bad_text");

    CodingObject obj;
    // Read data is always requested (a write tool needs the previous text for the line
    // delta); the write right is added only for a mutating call, exactly as before.
    const ACCESS_MASK access = FILE_READ_DATA | (mutate ? FILE_WRITE_DATA : 0);
    if (!openCodingPath(parsed, access, write, obj, why)) return fail(why, "coding_path_denied");
    if (list) {
        if (!obj.isDir()) return fail("ls requires a directory.", "ls_failed");
        std::vector<DirEntryInfo> entries;
        bool capped = false;
        if (!listCodingDirectory(obj.handle(), entries, capped, why)) return fail(why, "ls_failed");
        const auto limit = static_cast<size_t>(std::clamp(ToolRegistry::intArgOf(call, "limit", 200), 1, 2000));
        std::ostringstream os;
        os << parsed.display << " (workspace; reparse points omitted)\n";
        for (size_t i = 0; i < std::min(limit, entries.size()); ++i) {
            const auto& e = entries[i];
            os << (e.dir ? "[DIR]  " : "[FILE] ") << e.name;
            if (!e.dir) os << "  " << formatFileSize(e.size);
            os << "  " << formatFileTime(e.mtime) << '\n';
        }
        if (entries.empty()) os << "(empty)\n";
        if (capped || entries.size() > limit) os << "(listing limited)\n";
        auto result = makeResult(true, os.str());
        result.dataJson = Json({{"path", parsed.display}, {"entries", entries.size()},
                                {"truncated", capped || entries.size() > limit}}).dump();
        return result;
    }
    if (grep) {
        CodingGrep search;
        const auto* needle = codingLiteralArg(call, "pattern");
        if (!needle) needle = codingLiteralArg(call, "query");
        search.needle = needle ? *needle : trim(call.body);
        if (search.needle.empty() || search.needle.size() > 4096 || !codingText(search.needle))
            return fail("grep requires a UTF-8 literal pattern of 1 to 4096 bytes.", "bad_pattern");
        search.ignoreCase = ToolRegistry::boolArgOf(call, "icase", false);
        if (search.ignoreCase) search.needle = lowerAscii(search.needle);
        search.glob = ToolRegistry::argOf(call, "glob", "*");
        search.limit = static_cast<size_t>(std::clamp(ToolRegistry::intArgOf(call, "limit", 50), 1, 500));
        if (obj.isDir()) {
            if (!search.walk(obj.handle(), "", 0, why)) return fail(why, "grep_failed");
        } else {
            const auto file = wideToUtf8(parsed.parts.back());
            if (globMatch(search.glob, file)) {
                search.scan(obj.handle(), file);
                if (!search.scanned) return fail("Could not read the file as UTF-8 within 1 MiB.", "grep_failed");
            }
        }
        std::ostringstream os;
        os << "Literal grep in " << parsed.display << ": " << search.hits.size() << " hit(s), "
           << search.scanned << " file(s) scanned" << (search.capped || search.stop() ? " (limited)" : "") << '\n';
        for (const auto& hit : search.hits) os << hit.file << ':' << hit.line << ": " << hit.text << '\n';
        auto result = makeResult(true, os.str());
        result.dataJson = Json({{"path", parsed.display}, {"hits", search.hits.size()},
                                {"filesScanned", search.scanned},
                                {"truncated", search.capped || search.stop()}}).dump();
        return result;
    }
    if (obj.isDir()) return fail(name + " requires a text file.", "not_a_file");
    if (write) {
        // The handle opens for read too, so the previous text (empty for a fresh file)
        // is available for the line delta the Studio card shows.
        std::string previous;
        if (!readCodingText(obj.handle(), kCodingFileLimit, previous, why)) previous.clear();
        if (!writeCodingText(obj.handle(), replacement, why)) return fail(why, "write_failed");
        auto result = makeResult(true, "Wrote " + std::to_string(replacement.size()) + " bytes to " + parsed.display);
        Json data{{"path", parsed.display}, {"bytes", replacement.size()},
                  {"lines", split(replacement, '\n').size()}};
        addLineStats(data, previous, replacement);
        result.dataJson = data.dump();
        return result;
    }
    std::string content;
    if (!readCodingText(obj.handle(), kCodingFileLimit, content, why)) return fail(why, name + "_failed");
    if (check) {
        if (extension == ".json") {
            if (!Json::accept(content)) return fail("Invalid JSON syntax in " + parsed.display, "check_syntax_error");
            return makeResult(true, "Valid JSON syntax: " + parsed.display + " (no project code run)");
        }
        wchar_t runtime[32768]{};
        const auto size = GetEnvironmentVariableW(L"PAPERCLIP_PYTHON_EXE", runtime, std::size(runtime));
        const std::wstring exe = size && size < std::size(runtime) ? std::wstring(runtime, size) : std::wstring{};
        const auto separator = exe.rfind(L'\\');
        const auto parent = separator == std::wstring::npos ? std::wstring{} : exe.substr(0, separator + 1);
        auto root = parsed.root;
        if (root.back() != L'\\') root += L'\\';
        // Neither the configured executable nor its installation may be in the project.
        if (exe.empty() || (parent.size() >= root.size() && codingPathEqual(parent.substr(0, root.size()), root)))
            return fail("Python syntax check needs a trusted CPython 3.11+ installation outside the workspace. Set PAPERCLIP_PYTHON_EXE before launch.",
                        "check_runtime_unavailable");
        const auto result = checkPythonSyntax(content, exe);
        using Status = PythonSyntaxStatus;
        switch (result.status) {
            case Status::Valid:
                return makeResult(true, "Valid Python syntax: " + parsed.display + " (no project code run)");
            case Status::InvalidSyntax: {
                const auto location = result.line > 0 ? ":" + std::to_string(result.line) +
                    (result.column > 0 ? ":" + std::to_string(result.column) : "") : std::string{};
                auto error = fail("Invalid Python syntax in " + parsed.display + location, "check_syntax_error");
                error.dataJson = Json{{"path", parsed.display}, {"line", result.line}, {"column", result.column}}.dump();
                return error;
            }
            case Status::InvalidEncoding:
                return fail("Python source must be UTF-8.", "check_encoding_error");
            case Status::InputTooLarge:
                return fail("Python syntax check accepts at most 256 KiB.", "check_input_too_large");
            case Status::RuntimeUnavailable:
                return fail("The configured CPython installation is unavailable or unsupported.", "check_runtime_unavailable");
            case Status::TimedOut:
                return fail("The Python syntax checker timed out.", "check_timeout");
            default:
                return fail("The Python syntax checker did not return a valid result.", "check_runtime_error");
        }
    }
    if (patch || edit) {
        std::string result;
        size_t first = 0, count = 0;
        ToolResult error;
        const bool all = edit && ToolRegistry::boolArgOf(call, "replace_all", false);
        if (!makeCodingReplacement(content, *before, replacement, all, edit, result, first, count, error)) return error;
        const auto line = 1 + std::count(content.begin(), content.begin() + first, '\n');
        const bool changed = mutate && result != content;
        if (changed && !writeCodingText(obj.handle(), result, why)) return fail(why, "edit_write_failed");
        std::ostringstream os;
        os << (mutate ? "Applied " : "Preview only: ") << count << " exact replacement(s) in "
           << parsed.display << " starting on line " << line;
        if (patch) os << "\n- " << quoteText(utf8Truncate(*before, 400))
                      << "\n+ " << quoteText(utf8Truncate(replacement, 400));
        if (!mutate) os << "\nNo changes made; pass apply=true to recheck and apply.";
        auto resultInfo = makeResult(true, os.str());
        Json data{{"path", parsed.display}, {"line", line}, {"matches", count}, {"applied", mutate}};
        if (changed) {
            data["replacements"] = count;
            data["bytesBefore"] = content.size();
            data["bytesAfter"] = result.size();
            addLineStats(data, content, result);
        }
        resultInfo.dataJson = data.dump();
        return resultInfo;
    }

    auto lines = split(content, '\n');
    if (!lines.empty() && lines.back().empty()) lines.pop_back();
    const auto start = static_cast<size_t>(std::max(1, ToolRegistry::intArgOf(call, "offset", 1))) - 1;
    const auto limit = static_cast<size_t>(std::clamp(ToolRegistry::intArgOf(call, "limit", 200), 1, 5000));
    std::ostringstream os;
    os << parsed.display << ": " << lines.size() << " line(s), " << content.size() << " byte(s)\n";
    size_t i = start, bytesShown = 0;
    for (; i < lines.size() && i - start < limit && bytesShown < 64 * 1024; ++i) {
        auto& line = lines[i];
        if (!line.empty() && line.back() == '\r') line.pop_back();
        const auto shown = utf8Truncate(line, 4096);
        os << i + 1 << "| " << shown << (shown.size() < line.size() ? " [line truncated]" : "") << '\n';
        bytesShown += shown.size();
    }
    if (i < lines.size()) os << "(continue at offset=" << i + 1 << ")\n";
    auto result = makeResult(true, os.str());
    // Same metadata as toolRead, so a coding-mode read renders the same Studio card.
    // `lines` (the count printed) is deliberately absent: no line change happened.
    result.dataJson = Json{{"path", parsed.display}, {"totalLines", lines.size()},
                           {"offset", start + 1}, {"limit", limit}}.dump();
    return result;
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
bool desktopInputAvailable() {
    const HDESK current = GetThreadDesktop(GetCurrentThreadId());
    const HDESK input = OpenInputDesktop(0, FALSE, DESKTOP_READOBJECTS);
    if (!current || !input) {
        if (input) CloseDesktop(input);
        return false;
    }
    wchar_t currentName[256]{}, inputName[256]{};
    const bool same = GetUserObjectInformationW(current, UOI_NAME, currentName, sizeof(currentName), nullptr) &&
                      GetUserObjectInformationW(input, UOI_NAME, inputName, sizeof(inputName), nullptr) &&
                      std::wstring(currentName) == inputName;
    CloseDesktop(input);
    return same;
}

ToolResult desktopUnavailable() {
    return fail("当前输入桌面不可用（可能是 UAC、锁屏或会话切换）。本轮停止；请手动关闭系统提示或解锁，然后重新运行。",
                "desktop_unavailable");
}

ToolResult toolSee(const ToolCall& call, ToolContext& ctx) {
    const auto scope = lowerAscii(ToolRegistry::argOf(call, "scope"));
    const bool foregroundScope = scope == "foreground";
    // A foreign window may own the foreground by now; take our target app back so the
    // observation below (and every following click) describes the app we work on.
    std::string focusNote;
    if (!ctx.dryRun) restoreTargetForeground(&focusNote);
    if (ctx.desktopWorkflow) ctx.windowEvidence.reset();
    if (!scope.empty() && (!foregroundScope || !ctx.desktopWorkflow))
        return fail("see 的 foreground 范围仅用于桌面模式。", "invalid_scope");
    const auto before = foregroundScope ? platform::foregroundWindow() : platform::WindowInfo{};
    if (foregroundScope && !ctx.dryRun && (!before.hwnd || !before.pid || before.minimized))
        return fail("前台窗口不可用；未取得窗口证据。", "window_evidence_unavailable");
    if (!ctx.vision) {
        if (ctx.dryRun) {
            ToolResult r = makeResult(
                true, "[dry-run] 截图+感知（视觉引擎未连接，离线模式返回占位观察；真实运行时这里会返回元素列表）");
            r.needScreenshot = !foregroundScope;
            return r;
        }
        return noVision();
    }
    PerceiveOptions opts;
    opts.wantFrame = true;
    opts.wantUia = ctx.vision->config().enableUia;
    opts.wantOcr = ctx.vision->config().enableOcr && ToolRegistry::boolArgOf(call, "ocr", false);
    opts.wantCv = ctx.vision->config().enableCv;
    opts.roi = regionFromCall(call, !foregroundScope);
    if (foregroundScope) {
        if (opts.roi.empty() && (call.args.count("region") || call.args.count("w")))
            return fail("前台观察区域无效。", "invalid_scope");
        if (!ctx.dryRun && opts.roi.empty()) opts.roi = before.bounds;
        if (!ctx.dryRun && (opts.roi.empty() || !before.bounds.contains(opts.roi)))
            return fail("观察区域不在前台窗口内。", "invalid_scope");
    }
    Frame scopedFrame;
    WindowEvidence evidence;
    std::string captureReason;
    if (foregroundScope && !ctx.dryRun) {
        evidence = VisionModelClient::captureWindowEvidence(before.hwnd, before.pid, opts.roi,
                                                            scopedFrame.image, &captureReason);
        if ((evidence.handle && !(evidence.windowBounds == before.bounds)) || GetForegroundWindow() != before.hwnd)
            return fail("观察期间前台窗口已变；未取得窗口证据。", "window_evidence_unavailable");
        scopedFrame.screenOrigin = opts.roi;
        scopedFrame.timestampMs = evidence.capturedMs;
        opts.scopedFrame = &scopedFrame;
        opts.scopedHwnd = before.hwnd;
    }
    Snapshot snap = ctx.vision->perceive(opts);
    const bool controlsOnly = foregroundScope && !ctx.dryRun && !evidence.handle;
    if (controlsOnly) {
        auto& elements = snap.elements;
        elements.erase(std::remove_if(elements.begin(), elements.end(), [&](const Element& element) {
            return !element.visible || element.offscreen || element.screenBounds.empty() ||
                   !opts.roi.contains(element.screenBounds);
        }), elements.end());
        snap.reindex();
    }
    ToolSession& ss = session();
    ss.snapshot = snap;
    ss.snapshotMs = nowMs();

    if (ctx.desktopWorkflow && snap.frame.empty() && !controlsOnly) {
        ctx.windowEvidence.reset();
        return fail("没有取得新的桌面画面；不能沿用旧的坐标或观察。", "see_failed");
    }
    if (snap.frame.empty() && snap.elements.empty() && !controlsOnly)
        return makeResult(false, "截图失败: 采集/感知未返回任何数据（检查 DXGI/GDI 采集与桌面会话）。",
                          "see_failed");

    if (foregroundScope && !ctx.dryRun) {
        if (snap.foregroundTitle != before.title || snap.foregroundProcess != before.processName ||
            !(snap.foregroundWindow == before.bounds) || GetForegroundWindow() != before.hwnd)
            return fail("观察期间前台窗口已变；未取得窗口证据。", "window_evidence_unavailable");
        const auto current = platform::foregroundWindow();
        if (current.hwnd != before.hwnd || current.pid != before.pid || !(current.bounds == before.bounds))
            return fail("前台窗口已变；未取得窗口证据。", "window_evidence_unavailable");
        if (!controlsOnly) {
            evidence.foregroundOnly = true;
            ctx.scopedCoordinateClicks = true;
            ctx.windowEvidence = std::make_shared<const WindowEvidence>(evidence);
        }
    }

    const int uia = countBySource(snap, ElementSource::Uia);
    const int ocr = countBySource(snap, ElementSource::Ocr);
    const int cvCount = countBySource(snap, ElementSource::Cv);
    std::ostringstream os;
    if (controlsOnly) {
        os << "仅返回窗口身份和当前可访问性控件；无坐标操作证据。";
        if (!captureReason.empty()) os << " " << captureReason;
    } else {
        os << "截图 " << snap.frame.width() << "x" << snap.frame.height() << "（屏幕 " << snap.screenW
           << "x" << snap.screenH << "，原点 " << fmtPoint(PointI(snap.screenOrigin.x, snap.screenOrigin.y))
           << "）";
    }
    if (!snap.foregroundTitle.empty())
        os << " 前台窗口: " << quoteText(shortText(snap.foregroundTitle, 80));
    if (!snap.foregroundProcess.empty()) os << " [" << snap.foregroundProcess << "]";
    if (!focusNote.empty()) os << " " << focusNote;
    if (ctx.desktopWorkflow) {
        const auto fg = platform::foregroundWindow();
        if (fg.hwnd && fg.title == snap.foregroundTitle && fg.processName == snap.foregroundProcess) {
            const auto& keyboardWindow = fg.title.empty() ? fg.className : fg.title;
            if (!keyboardWindow.empty()) os << " | 键盘 window=" << quoteText(keyboardWindow);
            // A popup/overlay window owns the foreground and therefore this whole
            // snapshot; the app's real window is still behind it. Say so, otherwise the
            // model clicks popup coordinates expecting the main window to react.
            const platform::WindowInfo* main = nullptr;
            for (const auto& w : platform::listWindows()) {
                if (!w.visible || w.hwnd == fg.hwnd || w.pid != fg.pid || w.title.empty()) continue;
                if (!main || w.bounds.w * w.bounds.h > main->bounds.w * main->bounds.h) main = &w;
            }
            if (main && main->bounds.w * main->bounds.h > fg.bounds.w * fg.bounds.h * 3 / 2)
                os << "\n注意: 这是 " << quoteText(main->processName) << " 的弹出层，主窗口 "
                   << quoteText(shortText(main->title, 40)) << " @"
                   << fmtPoint(PointI(main->bounds.x, main->bounds.y)) << " " << main->bounds.w << "x" << main->bounds.h
                   << " 仍在后台。目标若在主窗口里，先 <key text=\"esc\"/> 关掉弹出层，或 <activate title=\""
                   << shortText(main->title, 40) << "\"/> 再操作。";
            // A small same-process window of its own (QQ's 「请选择」, a confirm sheet) is a
            // modal: it takes the clicks aimed at the app window behind it. Name it and its
            // clickable children so the model can answer it instead of clicking blindly.
            const platform::WindowInfo* dialog = nullptr;
            for (const auto& w : platform::listWindows()) {
                if (!w.visible || w.hwnd == fg.hwnd || w.pid != fg.pid || w.title.empty()) continue;
                if (w.bounds.w * w.bounds.h > fg.bounds.w * fg.bounds.h / 2) continue;
                if (!dialog || w.bounds.w * w.bounds.h > dialog->bounds.w * dialog->bounds.h) dialog = &w;
            }
            if (dialog && dialog->hwnd == fg.hwnd) {
                os << "\n注意: 当前前台是对话框 " << quoteText(shortText(dialog->title, 30)) << " @"
                   << fmtPoint(PointI(dialog->bounds.x, dialog->bounds.y)) << " " << dialog->bounds.w << "x"
                   << dialog->bounds.h << "；它会吞掉所有点到主窗口的点击。";
                std::string names;
                int shown = 0;
                for (const auto& e : snap.elements) {
                    if (!e.clickable() || e.screenBounds.empty()) continue;
                    const PointI c = e.screenBounds.center();
                    if (c.x < dialog->bounds.x || c.x >= dialog->bounds.right() || c.y < dialog->bounds.y ||
                        c.y >= dialog->bounds.bottom()) continue;
                    const std::string label = trim(e.text.empty() ? e.value : e.text);
                    if (label.empty()) continue;
                    if (++shown > 8) break;
                    if (!names.empty()) names += "、";
                    names += shortText(label, 16);
                }
                if (!names.empty()) os << " 对话框里的可点控件: " << names << "。";
                os << " 需要时先用 <key text=\"esc\"/> 取消，或按上面的文本 <click target=\"…\"/> 回答它。";
            }
        }
    }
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
    os << "提示: 点按钮/菜单/输入框优先 <click target=\"文本\"/>；找不到时用 <find query=\"...\"/> 看候选，"
          "或直接用上面的编号 <click target=\"#12\"/>、<type target=\"#12\" text=\"...\"/>（无标题控件就用这种方式）。";

    ToolResult r = makeResult(true, os.str());
    r.needScreenshot = !foregroundScope;
    Json data;
    if (ctx.windowEvidence && foregroundScope) {
        data["evidenceRegion"] = rectToArgs(ctx.windowEvidence->region);
        r.observation += "\n已绑定前台窗口证据：屏幕坐标区域 " + rectToArgs(ctx.windowEvidence->region) + "。";
    }
    data["elements"] = (int)snap.elements.size();
    data["ocrLines"] = (int)snap.ocrLines.size();
    data["foreground"] = snap.foregroundTitle;
    data["totalMs"] = snap.totalMs;
    r.dataJson = data.dump();
    if (ctx.desktopWorkflow && !ctx.dryRun && !snap.foregroundProcess.empty() &&
        (!foregroundScope || opts.roi == before.bounds)) {
        // Ignore timings, cursor, geometry, and editable values: retyping the
        // same search and moving the mouse cannot count as task progress.
        std::set<uint64_t> controls;
        const auto hash = std::hash<std::string>{};
        for (const auto& element : snap.elements) {
            if (element.source != ElementSource::Uia || !element.visible || element.offscreen ||
                (!element.clickable() && !element.textInput()) || element.text.empty()) continue;
            controls.insert(hash(std::string(roleName(element.role)) + ':' + element.text));
        }
        if (!controls.empty()) {
            uint64_t signature = hash(snap.foregroundProcess + '\n' + snap.foregroundTitle);
            for (const auto item : controls) signature = (signature ^ item) * 1099511628211ULL;
            r.desktopObservationKey = std::to_string(signature);
        }
    }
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
ToolResult findWindowsSearchApp(ToolContext& ctx, const std::string& query) {
    const auto fg = platform::foregroundWindow();
    if (!ctx.desktopWorkflow || !fg.hwnd || !fg.pid || fg.minimized || !isSystemSearch(fg))
        return fail("应用查找仅用于当前前台的 Windows 开始菜单或搜索窗口。", "desktop_search_scope");
    if (!ctx.vision->config().enableUia)
        return fail("UIA 未启用，无法核实 Windows 搜索结果。", "desktop_search_unavailable");
    UiaOptions options;
    options.fullDesktop = false;
    options.foregroundOnly = true;
    options.targetHwnd = fg.hwnd;
    options.bypassSnapshotCache = true;
    auto& uia = ctx.vision->uia();
    if (!uia.refresh(options) || GetForegroundWindow() != fg.hwnd)
        return fail("搜索界面已切换，或未能读取其可访问性结果。", "desktop_search_unavailable");

    const auto needle = lowerAscii(trim(query));
    std::ostringstream out;
    size_t matches = 0;
    for (const auto& element : uia.elements()) {
        if (element.source != ElementSource::Uia || !element.enabled || !element.visible || element.offscreen ||
            element.screenBounds.empty() || (element.role != Role::ListItem && element.role != Role::Button)) continue;
        const auto name = windowsSearchAppName(element.text);
        if (name.empty() || looksLikeInstallerOrDownload(name) || lowerAscii(name).find(needle) == std::string::npos)
            continue;
        ++matches;
        if (matches > 8) continue;
        auto label = replaceAll(element.text, "&", "&amp;");
        label = replaceAll(replaceAll(replaceAll(label, "\"", "&quot;"), "<", "&lt;"), ">", "&gt;");
        out << "- " << quoteText(name) << ": <click scope=\"search-app\" target=\"" << label
            << "\" role=\"" << roleName(element.role) << "\"/>\n";
    }
    if (!matches)
        return fail("当前搜索结果中未定位到可核实的应用项；这不表示应用未安装。可核对查询或询问用户指定入口。",
                    "desktop_search_app_not_observed");
    if (matches > 1) out << "有多个应用候选；核对显示名，无法区分时请询问用户，不按排名点击。";
    else out << "仍需核对显示名与用户目标；点击时会重新检查类别、唯一性与落点。";
    return makeResult(true, out.str());
}

ToolResult findQqContact(ToolContext& ctx, const std::string& query, bool chatHeader = false) {
    auto fg = platform::foregroundWindow();
    // The caller explicitly asked for a QQ-only lookup, so bringing QQ forward is what
    // the request implies — an error message here just burns a step.
    if (toLower(fg.processName) != "qq.exe") {
        const platform::WindowInfo* best = nullptr;
        for (const auto& w : platform::listWindows()) {
            if (toLower(w.processName) != "qq.exe" || w.minimized) continue;
            if (!best || (long)w.bounds.w * (long)w.bounds.h >
                             (long)best->bounds.w * (long)best->bounds.h) best = &w;
        }
        if (best && platform::activateWindow(best->hwnd)) {
            sleepMs(260);
            fg = platform::foregroundWindow();
        }
    }
    if (!fg.hwnd || !fg.pid || fg.minimized || toLower(fg.processName) != "qq.exe")
        return fail("联系人查找只适用于 QQ：QQ 没有可用的前台窗口（可能已退到托盘）。"
                    "先 <activate process=\"qq.exe\"/> 让 QQ 显示出来，再重试；普通元素请直接用 <find query=\"...\"/>。",
                    "desktop_search_scope");
    if (!ctx.vision->config().enableUia) return fail("UIA 未启用。", "desktop_search_unavailable");
    UiaOptions options;
    options.fullDesktop = false;
    options.foregroundOnly = true;
    options.targetHwnd = fg.hwnd;
    options.bypassSnapshotCache = true;
    auto& uia = ctx.vision->uia();
    if (uia.refresh(options) <= 0 || GetForegroundWindow() != fg.hwnd)
        return fail("无法读取当前 QQ 窗口的可访问性信息。", "desktop_search_unavailable");
    const auto key = qqContactLookupKey(query);
    if (chatHeader) {
        const Element* header = nullptr;
        for (const auto& element : uia.elements()) {
            if (element.source != ElementSource::Uia || element.role != Role::Button || !element.visible ||
                element.offscreen || element.screenBounds.empty() ||
                element.className != "chat-header__contact-name") continue;
            if (header) return fail("无法唯一核实 QQ 聊天标题。", "desktop_target_ambiguous");
            header = &element;
        }
        if (!header || qqContactLookupKey(header->text) != key)
            return fail("当前 QQ 聊天标题尚未匹配目标联系人。", "not_found");
        return makeResult(true, "已核实 QQ 当前聊天标题：" + quoteText(header->text) + "。此次核对只读。");
    }
    const Element* match = nullptr;
    for (const auto& row : uia.elements()) {
        if (row.source != ElementSource::Uia || row.role != Role::ListItem || !row.visible ||
            row.offscreen || !row.enabled || row.screenBounds.empty()) continue;
        const auto name = qqContactName(row.text, row.className);
        if (name.empty() || qqContactLookupKey(name) != key) continue;
        if (match) return fail("存在多个同名联系人；请核对身份。", "desktop_target_ambiguous");
        match = &row;
    }
    if (!match) return fail("当前结果中未核实到此联系人。群组和相关搜索不算联系人。", "not_found");
    auto label = replaceAll(match->text, "&", "&amp;");
    label = replaceAll(replaceAll(replaceAll(label, "\"", "&quot;"), "<", "&lt;"), ">", "&gt;");
    return makeResult(true, "已核实一项联系人：<click scope=\"qq-contact\" target=\"" + label +
        "\" role=\"listitem\"/>。点击后用 find 的 qq-chat 范围核对标题，不以派发回执作为成功。");
}

ToolResult toolFind(const ToolCall& call, ToolContext& ctx) {
    // `find` is read-only: it must work in dry-run mode too (the agent uses it to
    // inspect candidates before deciding on a real action).
    if (!ctx.vision) return noVision();
    std::string query = targetOf(call);
    if (query.empty()) return fail("find 需要 query/target 参数，例如 <find query=\"保存\"/>");
    const auto scope = lowerAscii(ToolRegistry::argOf(call, "scope"));
    if (scope == "search-app") {
        if (trim(query).empty() || query.size() > 256)
            return fail("请输入要查找的应用名称。", "invalid_scope");
        return findWindowsSearchApp(ctx, query);
    }
    if (scope == "qq-contact" || scope == "qq-chat") {
        if (query.size() > 256 || qqContactLookupKey(trim(query)).empty())
            return fail("请输入要查找的联系人名称。", "invalid_scope");
        return findQqContact(ctx, query, scope == "qq-chat");
    }
    if (!scope.empty())
        return fail("未知的 find 范围 \"" + scope +
                        "\"。可选: 空(不填=当前窗口)、app(开始菜单/搜索)、window、qq-contact、qq-chat。",
                    "invalid_scope");
    const int maxResults = ToolRegistry::intArgOf(call, "max", 8);
    const bool wantInput = ToolRegistry::boolArgOf(call, "input", false);
    const bool exact = ctx.desktopWorkflow && ToolRegistry::boolArgOf(call, "exact", true);
    const auto foreground = exact ? GetForegroundWindow() : nullptr;
    GroundResult gr = resolveTarget(ctx, query, maxResults, wantInput, roleHintArg(call),
                                    regionFromCall(call), exact);
    if (exact && (!foreground || GetForegroundWindow() != foreground))
        return fail("定位期间前台窗口已变；请重新观察。", "desktop_window_changed");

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
    if (ctx.desktopWorkflow) {
        if (exact && !gr.found) {
            os << "存在多个可操作的同名控件；请按实际类型指定 role，仍不唯一时询问用户。";
            return makeResult(false, os.str(), "desktop_target_ambiguous");
        }
        if (exact) {
            auto label = replaceAll(gr.best.element.text, "&", "&amp;");
            label = replaceAll(replaceAll(replaceAll(label, "\"", "&quot;"), "<", "&lt;"), ">", "&gt;");
            os << "精确命中；下一步 <click target=\"" << label << "\" role=\""
               << roleName(gr.best.element.role) << "\"";
            const auto roi = regionFromCall(call);
            if (!roi.empty()) os << " region=\"" << rectToArgs(roi) << "\"";
            os << "/>（执行时重新定位并核对落点）。";
            if (gr.best.element.textInput()) os << "点击聚焦后再按当前前台窗口名输入。";
        } else {
            os << "这些是模糊候选，不可直接按排名点击；用完整名称和 role 重新精确定位。";
        }
    } else {
        os << "建议: <click target=\"" << query << "\"/> 直接点最佳候选；或 <click rank=\"1\" target=\""
           << query << "\"/> 试次优候选。";
    }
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

// Real mouse input is only sent while the verified receiver still owns the point.
bool sendDesktopClick(ToolContext& ctx, POINT pt, HWND expected, bool right, int count,
                      HWND expectedForeground = nullptr,
                      const std::function<bool()>& verifyTarget = {}) {
    const auto valid = [&] {
        return expected && expected == WindowFromPoint(pt) && IsWindowEnabled(expected) &&
            (!expectedForeground || GetForegroundWindow() == expectedForeground) &&
            !platform::InputGuard::dryRun() && !platform::InputGuard::emergencyStop() &&
            (!ctx.runtime || (!ctx.runtime->cancelRequested() && !ctx.runtime->stopRequested()));
    };
    if (!valid() || !SetCursorPos(pt.x, pt.y) || !valid()) return false;
    POINT cursor{};
    if (verifyTarget && !verifyTarget()) return false;
    if (!valid() || !GetCursorPos(&cursor) || cursor.x != pt.x || cursor.y != pt.y) return false;
    INPUT events[4]{};
    for (int i = 0; i < count * 2; ++i) {
        events[i].type = INPUT_MOUSE;
        events[i].mi.dwFlags = right ? (i % 2 ? MOUSEEVENTF_RIGHTUP : MOUSEEVENTF_RIGHTDOWN)
                                     : (i % 2 ? MOUSEEVENTF_LEFTUP : MOUSEEVENTF_LEFTDOWN);
    }
    const UINT size = static_cast<UINT>(count * 2);
    const UINT sent = SendInput(size, events, sizeof(INPUT));
    if (sent % 2) SendInput(1, &events[sent], sizeof(INPUT));
    return sent == size;
}

ToolResult clickTaskbarControl(ToolContext& ctx, const std::string& target) {
    const HWND bar = FindWindowW(L"Shell_TrayWnd", nullptr);
    if (!bar || !IsWindowVisible(bar))
        return fail("主任务栏不可见；未点击。", "taskbar_unavailable");

    UiaOptions options;
    options.fullDesktop = false;
    options.foregroundOnly = true;
    options.targetHwnd = bar;
    options.maxElements = 200;
    options.bypassSnapshotCache = true;
    DWORD pid = 0;
    auto& uia = ctx.vision->uia();
    if (!GetWindowThreadProcessId(bar, &pid) || !pid || uia.refresh(options) <= 0)
        return fail("未能读取当前任务栏控件；未点击。", "taskbar_unavailable");
    const Element* match = nullptr;
    for (const auto& element : uia.elements()) {
        if (element.source != ElementSource::Uia || !element.visible || element.offscreen || !element.enabled ||
            !element.clickable() || element.text != target || element.screenBounds.empty()) continue;
        if (match) return fail("任务栏内存在多个同名控件；未点击。", "taskbar_ambiguous");
        match = &element;
    }
    if (!match) return fail("未找到名称完全匹配的任务栏控件；未点击。", "taskbar_not_found");

    const int id = match->id;
    const auto bounds = match->screenBounds;
    const auto verify = [&](PointI point) {
        if (!desktopInputAvailable() || !IsWindowVisible(bar) || FindWindowW(L"Shell_TrayWnd", nullptr) != bar)
            return false;
        const auto hit = uia.classifyPoint(id, point, bar, pid);
        return hit == UiaPointMatch::Target || hit == UiaPointMatch::Descendant;
    };
    for (const auto& point : uia.candidatePoints(id)) {
        if (!bounds.contains(point) || !verify(point)) continue;
        const POINT pt{point.x, point.y};
        const HWND receiver = WindowFromPoint(pt);
        if (!sendDesktopClick(ctx, pt, receiver, false, 1, nullptr, [&] { return verify(point); }))
            return fail("任务栏落点已变化或输入未完整派发；请重新观察，不要直接重试。", "desktop_dispatch_failed");
        auto result = makeResult(true, "已派发任务栏点击；请重新观察，确认搜索或开始菜单是否出现。");
        result.dataJson = Json{{"pointer", {{"x", pt.x}, {"y", pt.y}, {"method", "desktop"}}}}.dump();
        return result;
    }
    return fail("任务栏控件的落点被遮挡或未能核对；未点击。", "desktop_point_unverified");
}

bool isSystemSearch(const platform::WindowInfo& window) {
    const auto name = lowerAscii(window.processName);
    return name == "searchapp.exe" || name == "searchhost.exe" || name == "searchui.exe" ||
           name == "startmenuexperiencehost.exe";
}

enum class DesktopGesture { Left, Double, Right, Drag, Scroll, Hover };

bool strictIntArg(const ToolCall& call, const char* key, int& out) {
    const auto value = ToolRegistry::argOf(call, key);
    const auto end = value.data() + value.size();
    const auto result = std::from_chars(value.data(), end, out);
    return result.ec == std::errc{} && result.ptr == end;
}

ToolResult desktopGesture(const ToolCall& call, ToolContext& ctx, DesktopGesture kind) {
    if (!ctx.desktopWorkflow) return fail("此手势只支持桌面操作模式。", "invalid_scope");
    const auto evidence = std::move(ctx.windowEvidence);
    const bool drag = kind == DesktopGesture::Drag;
    const bool scroll = kind == DesktopGesture::Scroll;
    const std::set<std::string> allowed = drag ? std::set<std::string>{"x1", "y1", "x2", "y2", "points", "interval_ms"}
        : scroll ? std::set<std::string>{"x", "y", "dx", "dy", "ticks"}
                 : std::set<std::string>{"x", "y"};
    for (const auto& arg : call.args)
        if (!allowed.count(arg.first)) return fail("此手势不接受该参数。", "invalid_scope");
    POINT start{}, end{};
    auto readPoint = [&](const char* xKey, const char* yKey, POINT& point) {
        int x = 0, y = 0;
        if (!strictIntArg(call, xKey, x) || !strictIntArg(call, yKey, y)) return false;
        point = POINT{x, y};
        return true;
    };
    std::vector<POINT> waypoints;
    int intervalMs = 16;
    if (drag && call.args.count("points")) {
        if (call.args.count("x1") || call.args.count("y1") || call.args.count("x2") || call.args.count("y2"))
            return fail("拖拽不能同时指定 points 和起终点。", "invalid_gesture");
        const auto raw = ToolRegistry::argOf(call, "points");
        if (raw.size() > 4096) return fail("拖拽轨迹参数过长。", "invalid_gesture");
        const auto points = Json::parse(raw, nullptr, false);
        if (!points.is_array() || points.size() < 2 || points.size() > 48)
            return fail("points 需要 2 到 48 个 [x,y] 屏幕坐标。", "invalid_gesture");
        for (const auto& p : points) {
            if (!p.is_array() || p.size() != 2 || !p[0].is_number_integer() || !p[1].is_number_integer())
                return fail("points 坐标必须为整数。", "invalid_gesture");
            const auto x = p[0].get<double>(), y = p[1].get<double>();
            if (x < -100000 || x > 100000 || y < -100000 || y > 100000)
                return fail("points 坐标超出范围。", "invalid_gesture");
            waypoints.push_back({p[0].get<LONG>(), p[1].get<LONG>()});
        }
        start = waypoints.front();
        end = waypoints.back();
    } else {
        if (!readPoint(drag ? "x1" : "x", drag ? "y1" : "y", start) ||
            (drag && !readPoint("x2", "y2", end)))
            return fail("手势需要完整的整数屏幕坐标。", "invalid_gesture");
        if (drag) waypoints = {start, end};
        else end = start;
    }
    if (drag && call.args.count("interval_ms") &&
        (!strictIntArg(call, "interval_ms", intervalMs) || intervalMs < 12 || intervalMs > 60))
        return fail("interval_ms 必须为 12 到 60 毫秒。", "invalid_gesture");
    long long distance = 0;
    for (size_t i = 1; i < waypoints.size(); ++i) {
        distance += std::max(std::abs(static_cast<long long>(waypoints[i].x) - waypoints[i-1].x),
                             std::abs(static_cast<long long>(waypoints[i].y) - waypoints[i-1].y));
    }
    if (drag && (distance == 0 || distance > 4096))
        return fail("拖拽轨迹必须移动，且总距离不能超过 4096 像素。", "invalid_gesture");
    int dx = 0, dy = 0;
    if (scroll) {
        if (call.args.count("dy") && call.args.count("ticks"))
            return fail("滚动 dy 与 ticks 只能用一个。", "invalid_gesture");
        const char* vertical = call.args.count("ticks") ? "ticks" : "dy";
        const bool hasVertical = call.args.count(vertical) != 0;
        if (!hasVertical && !call.args.count("dx")) dy = -3;
        if ((hasVertical && !strictIntArg(call, vertical, dy)) ||
            (call.args.count("dx") && !strictIntArg(call, "dx", dx)) ||
            dx < -12 || dx > 12 || dy < -12 || dy > 12 || (!dx && !dy))
            return fail("滚轮格数须为 -12 到 12 的整数，且不能全为零。", "invalid_gesture");
    }
    if (ctx.dryRun) return dryRunResult(call.name + " scoped desktop gesture");
    if (isSystemSearch(platform::foregroundWindow()))
        return fail("开始菜单/搜索结果只允许按核实的控件名称操作，不使用坐标手势。", "desktop_search_scope");
    if (!evidence || !evidence->foregroundOnly)
        return fail("缺少当前前台证据；先用 <see scope=\"foreground\"/> 重新观察。", "window_evidence_required");
    if (!evidence->region.contains(PointI(start.x, start.y)) ||
        !evidence->region.contains(PointI(end.x, end.y)))
        return fail("手势落点不在证据区域。", "window_point_outside");
    const HWND root = static_cast<HWND>(evidence->handle);
    if (!root || GetForegroundWindow() != root)
        return fail("前台窗口已切换；手势未执行。", "desktop_window_changed");
    const auto evidenceCheck = VisionModelClient::verifyWindowEvidence(*evidence, 15000);
    if (evidenceCheck != WindowEvidenceCheck::Match) {
        const char* reason = evidenceCheck == WindowEvidenceCheck::Changed ? "窗口画面或边界已变化"
            : evidenceCheck == WindowEvidenceCheck::Expired ? "窗口证据已过期"
            : evidenceCheck == WindowEvidenceCheck::Unavailable ? "无法复核窗口画面" : "窗口证据无效";
        return fail(std::string(reason) + "；手势未执行。", "window_evidence_stale");
    }
    const HWND receiver = WindowFromPoint(start);
    const auto inReceiver = [&](POINT point) {
        DWORD pid = 0;
        RECT r{}, client{};
        return receiver && WindowFromPoint(point) == receiver && IsWindowEnabled(receiver) &&
            GetAncestor(receiver, GA_ROOT) == root &&
            GetWindowThreadProcessId(receiver, &pid) && pid == evidence->pid &&
            GetWindowRect(root, &r) && evidence->windowBounds == RectI(r.left, r.top, r.right-r.left, r.bottom-r.top) &&
            ScreenToClient(receiver, &point) && GetClientRect(receiver, &client) && PtInRect(&client, point);
    };
    const auto ready = [&] {
        return GetForegroundWindow() == root && desktopInputAvailable() &&
            !platform::InputGuard::dryRun() && !platform::InputGuard::emergencyStop() &&
            (!ctx.runtime || (!ctx.runtime->cancelRequested() && !ctx.runtime->stopRequested()));
    };
    const auto moveTo = [&](POINT point) {
        POINT actual{};
        return ready() && inReceiver(point) && SetCursorPos(point.x, point.y) &&
            GetCursorPos(&actual) && actual.x == point.x && actual.y == point.y && GetForegroundWindow() == root && inReceiver(point);
    };
    if (!inReceiver(start) || !inReceiver(end))
        return fail("落点被遮挡、在客户区之外，或不在同一接收控件内。", "window_point_blocked");
    std::vector<POINT> path;
    if (drag) {
        const auto desktop = platform::virtualDesktopBounds();
        for (const auto point : waypoints) {
            if (!evidence->region.contains(PointI(point.x, point.y)) || !desktop.contains(PointI(point.x, point.y)))
                return fail("拖拽轨迹超出桌面或证据区域。", "window_point_outside");
        }
        for (size_t j = 1; j < waypoints.size(); ++j) {
            const POINT a = waypoints[j - 1], b = waypoints[j];
            const auto dx = static_cast<long long>(b.x) - a.x;
            const auto dy = static_cast<long long>(b.y) - a.y;
            const auto span = std::max(std::abs(dx), std::abs(dy));
            const auto at = [&](long long i, long long total) {
                return POINT{static_cast<LONG>(a.x + dx * i / total),
                             static_cast<LONG>(a.y + dy * i / total)};
            };
            // Inspect the full path before holding the button, including vertices.
            for (long long i = 1; i <= span; ++i)
                if (!inReceiver(at(i, span)))
                    return fail("拖拽路线经过其他窗口或控件；未按下鼠标。", "window_point_blocked");
            if (!span) {
                path.push_back(b); // Duplicate point: hold position for one interval.
                continue;
            }
            const auto steps = std::clamp((span + 11) / 12, 2LL, 28LL);
            for (long long i = 1; i <= steps; ++i) path.push_back(at(i, steps));
        }
        if (path.size() * intervalMs > 4500)
            return fail("拖拽轨迹执行时间不能超过 4500 毫秒。", "invalid_gesture");
    }
    const auto input = [](DWORD flags, DWORD data = 0) {
        INPUT event{};
        event.type = INPUT_MOUSE;
        event.mi.dwFlags = flags;
        event.mi.mouseData = data;
        return SendInput(1, &event, sizeof(event)) == 1;
    };
    if (!ready() || platform::isKeyDown(VK_LBUTTON) || platform::isKeyDown(VK_RBUTTON) ||
        platform::isKeyDown(VK_MBUTTON))
        return fail("桌面状态已变化或鼠标按钮正在按住；手势未执行。", "desktop_dispatch_failed");
    bool ok = false;
    if (drag) {
        const auto desktop = platform::virtualDesktopBounds();
        if (desktop.empty() || !desktop.contains(PointI(start.x, start.y)) ||
            !desktop.contains(PointI(end.x, end.y)))
            return fail("拖拽落点不在桌面范围内。", "window_point_outside");
        const auto mouseMove = [&](POINT point) {
            INPUT event{};
            event.type = INPUT_MOUSE;
            event.mi.dx = static_cast<LONG>((65536LL * (point.x - desktop.x) + 32768) / desktop.w);
            event.mi.dy = static_cast<LONG>((65536LL * (point.y - desktop.y) + 32768) / desktop.h);
            event.mi.dwFlags = MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE | MOUSEEVENTF_VIRTUALDESK |
                               MOUSEEVENTF_MOVE_NOCOALESCE;
            return event;
        };
        INPUT begin[2]{mouseMove(start), {}};
        begin[1].type = INPUT_MOUSE;
        begin[1].mi.dwFlags = MOUSEEVENTF_LEFTDOWN;
        begin[1].mi.dwExtraInfo = 0x50434447; // Distinguish Paperclip drag presses in input diagnostics.
        if (!ready() || !inReceiver(start) || SendInput(2, begin, sizeof(INPUT)) != 2)
            return fail("Windows 未接受完整的拖拽起点输入；请重新观察。", "desktop_dispatch_failed");
        const auto stillAt = [&](POINT expected) {
            POINT actual{};
            return ready() && platform::isKeyDown(VK_LBUTTON) && GetCursorPos(&actual) &&
                   actual.x == expected.x && actual.y == expected.y && inReceiver(expected);
        };
        ok = true;
        auto previous = start;
        for (const auto point : path) {
            Sleep(static_cast<DWORD>(intervalMs));
            auto movement = mouseMove(point);
            if (!stillAt(previous) || !inReceiver(point) || SendInput(1, &movement, sizeof(INPUT)) != 1) {
                ok = false;
                break;
            }
            previous = point;
        }
        if (ok) {
            Sleep(24);
            ok = stillAt(end);
        }
        // Always release an injected down, including on cancellation or changed focus.
        const bool released = input(MOUSEEVENTF_LEFTUP);
        ok = ok && released;
    } else if (scroll) {
        GUITHREADINFO gui{};
        gui.cbSize = sizeof(gui);
        const auto focusMatches = [&] {
            return GetGUIThreadInfo(0, &gui) && gui.hwndFocus && GetAncestor(gui.hwndFocus, GA_ROOT) == root;
        };
        ok = focusMatches() && moveTo(start) && focusMatches();
        if (ok && dy) ok = input(MOUSEEVENTF_WHEEL, static_cast<DWORD>(dy * WHEEL_DELTA));
        if (ok && dx) ok = ready() && inReceiver(start) && focusMatches() &&
            input(MOUSEEVENTF_HWHEEL, static_cast<DWORD>(dx * WHEEL_DELTA));
    } else if (kind == DesktopGesture::Hover) {
        ok = moveTo(start);
    } else {
        ok = sendDesktopClick(ctx, start, receiver, kind == DesktopGesture::Right,
                              kind == DesktopGesture::Double ? 2 : 1, root);
    }
    if (!ok) return fail("手势未完整派发；先核实当前窗口和实际效果，不要直接重试。", "desktop_dispatch_failed");
    auto result = makeResult(true, "已派发桌面手势；请观察确认应用中的实际结果。");
    result.dataJson = Json{{"pointer", {{"x", end.x}, {"y", end.y}, {"method", "desktop"}}}}.dump();
    return result;
}

ToolResult toolDrag(const ToolCall& call, ToolContext& ctx) {
    return desktopGesture(call, ctx, DesktopGesture::Drag);
}

ToolResult clickWithWindowEvidence(const ToolCall& call, ToolContext& ctx) {
    if (ctx.desktopWorkflow && isSystemSearch(platform::foregroundWindow())) {
        ctx.windowEvidence.reset();
        return fail("开始菜单/搜索结果必须按唯一应用名称点击，不能使用坐标。", "desktop_search_scope");
    }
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
    const HWND root = static_cast<HWND>(evidence->handle);
    if (evidence->foregroundOnly && GetForegroundWindow() != root)
        return fail("前台窗口已切换；未点击，请重新观察。", "desktop_window_changed");
    constexpr double maxEvidenceAgeMs = 15000;
    if (VisionModelClient::verifyWindowEvidence(*evidence, maxEvidenceAgeMs) != WindowEvidenceCheck::Match)
        return fail("窗口证据已变化、过期或不可用；未点击，请重新观察。", "window_evidence_stale");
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
    if (ctx.desktopWorkflow) {
        if (!sendDesktopClick(ctx, POINT{x, y}, receiver, false, 1, evidence->foregroundOnly ? root : nullptr))
            return fail("鼠标输入未完整派发；请观察当前窗口，不要直接重试。", "desktop_dispatch_failed");
        auto result = makeResult(true, "已发送真实鼠标点击；请重新观察核实结果。");
        result.dataJson = nlohmann::json{{"pointer", {{"x", x}, {"y", y}, {"method", "desktop"}}}}.dump();
        return result;
    }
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

bool looksLikeInstallerOrDownload(const std::string& label) {
    const auto name = lowerAscii(trim(label));
    for (const char* word : {"安装", "下载", "installer", "setup", "download", ".exe", ".msi", ".msix", ".appx"})
        if (name.find(word) != std::string::npos) return true;
    return false;
}

HWND desktopIconList() {
    const HWND shell = GetShellWindow();
    DWORD shellPid = 0;
    if (!shell || !GetWindowThreadProcessId(shell, &shellPid) || !shellPid) return nullptr;
    struct Search { DWORD pid; HWND list = nullptr; bool ambiguous = false; } search{shellPid};
    EnumWindows([](HWND hwnd, LPARAM arg) -> BOOL {
        auto& s = *reinterpret_cast<Search*>(arg);
        DWORD pid = 0;
        GetWindowThreadProcessId(hwnd, &pid);
        if (pid != s.pid) return TRUE;
        wchar_t cls[32]{};
        GetClassNameW(hwnd, cls, 32);
        if (wcscmp(cls, L"Progman") != 0 && wcscmp(cls, L"WorkerW") != 0) return TRUE;
        const auto view = FindWindowExW(hwnd, nullptr, L"SHELLDLL_DefView", nullptr);
        const auto list = view ? FindWindowExW(view, nullptr, L"SysListView32", nullptr) : nullptr;
        if (list && IsWindowVisible(list)) {
            if (s.list && s.list != list) s.ambiguous = true;
            s.list = list;
        }
        return TRUE;
    }, reinterpret_cast<LPARAM>(&search));
    return search.ambiguous ? nullptr : search.list;
}

ToolResult clickDesktopShortcut(ToolContext& ctx, const std::string& target) {
    const auto name = utf8ToWide(target);
    if (name.empty() || name.size() > 240 || name.find_first_of(L"\\/:*?\"<>|") != std::wstring::npos ||
        name.front() == L'.' || name.back() == L'.' || name.back() == L' ')
        return fail("请指定桌面快捷方式的完整显示名称，不要传路径。", "invalid_scope");
    const HWND list = desktopIconList();
    if (!list) return fail("无法定位可见的 Windows 桌面图标列表。", "desktop_shortcut_unavailable");
    int links = 0;
    std::wstring shortcut;
    for (const int folder : {CSIDL_DESKTOPDIRECTORY, CSIDL_COMMON_DESKTOPDIRECTORY}) {
        wchar_t path[MAX_PATH]{};
        if (FAILED(SHGetFolderPathW(nullptr, folder, nullptr, SHGFP_TYPE_CURRENT, path)))
            return fail("无法核对桌面快捷方式文件。", "desktop_shortcut_unavailable");
        const auto link = std::wstring(path) + L"\\" + name + L".lnk";
        const DWORD attrs = GetFileAttributesW(link.c_str());
        if (attrs != INVALID_FILE_ATTRIBUTES && !(attrs & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT))) {
            shortcut = link;
            ++links;
        }
    }
    if (links != 1) return fail("未找到唯一对应的桌面快捷方式文件；未点击。", "desktop_shortcut_not_unique");
    UiaModel uia;
    UiaOptions options;
    options.foregroundOnly = true;
    options.targetHwnd = list;
    options.maxElements = 1000;
    if (uia.refresh(options) <= 0)
        return fail("无法读取 Windows 桌面图标列表；未点击。", "desktop_shortcut_unavailable");
    IShellLinkW* shellLink = nullptr;
    IPersistFile* file = nullptr;
    wchar_t executable[MAX_PATH]{}, arguments[1024]{};
    const bool parsed = SUCCEEDED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER,
                             IID_IShellLinkW, reinterpret_cast<void**>(&shellLink))) && shellLink &&
        SUCCEEDED(shellLink->QueryInterface(IID_IPersistFile, reinterpret_cast<void**>(&file))) && file &&
        SUCCEEDED(file->Load(shortcut.c_str(), STGM_READ)) &&
        shellLink->GetPath(executable, MAX_PATH, nullptr, SLGP_RAWPATH) == S_OK &&
        shellLink->GetArguments(arguments, 1024) == S_OK;
    if (file) file->Release();
    if (shellLink) shellLink->Release();
    const std::wstring path = executable;
    const auto slash = path.find_last_of(L"\\/");
    const auto leaf = slash == std::wstring::npos ? std::wstring{} : path.substr(slash + 1);
    const DWORD attrs = parsed && path.size() > 3 && path[1] == L':' && path[2] == L'\\'
        ? GetFileAttributesW(path.c_str()) : INVALID_FILE_ATTRIBUTES;
    if (!parsed || arguments[0] || leaf.size() < 5 || _wcsicmp(leaf.c_str() + leaf.size() - 4, L".exe") != 0 ||
        looksLikeInstallerOrDownload(wideToUtf8(leaf.substr(0, leaf.size() - 4))) ||
        attrs == INVALID_FILE_ATTRIBUTES || (attrs & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)))
        return fail("快捷方式未指向可核对的本地应用，或含启动参数；未点击。", "desktop_shortcut_target_refused");
    const Element* match = nullptr;
    for (const auto& e : uia.elements()) {
        if (e.role != Role::ListItem || !e.visible || e.offscreen || !e.enabled ||
            e.text != target || e.screenBounds.empty()) continue;
        if (match) return fail("桌面有多个同名图标；未点击。", "desktop_shortcut_not_unique");
        match = &e;
    }
    if (!match) return fail("桌面未显示同名快捷方式图标；未点击。", "desktop_shortcut_not_found");
    const auto center = match->screenBounds.center();
    const POINT pt{center.x, center.y};
    if (WindowFromPoint(pt) != list || !uia.matchesPoint(match->id, center) || desktopIconList() != list)
        return fail("桌面图标被遮挡或落点无法核对。请先显示桌面。", "desktop_point_unverified");
    if (ctx.dryRun) return dryRunResult("verified desktop shortcut " + quoteText(target));
    if (!sendDesktopClick(ctx, pt, list, false, 2))
        return fail("桌面快捷方式双击未完整派发；请观察后再决定是否继续。", "desktop_dispatch_failed");
    auto result = makeResult(true, "已真实双击桌面快捷方式 " + quoteText(target) + "；请观察确认应用是否打开。");
    result.dataJson = Json{{"pointer", {{"x", pt.x}, {"y", pt.y}, {"method", "desktop"}}}}.dump();
    return result;
}

ToolResult desktopLaunchRefused() {
    return fail("桌面自动化不打开安装器、下载项或可执行文件搜索结果。请定位已安装应用的快捷方式；若确实需要安装，请由用户手动处理。",
                "desktop_launch_refused");
}

// QQ sometimes exposes a result row in the tree but returns the top-level Pane
// on hit testing. Require separate visual evidence for that exact, typed row.
ToolResult clickVisibleQqContact(ToolContext& ctx, const Element& row, const platform::WindowInfo& window) {
    const auto name = qqContactName(row.text, row.className);
    const auto root = static_cast<HWND>(window.hwnd);
    const auto bounds = row.screenBounds;
    const auto unavailable = [](const char* reason) {
        return fail(std::string("无法在 QQ 当前画面独立核实该联系人（") + reason + "）；未点击。",
                    "qq_contact_visual_unverified");
    };
    if (name.empty() || !root || !window.pid || bounds.w < 24 || bounds.w > 640 ||
        bounds.h < 20 || bounds.h > 160 || !window.bounds.contains(bounds) ||
        !platform::virtualDesktopBounds().contains(bounds) || !ctx.vision->config().enableOcr)
        return unavailable("联系人范围或 OCR 配置不满足要求");
    const auto sameWindow = [&] {
        DWORD pid = 0;
        RECT rect{};
        return GetForegroundWindow() == root && GetWindowThreadProcessId(root, &pid) && pid == window.pid &&
            GetWindowRect(root, &rect) && window.bounds == RectI(rect.left, rect.top,
                rect.right - rect.left, rect.bottom - rect.top) && desktopInputAvailable();
    };
    const auto receiverAt = [&](PointI p) -> HWND {
        POINT pt{p.x, p.y};
        const auto h = WindowFromPoint(pt);
        DWORD pid = 0;
        RECT client{};
        return h && GetAncestor(h, GA_ROOT) == root && GetWindowThreadProcessId(h, &pid) && pid == window.pid &&
            ScreenToClient(h, &pt) && GetClientRect(h, &client) && PtInRect(&client, pt) ? h : nullptr;
    };
    auto& ocr = ctx.vision->ocr();
    if (!sameWindow()) return unavailable("前台窗口已变化");
    if (!ocr.ready() && !ocr.initialize()) return unavailable("本地 OCR 不可用");
    const auto frame = platform::captureGdi(bounds, false);
    if (frame.empty() || !sameWindow()) return unavailable("画面采集失败或窗口已变化");
    const auto lines = ocr.recognize(frame);
    const auto expected = qqContactLookupKey(name);
    const std::string category = u8"联系人";
    const OcrLine* nameLine = nullptr;
    // QQ exposes the category on the exact UIA row but does not always paint it.
    // OCR must independently locate the full name, not infer the category.
    for (const auto& line : lines) {
        if (line.bounds.empty() || !frame.bounds().contains(line.bounds)) continue;
        const auto text = qqContactLookupKey(trim(line.text));
        if (text == expected || text == expected + category) {
            if (nameLine) return unavailable("画面中有重复姓名");
            nameLine = &line;
        }
    }
    if (!nameLine) return unavailable("OCR 未读出完整姓名");
    const auto local = nameLine->bounds.center();
    const PointI point{bounds.x + local.x, bounds.y + local.y};
    const auto receiver = receiverAt(point);
    if (!sameWindow() || !receiver) return unavailable("落点被遮挡或接收窗口已变化");
    const auto unchanged = [&] {
        if (!sameWindow() || receiverAt(point) != receiver) return false;
        const auto current = platform::captureGdi(bounds, false);
        return !current.empty() && current.format() == frame.format() && current.bounds() == frame.bounds() &&
            current.byteSize() == frame.byteSize() && std::memcmp(current.pixels(), frame.pixels(), frame.byteSize()) == 0 &&
            sameWindow() && receiverAt(point) == receiver;
    };
    if (!unchanged()) return unavailable("点击前画面已变化");
    if (!sendDesktopClick(ctx, POINT{point.x, point.y}, receiver, false, 1, root, unchanged))
        return fail("联系人画面或输入状态已变化；请重新观察，不要直接重试。", "desktop_dispatch_failed");
    auto result = makeResult(true, "已按联系人行和本地 OCR 核实落点并派发点击；请核对聊天标题，尚未核实结果。");
    result.dataJson = Json{{"pointer", {{"x", point.x}, {"y", point.y}, {"method", "desktop"}}},
        {"evidence", "qq_contact_uia_ocr"}}.dump();
    return result;
}

// A floating popup of the same application (QQ 综合搜索, Office 任务窗格, browser
// find bar …) can cover the middle of a row. Pressing there sends the click to the
// popup and the app ignores it, which the agent then reads as "the row does not
// react". Return a point inside the element that really hits the app's main window
// whenever the element centre does not.
bool pointInsideMainWindow(const Element& element, PointI* out) {
    if (!out) return false;
    const RectI b = element.screenBounds;
    if (b.w <= 0 || b.h <= 0 || b.empty()) return false;
    const HWND fg = GetForegroundWindow();
    if (!fg) return false;
    DWORD fgPid = 0;
    GetWindowThreadProcessId(fg, &fgPid);
    HWND appMain = nullptr;
    long bestArea = 0;
    for (const auto& w : platform::listWindows()) {
        if (!w.visible || !w.hwnd || w.pid != fgPid) continue;
        const long area = (long)w.bounds.w * (long)w.bounds.h;
        if (area > bestArea) {
            bestArea = area;
            appMain = static_cast<HWND>(w.hwnd);
        }
    }
    if (!appMain) return false;
    const auto hitsMain = [appMain](const PointI& p) {
        const HWND receiver = WindowFromPoint(POINT{p.x, p.y});
        return receiver && static_cast<HWND>(platform::rootWindow(receiver)) == appMain;
    };
    if (hitsMain(PointI(b.x + b.w / 2, b.y + b.h / 2))) return false;  // centre is fine
    const int inset = std::min(6, std::max(1, b.w / 8));
    const PointI candidates[] = {
        PointI(b.x + inset, b.y + b.h / 2),
        PointI(b.right() - inset, b.y + b.h / 2),
        PointI(b.x + b.w / 2, b.y + inset),
    };
    for (const auto& pt : candidates) {
        if (!hitsMain(pt)) continue;
        *out = pt;
        return true;
    }
    return false;
}

// QQ opens its search UI as a separate top-level window titled 「综合搜索」. Clicks
// aimed at rows of the main window land on that popup and QQ ignores them (the row's
// centre is inside the popup), which the agent reads as "the row does not react".
// Closing the popup first makes the main-window row reachable again.
bool closeQqSearchOverlayIfFloating() {
    const HWND fg = GetForegroundWindow();
    if (!fg) return false;
    DWORD pid = 0;
    GetWindowThreadProcessId(fg, &pid);
    if (!pid) return false;
    // The popup may be behind the main window in z-order while still covering the row,
    // so look for it in the window list instead of trusting the foreground title.
    const auto windows = platform::listWindows();
    void* popup = nullptr;
    void* main = nullptr;
    long mainArea = 0;
    for (const auto& w : windows) {
        if (!w.visible || !w.hwnd || w.pid != pid) continue;
        if (w.title.find("综合搜索") != std::string::npos) {
            popup = w.hwnd;
            continue;
        }
        const long area = (long)w.bounds.w * (long)w.bounds.h;
        if (area > mainArea) {
            mainArea = area;
            main = w.hwnd;
        }
    }
    if (!popup || !main) return false;
    platform::activateWindow(popup);
    sleepMs(120);
    platform::keyPressCombo("esc", popup);
    sleepMs(240);
    platform::activateWindow(main);
    sleepMs(120);
    return true;
}

ToolResult doClick(const ToolCall& call, ToolContext& ctx, ClickKind kind) {
    const char* label = kind == ClickKind::Left ? "click" : (kind == ClickKind::Double ? "dclick" : "rclick");
    // Reclaim the target app before grounding: a foreign window that grabbed the
    // foreground would otherwise make every coordinate land in the wrong program.
    if (!ctx.dryRun) restoreTargetForeground(nullptr);
    std::string target = targetOf(call);
    const bool coord = hasCoordArg(call);
    const auto scope = lowerAscii(ToolRegistry::argOf(call, "scope"));
    const bool invokeContact = scope == "qq-contact" && ToolRegistry::argOf(call, "method") == "uia";
    if (call.args.count("method") && !invokeContact)
        return fail("不支持此点击方式。", "invalid_scope");
    if (ctx.desktopWorkflow && looksLikeInstallerOrDownload(target)) return desktopLaunchRefused();
    if (scope == "desktop-shortcut") {
        ctx.windowEvidence.reset();
        if (!ctx.desktopWorkflow || kind != ClickKind::Double || target.empty() ||
            call.args.size() != 2 || !call.args.count("target"))
            return fail("桌面快捷方式范围仅支持按完整名称双击，不接受坐标或排名。", "invalid_scope");
        if (!ctx.vision) return noVision();
        return clickDesktopShortcut(ctx, target);
    }
    if (scope == "taskbar") {
        ctx.windowEvidence.reset();
        if (!ctx.desktopWorkflow || kind != ClickKind::Left || target.empty() ||
            call.args.count("x") || call.args.count("y") || call.args.count("rank"))
            return fail("任务栏范围仅支持桌面模式下按精确名称单次左键点击。", "invalid_scope");
        if (ctx.dryRun) return dryRunResult("taskbar click " + quoteText(target));
        if (!ctx.vision) return noVision();
        return clickTaskbarControl(ctx, target);
    }
    if (scope == "search-app") {
        const auto app = windowsSearchAppName(target);
        const auto role = roleFromName(roleHintArg(call));
        if (!ctx.desktopWorkflow || kind != ClickKind::Left || coord ||
            call.args.size() != 3 || !call.args.count("target") || !call.args.count("role") ||
            app.empty() || looksLikeInstallerOrDownload(app) ||
            (role != Role::ListItem && role != Role::Button))
            return fail("请使用应用查找返回的完整名称及 role；只支持单次左键。", "invalid_scope");
    } else if (scope == "qq-contact") {
        if (!ctx.desktopWorkflow || kind != ClickKind::Left || coord || target.empty() ||
            call.args.size() != (invokeContact ? 4 : 3) || !call.args.count("target") || !call.args.count("role") ||
            roleFromName(roleHintArg(call)) != Role::ListItem)
            return fail("请使用联系人查找返回的完整名称及 listitem 角色。", "invalid_scope");
    } else if (!scope.empty()) {
        return fail("未知的点击范围。", "invalid_scope");
    }
    if (ctx.desktopWorkflow && (call.args.count("x") || call.args.count("y")) &&
        (kind != ClickKind::Left || (ctx.windowEvidence && ctx.windowEvidence->foregroundOnly))) {
        return desktopGesture(call, ctx, kind == ClickKind::Right ? DesktopGesture::Right :
                                          kind == ClickKind::Double ? DesktopGesture::Double : DesktopGesture::Left);
    }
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
    if (ctx.desktopWorkflow && coord)
        return fail("桌面坐标点击需要当前窗口的视觉证据；也可用 target 指定可见控件。", "window_evidence_required");
    // Background mode forbids *unverified coordinate* input, not gestures: a double or
    // right click on a named control is dispatched through the same verified path as a
    // single click, so only bare coordinates stay refused here.
    if (ctx.backgroundMode && coord)
        return fail("后台模式不支持坐标点击；请用 target 指定控件（可加 count=2 双击或 button=right）。未发送鼠标输入。",
                    "background_unsupported");
    // A same-app floating search popup hides the row we are about to click: close it
    // first instead of pressing into the popup and reporting "no change".
    bool closedFloatingPopup = false;
    if (!coord && ctx.vision) closedFloatingPopup = closeQqSearchOverlayIfFloating();
    if (!ctx.vision) return noVision();

    ActionResult ar;
    GroundResult gr;
    int rank = ToolRegistry::intArgOf(call, "rank", 0);
    if (coord && target.empty()) {
        PointI pt(ToolRegistry::intArgOf(call, "x", 0), ToolRegistry::intArgOf(call, "y", 0));
        if (kind == ClickKind::Right)
            return fail("该模式不支持坐标右击；请使用控件名称，或切换桌面鼠标模式。未发送输入。",
                        "invalid_scope");
        ar = ctx.vision->clickPoint(pt, kind == ClickKind::Double ? 2 : 1);
    } else {
        const bool wantInput = false;
        const auto active = ctx.desktopWorkflow ? platform::foregroundWindow() : platform::WindowInfo{};
        const HWND foreground = static_cast<HWND>(active.hwnd);
        if (scope == "search-app" && (!foreground || !isSystemSearch(active)))
            return fail("Windows 搜索已不在前台；未点击。", "desktop_search_scope");
        if (scope == "qq-contact" && (!foreground || toLower(active.processName) != "qq.exe"))
            return fail("QQ 已不在前台；未点击。", "desktop_search_scope");
        if (ctx.desktopWorkflow && rank != 0)
            return fail("桌面点击不能按模糊排序选择；请指定唯一的完整控件名称。", "desktop_rank_not_allowed");
        gr = resolveTarget(ctx, target, 8, wantInput, roleHintArg(call),
                           ctx.desktopWorkflow ? regionFromCall(call, false) : RectI(), ctx.desktopWorkflow,
                           scope == "qq-contact");
        if (ctx.desktopWorkflow && !gr.found)
            return fail("未找到唯一的精确名称控件；未点击。请重新观察、限定控件类型或询问用户。",
                        gr.candidates.empty() ? "not_found" : "desktop_target_ambiguous");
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
        if (ctx.desktopWorkflow) {
            if (looksLikeInstallerOrDownload(best->element.text)) return desktopLaunchRefused();
            DWORD pid = 0;
            if (!foreground || GetForegroundWindow() != foreground ||
                !GetWindowThreadProcessId(foreground, &pid) || pid == 0)
                return fail("定位后前台窗口已变化；未点击。", "desktop_window_changed");
            auto& uia = ctx.vision->uia();
            const int id = best->element.id;
            if (invokeContact) {
                if (best->element.source != ElementSource::Uia || best->element.text != target ||
                    qqContactName(best->element.text, best->element.className).empty())
                    return fail("未能重新核实完整联系人名称和类型；未调用。", "desktop_target_unverified");
                if (!uia.invokeScopedListItem(id, foreground, pid, best->element.text, best->element.className, [&] {
                    return desktopInputAvailable() && !platform::InputGuard::dryRun() &&
                        !platform::InputGuard::emergencyStop() &&
                        (!ctx.runtime || (!ctx.runtime->cancelRequested() && !ctx.runtime->stopRequested()));
                })) return fail("联系人无障碍调用未获确认；先观察聊天标题，不要直接重试。", "desktop_invoke_unconfirmed");
                auto result = makeResult(true, "已请求 QQ 打开此联系人（UIA，无鼠标输入）；请核对聊天标题，尚未核实结果。");
                result.dataJson = Json{{"method", "uia"}, {"dispatched", true}}.dump();
                return result;
            }
            const auto verify = [&](PointI point) {
                return GetForegroundWindow() == foreground
                    ? uia.classifyPoint(id, point, foreground, pid) : UiaPointMatch::Mismatch;
            };
            bool unavailable = false;
            bool mismatch = false;
            bool covered = false;
            bool dispatched = false;
            std::vector<PointI> points = best->element.source == ElementSource::Uia
                ? uia.candidatePoints(id) : std::vector<PointI>{};
            // A popup of the same app (QQ's 综合搜索 overlay, a flyout, a tooltip) can cover
            // the middle of the row we want, so the click lands on the overlay instead of the
            // control and the app "ignores" it. Offer points along the row as alternatives.
            {
                const RectI& b = best->element.screenBounds;
                if (b.w > 0 && b.h > 0) {
                    const int inset = std::min(6, std::max(1, b.w / 8));
                    points.push_back(PointI(b.x + inset, b.y + b.h / 2));
                    points.push_back(PointI(b.x + b.w / 2, b.y + b.h / 2));
                    points.push_back(PointI(b.right() - inset, b.y + b.h / 2));
                }
            }
            for (const auto& point : points) {
                if (!best->element.screenBounds.contains(point)) continue;
                const auto match = verify(point);
                unavailable |= match == UiaPointMatch::Unavailable;
                mismatch |= match == UiaPointMatch::Mismatch;
                if (match != UiaPointMatch::Target && match != UiaPointMatch::Descendant) continue;
                const POINT pt{point.x, point.y};
                const HWND receiver = WindowFromPoint(pt);
                // Clicking a point that belongs to another top-level window would deliver the
                // press to that window (the overlay), so try the next candidate point instead.
                if (foreground && static_cast<HWND>(platform::rootWindow(receiver)) != foreground) {
                    covered = true;
                    continue;
                }
                if (!sendDesktopClick(ctx, pt, receiver, kind == ClickKind::Right,
                                      kind == ClickKind::Double ? 2 : 1, foreground, [&] {
                    const auto hit = verify(point);
                    return hit == UiaPointMatch::Target || hit == UiaPointMatch::Descendant;
                }))
                    return fail("移动后未能继续核对落点，或真实输入未完整派发；请重新观察，不要直接重试。",
                                "desktop_dispatch_failed");
                ar.action.screenPoint = point;
                dispatched = true;
                break;
            }
            if (!dispatched) {
                if (GetForegroundWindow() != foreground)
                    return fail("定位期间前台窗口已变化；未点击。", "desktop_window_changed");
                if (scope == "qq-contact" && best->element.text == target)
                    return clickVisibleQqContact(ctx, best->element, active);
                if (covered && !mismatch)
                    return fail("目标落点被另一个窗口遮挡（常见于同应用的弹出层/浮层）；未点击。先 <key text=\"esc\"/> 关闭浮层或 <activate title=\"…\"/> 后再试。",
                                "desktop_point_covered");
                return fail(unavailable || !mismatch
                    ? "控件没有可验证的落点，或无障碍提供程序未能核对控件身份；未点击。"
                    : "落点命中无关控件或被遮挡；未点击。", "desktop_point_unverified");
            }
            ar.ok = true;
            ar.action.kind = ActionRecord::Click;
            ar.action.region = best->element.screenBounds;
            ar.observation = "真实鼠标输入已派发，尚未核实应用结果。";
        } else if (ctx.backgroundMode) {
            // An OCR/CV match has no control identity. Never dispatch an unscoped
            // coordinate click when UIA cannot invoke the observed control.
            // QQ renders its search results in a popup that silently swallows clicks
            // aimed at the main-window rows. A stray Esc is harmless here and puts the
            // click back on the chat list, which is the row we actually want.
            if (best->element.role == Role::ListItem || best->element.role == Role::Text) {
                if (lowerAscii(platform::foregroundWindow().processName) == "qq.exe") {
                    platform::keyPressCombo("esc");
                    sleepMs(260);
                }
            }
            const bool ok = elementInSnapshot && best->element.source == ElementSource::Uia &&
                            (best->element.caps & CapInvoke) && ctx.vision->uia().ready() &&
                            ctx.vision->uia().invoke(best->element.id);
            ar.ok = ok;
            if (ok) {
                ar.observation = "后台模式 UIA Invoke 已派发，请重新观察确认结果。";
            } else {
                // Electron/Chromium surfaces expose plenty of clickable rows without an
                // Invoke pattern. Refusing outright made QQ search results unclickable,
                // so fall back to a real click inside the element's own rectangle (the
                // engine re-grounds the id and verifies the point before pressing).
                ActionResult fallback;
                PointI preferred;
                const bool havePreferred = pointInsideMainWindow(best->element, &preferred);
                // A click only reaches the intended control when its window owns the
                // point AND is in front: otherwise the press lands on whatever covers it
                // and the whole action reads as "no change".
                if (elementInSnapshot) {
                    const RectI& rb = best->element.screenBounds;
                    const PointI probe = havePreferred ? preferred
                                                       : PointI(rb.x + rb.w / 2, rb.y + rb.h / 2);
                    POINT pt{probe.x, probe.y};
                    HWND owner = WindowFromPoint(pt);
                    if (owner) owner = static_cast<HWND>(platform::rootWindow(owner));
                    if (owner && owner != GetForegroundWindow()) {
                        platform::activateWindow(owner);
                        sleepMs(180);
                    }
                }
                // An open context menu / file-send panel owns the screen area: a click
                // aimed at a list row silently lands on the menu instead. Close it first.
                if (elementInSnapshot && !ss.snapshot.elements.empty()) {
                    const RectI& rb = best->element.screenBounds;
                    const PointI probe = havePreferred ? preferred
                                                       : PointI(rb.x + rb.w / 2, rb.y + rb.h / 2);
                    bool menuCovers = false;
                    for (const auto& other : ss.snapshot.elements) {
                        if (other.role != Role::Menu && other.role != Role::MenuItem) continue;
                        if (other.id == best->element.id || other.screenBounds.empty()) continue;
                        const RectI& mb = other.screenBounds;
                        if (probe.x < mb.x || probe.x >= mb.right() || probe.y < mb.y ||
                            probe.y >= mb.bottom()) continue;
                        menuCovers = true;
                        break;
                    }
                    if (menuCovers) {
                        platform::keyPressCombo("esc");
                        sleepMs(260);
                    }
                }
                // The point must belong to the window we are perceiving. Accessibility
                // reads through occlusion, but a real press goes to whatever is on top:
                // without this check clicks and keystrokes land in another application.
                bool owned = true;
                {
                    const auto fgNow = platform::foregroundWindow();
                    if (fgNow.hwnd) {
                        const PointI pt = havePreferred ? preferred
                                                        : best->element.screenBounds.center();
                        POINT cp{pt.x, pt.y};
                        HWND hit = WindowFromPoint(cp);
                        HWND hitRoot = hit ? static_cast<HWND>(platform::rootWindow(hit)) : nullptr;
                        if (!hitRoot || hitRoot != fgNow.hwnd) {
                            platform::activateWindow(fgNow.hwnd);
                            sleepMs(220);
                            hit = WindowFromPoint(cp);
                            hitRoot = hit ? static_cast<HWND>(platform::rootWindow(hit)) : nullptr;
                            owned = hitRoot && hitRoot == fgNow.hwnd;
                        }
                        if (!owned) {
                            std::ostringstream cov;
                            cov << "落点 (" << pt.x << "," << pt.y << ") 属于另一个窗口（被其它应用/窗口遮挡），"
                                << "已放弃点击，避免误操作别的程序。请先 <activate title=\""
                                << shortText(fgNow.title.empty() ? fgNow.processName : fgNow.title, 30)
                                << "\"/> 把它提到最前，或 <see/> 重新确认落点。";
                            return makeResult(false, cov.str(), "desktop_point_covered");
                        }
                    }
                }
                if (elementInSnapshot && kind == ClickKind::Left && best->element.screenBounds.w > 0 &&
                    best->element.screenBounds.h > 0 &&
                    !best->element.screenBounds.empty())
                    fallback = ctx.vision->clickElement(ss.snapshot, best->element.id,
                                                        havePreferred ? &preferred : nullptr);
                if (fallback.ok) {
                    ar = fallback;
                    ar.observation = "UIA Invoke 不可用，已改用核对落点的真实鼠标点击 (" +
                        std::to_string(fallback.action.screenPoint.x) + "," +
                        std::to_string(fallback.action.screenPoint.y) +
                        ")；请重新观察确认结果。";
                } else {
                // A dead end that does not say what to do instead burns steps: the model
                // retried this click three times in the live trial before giving up.
                const Element& el = best->element;
                const std::string name = shortText(el.text.empty() ? el.value : el.text, 24);
                std::string obs = "后台模式无法点击 \"" + name + "\"（" + roleName(el.role) + "，";
                if (el.textInput())
                    obs += "这个控件可以直接填值）：用 <type target=\"" + name +
                           "\" text=\"...\"/> 就能输入，不需要先点击。";
                else if (!el.clickable())
                    obs += "它不是可点击控件）：改选同一区域里真正可点击的目标，或 <see window=\"...\"/> 重新观察。";
                else
                    obs += "无障碍提供程序未能调用它）：<see/> 重新观察后再试，或改用允许鼠标输入的会话。";
                    ar.observation = obs;
                    ar.error = "background_failed";
                }
            }
            ar.action.kind = ActionRecord::Click;
            ar.action.elementId = best->element.id;
            ar.action.region = best->element.screenBounds;
            ar.action.screenPoint = best->element.screenBounds.center();
            ar.action.startedMs = nowMs();
            ar.action.durationMs = nowMs() - ar.action.startedMs;
        } else if (elementInSnapshot && kind == ClickKind::Left) {
            PointI preferred;
            const bool havePreferred = pointInsideMainWindow(best->element, &preferred);
            ar = ctx.vision->clickElement(ss.snapshot, best->element.id,
                                          havePreferred ? &preferred : nullptr);
            if (havePreferred && ar.ok)
                ar.observation = "已改用未被浮层遮挡的落点 (" + std::to_string(preferred.x) + "," +
                    std::to_string(preferred.y) + ")；请重新观察确认结果。";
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
        if (closedFloatingPopup) os << " （已先按 Esc 关闭同应用搜索浮层，落点回到主窗口）";
        // Remember what the agent just opened by name: before typing into a window the
        // editor must still show this name, otherwise we would write into the wrong
        // conversation/document (unrecoverable once sent).
        // Only opening a conversation/document arms this guard. Clicking a dialog button
        // (save/confirm/cancel) or a checkbox must not make the button caption the name the
        // window is required to show, or every following <type> is refused.
        const Candidate* intentCand = gr.candidates.empty() ? nullptr : pickCandidate(gr, rank);
        const Role intentRole = intentCand ? intentCand->element.role : Role::Unknown;
        const bool opensTarget = intentRole == Role::ListItem || intentRole == Role::TreeItem ||
                                 intentRole == Role::Cell || intentRole == Role::Text ||
                                 intentRole == Role::Heading;
        if (opensTarget && !ss.groundQuery.empty() && ss.groundQuery.size() >= 2 && ss.groundQuery[0] != '#')
            ss.intentTarget = squashForMatch(ss.groundQuery);
        else
            ss.intentTarget.clear();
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
            {"y", ar.action.screenPoint.y}, {"method", !ctx.desktopWorkflow && ctx.backgroundMode ? "uia" : "desktop"}}}}.dump();
    }
    return r;
}

ToolResult toolClick(const ToolCall& call, ToolContext& ctx) { return doClick(call, ctx, ClickKind::Left); }
ToolResult toolDoubleClick(const ToolCall& call, ToolContext& ctx) { return doClick(call, ctx, ClickKind::Double); }
ToolResult toolRightClick(const ToolCall& call, ToolContext& ctx) { return doClick(call, ctx, ClickKind::Right); }

// ------------------------------------------------------------------ builtin: type / key / scroll / hover
platform::WindowInfo desktopKeyboardWindow(const ToolCall& call) {
    const auto expected = ToolRegistry::argOf(call, "window");
    if (expected.empty()) return {};
    const auto foreground = platform::foregroundWindow();
    const auto& label = foreground.title.empty() ? foreground.className : foreground.title;
    if (!foreground.hwnd || !foreground.visible || foreground.minimized || expected != label) return {};
    return foreground;
}

ToolResult desktopKeyboardFocusError() {
    return fail("键盘操作需要 window 与当前前台窗口一致；请先 <see/> 核对前台和焦点。未发送输入。",
                "desktop_keyboard_scope");
}

ToolResult toolType(const ToolCall& call, ToolContext& ctx) {
    std::string target = targetOf(call);
    std::string text = ToolRegistry::argOf(call, "text");
    if (text.empty()) text = call.body;
    if (text.empty()) return fail("type 需要 text 参数，例如 <type target=\"搜索框\" text=\"paperclip\"/>");
    // Models write "line1\nline2" in an attribute. The parser keeps the literal
    // backslash sequence, so a naive implementation types the characters '\' and 'n'.
    // Honour the escape — but never touch Windows paths like C:\new or \\server\file.
    const bool looksLikePath = text.size() > 2 &&
        ((text[1] == ':' && (text[2] == '\\' || text[2] == '/') &&
          ((text[0] >= 'A' && text[0] <= 'Z') || (text[0] >= 'a' && text[0] <= 'z'))) ||
         (text[0] == '\\' && text[1] == '\\'));
    if (!looksLikePath && text.find('\\') != std::string::npos) {
        std::string unescaped;
        unescaped.reserve(text.size());
        bool changed = false;
        for (size_t i = 0; i < text.size(); ++i) {
            if (text[i] == '\\' && i + 1 < text.size()) {
                const char next = text[i + 1];
                if (next == 'n') { unescaped += '\n'; ++i; changed = true; continue; }
                if (next == 't') { unescaped += '\t'; ++i; changed = true; continue; }
                if (next == 'r') { unescaped += '\r'; ++i; changed = true; continue; }
            }
            unescaped += text[i];
        }
        if (changed) text = unescaped;
    }
    if (target == text) target.clear();  // targetOf() falls back to text
    const bool clearFirst = ToolRegistry::boolArgOf(call, "clear", !ctx.desktopWorkflow);
    if (ctx.desktopWorkflow) {
        if (!target.empty() || clearFirst)
            return fail("桌面模式请先真实点击输入框聚焦，再用 <type window=\"...\" text=\"...\"/>；不会代为切换焦点或清空。",
                        "desktop_keyboard_target");
        if (ctx.dryRun) return dryRunResult("type scoped (" + std::to_string(utf8Length(text)) + " chars)");
        const auto fg = desktopKeyboardWindow(call);
        if (!fg.hwnd) return desktopKeyboardFocusError();
        if (!platform::typeUnicode(text, 8, fg.hwnd))
            return fail("焦点变化或系统拒绝输入；可能只送达部分字符，请观察后再继续。", "desktop_keyboard_dispatch");
        return makeResult(true, "已向前台窗口 " + quoteText(fg.title.empty() ? fg.className : fg.title) +
                          " 派发 " + std::to_string(utf8Length(text)) + " 个字符；请观察确认。");
    }
    if (ctx.dryRun)
        return dryRunResult("type " + (target.empty() ? std::string("焦点元素") : quoteText(target)) +
                            " text=" + quoteText(shortText(text, 60)) + (clearFirst ? " (先清空)" : ""));
    if (!ctx.vision) return noVision();
    // Wrong-target guard: writing into the wrong chat/document cannot be undone, so
    // refuse to type while the window no longer shows the name the agent just opened.
    if (!ToolRegistry::boolArgOf(call, "force", false)) {
        ToolSession& guard = session();
        if (!guard.intentTarget.empty()) {
            const Snapshot& snapNow =
                guard.snapshot.elements.empty() ? ctx.vision->lastSnapshot() : guard.snapshot;
            const std::string needle = squashForMatch(guard.intentTarget);
            bool showsIntent = needle.empty();
            for (const auto& e : snapNow.elements) {
                if (e.text.empty()) continue;
                if (squashForMatch(e.text).find(needle) != std::string::npos) {
                    showsIntent = true;
                    break;
                }
            }
            if (!showsIntent)
                return fail("当前窗口没有显示 \"" + guard.intentTarget +
                                "\"（可能是别的会话或文档），为防止写错对象，没有输入任何字符。"
                                "请先 <see/> 核对标题，或重新 <find>/<click> 打开正确目标；确认无误可加 force=\"true\"。",
                            "wrong_target_guard");
        }
    }

    // Multi-line or rich text is far more reliable through the clipboard than through per
    // codepoint keystrokes: one paste keeps every newline/tab intact and is atomic. The old
    // clipboard content is restored afterwards.
    if (ToolRegistry::boolArgOf(call, "paste", false) && !ctx.dryRun) {
        // Ctrl+V is delivered to whatever owns focus, so the same ownership rule as typing
        // applies: bring the target window front (or refuse) before touching the keyboard.
        // Without this the text lands in an unrelated window (observed: the Windows search
        // box swallowed a two-line paste meant for Notepad).
        int wantPid = 0;
        if (!target.empty()) {
            const Snapshot& snapPaste =
                session().snapshot.elements.empty() ? ctx.vision->lastSnapshot() : session().snapshot;
            for (const auto& e : snapPaste.elements) {
                if (e.pid <= 0) continue;
                const bool nameHit = (!e.text.empty() && e.text.find(target) != std::string::npos) ||
                                     (!e.value.empty() && e.value.find(target) != std::string::npos);
                if (!nameHit) continue;
                if (!e.textInput() && !e.focused) continue;
                wantPid = e.pid;
                break;
            }
        }
        const auto fgPaste = platform::foregroundWindow();
        if (wantPid > 0 && static_cast<int>(fgPaste.pid) != wantPid) {
            const platform::WindowInfo* targetWin = nullptr;
            for (const auto& w : platform::listWindows()) {
                if (!w.visible || static_cast<int>(w.pid) != wantPid) continue;
                if (!targetWin || (long)w.bounds.w * (long)w.bounds.h >
                                      (long)targetWin->bounds.w * (long)targetWin->bounds.h)
                    targetWin = &w;
            }
            if (targetWin) {
                platform::activateWindow(targetWin->hwnd);
                sleepMs(240);
            }
            const auto fgAfter = platform::foregroundWindow();
            if (static_cast<int>(fgAfter.pid) != wantPid)
                return fail("目标输入框所在窗口不在前台（前台是 " +
                                (fgAfter.processName.empty() ? std::string("别的程序") : fgAfter.processName) +
                                "），为安全起见没有粘贴任何内容。请先 <activate title=\"…\"/> 把目标窗口提到最前。",
                            "target_window_not_foreground");
        }
        const std::string saved = platform::getClipboardText();
        if (!platform::setClipboardText(text))
            return fail("把文本放进剪贴板失败，没有输入任何内容。", "paste_failed");
        sleepMs(120);
        platform::keyPressCombo("ctrl+v");
        sleepMs(320);
        if (!saved.empty()) platform::setClipboardText(saved);
        ToolSession& ps = session();
        ps.lastAction.ok = true;
        ps.lastAction.observation = "已用剪贴板粘贴 " + std::to_string(utf8Length(text)) + " 个字符";
        ps.lastActionName = "type";
        ps.hasAction = true;
        return makeResult(true, "已用剪贴板粘贴 " + std::to_string(utf8Length(text)) +
                                    " 个字符（换行/制表符原样保留）；请 <read>/<verify> 核对内容。");
    }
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
    // A search box often opens a separate dropdown/popup window that then owns the
    // foreground and covers the results list; every later click lands in the popup
    // instead of on a result row. Typing is done, so dismiss it: the filtered list
    // stays in the main window where the rows can be clicked.
    bool dismissedSearchPopup = false;
    if (ar.ok && !ctx.dryRun && !target.empty()) {
        bool searchBox = false;
        const auto& snapNow = ss.snapshot.elements.empty() ? ctx.vision->lastSnapshot() : ss.snapshot;
        for (const auto& e : snapNow.elements) {
            if (!e.textInput()) continue;
            const auto label = lowerAscii(e.text);
            if (label == "search" || label.find("搜索") != std::string::npos) { searchBox = true; break; }
        }
        if (searchBox) {
            const auto fgNow = platform::foregroundWindow();
            long mainArea = 0;
            const platform::WindowInfo* mainWin = nullptr;
            for (const auto& w : platform::listWindows()) {
                if (!w.visible || w.pid != fgNow.pid || w.hwnd == fgNow.hwnd) continue;
                const long area = (long)w.bounds.w * (long)w.bounds.h;
                if (area > mainArea) { mainArea = area; mainWin = &w; }
            }
            const long fgArea = (long)fgNow.bounds.w * (long)fgNow.bounds.h;
            // A dialog ("另存为", a confirm prompt) also has its own search box in the
            // navigation pane; pressing Esc there cancels the whole dialog (a file the user
            // just named is lost), so only plain popups of a real app window get dismissed.
            const bool dialogForeground = fgNow.hwnd && platform::windowHasOwner(fgNow.hwnd);
            if (fgNow.hwnd && !dialogForeground && mainWin && fgArea > 0 && fgArea * 2 < mainArea) {
                platform::keyPressCombo("esc");
                sleepMs(220);
                dismissedSearchPopup = true;
            }
        }
    }

    std::ostringstream os;
    if (ar.ok) {
        os << "已在 " << (target.empty() ? std::string("焦点元素") : quoteText(target)) << " 输入 "
           << utf8Length(text) << " 个字符";
        if (!ar.observation.empty() && ar.observation.find("已") == std::string::npos)
            os << " | " << shortText(ar.observation, 120);
        os << verifySuffix(ar);
        if (dismissedSearchPopup)
            os << " （已按 Esc 关闭搜索浮层：结果仍在主窗口列表里，直接点列表行即可）";
        if (platform::windowHasOwner(platform::foregroundWindow().hwnd))
            os << "（当前前台是对话框：UIA 写入后界面可能不重绘，按对话框的按钮（如「保存」）确认即可，不要按 Esc 取消）";
        if (ar.observation.find("已通过 UIA") != std::string::npos)
            os << "（UIA 已写入输入框，界面像素未重绘属正常，不要重复输入）";
    } else {
        os << "输入失败: " << (ar.error.empty() ? "目标不可编辑或未找到" : ar.error);
        if (!ar.observation.empty()) os << " | " << shortText(ar.observation, 160);
        GroundResult gr = resolveTarget(ctx, target, 6, true, "edit");
        os << "\n可编辑候选:\n" << candidatesBlock(gr, 6);
        os << "建议: 先用 <find input=\"true\" query=\"" << target << "\"/> 确认输入框，或先 <click> 聚焦后再 <type text=\"...\"/>。";
    }
    return makeResult(ar.ok, os.str(), ar.ok ? "" : "type_failed");
}

// ------------------------------------------------------------------ builtin: chat send
// One deterministic messenger send: front the app, focus its search box, type the chat
// name, Enter to open it, verify the conversation title, write into the composer, Enter,
// then verify the text really landed in the transcript. It lives in ONE tool because a
// model round-trip per step is exactly what made this flow fragile: every step below is
// verified here and the sequence aborts with an actionable message instead of wandering.
// Start-menu / search flyouts own the foreground and refuse to give it back, which makes
// every "bring the app to the front" attempt fail. Esc closes them.
bool dismissShellOverlay() {
    const auto fg = platform::foregroundWindow();
    const auto proc = lowerAscii(fg.processName);
    if (proc != "shellexperiencehost.exe" && proc != "startmenuexperiencehost.exe" &&
        proc != "searchhost.exe" && proc != "textinputhost.exe") return false;
    platform::keyPressCombo("esc");
    sleepMs(300);
    return true;
}

ToolResult toolChatSend(const ToolCall& call, ToolContext& ctx) {
    if (!ctx.vision) return noVision();
    const std::string chat = trim(ToolRegistry::argOf(call, "target"));
    std::string text = ToolRegistry::argOf(call, "text");
    if (trim(text).empty()) text = trim(call.body);
    const std::string app = lowerAscii(trim(ToolRegistry::argOf(call, "app")));
    const std::string wantProc = app.empty() ? std::string("qq.exe") : app;
    if (chat.empty() || text.empty())
        return fail("chat_send 需要 target=\"会话或联系人名\" 和 text=\"消息内容\"，例如 "
                    "<chat_send target=\"文件传输助手\" text=\"你好\"/>。", "invalid_args");
    if (ctx.dryRun)
        return dryRunResult("chat_send " + quoteText(chat) + " text=" + quoteText(shortText(text, 40)));

    std::ostringstream trace;
    int stepNo = 0;
    auto step = [&](const std::string& what) { trace << "  " << ++stepNo << ") " << what << "\n"; };
    const auto showsChat = [&](const Snapshot& snap) {
        const auto needle = lowerAscii(chat);
        for (const auto& e : snap.elements) {
            if (e.textInput() || e.text.empty()) continue;
            if (lowerAscii(e.text).find(needle) != std::string::npos) return true;
        }
        return false;
    };
    // Keep only ASCII alphanumerics and non-ASCII bytes (CJK), dropping spaces, dashes and
    // any other separator so a rendered bubble compares equal to the requested text even when
    // the UI splits or re-spaces it.
    const auto squash = [](const std::string& s) {
        std::string out;
        for (unsigned char c : s) {
            if (c >= 0x80) { out.push_back((char)c); continue; }
            if ((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'))
                out.push_back((char)c);
        }
        return out;
    };
    const auto showsMessage = [&](const Snapshot& snap) {
        const auto probe = utf8Truncate(trim(text), 10);
        if (probe.empty()) return false;
        const auto needle = squash(lowerAscii(probe));
        if (needle.empty()) return false;
        // A long message can render as several text nodes (one per wrapping/cluster), so the
        // whole pane is searched as one haystack as well as each node on its own.
        std::string haystack;
        for (const auto& e : snap.elements) {
            if (e.textInput() || e.text.empty()) continue;
            const std::string one = squash(lowerAscii(e.text));
            if (one.find(needle) != std::string::npos) return true;
            haystack += one;
        }
        return haystack.find(needle) != std::string::npos;
    };

    RectI appRect{};
    // Shared tail: the chat is already open — focus its composer, write, send, verify.
    // Electron chat inputs (QQ) expose no UIA edit, so when no textInput() element exists we
    // click the composer band at the bottom of the pane and type with real keystrokes.
    const auto sendInOpenChat = [&]() -> ToolResult {
        auto fgNow = platform::foregroundWindow();
        Snapshot snap = ctx.vision->perceive();
        // Nearest text input in the lower right part of the window (same rule as the search flow).
        const Element* composer = nullptr;
        long composerArea = 0;
        for (const auto& e : snap.elements) {
            if (!e.textInput() || e.screenBounds.empty()) continue;
            if (!fgNow.bounds.contains(e.screenBounds.center())) continue;
            if (e.screenBounds.y + e.screenBounds.h / 2 < fgNow.bounds.y + fgNow.bounds.h / 2) continue;
            if (e.screenBounds.x < fgNow.bounds.x + fgNow.bounds.w / 2) continue;
            const long area = (long)e.screenBounds.w * (long)e.screenBounds.h;
            if (area < composerArea) continue;
            composerArea = area;
            composer = &e;
        }
        if (composer) {
            const ActionResult focus = ctx.vision->clickElement(snap, composer->id);
            if (focus.ok) sleepMs(220);
            else step("点输入框未成功（" + shortText(focus.error, 40) + "），按已有焦点继续");
        } else {
            const int cx = appRect.x + appRect.w * 72 / 100;
            const int cy = appRect.y + appRect.h - 46;
            platform::mouseClickSmooth(cx, cy);
            sleepMs(260);
            step("输入框不在无障碍树里（Electron），已点击输入区 " + std::to_string(cx) + "," + std::to_string(cy));
        }
        fgNow = platform::foregroundWindow();
        if (!platform::typeUnicode(text, 8, fgNow.hwnd))
            return fail("写消息失败：键盘输入没有送进 " + quoteText(chat) + " 的输入框。", "type_failed");
        sleepMs(320);
        platform::keyPressCombo("enter");
        // The bubble renders a beat after the key press and Electron exposes its text
        // slightly later again, so poll instead of judging one snapshot.
        bool appeared = false;
        Snapshot posted{};
        for (int attempt = 0; attempt < 12 && !appeared; ++attempt) {
            sleepMs(attempt == 0 ? 350 : 500);
            posted = ctx.vision->perceive();
            appeared = showsMessage(posted);
        }
        if (!appeared) {
            PC_LOGI("agent", "[chat_send] verify miss needle=%s elements=%zu texts=%s",
                    squash(lowerAscii(utf8Truncate(trim(text), 10))).c_str(), posted.elements.size(),
                    [&] {
                        std::string joined;
                        for (const auto& e : posted.elements) {
                            if (e.text.empty() || e.textInput()) continue;
                            if (joined.size() > 600) break;
                            joined += "|" + shortText(e.text, 40);
                        }
                        return joined;
                    }().c_str());
            std::ostringstream os;
            os << "已在 " << quoteText(chat) << " 里输入并回车，但没在会话/列表里看到这条消息，可能没发出去。\n"
               << trace.str()
               << "  建议: <see/> 确认输入框是否为空、消息是否在会话末尾；必要时手工回车一次。";
            return makeResult(false, os.str(), "send_unverified");
        }
        step("消息已出现在会话/列表里");
        std::ostringstream os;
        os << "已把 " << quoteText(shortText(text, 40)) << " 发送到 " << quoteText(chat)
           << "，并在会话里核实到这条消息。\n"
           << trace.str();
        return makeResult(true, os.str());
    };

    // 1) Front the app (by process: a tray-hidden window has no title to match).
    auto fg = platform::foregroundWindow();
    auto noteAppRect = [&]() {
        for (const auto& w : platform::listWindows()) {
            if (lowerAscii(w.processName) != wantProc || w.minimized) continue;
            if (appRect.empty() ||
                (long)w.bounds.w * (long)w.bounds.h > (long)appRect.w * (long)appRect.h)
                appRect = w.bounds;
        }
    };
    noteAppRect();
    // The app owns several top-level windows (QQ also spawns an embedded "QQ空间" browser and a
    // mini panel), so the main one is identified by CONTENT: only the message window carries the
    // search box and the 消息/联系人 rail.
    const auto looksLikeMainWindow = [&](const RectI& bounds) {
        Snapshot snap = ctx.vision->perceive();
        bool hasSearch = false;
        bool hasRail = false;
        for (const auto& e : snap.elements) {
            if (!e.screenBounds.empty() && !bounds.contains(e.screenBounds.center())) continue;
            if (e.textInput() && lowerAscii(e.text).find("\u641c\u7d22") != std::string::npos) hasSearch = true;
            if (lowerAscii(e.text).find("\u8054\u7cfb\u4eba") != std::string::npos) hasRail = true;
            if (lowerAscii(e.text) == "\u6d88\u606f") hasRail = true;
            if (hasSearch && hasRail) return true;
        }
        return false;
    };
    if (lowerAscii(fg.processName) != wantProc || !appRect.empty() && !looksLikeMainWindow(appRect)) {
        dismissShellOverlay();
        fg = platform::foregroundWindow();
        // COPY, not pointers: listWindows() returns a temporary and holding &w would dangle.
        std::vector<platform::WindowInfo> candidates;
        for (const auto& w : platform::listWindows()) {
            if (lowerAscii(w.processName) != wantProc) continue;
            candidates.push_back(w);
        }
        if (candidates.empty())
            return fail("没有找到 " + wantProc + " 的窗口；请先启动并登录它，再重试。", "app_not_found");
        // The embedded browser ("QQ(窗口)" = the 空间 page QQ reopens) is useless here and keeps
        // stealing the foreground mid-flow, so close it before choosing the message window.
        bool closedEmbedded = false;
        for (const auto& w : candidates) {
            if (w.title.find("窗口") == std::string::npos) continue;
            PostMessageW(static_cast<HWND>(w.hwnd), WM_CLOSE, 0, 0);
            closedEmbedded = true;
        }
        if (closedEmbedded) {
            sleepMs(600);
            candidates.clear();
            for (const auto& w : platform::listWindows()) {
                if (lowerAscii(w.processName) != wantProc) continue;
                candidates.push_back(w);
            }
            if (candidates.empty())
                return fail("关闭 " + wantProc + " 的内嵌浏览器窗口后没有可用窗口了，请手动打开主窗口再重试。",
                            "app_not_found");
            std::sort(candidates.begin(), candidates.end(),
                      [](const platform::WindowInfo& a, const platform::WindowInfo& b) {
                          return (long)a.bounds.w * (long)a.bounds.h >
                                 (long)b.bounds.w * (long)b.bounds.h;
                      });
            step("已关闭同进程的内嵌浏览器窗口");
        }
        // Bigger windows first: the message window is wider than the mini panel. The embedded
        // browser window is filtered out by content, not by size.
        std::sort(candidates.begin(), candidates.end(),
                  [](const platform::WindowInfo& a, const platform::WindowInfo& b) {
                      return (long)a.bounds.w * (long)a.bounds.h > (long)b.bounds.w * (long)b.bounds.h;
                  });
        bool used = false;
        bool hasFallback = false;
        platform::WindowInfo fallback;
        for (const platform::WindowInfo& cand : candidates) {
            bool activated = false;
            for (int attempt = 0; attempt < 3 && !activated; ++attempt) {
                platform::activateWindow(cand.hwnd);
                sleepMs(300);
                fg = platform::foregroundWindow();
                activated = lowerAscii(fg.processName) == wantProc;
            }
            if (!activated) continue;
            noteAppRect();
            if (lowerAscii(cand.title).find("窗口") != std::string::npos) continue; // embedded browser
            if (looksLikeMainWindow(cand.bounds)) {
                used = true;
                step("前台: " + wantProc + "（主窗口 " + quoteText(shortText(cand.title, 20)) + "）");
                break;
            }
            // An embedded "QQ空间" browser window opened by earlier trials: it is a same-process
            // top-level window without the message UI. Remember the plain window as fallback.
            if (lowerAscii(cand.title).find("窗口") == std::string::npos && !hasFallback) {
                fallback = cand;
                hasFallback = true;
            }
        }
        if (!used && hasFallback) {
            // e.g. the embedded browser is on top: bring the plain QQ window back and continue
            // only if it is the real message window.
            platform::activateWindow(fallback.hwnd);
            sleepMs(320);
            fg = platform::foregroundWindow();
            noteAppRect();
            if (lowerAscii(fg.processName) == wantProc && looksLikeMainWindow(fallback.bounds)) {
                used = true;
                step("前台: " + wantProc + "（已切回主窗口 " +
                     quoteText(shortText(fallback.title, 20)) + "）");
            }
        }
        if (!used) {
            if (lowerAscii(fg.processName) != wantProc)
                return fail("切到前台后最前面的仍是 " +
                            (fg.processName.empty() ? std::string("别的程序") : fg.processName) +
                            "；为安全起见没有继续（避免把消息发到别的窗口）。可以先点一下 " + wantProc +
                            " 窗口，或 <activate process=\"" + wantProc + "\"/> 再重试。",
                            "foreground_refused");
            step("前台: " + wantProc + "（没能确认主窗口，按当前窗口继续）");
        }
    }

    // 2) Open the conversation from the app's own UI. QQ opens a chat on a real click of a
    // row, while its search box only yields keyword suggestions, so the list/nav path comes
    // first. Only named navigation entries are used (消息/联系人) — entries such as 空间/频道
    // launch an embedded browser window and would hijack the whole flow.
    {
        const auto inside = [&](const Element& e) {
            return !appRect.empty() && !e.screenBounds.empty() &&
                   appRect.contains(e.screenBounds.center());
        };
        const auto named = [&](const Snapshot& snap, int minWidth) -> const Element* {
            for (const auto& e : snap.elements) {
                if (e.text.empty() || e.textInput() || e.screenBounds.empty()) continue;
                if (lowerAscii(e.text).find(lowerAscii(chat)) == std::string::npos) continue;
                if (!inside(e)) continue;
                if (e.screenBounds.w < minWidth) continue;
                // The rail (x < appRect.x + 100) also carries same-named 32 px handoff icons;
                // only rows in the list column can open a conversation.
                if (e.screenBounds.x < appRect.x + 100) continue;
                return &e;
            }
            return nullptr;
        };
        // A real chat shows message content in the right pane; QQ never puts the chat name
        // in its window title, so transient pixel changes are not usable as proof.
        const auto chatPaneOpen = [&](const Snapshot& snap) {
            if (appRect.empty()) return false;
            int hits = 0;
            for (const auto& e : snap.elements) {
                if (e.screenBounds.empty() || e.textInput() || e.text.empty()) continue;
                if (e.screenBounds.x < appRect.x + appRect.w / 3) continue;
                if (e.screenBounds.y < appRect.y + appRect.h / 8) continue;
                if (e.role != Role::Text && !e.clickable()) continue;
                if (++hits >= 3) return true;
            }
            return false;
        };
        // Two clicks: the first only selects the row on some shells, the second opens it.
        const auto openNamed = [&](int minWidth) -> bool {
            Snapshot snap = ctx.vision->perceive();
            const Element* target = named(snap, minWidth);
            if (!target) return false;
            const int id = target->id;
            PC_LOGI("agent", "[chat_send] open row id=%d text=%s bounds=%d,%d %dx%d", id,
                    shortText(target->text, 40).c_str(), target->screenBounds.x,
                    target->screenBounds.y, target->screenBounds.w, target->screenBounds.h);
            const PointI rowPoint = target->screenBounds.center();
            if (!platform::InputGuard::dryRun()) {
                // A real double press on the row point; device rows open on the double click
                // (a single click only selects, and a third press can toggle the chat shut).
                platform::mouseClickSmooth(rowPoint.x, rowPoint.y, platform::MouseButton::Left, 2);
            } else if (!ctx.vision->clickElement(snap, id).ok) {
                return false;
            }
            sleepMs(900);
            Snapshot probe = ctx.vision->perceive();
            if (chatPaneOpen(probe)) return true;
            // Re-ground the same name (the id may be renumbered after the first click).
            const Element* again = named(probe, minWidth);
            if (!again) return false;
            if (!ctx.vision->clickElement(probe, again->id).ok) return false;
            sleepMs(900);
            Snapshot probe2 = ctx.vision->perceive();
            return chatPaneOpen(probe2);
        };
        const auto clickNamedEntry = [&](const std::string& entry) -> bool {
            Snapshot snap = ctx.vision->perceive();
            for (const auto& e : snap.elements) {
                if (e.screenBounds.empty() || e.text.empty()) continue;
                if (lowerAscii(e.text).find(lowerAscii(entry)) == std::string::npos) continue;
                if (!inside(e)) continue;
                if (e.screenBounds.x > appRect.x + appRect.w / 4) continue;
                // A rail entry (x < appRect.x+90) is a 32 px icon whose label sits to the
                // right, so press the icon column; a list entry is pressed at its own centre.
                const bool rail = e.screenBounds.w < 48 && e.screenBounds.x < appRect.x + 90;
                const PointI icon = rail ? PointI(e.screenBounds.center().x, e.screenBounds.center().y)
                                         : e.screenBounds.center();
                if (!platform::InputGuard::dryRun()) {
                    // A real press on the rail icon (a UIA invoke on the label only focuses).
                    platform::mouseClickSmooth(icon.x, icon.y);
                    sleepMs(340);
                    platform::mouseClickSmooth(icon.x, icon.y, platform::MouseButton::Left, 2);
                    sleepMs(900);
                    ctx.vision->perceive();
                    step("已点开左侧导航 " + quoteText(entry) + " (" + std::to_string(icon.x) +
                         "," + std::to_string(icon.y) + ")");
                    return true;
                }
                if (!ctx.vision->clickElement(snap, e.id).ok) continue;
                sleepMs(900);
                ctx.vision->perceive();
                step("已点开左侧导航 " + quoteText(entry));
                return true;
            }
            return false;
        };

        if (openNamed(40)) {
            step("已从列表打开 " + quoteText(shortText(chat, 20)) + "（右侧会话区已出现）");
            return sendInOpenChat();
        }
        for (const std::string entry : {std::string("联系人"), std::string("消息")}) {
            if (!clickNamedEntry(entry)) continue;
            if (openNamed(40)) {
                step("已用导航 " + quoteText(entry) + " 打开 " + quoteText(shortText(chat, 20)));
                return sendInOpenChat();
            }
            // Device chats sit one level deeper under a group row such as 我的设备.
            for (const std::string group : {std::string("我的设备"), std::string("设备")}) {
                if (!clickNamedEntry(group)) continue;
                if (openNamed(28)) {
                    step("已用导航 " + quoteText(entry) + " → " + quoteText(group) + " 打开 " +
                         quoteText(shortText(chat, 20)));
                    return sendInOpenChat();
                }
            }
        }
        const auto fgNow2 = platform::foregroundWindow();
        if (fgNow2.hwnd && appRect.contains(PointI(fgNow2.bounds.x, fgNow2.bounds.y)) == false &&
            toLower(fgNow2.processName) != wantProc) {
            // A navigation entry launched an embedded browser; report instead of guessing.
            step("导航点开后前台变成了 " + quoteText(shortText(fgNow2.processName, 20)));
        }
        step("列表和导航里都没打开 " + quoteText(shortText(chat, 20)) + "，改用搜索");
    }

    // 3) The app's search entry.
    // A just-activated window renders its accessibility tree lazily (QQ takes ~1 s from a
    // restored/minimized state), so poll for the search box instead of reading once.
    GroundOptions searchOpts;
    searchOpts.wantTextInput = true;
    GroundResult box;
    const auto forceMessageWindow = [&]() -> bool {
        if (lowerAscii(platform::foregroundWindow().processName) == wantProc &&
            platform::foregroundWindow().title.find("窗口") == std::string::npos)
            return true;
        const platform::WindowInfo* pick = nullptr;
        for (const auto& w : platform::listWindows()) {
            if (lowerAscii(w.processName) != wantProc || w.minimized) continue;
            if (w.title.find("窗口") != std::string::npos) continue;   // embedded browser
            if (!pick || (long)w.bounds.w * (long)w.bounds.h > (long)pick->bounds.w * (long)pick->bounds.h)
                pick = &w;
        }
        if (!pick) return false;
        platform::activateWindow(pick->hwnd);
        sleepMs(320);
        return lowerAscii(platform::foregroundWindow().processName) == wantProc;
    };
    for (int attempt = 0; attempt < 6; ++attempt) {
        sleepMs(attempt == 0 ? 420 : 520);
        if (attempt > 0 && attempt % 2 == 1 && !forceMessageWindow()) continue;
        ctx.vision->perceive();
        box = ctx.vision->find("搜索", searchOpts);
        if (!box.found) box = ctx.vision->find("search", searchOpts);
        if (!box.found) box = ctx.vision->find("Search", searchOpts);
        if (box.found) break;
    }
    if (!box.found)
        return fail("没找到搜索框；先用 <see/> 看看这个应用的搜索入口叫什么，再用它的名字重试。",
                    "search_box_missing");
    const std::string boxName = box.best.element.text;
    ActionResult clicked = ctx.vision->clickElement(ctx.vision->lastSnapshot(), box.best.element.id);
    if (!clicked.ok)
        return fail("点不进搜索框：" + shortText(clicked.observation + " " + clicked.error, 160),
                    "search_click_failed");
    sleepMs(260);
    step("已聚焦搜索框 " + quoteText(shortText(boxName, 20)));

    // 3) Write the chat name into the search box. The UIA ValuePattern is preferred: QQ accepts
    // it and it cannot leak keystrokes into another application that stole the foreground.
    bool nameWritten = false;
    if (ctx.vision->uia().ready() && ctx.vision->uia().setValue(box.best.element.id, chat)) {
        std::string readBack;
        ctx.vision->uia().getValue(box.best.element.id, readBack);
        nameWritten = true;
        step("已用 UIA 写入会话名（回读 " + std::to_string(readBack.size()) + " 字节）");
    }
    if (!nameWritten) {
        ActionResult typedName = ctx.vision->typeText(boxName, chat, true);
        if (!typedName.ok)
            return fail("把会话名写进搜索框失败：" +
                            shortText(typedName.observation + " " + typedName.error, 160),
                        "search_type_failed");
    }
    sleepMs(700);
    // Our own host window (or another app) can steal the foreground while the model turn
    // renders; a click dispatched now would land in the wrong program. Re-assert first.
    for (int attempt = 0; attempt < 2 && lowerAscii(platform::foregroundWindow().processName) != wantProc;
         ++attempt) {
        dismissShellOverlay();
        const platform::WindowInfo* again = nullptr;
        for (const auto& w : platform::listWindows()) {
            if (lowerAscii(w.processName) != wantProc || w.minimized) continue;
            if (!again || (long)w.bounds.w * (long)w.bounds.h >
                              (long)again->bounds.w * (long)again->bounds.h)
                again = &w;
        }
        if (!again) break;
        platform::activateWindow(again->hwnd);
        sleepMs(320);
    }
    if (lowerAscii(platform::foregroundWindow().processName) != wantProc)
        return fail("输入会话名后前台被别的程序抢走（现在是 " +
                        shortText(platform::foregroundWindow().processName.empty()
                                      ? std::string("未知程序")
                                      : platform::foregroundWindow().processName, 24) +
                        "）；为安全起见没有点击任何结果，消息未发送。请关掉抢占前台的窗口后重试。",
                    "foreground_lost");
    noteAppRect();
    GroundOptions rowOpts;
    rowOpts.roleHint = Role::ListItem;
    rowOpts.preferClickable = true;
    rowOpts.maxResults = 14;
    GroundResult row = ctx.vision->find(chat, rowOpts);
    // find() ranks by score; for a chat row what matters is the NAME matching, so pick the
    // first candidate whose text really contains the chat instead of trusting the best.
    const std::string chatLower = lowerAscii(chat);
    const int appPid = (int)platform::foregroundWindow().pid;
    const Candidate* chosenRow = nullptr;
    for (const auto& cand : row.candidates) {
        if (lowerAscii(cand.element.text).find(chatLower) == std::string::npos) continue;
        if (cand.element.textInput()) continue;
        if (appPid > 0 && cand.element.pid > 0 && cand.element.pid != appPid) continue;
        chosenRow = &cand;
        break;
    }
    if (chosenRow) {
        const ActionResult rowClick =
            ctx.vision->clickElement(ctx.vision->lastSnapshot(), chosenRow->element.id);
        sleepMs(950);
        step("已点击搜索结果行 " + quoteText(shortText(chosenRow->element.text, 20)) +
             (rowClick.ok ? "" : "（点击未成功: " + shortText(rowClick.error, 40) + "，继续核对）"));
    } else {
        ctx.vision->keyPress("enter");
        sleepMs(850);
        step("已回车打开首个搜索结果");
    }

    // 4) Verify we really are in that conversation: its title, or a message composer.
    // The composer must sit in the RIGHT half of the app window — the search box found in
    // step 2 also lives in the same window, and accepting it as "the conversation is open"
    // made the tool type into whatever was focused and then report a bogus failure.
    const auto composerOf = [&](const Snapshot& snap, const platform::WindowInfo& win) -> const Element* {
        const Element* found = nullptr;
        long bestArea = -1;
        for (const auto& e : snap.elements) {
            if (!e.textInput() || e.screenBounds.empty()) continue;
            if (win.hwnd && e.screenBounds.y < win.bounds.y + win.bounds.h / 2) continue;
            if (win.hwnd && e.screenBounds.x < win.bounds.x + win.bounds.w / 2) continue;
            if (win.hwnd && e.screenBounds.w < win.bounds.w / 5) continue;
            const long area = (long)e.screenBounds.w * (long)e.screenBounds.h;
            if (area > bestArea) { bestArea = area; found = &e; }
        }
        return found;
    };
    // 3b) The search popup keeps the foreground after the row click, and the opened
    // conversation lives in the app's MAIN window — so close the popup, front the main
    // window, and only then look for the composer. Without this every post-check was done
    // against the popup (no chat title, no composer) and the send was reported unverified.
    const platform::WindowInfo* mainWinNow = nullptr;
    // A "search results" popup is its own top-level window in several apps (QQ ships one
    // titled 综合搜索 that is almost as large as the main window), so size alone cannot
    // tell them apart — match the title.
    const auto isSearchPopup = [](const platform::WindowInfo& w) {
        const auto t = lowerAscii(w.title);
        return t.find("搜索") != std::string::npos || t.find("搜索結果") != std::string::npos ||
               t.find("search") != std::string::npos;
    };
    for (int attempt = 0; attempt < 2; ++attempt) {
        const auto cur = platform::foregroundWindow();
        mainWinNow = nullptr;
        for (const auto& w : platform::listWindows()) {
            if (w.minimized || w.pid == 0 || lowerAscii(w.processName) != wantProc) continue;
            if (w.bounds.w <= 0 || w.bounds.h <= 0) continue;
            if (isSearchPopup(w)) continue;
            if (!mainWinNow || (long)w.bounds.w * (long)w.bounds.h >
                                   (long)mainWinNow->bounds.w * (long)mainWinNow->bounds.h)
                mainWinNow = &w;
        }
        if (!mainWinNow || !cur.hwnd || !isSearchPopup(cur)) break;
        platform::keyPressCombo("esc");
        sleepMs(340);
        platform::activateWindow(const_cast<void*>(mainWinNow->hwnd));
        sleepMs(420);
        if (attempt == 0) step("已按 Esc 关闭搜索浮层并切回主窗口 " + quoteText(shortText(mainWinNow->title, 20)));
        else step("第二次按 Esc 关闭搜索浮层");
    }
    auto fgNow = platform::foregroundWindow();
    Snapshot after = ctx.vision->perceive();
    const bool foregroundIsMain = fgNow.hwnd && !isSearchPopup(fgNow);
    if (!foregroundIsMain) {
        std::ostringstream os;
        os << "搜索结果已展开，但前台仍是弹出层 "
           << quoteText(shortText(fgNow.title, 30)) << "（不是主窗口），为免写错会话没有输入。\n"
           << trace.str()
           << "  建议: 手工按 Esc 关掉搜索浮层后再 <chat_send>，或 <see/> 后直接点会话列表里的目标行。";
        return makeResult(false, os.str(), "popup_still_open");
    }
    // 3c) The popup swallowed the first row click, so with the popup gone the result row is
    // now a plain row in the main window — click it again and give the chat pane time.
    Snapshot after2 = after;
    for (int attempt = 0; attempt < 2 && !composerOf(after2, fgNow); ++attempt) {
        GroundResult rowAgain = ctx.vision->find(chat, rowOpts);
        if (!rowAgain.found) break;
        const Element* targetRow = nullptr;
        for (const auto& cand : rowAgain.candidates) {
            if (lowerAscii(cand.element.text).find(lowerAscii(chat)) == std::string::npos) continue;
            if (cand.element.textInput() || cand.element.screenBounds.empty()) continue;
            targetRow = &cand.element;
            break;
        }
        if (!targetRow) break;
        const ActionResult clicked = ctx.vision->clickElement(after2, targetRow->id);
        sleepMs(attempt == 0 ? 900 : 1200);
        after2 = ctx.vision->perceive();
        fgNow = platform::foregroundWindow();
        if (clicked.ok) step("再次点击会话列表行 " + quoteText(shortText(targetRow->text, 20)));
    }
    bool opened = lowerAscii(fgNow.title).find(lowerAscii(chat)) != std::string::npos;
    if (!opened) opened = composerOf(after2, fgNow) != nullptr && showsChat(after2);
    if (!opened) {
        const Element* composerNow = composerOf(after2, fgNow);
        if (row.found && composerNow) {
            opened = true;  // a clicked result row plus a live composer is good evidence
        }
    }
    if (!opened) {
        std::ostringstream os;
        os << "没能打开会话 " << quoteText(chat) << "（标题里没出现这个名字），未输入任何消息。\n"
           << trace.str()
           << "  当前前台: " << quoteText(shortText(fgNow.title, 40)) << " [" << fgNow.processName << "]\n"
           << "  建议: <see/> 看当前窗口标题与列表；同名结果可能不止一个，用 <find query=\""
           << shortText(chat, 20) << "\"/> 确认后再用 <click>/<type> 手工完成一次。";
        return makeResult(false, os.str(), "chat_not_opened");
    }
    step("会话已打开（标题或输入框已确认）:" + quoteText(shortText(fgNow.title, 30)));

    // 5) The composer: the editable nearest the bottom of the app window.
    fgNow = platform::foregroundWindow();
    after = after2;
    const Element* composer = composerOf(after, fgNow);
    if (!composer)
        return fail("会话已打开，但没找到底部输入框；可用 <see/> 看 [可输入] 元素后手工 <click>/<type>。",
                    "composer_missing");
    ActionResult focusComposer = ctx.vision->clickElement(after, composer->id);
    if (!focusComposer.ok) {
        // Typing still works when the element already owns focus (Electron often keeps it).
        step("点输入框未成功（" + shortText(focusComposer.error, 40) + "），按已有焦点继续");
    } else {
        sleepMs(220);
    }

    // 6) Write the message and send it.
    // Type into the focused composer: the element id is only valid inside this tool, and
    // a real keystroke path is what Electron/Chromium surfaces need anyway.
    ActionResult typedText;
    typedText.ok = platform::typeUnicode(text, 8, fgNow.hwnd);
    typedText.observation = typedText.ok ? "已向会话输入框键入消息" : "键入被拒绝：前台窗口已变化";
    if (!typedText.ok)
        return fail("消息写进输入框失败：" + shortText(typedText.observation + " " + typedText.error, 160),
                    "message_type_failed");
    step("已写入消息 " + std::to_string(utf8Length(text)) + " 字");
    sleepMs(280);
    ctx.vision->keyPress("enter");
    sleepMs(900);
    const Snapshot finalSnap = ctx.vision->perceive();
    const bool sent = showsMessage(finalSnap);
    step(sent ? "已在会话里看到发出的内容" : "发送后没在会话里看到这段文本");

    std::ostringstream os;
    os << (sent ? "已发送" : "已按回车但未核实到") << ": 会话 " << quoteText(chat) << "，内容 "
       << quoteText(shortText(text, 40)) << "\n" << trace.str();
    if (!sent)
        os << "  注意: 可能是应用把消息放进了草稿或需要再次回车；请 <see/> 核对会话内容后再决定，不要重复发送同样的消息。";
    return makeResult(sent, os.str(), sent ? "" : "send_unverified");
}

ToolResult toolKey(const ToolCall& call, ToolContext& ctx) {
    std::string combo = ToolRegistry::argOf(call, "text");
    if (combo.empty()) combo = ToolRegistry::argOf(call, "key");
    if (combo.empty()) combo = ToolRegistry::argOf(call, "combo");
    if (combo.empty()) combo = trim(call.body);
    if (combo.empty()) return fail("key 需要 text 参数，例如 <key text=\"ctrl+s\"/>");
    if (ctx.dryRun) return dryRunResult("key " + quoteText(combo));
    if (ctx.desktopWorkflow) {
        const auto fg = desktopKeyboardWindow(call);
        if (!fg.hwnd) return desktopKeyboardFocusError();
        const auto key = lowerAscii(trim(combo));
        if (isSystemSearch(fg) && (key.find("enter") != std::string::npos ||
                                  key.find("return") != std::string::npos ||
                                  key.find("space") != std::string::npos))
            return fail("不会用键盘确认未核实的搜索结果；请观察后按唯一应用名称点击。", "desktop_search_scope");
        if (!platform::keyPressCombo(combo, fg.hwnd))
            return fail("按键无效、焦点变化或系统拒绝输入；请观察后再继续。", "desktop_keyboard_dispatch");
        return makeResult(true, "已向前台窗口 " + quoteText(fg.title.empty() ? fg.className : fg.title) +
                          " 派发按键 " + quoteText(combo) + "；请观察确认。");
    }
    if (!ctx.vision) return noVision();
    ActionResult ar = ctx.vision->keyPress(combo);
    ToolSession& ss = session();
    ss.lastAction = ar;
    ss.lastActionName = "key";
    ss.hasAction = true;
    std::ostringstream os;
    if (ar.ok) {
        os << "已按键 " << quoteText(combo) << verifySuffix(ar);

        // Editing keys (Enter/Tab/arrows) move the caret inside a text editor without
        // changing a single pixel, so "nochange" here is normal and must not push the model
        // into PowerShell workarounds. Say so explicitly.
        const auto editingKey = [&] {
            const auto k = lowerAscii(combo);
            return k.find("enter") != std::string::npos || k.find("tab") != std::string::npos ||
                   k.find("space") != std::string::npos || k.find("backspace") != std::string::npos ||
                   k.find("left") != std::string::npos || k.find("right") != std::string::npos ||
                   k.find("up") != std::string::npos || k.find("down") != std::string::npos;
        };
        const auto inEditor = [&] {
            const Snapshot& snapNow = ss.snapshot.elements.empty() ? ctx.vision->lastSnapshot() : ss.snapshot;
            const auto fgNow = platform::foregroundWindow();
            for (const auto& e : snapNow.elements) {
                if (!e.textInput() || e.screenBounds.empty()) continue;
                if (e.screenBounds.h >= 60) return true;   // document editor, not a one-line box
                if (!fgNow.bounds.empty() && e.screenBounds.h >= fgNow.bounds.h / 4) return true;
            }
            return false;
        };
        if (editingKey() && inEditor())
            os << "\n（这是在文本编辑器里换行/缩进/移动光标；画面不变属正常，继续输入即可，不要重复按键或改用命令行。）";
    } else {
        os << "按键失败 " << quoteText(combo) << ": " << (ar.error.empty() ? "未知按键组合" : ar.error);
        os << "\n建议: 键名用 vk 名称（enter, esc, tab, ctrl+s, alt+f4, f5, win, 空格用 space）。";
    }
    return makeResult(ar.ok, os.str(), ar.ok ? "" : "key_failed");
}

ToolResult toolScroll(const ToolCall& call, ToolContext& ctx) {
    if (ctx.desktopWorkflow) return desktopGesture(call, ctx, DesktopGesture::Scroll);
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
    if (ar.ok) {
        os << "已滚动 " << (target.empty() ? std::string("焦点/光标处") : quoteText(target)) << " dy=" << dy
           << verifySuffix(ar);
        // A text editor can scroll by a whole line without any pixel moving (blank lines),
        // and Notepad's scrollbar reports [disabled] until the first paint after a paste.
        // Point at a check the model can actually read instead of letting it conclude
        // "scrolling failed" and switch to PowerShell.
        os << "\n（编辑器里滚动可能不改像素：用状态栏行号或 <key text=\"ctrl+end\"/> 后再 <see/> 确认位置，"
              "不要因为“画面没变”就判定失败。）";
    }
    else os << "滚动失败: " << (ar.error.empty() ? "目标不可滚动" : ar.error)
            << "\n建议: 先 <click> 聚焦目标面板，或改用 <key text=\"pagedown\"/>。";
    return makeResult(ar.ok, os.str(), ar.ok ? "" : "scroll_failed");
}

ToolResult toolHover(const ToolCall& call, ToolContext& ctx) {
    if (ctx.desktopWorkflow) return desktopGesture(call, ctx, DesktopGesture::Hover);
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
    // GUI launches must outlive the shell that starts them. runCommand keeps its child in a
    // job with KILL_ON_JOB_CLOSE, so `start notepad.exe` died together with cmd.exe and the
    // agent kept re-launching a program that never showed up. Launchers get a detached,
    // unmanaged process instead.
    {
        const std::string lc = lowerAscii(trim(cmd));
        std::string target;
        if (lc.rfind("start ", 0) == 0)
            target = trim(cmd.substr(6));
        else if (lc.rfind("cmd /c start", 0) == 0 || lc.rfind("cmd.exe /c start", 0) == 0) {
            const std::size_t at = lowerAscii(cmd).find("start");
            if (at != std::string::npos) target = trim(cmd.substr(at + 5));
        }
        if (target.size() >= 2 && target.front() == '"' && target.back() == '"')
            target = target.substr(1, target.size() - 2);
        const bool launcher = !target.empty() &&
                              (lc.rfind("start ", 0) == 0 || lc.rfind("cmd /c start", 0) == 0 ||
                               lc.rfind("cmd.exe /c start", 0) == 0);
        if (launcher) {
            const uint32_t launchedPid = platform::launchDetached(target, cwdAbs);
            std::ostringstream os;
            os << "已发起启动(pid=" << launchedPid << ") " << quoteText(shortText(target, 160));
            os << "\n提示: 启动类命令立即返回，GUI 程序通常 1-3 秒后才出现窗口。"
                  "请先 <windows/> 确认窗口出现并 <activate> 切到前台，不要重复启动。";
            if (launchedPid == 0)
                return makeResult(false, os.str(), "run_failed");
            return makeResult(true, os.str());
        }
    }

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
    // Launch commands return while the window appears a moment later; without saying so,
    // agents conclude the program never started and launch it over and over.
    if (pr.exitCode == 0) {
        const std::string lc = lowerAscii(cmd);
        const bool launcher = lc.rfind("start ", 0) == 0 || lc.find(" /c start") != std::string::npos ||
                              lc.find("explorer ") == 0 ||
                              (lc.size() > 4 && lc.compare(lc.size() - 4, 4, ".exe") == 0);
        if (launcher)
            os << "\n提示: 这是启动类命令，返回 0 仅表示已发起；GUI 程序通常 1-3 秒后才出现窗口。请先 <windows/> 确认窗口已出现并 <activate> 切到前台，不要重复启动。";
    }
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
        if (trim(answer).empty() || answer == "(no answer / timeout)")
            return makeResult(true,
                              "（无人应答：当前是无值守运行，没有可交互的用户。不要再提问，改用 <uia>/<see>/"
                              "<describe>/<ls>/<read> 收集证据，基于已有信息自行决定下一步。）");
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

// <help> — the manual's pages, fetched on demand. The page is pure documentation: it
// performs nothing, so it stays available in every run mode (including the restricted
// desktop/coding workflows, where it is the only way to read about a rare tool).
ToolResult toolHelp(const ToolCall& call, ToolContext& ctx) {
    if (ctx.registry == nullptr) return makeResult(false, "手册不可用：没有注册表。", "no_registry");
    std::string section = trim(ToolRegistry::argOf(call, "section"));
    if (section.empty()) section = trim(ToolRegistry::argOf(call, "chapter"));
    if (section.empty()) section = trim(call.body);
    if (section.empty()) section = "index";
    bool found = false;
    const std::string page = ctx.registry->manualSection(
        section, ctx.desktopWorkflow, !ctx.codingWorkspace.empty(), &found);
    return makeResult(found, page, found ? std::string() : "manual_section_not_found");
}

// Only ordinary native buttons are examined; never enumerate other windows' UIA trees.
std::wstring pointerWindowTitle(HWND hwnd) {
    const int length = GetWindowTextLengthW(hwnd);
    if (length < 1 || length > 32767) return {};
    std::wstring title(static_cast<size_t>(length) + 2, L'\0');
    const int read = GetWindowTextW(hwnd, title.data(), static_cast<int>(title.size()));
    if (read != length) return {};
    title.resize(static_cast<size_t>(read));
    return title;
}

bool validPointerScope(const WindowPointerScope& scope) {
    DWORD pid = 0;
    return GetWindowThreadProcessId(scope.root, &pid) == scope.threadId && pid == scope.processId &&
           WaitForSingleObject(scope.process, 0) == WAIT_TIMEOUT &&
           platform::windowPointerRootEligible(scope.root, scope.processId) &&
           pointerWindowTitle(scope.root) == scope.exactTitle;
}

bool nativePointerButton(HWND hwnd, const WindowPointerScope& scope) {
    DWORD pid = 0;
    if (GetWindowThreadProcessId(hwnd, &pid) != scope.threadId || pid != scope.processId ||
        GetAncestor(hwnd, GA_ROOT) != scope.root || !IsWindowVisible(hwnd) || !IsWindowEnabled(hwnd))
        return false;
    wchar_t name[16]{};
    if (!GetClassNameW(hwnd, name, 16) || lstrcmpiW(name, L"Button") != 0 ||
        !RealGetWindowClassW(hwnd, name, 16) || lstrcmpiW(name, L"Button") != 0) return false;
    const auto style = GetWindowLongPtrW(hwnd, GWL_STYLE);
    const auto type = style & BS_TYPEMASK;
    return (style & WS_CHILD) && (type == BS_PUSHBUTTON || type == BS_DEFPUSHBUTTON);
}

struct PointerChildren {
    std::vector<HWND> hwnds;
    bool truncated = false;
};

BOOL CALLBACK enumPointerChild(HWND hwnd, LPARAM data) {
    auto& children = *reinterpret_cast<PointerChildren*>(data);
    if (children.hwnds.size() == 512) {
        children.truncated = true;
        return FALSE;
    }
    children.hwnds.push_back(hwnd);
    return TRUE;
}

ToolResult pointerTool(const ToolCall& call, ToolContext& ctx, const std::string& name) {
    if (name == "ask") return toolAsk(call, ctx);
    if (name == "think") return toolThink(call, ctx);
    if (name == "done") return toolDone(call, ctx);
    if (name == "wait") {
        if (!call.body.empty() || (call.args.size() &&
            (call.args.size() != 1 || !call.args.count("ms"))))
            return fail("Window pointer wait accepts only ms.", "window_pointer_bad_args");
        const int ms = std::clamp(ToolRegistry::intArgOf(call, "ms", 500), 0, 2000);
        if (ctx.dryRun) return dryRunResult("wait " + std::to_string(ms) + "ms");
        sleepMs(ms);
        return makeResult(true, "Waited " + std::to_string(ms) + " ms.");
    }
    const bool clicking = name == "click";
    const std::string key = clicking ? "target" : name == "find" ? "query" : "";
    if (!call.body.empty() || (key.empty() ? !call.args.empty() :
        call.args.size() != 1 || !call.args.count(key) || call.args.at(key).empty()))
        return fail("Window pointer accepts only <see/>, <windows/>, <find query=\"EXACT NAME\"/>, "
                    "or <click target=\"EXACT NAME\"/> for window controls.", "window_pointer_bad_args");
    const auto& scope = *ctx.windowPointer;
    const auto lost = [] {
        auto r = fail("The pinned window is no longer eligible. No replacement was selected. "
                      "Inspect the window before starting a new run.", "window_pointer_target_lost");
        r.fatal = true;
        return r;
    };
    if (!validPointerScope(scope)) return lost();
    const std::string heading = "Pinned window: " + Json(scope.title).dump() + ".";
    if (name == "windows") return makeResult(true, heading);
    PointerChildren children;
    children.hwnds.reserve(512);
    EnumChildWindows(scope.root, enumPointerChild, reinterpret_cast<LPARAM>(&children));
    if (children.truncated)
        return fail("The pinned window exceeds the native child limit. No control was selected.",
                    "window_pointer_child_limit");

    UiaModel uia;
    std::vector<std::string> labels;
    HWND selected = nullptr;
    const std::string wanted = key.empty() ? "" : call.args.at(key);
    for (HWND child : children.hwnds) {
        if (!nativePointerButton(child, scope)) continue;
        std::string label;
        PointI point;
        if (!uia.readNativeButton(child, scope.processId, label, point)) {
            if (!validPointerScope(scope)) return lost();
            if (clicking || name == "find")
                return fail("A native button could not be verified. No control was selected.",
                            "window_pointer_uia_unverified");
            continue;
        }
        if (!wanted.empty() && label != wanted) continue;
        if (selected && !wanted.empty())
            return fail("More than one native button has that exact name. No control was selected.",
                        "window_pointer_ambiguous");
        selected = child;
        if (!clicking && labels.size() < 12) labels.push_back(utf8Truncate(label, 160));
    }
    if (!validPointerScope(scope)) return lost();
    if (!clicking) {
        if (!wanted.empty() && !selected)
            return fail("No visible, enabled native button has that exact name in the pinned window.",
                        "window_pointer_not_found");
        return makeResult(true, heading + " Visible native buttons (UIA names, at most 12): " +
                                Json(labels).dump());
    }
    if (!selected)
        return fail("No visible, enabled native button has that exact name in the pinned window. "
                    "Observe the window instead of guessing.", "window_pointer_not_found");
    std::string liveLabel;
    PointI livePoint;
    if (!nativePointerButton(selected, scope) ||
        !uia.readNativeButton(selected, scope.processId, liveLabel, livePoint) || liveLabel != wanted)
        return fail("The selected button changed before dispatch. Observe the window again.",
                    "window_pointer_uia_unverified");
    if (!validPointerScope(scope)) return lost();
    if (platform::InputGuard::emergencyStop() ||
        (ctx.runtime && (ctx.runtime->cancelRequested() || ctx.runtime->stopRequested())))
        return fail("Window pointer click cancelled before dispatch.", "cancelled");
    const platform::WindowPointerTarget target{scope.root, scope.processId, selected};
    const bool dryRun = ctx.dryRun || platform::InputGuard::dryRun();
    const auto result = dryRun ? platform::windowPointerMove(target, livePoint)
                               : platform::windowPointerClick(target, livePoint);
    using Status = platform::WindowPointerStatus;
    switch (result.status) {
        case Status::Accepted: {
            if (dryRun) return dryRunResult("window pointer click " + Json(wanted).dump() + " (not sent)");
            auto r = makeResult(true, "Native button notification returned. Observe the pinned window to verify the result.");
            r.dataJson = Json{{"pointer", {{"x", result.screenPoint.x}, {"y", result.screenPoint.y},
                                           {"method", "window-pointer"}}}}.dump();
            return r;
        }
        case Status::DispatchUnconfirmed: {
            auto r = fail("Window pointer dispatch is unconfirmed and may have taken effect. The run stopped "
                          "without retry. Explicitly observe the target before any new action.",
                          "window_pointer_dispatch_unconfirmed");
            r.fatal = true;
            return r;
        }
        case Status::DesktopUnavailable:
            return lost();
        case Status::InvalidTarget:
        case Status::IneligibleTarget:
        case Status::PointMismatch:
            return fail("The native button did not pass target-local validation. No action was sent.",
                        "window_pointer_refused");
    }
    return fail("Unexpected window pointer status.", "window_pointer_refused");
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
    bool ui = ToolRegistry::boolArgOf(call, "ui", false);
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
              "5) 应用弹出独立搜索窗口时（如「综合搜索」），关键词要输入到该弹窗自己的输入框"
              "（<see/> 里带 [可输入] 的元素，或 <type target=\"#编号\" text=\"...\"/>），主窗口的搜索框不会驱动它。\n"
              "6) 打开会话/文档后先核对标题里有自己的目标名称，再输入内容；标题不符就先返回列表重选，"
              "防止把内容写进错误的会话。\n"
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
    const auto scope = lowerAscii(ToolRegistry::argOf(call, "scope"));
    const bool foregroundScope = scope == "foreground";
    if (call.args.count("window") || foregroundScope) ctx.scopedCoordinateClicks = true;
    if (!scope.empty() && (!foregroundScope || !ctx.desktopWorkflow))
        return fail("vlm 的 foreground 范围仅用于桌面模式。", "invalid_scope");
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
    q.region = regionFromCall(call, target.empty() && window.empty() && !foregroundScope);
    if (foregroundScope) {
        if (call.args.count("window") || !target.empty() ||
            (q.region.empty() && (call.args.count("region") || call.args.count("w"))))
            return fail("前台视觉范围不能与 window 或 target 混用，且区域必须有效。", "invalid_scope");
        if (!ctx.dryRun) {
            const auto fg = platform::foregroundWindow();
            if (!fg.hwnd || !fg.pid || fg.minimized ||
                (!q.region.empty() && !fg.bounds.contains(q.region)))
                return fail("前台窗口不可用或截图区域超出窗口。", "window_evidence_unavailable");
            q.windowHandle = fg.hwnd;
            q.windowPid = fg.pid;
        }
    } else if (!window.empty()) {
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
    if (q.region.empty() && target.empty() && window.empty() && !foregroundScope) {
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
    if (foregroundScope && a.ok) {
        const auto current = platform::foregroundWindow();
        if (!a.windowEvidence.handle || current.hwnd != q.windowHandle || current.pid != q.windowPid ||
            !(current.bounds == a.windowEvidence.windowBounds))
            return fail("视觉查询期间前台窗口已变化；请重新观察。", "desktop_window_changed");
        a.windowEvidence.foregroundOnly = true;
    }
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
// The manual chapter a tool is documented in. Kept next to add() so a new tool only
// needs its name: the table of contents and every chapter page follow automatically.
std::string defaultToolChapter(const std::string& name) {
    static const std::map<std::string, std::string> kMap = {
        // observe — what is on screen right now
        {"see", "observe"}, {"find", "observe"}, {"ocr", "observe"},
        {"uia", "observe"}, {"verify", "observe"}, {"stats", "observe"},
        {"screenshot", "observe"}, {"watch", "observe"}, {"describe", "observe"},
        {"windows", "observe"}, {"listen", "observe"}, {"sound_level", "observe"},
        // pointer — the actions themselves
        {"click", "pointer"}, {"dclick", "pointer"}, {"rclick", "pointer"},
        {"type", "pointer"}, {"key", "pointer"}, {"scroll", "pointer"},
        {"hover", "pointer"}, {"drag", "pointer"}, {"chat_send", "pointer"},
        {"paste", "pointer"}, {"set_clipboard", "pointer"}, {"wait", "pointer"},
        // files — the workspace
        {"ls", "files"}, {"read", "files"}, {"write", "files"}, {"edit", "files"},
        {"grep", "files"}, {"patch", "files"}, {"check", "files"},
        {"stat", "files"}, {"mkdir", "files"}, {"copy_file", "files"},
        {"delete", "files"}, {"move", "files"}, {"rename", "files"}, {"rm", "files"},
        // shell
        {"run", "shell"}, {"build", "shell"}, {"test", "shell"},
        // desktop — repeatable desktop flows
        {"activate", "desktop"}, {"record", "desktop"}, {"replay", "desktop"},
        {"learn", "desktop"}, {"template_save", "desktop"}, {"template_list", "desktop"},
        {"template_match", "desktop"}, {"rule", "desktop"}, {"play", "desktop"},
        // vision models
        {"vlm", "vision"}, {"ask_vision", "vision"}, {"vlm_team", "vision"},
        {"captcha", "vision"},
        // web
        {"web_search", "web"}, {"http_fetch", "web"}, {"download", "web"},
        {"browser_open", "web"}, {"browser_search", "web"}, {"browser_snapshot", "web"},
        {"browser_click", "web"}, {"browser_type", "web"}, {"browser_close", "web"},
        // team
        {"spawn", "team"}, {"send", "team"}, {"inbox", "team"},
        {"delegate", "team"}, {"team", "team"}, {"board_set", "team"},
        {"board_get", "team"}, {"board_list", "team"},
        // meta
        {"ask", "meta"}, {"think", "meta"}, {"done", "meta"},
        {"workflow", "meta"}, {"help", "meta"},
    };
    auto it = kMap.find(name);
    if (it != kMap.end()) return it->second;
    if (name.rfind("mcp__", 0) == 0 || name == "plugin_skill" || name == "plugin_integration")
        return "plugin";
    return "misc";
}

// The "注意" paragraph of a tool's manual page: the mistakes that actually cost a run.
// Only printed when the page is loaded (<help section="tool"/>), so it can afford to
// say what the one-line summary cannot. Empty means "nothing beyond summary + usage".
std::string defaultToolDoc(const std::string& name) {
    static const std::map<std::string, std::string> kDocs = {
        {"see", "桌面任务的第一步，也是核对证据的唯一可靠来源。返回的「已看到」不代表可以点：先核对窗口标题与控件全名。连续两次 <see/> 结果一模一样说明状态没动，换方法或问用户，不要原样重试。"},
        {"find", "只查一个控件名，名字要完整（含括号、省略号）。返回多个说明重名：先用 <see/> 缩小到某个窗口，或问用户是哪一个。"},
        {"click", "target 必须是 <see/>/<find/> 返回的完整名称，不要自己拼，也不要改用坐标。一次只点一个；工具返回的「已点击」是派发成功，不是目标达成——点完再 <see/> 核对界面。"},
        {"type", "先确认输入框存在（<find/>），再写 text；中文和引号原样写。输入后先核对框内文字，再提交。"},
        {"key", "组合键写 \"ctrl+s\"、\"alt+f4\"；单键写 \"enter\"。发快捷键前确认焦点在目标窗口（必要时先 <activate/>）。"},
        {"scroll", "dy 为负数向上、正数向下，一格大约 3。滚动后重新 <see/>，不要连续滚动猜内容。"},
        {"wait", "ms 是毫秒。只在等外部动作落地（下载、编译、动画）时用，一次即可；等完必须重新观察，不能因为等过就判断成功。"},
        {"run", "在 cmd 里执行，返回 stdout/stderr 与退出码。退出码非 0 就是失败，不要当成警告。命令必须自己会结束；要开常驻应用请用 <activate/> 或直接启动。"},
        {"ls", "列一层目录。path 用工作区相对路径；要看子目录就对每个子目录再 <ls/>，不要假设递归。"},
        {"read", "带行号返回，用 offset/limit 分段读大文件。写文件之后必须 <read/> 复读，确认内容真的落盘。"},
        {"write", "整文件覆盖（自动建父目录），内容写在正文里。只改一两行请用 <edit/>，否则容易顺手抹掉别的改动。"},
        {"edit", "精确替换，old 必须在文件里唯一，否则会被拒绝——先 <read/> 确认原文再改。replace_all=true 才替换全部。"},
        {"grep", "正则搜内容，返回 file:line:text。默认跳过 build/third_party/legacy，找不到时先确认是不是被跳过了。"},
        {"patch", "先预览（apply=false）再落盘（apply=true）；同一次运行里改两处要分两次调用。"},
        {"ask", "改设置、删文件、发消息、花钱之前问。问题要具体到「哪一个」和「会怎样」，不要问「可以吗」；用户答完再动手。"},
        {"ask_vision", "有视觉模型时问画面。target 用元素全名；区域用 region=\"x,y,w,h\"（屏幕物理像素）——不要全屏问，全屏又贵又答不准。返回「本地回退」说明模型没看到图，那个结论不能当证据。"},
        {"vlm", "直接调视觉模型，prompt 只问一件事。问元素内部用 target，问一片区域用 region。"},
        {"activate", "按标题激活窗口，标题要完整；同名窗口不止一个时先 <windows/> 看清楚。"},
        {"describe", "看画面特征（布局、颜色、大致控件），不替代 <see/> 的精确控件名。"},
        {"windows", "列出当前可见窗口及标题，用来确认目标窗口是否真的在、有没有挡在前面。"},
        {"screenshot", "存整屏截图，供事后核对或交给 <vlm/>；它不识别控件，定位仍用 <see/>/<find/>。"},
        {"watch", "观察一段时间内的变化；只适合「会不会动」这类问题，不要用它等结果。"},
        {"spawn", "派发独立子任务，一个子任务一个明确交付物。有依赖的步骤不要拆开；不要同时派两个桌面操作任务（会抢鼠标）。"},
        {"send", "给队友发消息或回报；消息要带证据（文件、退出码、界面状态），不要只说「好了」。"},
        {"done", "正文写「做了什么 + 怎么核实的」（路径、退出码、界面状态）。没有证据的 done 等于失败。"},
        {"workflow", "kind=research|files|software|coding，取该任务类型的 checklist。复杂任务开始前取一次，按 checklist 收尾。"},
        {"help", "手册入口：<help/> 只列目录，<help section=\"章\"/> 一章，<help section=\"工具\"/> 单页；多章用逗号。页面会留在对话里。"},
        {"web_search", "返回标题/链接/摘要，摘要不等于原文——需要事实时用 <http_fetch/> 打开来源，回答里给出 URL 和日期。"},
        {"http_fetch", "读一个具体网页的正文。来源打不开就换一个，不要编造内容或引用未读过的页面。"},
        {"browser_click", "浏览器里按元素描述点击；点击前先 <browser_snapshot/> 确认页面已加载。登录和验证码交给用户，绝不绕过。"},
        {"browser_type", "在浏览器输入框里输入；输入后重新 snapshot 确认值进去了。"},
        {"delete", "删除前先 <ls/>/<read/> 确认目标，并对用户说明删的是什么；不可恢复的删除必须先 <ask/>。"},
    };
    auto it = kDocs.find(name);
    return it == kDocs.end() ? std::string() : it->second;
}

void ToolRegistry::add(ToolSpec spec) {
    if (spec.name.empty()) return;
    // Every tool carries its impact class, so the gate never matches on names again.
    // Registrations that know better set it explicitly; the rest are seeded from the
    // single authoritative table in permissions.cpp.
    if (spec.permission == ToolPermission::Read)
        spec.permission = defaultToolPermission(spec.name);
    if (spec.chapter.empty()) spec.chapter = defaultToolChapter(spec.name);
    if (spec.doc.empty()) spec.doc = defaultToolDoc(spec.name);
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

bool windowPointerToolAllowed(const std::string& name) {
    const auto tool = lowerAscii(name);
    return tool == "see" || tool == "find" || tool == "windows" || tool == "click" ||
           tool == "ask" || tool == "done" || tool == "think" || tool == "wait" ||
           tool == "help";
}

bool desktopWorkflowToolAllowed(const std::string& name) {
    static const std::set<std::string> allowed{
        "see", "find", "windows", "activate", "describe", "watch", "vlm", "ask_vision",
        "click", "dclick", "rclick", "type", "key", "scroll", "hover", "drag",
        "ask", "done", "think", "wait", "help"
    };
    return allowed.count(lowerAscii(name)) != 0;
}

namespace {
// Team / multi-agent collaboration reachable from the coding workflow: a large
// coding task may be split across parallel sub-agents. These tools only touch the
// agent container and the message bus — never the screen — so admitting them in
// coding mode does not weaken the "no UI actions in coding mode" rule. The table is
// the single source for both the whitelist and the coding-mode dispatch, and it
// points at the built-ins so a plugin cannot shadow a team name with a UI handler.
using CodingTeamFn = ToolResult (*)(const ToolCall&, ToolContext&);
const std::map<std::string, CodingTeamFn>& codingTeamToolTable() {
    static const std::map<std::string, CodingTeamFn> table{
        {"spawn", &toolSpawn},        {"wait", &toolWait},
        {"send", &toolSend},          {"inbox", &toolInbox},
        {"team", &toolTeam},          {"board_set", &toolBoardSet},
        {"board_get", &toolBoardGet}, {"board_list", &toolBoardList}};
    return table;
}
bool codingTeamTool(const std::string& name) {
    return codingTeamToolTable().count(name) != 0;
}
CodingTeamFn codingTeamHandler(const std::string& name) {
    const auto it = codingTeamToolTable().find(name);
    return it == codingTeamToolTable().end() ? nullptr : it->second;
}
}  // namespace

bool codingWorkflowToolAllowed(const std::string& name) {
    static const std::set<std::string> allowed{
        "ls", "read", "write", "edit", "grep", "patch", "check", "build", "test", "ask", "think", "done",
        "help"
    };
    const auto tool = lowerAscii(name);
    if (allowed.count(tool) != 0) return true;
    // Team collaboration only; `run` and the desktop/vision family stay denied on
    // purpose so coding mode can never drive the screen or the shell.
    return codingTeamTool(tool);
}

namespace {
bool codingOnlyTool(const std::string& name) {
    return name == "patch" || name == "check" || name == "build" || name == "test";
}

struct PointerWindowMatch {
    const std::wstring& title;
    HWND root = nullptr;
    bool ambiguous = false;
};

BOOL CALLBACK matchPointerWindow(HWND hwnd, LPARAM data) {
    auto& match = *reinterpret_cast<PointerWindowMatch*>(data);
    if (IsWindowVisible(hwnd) && GetAncestor(hwnd, GA_ROOT) == hwnd &&
        pointerWindowTitle(hwnd) == match.title) {
        if (match.root) {
            match.ambiguous = true;
            return FALSE;
        }
        match.root = hwnd;
    }
    return TRUE;
}
}  // namespace

std::shared_ptr<const WindowPointerScope> pinWindowPointer(const std::string& exactTitle,
                                                          std::string& error) {
    const auto title = utf8ToWide(exactTitle);
    if (title.empty() || title.find(L'\0') != std::wstring::npos) {
        error = "--pointer-window requires a non-empty exact title.";
        return {};
    }
    PointerWindowMatch match{title};
    const BOOL enumerated = EnumWindows(matchPointerWindow, reinterpret_cast<LPARAM>(&match));
    if (match.ambiguous) {
        error = "--pointer-window matched multiple visible top-level windows; no window was selected.";
        return {};
    }
    if (!enumerated || !match.root) {
        error = "--pointer-window did not match a visible top-level window by exact title.";
        return {};
    }
    auto scope = std::make_shared<WindowPointerScope>();
    scope->root = match.root;
    scope->exactTitle = title;
    scope->title = exactTitle;
    scope->threadId = GetWindowThreadProcessId(scope->root, &scope->processId);
    if (scope->processId)
        scope->process = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, scope->processId);
    if (!scope->threadId || !scope->process || !validPointerScope(*scope)) {
        error = "--pointer-window matched a window that is no longer available or is not eligible.";
        return {};
    }
    return scope;
}

ToolResult ToolRegistry::execute(const ToolCall& call, ToolContext& context) const {
    const std::string lowerName = lowerAscii(call.name);
    // <help> renders its pages from the live registry, so it stays in sync with plugin
    // tools registered after startup.
    context.registry = this;
    // A run mode no longer removes tools: it only narrows what a call may do, and the
    // permission gate below is the single place that decides. The one surviving
    // structural restriction is --pointer-window, which pins the run to one window and
    // is therefore a genuine scope, not a workflow preference.
    const bool codingMode = !context.codingWorkspace.empty();
    const bool pointerMode = bool(context.windowPointer);
    if (pointerMode && !windowPointerToolAllowed(lowerName))
        return makeResult(false, "This tool is disabled in window pointer mode.", "window_pointer_tool_denied");
    const ToolSpec* spec = find(call.name);
    if (!spec && !pointerMode) {
        std::ostringstream os;
        os << "未知工具 <" << call.name << ">。可用工具: ";
        bool first = true;
        for (const auto& available : specs_) {
            if (!first) os << ", ";
            os << available.name;
            first = false;
        }
        return makeResult(false, os.str(), "unknown_tool");
    }
    if (!pointerMode && !spec->handler)
        return makeResult(false, "工具 <" + spec->name + "> 没有实现", "no_handler");

    // In a coding run the pinned workspace IS the boundary, so a path that escapes it is a
    // structural refusal, not a permission question. Asking "allow writing outside the
    // workspace?" would offer something the file tool always refuses right afterwards.
    if (codingMode && !pointerMode) {
        static const std::set<std::string> codingFileTools{"ls",   "read",  "write", "edit",
                                                           "grep", "patch", "check"};
        if (codingFileTools.count(lowerName) != 0) {
            std::string path = argOf(call, "path");
            if (path.empty()) path = argOf(call, lowerName == "ls" ? "dir" : "file",
                                           (lowerName == "ls" || lowerName == "grep") ? "." : "");
            if (!path.empty()) {
                CodingPath parsed;
                std::string why;
                if (!parseCodingPath(context, path, parsed, why))
                    return makeResult(false, why, "coding_path_denied");
            }
        }
        // Same rule for the presets: the model may request build/test, never reshape them,
        // so an argument-bearing call is answered structurally instead of being put to the
        // operator as a question whose "yes" would still be ignored.
        if ((lowerName == "build" || lowerName == "test") &&
            (!call.args.empty() || !trim(call.body).empty()))
            return makeResult(false,
                              "Build/test does not accept arguments; the operator controls the preset.",
                              "coding_task_arguments");
    }

    // ---- permission gate (one mode, four levels; see agent/permissions.h) ----
    const ToolPolicy& policy = context.policy;
    const std::string& specName = pointerMode ? lowerName : spec->name;
    auto refuse = [&specName](const std::string& why) {
        return makeResult(false, "工具 <" + specName + "> 被拒绝: " + why, "policy_denied");
    };
    if (policy.denied.count(call.name) || policy.denied.count(lowerName))
        return refuse("该工具在拒绝列表（denied）中。");
    // The legacy booleans stay meaningful as an extra restriction on top of the mode.
    // A coding preset already carries its own approval dialog that names the exact exe and
    // argv, so the generic shell question would be a second prompt for one action: the
    // preset tool keeps enforcing allowShell itself.
    const bool codingPreset = codingMode && !pointerMode &&
                              (lowerName == "build" || lowerName == "test");
    const ToolPermission kind = pointerMode ? ToolPermission::Ui
                               : codingPreset ? ToolPermission::Read
                                              : spec->permission;
    if (kind == ToolPermission::Ui && !policy.allowUi)
        return refuse(pointerMode ? "UI actions are disabled (allowUi=false)."
                                  : "UI 动作已禁用（allowUi=false）；请改用命令行/文件工具完成任务。");
    if (kind == ToolPermission::Shell && !policy.allowShell)
        return refuse("shell 命令已禁用（allowShell=false）。");
    if (kind == ToolPermission::Write && !policy.allowFileWrite)
        return refuse("文件写入已禁用（allowFileWrite=false）。");
    // Path the verdict is about: file tools act on args["path"], everything else on the
    // argument that names its subject. Only used for the workspace split and the dialog.
    std::string target = argOf(call, "path");
    if (target.empty()) target = argOf(call, "file");
    if (target.empty()) target = argOf(call, "target");
    if (target.empty()) target = argOf(call, "cmd");
    if (target.empty()) target = argOf(call, "title");
    PermissionVerdict verdict = permissionVerdict(policy.mode, kind, specName, target,
                                                  policy.workspace);
    // An explicit "ask me first" from the config still forces a dialog even in full mode.
    if ((kind == ToolPermission::Ui && policy.requireApprovalForUi) ||
        (kind == ToolPermission::Shell && policy.requireApprovalForShell)) {
        if (verdict.decision == PermissionDecision::Allow) {
            verdict.decision = PermissionDecision::Ask;
            verdict.reason = "「" + specName + "」按你的设置需要在执行前确认。";
            verdict.askText = "是否允许执行工具「" + specName + "」？" +
                              (target.empty() ? std::string() : "（目标：" + utf8Truncate(target, 120) + "）");
        }
    }
    if (verdict.decision == PermissionDecision::Deny) return refuse(verdict.reason);
    if (verdict.decision == PermissionDecision::Ask) {
        // A dry run never touches the machine, so there is nothing to grant: the tool
        // itself reports the simulated action below.
        if (context.dryRun) verdict.decision = PermissionDecision::Allow;
    }
    if (verdict.decision == PermissionDecision::Ask) {
        // Already approved for the rest of this run ("一直允许").
        if (policy.alwaysAllow.count(kind) == 0) {
            if (!context.runtime)
                return refuse("需要用户授权，但当前没有审批通道（" + verdict.reason + "）。");
            // Prefer the structured hook: the front-end needs the tool, the impact class
            // and the target to render a real "允许一次 / 一直允许 / 拒绝" dialog. The
            // plain text hook stays as the fallback for a bare console.
            std::string answer;
            if (context.runtime->permissionAskHook()) {
                PermissionRequest request;
                request.tool = specName;
                request.kind = kind;
                request.target = target;
                request.reason = verdict.reason;
                request.mode = policy.mode;
                answer = context.runtime->permissionAskHook()(request);
            } else if (context.runtime->askHook()) {
                answer = context.runtime->askHook()(verdict.askText);
            } else {
                return refuse("需要用户授权，但当前没有审批通道（" + verdict.reason + "）。");
            }
            const std::string a = lowerAscii(trim(answer));
            const bool always = a == "allow-always" || a == "always" || a == "一直允许";
            const bool once = always || a == "allow" || a == "y" || a == "yes" || a == "是" ||
                              a == "允许" || a == "ok";
            if (!once) return refuse("用户拒绝了本次操作。" + verdict.reason);
            if (always) {
                // ToolContext is the loop's own context passed by reference, so this grant
                // holds for every later step of this run. It is never persisted.
                context.policy.alwaysAllow.insert(kind);
            }
        }
    }

    if (pointerMode) return pointerTool(call, context, lowerName);

    if (!context.dryRun && context.vision &&
        (spec->touchesUi || lowerName == "see" || lowerName == "describe" || lowerName == "vlm" ||
         lowerName == "ask_vision") && !desktopInputAvailable()) {
        context.windowEvidence.reset();
        return desktopUnavailable();
    }
    const bool consumesGestureEvidence = context.desktopWorkflow &&
        (lowerName == "drag" || lowerName == "scroll" || lowerName == "hover");
    if (spec->touchesUi && !consumesGestureEvidence &&
        lowerName != "click" && lowerName != "dclick" && lowerName != "rclick")
        context.windowEvidence.reset();
    // Workspace file primitives have a handle-validated built-in implementation. When a
    // workspace is set, dispatch those to the built-in even if a plugin registered the
    // same name: name filtering is not a confinement boundary, the handle open is. Every
    // other tool (including `run` and the whole UI family) runs its own handler, so one
    // session can now mix command line, files and screen.
    ToolResult r;
    if (!codingMode || !codingWorkflowToolAllowed(lowerName)) {
        r = spec->handler(call, context);
    } else if (lowerName == "ask") r = toolAsk(call, context);
    else if (lowerName == "think") r = toolThink(call, context);
    else if (lowerName == "done") r = toolDone(call, context);
    // A manual page is documentation, not a workspace action: in coding mode it is the
    // only way to read about a tool the route does not recommend, so it must not fall
    // through to the file-primitive dispatcher below.
    else if (lowerName == "help") r = spec->handler(call, context);
    else if (lowerName == "build" || lowerName == "test") r = toolCodingTask(call, context, lowerName);
    else if (codingTeamTool(lowerName)) r = codingTeamHandler(lowerName)(call, context);
    else r = toolCodingFiles(call, context, lowerName);
    if (r.observation.empty()) {
        if (!r.ok && !r.error.empty()) r.observation = "工具失败: " + r.error;
        else r.observation = "（" + spec->name + " 无额外观察）";
    }
    if (!r.ok && r.observation.find("建议:") == std::string::npos) {
        std::string hint;
        if (!context.desktopWorkflow) {
            hint = actionableErrorHint(spec->name, r.error, r.observation);
        } else if (r.error == "not_found" || r.error == "desktop_target_ambiguous" ||
                   r.error == "desktop_rank_not_allowed") {
            hint = "建议: 用 <see/> 核对窗口和完整控件名称；仍有歧义时询问用户，不按排名点击。";
        } else if (r.error == "see_failed" || r.error == "shot_failed" ||
                   r.error == "capture_failed" || r.error == "describe_failed") {
            hint = "建议: 检查系统提示、锁屏或显示状态；不要连续等待并重试。";
        } else if (r.error == "vlm_failed" || r.error == "no_config") {
            hint = "建议: 检查视觉模型配置；可以改用 <see/> 的本地观察，不要重复相同请求。";
        } else if (r.error != "desktop_unavailable" && r.error != "cancelled" &&
                   r.error != "desktop_launch_refused") {
            hint = "建议: 不要重复相同调用；先观察当前窗口，必要时询问用户。";
        }
        if (!hint.empty()) r.observation += "\n" + hint;
    }
    return r;
}

std::string ToolRegistry::promptCatalog(bool desktopOnly, bool codingOnly,
                                       CatalogStyle style) const {
    if (style == CatalogStyle::Index) return promptManualIndex(desktopOnly, codingOnly);
    std::ostringstream os;
    // The catalogue is the whole registry, whatever the run mode: a mode decides what a
    // call may do, not which tools exist. Hiding `click` from a run that may click (or
    // `run` from a run that may run commands) was the reason "确定了命令行就用不了 UI
    // 点击". Each entry now carries its impact class so the model knows which calls will
    // ask for approval.
    //
    // Restricted modes still get a compact tail: the tools they use constantly keep their
    // examples, everything else is listed by name only so the prompt stays inside the
    // tighter history budget those modes set for themselves.
    const bool restricted = desktopOnly || codingOnly;
    const auto primary = [&](const ToolSpec& s) {
        if (desktopOnly) return desktopWorkflowToolAllowed(s.name);
        if (codingOnly) return codingWorkflowToolAllowed(s.name) || codingTeamTool(s.name);
        return true;
    };
    std::vector<const ToolSpec*> others;
    for (const auto& s : specs_) {
        const bool full = primary(s);
        if (restricted && !full) {
            others.push_back(&s);
            continue;
        }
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
        switch (s.permission) {
            case ToolPermission::Write: os << " [写文件]"; break;
            case ToolPermission::Shell: os << " [命令]"; break;
            case ToolPermission::Ui: os << " [UI]"; break;
            case ToolPermission::Net: os << " [网络]"; break;
            case ToolPermission::Read: break;
        }
        if (s.heavy) os << " [慢]";
        if (!s.usage.empty()) os << "  例: " << s.usage;
        os << "\n";
    }
    if (!others.empty()) {
        os << "- 其余同样可用的工具（本路线不推荐，仍可调用；参数按需查看，调用时按权限档询问）：";
        for (size_t i = 0; i < others.size(); i++) {
            if (i) os << ", ";
            os << others[i]->name;
        }
        os << "\n";
    }
    return os.str();
}

// ------------------------------------------------------------------ tool manual
// "工具提示词像说明书一样分块加载": the system prompt only carries the table of
// contents; each page is fetched on demand with <help section="..."/>. The page text
// lands in the conversation, so a chapter is paid for once per run, and a run that
// never touches a chapter never pays for it.
namespace {
struct ManualChapterInfo {
    const char* name;
    const char* title;
    const char* teaser;
};

const std::vector<ManualChapterInfo>& manualChapterList() {
    static const std::vector<ManualChapterInfo> kChapters = {
        {"observe", "观察与定位", "先看清楚：窗口、控件、文字与证据，再决定动作。"},
        {"pointer", "点击与输入", "动手操作：点、双击、输入、按键、滚动、拖拽。"},
        {"files", "文件", "在工作区里读、写、改、找、建目录、改名。"},
        {"shell", "命令行", "跑命令、构建、测试；先看退出码再下结论。"},
        {"desktop", "桌面流程", "把重复的桌面动作固化成模板、规则与回放。"},
        {"vision", "视觉模型", "把画面问题交给本地视觉模型，拿描述与坐标。"},
        {"web", "联网", "搜索与抓取网页；结论要给出来源。"},
        {"team", "协作", "派发子任务、收发消息、共享黑板。"},
        {"meta", "元操作", "提问、思考、收尾、查工作流模板。"},
        {"plugin", "插件", "插件与 MCP 注册进来的工具。"},
        {"misc", "其他", "零散工具。"},
    };
    return kChapters;
}

const ManualChapterInfo* manualChapterInfo(const std::string& name) {
    for (const auto& c : manualChapterList()) {
        if (name == c.name) return &c;
    }
    return nullptr;
}

std::string permissionLabel(ToolPermission p) {
    switch (p) {
        case ToolPermission::Write: return " [写文件]";
        case ToolPermission::Shell: return " [命令]";
        case ToolPermission::Ui: return " [UI]";
        case ToolPermission::Net: return " [网络]";
        case ToolPermission::Read: break;
    }
    return {};
}

std::string paramSignature(const ToolSpec& spec) {
    if (spec.params.empty()) return {};
    std::string out = "(";
    for (size_t i = 0; i < spec.params.size(); i++) {
        if (i) out += ", ";
        out += spec.params[i];
    }
    out += ")";
    return out;
}

// The manual teaches the protocol that the system prompt advertises: JSON first. The
// per-tool `usage` strings are the old XML shape, so the page leads with a JSON call
// built from the declared parameters (first two, to keep the line short).
std::string toolJsonExample(const ToolSpec& spec) {
    if (spec.params.empty()) return "{\"" + spec.name + "\": {}}";
    std::string args;
    size_t shown = 0;
    for (const std::string& param : spec.params) {
        if (shown == 2) break;
        const size_t colon = param.find(':');
        if (colon == std::string::npos) continue;
        const std::string pname = param.substr(0, colon);
        std::string type = param.substr(colon + 1);
        std::string value;
        const size_t eq = type.find('=');
        if (eq != std::string::npos) {
            value = type.substr(eq + 1);
            type = type.substr(0, eq);
        }
        bool bare = false;
        if (value.empty()) {
            bare = type == "int" || type == "number" || type == "float" || type == "bool";
            value = bare ? (type == "bool" ? "true" : "0") : "…";
        } else if (value.size() >= 2 && value.front() == '"' && value.back() == '"') {
            value = value.substr(1, value.size() - 2);
        }
        if (shown++) args += ", ";
        args += "\"" + pname + "\": ";
        args += bare ? value : ("\"" + value + "\"");
    }
    return "{\"" + spec.name + "\": {" + args + "}}";
}

std::string toolManualPage(const ToolSpec& spec) {
    std::ostringstream os;
    os << "### " << spec.name << paramSignature(spec) << permissionLabel(spec.permission);
    if (spec.heavy) os << " [慢]";
    os << "\n" << spec.summary << "\n";
    os << "例: " << toolJsonExample(spec) << "\n";
    if (!spec.usage.empty()) os << "兼容: " << spec.usage << "\n";
    if (!spec.doc.empty()) os << "注意: " << spec.doc << "\n";
    return os.str();
}
}  // namespace

std::string ToolRegistry::promptManualIndex(bool desktopOnly, bool codingOnly) const {
    const bool restricted = desktopOnly || codingOnly;
    const auto primary = [&](const ToolSpec& spec) {
        if (desktopOnly) return desktopWorkflowToolAllowed(spec.name);
        if (codingOnly) return codingWorkflowToolAllowed(spec.name) || codingTeamTool(spec.name);
        return true;
    };
    std::map<std::string, std::vector<std::string>> byChapter;
    std::vector<std::string> others;
    for (const auto& spec : specs_) {
        if (restricted && !primary(spec)) {
            others.push_back(spec.name);
            continue;
        }
        byChapter[spec.chapter.empty() ? "misc" : spec.chapter].push_back(spec.name);
    }
    std::ostringstream os;
    for (const auto& chapter : manualChapterList()) {
        auto it = byChapter.find(chapter.name);
        if (it == byChapter.end() || it->second.empty()) continue;
        os << "- " << chapter.name << " " << chapter.title << "：" << chapter.teaser << "\n";
        os << "  工具: ";
        for (size_t i = 0; i < it->second.size(); i++) {
            if (i) os << ", ";
            os << it->second[i];
        }
        os << "\n";
    }
    for (const auto& entry : byChapter) {
        if (manualChapterInfo(entry.first) != nullptr) continue;  // already printed
        os << "- " << entry.first << "：";
        for (size_t i = 0; i < entry.second.size(); i++) {
            if (i) os << ", ";
            os << entry.second[i];
        }
        os << "\n";
    }
    if (!others.empty()) {
        os << "- 其余同样可用的工具（本路线不推荐，仍可调用；参数按需查看，调用时按权限档询问）：";
        for (size_t i = 0; i < others.size(); i++) {
            if (i) os << ", ";
            os << others[i];
        }
        os << "\n";
    }
    os << "手册用法: {\"help\": {}} 只列目录；{\"help\": {\"section\": \"observe\"}} 加载一章"
          "（参数、示例、注意事项）；{\"help\": {\"section\": \"click\"}} 查单个工具；多章可用逗号分隔。"
          "旧写法 <help section=\"click\"/> 同样可用。加载过的页面留在本次会话里，"
          "不必重复加载；动手前若不确定某个工具的写法，先取它那一页。\n";
    return os.str();
}

std::string ToolRegistry::manualSection(const std::string& section, bool desktopOnly,
                                        bool codingOnly, bool* found) const {
    if (found) *found = false;
    const bool restricted = desktopOnly || codingOnly;
    const auto primary = [&](const ToolSpec& spec) {
        if (desktopOnly) return desktopWorkflowToolAllowed(spec.name);
        if (codingOnly) return codingWorkflowToolAllowed(spec.name) || codingTeamTool(spec.name);
        return true;
    };
    // A page is documentation, not an action: even a tool the route does not recommend
    // stays readable, because reading about it is how the model decides not to use it.
    const auto toolPage = [&](const ToolSpec& spec) { return toolManualPage(spec); };
    const auto chapterPage = [&](const ManualChapterInfo& chapter) {
        std::ostringstream os;
        os << "## 手册 · " << chapter.title << " (" << chapter.name << ")\n" << chapter.teaser << "\n\n";
        size_t shown = 0;
        for (const auto& spec : specs_) {
            if (spec.chapter != chapter.name) continue;
            if (restricted && !primary(spec)) continue;
            if (shown++) os << "\n";
            os << toolPage(spec);
        }
        if (shown == 0) os << "（本章在当前路线下没有推荐工具。）\n";
        return os.str();
    };

    std::ostringstream out;
    bool any = false;
    size_t begin = 0;
    while (begin <= section.size()) {
        size_t comma = section.find(',', begin);
        const std::string raw = trim(section.substr(begin, comma == std::string::npos
                                                                ? std::string::npos
                                                                : comma - begin));
        begin = comma == std::string::npos ? section.size() + 1 : comma + 1;
        const std::string key = lowerAscii(raw);
        if (key.empty() && any) continue;
        if (key.empty() || key == "index" || key == "toc" || key == "目录") {
            out << promptManualIndex(desktopOnly, codingOnly);
            any = true;
            continue;
        }
        if (const ToolSpec* spec = find(key)) {
            out << toolPage(*spec) << "\n";
            any = true;
            continue;
        }
        const ManualChapterInfo* chapter = manualChapterInfo(key);
        if (chapter == nullptr) {
            // Also accept the Chinese title, which is what the index prints.
            for (const auto& candidate : manualChapterList()) {
                if (raw == candidate.title) {
                    chapter = &candidate;
                    break;
                }
            }
        }
        if (chapter != nullptr) {
            out << chapterPage(*chapter) << "\n";
            any = true;
            continue;
        }
        out << "没有「" << raw << "」这一页。\n";
    }
    if (!any) {
        out << "可用章节（用 <help section=\"名字\"/> 加载）：\n";
        for (const auto& chapter : manualChapterList()) {
            out << "- " << chapter.name << " " << chapter.title << "：" << chapter.teaser << "\n";
        }
        out << "也可以直接取某个工具（如 <help section=\"click\"/>），或用 <help/> 看目录。\n";
        if (found) *found = false;
        return out.str();
    }
    if (found) *found = true;
    return out.str();
}


std::vector<ToolCall> ToolRegistry::parseCalls(const std::string& modelOutput, int maxCalls,
                                              bool strict, std::string* malformedTag) const {
    return parse(modelOutput, maxCalls, strict ? this : nullptr, malformedTag, this);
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

std::string ToolRegistry::stripToolCalls(const std::string& text) const {
    // JSON calls are the second dialect, so they must not leak into the chat either:
    // a user reading the transcript should see the sentence the model wrote, never the
    // raw {"click":{...}} that produced the action.
    const std::string withoutTags = stripToolTags(text);
    std::vector<TagParse> noTags;
    std::vector<JsonCall> jsons;
    scanJsonCalls(withoutTags, noTags, this, jsons);
    if (jsons.empty()) return withoutTags;
    std::string out;
    size_t copied = 0;
    for (const auto& call : jsons) {
        if (call.start < copied || call.end > withoutTags.size()) continue;
        out.append(withoutTags, copied, call.start - copied);
        copied = call.end;
    }
    out.append(withoutTags, copied, std::string::npos);
    return out;
}

std::vector<ToolCall> ToolRegistry::parse(const std::string& modelOutput, int maxCalls,
                                          const ToolRegistry* strictRegistry,
                                          std::string* malformedTag,
                                          const ToolRegistry* knownRegistry) {
    if (malformedTag) malformedTag->clear();
    std::vector<ToolCall> calls;
    std::vector<TagParse> tags;
    if (!scanTags(modelOutput, tags, strictRegistry, malformedTag)) return calls;
    std::vector<JsonCall> jsons;
    scanJsonCalls(modelOutput, tags, knownRegistry, jsons);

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
ToolResult toolWindows(const ToolCall& call, ToolContext&) {
    const auto process = lowerAscii(ToolRegistry::argOf(call, "process"));
    const auto foreground = GetForegroundWindow();
    std::ostringstream out;
    int shown = 0;
    for (const auto& w : platform::listWindows()) {
        if (!w.visible || !w.pid || w.title.empty() ||
            (!process.empty() && lowerAscii(w.processName) != process)) continue;
        if (++shown > 20) { out << "另有匹配窗口；可按完整进程名缩小范围。\n"; break; }
        out << (w.hwnd == foreground ? "[前台] " : w.minimized ? "[已最小化] " : "[后台] ")
            << quoteText(w.title) << " [" << w.processName << "]\n";
    }
    if (!shown) {
        // Hidden-but-alive windows (Electron/tray apps) are still usable: activate shows them.
        for (const auto& w : platform::listWindows()) {
            if (w.visible || !w.pid || w.title.empty()) continue;
            if (!process.empty() && lowerAscii(w.processName) != process) continue;
            if (++shown > 20) break;
            out << "[已隐藏] " << quoteText(w.title) << " [" << w.processName << "]\n";
        }
        if (shown) out << "这些窗口存在但当前未显示；<activate title=\"…\"/> 可以让它重新显示。\n";
    }
    return makeResult(true, shown ? out.str() : "没有匹配的可见窗口；这不代表应用未安装或未登录。");
}

ToolResult toolActivate(const ToolCall& call, ToolContext& ctx) {
    std::string title = ToolRegistry::argOf(call, "title");
    if (title.empty()) title = ToolRegistry::argOf(call, "window");
    if (title.empty()) title = targetOf(call);
    const auto process = lowerAscii(ToolRegistry::argOf(call, "process"));
    // A tray app can hide its main window with an EMPTY title (QQ does this), so a
    // title is unusable evidence there: allow a process-only activation instead of
    // declaring the app missing.
    const bool processOnly = title.empty() && !process.empty();
    if (title.empty() && !processOnly)
        return fail("activate 需要 title 参数，例如 <activate title=\"记事本\"/>；"
                    "标题为空时可用 <activate process=\"QQ.exe\"/>。");
    const auto needle = lowerAscii(title);
    if (ctx.desktopWorkflow && process.empty())
        return fail("请先用 <windows/>，再提供完整标题和进程名。", "window_identity_required");
    const auto windows = platform::listWindows();
    const platform::WindowInfo* best = nullptr;
    bool wasHidden = false;
    const auto usable = [&](const platform::WindowInfo& w) {
        if (!w.pid) return false;
        if (!process.empty() && lowerAscii(w.processName) != process) return false;
        if (processOnly) return true;   // the largest window of that process wins
        if (w.title.empty()) return false;
        return ctx.desktopWorkflow ? lowerAscii(w.title) == needle
                                   : lowerAscii(w.title).find(needle) != std::string::npos;
    };
    const auto bigger = [](const platform::WindowInfo& a, const platform::WindowInfo& b) {
        return a.bounds.w * a.bounds.h > b.bounds.w * b.bounds.h;
    };
    for (const auto& w : windows) {
        if (!w.visible || !usable(w)) continue;
        if (best && ctx.desktopWorkflow && !processOnly)
            return fail("存在同一进程的同名窗口；未切换，请手动选中目标。", "window_ambiguous");
        if (!best || (best->minimized && !w.minimized) || (processOnly && bigger(w, *best)))
            best = &w;
    }
    if (!best) {
        // Electron and tray apps keep their main window with WS_VISIBLE cleared: the
        // window exists, matches the title, yet a "visible windows" scan misses it and
        // the agent is told the app is gone. Showing it is the only way back.
        for (const auto& w : windows) {
            if (w.visible || !usable(w)) continue;  // this pass is for hidden windows only
            if (!best || bigger(w, *best) || (w.title == best->title && !w.minimized)) best = &w;
            wasHidden = true;
        }
    }
    if (!best) {
        std::ostringstream os;
        os << "未找到" << (processOnly ? ("进程 " + process + " 的窗口")
                                       : ("标题包含 " + quoteText(title) + " 的窗口"))
           << "。当前可见窗口:\n";
        int n = 0;
        for (const auto& w : windows) {
            if (!w.visible || w.title.empty()) continue;
            if (++n > 12) break;
            os << "  - " << shortText(w.title, 60) << " [" << w.processName << "]\n";
        }
        return makeResult(false, os.str(), "window_not_found");
    }
    if (ctx.dryRun) return dryRunResult("activate " + quoteText(best->title));
    const HWND selected = static_cast<HWND>(best->hwnd);
    const auto identity = [&] {
        DWORD pid = 0;
        return GetWindowThreadProcessId(selected, &pid) && pid == best->pid &&
               platform::windowTitleOfHwnd(selected) == best->title;
    };
    // A hidden window fails any IsWindowVisible pre-check, yet activating it is exactly
    // what brings it back; visibility is verified after the call instead.
    if (!identity()) return fail("窗口身份已变化；未切换。", "desktop_window_changed");
    // The Windows foreground lock rejects a single SetForegroundWindow often enough that one
    // attempt produced "激活失败" while the window was perfectly activatable: retry a few
    // times (each attempt also restores a minimised window) before giving up.
    bool ok = false;
    for (int attempt = 0; attempt < 3 && !ok; ++attempt) {
        if (attempt > 0) sleepMs(attempt == 1 ? 200 : 320);
        const bool requested = GetForegroundWindow() == selected || platform::activateWindow(selected);
        if (requested) sleepMs(120);
        ok = requested && GetForegroundWindow() == selected && identity() && IsWindowVisible(selected);
    }
    std::ostringstream os;
    os << (ok ? "已激活窗口 " : "激活失败 ") << quoteText(best->title) << " [" << best->processName << "]";
    if (ok && wasHidden) os << "（窗口原本被隐藏，已显示）";
    if (ok) {
        // Remember what we are working on so later tools can reclaim the foreground
        // when some other program steals it.
        session().targetPid = best->pid;
        session().targetWindowTitle = best->title;
    } else {
        // Say who owns the foreground instead of leaving the model to guess: a shell flyout
        // or another application window is usually the reason.
        const auto fgNow = platform::foregroundWindow();
        os << "（当前前台仍是 " << (fgNow.processName.empty() ? std::string("未知程序") : fgNow.processName)
           << " \"" << shortText(fgNow.title, 40) << "\"；系统前台锁不放行。可再试一次，或先让那个窗口最小化。）";
    }
    if (ctx.vision) os << "；可继续 <see/> 确认前台窗口与元素";
    return makeResult(ok, os.str(), ok ? "" : "activate_failed");
}
void ToolRegistry::registerBuiltins(ToolRegistry& registry) {
    auto add = [&registry](ToolSpec spec) { registry.add(std::move(spec)); };

    {
        ToolSpec s;
        s.name = "see";
        s.summary = "截图 + 本地感知（UIA 元素树/OCR/CV），返回前台窗口、元素列表和截图；每步开始先用它。";
        s.usage = "<see/>  <see scope=\"foreground\" ocr=\"true\"/>";
        s.params = {"ocr:bool=可选, 是否附带 OCR", "scope:string=foreground(仅桌面模式)",
                    "region:string=x,y,w,h=屏幕坐标"};
        s.heavy = true;
        s.handler = toolSee;
        add(s);
    }
    {
        ToolSpec s;
        s.name = "find";
        s.summary = "本地 grounding：把\"保存按钮\"这类描述变成带 id/坐标/分数的候选元素列表。找不到时看候选再决定。";
        s.usage = "<find query=\"保存\"/> 或 <find scope=\"search-app\" query=\"应用名\"/>";
        s.params = {"query:string", "scope:string=可选 search-app / qq-contact / qq-chat", "max:int=8", "input:bool=找输入框",
                    "role:string=角色提示", "exact:bool=桌面默认 true", "region:string=x,y,w,h"};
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
        s.usage = "<rclick target=\"文件.txt\"/>；桌面模式可用 <rclick x=\"320\" y=\"240\"/>（需新前台证据）";
        s.params = {"target:string", "role:string", "x:int", "y:int"};
        s.touchesUi = true;
        s.handler = toolRightClick;
        add(s);
    }
    {
        ToolSpec s;
        s.name = "type";
        s.summary = "向输入框输入文本（中文/emoji OK）。target 为空时输入到当前焦点。";
        s.usage = "<type target=\"搜索框\" text=\"你好世界\"/>";
        s.params = {"target:string=可空", "text:string", "clear:bool=true=先清空",
                    "paste:bool=false=true 时用剪贴板整段粘贴（多行/富文本首选）"};
        s.touchesUi = true;
        s.handler = toolType;
        add(s);
    }
    {
        ToolSpec s;
        s.name = "chat_send";
        s.summary = "一步发送即时消息：切到应用 → 搜索会话 → 打开并核对标题 → 写入 → 回车 → 核对已出现在会话里。"
                    "比逐步 click/type 更可靠（每步都自检，失败立即停）。";
        s.usage = "<chat_send target=\"文件传输助手\" text=\"你好\"/>";
        s.params = {"target:string=会话或联系人名", "text:string=消息内容", "app:string=可空=qq.exe"};
        s.touchesUi = true;
        s.noReplay = true;
        s.handler = toolChatSend;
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
        s.summary = "滚轮：dy 正数向上，负数向下；dx 正数向右。桌面模式要求新前台证据和明确坐标。";
        s.usage = "<scroll x=\"320\" y=\"240\" dy=\"-3\"/>（桌面）；<scroll target=\"列表\" dy=\"-3\"/>（普通模式）";
        s.params = {"target:string=普通模式", "x:int", "y:int", "dy:int=-3", "dx:int=0"};
        s.touchesUi = true;
        s.handler = toolScroll;
        add(s);
    }
    {
        ToolSpec s;
        s.name = "hover";
        s.summary = "把鼠标移动到元素上（触发悬停菜单/tooltip）。";
        s.usage = "<hover x=\"320\" y=\"240\"/>（桌面，需新前台证据）；<hover target=\"菜单\"/>（普通模式）";
        s.params = {"target:string=普通模式", "x:int", "y:int"};
        s.touchesUi = true;
        s.handler = toolHover;
        add(s);
    }
    {
        ToolSpec s;
        s.name = "drag";
        s.summary = "真实左键拖拽；线段或多点轨迹必须在同一前台控件内。";
        s.usage = "<drag x1=\"320\" y1=\"240\" x2=\"390\" y2=\"240\"/> 或 <drag points='[[320,240],[350,220],[390,240]]' interval_ms=\"16\"/>（需新前台证据）";
        s.params = {"x1:int", "y1:int", "x2:int", "y2:int", "points:json=2..48", "interval_ms:int=16"};
        s.touchesUi = true;
        s.handler = toolDrag;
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
        s.summary = "执行有终点的命令（cmd /c 语义），返回 stdout/stderr/退出码；支持 cwd。命令结束会清理其子进程，不用于启动需要持续运行的桌面应用。";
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
    {
        ToolSpec s;
        s.name = "patch";
        s.summary = "Preview a unique literal replacement. With apply=true, recheck and write it.";
        s.usage = R"tool({"tool":"patch","args":{"path":"a.cpp","old":"old text","new":"new text","apply":false}})tool";
        s.params = {"path:string", "old:string", "new:string", "apply:bool=false"};
        s.handler = [](const ToolCall& call, ToolContext& ctx) { return toolCodingFiles(call, ctx, "patch"); };
        add(s);
    }
    {
        ToolSpec s;
        s.name = "check";
        s.summary = "Validate JSON or Python syntax without executing project code. Python requires an operator-configured interpreter.";
        s.usage = "<check path=\"settings.json\"/> or <check path=\"main.py\"/>";
        s.params = {"path:string"};
        s.handler = [](const ToolCall& call, ToolContext& ctx) { return toolCodingFiles(call, ctx, "check"); };
        add(s);
    }
    for (const std::string name : {"build", "test"}) {
        ToolSpec s;
        s.name = name;
        s.summary = "Run the operator-configured workspace " + name + " preset only after explicit approval.";
        s.usage = "<" + name + "/>";
        s.handler = [name](const ToolCall& call, ToolContext& ctx) { return toolCodingTask(call, ctx, name); };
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
        s.name = "windows";
        s.summary = "列出可见窗口，区分前台和最小化。";
        s.usage = "<windows process=\"QQ.exe\"/>";
        s.params = {"process:string=可选完整进程名"};
        s.handler = toolWindows;
        add(s);
    }
    {
        ToolSpec s;
        s.name = "activate";
        s.summary = "切换已有窗口；桌面模式要求唯一的完整标题和进程名。";
        s.usage = "<activate title=\"完整标题\" process=\"QQ.exe\"/>";
        s.params = {"title:string", "process:string"};
        s.touchesUi = true;
        s.handler = toolActivate;
        add(s);
    }    {
        ToolSpec s;
        s.name = "spawn";
        s.summary = "异步创建子 Agent（写在标签体内的是目标）。可用 region 限定它的观察区域、model 指定模型路由。";
        s.usage = "<spawn name=\"worker1\" role=\"worker\">统计工作区里有多少 .txt 文件，用 send 回报</spawn>";
        s.params = {"name:string", "role:string=worker", "ui:bool=false=默认为后台子 Agent，true 才操作桌面",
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
        s.params = {"prompt:string", "window:string=唯一完整窗口标题", "scope:string=foreground(仅桌面模式)",
                    "target:string=控件(与窗口或 scope 互斥)", "region:string=x,y,w,h=屏幕坐标",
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
        s.summary = "信息不足时询问用户（写在标签体内的是问题）。无人值守时不要用：先自己观察再决定。";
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
        s.name = "help";
        s.summary = "工具手册：分块加载某一章或某个工具的说明（参数、示例、注意事项）。"
                    "不确定写法或第一次用不熟悉的工具时先取这一页，比照着猜更省步骤。"
                    "支持 {\"help\": {\"section\": \"章名或工具名\"}} 与 {\"help\": {}}（只列目录）。";
        s.usage = "{\"help\": {}} 看目录；{\"help\": {\"section\": \"pointer\"}} 加载「点击与输入」一章；"
                  "{\"help\": {\"section\": \"click\"}} 查单个工具。";
        s.params = {"section:string=章节名或工具名；空=目录", "chapter:string=同 section"};
        s.handler = toolHelp;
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
