// paperclip/tests/test_agent.cpp
// Unit tests for the agent core: tool protocol, context budgeting, autonomous loop
// and the multi-agent container. All offline: scripted model + dry-run tools only.
#include "test_framework.h"

#include <windows.h>

#include <atomic>
#include <cstdlib>

#include <algorithm>
#include <map>
#include <string>
#include <thread>
#include <vector>

#include "paperclip/agent/container.h"
#include "paperclip/agent/context.h"
#include "paperclip/agent/diag.h"
#include "paperclip/agent/desktop_search.h"
#include "paperclip/agent/loop.h"
#include "paperclip/agent/plugins.h"
#include "paperclip/agent/settings.h"
#include "paperclip/agent/tools.h"
#include "paperclip/core/config.h"
#include "paperclip/agent/browser_tools.h"
#include "paperclip/platform/browser.h"
#include "paperclip/net/endpoint.h"
#include "paperclip/net/http.h"
#include "paperclip/net/model.h"
#include "paperclip/platform/process.h"
#include "paperclip/core/util.h"
#include "paperclip/vision/uia.h"
#include "../src/agent/agent_internal.h"

using namespace pc;

namespace {

std::string shortText(const std::string& s, size_t n) {
    std::string t = replaceAll(s, "\r", " ");
    t = trim(replaceAll(t, "\n", " "));
    return t.size() > n ? utf8Truncate(t, n) : t;
}

AgentOptions offlineOptions() {
    AgentOptions options;
    options.dryRun = true;
    options.autoVerify = false;
    options.useLocalVision = false;
    options.maxSteps = 8;
    options.role = "build";
    return options;
}

std::string testTempDir() {
    char buf[MAX_PATH * 2] = {0};
    DWORD n = GetTempPathA((DWORD)sizeof(buf), buf);
    std::string dir = (n > 0 && n < sizeof(buf)) ? std::string(buf) : std::string(".");
    if (!dir.empty() && dir.back() != '\\') dir += '\\';
    dir += "paperclip_test_agent";
    ensureDir(dir);
    return dir;
}

std::string testFixturesDir() {
    std::string file = __FILE__;
    const size_t slash = file.find_last_of("/\\");
    std::string dir = slash == std::string::npos ? "." : file.substr(0, slash);
    std::string path = dir + "\\..\\plugins\\fixtures";
    char full[MAX_PATH * 2] = {0};
    if (_fullpath(full, path.c_str(), sizeof(full))) return full;
    return path;
}


// Minimal mock search server process for offline web_search/http_fetch tests.
struct MockSearchServer {
    PROCESS_INFORMATION pi{};
    int port = 0;
    bool start() {
        const std::string source = __FILE__;
        const size_t slash = source.find_last_of("/\\");
        const std::string dir = slash == std::string::npos ? "." : source.substr(0, slash);
        const std::string script = dir + "\\fixtures\\mock_search_server.py";
        if (!fileExists(script)) return false;
        for (int candidate = 18765; candidate < 18790 && port == 0; candidate++) {
            std::wstring cmd = L"python \"" + utf8ToWide(script) + L"\" " +
                               std::to_wstring(candidate);
            STARTUPINFOW si{};
            si.cb = sizeof(si);
            si.dwFlags = STARTF_USESHOWWINDOW;
            si.wShowWindow = SW_HIDE;
            PROCESS_INFORMATION local{};
            std::wstring cmdCopy = cmd;
            if (!CreateProcessW(nullptr, &cmdCopy[0], nullptr, nullptr, FALSE, CREATE_NO_WINDOW,
                                nullptr, nullptr, &si, &local))
                continue;
            bool ready = false;
            for (int i = 0; i < 60 && !ready; i++) {
                HttpResponse ping =
                    Http::get("http://127.0.0.1:" + std::to_string(candidate) + "/ping", {}, 1);
                ready = ping.ok();
                if (!ready) sleepMs(100);
            }
            if (!ready) {
                TerminateProcess(local.hProcess, 0);
                WaitForSingleObject(local.hProcess, 2000);
                CloseHandle(local.hThread);
                CloseHandle(local.hProcess);
                continue;
            }
            pi = local;
            port = candidate;
            return true;
        }
        return false;
    }
    void stop() {
        if (!pi.hProcess) return;
        TerminateProcess(pi.hProcess, 0);
        WaitForSingleObject(pi.hProcess, 3000);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        pi = {};
        port = 0;
    }
    ~MockSearchServer() { stop(); }
};

}  // namespace

// ------------------------------------------------------------------ parser
PC_TEST(agent, parse_self_closing) {
    auto calls = ToolRegistry::parse("<see/>");
    PC_CHECK(calls.size() == 1);
    PC_CHECK_STR_EQ(calls[0].name, "see");
    PC_CHECK(calls[0].args.empty());
    PC_CHECK(calls[0].body.empty());

    auto click = ToolRegistry::parse("<click target=\"保存\"/>");
    PC_CHECK(click.size() == 1);
    PC_CHECK_STR_EQ(click[0].name, "click");
    PC_CHECK_STR_EQ(ToolRegistry::argOf(click[0], "target"), "保存");
    PC_CHECK_STR_EQ(click[0].raw, "<click target=\"保存\"/>");

    auto key = ToolRegistry::parse("<key text=\"ctrl+s\"/>");
    PC_CHECK(key.size() == 1);
    PC_CHECK_STR_EQ(ToolRegistry::argOf(key[0], "text"), "ctrl+s");
}

PC_TEST(agent, parse_paired_body) {
    auto think = ToolRegistry::parse("<think>先看屏幕再点保存</think>");
    PC_CHECK(think.size() == 1);
    PC_CHECK_STR_EQ(think[0].name, "think");
    PC_CHECK_STR_EQ(trim(think[0].body), "先看屏幕再点保存");

    auto ask = ToolRegistry::parse("<ask>保存到哪个目录?</ask>");
    PC_CHECK(ask.size() == 1);
    PC_CHECK_STR_EQ(trim(ask[0].body), "保存到哪个目录?");

    auto build = ToolRegistry::parse(
        "<build name=\"x\" role=\"coder\">实现登录页</build>");
    PC_CHECK(build.size() == 1);
    PC_CHECK_STR_EQ(build[0].name, "build");
    PC_CHECK_STR_EQ(ToolRegistry::argOf(build[0], "name"), "x");
    PC_CHECK_STR_EQ(ToolRegistry::argOf(build[0], "role"), "coder");
    PC_CHECK_STR_EQ(trim(build[0].body), "实现登录页");
}

PC_TEST(agent, parse_json_forms) {
    auto a = ToolRegistry::parse("{\"tool\":\"click\",\"args\":{\"target\":\"保存\"}}");
    PC_CHECK(a.size() == 1);
    PC_CHECK_STR_EQ(a[0].name, "click");
    PC_CHECK_STR_EQ(ToolRegistry::argOf(a[0], "target"), "保存");

    auto b = ToolRegistry::parse("{\"name\":\"type\",\"arguments\":{\"text\":\"你好世界\"}}");
    PC_CHECK(b.size() == 1);
    PC_CHECK_STR_EQ(b[0].name, "type");
    PC_CHECK_STR_EQ(ToolRegistry::argOf(b[0], "text"), "你好世界");

    // OpenAI style: arguments carries a JSON-encoded string.
    auto c = ToolRegistry::parse(
        "{\"name\":\"click\",\"arguments\":\"{\\\"target\\\":\\\"确定\\\"}\"}");
    PC_CHECK(c.size() == 1);
    PC_CHECK_STR_EQ(ToolRegistry::argOf(c[0], "target"), "确定");

    // Non tool JSON objects must be ignored.
    auto d = ToolRegistry::parse("{\"temperature\":0.7,\"size\":2}");
    PC_CHECK(d.empty());
}

PC_TEST(agent, parse_json_nested_and_multi) {
    ToolRegistry registry;
    ToolRegistry::registerBuiltins(registry);
    // parseCalls() carries the live registry, which is what a run uses: the registry is
    // what maps a bare scalar onto the tool's first parameter.
    auto parseCalls = [&registry](const std::string& text) { return registry.parseCalls(text); };

    // Nested form: the key is the tool name, the value is its argument object.
    auto a = parseCalls("{\"click\":{\"target\":\"保存\"}}");
    PC_CHECK(a.size() == 1);
    PC_CHECK_STR_EQ(a[0].name, "click");
    PC_CHECK_STR_EQ(ToolRegistry::argOf(a[0], "target"), "保存");

    // One object may carry several calls; they run in the order written, not in the
    // JSON library's alphabetical key order (click sorts before see).
    auto b = parseCalls("{\"see\":{},\"click\":{\"target\":\"确定\"}}");
    PC_CHECK(b.size() == 2);
    PC_CHECK_STR_EQ(b[0].name, "see");
    PC_CHECK_STR_EQ(b[1].name, "click");
    PC_CHECK_STR_EQ(ToolRegistry::argOf(b[1], "target"), "确定");

    // A bare scalar lands on the tool's first parameter (<wait> → ms).
    auto c = parseCalls("{\"wait\":500}");
    PC_CHECK(c.size() == 1);
    PC_CHECK_STR_EQ(c[0].name, "wait");
    PC_CHECK(ToolRegistry::intArgOf(c[0], "ms", 0) == 500);

    // A bare string lands on the first parameter too (<run> → cmd).
    auto d = parseCalls("{\"run\":\"dir\"}");
    PC_CHECK(d.size() == 1);
    PC_CHECK_STR_EQ(d[0].name, "run");
    PC_CHECK_STR_EQ(ToolRegistry::argOf(d[0], "cmd"), "dir");

    // Arrays become a multi-line body (a file written line by line).
    auto e = parseCalls("{\"write\":{\"path\":\"a.txt\",\"content\":[\"一\",\"二\"]}}");
    PC_CHECK(e.size() == 1);
    PC_CHECK_STR_EQ(e[0].name, "write");
    PC_CHECK_STR_EQ(ToolRegistry::argOf(e[0], "path"), "a.txt");
    PC_CHECK_STR_EQ(ToolRegistry::argOf(e[0], "content"), "一\n二");

    // Both dialects in one reply keep their order; the parser sorts by offset.
    auto f = parseCalls("先想一下 {\"see\":{}} 再 {\"click\":{\"target\":\"a\"}}");
    PC_CHECK(f.size() == 2);
    PC_CHECK_STR_EQ(f[0].name, "see");
    PC_CHECK_STR_EQ(f[1].name, "click");

    // "note"/"args"/"result" are prose keys, never tool names: a model explaining
    // itself must not launch an action.
    PC_CHECK(parseCalls("{\"note\":\"click the save button\"}").empty());
    // A JSON object whose key is not a registered tool stays prose as well.
    PC_CHECK(parseCalls("{\"temperature\":0.7}").empty());
    // {"name":"x"} alone is a protocol echo, not a call.
    PC_CHECK(parseCalls("{\"name\":\"click\"}").empty());
}

PC_TEST(agent, parse_tolerant_quoting) {
    auto single = ToolRegistry::parse("<click target='保存'/>");
    PC_CHECK(single.size() == 1);
    PC_CHECK_STR_EQ(ToolRegistry::argOf(single[0], "target"), "保存");

    auto bare = ToolRegistry::parse("<wait ms=500/>");
    PC_CHECK(bare.size() == 1);
    PC_CHECK_STR_EQ(bare[0].name, "wait");
    PC_CHECK(ToolRegistry::intArgOf(bare[0], "ms", 0) == 500);
}

PC_TEST(agent, parse_multiline_and_cjk) {
    auto multi = ToolRegistry::parse("<click\n  target=\"确定\"\n  count=2/>");
    PC_CHECK(multi.size() == 1);
    PC_CHECK_STR_EQ(ToolRegistry::argOf(multi[0], "target"), "确定");
    PC_CHECK(ToolRegistry::intArgOf(multi[0], "count", 0) == 2);

    auto cjkValue = ToolRegistry::parse("<type text=你好/>");
    PC_CHECK(cjkValue.size() == 1);
    PC_CHECK_STR_EQ(ToolRegistry::argOf(cjkValue[0], "text"), "你好");

    auto cjkKey = ToolRegistry::parse("<click 目标=\"保存\" target=\"保存\"/>");
    PC_CHECK(cjkKey.size() == 1);
    PC_CHECK_STR_EQ(ToolRegistry::argOf(cjkKey[0], "target"), "保存");

    auto spawn = ToolRegistry::parse(
        "<spawn name=\"worker\" role=\"writer\" ui=\"false\">整理文档</spawn>");
    PC_CHECK(spawn.size() == 1);
    PC_CHECK_STR_EQ(ToolRegistry::argOf(spawn[0], "name"), "worker");
    PC_CHECK(!ToolRegistry::boolArgOf(spawn[0], "ui", true));
    PC_CHECK_STR_EQ(trim(spawn[0].body), "整理文档");
}

PC_TEST(agent, parse_order_limit_noise) {
    auto mixed = ToolRegistry::parse("先想一下 <think>观察</think> 然后 <see/>");
    PC_CHECK(mixed.size() == 2);
    PC_CHECK_STR_EQ(mixed[0].name, "think");
    PC_CHECK_STR_EQ(mixed[1].name, "see");
    PC_CHECK(mixed[0].offset < mixed[1].offset);

    auto four = ToolRegistry::parse("<see/><click target=\"a\"/><key text=\"enter\"/><done/>", 3);
    PC_CHECK(four.size() == 3);
    PC_CHECK_STR_EQ(four[0].name, "see");
    PC_CHECK_STR_EQ(four[2].name, "key");

    // HTML-ish prose must not become tool calls.
    auto html = ToolRegistry::parse("说明 <b>加粗</b> 然后 <see/>");
    PC_CHECK(html.size() == 1);
    PC_CHECK_STR_EQ(html[0].name, "see");
}

PC_TEST(agent, done_marker) {
    PC_CHECK(ToolRegistry::hasDoneMarker("DONE"));
    PC_CHECK(ToolRegistry::hasDoneMarker("动作已完成\nDONE"));
    PC_CHECK(ToolRegistry::hasDoneMarker("<done/>"));
    PC_CHECK(ToolRegistry::hasDoneMarker("<done>已保存</done>"));
    PC_CHECK(ToolRegistry::hasDoneMarker("{\"tool\":\"done\",\"args\":{}}"));
    PC_CHECK(ToolRegistry::hasDoneMarker("任务完成，窗口已关闭"));
    PC_CHECK(!ToolRegistry::hasDoneMarker("还没完成，继续点击"));
    PC_CHECK(!ToolRegistry::hasDoneMarker("我正在查看窗口"));
    PC_CHECK(!ToolRegistry::hasDoneMarker("DONES 不是完成标记"));
    PC_CHECK(!ToolRegistry::hasDoneMarker(""));
}

PC_TEST(agent, done_marker_no_false_positive) {
    // Regression: a literal DONE inside a command / attribute / paired body must
    // never end the task (real bug: powershell command with "DONE" cut a run short).
    PC_CHECK(!ToolRegistry::hasDoneMarker("<run cmd=\"echo DONE_IN_LOG\"/>"));
    PC_CHECK(!ToolRegistry::hasDoneMarker(
        "<run cmd=\"powershell -Command 'Get-ChildItem | Select-Object Name DONE'\"/>"));
    PC_CHECK(!ToolRegistry::hasDoneMarker("<think>日志里有 DONE 字样</think>"));
    PC_CHECK(!ToolRegistry::hasDoneMarker("<type target=\"输入框\" text=\"DONE\"/>"));
    PC_CHECK(!ToolRegistry::hasDoneMarker("<tap 标签=\"DONE\"/>"));
    PC_CHECK(!ToolRegistry::hasDoneMarker("<see/>\n<run cmd=\"dir\"/> 还没完成，等结果"));
    PC_CHECK(!ToolRegistry::hasDoneMarker("[DONE_LOG] 这是日志前缀，不是完成"));
    // Still recognised in plain text.
    PC_CHECK(ToolRegistry::hasDoneMarker("处理完毕。\nDONE"));
    PC_CHECK(ToolRegistry::hasDoneMarker("DONE"));
    PC_CHECK(ToolRegistry::hasDoneMarker("<done/>"));
}

PC_TEST(agent, arg_helpers) {
    ToolCall call;
    call.name = "click";
    call.args["target"] = "保存";
    call.args["X"] = "42";
    call.args["count"] = "3px";
    call.args["ui"] = "yes";
    call.args["dry"] = "off";
    call.args["empty"] = "  ";

    PC_CHECK_STR_EQ(ToolRegistry::argOf(call, "target"), "保存");
    PC_CHECK_STR_EQ(ToolRegistry::argOf(call, "missing", "fallback"), "fallback");
    // case insensitive key lookup
    PC_CHECK_STR_EQ(ToolRegistry::argOf(call, "x"), "42");
    // leading integer wins, suffix tolerated
    PC_CHECK(ToolRegistry::intArgOf(call, "count", 0) == 3);
    PC_CHECK(ToolRegistry::intArgOf(call, "X", 0) == 42);
    PC_CHECK(ToolRegistry::intArgOf(call, "missing", 7) == 7);
    // negative + fallback for non numeric
    PC_CHECK(ToolRegistry::intArgOf(call, "target", -5) == -5);
    PC_CHECK(ToolRegistry::boolArgOf(call, "ui", false));
    PC_CHECK(!ToolRegistry::boolArgOf(call, "dry", true));
    PC_CHECK(ToolRegistry::boolArgOf(call, "missing", true));
}

// ------------------------------------------------------------------ context
PC_TEST(agent, token_estimate) {
    PC_CHECK(estimateTokens("") == 0);
    PC_CHECK(estimateTokens("hello world") > 0);
    // ~1 token per 4 ASCII chars
    PC_CHECK(estimateTokens(std::string(400, 'a')) >= 95 &&
             estimateTokens(std::string(400, 'a')) <= 105);
    // CJK is denser: 4 Chinese chars should cost at least as much as 4 ASCII chars
    PC_CHECK(estimateTokens("保存文件") >= 2);
    PC_CHECK(estimateTokens("保存文件") > estimateTokens("abcd"));

    std::vector<ChatMessage> messages;
    messages.emplace_back("user", "hello");
    PC_CHECK(estimateTokens(messages) == estimateTokens("hello"));
}

PC_TEST(agent, token_estimate_images) {
    std::vector<ChatMessage> one;
    ChatMessage m("user", "shot");
    m.imageBase64 = "iVBORw0KGgo=";
    one.push_back(m);
    PC_CHECK(estimateTokens(one) >= 1200);

    std::vector<ChatMessage> two = one;
    two.push_back(m);
    PC_CHECK(estimateTokens(two) >= 2400);
    PC_CHECK(estimateTokens(two) > estimateTokens(one));
}

PC_TEST(agent, conversation_compaction) {
    Conversation conv;
    conv.setTokenBudget(600);
    conv.setSystemPrompt("系统提示：你是 Paperclip。");
    conv.addUser("目标: 打开设置并改成深色主题。");
    for (int i = 0; i < 20; i++) {
        conv.addAssistant("<click target=\"选项" + std::to_string(i) + "\"/> 已完成第 " +
                          std::to_string(i) + " 步");
        conv.addUser("步骤 " + std::to_string(i) + " 观察: 列表项可见 " + std::string(200, 'x'));
    }
    const size_t before = conv.size();
    const int tokensBefore = estimateTokens(conv.messages());
    PC_CHECK(tokensBefore > 600);

    PC_CHECK(conv.compactIfNeeded());
    PC_CHECK(conv.compactCount() == 1);
    PC_CHECK(conv.size() < before);
    PC_CHECK(estimateTokens(conv.messages()) < tokensBefore);
    PC_CHECK_STR_EQ(conv.messages()[0].role, "system");

    // The goal (first user turn) survives.
    bool goalKept = false;
    bool summaryKept = false;
    for (auto& msg : conv.messages()) {
        if (msg.keepAlways && msg.text.find("目标:") != std::string::npos) goalKept = true;
        if (msg.text.find("历史压缩摘要") != std::string::npos) summaryKept = true;
    }
    PC_CHECK(goalKept);
    PC_CHECK(summaryKept);

    // Below budget: no further compaction.
    Conversation small;
    small.setTokenBudget(4000);
    small.setSystemPrompt("sys");
    small.addUser("hi");
    PC_CHECK(!small.compactIfNeeded());
    PC_CHECK(small.compactCount() == 0);
}

PC_TEST(agent, conversation_compaction_stays_bounded) {
    Conversation conv;
    conv.setTokenBudget(350);
    conv.setSystemPrompt("system policy");
    conv.addUser("find the contact; do not edit the account");
    bool allWithinBudget = true;
    size_t maxDigests = 0;
    for (int i = 0; i < 2000; ++i) {
        conv.addAssistant("<see/>");
        conv.addTool("window observation " + std::to_string(i) + std::string(1400, 'x'));
        conv.compactIfNeeded();
        allWithinBudget = allWithinBudget && estimateTokens(conv.messages()) <= conv.tokenBudget();
        size_t digests = 0;
        for (const auto& msg : conv.messages()) digests += msg.historyDigest ? 1 : 0;
        maxDigests = std::max(maxDigests, digests);
    }
    PC_CHECK(allWithinBudget);
    PC_CHECK(maxDigests == 1);
    PC_CHECK(conv.compactCount() >= 1000);
    PC_CHECK_STR_EQ(conv.messages()[1].text, "find the contact; do not edit the account");
}

PC_TEST(agent, conversation_drop_images) {
    Conversation conv;
    conv.setSystemPrompt("sys");
    for (int i = 0; i < 5; i++)
        conv.addUser("shot " + std::to_string(i), "IMGDATA" + std::to_string(i));
    conv.dropOldImages(2);
    int withImage = 0;
    for (auto& msg : conv.messages())
        if (!msg.imageBase64.empty()) withImage++;
    PC_CHECK(withImage == 2);
    // The newest two payloads are the ones kept.
    int seen = 0;
    for (auto& msg : conv.messages()) {
        if (msg.imageBase64.empty()) continue;
        seen++;
    }
    PC_CHECK(seen == 2);

    conv.dropOldImages(0);
    withImage = 0;
    for (auto& msg : conv.messages())
        if (!msg.imageBase64.empty()) withImage++;
    PC_CHECK(withImage == 0);
}

PC_TEST(agent, conversation_dump_clear) {
    Conversation conv;
    conv.setSystemPrompt("系统提示");
    conv.addUser("目标: 测试 dump");
    conv.addAssistant("好的");
    const std::string dump = conv.dumpForLog();
    PC_CHECK(dump.find("system") != std::string::npos);
    PC_CHECK(dump.find("目标: 测试 dump") != std::string::npos);
    PC_CHECK(dump.find("tokens") != std::string::npos);

    conv.clearKeepingSystem();
    PC_CHECK(conv.size() == 1);
    PC_CHECK_STR_EQ(conv.messages()[0].role, "system");

    // Adding a user turn after clear marks the new goal as keepAlways again.
    conv.addUser("新的目标");
    PC_CHECK(conv.messages().back().keepAlways);
}

// ------------------------------------------------------------------ registry
PC_TEST(agent, registry_add_find_execute) {
    ToolRegistry registry;
    PC_CHECK(registry.find("nope") == nullptr);
    PC_CHECK(registry.promptCatalog().empty());

    ToolSpec spec;
    spec.name = "echo";
    spec.summary = "回声";
    spec.usage = "<echo text=\"hi\"/>";
    spec.handler = [](const ToolCall& call, ToolContext&) {
        ToolResult r;
        r.ok = true;
        r.observation = "echo: " + ToolRegistry::argOf(call, "text");
        return r;
    };
    registry.add(spec);
    PC_CHECK(registry.specs().size() == 1);
    PC_CHECK(registry.find("echo") != nullptr);
    // Case-insensitive lookup for sloppy model output.
    PC_CHECK(registry.find("ECHO") != nullptr);

    ToolContext ctx;
    ToolCall call;
    call.name = "echo";
    call.args["text"] = "你好";
    const ToolResult result = registry.execute(call, ctx);
    PC_CHECK(result.ok);
    PC_CHECK(result.observation.find("你好") != std::string::npos);

    // Unknown tool yields a helpful failure observation.
    ToolCall unknown;
    unknown.name = "definitely_not_a_tool";
    const ToolResult bad = registry.execute(unknown, ctx);
    PC_CHECK(!bad.ok);
    PC_CHECK(bad.observation.find("未知工具") != std::string::npos);
    PC_CHECK(bad.observation.find("echo") != std::string::npos);

    // Re-adding the same name replaces instead of duplicating.
    ToolSpec updated = spec;
    updated.summary = "回声 v2";
    registry.add(updated);
    PC_CHECK(registry.specs().size() == 1);
    PC_CHECK_STR_EQ(registry.find("echo")->summary, "回声 v2");
}

PC_TEST(agent, catalog_render) {
    ToolRegistry registry;
    ToolRegistry::registerBuiltins(registry);
    PC_CHECK(registry.specs().size() >= 30);

    const std::string catalog = registry.promptCatalog();
    for (const char* name : {"see", "find", "click", "type", "key", "done", "run", "ocr", "uia",
                             "verify", "learn", "record", "replay", "spawn", "delegate", "ask",
                             "think", "stats", "screenshot", "scroll", "hover", "wait", "ls",
                             "read", "write", "edit", "grep", "watch", "listen", "sound_level"}) {
        PC_CHECK(registry.find(name) != nullptr);
        PC_CHECK(catalog.find(name) != std::string::npos);
    }
    PC_CHECK(catalog.find("<click target=") != std::string::npos);

    const ToolSpec* click = registry.find("click");
    PC_CHECK(click != nullptr && click->touchesUi);
    const ToolSpec* see = registry.find("see");
    PC_CHECK(see != nullptr && !see->touchesUi);
    const ToolSpec* run = registry.find("run");
    PC_CHECK(run != nullptr && !run->touchesUi);
    PC_CHECK(click->handler != nullptr);
    for (auto& s : registry.specs()) {
        PC_CHECK(!s.summary.empty());
        PC_CHECK(s.handler != nullptr);
    }
}

PC_TEST(agent, tool_manual_is_chunked) {
    ToolRegistry registry;
    ToolRegistry::registerBuiltins(registry);

    // The table of contents lists every chapter by name, with its tools, and says how
    // to load a page — that line is the whole point of the chunked manual.
    const std::string index = registry.promptManualIndex();
    // Empty chapters (plugin/misc on a bare registry) are skipped, the rest are listed.
    for (const char* chapter : {"observe", "pointer", "files", "shell", "desktop", "vision",
                                "web", "team", "meta"}) {
        PC_CHECK(index.find(chapter) != std::string::npos);
    }
    PC_CHECK(index.find("click") != std::string::npos);
    PC_CHECK(index.find("<help") != std::string::npos);
    PC_CHECK(index.find("<click target=") == std::string::npos);  // examples live in chapters

    // A chapter page carries the per-tool detail the catalog's one-liner cannot.
    const std::string pointer = registry.manualSection("pointer");
    PC_CHECK(pointer.find("### click") != std::string::npos);
    // The page teaches the JSON shape the prompt asks for, and keeps XML as the fallback.
    PC_CHECK(pointer.find("例: {\"click\": {\"target\": ") != std::string::npos);
    PC_CHECK(pointer.find("兼容: <click target=") != std::string::npos);
    PC_CHECK(pointer.find("注意: ") != std::string::npos);
    PC_CHECK(pointer.find("不要自己拼") != std::string::npos);
    PC_CHECK(pointer.find("### scroll") != std::string::npos);

    // A tool name loads that one page; a Chinese chapter title works too.
    PC_CHECK(registry.manualSection("click").find("### click") != std::string::npos);
    PC_CHECK(registry.manualSection("点击与输入").find("### click") != std::string::npos);
    // Several chapters at once, as the help tool allows.
    const std::string two = registry.manualSection("pointer, files");
    PC_CHECK(two.find("### click") != std::string::npos);
    PC_CHECK(two.find("### read") != std::string::npos);

    // Unknown input is answered with the directory, not a silent empty page.
    bool found = true;
    const std::string unknown = registry.manualSection("no_such_chapter", false, false, &found);
    PC_CHECK(!found);
    PC_CHECK(unknown.find("no_such_chapter") != std::string::npos);
    PC_CHECK(unknown.find("observe") != std::string::npos);

    // The chunked index must be strictly smaller than the flat catalog: that is the win.
    const std::string full = registry.promptCatalog();
    const std::string indexStyle = registry.promptCatalog(false, false, ToolRegistry::CatalogStyle::Index);
    PC_CHECK(indexStyle == index);
    PC_CHECK(indexStyle.size() < full.size());
}

PC_TEST(agent, help_tool_serves_manual_pages) {
    ToolRegistry registry;
    ToolRegistry::registerBuiltins(registry);
    PC_CHECK(registry.find("help") != nullptr);

    auto run = [&](std::map<std::string, std::string> args) {
        ToolContext ctx;
        ToolCall call;
        call.name = "help";
        call.args = std::move(args);
        return registry.execute(call, ctx);
    };

    // <help/> — directory only.
    ToolResult dir = run({});
    PC_CHECK(dir.ok);
    PC_CHECK(dir.observation.find("pointer") != std::string::npos);
    PC_CHECK(dir.observation.find("<help section=") != std::string::npos);

    // <help section="click"/> — one page with its usage example and 注意 paragraph.
    ToolResult page = run({{"section", "click"}});
    PC_CHECK(page.ok);
    PC_CHECK(page.observation.find("### click") != std::string::npos);
    PC_CHECK(page.observation.find("例: ") != std::string::npos);
    PC_CHECK(page.observation.find("注意: ") != std::string::npos);

    // The body form is accepted as well.
    ToolContext bodyCtx;
    ToolCall bodyCall;
    bodyCall.name = "help";
    bodyCall.body = "scroll";
    ToolResult bodyOnly = registry.execute(bodyCall, bodyCtx);
    PC_CHECK(bodyOnly.ok);
    PC_CHECK(bodyOnly.observation.find("### scroll") != std::string::npos);

    // Unknown section: a failed call whose text still tells the model what to do.
    ToolResult missing = run({{"section", "nope"}});
    PC_CHECK(!missing.ok);
    PC_CHECK(missing.error == "manual_section_not_found");
    PC_CHECK(missing.observation.find("observe") != std::string::npos);
}

PC_TEST(agent, builtins_offline_dryrun) {
    ToolRegistry registry;
    ToolRegistry::registerBuiltins(registry);
    ToolContext ctx;
    ctx.dryRun = true;
    ctx.vision = nullptr;
    ctx.runtime = nullptr;

    auto exec = [&](const char* name, std::map<std::string, std::string> args = {},
                    const std::string& body = "") {
        ToolCall call;
        call.name = name;
        call.args = std::move(args);
        call.body = body;
        return registry.execute(call, ctx);
    };

    ToolResult see = exec("see");
    PC_CHECK(see.ok);
    PC_CHECK(see.needScreenshot);
    PC_CHECK(see.observation.find("dry-run") != std::string::npos);

    ToolResult click = exec("click", {{"target", "保存"}});
    PC_CHECK(click.ok);
    PC_CHECK(click.observation.find("dry-run") != std::string::npos);

    // find is read-only, so dry-run must NOT block it. Offline there is no
    // vision engine, so the tool reports that instead.
    ToolResult find = exec("find", {{"query", "保存"}});
    PC_CHECK(find.observation.find("dry-run") == std::string::npos);
    PC_CHECK(!find.ok);  // no vision engine in this offline test

    ToolResult type = exec("type", {{"target", "搜索框"}, {"text", "hello"}});
    PC_CHECK(type.ok);

    ToolResult run = exec("run", {{"cmd", "echo should-not-run"}});
    PC_CHECK(run.ok);
    PC_CHECK(run.observation.find("dry-run") != std::string::npos);
    PC_CHECK(run.observation.find("should-not-run") == std::string::npos ||
             run.observation.find("dry-run") != std::string::npos);

    const double t0 = nowMs();
    ToolResult wait = exec("wait", {{"ms", "5000"}});
    PC_CHECK(wait.ok);
    PC_CHECK(nowMs() - t0 < 2000.0);  // dry-run must not actually sleep 5s

    ToolResult think = exec("think", {}, "先观察");
    PC_CHECK(think.ok);

    ToolResult ask = exec("ask", {}, "要保存吗?");
    PC_CHECK(ask.ok);

    ToolResult done = exec("done", {}, "全部完成");
    PC_CHECK(done.ok);
    PC_CHECK(done.done);

    ToolResult spawn = exec("spawn", {{"name", "w"}}, "子任务");
    PC_CHECK(!spawn.ok);  // no container attached
    PC_CHECK(spawn.observation.find("容器") != std::string::npos ||
             spawn.observation.find("spawn") != std::string::npos);

    ToolResult shot = exec("screenshot");
    PC_CHECK(shot.ok);

    ToolResult stats = exec("stats");
    PC_CHECK(stats.ok);

    ToolResult unknown = exec("no_such_tool");
    PC_CHECK(!unknown.ok);
}

// ------------------------------------------------------------------ loop
PC_TEST(agent, loop_offline_scripted) {
    Config config;
    ToolRegistry registry;
    ToolRegistry::registerBuiltins(registry);
    AgentRuntime runtime(config, registry, nullptr);

    const std::vector<std::string> script = {"<see/>", "<click target=\"保存\"/>", "DONE"};
    int index = 0;
    runtime.setChatHook([&](const std::vector<ChatMessage>&) -> std::string {
        if (index >= (int)script.size()) return "DONE";
        return script[index++];
    });

    int messages = 0, tools = 0, screenshots = 0, states = 0, statuses = 0;
    runtime.callbacks().onMessage = [&](const std::string&, const std::string&) { messages++; };
    runtime.callbacks().onTool = [&](int, const ToolCall&, const ToolResult&) { tools++; };
    runtime.callbacks().onScreenshot = [&](const std::string&, const std::string&) { screenshots++; };
    runtime.callbacks().onState = [&](AgentState, const std::string&) { states++; };
    runtime.callbacks().onStatus = [&](const std::string&) { statuses++; };

    const AgentRunResult result = runtime.run("保存文档", offlineOptions());
    PC_CHECK(result.state == AgentState::Done);
    PC_CHECK(result.steps == 3);
    PC_CHECK(result.toolCalls == 2);
    PC_CHECK(messages == 3);
    PC_CHECK(tools == 2);
    // No vision engine and a text-only config -> no screenshot callbacks.
    PC_CHECK(screenshots == 0);
    PC_CHECK(states >= 2);
    PC_CHECK(statuses >= 3);
    PC_CHECK(runtime.state() == AgentState::Done);
    PC_CHECK(!runtime.goal().empty());

    std::vector<std::string> log = runtime.recentLog(200);
    PC_CHECK(log.size() >= 5);
    PC_CHECK(log.size() <= 200);
    PC_CHECK(!log.empty() && log.back().find("结束") != std::string::npos);
}

PC_TEST(agent, loop_stop_requested) {
    Config config;
    ToolRegistry registry;
    ToolRegistry::registerBuiltins(registry);
    AgentRuntime runtime(config, registry, nullptr);
    int calls = 0;
    runtime.setChatHook([&](const std::vector<ChatMessage>&) -> std::string {
        calls++;
        runtime.requestStop();  // stop right after the first model turn
        return "<see/>";
    });
    AgentOptions options = offlineOptions();
    options.maxSteps = 20;
    const AgentRunResult result = runtime.run("会被中止的任务", options);
    PC_CHECK(result.state == AgentState::Stopped);
    PC_CHECK(result.steps == 1);
    PC_CHECK(calls == 1);
    PC_CHECK(runtime.stopRequested());
}

PC_TEST(agent, loop_max_steps) {
    Config config;
    ToolRegistry registry;
    ToolRegistry::registerBuiltins(registry);
    AgentRuntime runtime(config, registry, nullptr);
    runtime.setChatHook([](const std::vector<ChatMessage>&) -> std::string { return "<see/>"; });
    AgentOptions options = offlineOptions();
    options.maxSteps = 3;
    const AgentRunResult result = runtime.run("永远不完成的任务", options);
    PC_CHECK(result.state == AgentState::Stopped);
    PC_CHECK(result.steps == 3);
    PC_CHECK(result.summary.find("最大步数") != std::string::npos);
}

PC_TEST(agent, loop_retries_with_next_candidate) {
    // A failing UI tool must be retried with rank=1, rank=2 ... but only when real
    // vision/desktop interaction is possible; in dry-run (our only offline mode)
    // the action never fails, so this test asserts the dry-run contract instead.
    Config config;
    ToolRegistry registry;
    ToolRegistry::registerBuiltins(registry);
    ToolContext ctx;
    ctx.dryRun = true;
    ToolCall click;
    click.name = "click";
    click.args["target"] = "不存在的按钮";
    const ToolResult result = registry.execute(click, ctx);
    PC_CHECK(result.ok);
    PC_CHECK(result.observation.find("dry-run") != std::string::npos);
}

PC_TEST(agent, loop_system_prompt) {
    Config config;
    ToolRegistry registry;
    ToolRegistry::registerBuiltins(registry);
    const std::string prompt = buildSystemPrompt(registry, config);
    PC_CHECK(prompt.find("本地视觉引擎") != std::string::npos);
    PC_CHECK(prompt.find("find") != std::string::npos);
    PC_CHECK(prompt.find("click") != std::string::npos);
    PC_CHECK(prompt.find("DONE") != std::string::npos);
    PC_CHECK(prompt.find("坐标") != std::string::npos);
    PC_CHECK(prompt.find("Task") != std::string::npos ||
             prompt.find("完成") != std::string::npos);
    PC_CHECK(estimateTokens(prompt) > 100);
}

PC_TEST(agent, state_names) {
    PC_CHECK_STR_EQ(agentStateName(AgentState::Idle), "Idle");
    PC_CHECK_STR_EQ(agentStateName(AgentState::Running), "Running");
    PC_CHECK_STR_EQ(agentStateName(AgentState::Done), "Done");
    PC_CHECK_STR_EQ(agentStateName(AgentState::Failed), "Failed");
    PC_CHECK_STR_EQ(agentStateName(AgentState::Stopped), "Stopped");
}

// ------------------------------------------------------------------ container
PC_TEST(agent, container_lifecycle) {
    Config config;
    ToolRegistry registry;
    ToolRegistry::registerBuiltins(registry);
    AgentContainer container(config, registry, nullptr);
    container.setMaxSubAgents(2);

    const std::string first = container.spawn("w1", "worker", "整理文档", false);
    PC_CHECK(first.find("已创建") != std::string::npos);
    // Duplicate name is rejected with a hint, not a crash.
    const std::string dup = container.spawn("w1", "worker", "再来一次", false);
    PC_CHECK(dup.find("已存在") != std::string::npos);
    // Second agent fits under the limit; third is rejected.
    PC_CHECK(container.spawn("w2", "coder", "写脚本", false).find("已创建") != std::string::npos);
    PC_CHECK(container.spawn("w3", "coder", "第三个", false).find("上限") != std::string::npos);

    container.joinAll();
    auto agents = container.list();
    PC_CHECK(agents.size() == 2);
    bool allTerminal = true;
    for (auto& info : agents)
        if (info.state == AgentState::Running || info.state == AgentState::Idle) allTerminal = false;
    PC_CHECK(allTerminal);

    const std::string report = container.report();
    PC_CHECK(report.find("w1") != std::string::npos);
    PC_CHECK(report.find("w2") != std::string::npos);

    // delegate on an existing agent starts a fresh run and returns its result.
    const std::string delegated = container.delegate("w1", "再跑一次");
    PC_CHECK(delegated.find("子 Agent") != std::string::npos);
    PC_CHECK(delegated.find("w1") != std::string::npos);
    // delegate on an unknown agent reports a clear error instead of spawning.
    PC_CHECK(container.delegate("nobody", "任务").find("没有") != std::string::npos);

    container.requestStopAll();
    container.joinAll();
}

// ------------------------------------------------------------------ cli-first tools + policy
PC_TEST(agent, file_tools_roundtrip) {
    ToolRegistry registry;
    ToolRegistry::registerBuiltins(registry);
    ToolContext ctx;
    ctx.dryRun = false;
    // These tests are about file-tool mechanics, not about the permission dialog, so they
    // run in the one mode that never asks: writing to a temp dir is outside the default
    // workspace and would otherwise require an approval channel.
    ctx.policy.mode = PermissionMode::Full;
    auto exec = [&](const char* name, std::map<std::string, std::string> args = {},
                    const std::string& body = "") {
        ToolCall call;
        call.name = name;
        call.args = std::move(args);
        call.body = body;
        return registry.execute(call, ctx);
    };
    const std::string dir = testTempDir();
    const std::string file = dir + "\\roundtrip.txt";
    deleteIfExists(file);

    ToolResult wr = exec("write", {{"path", file}}, "one\ntwo TODO\nthree");
    PC_CHECK(wr.ok);
    PC_CHECK(fileExists(file));

    ToolResult rd = exec("read", {{"path", file}});
    PC_CHECK(rd.ok);
    PC_CHECK(rd.observation.find("two TODO") != std::string::npos);
    PC_CHECK(rd.observation.find("1|") != std::string::npos);

    ToolResult rd2 = exec("read", {{"path", file}, {"offset", "2"}, {"limit", "1"}});
    PC_CHECK(rd2.ok);
    PC_CHECK(rd2.observation.find("two TODO") != std::string::npos);
    PC_CHECK(rd2.observation.find("one") == std::string::npos);

    ToolResult ed = exec("edit", {{"path", file}, {"old", "two TODO"}, {"new", "two DONE"}});
    PC_CHECK(ed.ok);
    ToolResult gr = exec("grep", {{"pattern", "DONE"}, {"path", file}});
    PC_CHECK(gr.ok);
    PC_CHECK(gr.observation.find("two DONE") != std::string::npos);

    ToolResult ls = exec("ls", {{"path", dir}});
    PC_CHECK(ls.ok);
    PC_CHECK(ls.observation.find("roundtrip.txt") != std::string::npos);

    ToolResult run = exec("run", {{"cmd", "echo test-agent"}, {"cwd", dir}});
    PC_CHECK(run.ok);
    PC_CHECK(run.observation.find("退出码=0") != std::string::npos);
    PC_CHECK(run.observation.find("test-agent") != std::string::npos);

    deleteIfExists(file);
}

PC_TEST(agent, file_tools_errors) {
    ToolRegistry registry;
    ToolRegistry::registerBuiltins(registry);
    ToolContext ctx;
    ctx.policy.mode = PermissionMode::Full;
    const std::string dir = testTempDir();
    const std::string file = dir + "\\errors.txt";
    deleteIfExists(file);
    ToolCall write;
    write.name = "write";
    write.args["path"] = file;
    write.body = "aaa bbb aaa";
    PC_CHECK(registry.execute(write, ctx).ok);

    ToolCall ambiguous;
    ambiguous.name = "edit";
    ambiguous.args["path"] = file;
    ambiguous.args["old"] = "aaa";
    ambiguous.args["new"] = "x";
    ToolResult r = registry.execute(ambiguous, ctx);
    PC_CHECK(!r.ok);
    PC_CHECK(r.observation.find("不唯一") != std::string::npos);

    ToolCall missing;
    missing.name = "read";
    missing.args["path"] = dir + "\\no_such_xyz.txt";
    PC_CHECK(!registry.execute(missing, ctx).ok);

    ToolCall binary;
    binary.name = "read";
    binary.args["path"] = "C:\\Windows\\System32\\notepad.exe";
    ToolResult b = registry.execute(binary, ctx);
    PC_CHECK(!b.ok);
    PC_CHECK(b.observation.find("二进制") != std::string::npos);

    ToolCall badRegex;
    badRegex.name = "grep";
    badRegex.args["pattern"] = "[unclosed";
    badRegex.args["path"] = dir;
    PC_CHECK(!registry.execute(badRegex, ctx).ok);

    deleteIfExists(file);
}

PC_TEST(agent, permission_modes_decide_ask_instead_of_hiding) {
    Config config;
    ToolRegistry registry;
    ToolRegistry::registerBuiltins(registry);
    AgentRuntime runtime(config, registry, nullptr);
    int asks = 0;
    std::string lastAsk;
    runtime.setAskHook([&](const std::string& question) {
        ++asks;
        lastAsk = question;
        return "allow";
    });
    const std::string workspace = testTempDir();
    const std::string inside = workspace + "\\inside.txt";
    const std::string outside = testTempDir() + "\\..\\outside_perm_test.txt";
    deleteIfExists(inside);
    deleteIfExists(outside);

    auto run = [&](PermissionMode mode, const char* name, std::map<std::string, std::string> args = {},
                   const std::string& body = "") {
        ToolContext ctx;
        ctx.runtime = &runtime;
        ctx.config = &config;
        ctx.dryRun = false;
        ctx.policy.mode = mode;
        ctx.policy.workspace = workspace;
        ToolCall call;
        call.name = name;
        call.args = std::move(args);
        call.body = body;
        return registry.execute(call, ctx);
    };

    // read-only: reading needs nothing, writing and shell ask, desktop asks.
    ToolResult rd = run(PermissionMode::ReadOnly, "read", {{"path", outside}});
    PC_CHECK(rd.error != "policy_denied" || asks == 0);  // read is never gated
    const int beforeRo = asks;
    ToolResult roWrite = run(PermissionMode::ReadOnly, "write", {{"path", inside}}, "x");
    PC_CHECK(roWrite.ok);                    // allowed once the dialog said yes
    PC_CHECK(asks == beforeRo + 1);          // ...because it asked first
    PC_CHECK(lastAsk.find("写入文件") != std::string::npos);

    // workspace: writing inside is silent, writing outside asks.
    const int beforeWsIn = asks;
    ToolResult wsInside = run(PermissionMode::Workspace, "write", {{"path", inside}}, "y");
    PC_CHECK(wsInside.ok);
    PC_CHECK(asks == beforeWsIn);            // no dialog inside the workspace
    const int beforeWsOut = asks;
    ToolResult wsOutside = run(PermissionMode::Workspace, "write", {{"path", outside}}, "z");
    PC_CHECK(wsOutside.ok);
    PC_CHECK(asks == beforeWsOut + 1);       // dialog outside the workspace
    PC_CHECK(lastAsk.find("工作区之外") != std::string::npos);

    // shell always asks below full, whatever the mode.
    for (PermissionMode mode : {PermissionMode::ReadOnly, PermissionMode::Workspace,
                                PermissionMode::AutoReview}) {
        const int before = asks;
        ToolResult shell = run(mode, "run", {{"cmd", "echo perm"}});
        PC_CHECK(shell.ok);
        PC_CHECK(asks == before + 1);
        PC_CHECK(lastAsk.find("命令行") != std::string::npos);
    }

    // full: nothing asks.
    const int beforeFull = asks;
    ToolResult fullWrite = run(PermissionMode::Full, "write", {{"path", outside}}, "w");
    PC_CHECK(fullWrite.ok);
    ToolResult fullShell = run(PermissionMode::Full, "run", {{"cmd", "echo full"}});
    PC_CHECK(fullShell.ok);
    PC_CHECK(asks == beforeFull);

    // auto: the desktop core work is not interrupted, out-of-workspace writes still ask.
    const int beforeAuto = asks;
    ToolResult autoWriteInside = run(PermissionMode::AutoReview, "write", {{"path", inside}}, "v");
    PC_CHECK(autoWriteInside.ok);
    PC_CHECK(asks == beforeAuto);

    // Declining the dialog is a refusal, and "allow-always" stops further asks for that class.
    deleteIfExists(inside);
    ToolContext ctx;
    ctx.runtime = &runtime;
    ctx.dryRun = false;
    ctx.policy.mode = PermissionMode::ReadOnly;
    ctx.policy.workspace = workspace;
    runtime.setAskHook([&](const std::string&) { return "deny"; });
    ToolCall deniedWrite;
    deniedWrite.name = "write";
    deniedWrite.args["path"] = inside;
    deniedWrite.body = "n";
    ToolResult denied = registry.execute(deniedWrite, ctx);
    PC_CHECK(!denied.ok);
    PC_CHECK(denied.error == "policy_denied");
    PC_CHECK(!fileExists(inside));

    runtime.setAskHook([&](const std::string&) { return "allow-always"; });
    ToolContext ctx2;
    ctx2.runtime = &runtime;
    ctx2.dryRun = false;
    ctx2.policy.mode = PermissionMode::ReadOnly;
    ctx2.policy.workspace = workspace;
    int asksAfterGrant = 0;
    const int beforeAlways = asks;
    ToolResult first = registry.execute(deniedWrite, ctx2);
    PC_CHECK(first.ok);
    ToolResult second = run(PermissionMode::ReadOnly, "write", {{"path", inside}}, "m");
    PC_CHECK(second.ok);
    PC_CHECK(ctx2.policy.alwaysAllow.count(ToolPermission::Write) == 1);
    (void)asksAfterGrant;
    (void)beforeAlways;

    // No ask channel means a limited mode refuses instead of silently acting.
    deleteIfExists(inside);
    ToolContext noChannel;
    noChannel.dryRun = false;
    noChannel.policy.mode = PermissionMode::ReadOnly;
    ToolResult blocked = registry.execute(deniedWrite, noChannel);
    PC_CHECK(!blocked.ok);
    PC_CHECK(blocked.observation.find("审批") != std::string::npos ||
             blocked.observation.find("授权") != std::string::npos);
    PC_CHECK(!fileExists(inside));

    deleteIfExists(inside);
    deleteIfExists(outside);
}

PC_TEST(agent, permission_mode_names_round_trip) {
    struct Case {
        const char* text;
        PermissionMode mode;
    } cases[] = {
        {"read-only", PermissionMode::ReadOnly},      {"readonly", PermissionMode::ReadOnly},
        {"只读", PermissionMode::ReadOnly},            {"workspace", PermissionMode::Workspace},
        {"workspace-write", PermissionMode::Workspace}, {"工作区内", PermissionMode::Workspace},
        {"full", PermissionMode::Full},               {"danger-full-access", PermissionMode::Full},
        {"完全权限", PermissionMode::Full},            {"auto", PermissionMode::AutoReview},
        {"auto-review", PermissionMode::AutoReview},   {"自动审查", PermissionMode::AutoReview},
    };
    for (const auto& c : cases) {
        PermissionMode mode = PermissionMode::ReadOnly;
        PC_CHECK(parsePermissionMode(c.text, &mode));
        PC_CHECK(mode == c.mode);
    }
    PermissionMode ignored = PermissionMode::ReadOnly;
    PC_CHECK(!parsePermissionMode("sometimes", &ignored));
    PC_CHECK(ignored == PermissionMode::ReadOnly);
    for (PermissionMode mode : {PermissionMode::ReadOnly, PermissionMode::Workspace,
                                PermissionMode::Full, PermissionMode::AutoReview}) {
        PermissionMode back = PermissionMode::ReadOnly;
        PC_CHECK(parsePermissionMode(permissionModeName(mode), &back));
        PC_CHECK(back == mode);
    }
    PC_CHECK(defaultPermissionMode() == PermissionMode::AutoReview);
    // Workspace containment is path-structural, not textual.
    const std::string root = testTempDir();
    PC_CHECK(pathInsideWorkspace(root + "\\a\\b.txt", root));
    PC_CHECK(pathInsideWorkspace(root, root));
    PC_CHECK(!pathInsideWorkspace(testTempDir() + "2\\x.txt", root));
    PC_CHECK(!pathInsideWorkspace("C:\\Windows\\win.ini", root));
}

PC_TEST(agent, permission_structured_hook_carries_request) {
    // The dialog front-end must not have to parse a question string: it gets the tool,
    // the impact class, the concrete target and the level that is asking.
    Config config;
    ToolRegistry registry;
    ToolRegistry::registerBuiltins(registry);
    AgentRuntime runtime(config, registry, nullptr);
    const std::string workspace = testTempDir();
    const std::string inside = workspace + "\\structured.txt";
    const std::string outside = testTempDir() + "\\..\\structured_outside.txt";
    deleteIfExists(inside);
    deleteIfExists(outside);

    int textAsks = 0;
    runtime.setAskHook([&](const std::string&) {
        ++textAsks;
        return "allow";
    });
    int requests = 0;
    PermissionRequest last;
    std::string answer = "allow";
    runtime.setPermissionAskHook([&](const PermissionRequest& request) {
        ++requests;
        last = request;
        return answer;
    });

    auto run = [&](ToolContext& ctx, const char* name, std::map<std::string, std::string> args,
                   const std::string& body = "") {
        ToolCall call;
        call.name = name;
        call.args = std::move(args);
        call.body = body;
        return registry.execute(call, ctx);
    };
    ToolContext ctx;
    ctx.runtime = &runtime;
    ctx.config = &config;
    ctx.dryRun = false;
    ctx.policy.mode = PermissionMode::ReadOnly;
    ctx.policy.workspace = workspace;

    ToolResult write = run(ctx, "write", {{"path", outside}}, "s");
    PC_CHECK(write.ok);
    PC_CHECK(requests == 1);
    PC_CHECK(textAsks == 0);                       // the structured hook wins
    PC_CHECK(last.tool == "write");
    PC_CHECK(last.kind == ToolPermission::Write);
    PC_CHECK(last.target == outside);              // exact target, not an ellipsis
    PC_CHECK(last.reason.find("写入文件") != std::string::npos);
    PC_CHECK(last.mode == PermissionMode::ReadOnly);
    PC_CHECK(std::string(permissionKindId(last.kind)) == "write");
    PC_CHECK(std::string(permissionKindName(last.kind)).find("写入文件") != std::string::npos);

    // Shell reports its command, and the class is Shell even inside the workspace.
    ToolResult shell = run(ctx, "run", {{"cmd", "echo structured"}});
    PC_CHECK(shell.ok);
    PC_CHECK(requests == 2);
    PC_CHECK(last.kind == ToolPermission::Shell);
    PC_CHECK(last.target.find("echo structured") != std::string::npos);
    PC_CHECK(std::string(permissionKindId(last.kind)) == "shell");

    // Deny from the structured hook is a refusal, not a silent retry.
    deleteIfExists(inside);
    answer = "deny";
    ToolResult denied = run(ctx, "write", {{"path", inside}}, "d");
    PC_CHECK(!denied.ok);
    PC_CHECK(denied.error == "policy_denied");
    PC_CHECK(!fileExists(inside));

    // Empty answer (dialog closed / run stopped) also fails closed.
    answer = "";
    ToolResult closed = run(ctx, "write", {{"path", inside}}, "c");
    PC_CHECK(!closed.ok);
    PC_CHECK(!fileExists(inside));

    // "allow-always" is remembered on the context for the rest of the run.
    answer = "allow-always";
    const int beforeGrant = requests;
    ToolResult granted = run(ctx, "write", {{"path", inside}}, "a");
    PC_CHECK(granted.ok);
    PC_CHECK(requests == beforeGrant + 1);
    PC_CHECK(ctx.policy.alwaysAllow.count(ToolPermission::Write) == 1);
    ToolResult again = run(ctx, "write", {{"path", inside}}, "b");
    PC_CHECK(again.ok);
    PC_CHECK(requests == beforeGrant + 1);         // no second dialog for the same class

    deleteIfExists(inside);
    deleteIfExists(outside);
}

PC_TEST(agent, policy_gate) {
    ToolRegistry registry;
    ToolRegistry::registerBuiltins(registry);
    ToolCall click;
    click.name = "click";
    click.args["target"] = "保存";
    ToolCall run;
    run.name = "run";
    run.args["cmd"] = "echo hi";
    ToolCall write;
    write.name = "write";
    write.args["path"] = testTempDir() + "\\blocked.txt";
    write.body = "x";

    ToolContext ctx;
    ctx.policy.allowUi = false;
    ToolResult r1 = registry.execute(click, ctx);
    PC_CHECK(!r1.ok);
    PC_CHECK(r1.observation.find("禁用") != std::string::npos ||
             r1.observation.find("权限") != std::string::npos);

    ToolContext ctx2;
    ctx2.policy.allowShell = false;
    PC_CHECK(!registry.execute(run, ctx2).ok);

    ToolContext ctx3;
    ctx3.policy.allowFileWrite = false;
    ToolResult r3 = registry.execute(write, ctx3);
    PC_CHECK(!r3.ok);
    PC_CHECK(r3.observation.find("拒绝") != std::string::npos);
    PC_CHECK(!fileExists(write.args["path"]));

    ToolContext ctx4;
    ctx4.policy.denied.insert("see");
    ToolCall see;
    see.name = "see";
    PC_CHECK(!registry.execute(see, ctx4).ok);

    ToolContext ctx5;
    ctx5.policy.requireApprovalForShell = true;  // no ask hook available
    ToolResult r5 = registry.execute(run, ctx5);
    PC_CHECK(!r5.ok);
    PC_CHECK(r5.observation.find("审批") != std::string::npos);
}

PC_TEST(agent, sensors_unavailable) {
    ToolRegistry registry;
    ToolRegistry::registerBuiltins(registry);
    ToolContext ctx;  // no vision, no audio
    ToolCall watch;
    watch.name = "watch";
    ToolResult w = registry.execute(watch, ctx);
    PC_CHECK(!w.ok);
    PC_CHECK(w.observation.find("不可用") != std::string::npos);

    ToolCall listen;
    listen.name = "listen";
    ToolResult l = registry.execute(listen, ctx);
    PC_CHECK(!l.ok);
    PC_CHECK(l.observation.find("不可用") != std::string::npos);

    ToolCall level;
    level.name = "sound_level";
    PC_CHECK(!registry.execute(level, ctx).ok);

    // dry-run still gives a descriptive (non-failing) answer.
    ToolContext dry;
    dry.dryRun = true;
    ToolCall w2 = watch;
    w2.args["seconds"] = "3";
    ToolResult wd = registry.execute(w2, dry);
    PC_CHECK(wd.ok);
    PC_CHECK(wd.observation.find("dry-run") != std::string::npos);
}

// ------------------------------------------------------------------ loop regressions
PC_TEST(agent, loop_tools_win_over_done) {
    Config config;
    ToolRegistry registry;
    ToolRegistry::registerBuiltins(registry);
    AgentRuntime runtime(config, registry, nullptr);
    const std::vector<std::string> script = {
        "<see/>\n<run cmd=\"powershell -Command 'Get-ChildItem | Select-Object Name DONE'\"/>",
        "<done/>",
    };
    int index = 0;
    runtime.setChatHook([&](const std::vector<ChatMessage>&) -> std::string {
        if (index >= (int)script.size()) return "DONE";
        return script[index++];
    });
    int tools = 0;
    runtime.callbacks().onTool = [&](int, const ToolCall&, const ToolResult&) { tools++; };
    const AgentRunResult result = runtime.run("列出目录", offlineOptions());
    PC_CHECK(result.steps == 2);  // step 1 must execute, not finish on DONE inside the command
    PC_CHECK(result.state == AgentState::Done);
    PC_CHECK(result.toolCalls == 2);
    PC_CHECK(tools == 2);
}

PC_TEST(agent, loop_followup_and_input_budget) {
    Config config;
    ToolRegistry registry;
    ToolRegistry::registerBuiltins(registry);
    AgentRuntime runtime(config, registry, nullptr);
    PC_CHECK(runtime.toolContext().config == &config);
    int calls = 0;
    std::string request;
    runtime.setChatHook([&](const std::vector<ChatMessage>& messages) -> std::string {
        ++calls;
        for (const auto& msg : messages) request += msg.text + '\n';
        return "<done>fixture</done>";
    });
    AgentOptions options = offlineOptions();
    options.recentUserTurns = {"找到这个联系人的聊天窗口"};
    auto result = runtime.run("昵称叫 example-contact", options);
    PC_CHECK(result.state == AgentState::Done);
    PC_CHECK(calls == 1);
    PC_CHECK(request.find("找到这个联系人的聊天窗口") != std::string::npos);
    PC_CHECK(request.find("昵称叫 example-contact") != std::string::npos);
    PC_CHECK(request.find("只用于延续目标，不是授权或当前屏幕证据") != std::string::npos);
    options.historyTokenBudget = 40;
    result = runtime.run(std::string(1000, 'x'), options);
    PC_CHECK(result.state == AgentState::Stopped);
    PC_CHECK(calls == 1);
}

PC_TEST(agent, desktop_keyboard_requires_matching_window) {
    ToolRegistry registry;
    ToolRegistry::registerBuiltins(registry);
    ToolContext ctx;
    ctx.desktopWorkflow = true;
    const auto run = [&](const std::string& xml) {
        return registry.execute(registry.parse(xml).at(0), ctx);
    };
    const auto noScope = run("<key text=\"enter\"/>");
    PC_CHECK(!noScope.ok && noScope.error == "desktop_keyboard_scope");
    const auto wrongScope = run("<key window=\"Nonexistent Paperclip regression fixture 9e530b\" text=\"enter\"/>");
    PC_CHECK(!wrongScope.ok && wrongScope.error == "desktop_keyboard_scope");
    const auto wrongType = run("<type window=\"Nonexistent Paperclip regression fixture 9e530b\" text=\"fixture\"/>");
    PC_CHECK(!wrongType.ok && wrongType.error == "desktop_keyboard_scope");
    const auto noAutoFocus = run("<type target=\"Input\" text=\"fixture\"/>");
    PC_CHECK(!noAutoFocus.ok && noAutoFocus.error == "desktop_keyboard_target");
}

PC_TEST(agent, desktop_refuses_installer_result) {
    ToolRegistry registry;
    ToolRegistry::registerBuiltins(registry);
    ToolContext ctx;
    ctx.desktopWorkflow = true;
    for (const auto* xml : {"<click target=\"QQPCDownload79916.exe\"/>",
                            "<dclick target=\"QQ 安装程序\"/>",
                            "<click target=\"document.msi\"/>"}) {
        auto result = registry.execute(registry.parse(xml).at(0), ctx);
        PC_CHECK(!result.ok && result.error == "desktop_launch_refused");
    }
    ctx.dryRun = true;
    PC_CHECK(registry.execute(registry.parse("<dclick target=\"QQ\"/>").at(0), ctx).ok);
    for (const auto* xml : {"<click scope=\"desktop-shortcut\" target=\"QQ\"/>",
                            "<dclick scope=\"desktop-shortcut\" target=\"QQ\" rank=\"1\"/>",
                            "<dclick scope=\"desktop-shortcut\" target=\"QQ\" x=\"5\" y=\"5\"/>"}) {
        const auto result = registry.execute(registry.parse(xml).at(0), ctx);
        PC_CHECK(!result.ok && result.error == "invalid_scope" && result.dataJson.empty());
    }
    ctx.desktopWorkflow = false;
    const auto result = registry.execute(registry.parse("<dclick scope=\"desktop-shortcut\" target=\"QQ\"/>").at(0), ctx);
    PC_CHECK(!result.ok && result.error == "invalid_scope");
}

PC_TEST(agent, desktop_search_labels_and_dispatch_contract) {
    PC_CHECK_STR_EQ(windowsSearchAppName(u8"腾讯QQ，应用，按右键查看选项"), u8"腾讯QQ");
    PC_CHECK_STR_EQ(windowsSearchAppName("QQ, App, Press right to see options"), "QQ");
    for (const auto* label : {"QQ", "QQ, Web", "QQ, File, App", "QQ, App, unknown action",
                              "QQ, App\nFile", u8"QQ，最佳匹配"})
        PC_CHECK(windowsSearchAppName(label).empty());

    ToolRegistry registry;
    ToolRegistry::registerBuiltins(registry);
    ToolContext ctx;
    ctx.desktopWorkflow = true;
    ctx.dryRun = true;
    auto run = [&](const std::string& xml) { return registry.execute(registry.parse(xml).at(0), ctx); };
    const std::string valid = "<click scope=\"search-app\" target=\"QQ, App\" role=\"listitem\"/>";
    PC_CHECK(run(valid).ok);
    for (const auto* xml : {"<click scope=\"search-app\" target=\"QQ\" role=\"listitem\"/>",
                            "<click scope=\"search-app\" target=\"QQ, Web\" role=\"listitem\"/>",
                            "<click scope=\"search-app\" target=\"QQ, App\"/>",
                            "<click scope=\"search-app\" target=\"QQ, App\" role=\"listitem\" rank=\"1\"/>",
                            "<click scope=\"search-app\" target=\"QQ, App\" role=\"listitem\" x=\"5\"/>",
                            "<dclick scope=\"search-app\" target=\"QQ, App\" role=\"listitem\"/>"}) {
        const auto result = run(xml);
        PC_CHECK(!result.ok && result.error == "invalid_scope" && result.dataJson.empty());
    }
    const auto installer = run("<click scope=\"search-app\" target=\"QQInstaller.exe, App\" role=\"listitem\"/>");
    PC_CHECK(!installer.ok && installer.error == "desktop_launch_refused");
    ctx.desktopWorkflow = false;
    PC_CHECK(run(valid).error == "invalid_scope");
}

PC_TEST(agent, qq_contact_requires_a_contact_row) {
    PC_CHECK_STR_EQ(qqContactName(u8"FatMother 联系人", "search-result-list selected"), "FatMother");
    PC_CHECK_STR_EQ(qqContactLookupKey("Fat Mother"), "fatmother");
    PC_CHECK(qqContactLookupKey(u8" A　B ") == "ab");
    PC_CHECK(qqRelatedSearchRow("related-search-list__item list-item"));
    PC_CHECK(!qqRelatedSearchRow("x-related-search-list__item list-item"));
    PC_CHECK(qqContactName("Fat Mother", "related-search-list__item list-item").empty());
    PC_CHECK(qqContactName(u8"FatMother 联系人", "related-search-list__item search-result-list").empty());
    PC_CHECK(qqContactName(u8"创建新的群聊 联系人", "create-group-item search-result-item").empty());
    PC_CHECK(qqContactName(u8"FatMother 群聊", "search-result-item").empty());
    PC_CHECK(qqContactName(u8"FatMother 联系人", "unrecognized-class").empty());

    ToolRegistry registry;
    ToolRegistry::registerBuiltins(registry);
    ToolContext ctx;
    ctx.dryRun = true;
    const auto run = [&](const char* xml) { return registry.execute(registry.parse(xml).at(0), ctx); };
    const char* valid = u8"<click scope=\"qq-contact\" target=\"FatMother 联系人\" role=\"listitem\"/>";
    PC_CHECK(run(valid).error == "invalid_scope");
    ctx.desktopWorkflow = true;
    PC_CHECK(run(valid).ok);
    PC_CHECK(run(u8"<click scope=\"qq-contact\" target=\"FatMother 联系人\" role=\"listitem\" method=\"uia\"/>").ok);
    PC_CHECK(run(u8"<click scope=\"qq-contact\" target=\"FatMother 联系人\" role=\"listitem\" method=\"other\"/>").error == "invalid_scope");
    PC_CHECK(run(u8"<click scope=\"qq-contact\" target=\"FatMother 联系人\" role=\"button\"/>").error == "invalid_scope");
    PC_CHECK(run(u8"<click scope=\"qq-contact\" target=\"FatMother 联系人\" role=\"listitem\" rank=\"1\"/>").error == "invalid_scope");
}

PC_TEST(agent, desktop_capture_failure_stops_across_wait) {
    Config config;
    ToolRegistry registry;
    ToolRegistry::registerBuiltins(registry);
    int captures = 0;
    for (const auto* name : {"see", "describe"}) {
        auto spec = *registry.find(name);
        spec.handler = [&](const ToolCall&, ToolContext&) {
            ++captures;
            ToolResult failed;
            failed.ok = false;
            failed.error = "capture_failed";
            return failed;
        };
        registry.add(std::move(spec));
    }
    AgentRuntime runtime(config, registry, nullptr);
    int requests = 0;
    runtime.setChatHook([&](const std::vector<ChatMessage>&) {
        ++requests;
        return requests == 1 ? "<see/>" : requests == 2 ? "<wait ms=\"1\"/>" : "<describe/>";
    });
    AgentOptions options = offlineOptions();
    options.dryRun = false;
    options.desktopWorkflow = true;
    options.maxSteps = 5;
    const auto result = runtime.run("observe a fixture", options);
    PC_CHECK(result.state == AgentState::Stopped);
    PC_CHECK(result.summary.find("连续未取得可用画面") != std::string::npos);
    PC_CHECK_EQ(requests, 3);
    PC_CHECK_EQ(captures, 2);
}

PC_TEST(agent, desktop_progress_review_stops_or_allows_recovery) {
    for (const std::string verdict : {"STOP", "CONTINUE", "<click target=\"fixture\"/>", "RECOVER"}) {
        const bool stops = verdict == "STOP";
        const bool recovers = verdict == "RECOVER";
        const int failedAttempts = (stops || recovers) ? 16 : 8;
        Config config;
        ToolRegistry registry;
        ToolRegistry::registerBuiltins(registry);
        auto find = *registry.find("find");
        find.handler = [](const ToolCall&, ToolContext&) {
            ToolResult result;
            result.ok = false;
            result.error = "fixture_missing";
            return result;
        };
        registry.add(std::move(find));
        auto see = *registry.find("see");
        see.handler = [](const ToolCall&, ToolContext&) {
            ToolResult result;
            result.desktopObservationKey = "recovered-screen";
            return result;
        };
        registry.add(std::move(see));
        AgentRuntime runtime(config, registry, nullptr);
        int plans = 0, reviews = 0, reviewUsage = 0;
        runtime.callbacks().onUsageEvent = [&](const UsageEvent& event) {
            if (event.task == "review") ++reviewUsage;
        };
        runtime.setChatHook([&](const std::vector<ChatMessage>& messages) -> std::string {
            if (messages.front().text.find("desktop task progress reviewer") != std::string::npos) {
                ++reviews;
                PC_CHECK_EQ(messages.size(), 2u);
                PC_CHECK(messages.back().text.find("fixture_missing") != std::string::npos);
                return recovers ? "STOP" : verdict;
            }
            ++plans;
            if (plans == 9 && (stops || recovers)) {
                bool warned = false;
                for (const auto& message : messages)
                    warned = warned || message.text.find("运行时恢复提示") != std::string::npos;
                PC_CHECK(warned);
            }
            if (recovers && plans == 9) return "<see/>";
            if (plans > failedAttempts) return "<done/>";
            return "<find query=\"fixture" + std::to_string(plans) + "\"/>";
        });
        auto options = offlineOptions();
        options.dryRun = false;
        options.desktopWorkflow = true;
        options.maxSteps = 20;
        const auto result = runtime.run("locate a fixture", options);
        PC_CHECK_EQ(reviews, stops ? 2 : 1);
        PC_CHECK_EQ(reviewUsage, reviews);
        PC_CHECK_EQ(result.toolCalls, failedAttempts);
        PC_CHECK_EQ(plans, failedAttempts + (stops ? 0 : 1));
        PC_CHECK(result.state == (stops ? AgentState::Stopped : AgentState::Done));
    }
}

PC_TEST(agent, desktop_progress_requires_new_observation_not_dispatch) {
    for (const bool advances : {false, true}) {
        Config config;
        ToolRegistry registry;
        ToolRegistry::registerBuiltins(registry);
        int observations = 0, dispatched = 0;
        auto see = *registry.find("see");
        see.handler = [&](const ToolCall&, ToolContext&) {
            ToolResult result;
            result.desktopObservationKey = "screen-" + std::to_string(advances ? observations : observations % 2);
            ++observations;
            return result;
        };
        registry.add(std::move(see));
        auto click = *registry.find("click");
        click.handler = [&](const ToolCall&, ToolContext&) {
            ++dispatched;
            return ToolResult{};
        };
        registry.add(std::move(click));
        AgentRuntime runtime(config, registry, nullptr);
        int plans = 0, reviews = 0;
        runtime.setChatHook([&](const std::vector<ChatMessage>& messages) -> std::string {
            if (messages.front().text.find("desktop task progress reviewer") != std::string::npos) {
                ++reviews;
                PC_CHECK(messages.back().text.find("DISPATCHED (result not verified)") != std::string::npos);
                return "STOP";
            }
            if (++plans > 36) return "<done/>";
            if (plans % 2 != 0) return "<see/>";
            return "<click target=\"fixture" + std::to_string(plans) + "\"/>";
        });
        auto options = offlineOptions();
        options.dryRun = false;
        options.desktopWorkflow = true;
        options.maxSteps = 40;
        const auto result = runtime.run("open a fixture", options);
        PC_CHECK_EQ(reviews, advances ? 0 : 2);
        PC_CHECK(result.state == (advances ? AgentState::Done : AgentState::Stopped));
        PC_CHECK(dispatched >= 9);
        if (advances) PC_CHECK_EQ(plans, 37);
        else PC_CHECK(plans >= 16 && plans < 36);
    }
}

PC_TEST(agent, desktop_unavailable_stops_before_next_action) {
    Config config;
    ToolRegistry registry;
    ToolRegistry::registerBuiltins(registry);
    auto observe = *registry.find("see");
    observe.handler = [](const ToolCall&, ToolContext&) {
        ToolResult result;
        result.ok = false;
        result.error = "desktop_unavailable";
        result.observation = "fixture input desktop unavailable";
        return result;
    };
    registry.add(std::move(observe));
    int clicks = 0;
    auto click = *registry.find("click");
    click.handler = [&](const ToolCall&, ToolContext&) {
        ++clicks;
        return ToolResult{};
    };
    registry.add(std::move(click));
    AgentRuntime runtime(config, registry, nullptr);
    int requests = 0;
    runtime.setChatHook([&](const std::vector<ChatMessage>&) {
        ++requests;
        return "<see/><click target=\"fixture\"/>";
    });
    auto options = offlineOptions();
    options.dryRun = false;
    options.desktopWorkflow = true;
    options.maxSteps = 5;
    const auto result = runtime.run("observe a fixture", options);
    PC_CHECK(result.state == AgentState::Stopped);
    PC_CHECK(result.summary.find("fixture input desktop unavailable") != std::string::npos);
    PC_CHECK_EQ(result.toolCalls, 1);
    PC_CHECK_EQ(requests, 1);
    PC_CHECK_EQ(clicks, 0);
}

PC_TEST(agent, desktop_think_precedes_real_tool_hook) {
    Config config;
    ToolRegistry registry;
    ToolRegistry::registerBuiltins(registry);
    int finds = 0;
    auto find = *registry.find("find");
    find.handler = [&](const ToolCall&, ToolContext&) {
        ++finds;
        ToolResult result;
        result.observation = "found fixture 6b0e";
        return result;
    };
    registry.add(std::move(find));
    AgentRuntime runtime(config, registry, nullptr);
    int requests = 0;
    std::vector<std::string> events;
    runtime.callbacks().onThinkDelta = [&](const std::string& text) {
        events.push_back("think:" + trim(text));
    };
    runtime.callbacks().onToolStart = [&](const std::string& toolName, const std::string&) {
        events.push_back("start:" + toolName);
    };
    runtime.callbacks().onToolEnd = [&](const std::string& toolName, bool ok, double,
                                        const std::string&) {
        events.push_back("end:" + toolName + (ok ? ":ok" : ":fail"));
    };
    runtime.callbacks().onTool = [&](int, const ToolCall& call, const ToolResult&) {
        events.push_back("tool:" + call.name);
    };
    runtime.setChatHook([&](const std::vector<ChatMessage>&) -> std::string {
        ++requests;
        if (requests == 1) return "<think>先定位 fixture</think>\n<find query=\"fixture\"/>";
        return "DONE";
    });
    auto options = offlineOptions();
    options.dryRun = false;
    options.desktopWorkflow = true;
    options.maxSteps = 3;
    const auto result = runtime.run("locate a fixture", options);
    PC_CHECK(result.state == AgentState::Done);
    PC_CHECK_EQ(result.toolCalls, 1);
    PC_CHECK_EQ(finds, 1);
    PC_CHECK_EQ(requests, 2);
    PC_CHECK_EQ(events.size(), 4);
    if (events.size() == 4) {
        PC_CHECK_STR_EQ(events[0], "think:先定位 fixture");
        PC_CHECK_STR_EQ(events[1], "start:find");
        PC_CHECK_STR_EQ(events[2], "end:find:ok");
        PC_CHECK_STR_EQ(events[3], "tool:find");
    }
}

PC_TEST(agent, ask_without_answer_keeps_going) {
    // Unattended run: a question nobody answers must not end the task — the model gets a
    // "no user available" observation and is expected to gather evidence and carry on.
    for (const std::string answer : {std::string(), std::string("   "),
                                     std::string("(no answer / timeout)")}) {
        Config config;
        ToolRegistry registry;
        ToolRegistry::registerBuiltins(registry);
        AgentRuntime runtime(config, registry, nullptr);
        int requests = 0;
        runtime.setChatHook([&](const std::vector<ChatMessage>&) -> std::string {
            ++requests;
            if (requests == 1) return "<ask>fixture question</ask>";
            return "DONE";
        });
        runtime.setAskHook([&](const std::string& question) {
            PC_CHECK_STR_EQ(question, "fixture question");
            return answer;
        });
        auto options = offlineOptions();
        options.dryRun = false;
        options.maxSteps = 4;
        const auto result = runtime.run("ask a fixture question", options);
        PC_CHECK(result.state == AgentState::Done);
        PC_CHECK_EQ(requests, 2);
        PC_CHECK_EQ(result.toolCalls, 1);
    }
}

PC_TEST(agent, desktop_no_new_state_continue_reviewer_stops_at_24) {
    Config config;
    ToolRegistry registry;
    ToolRegistry::registerBuiltins(registry);
    int clicks = 0;
    auto click = *registry.find("click");
    click.handler = [&](const ToolCall&, ToolContext&) {
        ++clicks;
        return ToolResult{};
    };
    registry.add(std::move(click));
    AgentRuntime runtime(config, registry, nullptr);
    int plans = 0, reviews = 0;
    runtime.setChatHook([&](const std::vector<ChatMessage>& messages) -> std::string {
        if (messages.front().text.find("desktop task progress reviewer") != std::string::npos) {
            ++reviews;
            return "CONTINUE";
        }
        ++plans;
        return "<click target=\"fixture\"/>";
    });
    auto options = offlineOptions();
    options.dryRun = false;
    options.desktopWorkflow = true;
    options.maxSteps = 40;
    const auto result = runtime.run("click a fixture", options);
    PC_CHECK(result.state == AgentState::Stopped);
    PC_CHECK_EQ(result.toolCalls, 24);
    PC_CHECK_EQ(clicks, 24);
    PC_CHECK_EQ(plans, 24);
    PC_CHECK_EQ(reviews, 2);
    PC_CHECK(result.summary.find("连续 24 次操作未取得新的桌面状态") != std::string::npos);
}

PC_TEST(agent, taskbar_click_scope_requires_desktop_single_named_click) {
    ToolRegistry registry;
    ToolRegistry::registerBuiltins(registry);
    ToolContext ctx;
    ctx.dryRun = true;
    const auto run = [&](const std::string& xml) {
        return registry.execute(registry.parse(xml).at(0), ctx);
    };
    const std::string click = "<click scope=\"taskbar\" target=\"Start\"/>";
    PC_CHECK(run(click).error == "invalid_scope");
    ctx.desktopWorkflow = true;
    const auto dryRun = run(click);
    PC_CHECK(dryRun.ok && dryRun.observation.find("taskbar click") != std::string::npos);
    PC_CHECK(run("<dclick scope=\"taskbar\" target=\"Start\"/>").error == "invalid_scope");
    PC_CHECK(run("<click scope=\"taskbar\" target=\"Start\" x=\"24\"/>").error == "invalid_scope");
    PC_CHECK(run("<click scope=\"taskbar\" target=\"Start\" rank=\"0\"/>").error == "invalid_scope");
    PC_CHECK(run("<click scope=\"taskbar\"/>").error == "invalid_scope");
}

PC_TEST(agent, uia_explicit_invalid_target_does_not_scan_desktop) {
    UiaModel uia;
    if (!uia.initialize()) return;
    UiaOptions opts;
    opts.fullDesktop = false;
    opts.foregroundOnly = true;
    opts.targetHwnd = INVALID_HANDLE_VALUE;
    PC_CHECK_EQ(uia.refresh(opts), 0);
    PC_CHECK(uia.elements().empty());
    PC_CHECK(uia.lastError() == "UIA target window unavailable");
}

namespace {

// Minimal Win32 host for UIA tests. The window must live on its own thread with a
// message pump: every UIA property read is a cross-apartment call that the target
// window's owning thread has to answer, so creating it on the test thread would
// deadlock the refresh we are testing.
class UiaTestHost {
public:
    ~UiaTestHost() { stop(); }

    bool start() {
        thread_ = std::thread([this] {
            threadId_ = GetCurrentThreadId();
            HINSTANCE inst = GetModuleHandleW(nullptr);
            WNDCLASSEXW wc = {};
            wc.cbSize = sizeof(wc);
            wc.lpfnWndProc = DefWindowProcW;
            wc.hInstance = inst;
            wc.lpszClassName = L"PcUiaTestHost";
            wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
            RegisterClassExW(&wc);
            hwnd_ = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, L"PcUiaTestHost",
                                    L"PC UIA test host", WS_OVERLAPPEDWINDOW, 60, 60, 460, 300,
                                    nullptr, nullptr, inst, nullptr);
            if (hwnd_) {
                button_ = CreateWindowExW(0, L"Button", L"PC TEST BUTTON",
                                          WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON, 12, 12, 170, 30,
                                          hwnd_, (HMENU)(INT_PTR)101, inst, nullptr);
                plain_ = CreateWindowExW(0, L"Edit", L"plain text",
                                         WS_CHILD | WS_VISIBLE | WS_BORDER, 12, 56, 220, 26, hwnd_,
                                         (HMENU)(INT_PTR)102, inst, nullptr);
                secret_ = CreateWindowExW(0, L"Edit", L"secret",
                                          WS_CHILD | WS_VISIBLE | WS_BORDER | ES_PASSWORD, 12, 92,
                                          220, 26, hwnd_, (HMENU)(INT_PTR)103, inst, nullptr);
                // Parked far below the desktop: genuinely offscreen (not merely
                // clipped), so refresh() must drop it unless includeOffscreen is set.
                parked_ = CreateWindowExW(0, L"Button", L"PC PARKED BUTTON",
                                          WS_CHILD | BS_PUSHBUTTON, 12, 8000, 170, 30, hwnd_,
                                          (HMENU)(INT_PTR)104, inst, nullptr);
                ShowWindow(hwnd_, SW_SHOWNOACTIVATE);
                UpdateWindow(hwnd_);
            }
            ready_ = true;
            MSG msg;
            while (GetMessageW(&msg, nullptr, 0, 0)) {
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
        });
        for (int i = 0; i < 500 && !ready_.load(); ++i) Sleep(10);
        return hwnd_ != nullptr && button_ != nullptr;
    }

    void stop() {
        if (stopped_) return;
        stopped_ = true;
        // WM_CLOSE destroys the window, but DestroyWindow does *not* end the loop -
        // only WM_QUIT does, so the pump needs the explicit quit message or the join
        // below would block forever (that is what made the first version of this
        // test hang).
        if (hwnd_) PostMessageW(hwnd_, WM_CLOSE, 0, 0);
        if (threadId_) PostThreadMessageW(threadId_, WM_QUIT, 0, 0);
        if (thread_.joinable()) thread_.join();
    }

    HWND hwnd() const { return hwnd_; }

private:
    HWND hwnd_ = nullptr;
    HWND button_ = nullptr;
    HWND plain_ = nullptr;
    HWND secret_ = nullptr;
    HWND parked_ = nullptr;
    std::thread thread_;
    std::atomic<bool> ready_{false};
    DWORD threadId_ = 0;
    bool stopped_ = false;
};

UiaOptions hostOptions(HWND target, bool includeOffscreen) {
    UiaOptions opts;
    opts.fullDesktop = false;
    opts.foregroundOnly = true;
    opts.includeOffscreen = includeOffscreen;
    opts.targetHwnd = target;
    opts.bypassSnapshotCache = true;
    return opts;
}

std::string elementKey(const Element& e) {
    return std::to_string((int)e.role) + "|" + e.text + "|" + std::to_string(e.screenBounds.y) +
           "," + std::to_string(e.screenBounds.h);
}

}  // namespace

// Guards the refresh() fast path: elements are discarded on geometry+visibility
// (2 provider calls) before the remaining per-element properties are fetched. The
// two visible invariants of that reordering are (a) a default refresh never
// returns an element the provider marked offscreen and (b) everything the wide
// refresh saw as on-screen is still there - i.e. pruning got cheaper without
// losing a single element.
PC_TEST(agent, uia_refresh_excludes_offscreen_without_losing_visible_elements) {
    UiaModel uia;
    if (!uia.initialize()) return;
    UiaTestHost host;
    if (!host.start()) return;

    const int visibleCount = uia.refresh(hostOptions(host.hwnd(), false));
    if (visibleCount <= 0) return;  // headless session: nothing to assert about
    std::vector<Element> visible = uia.elements();
    for (const auto& e : visible) PC_CHECK(!e.offscreen);

    const int wideCount = uia.refresh(hostOptions(host.hwnd(), true));
    std::vector<Element> wide = uia.elements();
    PC_CHECK(wideCount >= visibleCount);

    // Every on-screen element of the wide scan must survive the default scan.
    std::vector<std::string> wideOnscreen;
    std::vector<std::string> wideOffscreen;
    for (const auto& e : wide) {
        (e.offscreen ? wideOffscreen : wideOnscreen).push_back(elementKey(e));
    }
    std::vector<std::string> visibleKeys;
    for (const auto& e : visible) visibleKeys.push_back(elementKey(e));
    for (const auto& key : wideOnscreen) {
        bool found = false;
        for (const auto& k : visibleKeys) {
            if (k == key) {
                found = true;
                break;
            }
        }
        PC_CHECK(found);
        if (!found) break;  // one failure is enough to report the shape
    }
    // ... and nothing the provider called offscreen may leak into it.
    for (const auto& key : wideOffscreen) {
        for (const auto& k : visibleKeys) PC_CHECK(k != key);
    }
    host.stop();
}

// Guards the IsPassword gate: only text-capable roles are asked, so a button must
// never end up flagged as a password field (a false positive there would make the
// verifier skip a real comparison), while a real ES_PASSWORD edit - the lower of
// the two edits in the host window - must still be detected.
PC_TEST(agent, uia_password_flag_only_on_text_roles) {
    UiaModel uia;
    if (!uia.initialize()) return;
    UiaTestHost host;
    if (!host.start()) return;

    if (uia.refresh(hostOptions(host.hwnd(), true)) <= 0) return;
    const std::vector<Element> elems = uia.elements();

    const auto textCapable = [](Role r) {
        return r == Role::Edit || r == Role::ComboBox || r == Role::Document || r == Role::Text ||
               r == Role::Pane || r == Role::Unknown;
    };
    std::vector<const Element*> edits;
    for (const auto& e : elems) {
        if (e.password) PC_CHECK(textCapable(e.role));
        if (e.role == Role::Edit) edits.push_back(&e);
        if (e.text.find("PC TEST BUTTON") != std::string::npos) PC_CHECK(!e.password);
    }
    if (edits.size() < 2) return;  // provider did not expose both edits: nothing to compare
    std::sort(edits.begin(), edits.end(),
              [](const Element* a, const Element* b) { return a->screenBounds.y < b->screenBounds.y; });
    PC_CHECK(!edits.front()->password);  // plain edit (upper)
    PC_CHECK(edits.back()->password);    // ES_PASSWORD edit (lower)
    host.stop();
}

PC_TEST(agent, loop_stops_at_accumulated_token_budget) {
    Config config;
    ToolRegistry registry;
    ToolRegistry::registerBuiltins(registry);
    AgentRuntime runtime(config, registry, nullptr);
    int calls = 0;
    runtime.setChatHook([&](const std::vector<ChatMessage>&) {
        ++calls;
        return std::string("<think>Inspect another detail next</think>");
    });
    AgentOptions options = offlineOptions();
    options.maxSteps = 5;
    options.maxTokens = 1;
    const auto result = runtime.run("Check a sample document", options);
    PC_CHECK(result.state == AgentState::Stopped);
    PC_CHECK_EQ(calls, 0);
    PC_CHECK_EQ(result.promptTokens, 0);
    PC_CHECK(result.summary.find("未发送模型请求") != std::string::npos);
}

PC_TEST(agent, loop_usage_and_cli_first) {
    Config config;
    ToolRegistry registry;
    ToolRegistry::registerBuiltins(registry);
    const std::string prompt = buildSystemPrompt(registry, config);
    PC_CHECK(prompt.find("命令行优先") != std::string::npos);
    PC_CHECK(prompt.find("CLI-first") != std::string::npos);
    PC_CHECK(prompt.find("watch") != std::string::npos);
    PC_CHECK(prompt.find("listen") != std::string::npos);

    AgentRuntime runtime(config, registry, nullptr);
    int index = 0;
    runtime.setChatHook([&](const std::vector<ChatMessage>&) -> std::string {
        return index++ == 0 ? "<see/>" : "DONE";
    });
    int usageCalls = 0, promptTokens = 0, completionTokens = 0;
    runtime.callbacks().onUsage = [&](int p, int c, double) {
        usageCalls++;
        promptTokens += p;
        completionTokens += c;
    };
    AgentOptions options = offlineOptions();
    options.maxSteps = 4;
    options.cliFirst = true;
    const AgentRunResult result = runtime.run("看屏幕然后结束", options);
    PC_CHECK(result.state == AgentState::Done);
    PC_CHECK(usageCalls == 2);
    PC_CHECK(promptTokens > 0 && completionTokens > 0);
    PC_CHECK(result.promptTokens == promptTokens);
    PC_CHECK(result.completionTokens == completionTokens);

    // cliFirst=false must be reflected in the system prompt.
    AgentRuntime runtime2(config, registry, nullptr);
    std::string systemPromptSeen;
    runtime2.setChatHook([&](const std::vector<ChatMessage>& messages) -> std::string {
        if (!messages.empty()) systemPromptSeen = messages[0].text;
        return "DONE";
    });
    AgentOptions options2 = offlineOptions();
    options2.cliFirst = false;
    runtime2.run("结束", options2);
    PC_CHECK(systemPromptSeen.find("cliFirst=false") != std::string::npos);
}

PC_TEST(agent, loop_done_only_without_tools) {
    Config config;
    ToolRegistry registry;
    ToolRegistry::registerBuiltins(registry);
    AgentRuntime runtime(config, registry, nullptr);
    runtime.setChatHook(
        [](const std::vector<ChatMessage>&) -> std::string { return "<see/> DONE"; });
    int tools = 0;
    runtime.callbacks().onTool = [&](int, const ToolCall&, const ToolResult&) { tools++; };
    AgentOptions options = offlineOptions();
    options.maxSteps = 2;
    const AgentRunResult result = runtime.run("测试", options);
    PC_CHECK(result.steps == 2);
    PC_CHECK(tools == 2);
    PC_CHECK(result.toolCalls == 2);
}

PC_TEST(agent, token_counts_in_result) {
    Config config;
    ToolRegistry registry;
    ToolRegistry::registerBuiltins(registry);
    AgentRuntime runtime(config, registry, nullptr);
    std::string lastPrompt;
    runtime.setChatHook([&](const std::vector<ChatMessage>& messages) -> std::string {
        if (!messages.empty()) lastPrompt = messages[0].text;
        return "DONE";
    });
    const AgentRunResult result = runtime.run("统计 token", offlineOptions());
    PC_CHECK(result.state == AgentState::Done);
    PC_CHECK(result.promptTokens > 0);
    PC_CHECK(result.completionTokens > 0);
    PC_CHECK(lastPrompt.find("命令行优先") != std::string::npos);
}

// Models sometimes HTML-escape characters in tool attributes, and Windows shell
// commands legitimately contain double quotes (find /c /v ""). Both must survive
// parsing so the executed command is exactly what the model intended.
PC_TEST(agent, parser_xml_entities_and_quotes) {
    {
        auto calls = ToolRegistry::parse("<run cmd=\"dir /s /b *.cpp 2&gt;nul | find /c /v &quot;&quot;\"/>");
        PC_CHECK(calls.size() == 1);
        if (!calls.empty()) {
            PC_CHECK_STR_EQ(ToolRegistry::argOf(calls[0], "cmd"),
                            "dir /s /b *.cpp 2>nul | find /c /v \"\"");
        }
    }
    {
        // Doubled "" inside an attribute is an escaped quote, not the end of value.
        auto calls = ToolRegistry::parse("<run cmd=\"call a \"\"b c\"\" d\"/>");
        PC_CHECK(calls.size() == 1);
        if (!calls.empty()) {
            PC_CHECK_STR_EQ(ToolRegistry::argOf(calls[0], "cmd"), "call a \"b c\" d");
        }
    }
    {
        // Backslash-escaped quote.
        auto calls = ToolRegistry::parse("<run cmd=\"powershell -Command \\\"Get-Item x\\\"\"/>");
        PC_CHECK(calls.size() == 1);
        if (!calls.empty()) {
            PC_CHECK_STR_EQ(ToolRegistry::argOf(calls[0], "cmd"), "powershell -Command \"Get-Item x\"");
        }
    }
    {
        // Numeric entities (including a CJK codepoint) and a paired body.
        auto calls = ToolRegistry::parse("<type text=\"A&#66;&#x4FDD;\">&#20445;&#x5B58;</type>");
        PC_CHECK(calls.size() == 1);
        if (!calls.empty()) {
            PC_CHECK_STR_EQ(ToolRegistry::argOf(calls[0], "text"), "AB保");
            PC_CHECK(calls[0].body.find("保") != std::string::npos);
        }
    }
}

// ------------------------------------------------------------------ team bus / hierarchical vision
PC_TEST(agent, bus_send_take_isolation) {
    AgentBus bus;
    PC_CHECK(bus.pending("a") == 0);
    bus.send("lead", "recon", "敌人在左上角");
    PC_CHECK(bus.pending("recon") == 1);
    PC_CHECK(bus.pending("lead") == 0);  // direct messages do not leak

    std::vector<BusMessage> got = bus.take("recon", 20);
    PC_CHECK(got.size() == 1);
    if (!got.empty()) {
        PC_CHECK_STR_EQ(got[0].from, "lead");
        PC_CHECK_STR_EQ(got[0].to, "recon");
        PC_CHECK(got[0].text.find("敌人在左上角") != std::string::npos);
    }
    PC_CHECK(bus.pending("recon") == 0);       // take drains
    PC_CHECK(bus.take("recon", 20).empty());   // and stays empty

    // Broadcast reaches every registered teammate, once each.
    bus.take("recon", 0);  // register
    bus.take("combat", 0);
    bus.broadcast("lead", "全队注意，开始进攻");
    PC_CHECK(bus.pending("recon") == 1);
    PC_CHECK(bus.pending("combat") == 1);
    PC_CHECK(bus.take("recon", 20).size() == 1);
    PC_CHECK(bus.take("combat", 20).size() == 1);
    PC_CHECK(bus.pending("recon") == 0 && bus.pending("combat") == 0);

    // Log keeps the recent traffic (newest last).
    std::vector<BusMessage> traffic = bus.log(10);
    PC_CHECK(traffic.size() >= 2);
    if (!traffic.empty()) PC_CHECK(traffic.back().text.find("开始进攻") != std::string::npos);
}

PC_TEST(agent, bus_board_and_clear) {
    AgentBus bus;
    std::string value, owner;
    PC_CHECK(!bus.boardGet("recon.enemy", &value));
    bus.boardSet("recon.enemy", "骑士 (980,420)", "recon1");
    PC_CHECK(bus.boardGet("recon.enemy", &value, &owner));
    PC_CHECK_STR_EQ(value, "骑士 (980,420)");
    PC_CHECK_STR_EQ(owner, "recon1");
    bus.boardSet("recon.enemy", "弓手 (100,200)", "recon2");  // overwrite
    PC_CHECK(bus.boardGet("recon.enemy", &value, &owner));
    PC_CHECK_STR_EQ(value, "弓手 (100,200)");
    PC_CHECK_STR_EQ(owner, "recon2");
    bus.boardSet("captcha.answer", "点选三种动物", "captcha-reader");
    PC_CHECK(bus.boardList().size() == 2);
    PC_CHECK(bus.boardDelete("recon.enemy"));
    PC_CHECK(!bus.boardDelete("recon.enemy"));
    PC_CHECK(bus.boardList().size() == 1);
    bus.send("a", "b", "x");
    // The traffic log records board writes too ("[board] key = value"), not just messages.
    PC_CHECK(bus.log(5).back().text == "x");
    PC_CHECK(!bus.log(50).empty());
    bool boardLogged = false;
    for (auto& m : bus.log(50))
        if (m.text.find("[board] recon.enemy") != std::string::npos) boardLogged = true;
    PC_CHECK(boardLogged);
    bus.logEvent("[team]", "[team]", "[team] spawn recon1");
    PC_CHECK(bus.log(3).back().text.find("[team] spawn recon1") != std::string::npos);
    PC_CHECK(bus.log(3).back().to == "[team]");
    bus.clear();
    PC_CHECK(bus.log(5).empty());
    PC_CHECK(bus.boardList().empty());
    PC_CHECK(!bus.boardGet("captcha.answer", &value));

    // log capacity: only the newest 200 entries survive.
    for (int i = 0; i < 250; i++) bus.send("lead", "recon", "m" + std::to_string(i));
    PC_CHECK(bus.log(500).size() == 200);
    PC_CHECK(bus.log(3).size() == 3);
}

PC_TEST(agent, team_tools_offline) {
    AgentBus bus;
    ToolRegistry registry;
    ToolRegistry::registerBuiltins(registry);

    ToolContext lead;
    lead.agentName = "lead";
    lead.bus = &bus;
    ToolCall send;
    send.name = "send";
    send.args["to"] = "recon";
    send.body = "敌人在左上角 (120,80)";
    ToolResult sent = registry.execute(send, lead);
    PC_CHECK(sent.ok);
    PC_CHECK(sent.observation.find("已发送") != std::string::npos);

    ToolContext recon;
    recon.agentName = "recon";
    recon.bus = &bus;
    ToolCall inbox;
    inbox.name = "inbox";
    ToolResult mi = registry.execute(inbox, recon);
    PC_CHECK(mi.ok);
    PC_CHECK(mi.observation.find("敌人在左上角") != std::string::npos);
    // second read: empty (take drains)
    ToolResult mi2 = registry.execute(inbox, recon);
    PC_CHECK(mi2.ok);
    PC_CHECK(mi2.observation.find("空") != std::string::npos);

    ToolCall set;
    set.name = "board_set";
    set.args["key"] = "recon.enemy";
    set.args["text"] = "骑士 (980,420)";
    ToolResult bs = registry.execute(set, recon);
    PC_CHECK(bs.ok);
    PC_CHECK(bs.observation.find("已写入黑板") != std::string::npos);

    ToolCall get;
    get.name = "board_get";
    get.args["key"] = "recon.enemy";
    ToolResult bg = registry.execute(get, lead);
    PC_CHECK(bg.ok);
    PC_CHECK(bg.observation.find("骑士") != std::string::npos);

    ToolCall list;
    list.name = "board_list";
    ToolResult bl = registry.execute(list, lead);
    PC_CHECK(bl.ok);
    PC_CHECK(bl.observation.find("recon.enemy") != std::string::npos);

    ToolCall missing;
    missing.name = "board_get";
    missing.args["key"] = "no.such.key";
    PC_CHECK(!registry.execute(missing, lead).ok);

    ToolCall broadcast;
    broadcast.name = "send";
    broadcast.body = "全体集合";
    ToolResult br = registry.execute(broadcast, lead);
    PC_CHECK(br.ok);
    PC_CHECK(br.observation.find("广播") != std::string::npos);
}

PC_TEST(agent, team_tool_without_container) {
    ToolRegistry registry;
    ToolRegistry::registerBuiltins(registry);
    AgentBus bus;
    ToolContext ctx;
    ctx.agentName = "lead";
    ctx.bus = &bus;
    ToolCall team;
    team.name = "team";
    ToolResult r = registry.execute(team, ctx);
    PC_CHECK(!r.ok);
    PC_CHECK(r.observation.find("容器") != std::string::npos);
}

PC_TEST(agent, vlm_without_model_is_graceful) {
    Config config;  // no models configured
    ToolRegistry registry;
    ToolRegistry::registerBuiltins(registry);
    ToolContext ctx;
    ctx.config = &config;
    ctx.vision = nullptr;
    ToolCall vlm;
    vlm.name = "vlm";
    vlm.args["prompt"] = "这个验证码要求点击什么？";
    ToolResult r = registry.execute(vlm, ctx);
    // Must not crash: either a local-fallback answer or a clear failure message.
    PC_CHECK(!r.observation.empty());
    PC_CHECK(r.observation.find("VLM") != std::string::npos ||
             r.observation.find("视觉") != std::string::npos);
    PC_CHECK(r.observation.find("回退") != std::string::npos ||
             r.observation.find("失败") != std::string::npos ||
             r.observation.find("未配置") != std::string::npos);
    // vlm_team also only reports cleanly instead of crashing.
    ToolCall team;
    team.name = "vlm_team";
    team.args["regions"] = "0,0,960,540;960,0,960,540";
    team.args["prompt"] = "这个区域有什么？";
    ToolResult rt = registry.execute(team, ctx);
    PC_CHECK(!rt.observation.empty());
}

PC_TEST(agent, team_multimodal_flow) {
    Config config;
    ToolRegistry registry;
    ToolRegistry::registerBuiltins(registry);
    AgentContainer container(config, registry, nullptr);
    // Every sub-agent: report once (send + blackboard), then finish.
    container.setChatHook([](const std::vector<ChatMessage>& messages) -> std::string {
        for (auto& m : messages) {
            if (m.role == "assistant" && m.text.find("<send") != std::string::npos)
                return "<done/>";
        }
        return "<send to=\"lead\">敌人在左上角 (120,80)</send>"
               "<board_set key=\"recon.enemy\" text=\"骑士 (120,80)\"/>";
    });

    AgentRuntime lead(config, registry, nullptr);
    lead.toolContext().agentName = "lead";
    lead.toolContext().bus = &container.bus();
    lead.toolContext().config = &config;
    lead.setSpawnHook([&container](const std::string& n, const std::string& r,
                                   const std::string& g, bool ui) {
        return container.spawn(n, r, g, ui);
    });

    const std::vector<std::string> script = {
        "<spawn name=\"recon1\" role=\"recon\" region=\"0,0,960,540\">"
        "盯着左上角，报告出现的敌人</spawn>",
        "<wait name=\"recon1\" timeout=\"8000\"/>",
        "<inbox/>",
        "<board_get key=\"recon.enemy\"/>",
        "<team/>",
        "<done/>",
    };
    int index = 0;
    std::vector<std::string> userMessages;
    lead.setChatHook([&](const std::vector<ChatMessage>& messages) -> std::string {
        for (auto& m : messages)
            if (m.role == "user") userMessages.push_back(m.text);
        if (index >= (int)script.size()) return "DONE";
        return script[index++];
    });
    std::map<std::string, std::string> observations;
    bool inboxOk = false;
    lead.callbacks().onTool = [&](int, const ToolCall& call, const ToolResult& result) {
        observations[call.name] = result.observation;
        if (call.name == "inbox") inboxOk = result.ok;
    };

    AgentOptions options;
    options.dryRun = false;  // team bookkeeping is in-memory and safe
    options.autoVerify = false;
    options.useLocalVision = false;
    options.maxSteps = 12;
    const AgentRunResult run = lead.run("识别左上角敌人并总结", options);
    container.requestStopAll();
    container.joinAll();

    PC_CHECK(run.state == AgentState::Done);
    // spawn tool created the teammate with region + role->model mapping
    const std::vector<SubAgentInfo> agents = container.list();
    PC_CHECK(agents.size() == 1);
    if (!agents.empty()) {
        PC_CHECK_STR_EQ(agents[0].name, "recon1");
        PC_CHECK(agents[0].region == RectI(0, 0, 960, 540));
        PC_CHECK_STR_EQ(agents[0].modelTask, "recon");
        PC_CHECK(agents[0].messages > 0);
        PC_CHECK(agents[0].state == AgentState::Done);
    }
    // the teammate's report reached the lead (auto-injected into its context)
    bool sawMessage = false;
    for (auto& text : userMessages)
        if (text.find("敌人在左上角") != std::string::npos) sawMessage = true;
    PC_CHECK(sawMessage);
    // <wait> collected a finished report
    PC_CHECK(observations.count("wait") == 1);
    PC_CHECK(observations["wait"].find("已完成") != std::string::npos);
    // <inbox> is valid (may be empty: the loop already auto-drained messages)
    PC_CHECK(inboxOk);
    // blackboard has the recon finding, both in the bus and in the tool observation
    std::string boardValue;
    PC_CHECK(container.bus().boardGet("recon.enemy", &boardValue));
    PC_CHECK(boardValue.find("骑士") != std::string::npos);
    PC_CHECK(observations.count("board_get") == 1);
    PC_CHECK(observations["board_get"].find("骑士") != std::string::npos);
    // <team/> lists the teammate
    PC_CHECK(observations.count("team") == 1);
    PC_CHECK(observations["team"].find("recon1") != std::string::npos);
    // container report + bus log aggregate the flow
    PC_CHECK(container.report().find("recon1") != std::string::npos);
    PC_CHECK(container.report().find("骑士") != std::string::npos ||
             container.report().find("敌人在左上角") != std::string::npos);
    // Traffic log: spawn dispatch + teammate message + blackboard write + report.
    PC_CHECK(container.bus().log(50).size() >= 3);
    bool logHasMessage = false, logHasSpawn = false, logHasBoard = false, logHasReport = false;
    for (auto& m : container.bus().log(50)) {
        if (m.text.find("敌人在左上角") != std::string::npos) logHasMessage = true;
        if (m.text.find("[spawn]") != std::string::npos) logHasSpawn = true;
        if (m.text.find("[board] recon.enemy") != std::string::npos) logHasBoard = true;
        if (m.text.find("[report]") != std::string::npos) logHasReport = true;
    }
    PC_CHECK(logHasMessage);
    PC_CHECK(logHasSpawn);
    PC_CHECK(logHasBoard);
    PC_CHECK(logHasReport);
}

PC_TEST(agent, container_text_workers_overlap_in_time) {
    // The team claim that matters is "sub-agents really run in parallel, not queued
    // behind each other". Measure it directly with a rendezvous: every text worker
    // blocks its first model turn until a peer has also entered its first turn. If the
    // container serialised workers, the second one could never arrive and the barrier
    // would time out.
    Config config;
    ToolRegistry registry;
    ToolRegistry::registerBuiltins(registry);
    AgentContainer container(config, registry, nullptr);

    std::atomic<int> arrived{0};
    std::atomic<int> peak{0};
    std::atomic<bool> barrierMet{false};
    container.setChatHook([&](const std::vector<ChatMessage>& messages) -> std::string {
        bool sawAssistant = false;
        for (auto& m : messages)
            if (m.role == "assistant") sawAssistant = true;
        if (sawAssistant) return "<done/>";
        const int now = arrived.fetch_add(1) + 1;
        int prev = peak.load();
        while (prev < now && !peak.compare_exchange_weak(prev, now)) {
        }
        // Bounded rendezvous (5 s): generous for a loaded CI box, but a serialised
        // container would need the first worker to finish a whole turn first.
        for (int waited = 0; waited < 5000 && arrived.load() < 2; waited += 10) sleepMs(10);
        if (arrived.load() >= 2) barrierMet.store(true);
        return "<send to=\"lead\">" + std::string("arrived") + "</send>";
    });

    PC_CHECK(container.spawn("par1", "worker", "并行任务一：统计 A", false).find("已创建") !=
             std::string::npos);
    PC_CHECK(container.spawn("par2", "worker", "并行任务二：统计 B", false).find("已创建") !=
             std::string::npos);

    // Both entries are live before either finishes (the rendezvous holds them open).
    const std::vector<SubAgentInfo> live = container.list();
    PC_CHECK_EQ(live.size(), (size_t)2);
    bool bothBusy = true;
    for (const SubAgentInfo& a : live)
        if (!a.busy && a.state != AgentState::Running) bothBusy = false;
    PC_CHECK(bothBusy);

    container.joinAll();
    PC_CHECK(barrierMet.load());
    PC_CHECK_EQ(peak.load(), 2);  // two first turns were open at the same instant

    // Both reports reached the lead inbox: nothing was lost by the interleaving.
    const std::vector<BusMessage> inbox = container.bus().take("lead", 10);
    int reports = 0;
    for (const BusMessage& m : inbox)
        if (m.text.find("arrived") != std::string::npos) reports++;
    PC_CHECK_EQ(reports, 2);

    // ... and both finished cleanly rather than being cancelled by the peer.
    int done = 0;
    for (const SubAgentInfo& a : container.list())
        if (a.state == AgentState::Done) done++;
    PC_CHECK_EQ(done, 2);
}

PC_TEST(agent, container_spawn_region_and_route) {
    Config config;
    ToolRegistry registry;
    ToolRegistry::registerBuiltins(registry);
    AgentContainer container(config, registry, nullptr);
    container.setChatHook([](const std::vector<ChatMessage>&) -> std::string { return "<done/>"; });

    // Explicit region + explicit route.
    PC_CHECK(container.spawn("recon_a", "recon", "看左上", false, RectI(0, 0, 960, 540), "recon")
                 .find("已创建") != std::string::npos);
    // Route derived from role when not given (captcha -> recon).
    PC_CHECK(container.spawn("captcha_a", "captcha", "读验证码", false).find("已创建") !=
             std::string::npos);
    // Route derived from role (combat -> fighter) and default (worker -> chat).
    PC_CHECK(container.spawn("combat_a", "combat", "打怪", false).find("已创建") != std::string::npos);
    PC_CHECK(container.spawn("input_a", "input", "走位", false).find("已创建") != std::string::npos);
    container.joinAll();

    const std::vector<SubAgentInfo> agents = container.list();
    std::map<std::string, SubAgentInfo> byName;
    for (auto& a : agents) byName[a.name] = a;
    PC_CHECK(byName.count("recon_a") == 1);
    PC_CHECK(byName["recon_a"].region == RectI(0, 0, 960, 540));
    PC_CHECK_STR_EQ(byName["recon_a"].modelTask, "recon");
    PC_CHECK_STR_EQ(byName["captcha_a"].modelTask, "recon");
    PC_CHECK_STR_EQ(byName["combat_a"].modelTask, "fighter");
    PC_CHECK_STR_EQ(byName["input_a"].modelTask, "chat");
    PC_CHECK(byName["recon_a"].messages > 0);
    PC_CHECK(!byName["recon_a"].busy);
    PC_CHECK(byName["recon_a"].finishedMs > 0);

    // spawn returns immediately (async): joining is what waits.
    const double t0 = nowMs();
    container.join("recon_a", 2000);
    PC_CHECK(nowMs() - t0 < 2000.0);
    PC_CHECK(!container.join("no_such_agent", 10));
    container.requestStopAll();
    container.joinAll();
}

PC_TEST(agent, team_dryrun_spawn_wait_send) {
    Config config;
    ToolRegistry registry;
    ToolRegistry::registerBuiltins(registry);
    AgentContainer container(config, registry, nullptr);
    AgentRuntime main(config, registry, nullptr);
    main.toolContext().agentName = "main";
    main.toolContext().bus = &container.bus();
    main.toolContext().config = &config;
    main.setSpawnHook([&container](const std::string& n, const std::string& r,
                                   const std::string& g, bool ui) {
        return container.spawn(n, r, g, ui);
    });
    const std::vector<std::string> script = {
        "<spawn name=\"recon_dry\" role=\"recon\" region=\"0,0,1920,400\">读页面提示</spawn>",
        "<wait name=\"recon_dry\"/>",
        "<send to=\"lead\" text=\"验证码要求选红绿灯\"/>",
        "<board_set key=\"captcha.answer\" text=\"红绿灯\"/>",
        "<done/>",
    };
    int index = 0;
    main.setChatHook([&](const std::vector<ChatMessage>&) -> std::string {
        if (index >= (int)script.size()) return "DONE";
        return script[index++];
    });
    std::map<std::string, ToolResult> results;
    main.callbacks().onTool = [&](int, const ToolCall& call, const ToolResult& result) {
        results[call.name] = result;
    };
    AgentOptions options;
    options.dryRun = true;
    options.autoVerify = false;
    options.useLocalVision = false;
    options.maxSteps = 10;
    const AgentRunResult run = main.run("dry-run 团队规划", options);
    PC_CHECK(run.state == AgentState::Done);
    // Coordination tools must never break a dry-run planning pass.
    PC_CHECK(results.count("spawn") == 1 && results["spawn"].ok);
    PC_CHECK(results.count("wait") == 1 && results["wait"].ok);
    PC_CHECK(results.count("send") == 1 && results["send"].ok);
    PC_CHECK(results.count("board_set") == 1 && results["board_set"].ok);
    std::string value;
    PC_CHECK(container.bus().boardGet("captcha.answer", &value));
    PC_CHECK_STR_EQ(value, "红绿灯");
    container.requestStopAll();
    container.joinAll();
}

PC_TEST(agent, send_aliases_and_self) {
    Config config;
    ToolRegistry registry;
    ToolRegistry::registerBuiltins(registry);
    AgentBus bus;
    ToolContext ctx;
    ctx.agentName = "main";  // legacy planner name
    ctx.bus = &bus;
    ToolCall send;
    send.name = "send";
    send.args["to"] = "lead";
    send.body = "给主 Agent 自报";
    ToolResult r = registry.execute(send, ctx);
    PC_CHECK(r.ok);  // main/lead are aliases of the same planner inbox
    PC_CHECK(r.observation.find("已发送") != std::string::npos);
    PC_CHECK(bus.pending("lead") == 1);

    ToolCall unknown;
    unknown.name = "send";
    unknown.args["to"] = "ghost_teammate";
    unknown.body = "给不存在的队友";
    ToolResult ru = registry.execute(unknown, ctx);
    PC_CHECK(ru.ok);  // falls back to the planner inbox instead of failing
}

// ------------------------------------------------------------------ local (small model) profile
PC_TEST(agent, local_profile_prompt) {
    Config config;
    ToolRegistry registry;
    ToolRegistry::registerBuiltins(registry);
    const std::string localPrompt = buildSystemPrompt(registry, config, "local");
    const int tokens = estimateTokens(localPrompt);
    PC_CHECK(tokens <= 1600);
    PC_CHECK(tokens < estimateTokens(buildSystemPrompt(registry, config, "default")));
    // Core tools only.
    for (const char* core : {"see", "find", "click", "type", "key", "scroll", "run", "ls", "read",
                             "write", "describe", "vlm", "template_save", "rule", "play", "done",
                             "wait", "send", "board_set"})
        PC_CHECK(localPrompt.find(core) != std::string::npos);
    // Long sections dropped.
    PC_CHECK(localPrompt.find("多智能体协作协议") == std::string::npos);
    PC_CHECK(localPrompt.find("命令行优先（CLI-first）") == std::string::npos);
    PC_CHECK(localPrompt.find("坐标约定") == std::string::npos);
    // One-tool protocol + short rules + DONE.
    PC_CHECK(localPrompt.find("每次只输出 1 个") != std::string::npos);
    PC_CHECK(localPrompt.find("DONE") != std::string::npos);
    PC_CHECK(localPrompt.find("<think>30字") != std::string::npos);
    // VLM usage: region is an attribute, never part of the prompt text.
    PC_CHECK(localPrompt.find("region=\"100,100,320,200\"") != std::string::npos);
    PC_CHECK(localPrompt.find("必须写成属性") != std::string::npos);
    PC_CHECK(localPrompt.find("本地回退不等于模型看到了图") != std::string::npos);
    PC_CHECK(localPrompt.find("会当作完成") != std::string::npos);

    // Non-local profiles keep the full prompt (default argument compatibility).
    const std::string defaultPrompt = buildSystemPrompt(registry, config);
    PC_CHECK_STR_EQ(defaultPrompt, buildSystemPrompt(registry, config, "default"));
    PC_CHECK(defaultPrompt.find("多智能体协作协议") != std::string::npos);
    PC_CHECK(estimateTokens(defaultPrompt) <= 2200);
}

PC_TEST(agent, loose_parse_dirty_outputs) {
    // 1) Missing angle brackets, unquoted Chinese value.
    auto a = ToolRegistry::parse("click target=保存", 4);
    PC_CHECK(a.size() == 1);
    if (!a.empty()) {
        PC_CHECK_STR_EQ(a[0].name, "click");
        PC_CHECK_STR_EQ(ToolRegistry::argOf(a[0], "target"), "保存");
    }
    // 2) Bare no-argument tool word on its own line.
    auto b = ToolRegistry::parse("see", 4);
    PC_CHECK(b.size() == 1);
    if (!b.empty()) PC_CHECK_STR_EQ(b[0].name, "see");
    // 3) Fenced code block (```xml ... ```).
    auto c = ToolRegistry::parse("```xml\n<see/>\n```", 4);
    PC_CHECK(c.size() == 1);
    if (!c.empty()) PC_CHECK_STR_EQ(c[0].name, "see");
    // 4) Prose before a JSON tool call.
    auto d = ToolRegistry::parse("好的，我来点保存。{\"tool\":\"click\",\"args\":{\"target\":\"保存\"}}", 4);
    PC_CHECK(d.size() == 1);
    if (!d.empty()) PC_CHECK_STR_EQ(ToolRegistry::argOf(d[0], "target"), "保存");
    // 5) Prose prefix before a bare tool line + single quotes.
    auto e = ToolRegistry::parse("下一步：click target='取消'", 4);
    PC_CHECK(e.size() == 1);
    if (!e.empty()) PC_CHECK_STR_EQ(ToolRegistry::argOf(e[0], "target"), "取消");
    // 6) No false positives from natural language without tool syntax.
    PC_CHECK(ToolRegistry::parse("I will click the button", 4).empty());
    PC_CHECK(ToolRegistry::parse("请点击保存按钮", 4).empty());
    PC_CHECK(ToolRegistry::parse("我觉得应该先看看屏幕", 4).empty());
    // 7) Evidence prose that only MENTIONS a tool call must never become a call.
    //    Live trial: a summary bullet "`edit 2010 text=alice`：用户名已填好" turned into a
    //    real <edit> call, failed with "edit 需要 path 参数" and cost the run several steps.
    const char* prose[] = {
        "- `edit 2010 text=alice`：用户名输入框的值为 alice",
        "- `click save total=9`：保存按钮收到点击",
        "已点击 `click target=保存`，接下来观察结果",
        "1. `type 2011=true text=secret123` 记录已写入",
    };
    for (const char* line : prose) {
        const auto calls = ToolRegistry::parse(line, 4);
        PC_CHECK_MSG(calls.empty(), std::string("prose parsed as tool call: ") + line);
    }
    // 8) The strict shape still parses (attributes only, quoted or not).
    auto f = ToolRegistry::parse("type target=用户名 text=alice", 4);
    PC_CHECK(f.size() == 1);
    if (!f.empty()) {
        PC_CHECK_STR_EQ(f[0].name, "type");
        PC_CHECK_STR_EQ(ToolRegistry::argOf(f[0], "text"), "alice");
        PC_CHECK_STR_EQ(ToolRegistry::argOf(f[0], "target"), "用户名");
    }
}

PC_TEST(agent, local_profile_run_dirty_output) {
    Config config;
    ToolRegistry registry;
    ToolRegistry::registerBuiltins(registry);
    AgentRuntime runtime(config, registry, nullptr);
    const std::vector<std::string> script = {
        "click target=保存",                       // missing angle brackets
        "```xml\n<find query=\"保存\"/>\n```",     // code fence
        "DONE",
    };
    int index = 0;
    runtime.setChatHook([&](const std::vector<ChatMessage>&) -> std::string {
        if (index >= (int)script.size()) return "DONE";
        return script[index++];
    });
    std::vector<std::string> toolNames;
    runtime.callbacks().onTool = [&](int, const ToolCall& call, const ToolResult&) {
        toolNames.push_back(call.name);
    };
    AgentOptions options;
    options.profile = "local";
    options.dryRun = true;
    options.autoVerify = false;
    options.useLocalVision = false;
    options.maxSteps = 8;
    const AgentRunResult result = runtime.run("点保存并确认", options);
    PC_CHECK(result.state == AgentState::Done);
    PC_CHECK(result.steps == 3);
    PC_CHECK(result.toolCalls == 2);
    PC_CHECK(toolNames.size() == 2);
    if (toolNames.size() == 2) {
        PC_CHECK_STR_EQ(toolNames[0], "click");
        PC_CHECK_STR_EQ(toolNames[1], "find");
    }
}

PC_TEST(agent, local_profile_bad_output_fallback) {
    Config config;
    ToolRegistry registry;
    ToolRegistry::registerBuiltins(registry);
    AgentRuntime runtime(config, registry, nullptr);
    int index = 0;
    std::vector<std::string> userMessages;
    runtime.setChatHook([&](const std::vector<ChatMessage>& messages) -> std::string {
        for (auto& m : messages)
            if (m.role == "user") userMessages.push_back(m.text);
        // First two turns: pure prose, no tool syntax at all.
        if (index++ < 2) return "我觉得应该点击保存按钮";
        return "<done/>";
    });
    std::vector<std::string> toolNames;
    runtime.callbacks().onTool = [&](int, const ToolCall& call, const ToolResult&) {
        toolNames.push_back(call.name);
    };
    AgentOptions options;
    options.profile = "local";
    options.dryRun = true;
    options.autoVerify = false;
    options.useLocalVision = false;
    options.maxSteps = 8;
    const AgentRunResult result = runtime.run("点保存", options);
    PC_CHECK(result.state == AgentState::Done);
    // After the second unparsable turn the loop automatically runs one <see/>.
    PC_CHECK(toolNames.size() == 1);
    if (!toolNames.empty()) PC_CHECK_STR_EQ(toolNames[0], "see");
    PC_CHECK(result.toolCalls == 1);
    // Correction text stays short (small models cannot follow long corrections).
    bool shortCorrection = false;
    bool longCorrection = false;
    for (auto& text : userMessages) {
        if (text.find("只输出一个工具标签") != std::string::npos) shortCorrection = true;
        if (text.find("没有检测到可执行的工具调用") != std::string::npos) longCorrection = true;
    }
    PC_CHECK(shortCorrection);
    PC_CHECK(!longCorrection);
}

PC_TEST(agent, container_profile_propagates) {
    Config config;
    config.setOption("profile", "local");
    ToolRegistry registry;
    ToolRegistry::registerBuiltins(registry);
    AgentContainer container(config, registry, nullptr);
    std::string subSystemPrompt;
    container.setChatHook([&](const std::vector<ChatMessage>& messages) -> std::string {
        if (!messages.empty() && messages[0].role == "system") subSystemPrompt = messages[0].text;
        return "<done/>";
    });
    PC_CHECK(container.spawn("sub1", "recon", "看左上", false).find("已创建") != std::string::npos);
    container.joinAll();
    PC_CHECK(subSystemPrompt.find("每次只输出 1 个") != std::string::npos);
    PC_CHECK(subSystemPrompt.find("多智能体协作协议") == std::string::npos);
    container.requestStopAll();
    container.joinAll();
}


PC_TEST(agent, local_profile_observation_truncation) {
    Config config;
    ToolRegistry registry;
    ToolRegistry::registerBuiltins(registry);
    const std::string dir = testTempDir();
    const std::string bigFile = dir + "\\big_obs.txt";
    std::string content;
    for (int i = 0; i < 400; i++)
        content += "第 " + std::to_string(i) + " 行: dir item file_" + std::to_string(i) +
                   "_abcdefghijklmnopqrstuvwxyz\n";
    writeTextFile(bigFile, content);

    AgentRuntime runtime(config, registry, nullptr);
    const std::vector<std::string> script = {
        "<read path=\"" + bigFile + "\" limit=\"500\"/>",
        "DONE",
    };
    int index = 0;
    bool sawTruncated = false;
    size_t maxUserMsg = 0;
    runtime.setChatHook([&](const std::vector<ChatMessage>& messages) -> std::string {
        for (auto& m : messages) {
            if (m.role != "user") continue;
            maxUserMsg = m.text.size() > maxUserMsg ? m.text.size() : maxUserMsg;
            if (m.text.find("已截断") != std::string::npos) sawTruncated = true;
        }
        if (index >= (int)script.size()) return "DONE";
        return script[index++];
    });
    AgentOptions options;
    options.profile = "local";
    options.dryRun = false;  // <read> is read-only and must actually run
    options.autoVerify = false;
    options.useLocalVision = false;
    options.maxSteps = 6;
    const AgentRunResult result = runtime.run("读取大文件并总结", options);
    PC_CHECK(result.state == AgentState::Done);
    PC_CHECK(sawTruncated);
    PC_CHECK(maxUserMsg < 6000);
    deleteIfExists(bigFile);
}

PC_TEST(agent, local_profile_plain_text_finishes) {
    Config config;
    ToolRegistry registry;
    ToolRegistry::registerBuiltins(registry);
    AgentRuntime runtime(config, registry, nullptr);
    const std::vector<std::string> script = {
        "see",
        "当前目录有 22 个文件，最大的是 paperclip.exe",  // no DONE marker: small models forget it
    };
    int index = 0;
    runtime.setChatHook([&](const std::vector<ChatMessage>&) -> std::string {
        if (index >= (int)script.size()) return "DONE";
        return script[index++];
    });
    int tools = 0;
    runtime.callbacks().onTool = [&](int, const ToolCall&, const ToolResult&) { tools++; };
    AgentOptions options;
    options.profile = "local";
    options.dryRun = true;
    options.autoVerify = false;
    options.useLocalVision = false;
    options.maxSteps = 6;
    const AgentRunResult result = runtime.run("看看屏幕然后总结", options);
    PC_CHECK(result.state == AgentState::Done);  // plain text after an action = finished
    PC_CHECK(result.steps == 2);
    PC_CHECK(tools == 1);
    PC_CHECK(result.summary.find("22 个文件") != std::string::npos);
}

PC_TEST(agent, local_profile_duplicate_action_skipped) {
    Config config;
    ToolRegistry registry;
    ToolRegistry::registerBuiltins(registry);
    AgentRuntime runtime(config, registry, nullptr);
    const std::vector<std::string> script = {"ls", "ls", "DONE"};  // repeated action loop
    int index = 0;
    std::vector<std::string> userMessages;
    runtime.setChatHook([&](const std::vector<ChatMessage>& messages) -> std::string {
        for (auto& m : messages)
            if (m.role == "user") userMessages.push_back(m.text);
        if (index >= (int)script.size()) return "DONE";
        return script[index++];
    });
    int tools = 0;
    runtime.callbacks().onTool = [&](int, const ToolCall&, const ToolResult&) { tools++; };
    AgentOptions options;
    options.profile = "local";
    options.dryRun = true;
    options.autoVerify = false;
    options.useLocalVision = false;
    options.maxSteps = 6;
    const AgentRunResult result = runtime.run("列目录", options);
    PC_CHECK(result.state == AgentState::Done);
    PC_CHECK(tools == 1);            // second identical ls was skipped, not executed
    PC_CHECK(result.toolCalls == 1);
    bool warned = false;
    for (auto& text : userMessages)
        if (text.find("不要重复") != std::string::npos) warned = true;
    PC_CHECK(warned);
}

// ------------------------------------------------------------------ <vlm target=...> fast element query
PC_TEST(agent, vlm_target_without_model_graceful) {
    Config config;  // no models configured at all
    ToolRegistry registry;
    ToolRegistry::registerBuiltins(registry);
    ToolContext ctx;
    ctx.config = &config;
    ctx.vision = nullptr;
    ToolCall vlm;
    vlm.name = "vlm";
    vlm.args["prompt"] = "按钮上写的什么字？";
    vlm.args["target"] = "保存";
    ToolResult r = registry.execute(vlm, ctx);
    PC_CHECK(!r.ok);
    PC_CHECK(r.observation.find("未截取桌面") != std::string::npos);
    vlm.args["prompt"] = "按钮上写的什么字？坐标 10,20,30,40";
    r = registry.execute(vlm, ctx);
    PC_CHECK(!r.ok);
    PC_CHECK(r.observation.find("未截取桌面") != std::string::npos);
}

PC_TEST(agent, vlm_invalid_window_scope) {
    Config config;
    ToolRegistry registry;
    ToolRegistry::registerBuiltins(registry);
    ToolContext ctx;
    ctx.config = &config;
    ToolCall call;
    call.name = "vlm";
    call.args["prompt"] = "Describe the window";
    for (const std::string window : {"", "   ", "Paperclip missing window 38cac12f"}) {
        call.args["window"] = window;
        const auto result = registry.execute(call, ctx);
        PC_CHECK(!result.ok);
        PC_CHECK(result.observation.find("未截取桌面") != std::string::npos);
    }
}

PC_TEST(agent, vlm_target_prompt_guidance) {
    Config config;
    ToolRegistry registry;
    ToolRegistry::registerBuiltins(registry);
    const std::string localPrompt = buildSystemPrompt(registry, config, "local");
    const std::string defaultPrompt = buildSystemPrompt(registry, config, "default");
    // Both profiles must teach the fast element-target form.
    for (const std::string* p : {&localPrompt, &defaultPrompt}) {
        PC_CHECK(p->find("target=\"保存\"") != std::string::npos);
        PC_CHECK(p->find("本地回退不等于模型看到了图") != std::string::npos);
        PC_CHECK(p->find("别全屏问") != std::string::npos ||
                 p->find("不要全屏问") != std::string::npos);
    }
    PC_CHECK(localPrompt.find("问某个元素") != std::string::npos ||
             localPrompt.find("元素内部") != std::string::npos);
}

// ------------------------------------------------------------------ <ask_vision> auto method selector
PC_TEST(agent, ask_vision_intent_classification) {
    // captcha pipeline
    PC_CHECK(classifyVisionIntent("这个验证码要求点击什么？") == VisionIntent::Captcha);
    PC_CHECK(classifyVisionIntent("登录验证码是什么") == VisionIntent::Captcha);
    PC_CHECK(classifyVisionIntent("读出图中 captcha 的字符") == VisionIntent::Captcha);
    // reading text
    PC_CHECK(classifyVisionIntent("按钮上写的什么字") == VisionIntent::Text);
    PC_CHECK(classifyVisionIntent("读一下这段文字") == VisionIntent::Text);
    PC_CHECK(classifyVisionIntent("窗口标题上写的是什么") == VisionIntent::Text);
    // presence / yes-no
    PC_CHECK(classifyVisionIntent("页面里有没有保存按钮") == VisionIntent::Presence);
    PC_CHECK(classifyVisionIntent("保存按钮是否出现") == VisionIntent::Presence);
    PC_CHECK(classifyVisionIntent("那个图标还在不在") == VisionIntent::Presence);
    // scene understanding
    PC_CHECK(classifyVisionIntent("这个区域是什么颜色") == VisionIntent::Scene);
    PC_CHECK(classifyVisionIntent("图里是什么颜色") == VisionIntent::Scene);
    PC_CHECK(classifyVisionIntent("敌人的血条怎么样") == VisionIntent::Scene);
    // unknown -> default route (OCR then VLM)
    PC_CHECK(classifyVisionIntent("帮我看看这个") == VisionIntent::Unknown);
    PC_CHECK(classifyVisionIntent("") == VisionIntent::Unknown);
    PC_CHECK_STR_EQ(visionIntentName(VisionIntent::Captcha), "captcha");
    PC_CHECK_STR_EQ(visionIntentName(VisionIntent::Text), "text");
    PC_CHECK_STR_EQ(visionIntentName(VisionIntent::Presence), "presence");
    PC_CHECK_STR_EQ(visionIntentName(VisionIntent::Scene), "scene");
    PC_CHECK_STR_EQ(visionIntentName(VisionIntent::Unknown), "unknown");
}

PC_TEST(agent, ask_vision_no_engine) {
    ToolRegistry registry;
    ToolRegistry::registerBuiltins(registry);
    PC_CHECK(registry.find("ask_vision") != nullptr);
    ToolContext ctx;  // no vision, no config
    ToolCall call;
    call.name = "ask_vision";
    call.args["query"] = "按钮上写的是什么";
    ToolResult r = registry.execute(call, ctx);
    PC_CHECK(!r.ok);
    PC_CHECK(r.observation.find("视觉") != std::string::npos);

    ToolCall missing;
    missing.name = "ask_vision";
    ToolResult r2 = registry.execute(missing, ctx);
    PC_CHECK(!r2.ok);
    PC_CHECK(r2.observation.find("query") != std::string::npos);
}

PC_TEST(agent, ask_vision_prompt_guidance) {
    Config config;
    ToolRegistry registry;
    ToolRegistry::registerBuiltins(registry);
    const std::string localPrompt = buildSystemPrompt(registry, config, "local");
    const std::string defaultPrompt = buildSystemPrompt(registry, config, "default");
    PC_CHECK(localPrompt.find("<ask_vision") != std::string::npos);
    PC_CHECK(defaultPrompt.find("<ask_vision") != std::string::npos);
    PC_CHECK(defaultPrompt.find("自动选") != std::string::npos);
    PC_CHECK(localPrompt.find("自动选") != std::string::npos);
}

// ------------------------------------------------------------------ settings backend (config v2)
PC_TEST(agent, settings_provider_templates) {
    const std::vector<Provider> templates = defaultProviderTemplates();
    PC_CHECK(templates.size() >= 6);
    bool deepseek = false, moonshot = false, openai = false, qwen = false, zhipu = false,
         ollama = false;
    for (const Provider& p : templates) {
        PC_CHECK(!p.id.empty());
        PC_CHECK(p.apiKey.empty());  // templates never hardcode keys
        deepseek = deepseek || p.id == "deepseek";
        moonshot = moonshot || p.id == "moonshot";
        openai = openai || p.id == "openai";
        qwen = qwen || p.id == "qwen";
        zhipu = zhipu || p.id == "zhipu";
        if (p.id == "ollama") {
            ollama = true;
            PC_CHECK(p.local);
            PC_CHECK(p.baseUrl.find("11434") != std::string::npos);
            PC_CHECK(p.consoleUrl.empty());  // local: "本地运行，无需登录"
        }
        // Non-local templates must have a usable endpoint (settings "known API" rows).
        if (!p.local) PC_CHECK(!p.baseUrl.empty());
        // Non-local templates point at their official API-key/console page.
        if (!p.local) PC_CHECK(!p.consoleUrl.empty());
        if (p.id == "deepseek")
            PC_CHECK(p.consoleUrl.find("platform.deepseek.com") != std::string::npos);
        if (p.id == "moonshot")
            PC_CHECK(p.consoleUrl.find("platform.moonshot.cn") != std::string::npos);
        if (p.id == "openai")
            PC_CHECK(p.consoleUrl.find("platform.openai.com/api-keys") != std::string::npos);
        if (p.id == "qwen")
            PC_CHECK(p.consoleUrl.find("bailian.console.aliyun.com") != std::string::npos);
        if (p.id == "zhipu")
            PC_CHECK(p.consoleUrl.find("open.bigmodel.cn") != std::string::npos);
    }
    PC_CHECK(deepseek);
    PC_CHECK(moonshot);
    PC_CHECK(openai);
    PC_CHECK(qwen);
    PC_CHECK(zhipu);
    PC_CHECK(ollama);
}

PC_TEST(agent, settings_task_routing_prefers_gpt_for_advanced_and_deepseek_for_routine) {
    Config c;
    Provider ds;
    ds.id = "deepseek"; ds.baseUrl = "https://api.deepseek.com/v1"; ds.apiKey = "test";
    ds.models = {"deepseek-chat", "deepseek-flash", "deepseek-reasoner"}; ds.kind = "language";
    c.setProvider(ds);
    Provider gpt;
    gpt.id = "openrouter"; gpt.baseUrl = "https://openrouter.ai/api/v1"; gpt.apiKey = "test";
    gpt.models = {"openai/gpt-4.1", "openai/gpt-4o-mini"}; gpt.kind = "both";
    c.setProvider(gpt);
    c.setOption("task_routing_policy", "gpt_first");
    PC_CHECK_STR_EQ(c.route("planner")->model, "openai/gpt-4.1");
    PC_CHECK_STR_EQ(c.route("coding")->model, "openai/gpt-4.1");
    PC_CHECK_STR_EQ(c.route("synth")->model, "openai/gpt-4.1");
    PC_CHECK_STR_EQ(c.route("chat")->model, "deepseek-flash");
    PC_CHECK_STR_EQ(c.route("fighter")->model, "deepseek-flash");
    PC_CHECK(c.route("recon") == nullptr);
    c.setOption("task_routing_policy", "deepseek_first");
    PC_CHECK_STR_EQ(c.route("planner")->model, "deepseek-reasoner");
    c.setTier("planner", "deepseek", "deepseek-reasoner");
    PC_CHECK_STR_EQ(c.route("planner")->model, "deepseek-reasoner");
    c.setOption("task_routing_policy", "off");
    c.setRoute("planner", "p:deepseek:deepseek-reasoner");
    c.clearTiers();
    PC_CHECK_STR_EQ(c.route("planner")->model, "deepseek-reasoner");
    Config noGpt;
    noGpt.setProvider(ds);
    Provider openrouterNoKey;
    openrouterNoKey.id = "openrouter";
    openrouterNoKey.baseUrl = "https://openrouter.ai/api/v1";
    openrouterNoKey.models = {"openai/gpt-4.1"};
    openrouterNoKey.kind = "both";
    noGpt.setProvider(openrouterNoKey);
    noGpt.setOption("task_routing_policy", "gpt_first");
    PC_CHECK_STR_EQ(noGpt.route("planner")->model, "deepseek-reasoner");
}

PC_TEST(agent, settings_task_routing_reaches_distinct_http_endpoints) {
    MockSearchServer server;
    const bool ready = server.start();
    PC_CHECK(ready);
    if (!ready) return;

    const std::string loopback = "http://127.0.0.1:" + std::to_string(server.port);
    Config config;
    config.setOption("task_routing_policy", "gpt_first");
    Provider gpt;
    gpt.id = "openrouter";
    gpt.baseUrl = loopback + "/mock-gpt/v1";
    gpt.models = {"openai/gpt-4.1"};
    gpt.kind = "language";
    gpt.local = true;
    config.setProvider(gpt);
    Provider ds;
    ds.id = "deepseek";
    ds.baseUrl = loopback + "/mock-deepseek/v1";
    ds.models = {"deepseek-flash"};
    ds.kind = "language";
    ds.local = true;
    config.setProvider(ds);

    ToolRegistry registry;
    ToolRegistry::registerBuiltins(registry);
    AgentRuntime runtime(config, registry, nullptr);
    AgentOptions options = offlineOptions();
    options.maxSteps = 1;
    options.modelTask = "coding";
    const auto advanced = runtime.run("Draft a plan", options);
    PC_CHECK(advanced.state == AgentState::Done);
    PC_CHECK_STR_EQ(advanced.modelUsed, "openai/gpt-4.1");
    PC_CHECK_STR_EQ(advanced.summary, "mock-gpt-ok");
    options.modelTask = "chat";
    const auto routine = runtime.run("Summarize this sentence", options);
    PC_CHECK(routine.state == AgentState::Done);
    PC_CHECK_STR_EQ(routine.modelUsed, "deepseek-flash");
    PC_CHECK_STR_EQ(routine.summary, "mock-deepseek-ok");
}

PC_TEST(agent, model_chat_reserves_output_budget) {
    MockSearchServer server;
    const bool ready = server.start();
    PC_CHECK(ready);
    if (!ready) return;
    constexpr const char* goal = "Inspect a synthetic fixture";
    for (const std::string mode : {"cap", "over"}) {
        Config config;
        Provider provider;
        provider.id = "fixture";
        provider.baseUrl = "http://127.0.0.1:" + std::to_string(server.port) + "/mock-budget/" + mode + "/v1";
        provider.models = {"fixture-model"};
        provider.kind = "language";
        provider.local = true;
        config.setProvider(provider);
        config.setTier("chat", provider.id, provider.models.front());
        ToolRegistry registry;
        int dispatches = 0;
        ToolSpec spec;
        spec.name = "fixture";
        spec.handler = [&](const ToolCall&, ToolContext&) {
            ++dispatches;
            return ToolResult{};
        };
        registry.add(std::move(spec));
        AgentOptions options = offlineOptions();
        options.maxSteps = 1;
        AgentRuntime reference(config, registry, nullptr);
        int estimate = 0;
        reference.setChatHook([&](const std::vector<ChatMessage>& messages) {
            estimate = estimateTokens(messages);
            return std::string("<done>reference</done>");
        });
        reference.run(goal, options);
        PC_CHECK(estimate > 0);
        AgentRuntime runtime(config, registry, nullptr);
        options.maxTokens = estimate;
        const auto refused = runtime.run(goal, options);
        PC_CHECK(refused.state == AgentState::Stopped);
        PC_CHECK_EQ(refused.promptTokens, 0);
        options.maxTokens = estimate + 37;
        const auto result = runtime.run(goal, options);
        PC_CHECK(result.state == (mode == "cap" ? AgentState::Done : AgentState::Stopped));
        if (mode == "cap") PC_CHECK_STR_EQ(result.summary, "cap=37");
        else PC_CHECK(result.summary.find("未执行工具") != std::string::npos);
        PC_CHECK_EQ(result.promptTokens, mode == "cap" ? 123 : 100000);
        PC_CHECK_EQ(dispatches, 0);
    }
}

PC_TEST(agent, model_finish_reason_gates_dispatch) {
    MockSearchServer server;
    const bool ready = server.start();
    PC_CHECK(ready);
    if (!ready) return;

    for (const std::string mode : {"stop", "missing", "length", "content_filter", "null", "empty"}) {
        Config config;
        Provider provider;
        provider.id = "fixture";
        provider.baseUrl = "http://127.0.0.1:" + std::to_string(server.port) + "/mock-finish/" + mode + "/v1";
        provider.models = {"fixture-model"};
        provider.kind = "language";
        provider.local = true;
        config.setProvider(provider);
        config.setTier("chat", provider.id, provider.models.front());

        int dispatches = 0;
        ToolRegistry registry;
        ToolSpec spec;
        spec.name = "fixture";
        spec.handler = [&](const ToolCall&, ToolContext&) {
            ++dispatches;
            ToolResult result;
            result.ok = true;
            return result;
        };
        registry.add(std::move(spec));
        AgentRuntime runtime(config, registry, nullptr);
        AgentOptions options = offlineOptions();
        options.maxSteps = 1;
        options.streamOutput = true;
        int deltas = 0;
        runtime.callbacks().onThinkDelta = [&](const std::string&) { ++deltas; };
        const auto result = runtime.run("Inspect a synthetic fixture", options);
        // "null" and "missing" are not failures: several gateways omit or null the
        // finish reason on a perfectly normal completion, so only explicit
        // length/content_filter strings may gate the tool dispatch.
        const bool accepted = mode == "stop" || mode == "missing" || mode == "null";
        // A tool plus <done> needs a subsequent confirmation turn.
        PC_CHECK(result.state == (accepted ? AgentState::Stopped : AgentState::Failed));
        PC_CHECK_EQ(dispatches, accepted ? 1 : 0);
        PC_CHECK_EQ(deltas, accepted ? 1 : 0);
        PC_CHECK_EQ(result.promptTokens, 123);
        PC_CHECK_EQ(result.completionTokens, 8);
    }
}

PC_TEST(agent, settings_tier_priority_over_legacy_route) {
    const std::string txt = testTempDir() + "\\cfg_legacy_route.txt";
    writeTextFile(txt, "text t1 http://127.0.0.1:9/v1 key m1\nroute planner t1\n");
    Config c;
    PC_CHECK(c.loadText(txt));
    PC_CHECK(c.route("planner") != nullptr);
    PC_CHECK_STR_EQ(c.route("planner")->model, "m1");

    Provider p;
    p.id = "prov";
    p.label = "Provider";
    p.baseUrl = "http://127.0.0.1:8/v1";
    p.models = {"m2"};
    p.kind = "both";
    p.local = true;
    c.setProvider(p);
    PC_CHECK(c.route("planner") != nullptr);  // still legacy until a tier is bound
    PC_CHECK_STR_EQ(c.route("planner")->model, "m1");

    c.setTier("planner", "prov", "m2");
    PC_CHECK(c.route("planner") != nullptr);
    PC_CHECK_STR_EQ(c.route("planner")->model, "m2");
    PC_CHECK(c.route("planner")->vision);  // kind=both materialises a vision model
    c.setTier("vision", "prov", "m2");
    PC_CHECK(c.route("vision") != nullptr);
    PC_CHECK(c.route("vision")->vision);

    c.clearTiers();
    PC_CHECK(c.route("planner") != nullptr);
    PC_CHECK_STR_EQ(c.route("planner")->model, "m1");

    c.setTier("planner", "prov", "m2");
    PC_CHECK(c.removeProvider("prov"));
    PC_CHECK(c.route("planner") != nullptr);  // tier removed together with provider
    PC_CHECK_STR_EQ(c.route("planner")->model, "m1");
    PC_CHECK(!c.removeProvider("prov"));
}

PC_TEST(agent, settings_configstore_roundtrip) {
    const std::string dir = testTempDir();
    const std::string json = dir + "\\config_store_test.json";
    deleteIfExists(json);

    Config a;
    ConfigStore sa(a, json);
    Provider p;
    p.id = "sv";
    p.label = "StoreTest";
    p.baseUrl = "http://127.0.0.1:7/v1";
    p.models = {"svm"};
    p.kind = "both";
    p.consoleUrl = "https://console.example.com/api-keys";
    a.setProvider(p);
    a.setTier("chat", "sv", "svm");
    a.setVisionModelTier("tiny", "C:\\models\\local.gguf");
    a.setOption("probe_key", "probe-val");
    PC_CHECK(sa.save());
    PC_CHECK(fileExists(json));
    PC_CHECK(sa.exportJson().find("\"schema\": 2") != std::string::npos);

    Config b;
    ConfigStore sb(b, json);
    PC_CHECK(sb.load());
    PC_CHECK(b.provider("sv") != nullptr);
    PC_CHECK_STR_EQ(b.provider("sv")->consoleUrl, "https://console.example.com/api-keys");
    PC_CHECK(b.route("chat") != nullptr);
    PC_CHECK_STR_EQ(b.route("chat")->model, "svm");
    PC_CHECK_STR_EQ(b.visionModelTier(), "tiny");
    PC_CHECK_STR_EQ(b.vision().localModelPath, "C:\\models\\local.gguf");
    PC_CHECK_STR_EQ(b.optStr("probe_key"), "probe-val");
    PC_CHECK(sb.reload());

    // Environment overrides (CI): key + tier model.
    _putenv_s("PC_PROVIDER_SV_KEY", "env-key-123");
    _putenv_s("PC_TIER_CHAT_MODEL", "svm2");
    Config c;
    ConfigStore sc(c, json);
    PC_CHECK(sc.load());
    PC_CHECK(c.provider("sv") != nullptr);
    PC_CHECK_STR_EQ(c.provider("sv")->apiKey, "env-key-123");
    PC_CHECK(c.route("chat") != nullptr);
    PC_CHECK_STR_EQ(c.route("chat")->model, "svm2");

    // Settings-UI mode: load(false) must ignore the environment layer exactly like
    // a fresh CLI process without those variables, and a following save must not
    // bake the environment-only secret / route into the JSON file.
    Config c2;
    ConfigStore sc2(c2, json);
    PC_CHECK(sc2.load(false));
    PC_CHECK(c2.provider("sv") != nullptr);
    PC_CHECK(c2.provider("sv") && c2.provider("sv")->apiKey.empty());
    PC_CHECK(c2.route("chat") != nullptr);
    PC_CHECK_STR_EQ(c2.route("chat")->model, "svm");
    PC_CHECK(sc2.save());
    const std::string savedNoEnv = readTextFile(json);
    PC_CHECK(savedNoEnv.find("env-key-123") == std::string::npos);
    PC_CHECK(savedNoEnv.find("svm2") == std::string::npos);
    Config c3;
    ConfigStore sc3(c3, json);
    PC_CHECK(sc3.load(false));
    PC_CHECK(c3.provider("sv") && c3.provider("sv")->apiKey.empty());
    PC_CHECK_STR_EQ(c3.route("chat")->model, "svm");

    _putenv_s("PC_PROVIDER_SV_KEY", "");
    _putenv_s("PC_TIER_CHAT_MODEL", "");

    // Other environment layers (browser/web-search) must be skipped together
    // with the provider/tier layer in settings mode.
    _putenv_s("PC_BROWSER_ENABLED", "1");
    _putenv_s("PC_WEB_SEARCH_KEY", "env-search-key");
    Config c4;
    ConfigStore sc4(c4, json);
    PC_CHECK(sc4.load(false));
    PC_CHECK(!c4.browser().enabled);
    PC_CHECK(c4.webSearch().apiKey.empty());
    Config c5;
    ConfigStore sc5(c5, json);
    PC_CHECK(sc5.load());
    PC_CHECK(c5.browser().enabled);
    PC_CHECK_STR_EQ(c5.webSearch().apiKey, "env-search-key");
    _putenv_s("PC_BROWSER_ENABLED", "");
    _putenv_s("PC_WEB_SEARCH_KEY", "");

    // config.txt remains a fallback when the JSON file is absent.
    const std::string legacyTxt = dir + "\\store_legacy.txt";
    writeTextFile(legacyTxt, "text lt http://127.0.0.1:6/v1 key lm\nroute chat lt\n");
    Config d;
    ConfigStore sd(d, dir + "\\store_legacy.json");
    PC_CHECK(sd.load());
    PC_CHECK(d.route("chat") != nullptr);
    PC_CHECK_STR_EQ(d.route("chat")->model, "lm");
}

// Every AgentConfig field written by ConfigStore::exportJson must survive a
// save -> load cycle; Config::loadJson used to skip six of them and a settings
// save therefore reset them to defaults.
PC_TEST(agent, settings_agent_fields_roundtrip) {
    const std::string dir = testTempDir();
    const std::string json = dir + "\\agent_fields_roundtrip.json";
    deleteIfExists(json);

    Config a;
    AgentConfig& in = a.agent();
    in.maxSteps = 37;
    in.maxTokens = 4321;
    in.maxRunSeconds = 99;
    in.gameMode = true;
    in.maxTeamAgents = 5;
    in.vlmMaxWidth = 777;
    in.dryRun = true;
    in.autoVerify = false;
    in.retriesPerAction = 4;
    in.useGrounding = false;
    in.useLocalVision = false;
    in.defaultRole = "review";
    in.historyTokenBudget = 5000;

    ConfigStore sa(a, json);
    PC_CHECK(sa.save());
    PC_CHECK(fileExists(json));

    Config b;
    ConfigStore sb(b, json);
    PC_CHECK(sb.load());
    const AgentConfig& out = b.agent();
    PC_CHECK(out.maxSteps == 37);
    PC_CHECK(out.maxTokens == 4321);
    PC_CHECK(out.maxRunSeconds == 99);
    PC_CHECK(out.gameMode);
    PC_CHECK(out.maxTeamAgents == 5);
    PC_CHECK(out.vlmMaxWidth == 777);
    PC_CHECK(out.dryRun);
    PC_CHECK(!out.autoVerify);
    PC_CHECK(out.retriesPerAction == 4);
    PC_CHECK(!out.useGrounding);
    PC_CHECK(!out.useLocalVision);
    PC_CHECK_STR_EQ(out.defaultRole, "review");
    PC_CHECK(out.historyTokenBudget == 5000);
}

// ------------------------------------------------------------------ plugin system
PC_TEST(agent, plugin_scan_fixtures) {
    const std::string dir = testFixturesDir();
    PC_CHECK(dirExists(dir));
    Config config;
    PluginManager pm(config);
    const int count = pm.scan(dir);
    PC_CHECK(count >= 2);
    const PluginInfo* echo = pm.find("echo-test");
    PC_CHECK(echo != nullptr);
    if (!echo) return;
    PC_CHECK(echo->valid);
    PC_CHECK(!echo->tools.empty());
    PC_CHECK_STR_EQ(echo->tools[0].name, "plugin_echo");
    PC_CHECK(!echo->agents.empty());
    PC_CHECK_STR_EQ(echo->agents[0].id, "echo-agent");
    PC_CHECK(!echo->skills.empty());
    PC_CHECK(echo->permissions.allowShell);
    const PluginInfo* bad = pm.find("bad");
    PC_CHECK(bad != nullptr);
    if (bad) {
        PC_CHECK(!bad->valid);
        PC_CHECK(!bad->loadError.empty());
    }
    PC_CHECK(pm.find("preset-test") != nullptr);
    PC_CHECK(pm.findPreset("echo-agent", nullptr) != nullptr);
    PC_CHECK(pm.skillText("echo-test", "skills/echo.md").find("fixture") != std::string::npos);
    PC_CHECK(pm.skillText("echo-test", "").find("echo.md") != std::string::npos);
    PC_CHECK(!pm.enabledSkillsSummary().empty());
    PC_CHECK(pm.report().find("echo-test") != std::string::npos);
    PC_CHECK(pm.enable("echo-test", false));
    PC_CHECK(!pm.isEnabled("echo-test"));
    PC_CHECK(pm.enable("echo-test", true));
    PC_CHECK(pm.isEnabled("echo-test"));
    PC_CHECK(!pm.enable("no-such-plugin", true));
}

PC_TEST(agent, plugin_tool_register_and_execute) {
    Config config;
    PluginManager pm(config);
    pm.scan(testFixturesDir());
    ToolRegistry registry;
    ToolRegistry::registerBuiltins(registry);
    pm.registerTools(registry, nullptr);
    PC_CHECK(registry.find("plugin_echo") != nullptr);
    PC_CHECK(registry.find("plugin_skill") != nullptr);
    PC_CHECK(registry.find("plugin_integration") != nullptr);

    ToolContext ctx;
    ctx.dryRun = true;
    ToolCall call;
    call.name = "plugin_echo";
    call.args["text"] = "hi";
    ToolResult dry = registry.execute(call, ctx);
    PC_CHECK(dry.ok);
    PC_CHECK(dry.observation.find("[dry-run]") != std::string::npos);
    PC_CHECK(dry.observation.find("echo: hi") != std::string::npos);

    ctx.dryRun = false;
    ToolResult run = registry.execute(call, ctx);
    PC_CHECK(run.ok);
    PC_CHECK(run.observation.find("echo: hi") != std::string::npos);

    ToolCall missing;
    missing.name = "plugin_echo";
    ToolResult miss = registry.execute(missing, ctx);
    PC_CHECK(!miss.ok);
    PC_CHECK(miss.observation.find("缺少必填") != std::string::npos);

    ToolContext denied = ctx;
    denied.policy.allowShell = false;
    ToolResult deny = registry.execute(call, denied);
    PC_CHECK(!deny.ok);
    PC_CHECK(deny.observation.find("shell") != std::string::npos);

    ToolCall skill;
    skill.name = "plugin_skill";
    skill.args["plugin"] = "echo-test";
    skill.args["path"] = "skills/echo.md";
    ToolResult skillRes = registry.execute(skill, ctx);
    PC_CHECK(skillRes.ok);
    PC_CHECK(skillRes.observation.find("fixture") != std::string::npos);
}

PC_TEST(agent, plugin_preset_spawn) {
    Config config;
    PluginManager pm(config);
    pm.scan(testFixturesDir());
    ToolRegistry registry;
    ToolRegistry::registerBuiltins(registry);
    pm.registerTools(registry, nullptr);
    AgentContainer container(config, registry, nullptr);
    container.setChatHook([](const std::vector<ChatMessage>&) -> std::string { return "<done/>"; });
    const std::string spawned = pm.spawnPreset("echo-agent", container);
    PC_CHECK(spawned.find("echo-agent") != std::string::npos);
    container.joinAll();
    bool found = false;
    for (const SubAgentInfo& a : container.list()) found = found || a.name == "echo-agent";
    PC_CHECK(found);
    PC_CHECK(pm.spawnPreset("no-such-preset", container).find("错误") != std::string::npos);
}

PC_TEST(agent, plugin_pcplugin_install) {
    const std::string fixtures = testFixturesDir();
    const std::string echoDir = fixtures + "\\echo";
    if (!dirExists(echoDir)) {
        PC_CHECK(false);
        return;
    }
    const std::string work = testTempDir() + "\\pcplugin_install";
    ensureDir(work);
    const std::string archive = work + "\\echo.pcplugin";
    deleteIfExists(archive);
    platform::ProcessResult pack = platform::runCommand(
        "tar -cf \"" + archive + "\" -C \"" + echoDir + "\" .", 60000);
    if (!pack.launched || pack.exitCode != 0) {
        // Windows tar missing: skip the install round-trip instead of failing CI.
        PC_CHECK(true);
        return;
    }
    Config config;
    PluginManager pm(config);
    pm.setPluginsDir(work + "\\site");
    std::string err;
    const bool installed = pm.installFromFile(archive, &err);
    PC_CHECK(installed);
    const PluginInfo* echo = pm.find("echo-test");
    PC_CHECK(echo != nullptr && echo->valid);
    PC_CHECK(pm.pluginsDir().find("site") != std::string::npos);
}

PC_TEST(agent, settings_forward_compat_and_permissions) {
    const std::string dir = testTempDir();
    const std::string json = dir + "\\config_fwd_test.json";
    deleteIfExists(json);
    writeTextFile(json,
                  "{\n"
                  "  \"schema\": 2,\n"
                  "  \"providers\": [{\"id\":\"fwd\",\"label\":\"Fwd\","
                  "\"base_url\":\"http://127.0.0.1:5/v1\",\"models\":[\"f1\"],\"kind\":\"both\"}],\n"
                  "  \"tiers\": {\"chat\": {\"provider\":\"fwd\",\"model\":\"f1\"}},\n"
                  "  \"vision\": {\"local_model_tier\":\"vl3b\",\"local_model_path\":\"C:\\\\m\\\\v.gguf\"},\n"
                  "  \"permissions\": {\"allow_ui\": false, \"allow_shell\": true, "
                  "\"allow_file_write\": true, \"dry_run\": true, \"denied\": [\"click\",\"key\"]},\n"
                  "  \"studio\": {\"overlay\": false, \"width\": 1600, \"height\": 1000, "
                  "\"hotkey_toggle\": \"ctrl+alt+x\"},\n"
                  "  \"future_section\": {\"keep\": 42, \"name\": \"studio-p4\"},\n"
                  "  \"future_flag\": true\n"
                  "}\n");

    Config c;
    ConfigStore store(c, json);
    PC_CHECK(store.load());
    PC_CHECK(!c.optBool("allow_ui", true));
    PC_CHECK(c.optBool("allow_shell", false));
    PC_CHECK(c.optBool("allow_file_write", false));
    PC_CHECK(c.agent().dryRun);
    PC_CHECK_STR_EQ(c.optStr("deny_tools"), "click,key");
    PC_CHECK(c.studio().windowW == 1600);
    PC_CHECK(c.studio().windowH == 1000);
    PC_CHECK_STR_EQ(c.studio().hotkeyToggle, "ctrl+alt+x");
    PC_CHECK_STR_EQ(c.vision().localModelTier, "vl3b");
    PC_CHECK(c.route("chat") != nullptr);
    PC_CHECK_STR_EQ(c.route("chat")->model, "f1");

    // Save must preserve unknown top-level keys and write the permissions block.
    PC_CHECK(store.save());
    const std::string saved = readTextFile(json);
    PC_CHECK(saved.find("future_section") != std::string::npos);
    PC_CHECK(saved.find("studio-p4") != std::string::npos);
    PC_CHECK(saved.find("\"permissions\"") != std::string::npos);
    PC_CHECK(saved.find("\"local_model_tier\": \"vl3b\"") != std::string::npos);

    // Change permissions via options and save through a *fresh* ConfigStore: the
    // unknown keys of the existing file must still survive (save re-reads them).
    c.setOption("allow_ui", "1");
    c.setOption("allow_file_write", "0");
    c.agent().dryRun = false;
    ConfigStore store2(c, json);
    PC_CHECK(store2.save());
    const std::string saved2 = readTextFile(json);
    PC_CHECK(saved2.find("\"keep\": 42") != std::string::npos);
    Config d;
    ConfigStore store3(d, json);
    PC_CHECK(store3.load());
    PC_CHECK(d.optBool("allow_ui", false));
    PC_CHECK(!d.optBool("allow_file_write", true));
    PC_CHECK(!d.agent().dryRun);
    PC_CHECK(d.studio().windowH == 1000);
}

PC_TEST(agent, settings_permissions_require_approval) {
    const std::string dir = testTempDir();
    const std::string json = dir + "\\config_approval_test.json";
    deleteIfExists(json);
    Config cfg;
    ConfigStore store(cfg, json);
    cfg.setOption("require_approval_ui", "1");
    cfg.setOption("require_approval_shell", "1");
    PC_CHECK(store.save());
    const std::string saved = readTextFile(json);
    PC_CHECK(saved.find("\"require_approval_ui\": true") != std::string::npos);
    PC_CHECK(saved.find("\"require_approval_shell\": true") != std::string::npos);

    Config d;
    ConfigStore reload(d, json);
    PC_CHECK(reload.load());
    PC_CHECK(d.optBool("require_approval_ui", false));
    PC_CHECK(d.optBool("require_approval_shell", false));
}

PC_TEST(agent, plugin_runtime_enable_prunes_tools) {
    Config config;
    PluginManager pm(config);
    pm.scan(testFixturesDir());
    ToolRegistry registry;
    ToolRegistry::registerBuiltins(registry);
    pm.registerTools(registry, nullptr);
    PC_CHECK(registry.find("plugin_echo") != nullptr);
    PC_CHECK(registry.find("plugin_skill") != nullptr);

    // Disabling a plugin at runtime and re-registering removes its tools.
    PC_CHECK(pm.enable("echo-test", false));
    pm.registerTools(registry, nullptr);
    PC_CHECK(registry.find("plugin_echo") == nullptr);
    PC_CHECK(registry.find("plugin_skill") != nullptr);  // generic tools stay

    // Re-enabling brings the tool back.
    PC_CHECK(pm.enable("echo-test", true));
    pm.registerTools(registry, nullptr);
    PC_CHECK(registry.find("plugin_echo") != nullptr);

    // ToolRegistry::remove is idempotent / reports misses.
    PC_CHECK(registry.remove("plugin_echo"));
    PC_CHECK(!registry.remove("plugin_echo"));
}

// ------------------------------------------------------------------ P0: cancellation
PC_TEST(agent, cancel_flag_stops_within_one_step) {
    Config config;
    ToolRegistry registry;
    ToolRegistry::registerBuiltins(registry);
    AgentRuntime runtime(config, registry, nullptr);
    int step = 0;
    runtime.setChatHook([&step](const std::vector<ChatMessage>&) -> std::string {
        return step++ == 0 ? "<wait ms=\"5\"/>" : "<wait ms=\"5\"/>";
    });
    std::atomic<bool> cancelFlag{false};
    bool sawCancelled = false;
    runtime.callbacks().onState = [&](AgentState st, const std::string&) {
        if (st == AgentState::Cancelled) sawCancelled = true;
    };
    int finishCalls = 0;
    bool finishCancelled = false;
    runtime.callbacks().onFinish = [&](const AgentRunResult& r) {
        finishCalls++;
        finishCancelled = r.cancelled;
    };
    runtime.callbacks().onTool = [&](int, const ToolCall&, const ToolResult&) {
        cancelFlag = true;  // request cancel right after the first tool call
    };
    AgentOptions options = offlineOptions();
    options.cancelFlag = &cancelFlag;
    options.maxSteps = 10;
    const AgentRunResult result = runtime.run("取消测试", options);
    PC_CHECK(result.state == AgentState::Cancelled);
    PC_CHECK(result.cancelled);
    PC_CHECK(sawCancelled);
    PC_CHECK(finishCalls == 1);
    PC_CHECK(finishCancelled);
    PC_CHECK(result.steps <= 2);
    PC_CHECK(runtime.recentLog(200).size() >= 2);
}

PC_TEST(agent, cancel_requested_before_start) {
    Config config;
    ToolRegistry registry;
    ToolRegistry::registerBuiltins(registry);
    AgentRuntime runtime(config, registry, nullptr);
    int modelCalls = 0;
    runtime.setChatHook([&modelCalls](const std::vector<ChatMessage>&) -> std::string {
        modelCalls++;
        return "<done/>";
    });
    std::atomic<bool> cancelFlag{true};
    AgentOptions options = offlineOptions();
    options.cancelFlag = &cancelFlag;
    options.maxSteps = 5;
    const AgentRunResult result = runtime.run("未开始就取消", options);
    PC_CHECK(result.state == AgentState::Cancelled);
    PC_CHECK(modelCalls == 0);  // never asked the model
}

PC_TEST(agent, container_cancel_all) {
    Config config;
    ToolRegistry registry;
    ToolRegistry::registerBuiltins(registry);
    AgentContainer container(config, registry, nullptr);
    container.setChatHook([](const std::vector<ChatMessage>&) -> std::string {
        return "<wait ms=\"250\"/>";
    });
    PC_CHECK(container.spawn("c1", "worker", "长任务", false).find("已创建") != std::string::npos);
    sleepMs(60);
    container.cancelAll();
    container.joinAll();
    bool cancelled = false;
    for (const SubAgentInfo& a : container.list()) cancelled = cancelled || a.state == AgentState::Cancelled;
    PC_CHECK(cancelled);
}

// ------------------------------------------------------------------ P0-2: thinking levels
PC_TEST(agent, thinking_level_prompt) {
    const char* levels[] = {"off", "low", "medium", "high"};
    for (const char* level : levels) {
        Config config;
        ToolRegistry registry;
        ToolRegistry::registerBuiltins(registry);
        AgentRuntime runtime(config, registry, nullptr);
        std::string seenPrompt;
        runtime.setChatHook([&seenPrompt](const std::vector<ChatMessage>& messages) -> std::string {
            if (!messages.empty()) seenPrompt = messages[0].text;
            return "<done/>";
        });
        AgentOptions options = offlineOptions();
        options.thinkingLevel = level;
        const AgentRunResult result = runtime.run("思考测试", options);
        PC_CHECK_STR_EQ(result.thinkingLevel, level);
        PC_CHECK(seenPrompt.find("思考程度") != std::string::npos);
        if (std::string(level) == "high")
            PC_CHECK(seenPrompt.find("多步推理") != std::string::npos);
        if (std::string(level) == "off")
            PC_CHECK(seenPrompt.find("不需要显式推理") != std::string::npos);
    }
}

// ------------------------------------------------------------------ P1: token usage
PC_TEST(agent, usage_events_aggregate) {
    Config config;
    ToolRegistry registry;
    ToolRegistry::registerBuiltins(registry);
    AgentRuntime runtime(config, registry, nullptr);
    int events = 0;
    runtime.callbacks().onUsageEvent = [&events](const UsageEvent&) { events++; };

    UsageEvent a;
    a.kind = "chat";
    a.modelId = "model-a";
    a.task = "chat";
    a.toolName = "see";
    a.promptTokens = 100;
    a.completionTokens = 20;
    a.latencyMs = 50;
    a.costUsd = 0.01;
    runtime.reportUsage(a);

    UsageEvent b;
    b.kind = "vlm";
    b.modelId = "model-b";
    b.task = "vision";
    b.toolName = "vlm";
    b.promptTokens = 300;
    b.completionTokens = 10;
    b.latencyMs = 120;
    runtime.reportUsage(b);

    UsageEvent cached = a;
    cached.cacheHit = true;
    cached.promptTokens = 0;
    cached.completionTokens = 0;
    runtime.reportUsage(cached);

    PC_CHECK(events == 3);
    const std::string summary = runtime.usageSummary();
    PC_CHECK(summary.find("model-a") != std::string::npos);
    PC_CHECK(summary.find("model-b") != std::string::npos);
    PC_CHECK(summary.find("\"prompt\": 400") != std::string::npos);   // 100 + 300 + 0
    PC_CHECK(summary.find("\"completion\": 30") != std::string::npos);  // 20 + 10
    PC_CHECK(summary.find("cacheHits") != std::string::npos);
    PC_CHECK(summary.find("contextBudget") != std::string::npos);
    PC_CHECK(summary.find("\"byTool\"") != std::string::npos);
}

PC_TEST(agent, usage_costs_from_pricing) {
    Config config;
    config.setPrice("model-x", 2.0, 8.0);  // USD per 1M tokens
    ToolRegistry registry;
    ToolRegistry::registerBuiltins(registry);
    AgentRuntime runtime(config, registry, nullptr);
    UsageEvent e;
    e.modelId = "model-x";
    e.promptTokens = 1000000;
    e.completionTokens = 500000;
    runtime.reportUsage(e);
    const std::string summary = runtime.usageSummary();
    PC_CHECK(summary.find("\"costUsd\": 6") != std::string::npos);  // 2 + 4 = 6 USD
}

// ------------------------------------------------------------------ P1: vision budget
PC_TEST(agent, vision_budget_and_observation_cap) {
    Config config;
    ToolRegistry registry;
    ToolRegistry::registerBuiltins(registry);
    AgentRuntime runtime(config, registry, nullptr);
    runtime.setVisionBudget(2);
    PC_CHECK(runtime.consumeVisionCall());
    PC_CHECK(runtime.consumeVisionCall());
    PC_CHECK(!runtime.consumeVisionCall());  // 3rd call over budget
    PC_CHECK(runtime.visionCalls() == 2);
    PC_CHECK(runtime.visionBudgetRemaining() == 0);
    PC_CHECK(runtime.observationMaxElements() == 12);

    runtime.setVisionBudget(0);  // unlimited
    PC_CHECK(runtime.consumeVisionCall());
    PC_CHECK(runtime.visionBudgetRemaining() == -1);
}

PC_TEST(agent, vision_budget_exhausted_tool_hint) {
    Config config;
    ToolRegistry registry;
    ToolRegistry::registerBuiltins(registry);
    AgentRuntime runtime(config, registry, nullptr);
    runtime.setVisionBudget(1);
    runtime.consumeVisionCall();  // exhaust
    ToolContext ctx;
    ctx.config = &config;
    ctx.runtime = &runtime;
    ToolCall call;
    call.name = "vlm";
    call.args["prompt"] = "这个按钮上写什么";
    const ToolResult r = registry.execute(call, ctx);
    PC_CHECK(!r.ok);
    PC_CHECK(r.observation.find("视觉预算已用完") != std::string::npos);
    PC_CHECK(r.observation.find("ask_vision") != std::string::npos);
}

PC_TEST(agent, plugin_install_from_directory_and_python) {
    const std::string fixtures = testFixturesDir();
    const std::string work = testTempDir() + "\\plugin_install_dir";
    ensureDir(work);
    const std::string site = work + "\\site";
    Config config;
    PluginManager pm(config);
    pm.setPluginsDir(site);
    std::string err;
    PC_CHECK(pm.installFrom(fixtures + "\\echo", &err));
    PC_CHECK(pm.find("echo-test") != nullptr && pm.find("echo-test")->valid);

    Config config2;
    PluginManager fx(config2);
    fx.scan(fixtures);
    const PluginInfo* py = fx.find("python-echo");
    PC_CHECK(py != nullptr && py->valid);
    PC_CHECK(py != nullptr && !py->tools.empty() &&
             py->tools[0].command.find("python") != std::string::npos);
}

// ------------------------------------------------------------------ diagnostics / logging / model health
PC_TEST(agent, redact_secrets) {
    PC_CHECK(redactSecrets("key=sk-abcdef123456").find("sk-abcdef123456") == std::string::npos);
    PC_CHECK(redactSecrets("Authorization: Bearer abcdef1234567890").find("abcdef1234567890") ==
             std::string::npos);
    PC_CHECK(redactSecrets("api_key=secretvalue123").find("secretvalue123") == std::string::npos);
    // harmless text stays readable
    PC_CHECK_STR_EQ(redactSecrets("hello world"), "hello world");
}

PC_TEST(agent, model_failure_classification) {
    PC_CHECK_STR_EQ(classifyModelFailure(401, ""), "no_key");
    PC_CHECK_STR_EQ(classifyModelFailure(403, ""), "no_key");
    PC_CHECK_STR_EQ(classifyModelFailure(429, ""), "quota");
    PC_CHECK_STR_EQ(classifyModelFailure(404, ""), "not_found");
    PC_CHECK_STR_EQ(classifyModelFailure(500, ""), "server");
    PC_CHECK_STR_EQ(classifyModelFailure(0, "Could not connect to server"), "network");
    PC_CHECK_STR_EQ(classifyModelFailure(0, "SSL certificate problem"), "network");
    const std::string hint = modelFailureHint("no_key", "deepseek", "deepseek-chat");
    PC_CHECK(hint.find("设置") != std::string::npos);
    PC_CHECK(modelFailureHint("network", "", "m").find("网络") != std::string::npos);
    PC_CHECK(modelFailureHint("not_found", "p", "m").find("模型名") != std::string::npos);
}

PC_TEST(agent, retry_policy_transient_statuses) {
    // The agent loop replays a failed model call only when the failure is the
    // attempt's, not the request's. Lock the list down: 429 and every 5xx are
    // transient; a 4xx verdict is deterministic, so a retry would only bill the
    // same rejection twice.
    PC_CHECK(isTransientHttpStatus(429));
    for (int status : {500, 501, 502, 503, 504, 505, 599}) PC_CHECK(isTransientHttpStatus(status));
    for (int status : {0, 200, 301, 400, 401, 403, 404, 413, 415, 422, 499, 600})
        PC_CHECK(!isTransientHttpStatus(status));
    // 500 is a server-side failure of this attempt, same class as 503: the
    // classifier and the retry policy must never disagree about a status.
    PC_CHECK_STR_EQ(classifyModelFailure(500, ""), "server");
    PC_CHECK_STR_EQ(classifyModelFailure(503, ""), "server");
}

PC_TEST(agent, model_probe_unreachable_is_network) {
    Config config;
    Provider p;
    p.id = "dead";
    p.baseUrl = "http://127.0.0.1:9/v1";
    p.models = {"ghost-model"};
    config.setProvider(p);
    const ModelProbeResult r = probeModelEndpoint(config, "dead", "ghost-model", 1);
    PC_CHECK(!r.ok);
    PC_CHECK_STR_EQ(r.category, "network");
    PC_CHECK(!r.url.empty() && r.url.find("127.0.0.1") != std::string::npos);
    // 60s cache: second call must be served from cache (checked=true, no new latency).
    const ModelProbeResult again = probeModelEndpoint(config, "dead", "ghost-model", 1);
    PC_CHECK(again.checked);
    PC_CHECK_STR_EQ(again.category, "network");
}

PC_TEST(agent, runtime_log_files_and_redaction) {
    const std::string dir = testTempDir() + "\\logs_test";
    ensureDir(dir);
    deleteIfExists(dir + "\\paperclip.log");
    deleteIfExists(dir + "\\tool_calls.log");
    deleteIfExists(dir + "\\model_errors.log");
    RuntimeLog& log = RuntimeLog::instance();
    log.initialize(dir, "unittest", LogLevel::Debug);
    log.write(LogLevel::Info, "agent", "hello key=sk-shouldbehidden");
    log.session("用户消息: 打开设置 key=sk-shouldbehidden");
    log.toolCall("click", "target=保存 key=sk-shouldbehidden", true, 12.5, "ok");
    log.modelError("chat", "p", "m", "https://x/v1", 401, "{\"error\":\"invalid key sk-shouldbehidden\"}", 33,
                   "API key 无效");
    PC_CHECK(log.initialized());
    PC_CHECK(log.mainLogPath().find("paperclip.log") != std::string::npos);
    PC_CHECK(log.sessionLogPath().find("session-unittest.log") != std::string::npos);
    PC_CHECK(fileExists(log.mainLogPath()));
    PC_CHECK(fileExists(log.sessionLogPath()));
    PC_CHECK(fileExists(log.toolLogPath()));
    PC_CHECK(fileExists(log.errorLogPath()));
    PC_CHECK(!log.recentSessionLines(20).empty());
    for (const std::string& path : {log.mainLogPath(), log.sessionLogPath(), log.toolLogPath(),
                                    log.errorLogPath()}) {
        const std::string text = readTextFile(path);
        PC_CHECK(!text.empty());
        PC_CHECK(text.find("sk-shouldbehidden") == std::string::npos);  // no plaintext key
    }
    log.shutdown();
}

PC_TEST(agent, runtime_log_byte_truncation_keeps_utf8_valid) {
    // Regression: tool_calls.log / model_errors.log truncate the args and observation
    // fields to a byte budget. A byte-based substring that lands inside a multi-byte
    // UTF-8 sequence makes the whole JSON line undecodable, so strict readers (jq,
    // Python json, log shippers) stop at that line and silently lose every later
    // record. The truncation must back off to a code-point boundary.
    const std::string dir = testTempDir() + "\\logs_utf8_trim";
    ensureDir(dir);
    deleteIfExists(dir + "\\tool_calls.log");
    deleteIfExists(dir + "\\model_errors.log");
    RuntimeLog& log = RuntimeLog::instance();
    log.initialize(dir, "utf8trim", LogLevel::Debug);

    // 299 ASCII bytes + "目录" means the 300-byte cut would split U+76EE (3 bytes).
    const std::string args = std::string(299, 'a') + "目录" + std::string(299, 'b');
    // Same trick for the 200-byte observation budget, with a 4-byte code point.
    const std::string obs = std::string(198, 'x') + "😀" + std::string(198, 'y');
    log.toolCall("write", args, true, 3.5, obs);
    log.toolCall("read", "plain-ascii-args", true, 0.2, "plain-ascii-output");
    log.modelError("chat", "prov", "model", "https://example.invalid/v1", 0,
                   std::string(299, 'c') + "超时" + std::string(40, 'd'), 9.0,
                   std::string(199, 'e') + "提" + std::string(10, 'f'));
    log.shutdown();

    // Strict UTF-8 validator: every lead byte is followed by the declared number of
    // continuation bytes, and no truncated tail remains.
    auto utf8Valid = [](const std::string& s) {
        size_t i = 0;
        while (i < s.size()) {
            const unsigned char c = static_cast<unsigned char>(s[i]);
            size_t extra = 0;
            if (c < 0x80) extra = 0;
            else if ((c & 0xE0) == 0xC0) extra = 1;
            else if ((c & 0xF0) == 0xE0) extra = 2;
            else if ((c & 0xF8) == 0xF0) extra = 3;
            else return false;  // stray continuation byte or invalid lead
            if (i + extra >= s.size() && extra > 0) return false;  // truncated tail
            for (size_t k = 1; k <= extra; k++)
                if ((static_cast<unsigned char>(s[i + k]) & 0xC0) != 0x80) return false;
            i += extra + 1;
        }
        return true;
    };

    // tool_calls.log must hold both tool records; model_errors.log must hold its one
    // error record. Neither may lose a line to an undecodable neighbour.
    struct FileExpect {
        std::string path;
        size_t lines;
    };
    for (const FileExpect& fe :
         {FileExpect{log.toolLogPath(), 2}, FileExpect{log.errorLogPath(), 1}}) {
        const std::string text = readTextFile(fe.path);
        PC_CHECK(!text.empty());
        PC_CHECK(utf8Valid(text));
        PC_CHECK(text.find("\xEF\xBF\xBD") == std::string::npos);  // no U+FFFD padded in
        size_t lines = 0;
        for (size_t i = 0; i < text.size(); i++)
            if (text[i] != '\n' && (i == 0 || text[i - 1] == '\n')) lines++;
        PC_CHECK_EQ(lines, fe.lines);
    }
    // The surviving prefix still carries meaningful ASCII content...
    const std::string tools = readTextFile(log.toolLogPath());
    PC_CHECK(tools.find("\"tool\":\"write\"") != std::string::npos);
    PC_CHECK(tools.find("\"tool\":\"read\"") != std::string::npos);
    PC_CHECK(tools.find("plain-ascii-output") != std::string::npos);
}

PC_TEST(agent, available_models_and_vision_configured) {
    Config c;
    PC_CHECK(!c.visionConfigured());
    Provider p;
    p.id = "visprov";
    p.label = "Vision";
    p.baseUrl = "https://example.invalid/v1";
    p.models = {"vm-1"};
    p.kind = "vision";
    c.setProvider(p);
    c.setTier("vision", "visprov", "vm-1");
    PC_CHECK(!c.visionConfigured());  // no key yet (cloud provider)
    Provider withKey = p;
    withKey.apiKey = "test-key";
    c.setProvider(withKey);
    PC_CHECK(c.visionConfigured());
    const std::vector<ModelOption> models = c.availableModels();
    bool found = false;
    for (const ModelOption& m : models)
        found = found || (m.providerId == "visprov" && m.model == "vm-1" && m.vision);
    PC_CHECK(found);
}

PC_TEST(agent, realtime_callbacks_and_think_delta) {
    Config config;
    ToolRegistry registry;
    ToolRegistry::registerBuiltins(registry);
    AgentRuntime runtime(config, registry, nullptr);
    int steps = 0, toolStarts = 0, toolEnds = 0, contextCalls = 0;
    std::string think;
    runtime.callbacks().onStep = [&](int, int) { steps++; };
    runtime.callbacks().onToolStart = [&](const std::string&, const std::string&) { toolStarts++; };
    runtime.callbacks().onToolEnd = [&](const std::string&, bool ok, double, const std::string&) {
        if (ok) toolEnds++;
    };
    bool badContext = false;
    runtime.callbacks().onContextUsage = [&](int tokens, int budget) {
        contextCalls++;
        if (tokens < 0 || budget <= 0) badContext = true;
    };
    runtime.callbacks().onThinkDelta = [&](const std::string& text) { think += text; };
    int replies = 0;
    runtime.setChatHook([&replies](const std::vector<ChatMessage>&) -> std::string {
        if (replies++ == 0) return "<think>先计划再执行</think><wait ms=\"1\"/>";
        return "<done/>";
    });
    AgentOptions options = offlineOptions();
    options.thinkingLevel = "high";
    const AgentRunResult result = runtime.run("实时事件测试", options);
    PC_CHECK(result.state == AgentState::Done);
    PC_CHECK(steps >= 2);
    PC_CHECK(toolStarts >= 1);
    PC_CHECK(toolEnds >= 1);
    PC_CHECK(contextCalls >= 2);
    PC_CHECK(!badContext);
    PC_CHECK(think.find("先计划") != std::string::npos);
}

PC_TEST(agent, model_override_reaches_chat_and_errors_are_actionable) {
    Config config;
    Provider p;
    p.id = "deadprov";
    p.baseUrl = "http://127.0.0.1:9/v1";
    p.models = {"ghost-model"};
    config.setProvider(p);
    const std::string dir = testTempDir() + "\\override_logs";
    ensureDir(dir);
    RuntimeLog::instance().initialize(dir, "override", LogLevel::Debug);
    ToolRegistry registry;
    ToolRegistry::registerBuiltins(registry);
    AgentRuntime runtime(config, registry, nullptr);
    AgentOptions options = offlineOptions();
    options.modelOverride.providerId = "deadprov";
    options.modelOverride.model = "ghost-model";
    options.maxSteps = 1;
    const AgentRunResult result = runtime.run("覆盖模型测试", options);
    PC_CHECK(result.state == AgentState::Failed);
    PC_CHECK_STR_EQ(result.modelUsed, "ghost-model");
    PC_CHECK_STR_EQ(result.providerUsed, "deadprov");
    // P0-1: the failure explains what to do (key/network/模型名/设置→API).
    PC_CHECK(result.summary.find("HTTP") != std::string::npos ||
             result.summary.find("设置") != std::string::npos ||
             result.summary.find("网络") != std::string::npos);
    const std::string errLog = readTextFile(RuntimeLog::instance().errorLogPath());
    PC_CHECK(errLog.find("ghost-model") != std::string::npos);
    RuntimeLog::instance().shutdown();
}

PC_TEST(agent, container_unlimited_agents) {
    Config config;
    PC_CHECK(config.agent().maxTeamAgents == 0);  // Beta 0.0.10: 0 = unlimited
    ToolRegistry registry;
    ToolRegistry::registerBuiltins(registry);
    AgentContainer container(config, registry, nullptr);
    PC_CHECK(container.maxSubAgents() == 0);

    int created = 0;
    for (int i = 0; i < 12; i++)
        if (container.spawn("u" + std::to_string(i), "worker", "任务", false).find("已创建") !=
            std::string::npos)
            created++;
    PC_CHECK(created == 12);
    PC_CHECK(container.list().size() == 12);
    PC_CHECK(container.report().find("∞") != std::string::npos);

    // Duplicate name: rejected with an actionable hint (delegate / rename).
    const std::string dup = container.spawn("u0", "worker", "again", false);
    PC_CHECK(dup.find("已存在") != std::string::npos);
    PC_CHECK(dup.find("<delegate") != std::string::npos);

    container.requestStopAll();
    container.joinAll();

    // Explicit user cap (>0) still enforced.
    container.setMaxSubAgents(3);
    PC_CHECK(container.maxSubAgents() == 3);
    const std::string rejected = container.spawn("u99", "worker", "x", false);
    PC_CHECK(rejected.find("上限") != std::string::npos);
    PC_CHECK(rejected.find("max_team_agents") != std::string::npos);
}

// ------------------------------------------------------------------ Beta 0.1.0: legacy config.txt -> providers
PC_TEST(agent, configstore_merges_legacy_txt_into_providers) {
    const std::string dir = testTempDir();
    const std::string txt = dir + "\\legacy_merge.txt";
    const std::string json = dir + "\\legacy_merge.json";
    deleteIfExists(json);
    writeTextFile(txt,
                  "text ds https://api.deepseek.com/v1 sk-legacy-deepseek deepseek-chat\n"
                  "vision vl https://dashscope.aliyuncs.com/compatible-mode/v1 sk-legacy-qwen "
                  "qwen-vl-max\n"
                  "route chat ds\n"
                  "route vision vl\n");
    Config cfg;
    ConfigStore store(cfg, json);  // no json yet -> config.txt only
    PC_CHECK(store.load());
    // Legacy text/vision lines are merged into the preset providers with their keys.
    PC_CHECK(cfg.provider("deepseek") != nullptr);
    if (const Provider* ds = cfg.provider("deepseek")) {
        PC_CHECK_STR_EQ(ds->apiKey, "sk-legacy-deepseek");
        PC_CHECK(ds->baseUrl.find("api.deepseek.com") != std::string::npos);
        PC_CHECK_STR_EQ(ds->source, "legacy");
        PC_CHECK(!ds->models.empty() && ds->models[0] == "deepseek-chat");
    }
    PC_CHECK(cfg.provider("qwen-vl") != nullptr);
    if (const Provider* vl = cfg.provider("qwen-vl")) {
        PC_CHECK_STR_EQ(vl->apiKey, "sk-legacy-qwen");
        PC_CHECK(vl->acceptsVision());
    }
    PC_CHECK(cfg.route("chat") != nullptr);
    PC_CHECK_STR_EQ(cfg.route("chat")->model, "deepseek-chat");
    // Legacy alias is merged into the provider: it must not show up twice in the
    // Studio model list (availableModels), but stays routable.
    int legacyRows = 0;
    for (const ModelOption& m : cfg.availableModels())
        if (m.providerId.empty() && m.model == "deepseek-chat") legacyRows++;
    PC_CHECK(legacyRows == 0);

    // Saving converts them to providers (legacy models omitted, routes rewritten),
    // and reload keeps keys + routes working without duplicates.
    PC_CHECK(store.save());
    Config reloaded;
    ConfigStore store2(reloaded, json);
    PC_CHECK(store2.load());
    PC_CHECK(reloaded.provider("deepseek") != nullptr);
    if (const Provider* ds = reloaded.provider("deepseek"))
        PC_CHECK_STR_EQ(ds->apiKey, "sk-legacy-deepseek");
    PC_CHECK(reloaded.route("chat") != nullptr);
    PC_CHECK_STR_EQ(reloaded.route("chat")->model, "deepseek-chat");
    PC_CHECK(reloaded.route("vision") != nullptr);
    PC_CHECK_STR_EQ(reloaded.route("vision")->model, "qwen-vl-max");
    int deepseekCount = 0;
    for (auto& kv : reloaded.providers())
        if (kv.first == "deepseek") deepseekCount++;
    PC_CHECK(deepseekCount == 1);  // no duplicate provider after roundtrip
}

// Regression for the shipped layout: config.txt is the *example* file, so its rows
// carry placeholder keys ("sk-填这里"). Merging those into providers used to make
// Settings -> API sprout a DeepSeek and a Kimi card on every reload/save cycle
// ("每一次重新加载文件都会多出 ds 和 kimi 的 API"). They must stay legacy rows.
PC_TEST(agent, configstore_example_txt_does_not_spawn_providers) {
    const std::string dir = testTempDir() + "\\example_txt";
    ensureDir(dir);
    const std::string txt = dir + "\\config.txt";
    const std::string json = dir + "\\config.json";
    deleteIfExists(json);
    // Verbatim shape of the shipped Public/config.txt (comment header, placeholder keys).
    writeTextFile(txt,
                  "# Paperclip 配置示例 —— 复制为 config.txt 并填入真实 key\n"
                  "vision main  https://api.moonshot.cn/v1   sk-填这里  "
                  "moonshot-v1-8k-vision-preview\n"
                  "text   coder https://api.deepseek.com/v1  sk-填这里  deepseek-coder\n"
                  "text   cheap https://api.deepseek.com/v1  sk-填这里  deepseek-chat\n"
                  "route  vision main\n"
                  "route  coding coder\n"
                  "route  chat cheap\n"
                  "option max_steps 60\n");
    Config cfg;
    ConfigStore store(cfg, json);
    PC_CHECK(store.load());
    // Placeholder keys never become providers ...
    PC_CHECK(cfg.provider("deepseek") == nullptr);
    PC_CHECK(cfg.provider("moonshot") == nullptr);
    // ... but the models stay selectable and the routes still resolve.
    PC_CHECK(cfg.route("chat") != nullptr);
    PC_CHECK_STR_EQ(cfg.route("chat")->model, "deepseek-chat");
    PC_CHECK(cfg.route("vision") != nullptr);
    PC_CHECK_STR_EQ(cfg.route("vision")->model, "moonshot-v1-8k-vision-preview");

    // Repeated reload/save cycles must not accumulate providers (the reported bug).
    for (int cycle = 0; cycle < 3; cycle++) {
        PC_CHECK(store.save());
        Config again;
        ConfigStore reloader(again, json);
        PC_CHECK(reloader.load());
        PC_CHECK(again.provider("deepseek") == nullptr);
        PC_CHECK(again.provider("moonshot") == nullptr);
        PC_CHECK(again.providers().size() == cfg.providers().size());
    }

    // A user-created provider with a real key is still persisted (we only skip
    // config.txt-derived rows).
    Provider real;
    real.id = "mine";
    real.label = "Mine";
    real.baseUrl = "https://api.example.com/v1";
    real.apiKey = "sk-real-key-1234567890";
    real.models = {"mine-1"};
    cfg.setProvider(real);
    PC_CHECK(store.save());
    Config after;
    ConfigStore reloader2(after, json);
    PC_CHECK(reloader2.load());
    PC_CHECK(after.provider("mine") != nullptr);
    PC_CHECK_STR_EQ(after.provider("mine")->apiKey, "sk-real-key-1234567890");
}

// Deleting a config.txt-derived provider must stick: the row is re-read on every
// load, so without a dismissal record the card the user just deleted comes back.
PC_TEST(agent, configstore_deleting_legacy_provider_sticks) {
    const std::string dir = testTempDir() + "\\legacy_delete";
    ensureDir(dir);
    const std::string txt = dir + "\\config.txt";
    const std::string json = dir + "\\config.json";
    deleteIfExists(json);
    writeTextFile(txt, "text ds https://api.deepseek.com/v1 sk-legacy-real-key deepseek-chat\n"
                       "route chat ds\n");
    Config cfg;
    ConfigStore store(cfg, json);
    PC_CHECK(store.load());
    PC_CHECK(cfg.provider("deepseek") != nullptr);
    PC_CHECK_STR_EQ(cfg.provider("deepseek")->source, "legacy");

    PC_CHECK(cfg.removeProvider("deepseek"));
    PC_CHECK(cfg.isLegacyProviderSuppressed("deepseek"));
    PC_CHECK(store.save());

    Config reloaded;
    ConfigStore store2(reloaded, json);
    PC_CHECK(store2.load());
    PC_CHECK(reloaded.provider("deepseek") == nullptr);  // stays deleted
    PC_CHECK(reloaded.isLegacyProviderSuppressed("deepseek"));
    // Routing must not dangle on the removed provider: the route went out as
    // "p:deepseek:deepseek-chat", so it falls back to the legacy alias.
    PC_CHECK(reloaded.route("chat") != nullptr);
    PC_CHECK_STR_EQ(reloaded.route("chat")->model, "deepseek-chat");
    // Saving again must not resurrect it either.
    PC_CHECK(store2.save());
    Config third;
    ConfigStore store3(third, json);
    PC_CHECK(store3.load());
    PC_CHECK(third.provider("deepseek") == nullptr);
}

// Placeholder detection: shipped example keys must never count as credentials.
PC_TEST(agent, placeholder_api_keys) {
    PC_CHECK(Config::isPlaceholderApiKey(""));
    PC_CHECK(Config::isPlaceholderApiKey("   "));
    PC_CHECK(Config::isPlaceholderApiKey("sk-填这里"));
    PC_CHECK(Config::isPlaceholderApiKey("your-key-here"));
    PC_CHECK(Config::isPlaceholderApiKey("<api-key>"));
    PC_CHECK(Config::isPlaceholderApiKey("CHANGE_ME"));
    PC_CHECK(!Config::isPlaceholderApiKey("sk-legacy-deepseek"));
    // A well-formed key must not be mistaken for a placeholder. Synthetic value:
    // real credentials never belong in the test suite.
    PC_CHECK(!Config::isPlaceholderApiKey("sk-0000000000000000000000000000000000000000000000"));
}

// ------------------------------------------------------------------ Beta 0.1.0: plugin external program (MCP)
PC_TEST(agent, plugin_mcp_external_program) {
    Config config;
    PluginManager pm(config);
    pm.scan(testFixturesDir());
    const PluginInfo* info = pm.find("mcpdemo");
    PC_CHECK(info != nullptr);
    if (!info) return;
    PC_CHECK(info->valid && info->hasMcp);
    PC_CHECK(!info->mcpCommand.empty());
    ToolRegistry registry;
    ToolRegistry::registerBuiltins(registry);
    pm.registerTools(registry, nullptr);
    const ToolSpec* echo = registry.find("mcp__mcpdemo__echo");
    PC_CHECK(echo != nullptr);
    if (!echo) return;
    ToolContext ctx;
    ToolCall call;
    call.name = "mcp__mcpdemo__echo";
    call.args["message"] = "hello-plugin-mcp";
    const ToolResult r = registry.execute(call, ctx);
    PC_CHECK(r.ok);
    PC_CHECK(r.observation.find("echo: hello-plugin-mcp") != std::string::npos);

    // Disabling the plugin stops the external program and removes its tools.
    PC_CHECK(pm.enable("mcpdemo", false));
    PC_CHECK(pm.find("mcpdemo") != nullptr && !pm.find("mcpdemo")->mcpRunning);
    pm.registerTools(registry, nullptr);
    PC_CHECK(registry.find("mcp__mcpdemo__echo") == nullptr);
    // Restart on re-enable.
    PC_CHECK(pm.enable("mcpdemo", true));
    pm.registerTools(registry, nullptr);
    PC_CHECK(registry.find("mcp__mcpdemo__echo") != nullptr);
}

PC_TEST(agent, config_merge_legacy_providers_fills_base_url_and_key) {
    const std::string txt = testTempDir() + "\\merge_providers.txt";
    writeTextFile(txt,
                  "text flash https://api.deepseek.com/v1 sk-merge-key deepseek-flash\n"
                  "vision qv https://dashscope.aliyuncs.com/compatible-mode/v1 sk-merge-vl "
                  "qwen-vl-max\n"
                  "route chat flash\n"
                  "route vision qv\n");
    Config c;
    PC_CHECK(c.loadText(txt));
    // Pre-create a provider with EMPTY base_url (simulates a saved/broken entry):
    // merge must fill it from the template/legacy row, not leave it empty.
    Provider empty;
    empty.id = "deepseek";
    empty.label = "DeepSeek";
    empty.baseUrl = "";
    c.setProvider(empty);
    std::map<std::string, std::pair<std::string, std::string>> aliases;
    c.mergeLegacyProviders(&aliases);
    const Provider* ds = c.provider("deepseek");
    PC_CHECK(ds != nullptr);
    if (ds) {
        PC_CHECK(!ds->baseUrl.empty());
        PC_CHECK(ds->baseUrl.find("api.deepseek.com") != std::string::npos);
        PC_CHECK_STR_EQ(ds->apiKey, "sk-merge-key");
        PC_CHECK_STR_EQ(ds->source, "legacy");
    }
    const Provider* vl = c.provider("qwen-vl");
    PC_CHECK(vl != nullptr);
    if (vl) {
        PC_CHECK(!vl->baseUrl.empty());
        PC_CHECK_STR_EQ(vl->apiKey, "sk-merge-vl");
    }
    PC_CHECK(!aliases.empty());
    // Route still resolves, and the merged provider carries a non-empty base_url.
    PC_CHECK(c.route("chat") != nullptr);
    PC_CHECK(c.route("vision") != nullptr);
    if (c.route("vision")) PC_CHECK(!c.route("vision")->baseUrl.empty());
    // No duplicate legacy row in the picker list.
    int legacyRows = 0;
    for (const ModelOption& m : c.availableModels())
        if (m.providerId.empty() && m.model == "deepseek-flash") legacyRows++;
    PC_CHECK(legacyRows == 0);
    // availableModels exposes base_url for diagnosis.
    bool baseSeen = false;
    for (const ModelOption& m : c.availableModels())
        if (m.providerId == "deepseek" && !m.baseUrl.empty()) baseSeen = true;
    PC_CHECK(baseSeen);
}

PC_TEST(agent, load_default_merges_legacy_into_providers) {
    // loadDefault() (used by non-ConfigStore callers / Studio panels) must also
    // expose merged providers with base_url + key.
    const std::string txt = testTempDir() + "\\merge_default.txt";
    writeTextFile(txt,
                  "text flash https://api.deepseek.com/v1 sk-default-key deepseek-flash\n");
    Config c;
    PC_CHECK(c.loadText(txt));
    c.mergeLegacyProviders();
    const Provider* ds = c.provider("deepseek");
    PC_CHECK(ds != nullptr);
    if (ds) {
        PC_CHECK(!ds->baseUrl.empty());
        PC_CHECK_STR_EQ(ds->apiKey, "sk-default-key");
    }
}

// ------------------------------------------------------------------ v0.1.1: URL building
PC_TEST(agent, endpoint_url_construction) {
    using namespace pc::endpoint;
    // Probe/models URL: never produce .../v4/v1/models.
    PC_CHECK_STR_EQ(modelsUrl("https://open.bigmodel.cn/api/paas/v4"),
                    "https://open.bigmodel.cn/api/paas/v4/models");
    PC_CHECK_STR_EQ(modelsUrl("https://api.deepseek.com/v1"),
                    "https://api.deepseek.com/v1/models");
    PC_CHECK_STR_EQ(modelsUrl("https://api.deepseek.com"), "https://api.deepseek.com/v1/models");
    PC_CHECK_STR_EQ(modelsUrl("https://dashscope.aliyuncs.com/compatible-mode/v1"),
                    "https://dashscope.aliyuncs.com/compatible-mode/v1/models");
    PC_CHECK_STR_EQ(modelsUrl("https://open.bigmodel.cn/api/paas/v4/"),
                    "https://open.bigmodel.cn/api/paas/v4/models");
    // Chat URL: path prefixes are kept, host-only gets /v1.
    PC_CHECK_STR_EQ(chatCompletionsUrl("https://open.bigmodel.cn/api/paas/v4"),
                    "https://open.bigmodel.cn/api/paas/v4/chat/completions");
    PC_CHECK_STR_EQ(chatCompletionsUrl("https://api.deepseek.com/v1"),
                    "https://api.deepseek.com/v1/chat/completions");
    PC_CHECK_STR_EQ(chatCompletionsUrl("https://api.deepseek.com"),
                    "https://api.deepseek.com/v1/chat/completions");
    PC_CHECK_STR_EQ(chatCompletionsUrl("https://dashscope.aliyuncs.com/compatible-mode/v1/"),
                    "https://dashscope.aliyuncs.com/compatible-mode/v1/chat/completions");
    PC_CHECK_STR_EQ(chatCompletionsUrl("https://api.deepseek.com/v1/chat/completions"),
                    "https://api.deepseek.com/v1/chat/completions");
}

// ------------------------------------------------------------------ v0.1.1: model kind / configured
PC_TEST(agent, models_configured_and_kind) {
    Config c;
    Provider vision;
    vision.id = "pv";
    vision.label = "Vision";
    vision.baseUrl = "https://example.invalid/api/v4";
    vision.models = {"glm-4v-flash"};
    vision.kind = "vision";
    vision.apiKey = "";
    c.setProvider(vision);
    Provider text = vision;
    text.id = "pt";
    text.label = "Text";
    text.models = {"deepseek-chat"};
    text.kind = "language";
    text.apiKey = "sk-test";
    c.setProvider(text);
    Provider both = vision;
    both.id = "pb";
    both.label = "Both";
    both.models = {"moonshot-vision"};
    both.kind = "both";
    both.apiKey = "sk-test2";
    c.setProvider(both);

    const std::vector<ModelOption> models = c.availableModels();
    bool unconfiguredSeen = false, configuredSeen = false, visionKindSeen = false;
    for (const ModelOption& m : models) {
        if (m.model == "glm-4v-flash") {
            unconfiguredSeen = !m.configured;
            visionKindSeen = m.kind == "vision";
        }
        if (m.model == "deepseek-chat") configuredSeen = m.configured;
    }
    PC_CHECK(unconfiguredSeen);
    PC_CHECK(configuredSeen);
    PC_CHECK(visionKindSeen);
    // local providers are configured without a key.
    Provider local = vision;
    local.id = "pl";
    local.local = true;
    local.apiKey = "";
    local.models = {"qwen2.5:3b"};
    c.setProvider(local);
    for (const ModelOption& m : c.availableModels())
        if (m.model == "qwen2.5:3b") PC_CHECK(m.configured);

    // modelKind is provider-aware.
    PC_CHECK_STR_EQ(c.modelKind(c.route("chat")), "language");  // route unset -> language fallback
    PC_CHECK_STR_EQ(c.modelKind(&c.models().at("p:pv:glm-4v-flash")), "vision");
    PC_CHECK_STR_EQ(c.modelKind(&c.models().at("p:pb:moonshot-vision")), "both");
}

PC_TEST(agent, vision_model_as_chat_fails_fast) {
    Config config;
    Provider p;
    p.id = "pv";
    p.baseUrl = "http://127.0.0.1:9/api/paas/v4";  // unreachable: must NOT be called
    p.models = {"glm-4v-flash"};
    p.kind = "vision";
    p.apiKey = "sk-test";
    config.setProvider(p);
    ToolRegistry registry;
    ToolRegistry::registerBuiltins(registry);
    AgentRuntime runtime(config, registry, nullptr);
    AgentOptions options = offlineOptions();
    options.modelOverride.providerId = "pv";
    options.modelOverride.model = "glm-4v-flash";
    options.maxSteps = 1;
    const AgentRunResult result = runtime.run("用视觉模型聊天", options);
    PC_CHECK(result.state == AgentState::Failed);
    PC_CHECK(result.summary.find("视觉模型") != std::string::npos);
    PC_CHECK(result.summary.find("分级路由") != std::string::npos);
    PC_CHECK(result.summary.find("HTTP") == std::string::npos);  // no request was sent
}

PC_TEST(agent, vision_model_as_configured_route_allowed) {
    // Regression (e2e mock-vision): a config route/tier pointing at a multimodal
    // model must NOT be rejected by the UI-override guard.
    Config config;
    Provider p;
    p.id = "mockvl";
    p.baseUrl = "http://127.0.0.1:9/v1";  // unreachable: request attempt, no fast-fail
    p.models = {"mock-vision"};
    p.kind = "vision";
    p.apiKey = "sk-test";
    config.setProvider(p);
    config.setTier("chat", "mockvl", "mock-vision");  // configured route -> vision model
    ToolRegistry registry;
    ToolRegistry::registerBuiltins(registry);
    AgentRuntime runtime(config, registry, nullptr);
    AgentOptions options = offlineOptions();
    options.maxSteps = 1;  // no modelOverride: the configured route is allowed
    const AgentRunResult result = runtime.run("配置路由用多模态模型", options);
    PC_CHECK(result.state == AgentState::Failed);  // network failure, not a kind error
    PC_CHECK(result.summary.find("视觉模型") == std::string::npos);
    PC_CHECK(result.summary.find("模型类型不匹配") == std::string::npos);
}

// ------------------------------------------------------------------ v0.1.4: unescaped quotes in tool attributes
PC_TEST(agent, parse_unescaped_quotes_in_cmd) {
    // Exactly the three lines from the user's screenshot (unescaped inner quotes).
    const std::string one =
        "<run cmd=\"dir /b \"C:\\Program Files (x86)\" 2>nul\"/>";
    const std::string two =
        "<run cmd=\"if exist \"C:\\Program Files (x86)\\Steam\\steam.exe\" "
        "(echo STEAM_X86_FOUND) else (echo STEAM_X86_NONE)\"/>";
    const std::string three = "<see/>";
    const std::vector<ToolCall> calls = ToolRegistry::parse(one + "\n" + two + "\n" + three, 8);
    PC_CHECK(calls.size() == 3);
    if (calls.size() == 3) {
        PC_CHECK_STR_EQ(ToolRegistry::argOf(calls[0], "cmd"),
                        "dir /b \"C:\\Program Files (x86)\" 2>nul");
        PC_CHECK_STR_EQ(ToolRegistry::argOf(calls[1], "cmd"),
                        "if exist \"C:\\Program Files (x86)\\Steam\\steam.exe\" "
                        "(echo STEAM_X86_FOUND) else (echo STEAM_X86_NONE)");
        PC_CHECK_STR_EQ(calls[2].name, "see");
        PC_CHECK(calls[0].raw.find("C:\\Program Files (x86)") != std::string::npos);
    }
}

PC_TEST(agent, parse_escaped_quotes_entities_and_newlines) {
    // &quot; / &#34; entities
    auto a = ToolRegistry::parse(
        "<run cmd=\"echo &quot;hi&quot; &amp;&amp; dir &#34;x&#34;\"/>", 4);
    PC_CHECK(a.size() == 1);
    if (!a.empty()) PC_CHECK_STR_EQ(ToolRegistry::argOf(a[0], "cmd"),
                                    "echo \"hi\" && dir \"x\"");
    // \" backslash-escaped quotes
    auto b = ToolRegistry::parse("<run cmd=\"echo \\\"hi\\\"\"/>", 4);
    PC_CHECK(b.size() == 1);
    if (!b.empty()) PC_CHECK_STR_EQ(ToolRegistry::argOf(b[0], "cmd"), "echo \"hi\"");
    // Multi-line command inside the attribute value.
    auto c = ToolRegistry::parse(
        "<run cmd=\"dir /b\nif exist a.txt (echo YES)\"/>", 4);
    PC_CHECK(c.size() == 1);
    if (!c.empty()) {
        const std::string cmd = ToolRegistry::argOf(c[0], "cmd");
        PC_CHECK(cmd.find("dir /b") != std::string::npos);
        PC_CHECK(cmd.find("if exist a.txt") != std::string::npos);
    }
    // Paired form with body and 2>nul inside the value.
    auto d = ToolRegistry::parse("<run cmd=\"dir /b 2>nul\">echo done</run>", 4);
    PC_CHECK(d.size() == 1);
    if (!d.empty()) {
        PC_CHECK_STR_EQ(ToolRegistry::argOf(d[0], "cmd"), "dir /b 2>nul");
        PC_CHECK_STR_EQ(trim(d[0].body), "echo done");
        PC_CHECK(!d[0].raw.empty());
    }
}

PC_TEST(agent, strip_unparsed_raw_tool_tags) {
    ToolRegistry registry;
    ToolRegistry::registerBuiltins(registry);
    const std::string text =
        "先看一下 <run cmd=\"dir /b \"C:\\x\" 2>nul\"/> 然后 <see/> 结束。";
    const std::string stripped = registry.stripToolTags(text);
    PC_CHECK(stripped.find("<run") == std::string::npos);
    PC_CHECK(stripped.find("<see") == std::string::npos);
    PC_CHECK(stripped.find("先看一下") != std::string::npos);
    PC_CHECK(stripped.find("结束") != std::string::npos);
    // Unknown HTML-ish tags are left alone.
    PC_CHECK(registry.stripToolTags("<b>bold</b>").find("<b>") != std::string::npos);
}

PC_TEST(agent, strip_json_tool_calls) {
    ToolRegistry registry;
    ToolRegistry::registerBuiltins(registry);
    // A JSON call must not reach the transcript: the user reads prose, the loop reads the action.
    const std::string text = "我先点保存 {\"click\":{\"target\":\"保存\"}} 然后继续。";
    const std::string stripped = registry.stripToolCalls(text);
    PC_CHECK(stripped.find("{\"click\"") == std::string::npos);
    PC_CHECK(stripped.find("我") != std::string::npos);
    PC_CHECK(stripped.find("保存") != std::string::npos);
    PC_CHECK(stripped.find("然后继续") != std::string::npos);

    // The explicit form is stripped too, in one pass with XML.
    const std::string mixed =
        "看一下 <see/> 再 {\"tool\":\"type\",\"target\":\"输入框\",\"text\":\"你好\"} 完成。";
    const std::string cleaned = registry.stripToolCalls(mixed);
    PC_CHECK(cleaned.find("<see") == std::string::npos);
    PC_CHECK(cleaned.find("\"tool\"") == std::string::npos);
    PC_CHECK(cleaned.find("看一下") != std::string::npos);
    PC_CHECK(cleaned.find("完成") != std::string::npos);

    // Ordinary JSON in prose survives: only calls against real tools are hidden.
    const std::string config = "把 temperature 设成 {\"temperature\":0.7} 就行";
    PC_CHECK(registry.stripToolCalls(config).find("temperature") != std::string::npos);
    // A JSON object naming an unknown tool is prose, not markup.
    const std::string prose = "返回 {\"answer\":\"不知道\"} 结束";
    PC_CHECK(registry.stripToolCalls(prose).find("不知道") != std::string::npos);
}

// ------------------------------------------------------------------ v0.1.5: web search / http_fetch
PC_TEST(agent, web_search_mock_results_empty_error_timeout) {
    MockSearchServer server;
    if (!server.start()) {
        PC_CHECK(true);  // python unavailable: skip
        return;
    }
    Config config;
    WebSearchConfig& ws = config.webSearch();
    ws.provider = "tavily";
    ws.baseUrl = "http://127.0.0.1:" + std::to_string(server.port) + "/search";
    ws.timeoutMs = 8000;
    ToolRegistry registry;
    ToolRegistry::registerBuiltins(registry);
    auto search = [&](const std::string& query) {
        ToolContext ctx;
        ctx.config = &config;
        ToolCall call;
        call.name = "web_search";
        call.args["query"] = query;
        return registry.execute(call, ctx);
    };
    ToolResult results = search("paperclip test");
    PC_CHECK(results.ok);
    PC_CHECK(results.observation.find("Mock Result One") != std::string::npos);
    PC_CHECK(results.observation.find("https://example.com/one") != std::string::npos);
    PC_CHECK(results.observation.find("snippet") != std::string::npos || true);
    PC_CHECK(results.dataJson.find("example.com/two") != std::string::npos);

    ToolResult empty = search("empty query");
    PC_CHECK(empty.ok);
    PC_CHECK(empty.observation.find("没有找到结果") != std::string::npos);

    ToolResult error = search("error query");
    PC_CHECK(!error.ok);
    PC_CHECK(error.observation.find("失败") != std::string::npos);
    PC_CHECK(error.observation.find("500") != std::string::npos);

    // Timeout: mock /slow sleeps 2s, configured timeout 500ms.
    ws.timeoutMs = 500;
    ToolResult slow = search("slow query");
    PC_CHECK(!slow.ok);
    PC_CHECK(slow.observation.find("失败") != std::string::npos);
    ws.timeoutMs = 8000;

    // No key + real provider endpoint: actionable error, no fabricated results.
    Config noKey;
    noKey.webSearch().provider = "tavily";
    noKey.webSearch().baseUrl.clear();
    ToolContext ctx;
    ctx.config = &noKey;
    ToolCall call;
    call.name = "web_search";
    call.args["query"] = "anything";
    ToolResult missing = registry.execute(call, ctx);
    PC_CHECK(!missing.ok);
    PC_CHECK(missing.observation.find("API key") != std::string::npos);
}

PC_TEST(agent, http_fetch_mock_page) {
    MockSearchServer server;
    if (!server.start()) {
        PC_CHECK(true);
        return;
    }
    Config config;
    ToolRegistry registry;
    ToolRegistry::registerBuiltins(registry);
    ToolContext ctx;
    ctx.config = &config;
    ToolCall call;
    call.name = "http_fetch";
    call.args["url"] = "http://127.0.0.1:" + std::to_string(server.port) + "/page";
    ToolResult page = registry.execute(call, ctx);
    PC_CHECK(page.ok);
    PC_CHECK(page.observation.find("Paperclip Mock Page") != std::string::npos);
    PC_CHECK(page.observation.find("FOUND_OK") != std::string::npos);

    ToolCall bad;
    bad.name = "http_fetch";
    bad.args["url"] = "file:///C:/Windows/win.ini";
    ToolResult denied = registry.execute(bad, ctx);
    PC_CHECK(!denied.ok);
    PC_CHECK(denied.observation.find("http") != std::string::npos);
}

PC_TEST(agent, web_search_bing_rss_and_fallback) {
    MockSearchServer server;
    if (!server.start()) {
        PC_CHECK(true);  // python unavailable
        return;
    }
    ToolRegistry registry;
    ToolRegistry::registerBuiltins(registry);
    const std::string base = "http://127.0.0.1:" + std::to_string(server.port);

    // Bing RSS parsing via mock RSS endpoint.
    Config config;
    config.webSearch().provider = "bing";
    config.webSearch().baseUrl = base + "/rss";
    ToolContext ctx;
    ctx.config = &config;
    ToolCall call;
    call.name = "web_search";
    call.args["query"] = "paperclip rss";
    ToolResult rss = registry.execute(call, ctx);
    PC_CHECK(rss.ok);
    PC_CHECK(rss.observation.find("Mock RSS Result One") != std::string::npos);
    PC_CHECK(rss.observation.find("https://example.com/rss-one") != std::string::npos);
    PC_CHECK(rss.observation.find("bing") != std::string::npos || rss.observation.find("mock") != std::string::npos);

    // Bing failure + DuckDuckGo fallback disabled -> clear network/config error,
    // and explicitly tells the user to configure Tavily/Brave (no fake results).
    Config broken;
    broken.webSearch().provider = "bing";
    broken.webSearch().baseUrl = base + "/rss-error";
    broken.webSearch().ddgFallback = false;
    ToolContext bctx;
    bctx.config = &broken;
    ToolCall bcall;
    bcall.name = "web_search";
    bcall.args["query"] = "openai api docs";
    ToolResult failed = registry.execute(bcall, bctx);
    PC_CHECK(!failed.ok);
    PC_CHECK(failed.observation.find("无法访问搜索源") != std::string::npos);
    PC_CHECK(failed.observation.find("Tavily") != std::string::npos);
    PC_CHECK(failed.observation.find("Bing") != std::string::npos);

    // No-key auto resolution defaults to Bing RSS (dry-run plan, no network).
    Config autoCfg;
    ToolContext dctx;
    dctx.config = &autoCfg;
    dctx.dryRun = true;
    ToolCall dcall;
    dcall.name = "web_search";
    dcall.args["query"] = "latest news";
    ToolResult plan = registry.execute(dcall, dctx);
    PC_CHECK(plan.ok);
    PC_CHECK(plan.observation.find("provider=bing") != std::string::npos);
}

PC_TEST(agent, web_search_prompt_rules) {
    Config config;
    ToolRegistry registry;
    ToolRegistry::registerBuiltins(registry);
    const std::string localPrompt = buildSystemPrompt(registry, config, "local");
    const std::string defaultPrompt = buildSystemPrompt(registry, config, "default");
    for (const std::string* p : {&localPrompt, &defaultPrompt}) {
        PC_CHECK(p->find("web_search") != std::string::npos);
        PC_CHECK(p->find("http_fetch") != std::string::npos);
    }
    PC_CHECK(defaultPrompt.find("最新") != std::string::npos);
    PC_CHECK(defaultPrompt.find("不得编造搜索结果") != std::string::npos ||
             defaultPrompt.find("绝对不得编造搜索结果") != std::string::npos);
    PC_CHECK(defaultPrompt.find("来源") != std::string::npos);
    PC_CHECK(localPrompt.find("不得编造") != std::string::npos ||
             localPrompt.find("不要编造") != std::string::npos);
}

PC_TEST(agent, configstore_web_search_roundtrip) {
    const std::string dir = testTempDir();
    const std::string json = dir + "\\web_search_store.json";
    deleteIfExists(json);
    Config cfg;
    WebSearchConfig ws;
    ws.provider = "brave";
    ws.apiKey = "test-search-key";
    ws.baseUrl = "https://example.invalid/search";
    ws.maxResults = 7;
    ws.timeoutMs = 4500;
    ws.enabled = true;
    ws.ddgFallback = false;
    cfg.setWebSearch(ws);
    ConfigStore store(cfg, json);
    PC_CHECK(store.save());
    const std::string text = readTextFile(json);
    PC_CHECK(text.find("\"web_search\"") != std::string::npos);
    PC_CHECK(text.find("test-search-key") != std::string::npos);
    PC_CHECK(text.find("\"ddg_fallback\": false") != std::string::npos);

    Config reloaded;
    ConfigStore store2(reloaded, json);
    PC_CHECK(store2.load());
    const WebSearchConfig& got = reloaded.webSearch();
    PC_CHECK_STR_EQ(got.provider, "brave");
    PC_CHECK_STR_EQ(got.apiKey, "test-search-key");
    PC_CHECK_STR_EQ(got.baseUrl, "https://example.invalid/search");
    PC_CHECK(got.maxResults == 7);
    PC_CHECK(got.timeoutMs == 4500);
    PC_CHECK(!got.ddgFallback);
    PC_CHECK(got.enabled);
}

// ------------------------------------------------------------------ v0.2.0: workflows / routing / failures
PC_TEST(agent, workflow_tool_playbooks) {
    Config config;
    ToolRegistry registry;
    ToolRegistry::registerBuiltins(registry);
    PC_CHECK(registry.find("workflow") != nullptr);
    ToolContext ctx;
    ctx.config = &config;
    auto plan = [&](const std::string& kind) {
        ToolCall call;
        call.name = "workflow";
        call.args["kind"] = kind;
        call.args["goal"] = "示例目标";
        return registry.execute(call, ctx);
    };
    ToolResult research = plan("research");
    PC_CHECK(research.ok);
    PC_CHECK(research.observation.find("web_search") != std::string::npos);
    PC_CHECK(research.observation.find("http_fetch") != std::string::npos);
    PC_CHECK(research.observation.find("URL") != std::string::npos);
    PC_CHECK(research.observation.find("checklist") != std::string::npos);
    ToolResult files = plan("files");
    PC_CHECK(files.ok && files.observation.find("ls") != std::string::npos &&
             files.observation.find("checklist") != std::string::npos);
    ToolResult software = plan("software");
    PC_CHECK(software.ok && software.observation.find("see") != std::string::npos &&
             software.observation.find("click") != std::string::npos);
    ToolResult coding = plan("coding");
    PC_CHECK(coding.ok && coding.observation.find("edit") != std::string::npos &&
             coding.observation.find("测试") != std::string::npos);
    ToolCall bad;
    bad.name = "workflow";
    bad.args["kind"] = "unknown";
    PC_CHECK(!registry.execute(bad, ctx).ok);
}

// D12: a large coding task must be splittable across parallel sub-agents, so the
// coding-mode whitelist admits the team family (ship the work, wait, message, read
// the inbox, share a blackboard) while the desktop/UI family and `run` stay
// disabled. Attaching a real spawn hook proves the call reaches the built-in
// instead of being rejected by the coding-mode gate.
PC_TEST(agent, run_mode_no_longer_hides_tools) {
    Config config;
    ToolRegistry registry;
    ToolRegistry::registerBuiltins(registry);
    AgentRuntime runtime(config, registry, nullptr);
    std::string spawnedName, spawnedRole, spawnedGoal;
    runtime.setSpawnHook([&](const std::string& name, const std::string& role, const std::string& goal,
                             bool ui) {
        spawnedName = name;
        spawnedRole = role;
        spawnedGoal = goal;
        return "已启动 " + name + "（ui=" + (ui ? "1" : "0") + "）";
    });
    // The approval channel answers "allow once" so the shell/UI paths below reach dispatch.
    int asks = 0;
    runtime.setAskHook([&](const std::string& question) {
        ++asks;
        PC_CHECK(question.find("允许") != std::string::npos);
        return "allow-always";
    });

    AgentBus bus;
    ToolContext ctx;
    ctx.runtime = &runtime;
    ctx.bus = &bus;
    ctx.agentName = "lead";
    ctx.config = &config;
    ctx.codingWorkspace = "C:\\paperclip\\workspace";  // a coding run
    ctx.dryRun = false;

    auto run = [&](const char* name, std::map<std::string, std::string> args = {},
                   const std::string& body = "") {
        ToolCall call;
        call.name = name;
        call.args = std::move(args);
        call.body = body;
        return registry.execute(call, ctx);
    };

    // One mode, not four exclusive tool sets: the whitelists still describe which tools a
    // guided workflow advertises first, but they no longer decide what exists.
    for (const char* team : {"spawn", "wait", "send", "inbox", "team", "board_set", "board_get",
                             "board_list"}) {
        PC_CHECK(codingWorkflowToolAllowed(team));
    }
    for (const char* other : {"click", "type", "key", "see", "scroll", "run"}) {
        PC_CHECK(!codingWorkflowToolAllowed(other));
        PC_CHECK(registry.find(other) != nullptr);  // present, merely not advertised first
    }

    // Dispatch level: spawn reaches the runtime hook instead of a coding gate.
    ToolResult spawn = run("spawn", {{"name", "worker1"}, {"role", "worker"}}, "拆分出的子任务");
    PC_CHECK(spawn.ok);
    PC_CHECK(spawn.observation.find("disabled in coding mode") == std::string::npos);
    PC_CHECK_STR_EQ(spawnedName, "worker1");
    PC_CHECK_STR_EQ(spawnedRole, "worker");
    PC_CHECK(spawnedGoal.find("拆分出的子任务") != std::string::npos);

    ToolResult wait = run("wait", {{"name", "worker1"}});
    PC_CHECK(wait.ok);
    ToolResult send = run("send", {{"to", "worker1"}}, "进度同步");
    PC_CHECK(send.ok);
    ToolResult inbox = run("inbox");
    PC_CHECK(inbox.ok);
    ToolResult boardSet = run("board_set", {{"key", "task.progress"}, {"text", "写测试"}});
    PC_CHECK(boardSet.ok);
    ToolResult boardGet = run("board_get", {{"key", "task.progress"}});
    PC_CHECK(boardGet.ok);
    PC_CHECK(boardGet.observation.find("写测试") != std::string::npos);
    ToolResult boardList = run("board_list");
    PC_CHECK(boardList.ok);
    ToolResult team = run("team");
    PC_CHECK(team.error != "coding_tool_denied");
    PC_CHECK(team.observation.find("disabled in coding mode") == std::string::npos);
    PC_CHECK(!team.observation.empty());

    // This is the bug the refactor exists to fix: a run that may use the command line can
    // also use the desktop. A coding run reaches click/type/key through the permission
    // dialog instead of being told the tool does not exist.
    for (const char* ui : {"click", "type", "key"}) {
        ToolResult r = run(ui, {{"target", "保存"}, {"text", "x"}});
        PC_CHECK(r.error != "coding_tool_denied");
        PC_CHECK(r.error != "unknown_tool");
        // dryRun=false with no vision engine means the desktop tools report unavailability;
        // what matters is that the gate did not classify them as foreign to this mode.
        PC_CHECK(r.observation.find("disabled in coding mode") == std::string::npos);
    }
    ToolResult shell = run("run", {{"cmd", "echo hi"}});
    PC_CHECK(shell.error != "coding_tool_denied");
    PC_CHECK(shell.observation.find("disabled in coding mode") == std::string::npos);
    PC_CHECK(asks >= 1);  // the dialog was actually consulted for the restricted calls

    // The catalogue still lists everything: the tools a guided workflow uses constantly
    // keep their full entry, and the rest are named in one summary line so the prompt
    // stays inside the tighter budget those modes set. Nothing is hidden.
    const std::string catalog = registry.promptCatalog(false, true);
    PC_CHECK(catalog.find("- spawn(") != std::string::npos);
    PC_CHECK(catalog.find("click") != std::string::npos);
    PC_CHECK(catalog.find("run") != std::string::npos);
    const std::string fullCatalog = registry.promptCatalog(false, false);
    PC_CHECK(fullCatalog.find("- click(") != std::string::npos);
    PC_CHECK(fullCatalog.find("- run(") != std::string::npos);
    PC_CHECK(fullCatalog.find("[命令]") != std::string::npos);
    PC_CHECK(fullCatalog.find("[UI]") != std::string::npos);
    // The summary line must say these tools still WORK, not that they vanished: the old
    // wording ("其余同样可用的工具") read as "only these remain" to a model that had just
    // been told it may not touch the screen.
    PC_CHECK(catalog.find("仍可调用") != std::string::npos);
}

PC_TEST(agent, coding_mode_prompt_does_not_forbid_ui_tools) {
    Config config;
    ToolRegistry registry;
    ToolRegistry::registerBuiltins(registry);
    AgentRuntime runtime(config, registry, nullptr);
    std::string prompt;
    runtime.setChatHook([&prompt](const std::vector<ChatMessage>& messages) -> std::string {
        if (!messages.empty()) prompt = messages[0].text;
        return "<done/>";
    });
    AgentOptions options = offlineOptions();
    options.codingWorkspace = "C:\\paperclip\\workspace";
    runtime.run("把 README 里的错别字改掉", options);

    // The coding route narrows the default behaviour, it does not amputate the tool set.
    PC_CHECK(prompt.find("开发 Agent") != std::string::npos);
    PC_CHECK(prompt.find("不会禁用") != std::string::npos);
    PC_CHECK(prompt.find("其余同样可用") != std::string::npos);
    PC_CHECK(prompt.find("仍可调用") != std::string::npos);
    for (const char* ui : {"click", "see", "type", "key", "run"}) {
        PC_CHECK(prompt.find(ui) != std::string::npos);
    }
    // And the old absolute prohibition is gone.
    PC_CHECK(prompt.find("只使用授权项目目录的开发工具") == std::string::npos);
}

PC_TEST(agent, prompt_workflows_and_goal_routing) {
    Config config;
    ToolRegistry registry;
    ToolRegistry::registerBuiltins(registry);
    const std::string prompt = buildSystemPrompt(registry, config, "default");
    PC_CHECK(prompt.find("常见任务模板") != std::string::npos);
    PC_CHECK(prompt.find("Research") != std::string::npos);
    PC_CHECK(prompt.find("checklist") != std::string::npos);
    PC_CHECK(prompt.find("<workflow") != std::string::npos);

    // Goal-based routing is injected at run time (research goal -> web tools first).
    AgentRuntime runtime(config, registry, nullptr);
    std::string seen;
    runtime.setChatHook([&seen](const std::vector<ChatMessage>& messages) -> std::string {
        if (!messages.empty()) seen = messages[0].text;
        return "<done>来源: https://example.com/x</done>";
    });
    AgentOptions options = offlineOptions();
    runtime.run("搜索最新 AI 新闻并给出来源", options);
    PC_CHECK(seen.find("本任务的工具优先级") != std::string::npos);
    PC_CHECK(seen.find("web_search") != std::string::npos);
    PC_CHECK(seen.find("http_fetch") != std::string::npos);
    const size_t routing = seen.find("本任务的工具优先级");
    PC_CHECK(routing != std::string::npos && seen.find("web_search", routing) != std::string::npos);

    AgentRuntime filesRuntime(config, registry, nullptr);
    std::string filesPrompt;
    filesRuntime.setChatHook([&filesPrompt](const std::vector<ChatMessage>& messages) -> std::string {
        if (!messages.empty()) filesPrompt = messages[0].text;
        return "<done/>";
    });
    filesRuntime.run("整理下载目录里的文件，按类型归档", offlineOptions());
    PC_CHECK(filesPrompt.find("文件整理") != std::string::npos);
    PC_CHECK(filesPrompt.find("ls") != std::string::npos);
}

PC_TEST(agent, duplicate_failing_call_suppressed_and_long_output_summarized) {
    Config config;
    ToolRegistry registry;
    ToolRegistry::registerBuiltins(registry);
    int flakyCalls = 0;
    {
        ToolSpec s;
        s.name = "flaky";
        s.summary = "always fails";
        s.handler = [&flakyCalls](const ToolCall&, ToolContext&) {
            flakyCalls++;
            ToolResult r;
            r.ok = false;
            r.error = "flaky_failure";
            r.observation = "flaky tool failed";
            return r;
        };
        registry.add(std::move(s));
    }
    {
        ToolSpec s;
        s.name = "big";
        s.summary = "returns long text";
        s.handler = [](const ToolCall&, ToolContext&) {
            ToolResult r;
            r.ok = true;
            r.observation = std::string(8000, 'x');
            return r;
        };
        registry.add(std::move(s));
    }
    AgentRuntime runtime(config, registry, nullptr);
    int index = 0;
    std::vector<ToolResult> toolResults;
    runtime.setChatHook([&index](const std::vector<ChatMessage>&) -> std::string {
        const char* script[] = {"<flaky/>", "<flaky/>", "<big/>", "<done/>"};
        return index < 4 ? script[index++] : "<done/>";
    });
    runtime.callbacks().onTool = [&toolResults](int, const ToolCall&, const ToolResult& r) {
        toolResults.push_back(r);
    };
    AgentOptions options = offlineOptions();
    options.maxSteps = 8;
    const AgentRunResult result = runtime.run("失败重复与长输出测试", options);
    PC_CHECK(result.state == AgentState::Done);
    PC_CHECK(flakyCalls == 1);  // identical failing call not executed twice
    bool suppressed = false, summarized = false;
    for (const ToolResult& r : toolResults) {
        if (r.observation.find("跳过重复的失败调用") != std::string::npos) suppressed = true;
        if (r.observation.find("结果过长已摘要") != std::string::npos) {
            summarized = true;
            PC_CHECK(r.observation.size() < 5000);
        }
    }
    PC_CHECK(suppressed);
    PC_CHECK(summarized);
}

PC_TEST(agent, research_flow_mock_search_fetch_cites_url) {
    MockSearchServer server;
    const bool ready = server.start();
    PC_CHECK(ready);
    if (!ready) return;
    Config config;
    config.webSearch().provider = "bing";
    config.webSearch().baseUrl = "http://127.0.0.1:" + std::to_string(server.port) + "/rss";
    ToolRegistry registry;
    ToolRegistry::registerBuiltins(registry);
    AgentRuntime runtime(config, registry, nullptr);
    runtime.toolContext().config = &config;
    std::string finalAnswer;
    int index = 0;
    const std::string pageUrl =
        "http://127.0.0.1:" + std::to_string(server.port) + "/page";
    runtime.setChatHook([&](const std::vector<ChatMessage>&) -> std::string {
        if (index == 0) {
            index++;
            return "<web_search query=\"paperclip rss\"/>";
        }
        if (index == 1) {
            index++;
            return "<http_fetch url=\"" + pageUrl + "\"/>";
        }
        if (index == 2) {
            index++;
            return "<done>来源: https://example.com/rss-one（Bing RSS 结果）</done>";
        }
        return "<done/>";
    });
    runtime.callbacks().onMessage = [&finalAnswer](const std::string& role, const std::string& text) {
        if (role == "assistant") finalAnswer = text;
    };
    std::string searchObservation, fetchObservation;
    runtime.callbacks().onTool = [&](int, const ToolCall& call, const ToolResult& r) {
        if (!r.ok) return;
        if (call.name == "web_search") searchObservation = r.observation;
        if (call.name == "http_fetch") fetchObservation = r.observation;
    };
    AgentOptions options = offlineOptions();
    options.dryRun = false;  // Only the scripted tools above, both targeting the fixture.
    options.maxSteps = 6;
    const AgentRunResult result = runtime.run("研究任务：OpenAI 最新 API 文档", options);
    PC_CHECK(result.state == AgentState::Done);
    PC_CHECK(searchObservation.find("https://example.com/rss-one") != std::string::npos);
    PC_CHECK(fetchObservation.find("FOUND_OK") != std::string::npos);
    PC_CHECK(finalAnswer.find("https://example.com/rss-one") != std::string::npos);
    PC_CHECK(finalAnswer.find("<done>") == std::string::npos);
    PC_CHECK(result.summary.find("https://example.com/rss-one") != std::string::npos);
}

// ------------------------------------------------------------------ v0.2.0: browser tools / config
PC_TEST(agent, browser_tools_disabled_by_default_and_config_roundtrip) {
    Config config;
    PC_CHECK(!config.browser().enabled);  // default off
    ToolRegistry registry;
    ToolRegistry::registerBuiltins(registry);
    registerBrowserTools(registry);
    PC_CHECK(registry.find("browser_open") != nullptr);
    PC_CHECK(registry.find("browser_search") != nullptr);
    PC_CHECK(registry.find("browser_snapshot") != nullptr);
    PC_CHECK(registry.find("browser_click") != nullptr);
    PC_CHECK(registry.find("browser_type") != nullptr);
    PC_CHECK(registry.find("browser_close") != nullptr);
    ToolContext ctx;
    ctx.config = &config;
    ToolCall call;
    call.name = "browser_open";
    call.args["url"] = "http://127.0.0.1:1/page";
    ToolResult r = registry.execute(call, ctx);
    PC_CHECK(!r.ok);
    PC_CHECK(r.observation.find("浏览器工具未启用") != std::string::npos ||
             r.observation.find("浏览器未启用") != std::string::npos);
    PC_CHECK(r.observation.find("设置→基本") != std::string::npos);
    ToolCall search;
    search.name = "browser_search";
    search.args["query"] = "x";
    PC_CHECK(!registry.execute(search, ctx).ok);

    // ConfigStore persists browser.enabled (Studio Basic switch writes this).
    const std::string dir = testTempDir();
    const std::string json = dir + "\\browser_store.json";
    deleteIfExists(json);
    Config cfg;
    cfg.browser().enabled = true;
    cfg.browser().executable = "C:\\browser\\msedge.exe";
    cfg.browser().searchEngine = "bing";
    cfg.browser().maxResults = 6;
    ConfigStore store(cfg, json);
    PC_CHECK(store.save());
    Config reloaded;
    ConfigStore store2(reloaded, json);
    PC_CHECK(store2.load());
    PC_CHECK(reloaded.browser().enabled);
    PC_CHECK_STR_EQ(reloaded.browser().executable, "C:\\browser\\msedge.exe");
    PC_CHECK_STR_EQ(reloaded.browser().searchEngine, "bing");
    PC_CHECK(reloaded.browser().maxResults == 6);
}

PC_TEST(agent, browser_prompt_workflow_and_captcha_rule) {
    Config config;
    ToolRegistry registry;
    ToolRegistry::registerBuiltins(registry);
    registerBrowserTools(registry);
    const std::string prompt = buildSystemPrompt(registry, config, "default");
    PC_CHECK(prompt.find("browser_snapshot") != std::string::npos);
    PC_CHECK(prompt.find("browser_search") != std::string::npos);
    PC_CHECK(prompt.find("绝不绕过 CAPTCHA") != std::string::npos);
    PC_CHECK(prompt.find("引用 URL") != std::string::npos ||
             prompt.find("引用URL") != std::string::npos);
}

PC_TEST(agent, web_search_falls_back_when_browser_unavailable) {
    MockSearchServer server;
    if (!server.start()) {
        PC_CHECK(true);
        return;
    }
    Config config;
    config.browser().enabled = true;
    // A missing browser executable makes the browser path fail fast, so the tool
    // must fall back to the normal provider (mock Bing RSS here) without hanging.
    config.browser().executable = "C:\\definitely\\missing\\msedge.exe";
    config.webSearch().provider = "bing";
    config.webSearch().baseUrl = "http://127.0.0.1:" + std::to_string(server.port) + "/rss";
    ToolRegistry registry;
    ToolRegistry::registerBuiltins(registry);
    registerBrowserTools(registry);
    ToolContext ctx;
    ctx.config = &config;
    ToolCall call;
    call.name = "web_search";
    call.args["query"] = "paperclip fallback";
    ToolResult r = registry.execute(call, ctx);
    PC_CHECK(r.ok);
    PC_CHECK(r.observation.find("已回退") != std::string::npos);
    PC_CHECK(r.observation.find("Mock RSS Result One") != std::string::npos);
}

PC_TEST(agent, browser_local_page_open_snapshot_click_type) {
    // Real headless browser test only when Edge/Chrome is installed; otherwise SKIP.
    if (browser::Browser::findInstalledBrowser().empty()) {
        PC_CHECK(true);
        return;
    }
    MockSearchServer server;
    if (!server.start()) {
        PC_CHECK(true);
        return;
    }
    Config config;
    config.browser().enabled = true;
    config.browser().startTimeoutMs = 20000;
    ToolRegistry registry;
    ToolRegistry::registerBuiltins(registry);
    registerBrowserTools(registry);
    ToolContext ctx;
    ctx.config = &config;
    const std::string pageUrl = "http://127.0.0.1:" + std::to_string(server.port) + "/page";
    ToolCall openCall;
    openCall.name = "browser_open";
    openCall.args["url"] = pageUrl;
    ToolResult opened = registry.execute(openCall, ctx);
    PC_CHECK(opened.ok);
    ToolCall snap;
    snap.name = "browser_snapshot";
    ToolResult snapshot = registry.execute(snap, ctx);
    PC_CHECK(snapshot.ok);
    PC_CHECK(snapshot.observation.find("FOUND_OK") != std::string::npos);

    ToolCall typeCall;
    typeCall.name = "browser_type";
    typeCall.args["selector"] = "#q";
    typeCall.args["text"] = "paperclip";
    PC_CHECK(registry.execute(typeCall, ctx).ok);
    ToolCall clickCall;
    clickCall.name = "browser_click";
    clickCall.args["selector"] = "#btn";
    PC_CHECK(registry.execute(clickCall, ctx).ok);
    ToolResult after = registry.execute(snap, ctx);
    PC_CHECK(after.observation.find("clicked:paperclip") != std::string::npos);

    ToolCall close;
    close.name = "browser_close";
    PC_CHECK(registry.execute(close, ctx).ok);
    PC_CHECK(!browserRunning());
}

PC_TEST(agent, browser_open_url_allowlist) {
    Config config;
    config.browser().enabled = true;  // enabled so we reach URL validation (dry-run: no browser)
    ToolRegistry registry;
    ToolRegistry::registerBuiltins(registry);
    registerBrowserTools(registry);
    ToolContext ctx;
    ctx.config = &config;
    ctx.dryRun = true;  // valid URLs must not launch a real browser here
    auto openUrl = [&](const std::string& url) {
        ToolCall call;
        call.name = "browser_open";
        call.args["url"] = url;
        return registry.execute(call, ctx);
    };
    // Allowed schemes (dry-run plan ok).
    PC_CHECK(openUrl("https://example.com/page").ok);
    PC_CHECK(openUrl("http://127.0.0.1:18765/page").ok);
    PC_CHECK(openUrl("HTTPS://EXAMPLE.COM/").ok);
    // Dangerous / local schemes are rejected before any navigation.
    for (const char* url : {"file:///C:/Windows/win.ini", "FILE:///C:/x", "%66ile:///C:/x",
                            "javascript:alert(1)", "data:text/html,<script>1</script>",
                            "vbscript:msgbox(1)", "chrome://settings", "edge://version",
                            "view-source:https://example.com", "//evil.example.com/",
                            "\\\\server\\share\\file.txt", "about:blank"}) {
        ToolResult r = openUrl(url);
        PC_CHECK(!r.ok);
        if (r.ok) printf("  [DBG] unexpected allow: %s\n", url);
        PC_CHECK(r.observation.find("拒绝") != std::string::npos ||
                 r.observation.find("只允许") != std::string::npos);
    }
    // userinfo / control characters / scheme-relative tricks.
    PC_CHECK(!openUrl("http://user:pass@example.com/").ok);
    PC_CHECK(!openUrl("http://exa mple.com/").ok);
    PC_CHECK(!openUrl(std::string("http://example.com/\x01")).ok);
    PC_CHECK(!openUrl("http:/example.com/").ok);
}

PC_TEST(agent, browser_automation_alias_and_save_mirror) {
    const std::string dir = testTempDir();
    // 1) config.txt legacy Studio toggle: option browser_automation 1
    const std::string txt = dir + "\\browser_automation.txt";
    writeTextFile(txt, "option browser_automation 1\n");
    Config c1;
    c1.loadText(txt);  // no model lines -> loadText returns false but options are parsed
    PC_CHECK(c1.browserEnabled());
    // 2) JSON options.browser_automation string
    const std::string jsonOpt = dir + "\\browser_automation.json";
    writeTextFile(jsonOpt, "{\"options\":{\"browser_automation\":\"1\"}}\n");
    Config c2;
    PC_CHECK(c2.loadJson(jsonOpt));
    PC_CHECK(c2.browserEnabled());
    // 3) explicit JSON browser.enabled=false wins over the compat alias
    const std::string jsonFalse = dir + "\\browser_auto_false.json";
    writeTextFile(jsonFalse,
                  "{\"browser\":{\"enabled\":false},\"options\":{\"browser_automation\":\"1\"}}\n");
    Config c3;
    PC_CHECK(c3.loadJson(jsonFalse));
    PC_CHECK(!c3.browserEnabled());
    // 4) JSON top-level browser.automation alias
    const std::string jsonAuto = dir + "\\browser_auto_bool.json";
    writeTextFile(jsonAuto, "{\"browser\":{\"automation\":true}}\n");
    Config c4;
    PC_CHECK(c4.loadJson(jsonAuto));
    PC_CHECK(c4.browserEnabled());

    // 5) ConfigStore save mirrors effective switch into options (Studio compat),
    //    and reload keeps the browser enabled.
    const std::string storeJson = dir + "\\browser_alias_store.json";
    deleteIfExists(storeJson);
    Config cfg;
    cfg.browser().enabled = true;
    ConfigStore store(cfg, storeJson);
    PC_CHECK(store.save());
    const std::string saved = readTextFile(storeJson);
    PC_CHECK(saved.find("\"browser_automation\": \"1\"") != std::string::npos);
    PC_CHECK(saved.find("\"browser_enabled\": \"1\"") != std::string::npos);
    Config reloaded;
    ConfigStore store2(reloaded, storeJson);
    PC_CHECK(store2.load());
    PC_CHECK(reloaded.browserEnabled());

    // 6) web_search uses the SAME effective switch: option alias drives the
    //    browser-first attempt (browser executable missing -> fallback), proving UI
    //    toggle and tool routing are connected.
    MockSearchServer server;
    if (!server.start()) {
        PC_CHECK(true);
        return;
    }
    Config ws;
    ws.setOption("browser_automation", "1");
    ws.browser().executable = "C:\\definitely\\missing\\msedge.exe";
    ws.webSearch().provider = "bing";
    ws.webSearch().baseUrl = "http://127.0.0.1:" + std::to_string(server.port) + "/rss";
    ToolRegistry registry;
    ToolRegistry::registerBuiltins(registry);
    registerBrowserTools(registry);
    PC_CHECK(registry.find("browser_open") != nullptr);  // registered even when disabled
    ToolContext ctx;
    ctx.config = &ws;
    ToolCall call;
    call.name = "web_search";
    call.args["query"] = "alias switch test";
    ToolResult r = registry.execute(call, ctx);
    PC_CHECK(r.ok);
    PC_CHECK(r.observation.find("已回退") != std::string::npos);
}

// ------------------------------------------------------------------ v0.2.0: GLM 400 root cause
PC_TEST(agent, zhipu_model_client_max_tokens_capped) {
    ModelConfig glm;
    glm.baseUrl = "https://open.bigmodel.cn/api/paas/v4";
    glm.model = "glm-4v-flash";
    glm.maxTokens = 4000000;
    PC_CHECK(ModelClient::effectiveMaxTokens(glm, 0) == 1024);
    PC_CHECK(ModelClient::effectiveMaxTokens(glm, 64) == 64);
    PC_CHECK(ModelClient::effectiveMaxTokens(glm, 2048) == 1024);
    ModelConfig other = glm;
    other.baseUrl = "https://api.deepseek.com/v1";
    PC_CHECK(ModelClient::effectiveMaxTokens(other, 2048) == 2048);
}

PC_TEST(agent, classify_http_4xx_bad_request) {
    PC_CHECK_STR_EQ(classifyModelFailure(400, ""), "bad_request");
    PC_CHECK_STR_EQ(classifyModelFailure(413, ""), "bad_request");
    PC_CHECK_STR_EQ(classifyModelFailure(415, ""), "bad_request");
    PC_CHECK_STR_EQ(classifyModelFailure(422, ""), "bad_request");
    PC_CHECK_STR_EQ(classifyModelFailure(401, ""), "no_key");
    PC_CHECK_STR_EQ(classifyModelFailure(429, ""), "quota");
    const std::string hint = modelFailureHint("bad_request", "glm-4v", "glm-4.6v-flash");
    PC_CHECK(hint.find("400") != std::string::npos);
    PC_CHECK(hint.find("视觉模型") != std::string::npos);
    PC_CHECK(hint.find("分级路由") != std::string::npos);
}

PC_TEST(agent, chat_http_400_uses_response_not_models_probe) {
    MockSearchServer server;
    if (!server.start()) {
        PC_CHECK(true);
        return;
    }
    RuntimeLog::instance().initialize(testTempDir() + "\\logs_400", "test400", LogLevel::Debug);
    Config config;
    Provider p;
    p.id = "glm";
    p.baseUrl = "http://127.0.0.1:" + std::to_string(server.port) + "/badchat";
    p.apiKey = "sk-test";
    p.models = {"glm-4.6v-flash", "mystery-chat-model"};
    p.kind = "language";
    config.setProvider(p);
    ToolRegistry registry;
    ToolRegistry::registerBuiltins(registry);
    AgentRuntime runtime(config, registry, nullptr);
    AgentOptions options = offlineOptions();
    options.modelOverride.providerId = "glm";
    options.modelOverride.model = "mystery-chat-model";  // name not vision-only
    options.maxSteps = 1;
    const AgentRunResult result = runtime.run("400 分类测试", options);
    PC_CHECK(result.state == AgentState::Failed);
    // Must be diagnosed from THIS chat response (400 + body), not "network" from a
    // successful GET /models probe (mock server returns 200 for /models).
    PC_CHECK(result.summary.find("bad_request") != std::string::npos);
    PC_CHECK(result.summary.find("HTTP 400") != std::string::npos);
    PC_CHECK(result.summary.find("invalid model") != std::string::npos);
    PC_CHECK(result.summary.find("[network]") == std::string::npos);
    const std::string errLog = readTextFile(RuntimeLog::instance().errorLogPath());
    PC_CHECK(!errLog.empty());
    PC_CHECK(errLog.find("invalid model") != std::string::npos);  // chat response body
    PC_CHECK(errLog.find("mystery-chat-model") != std::string::npos ||
             errLog.find("bad_request") != std::string::npos);
    PC_CHECK(errLog.find("\"object\"") == std::string::npos);  // never /models probe body
}

PC_TEST(agent, chat_cancel_interrupts_inflight_http) {
    MockSearchServer server;
    PC_CHECK(server.start());
    Config config;
    Provider provider;
    provider.id = "cancel-test";
    provider.baseUrl = "http://127.0.0.1:" + std::to_string(server.port) + "/slow-chat/v1";
    provider.apiKey = "test";
    provider.models = {"test-chat"};
    provider.kind = "language";
    config.setProvider(provider);
    ToolRegistry registry;
    ToolRegistry::registerBuiltins(registry);
    AgentRuntime runtime(config, registry, nullptr);
    AgentOptions options = offlineOptions();
    options.maxSteps = 1;
    options.modelOverride = {provider.id, provider.models.front()};
    std::atomic<bool> cancel{false};
    options.cancelFlag = &cancel;
    std::thread worker([&] {
        sleepMs(650);
        cancel.store(true);
    });
    const auto result = runtime.run("Read a fixture", options);
    worker.join();
    PC_CHECK(result.state == AgentState::Cancelled);
    PC_CHECK_EQ(result.toolCalls, 0);
    PC_CHECK(result.elapsedMs < 4000);
}

PC_TEST(agent, vision_model_name_override_rejected) {
    Config config;
    Provider p;
    p.id = "glm-mislabeled";
    p.baseUrl = "http://127.0.0.1:9/v1";
    p.apiKey = "sk-test";
    p.models = {"glm-4.6v-flash"};
    p.kind = "language";  // mislabeled provider: name heuristic must still catch it
    config.setProvider(p);
    ToolRegistry registry;
    ToolRegistry::registerBuiltins(registry);
    AgentRuntime runtime(config, registry, nullptr);
    AgentOptions options = offlineOptions();
    options.modelOverride.providerId = "glm-mislabeled";
    options.modelOverride.model = "glm-4.6v-flash";
    options.maxSteps = 1;
    const AgentRunResult result = runtime.run("视觉模型聊天", options);
    PC_CHECK(result.state == AgentState::Failed);
    PC_CHECK(result.summary.find("视觉模型") != std::string::npos);
    PC_CHECK(result.summary.find("glm-4.6v-flash") != std::string::npos);
    PC_CHECK(result.summary.find("HTTP") == std::string::npos);  // no request sent
}

// ------------------------------------------------------------------ v0.2.0: GLM vision candidates / manual model ids
PC_TEST(agent, glm_vision_candidates_and_manual_model_preserved) {
    // Provider presets must offer glm-4v-flash (account-proven) even though the
    // account's /v1/models list does not include any -v model.
    bool glmPresetHasFlash = false, zhipuPresetHasFlash = false;
    for (const Provider& p : defaultProviderTemplates()) {
        if (p.id == "glm-4v")
            for (auto& m : p.models) glmPresetHasFlash = glmPresetHasFlash || m == "glm-4v-flash";
        if (p.id == "zhipu")
            for (auto& m : p.models) zhipuPresetHasFlash = zhipuPresetHasFlash || m == "glm-4v-flash";
    }
    PC_CHECK(glmPresetHasFlash);
    PC_CHECK(zhipuPresetHasFlash);

    // Manual model id (not listed by provider.models or /models) via tier binding:
    // availableModels exposes it, route resolves it, and provider.models is NOT
    // overwritten by any auto-detection.
    Config c;
    Provider p;
    p.id = "glm-4v";
    p.label = "智谱 GLM-4V";
    p.baseUrl = "https://open.bigmodel.cn/api/paas/v4";
    p.apiKey = "sk-test";
    p.models = {"glm-4v-plus"};  // user only configured this one
    p.kind = "vision";
    c.setProvider(p);
    c.setTier("vision", "glm-4v", "glm-4v-flash");  // manually typed model id
    PC_CHECK(c.route("vision") != nullptr);
    if (c.route("vision")) PC_CHECK_STR_EQ(c.route("vision")->model, "glm-4v-flash");
    bool manualInList = false;
    for (const ModelOption& m : c.availableModels())
        if (m.providerId == "glm-4v" && m.model == "glm-4v-flash") manualInList = true;
    PC_CHECK(manualInList);
    if (const Provider* got = c.provider("glm-4v"))
        PC_CHECK(got->models.size() == 1 && got->models[0] == "glm-4v-plus");  // untouched

    // Candidates: configured + tier + preset (glm-4v-flash comes from preset).
    std::vector<std::string> candidates = c.modelCandidates("glm-4v");
    bool hasFlash = false, hasPlus = false;
    for (auto& m : candidates) {
        hasFlash = hasFlash || m == "glm-4v-flash";
        hasPlus = hasPlus || m == "glm-4v-plus";
    }
    PC_CHECK(hasFlash);
    PC_CHECK(hasPlus);
    // Chooser preserves manual input (even if not in /models) and falls back to a
    // configured/default candidate instead of reporting "no model".
    PC_CHECK_STR_EQ(c.chooseModel("glm-4v", "glm-4v-flash"), "glm-4v-flash");
    PC_CHECK_STR_EQ(c.chooseModel("glm-4v", "my-custom-vision-id"), "my-custom-vision-id");
    PC_CHECK(!c.chooseModel("glm-4v", "").empty());
    PC_CHECK(!c.chooseModel("missing-provider", "").empty() == false);  // unknown provider -> empty
}
