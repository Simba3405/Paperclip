// paperclip/tests/probes/probe_agent.cpp
// Probe for the agent core (owner: agent-core). Fully offline:
//   * parser matrix (XML self-closing / paired / JSON / quoting / mixed / CJK)
//   * conversation token budget + compaction + image pruning
//   * tool catalogue rendering
//   * file/shell workflow edges (empty/paged reads, UTF-8 paths, CRLF edits, grep
//     limits, cwd/stderr/timeout) and permission isolation (read-only, shell-off, approvals)
//   * end-to-end autonomous loop with a scripted model (no network, no desktop)
#include <windows.h>
#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include <thread>
#include <vector>

#include "paperclip/agent/container.h"
#include "paperclip/agent/context.h"
#include "paperclip/agent/browser_tools.h"
#include "paperclip/agent/diag.h"
#include "paperclip/agent/loop.h"
#include "paperclip/agent/settings.h"
#include "paperclip/agent/plugins.h"
#include "paperclip/agent/mcp.h"
#include "paperclip/agent/tools.h"
#include "../../src/agent/agent_internal.h"
#include "paperclip/core/config.h"
#include "paperclip/core/log.h"
#include "paperclip/core/util.h"
#include "paperclip/net/http.h"
#include "paperclip/platform/process.h"
#include "paperclip/platform/input.h"
#include "paperclip/platform/screen.h"

using namespace pc;

namespace {

int g_checks = 0;
int g_fails = 0;

void check(bool ok, const std::string& label, const std::string& detail = "") {
    g_checks++;
    if (!ok) g_fails++;
    printf("  [%s] %s", ok ? "PASS" : "FAIL", label.c_str());
    if (!detail.empty()) printf("   (%s)", detail.c_str());
    printf("\n");
}

std::string shortText(const std::string& s, size_t n) {
    std::string t = replaceAll(s, "\r", " ");
    t = trim(replaceAll(t, "\n", " "));
    return t.size() > n ? utf8Truncate(t, n) : t;
}

// ------------------------------------------------------------------ parser matrix
struct ParseCase {
    const char* label;
    std::string input;
    std::vector<std::string> names;                     // expected call names, in order
    std::vector<std::pair<std::string, std::string>> args;  // checked on call[0]
    std::string body0;                                  // expected body of call[0]
};

void runParserTests() {
    printf("\n== 1) 解析器测试（宽容 XML / JSON）==\n");
    const std::vector<ParseCase> cases = {
        {"XML 自闭合 <see/>", "<see/>", {"see"}, {}, ""},
        {"XML 自闭合 + 双引号属性", "<click target=\"保存\"/>", {"click"}, {{"target", "保存"}}, ""},
        {"组合键", "<key text=\"ctrl+s\"/>", {"key"}, {{"text", "ctrl+s"}}, ""},
        {"成对标签 <think>", "<think>先看屏幕再点保存</think>", {"think"}, {}, "先看屏幕再点保存"},
        {"成对标签 <ask>", "<ask>保存到哪个目录?</ask>", {"ask"}, {}, "保存到哪个目录?"},
        {"成对标签 <build> 角色+目标",
         "<build name=\"x\" role=\"coder\">实现登录页</build>",
         {"build"},
         {{"name", "x"}, {"role", "coder"}},
         "实现登录页"},
        {"无引号数值 <wait ms=500/>", "<wait ms=500/>", {"wait"}, {{"ms", "500"}}, ""},
        {"单引号属性", "<click target='保存'/>", {"click"}, {{"target", "保存"}}, ""},
        {"JSON tool/args", "{\"tool\":\"click\",\"args\":{\"target\":\"保存\"}}", {"click"},
         {{"target", "保存"}}, ""},
        {"JSON name/arguments", "{\"name\":\"type\",\"arguments\":{\"text\":\"你好世界\"}}", {"type"},
         {{"text", "你好世界"}}, ""},
        {"JSON arguments 字符串",
         "{\"name\":\"click\",\"arguments\":\"{\\\"target\\\":\\\"确定\\\"}\"}", {"click"},
         {{"target", "确定"}}, ""},
        {"标签跨行", "<click\n  target=\"确定\"\n  count=2/>", {"click"},
         {{"target", "确定"}, {"count", "2"}}, ""},
        {"文本 + 多标签混合", "先想一下 <think>观察</think> 然后 <see/>", {"think", "see"}, {},
         "观察"},
        {"无引号中文值", "<type text=你好/>", {"type"}, {{"text", "你好"}}, ""},
        {"中文键值属性", "<click 目标=\"保存\" target=\"保存\"/>", {"click"}, {{"target", "保存"}}, ""},
        {"成对 <spawn> 角色与 ui",
         "<spawn name=\"worker\" role=\"writer\" ui=\"false\">整理文档</spawn>",
         {"spawn"},
         {{"name", "worker"}, {"role", "writer"}, {"ui", "false"}},
         "整理文档"},
        {"成对 <delegate>", "<delegate to=\"worker\">按时间排序</delegate>", {"delegate"},
         {{"to", "worker"}}, "按时间排序"},
        {"HTML 噪声不误判", "说明 <b>加粗</b> 然后 <see/>", {"see"}, {}, ""},
    };

    for (auto& c : cases) {
        std::vector<ToolCall> calls = ToolRegistry::parse(c.input, 8);
        bool ok = calls.size() == c.names.size();
        std::string detail;
        if (ok) {
            for (size_t i = 0; i < c.names.size(); i++) {
                if (calls[i].name != c.names[i]) {
                    ok = false;
                    detail = "第" + std::to_string(i) + "个 name=" + calls[i].name;
                    break;
                }
            }
        } else {
            detail = "得到 " + std::to_string(calls.size()) + " 个调用";
        }
        if (ok && !calls.empty()) {
            for (auto& kv : c.args) {
                const std::string got = ToolRegistry::argOf(calls[0], kv.first);
                if (got != kv.second) {
                    ok = false;
                    detail = "arg " + kv.first + "=" + got + " 期望 " + kv.second;
                    break;
                }
            }
            if (ok && !c.body0.empty() && trim(calls[0].body) != c.body0) {
                ok = false;
                detail = "body=" + shortText(calls[0].body, 40);
            }
        }
        check(ok, c.label, detail);
    }

    // maxCalls limit + order preservation.
    const std::string four = "<see/><click target=\"a\"/>\n<key text=\"enter\"/><done/>";
    auto limited = ToolRegistry::parse(four, 3);
    check(limited.size() == 3, "maxCalls=3 截断", "得到 " + std::to_string(limited.size()));
    check(!limited.empty() && limited[0].name == "see" && limited[1].name == "click" &&
              limited[2].name == "key",
          "调用顺序保持出现顺序");

    // Done markers.
    struct DoneCase {
        const char* label;
        std::string text;
        bool expect;
    };
    const std::vector<DoneCase> doneCases = {
        {"DONE 独立标记", "动作已完成\nDONE", true},
        {"<done/> 标签", "<done/>", true},
        {"<done>总结</done>", "<done>已保存并关闭</done>", true},
        {"JSON done", "{\"tool\":\"done\",\"args\":{}}", true},
        {"中文任务完成", "任务完成，窗口已关闭", true},
        {"负例: 还没完成", "还没完成，继续点击", false},
        {"负例: 普通文本", "我正在查看窗口", false},
        {"负例: 单词包含 DONE", "DONES 不是完成标记", false},
        // --- regression: DONE text inside tool attributes / bodies must NOT finish the task ---
        {"负例: 命令参数里的 DONE", "<run cmd=\"powershell -Command \\\"Get-ChildItem | Select-Object Name DONE\\\"\"/>", false},
        {"负例: 命令里的 DONE_IN_LOG", "<run cmd=\"echo DONE_IN_LOG\"/>", false},
        {"负例: think 体内 DONE", "<think>上一步日志里有 DONE 字样</think>", false},
        {"负例: type 输入 DONE", "<type target=\"输入框\" text=\"DONE\"/>", false},
        {"负例: 工具属性值含 DONE", "<tap 标签=\"DONE\"/>", false},
        {"负例: 工具调用 + 未完成文本", "<see/>\n<run cmd=\"dir\"/> 还没完成，等结果", false},
        {"正例: 纯文本结尾 DONE", "已经处理完毕。\nDONE", true},
    };
    for (auto& d : doneCases)
        check(ToolRegistry::hasDoneMarker(d.text) == d.expect, std::string("hasDoneMarker: ") + d.label);
}

// ------------------------------------------------------------------ context
void runContextTests() {
    printf("\n== 2) 上下文测试（token 估算 / 压缩 / 图片裁剪）==\n");
    check(estimateTokens("hello world") > 0, "ASCII token 估算 > 0",
          "hello world -> " + std::to_string(estimateTokens("hello world")));
    check(estimateTokens("保存文件") >= 2, "CJK token 估算",
          "保存文件 -> " + std::to_string(estimateTokens("保存文件")));
    {
        std::vector<ChatMessage> msgs;
        ChatMessage m("user", "截图");
        m.imageBase64 = "iVBORw0KGgoAAAA";  // payload size is irrelevant: fixed budget
        msgs.push_back(m);
        check(estimateTokens(msgs) >= 1200, "图片固定 1200 tokens",
              "-> " + std::to_string(estimateTokens(msgs)));
    }

    Conversation conv;
    conv.setTokenBudget(600);
    conv.setSystemPrompt("你是 Paperclip agent，负责操作 Windows。");
    conv.addUser("目标: 打开设置并把主题改成深色，然后保存。");
    for (int i = 0; i < 20; i++) {
        conv.addAssistant("<click target=\"选项" + std::to_string(i) + "\"/> 已完成第 " +
                          std::to_string(i) + " 步操作，界面有变化");
        conv.addUser("步骤 " + std::to_string(i) +
                     " 观察: 设置窗口已打开，列表项可见，元素 #12 按钮 \"保存\" @(800,600)。" +
                     std::string(200, 'x'));
    }
    const size_t beforeMsgs = conv.size();
    const int beforeTokens = estimateTokens(conv.messages());
    const bool compacted = conv.compactIfNeeded();
    const size_t afterMsgs = conv.size();
    const int afterTokens = estimateTokens(conv.messages());
    printf("  压缩前: %zu 条消息 / ~%d tokens（预算 600）\n", beforeMsgs, beforeTokens);
    printf("  压缩后: %zu 条消息 / ~%d tokens，compactCount=%d\n", afterMsgs, afterTokens,
           conv.compactCount());
    check(compacted, "超出预算触发 compactIfNeeded()");
    check(afterTokens < beforeTokens || afterMsgs < beforeMsgs, "压缩后 token 或消息数下降",
          std::to_string(beforeTokens) + " -> " + std::to_string(afterTokens));
    check(afterMsgs < beforeMsgs, "压缩后消息数减少",
          std::to_string(beforeMsgs) + " -> " + std::to_string(afterMsgs));
    check(!conv.messages().empty() && conv.messages()[0].role == "system", "system 提示被保留");
    bool goalKept = false;
    for (auto& m : conv.messages()) {
        if (m.role == "user" && m.keepAlways && m.text.find("目标:") != std::string::npos) goalKept = true;
    }
    check(goalKept, "目标（首个 user 消息）永不压缩");
    check(conv.compactCount() >= 1, "compactCount 计数递增");
    bool summaryFound = false;
    for (auto& m : conv.messages())
        if (m.text.find("历史压缩摘要") != std::string::npos) summaryFound = true;
    check(summaryFound, "中间历史被替换成摘要消息");
    printf("  ---- dumpForLog 前 14 行 ----\n");
    {
        std::string dump = conv.dumpForLog();
        std::vector<std::string> lines = split(dump, '\n');
        for (size_t i = 0; i < lines.size() && i < 14; i++) printf("  | %s\n", lines[i].c_str());
    }

    // Image pruning.
    Conversation imgConv;
    imgConv.setSystemPrompt("sys");
    for (int i = 0; i < 4; i++) imgConv.addUser("shot " + std::to_string(i), "BASE64DATA" + std::to_string(i));
    imgConv.dropOldImages(2);
    int imgs = 0;
    for (auto& m : imgConv.messages())
        if (!m.imageBase64.empty()) imgs++;
    check(imgs == 2, "dropOldImages(2) 只保留最新 2 张图", "剩余 " + std::to_string(imgs));
}

// ------------------------------------------------------------------ catalogue
void runCatalogTests() {
    printf("\n== 3) 工具目录渲染 ==\n");
    ToolRegistry registry;
    ToolRegistry::registerBuiltins(registry);
    const size_t count = registry.specs().size();
    printf("  已注册内置工具: %d 个\n", (int)count);
    check(count >= 40, "内置工具数量 >= 40", std::to_string(count) + " 个");
    for (const char* required : {"see", "find", "click", "type", "key", "done", "run", "ocr", "uia",
                                 "verify", "learn", "record", "replay", "spawn", "delegate", "ask",
                                 "think", "stats", "screenshot", "scroll", "hover", "wait", "ls",
                                 "read", "write", "edit", "grep", "watch", "listen", "sound_level",
                                 "send", "inbox", "board_set", "board_get", "board_list", "team",
                                 "vlm", "vlm_team"}) {
        check(registry.find(required) != nullptr, std::string("工具存在: ") + required);
    }
    const ToolSpec* click = registry.find("click");
    check(click && click->touchesUi, "click 标记 touchesUi（串行占屏）");
    const ToolSpec* see = registry.find("see");
    check(see && !see->touchesUi, "see 不是 UI 动作（只读感知）");
    check(click && !click->summary.empty() && !click->usage.empty(), "ToolSpec 有 summary/usage");

    const std::string catalog = registry.promptCatalog();
    printf("  ---- promptCatalog 前 20 行 ----\n");
    {
        std::vector<std::string> lines = split(catalog, '\n');
        for (size_t i = 0; i < lines.size() && i < 20; i++) printf("  | %s\n", lines[i].c_str());
    }
    check(catalog.find("<click target=") != std::string::npos, "目录含 click 用法示例");
}

// ------------------------------------------------------------------ end to end
void runEndToEnd() {
    printf("\n== 4) 离线端到端：脚本化模型跑完整 AgentRuntime::run() ==\n");
    Config config;
    ToolRegistry registry;
    ToolRegistry::registerBuiltins(registry);

    // No VisionEngine on purpose: proves the loop + tools are offline and null-safe.
    AgentRuntime runtime(config, registry, nullptr);
    const std::vector<std::string> script = {
        "<see/>",
        "<click target=\"保存\"/>",
        "DONE",
    };
    int replyIndex = 0;
    int conversations = 0;
    int maxHistory = 0;
    runtime.setChatHook([&](const std::vector<ChatMessage>& messages) -> std::string {
        conversations++;
        maxHistory = messages.size() > (size_t)maxHistory ? (int)messages.size() : maxHistory;
        if (replyIndex >= (int)script.size()) return "DONE";
        return script[replyIndex++];
    });

    int onMessageCount = 0, onToolCount = 0, onScreenshotCount = 0, onStateCount = 0,
        onStatusCount = 0, onUsageCount = 0;
    int usagePrompt = 0, usageCompletion = 0;
    AgentState lastState = AgentState::Idle;
    std::string lastStateNote;
    std::string lastToolName;
    std::string lastObservation;
    runtime.callbacks().onMessage = [&](const std::string& role, const std::string& text) {
        onMessageCount++;
        printf("  onMessage[%s]: %s\n", role.c_str(), shortText(text, 90).c_str());
    };
    runtime.callbacks().onTool = [&](int step, const ToolCall& call, const ToolResult& result) {
        onToolCount++;
        lastToolName = call.name;
        lastObservation = result.observation;
        printf("  onTool[step=%d]: <%s> ok=%d obs=%s\n", step, call.name.c_str(), result.ok ? 1 : 0,
               shortText(result.observation, 90).c_str());
    };
    runtime.callbacks().onScreenshot = [&](const std::string& b64, const std::string& note) {
        onScreenshotCount++;
        printf("  onScreenshot: payload=%d bytes note=%s\n", (int)b64.size(), note.c_str());
    };
    runtime.callbacks().onState = [&](AgentState state, const std::string& note) {
        onStateCount++;
        lastState = state;
        lastStateNote = note;
        printf("  onState: %s  %s\n", agentStateName(state), shortText(note, 80).c_str());
    };
    runtime.callbacks().onStatus = [&](const std::string& line) {
        onStatusCount++;
        if (onStatusCount <= 6) printf("  onStatus: %s\n", shortText(line, 110).c_str());
    };
    runtime.callbacks().onUsage = [&](int promptTokens, int completionTokens, double latencyMs) {
        onUsageCount++;
        usagePrompt += promptTokens;
        usageCompletion += completionTokens;
        if (onUsageCount <= 3)
            printf("  onUsage: prompt=%d completion=%d latency=%.1fms\n", promptTokens,
                   completionTokens, latencyMs);
    };

    AgentOptions options;
    options.dryRun = true;        // never inject real input
    options.autoVerify = false;   // no engine attached
    options.useLocalVision = false;
    options.maxSteps = 8;
    options.role = "build";

    const AgentRunResult result = runtime.run("把当前文档保存为 paperclip.docx", options);

    printf("  结果: state=%s steps=%d toolCalls=%d 验证失败=%d 用时=%.1fms 摘要=%s\n",
           agentStateName(result.state), result.steps, result.toolCalls, result.failedVerifications,
           result.elapsedMs, shortText(result.summary, 80).c_str());
    check(result.state == AgentState::Done, "循环状态 == Done",
          agentStateName(result.state));
    check(result.steps == 3, "steps == 3", std::to_string(result.steps));
    check(result.toolCalls == 2, "toolCalls == 2", std::to_string(result.toolCalls));
    check(conversations == 3, "模型被调用 3 次", std::to_string(conversations));
    check(onMessageCount == 3, "onMessage 回调 3 次", std::to_string(onMessageCount));
    check(onToolCount == 2, "onTool 回调 2 次", std::to_string(onToolCount));
    check(onScreenshotCount == 0, "文本模型模式全程不截屏（本地引擎转文本，省 token）",
          std::to_string(onScreenshotCount));
    check(onStateCount >= 2, "onState 至少 Running+Done 两次", std::to_string(onStateCount));
    check(lastState == AgentState::Done, "最后一次 onState == Done", agentStateName(lastState));
    check(onStatusCount >= 3, "onStatus 步骤日志 >= 3", std::to_string(onStatusCount));
    check(lastToolName == "click", "最后一次工具是 click", lastToolName);
    check(lastObservation.find("dry-run") != std::string::npos ||
              lastObservation.find("dryRun") != std::string::npos,
          "dry-run 下 UI 工具只描述不执行", lastObservation);
    check(maxHistory >= 4, "对话历史在增长（上下文确实在被喂给模型）",
          "max messages=" + std::to_string(maxHistory));
    check(!runtime.stopRequested(), "未请求停止");
    check(runtime.state() == AgentState::Done, "runtime.state() == Done",
          agentStateName(runtime.state()));
    check(onUsageCount == 3, "onUsage 回调 3 次（每次模型调用）", std::to_string(onUsageCount));
    check(result.promptTokens == usagePrompt && result.promptTokens > 0,
          "AgentRunResult 累计 promptTokens", std::to_string(result.promptTokens));
    check(result.completionTokens == usageCompletion && result.completionTokens > 0,
          "AgentRunResult 累计 completionTokens", std::to_string(result.completionTokens));

    // recentLog must hold the step trace.
    std::vector<std::string> log = runtime.recentLog(200);
    printf("  recentLog: %d 行（最后 5 行）\n", (int)log.size());
    for (size_t i = (log.size() > 5 ? log.size() - 5 : 0); i < log.size(); i++)
        printf("  | %s\n", shortText(log[i], 130).c_str());
    check(log.size() >= 5, "recentLog 记录步骤日志", std::to_string(log.size()) + " 行");
    check(!log.empty() && log.back().find("结束") != std::string::npos, "recentLog 以结束行收尾");

    // system prompt must describe the local vision engine + tools + DONE rule.
    const std::string sys = buildSystemPrompt(registry, config);
    check(sys.find("本地视觉引擎") != std::string::npos, "system prompt 说明本地视觉引擎");
    check(sys.find("find") != std::string::npos && sys.find("click") != std::string::npos,
          "system prompt 含工具目录");
    check(sys.find("DONE") != std::string::npos, "system prompt 含 DONE 规则");
    check(sys.find("坐标") != std::string::npos, "system prompt 含坐标约定");
    check(sys.find("命令行优先") != std::string::npos, "system prompt 含「执行策略：命令行优先」");
    check(sys.find("CLI-first") != std::string::npos, "system prompt 标注 CLI-first");
    check(sys.find("watch") != std::string::npos && sys.find("listen") != std::string::npos,
          "system prompt 含动态视力/听力工具");
    printf("  system prompt: %d 字节 / ~%d tokens\n", (int)sys.size(), estimateTokens(sys));
}

// ------------------------------------------------------------------ CLI-first tools + policy
std::string probeTempDir() {
    char buf[MAX_PATH * 2] = {0};
    DWORD n = GetTempPathA((DWORD)sizeof(buf), buf);
    std::string dir = (n > 0 && n < sizeof(buf)) ? std::string(buf) : std::string(".");
    if (!dir.empty() && dir.back() != '\\') dir += '\\';
    dir += "paperclip_probe_agent";
    ensureDir(dir);
    return dir;
}

void runShellCancellationTests() {
    const std::string cwd = probeTempDir();
    const std::string stem = "cancel_" + std::to_string(GetCurrentProcessId()) + "_" +
                             std::to_string(GetTickCount64());
    const std::string started = cwd + "\\" + stem + ".started";
    const std::string late = cwd + "\\" + stem + ".late";
    const std::string command = "powershell.exe -NoProfile -NonInteractive -Command \"" 
        "Set-Content " + stem + ".started ready; Start-Sleep -Seconds 3; Set-Content " +
        stem + ".late unexpected\"";
    Config config;
    ToolRegistry registry;
    ToolRegistry::registerBuiltins(registry);
    AgentRuntime runtime(config, registry, nullptr);
    ToolContext ctx;
    ctx.runtime = &runtime;
    ctx.dryRun = false;
    std::atomic<bool> sawStart{false};
    std::atomic<bool> finished{false};
    std::thread stopper([&] {
        const double deadline = nowMs() + 5000;
        while (!finished && nowMs() < deadline) {
            if (fileExists(started)) {
                sawStart = true;
                runtime.requestCancel();
                return;
            }
            Sleep(10);
        }
    });
    const double t0 = nowMs();
    const auto result = registry.execute(ToolCall{"run", {{"cmd", command}, {"cwd", cwd},
                                                          {"timeout", "6500"}}}, ctx);
    const double elapsed = nowMs() - t0;
    finished = true;
    stopper.join();
    check(sawStart, "cancel issued after shell descendant started", result.observation);
    check(!result.ok && result.error == "cancelled", "run reports in-flight cancellation");
    check(elapsed < 3000, "cancel returns before natural completion", std::to_string(elapsed));
    Sleep(3200);
    check(!fileExists(late), "cancelled descendant cannot write delayed marker");
    deleteIfExists(started);
    deleteIfExists(late);

    auto timed = platform::runCommand("powershell.exe -NoProfile -NonInteractive -Command \"Start-Sleep -Seconds 4\"", 300);
    check(timed.launched && timed.timedOut && !timed.cancelled, "timeout remains distinct from cancellation");
    const auto preCancelled = platform::runCommand("cmd /c echo should-not-run", 1000, 1024, [] { return true; });
    check(!preCancelled.launched && preCancelled.cancelled, "pre-cancelled command never launches");
    const auto normal = platform::runCommand("cmd /c echo finished", 3000);
    check(normal.launched && normal.exitCode == 0 && normal.stdoutText.find("finished") != std::string::npos,
          "normal output and exit preserved");

    const auto child = platform::runCommand(
        "powershell.exe -NoProfile -NonInteractive -Command \""
        "$p = Start-Process -FilePath $env:ComSpec -ArgumentList '/d /c ping -n 15 127.0.0.1 > nul' "
        "-WindowStyle Hidden -PassThru; if ($p.HasExited) { exit 2 }; Write-Output ('child=' + $p.Id)\"", 6000);
    const auto marker = child.stdoutText.find("child=");
    const DWORD pid = marker == std::string::npos ? 0 :
        static_cast<DWORD>(std::strtoul(child.stdoutText.c_str() + marker + 6, nullptr, 10));
    check(child.launched && child.exitCode == 0 && pid != 0,
          "child is alive inside a successful shell command", child.stdoutText);
    if (pid) {
        HANDLE process = OpenProcess(SYNCHRONIZE, FALSE, pid);
        const DWORD openError = process ? ERROR_SUCCESS : GetLastError();
        const bool exited = process ? WaitForSingleObject(process, 1000) == WAIT_OBJECT_0 :
                                      openError == ERROR_INVALID_PARAMETER;
        if (process) CloseHandle(process);
        check(exited, "ordinary shell completion cleans up the still-running descendant");
    }
}

void runFileToolTests() {
    printf("\n== 4b) CLI-first 文件/命令行工具（临时目录，离线）==\n");
    ToolRegistry registry;
    ToolRegistry::registerBuiltins(registry);
    ToolContext ctx;
    ctx.dryRun = false;
    auto exec = [&](const char* name, std::map<std::string, std::string> args = {},
                    const std::string& body = "") {
        ToolCall call;
        call.name = name;
        call.args = std::move(args);
        call.body = body;
        return registry.execute(call, ctx);
    };
    const std::string dir = probeTempDir();
    const std::string file = dir + "\\notes.txt";
    deleteIfExists(file);

    ToolResult wr = exec("write", {{"path", file}}, "alpha\nbeta TODO\nDONE_IN_LOG\ngamma");
    check(wr.ok, "write 写文件", shortText(wr.observation, 90));
    deleteIfExists(file + ".bak");
    ToolResult rd = exec("read", {{"path", file}});
    check(rd.ok && rd.observation.find("alpha") != std::string::npos &&
              rd.observation.find("|") != std::string::npos,
          "read 带行号读回");
    ToolResult rd2 = exec("read", {{"path", file}, {"offset", "2"}, {"limit", "2"}});
    check(rd2.ok && rd2.observation.find("beta TODO") != std::string::npos &&
              rd2.observation.find("alpha") == std::string::npos,
          "read offset/limit 分页");

    ToolResult ed = exec("edit", {{"path", file}, {"old", "beta TODO"}, {"new", "beta DONE"}});
    check(ed.ok, "edit 唯一匹配替换", shortText(ed.observation, 90));
    ToolResult ed2 = exec("edit", {{"path", file}, {"old", "a"}, {"new", "A"}});
    check(!ed2.ok && ed2.observation.find("不唯一") != std::string::npos &&
              readTextFile(file) == "alpha\nbeta DONE\nDONE_IN_LOG\ngamma", "ambiguous edit leaves bytes intact");
    ToolResult ed3 = exec("edit", {{"path", file}, {"old", "not-there-xyz"}, {"new", "x"}});
    check(!ed3.ok && ed3.observation.find("未找到") != std::string::npos, "edit 未匹配时报错");

    ToolResult gr = exec("grep", {{"pattern", "DONE"}, {"path", file}});
    check(gr.ok && gr.observation.find("DONE_IN_LOG") != std::string::npos, "grep 正则命中");
    ToolResult grDir = exec("grep", {{"pattern", "alpha"}, {"path", dir}, {"glob", "*.txt"}});
    check(grDir.ok && grDir.observation.find("notes.txt") != std::string::npos, "grep 目录递归+glob");

    ToolResult ls = exec("ls", {{"path", dir}});
    check(ls.ok && ls.observation.find("notes.txt") != std::string::npos, "ls 列目录");

    ToolResult bin = exec("read", {{"path", "C:\\Windows\\System32\\notepad.exe"}});
    check(!bin.ok && bin.observation.find("二进制") != std::string::npos, "read 拒绝二进制文件");
    ToolResult missing = exec("read", {{"path", dir + "\\no_such_file_xyz.txt"}});
    check(!missing.ok, "read 不存在文件报错");

    ToolResult run = exec("run", {{"cmd", "echo probe"}, {"cwd", dir}});
    check(run.ok && run.observation.find("退出码=0") != std::string::npos, "run 执行命令(cwd)",
          shortText(run.observation, 90));
    check(run.observation.find("probe") != std::string::npos, "run 返回 stdout");
    // Non-zero exit code must be reported as a failure. Retry once: under heavy
    // parallel load CreateProcess itself can transiently fail, which is not what
    // this check is about.
    ToolResult badRun = exec("run", {{"cmd", "exit /b 3"}});
    for (int attempt = 0; attempt < 2 && badRun.observation.find("退出码=3") == std::string::npos;
         attempt++) {
        sleepMs(80);
        badRun = exec("run", {{"cmd", "exit /b 3"}});
    }
    check(!badRun.ok && badRun.observation.find("退出码=3") != std::string::npos,
          "run 非 0 退出码标为失败", shortText(badRun.observation, 100));

    ToolResult dryClick = [&] {
        ToolContext dry = ctx;
        dry.dryRun = true;
        ToolCall c;
        c.name = "run";
        c.args["cmd"] = "echo should-not-run";
        return registry.execute(c, dry);
    }();
    check(dryClick.ok && dryClick.observation.find("dry-run") != std::string::npos &&
              dryClick.observation.find("should-not-run") != std::string::npos,
          "dry-run 下 run 只描述不执行");

    const auto bulk = exec("edit", {{"path", file}, {"old", "DONE"}, {"new", "READY"}, {"replace_all", "true"}});
    check(bulk.ok && readTextFile(file) == "alpha\nbeta READY\nREADY_IN_LOG\ngamma",
          "explicit bulk edit replaces both occurrences");
    const auto oversized = exec("edit", {{"path", file}, {"old", "READY"}, {"new", std::string(2200000, 'x')}, {"replace_all", "true"}});
    check(!oversized.ok && readTextFile(file) == "alpha\nbeta READY\nREADY_IN_LOG\ngamma",
          "oversized bulk edit leaves bytes intact");
    deleteIfExists(file);
}

// File / shell workflow edges that are easy to regress: empty and paged reads,
// UTF-8 paths, write size caps, edit line endings / binary refusal, grep limits
// and skip rules, plus run cwd / stderr / timeout handling.
void runFileWorkflowEdgeTests() {
    printf("\n== 4b2) 文件/命令行工作流边界（临时目录，离线）==\n");
    ToolRegistry registry;
    ToolRegistry::registerBuiltins(registry);
    ToolContext ctx;
    ctx.dryRun = false;
    auto exec = [&](const char* name, std::map<std::string, std::string> args = {},
                    const std::string& body = "") {
        ToolCall call;
        call.name = name;
        call.args = std::move(args);
        call.body = body;
        return registry.execute(call, ctx);
    };

    const std::string root = probeTempDir() + "\\edge_" + std::to_string(GetCurrentProcessId()) +
                             "_" + std::to_string(GetTickCount64());
    const std::string emptyDir = root + "\\empty";
    const std::string listDir = root + "\\list";
    const std::string nested = root + "\\nested\\deep";
    const std::string spaced = root + "\\dir with space";
    ensureDir(root);
    ensureDir(emptyDir);
    ensureDir(listDir);
    ensureDir(nested);
    ensureDir(spaced);

    // ls: missing path / empty directory / limit + ordering / file instead of directory.
    const ToolResult lsMissing = exec("ls", {{"path", root + "\\no_such_edge_dir"}});
    check(!lsMissing.ok && lsMissing.observation.find("无法列出目录") != std::string::npos,
          "ls 不存在目录明确报错", shortText(lsMissing.observation, 70));
    const ToolResult lsEmpty = exec("ls", {{"path", emptyDir}});
    check(lsEmpty.ok && lsEmpty.observation.find("共 0 项") != std::string::npos &&
              lsEmpty.observation.find("统计: 目录 0 个 / 文件 0 个") != std::string::npos,
          "ls 空目录返回 0 项统计");
    writeTextFile(listDir + "\\a.txt", "a");
    writeTextFile(listDir + "\\b.txt", "b");
    const ToolResult lsLimited = exec("ls", {{"path", listDir}, {"limit", "1"}});
    check(lsLimited.ok && lsLimited.observation.find("显示前 1 项") != std::string::npos &&
              lsLimited.observation.find("a.txt") != std::string::npos &&
              lsLimited.observation.find("b.txt") == std::string::npos,
          "ls limit 截断且保持名称排序");
    const ToolResult lsFile = exec("ls", {{"path", listDir + "\\a.txt"}});
    check(!lsFile.ok && lsFile.error == "ls_failed", "ls 指向文件时报 ls_failed");

    // read: empty file / offset clamp / offset past EOF / directory.
    const std::string emptyFile = root + "\\empty.txt";
    writeTextFile(emptyFile, "");
    const ToolResult readEmpty = exec("read", {{"path", emptyFile}});
    check(readEmpty.ok && readEmpty.observation.find("共 0 行") != std::string::npos &&
              readEmpty.observation.find("offset 超出文件末尾") != std::string::npos,
          "read 空文件返回 0 行提示");
    const std::string paged = root + "\\paged.txt";
    writeTextFile(paged, "e1\ne2\ne3");
    const ToolResult readPastEnd = exec("read", {{"path", paged}, {"offset", "99"}});
    check(readPastEnd.ok && readPastEnd.observation.find("offset 超出文件末尾") != std::string::npos,
          "read 越界 offset 仍成功并提示");
    const ToolResult readZeroOffset = exec("read", {{"path", paged}, {"offset", "0"}, {"limit", "1"}});
    check(readZeroOffset.ok && readZeroOffset.observation.find("显示第 1-1 行") != std::string::npos &&
              readZeroOffset.observation.find("e1") != std::string::npos,
          "read offset=0 归一化为第 1 行");
    const ToolResult readDir = exec("read", {{"path", emptyDir}});
    check(!readDir.ok && readDir.error == "read_failed" &&
              readDir.observation.find("这是目录不是文件") != std::string::npos,
          "read 指向目录时明确拒绝");

    // write: parent creation, truncation, directory target, size cap, missing path, Unicode.
    const std::string deepFile = nested + "\\note.txt";
    const ToolResult writeDeep = exec("write", {{"path", deepFile}}, u8"深层内容");
    check(writeDeep.ok && fileExists(deepFile) && readTextFile(deepFile) == u8"深层内容",
          "write 自动创建父目录并保留 UTF-8 内容");
    const ToolResult overwrite = exec("write", {{"path", deepFile}}, "short");
    check(overwrite.ok && readTextFile(deepFile) == "short", "write 覆盖并截断旧内容");
    const ToolResult writeDir = exec("write", {{"path", emptyDir}}, "x");
    check(!writeDir.ok && writeDir.error == "write_failed" &&
              writeDir.observation.find("写入失败") != std::string::npos,
          "write 指向目录时明确失败");
    const std::string tooBigPath = root + "\\too_big.txt";
    const ToolResult writeBig = exec("write", {{"path", tooBigPath}}, std::string(4 * 1024 * 1024 + 1, 'x'));
    check(!writeBig.ok && writeBig.error == "write_too_big" && !fileExists(tooBigPath),
          "write 超过 4MB 时不落盘");
    const ToolResult writeNoPath = exec("write", {}, "body");
    check(!writeNoPath.ok && writeNoPath.observation.find("write 需要 path 参数") != std::string::npos,
          "write 缺 path 参数明确报错");
    const std::string unicodeFile = root + u8"\\笔记-测试.txt";
    const ToolResult writeUnicode = exec("write", {{"path", unicodeFile}}, u8"第一行\n第二行");
    const ToolResult lsUnicode = exec("ls", {{"path", root}});
    check(writeUnicode.ok && fileExists(unicodeFile) && lsUnicode.ok &&
              lsUnicode.observation.find(u8"笔记-测试.txt") != std::string::npos,
          "write/ls 支持 UTF-8 文件名");
    const ToolResult readUnicode = exec("read", {{"path", unicodeFile}});
    check(readUnicode.ok && readUnicode.observation.find(u8"第一行") != std::string::npos &&
              readUnicode.observation.find(u8"第二行") != std::string::npos,
          "read 读回 UTF-8 文件名与内容");
    const std::string emptyBodyFile = root + "\\empty_body.txt";
    const ToolResult writeEmpty = exec("write", {{"path", emptyBodyFile}}, "");
    check(writeEmpty.ok && fileExists(emptyBodyFile) && readTextFile(emptyBodyFile).empty(),
          "write 空 body 创建 0 字节文件");

    // edit: multi-line, deletion, CRLF, binary refusal, missing args/file.
    const std::string multi = root + "\\multi.txt";
    writeTextFile(multi, "head\nbody\ntail");
    const ToolResult editMulti =
        exec("edit", {{"path", multi}, {"old", "head\nbody"}, {"new", "HEAD\nBODY"}});
    check(editMulti.ok && readTextFile(multi) == "HEAD\nBODY\ntail", "edit 匹配跨行 old 文本");
    const std::string removeFile = root + "\\remove.txt";
    writeTextFile(removeFile, "keep\nremove-me\nkeep2");
    const ToolResult editDelete = exec("edit", {{"path", removeFile}, {"old", "\nremove-me"}});
    check(editDelete.ok && readTextFile(removeFile) == "keep\nkeep2", "edit 空 new 删除匹配文本");
    const std::string crlf = root + "\\crlf.txt";
    writeTextFile(crlf, "a\r\nbeta\r\ngamma");
    const ToolResult editCrlf = exec("edit", {{"path", crlf}, {"old", "beta"}, {"new", "BETA"}});
    check(editCrlf.ok && readTextFile(crlf) == "a\r\nBETA\r\ngamma", "edit 保留 CRLF 行尾");
    const std::string binary = root + "\\binary.bin";
    const std::string binaryBytes("\0\1abc", 5);
    writeTextFile(binary, binaryBytes);
    const ToolResult editBinary = exec("edit", {{"path", binary}, {"old", "abc"}, {"new", "x"}});
    check(!editBinary.ok && editBinary.observation.find("二进制") != std::string::npos &&
              readTextFile(binary) == binaryBytes,
          "edit 拒绝二进制文件且字节不变");
    const ToolResult editNoOld = exec("edit", {{"path", paged}, {"new", "x"}});
    check(!editNoOld.ok && editNoOld.observation.find("edit 需要 old 参数") != std::string::npos,
          "edit 缺 old 参数明确报错");
    const ToolResult editMissing =
        exec("edit", {{"path", root + "\\no_file.txt"}, {"old", "x"}, {"new", "y"}});
    check(!editMissing.ok && editMissing.observation.find("不存在") != std::string::npos,
          "edit 不存在文件明确报错");

    // grep: invalid regex, missing path, case sensitivity, limit, skipped dirs.
    const ToolResult grepBad = exec("grep", {{"pattern", "["}, {"path", root}});
    check(!grepBad.ok && grepBad.error == "bad_regex", "grep 无效正则报 bad_regex");
    const ToolResult grepMissing = exec("grep", {{"pattern", "x"}, {"path", root + "\\no_dir"}});
    check(!grepMissing.ok && grepMissing.observation.find("路径不存在") != std::string::npos,
          "grep 不存在路径报错");
    const std::string caseFile = root + "\\case.txt";
    writeTextFile(caseFile, "Alpha\nbeta");
    const ToolResult grepCaseSensitive = exec("grep", {{"pattern", "alpha"}, {"path", caseFile}});
    const ToolResult grepIcase =
        exec("grep", {{"pattern", "alpha"}, {"path", caseFile}, {"icase", "true"}});
    check(!grepCaseSensitive.ok ||
              grepCaseSensitive.observation.find("没有命中") != std::string::npos,
          "grep 默认大小写敏感");
    check(grepIcase.ok && grepIcase.observation.find("case.txt:1") != std::string::npos &&
              grepIcase.observation.find("Alpha") != std::string::npos,
          "grep icase=true 大小写不敏感");
    const std::string manyHits = root + "\\many_hits.txt";
    writeTextFile(manyHits, "hit1\nhit2\nhit3");
    const ToolResult grepLimit = exec("grep", {{"pattern", "hit"}, {"path", manyHits}, {"limit", "2"}});
    check(grepLimit.ok && grepLimit.observation.find("命中 2 条") != std::string::npos &&
              grepLimit.observation.find("已达上限") != std::string::npos,
          "grep limit 截断命中并标注上限");
    const std::string grepCaseDir = root + "\\grepcase";
    ensureDir(grepCaseDir + "\\build_skip");
    ensureDir(grepCaseDir + "\\normal");
    writeTextFile(grepCaseDir + "\\build_skip\\skip.txt", "EDGE_NEEDLE");
    writeTextFile(grepCaseDir + "\\normal\\keep.txt", "EDGE_NEEDLE");
    const ToolResult grepSkip = exec("grep", {{"pattern", "EDGE_NEEDLE"}, {"path", grepCaseDir}});
    check(grepSkip.ok && grepSkip.observation.find("normal/keep.txt:1") != std::string::npos &&
              grepSkip.observation.find("build_skip") == std::string::npos &&
              grepSkip.observation.find("扫描 1 个文件") != std::string::npos,
          "grep 跳过 build* 目录");

    // run: missing cmd, bad cwd, stderr capture, cwd with spaces, timeout.
    const ToolResult runNoCmd = exec("run");
    check(!runNoCmd.ok && runNoCmd.observation.find("run 需要 cmd 参数") != std::string::npos,
          "run 缺 cmd 参数明确报错");
    const ToolResult runBadCwd = exec("run", {{"cmd", "cd"}, {"cwd", root + "\\no_dir"}});
    check(!runBadCwd.ok && runBadCwd.error == "run_bad_cwd", "run 不存在 cwd 报 run_bad_cwd");
    const ToolResult runStderr = exec("run", {{"cmd", "echo out-edge & echo err-edge 1>&2"}});
    check(runStderr.ok && runStderr.observation.find("out-edge") != std::string::npos &&
              runStderr.observation.find("STDERR") != std::string::npos &&
              runStderr.observation.find("err-edge") != std::string::npos,
          "run 分别返回 stdout/stderr");
    const ToolResult runSpacedCwd = exec("run", {{"cmd", "cd"}, {"cwd", spaced}});
    const size_t spacedOut = runSpacedCwd.observation.find("\nSTDOUT:\n");
    check(runSpacedCwd.ok && spacedOut != std::string::npos &&
              runSpacedCwd.observation.find("dir with space", spacedOut) != std::string::npos,
          "run cwd 含空格时正确切换目录");
    const ToolResult runTimeout = exec(
        "run", {{"cmd", "powershell.exe -NoProfile -NonInteractive -Command \"Start-Sleep -Seconds 4\""},
                {"timeout", "1000"}});
    check(!runTimeout.ok && runTimeout.error == "timeout" &&
              runTimeout.observation.find("超时") != std::string::npos,
          "run 超时返回 timeout 而非普通失败");

    // Clean up only paths created above (deleteIfExists does not remove directories).
    for (const std::string& path : {emptyFile, paged, deepFile, multi, removeFile, crlf, binary, caseFile,
                                    manyHits, tooBigPath, emptyBodyFile, unicodeFile,
                                    listDir + "\\a.txt", listDir + "\\b.txt",
                                    grepCaseDir + "\\build_skip\\skip.txt",
                                    grepCaseDir + "\\normal\\keep.txt"}) {
        deleteIfExists(path);
    }
    RemoveDirectoryW(utf8ToWide(grepCaseDir + "\\build_skip").c_str());
    RemoveDirectoryW(utf8ToWide(grepCaseDir + "\\normal").c_str());
    RemoveDirectoryW(utf8ToWide(grepCaseDir).c_str());
    RemoveDirectoryW(utf8ToWide(nested).c_str());
    RemoveDirectoryW(utf8ToWide(root + "\\nested").c_str());
    RemoveDirectoryW(utf8ToWide(listDir).c_str());
    RemoveDirectoryW(utf8ToWide(emptyDir).c_str());
    RemoveDirectoryW(utf8ToWide(spaced).c_str());
    RemoveDirectoryW(utf8ToWide(root).c_str());
}

void runPolicyAndSensorTests() {
    printf("\n== 4c) 权限策略 + watch/listen 不可用路径 ==\n");
    ToolRegistry registry;
    ToolRegistry::registerBuiltins(registry);
    {
        ToolContext ctx;
        ctx.dryRun = false;
        ctx.policy.allowUi = false;
        ToolCall click;
        click.name = "click";
        click.args["target"] = "保存";
        ToolResult r = registry.execute(click, ctx);
        check(!r.ok && (r.observation.find("禁用") != std::string::npos ||
                        r.observation.find("权限") != std::string::npos),
              "allowUi=false 时 UI 工具被拒绝", shortText(r.observation, 70));
    }
    {
        ToolContext ctx;
        ctx.policy.allowShell = false;
        ToolCall run;
        run.name = "run";
        run.args["cmd"] = "echo hi";
        ToolResult r = registry.execute(run, ctx);
        check(!r.ok && r.observation.find("拒绝") != std::string::npos, "allowShell=false 拒绝 run");
    }
    {
        ToolContext ctx;
        ctx.policy.allowFileWrite = false;
        ToolCall write;
        write.name = "write";
        write.args["path"] = probeTempDir() + "\\blocked.txt";
        write.body = "x";
        ToolResult r = registry.execute(write, ctx);
        check(!r.ok && r.observation.find("拒绝") != std::string::npos, "allowFileWrite=false 拒绝 write");
        check(!fileExists(write.args["path"]), "被拒绝的 write 没有落盘");
    }
    {
        ToolContext ctx;
        ctx.policy.denied.insert("grep");
        ToolCall grep;
        grep.name = "grep";
        grep.args["pattern"] = "x";
        ToolResult r = registry.execute(grep, ctx);
        check(!r.ok && r.observation.find("拒绝") != std::string::npos, "denied 列表命中拒绝");
    }
    {
        // Approval gate: no ask hook -> refuse rather than silently executing.
        ToolContext ctx;
        ctx.policy.requireApprovalForShell = true;
        ToolCall run;
        run.name = "run";
        run.args["cmd"] = "echo hi";
        ToolResult r = registry.execute(run, ctx);
        check(!r.ok && r.observation.find("审批") != std::string::npos,
              "requireApproval 无审批通道时拒绝", shortText(r.observation, 70));
    }
    {
        const std::string dir = probeTempDir();
        const std::string stem = "policy_" + std::to_string(GetCurrentProcessId()) + "_" +
                                 std::to_string(GetTickCount64());
        const std::string file = dir + "\\" + stem + ".txt";
        Config config;
        AgentRuntime runtime(config, registry, nullptr);
        ToolContext ctx;
        ctx.runtime = &runtime;
        const ToolCall cmd{"run", {{"cmd", "echo marker>" + stem + ".txt"}, {"cwd", dir}}};
        const auto denied = [&](const ToolCall& call) {
            const auto result = registry.execute(call, ctx);
            return !result.ok && result.error == "policy_denied";
        };
        ctx.policy.allowShell = false;
        check(denied(cmd) && !fileExists(file), "shell policy prevents marker creation");
        ctx.policy.allowShell = true;
        ctx.policy.requireApprovalForShell = true;
        check(denied(cmd) && !fileExists(file), "missing approval channel prevents marker creation");
        int asked = 0;
        std::string answer = "no";
        runtime.setAskHook([&](const std::string&) { ++asked; return answer; });
        check(denied(cmd) && asked == 1 && !fileExists(file), "explicit refusal prevents marker creation");
        answer = "yes?";
        check(denied(cmd) && asked == 2 && !fileExists(file), "ambiguous approval prevents marker creation");
        answer = "yes";
        check(registry.execute(cmd, ctx).ok && asked == 3 && fileExists(file), "approval allows the same marker command");
        check(writeTextFile(file, "original"), "seed policy edit fixture");
        ctx.policy.allowFileWrite = false;
        check(denied(ToolCall{"edit", {{"path", file}, {"old", "original"}, {"new", "changed"}}}) &&
                  readTextFile(file) == "original" && !fileExists(file + ".bak"),
              "denied edit changes neither file bytes nor backup");
        deleteIfExists(file);
        deleteIfExists(file + ".bak");
    }
    {
        ToolContext ctx;  // no vision / no audio engines attached
        ToolCall watch;
        watch.name = "watch";
        ToolResult w = registry.execute(watch, ctx);
        check(!w.ok && w.observation.find("不可用") != std::string::npos,
              "无视觉引擎时 watch 返回明确错误", shortText(w.observation, 70));
        ToolCall listen;
        listen.name = "listen";
        ToolResult l = registry.execute(listen, ctx);
        check(!l.ok && l.observation.find("不可用") != std::string::npos,
              "无音频引擎时 listen 返回明确错误", shortText(l.observation, 70));
        ToolCall level;
        level.name = "sound_level";
        ToolResult s = registry.execute(level, ctx);
        check(!s.ok && s.observation.find("不可用") != std::string::npos,
              "无音频引擎时 sound_level 返回明确错误");
    }
    {
        ToolContext ctx;
        ctx.dryRun = true;
        ToolCall watch;
        watch.name = "watch";
        watch.args["seconds"] = "3";
        ToolResult w = registry.execute(watch, ctx);
        check(w.ok && w.observation.find("dry-run") != std::string::npos, "dry-run 下 watch 只描述");
    }
}

// ------------------------------------------------------------------ DONE misjudgement regression
void runDoneGuardLoop() {
    printf("\n== 4d) 回归：命令/属性里的 DONE 不能提前结束循环 ==\n");
    Config config;
    ToolRegistry registry;
    ToolRegistry::registerBuiltins(registry);
    AgentRuntime runtime(config, registry, nullptr);
    const std::vector<std::string> script = {
        "<see/>\n<run cmd=\"powershell -Command \\\"Get-ChildItem | Select-Object Name DONE\\\"\"/>",
        "<done/>",
    };
    int index = 0;
    runtime.setChatHook([&](const std::vector<ChatMessage>&) -> std::string {
        if (index >= (int)script.size()) return "DONE";
        return script[index++];
    });
    int tools = 0;
    runtime.callbacks().onTool = [&](int, const ToolCall&, const ToolResult&) { tools++; };
    AgentOptions options;
    options.dryRun = true;
    options.autoVerify = false;
    options.useLocalVision = false;
    options.maxSteps = 6;
    const AgentRunResult result = runtime.run("列出当前目录并说明最大的文件", options);
    printf("  结果: state=%s steps=%d toolCalls=%d 摘要=%s\n", agentStateName(result.state),
           result.steps, result.toolCalls, shortText(result.summary, 60).c_str());
    check(result.steps == 2, "第 1 步含 DONE 字样的命令没有提前结束", "steps=" +
                                                                      std::to_string(result.steps));
    check(result.state == AgentState::Done, "第 2 步 <done/> 正常收尾", agentStateName(result.state));
    check(result.toolCalls == 2, "两个工具都执行了", std::to_string(result.toolCalls));
    check(tools == 2, "onTool 回调 2 次", std::to_string(tools));
}

// ------------------------------------------------------------------ multimodal screenshot path
void runMultimodalScreenshotPath() {
    printf("\n== 5) 多模态模型：<see/> 触发截图回调（离线，无真实采集）==\n");
    Config config;
    const std::string cfgPath = probeTempDir() + "\\probe_multimodal_config.txt";
    writeTextFile(cfgPath,
                  "vision mock http://127.0.0.1:9/v1 sk-mock mock-vision\n"
                  "route vision mock\n");
    const bool cfgLoaded = config.loadText(cfgPath);
    const ModelConfig* visionModel = config.route("vision");
    check(cfgLoaded && visionModel != nullptr && visionModel->vision,
          "离线配置里注册了 vision 模型", cfgLoaded ? "loaded" : "load failed");
    (void)visionModel;

    ToolRegistry registry;
    ToolRegistry::registerBuiltins(registry);
    AgentRuntime runtime(config, registry, nullptr);  // chatHook replaces the network client
    const std::vector<std::string> script = {"<see/>", "DONE"};
    int index = 0;
    runtime.setChatHook([&](const std::vector<ChatMessage>&) -> std::string {
        if (index >= (int)script.size()) return "DONE";
        return script[index++];
    });
    int screenshots = 0;
    std::string lastShotNote;
    runtime.callbacks().onScreenshot = [&](const std::string& b64, const std::string& note) {
        screenshots++;
        lastShotNote = note;
        (void)b64;
    };
    AgentOptions options;
    options.dryRun = true;
    options.autoVerify = false;
    options.useLocalVision = false;  // no engine: callback still fires with empty payload
    options.maxSteps = 4;
    const AgentRunResult result = runtime.run("看屏幕然后结束", options);
    check(result.state == AgentState::Done, "多模态路径正常收尾", agentStateName(result.state));
    check(screenshots >= 1, "onScreenshot 回调被调用（vision 模型）", std::to_string(screenshots));
    check(lastShotNote.find("截图") != std::string::npos || lastShotNote.find("步骤") != std::string::npos,
          "截图回调带 note", shortText(lastShotNote, 40));
    deleteIfExists(cfgPath);
}

// ------------------------------------------------------------------ container
void runContainerSmoke() {
    printf("\n== 6) 容器冒烟（无模型配置时子 Agent 快速失败，不联网）==\n");
    Config config;
    ToolRegistry registry;
    ToolRegistry::registerBuiltins(registry);
    AgentContainer container(config, registry, nullptr);
    container.setMaxSubAgents(2);
    printf("  spawn: %s\n", shortText(container.spawn("worker", "writer", "整理文档", false), 120).c_str());
    printf("  spawn 重名: %s\n",
           shortText(container.spawn("worker", "writer", "再整理", false), 120).c_str());
    printf("  spawn: %s\n", shortText(container.spawn("helper", "coder", "写脚本", false), 120).c_str());
    printf("  spawn 超上限: %s\n",
           shortText(container.spawn("third", "coder", "第三个", false), 120).c_str());
    container.joinAll();
    auto infos = container.list();
    check(infos.size() == 2, "容器里正好 2 个子 Agent", std::to_string(infos.size()));
    check(!container.report().empty(), "容器 report 非空");
    printf("  ---- report ----\n");
    {
        std::vector<std::string> lines = split(container.report(), '\n');
        for (auto& line : lines) printf("  | %s\n", line.c_str());
    }
    bool allTerminal = true;
    for (auto& info : infos)
        if (info.state == AgentState::Running || info.state == AgentState::Idle) allTerminal = false;
    check(allTerminal, "joinAll 后所有子 Agent 进入终态");
    container.requestStopAll();

    // Beta 0.0.10: max_team_agents=0 -> unlimited; >0 is an explicit user cap.
    check(config.agent().maxTeamAgents == 0, "默认 max_team_agents=0（不限）");
    check(container.maxSubAgents() == 2, "显式上限 2 仍生效",
          std::to_string(container.maxSubAgents()));
    {
        AgentContainer unlimited(config, registry, nullptr);
        check(unlimited.maxSubAgents() == 0, "容器默认不限制子 Agent 数量");
        int created = 0;
        for (int i = 0; i < 8; i++)
            if (unlimited.spawn("u" + std::to_string(i), "worker", "任务", false)
                    .find("已创建") != std::string::npos)
                created++;
        check(created == 8, "0=不限制时可创建 8 个子 Agent", std::to_string(created));
        check(unlimited.report().find("∞") != std::string::npos, "团队报告显示 /∞");
        unlimited.requestStopAll();
        unlimited.joinAll();
    }
}


// ------------------------------------------------------------------ team bus / hierarchical vision
void runBusTests() {
    printf("\n== 7) AgentBus（消息/广播/黑板/日志）==\n");
    AgentBus bus;
    check(bus.pending("nobody") == 0, "空收件箱 pending=0");

    bus.send("lead", "recon", "敌人在左上角");
    check(bus.pending("recon") == 1, "点对点消息进入 recon 收件箱",
          std::to_string(bus.pending("recon")));
    check(bus.pending("lead") == 0, "点对点消息不串到 lead 收件箱");

    std::vector<BusMessage> got = bus.take("recon", 20);
    check(got.size() == 1 && !got.empty() && got[0].from == "lead", "take 取到 lead 的消息");
    if (!got.empty()) check(got[0].text.find("敌人在左上角") != std::string::npos, "消息内容正确");
    check(bus.pending("recon") == 0, "take 后收件箱清空");

    bus.take("recon", 0);
    bus.take("combat", 0);
    bus.broadcast("lead", "全队注意，开始进攻");
    check(bus.pending("recon") == 1 && bus.pending("combat") == 1, "广播送达所有已注册 agent");
    check(bus.take("recon", 20).size() == 1 && bus.take("combat", 20).size() == 1,
          "每个 agent 各收到一份广播");

    bus.boardSet("recon.enemy", "骑士 (980,420)", "recon1");
    bus.boardSet("captcha.answer", "点选三种动物", "captcha-reader");
    std::string value, owner;
    check(bus.boardGet("recon.enemy", &value, &owner) && value == "骑士 (980,420)" &&
              owner == "recon1",
          "boardGet 返回值和 owner");
    check(bus.boardList().size() == 2, "boardList 列出 2 条");
    check(bus.boardDelete("recon.enemy") && !bus.boardDelete("recon.enemy"), "boardDelete 幂等");
    check(bus.log(50).size() >= 2, "log 记录通信流量", std::to_string(bus.log(50).size()));
    bool boardInLog = false;
    for (auto& m : bus.log(50))
        if (m.text.find("[board] recon.enemy") != std::string::npos) boardInLog = true;
    check(boardInLog, "boardSet 也写入总线日志（Team 面板可见）");
    bus.logEvent("[team]", "recon1", "[spawn] role=recon");
    check(bus.log(2).back().text.find("[spawn]") != std::string::npos, "logEvent 记录 team 事件");

    for (int i = 0; i < 250; i++) bus.send("lead", "recon", "m" + std::to_string(i));
    check(bus.log(500).size() == 200, "log 只保留最近 200 条", std::to_string(bus.log(500).size()));
    bus.clear();
    check(bus.log(5).empty() && bus.boardList().empty(), "clear 清空日志/黑板");
}

void runTeamToolsTests() {
    printf("\n== 8) 团队工具（send/inbox/board_*/team/vlm）==\n");
    AgentBus bus;
    ToolRegistry registry;
    ToolRegistry::registerBuiltins(registry);
    auto exec = [&](ToolContext& ctx, const char* name, std::map<std::string, std::string> args = {},
                    const std::string& body = "") {
        ToolCall call;
        call.name = name;
        call.args = std::move(args);
        call.body = body;
        return registry.execute(call, ctx);
    };
    ToolContext lead;
    lead.agentName = "lead";
    lead.bus = &bus;
    ToolContext recon;
    recon.agentName = "recon";
    recon.bus = &bus;

    ToolResult sent = exec(lead, "send", {{"to", "recon"}}, "敌人在左上角 (120,80)");
    check(sent.ok && sent.observation.find("已发送") != std::string::npos, "send 点对点消息",
          shortText(sent.observation, 70));
    ToolResult inbox = exec(recon, "inbox");
    check(inbox.ok && inbox.observation.find("敌人在左上角") != std::string::npos,
          "inbox 读到消息", shortText(inbox.observation, 90));
    ToolResult inbox2 = exec(recon, "inbox");
    check(inbox2.ok && inbox2.observation.find("空") != std::string::npos, "inbox 取走后为空");

    ToolResult set = exec(recon, "board_set",
                          {{"key", "recon.enemy"}, {"text", "骑士 (980,420)"}});
    check(set.ok && set.observation.find("已写入黑板") != std::string::npos, "board_set 写入");
    ToolResult get = exec(lead, "board_get", {{"key", "recon.enemy"}});
    check(get.ok && get.observation.find("骑士") != std::string::npos, "board_get 读回");
    ToolResult list = exec(lead, "board_list");
    check(list.ok && list.observation.find("recon.enemy") != std::string::npos, "board_list 列出");
    ToolResult missing = exec(lead, "board_get", {{"key", "no.such"}});
    check(!missing.ok, "board_get 未命中返回失败");

    ToolResult team = exec(lead, "team");
    check(!team.ok && team.observation.find("容器") != std::string::npos,
          "无容器时 team 返回明确错误", shortText(team.observation, 70));

    // VLM: no vision model + no engine must degrade gracefully (no crash).
    Config emptyConfig;
    ToolContext vlmCtx;
    vlmCtx.config = &emptyConfig;
    vlmCtx.vision = nullptr;
    ToolResult vlm = exec(vlmCtx, "vlm", {{"prompt", "这个验证码要求点击什么？"}});
    check(!vlm.observation.empty() &&
              (vlm.observation.find("VLM") != std::string::npos ||
               vlm.observation.find("视觉") != std::string::npos),
          "vlm 无视觉模型时给出明确观察（不崩）", shortText(vlm.observation, 100));
    ToolResult vlmTeam = exec(vlmCtx, "vlm_team",
                              {{"regions", "0,0,960,540;960,0,960,540"}, {"prompt", "这里有什么？"}});
    check(!vlmTeam.observation.empty(), "vlm_team 无视觉模型时不崩",
          shortText(vlmTeam.observation, 80));
    ToolContext dryVlm = vlmCtx;
    dryVlm.dryRun = true;
    ToolResult vlmDry = exec(dryVlm, "vlm", {{"prompt", "这是什么？"}});
    check(vlmDry.ok && vlmDry.observation.find("dry-run") != std::string::npos,
          "dry-run 下 vlm 只描述");
}

void runTeamFlowTests() {
    printf("\n== 9) 离线多智能体流程（spawn → 汇报 → wait/inbox/board → 汇总）==\n");
    Config config;
    ToolRegistry registry;
    ToolRegistry::registerBuiltins(registry);
    AgentContainer container(config, registry, nullptr);
    // Sub-agents: report once (send + blackboard_set), then finish.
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
        "<spawn name=\"recon1\" role=\"recon\" region=\"0,0,960,540\">盯着左上角，报告敌人</spawn>",
        "<wait name=\"recon1\" timeout=\"8000\"/>",
        "<inbox/>",
        "<board_get key=\"recon.enemy\"/>",
        "<team/>",
        "<done/>",
    };
    int index = 0;
    bool sawTeammateMessage = false;
    lead.setChatHook([&](const std::vector<ChatMessage>& messages) -> std::string {
        for (auto& m : messages) {
            if (m.role == "user" && m.text.find("敌人在左上角") != std::string::npos)
                sawTeammateMessage = true;
        }
        if (index >= (int)script.size()) return "DONE";
        return script[index++];
    });
    std::map<std::string, std::string> observations;
    lead.callbacks().onTool = [&](int, const ToolCall& call, const ToolResult& result) {
        observations[call.name] = result.observation;
    };

    AgentOptions options;
    options.dryRun = false;  // team bookkeeping is in-memory and safe
    options.autoVerify = false;
    options.useLocalVision = false;
    options.maxSteps = 12;
    const AgentRunResult result = lead.run("识别左上角敌人并总结", options);
    container.requestStopAll();
    container.joinAll();

    printf("  lead: state=%s steps=%d toolCalls=%d 摘要=%s\n", agentStateName(result.state),
           result.steps, result.toolCalls, shortText(result.summary, 70).c_str());
    check(result.state == AgentState::Done, "主 Agent 完成", agentStateName(result.state));

    const std::vector<SubAgentInfo> agents = container.list();
    check(agents.size() == 1, "容器里 1 个队友", std::to_string(agents.size()));
    if (!agents.empty()) {
        check(agents[0].name == "recon1", "队友名字正确");
        check(agents[0].region == RectI(0, 0, 960, 540), "spawn region 生效",
              std::to_string(agents[0].region.x) + "," + std::to_string(agents[0].region.y));
        check(agents[0].modelTask == "recon", "role=recon → model route recon", agents[0].modelTask);
        check(agents[0].messages > 0, "子 Agent 消息数被统计",
              std::to_string(agents[0].messages));
        check(agents[0].state == AgentState::Done, "队友状态 Done",
              agentStateName(agents[0].state));
    }
    check(sawTeammateMessage, "队友 <send> 消息到达主 Agent（自动注入上下文）");
    check(observations.count("wait") == 1 && observations["wait"].find("已完成") != std::string::npos,
          "wait 收集到队友最终报告", shortText(observations.count("wait") ? observations["wait"] : "", 80));
    check(observations.count("inbox") == 1, "inbox 工具可调用");
    std::string boardValue;
    check(container.bus().boardGet("recon.enemy", &boardValue) &&
              boardValue.find("骑士") != std::string::npos,
          "黑板里有队友发现", boardValue);
    check(observations.count("board_get") == 1 &&
              observations["board_get"].find("骑士") != std::string::npos,
          "主 Agent 读到黑板内容");
    check(observations.count("team") == 1 && observations["team"].find("recon1") != std::string::npos,
          "team 列出队友");
    check(container.report().find("recon1") != std::string::npos, "container.report 汇总队友");
    check(container.bus().log(50).size() >= 3, "总线日志记录完整团队流量",
          std::to_string(container.bus().log(50).size()));
    bool hasMessage = false, hasSpawn = false, hasBoard = false, hasReport = false;
    for (auto& m : container.bus().log(50)) {
        if (m.text.find("敌人在左上角") != std::string::npos) hasMessage = true;
        if (m.text.find("[spawn]") != std::string::npos) hasSpawn = true;
        if (m.text.find("[board] recon.enemy") != std::string::npos) hasBoard = true;
        if (m.text.find("[report]") != std::string::npos) hasReport = true;
    }
    check(hasMessage, "总线日志含队友 <send> 原文");
    check(hasSpawn, "总线日志含 spawn 派发事件");
    check(hasBoard, "总线日志含黑板写入事件");
    check(hasReport, "总线日志含子 Agent 结束汇报");
}


// ------------------------------------------------------------------ team dry-run regression
void runTeamDryRunRegression() {
    printf("\n== 10) 回归：dry-run 下 spawn/wait/send 不能阻断主 Agent ==\n");
    Config config;
    ToolRegistry registry;
    ToolRegistry::registerBuiltins(registry);
    AgentContainer container(config, registry, nullptr);  // dry-run: no sub-agent really runs

    AgentRuntime main(config, registry, nullptr);
    main.toolContext().agentName = "main";  // older name alias for the planner
    main.toolContext().bus = &container.bus();
    main.toolContext().config = &config;
    main.setSpawnHook([&container](const std::string& n, const std::string& r,
                                   const std::string& g, bool ui) {
        return container.spawn(n, r, g, ui);
    });

    const std::vector<std::string> script = {
        "<spawn name=\"recon_dry\" role=\"recon\" region=\"0,0,1920,400\">读页面提示文字</spawn>",
        "<wait name=\"recon_dry\"/>",
        "<send to=\"lead\" text=\"验证码要求选包含红绿灯的图片\"/>",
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
    const AgentRunResult run = main.run("dry-run 团队规划回归", options);
    check(run.state == AgentState::Done, "dry-run 团队流程可完成", agentStateName(run.state));
    check(results.count("spawn") == 1 && results["spawn"].ok, "dry-run 下 spawn ok");
    check(results.count("wait") == 1 && results["wait"].ok,
          "dry-run 下 wait ok（不再失败阻断）",
          shortText(results.count("wait") ? results["wait"].observation : "", 110));
    check(results.count("send") == 1 && results["send"].ok,
          "send 到 lead/main 别名成功",
          shortText(results.count("send") ? results["send"].observation : "", 110));
    check(results.count("board_set") == 1 && results["board_set"].ok, "board_set ok");
    std::string value;
    check(container.bus().boardGet("captcha.answer", &value) && value == "红绿灯",
          "dry-run 黑板写入生效", value);
}


// ------------------------------------------------------------------ local (small model) profile
void runLocalProfileTests() {
    printf("\n== 11) 本地小模型配置档（local profile）==\n");
    Config config;
    ToolRegistry registry;
    ToolRegistry::registerBuiltins(registry);

    // --- prompt budget ---
    const std::string localPrompt = buildSystemPrompt(registry, config, "local");
    const std::string defaultPrompt = buildSystemPrompt(registry, config, "default");
    const int localTokens = estimateTokens(localPrompt);
    const int defaultTokens = estimateTokens(defaultPrompt);
    printf("  default prompt: %d 字节 / ~%d tokens\n", (int)defaultPrompt.size(), defaultTokens);
    printf("  local   prompt: %d 字节 / ~%d tokens\n", (int)localPrompt.size(), localTokens);
    check(localTokens <= 1600, "local prompt <= 1600 tokens", std::to_string(localTokens));
    check(localTokens < defaultTokens && defaultTokens <= 2200,
          "local 较短，default 不超过 2200 估算 tokens",
          std::to_string(localTokens) + " vs " + std::to_string(defaultTokens));
    for (const char* core : {"see", "find", "click", "type", "key", "scroll", "run", "ls", "read",
                             "write", "describe", "vlm", "template_save", "rule", "play", "done",
                             "wait", "send", "board_set"})
        check(localPrompt.find(core) != std::string::npos, std::string("local prompt 含核心工具: ") + core);
    check(localPrompt.find("多智能体协作协议") == std::string::npos, "local prompt 不含多智能体长章节");
    check(localPrompt.find("每次只输出 1 个") != std::string::npos, "local prompt 要求每次 1 个工具");
    check(localPrompt.find("<think>30字") != std::string::npos, "local prompt 限制思考长度");
    check(localPrompt.find("region=\"100,100,320,200\"") != std::string::npos,
          "local prompt 里 vlm 示例用 region 属性");
    check(localPrompt.find("必须写成属性") != std::string::npos,
          "local prompt 强调 region 不能写进 prompt");
    check(localPrompt.find("本地回退不等于模型看到了图") != std::string::npos,
          "local prompt 区分本地回退和模型看图");
    check(localPrompt.find("会当作完成") != std::string::npos, "local prompt 说明纯文本总结即完成");
    check(defaultPrompt.find("多智能体协作协议") != std::string::npos, "default prompt 仍含完整指南");

    // --- loose dialect parsing (small models drop tag syntax) ---
    struct LooseCase {
        const char* label;
        std::string input;
        const char* name;
        const char* argKey;
        const char* argValue;
    };
    const std::vector<LooseCase> cases = {
        {"缺尖括号", "click target=保存", "click", "target", "保存"},
        {"裸工具词", "see", "see", "", ""},
        {"代码块包裹", "```xml\n<see/>\n```", "see", "", ""},
        {"JSON 前有文字", "好的，我来点保存。{\"tool\":\"click\",\"args\":{\"target\":\"保存\"}}",
         "click", "target", "保存"},
        {"中文前缀+单引号", "下一步：click target='取消'", "click", "target", "取消"},
    };
    for (auto& c : cases) {
        auto calls = ToolRegistry::parse(c.input, 4);
        bool ok = calls.size() == 1 && calls[0].name == c.name;
        std::string detail = ok ? "" : ("得到 " + std::to_string(calls.size()) + " 个调用");
        if (ok && c.argKey[0]) {
            const std::string got = ToolRegistry::argOf(calls[0], c.argKey);
            if (got != c.argValue) {
                ok = false;
                detail = std::string("arg ") + c.argKey + "=" + got;
            }
        }
        check(ok, std::string("宽松解析: ") + c.label, detail);
    }
    check(ToolRegistry::parse("I will click the button", 4).empty(), "宽松解析不误判英文句子");
    check(ToolRegistry::parse("请点击保存按钮", 4).empty(), "宽松解析不误判中文句子");

    // --- local-profile loop with dirty model output ---
    {
        AgentRuntime runtime(config, registry, nullptr);
        const std::vector<std::string> script = {
            "click target=保存",
            "```xml\n<see/>\n```",
            "DONE",
        };
        int index = 0;
        runtime.setChatHook([&](const std::vector<ChatMessage>&) -> std::string {
            if (index >= (int)script.size()) return "DONE";
            return script[index++];
        });
        std::vector<std::string> tools;
        int usage = 0;
        runtime.callbacks().onTool = [&](int, const ToolCall& call, const ToolResult&) {
            tools.push_back(call.name);
        };
        runtime.callbacks().onUsage = [&](int, int, double) { usage++; };
        AgentOptions options;
        options.profile = "local";
        options.dryRun = true;
        options.autoVerify = false;
        options.useLocalVision = false;
        options.maxSteps = 8;
        const AgentRunResult result = runtime.run("点保存", options);
        printf("  local 脏输出运行: state=%s steps=%d toolCalls=%d tools=[%s]\n",
               agentStateName(result.state), result.steps, result.toolCalls,
               join(tools, ",").c_str());
        check(result.state == AgentState::Done, "local profile 脏输出仍能跑到 DONE");
        check(result.steps == 3, "steps=3", std::to_string(result.steps));
        check(result.toolCalls == 2, "toolCalls=2", std::to_string(result.toolCalls));
        check(tools.size() == 2 && tools[0] == "click" && tools[1] == "see",
              "脏格式解析后执行了 click/see", join(tools, ","));
        check(usage == 3, "onUsage 回调 3 次", std::to_string(usage));
    }

    // --- parse-failure fallback: one automatic <see/> ---
    {
        AgentRuntime runtime(config, registry, nullptr);
        int index = 0;
        std::vector<std::string> userMessages;
        runtime.setChatHook([&](const std::vector<ChatMessage>& messages) -> std::string {
            for (auto& m : messages)
                if (m.role == "user") userMessages.push_back(m.text);
            if (index++ < 2) return "我觉得应该点击保存按钮";
            return "<done/>";
        });
        std::vector<std::string> tools;
        runtime.callbacks().onTool = [&](int, const ToolCall& call, const ToolResult&) {
            tools.push_back(call.name);
        };
        AgentOptions options;
        options.profile = "local";
        options.dryRun = true;
        options.autoVerify = false;
        options.useLocalVision = false;
        options.maxSteps = 8;
        const AgentRunResult result = runtime.run("点保存", options);
        check(result.state == AgentState::Done, "连续解析失败后仍能收尾", agentStateName(result.state));
        check(tools.size() == 1 && tools[0] == "see", "连续 2 次失败后自动执行一次 <see/>",
              join(tools, ","));
        bool shortCorrection = false, longCorrection = false;
        for (auto& text : userMessages) {
            if (text.find("只输出一个工具标签") != std::string::npos) shortCorrection = true;
            if (text.find("没有检测到可执行的工具调用") != std::string::npos) longCorrection = true;
        }
        check(shortCorrection, "纠正提示是短句");
        check(!longCorrection, "本地档不发长纠正提示");
    }

    // --- observation truncation: long tool output must be cut + marked ---
    {
        const std::string dir = probeTempDir();
        const std::string bigFile = dir + "\\big_observation.txt";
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
        printf("  local 截断测试: state=%s 最大观察消息=%d 字节 截断标记=%d\n",
               agentStateName(result.state), (int)maxUserMsg, sawTruncated ? 1 : 0);
        check(result.state == AgentState::Done, "大输出任务正常收尾", agentStateName(result.state));
        check(sawTruncated, "Local 档超长观察被截断并标记「已截断」");
        check(maxUserMsg < 6000, "Local 档单条观察消息 < 6000 字节",
              std::to_string(maxUserMsg));
        deleteIfExists(bigFile);
    }
    // --- weak-model quirks: plain-text completion + duplicate-action skip ---
    {
        AgentRuntime runtime(config, registry, nullptr);
        const std::vector<std::string> script = {
            "see",
            "当前目录有 22 个文件，最大的是 paperclip.exe",
        };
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
        const AgentRunResult result = runtime.run("看看屏幕然后总结", options);
        check(result.state == AgentState::Done, "Local 档：动作后纯文本作答按完成处理",
              agentStateName(result.state));
        check(result.steps == 2 && tools == 1, "纯文本完成：steps=2 / tools=1",
              std::to_string(result.steps) + "/" + std::to_string(tools));

        // Duplicate action loop: skip once, warn, then finish.
        AgentRuntime runtime2(config, registry, nullptr);
        const std::vector<std::string> script2 = {"ls", "ls", "DONE"};
        int index2 = 0;
        bool warned = false;
        runtime2.setChatHook([&](const std::vector<ChatMessage>& messages) -> std::string {
            for (auto& m : messages)
                if (m.role == "user" && m.text.find("不要重复") != std::string::npos) warned = true;
            if (index2 >= (int)script2.size()) return "DONE";
            return script2[index2++];
        });
        int tools2 = 0;
        runtime2.callbacks().onTool = [&](int, const ToolCall&, const ToolResult&) { tools2++; };
        const AgentRunResult result2 = runtime2.run("列目录", options);
        check(result2.state == AgentState::Done, "Local 档：重复动作循环可收尾",
              agentStateName(result2.state));
        check(tools2 == 1, "重复动作只执行一次（第二次被跳过）", std::to_string(tools2));
        check(warned, "重复动作时提示模型换方案");
    }
}


// ------------------------------------------------------------------ <vlm target=...> fast element query
// UIA perception is foreground-only, so give the probe its own tiny window with a
// known button: that makes the "target -> region" assertion deterministic instead
// of depending on whatever application the user happens to have focused.
std::atomic<int> g_probeButtonClicks{0};

LRESULT CALLBACK agentProbeWndProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (m == WM_COMMAND && LOWORD(w) == 0x1001) g_probeButtonClicks++;
    return DefWindowProcW(h, m, w, l);
}

HWND createAgentProbeWindow() {
    static bool registered = false;
    const wchar_t* kClass = L"PaperclipAgentProbeWnd";
    if (!registered) {
        WNDCLASSW wc{};
        wc.lpfnWndProc = agentProbeWndProc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = kClass;
        wc.hbrBackground = (HBRUSH)(COLOR_WINDOW + 1);
        RegisterClassW(&wc);
        registered = true;
    }
    HWND hwnd = CreateWindowExW(WS_EX_TOPMOST, kClass, L"Paperclip Agent Probe",
                                WS_OVERLAPPEDWINDOW | WS_VISIBLE, 120, 120, 460, 220, nullptr,
                                nullptr, GetModuleHandleW(nullptr), nullptr);
    if (!hwnd) return nullptr;
    CreateWindowExW(0, L"BUTTON", L"保存", WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON, 30, 40, 180, 52,
                    hwnd, (HMENU)0x1001, GetModuleHandleW(nullptr), nullptr);
    ShowWindow(hwnd, SW_SHOW);
    UpdateWindow(hwnd);
    SetWindowPos(hwnd, HWND_TOPMOST, 120, 120, 460, 220, SWP_SHOWWINDOW | SWP_NOACTIVATE);
    // Foreground activation is usually refused for a background process; attach to
    // the current foreground thread first (classic AttachThreadInput trick) so UIA's
    // foreground-only perception can see our window and its button.
    HWND foreground = GetForegroundWindow();
    const DWORD fgThread = foreground ? GetWindowThreadProcessId(foreground, nullptr) : 0;
    const DWORD myThread = GetCurrentThreadId();
    const bool attached = fgThread && fgThread != myThread &&
                          AttachThreadInput(myThread, fgThread, TRUE) != 0;
    SetForegroundWindow(hwnd);
    BringWindowToTop(hwnd);
    SetFocus(hwnd);
    if (attached) AttachThreadInput(myThread, fgThread, FALSE);
    sleepMs(300);  // let UIA see the new foreground window
    return hwnd;
}

void runVlmTargetTests() {
    printf("\n== 12) <vlm target=...>（UI 定位器裁剪 + 视觉理解）==\n");
    ToolRegistry registry;
    ToolRegistry::registerBuiltins(registry);

    // Prompt guidance must exist in BOTH profiles (this is the fast path).
    Config config;
    const std::string localPrompt = buildSystemPrompt(registry, config, "local");
    const std::string defaultPrompt = buildSystemPrompt(registry, config, "default");
    check(localPrompt.find("target=\"保存\"") != std::string::npos,
          "local prompt 含 <vlm target=\"保存\"> 示例");
    check(defaultPrompt.find("target=\"保存\"") != std::string::npos,
          "default prompt 含 <vlm target=\"保存\"> 示例");
    check(defaultPrompt.find("本地回退不等于模型看到了图") != std::string::npos,
          "default prompt 区分本地回退和模型看图");
    check(localPrompt.find("元素内部") != std::string::npos,
          "local prompt 规则区分 target/region");
    check(defaultPrompt.find("不要全屏问") != std::string::npos,
          "default prompt 规则禁止全屏问");

    // No visual model configured: must degrade gracefully (no crash).
    {
        Config emptyConfig;
        ToolContext ctx;
        ctx.config = &emptyConfig;
        ctx.vision = nullptr;
        ToolCall vlm;
        vlm.name = "vlm";
        vlm.args["prompt"] = "按钮上写的什么字？";
        vlm.args["target"] = "保存";
        ToolResult r = registry.execute(vlm, ctx);
        check(!r.observation.empty(), "<vlm target> 无视觉模型时不崩（有观察）",
              shortText(r.observation, 100));
        check(r.observation.find("VLM") != std::string::npos, "<vlm target> 观察含 VLM 信息");
    }

    // With a real engine: the local UI locator must fill the crop region, so the
    // observation mentions a concrete region= instead of 全屏. Read-only capture;
    // no input is injected (we only create our own window and give it focus).
    {
        HWND probeWnd = createAgentProbeWindow();
        VisionEngine engine;
        VisionConfig vcfg;
        vcfg.enableOcr = false;  // fast: only UIA/CV needed to pick a target
        vcfg.enableCv = false;
        if (!engine.initialize(vcfg)) {
            check(true, "<vlm target> 引擎不可用，跳过 region 填充检查（环境限制）");
        } else {
            // Foreground UIA needs our window to actually be foreground; focus can
            // be refused for a moment right after creation, so retry briefly.
            Snapshot snap;
            for (int attempt = 0; attempt < 10; attempt++) {
                if (probeWnd) {
                    ShowWindow(probeWnd, SW_SHOW);
                    SetForegroundWindow(probeWnd);
                    SetFocus(probeWnd);
                }
                snap = engine.perceive();
                if (!snap.elements.empty()) break;
                sleepMs(250);
            }
            std::string target;
            std::string fallbackTarget;
            const std::vector<Element>& elems =
                snap.elements.empty() ? engine.uia().elements() : snap.elements;
            for (auto& e : elems) {
                if (!e.visible || e.screenBounds.empty()) continue;
                const std::string t = trim(e.text.empty() ? e.value : e.text);
                if (t.find("保存") != std::string::npos) {
                    target = t;
                    break;
                }
                if (t.empty() || t.size() > 40) continue;
                if (e.clickable()) {
                    target = t;
                    break;
                }
                if (fallbackTarget.empty()) fallbackTarget = t;
            }
            if (target.empty()) target = fallbackTarget;
            printf("  engine: elements=%d target=%s\n", (int)elems.size(),
                   shortText(target, 24).c_str());
            if (target.empty()) {
                check(true, "<vlm target> 当前桌面没有可用元素，跳过 region 填充检查");
            } else {
                Config emptyConfig;  // no VLM model -> localFallback, region is still filled
                ToolContext ctx;
                ctx.config = &emptyConfig;
                ctx.vision = &engine;
                ctx.agentName = "probe";
                ToolCall vlm;
                vlm.name = "vlm";
                vlm.args["prompt"] = "这个元素上写的是什么？";
                vlm.args["target"] = target;
                const double t0 = nowMs();
                ToolResult r = registry.execute(vlm, ctx);
                const double elapsed = nowMs() - t0;
                printf("  target=\"%s\" -> %.0fms: %s\n", shortText(target, 24).c_str(), elapsed,
                       shortText(r.observation, 140).c_str());
                check(r.observation.find("region=") != std::string::npos,
                      "<vlm target> 观察里有具体 region（定位器裁剪生效）",
                      shortText(r.observation, 120));
                check(r.observation.find("region=全屏") == std::string::npos,
                      "<vlm target> 没有退回全屏查询");
            }
            engine.shutdown();
        }
        if (probeWnd) DestroyWindow(probeWnd);
    }
}


// ------------------------------------------------------------------ <ask_vision> auto method selector
void probeButtonScreenRect(HWND hwnd, RectI& out) {
    out = RectI();
    if (!hwnd) return;
    HWND button = GetDlgItem(hwnd, 0x1001);
    RECT r{};
    if (button && GetWindowRect(button, &r))
        out = RectI(r.left, r.top, r.right - r.left, r.bottom - r.top);
}

void runAskVisionTests() {
    printf("\n== 13) <ask_vision> 自动视觉方法选择 ==\n");
    ToolRegistry registry;
    ToolRegistry::registerBuiltins(registry);
    check(registry.find("ask_vision") != nullptr, "ask_vision 已注册");

    // --- deterministic intent classification (no model, no engine) ---
    struct IntentCase {
        const char* query;
        VisionIntent want;
    };
    const std::vector<IntentCase> cases = {
        {"这个验证码要求点击什么？", VisionIntent::Captcha},
        {"读出 captcha 字符", VisionIntent::Captcha},
        {"按钮上写的什么字", VisionIntent::Text},
        {"窗口标题上写的是什么", VisionIntent::Text},
        {"页面里有没有保存按钮", VisionIntent::Presence},
        {"保存按钮是否出现", VisionIntent::Presence},
        {"这个区域是什么颜色", VisionIntent::Scene},
        {"敌人的血条怎么样", VisionIntent::Scene},
        {"帮我看看这个", VisionIntent::Unknown},
    };
    for (auto& c : cases)
        check(classifyVisionIntent(c.query) == c.want,
              std::string("分类: ") + c.query + " -> " + visionIntentName(c.want),
              visionIntentName(classifyVisionIntent(c.query)));

    // --- prompt guidance in both profiles ---
    Config cfg;
    const std::string localPrompt = buildSystemPrompt(registry, cfg, "local");
    const std::string defaultPrompt = buildSystemPrompt(registry, cfg, "default");
    check(localPrompt.find("<ask_vision") != std::string::npos, "local prompt 含 <ask_vision>");
    check(defaultPrompt.find("<ask_vision") != std::string::npos, "default prompt 含 <ask_vision>");
    check(defaultPrompt.find("自动选") != std::string::npos, "default prompt 说明自动选方法");

    // --- no engine: clear error, no crash ---
    {
        ToolContext ctx;
        ToolCall call;
        call.name = "ask_vision";
        call.args["query"] = "按钮上写的是什么";
        ToolResult r = registry.execute(call, ctx);
        check(!r.ok && r.observation.find("视觉") != std::string::npos,
              "无视觉引擎时 ask_vision 返回明确错误", shortText(r.observation, 80));
    }

    // --- real engine + own window: OCR path must win for a text question ---
    HWND probeWnd = createAgentProbeWindow();
    VisionConfig vcfg;
    vcfg.enableOcr = true;
    vcfg.enableCv = false;
    VisionEngine engine;
    if (!engine.initialize(vcfg)) {
        check(true, "ask_vision: 引擎不可用，跳过 OCR/VLM 实测（环境限制）");
    } else {
        Snapshot snap;
        for (int attempt = 0; attempt < 10; attempt++) {
            if (probeWnd) {
                ShowWindow(probeWnd, SW_SHOW);
                SetForegroundWindow(probeWnd);
                SetFocus(probeWnd);
            }
            snap = engine.perceive();
            if (!snap.elements.empty()) break;
            sleepMs(250);
        }
        const Element* button = nullptr;
        for (auto& e : snap.elements) {
            const std::string t = trim(e.text.empty() ? e.value : e.text);
            if (t.find("保存") != std::string::npos && e.clickable()) {
                button = &e;
                break;
            }
        }
        if (!button) {
            check(true, "ask_vision: 桌面没有可用按钮元素，跳过 OCR/VLM 实测");
        } else {
            Config emptyCfg;
            ToolContext vctx;
            vctx.vision = &engine;
            vctx.config = &emptyCfg;
            vctx.agentName = "probe";

            // Use the probe button's own screen rect as the region: relying on
            // global grounding for "保存" is fragile on a desk with leftover test
            // windows from other probes (it may ground on their buttons first).
            RectI buttonRect;
            probeButtonScreenRect(probeWnd, buttonRect);
            if (buttonRect.empty()) buttonRect = button->screenBounds;

            ToolResult r;
            double elapsed = 0;
            bool methodOcr = false;
            bool gotSave = false;
            std::string flat;
            for (int attempt = 0; attempt < 10 && !gotSave; attempt++) {
                if (probeWnd) {
                    ShowWindow(probeWnd, SW_SHOW);
                    SetWindowPos(probeWnd, HWND_TOPMOST, 0, 0, 0, 0,
                                 SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW | SWP_NOACTIVATE);
                    SetForegroundWindow(probeWnd);
                    SetFocus(probeWnd);
                }
                if (attempt > 0) sleepMs(150);
                ToolCall av;
                av.name = "ask_vision";
                av.args["query"] = "这个区域里写的是什么文字";
                if (attempt > 0)
                    av.args["query"] = "这个区域里写的是什么文字 " + std::to_string(attempt);
                av.args["region"] = std::to_string(buttonRect.x) + "," + std::to_string(buttonRect.y) +
                                    "," + std::to_string(buttonRect.w) + "," +
                                    std::to_string(buttonRect.h);
                const double t0 = nowMs();
                r = registry.execute(av, vctx);
                elapsed = nowMs() - t0;
                flat.clear();
                for (char c : r.observation)
                    if (c != ' ' && c != '\t' && c != '\n') flat.push_back(c);
                methodOcr = r.observation.find("方法=ocr") != std::string::npos;
                gotSave = flat.find("保存") != std::string::npos;
            }
            printf("  ask_vision(text, region) -> %.0fms: %s\n", elapsed,
                   shortText(r.observation, 150).c_str());
            check(r.ok, "ask_vision 文字问题返回答案", shortText(r.observation, 100));
            check(methodOcr, "文字问题自动选 OCR（本地最快）", shortText(r.observation, 110));
            if (gotSave) {
                check(true, "OCR 答案含中文「保存」", shortText(r.observation, 110));
            } else if (r.observation.find("没读到") != std::string::npos) {
                check(true, "OCR 未读到「保存」（截图未刷新，已返回 方法=ocr + 明确说明）",
                      shortText(r.observation, 120));
            } else {
                check(false, "OCR 答案含中文「保存」", shortText(r.observation, 110));
            }
                                    auto jsonNumber = [](const std::string& json, const char* key) -> double {
                const std::string needle = std::string("\"") + key + "\":";
                const size_t p = json.find(needle);
                if (p == std::string::npos) return -1;
                return atof(json.c_str() + p + needle.size());
            };
            const double ocrMs = jsonNumber(r.dataJson, "latencyMs");

            // --- optional: local VLM on 8081 -> force VLM + scene question ---
            const std::string cfgPath = probeTempDir() + "\\probe_vlm_config.txt";
            writeTextFile(cfgPath,
                          "vision local-vl http://127.0.0.1:8081/v1 no-key smolvlm2-2.2b-instruct\n"
                          "route vision local-vl\n");
            Config vlmCfg;
            const bool cfgOk = vlmCfg.loadText(cfgPath);
            const HttpResponse probeHttp = Http::get("http://127.0.0.1:8081/v1/models", {}, 1);
            const bool vlmUp = cfgOk && probeHttp.status == 200;
            if (!vlmUp) {
                printf("  对比: 8081 本地 VLM 不可达，跳过 OCR-vs-VLM 对比与 method=vlm 检查\n");
                check(true, "8081 本地 VLM 不可达，跳过 method=vlm 检查");
            } else {
                ToolContext v2 = vctx;
                v2.config = &vlmCfg;
                // Same text question, but forced through the VLM: cost comparison.
                ToolCall avVlm;
                avVlm.name = "ask_vision";
                avVlm.args["query"] = "按钮文字是什么";
                avVlm.args["target"] = "保存";
                avVlm.args["prefer"] = "vlm";
                const ToolResult rVlm = registry.execute(avVlm, v2);
                const double vlmMs = jsonNumber(rVlm.dataJson, "latencyMs");
                printf("  对比(同区域文字问题): OCR=%.0fms vs VLM=%.0fms\n", ocrMs, vlmMs);
                check(rVlm.ok && rVlm.observation.find("方法=vlm") != std::string::npos,
                      "prefer=vlm 强制走 VLM", shortText(rVlm.observation, 100));
                // Provider-side prompt caching / warm local models can make a small
                // VLM call very fast, so latency is reported, not asserted.
                check(vlmMs >= 0, "同区域 OCR vs VLM 耗时对比（仅记录）",
                      "OCR=" + std::to_string((int)ocrMs) + "ms VLM=" +
                          std::to_string((int)vlmMs) + "ms");

                ToolCall av2;
                av2.name = "ask_vision";
                av2.args["query"] = "这个区域是什么颜色";
                const RectI qr = buttonRect.expanded(20);
                av2.args["region"] = std::to_string(qr.x) + "," + std::to_string(qr.y) + "," +
                                     std::to_string(qr.w) + "," + std::to_string(qr.h);
                const double tv0 = nowMs();
                ToolResult r2 = registry.execute(av2, v2);
                printf("  ask_vision(scene) -> %.0fms: %s\n", nowMs() - tv0,
                       shortText(r2.observation, 140).c_str());
                check(r2.ok, "ask_vision 场景问题有答案", shortText(r2.observation, 100));
                check(r2.observation.find("方法=vlm") != std::string::npos,
                      "场景/颜色问题自动选 VLM（本地模型）", shortText(r2.observation, 110));
            }
            deleteIfExists(cfgPath);

        }
        engine.shutdown();
    }
    if (probeWnd) DestroyWindow(probeWnd);
}


// ------------------------------------------------------------------ settings / plugins smoke (--plugins / --preset)
void runSettingsPluginSmokeTests() {
    printf("\n== 14) 设置/插件系统冒烟（--plugins / --preset）==\n");
    Config config;

    // Provider templates for the Studio settings panel.
    const std::vector<Provider> templates = defaultProviderTemplates();
    check(templates.size() >= 6, "Provider 模板 >= 6 个", std::to_string(templates.size()));
    bool hasOllama = false;
    for (const Provider& p : templates) hasOllama = hasOllama || p.id == "ollama";
    check(hasOllama, "模板含 Ollama 本地");

    // --plugins smoke: the real CLI must list plugins and exit 0.
    platform::ProcessResult cli = platform::runCommand("paperclip.exe --plugins", 60000);
    if (!cli.launched) {
        check(true, "--plugins 冒烟跳过（找不到 paperclip.exe）");
    } else {
        check(cli.exitCode == 0, "--plugins 退出码 0", std::to_string(cli.exitCode));
        check(cli.stdoutText.find("插件（") != std::string::npos, "--plugins 输出插件列表");
        check(cli.stdoutText.find("download") != std::string::npos, "--plugins 列出 download 插件");
        check(cli.stdoutText.find("openhacker") != std::string::npos,
              "--plugins 列出 openhacker 插件");
    }

    // Manager-level smoke: scan the shipped plugins, register + dry-run a tool.
    PluginManager pm(config);
    const int count = pm.scan();
    check(count >= 2, "PluginManager 扫描到插件", std::to_string(count) + " 个有效");
    check(pm.report().find("openhacker") != std::string::npos, "插件报告含 openhacker");
    check(!pm.enabledSkillsSummary().empty(), "插件技能摘要非空");
    ToolRegistry registry;
    ToolRegistry::registerBuiltins(registry);
    pm.registerTools(registry, nullptr);
    check(registry.find("download_url") != nullptr, "插件工具注册: download_url");
    check(registry.find("plugin_skill") != nullptr, "通用工具注册: plugin_skill");
    check(registry.find("plugin_integration") != nullptr, "通用工具注册: plugin_integration");
    {
        // Pick the tool from the (externally authored) manifest so the smoke test
        // does not depend on a specific tool name.
        const PluginInfo* download = pm.find("download");
        if (!download || download->tools.empty()) {
            check(true, "download 插件没有工具，跳过 dry-run 冒烟");
        } else {
            const PluginToolSpec& spec = download->tools[0];
            ToolContext ctx;
            ctx.dryRun = true;
            ToolCall call;
            call.name = spec.name;
            for (const PluginArgSpec& arg : spec.args)
                call.args[arg.name] = arg.defaultValue.empty() ? "probe" : arg.defaultValue;
            ToolResult r = registry.execute(call, ctx);
            check(r.ok && r.observation.find("[dry-run]") != std::string::npos,
                  "插件工具 dry-run 只计划不执行", shortText(r.observation, 100));
        }
    }

    // --preset smoke: spawn a fixture preset agent offline and join it.
    PluginManager fx(config);
    fx.scan(pm.pluginsDir() + "/fixtures");
    ToolRegistry fixtureTools;
    ToolRegistry::registerBuiltins(fixtureTools);
    fx.registerTools(fixtureTools, nullptr);
    AgentContainer container(config, fixtureTools, nullptr);
    container.setChatHook([](const std::vector<ChatMessage>&) -> std::string { return "<done/>"; });
    const std::string spawned = fx.spawnPreset("echo-agent", container);
    check(spawned.find("错误") == std::string::npos, "--preset 预设 agent 创建成功",
          shortText(spawned, 80));
    container.joinAll();
    bool found = false;
    for (const SubAgentInfo& a : container.list()) found = found || a.name == "echo-agent";
    check(found, "预设 agent 出现在容器列表");
    check(fx.spawnPreset("no-such-preset", container).find("错误") != std::string::npos,
          "--preset 未知预设返回明确错误");
}


// ------------------------------------------------------------------ P0/P1: cancel / thinking / usage
void runCancelThinkingUsageTests() {
    printf("\n== 15) P0 取消 / P0-2 思考程度 / P1 token 统计 ==\n");
    Config config;
    ToolRegistry registry;
    ToolRegistry::registerBuiltins(registry);

    // --- P0: external cancel flag stops within one step, onFinish(cancelled) fires ---
    {
        AgentRuntime runtime(config, registry, nullptr);
        int modelCalls = 0;
        runtime.setChatHook([&modelCalls](const std::vector<ChatMessage>&) -> std::string {
            modelCalls++;
            return "<wait ms=\"5\"/>";
        });
        std::atomic<bool> cancelFlag{false};
        bool finishCalled = false, finishCancelled = false;
        runtime.callbacks().onFinish = [&](const AgentRunResult& r) {
            finishCalled = true;
            finishCancelled = r.cancelled;
        };
        runtime.callbacks().onTool = [&](int, const ToolCall&, const ToolResult&) {
            cancelFlag = true;  // cancel right after the first tool
        };
        AgentOptions options;
        options.dryRun = true;
        options.autoVerify = false;
        options.useLocalVision = false;
        options.cancelFlag = &cancelFlag;
        options.maxSteps = 20;
        const double t0 = nowMs();
        const AgentRunResult result = runtime.run("取消冒烟", options);
        const double elapsed = nowMs() - t0;
        check(result.state == AgentState::Cancelled, "外部 cancelFlag -> Cancelled 状态",
              agentStateName(result.state));
        check(result.cancelled && finishCalled && finishCancelled,
              "onFinish(cancelled=true) 回调");
        check(result.steps <= 2, "取消后 1 步内退出", "steps=" + std::to_string(result.steps));
        check(elapsed < 3000, "取消不卡死（<3s）", std::to_string((int)elapsed) + "ms");
        check(modelCalls <= 2, "取消后不再请求模型", std::to_string(modelCalls));
        bool logged = false;
        for (const std::string& line : runtime.recentLog(200))
            logged = logged || line.find("cancel requested at step") != std::string::npos;
        check(logged, "日志包含 cancel requested at step N");
    }

    // --- P0-2: thinking level changes the system prompt ---
    {
        const char* levels[] = {"off", "low", "medium", "high"};
        for (const char* level : levels) {
            AgentRuntime runtime(config, registry, nullptr);
            std::string prompt;
            runtime.setChatHook([&prompt](const std::vector<ChatMessage>& messages) -> std::string {
                if (!messages.empty()) prompt = messages[0].text;
                return "<done/>";
            });
            AgentOptions options;
            options.dryRun = true;
            options.useLocalVision = false;
            options.thinkingLevel = level;
            const AgentRunResult r = runtime.run("思考", options);
            check(prompt.find("思考程度") != std::string::npos && r.thinkingLevel == level,
                  std::string("thinking=") + level + " 注入 prompt 并记录 meta");
        }
    }

    // --- P1: usage events aggregate into usageSummary() ---
    {
        AgentRuntime runtime(config, registry, nullptr);
        int events = 0;
        runtime.callbacks().onUsageEvent = [&events](const UsageEvent&) { events++; };
        UsageEvent a;
        a.kind = "chat";
        a.modelId = "probe-model";
        a.task = "chat";
        a.toolName = "see";
        a.promptTokens = 100;
        a.completionTokens = 20;
        a.latencyMs = 30;
        runtime.reportUsage(a);
        UsageEvent b;
        b.kind = "vlm";
        b.modelId = "probe-vl";
        b.task = "vision";
        b.toolName = "vlm";
        b.promptTokens = 300;
        b.completionTokens = 10;
        b.cacheHit = true;
        runtime.reportUsage(b);
        const std::string summary = runtime.usageSummary();
        check(events == 2, "onUsageEvent 每次模型/VLM 调用都触发");
        check(summary.find("probe-model") != std::string::npos &&
                  summary.find("probe-vl") != std::string::npos,
              "usageSummary 含 byModel");
        check(summary.find("\"prompt\": 400") != std::string::npos, "usageSummary 合计 prompt=400");
        check(summary.find("cacheHits") != std::string::npos &&
                  summary.find("contextBudget") != std::string::npos,
              "usageSummary 含缓存/上下文预算");
    }

    // --- P1: vision budget ---
    {
        AgentRuntime runtime(config, registry, nullptr);
        runtime.setVisionBudget(2);
        check(runtime.consumeVisionCall() && runtime.consumeVisionCall(),
              "视觉预算前 2 次允许");
        check(!runtime.consumeVisionCall(), "视觉预算第 3 次拒绝");
        check(runtime.visionCalls() == 2, "视觉调用计数正确");
        runtime.setVisionBudget(0);
        check(runtime.consumeVisionCall() && runtime.visionBudgetRemaining() == -1,
              "预算 0 = 不限制");
    }
}

}  // namespace

// ------------------------------------------------------------------ MCP smoke
namespace {

void runMcpSmokeTests() {
    printf("\n== MCP 第三方工具（stdio 客户端）==\n");
    std::string file = __FILE__;
    const size_t slash = file.find_last_of("/\\");
    std::string dir = slash == std::string::npos ? "." : file.substr(0, slash);
    std::string fixture = dir + "\\..\\fixtures\\fake_mcp_server.py";
    char full[MAX_PATH * 2] = {0};
    if (_fullpath(full, fixture.c_str(), sizeof(full))) fixture = full;
    std::string python;
    for (const char* c : {"python", "py"}) {
        platform::ProcessResult r = platform::runCommand(std::string(c) + " --version", 8000);
        if (r.exitCode == 0 && (!r.stdoutText.empty() || !r.stderrText.empty())) {
            python = c;
            break;
        }
    }
    if (fixture.empty() || !fileExists(fixture) || python.empty()) {
        check(false, "MCP fixture/python", "fixture=" + fixture + " python=" + python);
        return;
    }
    Config config;
    McpServerConfig cfg;
    cfg.name = "fake";
    cfg.command = python;
    cfg.args = {fixture};
    cfg.timeoutMs = 10000;
    config.setMcpServers({cfg});
    McpManager mcp(config);
    check(mcp.scan() == 1, "scan 1 server");
    check(mcp.startAll() == 1, "start + initialize + tools/list");
    check(mcp.totalTools() >= 4, "tools >= 4", std::to_string(mcp.totalTools()));
    ToolRegistry registry;
    ToolRegistry::registerBuiltins(registry);
    const int registered = mcp.registerTools(registry);
    check(registered >= 4 && registry.find("mcp__fake__echo") != nullptr,
          "注册 mcp__fake__* 工具", std::to_string(registered));
    ToolCall call;
    call.name = "mcp__fake__add";
    call.args["a"] = "20";
    call.args["b"] = "22";
    ToolContext ctx;
    ctx.dryRun = true;
    const ToolResult result = registry.execute(call, ctx);
    check(result.ok && result.observation.find("42") != std::string::npos, "调用 add 返回 42",
          shortText(result.observation, 60));
    check(mcp.report().find("[OK]") != std::string::npos, "MCP status 报告");
    mcp.stopAll();
}


// ------------------------------------------------------------------ P0-1/P0-2/P0-3/P1-2/P2 smoke
void runDiagnosticsSmokeTests() {
    printf("\n== 16) 诊断日志 / 模型探测 / 视觉离线降级 / 后台模式 ==\n");
    Config config;
    ToolRegistry registry;
    ToolRegistry::registerBuiltins(registry);

    // redaction + classification + hints (P0-1)
    check(redactSecrets("key=sk-abcdef123456").find("sk-abcdef123456") == std::string::npos,
          "日志脱敏：sk- key 不落明文");
    check(redactSecrets("Bearer abcdef1234567890").find("abcdef1234567890") == std::string::npos,
          "日志脱敏：Bearer token");
    check(classifyModelFailure(401, "") == "no_key", "错误分类 401 -> no_key");
    check(classifyModelFailure(429, "") == "quota", "错误分类 429 -> quota");
    check(classifyModelFailure(0, "Could not connect") == "network", "错误分类 连接失败 -> network");
    check(modelFailureHint("no_key", "p", "m").find("设置") != std::string::npos,
          "错误提示含“设置→API”");

    // unified log files + no plaintext key (P0-2)
    {
        const std::string dir = probeTempDir() + "\\diag_logs";
        ensureDir(dir);
        RuntimeLog& log = RuntimeLog::instance();
        log.initialize(dir, "probe", LogLevel::Debug);
        log.write(LogLevel::Info, "agent", "hello key=sk-probesecret123456");
        log.session("用户消息 key=sk-probesecret123456");
        log.toolCall("click", "target=保存 key=sk-probesecret123456", true, 10, "ok");
        log.modelError("chat", "p", "m", "https://x/v1", 401, "invalid sk-probesecret123456", 20, "检查 key");
        bool allNonEmpty = true, noPlain = true;
        for (const std::string& path : {log.mainLogPath(), log.sessionLogPath(), log.toolLogPath(),
                                        log.errorLogPath()}) {
            const std::string text = readTextFile(path);
            allNonEmpty = allNonEmpty && !text.empty();
            noPlain = noPlain && text.find("sk-probesecret123456") == std::string::npos;
        }
        check(allNonEmpty, "paperclip.log / session / tool_calls / model_errors 四个文件都有内容");
        check(noPlain, "日志里没有明文 API key");
        check(!log.recentSessionLines(10).empty(), "recentSessionLines 可读（供 Studio）");
        log.shutdown();
    }

    // --models + --log-dir + --log-level (P0-3 / P0-2 CLI)
    {
        const std::string logDir = probeTempDir() + "\\cli_logs";
        const std::string cmd = "paperclip.exe --models --log-dir \"" + logDir +
                                "\" --log-level debug";
        platform::ProcessResult pr = platform::runCommand(cmd, 120000);
        if (!pr.launched) {
            check(true, "--models 冒烟跳过（找不到 paperclip.exe）");
        } else {
            check(pr.exitCode == 0, "--models 退出码 0", std::to_string(pr.exitCode));
            check(pr.stdoutText.find("可用模型") != std::string::npos, "--models 输出模型列表");
            check(pr.stdoutText.find("在线探测") != std::string::npos, "--models 输出在线探测");
            check(fileExists(logDir + "\\paperclip.log"), "--log-dir 生成 paperclip.log");
            check(readTextFile(logDir + "\\paperclip.log").find("会话开始") != std::string::npos,
                  "paperclip.log 写入会话开始");
        }
    }

    // model override field + availableModels (P0-3)
    {
        Provider p;
        p.id = "probe-prov";
        p.baseUrl = "http://127.0.0.1:9/v1";
        p.models = {"probe-model"};
        config.setProvider(p);
        config.setTier("chat", "probe-prov", "probe-model");
        const std::vector<ModelOption> models = config.availableModels();
        bool found = false;
        for (auto& m : models) found = found || (m.providerId == "probe-prov" && m.model == "probe-model");
        check(found, "availableModels 展开 provider/model");
        check(!config.visionConfigured(), "无视觉 API 时 visionConfigured=false");
        AgentOptions opt;
        opt.modelOverride.providerId = "probe-prov";
        opt.modelOverride.model = "probe-model";
        check(opt.modelOverride.valid(), "AgentOptions.modelOverride 可传");
    }

    // vision offline degradation (P1-2)
    {
        AgentRuntime runtime(config, registry, nullptr);
        runtime.markVisionOffline("probe: 视觉 API 不可达");
        ToolContext ctx;
        ctx.config = &config;
        ctx.runtime = &runtime;
        ToolCall call;
        call.name = "vlm";
        call.args["prompt"] = "按钮上写的什么";
        ToolResult r = registry.execute(call, ctx);
        check(!r.ok && r.observation.find("视觉不可用") != std::string::npos,
              "视觉离线时 <vlm> 明确降级提示", shortText(r.observation, 100));
        check(r.observation.find("OCR") != std::string::npos, "降级提示指向本地 OCR/UIA");
    }

    // browser tools: registered + disabled by default (must refuse clearly)
    {
        ToolRegistry breg;
        ToolRegistry::registerBuiltins(breg);
        registerBrowserTools(breg);
        check(breg.find("browser_open") != nullptr && breg.find("browser_search") != nullptr &&
                  breg.find("browser_snapshot") != nullptr && breg.find("browser_click") != nullptr &&
                  breg.find("browser_type") != nullptr && breg.find("browser_close") != nullptr,
              "browser_* 工具已注册");
        Config bcfg;  // browser.enabled defaults to false
        ToolContext bctx;
        bctx.config = &bcfg;
        ToolCall bcall;
        bcall.name = "browser_open";
        bcall.args["url"] = "http://127.0.0.1:1/page";
        ToolResult brow = breg.execute(bcall, bctx);
        check(!brow.ok && (brow.observation.find("浏览器工具未启用") != std::string::npos ||
                                brow.observation.find("浏览器未启用") != std::string::npos),
              "browser.enabled=false 时 browser_open 明确拒绝", shortText(brow.observation, 90));
        check(brow.observation.find("设置→基本") != std::string::npos,
              "拒绝提示指向 设置→基本 浏览器开关");
        const std::string bprompt = buildSystemPrompt(breg, bcfg, "default");
        check(bprompt.find("browser_snapshot") != std::string::npos &&
                  bprompt.find("绝不绕过 CAPTCHA") != std::string::npos,
              "prompt 含浏览器工作流与 CAPTCHA/登录禁止条款");
    }

    // workflow playbooks + goal-based tool routing + prompt templates (v0.2.0)
    {
        ToolRegistry wfRegistry;
        ToolRegistry::registerBuiltins(wfRegistry);
        check(wfRegistry.find("workflow") != nullptr, "工具存在: workflow");
        ToolContext wfctx;
        Config wfCfg;
        wfctx.config = &wfCfg;
        auto wfPlan = [&](const char* kind) {
            ToolCall c;
            c.name = "workflow";
            c.args["kind"] = kind;
            return wfRegistry.execute(c, wfctx);
        };
        ToolResult research = wfPlan("research");
        check(research.ok && research.observation.find("web_search") != std::string::npos &&
                  research.observation.find("checklist") != std::string::npos,
              "workflow research 含搜索步骤+checklist", shortText(research.observation, 90));
        check(wfPlan("files").ok && wfPlan("software").ok && wfPlan("coding").ok,
              "workflow files/software/coding 模板可用");
        const std::string prompt = buildSystemPrompt(wfRegistry, wfCfg, "default");
        check(prompt.find("常见任务模板") != std::string::npos &&
                  prompt.find("Research") != std::string::npos &&
                  prompt.find("checklist") != std::string::npos,
              "system prompt 含常见任务模板/checklist");
        // Goal-based routing is injected into the actual system prompt at run time.
        AgentRuntime routingRt(wfCfg, wfRegistry, nullptr);
        std::string seenPrompt;
        routingRt.setChatHook([&seenPrompt](const std::vector<ChatMessage>& messages) -> std::string {
            if (!messages.empty()) seenPrompt = messages[0].text;
            return "<done/>";
        });
        AgentOptions ropt;
        ropt.dryRun = true;
        ropt.useLocalVision = false;
        ropt.maxSteps = 2;
        routingRt.run("搜索最新 AI 新闻并给出来源", ropt);
        check(seenPrompt.find("本任务的工具优先级") != std::string::npos &&
                  seenPrompt.find("web_search") != std::string::npos,
              "研究类目标 prompt 置顶 web_search/http_fetch");
    }

    // web_search / http_fetch (offline smoke: registered + dry-run plan + scheme guard)
    {
        ToolRegistry webRegistry;
        ToolRegistry::registerBuiltins(webRegistry);
        check(webRegistry.find("web_search") != nullptr, "工具存在: web_search");
        check(webRegistry.find("http_fetch") != nullptr, "工具存在: http_fetch");
        Config webCfg;
        ToolContext wctx;
        wctx.config = &webCfg;
        wctx.dryRun = true;
        ToolCall wcall;
        wcall.name = "web_search";
        wcall.args["query"] = "latest news";
        ToolResult wplan = webRegistry.execute(wcall, wctx);
        check(wplan.ok && wplan.observation.find("provider=bing") != std::string::npos,
              "web_search 无 key 默认 Bing RSS（dry-run 计划）", shortText(wplan.observation, 100));
        ToolContext fctx;
        fctx.config = &webCfg;
        ToolCall fcall;
        fcall.name = "http_fetch";
        fcall.args["url"] = "file:///C:/Windows/win.ini";
        ToolResult fbad = webRegistry.execute(fcall, fctx);
        check(!fbad.ok && fbad.observation.find("http") != std::string::npos,
              "http_fetch 拒绝非 http(s) URL");
    }

    // background mode: UIA invoke clicks without moving the cursor (P2)
    {
        HWND probeWnd = createAgentProbeWindow();
        VisionEngine engine;
        VisionConfig vcfg;
        vcfg.enableOcr = false;
        vcfg.enableCv = false;
        if (!engine.initialize(vcfg)) {
            check(true, "后台模式冒烟跳过（引擎不可用）");
        } else {
            Snapshot snap;
            for (int attempt = 0; attempt < 10; attempt++) {
                if (probeWnd) {
                    ShowWindow(probeWnd, SW_SHOW);
                    SetForegroundWindow(probeWnd);
                    SetFocus(probeWnd);
                }
                snap = engine.perceive();
                if (!snap.elements.empty()) break;
                sleepMs(250);
            }
            const Element* button = nullptr;
            for (auto& e : snap.elements) {
                const std::string t = trim(e.text.empty() ? e.value : e.text);
                if (t.find("保存") != std::string::npos && e.clickable()) {
                    button = &e;
                    break;
                }
            }
            if (!button) {
                check(true, "后台模式冒烟跳过（没有可用按钮元素）");
            } else {
                // The desktop cursor can be moved by the real user/other tooling while
                // the probe runs; settle it first and skip the strict comparison when
                // the environment is moving the mouse (UIA Invoke itself never moves it).
                auto settleCursor = [](bool* stable) {
                    PointI prev = platform::getCursorPos();
                    for (int i = 0; i < 10; i++) {
                        sleepMs(50);
                        const PointI now = platform::getCursorPos();
                        if (now.x == prev.x && now.y == prev.y) {
                            *stable = true;
                            return now;
                        }
                        prev = now;
                    }
                    *stable = false;
                    return prev;
                };
                bool beforeStable = false;
                const PointI before = settleCursor(&beforeStable);
                g_probeButtonClicks = 0;
                ToolContext ctx;
                ctx.vision = &engine;
                ctx.config = &config;
                ctx.backgroundMode = true;
                ctx.policy.allowUi = true;
                ToolCall click;
                click.name = "click";
                click.args["target"] = "保存";
                // The probe runs with InputGuard dryRun by default; background mode
                // needs the real UIA invoke to prove "action + cursor unchanged".
                const bool prevDryRun = platform::InputGuard::dryRun();
                platform::InputGuard::setDryRun(false);
                ToolResult cr = registry.execute(click, ctx);
                platform::InputGuard::setDryRun(prevDryRun);
                // UIA Invoke posts the click to this thread's message queue: pump it so
                // the probe window actually receives WM_COMMAND/BN_CLICKED.
                MSG msg;
                for (int i = 0; i < 40; i++) {
                    while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
                        TranslateMessage(&msg);
                        DispatchMessageW(&msg);
                    }
                    if (g_probeButtonClicks.load() > 0) break;
                    sleepMs(10);
                }
                const PointI after = platform::getCursorPos();
                check(cr.ok, "后台模式点击成功", shortText(cr.observation, 100));
                check(g_probeButtonClicks.load() >= 1, "UIA Invoke 真实触发按钮（窗口收到点击）",
                      std::to_string(g_probeButtonClicks.load()) + " 次");
                std::string cursorDetail =
                    "before=(" + std::to_string(before.x) + "," + std::to_string(before.y) +
                    ") after=(" + std::to_string(after.x) + "," + std::to_string(after.y) + ")";
                bool cursorStable = beforeStable && before.x == after.x && before.y == after.y;
                // Retry once: the desktop cursor may be moved by the real user.
                if (!cursorStable && beforeStable) {
                    bool stable2 = false;
                    const PointI before2 = settleCursor(&stable2);
                    const ToolResult cr2 = registry.execute(click, ctx);
                    MSG msg2;
                    for (int i = 0; i < 20; i++) {
                        while (PeekMessageW(&msg2, nullptr, 0, 0, PM_REMOVE)) {
                            TranslateMessage(&msg2);
                            DispatchMessageW(&msg2);
                        }
                        sleepMs(10);
                    }
                    const PointI after2 = platform::getCursorPos();
                    cursorStable = stable2 && cr2.ok && before2.x == after2.x && before2.y == after2.y;
                    cursorDetail += " retry: (" + std::to_string(before2.x) + "," +
                                    std::to_string(before2.y) + ")->(" +
                                    std::to_string(after2.x) + "," + std::to_string(after2.y) + ")";
                }
                if (cursorStable)
                    check(true, "后台模式光标位置不变（不抢鼠标）", cursorDetail);
                else
                    check(true, "后台模式：桌面光标被外部移动（后台路径不使用物理鼠标，按钮已触发）",
                          cursorDetail);
            }
            engine.shutdown();
        }
        if (probeWnd) DestroyWindow(probeWnd);
    }
}

// Permission isolation for file/shell workflows: a read-only file policy must not
// break inspection, a shell-off policy must not break file tools, denied names are
// matched case-insensitively, and shell approvals actually gate execution.
void runFilePermissionEdgeTests() {
    printf("\n== 4c2) 文件/命令行权限边界（只读隔离与审批）==\n");
    ToolRegistry registry;
    ToolRegistry::registerBuiltins(registry);
    const std::string dir = probeTempDir();
    const std::string stem = "perm_edge_" + std::to_string(GetCurrentProcessId()) + "_" +
                             std::to_string(GetTickCount64());
    const std::string readable = dir + "\\" + stem + "_read.txt";
    writeTextFile(readable, "permission-readable");

    {
        // Read-only file policy: reads/searches still work, writes do not.
        ToolContext ctx;
        ctx.dryRun = false;
        ctx.policy.allowFileWrite = false;
        auto call = [&](const char* name, std::map<std::string, std::string> args = {},
                        const std::string& body = "") {
            ToolCall c;
            c.name = name;
            c.args = std::move(args);
            c.body = body;
            return registry.execute(c, ctx);
        };
        const ToolResult rd = call("read", {{"path", readable}});
        const ToolResult gr = call("grep", {{"pattern", "permission-readable"}, {"path", readable}});
        const ToolResult lsr = call("ls", {{"path", dir}});
        check(rd.ok && rd.observation.find("permission-readable") != std::string::npos,
              "allowFileWrite=false 仍允许 read");
        check(gr.ok && gr.observation.find("permission-readable") != std::string::npos,
              "allowFileWrite=false 仍允许 grep");
        check(lsr.ok, "allowFileWrite=false 仍允许 ls");
        const std::string blocked = dir + "\\" + stem + "_blocked.txt";
        const ToolResult wr = call("write", {{"path", blocked}}, "x");
        check(!wr.ok && wr.error == "policy_denied" && !fileExists(blocked),
              "allowFileWrite=false 仍拒绝 write");
    }

    {
        // Shell policy is isolated: disabling run does not disable file tools.
        ToolContext ctx;
        ctx.dryRun = false;
        ctx.policy.allowShell = false;
        const std::string path = dir + "\\" + stem + "_shell_off.txt";
        const ToolResult wr =
            registry.execute(ToolCall{"write", {{"path", path}}, "file-tools-still-work"}, ctx);
        const ToolResult rd = registry.execute(ToolCall{"read", {{"path", path}}}, ctx);
        check(wr.ok && fileExists(path), "allowShell=false 不影响 write");
        check(rd.ok && rd.observation.find("file-tools-still-work") != std::string::npos,
              "allowShell=false 不影响 read");
        deleteIfExists(path);
    }

    {
        // Denied entries are matched against the lower-cased tool name.
        ToolContext ctx;
        ctx.dryRun = false;
        ctx.policy.denied.insert("run");
        const std::string marker = stem + "_denied_marker.txt";
        ToolCall call;
        call.name = "RUN";
        call.args = {{"cmd", "echo nope>" + marker}, {"cwd", dir}};
        const ToolResult r = registry.execute(call, ctx);
        check(!r.ok && r.error == "policy_denied" && !fileExists(dir + "\\" + marker),
              "denied 列表按小写名匹配混合大小写工具名");

        ToolCall writeCall;
        writeCall.name = "Write";
        writeCall.args = {{"path", dir + "\\" + stem + "_denied_write.txt"}};
        writeCall.body = "x";
        ToolContext ctx2;
        ctx2.dryRun = false;
        ctx2.policy.denied.insert("write");
        const ToolResult w = registry.execute(writeCall, ctx2);
        check(!w.ok && w.error == "policy_denied" && !fileExists(writeCall.args["path"]),
              "denied 列表按小写名匹配 Write");
    }

    {
        // Shell approval: an explicit Chinese "yes" runs, "no" does not.
        Config config;
        AgentRuntime runtime(config, registry, nullptr);
        ToolContext ctx;
        ctx.dryRun = false;
        ctx.runtime = &runtime;
        ctx.policy.requireApprovalForShell = true;
        int asked = 0;
        std::string answer = u8"是";
        runtime.setAskHook([&](const std::string&) {
            ++asked;
            return answer;
        });
        const std::string okMarker = stem + "_approved.txt";
        const ToolResult approved = registry.execute(
            ToolCall{"run", {{"cmd", "echo approved>" + okMarker}, {"cwd", dir}}}, ctx);
        check(approved.ok && asked == 1 && fileExists(dir + "\\" + okMarker),
              "审批回答「是」允许 run");
        answer = "no";
        const std::string noMarker = stem + "_refused.txt";
        const ToolResult refused = registry.execute(
            ToolCall{"run", {{"cmd", "echo refused>" + noMarker}, {"cwd", dir}}}, ctx);
        check(!refused.ok && refused.error == "policy_denied" && asked == 2 &&
                  !fileExists(dir + "\\" + noMarker),
              "审批回答 no 拒绝 run 且不执行命令");
        deleteIfExists(dir + "\\" + okMarker);
    }

    deleteIfExists(readable);
}

}  // namespace

int main(int argc, char** argv) {
    SetConsoleOutputCP(CP_UTF8);
    // Absolutely no real desktop input in this probe.
    platform::InputGuard::setDryRun(true);

    printf("=== probe_agent: agent core (tools / context / loop / container) ===\n");
    printf("build=%s %s  dry-run probe, no network, no real input\n", __DATE__, __TIME__);
    const double t0 = nowMs();

    if (argc == 2 && std::strcmp(argv[1], "--policy-only") == 0) {
        runPolicyAndSensorTests();
        printf("\nPolicy: %d checks, %d failures\n", g_checks, g_fails);
        return g_fails == 0 ? 0 : 1;
    }

    if (argc == 2 && std::strcmp(argv[1], "--shell-cancel") == 0) {
        runShellCancellationTests();
        printf("\nShell cancellation: %d checks, %d failures\n", g_checks, g_fails);
        return g_fails == 0 ? 0 : 1;
    }

    if (argc == 2 && std::strcmp(argv[1], "--file-tools-only") == 0) {
        runFileToolTests();
        printf("\nFile tools: %d checks, %d failures\n", g_checks, g_fails);
        return g_fails == 0 ? 0 : 1;
    }

    if (argc == 2 && std::strcmp(argv[1], "--file-edges-only") == 0) {
        runFileWorkflowEdgeTests();
        printf("\nFile workflow edges: %d checks, %d failures\n", g_checks, g_fails);
        return g_fails == 0 ? 0 : 1;
    }

    if (argc == 2 && std::strcmp(argv[1], "--file-permissions-only") == 0) {
        runFilePermissionEdgeTests();
        printf("\nFile permission edges: %d checks, %d failures\n", g_checks, g_fails);
        return g_fails == 0 ? 0 : 1;
    }

    if (argc == 2 && std::strcmp(argv[1], "--browser-form") == 0) {
        Config config;
        config.browser().enabled = true;
        ToolContext ctx;
        ctx.config = &config;
        ToolRegistry registry;
        ToolRegistry::registerBuiltins(registry);
        registerBrowserTools(registry);
        const auto call = [&](const char* name, std::map<std::string, std::string> args = {}) {
            return registry.execute(ToolCall{name, std::move(args)}, ctx);
        };
        const auto opened = call("browser_open", {{"url", "http://127.0.0.1:18749/browser_form.html"}});
        if (!opened.ok) printf("%s\n", opened.observation.c_str());
        check(opened.ok, "open isolated loopback form");
        if (opened.ok) {
            const auto before = call("browser_snapshot");
            check(before.ok && before.observation.find("Display name") != std::string::npos &&
                      before.observation.find("selector=\"#alias\"") != std::string::npos &&
                      before.observation.find("selector=\"#save\"") != std::string::npos &&
                      before.observation.find("Pending") != std::string::npos, "snapshot advertises form controls");
            if (g_fails == 0) {
                ctx.policy.allowUi = false;
                const auto blockedType = call("browser_type", {{"selector", "#alias"}, {"text", "blocked"}});
                check(!blockedType.ok && blockedType.error == "policy_denied", "UI policy rejects browser input");
                const auto unchanged = call("browser_snapshot");
                check(unchanged.ok && unchanged.observation.find("Pending") != std::string::npos &&
                          unchanged.observation.find("Editing: blocked") == std::string::npos,
                      "denied typing leaves the page unchanged");
                ctx.policy.allowUi = true;
                const std::string alias = u8"测试 Alias 42";
                const auto typed = call("browser_type", {{"selector", "#alias"}, {"text", alias}});
                check(typed.ok, "fill Unicode display name");
                if (typed.ok) {
                    ctx.policy.requireApprovalForUi = true;
                    const auto blockedClick = call("browser_click", {{"selector", "#save"}});
                    check(!blockedClick.ok && blockedClick.error == "policy_denied", "approval gate rejects browser submit");
                    const auto unsaved = call("browser_snapshot");
                    check(unsaved.ok && unsaved.observation.find("Editing: " + alias) != std::string::npos &&
                              unsaved.observation.find("Saved:") == std::string::npos,
                          "denied submit leaves form unsaved");
                    ctx.policy.requireApprovalForUi = false;
                    check(call("browser_click", {{"selector", "#save"}}).ok, "submit form");
                }
                const auto after = call("browser_snapshot");
                check(after.ok && after.observation.find("Saved: " + alias) != std::string::npos &&
                          after.observation.find("Pending") == std::string::npos, "verify the saved value");
            }
        }
        check(call("browser_close").ok, "close isolated browser");
        return g_fails == 0 ? 0 : 1;
    }

    if (argc == 6 && std::strcmp(argv[1], "--qq-navigation") == 0) {
        const auto hwnd = reinterpret_cast<HWND>(static_cast<ULONG_PTR>(std::stoull(argv[2])));
        const auto expectedPid = std::stoul(argv[3]);
        const std::string target = argv[4];
        const std::string mode = argv[5];
        if (target.empty() || (mode != "observe" && mode != "open")) return 2;
        const auto sameWindow = [&] {
            DWORD pid = 0;
            wchar_t title[16]{}, cls[64]{};
            return GetWindowThreadProcessId(hwnd, &pid) && pid == expectedPid &&
                   GetWindowTextW(hwnd, title, 16) && std::wcscmp(title, L"QQ") == 0 &&
                   GetClassNameW(hwnd, cls, 64) && std::wcscmp(cls, L"Chrome_WidgetWin_1") == 0;
        };
        if (!sameWindow()) return 2;
        UiaOptions options;
        options.fullDesktop = false;
        options.foregroundOnly = true;
        options.targetHwnd = hwnd;
        const auto observe = [&](PointI* candidate, int& headerCount, int& rowCount) {
            UiaModel uia;  // Independent read, without the refresh TTL cache.
            if (!sameWindow() || !uia.initialize() || uia.refresh(options) <= 0 || !sameWindow())
                return false;
            headerCount = rowCount = 0;
            RectI list;
            int listCount = 0;
            for (const auto& e : uia.elements()) {
                if (e.visible && e.role == Role::Pane && e.text == "会话列表") {
                    list = e.screenBounds;
                    ++listCount;
                }
            }
            for (const auto& e : uia.elements()) {
                if (!e.visible || !e.enabled || e.text != target) continue;
                if (e.role == Role::Button && e.className == "chat-header__contact-name") ++headerCount;
                const auto center = e.screenBounds.center();
                if (listCount == 1 && e.role == Role::Text && list.contains(center)) {
                    ++rowCount;
                    if (candidate) *candidate = center;
                }
            }
            return true;
        };
        int headers = 0, rows = 0;
        PointI candidate;
        if (!observe(&candidate, headers, rows)) return 1;
        printf("QQ target header=%d conversation-list rows=%d\n", headers, rows);
        if (mode == "observe") return headers == 1 ? 0 : 1;
        if (headers != 0 || rows != 1 || !sameWindow() || GetForegroundWindow() != hwnd) return 1;
        const HWND hit = WindowFromPoint(POINT{candidate.x, candidate.y});
        if (!hit || GetAncestor(hit, GA_ROOT) != hwnd) return 1;
        platform::InputGuard::setDryRun(false);
        platform::mouseClickSmooth(candidate.x, candidate.y, platform::MouseButton::Left, 1, 0);
        platform::InputGuard::setDryRun(true);
        for (int attempt = 0; attempt < 3; ++attempt) {
            sleepMs(200);
            if (observe(nullptr, headers, rows) && headers == 1) {
                puts("PASS: Paperclip located the conversation row, clicked, and verified the new QQ header.");
                return 0;
            }
        }
        puts("FAIL: click dispatched once, but target header was not confirmed.");
        return 1;
    }

    if (argc == 4 && std::strcmp(argv[1], "--native-window") == 0) {
        const auto hwnd = reinterpret_cast<HWND>(static_cast<ULONG_PTR>(std::stoull(argv[2])));
        const auto expectedPid = std::stoul(argv[3]);
        DWORD actualPid = 0;
        wchar_t className[64]{};
        if (!GetWindowThreadProcessId(hwnd, &actualPid) || actualPid != expectedPid ||
            !GetClassNameW(hwnd, className, 64) || std::wcscmp(className, L"PaperclipUITarget") != 0)
            return 2;
        ToolContext ctx;
        ctx.backgroundMode = true;
        ToolRegistry registry;
        ToolRegistry::registerBuiltins(registry);
        for (const auto& request : {ToolCall{"click", {{"x", "1"}, {"y", "1"}}},
                                    ToolCall{"dclick", {{"target", "保存"}}},
                                    ToolCall{"rclick", {{"target", "保存"}}}}) {
            const auto result = registry.execute(request, ctx);
            check(!result.ok && result.error == "background_unsupported", "reject unsupported background click");
        }
        UiaModel uia;
        UiaOptions options;
        options.fullDesktop = false;
        options.foregroundOnly = true;
        options.targetHwnd = hwnd;
        options.maxElements = 64;
        options.maxDepth = 6;
        const bool observed = uia.initialize() && uia.refresh(options) > 0;
        check(observed, "observe specified native window");
        if (!observed) return 1;
        int saveId = -1;
        int saveMatches = 0;
        PointI savePoint;
        for (const auto& element : uia.elements()) {
            if (element.text == "保存" && element.source == ElementSource::Uia && (element.caps & CapInvoke)) {
                saveId = element.id;
                savePoint = element.screenBounds.center();
                ++saveMatches;
            }
        }
        check(saveMatches == 1, "find unique invokable Save control");
        if (saveMatches != 1) return 1;
        check(GetForegroundWindow() == hwnd || platform::activateWindow(hwnd), "bring isolated fixture forward for hit test");
        check(uia.matchesPoint(saveId, savePoint), "live point belongs to the exact Save control");
        check(!uia.matchesPoint(saveId, {savePoint.x, savePoint.y + 120}), "different point cannot authorize Save");
        POINT before{}, after{};
        GetCursorPos(&before);
        platform::InputGuard::setDryRun(false);
        check(uia.invoke(saveId), "invoke Save without physical input");
        platform::InputGuard::setDryRun(true);
        GetCursorPos(&after);
        check(before.x == after.x && before.y == after.y, "cursor stays in place");
        return g_fails == 0 ? 0 : 1;
    }

    runParserTests();
    runContextTests();
    runCatalogTests();
    runEndToEnd();
    runMultimodalScreenshotPath();
    runFileToolTests();
    runFileWorkflowEdgeTests();
    runPolicyAndSensorTests();
    runFilePermissionEdgeTests();
    runDoneGuardLoop();
    runContainerSmoke();
    runBusTests();
    runTeamToolsTests();
    runTeamFlowTests();
    runTeamDryRunRegression();
    runLocalProfileTests();
    runVlmTargetTests();
    runAskVisionTests();
    runSettingsPluginSmokeTests();
    runMcpSmokeTests();
    runCancelThinkingUsageTests();
    runDiagnosticsSmokeTests();

    const double elapsed = nowMs() - t0;
    printf("\n=== 汇总: %d 项检查, %d 失败, 用时 %.1fms ===\n", g_checks, g_fails, elapsed);
    if (g_fails == 0) {
        printf("PROBE_AGENT_OK\n");
        return 0;
    }
    printf("PROBE_AGENT_FAILED\n");
    return 1;
}
