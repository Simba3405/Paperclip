// paperclip/apps/paperclip_qt_studio.cpp
//
// Paperclip Qt Studio — a Qt6 Widgets frontend for the Paperclip desktop agent.
//
// Scope of this file (task-3): a real, shippable Qt Widgets shell that
//   * drives the *formal CLI* for local desktop navigation
//       paperclip.exe --desktop-open --window <TITLE> --item <ITEM>
//   * runs an agent task through the CLI with streaming output
//       paperclip.exe "<goal>" [--dry-run]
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
#include <QFileInfo>
#include <QFontDatabase>
#include <QHash>
#include <QJsonDocument>
#include <QJsonObject>
#include <QPointer>
#include <QProcess>
#include <QShortcut>
#include <QStandardPaths>
#include <QTextCursor>
#include <QTime>
#include <QTimer>

#include <cstdio>
#include <utility>

#include "workspace_panel.h"
#include "vision_panel.h"
#include "settings_panel.h"
#include "session_panel.h"
#include "diagnostics_panel.h"
#include "team_panel.h"
#include "paperclip/agent/settings.h"
#include "paperclip/vision/engine.h"

namespace {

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

QString chatBlock(const QString& who, const QString& text, const QString& color,
                  const QString& time) {
    QString body = text.toHtmlEscaped();
    body.replace(QLatin1Char('\n'), QStringLiteral("<br/>"));
    // <p> blocks (not <div>): Qt's rich text layout treats every <p> as a real
    // block, so consecutive messages never run into one another.
    const QString header =
        QStringLiteral("<p style='margin:10px 0 2px 0;'>"
                       "<span style='color:%1;font-weight:600;'>%2</span>"
                       "<span style='color:#94A3B8;font-size:9pt;'>&nbsp;&nbsp;%3</span>"
                       "</p>")
            .arg(color, who.toHtmlEscaped(), time);
    const QString content =
        QStringLiteral("<p style='margin:0 0 6px 0;'>%1</p>").arg(body);
    return header + content;
}

QString processErrorText(QProcess::ProcessError error) {
    switch (error) {
        case QProcess::FailedToStart:
            return QStringLiteral("无法启动（CLI 路径不存在、无执行权限或被拦截）");
        case QProcess::Crashed:
            return QStringLiteral("进程崩溃");
        case QProcess::Timedout:
            return QStringLiteral("启动超时");
        case QProcess::WriteError:
            return QStringLiteral("写入失败");
        case QProcess::ReadError:
            return QStringLiteral("读取失败");
        case QProcess::UnknownError:
        default:
            return QStringLiteral("未知错误");
    }
}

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
        setWindowTitle(QStringLiteral("Paperclip"));
        setMinimumSize(960, 660);
        resize(1280, 820);
        buildUi();
        pc::Config appearance;
        pc::ConfigStore appearanceStore(appearance);
        appearanceStore.load(false);
        applyAppearance(QString::fromStdString(appearance.optStr("studio_theme", "system")),
                        appearance.optBool("ui_compact", false),
                        appearance.optBool("ui_animations", true));
        appendActivity(QStringLiteral("Paperclip Qt Studio 启动（Qt Widgets 前端）"));
        if (!m_cliEdit->text().trimmed().isEmpty()) {
            appendActivity(QStringLiteral("[CLI] ") + m_cliEdit->text().trimmed());
        } else {
            appendActivity(QStringLiteral("[提示] 未找到 paperclip.exe：可用 --cli 或 "
                                          "PAPERCLIP_CLI 指定路径。"));
        }
        updateRunningState();
    }

    ~StudioWindow() override {
        delete m_diagnostics;  // joins diagnostic workers before their engine is destroyed
        for (QProcess** slot : {&m_desktopProc, &m_taskProc}) {
            if (*slot == nullptr) continue;
            (*slot)->terminate();
            if (!(*slot)->waitForFinished(300)) (*slot)->kill();
        }
    }

    bool verifyWorkbench() {
        auto* presets = findChild<QPushButton*>(QStringLiteral("taskPresets"));
        auto* tools = findChild<QPushButton*>(QStringLiteral("toggleInspector"));
        auto* inspector = findChild<QTabWidget*>(QStringLiteral("inspector"));
        if (!presets || !presets->menu() || presets->menu()->actions().size() != 4 ||
            !tools || !inspector || !inspector->isHidden()) return false;
        for (auto* action : presets->menu()->actions()) {
            m_input->setPlainText(QStringLiteral("草稿"));
            action->trigger();
            if (!m_input->toPlainText().startsWith(QStringLiteral("草稿\n\n")) ||
                m_input->textCursor().selectedText() != QStringLiteral("[填写目标]") || m_taskProc)
                return false;
        }
        m_input->clear();
        tools->click();
        if (inspector->isHidden()) return false;
        tools->click();
        return inspector->isHidden() && m_taskDryRun->isChecked();
    }

    void seedSmokeContent() {
        appendChat(QStringLiteral("你"),
                   QStringLiteral("在本地窗口里定位目标条目，切到前台并截图确认。"),
                   QStringLiteral("#2563EB"));
        appendChat(QStringLiteral("Paperclip"),
                   QStringLiteral("（smoke 示例）已收到目标：本地窗口导航 + 截图确认。"
                                  "默认 dry-run，不会注入真实键盘鼠标。"),
                   QStringLiteral("#0F766E"));
        appendChat(QStringLiteral("系统"),
                   QStringLiteral("smoke 模式：以上是渲染用示例对话，未调用模型或 CLI，"
                                  "未产生任何真实操作。"),
                   QStringLiteral("#64748B"));
        appendActivity(QStringLiteral("[smoke] 前端冒烟：仅构建并渲染窗口，不启动子进程"));
        appendActivity(QStringLiteral("[smoke] 导航契约：paperclip.exe --desktop-open "
                                      "--window \"<标题>\" --item \"<条目>\" --dry-run"));
        appendActivity(QStringLiteral("[smoke] 运行契约：paperclip.exe \"<目标>\" --dry-run"));
        // Neutral demo values only when the fields are still empty; explicit
        // --window/--item values are never overwritten.
        if (m_windowEdit->text().trimmed().isEmpty())
            m_windowEdit->setText(QStringLiteral("示例窗口"));
        if (m_itemEdit->text().trimmed().isEmpty())
            m_itemEdit->setText(QStringLiteral("示例条目"));
        updateRunningState();
    }

    // Prefill from --window/--item (used by smoke and by scripted launches).
    void setPrefill(const QString& windowTitle, const QString& item) {
        if (!windowTitle.isEmpty()) m_windowEdit->setText(windowTitle);
        if (!item.isEmpty()) m_itemEdit->setText(item);
        updateRunningState();
    }

private:
    // ---------------------------------------------------------------- styling
    void applyAppearance(const QString& theme, bool compact, bool animations) {
        const bool dark = theme == QStringLiteral("dark") || (theme == QStringLiteral("system") &&
            QGuiApplication::styleHints()->colorScheme() == Qt::ColorScheme::Dark);
        setPalette(qApp->style()->standardPalette());
        if (dark) {
            QPalette p = palette();
            p.setColor(QPalette::Window, QColor("#202124"));
            p.setColor(QPalette::Base, QColor("#202124"));
            p.setColor(QPalette::WindowText, QColor("#F0F0F2"));
            p.setColor(QPalette::Text, QColor("#F0F0F2"));
            p.setColor(QPalette::Button, QColor("#303136"));
            p.setColor(QPalette::ButtonText, QColor("#F0F0F2"));
            setPalette(p);
        }
        qApp->setEffectEnabled(Qt::UI_AnimateMenu, animations);
        QString sheet = QStringLiteral(R"(
            QMainWindow { background: #F5F5F6; }
            QWidget#conversation { background: #FFFFFF; border: 1px solid #E3E4E8; border-radius: 8px; }
            QLabel#conversationTitle { font-size: 14pt; font-weight: 600; color: #18181B; }
            QTextBrowser#transcript { border: none; background: #FFFFFF; }
            QFrame#composer { border: 1px solid #DADCE2; border-radius: 8px; background: #FFFFFF; }
            QPlainTextEdit#promptInput { border: none; background: #FFFFFF; }
            QTabWidget::pane { border: 1px solid #E3E4E8; background: #F9F9FA; }
            QTabBar::tab { background: #EDEDF0; padding: 7px 10px; margin-right: 2px; }
            QTabBar::tab:selected { background: #FFFFFF; color: #18181B; }
            QPushButton:checked { background: #E7EEFF; border-color: #BDD0FA; }
            QWidget { color: #1F2937; font-size: 10pt; }
            QGroupBox {
                background: #FFFFFF;
                border: 1px solid #E2E8F0;
                border-radius: 10px;
                margin-top: 16px;
                padding: 12px;
                font-weight: 600;
            }
            QGroupBox::title {
                subcontrol-origin: margin;
                subcontrol-position: top left;
                left: 12px;
                padding: 0 4px;
                color: #334155;
            }
            QLabel#appTitle { font-size: 17pt; font-weight: 700; color: #0F172A; }
            QLabel#dimText { color: #64748B; }
            QLabel#monoText { color: #475569; font-family: Consolas, monospace; font-size: 9pt; }
            QLineEdit, QPlainTextEdit, QTextBrowser {
                background: #FFFFFF;
                border: 1px solid #DDE4EE;
                border-radius: 6px;
                padding: 5px 7px;
                selection-background-color: #BFDBFE;
                selection-color: #0F172A;
            }
            QLineEdit:focus, QPlainTextEdit:focus, QTextBrowser:focus { border-color: #2563EB; }
            QPushButton {
                background: #FFFFFF;
                border: 1px solid #D7DEE8;
                border-radius: 6px;
                padding: 6px 12px;
                color: #1F2937;
            }
            QPushButton:hover { background: #F1F5F9; }
            QPushButton:pressed { background: #E2E8F0; }
            QPushButton:disabled { color: #9AA4B2; background: #F4F6F9; border-color: #E6EBF2; }
            QPushButton#primaryButton {
                background: #2563EB;
                border-color: #2563EB;
                color: #FFFFFF;
                font-weight: 600;
            }
            QPushButton#primaryButton:hover { background: #1D4ED8; }
            QPushButton#primaryButton:disabled { background: #BFDBFE; border-color: #BFDBFE; color: #FFFFFF; }
            QStatusBar { background: #FFFFFF; border-top: 1px solid #E2E8F0; color: #475569; }
            QSplitter::handle { background: transparent; width: 8px; }
            QScrollBar:vertical { width: 9px; background: transparent; }
            QScrollBar::handle:vertical { background: #CBD5E1; border-radius: 4px; min-height: 28px; }
            QScrollBar::add-line:vertical, QScrollBar::sub-line:vertical { height: 0; }
        )");
        if (dark) {
            const std::pair<const char*, const char*> colors[] = {
                {"#FFFFFF", "#26272B"}, {"#F5F5F6", "#202124"}, {"#F9F9FA", "#242529"},
                {"#EDEDF0", "#303136"}, {"#18181B", "#F0F0F2"}, {"#1F2937", "#E9E9EB"},
                {"#0F172A", "#F0F0F2"}, {"#334155", "#D4D4D8"}, {"#475569", "#B8BAC1"},
                {"#64748B", "#A6A8B1"}, {"#E3E4E8", "#3D3F45"}, {"#DADCE2", "#484A51"},
                {"#D7DEE8", "#484A51"}, {"#DDE4EE", "#484A51"}, {"#E2E8F0", "#3D3F45"},
                {"#F1F5F9", "#363840"}, {"#F4F6F9", "#303136"}, {"#E6EBF2", "#393B42"},
                {"#E7EEFF", "#343D55"}, {"#BDD0FA", "#58698A"}, {"#BFDBFE", "#444E68"}
            };
            for (const auto& color : colors) sheet.replace(QLatin1String(color.first), QLatin1String(color.second));
            sheet += QStringLiteral("QPushButton#primaryButton { color: white; }");
        }
        if (compact) sheet += QStringLiteral("QPushButton { padding: 3px 9px; } QTabBar::tab { padding: 4px 8px; }");
        setStyleSheet(sheet);
    }

    // ------------------------------------------------------------------- UI
    void buildUi() {
        auto* central = new QWidget(this);
        auto* root = new QVBoxLayout(central);
        root->setContentsMargins(18, 14, 18, 10);
        root->setSpacing(12);

        // header
        auto* header = new QHBoxLayout();
        auto* title = new QLabel(QStringLiteral("Paperclip Qt Studio"), central);
        title->setObjectName(QStringLiteral("appTitle"));
        auto* workspace = new QLabel(QDir::current().dirName(), central);
        workspace->setObjectName(QStringLiteral("dimText"));
        workspace->setToolTip(QDir::currentPath());
        header->addWidget(title);
        header->addSpacing(12);
        header->addWidget(workspace);
        header->addStretch(1);
        root->addLayout(header);

        // three columns
        auto* splitter = new QSplitter(Qt::Horizontal, central);
        splitter->setChildrenCollapsible(false);
        auto* sidebar = new QTabWidget(splitter);
        m_sessions = new pc::qtstudio::SessionPanel(sidebar);
        m_sessions->setSessionsDirectory(QDir::current().filePath(QStringLiteral("UserData/sessions")));
        m_sessions->setOpenCallback([this](const QString& id) { openSession(id); });
        sidebar->addTab(m_sessions, QStringLiteral("会话"));
        sidebar->addTab(buildNavigationPanel(), QStringLiteral("桌面导航"));
        splitter->addWidget(sidebar);
        splitter->addWidget(buildChatPanel());
        auto* inspector = new QTabWidget(splitter);
        inspector->setObjectName(QStringLiteral("inspector"));
        inspector->setMinimumWidth(300);
        inspector->addTab(buildActivityPanel(), QStringLiteral("活动"));
        auto* files = new pc::qtstudio::WorkspacePanel(inspector);
        files->setInsertCallback([this](const QString& path, const QString& text) {
            m_input->insertPlainText(QStringLiteral("\n文件 %1：\n%2\n").arg(QFileInfo(path).fileName(), text.left(3000)));
            m_input->setFocus();
        });
        inspector->addTab(files, QStringLiteral("文件"));
        m_logs = new pc::qtstudio::LogPanel(inspector);
        inspector->addTab(m_logs, QStringLiteral("日志"));
        m_vision = new pc::qtstudio::VisionPanel(inspector);
        inspector->addTab(m_vision, QStringLiteral("视觉"));
        m_diagnostics = new pc::qtstudio::DiagnosticsPanel(inspector);
        const int diagnosticsIndex = inspector->addTab(m_diagnostics, QStringLiteral("诊断"));
        connect(inspector, &QTabWidget::currentChanged, this, [this, diagnosticsIndex](int tab) {
            if (tab != diagnosticsIndex || m_diagnosticsEngine) return;
            pc::Config config;
            pc::ConfigStore store(config);
            store.load(false);
            auto engine = std::make_unique<pc::VisionEngine>();
            if (!engine->initialize(config.vision())) {
                statusBar()->showMessage(QStringLiteral("本地诊断引擎初始化失败"), 4000);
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
                    statusBar()->showMessage(QStringLiteral("当前权限或运行状态不允许回放"), 4000);
                    return false;
                }
                return QMessageBox::warning(this, QStringLiteral("确认真实输入回放"),
                    QStringLiteral("回放「%1」会向桌面发送真实鼠标和键盘输入。继续？").arg(name),
                    QMessageBox::Yes | QMessageBox::No, QMessageBox::No) == QMessageBox::Yes;
            });
        m_team = new pc::qtstudio::TeamPanel(inspector);
        inspector->addTab(m_team, QStringLiteral("团队"));
        auto* plugins = new pc::qtstudio::PluginPanel(inspector);
        plugins->setPluginsRoot(QDir::current().filePath(QStringLiteral("plugins")));
        plugins->setConfigPath(QDir::current().filePath(QStringLiteral("Public/config.json")));
        plugins->setToggleCallback([this](const QString&, bool) {
            statusBar()->showMessage(QStringLiteral("插件设置已保存，下次运行任务时生效"), 5000);
        });
        const int pluginsIndex = inspector->addTab(plugins, QStringLiteral("插件"));
        auto* toolsButton = new QPushButton(QStringLiteral("工具面板"), central);
        toolsButton->setObjectName(QStringLiteral("toggleInspector"));
        toolsButton->setCheckable(true);
        header->addWidget(toolsButton);
        connect(toolsButton, &QPushButton::toggled, inspector, &QWidget::setVisible);
        auto* pluginsButton = new QPushButton(QStringLiteral("插件"), central);
        header->addWidget(pluginsButton);
        connect(pluginsButton, &QPushButton::clicked, this, [=] {
            toolsButton->setChecked(true);
            inspector->setCurrentIndex(pluginsIndex);
        });
        auto* settingsButton = new QPushButton(QStringLiteral("设置"), central);
        header->addWidget(settingsButton);
        connect(settingsButton, &QPushButton::clicked, this, [this, toolsButton, inspector] {
            QDialog dialog(this);
            dialog.setWindowTitle(QStringLiteral("设置"));
            dialog.resize(850, 680);
            auto* layout = new QVBoxLayout(&dialog);
            auto* settings = new pc::SettingsPanel(&dialog);
            layout->addWidget(settings);
            settings->setAppearanceCallback([this](const QString& theme, const QString&, bool compact, bool animations) {
                applyAppearance(theme, compact, animations);
            });
            settings->setLiveVisionEnabled(m_vision->live());
            settings->setLiveVisionCallback([=](bool enabled) {
                if (enabled == m_vision->live()) return;
                if (enabled) {
                    toolsButton->setChecked(true);
                    inspector->setCurrentWidget(m_vision);
                    m_vision->startLive();
                } else m_vision->stopLive();
            });
            dialog.exec();
        });
        splitter->addWidget(inspector);
        splitter->setStretchFactor(0, 0);
        splitter->setStretchFactor(1, 1);
        splitter->setStretchFactor(2, 0);
        splitter->setSizes({248, 710, 320});
        inspector->hide();
        root->addWidget(splitter, 1);

        setCentralWidget(central);

        // status bar
        statusBar()->showMessage(QStringLiteral("就绪"));
        m_cliStatus = new QLabel(this);
        m_cliStatus->setObjectName(QStringLiteral("dimText"));
        const QString cli = m_cliEdit != nullptr ? m_cliEdit->text().trimmed() : QString();
        m_cliStatus->setText(cli.isEmpty() ? QStringLiteral("CLI: 未找到")
                                          : QStringLiteral("CLI: ") + QFileInfo(cli).fileName());
        m_cliStatus->setToolTip(cli);
        m_usageLabel = new QLabel(this);
        statusBar()->addPermanentWidget(m_usageLabel);
        updateUsage();
        statusBar()->addPermanentWidget(m_cliStatus);
    }

    QWidget* buildNavigationPanel() {
        auto* panel = new QWidget(this);
        auto* layout = new QVBoxLayout(panel);
        layout->setContentsMargins(0, 0, 0, 0);
        layout->setSpacing(12);

        auto* box = new QGroupBox(QStringLiteral("本地应用导航"), panel);
        auto* body = new QVBoxLayout(box);
        body->setContentsMargins(12, 18, 12, 12);
        body->setSpacing(8);

        auto* hint = new QLabel(
            QStringLiteral("通过正式 CLI 在本地窗口中定位条目；<b>不会真实操作目标应用</b>。"
                           "字段不预填私人内容，请按本次目标输入。"),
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
            QStringLiteral("窗口标题（例如：QQ / 记事本 / 微信，不会默认填入）"));
        m_itemEdit = new QLineEdit(box);
        m_itemEdit->setClearButtonEnabled(true);
        m_itemEdit->setPlaceholderText(QStringLiteral("目标条目文本（用实际要定位的名称）"));
        form->addRow(QStringLiteral("窗口标题"), m_windowEdit);
        form->addRow(QStringLiteral("目标条目"), m_itemEdit);
        body->addLayout(form);

        m_desktopDryRun = new QCheckBox(QStringLiteral("仅演练（dry-run，不注入真实输入）"), box);
        m_desktopDryRun->setChecked(true);
        body->addWidget(m_desktopDryRun);

        auto* buttons = new QHBoxLayout();
        buttons->setSpacing(8);
        m_desktopButton = new QPushButton(QStringLiteral("在窗口中定位"), box);
        m_desktopButton->setObjectName(QStringLiteral("primaryButton"));
        auto* copyButton = new QPushButton(QStringLiteral("复制 CLI 命令"), box);
        buttons->addWidget(m_desktopButton);
        buttons->addWidget(copyButton);
        body->addLayout(buttons);

        auto* contract = new QLabel(
            QStringLiteral("CLI 形式：paperclip.exe --desktop-open --window &lt;标题&gt; "
                           "--item &lt;条目&gt;"),
            box);
        contract->setObjectName(QStringLiteral("monoText"));
        contract->setWordWrap(true);
        body->addWidget(contract);

        connect(m_desktopButton, &QPushButton::clicked, this, [this] { onDesktopOpen(); });
        connect(copyButton, &QPushButton::clicked, this, [this] { onCopyDesktopCommand(); });
        layout->addWidget(box);

        // CLI picker — lets the lead point the frontend at any build without
        // relinking, and makes the dependency explicit.
        auto* cliBox = new QGroupBox(QStringLiteral("CLI 可执行文件"), panel);
        auto* cliBody = new QVBoxLayout(cliBox);
        cliBody->setContentsMargins(12, 18, 12, 12);
        cliBody->setSpacing(8);
        m_cliEdit = new QLineEdit(m_cliPath, cliBox);
        m_cliEdit->setPlaceholderText(QStringLiteral("paperclip.exe（自动探测或 --cli）"));
        m_cliEdit->setClearButtonEnabled(true);
        auto* chooseRow = new QHBoxLayout();
        auto* chooseButton = new QPushButton(QStringLiteral("选择..."), cliBox);
        auto* refreshButton = new QPushButton(QStringLiteral("重新探测"), cliBox);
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
                appendActivity(QStringLiteral("[CLI] 自动探测失败：paperclip.exe 不在应用目录或 PATH。"));
            } else {
                m_cliEdit->setText(found);
                appendActivity(QStringLiteral("[CLI] 重新探测到：") + found);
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
        auto* heading = new QLabel(QStringLiteral("任务会话"), box);
        heading->setObjectName(QStringLiteral("conversationTitle"));
        toolbar->addWidget(heading);
        toolbar->addStretch(1);
        auto* fresh = new QPushButton(QStringLiteral("＋ 新建会话"), box);
        toolbar->addWidget(fresh);
        body->addLayout(toolbar);
        connect(fresh, &QPushButton::clicked, this, [this] {
            if (m_taskProc) {
                statusBar()->showMessage(QStringLiteral("请先结束当前任务"), 3000);
                return;
            }
            m_sessionId.clear();
            m_sessions->setCurrentSessionId(QString());
            m_chat->clear();
            m_input->clear();
            m_inputTokens = m_outputTokens = m_cachedTokens = 0;
            updateUsage();
            m_input->setFocus();
        });

        m_chat = new QTextBrowser(box);
        m_chat->setReadOnly(true);
        m_chat->setOpenExternalLinks(false);
        m_chat->setMinimumHeight(220);
        m_chat->setObjectName(QStringLiteral("transcript"));
        m_chat->document()->setDocumentMargin(14);
        body->addWidget(m_chat, 1);

        auto* composer = new QFrame(box);
        composer->setObjectName(QStringLiteral("composer"));
        auto* compose = new QVBoxLayout(composer);
        compose->setContentsMargins(12, 8, 12, 8);
        compose->setSpacing(6);
        m_input = new QPlainTextEdit(composer);
        m_input->setObjectName(QStringLiteral("promptInput"));
        m_input->setPlaceholderText(
            QStringLiteral("输入任务目标，例如：打开设置面板并截图确认。"
                           "默认 dry-run；取消勾选后才会真实执行。"));
        m_input->setFixedHeight(78);
        compose->addWidget(m_input);

        auto* bottom = new QHBoxLayout();
        bottom->setSpacing(8);
        m_taskDryRun = new QCheckBox(QStringLiteral("仅演练（--dry-run）"), box);
        m_taskDryRun->setChecked(true);
        m_taskDryRun->setToolTip(
            QStringLiteral("默认 dry-run：CLI 只输出将要执行的动作，不注入真实输入。"
                           "取消勾选会真实执行，需要确认。"));
        m_stateLabel = new QLabel(QStringLiteral("就绪"), box);
        m_stateLabel->setObjectName(QStringLiteral("dimText"));
        m_sendButton = new QPushButton(QStringLiteral("发送"), box);
        m_sendButton->setObjectName(QStringLiteral("primaryButton"));
        m_sendButton->setToolTip(QStringLiteral("Ctrl+Enter"));
        m_stopButton = new QPushButton(QStringLiteral("停止"), box);
        m_stopButton->setEnabled(false);
        auto* presets = new QPushButton(QStringLiteral("任务预设"), composer);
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
                const auto placeholder = m_input->document()->find(QStringLiteral("[填写目标]"), start);
                if (!placeholder.isNull()) m_input->setTextCursor(placeholder);
            });
        };
        addPreset(QStringLiteral("资料调研"), QStringLiteral("调研主题：[填写目标]\n汇总关键结论，附来源链接，区分事实和推测。"));
        addPreset(QStringLiteral("文件整理"), QStringLiteral("目录：[填写目标]\n先检查现状并给出整理方案。未确认前不要移动、覆盖或删除文件。"));
        addPreset(QStringLiteral("软件操作"), QStringLiteral("目标：[填写目标]\n先观察指定窗口，明确目标后操作，并再次观察确认结果。"));
        addPreset(QStringLiteral("编码与测试"), QStringLiteral("需求：[填写目标]\n先检查现有代码和测试，做最小必要修改，运行相关测试并报告结果。"));
        presets->setMenu(presetMenu);
        bottom->addWidget(presets);
        bottom->addWidget(m_taskDryRun);
        bottom->addSpacing(8);
        bottom->addWidget(m_stateLabel, 1);
        bottom->addWidget(m_sendButton);
        bottom->addWidget(m_stopButton);
        compose->addLayout(bottom);
        body->addWidget(composer);

        connect(m_sendButton, &QPushButton::clicked, this, [this] { onSend(); });
        connect(m_stopButton, &QPushButton::clicked, this, [this] { onStop(); });
        connect(m_input, &QPlainTextEdit::textChanged, this, [this] { updateRunningState(); });

        auto* shortcut = new QShortcut(QKeySequence(QStringLiteral("Ctrl+Return")), m_input);
        connect(shortcut, &QShortcut::activated, this, [this] { onSend(); });

        box->setMinimumWidth(420);
        return box;
    }

    QWidget* buildActivityPanel() {
        auto* box = new QGroupBox(QStringLiteral("Activity / 工具事件"), this);
        auto* body = new QVBoxLayout(box);
        body->setContentsMargins(12, 18, 12, 12);
        body->setSpacing(8);

        auto* hint = new QLabel(
            QStringLiteral("CLI stdout/stderr 实时追加；失败会如实显示，不伪造成功。"), box);
        hint->setObjectName(QStringLiteral("dimText"));
        hint->setWordWrap(true);
        body->addWidget(hint);

        m_activity = new QPlainTextEdit(box);
        m_activity->setReadOnly(true);
        m_activity->setMaximumBlockCount(4000);
        m_activity->setFont(QFontDatabase::systemFont(QFontDatabase::FixedFont));
        m_activity->setPlaceholderText(
            QStringLiteral("运行导航或任务后，命令、工具事件与退出码会出现在这里。"));
        body->addWidget(m_activity, 1);

        auto* row = new QHBoxLayout();
        auto* clearButton = new QPushButton(QStringLiteral("清空"), box);
        auto* copyButton = new QPushButton(QStringLiteral("复制日志"), box);
        row->addWidget(clearButton);
        row->addWidget(copyButton);
        row->addStretch(1);
        body->addLayout(row);

        connect(clearButton, &QPushButton::clicked, this, [this] { m_activity->clear(); });
        connect(copyButton, &QPushButton::clicked, this, [this] {
            QGuiApplication::clipboard()->setText(m_activity->toPlainText());
            statusBar()->showMessage(QStringLiteral("Activity 日志已复制"), 2500);
        });

        box->setMinimumWidth(300);
        box->setMaximumWidth(520);
        return box;
    }

    // ------------------------------------------------------------ chat/activity
    void openSession(const QString& id) {
        if (m_taskProc) {
            statusBar()->showMessage(QStringLiteral("请先结束当前任务再切换会话"), 3000);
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
        m_sessionId = id;
        m_sessions->setCurrentSessionId(id);
        m_chat->clear();
        for (const auto& entry : doc.value(QStringLiteral("messages")).toArray()) {
            const QJsonObject item = entry.toObject();
            const QString role = item.value(QStringLiteral("role")).toString();
            const QString text = item.value(QStringLiteral("text")).toString();
            if (role == QStringLiteral("user")) appendChat(QStringLiteral("你"), text, QStringLiteral("#2563EB"));
            else if (role == QStringLiteral("assistant")) appendChat(QStringLiteral("Paperclip"), text, QStringLiteral("#0F766E"));
            else if (role == QStringLiteral("tool")) {
                const auto name = item.value(QStringLiteral("tool")).toString();
                appendSystem(name + QStringLiteral(" · ") + item.value(QStringLiteral("observation")).toString());
            } else if (role == QStringLiteral("system")) appendSystem(text);
        }
        const auto usage = doc.value(QStringLiteral("usage")).toObject();
        m_inputTokens = usage.value(QStringLiteral("prompt")).toInteger();
        m_outputTokens = usage.value(QStringLiteral("completion")).toInteger();
        m_cachedTokens = usage.value(QStringLiteral("cached")).toInteger();
        updateUsage();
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
        if (!error.isEmpty()) appendActivity(QStringLiteral("[保存失败] ") + error);
        m_runEntries = {};
        m_sessions->setRunningSessionId(QString());
        m_sessions->reload();
    }

    void recordMessage(const QString& role, const QString& text) {
        m_runEntries.append(QJsonObject{{QStringLiteral("role"), role}, {QStringLiteral("text"), text},
            {QStringLiteral("ts"), QDateTime::currentMSecsSinceEpoch()}});
    }

    void appendChat(const QString& who, const QString& text, const QString& color) {
        if (m_chat == nullptr) return;
        const QString time = QStringLiteral("· ") + QTime::currentTime().toString(QStringLiteral("HH:mm"));
        // insertHtml() only inserts a fragment inside the current block; start a
        // fresh block first, otherwise consecutive messages share a paragraph.
        QTextCursor cursor = m_chat->textCursor();
        cursor.movePosition(QTextCursor::End);
        if (!m_chat->document()->isEmpty()) cursor.insertBlock();
        cursor.insertHtml(chatBlock(who, text, color, time));
        m_chat->setTextCursor(cursor);
        m_chat->ensureCursorVisible();
    }

    void appendSystem(const QString& text) {
        appendChat(QStringLiteral("系统"), text, QStringLiteral("#64748B"));
    }

    void appendActivity(const QString& text) {
        if (m_activity == nullptr) return;
        m_activity->appendPlainText(QStringLiteral("[%1] %2").arg(timestampNow(), text));
    }

    void refreshCliStatus() {
        if (m_cliStatus == nullptr) return;
        const QString cli = m_cliEdit->text().trimmed();
        if (cli.isEmpty()) {
            m_cliStatus->setText(QStringLiteral("CLI: 未找到"));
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
            QMessageBox::information(this, QStringLiteral("参数不完整"),
                                     QStringLiteral("请先填写窗口标题和要定位的条目文本。"));
            return;
        }
        if (m_taskProc || m_desktopProc || (m_diagnostics && m_diagnostics->recorderPanel()->replayRunning())) {
            appendActivity(QStringLiteral("[提示] 请先停止当前任务、导航或宏回放。"));
            return;
        }
        if (!m_desktopDryRun->isChecked()) {
            const auto answer = QMessageBox::warning(
                this, QStringLiteral("真实导航确认"),
                QStringLiteral("你将取消导航 dry-run：CLI 会真实聚焦窗口/注入输入。\n\n"
                               "只在明确允许的测试机上继续。是否真实执行？"),
                QMessageBox::Yes | QMessageBox::No, QMessageBox::No);
            if (answer != QMessageBox::Yes) return;
        }
        appendActivity(QStringLiteral("准备调用正式 CLI：本地窗口导航（%1）")
                           .arg(m_desktopDryRun->isChecked() ? QStringLiteral("dry-run")
                                                             : QStringLiteral("真实执行")));
        startProcess(m_desktopProc, desktopArguments(),
                     QStringLiteral("desktop-open / %1 / %2").arg(windowTitle, item), false);
    }

    void onCopyDesktopCommand() {
        const QString cli = m_cliEdit->text().trimmed();
        if (cli.isEmpty()) {
            appendActivity(QStringLiteral("[提示] 未配置 CLI 路径，命令未复制。"));
            return;
        }
        if (m_windowEdit->text().trimmed().isEmpty() || m_itemEdit->text().trimmed().isEmpty()) {
            appendActivity(QStringLiteral("[提示] 请先填写窗口标题和目标条目，再复制命令。"));
            return;
        }
        QGuiApplication::clipboard()->setText(formatCommand(cli, desktopArguments()));
        statusBar()->showMessage(QStringLiteral("CLI 命令已复制到剪贴板"), 2500);
        appendActivity(QStringLiteral("[复制] ") + formatCommand(cli, desktopArguments()));
    }

    void onChooseCli() {
        const QString startDir = m_cliEdit->text().trimmed().isEmpty()
                                     ? QCoreApplication::applicationDirPath()
                                     : QFileInfo(m_cliEdit->text().trimmed()).absolutePath();
        const QString file = QFileDialog::getOpenFileName(
            this, QStringLiteral("选择 paperclip.exe"), startDir,
            QStringLiteral("可执行文件 (*.exe);;所有文件 (*)"));
        if (!file.isEmpty()) m_cliEdit->setText(QDir::toNativeSeparators(file));
    }

    void onSend() {
        const QString goal = m_input->toPlainText().trimmed();
        if (goal.isEmpty()) return;
        if (m_taskProc || m_desktopProc || (m_diagnostics && m_diagnostics->recorderPanel()->replayRunning())) {
            appendActivity(QStringLiteral("[提示] 请先停止当前任务、导航或宏回放。"));
            return;
        }
        if (!m_taskDryRun->isChecked()) {
            const auto answer = QMessageBox::warning(
                this, QStringLiteral("真实执行确认"),
                QStringLiteral("你将取消 dry-run：CLI 会真实注入鼠标键盘/执行命令。\n\n"
                               "只在明确允许的测试机上继续。是否真实执行？"),
                QMessageBox::Yes | QMessageBox::No, QMessageBox::No);
            if (answer != QMessageBox::Yes) return;
        }
        if (m_sessionId.isEmpty()) {
            QString error;
            const auto id = m_sessions->store().create(goal.simplified().left(36), &error);
            if (id.isEmpty()) {
                appendActivity(QStringLiteral("[会话创建失败] ") + error);
                return;
            }
            m_sessions->reload();
            openSession(id);
            if (m_sessionId != id) return;
        }
        m_sessions->setRunningSessionId(m_sessionId);
        recordMessage(QStringLiteral("user"), goal);
        appendChat(QStringLiteral("你"), goal, QStringLiteral("#2563EB"));
        appendChat(QStringLiteral("Paperclip"),
                   m_taskDryRun->isChecked()
                       ? QStringLiteral("收到任务，以 dry-run 方式调用 CLI（不会注入真实输入）。")
                       : QStringLiteral("收到任务，开始真实执行（已确认）。"),
                   QStringLiteral("#0F766E"));
        QStringList arguments;
        arguments << QStringLiteral("--studio-events") << QStringLiteral("--cancel-on-stdin-close")
                  << QStringLiteral("--goal") << goal;
        if (m_taskDryRun->isChecked()) arguments << QStringLiteral("--dry-run");
        m_input->clear();
        startProcess(m_taskProc, arguments, QStringLiteral("agent-run"), true);
        if (m_taskProc == nullptr) {
            saveRun();
            appendSystem(QStringLiteral("未能启动 CLI：请检查 Activity 里的错误与 CLI 路径。"));
        }
    }

    void onStop() {
        bool requested = false;
        for (QProcess** slot : {&m_taskProc, &m_desktopProc}) {
            QProcess* process = *slot;
            if (process == nullptr) continue;
            requested = true;
            const bool task = process == m_taskProc;
            appendActivity(task ? QStringLiteral("[停止] 正在请求 Agent 取消")
                                : QStringLiteral("[停止] 正在终止桌面导航"));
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
            statusBar()->showMessage(QStringLiteral("正在停止 CLI 进程..."), 3000);
        }
    }

    void startProcess(QProcess*& slot, const QStringList& arguments, const QString& purpose,
                      bool taskRun) {
        const QString cli = m_cliEdit->text().trimmed();
        if (cli.isEmpty()) {
            appendActivity(QStringLiteral("[错误] CLI 路径为空：请用 --cli 或 PAPERCLIP_CLI 指定 paperclip.exe"));
            return;
        }
        if (!QFileInfo::exists(cli)) {
            appendActivity(QStringLiteral("[错误] 找不到 CLI：") + cli);
            return;
        }
        appendActivity(QStringLiteral("[命令] ") + purpose + QStringLiteral("  ·  ") +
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
                        result = QStringLiteral("进程异常退出");
                    else if (exitCode == 0)
                        result = QStringLiteral("完成");
                    else if (exitCode == 1)
                        result = QStringLiteral("失败（配置或运行错误）");
                    else if (exitCode == 2)
                        result = QStringLiteral("停止或达到步数上限");
                    else
                        result = QStringLiteral("结束");
                    const QString summary =
                        normal ? QStringLiteral("退出码 %1 · %2").arg(exitCode).arg(result)
                               : result;
                    appendActivity(QStringLiteral("[结束] ") + purpose + QStringLiteral(" · ") +
                                   summary);
                    if (taskRun) {
                        appendSystem(QStringLiteral("任务结束：%1%2。")
                                         .arg(result,
                                              normal ? QStringLiteral("（退出码 %1）")
                                                           .arg(exitCode)
                                                     : QString()));
                    }
                    if (m_desktopProc == process) m_desktopProc = nullptr;
                    if (m_taskProc == process) {
                        m_taskProc = nullptr;
                        saveRun();
                    }
                    m_outputBuffers.remove(process);
                    process->deleteLater();
                    updateRunningState();
                });
        connect(process, &QProcess::errorOccurred, this,
                [this, process](QProcess::ProcessError error) {
                    appendActivity(QStringLiteral("[错误] 进程错误：") + processErrorText(error));
                    if (error == QProcess::FailedToStart) {
                        if (m_desktopProc == process) m_desktopProc = nullptr;
                        if (m_taskProc == process) {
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
        process->start(cli, arguments);
        updateRunningState();
    }

    void updateUsage() {
        if (m_usageLabel) m_usageLabel->setText(QStringLiteral("Tokens  %1 入 / %2 出 / %3 缓存")
            .arg(m_inputTokens).arg(m_outputTokens).arg(m_cachedTokens));
    }

    void handleAgentEvent(QProcess* process, const QJsonObject& event) {
        const auto value = [&event](const char* key) { return event.value(QLatin1String(key)); };
        const auto type = value("type").toString();
        if (type == QStringLiteral("message")) {
            if (value("role").toString() == QStringLiteral("assistant")) {
                const auto text = value("text").toString();
                recordMessage(QStringLiteral("assistant"), text);
                appendChat(QStringLiteral("Paperclip"), text, QStringLiteral("#0F766E"));
            }
        } else if (type == QStringLiteral("tool")) {
            const auto pointer = value("pointer").toObject();
            if (m_vision && value("ok").toBool() && value("name").toString() == QStringLiteral("click") &&
                pointer.value(QStringLiteral("x")).isDouble() && pointer.value(QStringLiteral("y")).isDouble()) {
                m_vision->setActionMarker({pointer.value(QStringLiteral("x")).toInt(),
                                           pointer.value(QStringLiteral("y")).toInt()},
                                          pointer.value(QStringLiteral("method")).toString());
            }
            m_runEntries.append(QJsonObject{{QStringLiteral("role"), QStringLiteral("tool")},
                {QStringLiteral("tool"), value("name")}, {QStringLiteral("ok"), value("ok")},
                {QStringLiteral("observation"), value("observation")}, {QStringLiteral("step"), value("step")},
                {QStringLiteral("ts"), QDateTime::currentMSecsSinceEpoch()}});
            appendActivity(QStringLiteral("[%1] %2 · %3\n%4").arg(value("step").toInt())
                .arg(value("name").toString(), value("ok").toBool() ? QStringLiteral("成功") : QStringLiteral("失败"),
                     value("observation").toString()));
        } else if (type == QStringLiteral("usage")) {
            m_inputTokens += value("input").toInt();
            m_outputTokens += value("output").toInt();
            m_cachedTokens += value("cached").toInt();
            updateUsage();
        } else if (type == QStringLiteral("state")) {
            appendActivity(QStringLiteral("[状态] ") + value("state").toString());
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
        } else if (type == QStringLiteral("ask")) {
            auto* dialog = new QInputDialog(this);
            dialog->setAttribute(Qt::WA_DeleteOnClose);
            dialog->setWindowTitle(QStringLiteral("Paperclip 请求确认或信息"));
            dialog->setLabelText(value("text").toString().toHtmlEscaped());
            const QPointer<QProcess> guard(process);
            connect(dialog, &QDialog::finished, this, [dialog, guard](int code) {
                if (!guard || guard->state() != QProcess::Running) return;
                QByteArray answer = code == QDialog::Accepted ? dialog->textValue().toUtf8() : QByteArray();
                answer.replace('\r', ' ').replace('\n', ' ');
                guard->write(answer + '\n');
            });
            connect(process, &QProcess::finished, dialog, &QDialog::reject);
            dialog->open();
        }
    }

    void appendProcessLine(QProcess* process, const QByteArray& line) {
        static const QByteArray prefix("@paperclip-event ");
        if (process == m_taskProc && line.startsWith(prefix)) {
            const auto event = QJsonDocument::fromJson(line.mid(prefix.size()));
            if (event.isObject()) handleAgentEvent(process, event.object());
            else appendActivity(QStringLiteral("[错误] 无效的运行事件"));
            return;
        }
        if (process == m_desktopProc) {
            const auto object = QJsonDocument::fromJson(line).object();
            const QString status = object.value(QStringLiteral("status")).toString();
            QString label;
            if (status == QStringLiteral("verified")) label = QStringLiteral("已打开并验证会话");
            else if (status == QStringLiteral("already_open")) label = QStringLiteral("会话原本就已打开");
            else if (status == QStringLiteral("located")) label = QStringLiteral("已定位，未点击");
            else if (status == QStringLiteral("failed")) label = QStringLiteral("导航失败");
            if (!label.isEmpty()) {
                appendActivity(QStringLiteral("[导航] ") + label + QStringLiteral(" · ") +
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
        const bool taskRunning = m_taskProc != nullptr;
        const bool desktopRunning = m_desktopProc != nullptr;
        const bool anyRunning = taskRunning || desktopRunning;
        const bool hasGoal = m_input != nullptr && !m_input->toPlainText().trimmed().isEmpty();
        m_sendButton->setEnabled(!anyRunning && hasGoal);
        m_stopButton->setEnabled(anyRunning);
        m_desktopButton->setEnabled(!anyRunning);
        m_desktopButton->setText(desktopRunning ? QStringLiteral("定位中...")
                                                : QStringLiteral("在窗口中定位"));
        if (m_stateLabel != nullptr) {
            if (taskRunning)
                m_stateLabel->setText(QStringLiteral("运行中，可停止"));
            else if (desktopRunning)
                m_stateLabel->setText(QStringLiteral("导航中，可停止"));
            else
                m_stateLabel->setText(QStringLiteral("就绪"));
        }
    }

    // ----------------------------------------------------------------- state
    QString m_cliPath;
    QLineEdit* m_cliEdit = nullptr;
    QLineEdit* m_windowEdit = nullptr;
    QLineEdit* m_itemEdit = nullptr;
    QCheckBox* m_desktopDryRun = nullptr;
    QCheckBox* m_taskDryRun = nullptr;
    QTextBrowser* m_chat = nullptr;
    QPlainTextEdit* m_input = nullptr;
    QPlainTextEdit* m_activity = nullptr;
    QPushButton* m_desktopButton = nullptr;
    QPushButton* m_sendButton = nullptr;
    QPushButton* m_stopButton = nullptr;
    QLabel* m_stateLabel = nullptr;
    QLabel* m_cliStatus = nullptr;
    QLabel* m_usageLabel = nullptr;
    qint64 m_inputTokens = 0, m_outputTokens = 0, m_cachedTokens = 0;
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
    QApplication::setApplicationName(QStringLiteral("Paperclip Qt Studio"));
    QApplication::setApplicationVersion(QStringLiteral(PC_VERSION));
    QApplication::setOrganizationName(QStringLiteral("Paperclip"));

    QCommandLineParser parser;
    parser.setApplicationDescription(
        QStringLiteral("Paperclip Qt Studio — Qt6 Widgets frontend for the Paperclip CLI."));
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
    const QCommandLineOption itemOption(
        QStringLiteral("item"),
        QStringLiteral("prefill target item text (no default; nothing personal is baked in)"),
        QStringLiteral("text"));
    parser.addOption(cliOption);
    parser.addOption(smokeOption);
    parser.addOption(shotOption);
    parser.addOption(windowOption);
    parser.addOption(itemOption);
    parser.process(app);

    StudioWindow window(resolveCliPath(parser.value(cliOption)));
    window.setPrefill(parser.value(windowOption), parser.value(itemOption));
    window.show();
    app.processEvents();

    if (parser.isSet(smokeOption)) {
        if (!window.verifyWorkbench()) {
            std::fprintf(stderr, "SMOKE_WORKBENCH_FAILED\n");
            return 2;
        }
        window.seedSmokeContent();
        app.processEvents();
        const QSize size = window.size();
        QString shot = parser.value(shotOption).trimmed();
        if (!shot.isEmpty()) {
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

    return app.exec();
}
