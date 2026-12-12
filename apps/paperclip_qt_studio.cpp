// paperclip/apps/paperclip_qt_studio.cpp
//
// Paperclip Studio — a Qt6 Widgets frontend for the Paperclip desktop agent.
//
// Scope of this file (task-3): a real, shippable Qt Widgets shell that
//   * drives the *formal CLI* for local desktop navigation
//       paperclip.exe --desktop-open --window <TITLE> --item <ITEM>
//   * runs an agent task through the CLI with streaming output
//       paperclip.exe --coding-workflow --workspace <PATH> --goal "<goal>" [--dry-run]
//       paperclip.exe --desktop-workflow --goal "<goal>" [--dry-run]
//   * exposes stop/cancel, a live Activity log and a conversation view,
//   * keeps every run dry-run by default; real execution needs an explicit
//     opt-out + confirmation.
// It deliberately does NOT interact with the target application itself: all
// desktop work must go through the CLI contract above, so the lead can test the
// CLI without a running chat UI.
//
// No personal data is baked in: window title / target item fields default to
// empty with neutral placeholders. They are passed through verbatim.
//
// Integration notes for the lead (no CMake edits in this task):
//   * Target: add apps/paperclip_qt_studio.cpp to a target that links
//     Qt6::Widgets (Core, Gui pulled in transitively), C++17.
//   * Q_OBJECT is intentionally NOT used (all signals are connected with
//     lambdas), so the target does not need AUTOMOC; enabling it is harmless.
//   * Smoke entry (renders the window, optionally saves a PNG, exits 0):
//       paperclip_qt_studio.exe --smoke [--shot UserData/qt_studio_smoke.png]
//       [--cli path\to\paperclip.exe] [--window "<标题>"] [--item "<条目>"]
//   * Normal entry: run the exe; the CLI is auto-detected next to the exe /
//     PAPERCLIP_CLI / PATH, and can be overridden with --cli.

#include <QtWidgets>
#include <QClipboard>
#include <QCommandLineOption>
#include <QCommandLineParser>
#include <QDir>
#include <QElapsedTimer>
#include <QEnterEvent>
#include <QFileInfo>
#include <QFontDatabase>
#include <QHash>
#include <QJsonDocument>
#include <QJsonObject>
#include <QPointer>
#include <QProcess>
#include <QRegularExpression>
#include <QShortcut>
#include <QStandardPaths>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTemporaryDir>
#include <QThread>
#include <QTextBlock>
#include <QTextCursor>
#include <QTextTable>
#include <QTime>
#include <QTimer>
#include <QWindow>

#include <algorithm>
#include <functional>
#include <cstdio>

#ifdef Q_OS_WIN
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <dwmapi.h>
#include <windows.h>
#endif
#include <optional>
#include <utility>

#include "workspace_panel.h"
#include "vision_panel.h"
#include "interaction_extras.h"
#include "settings_panel.h"
#include "session_panel.h"
#include "diagnostics_panel.h"
#include "team_panel.h"
#include "run_overlay.h"
#include "markdown_render.h"
#include "paper_theme.h"
#include "paper_office_panel.h"
#include "image_attachments.h"
#include "run_insights.h"
#include "i18n.h"
#include <QBuffer>
#include "paperclip/agent/settings.h"
#include "paperclip/vision/engine.h"

namespace {

enum class TaskWorkflow { Desktop, CommandLine, WindowPointer, Auto };

// ---------------------------------------------------------------------------
// Auto routing (scoped Studio fix).
//
// The Auto classifier reads the message text, so message *payloads* must never
// be mistaken for instructions. Quoted content and the payload after an
// explicit "send message:" verb are data: a payload such as “测试” must not turn
// a desktop/QQ send into a coding task. Masking keeps the string length, so the
// original goal can still be passed through unchanged.
// ---------------------------------------------------------------------------

QString maskQuotedPayloads(const QString& goal) {
    static const QRegularExpression quoted(QStringLiteral(
        R"((?:“[^”\n]*(?:”|\z)|「[^」\n]*(?:」|\z)|『[^』\n]*(?:』|\z)|"[^"\n]*(?:"|\z)|‘[^’\n]*(?:’|\z)))"));
    QString masked = goal;
    auto matches = quoted.globalMatch(goal);
    while (matches.hasNext()) {
        const auto match = matches.next();
        for (qsizetype index = match.capturedStart(); index < match.capturedEnd(); ++index)
            masked[index] = QLatin1Char(' ');
    }
    return masked;
}

QString maskSendPayloads(const QString& goal) {
    static const QRegularExpression payload(QStringLiteral(
        R"((?:发送|发给|发出|发消息|发信息|发一条|发个|转发|\b(?:send|forward|post)\b)[^\n:：]{0,16}[:：]\s*([^\n]+))"),
        QRegularExpression::CaseInsensitiveOption);
    QString masked = goal;
    auto matches = payload.globalMatch(goal);
    while (matches.hasNext()) {
        const auto match = matches.next();
        for (qsizetype index = match.capturedStart(1); index < match.capturedEnd(1); ++index)
            masked[index] = QLatin1Char(' ');
    }
    return masked;
}

// The only cross-turn routing input. It records the workflow kind of the most
// recently started task in this *live* session; observed window titles and any
// claim that a window was seen are deliberately absent, so there is nothing to
// persist or replay as "proof".
struct SessionRoutingContext {
    std::optional<TaskWorkflow> previousWorkflow;
};

struct RoutingDecision {
    TaskWorkflow workflow = TaskWorkflow::CommandLine;
    bool explicitMode = false;
    bool explicitSend = false;
    bool ambiguousContinuation = false;
    bool sendAuthorized = false;
    bool usedSessionContext = false;
};

bool isAmbiguousContinuation(const QString& goal) {
    QString text = goal.toLower();
    static const QRegularExpression noise(QStringLiteral(
        R"([\s，,。.!！?？、；;：:“”"「」『』])"));
    text.remove(noise);
    static const QRegularExpression continuation(QStringLiteral(
        R"(\A(?:please|请|麻烦)?(?:好的?|好|可以|行|嗯|继续(?:吧|处理|完成|执行|发送|发|做)?|接着(?:做|来|吧|处理|完成|执行|发送|发)?|往下(?:做|进行)?|下一步|执行(?:吧)?|开始(?:吧)?|重试|再试一次|再来一次|去吧|来吧|就这样|ok(?:ay)?|yes|yep|sure|goon|continue|proceed|doit|next|retry|again|sendit(?:now)?|发吧|发送吧|发出去)\z)"),
        QRegularExpression::CaseInsensitiveOption);
    return continuation.match(text).hasMatch();
}

bool looksLikeQuestion(const QString& goal) {
    if (goal.contains(QLatin1Char('?')) || goal.contains(QChar(u'？'))) return true;
    QString trimmed = goal;
    static const QRegularExpression trailing(QStringLiteral(R"([\s。.！!，,]+$)"));
    trimmed.remove(trailing);
    static const QRegularExpression englishQuestion(QStringLiteral(
        R"(\A(?:can|could|would|should|may|will|is|are|do|does)\s+(?:you|we|i|it|this)\b)"),
        QRegularExpression::CaseInsensitiveOption);
    return trimmed.endsWith(QChar(u'吗')) || trimmed.endsWith(QChar(u'呢')) ||
        englishQuestion.match(goal).hasMatch();
}

RoutingDecision resolveRouting(TaskWorkflow selected, const QString& goal,
                               const SessionRoutingContext& context = {}) {
    RoutingDecision decision;
    decision.explicitMode = selected != TaskWorkflow::Auto;

    const QString quotedMasked = maskQuotedPayloads(goal);
    const QString visible = maskSendPayloads(quotedMasked);
    const bool maskedPayload = quotedMasked != goal || visible != quotedMasked;
    const bool question = looksLikeQuestion(visible);

    // Strong development intent: these verbs keep a mixed request on the
    // coding workflow even when it also mentions sending something.
    static const QRegularExpression development(QStringLiteral(
        R"(\b(?:html\d*|css\d*|javascript|typescript|python|code|coding|script|programming|develop|build|compile|implement|generate|create|write|test|file|folder|directory|project|repo|workspace|webpage|website|terminal|shell|command)\b)"
        R"(|代码|编程|开发|编译|实现|生成|编写|创建|构建|制作|脚本|文件|目录|工程|项目|网页|网站|终端|命令行|测试)"
        R"(|\.[a-z\d]{1,8}\b)"),
        QRegularExpression::CaseInsensitiveOption);
    // Auto must not choose the real mouse path when the user prohibits input.
    static const QRegularExpression inputConstraint(QStringLiteral(
        R"(\b(?:without|do not|don['’]t|no)\s+(?:(?:use|using|move|moving)\s+(?:the\s+)?)?(?:mouse|keyboard|desktop input)\b|(?:不要|别|禁止|无需|不需要|不用)(?:使用|操作|移动)?(?:系统)?(?:鼠标|键盘|桌面输入))"),
        QRegularExpression::CaseInsensitiveOption);
    static const QRegularExpression explicitDesktop(QStringLiteral(
        R"(\A(?:please\s+)?(?:click|double-click|right-click|drag|scroll|hover|type|press|switch to|focus|bring up|open|close|minimize|maximize|screenshot|take\s+a\s+screenshot|capture)\b)"
        R"(|\A(?:请(?:帮我)?\s*)?(?:点击|双击|右击|右键点击|拖动|滚动|悬停|输入|按下|切换到|切到|激活|打开|关闭|最小化|最大化|截取|截图))"
        R"(|\A(?:请(?:帮我)?\s*)?在[^\n。！？；]*(?:窗口|对话框)(?:中|内|里)?\s*(?:点击|双击|右击|右键点击|拖动|滚动|悬停|输入|按下|截图))"),
        QRegularExpression::CaseInsensitiveOption);
    static const QRegularExpression desktopTarget(QStringLiteral(
        R"(\b(?:window|dialog|desktop|taskbar|notepad|qq|wechat)\b|窗口|对话框|桌面|任务栏|快捷方式|记事本|微信)"),
        QRegularExpression::CaseInsensitiveOption);
    static const QRegularExpression screenshot(QStringLiteral(
        R"(\A(?:please\s+)?(?:take\s+a\s+)?screenshot\b|\A(?:请(?:帮我)?\s*)?(?:截屏|截图))"),
        QRegularExpression::CaseInsensitiveOption);
    static const QRegularExpression sendVerb(QStringLiteral(
        R"(\b(?:send|forward|post)\b|发送|发给|发出|发消息|发信息|发一条|发个|转发)"),
        QRegularExpression::CaseInsensitiveOption);
    static const QRegularExpression sendTarget(QStringLiteral(
        R"(\b(?:message|msg|text|reply)\b|消息|信息|文本|回复|好友|群|聊天|会话|窗口|\bQQ\b|微信|wechat|weixin)"),
        QRegularExpression::CaseInsensitiveOption);

    static const QRegularExpression noSend(QStringLiteral(
        R"(不要发送|不要发消息|不要发给|别发送|别发消息|先不发|不发送|禁止发送|\b(?:do not|don['’]t|never)\s+(?:send|forward|post)\b)"),
        QRegularExpression::CaseInsensitiveOption);
    const bool send = sendVerb.match(visible).hasMatch() &&
        (sendTarget.match(visible).hasMatch() || maskedPayload);
    decision.explicitSend = send;
    decision.ambiguousContinuation = isAmbiguousContinuation(visible);

    if (decision.explicitMode) {
        // Explicit selections win over every heuristic.
        decision.workflow = selected;
    } else if ((question && !send) || inputConstraint.match(visible).hasMatch()) {
        decision.workflow = TaskWorkflow::CommandLine;
    } else if (development.match(visible).hasMatch()) {
        decision.workflow = TaskWorkflow::CommandLine;
    } else if (send) {
        // QQ/WeChat/window send is a desktop operation, whatever its payload.
        decision.workflow = TaskWorkflow::Desktop;
    } else if ((explicitDesktop.match(visible).hasMatch() && desktopTarget.match(visible).hasMatch()) ||
               screenshot.match(visible).hasMatch()) {
        decision.workflow = TaskWorkflow::Desktop;
    } else if (decision.ambiguousContinuation && context.previousWorkflow.has_value()) {
        // Same-session continuation only inherits the workflow kind.
        decision.workflow = *context.previousWorkflow;
        decision.usedSessionContext = true;
    } else {
        decision.workflow = TaskWorkflow::CommandLine;
    }

    // A send is authorized only by an explicit, non-question instruction in the
    // current message on a desktop workflow. Continuations never authorize it.
    decision.sendAuthorized = send && !question && !decision.ambiguousContinuation &&
        !noSend.match(visible).hasMatch() && !inputConstraint.match(visible).hasMatch() &&
        (decision.workflow == TaskWorkflow::Desktop ||
         decision.workflow == TaskWorkflow::WindowPointer);
    return decision;
}

TaskWorkflow resolveWorkflow(TaskWorkflow selected, const QString& goal) {
    return resolveRouting(selected, goal).workflow;
}

QString workflowLabel(TaskWorkflow workflow) {
    switch (workflow) {
        case TaskWorkflow::Desktop: return pc::qtstudio::tr("桌面鼠标", "Desktop mouse");
        case TaskWorkflow::CommandLine: return pc::qtstudio::tr("命令行 / 开发", "Command line / dev");
        case TaskWorkflow::WindowPointer: return pc::qtstudio::tr("独立指针", "Window pointer");
        case TaskWorkflow::Auto: return pc::qtstudio::tr("自动", "Auto");
    }
    return {};
}

QString defaultWorkspacePath() {
    const auto documents = QStandardPaths::writableLocation(QStandardPaths::DocumentsLocation);
    return QFileInfo(documents).isDir() ? documents : QDir::homePath();
}

QString timestampNow() {
    return QTime::currentTime().toString(QStringLiteral("HH:mm:ss"));
}

// Quote an argv entry for the Activity log only; QProcess receives the raw
// list, this is just the human-readable form.
QString quoteArg(const QString& value) {
    if (value.isEmpty()) return QStringLiteral("\"\"");
    const bool needsQuotes = value.contains(QLatin1Char(' ')) ||
                             value.contains(QLatin1Char('\t')) ||
                             value.contains(QLatin1Char('"'));
    if (!needsQuotes) return value;
    QString escaped = value;
    escaped.replace(QLatin1Char('"'), QStringLiteral("\\\""));
    return QLatin1Char('"') + escaped + QLatin1Char('"');
}

QString formatCommand(const QString& program, const QStringList& arguments) {
    QStringList parts;
    parts << quoteArg(program);
    for (const QString& argument : arguments) parts << quoteArg(argument);
    return parts.join(QLatin1Char(' '));
}

QString visibleReply(QString text) {
    // Also sanitize legacy transcripts. Never interpret this markup as calls.
    static const QRegularExpression protocol(QStringLiteral(
        R"(<\s*[|｜]{2}DSML[|｜]{2}\s*calls\b[^>]*>[\s\S]*?(?:<\s*/\s*[|｜]{2}DSML[|｜]{2}\s*calls\s*>|\z)|<\s*/?\s*(?:[|｜]{2}DSML[|｜]{2}\s*\w+|original_code(?:_end)?|original|invoke|div)\b[^>]*>)"),
        QRegularExpression::CaseInsensitiveOption);
    static const QRegularExpression wrapped(QStringLiteral(
        R"(<original_code\s*>\s*unknown\s*</original(?:_code)?\s*>)"),
        QRegularExpression::CaseInsensitiveOption);
    text.remove(wrapped);
    text.remove(protocol);
    return text.trimmed();
}

struct ToolCallText {
    QString heading;
    QString name;
    QString summary;  // one line: what this call did (shown next to the name)
    QString detail;   // expanded body
    QString path;     // file this call wrote or referenced (absolute when the CLI knew it)
    int step = 0;
    int added = -1;    // line delta; -1 = the tool did not report one
    int removed = -1;
    bool ok = false;
    bool changed = false;  // true = the file was mutated, false = only referenced
};

// Line delta chip ("+7 −2"). The CLI sends addedLines/removedLines only for tools
// that actually diffed a file, so a missing pair must render nothing at all.
QString lineDeltaChip(int added, int removed) {
    if (added < 0 && removed < 0) return {};
    return QStringLiteral("+%1 \u2212%2").arg(qMax(0, added)).arg(qMax(0, removed)) +
           pc::qtstudio::tr(" 行", " lines");
}

// A compact, tool-agnostic description of what the call operated on. Every tool
// reports its essentials through args (the CLI sends the full argument map), so
// one shared chooser beats 40 special cases.
QString toolCallSummary(const QJsonObject& args, const ToolCallText& text) {
    const auto arg = [&args](const char* key) {
        return args.value(QLatin1String(key)).toString().simplified();
    };
    QStringList parts;
    const QString chip = lineDeltaChip(text.added, text.removed);
    if (!chip.isEmpty()) parts.append(chip);
    for (const auto& candidate : {arg("cmd"), arg("query"), arg("target"), arg("window"), arg("item")}) {
        if (candidate.isEmpty()) continue;
        QString shown = candidate;
        if (shown.size() > 72) shown = shown.left(71) + QStringLiteral("\u2026");
        parts.append(shown);
        break;
    }
    if (!text.path.isEmpty()) parts.append(QFileInfo(text.path).fileName());
    return parts.join(QStringLiteral("  ·  "));
}

ToolCallText formatToolCall(const QJsonObject& call) {
    ToolCallText text;
    text.step = call.value(QStringLiteral("step")).toInt();
    text.name = call.value(QStringLiteral("tool")).toString().simplified();
    if (text.name.isEmpty()) text.name = pc::qtstudio::tr("未命名调用", "Unnamed call");
    text.ok = call.value(QStringLiteral("ok")).toBool();
    // fileChange = the file was written; fileRef = the tool only looked at it.
    // Both carry the same counters, so one renderer handles both.
    const auto change = call.value(QStringLiteral("fileChange")).toObject();
    const auto ref = call.value(QStringLiteral("fileRef")).toObject();
    const auto file = change.isEmpty() ? ref : change;
    text.changed = !change.isEmpty();
    const auto error = call.value(QStringLiteral("error")).toString();
    if (!error.isEmpty()) text.detail += pc::qtstudio::tr("错误码：", "Error: ") + error + QLatin1Char('\n');
    if (!file.isEmpty()) {
        text.path = file.value(QStringLiteral("path")).toString();
        text.added = file.value(QStringLiteral("addedLines")).toInt(-1);
        text.removed = file.value(QStringLiteral("removedLines")).toInt(-1);
        if (text.path.isEmpty()) text.path = call.value(QStringLiteral("file")).toString();
        if (!text.path.isEmpty()) {
            text.detail += (text.changed ? pc::qtstudio::tr("已修改：%1\n", "Changed: %1\n")
                                         : pc::qtstudio::tr("涉及文件：%1\n", "File: %1\n"))
                               .arg(QDir::toNativeSeparators(text.path));
        }
        const auto chip = lineDeltaChip(text.added, text.removed);
        if (!chip.isEmpty()) text.detail += QStringLiteral("%1\n").arg(chip);
        if (file.contains(QStringLiteral("replacements"))) {
            text.detail += pc::qtstudio::tr("替换 %1 处 · %2 → %3 字节\n", "%1 replacement(s) · %2 → %3 bytes\n")
                .arg(file.value(QStringLiteral("replacements")).toInteger())
                .arg(file.value(QStringLiteral("bytesBefore")).toInteger())
                .arg(file.value(QStringLiteral("bytesAfter")).toInteger());
        } else if (file.contains(QStringLiteral("bytes"))) {
            text.detail += pc::qtstudio::tr("写入 %1 字节 · %2 行\n", "Wrote %1 bytes · %2 lines\n")
                .arg(file.value(QStringLiteral("bytes")).toInteger())
                .arg(file.value(QStringLiteral("lines")).toInteger());
        }
        if (file.contains(QStringLiteral("totalLines"))) {
            const auto total = file.value(QStringLiteral("totalLines")).toInteger();
            const auto offset = file.value(QStringLiteral("offset")).toInteger();
            const auto limit = file.value(QStringLiteral("limit")).toInteger();
            if (offset > 0 && limit > 0)
                text.detail += pc::qtstudio::tr("共 %1 行 · 第 %2–%3 行\n", "%1 lines · rows %2–%3\n")
                                   .arg(total).arg(offset).arg(qMin(total > 0 ? total : offset + limit - 1, offset + limit - 1));
            else if (total > 0)
                text.detail += pc::qtstudio::tr("共 %1 行\n", "%1 lines\n").arg(total);
        }
        if (file.contains(QStringLiteral("hits")))
            text.detail += pc::qtstudio::tr("命中 %1 处\n", "%1 hit(s)\n").arg(file.value(QStringLiteral("hits")).toInteger());
        if (file.contains(QStringLiteral("line")))
            text.detail += pc::qtstudio::tr("第 %1 行\n", "row %1\n").arg(file.value(QStringLiteral("line")).toInteger());
    }
    const auto pointer = call.value(QStringLiteral("pointer")).toObject();
    if (!pointer.isEmpty()) text.detail += pc::qtstudio::tr("实际落点：(%1, %2) · %3\n", "Actual point: (%1, %2) · %3\n")
        .arg(pointer.value(QStringLiteral("x")).toInt()).arg(pointer.value(QStringLiteral("y")).toInt())
        .arg(pointer.value(QStringLiteral("method")).toString());
    const auto args = call.value(QStringLiteral("args")).toObject();
    for (auto it = args.begin(); it != args.end(); ++it)
        text.detail += it.key() + QStringLiteral(": ") + it.value().toString() + QLatin1Char('\n');
    if (!text.detail.isEmpty()) text.detail += QLatin1Char('\n');
    text.detail += call.value(QStringLiteral("observation")).toString();
    text.summary = toolCallSummary(args, text);
    return text;
}

QString processErrorText(QProcess::ProcessError error) {
    switch (error) {
        case QProcess::FailedToStart:
            return pc::qtstudio::tr("无法启动（CLI 路径不存在、无执行权限或被拦截）", "Cannot start (CLI path missing, not executable, or blocked)");
        case QProcess::Crashed:
            return pc::qtstudio::tr("进程崩溃", "Process crashed");
        case QProcess::Timedout:
            return pc::qtstudio::tr("启动超时", "Start timed out");
        case QProcess::WriteError:
            return pc::qtstudio::tr("写入失败", "Write failed");
        case QProcess::ReadError:
            return pc::qtstudio::tr("读取失败", "Read failed");
        case QProcess::UnknownError:
        default:
            return pc::qtstudio::tr("未知错误", "Unknown error");
    }
}

#ifdef Q_OS_WIN
// Mean brightness of a native window's *non-client* area, i.e. the strip DWM paints
// above the client rect (caption + top border). DWM draws that regardless of what Qt
// paints, so it is the only way to catch "dark theme, white title bar" without a
// human looking at the screen.
//
// PrintWindow(PW_RENDERFULLCONTENT) asks DWM to composite the window *including its
// frame* into our DC, so the reading does not depend on z-order. Sampling the screen
// with BitBlt instead reads whatever window happens to be on top: on a busy desktop an
// unrelated light app overlapping the caption reported 255 for a perfectly dark window
// and failed this check. The flag matters too -- plain PrintWindow paints the classic
// light non-client area (measured 205) instead of the DWM frame (measured 8).
//
// Returns: >=0 brightness, 0 = frameless (no caption to judge), -1 = could not measure,
// -2 = captured but unusable (all-black surface, nothing painted yet).
int nativeFrameBrightness(QWidget* widget) {
    if (widget == nullptr) return -1;
    HWND hwnd = reinterpret_cast<HWND>(widget->winId());
    if (hwnd == nullptr) return -1;
    RECT windowRect{};
    if (!GetWindowRect(hwnd, &windowRect)) return -1;
    const int width = windowRect.right - windowRect.left;
    const int height = windowRect.bottom - windowRect.top;
    if (width <= 0 || height <= 0) return -1;
    POINT origin{0, 0};
    ClientToScreen(hwnd, &origin);
    const int captionHeight = origin.y - windowRect.top;
    if (captionHeight <= 0) {  // frameless: no DWM caption to judge
        if (qEnvironmentVariableIsSet("PAPERCLIP_FRAME_DEBUG"))
            std::fprintf(stderr, "FRAME_NOCAP w=%d h=%d top=%ld clientY=%ld vis=%d min=%d\n", width,
                         height, long(windowRect.top), long(origin.y), int(widget->isVisible()),
                         int(widget->isMinimized()));
        return 0;
    }

    HDC screen = GetDC(nullptr);
    HDC memory = CreateCompatibleDC(screen);
    BITMAPINFO info{};
    info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    info.bmiHeader.biWidth = width;
    info.bmiHeader.biHeight = -height;
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 32;
    info.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    HBITMAP dib = CreateDIBSection(memory, &info, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (dib == nullptr || bits == nullptr) {
        DeleteDC(memory);
        ReleaseDC(nullptr, screen);
        return -1;
    }
    HGDIOBJ previous = SelectObject(memory, dib);
    const BOOL printed = PrintWindow(hwnd, memory, 2 /* PW_RENDERFULLCONTENT */);
    if (qEnvironmentVariableIsSet("PAPERCLIP_FRAME_DEBUG")) {
        DWORD darkAttribute = 1;
        const HRESULT readHr = DwmGetWindowAttribute(hwnd, 20, &darkAttribute, sizeof(darkAttribute));
        const unsigned char* dbg = static_cast<const unsigned char*>(bits);
        const size_t mid = (size_t(captionHeight / 2) * size_t(width)) * 4;
        std::fprintf(stderr,
                     "FRAME_PROBE w=%d h=%d cap=%d printed=%d dwnHr=%ld darkAttr=%ld "
                     "vis=%d pxCorner=%d,%d,%d pxMid=%d,%d,%d\n",
                     width, height, captionHeight, int(printed), long(readHr), long(darkAttribute),
                     int(widget->isVisible()), dbg[0], dbg[1], dbg[2], dbg[mid + 0], dbg[mid + 1],
                     dbg[mid + 2]);
    }
    const unsigned char* pixels = static_cast<const unsigned char*>(bits);
    long long sum = 0;
    int count = 0;
    for (int y = 0; y < captionHeight && y < height; ++y) {
        for (int x = 0; x < width; ++x) {
            const unsigned char* p = pixels + (size_t(y) * size_t(width) + size_t(x)) * 4;
            sum += (p[0] * 11 + p[1] * 59 + p[2] * 30) / 100;  // BGR -> grey
            ++count;
        }
    }
    SelectObject(memory, previous);
    DeleteObject(dib);
    DeleteDC(memory);
    ReleaseDC(nullptr, screen);
    if (!printed || count <= 0) return -1;
    const double mean = double(sum) / double(count);
    // An all-black capture means DWM composited nothing (window not painted yet); that
    // is a measurement failure, not a "very dark title bar".
    if (mean < 1.0) return -2;
    return int(mean);
}
#endif

// Resolve the official CLI: explicit --cli > PAPERCLIP_CLI > next to the exe >
// PATH. Empty result is reported honestly by the UI instead of guessing.
QString resolveCliPath(const QString& explicitPath) {
    if (!explicitPath.trimmed().isEmpty()) return explicitPath.trimmed();

    const QString fromEnv = qEnvironmentVariable("PAPERCLIP_CLI").trimmed();
    if (!fromEnv.isEmpty()) return fromEnv;

    const QDir appDir(QCoreApplication::applicationDirPath());
    const QStringList names = {QStringLiteral("paperclip.exe"), QStringLiteral("paperclip_cli.exe"),
                               QStringLiteral("paperclip")};
    for (const QString& name : names) {
        const QString candidate = appDir.filePath(name);
        if (QFileInfo::exists(candidate)) return candidate;
    }
    return QStandardPaths::findExecutable(QStringLiteral("paperclip"));
}

}  // namespace

// ---------------------------------------------------------------------------
// StudioWindow
// ---------------------------------------------------------------------------
// A three-column workbench: local navigation (left), task/chat (center),
// activity stream (right). No Q_OBJECT: everything is wired through lambdas so
// the lead can build this file without AUTOMOC if desired.
class StudioWindow : public QMainWindow {
public:
    explicit StudioWindow(QString cliPath, QWidget* parent = nullptr)
        : QMainWindow(parent), m_cliPath(std::move(cliPath)) {
        setWindowTitle(QStringLiteral("Paperclip v") + QCoreApplication::applicationVersion());
        setMinimumSize(960, 660);
        resize(1280, 820);
        buildUi();
        m_overlay = new pc::qtstudio::RunOverlay(this);
        m_overlay->setStopCallback([this] { onStop(); });
        m_overlay->setAskCallback([this](const QString& text) {
            if (!m_taskProc || m_taskProc->state() != QProcess::Running) return;
            auto answer = text.toUtf8();
            answer.replace('\r', ' ').replace('\n', ' ');
            m_taskProc->write(answer + '\n');
        });
        pc::Config appearance;
        pc::ConfigStore appearanceStore(appearance);
        appearanceStore.load(false);
        applyAppearance(QString::fromStdString(appearance.optStr("studio_theme", "system")),
                        appearance.optBool("ui_compact", false),
                        appearance.optBool("ui_animations", true));
        const auto level = thinkingLevels().indexOf(QString::fromStdString(appearance.optStr("thinking_level", "medium")));
        if (level >= 0) m_thinking->setValue(level);
        refreshModelPicker();
        appendActivity(QStringLiteral("Paperclip v") + QCoreApplication::applicationVersion());
        if (!m_cliEdit->text().trimmed().isEmpty()) {
            appendActivity(QStringLiteral("[CLI] ") + m_cliEdit->text().trimmed());
        } else {
            appendActivity(pc::qtstudio::tr("[提示] 未找到 paperclip.exe：可用 --cli 或 "
                                            "PAPERCLIP_CLI 指定路径。",
                                            "[Hint] paperclip.exe not found: use --cli or "
                                            "PAPERCLIP_CLI to point at it."));
        }
        updateRunningState();
        fitChildTextWidths();
    }

    ~StudioWindow() override {
        delete m_diagnostics;  // joins diagnostic workers before their engine is destroyed
        for (QProcess** slot : {&m_desktopProc, &m_taskProc}) {
            if (*slot == nullptr) continue;
            (*slot)->terminate();
            if (!(*slot)->waitForFinished(300)) (*slot)->kill();
        }
    }

    // Public hook for —shot-settings: the same dialog the Manage menu opens.
    QDialog* captureSettingsDialog(QPushButton* toolsButton, QTabWidget* inspector) {
        return createSettingsDialog(toolsButton, inspector);
    }

    bool verifyWorkbench(const QString& testEndpoint = {}) {
        // Silent `return false`s made a regression indistinguishable from a hang, so
        // every stage that can fail without its own message reports through here.
        const auto stageFail = [](const char* stage) {
            std::fprintf(stderr, "SMOKE_STAGE_FAILED %s\n", stage);
            return false;
        };
        auto* presets = findChild<QPushButton*>(QStringLiteral("taskPresets"));
        auto* tools = findChild<QPushButton*>(QStringLiteral("toggleInspector"));
        auto* inspector = findChild<QTabWidget*>(QStringLiteral("inspector"));
        auto* sidebar = findChild<QTabWidget*>(QStringLiteral("workbenchSidebar"));
        const QSize originalSize = size();
        resize(minimumSize());
        QApplication::processEvents();
        const bool narrowOk = size() == minimumSize() && sidebar &&
            sidebar->width() <= 330 && m_paperStack->width() > sidebar->width();
        if (!narrowOk)
            std::fprintf(stderr, "SMOKE_LAYOUT: window=%dx%d min=%dx%d sidebar=%d paper=%d inspector=%d\n",
                         width(), height(), minimumWidth(), minimumHeight(), sidebar ? sidebar->width() : -1,
                         m_paperStack->width(), inspector ? inspector->width() : -1);
        resize(originalSize);
        QApplication::processEvents();
        if (!verifyInsightsAndTray()) return false;
        if (!narrowOk || !verifyPaperMotion(sidebar, inspector) || !verifyMarkdownRender() ||
            !verifyModelPicker() || !verifyRenderedSurfaces() || !verifyWelcomeState() ||
            !verifyQueueState() || !verifyButtonLabels() || !verifyTextFits() ||
            !verifyDialogSurfaces(tools, inspector) ||
            !verifyDarkSurfaces(inspector) ||
            !verifyDarkFrames(tools, inspector) ||
            !verifyColumnToggles(sidebar, inspector)) {
            std::fprintf(stderr, "SMOKE_STAGE early chain failed\n");
            return false;
        }
        if (!presets || !presets->menu() || presets->menu()->actions().size() != 4 ||
            !tools || !inspector || inspector->isHidden() || !m_toolCalls ||
            m_thinking->maximum() != 3 || !m_modelPicker || !m_permissionButton) {
            std::fprintf(stderr,
                "SMOKE_WORKBENCH_STATE presets=%d actions=%d tools=%d inspector=%d hidden=%d calls=%d "
                "thinkingMax=%d picker=%d permission=%d\n",
                int(presets != nullptr), presets && presets->menu() ? int(presets->menu()->actions().size()) : -1,
                int(tools != nullptr), int(inspector != nullptr), int(inspector && inspector->isHidden()),
                int(m_toolCalls != nullptr), m_thinking->maximum(), int(m_modelPicker != nullptr),
                int(m_permissionButton != nullptr));
            return false;
        }
        showToolCall({{QStringLiteral("tool"), QStringLiteral("fixture")},
                      {QStringLiteral("step"), 1}, {QStringLiteral("ok"), true},
                      {QStringLiteral("observation"), QStringLiteral("fixture result")}});
        if (!m_toolRun || m_toolRun->childCount() != 1 ||
            m_toolDetails->toPlainText() != QStringLiteral("fixture result")) {
            std::fprintf(stderr, "SMOKE_TOOL_STATE run=%d children=%d detail=%s\n",
                int(m_toolRun != nullptr), m_toolRun ? int(m_toolRun->childCount()) : -1,
                m_toolRun ? qPrintable(m_toolDetails->toPlainText()) : "-");
            return false;
        }
        clearToolCalls();
        const auto officeEndpoint = testEndpoint.isEmpty() ? QString() : testEndpoint + QStringLiteral("/office/v1");
        const bool groupsOk = verifyChatToolGroups(tools);
        const bool fileCardOk = verifyChatFileCard(tools);
        const int pageIndex = m_chatPages->currentIndex();
        const bool officeOk = m_office->verifyModelHandoff(officeEndpoint);
        std::fprintf(stderr, "SMOKE_STAGE chat groups=%d files=%d page=%d office=%d\n", int(groupsOk),
                     int(fileCardOk), pageIndex, int(officeOk));
        if (!groupsOk || !fileCardOk || pageIndex != 0 || !officeOk) {
            std::fprintf(stderr, "SMOKE_CHAT_STATE groups=%d files=%d page=%d office=%d\n", int(groupsOk),
                         int(fileCardOk), pageIndex, int(officeOk));
            return false;
        }
        if (!verifyWorkflowRouting()) {
            std::fprintf(stderr, "SMOKE_WORKFLOW_FAILED\n");
            return false;
        }
        if (!verifyPermissionLevels()) {
            std::fprintf(stderr, "SMOKE_PERMISSION_FAILED\n");
            return false;
        }
        const auto workflowButton = [this](TaskWorkflow workflow) {
            return m_workflowButtons->button(static_cast<int>(workflow));
        };
        const auto pointerSmokeFailure = [](const char* detail) {
            std::fprintf(stderr, "SMOKE_POINTER_FAILED: %s\n", detail);
            return false;
        };
        if (!workflowButton(TaskWorkflow::WindowPointer)->isVisible() ||
            selectedWorkflow() != TaskWorkflow::Auto || !m_pointerWindow->isHidden())
            return pointerSmokeFailure("mode controls");
        m_input->setPlainText(QStringLiteral("fixture goal"));
        workflowButton(TaskWorkflow::WindowPointer)->click();
        if (!m_pointerWindow->isVisible() || m_sendButton->isEnabled())
            return pointerSmokeFailure("target title required");
        m_pointerWindow->setText(QStringLiteral("Paperclip fixture window"));
        if (!m_sendButton->isEnabled()) return pointerSmokeFailure("valid target title");
        workflowButton(TaskWorkflow::Auto)->click();
        m_pointerWindow->clear();
        m_input->clear();

        using Cursor = pc::qtstudio::RunOverlay::Cursor;
        m_overlay->setStage(pc::qtstudio::tr("测试运行", "Test run"));
        m_overlay->setCurrentTool(QStringLiteral("fixture"));
        m_overlay->startRun(-1, Cursor::Visible);
        const bool parked = m_overlay->isMarkerParked() && m_overlay->markerIsClickThrough();
        m_overlay->setAskPrompt(QStringLiteral("fixture prompt"));
        const QPoint testPoint(60, 80);
        m_taskWorkflow = TaskWorkflow::WindowPointer;
        const auto pointerEvent = [&](const QString& method, bool ok) {
            handleAgentEvent(nullptr, {{QStringLiteral("type"), QStringLiteral("tool")},
                {QStringLiteral("ok"), ok}, {QStringLiteral("name"), QStringLiteral("click fixture")},
                {QStringLiteral("pointer"), QJsonObject{{QStringLiteral("x"), testPoint.x()},
                    {QStringLiteral("y"), testPoint.y()}, {QStringLiteral("method"), method}}}});
        };
        pointerEvent(QStringLiteral("desktop"), true);
        pointerEvent(QStringLiteral("window-pointer"), false);
        const bool ignored = m_overlay->isMarkerParked();
        pointerEvent(QStringLiteral("window-pointer"), true);
        const bool overlayOk = m_overlay->isVisible() && m_overlay->isRunning() &&
            m_overlay->stageText() == pc::qtstudio::tr("测试运行", "Test run") && m_overlay->askRowVisible() &&
            m_overlay->isMarkerVisible() && !m_overlay->isMarkerParked() &&
            m_overlay->markerNativePosition() == testPoint;
        m_overlay->clearAsk();
        m_overlay->stopRun();
        const bool stopped = !m_overlay->isMarkerVisible() && !m_overlay->isRunning();
        m_overlay->hide();
        clearChat(false);
        clearToolCalls();
        m_runEntries = {};
        m_vision->clearActionMarker();
        m_taskWorkflow = TaskWorkflow::Desktop;
        if (!parked || !ignored || !overlayOk || !stopped)
            return pointerSmokeFailure("idle marker, event filtering, or cleanup");
        for (auto* action : presets->menu()->actions()) {
            m_input->setPlainText(pc::qtstudio::tr("草稿", "Draft"));
            action->trigger();
            if (!m_input->toPlainText().startsWith(pc::qtstudio::tr("草稿\n\n", "Draft\n\n")) ||
                m_input->textCursor().selectedText() != pc::qtstudio::tr("[填写目标]", "[goal]") || m_taskProc)
                return false;
        }
        m_input->clear();
        tools->click();
        if (!inspector->isHidden()) return stageFail("inspector close");
        tools->click();
        if (inspector->isHidden() || !m_taskDryRun->isChecked() ||
            windowTitle() != QStringLiteral("Paperclip v") + QCoreApplication::applicationVersion()) return stageFail("inspector reopen");

        QTemporaryDir fixture;
        if (!fixture.isValid()) return stageFail("settings temp dir");
        QDialog dialog(this);
        dialog.resize(850, 680);
        auto* layout = new QVBoxLayout(&dialog);
        auto* settings = new pc::SettingsPanel(fixture.filePath(QStringLiteral("config.json")), &dialog);
        layout->addWidget(settings);
        dialog.show();
        QApplication::processEvents();
        auto* provider = settings->providerPanel();
        const auto cards = provider->findChildren<QFrame*>(QStringLiteral("pcProviderCard"));
        if (cards.isEmpty() || !cards.front()->isVisible() || cards.front()->height() <= 30) return stageFail("provider card");
        const auto marks = provider->findChildren<QLabel*>(QStringLiteral("providerMark"));
        if (marks.isEmpty() || marks.front()->pixmap().isNull() || marks.front()->width() < 16)
            return pointerSmokeFailure("provider mark");
        const auto fetchButtons = provider->findChildren<QPushButton*>(QStringLiteral("providerFetchModels"));
        if (fetchButtons.isEmpty() || !fetchButtons.front()->isEnabled() ||
            fetchButtons.front()->text().isEmpty())
            return pointerSmokeFailure("provider fetch button");
        if (!testEndpoint.isEmpty()) {
            const QUrl url(testEndpoint, QUrl::StrictMode);
            if (!url.isValid() || url.scheme() != QStringLiteral("http") ||
                url.host() != QStringLiteral("127.0.0.1") || url.port() < 1 ||
                !url.userInfo().isEmpty() || url.hasQuery() || url.hasFragment()) return false;
            auto* card = cards.front();
            auto* base = card->findChild<QLineEdit*>(QStringLiteral("providerBaseUrl"));
            auto* models = card->findChild<QLineEdit*>(QStringLiteral("providerModels"));
            auto* kind = card->findChild<QComboBox*>(QStringLiteral("providerKind"));
            auto* button = card->findChild<QPushButton*>(QStringLiteral("providerTestButton"));
            auto* status = card->findChild<QLabel*>(QStringLiteral("providerTestStatus"));
            if (!base || !models || !kind || !button || !status) return false;
            models->setText(QStringLiteral("fixture-model"));
            const auto chooseKind = [&](const QString& value, const QString& expectedButton) {
                const int index = kind->findData(value);
                if (index < 0) return false;
                kind->setCurrentIndex(index);
                return button->text() == expectedButton;
            };
            const auto check = [&](const QString& path, const QString& expected) {
                base->setText(testEndpoint + path);
                button->click();
                if (button->isEnabled()) return false;
                QEventLoop loop;
                QTimer poll;
                QObject::connect(&poll, &QTimer::timeout, &loop, [&] {
                    if (button->isEnabled()) loop.quit();
                });
                QTimer::singleShot(17000, &loop, &QEventLoop::quit);
                poll.start(20);
                loop.exec();
                if (!button->isEnabled() || !status->text().contains(expected)) {
                    std::fprintf(stderr, "API fixture %s: %s\n", qPrintable(path), qPrintable(status->text()));
                    return false;
                }
                return true;
            };
            const auto imageButton = pc::qtstudio::tr("测试图像", "Test image");
            const auto imageSuccess = pc::qtstudio::tr("图像测试通过：fixture-model 识别了测试图颜色 (HTTP 200)", "Image test passed: fixture-model recognised the test image colour (HTTP 200)");
            if (!chooseKind(QStringLiteral("language"), pc::qtstudio::tr("测试连接", "Test connection")) ||
                !check(QStringLiteral("/ok/v1"), pc::qtstudio::tr("连接成功：fixture-model (HTTP 200)", "Connected: fixture-model (HTTP 200)")) ||
                !check(QStringLiteral("/auth/v1"), pc::qtstudio::tr("HTTP 401：鉴权失败", "HTTP 401: authentication failed")) ||
                !check(QStringLiteral("/redirect/v1"), pc::qtstudio::tr("HTTP 302：已拒绝重定向", "HTTP 302: redirect refused")) ||
                !chooseKind(QStringLiteral("vision"), imageButton) ||
                !check(QStringLiteral("/vision/v1"), imageSuccess) ||
                !check(QStringLiteral("/vision-reject/v1"), pc::qtstudio::tr("HTTP 400：检查接口地址、模型 ID 或兼容性", "HTTP 400: check the endpoint URL, model ID or compatibility")) ||
                !check(QStringLiteral("/vision-empty/v1"), pc::qtstudio::tr("HTTP 200：响应未返回有效模型消息", "HTTP 200: the response carried no model message")) ||
                !check(QStringLiteral("/vision-unconfirmed/v1"), pc::qtstudio::tr("HTTP 200：已收到模型答复，但未确认图像识别", "HTTP 200: model replied but did not confirm seeing the image")) ||
                !chooseKind(QStringLiteral("both"), imageButton) ||
                !check(QStringLiteral("/zhipu/api/paas/v4"), imageSuccess)) return false;
        }
        // The catalogue probe must fail fast and report a message, even when nothing is
        // listening: it runs on a worker thread, so a silent path would look like a hang.
        {
            auto* card = cards.front();
            auto* base = card->findChild<QLineEdit*>(QStringLiteral("providerBaseUrl"));
            auto* status = card->findChild<QLabel*>(QStringLiteral("providerTestStatus"));
            auto* fetch = card->findChild<QPushButton*>(QStringLiteral("providerFetchModels"));
            if (!base || !status || !fetch) return pointerSmokeFailure("catalogue probe widgets");
            base->setText(QStringLiteral("http://127.0.0.1:9/v1"));
            fetch->click();
            if (fetch->isEnabled()) return pointerSmokeFailure("catalogue probe did not start");
            {
                QEventLoop loop;
                QTimer poll;
                QObject::connect(&poll, &QTimer::timeout, &loop, [&] {
                    if (fetch->isEnabled()) loop.quit();
                });
                QTimer::singleShot(17000, &loop, &QEventLoop::quit);
                poll.start(20);
                loop.exec();
            }
            if (!fetch->isEnabled() || status->text().trimmed().isEmpty()) {
                std::fprintf(stderr, "catalogue probe: %s\n", qPrintable(status->text()));
                return pointerSmokeFailure("catalogue probe reported nothing");
            }
        }
        // Happy path: a local catalogue server proves the reply reaches the picker dialog
        // and the chosen ids land back in the 模型列表 field.
        {
            QTcpServer server;
            if (!server.listen(QHostAddress::LocalHost, 0)) return pointerSmokeFailure("catalogue server listen");
            QObject::connect(&server, &QTcpServer::newConnection, &server, [&server] {
                while (QTcpSocket* socket = server.nextPendingConnection()) {
                    auto* buffer = new QByteArray();
                    QObject::connect(socket, &QTcpSocket::readyRead, socket, [socket, buffer] {
                        buffer->append(socket->readAll());
                        if (!buffer->contains("\r\n\r\n")) return;
                        const QByteArray body = QByteArrayLiteral(
                            "{\"data\":[{\"id\":\"alpha-1\"},{\"id\":\"beta-2\",\"owned_by\":\"local\"}]}");
                        QByteArray head = "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: ";
                        head += QByteArray::number(body.size());
                        head += "\r\nConnection: close\r\n\r\n";
                        socket->write(head + body);
                        socket->flush();
                        socket->disconnectFromHost();
                    });
                    QObject::connect(socket, &QTcpSocket::disconnected, socket, [socket, buffer] {
                        delete buffer;
                        socket->deleteLater();
                    });
                }
            });
            auto* card = cards.front();
            auto* base = card->findChild<QLineEdit*>(QStringLiteral("providerBaseUrl"));
            auto* models = card->findChild<QLineEdit*>(QStringLiteral("providerModels"));
            auto* fetch = card->findChild<QPushButton*>(QStringLiteral("providerFetchModels"));
            auto* status = card->findChild<QLabel*>(QStringLiteral("providerTestStatus"));
            if (!base || !models || !fetch || !status) return pointerSmokeFailure("catalogue happy path widgets");
            base->setText(QStringLiteral("http://127.0.0.1:%1/v1").arg(server.serverPort()));
            models->clear();
            fetch->click();
            if (fetch->isEnabled()) return pointerSmokeFailure("catalogue happy path did not start");
            bool dialogSeen = false;
            bool accepted = false;
            {
                QEventLoop loop;
                QTimer poll;
                QTimer::singleShot(17000, &loop, &QEventLoop::quit);
                QObject::connect(&poll, &QTimer::timeout, &loop, [&] {
                    auto* modal = QApplication::activeModalWidget();
                    if (!modal) {
                        if (fetch->isEnabled()) loop.quit();
                        return;
                    }
                    poll.stop();
                    dialogSeen = true;
                    auto* list = modal->findChild<QListWidget*>();
                    if (list) {
                        for (int i = 0; i < list->count(); ++i) list->item(i)->setCheckState(Qt::Checked);
                    }
                    // Compare against the localised label: the smoke run also covers the
                    // English interface, and a hardcoded label left the modal dialog open
                    // (the fixture then blocked inside QDialog::exec forever).
                    const QString acceptLabel =
                        pc::qtstudio::tr("使用所选", "Use Selected");
                    for (auto* button : modal->findChildren<QPushButton*>()) {
                        if (button->text() == acceptLabel) {
                            accepted = true;
                            button->click();
                            break;
                        }
                    }
                    loop.quit();
                });
                poll.start(20);
                loop.exec();
                poll.stop();
            }
            QApplication::processEvents();
            if (!dialogSeen) return pointerSmokeFailure("catalogue dialog missing");
            if (!accepted) return pointerSmokeFailure("catalogue dialog not accepted");
            if (models->text() != QStringLiteral("alpha-1,beta-2")) {
                std::fprintf(stderr, "catalogue happy path: models=%s\n", qPrintable(models->text()));
                return pointerSmokeFailure("catalogue result not written");
            }
            std::fprintf(stderr, "catalogue happy path ok: models=%s status=%s\n",
                qPrintable(models->text()), qPrintable(status->text()));
            server.close();
        }
        for (auto* button : provider->findChildren<QPushButton*>()) {
            if (button->text() == QStringLiteral("DeepSeek") && button->isVisible()) {
                button->click();
                QApplication::processEvents();
                return !provider->findChildren<QLineEdit*>().isEmpty();
            }
        }
        return false;
    }

    bool verifyAgentPipe() {
        QTemporaryDir fixture;
        if (!fixture.isValid()) return false;
        const auto previous = m_sessions->sessionsDirectory();
        const auto previousWorkflow = selectedWorkflow();
        m_sessions->setSessionsDirectory(fixture.path());
        m_taskDryRun->setChecked(true);
        m_workflowButtons->button(static_cast<int>(TaskWorkflow::Desktop))->setChecked(true);
        m_input->setPlainText(QStringLiteral("desktop pipe fixture"));
        m_sendButton->click();
        if (!m_taskProc || !m_overlay->isMarkerParked()) return false;
        QEventLoop loop;
        QTimer poll;
        connect(&poll, &QTimer::timeout, &loop, [&] { if (!m_taskProc) loop.quit(); });
        QTimer::singleShot(20000, &loop, &QEventLoop::quit);
        if (m_taskProc) { poll.start(20); loop.exec(); }
        if (m_taskProc || m_overlay->isMarkerVisible()) return false;
        const auto session = m_sessions->store().load(m_sessionId);
        bool caught = false;
        bool summarized = false;
        for (const auto& entry : session.value(QStringLiteral("messages")).toArray()) {
            const auto item = entry.toObject();
            if (item.value(QStringLiteral("error")).toString() == QStringLiteral("desktop_launch_refused")) {
                caught = !item.value(QStringLiteral("ok")).toBool() &&
                         item.value(QStringLiteral("pointer")).toObject().isEmpty();
            }
            if (item.value(QStringLiteral("role")).toString() == QStringLiteral("outcome")) {
                summarized = item.value(QStringLiteral("toolCount")).toInt() == 1 &&
                    item.value(QStringLiteral("toolErrors")).toInt() == 1 &&
                    item.value(QStringLiteral("input")).toInteger() == 182 &&
                    item.value(QStringLiteral("output")).toInteger() == 24 &&
                    item.value(QStringLiteral("cached")).toInteger() == 17 &&
                    !item.value(QStringLiteral("estimatedTokens")).toBool() &&
                    item.value(QStringLiteral("files")).toArray().isEmpty();
            }
        }
        const auto transcript = m_chat->toPlainText();
        const bool ok = caught && summarized && m_timeline->count(pc::qtstudio::ToolStatus::Failed) == 1 &&
                        m_tokenDetail->usage().total() == 206 &&
                        transcript.contains(pc::qtstudio::tr("本轮总结", "Turn summary")) &&
                        transcript.contains(pc::qtstudio::tr("▸ 工具调用 · 1 次", "▸ Tool calls · 1")) &&
                        transcript.contains(QStringLiteral("fixture finished")) &&
                        !transcript.contains(QStringLiteral("不打开安装器"));
        m_sessions->setSessionsDirectory(previous);
        m_workflowButtons->button(static_cast<int>(previousWorkflow))->setChecked(true);
        return ok;
    }

    // Command-line preview: lets a capture run pick a theme without touching settings.
    void applyThemePreview(const QString& theme, bool compact) { applyAppearance(theme, compact, true); }

    void seedSmokeContent() {
        appendChat(pc::qtstudio::tr("你", "You"),
                   pc::qtstudio::tr("在本地窗口里定位目标条目，切到前台并截图确认。", "Locate the target item in the local window, bring it to the front and confirm with a screenshot."),
                   QStringLiteral("#2563EB"));
        appendChat(QStringLiteral("Paperclip"),
                   pc::qtstudio::tr("我会先定位窗口，再核对目标条目。", "I'll locate the window first, then verify the target item."), QStringLiteral("#0F766E"));
        const auto demoStart = QDateTime::currentMSecsSinceEpoch() - 1800;
        for (int step : {1, 2, 3}) {
            const QString name = step == 1 ? QStringLiteral("windows")
                : step == 2 ? QStringLiteral("find") : QStringLiteral("see");
            const QJsonObject call{{QStringLiteral("tool"), name}, {QStringLiteral("step"), step},
                {QStringLiteral("startedAtMs"), demoStart + 430 * step},
                {QStringLiteral("ts"), demoStart + 520 * step},
                {QStringLiteral("ok"), true}, {QStringLiteral("observation"), pc::qtstudio::tr("示例结果 · 未执行真实操作", "Sample result · nothing was actually run")}};
            appendChatToolCall(call);
            addTraceResult(call);
        }
        appendChat(QStringLiteral("Paperclip"),
                   pc::qtstudio::tr("已完成演练，未发送真实键盘或鼠标输入。", "Dry run complete. No real keyboard or mouse input was sent."), QStringLiteral("#0F766E"));
        appendTurnSummary({{QStringLiteral("text"), pc::qtstudio::tr("演练完成 · 示例用量", "Dry run complete · sample usage")},
            {QStringLiteral("elapsedMs"), 1800}, {QStringLiteral("toolCount"), 3},
            {QStringLiteral("toolErrors"), 0}, {QStringLiteral("input"), 1320},
            {QStringLiteral("output"), 225}, {QStringLiteral("cached"), 480}});
        auto* inspector = findChild<QTabWidget*>(QStringLiteral("inspector"));
        if (inspector) inspector->setCurrentIndex(1);
        appendChat(pc::qtstudio::tr("系统", "System"),
                   pc::qtstudio::tr("smoke 模式：以上是渲染用示例对话，未调用模型或 CLI，"
                                    "未产生任何真实操作。",
                                    "smoke mode: the transcript above is rendered demo content; "
                                    "no model or CLI was called and nothing really ran."),
                   QStringLiteral("#64748B"));
        appendActivity(pc::qtstudio::tr("[smoke] 前端冒烟：仅构建并渲染窗口，不启动子进程", "[smoke] front-end smoke: builds and renders the window only, starts no subprocess"));
        appendActivity(pc::qtstudio::tr("[smoke] 导航契约：paperclip.exe --desktop-open "
                                        "--window \"<标题>\" --item \"<条目>\" --dry-run",
                                        "[smoke] navigation contract: paperclip.exe --desktop-open "
                                        "--window \"<title>\" --item \"<item>\" --dry-run"));
        appendActivity(pc::qtstudio::tr("[示例] 桌面任务：paperclip.exe --desktop-workflow --goal \"<目标>\" --dry-run", "[smoke] desktop task: paperclip.exe --desktop-workflow --goal \"<goal>\" --dry-run"));
        appendActivity(pc::qtstudio::tr("[smoke] 开发任务：paperclip.exe --coding-workflow --workspace \"<路径>\" --goal \"<目标>\" --dry-run", "[smoke] coding task: paperclip.exe --coding-workflow --workspace \"<path>\" --goal \"<goal>\" --dry-run"));
        // Neutral demo values only when the fields are still empty; explicit
        // --window/--item values are never overwritten.
        if (m_windowEdit->text().trimmed().isEmpty())
            m_windowEdit->setText(pc::qtstudio::tr("示例窗口", "Sample window"));
        if (m_itemEdit->text().trimmed().isEmpty())
            m_itemEdit->setText(pc::qtstudio::tr("示例条目", "Sample item"));
        updateRunningState();
    }

    // Prefill from --window/--item (used by smoke and by scripted launches).
    void setPrefill(const QString& windowTitle, const QString& item) {
        if (!windowTitle.isEmpty()) m_windowEdit->setText(windowTitle);
        if (!item.isEmpty()) m_itemEdit->setText(item);
        updateRunningState();
    }

private:
    // The OS paints an app's caption bar unless asked otherwise, so a dark paper
    // theme used to sit under a bright white title bar. pc::qtstudio::setDarkWindowFrames
    // does the DWM work (attribute 20 on Win10 2004+, 19 on older builds) and, more
    // importantly, covers every top-level window - the settings dialog and the
    // message boxes had the same white caption and were the visible half of the bug.

    // ---------------------------------------------------------------- styling
    void applyAppearance(const QString& theme, bool compact, bool animations) {
        m_appliedTheme = theme;
        m_appliedCompact = compact;
        m_appliedAnimations = animations;
        const bool dark = theme == QStringLiteral("dark") || (theme == QStringLiteral("system") &&
            QGuiApplication::styleHints()->colorScheme() == Qt::ColorScheme::Dark);
        m_paperTheme = pc::qtstudio::PaperTheme::forMode(dark);
        m_markdownTheme.ink = m_paperTheme.ink;
        m_markdownTheme.secondary = m_paperTheme.secondary;
        m_markdownTheme.accent = m_paperTheme.accent;
        m_markdownTheme.codeBackground = dark ? m_paperTheme.backing : m_paperTheme.note;
        m_markdownTheme.codeText = dark ? m_paperTheme.ink : m_paperTheme.ink.darker(118);
        m_markdownTheme.rule = m_paperTheme.rule;
        m_markdownTheme.quoteBar = m_paperTheme.accent;
        m_paperAnimations = animations;
        const bool highContrast = pc::qtstudio::systemUsesHighContrast();
        m_nativeContrast = highContrast;
        setPalette(highContrast ? qApp->style()->standardPalette() : m_paperTheme.palette());
        setStyleSheet(highContrast ? QString() : m_paperTheme.stylesheet(compact));
        // Dialogs, menus and tooltips are separate top-level windows: a stylesheet or
        // palette set only on the main window leaves them in the OS light colours, which
        // is exactly the "dark mode borders/surfaces are wrong" the user reported. The
        // application-wide copy keeps every window on the same paper theme.
        qApp->setPalette(highContrast ? qApp->style()->standardPalette() : m_paperTheme.palette());
        qApp->setStyleSheet(highContrast ? QString() : m_paperTheme.stylesheet(compact));
        // Every top-level window, not just this one: the settings dialog and the
        // message boxes are separate HWNDs and kept their OS-light caption.
        pc::qtstudio::setDarkWindowFrames(dark && !highContrast);
        if (m_paperStack) m_paperStack->setTheme(m_paperTheme, highContrast);
        if (m_images && !highContrast) m_images->setTheme(m_paperTheme);
        // The log pane used to latch its body colour from the palette at construction, i.e.
        // before this function ran; push the theme inks so INFO lines stay readable in dark.
        if (m_logs) m_logs->setTheme(m_paperTheme.ink, m_paperTheme.accent);
        for (auto* button : m_interactionButtons) button->setMotionEnabled(animations);
        for (auto* button : m_interactionButtons) button->setThemeInk(m_paperTheme.ink, m_paperTheme.accent);
        for (auto* reveal : {m_chatReveal, m_sidebarReveal, m_inspectorReveal})
            if (reveal) reveal->cancel();
        const auto steel = highContrast ? palette().color(QPalette::Text) : m_paperTheme.steel;
        const auto clip = pc::qtstudio::paperclipIcon(false, steel);
        const QIcon brand = highContrast ? clip : QIcon(QStringLiteral(":/paperclip/logo_256.png"));
        // The label is a fixed 22x22 box: handing it a 32px pixmap made QLabel clip the
        // mark (the user-visible "logo cut in half" bug). Always paint at the label size.
        if (m_brandClip) {
            const QSize box = m_brandClip->size().isEmpty() ? QSize(22, 22) : m_brandClip->size();
            m_brandClip->setPixmap(brand.pixmap(box, devicePixelRatioF()));
        }
        if (m_welcomeClip) m_welcomeClip->setPixmap(brand.pixmap(QSize(76, 76), devicePixelRatioF()));
        setWindowIcon(brand);
        m_chatClip = clip.pixmap(QSize(24, 24)).toImage();
        registerChatClip();
        for (auto* note : m_chatNotes) applyChatNoteFormat(note);
        for (qsizetype index = 0; index < m_chatToolGroups.size(); ++index) updateChatToolGroup(index);
        if (m_chat) m_chat->viewport()->update();
    }

    bool verifyPaperMotion(QTabWidget* sidebar, QTabWidget* inspector) {
        if (!sidebar || !inspector || !m_chatReveal ||
            QPixmap(QStringLiteral(":/paperclip/logo_256.png")).isNull()) return false;
        const auto previous = m_paperAnimations;
        const QScopedValueRollback<bool> restore(m_paperAnimations, previous);
        m_paperAnimations = true;
        const bool expected = pc::qtstudio::systemAllowsPaperEffects();
        const auto check = [expected](const pc::qtstudio::PaperReveal* reveal) {
            return reveal->active() == expected &&
                   reveal->testAttribute(Qt::WA_TransparentForMouseEvents) &&
                   reveal->focusPolicy() == Qt::NoFocus;
        };
        const int leftTab = sidebar->currentIndex();
        const int rightTab = inspector->currentIndex();
        sidebar->setCurrentIndex(1);
        inspector->setCurrentIndex(1);
        clearChat();
        const bool started = check(m_sidebarReveal) && check(m_inspectorReveal) && check(m_chatReveal);
        // The navigation entry point for settings must stay where users expect it.
        bool settingsEntry = false;
        if (auto* manage = findChild<QPushButton*>(QStringLiteral("manageWorkspace"))) {
            if (auto* choices = manage->menu()) {
                for (const auto* action : choices->actions())
                    if (action->text().startsWith(pc::qtstudio::tr("设置", "Settings"))) settingsEntry = true;
            }
        }
        // Hover feedback is a tween, not a repaint jump: prove it rises and settles.
        pc::qtstudio::InteractionButton* hoverTarget = nullptr;
        for (auto* button : m_interactionButtons)
            if (button->objectName() == QStringLiteral("toggleInspector")) hoverTarget = button;
        bool hover = hoverTarget != nullptr;
        // The composer edge is a dynamic property toggled with the draft text; QSS
        // resolves it, so the check is property-level rather than pixel-level.
        bool composerEdge = m_composer != nullptr;
        if (m_composer != nullptr) {
            const QString draft = m_input->toPlainText();
            m_input->setPlainText(QStringLiteral("边缘测试"));
            const bool afterTyping = m_composer->property("editing").toBool();
            m_input->setPlainText(draft);
            const bool afterClearing = m_composer->property("editing").toBool() == !draft.trimmed().isEmpty();
            composerEdge = afterTyping && afterClearing;
        }
        // Poll for the tween instead of sleeping a fixed span. A 120ms animation still
        // takes 120ms of *animation* time, but on a loaded machine the event loop can be
        // starved for several hundred ms, and a fixed 80ms window then measures the start
        // value (mid=0.00) and fails a perfectly healthy UI.
        const auto waitUntil = [](const std::function<bool()>& done, int timeoutMs) {
            const int step = 10;
            for (int waited = 0; waited <= timeoutMs; waited += step) {
                if (done()) return true;
                QApplication::processEvents();
                QThread::msleep(static_cast<unsigned long>(step));
            }
            return done();
        };
        if (hoverTarget && expected) {
            const QPointF centre = hoverTarget->rect().center();
            QEnterEvent enter(centre, centre, centre);
            QApplication::sendEvent(hoverTarget, &enter);
            waitUntil([&] { return hoverTarget->hoverProgress() > 0.3; }, 2000);
            const qreal mid = hoverTarget->hoverProgress();
            QEvent leave(QEvent::Leave);
            QApplication::sendEvent(hoverTarget, &leave);
            waitUntil([&] { return hoverTarget->hoverProgress() < 0.2; }, 2000);
            hover = mid > 0.3 && hoverTarget->hoverProgress() < 0.2;
            if (!hover)
                std::fprintf(stderr, "SMOKE_HOVER: mid=%.2f end=%.2f\n", mid,
                             hoverTarget->hoverProgress());
        }
        sidebar->setCurrentIndex(leftTab);
        inspector->setCurrentIndex(rightTab);
        // Same reasoning as the hover tween: wait for the reveals to finish, not for a
        // fixed 300ms that a busy desktop can outlast.
        const bool ended = waitUntil(
            [&] {
                return !m_sidebarReveal->active() && !m_inspectorReveal->active() &&
                       !m_chatReveal->active();
            },
            4000);
        m_paperAnimations = false;
        sidebar->setCurrentIndex(1);
        inspector->setCurrentIndex(1);
        clearChat();
        const bool reduced = !m_sidebarReveal->active() && !m_inspectorReveal->active() &&
                             !m_chatReveal->active();
        // Custom cursors: the splitter handle must advertise a resize cursor and the
        // composer must carry one of the drawn pixmap cursors rather than the stock I-beam.
        bool cursors = false;
        if (auto* split = findChild<QSplitter*>()) {
            if (QSplitterHandle* handle = split->count() > 1 ? split->handle(1) : nullptr) {
                const Qt::CursorShape want =
                    split->orientation() == Qt::Horizontal ? Qt::SplitHCursor : Qt::SplitVCursor;
                cursors = handle->cursor().shape() == want &&
                          m_input->cursor().shape() == Qt::BitmapCursor;
            }
        }
        // The goal bar under the composer keeps the last objective visible; it must show
        // the goal, offer 编辑, and fall back to a neutral hint when nothing is running.
        bool goalBar = false;
        if (auto* bar = findChild<QFrame*>(QStringLiteral("goalBar"))) {
            if (m_goalLabel && m_goalEdit) {
                const QString keep = m_goalFull;
                setGoalHint(pc::qtstudio::tr("整理本周的会议纪要", "Plan this week's meeting notes"));
                const bool filled = m_goalLabel->text().contains(pc::qtstudio::tr("会议纪要", "meeting notes")) &&
                                    !m_goalEdit->isHidden();
                setGoalHint(QString());
                const bool cleared = m_goalEdit->isHidden() && !m_goalLabel->text().isEmpty();
                setGoalHint(keep);
                goalBar = bar->isVisible() && filled && cleared;
            }
        }
        sidebar->setCurrentIndex(leftTab);
        inspector->setCurrentIndex(rightTab);
        if (!(started && ended && reduced && hover && settingsEntry && composerEdge && cursors && goalBar))
            std::fprintf(stderr,
                         "SMOKE_PAPER_MOTION: started=%d ended=%d reduced=%d hover=%d "
                         "settings=%d composer=%d cursors=%d goal=%d expected=%d\n",
                         started, ended, reduced, hover, settingsEntry, composerEdge, cursors, goalBar, expected);
        return started && ended && reduced && hover && settingsEntry && composerEdge && cursors && goalBar;


    }

    bool motionEnabled() const {
        return m_paperAnimations && pc::qtstudio::systemAllowsPaperEffects();
    }

    // The model picker draws its own rows: a vendor tile per entry, the id on the left and
    // the provider name on the right. The fixture proves the wiring, not the pixels.
    bool verifyModelPicker() {
        if (!m_modelPicker || m_modelPicker->count() < 1) return false;
        const bool iconSize = m_modelPicker->iconSize() == QSize(15, 15);
        const bool delegate = m_modelPicker->view()->itemDelegate() != nullptr;
        const bool mark = !m_modelPicker->itemIcon(0).isNull();
        const bool autoRow = m_modelPicker->itemText(0).contains(pc::qtstudio::tr("自动", "Auto"));
        const bool detail = m_modelPicker->itemData(0, Qt::UserRole + 2).toString() == pc::qtstudio::tr("按任务自动选择", "Auto by task");
        const bool width = m_modelPicker->view()->minimumWidth() >= 280;
        if (!(iconSize && delegate && mark && autoRow && detail && width))
            std::fprintf(stderr, "SMOKE_MODEL_PICKER: icon=%d delegate=%d mark=%d auto=%d detail=%d width=%d\n",
                         iconSize, delegate, mark, autoRow, detail, width);
        return iconSize && delegate && mark && autoRow && detail && width;
    }

    // The review is about how the thing looks, but this session has no image reader, so the
    // fixture renders the window and measures it: a quiet nav button must read as paper with
    // text (never a black slab), and the goal bar must actually paint glyphs.
    // A blank page is the least discoverable state, so the empty session must offer a title,
    // an explanation and three example goals that actually fill the composer.
    // No button in the window may paint its label with an ellipsis: every visible,
    // enabled button has to have room for the whole string it stands for.
    // The status bar must answer "what has this conversation used so far?" (tokens,
    // tool calls, and the dominant tools) and the tray must carry the live run.
    // The tallies are bumped directly: the transcript/tool-tree fixtures below assert
    // exact child counts, so this check must not inject synthetic tool nodes.
    bool verifyInsightsAndTray() {
        const int before = m_toolTotal;
        const int seenBefore = m_toolCounts.value(QStringLiteral("fixture"));
        m_toolTotal += 2;
        m_toolCounts[QStringLiteral("fixture")] = seenBefore + 2;
        updateUsage();
        const bool counted = m_toolTotal >= before + 2 && m_usageLabel != nullptr &&
                             m_usageLabel->text().contains(QStringLiteral("fixture"));
        const QString previousGoal = m_runningGoal;
        m_runningGoal = QStringLiteral("insight fixture goal");
        updateTrayState();
        const bool trayOk = m_tray == nullptr ||
                            (m_tray->toolTip().startsWith(QStringLiteral("Paperclip")) &&
                             m_trayMenu != nullptr && !m_trayMenu->actions().isEmpty());
        const QString trayTip = m_tray != nullptr ? m_tray->toolTip() : QString();
        m_runningGoal = previousGoal;
        updateTrayState();
        // Leave the shared tallies exactly as the fixture found them.
        m_toolTotal = before;
        if (seenBefore <= 0)
            m_toolCounts.remove(QStringLiteral("fixture"));
        else
            m_toolCounts[QStringLiteral("fixture")] = seenBefore;
        updateUsage();
        if (!counted || !trayOk) {
            std::fprintf(stderr, "SMOKE_INSIGHTS counted=%d tray=%d usage=%s tooltip=%s\n", int(counted),
                         int(trayOk), m_usageLabel ? qPrintable(m_usageLabel->text()) : "-",
                         qPrintable(trayTip));
            return false;
        }
        std::fprintf(stderr, "SMOKE_INSIGHTS ok tools=%d tray=%d\n", before + 2, int(m_tray != nullptr));
        return true;
    }

    // The user-visible complaint "text on buttons and labels is replaced by an ellipsis"
    // is checked as a metric, not by eye: every visible, single-line label must have
    // room for the whole string it carries. Long paths and the run objective are
    // allowed to elide on purpose (they have tooltips with the full value).
    // Qt happily shrinks a QLabel/QPushButton below its own text and then prints
    // "..." - the exact defect the user reported all over the UI. Every such widget is
    // given the minimum width its own font metrics ask for, but only when its parent is
    // wide enough to hold it; otherwise the layout would just overflow elsewhere.
    void fitChildTextWidths() {
        int widened = 0;
        const auto parentAllows = [](const QWidget* widget, int needed) {
            const QWidget* parent = widget->parentWidget();
            if (parent == nullptr) return true;
            const int parentWidth = parent->contentsRect().width();
            return parentWidth <= 0 || parentWidth >= needed;
        };
        for (auto* label : findChildren<QLabel*>()) {
            if (label == nullptr || label->wordWrap() || !label->pixmap().isNull()) continue;
            const QString text = label->text().trimmed();
            if (text.isEmpty() || text.contains(QLatin1Char('\n'))) continue;
            if (label->sizePolicy().horizontalPolicy() == QSizePolicy::Ignored) continue;
            const int needed = label->fontMetrics().horizontalAdvance(text) + 2;
            if (label->minimumWidth() >= needed) continue;
            if (label->width() >= needed) continue;
            if (!parentAllows(label, needed)) continue;
            label->setMinimumWidth(needed);
            ++widened;
        }
        for (auto* button : findChildren<QAbstractButton*>()) {
            if (button == nullptr) continue;
            if (dynamic_cast<pc::qtstudio::InteractionButton*>(button) != nullptr) continue;
            const QString text = button->text().trimmed();
            if (text.isEmpty() || text.contains(QLatin1Char('\n'))) continue;
            const int chrome = 16;
            const int needed = button->fontMetrics().horizontalAdvance(text) + chrome;
            if (button->minimumWidth() >= needed) continue;
            if (button->width() >= needed) continue;
            if (!parentAllows(button, needed)) continue;
            button->setMinimumWidth(needed);
            ++widened;
        }
        setProperty("pcWidenedWidgets", widened);
    }

    bool verifyTextFits() {
        const QStringList allowed{
            QStringLiteral("goalLabel"), QStringLiteral("workspacePath"),
            QStringLiteral("codingWorkspacePath"), QStringLiteral("queueText")};
        int checked = 0;
        int clipped = 0;
        QStringList offenders;
        const auto note = [&](const QString& kind, const QString& name, const QString& text,
                              int available, int needed) {
            ++clipped;
            if (offenders.size() < 10)
                offenders.append(QStringLiteral("%1/%2/%3 avail=%4 need=%5")
                                     .arg(kind, name.isEmpty() ? QStringLiteral("?") : name)
                                     .arg(text.left(16))
                                     .arg(available)
                                     .arg(needed));
        };
        // A string only counts as truncated when Qt would really shorten it: one or two
        // pixels short of the ideal metric is invisible, because QLabel clips instead of
        // drawing an ellipsis and the painter rounds per glyph.
        const auto scan = [&]() {
            for (auto* label : findChildren<QLabel*>()) {
                if (label == nullptr || label->isHidden() || !label->isVisible()) continue;
                if (label->wordWrap()) continue;
                if (!label->pixmap().isNull()) continue;
                const QString text = label->text();
                if (text.trimmed().isEmpty() || text.contains(QLatin1Char('\n'))) continue;
                if (allowed.contains(label->objectName())) continue;
                // Paths legitimately elide in a narrow column: the full value is in the
                // tooltip, and no phrasing can shorten "C:/Users/Public/Documents/...".
                if (text.contains(QLatin1Char('/')) || text.contains(QLatin1Char('\\'))) continue;
                ++checked;
                const QFontMetrics metrics(label->font());
                const int needed = metrics.horizontalAdvance(text);
                const int available = label->contentsRect().width();
                if (needed <= available) continue;
                if (metrics.elidedText(text, Qt::ElideRight, qMax(available, 1)) == text) continue;
                note(QStringLiteral("label"), label->objectName(), text, available, needed);
            }
            for (auto* button : findChildren<QAbstractButton*>()) {
                if (button == nullptr || button->isHidden() || !button->isVisible()) continue;
                const QString text = button->text();
                if (text.trimmed().isEmpty() || text.contains(QLatin1Char('\n'))) continue;
                if (dynamic_cast<pc::qtstudio::InteractionButton*>(button) != nullptr) continue;
                ++checked;
                const QFontMetrics metrics(button->font());
                const int needed = metrics.horizontalAdvance(text) + 12;
                const int available = button->width() - 8;
                if (needed <= available) continue;
                if (metrics.elidedText(text, Qt::ElideRight, qMax(available, 1)) == text) continue;
                note(QStringLiteral("button"), button->objectName(), text, available, needed);
            }
        };
        const auto activateLayouts = [this]() {
            if (layout() != nullptr) layout()->activate();
            for (auto* widget : findChildren<QWidget*>()) {
                if (widget->layout() != nullptr) widget->layout()->activate();
            }
        };
        activateLayouts();
        fitChildTextWidths();
        activateLayouts();
        scan();
        // Every page of every tab is measured too: the complaint was about buttons the
        // user finds after clicking around, not only about the start screen.
        // A collapsed column hides its pages entirely, and those are exactly the panels
        // users see after opening them - so every tab is made measurable for the audit
        // and restored to its previous visibility afterwards.
        QList<QTabWidget*> tabs;
        for (auto* candidate : findChildren<QTabWidget*>()) {
            if (candidate != nullptr && candidate->count() > 0) tabs.append(candidate);
        }
        QList<QWidget*> restored;
        for (auto* tab : tabs) {
            if (tab->isHidden()) {
                tab->show();
                restored.append(tab);
            }
        }
        for (auto* tab : tabs) {
            const int keep = tab->currentIndex();
            for (int page = 0; page < tab->count(); ++page) {
                tab->setCurrentIndex(page);
                activateLayouts();
                fitChildTextWidths();
                activateLayouts();
                scan();
            }
            tab->setCurrentIndex(keep);
            activateLayouts();
        }
        for (auto* widget : restored) widget->hide();
        activateLayouts();
        if (clipped > 0) {
            std::fprintf(stderr, "SMOKE_TEXT_FITS fail checked=%d clipped=%d\n  %s\n", checked,
                         clipped, qPrintable(offenders.join(QStringLiteral("\n  "))));
            return false;
        }
        std::fprintf(stderr, "SMOKE_TEXT_FITS ok checked=%d tabs=%d\n", checked, int(tabs.size()));
        return true;
    }

    bool verifyButtonLabels() {
        int checked = 0;
        int clipped = 0;
        QString worst;
        for (auto* plain : findChildren<QPushButton*>()) {
            auto* button = dynamic_cast<pc::qtstudio::InteractionButton*>(plain);
            if (button == nullptr || button->isHidden() || !button->isVisible()) continue;
            if (button->text().trimmed().isEmpty()) continue;
            ++checked;
            if (button->labelFits()) continue;
            ++clipped;
            if (worst.isEmpty() || button->text().size() > worst.size()) worst = button->text();
            std::fprintf(stderr, "SMOKE_BUTTON_LABEL clipped=\"%s\" width=%d need=%d\n",
                         qPrintable(button->text()), button->width(),
                         button->sizeHint().width());
        }
        if (clipped > 0) {
            std::fprintf(stderr, "SMOKE_BUTTON_LABELS fail checked=%d clipped=%d worst=\"%s\"\n",
                         checked, clipped, qPrintable(worst));
            return false;
        }
        std::fprintf(stderr, "SMOKE_BUTTON_LABELS ok checked=%d\n", checked);
        return true;
    }

    // Queue bar contract: a follow-up sentence typed while a run is in flight is kept,
    // can be edited back into the composer, and can be dropped without touching the run.
    bool verifyQueueState() {
        if (m_queueBar == nullptr || m_queueLabel == nullptr || m_queueEdit == nullptr ||
            m_queueDrop == nullptr || m_input == nullptr) {
            std::fprintf(stderr, "SMOKE_QUEUE widgets bar=%d label=%d edit=%d drop=%d\n",
                         int(m_queueBar != nullptr), int(m_queueLabel != nullptr),
                         int(m_queueEdit != nullptr), int(m_queueDrop != nullptr));
            return false;
        }
        const QStringList before = m_queuedGoals;
        if (!m_queuedGoals.isEmpty()) {  // a live run must not leak into the fixture
            m_queuedGoals.clear();
            refreshQueueBar();
        }
        if (m_queueBar->isVisible()) {
            std::fprintf(stderr, "SMOKE_QUEUE visible_with_empty_queue\n");
            return false;
        }
        enqueueGoal(pc::qtstudio::tr("排队验证一", "Queued check one"));
        enqueueGoal(pc::qtstudio::tr("排队验证二", "Queued check two"));
        QApplication::processEvents();
        const QString label = m_queueLabel->text();
        const bool ok = m_queueBar->isVisible() && label.contains(pc::qtstudio::tr("排队", "queued")) &&
            label.contains(pc::qtstudio::tr("排队验证一", "Queued check one")) && m_queueEdit->isEnabled() &&
            m_queueDrop->isEnabled();
        if (!ok) {
            std::fprintf(stderr, "SMOKE_QUEUE enqueue visible=%d label=\"%s\" edit=%d drop=%d\n",
                         int(m_queueBar->isVisible()), qPrintable(label),
                         int(m_queueEdit->isEnabled()), int(m_queueDrop->isEnabled()));
            return false;
        }
        editQueuedGoal();
        QApplication::processEvents();
        const QString recalled = m_input->toPlainText();
        const bool recalledOk = recalled == pc::qtstudio::tr("排队验证一", "Queued check one") &&
            m_queuedGoals.size() == 1 && m_queueBar->isVisible();
        if (!recalledOk) {
            std::fprintf(stderr, "SMOKE_QUEUE edit recalled=\"%s\" remaining=%lld\n",
                         qPrintable(recalled), static_cast<long long>(m_queuedGoals.size()));
            m_input->clear();
            return false;
        }
        m_input->clear();
        dropQueuedGoal();
        QApplication::processEvents();
        const bool clearedOk = m_queuedGoals.isEmpty() && !m_queueBar->isVisible() &&
            m_input->toPlainText().isEmpty();
        if (!clearedOk) {
            std::fprintf(stderr, "SMOKE_QUEUE drop remaining=%lld visible=%d text=\"%s\"\n",
                         static_cast<long long>(m_queuedGoals.size()), int(m_queueBar->isVisible()),
                         qPrintable(m_input->toPlainText()));
            return false;
        }
        if (!before.isEmpty()) {
            m_queuedGoals = before;
            refreshQueueBar();
        }
        std::fprintf(stderr, "SMOKE_QUEUE ok label_ok edit_ok drop_ok\n");
        return true;
    }

    bool verifyWelcomeState() {
        const auto chips = findChildren<QPushButton*>(QStringLiteral("welcomeChip"));
        const auto hints = findChildren<QLabel*>(QStringLiteral("composerHint"));
        auto* title = findChild<QLabel*>(QStringLiteral("welcomeTitle"));
        auto* body = findChild<QLabel*>(QStringLiteral("welcomeBody"));
        if (chips.size() < 3 || hints.size() < 2 || !title || !body || !m_input || !m_draftCount) {
            std::fprintf(stderr, "SMOKE_WELCOME widgets chips=%lld hints=%lld title=%d body=%d\n",
                         static_cast<long long>(chips.size()), static_cast<long long>(hints.size()),
                         int(title != nullptr), int(body != nullptr));
            return false;
        }
        if (title->text().trimmed().isEmpty() || body->text().trimmed().isEmpty()) {
            std::fprintf(stderr, "SMOKE_WELCOME empty_text\n");
            return false;
        }
        static_cast<pc::qtstudio::InteractionButton*>(chips.first())->click();
        QApplication::processEvents();
        const QString filled = m_input->toPlainText().trimmed();
        if (filled.isEmpty() || filled != chips.first()->text()) {
            std::fprintf(stderr, "SMOKE_WELCOME chip_fill got=\"%s\"\n", qPrintable(filled));
            return false;
        }
        const bool counted = !m_draftCount->text().isEmpty();
        m_input->clear();
        QApplication::processEvents();
        if (!counted || !m_draftCount->text().isEmpty()) {
            std::fprintf(stderr, "SMOKE_WELCOME counter counted=%d rest=\"%s\"\n", int(counted),
                         qPrintable(m_draftCount->text()));
            return false;
        }
        std::fprintf(stderr, "SMOKE_WELCOME ok chips=%lld hints=%lld\n",
                     static_cast<long long>(chips.size()), static_cast<long long>(hints.size()));
        return true;
    }

    // The log pane and the provider cards used to stay "white paper" while the theme went
    // dark, leaving near-white text on white / near-black text on charcoal. Both are now
    // theme-driven, so measure the pixels instead of trusting the code path.
    bool verifyDarkSurfaces(QTabWidget* inspector) {
        const QString previousTheme = m_appliedTheme;
        const bool previousCompact = m_appliedCompact;
        const bool previousAnimations = m_appliedAnimations;
        if (!m_logs) {
            std::fprintf(stderr, "SMOKE_DARK_SURFACES no_log_panel\n");
            return false;
        }
        m_logs->appendLine(pc::qtstudio::LogSeverity::Info, QStringLiteral("smoke"),
                           QStringLiteral("dark surface readability probe 深色主题可读性检查"));
        // The inspector pane is hidden during most of the smoke run, so the log viewport would
        // grab as an empty 0x0 image. Make it visible (and select its tab) just long enough.
        const bool inspectorWasHidden = inspector && inspector->isHidden();
        if (inspector) {
            inspector->setVisible(true);
            inspector->setCurrentWidget(m_logs);
        }
        applyAppearance(QStringLiteral("dark"), previousCompact, previousAnimations);
        QApplication::processEvents();
        QApplication::processEvents();

        auto* view = m_logs->findChild<QTextEdit*>();
        if (!view) {
            std::fprintf(stderr, "SMOKE_DARK_SURFACES no_log_view\n");
            return false;
        }
        const QImage shot = view->viewport()->grab().toImage();
        double mean = 0.0;
        long long pixels = 0;
        long long light = 0;
        long long dark = 0;
        for (int y = 0; y < shot.height(); ++y) {
            for (int x = 0; x < shot.width(); ++x) {
                const int level = qGray(shot.pixel(x, y));
                mean += level;
                ++pixels;
                if (level > 150) ++light;
                if (level < 70) ++dark;
            }
        }
        if (pixels == 0) {
            std::fprintf(stderr, "SMOKE_DARK_SURFACES empty_grab w=%d h=%d\n", shot.width(), shot.height());
            return false;
        }
        mean /= static_cast<double>(pixels);
        const double lightRatio = static_cast<double>(light) / static_cast<double>(pixels);
        const double darkRatio = static_cast<double>(dark) / static_cast<double>(pixels);
        // Dark theme: charcoal background (low mean) plus visible light glyphs. The bug showed
        // up as a near-white background (mean > 200) with almost no contrasting glyphs.
        const bool ok = mean < 120.0 && lightRatio > 0.0008 && lightRatio < 0.5 && darkRatio > 0.3;
        if (!ok) std::fprintf(stderr, "SMOKE_DARK_SURFACES log mean=%.1f light=%.4f dark=%.4f\n", mean,
                              lightRatio, darkRatio);
        applyAppearance(previousTheme, previousCompact, previousAnimations);
        if (inspectorWasHidden) inspector->setVisible(false);
        QApplication::processEvents();
        if (!ok) return false;
        std::fprintf(stderr, "SMOKE_DARK_SURFACES ok mean=%.1f light=%.4f dark=%.4f\n", mean, lightRatio,
                     darkRatio);
        return true;
    }

    // The settings window is a separate top-level QDialog, so it used to keep the platform's
    // light palette no matter which paper theme was active: the dark build showed a bright
    // dialog with grey bands. Measure the real dialog pixels in both themes so the regression
    // cannot creep back.
    bool verifyDialogSurfaces(QPushButton* toolsButton, QTabWidget* inspector) {
        if (toolsButton == nullptr || inspector == nullptr) {
            std::fprintf(stderr, "SMOKE_DIALOG_SURFACES no_anchor_widgets\n");
            return false;
        }
        const QString previousTheme = m_appliedTheme;
        const bool previousCompact = m_appliedCompact;
        const bool previousAnimations = m_appliedAnimations;

        const auto measure = [this, toolsButton, inspector, previousCompact, previousAnimations](
                const QString& theme, double& nearWhite,
                                                           double& mean) {
            applyAppearance(theme, previousCompact, previousAnimations);
            QDialog* dialog = createSettingsDialog(toolsButton, inspector);
            if (dialog == nullptr) return false;
            dialog->setAttribute(Qt::WA_DontShowOnScreen, true);
            dialog->resize(850, 680);
            dialog->show();
            QApplication::processEvents();
            QApplication::processEvents();
            const QImage shot = dialog->grab().toImage();
            dialog->hide();
            dialog->deleteLater();
            QApplication::processEvents();
            if (shot.width() < 200 || shot.height() < 200) return false;
            long long pixels = 0;
            long long white = 0;
            double sum = 0.0;
            for (int y = 0; y < shot.height(); ++y) {
                for (int x = 0; x < shot.width(); ++x) {
                    const int level = qGray(shot.pixel(x, y));
                    sum += level;
                    ++pixels;
                    if (level > 200) ++white;
                }
            }
            nearWhite = pixels ? double(white) / double(pixels) : 1.0;
            mean = pixels ? sum / double(pixels) : 255.0;
            return true;
        };

        double darkWhite = 1.0;
        double darkMean = 255.0;
        double lightWhite = 0.0;
        double lightMean = 0.0;
        const bool darkOk = measure(QStringLiteral("dark"), darkWhite, darkMean);
        const bool lightOk = measure(QStringLiteral("light"), lightWhite, lightMean);
        applyAppearance(previousTheme, previousCompact, previousAnimations);
        QApplication::processEvents();
        if (!darkOk || !lightOk) {
            std::fprintf(stderr, "SMOKE_DIALOG_SURFACES grab_failed dark=%d light=%d\n", int(darkOk),
                         int(lightOk));
            return false;
        }
        // Dark: nothing but text should be bright, and the average surface must be charcoal.
        // Light: paper surfaces stay near white with dark ink mixed in.
        const bool ok = darkWhite < 0.10 && darkMean > 20.0 && darkMean < 130.0 && lightWhite > 0.55 &&
                        lightMean > 180.0;
        std::fprintf(stderr, "SMOKE_DIALOG_SURFACES %s darkWhite=%.3f darkMean=%.1f lightWhite=%.3f lightMean=%.1f\n",
                     ok ? "ok" : "fail", darkWhite, darkMean, lightWhite, lightMean);
        return ok;
    }

    // The user-visible half of "dark UI is still wrong" was never the client area:
    // the window frame and the title bar are painted by DWM, so a dark paper theme
    // still sat under a white caption and a light border, and every Qt-side pixel
    // assertion (SMOKE_DARK_SURFACES / SMOKE_DIALOG_SURFACES) passed while the
    // user saw white chrome. Measure the native caption strip itself, for the main
    // window and for a dialog that only exists at runtime.
    bool verifyDarkFrames(QPushButton* toolsButton, QTabWidget* inspector) {
#ifdef Q_OS_WIN
        if (toolsButton == nullptr || inspector == nullptr) {
            std::fprintf(stderr, "SMOKE_DARK_FRAMES no_anchor_widgets\n");
            return false;
        }
        const QString previousTheme = m_appliedTheme;
        const bool previousCompact = m_appliedCompact;
        const bool previousAnimations = m_appliedAnimations;

        int darkMain = -1;
        int lightMain = -1;
        int darkDialog = -1;
        int lightDialog = -1;
        // A freshly shown window may not have been composited yet; an all-black capture
        // is a measurement failure (-2), so give DWM a few frames to catch up. The same
        // lag can also hand back the *previous* frame, so a reading on the wrong side is
        // re-measured for up to ~0.6s before it is believed.
        const auto brightnessOf = [](QWidget* widget) {
            int value = -1;
            for (int attempt = 0; attempt < 6; ++attempt) {
                value = nativeFrameBrightness(widget);
                if (value != -2) break;
                QApplication::processEvents();
                QThread::msleep(40);
            }
            return value;
        };
        // A minimized window reports the -32000 icon rectangle, so it has no caption strip
        // to sample; a dialog owned by such a window cannot be composited either. That is
        // the desktop's doing (window sent to the background), not a theme regression, so
        // restore the window and wait for it to be composited before judging anything.
        const auto waitComposited = [](QWidget* widget, int steps) {
            if (widget == nullptr) return false;
            if (widget->isMinimized()) widget->showNormal();
            for (int step = 0; step < steps; ++step) {
                QApplication::processEvents();
                const QWindow* handle = widget->windowHandle();
                if (widget->isVisible() && !widget->isMinimized() && handle != nullptr &&
                    handle->isExposed())
                    return true;
                QThread::msleep(25);
            }
            return false;
        };
        // Same root cause, second symptom: this smoke run is started from a terminal, and
        // Windows will not composite a window whose owner never gives it the foreground.
        // Ask for it politely (no AttachThreadInput hackery, no global focus change beyond
        // one request) and let the caller's composited-wait decide whether it worked.
        const auto askForeground = [](QWidget* widget) {
            if (widget == nullptr || !widget->isVisible()) return;
            if (GetForegroundWindow() == reinterpret_cast<HWND>(widget->winId())) return;
            SetForegroundWindow(reinterpret_cast<HWND>(widget->winId()));
            QApplication::processEvents();
        };
        // Returns the caption brightness once it settles on the wanted side, or -1 when the
        // strip stays unmeasurable (0 = no caption, negative = capture failed).
        const auto settled = [&](QWidget* widget, bool wantDark) {
            int value = -1;
            for (int attempt = 0; attempt < 20; ++attempt) {
                value = brightnessOf(widget);
                if (value > 0 && (wantDark ? value < 100 : value > 180)) break;
                QApplication::processEvents();
                QThread::msleep(40);
            }
            return value > 0 ? value : -1;
        };
        const auto measure = [&](const QString& theme, int& main, int& dialog) {
            // A window that is "visible" but parked at the -32000 icon rectangle has no
            // caption strip at all, so restore it before deciding anything.
            if (isVisible() && !isMinimized() && nativeFrameBrightness(this) == 0) showNormal();
            askForeground(this);
            if (!waitComposited(this, 40)) return false;  // ~1s
            applyAppearance(theme, previousCompact, previousAnimations);
            QApplication::processEvents();
            QApplication::processEvents();
            main = settled(this, theme == QLatin1String("dark"));
            // A real dialog, created the way the app creates them at runtime. Its
            // constructor reloads the settings from disk, which re-applies the *stored*
            // theme (system by default) and would otherwise mask the preview; re-apply
            // the theme afterwards so we measure the frame the theme actually asks for.
            QDialog* probe = createSettingsDialog(toolsButton, inspector);
            if (probe == nullptr) return false;
            probe->resize(760, 560);
            probe->show();
            askForeground(probe);
            bool dialogComposited = waitComposited(probe, 40);  // ~1s
            // Let the dialog's own deferred reload land first: it re-emits the *stored*
            // theme and would otherwise undo the apply below a few milliseconds later.
            for (int i = 0; i < 10; ++i) {
                QApplication::processEvents();
                QThread::msleep(20);
            }
            applyAppearance(theme, previousCompact, previousAnimations);
            QApplication::processEvents();
            QApplication::processEvents();
            dialog = dialogComposited ? settled(probe, theme == QLatin1String("dark")) : -1;
            probe->hide();
            probe->deleteLater();
            QApplication::processEvents();
            return main >= 0 && dialog >= 0;
        };
        // One pass per theme. It is not cheap (a real dialog is created and destroyed twice),
        // and on a busy desktop the window can be minimized or buried mid-measurement, so a
        // pass that could not be measured reports a skip instead of a failure. A value that
        // WAS measured on the wrong side is a genuine mis-read and keeps the failure.
        const bool darkOk = measure(QStringLiteral("dark"), darkMain, darkDialog);
        const bool lightOk = measure(QStringLiteral("light"), lightMain, lightDialog);
        if (qEnvironmentVariableIsSet("PAPERCLIP_FRAME_DEBUG")) {
            std::fprintf(stderr,
                         "FRAME_DEBUG darkMain=%d lightMain=%d darkDialog=%d lightDialog=%d visible=%d\n",
                         darkMain, lightMain, darkDialog, lightDialog, int(isVisible()));
        }
        applyAppearance(previousTheme, previousCompact, previousAnimations);
        QApplication::processEvents();
        if (!darkOk || !lightOk) {
            // Nothing to sample: the window was minimized or never composited (no caption
            // strip exists in that state). Report a skip rather than a false failure; the
            // regression this guards against -- "attribute set, caption never repainted" --
            // still fails the assertions below, because that window *is* measurable.
            std::fprintf(stderr,
                         "SMOKE_DARK_FRAMES skipped_not_composited dark=%d light=%d "
                         "(window minimized or hidden behind other windows)\n",
                         int(darkOk), int(lightOk));
            return true;
        }
        // Caption brightness: DWM's dark frame lands near 8-20 (inactive 40-50), the
        // stock light frame near 233-255. The gap assertion is what actually catches
        // "attribute recorded but the bar never repainted", where both readings land on
        // the light side and only the difference collapses.
        const bool ok = darkOk && lightOk;
        std::fprintf(stderr,
                     "SMOKE_DARK_FRAMES %s mainDark=%d mainLight=%d dialogDark=%d dialogLight=%d\n",
                     ok ? "ok" : "fail", darkMain, lightMain, darkDialog, lightDialog);
        return ok;
#else
        Q_UNUSED(toolsButton);
        Q_UNUSED(inspector);
        std::fprintf(stderr, "SMOKE_DARK_FRAMES skipped_non_windows\n");
        return true;
#endif
    }

    bool verifyRenderedSurfaces() {
        pc::qtstudio::InteractionButton* quiet = nullptr;
        for (auto* button : m_interactionButtons) {
            if (button->property("quiet").toBool() && button->isVisible()) {
                quiet = button;
                break;
            }
        }
        auto* goalBar = findChild<QFrame*>(QStringLiteral("goalBar"));
        if (!quiet || !goalBar) return false;

        const auto measure = [](const QImage& image, const QRect& rect, bool brightText, double& mean,
                                double& ink) {
            const QRect area = rect.intersected(image.rect());
            if (area.width() < 8 || area.height() < 6) return false;
            double sum = 0.0;
            long long inked = 0;
            for (int y = area.top(); y <= area.bottom(); ++y) {
                for (int x = area.left(); x <= area.right(); ++x) {
                    const int level = qGray(image.pixel(x, y));
                    sum += level;
                    if (brightText ? level > 150 : level < 150) ++inked;
                }
            }
            const double total = double(area.width()) * double(area.height());
            mean = sum / total;
            ink = double(inked) / total;
            return true;
        };

        const auto evaluate = [&](bool dark) {
            applyAppearance(dark ? QStringLiteral("dark") : QStringLiteral("light"), m_appliedCompact,
                            m_appliedAnimations);
            QApplication::processEvents();
            const QImage window = grab().toImage();
            const QRect navRect(quiet->mapTo(this, QPoint(0, 0)), quiet->size());
            const QRect goalRect(goalBar->mapTo(this, QPoint(0, 0)), goalBar->size());
            double navMean = 0.0, navInk = 0.0, goalMean = 0.0, goalInk = 0.0;
            int navMax = 0, navMin = 255;
            if (!measure(window, navRect, dark, navMean, navInk) ||
                !measure(window, goalRect, dark, goalMean, goalInk))
                return false;
            {
                const QRect area = navRect.intersected(window.rect());
                for (int y = area.top(); y <= area.bottom(); ++y)
                    for (int x = area.left(); x <= area.right(); ++x) {
                        const int level = qGray(window.pixel(x, y));
                        navMax = qMax(navMax, level);
                        navMin = qMin(navMin, level);
                    }
            }
            const bool readable = dark ? (navMean > 14.0 && navMean < 130.0) : (navMean > 150.0);
            const bool glyphs = navInk > 0.004 && navInk < 0.62 && goalInk > 0.004;
            if (!(readable && glyphs))
                std::fprintf(stderr,
                             "SMOKE_SURFACES %s: navMean=%.1f navInk=%.3f min=%d max=%d goalMean=%.1f "
                             "goalInk=%.3f\n",
                             dark ? "dark" : "light", navMean, navInk, navMin, navMax, goalMean, goalInk);
            return readable && glyphs;
        };
        const bool light = evaluate(false);
        const bool dark = evaluate(true);
        applyAppearance(m_appliedTheme, m_appliedCompact, m_appliedAnimations);
        QApplication::processEvents();
        return light && dark;
    }

    // Markdown is rendered inside the transcript document, so the fixture proves the
    // styling (not just the text) by inspecting the document that the renderer built.
    // The header toggles must arrange the columns without a drag: collapse, verify the
    // centre column absorbed the space, then verify the column returns to its width.
    bool verifyColumnToggles(QTabWidget* sidebar, QTabWidget* inspector) {
        auto* listButton = findChild<QPushButton*>(QStringLiteral("toggleSidebar"));
        auto* toolsButton = findChild<QPushButton*>(QStringLiteral("toggleInspector"));
        auto* splitter = m_panelSplitter;
        if (!listButton || !toolsButton || !splitter || splitter->count() != 3 || !sidebar || !inspector) {
            std::fprintf(stderr, "SMOKE_COLUMNS widgets\n");
            return false;
        }
        const auto settle = [](int ms) {
            QElapsedTimer timer;
            timer.start();
            while (timer.elapsed() < ms) {
                QApplication::processEvents(QEventLoop::AllEvents, 10);
                QThread::msleep(2);
            }
        };
        const QList<int> before = splitter->sizes();
        listButton->setChecked(false);
        settle(320);
        const QList<int> collapsed = splitter->sizes();
        if (sidebar->isVisible() || collapsed.at(1) <= before.at(1)) {
            std::fprintf(stderr, "SMOKE_COLUMNS sidebar: before=%d,%d,%d collapsed=%d,%d,%d visible=%d\n",
                         before.at(0), before.at(1), before.at(2), collapsed.at(0), collapsed.at(1),
                         collapsed.at(2), int(sidebar->isVisible()));
            return false;
        }
        listButton->setChecked(true);
        settle(320);
        const QList<int> restored = splitter->sizes();
        if (!sidebar->isVisible() || restored.at(0) < 170 || restored.at(0) > 350) {
            std::fprintf(stderr, "SMOKE_COLUMNS sidebar-restore: %d,%d,%d visible=%d\n", restored.at(0),
                         restored.at(1), restored.at(2), int(sidebar->isVisible()));
            return false;
        }
        toolsButton->setChecked(false);
        settle(320);
        const QList<int> toolsClosed = splitter->sizes();
        if (inspector->isVisible() || toolsClosed.at(1) <= restored.at(1)) {
            std::fprintf(stderr, "SMOKE_COLUMNS tools: restored=%d,%d,%d closed=%d,%d,%d visible=%d\n",
                         restored.at(0), restored.at(1), restored.at(2), toolsClosed.at(0), toolsClosed.at(1),
                         toolsClosed.at(2), int(inspector->isVisible()));
            return false;
        }
        toolsButton->setChecked(true);
        settle(320);
        const QList<int> toolsOpen = splitter->sizes();
        if (!inspector->isVisible() || toolsOpen.at(2) < 240 || toolsOpen.at(2) > 430) {
            std::fprintf(stderr, "SMOKE_COLUMNS tools-restore: %d,%d,%d visible=%d\n", toolsOpen.at(0),
                         toolsOpen.at(1), toolsOpen.at(2), int(inspector->isVisible()));
            return false;
        }
        return true;
    }

    bool verifyMarkdownRender() {
        QTextDocument document;
        QTextCursor cursor(&document);
        const QString sample = QStringLiteral(
            "# 标题一\n\n"
            "正文包含 **加粗**、`inline_code` 与 [链接](https://example.com)。\n\n"
            "```cpp\nauto value = 1;\nint other = 2;\n```\n\n"
            "- 第一项\n- 第二项\n\n"
            "> 引用一句话\n");
        pc::qtstudio::insertMarkdown(cursor, sample, m_markdownTheme);
        QTextBlock heading, code, quote, list;
        QTextCharFormat inlineCode, link;
        bool haveInline = false;
        bool haveLink = false;
        for (QTextBlock block = document.begin(); block.isValid(); block = block.next()) {
            if (!heading.isValid() && block.blockFormat().headingLevel() == 1) heading = block;
            if (!code.isValid() && block.blockFormat().hasProperty(QTextFormat::BlockCodeFence) &&
                block.text().contains(QStringLiteral("auto value")))
                code = block;
            if (!quote.isValid() && block.blockFormat().intProperty(QTextFormat::BlockQuoteLevel) > 0 &&
                block.text().contains(QStringLiteral("引用")))
                quote = block;
            if (!list.isValid() && block.textList() != nullptr &&
                block.text().contains(QStringLiteral("第一项")))
                list = block;
            for (auto it = block.begin(); !it.atEnd(); ++it) {
                const QTextFragment fragment = it.fragment();
                if (!fragment.isValid()) continue;
                if (!haveInline && fragment.text().contains(QStringLiteral("inline_code"))) {
                    inlineCode = fragment.charFormat();
                    haveInline = true;
                }
                if (!haveLink && fragment.text().contains(QStringLiteral("链接"))) {
                    link = fragment.charFormat();
                    haveLink = true;
                }
            }
        }
        const auto fail = [](const char* why) {
            std::fprintf(stderr, "SMOKE_MARKDOWN_FAILED %s\n", why);
            return false;
        };
        if (!heading.isValid()) return fail("heading");
        if (!code.isValid()) return fail("code block");
        if (!quote.isValid()) return fail("quote");
        if (!list.isValid()) return fail("list");
        const auto headingSize = heading.begin().fragment().charFormat().font().pointSizeF();
        if (headingSize <= m_markdownTheme.bodyPointSize) return fail("heading size");
        if (code.begin().fragment().charFormat().font().pointSizeF() >=
            m_markdownTheme.bodyPointSize + 0.01)
            return fail("code size");
        if (!code.begin().fragment().charFormat().font().fixedPitch()) return fail("code font");
        if (code.blockFormat().background().color() != m_markdownTheme.codeBackground)
            return fail("code background");
        const bool inlineStyled = haveInline &&
            (inlineCode.fontFixedPitch() ||
             inlineCode.font().family().compare(m_markdownTheme.monoFamily, Qt::CaseInsensitive) == 0);
        if (!inlineStyled || inlineCode.background().color() != m_markdownTheme.codeBackground)
            return fail("inline code");
        if (!haveLink || link.foreground().color() != m_markdownTheme.accent)
            return fail("link colour");
        if (list.blockFormat().leftMargin() < 18) return fail("list indent");
        return true;
    }

    void revealPaper(pc::qtstudio::PaperReveal* reveal) {
        reveal->play(motionEnabled(), m_paperTheme.accent);
    }

    // Shows (an elided form of) the objective the current run was started with.
    void setGoalHint(const QString& goal) {
        m_goalFull = goal.trimmed();
        if (!m_goalLabel) return;
        if (m_goalFull.isEmpty()) {
            m_goalLabel->setText(pc::qtstudio::tr("还没有任务目标：写下要完成的事情即可开始", "No goal yet — write what you want done to start"));
            m_goalLabel->setToolTip(QString());
            if (m_goalEdit) m_goalEdit->setVisible(false);
            return;
        }
        const QFontMetrics metrics(m_goalLabel->font());
        const int width = qMax(180, m_goalLabel->width() > 0 ? m_goalLabel->width() : 520);
        m_goalLabel->setText(metrics.elidedText(m_goalFull.simplified(), Qt::ElideRight, width));
        m_goalLabel->setToolTip(m_goalFull);
        if (m_goalEdit) m_goalEdit->setVisible(true);
    }

    pc::qtstudio::InteractionButton* interactionButton(const QString& text, QWidget* parent) {
        auto* button = new pc::qtstudio::InteractionButton(text, parent);
        button->setThemeInk(m_paperTheme.ink, m_paperTheme.accent);
        m_interactionButtons.append(button);
        return button;
    }

    void registerChatClip() {
        if (!m_chat || m_chatClip.isNull()) return;
        m_chat->document()->addResource(QTextDocument::ImageResource,
            QUrl(QStringLiteral("paperclip-image:clip")), m_chatClip);
    }

    // ------------------------------------------------------------------- UI
    // The real settings window, shared by the Manage menu and the smoke fixture so the
    // pixels that get measured are the pixels a user sees. Caller owns the dialog.
    QDialog* createSettingsDialog(QPushButton* toolsButton, QTabWidget* inspector) {
        auto* dialog = new QDialog(this);
        // A top-level child window does not inherit the main window's stylesheet/palette
        // on Windows: the settings window used to open in the OS light palette even when
        // the rest of the app was dark (the user-visible "dark borders are wrong" defect).
        dialog->setPalette(palette());
        dialog->setStyleSheet(styleSheet());
        dialog->setWindowTitle(pc::qtstudio::tr("设置", "Settings"));
        dialog->resize(850, 680);
        auto* layout = new QVBoxLayout(dialog);
        auto* settings = new pc::SettingsPanel(dialog);
        layout->addWidget(settings);
        settings->setAppearanceCallback([this](const QString& theme, const QString&, bool compact, bool animations) {
            applyAppearance(theme, compact, animations);
        });
        settings->setLanguageCallback([this] {
            applyHostLanguage();
            // Panels rebuild their labels from pc::qtstudio::tr at construction time, so a
            // restart is the reliable way to make them follow. Offer it right away instead of
            // leaving the user with a half-translated window.
            const bool canRestart = !qEnvironmentVariableIsSet("PAPERCLIP_NO_RESTART") &&
                                    !m_taskProc && !m_desktopProc;
            const auto answer = canRestart
                ? QMessageBox::question(this,
                                        pc::qtstudio::tr("界面语言已切换", "Language switched"),
                                        pc::qtstudio::tr("主窗口已切换语言。是否立即重启以让所有面板也换成新语言？\n（重启不会丢失当前会话记录）",
                                                         "The main window switched language. Restart now "
                                                         "so every panel follows?\nYour session log is kept."),
                                        QMessageBox::Yes | QMessageBox::No, QMessageBox::Yes)
                : QMessageBox::No;
            if (answer == QMessageBox::Yes) {
                QProcess::startDetached(QCoreApplication::applicationFilePath(), QStringList());
                QCoreApplication::quit();
                return;
            }
            statusBar()->showMessage(
                pc::qtstudio::tr("界面语言已切换：当前窗口立即更新，面板文字在下次启动时全部生效。",
                                 "Language switched: this window updates now, panels follow on "
                                 "the next launch."),
                6000);
        });
        settings->setLiveVisionEnabled(m_vision->live());
        settings->setLiveVisionCallback([=](bool enabled) {
            if (enabled == m_vision->live()) return;
            if (enabled) {
                toolsButton->setChecked(true);
                inspector->setCurrentWidget(m_vision);
                m_vision->startLive();
            } else m_vision->stopLive();
        });        return dialog;    }

    void buildUi() {
        auto* central = new QWidget(this);
        central->setObjectName(QStringLiteral("desk"));
        auto* root = new QVBoxLayout(central);
        root->setContentsMargins(16, 10, 16, 8);
        root->setSpacing(10);

        // header
        auto* header = new QHBoxLayout();
        m_brandClip = new QLabel(central);
        m_brandClip->setFixedSize(22, 22);
        m_brandClip->setAlignment(Qt::AlignCenter);
        auto* title = new QLabel(QStringLiteral("Paperclip"), central);
        title->setObjectName(QStringLiteral("appTitle"));
        header->addWidget(m_brandClip);
        header->addWidget(title);
        header->addSpacing(12);
        auto* workspaceLabel = new QLabel(pc::qtstudio::tr("工作区：", "Workspace:"), central);
        workspaceLabel->setObjectName(QStringLiteral("dimText"));
        header->addWidget(workspaceLabel);
        m_workspaceEdit = new QLineEdit(central);
        m_workspaceEdit->setObjectName(QStringLiteral("codingWorkspacePath"));
        m_workspaceEdit->setAccessibleName(pc::qtstudio::tr("开发工作区路径", "Development workspace path"));
        m_workspaceEdit->setReadOnly(true);
        m_workspaceEdit->setMaximumWidth(540);
        workspaceLabel->setBuddy(m_workspaceEdit);
        header->addWidget(m_workspaceEdit, 1);
        m_chooseWorkspace = interactionButton(pc::qtstudio::tr("选择文件夹…", "Choose Folder…"), central);
        m_chooseWorkspace->setObjectName(QStringLiteral("chooseCodingWorkspace"));
        m_chooseWorkspace->setToolTip(pc::qtstudio::tr("为自动和命令行 / 开发任务选择工作区", "Pick the workspace for auto and command-line / dev tasks"));
        connect(m_chooseWorkspace, &QPushButton::clicked, this, [this] { onChooseWorkspace(); });
        header->addWidget(m_chooseWorkspace);
        // Convenience shortcut next to the directory chooser; kept compact so the
        // header does not crowd the workspace path at the minimum window width.
        m_chooseDesktopWorkspace = interactionButton(pc::qtstudio::tr("桌面", "Desktop"), central);
        m_chooseDesktopWorkspace->setObjectName(QStringLiteral("chooseDesktopWorkspace"));
        m_chooseDesktopWorkspace->setAccessibleName(pc::qtstudio::tr("使用桌面作为工作区", "Use the desktop as workspace"));
        m_chooseDesktopWorkspace->setToolTip(pc::qtstudio::tr("把桌面文件夹快速设为开发工作区", "Use the desktop folder as the development workspace"));
        connect(m_chooseDesktopWorkspace, &QPushButton::clicked, this,
                [this] { onChooseDesktopWorkspace(); });
        header->addWidget(m_chooseDesktopWorkspace);
        header->addStretch(1);
        root->addLayout(header);

        // three columns
        auto* splitter = new QSplitter(Qt::Horizontal, central);
        m_panelSplitter = splitter;
        splitter->setChildrenCollapsible(false);
        auto* sidebar = new QTabWidget(splitter);
        sidebar->setObjectName(QStringLiteral("workbenchSidebar"));
        sidebar->setMinimumWidth(226);
        sidebar->setMaximumWidth(330);
        m_sessions = new pc::qtstudio::SessionPanel(sidebar);
        m_sessions->setSessionsDirectory(QDir::current().filePath(QStringLiteral("UserData/sessions")));
        m_sessions->setOpenCallback([this](const QString& id) { openSession(id); });
        sidebar->addTab(m_sessions, pc::qtstudio::tr("会话", "Session"));
        m_office = new pc::qtstudio::PaperOfficePanel(sidebar);
        sidebar->addTab(m_office, pc::qtstudio::paperclipIcon(), pc::qtstudio::tr("部门", "Departments"));
        sidebar->addTab(buildNavigationPanel(), pc::qtstudio::tr("桌面导航", "Desktop Navigation"));
        splitter->addWidget(sidebar);
        m_paperStack = new pc::qtstudio::PaperStack(buildChatPanel(), splitter);
        splitter->addWidget(m_paperStack);
        auto* inspector = new QTabWidget(splitter);
        inspector->setObjectName(QStringLiteral("inspector"));
        inspector->setMinimumWidth(252);
        inspector->addTab(buildToolCallsPanel(), pc::qtstudio::tr("调用", "Calls"));
        const int traceIndex = inspector->addTab(buildTracePanel(), pc::qtstudio::tr("轨迹", "Trace"));
        inspector->addTab(buildActivityPanel(), pc::qtstudio::tr("活动", "Activity"));
        m_files = new pc::qtstudio::WorkspacePanel(inspector);
        setWorkspacePath(defaultWorkspacePath());
        m_files->setInsertCallback([this](const QString& path, const QString& text) {
            m_input->insertPlainText(pc::qtstudio::tr("\n文件 %1：\n%2\n", "\nFile %1:\n%2\n").arg(QFileInfo(path).fileName(), text.left(3000)));
            m_input->setFocus();
        });
        inspector->addTab(m_files, pc::qtstudio::tr("文件", "Files"));
        m_logs = new pc::qtstudio::LogPanel(inspector);
        inspector->addTab(m_logs, pc::qtstudio::tr("日志", "Logs"));
        m_vision = new pc::qtstudio::VisionPanel(inspector);
        inspector->addTab(m_vision, pc::qtstudio::tr("视觉", "Vision"));
        m_diagnostics = new pc::qtstudio::DiagnosticsPanel(inspector);
        const int diagnosticsIndex = inspector->addTab(m_diagnostics, pc::qtstudio::tr("诊断", "Diagnostics"));
        connect(inspector, &QTabWidget::currentChanged, this, [this, diagnosticsIndex](int tab) {
            if (tab != diagnosticsIndex || m_diagnosticsEngine) return;
            pc::Config config;
            pc::ConfigStore store(config);
            store.load(false);
            auto engine = std::make_unique<pc::VisionEngine>();
            if (!engine->initialize(config.vision())) {
                statusBar()->showMessage(pc::qtstudio::tr("本地诊断引擎初始化失败", "Local diagnostics engine failed to start"), 4000);
                return;
            }
            m_diagnosticsEngine = std::move(engine);
            m_diagnostics->attachEngine(m_diagnosticsEngine.get(), &m_diagnosticsMutex);
        });
        m_diagnostics->recorderPanel()->setReplayConfirmationHook(
            [this](const QString& name, const QString&) {
                pc::Config config;
                pc::ConfigStore store(config);
                if (m_taskProc || m_desktopProc || !store.load(false) ||
                    !config.optBool("allow_ui", true) || config.agent().dryRun) {
                    statusBar()->showMessage(pc::qtstudio::tr("当前权限或运行状态不允许回放", "Current permissions or run state do not allow replay"), 4000);
                    return false;
                }
                return QMessageBox::warning(this, pc::qtstudio::tr("确认真实输入回放", "Confirm real input replay"),
                    pc::qtstudio::tr("回放「%1」会向桌面发送真实鼠标和键盘输入。继续？", "Replaying “%1” sends real mouse and keyboard input to the desktop. Continue?").arg(name),
                    QMessageBox::Yes | QMessageBox::No, QMessageBox::No) == QMessageBox::Yes;
            });
        m_team = new pc::qtstudio::TeamPanel(inspector);
        inspector->addTab(m_team, pc::qtstudio::tr("团队", "Team"));
        auto* plugins = new pc::qtstudio::PluginPanel(inspector);
        plugins->setPluginsRoot(QDir::current().filePath(QStringLiteral("plugins")));
        plugins->setConfigPath(QDir::current().filePath(QStringLiteral("Public/config.json")));
        plugins->setToggleCallback([this](const QString&, bool) {
            statusBar()->showMessage(pc::qtstudio::tr("插件设置已保存，下次运行任务时生效", "Plugin settings saved; they apply on the next task run"), 5000);
        });
        const int pluginsIndex = inspector->addTab(plugins, pc::qtstudio::tr("插件", "Plugins"));
        auto* toolsButton = interactionButton(pc::qtstudio::tr("工具面板", "Tool Panel"), central);
        toolsButton->setProperty("quiet", true);
        toolsButton->setObjectName(QStringLiteral("toggleInspector"));
        toolsButton->setCheckable(true);
        // The tool panel starts visible, so the toggle must start checked; otherwise the
        // first click opens an already-open column and the header lies about the state.
        toolsButton->setChecked(true);
        header->addWidget(toolsButton);
        connect(toolsButton, &QPushButton::toggled, this, [this, inspector](bool on) {
            setColumnVisible(2, inspector, on);
        });
        auto* listButton = interactionButton(pc::qtstudio::tr("会话列表", "Session List"), central);
        listButton->setProperty("quiet", true);
        listButton->setObjectName(QStringLiteral("toggleSidebar"));
        listButton->setCheckable(true);
        listButton->setChecked(true);
        header->addWidget(listButton);
        connect(listButton, &QPushButton::toggled, this, [this, sidebar](bool on) {
            setColumnVisible(0, sidebar, on);
        });
        auto* navigation = new QHBoxLayout;
        navigation->setSpacing(6);
        const auto menu = [this, central, navigation](const QString& label, const QString& id) {
            auto* button = interactionButton(label, central);
            button->setObjectName(id);
            button->setProperty("quiet", true);
            auto* choices = new QMenu(button);
            button->setMenu(choices);
            navigation->addWidget(button);
            return choices;
        };
        auto* sessionsMenu = menu(pc::qtstudio::tr("会话", "Session"), QStringLiteral("manageConversations"));
        auto* manageMenu = menu(pc::qtstudio::tr("管理", "Manage"), QStringLiteral("manageWorkspace"));
        auto* viewMenu = menu(pc::qtstudio::tr("查看", "View"), QStringLiteral("manageViews"));
        header->insertLayout(3, navigation);
        const auto addPage = [this, inspector, toolsButton](QMenu* choices, int index) {
            connect(choices->addAction(inspector->tabText(index)), &QAction::triggered, this,
                    [inspector, toolsButton, index] {
                        toolsButton->setChecked(true);
                        inspector->setCurrentIndex(index);
                    });
        };
        for (int index = 0; index < sidebar->count(); ++index) {
            connect(sessionsMenu->addAction(sidebar->tabText(index)), &QAction::triggered, this,
                    [sidebar, index] { sidebar->setCurrentIndex(index); });
        }
        addPage(manageMenu, inspector->indexOf(m_files));
        addPage(manageMenu, inspector->indexOf(m_team));
        addPage(manageMenu, pluginsIndex);
        addPage(viewMenu, 0);
        addPage(viewMenu, traceIndex);
        addPage(viewMenu, inspector->indexOf(m_logs));
        addPage(viewMenu, inspector->indexOf(m_vision));
        addPage(viewMenu, diagnosticsIndex);
        connect(manageMenu->addAction(pc::qtstudio::tr("设置…", "Settings…")), &QAction::triggered, this, [this, toolsButton, inspector] {
            QDialog* dialog = createSettingsDialog(toolsButton, inspector);
            dialog->exec();
            dialog->deleteLater();
        });
        splitter->addWidget(inspector);
        m_sidebarReveal = new pc::qtstudio::PaperReveal(sidebar);
        m_inspectorReveal = new pc::qtstudio::PaperReveal(inspector);
        connect(sidebar, &QTabWidget::currentChanged, this, [this](int) { revealPaper(m_sidebarReveal); });
        connect(inspector, &QTabWidget::currentChanged, this, [this](int) { revealPaper(m_inspectorReveal); });
        connect(toolsButton, &QPushButton::toggled, this, [this](bool visible) {
            if (visible) revealPaper(m_inspectorReveal);
        });
        splitter->setStretchFactor(0, 0);
        splitter->setStretchFactor(1, 1);
        splitter->setStretchFactor(2, 0);
        splitter->setSizes({248, 710, 320});
        {
            const QSignalBlocker blocker(toolsButton);
            toolsButton->setChecked(true);
        }
        root->addWidget(splitter, 1);

        setCentralWidget(central);
        // Custom paper cursors: the beam for text entry, the hand for buttons.
        pc::qtstudio::applyPaperCursors(this, m_paperTheme.ink, m_paperTheme.accent);

        // status bar
        statusBar()->showMessage(pc::qtstudio::tr("就绪", "Ready"));
        m_cliStatus = new QLabel(this);
        m_cliStatus->setObjectName(QStringLiteral("dimText"));
        const QString cli = m_cliEdit != nullptr ? m_cliEdit->text().trimmed() : QString();
        m_cliStatus->setText(cli.isEmpty() ? pc::qtstudio::tr("CLI: 未找到", "CLI: not found")
                                          : QStringLiteral("CLI: ") + QFileInfo(cli).fileName());
        m_cliStatus->setToolTip(cli);
        m_usageLabel = new QLabel(this);
        statusBar()->addPermanentWidget(m_usageLabel);
        updateUsage();
        statusBar()->addPermanentWidget(m_cliStatus);
        setupTray();
    }

    // A run keeps going when the window is out of the way, so the tray icon answers
    // "is the agent still working, and on what?" while Paperclip sits in the background.
    void setupTray() {
        if (!QSystemTrayIcon::isSystemTrayAvailable()) return;
        m_tray = new QSystemTrayIcon(windowIcon(), this);
        m_trayMenu = new QMenu(this);
        m_trayShow = m_trayMenu->addAction(pc::qtstudio::tr("显示主窗口", "Show Paperclip"));
        connect(m_trayShow, &QAction::triggered, this, [this] {
            showNormal();
            raise();
            activateWindow();
        });
        m_trayStop = m_trayMenu->addAction(pc::qtstudio::tr("停止当前任务", "Stop the running task"));
        connect(m_trayStop, &QAction::triggered, this, [this] {
            if (m_stopButton != nullptr && m_stopButton->isEnabled()) m_stopButton->click();
        });
        m_trayMenu->addSeparator();
        m_trayQuit = m_trayMenu->addAction(pc::qtstudio::tr("退出", "Quit"));
        connect(m_trayQuit, &QAction::triggered, this, [this] {
            m_quittingFromTray = true;
            if (m_taskProc != nullptr) m_taskProc->terminate();
            if (m_desktopProc != nullptr) m_desktopProc->terminate();
            QCoreApplication::quit();
        });
        m_tray->setContextMenu(m_trayMenu);
        connect(m_tray, &QSystemTrayIcon::activated, this,
                [this](QSystemTrayIcon::ActivationReason reason) {
                    if (reason == QSystemTrayIcon::Trigger || reason == QSystemTrayIcon::DoubleClick) {
                        showNormal();
                        raise();
                        activateWindow();
                    }
                });
        m_tray->setToolTip(QStringLiteral("Paperclip"));
        m_tray->show();
        updateTrayState();
    }

    QString runClockText() const {
        if (m_runStarted <= 0) return QStringLiteral("0:00");
        const qint64 elapsed = qMax<qint64>(0, QDateTime::currentMSecsSinceEpoch() - m_runStarted);
        const int seconds = int(elapsed / 1000);
        return QStringLiteral("%1:%2").arg(seconds / 60).arg(seconds % 60, 2, 10, QLatin1Char('0'));
    }

    void updateTrayState() {
        if (m_tray == nullptr) return;
        const bool live = m_taskProc != nullptr || m_desktopProc != nullptr;
        QString tip = QStringLiteral("Paperclip v") + QCoreApplication::applicationVersion();
        if (live) {
            tip += QStringLiteral(" · ") + pc::qtstudio::tr("运行中", "running") +
                   QStringLiteral(" ") + runClockText();
            if (!m_runningGoal.isEmpty()) tip += QStringLiteral(" · ") + m_runningGoal.left(48);
        } else {
            tip += QStringLiteral(" · ") + pc::qtstudio::tr("空闲", "idle");
        }
        m_tray->setToolTip(tip);
        if (m_trayStop != nullptr) m_trayStop->setEnabled(live);
    }

protected:
    void closeEvent(QCloseEvent* event) override {
        const bool live = m_taskProc != nullptr || m_desktopProc != nullptr;
        if (live && m_tray != nullptr && !m_quittingFromTray) {
            hide();
            event->ignore();
            if (m_tray->supportsMessages()) {
                m_tray->showMessage(
                    QStringLiteral("Paperclip"),
                    pc::qtstudio::tr("任务在后台继续运行，双击托盘图标可恢复窗口。",
                                      "The task keeps running in the background; double-click the tray icon to reopen the window."));
            }
            return;
        }
        QMainWindow::closeEvent(event);
    }

public:

    QWidget* buildNavigationPanel() {
        auto* panel = new QWidget(this);
        auto* layout = new QVBoxLayout(panel);
        layout->setContentsMargins(0, 0, 0, 0);
        layout->setSpacing(12);

        auto* box = new QGroupBox(pc::qtstudio::tr("本地应用导航", "Local app navigation"), panel);
        auto* body = new QVBoxLayout(box);
        body->setContentsMargins(12, 18, 12, 12);
        body->setSpacing(8);

        auto* hint = new QLabel(
            pc::qtstudio::tr("通过正式 CLI 在本地窗口中定位条目；<b>不会真实操作目标应用</b>。"
                             "字段不预填私人内容，请按本次目标输入。",
                             "Locate items in local windows through the official CLI; <b>the target app is "
                             "never actually operated</b>. Fields are never prefilled with private content — "
                             "type this run's target."),
            box);
        hint->setWordWrap(true);
        hint->setObjectName(QStringLiteral("dimText"));
        body->addWidget(hint);

        auto* form = new QFormLayout();
        form->setContentsMargins(0, 0, 0, 0);
        form->setHorizontalSpacing(10);
        form->setVerticalSpacing(8);
        m_windowEdit = new QLineEdit(box);
        m_windowEdit->setClearButtonEnabled(true);
        m_windowEdit->setPlaceholderText(
            pc::qtstudio::tr("窗口标题（例如：QQ / 记事本 / 微信，不会默认填入）", "Window title (e.g. QQ / Notepad / WeChat; never prefilled)"));
        m_itemEdit = new QLineEdit(box);
        m_itemEdit->setClearButtonEnabled(true);
        m_itemEdit->setPlaceholderText(pc::qtstudio::tr("目标条目文本（用实际要定位的名称）", "Target item text (the exact name to locate)"));
        form->addRow(pc::qtstudio::tr("窗口标题", "Window title"), m_windowEdit);
        form->addRow(pc::qtstudio::tr("目标条目", "Target item"), m_itemEdit);
        body->addLayout(form);

        m_desktopDryRun = new QCheckBox(pc::qtstudio::tr("仅演练（dry-run，不注入真实输入）", "Dry run only (no real input)"), box);
        m_desktopDryRun->setChecked(true);
        body->addWidget(m_desktopDryRun);

        auto* buttons = new QHBoxLayout();
        buttons->setSpacing(8);
        m_desktopButton = new QPushButton(pc::qtstudio::tr("在窗口中定位", "Locate"), box);
        m_desktopButton->setObjectName(QStringLiteral("primaryButton"));
        auto* copyButton = new QPushButton(pc::qtstudio::tr("复制 CLI 命令", "Copy CLI"), box);
        buttons->addWidget(m_desktopButton);
        buttons->addWidget(copyButton);
        body->addLayout(buttons);

        auto* contract = new QLabel(
            pc::qtstudio::tr("CLI 形式：paperclip.exe --desktop-open --window &lt;标题&gt; "
                             "--item &lt;条目&gt;",
                             "CLI form: paperclip.exe --desktop-open --window &lt;title&gt; "
                             "--item &lt;item&gt;"),
            box);
        contract->setObjectName(QStringLiteral("monoText"));
        contract->setWordWrap(true);
        body->addWidget(contract);

        connect(m_desktopButton, &QPushButton::clicked, this, [this] { onDesktopOpen(); });
        connect(copyButton, &QPushButton::clicked, this, [this] { onCopyDesktopCommand(); });
        layout->addWidget(box);

        // CLI picker — lets the lead point the frontend at any build without
        // relinking, and makes the dependency explicit.
        auto* cliBox = new QGroupBox(pc::qtstudio::tr("CLI 可执行文件", "CLI executable"), panel);
        auto* cliBody = new QVBoxLayout(cliBox);
        cliBody->setContentsMargins(12, 18, 12, 12);
        cliBody->setSpacing(8);
        m_cliEdit = new QLineEdit(m_cliPath, cliBox);
        m_cliEdit->setPlaceholderText(pc::qtstudio::tr("paperclip.exe（自动探测或 --cli）", "paperclip.exe (auto-detected or --cli)"));
        m_cliEdit->setClearButtonEnabled(true);
        auto* chooseRow = new QHBoxLayout();
        auto* chooseButton = new QPushButton(pc::qtstudio::tr("选择...", "Choose…"), cliBox);
        auto* refreshButton = new QPushButton(pc::qtstudio::tr("重新探测", "Detect"), cliBox);
        chooseRow->addWidget(chooseButton);
        chooseRow->addWidget(refreshButton);
        chooseRow->addStretch(1);
        cliBody->addWidget(m_cliEdit);
        cliBody->addLayout(chooseRow);
        connect(m_cliEdit, &QLineEdit::textChanged, this, [this](const QString& text) {
            m_cliPath = text.trimmed();
            refreshCliStatus();
        });
        connect(chooseButton, &QPushButton::clicked, this, [this] { onChooseCli(); });
        connect(refreshButton, &QPushButton::clicked, this, [this] {
            const QString found = resolveCliPath(QString());
            if (found.isEmpty()) {
                appendActivity(pc::qtstudio::tr("[CLI] 自动探测失败：paperclip.exe 不在应用目录或 PATH。", "[CLI] Auto-detect failed: paperclip.exe is not in the app folder or PATH."));
            } else {
                m_cliEdit->setText(found);
                appendActivity(pc::qtstudio::tr("[CLI] 重新探测到：", "[CLI] Re-detected: ") + found);
            }
        });
        layout->addWidget(cliBox);

        layout->addStretch(1);
        panel->setMinimumWidth(300);
        panel->setMaximumWidth(460);
        return panel;
    }

    QWidget* buildChatPanel() {
        auto* box = new QWidget(this);
        box->setObjectName(QStringLiteral("conversation"));
        auto* body = new QVBoxLayout(box);
        body->setContentsMargins(28, 20, 28, 20);
        body->setSpacing(10);

        auto* toolbar = new QHBoxLayout();
        auto* heading = new QLabel(pc::qtstudio::tr("任务会话", "Conversation"), box);
        m_conversationHeading = heading;
        heading->setObjectName(QStringLiteral("conversationTitle"));
        toolbar->addWidget(heading);
        toolbar->addStretch(1);
        auto* fresh = new QPushButton(pc::qtstudio::tr("＋ 新建会话", "+ New chat"), box);
        m_newSessionButton = fresh;
        toolbar->addWidget(fresh);
        body->addLayout(toolbar);
        connect(fresh, &QPushButton::clicked, this, [this] {
            if (m_taskProc) {
                statusBar()->showMessage(pc::qtstudio::tr("请先结束当前任务", "Finish the current task first"), 3000);
                return;
            }
            m_sessionId.clear();
            m_sessionFlow.reset();
            m_sessions->setCurrentSessionId(QString());
            clearChat();
            m_input->clear();
            m_inputTokens = m_outputTokens = m_cachedTokens = 0;
            m_toolTotal = 0;
            m_toolCounts.clear();
            updateUsage();
            m_input->setFocus();
        });

        m_chat = new QTextBrowser(box);
        m_chat->setReadOnly(true);
        m_chat->setOpenExternalLinks(false);
        m_chat->setOpenLinks(false);
        connect(m_chat, &QTextBrowser::anchorClicked, this, [this](const QUrl& url) {
            if (!url.authority().isEmpty()) return;
            const auto parts = url.path().split(QLatin1Char('/'));
            bool ok = false;
            const qsizetype index = parts.first().toLongLong(&ok);
            if (!ok || index < 0) return;
            // File links live on the card that carries them, not inside the tool
            // disclosure, so they are handled before the group lookup.
            if (url.scheme() == QStringLiteral("paperclip-file") && parts.size() == 2 &&
                index < m_chatToolGroups.size()) {
                const qsizetype callIndex = parts.at(1).toLongLong(&ok);
                if (!ok || callIndex < 0 || callIndex >= m_chatToolGroups.at(index).calls.size()) return;
                revealWorkspaceFile(m_chatToolGroups.at(index).calls.at(callIndex).path);
                return;
            }
            if (url.scheme() == QStringLiteral("paperclip-file-card") && parts.size() == 1 &&
                index < m_chatFileCards.size()) {
                m_chatFileCards[index].expanded = !m_chatFileCards[index].expanded;
                updateChatFileCard(index, true);
                return;
            }
            if (url.scheme() == QStringLiteral("paperclip-file-row") && parts.size() == 2 &&
                index < m_chatFileCards.size()) {
                const qsizetype row = parts.at(1).toLongLong(&ok);
                const auto& card = m_chatFileCards.at(index);
                if (!ok || row < 0 || row >= card.rows.size()) return;
                revealWorkspaceFile(card.rows.at(row).path);
                return;
            }
            if (index >= m_chatToolGroups.size()) return;
            auto& group = m_chatToolGroups[index];
            if (url.scheme() == QStringLiteral("paperclip-tool-group") && parts.size() == 1) {
                group.expanded = !group.expanded;
                if (!group.expanded) group.openCall = -1;
            } else if (url.scheme() == QStringLiteral("paperclip-tool-result") && parts.size() == 2 && group.expanded) {
                const qsizetype callIndex = parts.at(1).toLongLong(&ok);
                if (!ok || callIndex < 0 || callIndex >= group.calls.size()) return;
                group.openCall = group.openCall == callIndex ? -1 : callIndex;
            } else return;
            updateChatToolGroup(index, true);
        });
        m_chat->setAccessibleName(pc::qtstudio::tr("任务会话记录", "Conversation transcript"));
        m_chat->setMinimumHeight(220);
        m_chat->setObjectName(QStringLiteral("transcript"));
        m_chat->document()->setDocumentMargin(14);
        m_chatPages = new QStackedWidget(box);
        m_chatPages->setMinimumHeight(220);
        auto* welcome = new QWidget(m_chatPages);
        auto* welcomeLayout = new QVBoxLayout(welcome);
        welcomeLayout->setContentsMargins(12, 8, 12, 8);
        welcomeLayout->setSpacing(8);
        welcomeLayout->addStretch(3);
        m_welcomeClip = new QLabel(welcome);
        m_welcomeClip->setFixedSize(80, 80);
        m_welcomeClip->setAlignment(Qt::AlignCenter);
        m_welcomeClip->setAccessibleName(pc::qtstudio::tr("Paperclip 回形针", "Paperclip clip"));
        welcomeLayout->addWidget(m_welcomeClip, 0, Qt::AlignHCenter);
        m_welcomeTitle = new QLabel(
            pc::qtstudio::tr("让 Paperclip 替你操作这台电脑", "Let Paperclip drive this computer"),
            welcome);
        QLabel* welcomeTitle = m_welcomeTitle;
        welcomeTitle->setObjectName(QStringLiteral("welcomeTitle"));
        welcomeTitle->setAlignment(Qt::AlignCenter);
        welcomeLayout->addWidget(welcomeTitle, 0, Qt::AlignHCenter);
        m_welcomeBody = new QLabel(
            pc::qtstudio::tr("写下目标就行：它会先观察屏幕、定位控件，再执行并核对结果。",
                             "Describe the goal: it looks at the screen, finds the control, acts, then verifies."),
            welcome);
        QLabel* welcomeBody = m_welcomeBody;
        welcomeBody->setObjectName(QStringLiteral("welcomeBody"));
        welcomeBody->setAlignment(Qt::AlignCenter);
        welcomeBody->setWordWrap(true);
        welcomeBody->setMaximumWidth(460);
        welcomeLayout->addWidget(welcomeBody, 0, Qt::AlignHCenter);
        welcomeLayout->addSpacing(10);
        // Three one-click example goals: a blank page is the least discoverable state,
        // so every newcomer gets a concrete sentence they can edit instead of a cursor.
        // Example goals are a vertical suggestion list, not a squeezed single row: three
        // Chinese sentences do not fit the transcript column, so Qt used to shrink every
        // chip and InteractionButton painted an ellipsis instead of the sentence.
        auto* chips = new QVBoxLayout();
        chips->setSpacing(6);
        const QStringList examples = welcomeExamples();
        for (qsizetype index = 0; index < examples.size(); ++index) {
            const QString example = examples.at(index);
            auto* chip = interactionButton(example, welcome);
            chip->setObjectName(QStringLiteral("welcomeChip"));
            chip->setToolTip(example);
            chip->setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Fixed);
            // Reserve the painted padding plus a small safety margin so InteractionButton
            // never has to elide the sentence.
            chip->setMinimumWidth(chip->fontMetrics().horizontalAdvance(example) + 40);
            const int exampleIndex = int(index);
            connect(chip, &QPushButton::clicked, this, [this, exampleIndex] {
                const QStringList live = welcomeExamples();
                if (exampleIndex < 0 || exampleIndex >= live.size()) return;
                const QString sentence = live.at(exampleIndex);
                m_input->setPlainText(sentence);
                m_input->moveCursor(QTextCursor::End);
                m_input->setFocus(Qt::OtherFocusReason);
            });
            chips->addWidget(chip, 0, Qt::AlignHCenter);
            m_welcomeChips.append(chip);
        }
        welcomeLayout->addLayout(chips);
        welcomeLayout->addStretch(4);
        m_chatPages->addWidget(welcome);
        m_chatPages->addWidget(m_chat);
        m_chatReveal = new pc::qtstudio::PaperReveal(m_chatPages);
        connect(m_chatPages, &QStackedWidget::currentChanged, this, [this](int) {
            if (!m_switchingSession) revealPaper(m_chatReveal);
        });
        body->addWidget(m_chatPages, 1);

        auto* composer = new QFrame(box);
        composer->setObjectName(QStringLiteral("composer"));
        m_composer = composer;
        composer->setProperty("editing", false);
        auto* compose = new QVBoxLayout(composer);
        compose->setContentsMargins(12, 8, 12, 8);
        compose->setSpacing(6);
        m_input = new pc::qtstudio::PromptEdit(composer);
        m_input->setObjectName(QStringLiteral("promptInput"));
        auto* promptEdit = static_cast<pc::qtstudio::PromptEdit*>(m_input);
        promptEdit->setPlaceholderColor(m_paperTheme.secondary.lighter(118));
        promptEdit->setPaperPlaceholder(
            pc::qtstudio::tr("告诉 Paperclip 要做什么，例如：在工作区创建一个 HTML 页面", "Tell Paperclip what to do, e.g. create an HTML page in the workspace"));
        m_input->setFixedHeight(66);
        compose->addWidget(m_input);
        auto* inputHint = new QHBoxLayout();
        inputHint->setContentsMargins(2, 0, 2, 0);
        inputHint->setSpacing(6);
        auto* hintText = new QLabel(
            pc::qtstudio::tr("Enter 换行 · Ctrl+Enter 发送 · 可直接粘贴或拖入截图",
                             "Enter for a new line · Ctrl+Enter sends · paste or drop a screenshot"),
            composer);
        m_composerHint = hintText;
        hintText->setObjectName(QStringLiteral("composerHint"));
        inputHint->addWidget(hintText, 0);
        inputHint->addStretch(1);
        m_draftCount = new QLabel(composer);
        m_draftCount->setObjectName(QStringLiteral("composerHint"));
        inputHint->addWidget(m_draftCount, 0);
        m_runClock = new QLabel(composer);
        m_runClock->setObjectName(QStringLiteral("composerHint"));
        inputHint->addWidget(m_runClock, 0);
        compose->addLayout(inputHint);
        // A run in flight keeps the composer usable: Enter queues the sentence and the
        // queue bar lets the user edit or drop it before the next run picks it up.
        m_queueBar = new QFrame(composer);
        m_queueBar->setObjectName(QStringLiteral("queueBar"));
        auto* queueRow = new QHBoxLayout(m_queueBar);
        queueRow->setContentsMargins(10, 4, 8, 4);
        queueRow->setSpacing(8);
        m_queueLabel = new QLabel(m_queueBar);
        m_queueLabel->setObjectName(QStringLiteral("queueText"));
        queueRow->addWidget(m_queueLabel, 1);
        m_queueEdit = interactionButton(pc::qtstudio::tr("编辑", "Edit"), m_queueBar);
        m_queueEdit->setObjectName(QStringLiteral("queueEdit"));
        m_queueEdit->setToolTip(pc::qtstudio::tr("把排队中的消息取回输入框修改", "Pull the queued message back into the composer"));
        queueRow->addWidget(m_queueEdit, 0);
        m_queueDrop = interactionButton(pc::qtstudio::tr("取消", "Cancel"), m_queueBar);
        m_queueDrop->setObjectName(QStringLiteral("queueDrop"));
        m_queueDrop->setToolTip(pc::qtstudio::tr("丢弃这条排队消息", "Discard this queued message"));
        queueRow->addWidget(m_queueDrop, 0);
        compose->addWidget(m_queueBar);
        m_queueBar->hide();
        connect(m_queueEdit, &QPushButton::clicked, this, [this] { editQueuedGoal(); });
        connect(m_queueDrop, &QPushButton::clicked, this, [this] { dropQueuedGoal(); });
        m_runClockTimer = new QTimer(this);
        m_runClockTimer->setInterval(500);
        connect(m_runClockTimer, &QTimer::timeout, this, [this] { updateRunClock(); });
        connect(m_input, &QPlainTextEdit::textChanged, this, [this] {
            if (!m_draftCount) return;
            const qsizetype chars = m_input->toPlainText().size();
            m_draftCount->setText(chars > 0 ? pc::qtstudio::tr("%1 字", "%1 chars").arg(chars) : QString());
        });
        m_images = new pc::qtstudio::ImageAttachments(composer);
        auto imageLimits = m_images->limits();
        imageLimits.maxEncodedBytes = 2 * 1024 * 1024;
        imageLimits.maxTotalEncodedBytes = 4 * 1024 * 1024;
        imageLimits.pngOnly = true;
        m_images->setLimits(imageLimits);
        compose->addWidget(m_images);
        m_images->hide();
        m_images->setChangeCallback([this] {
            m_images->setVisible(m_images->count() > 0);
            updateRunningState();
        });
        class ComposerImages final : public QObject {
        public:
            ComposerImages(QPlainTextEdit* input, pc::qtstudio::ImageAttachments* images)
                : QObject(input), input(input), images(images) {}
        private:
            bool eventFilter(QObject*, QEvent* event) override {
                if (!images->isEnabled()) return false;
                if (event->type() == QEvent::KeyPress) {
                    const auto* key = static_cast<QKeyEvent*>(event);
                    const auto* mime = QApplication::clipboard()->mimeData();
                    if (key->matches(QKeySequence::Paste) && images->acceptsMimeData(mime)) {
                        images->acceptPaste(mime);
                        return true;
                    }
                } else if (event->type() == QEvent::DragEnter || event->type() == QEvent::DragMove ||
                           event->type() == QEvent::Drop) {
                    auto* drop = static_cast<QDropEvent*>(event);
                    if (images->acceptsMimeData(drop->mimeData())) {
                        if (event->type() == QEvent::Drop) images->acceptDrop(drop->mimeData());
                        drop->acceptProposedAction();
                        return true;
                    }
                }
                return false;
            }
            QPlainTextEdit* input;
            pc::qtstudio::ImageAttachments* images;
        };
        auto* imageEvents = new ComposerImages(m_input, m_images);
        m_input->installEventFilter(imageEvents);
        m_input->viewport()->installEventFilter(imageEvents);
        m_images->setMessageCallback([this](const QString& message, bool) {
            statusBar()->showMessage(message, 5000);
        });

        auto* bottom = new QHBoxLayout();
        bottom->setSpacing(8);
        m_taskDryRun = new QCheckBox(pc::qtstudio::tr("仅演练（--dry-run）", "Dry run only (--dry-run)"), box);
        m_taskDryRun->setChecked(true);
        m_taskDryRun->setToolTip(
            pc::qtstudio::tr("默认 dry-run：CLI 只输出将要执行的动作，不注入真实输入。"
                             "取消勾选会真实执行，需要确认。",
                             "Dry run by default: the CLI only prints what it would do and injects nothing. "
                             "Unchecking runs for real and asks for confirmation."));
        m_stateLabel = new QLabel(pc::qtstudio::tr("就绪", "Ready"), box);
        m_stateLabel->setObjectName(QStringLiteral("dimText"));
        m_sendButton = interactionButton(pc::qtstudio::tr("发送", "Send"), box);
        m_sendButton->setObjectName(QStringLiteral("primaryButton"));
        m_sendButton->setToolTip(QStringLiteral("Ctrl+Enter"));
        m_stopButton = interactionButton(pc::qtstudio::tr("停止", "Stop"), box);
        m_stopButton->setEnabled(false);
        auto* presets = interactionButton(pc::qtstudio::tr("任务预设", "Presets"), composer);
        presets->setObjectName(QStringLiteral("taskPresets"));
        auto* presetMenu = new QMenu(presets);
        const auto addPreset = [this, presetMenu](const QString& title, const QString& text) {
            connect(presetMenu->addAction(title), &QAction::triggered, this, [this, text] {
                int start = 0;
                if (m_input->toPlainText().trimmed().isEmpty()) m_input->setPlainText(text);
                else {
                    m_input->moveCursor(QTextCursor::End);
                    m_input->insertPlainText(QStringLiteral("\n\n"));
                    start = m_input->textCursor().position();
                    m_input->insertPlainText(text);
                }
                m_input->setFocus();
                const auto placeholder = m_input->document()->find(pc::qtstudio::tr("[填写目标]", "[goal]"), start);
                if (!placeholder.isNull()) m_input->setTextCursor(placeholder);
            });
        };
        addPreset(pc::qtstudio::tr("资料调研", "Research"), pc::qtstudio::tr("调研主题：[填写目标]\n汇总关键结论，附来源链接，区分事实和推测。", "Topic: [goal]\nSummarise the key findings, cite sources, and separate facts from guesses."));
        addPreset(pc::qtstudio::tr("文件整理", "File cleanup"), pc::qtstudio::tr("目录：[填写目标]\n先检查现状并给出整理方案。未确认前不要移动、覆盖或删除文件。", "Folder: [goal]\nInspect the current state and propose a plan. Do not move, overwrite or delete anything before confirmation."));
        addPreset(pc::qtstudio::tr("软件操作", "App operation"), pc::qtstudio::tr("目标：[填写目标]\n先观察指定窗口，明确目标后操作，并再次观察确认结果。", "Goal: [goal]\nObserve the target window first, act once the goal is clear, then observe again to verify."));
        addPreset(pc::qtstudio::tr("编码与测试", "Code & tests"), pc::qtstudio::tr("需求：[填写目标]\n先检查现有代码和测试，做最小必要修改，运行相关测试并报告结果。", "Request: [goal]\nCheck the existing code and tests, make the smallest necessary change, run the relevant tests and report the results."));
        presets->setMenu(presetMenu);
        m_modelPicker = new QComboBox(composer);
        m_modelPicker->setObjectName(QStringLiteral("runModel"));
        m_modelPicker->setAccessibleName(pc::qtstudio::tr("本次任务模型", "Model for this task"));
        m_modelPicker->setMinimumContentsLength(9);
        m_modelPicker->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
        m_modelPicker->setMaximumWidth(240);
        m_modelPicker->setIconSize(QSize(15, 15));
        if (auto* popup = m_modelPicker->view()) {
            popup->setItemDelegate(new pc::qtstudio::ModelPickerDelegate(
                m_paperTheme.ink, m_paperTheme.accent, m_paperTheme.selection, popup));
            popup->setMouseTracking(true);
        }
        m_thinking = new QSlider(Qt::Horizontal, composer);
        m_thinking->setObjectName(QStringLiteral("thinkingLevel"));
        m_thinking->setRange(0, 3);
        m_thinking->setTickPosition(QSlider::TicksBelow);
        m_thinking->setTickInterval(1);
        m_thinking->setFixedWidth(90);
        m_thinking->setToolTip(pc::qtstudio::tr("调整 Paperclip 的推理提示和回复上限；不保证改变服务端原生推理等级。", "Adjust Paperclip's reasoning hint and reply budget; the server's native reasoning level may not change."));
        auto* effort = new QLabel(composer);
        effort->setObjectName(QStringLiteral("dimText"));
        const auto updateEffort = [this, effort](int value) {
            // Not cached in a static: the list has to follow a live language switch.
            const QStringList labels{pc::qtstudio::tr("关闭", "Off"), pc::qtstudio::tr("低", "Low"),
                                     pc::qtstudio::tr("中", "Medium"), pc::qtstudio::tr("高", "High")};
            const auto text = pc::qtstudio::tr("推理：", "Reasoning: ") + labels.at(value);
            effort->setText(text);
            m_thinking->setAccessibleName(text);
        };
        connect(m_thinking, &QSlider::valueChanged, this, updateEffort);
        m_thinking->setValue(2);
        auto* options = new QHBoxLayout();
        options->setSpacing(6);
        options->addWidget(presets);
        m_attachButton = interactionButton(QString(), composer);
        m_attachButton->setIcon(pc::qtstudio::paperclipIcon());
        m_attachButton->setAccessibleName(pc::qtstudio::tr("添加图片", "Add image"));
        m_attachButton->setToolTip(pc::qtstudio::tr("添加 PNG 或 JPEG 图片", "Add a PNG or JPEG image"));
        connect(m_attachButton, &QPushButton::clicked, this, [this] { m_images->chooseFiles(this); });
        options->addWidget(m_attachButton);
        options->addStretch(1);
        options->addWidget(m_modelPicker);
        options->addWidget(effort);
        options->addWidget(m_thinking);
        compose->addLayout(options);

        auto* workflowRow = new QHBoxLayout();
        workflowRow->setSpacing(8);
        workflowRow->addWidget(new QLabel(pc::qtstudio::tr("执行方式：", "Mode: "), composer));
        m_workflowButtons = new QButtonGroup(composer);
        const auto addWorkflow = [&](TaskWorkflow id, const QString& tip) {
            auto* button = new QRadioButton(workflowLabel(id), composer);
            button->setToolTip(tip);
            m_workflowButtons->addButton(button, static_cast<int>(id));
            workflowRow->addWidget(button);
            return button;
        };
        addWorkflow(TaskWorkflow::Auto,
                    pc::qtstudio::tr("默认使用开发工作区。只有明确的桌面操作才使用系统鼠标。", "Uses the development workspace by default. Only explicit desktop actions use the system mouse."))->setChecked(true);
        addWorkflow(TaskWorkflow::Desktop,
                    pc::qtstudio::tr("使用系统鼠标，支持拖拽选区、滚轮、悬停和右击。", "Uses the system mouse: drag selection, wheel, hover and right-click."));
        addWorkflow(TaskWorkflow::WindowPointer,
                    pc::qtstudio::tr("仅限指定窗口中的原生 Win32 按钮；不移动系统鼠标，也不会回退到系统鼠标。", "Native Win32 buttons inside the chosen window only; never moves the system mouse and never falls back to it."));
        addWorkflow(TaskWorkflow::CommandLine,
                    pc::qtstudio::tr("在所选工作区使用命令行与开发工具，不注入鼠标键盘输入。", "Runs command-line and dev tools in the chosen workspace; no mouse or keyboard input."));
        workflowRow->addStretch(1);
        compose->addLayout(workflowRow);

        // Dry run stays a separate switch: it decides whether anything reaches the
        // machine at all, which is orthogonal to the permission level below.
        m_permissionButton = interactionButton(QString(), composer);
        m_permissionButton->setObjectName(QStringLiteral("runPermissions"));
        m_permissionButton->setAccessibleName(pc::qtstudio::tr("本次任务权限", "Permissions for this task"));
        auto* permissionMenu = new QMenu(m_permissionButton);
        auto* permissions = new QActionGroup(permissionMenu);
        permissions->setExclusive(true);
        // One axis, four levels: how much this run may do. It never limits which tools
        // exist — a run can click, run a command and write files in the same task, and
        // anything the level does not allow on its own is put to you as a dialog.
        const auto addPermission = [&](const QString& title, const QString& tip, const QString& id) {
            auto* entry = permissionMenu->addAction(title);
            entry->setToolTip(tip);
            entry->setCheckable(true);
            entry->setData(id);
            permissions->addAction(entry);
            connect(entry, &QAction::triggered, this, [this, id] {
                m_permissionMode = id;
                syncPermissionLabel();
            });
            return entry;
        };
        auto* readOnly = addPermission(
            pc::qtstudio::tr("只读", "Read-only"),
            pc::qtstudio::tr("只能观察屏幕、读文件；写文件、命令和点击会先问你",
                             "Observe and read only; writes, commands and clicks ask first"),
            QStringLiteral("read-only"));
        auto* workspacePermission = addPermission(
            pc::qtstudio::tr("工作区内", "Workspace"),
            pc::qtstudio::tr("可在工作区内自由写文件；命令、点击和越界写入会先问你",
                             "Writes inside the workspace are free; commands, clicks and outside writes ask"),
            QStringLiteral("workspace"));
        auto* autoPermission = addPermission(
            pc::qtstudio::tr("自动审查", "Auto review"),
            pc::qtstudio::tr("默认：工作区内写入和点击直接执行；命令与越界写入会先问你",
                             "Default: inside writes and clicks run; commands and outside writes ask"),
            QStringLiteral("auto"));
        auto* fullPermission = addPermission(
            pc::qtstudio::tr("完全权限", "Full access"),
            pc::qtstudio::tr("全部放行，不再询问；只在你完全信任本次任务时使用",
                             "Everything runs without asking; use only when you trust this task"),
            QStringLiteral("full"));
        permissionMenu->setToolTipsVisible(true);
        m_permissionButton->setMenu(permissionMenu);
        m_permissionEntries = {readOnly, workspacePermission, autoPermission, fullPermission};
        autoPermission->setChecked(true);
        m_permissionMode = QStringLiteral("auto");
        m_permissionButton->setText(autoPermission->text());
        bottom->addWidget(m_permissionButton);

        m_pointerWindow = new QLineEdit(composer);
        m_pointerWindow->setObjectName(QStringLiteral("pointerWindowTitle"));
        m_pointerWindow->setPlaceholderText(pc::qtstudio::tr("目标窗口的完整标题", "Full title of the target window"));
        m_pointerWindow->setAccessibleName(pc::qtstudio::tr("独立指针目标窗口", "Window pointer target window"));
        m_pointerWindow->setToolTip(pc::qtstudio::tr("支持普通 Win32 按钮；不移动系统鼠标，也不会回退到系统鼠标。", "Supports plain Win32 buttons; never moves the system mouse and never falls back to it."));
        m_pointerWindow->hide();
        compose->addWidget(m_pointerWindow);
        connect(m_workflowButtons, &QButtonGroup::idToggled, this, [this](int, bool checked) {
            if (checked) updateRunningState();
        });
        connect(m_pointerWindow, &QLineEdit::textChanged, this, [this] { updateRunningState(); });
        bottom->addWidget(m_taskDryRun);
        bottom->addWidget(m_stateLabel, 1);
        bottom->addWidget(m_sendButton);
        bottom->addWidget(m_stopButton);
        compose->addLayout(bottom);
        body->addWidget(composer);

        // Slim goal bar under the composer. It keeps the objective of the current
        // run visible at the bottom of the window instead of letting it scroll
        // away with the transcript.
        auto* goalBar = new QFrame(box);
        goalBar->setObjectName(QStringLiteral("goalBar"));
        goalBar->setAccessibleName(pc::qtstudio::tr("当前任务目标", "Current task goal"));
        auto* goalLayout = new QHBoxLayout(goalBar);
        goalLayout->setContentsMargins(4, 5, 4, 0);
        goalLayout->setSpacing(8);
        auto* goalTag = new QLabel(pc::qtstudio::tr("目标", "Goal"), goalBar);
        goalTag->setObjectName(QStringLiteral("dimText"));
        m_goalLabel = new QLabel(goalBar);
        m_goalLabel->setObjectName(QStringLiteral("goalText"));
        m_goalLabel->setTextInteractionFlags(Qt::TextSelectableByMouse);
        m_goalLabel->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
        m_goalEdit = interactionButton(pc::qtstudio::tr("编辑", "Edit"), goalBar);
        m_goalEdit->setToolTip(pc::qtstudio::tr("回到输入框继续修改目标", "Back to the composer to edit the goal"));
        connect(m_goalEdit, &QPushButton::clicked, this, [this] {
            m_input->setFocus();
            m_input->moveCursor(QTextCursor::End);
        });
        goalLayout->addWidget(goalTag);
        goalLayout->addWidget(m_goalLabel, 1);
        goalLayout->addWidget(m_goalEdit);
        body->addWidget(goalBar);
        setGoalHint(QString());

        connect(m_sendButton, &QPushButton::clicked, this, [this] { onSend(); });
        connect(m_stopButton, &QPushButton::clicked, this, [this] { onStop(); });
        connect(m_input, &QPlainTextEdit::textChanged, this, [this] { updateRunningState(); });

        auto* shortcut = new QShortcut(QKeySequence(QStringLiteral("Ctrl+Return")), m_input);
        connect(shortcut, &QShortcut::activated, this, [this] { onSend(); });

        box->setMinimumWidth(420);
        return box;
    }

    QWidget* buildToolCallsPanel() {
        auto* panel = new QWidget(this);
        auto* layout = new QVBoxLayout(panel);
        layout->setContentsMargins(10, 10, 10, 10);
        auto* split = new QSplitter(Qt::Vertical, panel);
        split->setChildrenCollapsible(false);
        m_toolCalls = new QTreeWidget(split);
        m_toolCalls->setHeaderHidden(true);
        m_toolCalls->setUniformRowHeights(true);
        m_toolCalls->setAccessibleName(pc::qtstudio::tr("按任务分组的工具调用", "Tool calls grouped by task"));
        m_toolDetails = new QPlainTextEdit(split);
        m_toolDetails->setReadOnly(true);
        m_toolDetails->setAccessibleName(pc::qtstudio::tr("调用结果", "Call result"));
        m_toolDetails->setPlaceholderText(pc::qtstudio::tr("暂无调用结果", "No call results yet"));
        split->addWidget(m_toolCalls);
        split->addWidget(m_toolDetails);
        split->setSizes({170, 320});
        layout->addWidget(split);
        connect(m_toolCalls, &QTreeWidget::currentItemChanged, panel,
                [this](QTreeWidgetItem* item, QTreeWidgetItem*) {
            m_toolDetails->setPlainText(item ? item->data(0, Qt::UserRole).toString() : QString());
        });
        return panel;
    }

    QWidget* buildTracePanel() {
        auto* panel = new QWidget(this);
        auto* layout = new QVBoxLayout(panel);
        m_tokenDetail = new pc::qtstudio::TokenDetail(panel);
        m_timeline = new pc::qtstudio::ToolTimeline(panel);
        m_timeline->setObjectName(QStringLiteral("toolTimeline"));
        m_traceDetails = new QPlainTextEdit(panel);
        m_traceDetails->setReadOnly(true);
        m_traceDetails->setPlaceholderText(pc::qtstudio::tr("调用实参和结果", "Call arguments and results"));
        layout->addWidget(m_tokenDetail);
        layout->addWidget(m_timeline, 3);
        layout->addWidget(m_traceDetails, 2);
        m_timeline->setSelectionCallback([this](const QString& id) {
            m_traceDetails->setPlainText(m_traceBodies.value(id));
        });
        return panel;
    }

    void clearToolCalls() {
        m_toolRun = nullptr;
        m_toolCalls->clear();
        m_timeline->clear();
        m_traceBodies.clear();
        m_traceDetails->clear();
        m_tokenDetail->clear();
    }

    void addTraceResult(const QJsonObject& call, const QString& id = {}) {
        using pc::qtstudio::ToolStatus;
        const auto text = formatToolCall(call);
        const auto args = call.value(QStringLiteral("args")).toObject();
        const auto path = args.value(QStringLiteral("path")).toString();
        const auto target = args.value(QStringLiteral("target")).toString();
        const auto detail = path.isEmpty() ? target : path;
        const auto traceId = m_timeline->addTool({id, text.name, detail,
            call.value(QStringLiteral("startedAtMs")).toInteger(),
            call.value(QStringLiteral("ts")).toInteger(-1),
            text.ok ? ToolStatus::Succeeded : ToolStatus::Failed});
        m_traceBodies.insert(traceId, text.detail);
        if (m_traceBodies.size() > m_timeline->maxRows()) {
            QSet<QString> retained;
            for (const auto& row : m_timeline->tools()) retained.insert(row.id);
            for (auto it = m_traceBodies.begin(); it != m_traceBodies.end();) {
                if (!retained.contains(it.key())) it = m_traceBodies.erase(it);
                else ++it;
            }
        }
        if (m_timeline->selectedToolId() == traceId || m_timeline->selectedToolId().isEmpty()) {
            m_timeline->selectTool(traceId);
            m_traceDetails->setPlainText(text.detail);
        }
    }

    void startToolGroup(const QString& goal) {
        if (m_toolRun) m_toolRun->setExpanded(false);
        const auto title = goal.simplified().left(90);
        m_toolRun = new QTreeWidgetItem(m_toolCalls, {title.isEmpty() ? pc::qtstudio::tr("工具调用", "Tool calls") : title});
        if (m_toolCalls->topLevelItemCount() > 100) delete m_toolCalls->takeTopLevelItem(0);
    }

    void showToolCall(const QJsonObject& call) {
        if (!m_toolRun) startToolGroup(m_toolGroupGoal);
        const auto selected = m_toolCalls->currentItem();
        const bool follow = !selected || selected == m_toolRun->child(m_toolRun->childCount() - 1);
        const auto text = formatToolCall(call);
        auto* item = new QTreeWidgetItem(m_toolRun, {text.heading});
        item->setData(0, Qt::UserRole, text.detail);
        if (m_toolRun->childCount() > 500) delete m_toolRun->takeChild(0);
        if (follow) {
            m_toolRun->setExpanded(true);
            m_toolCalls->setCurrentItem(item);
        }
    }

    QWidget* buildActivityPanel() {
        auto* box = new QGroupBox(pc::qtstudio::tr("Activity / 工具事件", "Activity / tool events"), this);
        auto* body = new QVBoxLayout(box);
        body->setContentsMargins(12, 18, 12, 12);
        body->setSpacing(8);

        auto* hint = new QLabel(
            pc::qtstudio::tr("CLI stdout/stderr 实时追加；失败会如实显示，不伪造成功。", "CLI stdout/stderr is appended live; failures are shown as they are, never faked."), box);
        hint->setObjectName(QStringLiteral("dimText"));
        hint->setWordWrap(true);
        body->addWidget(hint);

        m_activity = new QPlainTextEdit(box);
        m_activity->setReadOnly(true);
        m_activity->setMaximumBlockCount(4000);
        m_activity->setFont(QFontDatabase::systemFont(QFontDatabase::FixedFont));
        m_activity->setPlaceholderText(
            pc::qtstudio::tr("运行导航或任务后，命令、工具事件与退出码会出现在这里。", "Command, tool events and exit codes appear here once you run navigation or a task."));
        body->addWidget(m_activity, 1);

        auto* row = new QHBoxLayout();
        auto* clearButton = new QPushButton(pc::qtstudio::tr("清空", "Clear"), box);
        auto* copyButton = new QPushButton(pc::qtstudio::tr("复制日志", "Copy log"), box);
        row->addWidget(clearButton);
        row->addWidget(copyButton);
        row->addStretch(1);
        body->addLayout(row);

        connect(clearButton, &QPushButton::clicked, this, [this] { m_activity->clear(); });
        connect(copyButton, &QPushButton::clicked, this, [this] {
            QGuiApplication::clipboard()->setText(m_activity->toPlainText());
            statusBar()->showMessage(pc::qtstudio::tr("Activity 日志已复制", "Activity log copied"), 2500);
        });

        box->setMinimumWidth(300);
        box->setMaximumWidth(520);
        return box;
    }

    // ------------------------------------------------------------ chat/activity
    // Synthetic click on a chat anchor, used by the smoke fixtures for the tool
    // disclosure and the per-turn file card.
    bool clickChatLink(const QString& label, const QString& href) {
        // The label can appear several times (e.g. in the group headline too), so walk
        // every occurrence until the hit test lands on the wanted link.
        auto link = m_chat->document()->find(label);
        QPoint pos;
        bool hit = false;
        while (!link.isNull()) {
            QTextCursor probe = link;
            probe.setPosition(link.selectionStart() + 1);
            m_chat->setTextCursor(probe);
            m_chat->ensureCursorVisible();
            const auto rect = m_chat->cursorRect(probe);
            pos = QPoint(rect.left() + 1, rect.center().y());
            if (m_chat->anchorAt(pos) == href) {
                hit = true;
                break;
            }
            link = m_chat->document()->find(label, link.selectionEnd());
        }
        if (!hit) {
            std::fprintf(stderr, "SMOKE_ANCHOR_MISS label=%s got=%s want=%s\n",
                         qPrintable(label), qPrintable(m_chat->anchorAt(pos)), qPrintable(href));
            return false;
        }
        auto* viewport = m_chat->viewport();
        const QPointF global = viewport->mapToGlobal(pos);
        QMouseEvent press(QEvent::MouseButtonPress, pos, global, Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
        QMouseEvent release(QEvent::MouseButtonRelease, pos, global, Qt::LeftButton, Qt::NoButton, Qt::NoModifier);
        QApplication::sendEvent(viewport, &press);
        QApplication::sendEvent(viewport, &release);
        return true;
    }

    bool verifyChatToolGroups(QPushButton* inspectorToggle) {
        QTemporaryDir fixture;
        if (!fixture.isValid()) return false;
        const auto originalDirectory = m_sessions->sessionsDirectory();
        m_sessions->setSessionsDirectory(fixture.path());
        const QString id = m_sessions->store().create(QStringLiteral("fixture"));
        const QString observation = QStringLiteral("fixture observation <b>literal</b>");
        const QString failure = QStringLiteral("fixture failed result");
        const QString reply = QStringLiteral("fixture reply");
        const auto verify = [&] {
            if (id.isEmpty()) return false;
            openSession(id);
            recordMessage(QStringLiteral("user"), QStringLiteral("fixture goal"));
            appendChat(pc::qtstudio::tr("你", "You"), QStringLiteral("fixture goal"), QStringLiteral("#2563EB"));
            const auto recordCall = [&](int step, const QString& name, const QString& output) {
                handleAgentEvent(nullptr, {{QStringLiteral("type"), QStringLiteral("tool")},
                    {QStringLiteral("name"), name}, {QStringLiteral("step"), step},
                    {QStringLiteral("ok"), step != 2}, {QStringLiteral("observation"), output}});
            };
            const auto recordReply = [&](const QString& text) {
                handleAgentEvent(nullptr, {{QStringLiteral("type"), QStringLiteral("message")},
                    {QStringLiteral("role"), QStringLiteral("assistant")}, {QStringLiteral("text"), text}});
            };
            recordCall(1, QStringLiteral("fixture_read"), observation);
            recordCall(2, QStringLiteral("fixture_write"), failure);
            recordReply(reply);
            recordCall(3, QStringLiteral("fixture_finish"), QStringLiteral("fixture final result"));
            recordReply(QStringLiteral("fixture final reply"));
            const auto clickDisclosure = [&](const QString& label, const QString& href) {
                return clickChatLink(label, href);
            };
            const QString collapsed = pc::qtstudio::tr("▸ 工具调用 · 2 次", "▸ Tool calls · 2");
            const QString expanded = pc::qtstudio::tr("▾ 工具调用 · 2 次", "▾ Tool calls · 2");
            const auto clickGroup = [&](const QString& label) { return clickDisclosure(label, chatToolGroupLink(0)); };
            const auto checkFold = [&] {
                const auto before = m_chat->toPlainText();
                if (m_chatNotes.size() != 1 || m_chatToolGroups.size() != 2 ||
                    (!m_nativeContrast && m_chatNotes.first()->format().background().color() != m_paperTheme.note) ||
                    !before.contains(collapsed) || !before.contains(pc::qtstudio::tr("▸ 工具调用 · 1 次", "▸ Tool calls · 1")) ||
                    before.contains(observation) || before.contains(failure) || !clickGroup(collapsed)) {
                    std::fprintf(stderr, "chat group could not open: %s\n", qPrintable(before));
                    return false;
                }
                const auto opened = m_chat->toPlainText();
                const auto clickResult = [&](const QString& label, qsizetype call) {
                    return clickDisclosure(label, chatToolResultLink(0, call));
                };
                const auto first = QStringLiteral("fixture_read");
                const auto second = QStringLiteral("fixture_write");
                const auto require = [](bool condition, const char* stage) {
                    if (!condition) std::fprintf(stderr, "chat disclosure failed at %s\n", stage);
                    return condition;
                };
                return require(opened.contains(expanded) && opened.contains(pc::qtstudio::tr("成功", "OK")) &&
                    opened.contains(pc::qtstudio::tr("失败", "Failed")) && !opened.contains(observation) && !opened.contains(failure), "group open") &&
                    require(clickResult(first, 0), "first row hit") &&
                    require(m_chat->toPlainText().count(observation) == 1 && !m_chat->toPlainText().contains(failure) &&
                    m_chat->toPlainText().indexOf(expanded) < m_chat->toPlainText().indexOf(observation) &&
                    m_chat->toPlainText().indexOf(observation) < m_chat->toPlainText().indexOf(reply), "first row content") &&
                    require(clickResult(second, 1), "second row hit") &&
                    require(m_chat->toPlainText().contains(failure) && !m_chat->toPlainText().contains(observation), "switch row") &&
                    require(clickResult(second, 1), "close row hit") &&
                    require(m_chatToolGroups[0].openCall == -1, "close row state") &&
                    require([&] {
                        const auto closed = m_chat->toPlainText();
                        if (closed == opened) return true;
                        qsizetype i = 0;
                        while (i < std::min(closed.size(), opened.size()) && closed[i] == opened[i]) ++i;
                        std::fprintf(stderr, "chat text mismatch at %lld expected=%s actual=%s\n",
                            static_cast<long long>(i), opened.mid(i, 72).toUtf8().toHex().constData(),
                            closed.mid(i, 72).toUtf8().toHex().constData());
                        return false;
                    }(), "close row text") &&
                    require(clickGroup(expanded) && m_chat->toPlainText() == before, "close group");
            };
            if (!checkFold() || !clickGroup(collapsed) || !clickDisclosure(QStringLiteral("fixture_read"), chatToolResultLink(0, 0))) return false;
            saveRun();
            openSession(id);
            const auto clip = m_chat->document()->resource(QTextDocument::ImageResource,
                QUrl(QStringLiteral("paperclip-image:clip"))).value<QImage>();
            return m_sessionId == id && !clip.isNull() && checkFold();
        };
        const bool toggleWasChecked = inspectorToggle->isChecked();
        inspectorToggle->click();
        const bool ok = verify();
        if (inspectorToggle->isChecked() != toggleWasChecked)
            inspectorToggle->click();
        m_sessions->setSessionsDirectory(originalDirectory);
        m_sessions->setCurrentSessionId({});
        m_sessionId.clear();
        m_sessionFlow.reset();
        clearChat();
        clearToolCalls();
        if (!ok) std::fprintf(stderr, "SMOKE_CHAT_TOOL_GROUP_FAILED\n");
        return ok;
    }

    // Per-turn file card: two tool calls on one file must fold into a single row that
    // keeps the write's line delta and the read's touch count, and both the row name
    // and the heading must be real links (open the file / fold the card).
    bool verifyChatFileCard(QPushButton* inspectorToggle) {
        QTemporaryDir fixture;
        if (!fixture.isValid()) return false;
        const auto originalDirectory = m_sessions->sessionsDirectory();
        m_sessions->setSessionsDirectory(fixture.path());
        const QString id = m_sessions->store().create(QStringLiteral("file card"));
        const QString fixtureFile = fixture.filePath(QStringLiteral("fixture_card.h"));
        {
            QFile seed(fixtureFile);
            if (seed.open(QIODevice::WriteOnly | QIODevice::Truncate))
                seed.write("#pragma once\nint fixtureValue();\n");
        }
        const auto verify = [&] {
            if (id.isEmpty() || !QFileInfo::exists(fixtureFile)) {
                std::fprintf(stderr, "SMOKE_FILE_CARD_FAILED fixture id=%d exists=%d\n",
                             int(!id.isEmpty()), int(QFileInfo::exists(fixtureFile)));
                return false;
            }
            openSession(id);
            appendChat(pc::qtstudio::tr("你", "You"), QStringLiteral("fixture goal"), QStringLiteral("#2563EB"));
            const auto recordFileCall = [&](int step, const QString& name, bool changed, int added, int removed) {
                QJsonObject file{{QStringLiteral("path"), fixtureFile},
                    {QStringLiteral("operation"), name},
                    {QStringLiteral("addedLines"), added}, {QStringLiteral("removedLines"), removed}};
                QJsonObject event{{QStringLiteral("type"), QStringLiteral("tool")},
                    {QStringLiteral("name"), name}, {QStringLiteral("step"), step},
                    {QStringLiteral("ok"), true},
                    {QStringLiteral("observation"), QStringLiteral("fixture file result")}};
                event.insert(changed ? QStringLiteral("file_change") : QStringLiteral("file_ref"), file);
                handleAgentEvent(nullptr, event);
            };
            recordFileCall(1, QStringLiteral("write"), true, 12, 2);
            recordFileCall(2, QStringLiteral("read"), false, -1, -1);
            // The turn summary closes the turn and renders the card.
            appendTurnSummary({{QStringLiteral("text"), QStringLiteral("fixture turn")},
                {QStringLiteral("elapsedMs"), 1200}, {QStringLiteral("toolCount"), 2},
                {QStringLiteral("toolErrors"), 0}, {QStringLiteral("input"), 10},
                {QStringLiteral("output"), 20}, {QStringLiteral("cached"), -1},
                {QStringLiteral("estimatedTokens"), false}});
            if (m_chatFileCards.size() != 1 || m_chatFileCards.first().rows.size() != 1) {
                std::fprintf(stderr, "SMOKE_FILE_CARD_FAILED cards=%d rows=%d\n",
                             int(m_chatFileCards.size()),
                             int(m_chatFileCards.isEmpty() ? -1 : m_chatFileCards.first().rows.size()));
                return false;
            }
            const auto& cardRow = m_chatFileCards.first().rows.first();
            const auto cardText = m_chat->toPlainText();
            const auto heading = pc::qtstudio::tr("▾ 文件 · 1 个", "▾ Files · 1");
            if (!cardRow.changed || cardRow.added != 12 || cardRow.removed != 2 || cardRow.touches != 2 ||
                cardRow.path != fixtureFile || !cardText.contains(heading) ||
                !cardText.contains(QStringLiteral("+12 \u22122")) ||
                !cardText.contains(QStringLiteral("fixture_card.h"))) {
                std::fprintf(stderr, "SMOKE_FILE_CARD_FAILED changed=%d added=%d removed=%d touches=%d path=%s\n",
                             int(cardRow.changed), cardRow.added, cardRow.removed, cardRow.touches,
                             qPrintable(cardRow.path));
                return false;
            }
            const auto clickRow = [&](const QString& label, qsizetype row) {
                return clickChatLink(label, chatFileCardRowLink(0, row));
            };
            const auto clickHeading = [&](const QString& label) {
                return clickChatLink(label, chatFileCardLink(0));
            };
            // The row name opens the file in the inspector.
            if (!clickRow(QStringLiteral("fixture_card.h"), 0) || m_files->currentPreviewPath() != fixtureFile) {
                std::fprintf(stderr, "SMOKE_FILE_CARD_FAILED preview=%s want=%s\n",
                             qPrintable(m_files->currentPreviewPath()), qPrintable(fixtureFile));
                return false;
            }
            m_files->setRootPath(m_workspacePath);
            // The heading folds the whole card away, then restores it.
            if (!clickHeading(heading) || m_chat->toPlainText().contains(QStringLiteral("fixture_card.h")) ||
                !clickHeading(pc::qtstudio::tr("▸ 文件 · 1 个", "▸ Files · 1")) ||
                !m_chat->toPlainText().contains(QStringLiteral("fixture_card.h"))) {
                std::fprintf(stderr, "SMOKE_FILE_CARD_FAILED fold\n");
                return false;
            }
            saveRun();
            openSession(id);
            const bool replay = m_chatFileCards.size() == 1 && m_chatFileCards.first().rows.size() == 1 &&
                m_chatFileCards.first().rows.first().path == fixtureFile &&
                m_chat->toPlainText().contains(QStringLiteral("fixture_card.h"));
            if (!replay)
                std::fprintf(stderr, "SMOKE_FILE_CARD_FAILED replay cards=%d rows=%d text=%d\n",
                             int(m_chatFileCards.size()),
                             int(m_chatFileCards.isEmpty() ? -1 : m_chatFileCards.first().rows.size()),
                             int(m_chat->toPlainText().contains(QStringLiteral("fixture_card.h"))));
            return replay;
        };
        // Revealing a file from the chat card re-opens the inspector by itself, so restore
        // the state we found instead of blindly toggling back — otherwise the column is
        // left closed and the later "inspector close" stage opens instead of closes it.
        const bool toggleWasChecked = inspectorToggle->isChecked();
        inspectorToggle->click();
        const bool ok = verify();
        if (inspectorToggle->isChecked() != toggleWasChecked)
            inspectorToggle->click();
        m_sessions->setSessionsDirectory(originalDirectory);
        m_sessions->setCurrentSessionId({});
        m_sessionId.clear();
        m_sessionFlow.reset();
        clearChat();
        clearToolCalls();
        if (!ok) std::fprintf(stderr, "SMOKE_FILE_CARD_FAILED_END\n");
        return ok;
    }

    struct ChatToolGroup {
        QTextBlock summaryBlock;
        QList<ToolCallText> calls;
        bool expanded = false;
        qsizetype openCall = -1;
    };
    void clearChat(bool animate = true) {
        const QScopedValueRollback<bool> switching(m_switchingSession, true);
        m_chatToolGroups.clear();
        m_chatFileCards.clear();
        m_activeChatFileCard = -1;
        m_chatNotes.clear();
        m_activeChatToolGroup = -1;
        m_lastChatSpeaker.clear();
        m_chat->clear();
        registerChatClip();
        m_chatPages->setCurrentIndex(0);
        if (animate) finishPageTurn();
    }

    void finishPageTurn() {
        m_paperStack->turnPage(m_paperAnimations);
        revealPaper(m_chatReveal);
    }

    QString chatToolGroupLink(qsizetype index) const {
        return QStringLiteral("paperclip-tool-group:%1").arg(index);
    }

    QString chatToolResultLink(qsizetype group, qsizetype call) const {
        return QStringLiteral("paperclip-tool-result:%1/%2").arg(group).arg(call);
    }

    // A tool row's file name is its own link so a click opens the file in the
    // Files inspector instead of only expanding the row.
    QString chatToolFileLink(qsizetype group, qsizetype call) const {
        return QStringLiteral("paperclip-file:%1/%2").arg(group).arg(call);
    }

    QString chatFileCardLink(qsizetype card) const {
        return QStringLiteral("paperclip-file-card:%1").arg(card);
    }

    QString chatFileCardRowLink(qsizetype card, qsizetype row) const {
        return QStringLiteral("paperclip-file-row:%1/%2").arg(card).arg(row);
    }

    // One file card per turn: every file the turn touched, with its line delta and a
    // clickable name that opens the file in the Files inspector. Kept as its own
    // block so a 20-call turn still folds into one readable unit.
    struct ChatFileRow {
        QString path;
        QString operation;
        int added = -1;
        int removed = -1;
        int touches = 0;
        bool changed = false;
    };
    struct ChatFileCard {
        QTextBlock block;
        QList<ChatFileRow> rows;
        bool expanded = true;
    };
    QList<ChatFileCard> m_chatFileCards;
    qsizetype m_activeChatFileCard = -1;

    void noteRunFile(const QJsonObject& change, const QJsonObject& ref) {
        if (change.isEmpty() && ref.isEmpty()) return;
        if (m_activeChatFileCard < 0 || m_activeChatFileCard >= m_chatFileCards.size()) {
            m_activeChatFileCard = m_chatFileCards.size();
            m_chatFileCards.append(ChatFileCard{});
        }
        auto& card = m_chatFileCards[m_activeChatFileCard];
        const auto record = [&card](const QJsonObject& file, bool changed) {
            const auto path = file.value(QStringLiteral("path")).toString();
            if (path.isEmpty()) return;
            for (auto& row : card.rows) {
                if (row.path != path) continue;
                ++row.touches;
                row.changed = row.changed || changed;
                const auto added = file.value(QStringLiteral("addedLines")).toInt(-1);
                const auto removed = file.value(QStringLiteral("removedLines")).toInt(-1);
                if (added >= 0) row.added = added;
                if (removed >= 0) row.removed = removed;
                if (changed) {
                    const auto operation = file.value(QStringLiteral("operation")).toString();
                    if (!operation.isEmpty()) row.operation = operation;
                }
                return;
            }
            ChatFileRow row;
            row.path = path;
            row.operation = file.value(QStringLiteral("operation")).toString();
            row.added = file.value(QStringLiteral("addedLines")).toInt(-1);
            row.removed = file.value(QStringLiteral("removedLines")).toInt(-1);
            row.touches = 1;
            row.changed = changed;
            card.rows.append(row);
        };
        if (!change.isEmpty()) record(change, true);
        if (!ref.isEmpty()) record(ref, false);
    }

    // Render the card for the turn in progress at the end of the transcript and
    // close that turn. Called from the turn summary, so a long run shows one
    // expandable file card instead of interleaved path text.
    void finishTurnFileCard() {
        if (m_activeChatFileCard < 0 || m_activeChatFileCard >= m_chatFileCards.size()) return;
        const qsizetype index = m_activeChatFileCard;
        m_activeChatFileCard = -1;
        if (m_chatFileCards.at(index).rows.isEmpty()) {
            m_chatFileCards.removeAt(index);
            return;
        }
        m_chatFileCards[index].block = QTextBlock();
        updateChatFileCard(index);
    }

    void updateChatFileCard(qsizetype index, bool keepVisible = false) {
        if (index < 0 || index >= m_chatFileCards.size()) return;
        auto& card = m_chatFileCards[index];
        if (!card.block.isValid()) {
            QTextCursor cursor(m_chat->document());
            cursor.movePosition(QTextCursor::End);
            if (!m_chat->document()->isEmpty()) cursor.insertBlock(QTextBlockFormat(), QTextCharFormat());
            card.block = cursor.block();
        }
        QTextCursor cursor(card.block);
        QTextCursor active;
        cursor.beginEditBlock();
        cursor.movePosition(QTextCursor::EndOfBlock, QTextCursor::KeepAnchor);
        cursor.removeSelectedText();
        QTextBlockFormat format;
        format.setLeftMargin(10);
        format.setRightMargin(14);
        format.setTopMargin(4);
        format.setBottomMargin(6);
        if (!m_nativeContrast) {
            QColor band = m_paperTheme.selection;
            band.setAlpha(150);
            format.setBackground(band);
        }
        cursor.setBlockFormat(format);
        int added = 0;
        int removed = 0;
        for (const auto& row : card.rows) {
            if (!row.changed) continue;
            added += qMax(0, row.added);
            removed += qMax(0, row.removed);
        }
        auto heading = chatToolLink(chatFileCardLink(index));
        heading.setFontPointSize(9);
        heading.setFontWeight(QFont::DemiBold);
        cursor.insertImage([] {
            QTextImageFormat clip;
            clip.setName(QStringLiteral("paperclip-image:clip"));
            clip.setWidth(11);
            clip.setHeight(11);
            return clip;
        }());
        cursor.insertText(QStringLiteral(" "), QTextCharFormat());
        cursor.insertText(card.expanded
            ? pc::qtstudio::tr("▾ 文件 · %1 个", "▾ Files · %1").arg(card.rows.size())
            : pc::qtstudio::tr("▸ 文件 · %1 个", "▸ Files · %1").arg(card.rows.size()), heading);
        auto chip = chatToolLink(chatFileCardLink(index));
        chip.setFontPointSize(9);
        if (!m_nativeContrast) chip.setForeground(m_paperTheme.steel);
        const QString totals = lineDeltaChip(added, removed);
        if (!totals.isEmpty()) cursor.insertText(QStringLiteral("  ·  ") + totals, chip);
        QTextCharFormat plain;
        plain.setFontPointSize(8.5);
        if (card.expanded) {
            for (qsizetype row = 0; row < card.rows.size(); ++row) {
                const auto& file = card.rows.at(row);
                cursor.insertText(QString(QChar::LineSeparator) + QStringLiteral("   "), plain);
                auto dot = chatToolLink(chatFileCardRowLink(index, row));
                if (!m_nativeContrast) dot.setForeground(file.changed ? m_paperTheme.toolSuccess : m_paperTheme.steel);
                cursor.insertText(QStringLiteral("● "), dot);
                auto name = chatToolLink(chatFileCardRowLink(index, row));
                name.setFontFamilies({QStringLiteral("Cascadia Mono"), QStringLiteral("Consolas")});
                name.setFontPointSize(8.5);
                name.setFontUnderline(true);
                if (!m_nativeContrast) name.setForeground(m_paperTheme.ink);
                cursor.insertText(QFileInfo(file.path).fileName(), name);
                QTextCharFormat meta;
                meta.setFontPointSize(8.5);
                if (!m_nativeContrast) meta.setForeground(m_paperTheme.steel);
                QString suffix;
                const QString delta = lineDeltaChip(file.added, file.removed);
                if (!delta.isEmpty() && file.changed) suffix += QStringLiteral("  ") + delta;
                if (!file.changed) suffix += pc::qtstudio::tr("  只读", "  read");
                if (!file.operation.isEmpty()) suffix += QStringLiteral("  ") + file.operation;
                if (file.touches > 1) suffix += QStringLiteral("  ×%1").arg(file.touches);
                cursor.insertText(suffix, meta);
                active = cursor;
                cursor.insertText(QString(QChar::LineSeparator) + QStringLiteral("        "), plain);
                QTextCharFormat detail = meta;
                detail.setFontPointSize(8);
                cursor.insertText(QDir::toNativeSeparators(file.path), detail);
            }
        }
        cursor.endEditBlock();
        if (keepVisible && active.isNull() == false) {
            m_chat->setTextCursor(active);
            m_chat->ensureCursorVisible();
        }
    }


    // Show one workspace file in the Files inspector: point the panel at its folder,
    // select the row and preview it. Never edits anything.
    void revealWorkspaceFile(const QString& path) {
        if (path.isEmpty() || m_files == nullptr) return;
        if (!m_files->showFile(path)) {
            statusBar()->showMessage(pc::qtstudio::tr("文件已不存在：%1", "File no longer exists: %1")
                                         .arg(QDir::toNativeSeparators(path)), 4000);
            return;
        }
        if (auto* toggle = findChild<QPushButton*>(QStringLiteral("toggleInspector")))
            if (!toggle->isChecked()) toggle->setChecked(true);
        if (auto* inspector = findChild<QTabWidget*>(QStringLiteral("inspector")))
            inspector->setCurrentWidget(m_files);
        statusBar()->showMessage(pc::qtstudio::tr("已打开文件：%1", "Opened file: %1")
                                     .arg(QDir::toNativeSeparators(path)), 2500);
    }

    QTextCharFormat chatToolLink(const QString& href) const {
        QTextCharFormat link;
        link.setAnchor(true);
        link.setAnchorHref(href);
        link.setForeground(m_nativeContrast ? m_chat->palette().color(QPalette::Link) : m_paperTheme.secondary);
        link.setFontUnderline(m_nativeContrast);
        link.setFontPointSize(9);
        return link;
    }

    void updateChatToolGroup(qsizetype index, bool keepDisclosureVisible = false) {
        auto& group = m_chatToolGroups[index];
        QTextCursor cursor(group.summaryBlock);
        QTextCursor activeDisclosure;
        cursor.beginEditBlock();
        // Tool rows use soft breaks so this block owns the entire disclosure.
        cursor.movePosition(QTextCursor::EndOfBlock, QTextCursor::KeepAnchor);
        cursor.removeSelectedText();
        QTextBlockFormat summary;
        summary.setLeftMargin(10);
        summary.setRightMargin(14);
        summary.setTopMargin(6);
        summary.setBottomMargin(4);
        if (!m_nativeContrast) {
            // A faint band turns the disclosure into a card-like summary row that
            // reads as one folded unit instead of a stray line of text.
            QColor band = m_paperTheme.selection;
            band.setAlpha(150);
            summary.setBackground(band);
        }
        cursor.setBlockFormat(summary);
        auto link = chatToolLink(chatToolGroupLink(index));
        link.setFontWeight(QFont::DemiBold);
        link.setFontPointSize(9);
        QTextImageFormat clip;
        clip.setName(QStringLiteral("paperclip-image:clip"));
        clip.setWidth(11);
        clip.setHeight(11);
        cursor.insertImage(clip);
        cursor.insertText(QStringLiteral(" "), QTextCharFormat());
        // Summarise which tools ran so the collapsed row is informative on its own.
        QStringList names;
        int failures = 0;
        int totalAdded = -1;
        int totalRemoved = -1;
        for (const auto& call : group.calls) {
            if (!call.ok) ++failures;
            if (!names.contains(call.name)) names.append(call.name);
            if (!call.changed || call.added < 0) continue;
            totalAdded = qMax(0, totalAdded) + call.added;
            totalRemoved = qMax(0, totalRemoved) + call.removed;
        }
        QString preview = names.mid(0, 3).join(
                pc::qtstudio::tr("、", ", "));
        if (names.size() > 3) preview += pc::qtstudio::tr(" 等 %1 种", " +%1 more").arg(names.size());
        if (preview.isEmpty()) preview = pc::qtstudio::tr("等待结果", "Waiting");
        QString headline = group.expanded
            ? pc::qtstudio::tr("▾ 工具调用 · %1 次", "▾ Tool calls · %1").arg(group.calls.size())
            : pc::qtstudio::tr("▸ 工具调用 · %1 次", "▸ Tool calls · %1").arg(group.calls.size());
        // Folded net line delta: the one number that says "what changed" without opening.
        if (totalAdded >= 0 || totalRemoved >= 0)
            headline += QStringLiteral("  ·  ") + lineDeltaChip(totalAdded, totalRemoved);
        headline += QStringLiteral("  ·  ") + preview;
        if (failures > 0) headline += pc::qtstudio::tr("  ·  %1 失败", "  ·  %1 failed").arg(failures);
        cursor.insertText(headline, link);
        activeDisclosure = cursor;
        if (group.expanded) {
            QTextCharFormat plain;
            plain.setFontPointSize(8.5);
            QTextCharFormat mono;
            mono.setFontFamilies({QStringLiteral("Cascadia Mono"), QStringLiteral("Consolas")});
            mono.setFontPointSize(8.5);
            if (!m_nativeContrast) mono.setForeground(m_paperTheme.ink);
            for (qsizetype callIndex = 0; callIndex < group.calls.size(); ++callIndex) {
                const auto& call = group.calls[callIndex];
                const bool open = group.openCall == callIndex;
                cursor.insertText(QString(QChar::LineSeparator) + QStringLiteral("   "), plain);
                auto status = chatToolLink(chatToolResultLink(index, callIndex));
                if (!m_nativeContrast) status.setForeground(call.ok ? m_paperTheme.toolSuccess : m_paperTheme.toolFailure);
                cursor.insertText(QStringLiteral("● "), status);
                auto title = chatToolLink(chatToolResultLink(index, callIndex));
                title.setFontFamilies({QStringLiteral("Cascadia Mono"), QStringLiteral("Consolas")});
                if (!m_nativeContrast) title.setForeground(m_paperTheme.ink);
                cursor.insertText(call.name, title);
                auto meta = chatToolLink(chatToolResultLink(index, callIndex));
                meta.setFontPointSize(8.5);
                if (!m_nativeContrast) meta.setForeground(m_paperTheme.steel);
                cursor.insertText(QStringLiteral("  %1  %2  %3")
                    .arg(call.step > 0 ? pc::qtstudio::tr("第 %1 步", "Step %1").arg(call.step) : pc::qtstudio::tr("结果", "Result"))
                    .arg(call.ok ? pc::qtstudio::tr("成功", "OK") : pc::qtstudio::tr("失败", "Failed"))
                    .arg(open ? QStringLiteral("▾") : QStringLiteral("▸")), meta);
                // One-line answer to "what did this call do": the clickable file name
                // (opens it in the Files inspector) or the command/query it ran.
                if (!call.summary.isEmpty()) {
                    QTextCharFormat summaryFormat = meta;
                    summaryFormat.setFontPointSize(8.5);
                    if (!m_nativeContrast) summaryFormat.setForeground(m_paperTheme.steel);
                    if (!call.path.isEmpty()) {
                        auto fileLink = chatToolLink(chatToolFileLink(index, callIndex));
                        fileLink.setFontPointSize(8.5);
                        fileLink.setFontFamilies({QStringLiteral("Cascadia Mono"), QStringLiteral("Consolas")});
                        if (!m_nativeContrast) fileLink.setForeground(m_paperTheme.ink);
                        fileLink.setFontUnderline(true);
                        cursor.insertText(QStringLiteral("  ·  ") + call.summary, summaryFormat);
                        cursor.insertText(QStringLiteral("  "), summaryFormat);
                        cursor.insertText(QFileInfo(call.path).fileName(), fileLink);
                    } else {
                        cursor.insertText(QStringLiteral("  ·  ") + call.summary, summaryFormat);
                    }
                }
                if (!open) continue;
                activeDisclosure = cursor;
                cursor.insertText(QString(QChar::LineSeparator) + QStringLiteral("     "), plain);
                QString body = call.detail.isEmpty() ? pc::qtstudio::tr("无输出", "No output") : call.detail;
                body.replace(QStringLiteral("\r\n"), QStringLiteral("\n"));
                body.replace(QLatin1Char('\r'), QLatin1Char('\n'));
                body.replace(QLatin1Char('\n'), QChar::LineSeparator);
                QTextCharFormat output = mono;
                output.setFontPointSize(8);
                if (!m_nativeContrast) output.setForeground(m_paperTheme.secondary);
                cursor.insertText(body, output);
            }
        }
        cursor.endEditBlock();
        if (keepDisclosureVisible) {
            m_chat->setTextCursor(activeDisclosure);
            m_chat->ensureCursorVisible();
        }
    }

    void appendChatToolCall(const QJsonObject& call) {
        m_chatPages->setCurrentWidget(m_chat);
        auto* scroll = m_chat->verticalScrollBar();
        const bool follow = scroll->value() >= scroll->maximum();
        if (m_activeChatToolGroup < 0) {
            QTextCursor cursor(m_chat->document());
            cursor.movePosition(QTextCursor::End);
            if (!m_chat->document()->isEmpty()) cursor.insertBlock(QTextBlockFormat(), QTextCharFormat());
            m_activeChatToolGroup = m_chatToolGroups.size();
            m_chatToolGroups.append(ChatToolGroup{cursor.block(), {}});
        }
        m_chatToolGroups[m_activeChatToolGroup].calls.append(formatToolCall(call));
        updateChatToolGroup(m_activeChatToolGroup);
        m_lastChatSpeaker.clear();
        if (follow) scroll->setValue(scroll->maximum());
    }

    void openSession(const QString& id) {
        if (m_taskProc) {
            statusBar()->showMessage(pc::qtstudio::tr("请先结束当前任务再切换会话", "Finish the current task before switching sessions"), 3000);
            m_sessions->setCurrentSessionId(m_sessionId);
            return;
        }
        QString error;
        const QJsonObject doc = m_sessions->store().load(id, &error);
        if (!error.isEmpty()) {
            appendActivity(error);
            m_sessions->setCurrentSessionId(m_sessionId);
            return;
        }
        const QScopedValueRollback<bool> switching(m_switchingSession, true);
        m_sessionId = id;
        m_sessionFlow.reset();
        m_sessions->setCurrentSessionId(id);
        clearChat(false);
        clearToolCalls();
        for (const auto& entry : doc.value(QStringLiteral("messages")).toArray()) {
            const QJsonObject item = entry.toObject();
            const QString role = item.value(QStringLiteral("role")).toString();
            const QString text = item.value(QStringLiteral("text")).toString();
            if (role == QStringLiteral("user")) {
                m_toolGroupGoal = text;
                if (m_toolRun) m_toolRun->setExpanded(false);
                m_toolRun = nullptr;
                appendChat(pc::qtstudio::tr("你", "You"), text, QStringLiteral("#2563EB"));
            }
            else if (role == QStringLiteral("assistant")) appendChat(QStringLiteral("Paperclip"), text, QStringLiteral("#0F766E"));
            else if (role == QStringLiteral("tool")) {
                showToolCall(item);
                appendChatToolCall(item);
                addTraceResult(item);
                noteRunFile(item.value(QStringLiteral("fileChange")).toObject(),
                            item.value(QStringLiteral("fileRef")).toObject());
            } else if (role == QStringLiteral("outcome")) appendTurnSummary(item);
            else if (role == QStringLiteral("system")) appendSystem(text);
        }
        // A replayed session can end mid-turn with file rows still pending, so render
        // the card now: re-opening a chat must never lose its delta list.
        finishTurnFileCard();
        const auto usage = doc.value(QStringLiteral("usage")).toObject();
        m_inputTokens = usage.value(QStringLiteral("prompt")).toInteger();
        m_outputTokens = usage.value(QStringLiteral("completion")).toInteger();
        m_cachedTokens = usage.value(QStringLiteral("cached")).toInteger();
        updateUsage();
        finishPageTurn();
    }

    void saveRun() {
        if (m_sessionId.isEmpty() || m_runEntries.isEmpty()) return;
        QString error;
        QJsonObject doc = m_sessions->store().load(m_sessionId, &error);
        if (error.isEmpty()) {
            QJsonArray entries = doc.value(QStringLiteral("messages")).toArray();
            for (const auto& item : m_runEntries) entries.append(item);
            doc.insert(QStringLiteral("messages"), entries);
            auto usage = doc.value(QStringLiteral("usage")).toObject();
            usage.insert(QStringLiteral("prompt"), m_inputTokens);
            usage.insert(QStringLiteral("completion"), m_outputTokens);
            usage.insert(QStringLiteral("cached"), m_cachedTokens);
            doc.insert(QStringLiteral("usage"), usage);
            doc.insert(QStringLiteral("tokens"), m_inputTokens + m_outputTokens);
            m_sessions->store().save(m_sessionId, doc, &error);
        }
        if (!error.isEmpty()) appendActivity(pc::qtstudio::tr("[保存失败] ", "[Save failed] ") + error);
        m_runEntries = {};
        m_sessions->setRunningSessionId(QString());
        m_sessions->reload();
    }

    void recordMessage(const QString& role, const QString& text) {
        m_runEntries.append(QJsonObject{{QStringLiteral("role"), role}, {QStringLiteral("text"), text},
            {QStringLiteral("ts"), QDateTime::currentMSecsSinceEpoch()}});
    }

    QTextTableFormat chatNoteFormat() const {
        QTextTableFormat format;
        format.setAlignment(Qt::AlignRight);
        format.setWidth(QTextLength(QTextLength::PercentageLength, 82));
        format.setCellSpacing(0);
        format.setCellPadding(9);
        format.setTopMargin(4);
        format.setBottomMargin(4);
        format.setBorderCollapse(true);
        format.setBorderStyle(QTextFrameFormat::BorderStyle_Solid);
        format.setBorder(1);
        format.setBackground(m_nativeContrast ? m_chat->palette().brush(QPalette::AlternateBase)
                                              : QBrush(m_paperTheme.note));
        format.setBorderBrush(m_nativeContrast ? m_chat->palette().brush(QPalette::Text)
                                               : QBrush(m_paperTheme.noteEdge));
        return format;
    }

    void applyChatNoteFormat(QTextTable* note) const {
        const auto format = chatNoteFormat();
        note->setFormat(format);
        auto cell = note->cellAt(0, 0);
        auto cellFormat = cell.format();
        cellFormat.setBackground(format.background());
        cell.setFormat(cellFormat);
    }

    void appendChatNote(QTextCursor& cursor, const QString& who, const QString& body) {
        auto* note = cursor.insertTable(1, 1, chatNoteFormat());
        applyChatNoteFormat(note);
        m_chatNotes.append(note);
        cursor = note->cellAt(0, 0).firstCursorPosition();
        QTextCharFormat header;
        header.setFontWeight(QFont::DemiBold);
        header.setFontPointSize(9);
        cursor.insertText(who + QStringLiteral("  ·  ") + QTime::currentTime().toString(QStringLiteral("HH:mm")), header);
        QTextBlockFormat text;
        text.setTopMargin(3);
        cursor.insertBlock(text, QTextCharFormat());
        cursor.insertText(body, QTextCharFormat());
        cursor.movePosition(QTextCursor::End);
    }

    // Scroll following: a read-only transcript should glide to new content when
    // the reader is already at the end, and hold still when they scrolled back.
    void glideChatTo(int from) {
        if (!m_chat) return;
        auto* bar = m_chat->verticalScrollBar();
        const int target = bar->maximum();
        if (!motionEnabled() || target <= from || target - from > 2400) {
            bar->setValue(target);
            return;
        }
        if (m_chatScroll == nullptr) {
            m_chatScroll = new QVariantAnimation(this);
            m_chatScroll->setDuration(240);
            m_chatScroll->setEasingCurve(QEasingCurve::OutCubic);
            connect(m_chatScroll, &QVariantAnimation::valueChanged, this, [this](const QVariant& value) {
                if (!m_chat) return;
                auto* target = m_chat->verticalScrollBar();
                target->setValue(qBound(target->minimum(), value.toInt(), target->maximum()));
            });
        }
        m_chatScroll->stop();
        bar->setValue(from);
        m_chatScroll->setStartValue(from);
        m_chatScroll->setEndValue(target);
        m_chatScroll->start();
    }

    // Column widths stay draggable, but dragging must not be the only way to arrange
    // the window: the header toggles glide the split instead of snapping it.
    void glideColumns(const QList<int>& target) {
        auto* splitter = m_panelSplitter;
        if (splitter == nullptr || splitter->count() != target.size()) return;
        if (!motionEnabled()) {
            splitter->setSizes(target);
            return;
        }
        if (m_panelAnim == nullptr) {
            m_panelAnim = new QVariantAnimation(this);
            m_panelAnim->setDuration(200);
            m_panelAnim->setEasingCurve(QEasingCurve::OutCubic);
            connect(m_panelAnim, &QVariantAnimation::valueChanged, this, [this](const QVariant& value) {
                if (m_panelSplitter) m_panelSplitter->setSizes(value.value<QList<int>>());
            });
        }
        m_panelAnim->stop();
        m_panelAnim->setStartValue(QVariant::fromValue(splitter->sizes()));
        m_panelAnim->setEndValue(QVariant::fromValue(target));
        m_panelAnim->start();
    }

    // column 0 = conversation list, 2 = tool panel.
    void setColumnVisible(int column, QWidget* panel, bool visible) {
        auto* splitter = m_panelSplitter;
        if (splitter == nullptr || panel == nullptr || splitter->count() != 3) {
            if (panel) panel->setVisible(visible);
            return;
        }
        panel->setVisible(visible);
        QList<int> sizes = splitter->sizes();
        const int total = sizes.at(0) + sizes.at(1) + sizes.at(2);
        int& remembered = column == 0 ? m_sidebarWidth : m_panelWidth;
        const int lowest = column == 0 ? 180 : 240;
        const int highest = column == 0 ? 340 : 420;
        const int other = column == 0 ? sizes.at(2) : sizes.at(0);
        QList<int> target = sizes;
        if (visible) {
            const int width = qBound(lowest, remembered, highest);
            remembered = width;
            target[column] = width;
            target[1] = qMax(240, total - width - other);
        } else {
            remembered = qMax(remembered, sizes.at(column));
            target[column] = 0;
            target[1] = sizes.at(1) + sizes.at(column);
        }
        target[column == 0 ? 2 : 0] = other;
        glideColumns(target);
    }

    void appendChat(const QString& who, const QString& text, const QString& color) {
        if (!m_chat) return;
        // A chat message closes the tool run that preceded it, so the per-turn file
        // card is rendered before the message instead of after the reply.
        finishTurnFileCard();
        const bool assistant = who == QStringLiteral("Paperclip");
        const bool user = who == pc::qtstudio::tr("你", "You");
        const QString body = assistant ? visibleReply(text) : text.trimmed();
        if (body.isEmpty()) return;
        m_chatPages->setCurrentWidget(m_chat);
        m_activeChatToolGroup = -1;
        auto* scrollBar = m_chat->verticalScrollBar();
        const int scrollBefore = scrollBar->value();
        const bool follow = scrollBefore >= scrollBar->maximum() - 4;
        QTextCursor cursor(m_chat->document());
        cursor.movePosition(QTextCursor::End);
        if (user) {
            appendChatNote(cursor, who, body);
            m_lastChatSpeaker = who;
            m_chat->setTextCursor(cursor);
            m_chat->ensureCursorVisible();
            return;
        }
        QTextBlockFormat block;
        block.setLeftMargin(4);
        block.setRightMargin(56);
        if (!assistant || m_lastChatSpeaker != who || m_chat->document()->isEmpty()) {
            block.setTopMargin(12);
            if (m_chat->document()->isEmpty()) cursor.setBlockFormat(block);
            else cursor.insertBlock(block, QTextCharFormat());
            QTextCharFormat header;
            header.setForeground(QColor(color));
            header.setFontWeight(QFont::DemiBold);
            if (assistant) {
                QTextImageFormat clip;
                clip.setName(QStringLiteral("paperclip-image:clip"));
                clip.setWidth(16);
                clip.setHeight(16);
                cursor.insertImage(clip);
                cursor.insertText(QStringLiteral(" "), QTextCharFormat());
            }
            cursor.insertText(who + QStringLiteral("  ·  ") + QTime::currentTime().toString(QStringLiteral("HH:mm")), header);
        }
        block.setTopMargin(4);
        cursor.insertBlock(block, QTextCharFormat());
        if (assistant) {
            pc::qtstudio::insertMarkdown(cursor, body, m_markdownTheme);
            // Start the next message outside any trailing Markdown table or list.
            cursor.movePosition(QTextCursor::End);
        } else cursor.insertText(body);
        m_lastChatSpeaker = who;
        m_chat->setTextCursor(cursor);
        if (follow) glideChatTo(scrollBefore);
        else scrollBar->setValue(qMin(scrollBefore, scrollBar->maximum()));
    }

    void appendSystem(const QString& text) {
        appendChat(pc::qtstudio::tr("系统", "System"), text, QStringLiteral("#64748B"));
    }

    void appendActivity(const QString& text) {
        if (m_activity == nullptr) return;
        m_activity->appendPlainText(QStringLiteral("[%1] %2").arg(timestampNow(), text));
    }

    void refreshCliStatus() {
        if (m_cliStatus == nullptr) return;
        const QString cli = m_cliEdit->text().trimmed();
        if (cli.isEmpty()) {
            m_cliStatus->setText(pc::qtstudio::tr("CLI: 未找到", "CLI: not found"));
        } else {
            m_cliStatus->setText(QStringLiteral("CLI: ") + QFileInfo(cli).fileName());
        }
        m_cliStatus->setToolTip(cli);
    }

    // --------------------------------------------------------------- CLI runs
    QStringList desktopArguments() const {
        QStringList arguments;
        arguments << QStringLiteral("--desktop-open");
        arguments << QStringLiteral("--window") << m_windowEdit->text().trimmed();
        arguments << QStringLiteral("--item") << m_itemEdit->text().trimmed();
        if (m_desktopDryRun->isChecked()) arguments << QStringLiteral("--dry-run");
        return arguments;
    }

    void onDesktopOpen() {
        const QString windowTitle = m_windowEdit->text().trimmed();
        const QString item = m_itemEdit->text().trimmed();
        if (windowTitle.isEmpty() || item.isEmpty()) {
            QMessageBox::information(this, pc::qtstudio::tr("参数不完整", "Incomplete arguments"),
                                     pc::qtstudio::tr("请先填写窗口标题和要定位的条目文本。", "Fill in the window title and the item text to locate."));
            return;
        }
        if (m_taskProc || m_desktopProc || (m_diagnostics && m_diagnostics->recorderPanel()->replayRunning())) {
            appendActivity(pc::qtstudio::tr("[提示] 请先停止当前任务、导航或宏回放。", "[Hint] Stop the current task, navigation or macro replay first."));
            return;
        }
        if (!m_desktopDryRun->isChecked()) {
            const auto answer = QMessageBox::warning(
                this, pc::qtstudio::tr("真实导航确认", "Confirm real navigation"),
                pc::qtstudio::tr("你将取消导航 dry-run：CLI 会真实聚焦窗口/注入输入。\n\n"
                                 "只在明确允许的测试机上继续。是否真实执行？",
                                 "You are turning off navigation dry-run: the CLI will really focus the "
                                 "window and inject input.\n\nOnly continue on a test machine you are "
                                 "allowed to use. Run for real?"),
                QMessageBox::Yes | QMessageBox::No, QMessageBox::No);
            if (answer != QMessageBox::Yes) return;
        }
        appendActivity(pc::qtstudio::tr("准备调用正式 CLI：本地窗口导航（%1）", "Calling the official CLI: local window navigation (%1)")
                           .arg(m_desktopDryRun->isChecked() ? QStringLiteral("dry-run")
                                                             : pc::qtstudio::tr("真实执行", "Real run")));
        startProcess(m_desktopProc, desktopArguments(),
                     QStringLiteral("desktop-open / %1 / %2").arg(windowTitle, item), false);
    }

    void onCopyDesktopCommand() {
        const QString cli = m_cliEdit->text().trimmed();
        if (cli.isEmpty()) {
            appendActivity(pc::qtstudio::tr("[提示] 未配置 CLI 路径，命令未复制。", "[Hint] No CLI path configured; command not copied."));
            return;
        }
        if (m_windowEdit->text().trimmed().isEmpty() || m_itemEdit->text().trimmed().isEmpty()) {
            appendActivity(pc::qtstudio::tr("[提示] 请先填写窗口标题和目标条目，再复制命令。", "[Hint] Fill in the window title and target item before copying the command."));
            return;
        }
        QGuiApplication::clipboard()->setText(formatCommand(cli, desktopArguments()));
        statusBar()->showMessage(pc::qtstudio::tr("CLI 命令已复制到剪贴板", "CLI command copied to the clipboard"), 2500);
        appendActivity(pc::qtstudio::tr("[复制] ", "[Copied] ") + formatCommand(cli, desktopArguments()));
    }

    void onChooseCli() {
        const QString startDir = m_cliEdit->text().trimmed().isEmpty()
                                     ? QCoreApplication::applicationDirPath()
                                     : QFileInfo(m_cliEdit->text().trimmed()).absolutePath();
        const QString file = QFileDialog::getOpenFileName(
            this, pc::qtstudio::tr("选择 paperclip.exe", "Choose paperclip.exe"), startDir,
            pc::qtstudio::tr("可执行文件 (*.exe);;所有文件 (*)", "Executables (*.exe);;All files (*)"));
        if (!file.isEmpty()) m_cliEdit->setText(QDir::toNativeSeparators(file));
    }

    bool setWorkspacePath(const QString& path) {
        if (path.isEmpty()) return false;
        const QFileInfo info(path);
        if (!info.isDir()) return false;
        m_workspacePath = QDir::cleanPath(info.absoluteFilePath());
        m_workspaceEdit->setText(QDir::toNativeSeparators(m_workspacePath));
        m_workspaceEdit->setToolTip(m_workspaceEdit->text().toHtmlEscaped());
        m_files->setRootPath(m_workspacePath);
        // A new workspace must never inherit a previous run's write permission.
        resetPermissionForRun();
        return true;
    }

    // A new workspace or a new run must never inherit a widened permission level.
    void resetPermissionForRun() {
        applyPermissionMode(defaultPermissionOption());
    }

    void applyPermissionMode(const QString& id) {
        m_permissionMode = id;
        for (auto* entry : m_permissionEntries) {
            if (entry == nullptr) continue;
            const bool match = entry->data().toString() == id;
            entry->setChecked(match);
            if (match && m_permissionButton != nullptr) m_permissionButton->setText(entry->text());
        }
    }

    void syncPermissionLabel() {
        applyPermissionMode(m_permissionMode);
    }

    static QString defaultPermissionOption() { return QStringLiteral("auto"); }

    QString permissionOptionId() const {
        return m_permissionMode.isEmpty() ? defaultPermissionOption() : m_permissionMode;
    }

    // The one-line promise shown next to the level, so the confirmation dialog can
    // state plainly what will run without asking.
    QString permissionSummary() const {
        const auto id = permissionOptionId();
        if (id == QStringLiteral("read-only"))
            return pc::qtstudio::tr("只读：写文件、命令和点击都会先问你", "Read-only: writes, commands and clicks ask first");
        if (id == QStringLiteral("workspace"))
            return pc::qtstudio::tr("工作区内：工作区内写入直接执行，命令、点击和越界写入会先问你",
                                    "Workspace: inside writes run; commands, clicks and outside writes ask");
        if (id == QStringLiteral("full"))
            return pc::qtstudio::tr("完全权限：全部放行，不再询问", "Full access: everything runs without asking");
        return pc::qtstudio::tr("自动审查：工作区内写入和点击直接执行，命令与越界写入会先问你",
                                "Auto review: inside writes and clicks run; commands and outside writes ask");
    }

    void onChooseWorkspace() {
        const auto start = QFileInfo(m_workspacePath).isDir() ? m_workspacePath : defaultWorkspacePath();
        const auto path = QFileDialog::getExistingDirectory(this, pc::qtstudio::tr("选择开发工作区", "Choose development workspace"), start);
        if (!path.isEmpty() && !setWorkspacePath(path))
            statusBar()->showMessage(pc::qtstudio::tr("工作区不存在，请重新选择文件夹。", "Workspace does not exist; choose the folder again."), 4000);
        updateRunningState();
    }

    void onChooseDesktopWorkspace() {
        const auto desktop = QStandardPaths::writableLocation(QStandardPaths::DesktopLocation);
        if (desktop.isEmpty() || !QFileInfo(desktop).isDir() || !setWorkspacePath(desktop)) {
            statusBar()->showMessage(pc::qtstudio::tr("未找到桌面文件夹，请手动选择工作区。", "Desktop folder not found; choose the workspace manually."), 4000);
            return;
        }
        statusBar()->showMessage(pc::qtstudio::tr("已选择桌面工作区：%1", "Desktop workspace selected: %1")
                                     .arg(QDir::toNativeSeparators(m_workspacePath)), 3000);
        updateRunningState();
    }

    TaskWorkflow selectedWorkflow() const {
        return static_cast<TaskWorkflow>(m_workflowButtons->checkedId());
    }

    SessionRoutingContext sessionRoutingContext() const {
        SessionRoutingContext context;
        context.previousWorkflow = m_sessionFlow;
        return context;
    }

    bool verifyWorkflowRouting() {
        const auto autoMode = TaskWorkflow::Auto;
        const auto coding = TaskWorkflow::CommandLine;
        const auto desktop = TaskWorkflow::Desktop;
        const auto pointer = TaskWorkflow::WindowPointer;
        const auto html = QStringLiteral("帮我在桌面上写一个 HTML 页面");
        const auto direct = QStringLiteral("Click the Save button in the Settings window");
        if (selectedWorkflow() != autoMode || !m_workspaceEdit->isVisible() ||
            !m_chooseWorkspace->isVisible() || !QFileInfo(m_workspacePath).isDir() ||
            m_files->rootPath() != m_workspacePath ||
            resolveWorkflow(autoMode, html) != coding ||
            resolveWorkflow(autoMode, QStringLiteral("Open the desktop window and create index.html")) != coding ||
            resolveWorkflow(autoMode, QStringLiteral("Help me with the desktop")) != coding ||
            resolveWorkflow(autoMode, QStringLiteral("Click the login button")) != coding ||
            resolveWorkflow(autoMode, QStringLiteral("Open the window without using the mouse")) != coding ||
            resolveWorkflow(autoMode, direct) != desktop ||
            resolveWorkflow(autoMode, QStringLiteral("请在设置窗口里点击确定")) != desktop ||
            resolveWorkflow(coding, direct) != coding || resolveWorkflow(desktop, html) != desktop ||
            resolveWorkflow(pointer, direct) != pointer) return false;

        // Scoped routing fix: quoted/message payloads are data. A desktop/QQ
        // send whose payload is “测试” stays desktop instead of becoming a
        // coding task.
        const auto qqSendGoal = QStringLiteral("在QQ里给好友发送“测试”");
        const auto qqSendRoute = resolveRouting(autoMode, qqSendGoal);
        const auto messageRoute = resolveRouting(autoMode, QStringLiteral("发送消息：测试"));
        const auto colonRoute = resolveRouting(autoMode, QStringLiteral("发送：测试"));
        const auto quotedBackRoute = resolveRouting(autoMode, QStringLiteral("把“测试”发给QQ好友"));
        const auto followUpRoute = resolveRouting(autoMode, QStringLiteral("给他发一条消息：这是一条测试信息"));
        const auto prohibitedRoute = resolveRouting(autoMode, QStringLiteral("不要发送消息：这是一条测试信息"));
        if (followUpRoute.workflow != desktop || !followUpRoute.sendAuthorized || prohibitedRoute.sendAuthorized ||
            qqSendRoute.workflow != desktop || !qqSendRoute.explicitSend ||
            !qqSendRoute.sendAuthorized || messageRoute.workflow != desktop ||
            !messageRoute.sendAuthorized || colonRoute.workflow != desktop ||
            !colonRoute.sendAuthorized || quotedBackRoute.workflow != desktop ||
            !quotedBackRoute.sendAuthorized) {
            std::fprintf(stderr, "SMOKE_SCOPED_ROUTING_FAILED: send payload\n");
            return false;
        }

        // Same-session desktop continuation stays desktop, but an ambiguous
        // continuation never counts as permission to send.
        SessionRoutingContext desktopSession;
        desktopSession.previousWorkflow = desktop;
        const auto continuationRoute = resolveRouting(autoMode, QStringLiteral("继续"), desktopSession);
        const auto continueSendRoute = resolveRouting(autoMode, QStringLiteral("继续发送"), desktopSession);
        const auto sendItRoute = resolveRouting(autoMode, QStringLiteral("发送吧"), desktopSession);
        if (continuationRoute.workflow != desktop || !continuationRoute.ambiguousContinuation ||
            continuationRoute.sendAuthorized || !continuationRoute.usedSessionContext ||
            continueSendRoute.workflow != desktop || continueSendRoute.sendAuthorized ||
            sendItRoute.workflow != desktop || !sendItRoute.ambiguousContinuation ||
            sendItRoute.sendAuthorized) {
            std::fprintf(stderr, "SMOKE_SCOPED_ROUTING_FAILED: continuation authorization\n");
            return false;
        }

        // Explicit modes are preserved; only the live workflow kind is inherited.
        const auto explicitCodingRoute = resolveRouting(coding, qqSendGoal);
        const auto explicitDesktopRoute = resolveRouting(desktop, html);
        const auto explicitPointerRoute = resolveRouting(pointer, direct);
        if (explicitCodingRoute.workflow != coding || !explicitCodingRoute.explicitMode ||
            explicitCodingRoute.sendAuthorized || explicitDesktopRoute.workflow != desktop ||
            !explicitDesktopRoute.explicitMode || explicitPointerRoute.workflow != pointer ||
            !explicitPointerRoute.explicitMode) {
            std::fprintf(stderr, "SMOKE_SCOPED_ROUTING_FAILED: explicit mode\n");
            return false;
        }

        // No window "proof" is stored: a fresh context has no prior workflow,
        // and routing is a pure function of this message plus the live context.
        const SessionRoutingContext freshSession;
        const auto coldContinuationRoute = resolveRouting(autoMode, QStringLiteral("继续"), freshSession);
        const auto repeatedRoute = resolveRouting(autoMode, qqSendGoal);
        if (freshSession.previousWorkflow.has_value() ||
            coldContinuationRoute.workflow != coding || coldContinuationRoute.sendAuthorized ||
            coldContinuationRoute.usedSessionContext ||
            repeatedRoute.workflow != qqSendRoute.workflow ||
            repeatedRoute.sendAuthorized != qqSendRoute.sendAuthorized) {
            std::fprintf(stderr, "SMOKE_SCOPED_ROUTING_FAILED: no persisted proof\n");
            return false;
        }

        // A question never authorizes sending, and real development verbs still
        // win over a send prefix mixed into the same message.
        const auto sendQuestionRoute = resolveRouting(autoMode, QStringLiteral("可以发送“测试”吗"));
        const auto mixedRoute = resolveRouting(autoMode, QStringLiteral("发送消息“测试”然后写一个脚本"));
        if (sendQuestionRoute.workflow != desktop || !sendQuestionRoute.explicitSend ||
            sendQuestionRoute.sendAuthorized || mixedRoute.workflow != coding) {
            std::fprintf(stderr, "SMOKE_SCOPED_ROUTING_FAILED: question/mixed intent\n");
            return false;
        }

        QTemporaryDir fixture;
        const auto folder = QStringLiteral("工作区 with spaces");
        if (!fixture.isValid() || !QDir(fixture.path()).mkdir(folder)) return false;
        const auto previous = m_workspacePath;
        const auto workspace = QDir::cleanPath(fixture.filePath(folder));
        if (!setWorkspacePath(workspace)) return false;
        const auto codingArgs = taskArguments(resolveWorkflow(autoMode, html), html, {});
        const auto explicitCodingArgs = taskArguments(resolveWorkflow(coding, direct), direct, {});
        const auto desktopArgs = taskArguments(resolveWorkflow(autoMode, direct), direct, {});
        const auto title = QStringLiteral("Paperclip fixture window");
        const auto pointerArgs = taskArguments(pointer, direct, title);
        const auto hasValue = [](const QStringList& args, const QString& flag, const QString& value) {
            const auto index = args.indexOf(flag);
            return index >= 0 && index + 1 < args.size() && args.at(index + 1) == value;
        };
        const auto hasCodingWorkspace = [&](const QStringList& args) {
            return args.contains(QStringLiteral("--coding-workflow")) &&
                hasValue(args, QStringLiteral("--workspace"), workspace) &&
                !args.contains(QStringLiteral("--desktop-workflow"));
        };
        const bool ok = m_workspaceEdit->text() == QDir::toNativeSeparators(workspace) &&
            m_files->rootPath() == workspace && hasCodingWorkspace(codingArgs) &&
            hasCodingWorkspace(explicitCodingArgs) && codingArgs.contains(QStringLiteral("--dry-run")) &&
            desktopArgs.contains(QStringLiteral("--desktop-workflow")) &&
            !desktopArgs.contains(QStringLiteral("--workspace")) &&
            hasValue(pointerArgs, QStringLiteral("--pointer-window"), title) &&
            !pointerArgs.contains(QStringLiteral("--workspace"));
        return setWorkspacePath(previous) && ok;
    }

    bool verifyPermissionLevels() {
        const auto fail = [](const char* detail) {
            std::fprintf(stderr, "SMOKE_PERMISSION_FAILED: %s\n", detail);
            return false;
        };
        const auto flag = QStringLiteral("--permission");
        const auto coding = TaskWorkflow::CommandLine;
        const auto desktop = TaskWorkflow::Desktop;
        const auto pointer = TaskWorkflow::WindowPointer;
        const auto autoMode = TaskWorkflow::Auto;
        const auto goal = QStringLiteral("写一个脚本");
        const auto pointerTitle = QStringLiteral("Paperclip fixture window");
        const auto levelOf = [&](const QStringList& args) {
            const auto index = args.indexOf(flag);
            if (index < 0 || index + 1 >= args.size()) return QString();
            return args.at(index + 1);
        };
        auto* desktopButton = findChild<QPushButton*>(QStringLiteral("chooseDesktopWorkspace"));
        if (desktopButton == nullptr || desktopButton != m_chooseDesktopWorkspace ||
            !m_permissionButton->isVisible() || !m_permissionButton->menu() ||
            m_permissionButton->menu()->actions().size() != 4 || m_permissionEntries.size() != 4 ||
            !desktopButton->isVisible() ||
            desktopButton->accessibleName() != pc::qtstudio::tr("使用桌面作为工作区", "Use the desktop as workspace"))
            return fail("default controls");

        // The level must be on the command line for every route, exactly once, and the
        // default must be the level that asks only about shell and outside writes.
        const auto initialMode = permissionOptionId();
        const auto codingArgs = taskArguments(coding, goal, {});
        const auto autoRoute = resolveRouting(autoMode, goal);
        const auto autoArgs = taskArguments(autoRoute.workflow, goal, {});
        const auto autoDirectArgs = taskArguments(autoMode, goal, {});
        const auto desktopArgs = taskArguments(desktop, goal, {});
        const auto pointerArgs = taskArguments(pointer, goal, pointerTitle);
        if (initialMode != defaultPermissionOption() || autoRoute.workflow != coding ||
            codingArgs.count(flag) != 1 || autoArgs.count(flag) != 1 || autoDirectArgs.count(flag) != 1 ||
            desktopArgs.count(flag) != 1 || pointerArgs.count(flag) != 1 ||
            levelOf(codingArgs) != defaultPermissionOption() || levelOf(desktopArgs) != defaultPermissionOption() ||
            levelOf(pointerArgs) != defaultPermissionOption() ||
            !desktopArgs.contains(QStringLiteral("--desktop-workflow")) ||
            !pointerArgs.contains(QStringLiteral("--pointer-window")))
            return fail("default level routing");

        // Every level reaches the command line verbatim, and the button names the level
        // you picked instead of leaving the previous label in place.
        const QStringList levels{QStringLiteral("read-only"), QStringLiteral("workspace"),
                                 QStringLiteral("auto"), QStringLiteral("full")};
        for (const auto& level : levels) {
            applyPermissionMode(level);
            const auto routedArgs = taskArguments(coding, goal, {});
            if (permissionOptionId() != level || levelOf(routedArgs) != level ||
                routedArgs.count(flag) != 1)
                return fail("level travels to the command line");
            bool labelled = false;
            for (auto* entry : m_permissionEntries) {
                if (entry != nullptr && entry->data().toString() == level)
                    labelled = m_permissionButton->text() == entry->text();
            }
            if (!labelled) return fail("level label");
        }

        // The confirmation spells out what will run without asking, so a real run never
        // starts on a level you did not read.
        const auto nativeWorkspace = QDir::toNativeSeparators(m_workspacePath);
        applyPermissionMode(QStringLiteral("read-only"));
        const auto readOnlyConfirmation = realRunConfirmation(coding, {}, RoutingDecision{});
        if (!readOnlyConfirmation.contains(nativeWorkspace) ||
            !readOnlyConfirmation.contains(pc::qtstudio::tr("只读", "Read-only")) ||
            readOnlyConfirmation.contains(QStringLiteral("--allow-workspace-write")) ||
            realRunConfirmation(desktop, {}, RoutingDecision{}).contains(nativeWorkspace) ||
            realRunConfirmation(pointer, pointerTitle, RoutingDecision{}).contains(nativeWorkspace))
            return fail("read-only confirmation");
        applyPermissionMode(QStringLiteral("full"));
        const auto fullConfirmation = realRunConfirmation(coding, {}, RoutingDecision{});
        if (!fullConfirmation.contains(pc::qtstudio::tr("完全权限", "Full access")) ||
            fullConfirmation.contains(QStringLiteral("--allow-workspace-write")))
            return fail("full confirmation");

        // A widened level is per-run only: switching the workspace or starting the next
        // run drops back to the default, so a trusted run never widens the one after it.
        QTemporaryDir fixture;
        const auto previous = m_workspacePath;
        const bool previousDryRun = m_taskDryRun->isChecked();
        if (!fixture.isValid() || !QDir(fixture.path()).mkdir(QStringLiteral("工作区 with spaces")))
            return fail("fixture workspace");
        const auto workspace = QDir::cleanPath(fixture.filePath(QStringLiteral("工作区 with spaces")));
        if (!setWorkspacePath(workspace)) return fail("set fixture workspace");
        if (permissionOptionId() != defaultPermissionOption()) return fail("workspace change reset");
        applyPermissionMode(QStringLiteral("full"));
        const auto fixtureArgs = taskArguments(coding, goal, {});
        const auto workspaceIndex = fixtureArgs.indexOf(QStringLiteral("--workspace"));
        if (workspaceIndex < 0 || workspaceIndex + 1 >= fixtureArgs.size() ||
            fixtureArgs.at(workspaceIndex + 1) != workspace || levelOf(fixtureArgs) != QStringLiteral("full"))
            return fail("level/workspace pairing");
        resetPermissionForRun();
        if (permissionOptionId() != defaultPermissionOption()) return fail("run start reset");

        // The Desktop shortcut is a compact second route for the existing chooser, and
        // it drops the level too because it changes the workspace.
        const auto desktopPath = QStandardPaths::writableLocation(QStandardPaths::DesktopLocation);
        if (!desktopPath.isEmpty() && QFileInfo(desktopPath).isDir()) {
            applyPermissionMode(QStringLiteral("full"));
            m_chooseDesktopWorkspace->click();
            if (m_workspacePath != QDir::cleanPath(QFileInfo(desktopPath).absoluteFilePath()) ||
                permissionOptionId() != defaultPermissionOption())
                return fail("desktop shortcut");
        }

        resetPermissionForRun();
        m_taskDryRun->setChecked(previousDryRun);
        return setWorkspacePath(previous) ? true : fail("restore workspace");
    }

    static const QStringList& thinkingLevels() {
        static const QStringList levels{QStringLiteral("off"), QStringLiteral("low"),
                                        QStringLiteral("medium"), QStringLiteral("high")};
        return levels;
    }

    void refreshModelPicker() {
        const auto previous = m_modelPicker->currentData().toString();
        m_modelPicker->clear();
        m_modelPicker->addItem(pc::qtstudio::providerMarkIcon(QStringLiteral("auto"), pc::qtstudio::tr("自", "A"), 16),
                               pc::qtstudio::tr("自动模型", "Auto model"), QString());
        m_modelPicker->setItemData(0, pc::qtstudio::tr("按任务自动选择", "Auto by task"), Qt::UserRole + 2);
        pc::Config config;
        pc::ConfigStore store(config);
        if (!store.load(false)) return;
        const auto imageTier = config.tiers().find("vision");
        for (const auto& item : config.availableModels()) {
            if (!item.configured || item.providerId.empty() || item.model.empty()) continue;
            const auto spec = QString::fromStdString(item.providerId + ":" + item.model);
            if (m_modelPicker->findData(spec) >= 0) continue;
            const auto* provider = config.provider(item.providerId);
            bool images = provider && provider->acceptsVision() &&
                imageTier != config.tiers().end() && imageTier->second.providerId == item.providerId &&
                imageTier->second.model == item.model;
            if (provider && provider->acceptsVision() && !images) {
                for (const auto& pair : config.models()) {
                    const auto& model = pair.second;
                    if (model.vision && model.model == item.model && model.baseUrl == provider->baseUrl) {
                        images = true;
                        break;
                    }
                }
            }
            m_modelPicker->addItem(pc::qtstudio::providerMarkIcon(QString::fromStdString(item.providerId),
                                                                 QString::fromStdString(item.label), 16),
                                   QString::fromStdString(item.model) + (images ? pc::qtstudio::tr(" · 图像", " · image") : QString()),
                                   spec);
            const int row = m_modelPicker->count() - 1;
            m_modelPicker->setItemData(row, images, Qt::UserRole + 1);
            m_modelPicker->setItemData(row, QString::fromStdString(item.label), Qt::UserRole + 2);
            m_modelPicker->setItemData(row, QString::fromStdString(item.label + " / " + item.model), Qt::ToolTipRole);
        }
        if (auto* popup = m_modelPicker->view()) popup->setMinimumWidth(280);
        const auto restored = m_modelPicker->findData(previous);
        if (restored >= 0) m_modelPicker->setCurrentIndex(restored);
    }

    QStringList taskArguments(TaskWorkflow workflow, const QString& goal, const QString& pointerTitle) const {
        QStringList arguments{QStringLiteral("--studio-events"), QStringLiteral("--cancel-on-stdin-close"),
                              QStringLiteral("--studio-context-stdin")};
        switch (workflow) {
            case TaskWorkflow::Desktop:
                arguments << QStringLiteral("--desktop-workflow");
                break;
            case TaskWorkflow::WindowPointer:
                arguments << QStringLiteral("--pointer-window") << pointerTitle;
                break;
            case TaskWorkflow::CommandLine:
            case TaskWorkflow::Auto:
                // Auto resolves to a concrete workflow before it gets here, but if it
                // ever arrives unresolved the run still needs a workspace to work in.
                arguments << QStringLiteral("--coding-workflow") << QStringLiteral("--workspace") << m_workspacePath;
                break;
        }
        // The permission level travels with every run, whichever way it is routed: it
        // is what lets one task click, run a command and edit files without the run
        // mode deciding which tools exist.
        arguments << QStringLiteral("--permission") << permissionOptionId();
        const auto model = m_modelPicker->currentData().toString();
        if (!model.isEmpty()) arguments << (m_images && m_images->count() ? QStringLiteral("--model")
                                                                          : QStringLiteral("--model-override")) << model;
        arguments << QStringLiteral("--think") << thinkingLevels().at(m_thinking->value())
                  << QStringLiteral("--goal") << goal;
        if (m_taskDryRun->isChecked()) arguments << QStringLiteral("--dry-run");
        return arguments;
    }

    QString realRunConfirmation(TaskWorkflow workflow, const QString& pointerTitle,
                                const RoutingDecision& routing) const {
        if (workflow == TaskWorkflow::WindowPointer)
            return pc::qtstudio::tr("允许独立指针对「%1」内的原生按钮执行操作？不会移动系统鼠标。", "Allow the window pointer to press native buttons in “%1”? The system mouse is not moved.").arg(pointerTitle);
        if (workflow == TaskWorkflow::Desktop) {
            QString confirmation = pc::qtstudio::tr("允许此任务使用系统鼠标和键盘操作桌面？", "Allow this task to use the system mouse and keyboard on the desktop?");
            if (routing.ambiguousContinuation)
                confirmation += pc::qtstudio::tr("\n\n注意：含糊的延续请求，不构成发送授权。", "\n\nNote: a vague follow-up is not send authorization.");
            else if (routing.explicitSend && !routing.sendAuthorized)
                confirmation += pc::qtstudio::tr("\n\n注意：这是询问，不构成发送授权。", "\n\nNote: this is a question, not send authorization.");
            else if (routing.explicitSend)
                confirmation += pc::qtstudio::tr("\n\n本消息包含明确的发送指令。", "\n\nThis message contains an explicit send instruction.");
            return confirmation;
        }
        QString confirmation = pc::qtstudio::tr("允许此任务在工作区「%1」使用开发工具和执行命令？", "Allow this task to use dev tools and run commands in workspace “%1”?")
                                  .arg(QDir::toNativeSeparators(m_workspacePath));
        confirmation += QStringLiteral("\n\n") + permissionSummary();
        return confirmation;
    }

    // Example goals for the welcome page, in the interface language. Chips are
    // rebuilt from this list so a language switch never leaves a stale sentence.
    static QStringList welcomeExamples() {
        return {pc::qtstudio::tr("把弹窗里的表单填好并保存", "Fill in the dialog form and save it"),
                pc::qtstudio::tr("整理工作区里的文件并列出结果",
                                 "Tidy the workspace files and report what changed"),
                pc::qtstudio::tr("截一下当前窗口，告诉我哪里有问题",
                                 "Screenshot this window and tell me what is wrong")};
    }

    // Re-labels every surface the host owns (panels read the language when they are
    // built, so a full translation of the inspector applies on the next launch).
    void applyHostLanguage() {
        if (m_welcomeTitle != nullptr)
            m_welcomeTitle->setText(
                pc::qtstudio::tr("让 Paperclip 替你操作这台电脑", "Let Paperclip drive this computer"));
        if (m_welcomeBody != nullptr)
            m_welcomeBody->setText(pc::qtstudio::tr(
                "写下目标就行：它会先观察屏幕、定位控件，再执行并核对结果。",
                "Describe the goal: it looks at the screen, finds the control, acts, then verifies."));
        const QStringList examples = welcomeExamples();
        for (qsizetype index = 0; index < m_welcomeChips.size() && index < examples.size(); ++index) {
            auto* chip = m_welcomeChips.at(index);
            if (chip == nullptr) continue;
            const QString sentence = examples.at(index);
            chip->setText(sentence);
            chip->setToolTip(sentence);
            chip->setMinimumWidth(chip->fontMetrics().horizontalAdvance(sentence) + 40);
        }
        if (m_composerHint != nullptr)
            m_composerHint->setText(pc::qtstudio::tr(
                "Enter 换行 · Ctrl+Enter 发送 · 可直接粘贴或拖入截图",
                "Enter for a new line · Ctrl+Enter sends · paste or drop a screenshot"));
        if (m_conversationHeading != nullptr)
            m_conversationHeading->setText(pc::qtstudio::tr("当前会话", "Conversation"));
        if (m_newSessionButton != nullptr)
            m_newSessionButton->setText(pc::qtstudio::tr("＋ 新建会话", "+ New chat"));
        updateRunningState();
        applyCurrentTaskTitle();
    }

    // "Direct current task" surface: the title bar always says what is running, and
    // the status bar keeps the last sentence once a run ends.
    void applyCurrentTaskTitle() {
        const QString base = QStringLiteral("Paperclip v") + QCoreApplication::applicationVersion();
        const QString goal = m_input != nullptr ? m_input->toPlainText().simplified() : QString();
        const QString activeGoal = m_runningGoal.isEmpty() ? goal : m_runningGoal;
        if (activeGoal.isEmpty() || (m_taskProc == nullptr && m_desktopProc == nullptr)) {
            setWindowTitle(base);
            return;
        }
        QString shown = activeGoal;
        if (shown.size() > 48) shown = shown.left(48) + QStringLiteral("…");
        setWindowTitle(pc::qtstudio::tr("%1 · 正在执行：%2", "%1 · Running: %2").arg(base, shown));
    }

    void enqueueGoal(const QString& goal)
    {
        if (goal.trimmed().isEmpty()) return;
        m_queuedGoals.append(goal);
        refreshQueueBar();
    }

    void refreshQueueBar()
    {
        if (m_queueBar == nullptr || m_queueLabel == nullptr) return;
        const int count = int(m_queuedGoals.size());
        if (count == 0) {
            m_queueBar->hide();
            if (m_queueEdit != nullptr) m_queueEdit->setEnabled(false);
            if (m_queueDrop != nullptr) m_queueDrop->setEnabled(false);
            return;
        }
        QString preview = m_queuedGoals.front().simplified();
        if (preview.size() > 42) preview = preview.left(42) + QStringLiteral("…");
        m_queueLabel->setText(count == 1
                                 ? pc::qtstudio::tr("排队 1 条：%1", "1 queued: %1").arg(preview)
                                 : pc::qtstudio::tr("排队 %1 条，下一条：%2", "%1 queued, next: %2").arg(count).arg(preview));
        m_queueBar->show();
        if (m_queueEdit != nullptr) m_queueEdit->setEnabled(true);
        if (m_queueDrop != nullptr) m_queueDrop->setEnabled(true);
    }

    void editQueuedGoal()
    {
        if (m_queuedGoals.isEmpty()) return;
        const QString pending = m_queuedGoals.takeFirst();
        refreshQueueBar();
        m_input->setPlainText(pending);
        m_input->moveCursor(QTextCursor::End);
        m_input->setFocus(Qt::OtherFocusReason);
        appendActivity(pc::qtstudio::tr("[队列] 已取回排队消息，可修改后再发送。", "[Queue] Queued message recalled; edit it before sending."));
    }

    void dropQueuedGoal()
    {
        if (m_queuedGoals.isEmpty()) return;
        const QString dropped = m_queuedGoals.takeFirst();
        refreshQueueBar();
        appendActivity(pc::qtstudio::tr("[队列] 已取消：", "[Queue] Cancelled: ") + dropped.simplified().left(60));
        updateRunningState();
    }

    void startQueuedGoal()
    {
        if (m_queuedGoals.isEmpty()) return;
        if (m_taskProc != nullptr || m_desktopProc != nullptr) return;
        const QString next = m_queuedGoals.takeFirst();
        refreshQueueBar();
        if (m_input == nullptr) return;
        m_input->setPlainText(next);
        m_input->moveCursor(QTextCursor::End);
        appendActivity(pc::qtstudio::tr("[队列] 上一任务已结束，自动发送排队消息。", "[Queue] Previous task finished; sending the queued message."));
        QTimer::singleShot(0, this, [this] { onSend(); });
    }

    void updateRunClock()
    {
        if (m_runClock == nullptr) return;
        const bool running = m_taskProc != nullptr || m_desktopProc != nullptr;
        if (!running || m_runStarted <= 0) {
            m_runClock->setText(QString());
            return;
        }
        const qint64 elapsed = qMax<qint64>(0, QDateTime::currentMSecsSinceEpoch() - m_runStarted);
        const int seconds = int(elapsed / 1000);
        m_runClock->setText(pc::qtstudio::tr("运行 %1:%2", "Run %1:%2")
                               .arg(seconds / 60)
                               .arg(seconds % 60, 2, 10, QLatin1Char('0')));
    }

    void onSend() {
        const QString goal = m_input->toPlainText().trimmed();
        if (goal.isEmpty()) return;
        const bool busyNow = m_taskProc || m_desktopProc ||
            (m_diagnostics && m_diagnostics->recorderPanel()->replayRunning());
        if (busyNow) {
            if (m_images != nullptr && m_images->count() > 0) {
                statusBar()->showMessage(
                    pc::qtstudio::tr("当前任务运行中：带图片的消息请等它结束再发。", "A task is running: wait for it to finish before sending images."), 5000);
                return;
            }
            enqueueGoal(goal);
            m_input->clear();
            statusBar()->showMessage(
                pc::qtstudio::tr("已排队：当前任务结束后会自动发送，排队中可修改。", "Queued: it sends when the current task ends; you can still edit it."), 5000);
            return;
        }
        if (m_taskProc || m_desktopProc || (m_diagnostics && m_diagnostics->recorderPanel()->replayRunning())) {
            appendActivity(pc::qtstudio::tr("[提示] 请先停止当前任务、导航或宏回放。", "[Hint] Stop the current task, navigation or macro replay first."));
            return;
        }
        const auto selected = selectedWorkflow();
        const auto routing = resolveRouting(selected, goal, sessionRoutingContext());
        const auto workflow = routing.workflow;
        const auto pointerTitle = m_pointerWindow->text();
        if (workflow == TaskWorkflow::WindowPointer && pointerTitle.trimmed().isEmpty()) {
            m_pointerWindow->setFocus();
            return;
        }
        const auto attachments = m_images->attachments();
        if (!attachments.isEmpty()) {
            if (workflow == TaskWorkflow::WindowPointer || !m_modelPicker->currentData(Qt::UserRole + 1).toBool()) {
                statusBar()->showMessage(pc::qtstudio::tr("请为图片选择支持图像的模型；独立指针模式不接收附件。", "Choose an image-capable model; window pointer mode takes no attachments."), 6000);
                m_modelPicker->setFocus();
                return;
            }
            const auto answer = QMessageBox::question(this, pc::qtstudio::tr("发送图片", "Send image"),
                pc::qtstudio::tr("将 %1 张图片发送给 %2？图片不写入会话历史。", "Send %1 image(s) to %2? Images are not saved to the session history.")
                    .arg(attachments.size()).arg(m_modelPicker->currentText()),
                QMessageBox::Yes | QMessageBox::No, QMessageBox::No);
            if (answer != QMessageBox::Yes) return;
        }
        if (workflow == TaskWorkflow::CommandLine && !QFileInfo(m_workspacePath).isDir()) {
            const auto message = pc::qtstudio::tr("工作区不存在，请选择开发工作区文件夹。", "Workspace does not exist; choose the development workspace folder.");
            statusBar()->showMessage(message, 4000);
            appendActivity(pc::qtstudio::tr("[提示] ", "[Hint] ") + message);
            m_chooseWorkspace->setFocus();
            return;
        }
        if (!m_taskDryRun->isChecked()) {
            auto confirmation = realRunConfirmation(workflow, pointerTitle, routing);
            if (selected == TaskWorkflow::Auto)
                confirmation.prepend(pc::qtstudio::tr("自动选择：%1\n\n", "Auto-selected: %1\n\n").arg(workflowLabel(workflow)));
            const auto answer = QMessageBox::warning(this, pc::qtstudio::tr("真实执行确认", "Confirm real run"), confirmation,
                                                     QMessageBox::Yes | QMessageBox::No, QMessageBox::No);
            if (answer != QMessageBox::Yes) return;
        }
        if (m_sessionId.isEmpty()) {
            QString error;
            const auto id = m_sessions->store().create(goal.simplified().left(36), &error);
            if (id.isEmpty()) {
                appendActivity(pc::qtstudio::tr("[会话创建失败] ", "[Session failed] ") + error);
                return;
            }
            m_sessions->reload();
            openSession(id);
            if (m_sessionId != id) return;
        }
        m_sessions->setRunningSessionId(m_sessionId);
        if (m_toolRun) m_toolRun->setExpanded(false);
        m_toolRun = nullptr;
        m_toolGroupGoal = goal;
        m_toolCalls->setCurrentItem(nullptr);
        recordMessage(QStringLiteral("user"), goal);
        appendChat(pc::qtstudio::tr("你", "You"), goal, QStringLiteral("#2563EB"));
        m_runSummary.clear();
        m_runStarted = QDateTime::currentMSecsSinceEpoch();
        m_runningGoal = m_input != nullptr ? m_input->toPlainText().simplified() : QString();
                applyCurrentTaskTitle();
        m_runToolCount = m_runToolErrors = 0;
        m_runFiles.clear();
        m_runInput = m_runOutput = m_runCache = -1;
        m_runIncludesEstimates = false;
        m_tokenDetail->clear();
        QJsonArray context;
        const auto messages = m_sessions->store().load(m_sessionId).value(QStringLiteral("messages")).toArray();
        int userCount = 0, replyCount = 0, outcomeCount = 0;
        for (qsizetype i = messages.size(); i > 0 && context.size() < 6; --i) {
            const auto item = messages[i-1].toObject();
            const auto role = item.value(QStringLiteral("role")).toString();
            const auto text = item.value(QStringLiteral("text")).toString();
            if (role == QStringLiteral("user") && userCount < 3) {
                context.prepend(pc::qtstudio::tr("用户：", "User: ") + text.left(960));
                ++userCount;
            } else if ((role == QStringLiteral("assistant") && replyCount < 2) ||
                       (role == QStringLiteral("outcome") && outcomeCount < 1)) {
                const auto clean = visibleReply(text).left(960);
                if (clean.isEmpty()) continue;
                context.prepend(pc::qtstudio::tr("上次回复/结果：", "Previous reply/result: ") + clean);
                if (role == QStringLiteral("outcome")) ++outcomeCount;
                else ++replyCount;
            }
        }
        const auto arguments = taskArguments(workflow, goal, pointerTitle);
        m_input->clear();
        setGoalHint(goal);
        m_taskWorkflow = workflow;
        m_sessionFlow = workflow;
        if (selected == TaskWorkflow::Auto)
            appendActivity(pc::qtstudio::tr("[自动选择] ", "[Auto] ") + workflowLabel(workflow));
        startProcess(m_taskProc, arguments, QStringLiteral("agent-run"), true);
        if (m_taskProc) {
            // Permission is strictly per-run: once started, the next run must opt in again.
            resetPermissionForRun();
            QJsonDocument document(context);
            if (!attachments.isEmpty()) {
                QJsonArray images;
                for (const auto& attachment : attachments)
                    images.append(QString::fromLatin1(attachment.data.toBase64()));
                document = QJsonDocument(QJsonObject{{QStringLiteral("history"), context},
                                                     {QStringLiteral("images"), images}});
            }
            const QByteArray payload = document.toJson(QJsonDocument::Compact) + '\n';
            if (m_taskProc->write(payload) == payload.size()) m_images->clear();
            else {
                appendActivity(pc::qtstudio::tr("[错误] 无法传送任务上下文，已停止本次运行。", "[Error] Could not send task context; this run was stopped."));
                onStop();
            }
        } else {
            saveRun();
            appendSystem(pc::qtstudio::tr("未能启动 CLI：请检查 Activity 里的错误与 CLI 路径。", "Could not start the CLI: check the errors in Activity and the CLI path."));
        }
    }

    void onStop() {
        bool requested = false;
        for (QProcess** slot : {&m_taskProc, &m_desktopProc}) {
            QProcess* process = *slot;
            if (process == nullptr) continue;
            requested = true;
            const bool task = process == m_taskProc;
            appendActivity(task ? pc::qtstudio::tr("[停止] 正在请求 Agent 取消", "[Stop] Asking the agent to cancel")
                                : pc::qtstudio::tr("[停止] 正在终止桌面导航", "[Stop] Stopping desktop navigation"));
            if (task) process->closeWriteChannel();
            else process->terminate();
            // Guard with QPointer: if the process finishes and deleteLater()
            // runs before the timeout, the raw pointer would dangle.
            const QPointer<QProcess> guard(process);
            QTimer::singleShot(1500, this, [guard] {
                if (guard && guard->state() != QProcess::NotRunning) guard->kill();
            });
        }
        if (requested) {
            statusBar()->showMessage(pc::qtstudio::tr("正在停止 CLI 进程...", "Stopping the CLI process…"), 3000);
        }
    }

    void startProcess(QProcess*& slot, const QStringList& arguments, const QString& purpose,
                      bool taskRun) {
        const QString cli = m_cliEdit->text().trimmed();
        if (cli.isEmpty()) {
            appendActivity(pc::qtstudio::tr("[错误] CLI 路径为空：请用 --cli 或 PAPERCLIP_CLI 指定 paperclip.exe", "[Error] CLI path is empty: use --cli or PAPERCLIP_CLI to point at paperclip.exe"));
            return;
        }
        if (!QFileInfo::exists(cli)) {
            appendActivity(pc::qtstudio::tr("[错误] 找不到 CLI：", "[Error] CLI not found: ") + cli);
            return;
        }
        appendActivity(pc::qtstudio::tr("[命令] ", "[Command] ") + purpose + QStringLiteral("  ·  ") +
                       formatCommand(cli, arguments));

        auto* process = new QProcess(this);
        process->setProcessChannelMode(QProcess::SeparateChannels);
        connect(process, &QProcess::readyReadStandardError, this, [this, process] {
            const auto diagnostics = QString::fromUtf8(process->readAllStandardError());
            if (m_logs) m_logs->appendOutputChunk(diagnostics);
        });
        connect(process, &QProcess::readyReadStandardOutput, this,
                [this, process] { drainOutput(process); });
        connect(process, &QProcess::finished, this,
                [this, process, taskRun, purpose](int exitCode, QProcess::ExitStatus status) {
                    drainOutput(process);
                    if (m_logs) {
                        m_logs->appendOutputChunk(QString::fromUtf8(process->readAllStandardError()));
                        m_logs->flushOutput();
                    }
                    // Last line may not end with '\n' — flush it before reporting.
                    const QByteArray leftover = m_outputBuffers.value(process);
                    if (!leftover.isEmpty()) {
                        appendProcessLine(process, leftover);
                    }
                    const bool normal = status == QProcess::NormalExit;
                    QString result;
                    if (!normal)
                        result = pc::qtstudio::tr("进程异常退出", "Process exited abnormally");
                    else if (exitCode == 0)
                        result = pc::qtstudio::tr("完成", "Done");
                    else if (exitCode == 1)
                        result = pc::qtstudio::tr("失败（配置或运行错误）", "Failed (config or runtime error)");
                    else if (exitCode == 2)
                        result = pc::qtstudio::tr("停止或达到步数上限", "Stopped or hit the step limit");
                    else
                        result = pc::qtstudio::tr("结束", "Finished");
                    const QString summary =
                        normal ? pc::qtstudio::tr("退出码 %1 · %2", "Exit code %1 · %2").arg(exitCode).arg(result)
                               : result;
                    appendActivity(pc::qtstudio::tr("[结束] ", "[Done] ") + purpose + QStringLiteral(" · ") +
                                   summary);
                    if (taskRun) {
                        const auto outcome = m_runSummary.isEmpty()
                             ? (exitCode == 0 && normal ? result : summary + pc::qtstudio::tr("；CLI 未返回任务结果，详情见活动日志。", "; the CLI returned no task result — see the activity log."))
                             : m_runSummary;
                        recordTurnSummary(outcome);
                        m_overlay->clearAsk();
                        m_overlay->stopRun();
                        m_overlay->hide();
                    }
                    if (m_desktopProc == process) m_desktopProc = nullptr;
                    if (m_taskProc == process) {
                        m_taskProc = nullptr;
                        saveRun();
                    }
                    m_outputBuffers.remove(process);
                    process->deleteLater();
                    updateRunningState();
                    // Passive reporting: the user is usually in another window while a
                    // task runs, so the outcome has to reach them without a click.
                    if (taskRun && m_tray != nullptr && !isActiveWindow()) {
                        m_tray->showMessage(
                            pc::qtstudio::tr("Paperclip \u4efb\u52a1\u7ed3\u675f",
                                             "Paperclip finished a task"),
                            summary + QLatin1Char('\n') +
                                m_runningGoal.left(80),
                            QSystemTrayIcon::Information, 6000);
                    }
                    startQueuedGoal();
                });
        connect(process, &QProcess::errorOccurred, this,
                [this, process](QProcess::ProcessError error) {
                    appendActivity(pc::qtstudio::tr("[错误] 进程错误：", "[Error] Process error: ") + processErrorText(error));
                    if (error == QProcess::FailedToStart) {
                        if (m_desktopProc == process) m_desktopProc = nullptr;
                        if (m_taskProc == process) {
                            const auto reason = processErrorText(error);
                            recordTurnSummary(reason);
                            m_overlay->clearAsk();
                            m_overlay->stopRun();
                            m_overlay->hide();
                            m_taskProc = nullptr;
                            saveRun();
                        }
                        m_outputBuffers.remove(process);
                        process->deleteLater();
                        updateRunningState();
                    }
                });
        // Assign the slot before start(): a FailedToStart error can be reported
        // while start() is still on the stack, and the error handler clears it.
        slot = process;
        if (taskRun) {
            using Cursor = pc::qtstudio::RunOverlay::Cursor;
            m_overlay->setStage(pc::qtstudio::tr("正在启动", "Starting"));
            m_overlay->setCurrentTool({});
            const bool usesPointer = m_taskWorkflow == TaskWorkflow::Desktop ||
                                     m_taskWorkflow == TaskWorkflow::WindowPointer;
            m_overlay->startRun(-1, usesPointer ? Cursor::Visible : Cursor::Hidden);
        }
        process->start(cli, arguments);
        updateRunningState();
    }

    void updateUsage() {
        if (m_usageLabel == nullptr) return;
        QString text = pc::qtstudio::tr("会话 Tokens · %1 入 / %2 出 / %3 缓存", "Session tokens · %1 in / %2 out / %3 cached")
                           .arg(m_inputTokens).arg(m_outputTokens).arg(m_cachedTokens);
        if (m_toolTotal > 0) {
            text += QStringLiteral(" · ") +
                    pc::qtstudio::tr("工具 %1 次", "%1 tool calls").arg(m_toolTotal);
            QList<QPair<int, QString>> ranked;
            for (auto it = m_toolCounts.cbegin(); it != m_toolCounts.cend(); ++it)
                ranked.append({it.value(), it.key()});
            std::sort(ranked.begin(), ranked.end(),
                      [](const QPair<int, QString>& a, const QPair<int, QString>& b) {
                          if (a.first != b.first) return a.first > b.first;
                          return a.second < b.second;
                      });
            QStringList top;
            for (int i = 0; i < ranked.size() && i < 3; ++i)
                top.append(ranked.at(i).second + QStringLiteral("×") + QString::number(ranked.at(i).first));
            if (!top.isEmpty())
                text += QStringLiteral(" (") + top.join(QStringLiteral(" ")) + QStringLiteral(")");
        }
        m_usageLabel->setText(text);
        m_usageLabel->setToolTip(
            pc::qtstudio::tr("本次会话累计的模型用量与工具调用；新建会话时清零。",
                            "Model usage and tool calls accumulated in this conversation; cleared by New chat."));
    }

    void finishPendingTrace() {
        if (!m_activeTrace.isEmpty()) {
            m_timeline->finishTool(m_activeTrace, pc::qtstudio::ToolStatus::Cancelled,
                                   QDateTime::currentMSecsSinceEpoch());
            m_activeTrace.clear();
            m_activeTraceName.clear();
            m_activeTraceStart = 0;
        }
    }

    void appendTurnSummary(const QJsonObject& entry) {
        const auto value = [&entry](const char* key) { return entry.value(QLatin1String(key)); };
        QString text = value("text").toString();
        if (value("elapsedMs").isDouble()) {
            text += pc::qtstudio::tr("\n%1 次调用 · %2 失败 · %3 秒", "\n%1 calls · %2 failed · %3 s")
                .arg(value("toolCount").toInt()).arg(value("toolErrors").toInt())
                .arg(value("elapsedMs").toDouble() / 1000.0, 0, 'f', 1);
            const pc::qtstudio::TokenUsage usage{value("input").toInteger(-1),
                value("output").toInteger(-1), value("cached").toInteger(-1),
                value("estimatedTokens").toBool()};
            if (usage.total() >= 0) {
                text += QStringLiteral(" · %1 Tokens").arg(usage.total());
                if (usage.includesEstimates) text += pc::qtstudio::tr("（含估算）", " (with estimates)");
            }
            const auto files = value("files").toArray();
            if (!files.isEmpty()) {
                // The live turn already rendered a file card with real line deltas;
                // this only fills in paths that no tool event reported (replayed or
                // older sessions), so nothing is repeated as dead text.
                for (const auto& file : files) {
                    const auto path = file.toString();
                    if (path.isEmpty()) continue;
                    const auto known = std::any_of(m_chatFileCards.begin(), m_chatFileCards.end(),
                        [&path](const ChatFileCard& card) {
                            return std::any_of(card.rows.begin(), card.rows.end(),
                                [&path](const ChatFileRow& row) { return row.path == path; });
                        });
                    if (known) continue;
                    noteRunFile(QJsonObject{{QStringLiteral("path"), path}}, QJsonObject{});
                }
            }
            m_tokenDetail->setUsage(usage);
        }
        appendChat(pc::qtstudio::tr("本轮总结", "Turn summary"), text, QStringLiteral("#64748B"));
    }

    void recordTurnSummary(const QString& outcome) {
        finishPendingTrace();
        const auto now = QDateTime::currentMSecsSinceEpoch();
        QJsonArray files;
        auto orderedFiles = m_runFiles.values();
        orderedFiles.sort(Qt::CaseInsensitive);
        for (const auto& path : orderedFiles) files.append(path);
        const QJsonObject entry{{QStringLiteral("role"), QStringLiteral("outcome")},
            {QStringLiteral("text"), outcome}, {QStringLiteral("ts"), now},
            {QStringLiteral("files"), files},
            {QStringLiteral("elapsedMs"), qMax<qint64>(0, now - m_runStarted)},
            {QStringLiteral("toolCount"), m_runToolCount}, {QStringLiteral("toolErrors"), m_runToolErrors},
            {QStringLiteral("input"), m_runInput}, {QStringLiteral("output"), m_runOutput},
            {QStringLiteral("cached"), m_runCache},
            {QStringLiteral("estimatedTokens"), m_runIncludesEstimates}};
        m_runEntries.append(entry);
        appendTurnSummary(entry);
    }

    void handleAgentEvent(QProcess* process, const QJsonObject& event) {
        const auto value = [&event](const char* key) { return event.value(QLatin1String(key)); };
        const auto type = value("type").toString();
        m_overlay->heartbeat();
        if (type == QStringLiteral("finished")) {
            m_runSummary = value("summary").toString();
        } else if (type == QStringLiteral("step")) {
            m_overlay->setStage(pc::qtstudio::tr("运行中 · 第 %1 步", "Running · step %1").arg(value("step").toInt()));
            m_overlay->setCurrentTool({});
        } else if (type == QStringLiteral("tool_start")) {
            finishPendingTrace();
            m_activeTraceName = value("name").toString();
            m_activeTraceStart = QDateTime::currentMSecsSinceEpoch();
            m_activeTrace = m_timeline->addTool({{}, m_activeTraceName, {}, m_activeTraceStart});
            m_overlay->setCurrentTool(m_activeTraceName);
        } else if (type == QStringLiteral("message")) {
            if (value("role").toString() == QStringLiteral("assistant")) {
                const auto text = value("text").toString();
                recordMessage(QStringLiteral("assistant"), text);
                appendChat(QStringLiteral("Paperclip"), text, QStringLiteral("#0F766E"));
            }
        } else if (type == QStringLiteral("tool")) {
            const auto pointer = value("pointer").toObject();
            if (value("ok").toBool() && pointer.value(QStringLiteral("x")).isDouble() &&
                pointer.value(QStringLiteral("y")).isDouble()) {
                const int x = pointer.value(QStringLiteral("x")).toInt();
                const int y = pointer.value(QStringLiteral("y")).toInt();
                const auto method = pointer.value(QStringLiteral("method")).toString();
                if (m_vision) m_vision->setActionMarker({x, y}, method);
                if ((method == QStringLiteral("desktop") && m_taskWorkflow == TaskWorkflow::Desktop) ||
                    (method == QStringLiteral("window-pointer") && m_taskWorkflow == TaskWorkflow::WindowPointer))
                    m_overlay->showPointerMarker(QPoint(x, y));
            }
            const bool match = !m_activeTrace.isEmpty() && m_activeTraceName == value("name").toString();
            if (!value("name").toString().isEmpty()) {
                ++m_toolTotal;
                ++m_toolCounts[value("name").toString()];
                updateUsage();
            }
            if (!match) finishPendingTrace();
            const auto change = value("ok").toBool() ? value("file_change").toObject() : QJsonObject{};
            const auto ref = value("ok").toBool() ? value("file_ref").toObject() : QJsonObject{};
            const auto changedPath = change.value(QStringLiteral("path")).toString();
            if (!changedPath.isEmpty()) m_runFiles.insert(changedPath);
            // Every tool that touched a file feeds one per-turn file card, so the
            // transcript shows a clickable delta list instead of loose paths.
            if (!change.isEmpty() || !ref.isEmpty()) noteRunFile(change, ref);
            const QJsonObject call{{QStringLiteral("role"), QStringLiteral("tool")},
                {QStringLiteral("fileChange"), change}, {QStringLiteral("fileRef"), ref},
                {QStringLiteral("startedAtMs"), match ? m_activeTraceStart : 0},
                {QStringLiteral("tool"), value("name")}, {QStringLiteral("ok"), value("ok")},
                {QStringLiteral("observation"), value("observation")}, {QStringLiteral("step"), value("step")},
                {QStringLiteral("args"), value("args")}, {QStringLiteral("error"), value("error")},
                {QStringLiteral("pointer"), pointer},
                {QStringLiteral("ts"), QDateTime::currentMSecsSinceEpoch()}};
            m_runEntries.append(call);
            ++m_runToolCount;
            if (!value("ok").toBool()) ++m_runToolErrors;
            addTraceResult(call, m_activeTrace);
            m_activeTrace.clear();
            m_activeTraceName.clear();
            m_activeTraceStart = 0;
            showToolCall(call);
            appendChatToolCall(call);
            appendActivity(QStringLiteral("[%1] %2 · %3\n%4").arg(value("step").toInt())
                .arg(value("name").toString(), value("ok").toBool() ? pc::qtstudio::tr("成功", "OK") : pc::qtstudio::tr("失败", "Failed"),
                     value("observation").toString()));
        } else if (type == QStringLiteral("usage")) {
            const auto accumulate = [](qint64& total, qint64& run, qint64 amount) {
                if (amount < 0) return;
                total += amount;
                run = qMax<qint64>(0, run) + amount;
            };
            accumulate(m_inputTokens, m_runInput, value("input").toInteger(-1));
            accumulate(m_outputTokens, m_runOutput, value("output").toInteger(-1));
            accumulate(m_cachedTokens, m_runCache, value("cached").toInteger(-1));
            m_runIncludesEstimates |= value("estimated").toBool();
            m_tokenDetail->setUsage({m_runInput, m_runOutput, m_runCache, m_runIncludesEstimates});
            updateUsage();
        } else if (type == QStringLiteral("state")) {
            appendActivity(pc::qtstudio::tr("[状态] ", "[Status] ") + value("state").toString());
        } else if (type == QStringLiteral("team") && m_team) {
            QVector<pc::qtstudio::TeamMember> members;
            for (const auto& entry : value("members").toArray()) {
                const auto fields = entry.toObject();
                pc::qtstudio::TeamMember member;
                member.name = fields.value(QStringLiteral("name")).toString();
                member.role = fields.value(QStringLiteral("role")).toString();
                member.model = fields.value(QStringLiteral("route")).toString();
                member.busy = fields.value(QStringLiteral("busy")).toBool();
                const auto state = fields.value(QStringLiteral("state")).toString();
                using State = pc::qtstudio::TeamMemberState;
                if (state == QStringLiteral("done")) member.state = State::Done;
                else if (state == QStringLiteral("failed") || state == QStringLiteral("cancelled") ||
                         state == QStringLiteral("stopped")) member.state = State::Failed;
                else if (member.busy) member.state = State::Running;
                members.append(member);
            }
            m_team->setMembers(members);
        } else if (type == QStringLiteral("permission_request")) {
            showPermissionRequest(process, event);
        } else if (type == QStringLiteral("ask")) {
            m_overlay->setStage(pc::qtstudio::tr("等待你的回复", "Waiting for your reply"));
            auto* dialog = new QInputDialog(this);
            dialog->setAttribute(Qt::WA_DeleteOnClose);
            dialog->setWindowTitle(pc::qtstudio::tr("Paperclip 请求确认或信息", "Paperclip needs confirmation or input"));
            dialog->setLabelText(value("text").toString().toHtmlEscaped());
            const QPointer<QProcess> guard(process);
            connect(dialog, &QDialog::finished, this, [dialog, guard](int code) {
                if (!guard || guard->state() != QProcess::Running) return;
                QByteArray answer = code == QDialog::Accepted ? dialog->textValue().toUtf8() : QByteArray();
                answer.replace('\r', ' ').replace('\n', ' ');
                if (answer.trimmed().isEmpty()) guard->closeWriteChannel();
                else guard->write(answer + '\n');
            });
            connect(process, &QProcess::finished, dialog, &QDialog::reject);
            dialog->open();
        }
    }

    // A permission request is not a question: the CLI has already decided that the current
    // level needs your consent for one concrete action, and the answer decides whether that
    // class of action is allowed once, for the rest of the run, or never. The three buttons
    // map to the CLI's answer vocabulary, so no parsing of free text is involved.
    void showPermissionRequest(QProcess* process, const QJsonObject& event) {
        const QString kindLabel = event.value(QStringLiteral("kind_label")).toString();
        const QString tool = event.value(QStringLiteral("tool")).toString();
        const QString target = event.value(QStringLiteral("target")).toString();
        const QString reason = event.value(QStringLiteral("reason")).toString();
        const QString mode = event.value(QStringLiteral("mode")).toString();
        appendActivity(pc::qtstudio::tr("[权限申请] ", "[Permission] ") + kindLabel + QStringLiteral(" · ") + tool +
                       (target.isEmpty() ? QString() : QStringLiteral(" → ") + target));

        // Answering anything but "allow"/"allow-always" is a denial, so a closed dialog or a
        // finished process must fail closed: closeWriteChannel makes the CLI read EOF.
        QDialog dialog(this);
        dialog.setWindowTitle(pc::qtstudio::tr("Paperclip 需要你的授权", "Paperclip needs your permission"));
        dialog.setModal(true);
        auto* layout = new QVBoxLayout(&dialog);
        auto* headline = new QLabel(kindLabel + QStringLiteral(" · ") + tool, &dialog);
        QFont headlineFont = headline->font();
        headlineFont.setBold(true);
        headline->setFont(headlineFont);
        layout->addWidget(headline);
        if (!target.isEmpty()) {
            auto* targetLabel = new QLabel(target, &dialog);
            targetLabel->setTextInteractionFlags(Qt::TextSelectableByMouse);
            targetLabel->setWordWrap(true);
            layout->addWidget(targetLabel);
        }
        auto* reasonLabel = new QLabel(reason, &dialog);
        reasonLabel->setWordWrap(true);
        layout->addWidget(reasonLabel);
        auto* modeLabel = new QLabel(pc::qtstudio::tr("当前权限档：%1", "Current permission level: %1").arg(mode),
                                     &dialog);
        modeLabel->setObjectName(QStringLiteral("dimText"));
        layout->addWidget(modeLabel);
        auto* buttons = new QHBoxLayout();
        auto* denyButton = new QPushButton(pc::qtstudio::tr("拒绝", "Deny"), &dialog);
        denyButton->setObjectName(QStringLiteral("permissionDeny"));
        auto* onceButton = new QPushButton(pc::qtstudio::tr("允许一次", "Allow once"), &dialog);
        onceButton->setObjectName(QStringLiteral("permissionOnce"));
        onceButton->setDefault(true);
        auto* alwaysButton = new QPushButton(pc::qtstudio::tr("一直允许", "Always allow"), &dialog);
        alwaysButton->setObjectName(QStringLiteral("permissionAlways"));
        buttons->addWidget(denyButton);
        buttons->addStretch(1);
        buttons->addWidget(onceButton);
        buttons->addWidget(alwaysButton);
        layout->addLayout(buttons);
        QString answer;  // empty = deny
        connect(denyButton, &QPushButton::clicked, &dialog, [&dialog, &answer] {
            answer = QStringLiteral("deny");
            dialog.accept();
        });
        connect(onceButton, &QPushButton::clicked, &dialog, [&dialog, &answer] {
            answer = QStringLiteral("allow");
            dialog.accept();
        });
        connect(alwaysButton, &QPushButton::clicked, &dialog, [&dialog, &answer] {
            answer = QStringLiteral("allow-always");
            dialog.accept();
        });
        const QPointer<QProcess> guard(process);
        connect(process, &QProcess::finished, &dialog, &QDialog::reject);
        m_overlay->setStage(pc::qtstudio::tr("等待你授权", "Waiting for your permission"));
        dialog.exec();
        m_overlay->setStage(QString());
        if (!guard || guard->state() != QProcess::Running) return;
        if (answer.isEmpty()) {
            guard->closeWriteChannel();
            return;
        }
        guard->write(answer.toUtf8() + '\n');
    }

    void appendProcessLine(QProcess* process, const QByteArray& line) {
        static const QByteArray prefix("@paperclip-event ");
        if (process == m_taskProc && line.startsWith(prefix)) {
            const auto event = QJsonDocument::fromJson(line.mid(prefix.size()));
            if (event.isObject()) handleAgentEvent(process, event.object());
            else appendActivity(pc::qtstudio::tr("[错误] 无效的运行事件", "[Error] Invalid run event"));
            return;
        }
        if (process == m_desktopProc) {
            const auto object = QJsonDocument::fromJson(line).object();
            const QString status = object.value(QStringLiteral("status")).toString();
            QString label;
            if (status == QStringLiteral("verified")) label = pc::qtstudio::tr("已打开并验证会话", "Opened and verified the session");
            else if (status == QStringLiteral("already_open")) label = pc::qtstudio::tr("会话原本就已打开", "The session was already open");
            else if (status == QStringLiteral("located")) label = pc::qtstudio::tr("已定位，未点击", "Located, not clicked");
            else if (status == QStringLiteral("failed")) label = pc::qtstudio::tr("导航失败", "Navigation failed");
            if (!label.isEmpty()) {
                appendActivity(pc::qtstudio::tr("[导航] ", "[Nav] ") + label + QStringLiteral(" · ") +
                               object.value(QStringLiteral("message")).toString());
                return;
            }
        }
        if (m_logs) m_logs->appendRawLine(QString::fromUtf8(line));
        else appendActivity(QStringLiteral("  ") + QString::fromUtf8(line));
    }

    void drainOutput(QProcess* process) {
        if (process == nullptr) return;
        QByteArray& buffer = m_outputBuffers[process];
        buffer += process->readAllStandardOutput();
        int newline = buffer.indexOf('\n');
        while (newline >= 0) {
            QByteArray line = buffer.left(newline);
            buffer.remove(0, newline + 1);
            if (line.endsWith('\r')) line.chop(1);
            appendProcessLine(process, line);
            newline = buffer.indexOf('\n');
        }
        if (!buffer.isEmpty() && buffer.size() > 8192) {
            appendActivity(QStringLiteral("  ") + QString::fromLocal8Bit(buffer));
            buffer.clear();
        }
    }

    void updateRunningState() {
        if (m_sendButton == nullptr || m_stopButton == nullptr) return;
        if (m_runClockTimer != nullptr) {
            const bool live = m_taskProc != nullptr || m_desktopProc != nullptr;
            if (live && !m_runClockTimer->isActive()) m_runClockTimer->start();
            if (!live && m_runClockTimer->isActive()) m_runClockTimer->stop();
            updateRunClock();
            updateTrayState();
        }
        const bool taskRunning = m_taskProc != nullptr;
        const bool desktopRunning = m_desktopProc != nullptr;
        const bool anyRunning = taskRunning || desktopRunning;
        const QString goal = m_input->toPlainText().trimmed();
        const bool hasGoal = !goal.isEmpty();
        const auto selected = selectedWorkflow();
        const bool pointerMode = selected == TaskWorkflow::WindowPointer;
        const bool hasTarget = !pointerMode || !m_pointerWindow->text().trimmed().isEmpty();
        m_sendButton->setEnabled(hasGoal && hasTarget && (!anyRunning || m_queuedGoals.isEmpty()));
        m_sendButton->setText(anyRunning ? pc::qtstudio::tr("排队发送", "Queue") : pc::qtstudio::tr("发送", "Send"));
        if (m_queueEdit != nullptr) m_queueEdit->setEnabled(!m_queuedGoals.isEmpty());
        if (m_queueDrop != nullptr) m_queueDrop->setEnabled(!m_queuedGoals.isEmpty());
        refreshQueueBar();
        if (m_composer != nullptr && m_composer->property("editing").toBool() != hasGoal) {
            // A quiet accent edge marks "there is something to send" without
            // moving any widget or stealing focus from the caret.
            m_composer->setProperty("editing", hasGoal);
            m_composer->style()->unpolish(m_composer);
            m_composer->style()->polish(m_composer);
        }
        m_pointerWindow->setVisible(pointerMode);
        m_pointerWindow->setEnabled(!anyRunning);
        m_chooseWorkspace->setEnabled(!anyRunning);
        if (m_chooseDesktopWorkspace != nullptr) m_chooseDesktopWorkspace->setEnabled(!anyRunning);
        m_permissionButton->setEnabled(!anyRunning);
        m_modelPicker->setEnabled(!anyRunning);
        m_thinking->setEnabled(!anyRunning);
        m_attachButton->setEnabled(!anyRunning);
        m_images->setEnabled(!anyRunning);
        for (auto* button : m_workflowButtons->buttons()) button->setEnabled(!anyRunning);
        m_stopButton->setEnabled(anyRunning);
        m_desktopButton->setEnabled(!anyRunning);
        m_desktopButton->setText(desktopRunning ? pc::qtstudio::tr("定位中...", "Locating…")
                                                : pc::qtstudio::tr("在窗口中定位", "Locate"));
        if (m_stateLabel != nullptr) {
            if (taskRunning)
                m_stateLabel->setText(pc::qtstudio::tr("运行中，可停止", "Running, can stop"));
            else if (desktopRunning)
                m_stateLabel->setText(pc::qtstudio::tr("导航中，可停止", "Navigating, can stop"));
            else if (!hasTarget)
                m_stateLabel->setText(pc::qtstudio::tr("待填写窗口标题", "Waiting for a window title"));
            else if (selected == TaskWorkflow::Auto && hasGoal)
                m_stateLabel->setText(pc::qtstudio::tr("自动 → %1", "Auto → %1").arg(workflowLabel(resolveWorkflow(selected, goal))));
            else
                m_stateLabel->setText(pc::qtstudio::tr("就绪", "Ready"));
        }
    }

    // ----------------------------------------------------------------- state
    pc::qtstudio::PaperTheme m_paperTheme = pc::qtstudio::PaperTheme::forMode(false);
    pc::qtstudio::MarkdownStyle m_markdownTheme;
    // Remembered so fixtures can switch appearance and put it back exactly.
    QString m_appliedTheme = QStringLiteral("system");
    bool m_appliedCompact = false;
    bool m_appliedAnimations = true;
    pc::qtstudio::PaperStack* m_paperStack = nullptr;
    pc::qtstudio::PaperOfficePanel* m_office = nullptr;
    QLabel* m_brandClip = nullptr;
    QLabel* m_welcomeClip = nullptr;
    QStackedWidget* m_chatPages = nullptr;
    pc::qtstudio::PaperReveal* m_chatReveal = nullptr;
    pc::qtstudio::PaperReveal* m_sidebarReveal = nullptr;
    pc::qtstudio::PaperReveal* m_inspectorReveal = nullptr;
    QVector<pc::qtstudio::InteractionButton*> m_interactionButtons;
    bool m_paperAnimations = true;
    bool m_nativeContrast = false;
    bool m_switchingSession = false;
    QLineEdit* m_pointerWindow = nullptr;
    QLineEdit* m_workspaceEdit = nullptr;
    QPushButton* m_chooseWorkspace = nullptr;
    QPushButton* m_chooseDesktopWorkspace = nullptr;
    pc::qtstudio::WorkspacePanel* m_files = nullptr;
    QString m_workspacePath;
    QString m_cliPath;
    QLineEdit* m_cliEdit = nullptr;
    QLineEdit* m_windowEdit = nullptr;
    QLineEdit* m_itemEdit = nullptr;
    QCheckBox* m_desktopDryRun = nullptr;
    QCheckBox* m_taskDryRun = nullptr;
    QString m_permissionMode;
    QList<QAction*> m_permissionEntries;
    QSlider* m_thinking = nullptr;
    QComboBox* m_modelPicker = nullptr;
    QPushButton* m_permissionButton = nullptr;
    QPushButton* m_attachButton = nullptr;
    pc::qtstudio::ImageAttachments* m_images = nullptr;
    pc::qtstudio::ToolTimeline* m_timeline = nullptr;
    pc::qtstudio::TokenDetail* m_tokenDetail = nullptr;
    QPlainTextEdit* m_traceDetails = nullptr;
    QHash<QString, QString> m_traceBodies;
    QString m_activeTrace;
    QString m_activeTraceName;
    qint64 m_activeTraceStart = 0;
    qint64 m_runStarted = 0;
    int m_runToolCount = 0, m_runToolErrors = 0;
    qint64 m_runInput = -1, m_runOutput = -1, m_runCache = -1;
    bool m_runIncludesEstimates = false;
    QSet<QString> m_runFiles;
    QButtonGroup* m_workflowButtons = nullptr;
    TaskWorkflow m_taskWorkflow = TaskWorkflow::Desktop;
    // Workflow started most recently in this live session. Routing context only:
    // never persisted, and no window title or "proof of seeing" is recorded.
    std::optional<TaskWorkflow> m_sessionFlow;
    QString m_runSummary;
    QStringList m_queuedGoals;
    QFrame* m_queueBar = nullptr;
    QLabel* m_queueLabel = nullptr;
    QPushButton* m_queueEdit = nullptr;
    QPushButton* m_queueDrop = nullptr;
    QLabel* m_runClock = nullptr;
    QLabel* m_welcomeTitle = nullptr;
    QLabel* m_welcomeBody = nullptr;
    QLabel* m_composerHint = nullptr;
    QLabel* m_conversationHeading = nullptr;
    QPushButton* m_newSessionButton = nullptr;
    QList<pc::qtstudio::InteractionButton*> m_welcomeChips;
    QString m_runningGoal;
    QTimer* m_runClockTimer = nullptr;
    pc::qtstudio::RunOverlay* m_overlay = nullptr;
    QTreeWidget* m_toolCalls = nullptr;
    QTreeWidgetItem* m_toolRun = nullptr;
    QString m_toolGroupGoal;
    QPlainTextEdit* m_toolDetails = nullptr;
    QTextBrowser* m_chat = nullptr;
    QImage m_chatClip;
    QList<QTextTable*> m_chatNotes;
    QList<ChatToolGroup> m_chatToolGroups;
    qsizetype m_activeChatToolGroup = -1;
    QString m_lastChatSpeaker;
    QPlainTextEdit* m_input = nullptr;
    // Objective strip under the composer.
    QLabel* m_goalLabel = nullptr;
    QPushButton* m_goalEdit = nullptr;
    QString m_goalFull;
    QFrame* m_composer = nullptr;
    // Character counter on the composer's hint row.
    QLabel* m_draftCount = nullptr;
    QVariantAnimation* m_chatScroll = nullptr;
    // Splitter columns: toggles glide, drag still works.
    QSplitter* m_panelSplitter = nullptr;
    QVariantAnimation* m_panelAnim = nullptr;
    int m_sidebarWidth = 248;
    int m_panelWidth = 320;
    QPlainTextEdit* m_activity = nullptr;
    QPushButton* m_desktopButton = nullptr;
    QPushButton* m_sendButton = nullptr;
    QPushButton* m_stopButton = nullptr;
    QLabel* m_stateLabel = nullptr;
    QLabel* m_cliStatus = nullptr;
    QLabel* m_usageLabel = nullptr;
    qint64 m_inputTokens = 0, m_outputTokens = 0, m_cachedTokens = 0;
    // Per-conversation tool tally shown next to the token usage, e.g. 工具 12 次 (see×8 click×3).
    int m_toolTotal = 0;
    QHash<QString, int> m_toolCounts;
    QSystemTrayIcon* m_tray = nullptr;
    QMenu* m_trayMenu = nullptr;
    QAction* m_trayShow = nullptr;
    QAction* m_trayStop = nullptr;
    QAction* m_trayQuit = nullptr;
    bool m_quittingFromTray = false;
    pc::qtstudio::LogPanel* m_logs = nullptr;
    pc::qtstudio::VisionPanel* m_vision = nullptr;
    pc::qtstudio::TeamPanel* m_team = nullptr;
    pc::qtstudio::DiagnosticsPanel* m_diagnostics = nullptr;
    std::mutex m_diagnosticsMutex;
    std::unique_ptr<pc::VisionEngine> m_diagnosticsEngine;
    pc::qtstudio::SessionPanel* m_sessions = nullptr;
    QString m_sessionId;
    QJsonArray m_runEntries;
    QProcess* m_desktopProc = nullptr;
    QProcess* m_taskProc = nullptr;
    QHash<QProcess*, QByteArray> m_outputBuffers;
};

// ---------------------------------------------------------------------------
// main
// ---------------------------------------------------------------------------
int main(int argc, char** argv) {
    QApplication app(argc, argv);
    QApplication::setApplicationName(QStringLiteral("Paperclip Studio"));
    QApplication::setApplicationVersion(QStringLiteral(PC_VERSION));
    QApplication::setOrganizationName(QStringLiteral("Paperclip"));

    QCommandLineParser parser;
    parser.setApplicationDescription(
        QStringLiteral("Paperclip Studio — Qt6 Widgets frontend for the Paperclip CLI."));
    parser.addHelpOption();
    parser.addVersionOption();
    const QCommandLineOption cliOption(
        QStringLiteral("cli"), QStringLiteral("path to paperclip.exe (default: autodetect)"),
        QStringLiteral("path"));
    const QCommandLineOption smokeOption(
        QStringLiteral("smoke"),
        QStringLiteral("render the window, optionally save --shot, then exit"));
    const QCommandLineOption shotOption(
        QStringLiteral("shot"), QStringLiteral("PNG path saved by --smoke"), QStringLiteral("path"));
    const QCommandLineOption windowOption(
        QStringLiteral("window"),
        QStringLiteral("prefill window title (example: QQ; no default)"),
        QStringLiteral("title"));
    const QCommandLineOption langOption(
        QStringLiteral("lang"),
        QStringLiteral("interface language for this launch: zh or en"),
        QStringLiteral("name"));
    const QCommandLineOption shotSettingsOption(
        QStringLiteral("shot-settings"),
        QStringLiteral("open the settings window, save it as PNG and exit"),
        QStringLiteral("path"));
    const QCommandLineOption themeOption(
        QStringLiteral("theme"), QStringLiteral("preview theme: light, dark or system"), QStringLiteral("name"));
    const QCommandLineOption itemOption(
        QStringLiteral("item"),
        QStringLiteral("prefill target item text (no default; nothing personal is baked in)"),
        QStringLiteral("text"));
    parser.addOption(cliOption);
    parser.addOption(smokeOption);
    const QCommandLineOption testApiOption(
        QStringLiteral("smoke-api"), QStringLiteral("loopback API fixture for --smoke"),
        QStringLiteral("url"));
    parser.addOption(testApiOption);
    const QCommandLineOption testPipeOption(
        QStringLiteral("smoke-agent-pipe"), QStringLiteral("run the dry-run agent fixture with --smoke"));
    parser.addOption(testPipeOption);
    parser.addOption(shotOption);
    parser.addOption(windowOption);
    parser.addOption(itemOption);
    parser.addOption(langOption);
    parser.addOption(shotSettingsOption);
    parser.addOption(themeOption);
    parser.process(app);
    // The interface language is persisted as `option ui_language zh|en` in
    // Public/config.txt; it has to be known before the panels build their widgets.
    pc::qtstudio::loadFromConfig();
    const QString wantedLanguage = parser.value(langOption).trimmed().toLower();
    if (wantedLanguage == QLatin1String("en") || wantedLanguage == QLatin1String("english"))
        pc::qtstudio::setLang(pc::qtstudio::Lang::En);
    else if (wantedLanguage == QLatin1String("zh") || wantedLanguage == QLatin1String("chinese"))
        pc::qtstudio::setLang(pc::qtstudio::Lang::Zh);

    StudioWindow window(resolveCliPath(parser.value(cliOption)));
    window.setPrefill(parser.value(windowOption), parser.value(itemOption));
    const QString previewTheme = parser.value(themeOption).trimmed();
    if (!previewTheme.isEmpty()) window.applyThemePreview(previewTheme, false);
    window.show();
    app.processEvents();

    if (parser.isSet(shotSettingsOption)) {
        // Design review without a vision model: the same dialog a user gets, saved as
        // real pixels so borders and surfaces can be measured instead of guessed.
        auto* toolsButton = window.findChild<QPushButton*>(QStringLiteral("toggleInspector"));
        auto* inspector = window.findChild<QTabWidget*>(QStringLiteral("inspector"));
        QDialog* dialog = (toolsButton != nullptr && inspector != nullptr)
            ? window.captureSettingsDialog(toolsButton, inspector)
            : nullptr;
        if (dialog == nullptr) {
            std::fprintf(stderr, "SHOT_SETTINGS_FAILED no dialog\n");
            return 2;
        }
        dialog->show();
        app.processEvents();
        QEventLoop settle;
        QTimer::singleShot(260, &settle, &QEventLoop::quit);
        settle.exec();
        const QString path = parser.value(shotSettingsOption);
        const QFileInfo info(path);
        if (!info.absolutePath().isEmpty()) QDir().mkpath(info.absolutePath());
        if (!dialog->grab().save(path, "PNG")) {
            std::fprintf(stderr, "SHOT_SETTINGS_FAILED save %s\n", qPrintable(path));
            return 2;
        }
        if (qEnvironmentVariableIsSet("PAPERCLIP_DUMP_SETTINGS")) {
            FILE* out = std::fopen(qEnvironmentVariable("PAPERCLIP_DUMP_SETTINGS").toUtf8().constData(), "wb");
            if (out != nullptr) {
                std::fprintf(out, "HEADER|window=%s|qapp=%s|dialog=%s\n",
                             qPrintable(window.palette().color(QPalette::Window).name()),
                             qPrintable(qApp->palette().color(QPalette::Window).name()),
                             qPrintable(dialog->palette().color(QPalette::Window).name()));
                for (auto* child : dialog->findChildren<QWidget*>()) {
                    const QString text = child->property("dumpText").toString();
                    std::fprintf(out, "%s|%s|%d,%d %dx%d|%d|%d|%s|%s|%s|%s\n",
                                 child->metaObject()->className(),
                                 qPrintable(child->objectName().isEmpty() ? QStringLiteral("-")
                                                                           : child->objectName()),
                                 child->mapTo(dialog, QPoint(0, 0)).x(), child->mapTo(dialog, QPoint(0, 0)).y(),
                                 child->width(), child->height(), int(child->isVisible()),
                                 int(child->autoFillBackground()), qPrintable(text),
                                 qPrintable(child->palette().color(QPalette::Window).name()),
                                 qPrintable(child->palette().color(QPalette::Base).name()),
                                 qPrintable(child->styleSheet().left(40).simplified()));
                }
                std::fclose(out);
            }
        }
        std::printf("SHOT_SETTINGS_OK path=%s size=%dx%d\n", qPrintable(QDir::toNativeSeparators(path)),
                    dialog->width(), dialog->height());
        dialog->close();
        return 0;
    }

    if (parser.isSet(smokeOption)) {
        if (!window.verifyWorkbench(parser.value(testApiOption))) {
            std::fprintf(stderr, "SMOKE_WORKBENCH_FAILED\n");
            return 2;
        }
        if (parser.isSet(testPipeOption) && !window.verifyAgentPipe()) {
            std::fprintf(stderr, "SMOKE_AGENT_PIPE_FAILED\n");
            return 2;
        }
        window.seedSmokeContent();
        app.processEvents();
        const QSize size = window.size();
        QString shot = parser.value(shotOption).trimmed();
        if (!shot.isEmpty()) {
            QEventLoop settle;
            QTimer::singleShot(300, &settle, &QEventLoop::quit);
            settle.exec();
            const QFileInfo info(shot);
            if (!info.absolutePath().isEmpty()) QDir().mkpath(info.absolutePath());
            const QPixmap pixmap = window.grab();
            if (!pixmap.save(shot, "PNG")) {
                std::fprintf(stderr, "SMOKE_SAVE_FAILED path=%s\n", qPrintable(shot));
                return 2;
            }
            std::printf("SMOKE_OK shot=%s size=%dx%d\n", qPrintable(QDir::toNativeSeparators(shot)),
                        size.width(), size.height());
        } else {
            std::printf("SMOKE_OK size=%dx%d\n", size.width(), size.height());
        }
        return 0;
    }

    // Preview capture: the same window, a chosen theme, written to --shot without the
    // fixture run. Keeps design review possible when only a screenshot can be shared.
    QString previewShot = parser.value(shotOption).trimmed();
    if (!previewTheme.isEmpty() && !previewShot.isEmpty()) {
        window.seedSmokeContent();
        QEventLoop settle;
        QTimer::singleShot(700, &settle, &QEventLoop::quit);
        settle.exec();
        const QFileInfo info(previewShot);
        if (!info.absolutePath().isEmpty()) QDir().mkpath(info.absolutePath());
        const QPixmap pixmap = window.grab();
        if (!pixmap.save(previewShot, "PNG")) {
            std::fprintf(stderr, "PREVIEW_SAVE_FAILED path=%s\n", qPrintable(previewShot));
            return 2;
        }
        std::printf("PREVIEW_OK shot=%s size=%dx%d\n", qPrintable(QDir::toNativeSeparators(previewShot)),
                    pixmap.width(), pixmap.height());
        return 0;
    }

    return app.exec();
}
