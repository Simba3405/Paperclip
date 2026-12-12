// paperclip/src/qt_studio/settings_panel.cpp
// Implementation of the independent Qt Widgets settings panels. See the header
// for the safety and integration contract.
#include "settings_panel.h"
#include "i18n.h"
#include "interaction_extras.h"
#include "paperclip/net/endpoint.h"
#include "paperclip/net/http.h"
#include "paperclip/net/model_catalog.h"

namespace i18n = pc::qtstudio;

#include <memory>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QInputDialog>
#include <QThread>

#include <algorithm>
#include <cctype>
#include <initializer_list>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include <QBrush>
#include <QCheckBox>
#include <QColor>
#include <QComboBox>
#include <QAbstractItemView>
#include <QFontMetrics>
#include <QDesktopServices>
#include <QDialog>
#include <QDialogButtonBox>
#include <QFont>
#include <QFormLayout>
#include <QFrame>
#include <QGridLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QMessageBox>
#include <QPainter>
#include <QPixmap>
#include <QPushButton>
#include <QRegularExpression>
#include <QScrollArea>
#include <QSignalBlocker>
#include <QSpinBox>
#include <QTableWidget>
#include <QTabWidget>
#include <QUrl>
#include <QVariant>
#include <QVBoxLayout>

namespace pc {
namespace {

// ---------------------------------------------------------------------------
// Small text / URL helpers shared by the panels (behaviour copied from the
// legacy ImGui settings pages so the produced config is identical).
// ---------------------------------------------------------------------------

std::string trimCopy(const std::string& text) {
    size_t begin = 0;
    while (begin < text.size() && std::isspace(static_cast<unsigned char>(text[begin]))) ++begin;
    size_t end = text.size();
    while (end > begin && std::isspace(static_cast<unsigned char>(text[end - 1]))) --end;
    return text.substr(begin, end - begin);
}

std::vector<std::string> splitModels(const std::string& text) {
    std::vector<std::string> out;
    std::string current;
    auto flush = [&out, &current]() {
        const std::string item = trimCopy(current);
        current.clear();
        if (item.empty()) return;
        for (const std::string& existing : out)
            if (existing == item) return;
        out.push_back(item);
    };
    for (char c : text) {
        if (c == ',' || c == ';' || c == '\n' || c == '\r') {
            flush();
        } else {
            current.push_back(c);
        }
    }
    flush();
    return out;
}

std::string joinModels(const std::vector<std::string>& models) {
    std::string out;
    for (const std::string& model : models) {
        if (!out.empty()) out.push_back(',');
        out += model;
    }
    return out;
}


// Vendor tile, shared with the model picker so both use one brand table.
QPixmap providerMark(const std::string& id, const QString& label, int size) {
    return pc::qtstudio::providerMark(QString::fromStdString(id), label, size);
}

// Checklist so a provider's catalogue can be narrowed to the models in use.
QStringList chooseModelsDialog(QWidget* parent, const QString& providerName, const QStringList& available,
                               const QStringList& selected) {
    QDialog dialog(parent);
    dialog.setWindowTitle(i18n::tr("为 %1 选择模型", "Select models for %1").arg(providerName));
    dialog.resize(420, 460);
    auto* layout = new QVBoxLayout(&dialog);
    layout->addWidget(new QLabel(i18n::tr("共 %1 个可用模型，勾选要启用的项目：", "%1 models available. Check the ones to enable:").arg(available.size()), &dialog));
    auto* filter = new QLineEdit(&dialog);
    filter->setPlaceholderText(i18n::tr("筛选，例如 reasoner", "Filter, e.g. reasoner"));
    layout->addWidget(filter);
    auto* list = new QListWidget(&dialog);
    for (const QString& id : available) {
        auto* item = new QListWidgetItem(id, list);
        item->setFlags(item->flags() | Qt::ItemIsUserCheckable);
        item->setCheckState((selected.isEmpty() || selected.contains(id)) ? Qt::Checked : Qt::Unchecked);
    }
    layout->addWidget(list, 1);
    auto* buttons = new QHBoxLayout();
    auto* allButton = new QPushButton(i18n::tr("全选", "Select All"), &dialog);
    auto* noneButton = new QPushButton(i18n::tr("全不选", "Select None"), &dialog);
    buttons->addWidget(allButton);
    buttons->addWidget(noneButton);
    buttons->addStretch(1);
    auto* cancelButton = new QPushButton(i18n::tr("取消", "Cancel"), &dialog);
    auto* okButton = new QPushButton(i18n::tr("使用所选", "Use Selected"), &dialog);
    okButton->setDefault(true);
    buttons->addWidget(cancelButton);
    buttons->addWidget(okButton);
    layout->addLayout(buttons);
    QObject::connect(allButton, &QPushButton::clicked, list, [list] {
        for (int i = 0; i < list->count(); ++i) list->item(i)->setCheckState(Qt::Checked);
    });
    QObject::connect(noneButton, &QPushButton::clicked, list, [list] {
        for (int i = 0; i < list->count(); ++i) list->item(i)->setCheckState(Qt::Unchecked);
    });
    QObject::connect(filter, &QLineEdit::textChanged, list, [list](const QString& text) {
        for (int i = 0; i < list->count(); ++i) {
            auto* item = list->item(i);
            item->setHidden(!text.trimmed().isEmpty() &&
                            !item->text().contains(text.trimmed(), Qt::CaseInsensitive));
        }
    });
    QObject::connect(cancelButton, &QPushButton::clicked, &dialog, &QDialog::reject);
    QObject::connect(okButton, &QPushButton::clicked, &dialog, &QDialog::accept);
    if (dialog.exec() != QDialog::Accepted) return {};
    QStringList picked;
    for (int i = 0; i < list->count(); ++i)
        if (list->item(i)->checkState() == Qt::Checked) picked.append(list->item(i)->text());
    return picked;
}

// Legacy Studio normalizeBaseUrl(): trim, drop a trailing slash, drop a trailing
// "/models", collapse "/v1/v1", and append "/v1" when the URL has no path.
std::string normalizeBaseUrl(const std::string& raw) {
    std::string url = trimCopy(raw);
    while (!url.empty() && url.back() == '/') url.pop_back();
    if (url.size() >= 7 && url.compare(url.size() - 7, 7, "/models") == 0) url.erase(url.size() - 7);
    while (!url.empty() && url.back() == '/') url.pop_back();
    size_t duplicated = url.find("/v1/v1");
    while (duplicated != std::string::npos) {
        url.replace(duplicated, 6, "/v1");
        duplicated = url.find("/v1/v1", duplicated + 3);
    }
    const size_t scheme = url.find("://");
    if (scheme != std::string::npos) {
        const size_t hostStart = scheme + 3;
        if (url.find('/', hostStart) == std::string::npos) url += "/v1";
    }
    while (url.size() > 1 && url.back() == '/') url.pop_back();
    return url;
}

std::string sanitizeProviderId(const std::string& raw) {
    std::string out;
    for (char c : trimCopy(raw)) {
        const unsigned char u = static_cast<unsigned char>(c);
        if (std::isalnum(u) || c == '-' || c == '_') {
            out.push_back(static_cast<char>(std::tolower(u)));
        } else if (c == ' ' || c == '.') {
            out.push_back('-');
        }
    }
    if (out.empty()) out = "custom";
    return out;
}

bool providerUsable(const Provider& provider) {
    return provider.local || !provider.apiKey.empty();
}

bool providerFitsTier(const Provider& provider, bool visionTier) {
    return visionTier ? provider.kind != "language" : provider.kind != "vision";
}

std::vector<std::string> configuredProviderIds(const Config& config) {
    std::vector<std::string> ids;
    for (const auto& entry : config.providers())
        if (providerUsable(entry.second)) ids.push_back(entry.first);
    return ids;
}

QString qs(const std::string& text) { return QString::fromStdString(text); }
std::string ss(const QString& text) { return text.toStdString(); }

bool providerTestUsesImage(const QString& kind) {
    return kind == QStringLiteral("vision") || kind == QStringLiteral("both");
}

QJsonValue providerTestContent(bool image, const QString& base) {
    if (!image) return QStringLiteral("Reply OK.");

    // A fixed 96x96 solid red RGB PNG (195 bytes). Never reads the desktop or files.
    const QString png = QStringLiteral(
        "iVBORw0KGgoAAAANSUhEUgAAAGAAAABgCAIAAABt+uBvAAAAiklEQVR42u3QMQ0AAAjAsPk3DQ44uZpUQZvioECQ"
        "IEGCBAkSJAhBggQJEiRIkCAECRIkSJAgQYJQIEiQIEGCBAkShCBBggQJEiRIEIIECRIkSJAgQQgSJEiQIEGCBAlC"
        "kCBBggQJEiQIQYIECRIkSJAgBAkSJEiQIEGCBCFIkCBBggQJEoQgQYIeLWwZ3g4lE9hgAAAAAElFTkSuQmCC");
    // Match the Zhipu endpoint markers used by the vision client (IsGlmEndpoint).
    const auto lower = base.toLower();
    const bool raw = lower.contains(QStringLiteral("bigmodel.cn")) ||
                     lower.contains(QStringLiteral("zhipu")) ||
                     lower.contains(QStringLiteral("/paas/v4"));
    return QJsonArray{
        QJsonObject{{"type", "image_url"}, {"image_url", QJsonObject{
            {"url", raw ? png : QStringLiteral("data:image/png;base64,") + png}}}},
        QJsonObject{{"type", "text"}, {"text", "What is the dominant color in this image? "
                                             "Reply with just the color name in English."}}};
}

QString providerTestAnswer(const std::string& response) {
    const auto body = QJsonDocument::fromJson(QByteArray::fromStdString(response)).object();
    const auto error = body.value(QStringLiteral("error"));
    if (!error.isUndefined() && !error.isNull()) return {};
    const auto choices = body.value(QStringLiteral("choices")).toArray();
    if (choices.isEmpty()) return {};
    const auto message = choices.first().toObject().value(QStringLiteral("message")).toObject();
    const auto role = message.value(QStringLiteral("role"));
    if (!role.isUndefined() && role.toString() != QStringLiteral("assistant")) return {};
    const auto content = message.value(QStringLiteral("content"));
    if (content.isString()) return content.toString().trimmed();

    QString text;
    for (const auto& part : content.toArray()) {
        const auto object = part.toObject();
        if (object.value(QStringLiteral("type")).toString() == QStringLiteral("text"))
            text += object.value(QStringLiteral("text")).toString();
    }
    return text.trimmed();
}

bool providerTestRecognizedColor(const QString& answer) {
    // Accept common formatting and short affirmations, but not refusals that mention red.
    static const QRegularExpression red(QStringLiteral(
        R"(\A[\s"'`*]*(?:(?:the (?:dominant )?colou?r(?: in (?:this|the) image)?|(?:this|the) image|it) is )?(?:red|红色)[\s.!。！"'`*]*\z)"),
        QRegularExpression::CaseInsensitiveOption);
    return red.match(answer).hasMatch();
}

QString providerKindBadge(const std::string& kind) {
    if (kind == "vision") return i18n::tr("视觉", "Vision");
    if (kind == "both") return i18n::tr("多模态", "Multimodal");
    return i18n::tr("文本", "Text");
}

QString providerDisplayName(const Provider& provider) {
    const QString id = qs(provider.id);
    const QString label = qs(provider.label);
    if (label.isEmpty() || label == id) return QStringLiteral("%1 [%2]").arg(id, providerKindBadge(provider.kind));
    return QStringLiteral("%1 · %2 [%3]").arg(id, label, providerKindBadge(provider.kind));
}

QLabel* makeTitle(const QString& text, QWidget* parent) {
    auto* label = new QLabel(text, parent);
    QFont font = label->font();
    font.setBold(true);
    font.setPointSize(17);
    label->setFont(font);
    return label;
}

QLabel* makeMuted(const QString& text, QWidget* parent) {
    auto* label = new QLabel(text, parent);
    label->setWordWrap(true);
    label->setStyleSheet(QStringLiteral("color:#6b7280;"));
    return label;
}

void setComboByData(QComboBox* combo, const QString& data, int fallbackIndex = 0) {
    const int index = combo->findData(data);
    combo->setCurrentIndex(index >= 0 ? index : fallbackIndex);
}

QString shortProviderId(const std::string& id) { return qs(id); }

// ---------------------------------------------------------------------------
// Legacy Studio tier table (kept in the same order as kRouteTiers).
// Labels/purposes carry both languages; pick one with tierLabel()/tierPurpose().
// ---------------------------------------------------------------------------
struct TierDef {
    const char* id;
    const char* label;
    const char* labelEn;
    const char* purpose;
    const char* purposeEn;
    bool vision;
};

const TierDef kRouteTiers[] = {
    {"planner", "规划决策", "Planning", "拆任务 / 选工具", "Break down tasks / pick tools", false},
    {"chat", "对话", "Conversation", "快速反应", "Quick responses", false},
    {"coding", "代码与命令", "Code & Commands", "写代码 / 执行命令", "Write code / run commands", false},
    {"vision", "看图识别", "Vision", "截图 / 验证码", "Screenshots / CAPTCHAs", true},
    {"recon", "侦察", "Reconnaissance", "信息收集", "Information gathering", false},
    {"fighter", "执行动作", "Action", "点击 / 输入", "Clicks / typing", false},
    {"synth", "总结", "Summarising", "整理输出", "Shape the final output", false},
};
const int kRouteTierCount = static_cast<int>(sizeof(kRouteTiers) / sizeof(kRouteTiers[0]));

QString tierLabel(const TierDef& def) { return i18n::tr(def.label, def.labelEn); }
QString tierPurpose(const TierDef& def) { return i18n::tr(def.purpose, def.purposeEn); }

struct NamedValue {
    const char* id;
    const char* label;
    const char* labelEn;
};

const NamedValue kWebProviders[] = {
    {"auto", "自动（先 Bing RSS，再匿名 DuckDuckGo）", "Automatic (Bing RSS, then anonymous DuckDuckGo)"},
    {"bing", "Bing RSS（无需 Key）", "Bing RSS (no key needed)"},
    {"ddg", "匿名 DuckDuckGo（无需 Key）", "Anonymous DuckDuckGo (no key needed)"},
    {"tavily", "Tavily", "Tavily"},
    {"brave", "Brave Search", "Brave Search"},
    {"serpapi", "SerpAPI", "SerpAPI"},
};

const NamedValue kLocalVisionTiers[] = {
    {"builtin", "内置（OCR / 模板）", "Built-in (OCR / templates)"},
    {"tiny", "Tiny 视觉模型", "Tiny vision model"},
    {"balanced", "均衡视觉模型", "Balanced vision model"},
    {"vl3b", "3B 视觉模型", "3B vision model"},
    {"vl7b", "7B 视觉模型", "7B vision model"},
    {"custom", "自定义模型路径", "Custom model path"},
};

// The four permission levels. The labels name what the level will ask about, because
// that is the only thing a level changes: it never decides which tools exist.
const NamedValue kPermissionModes[] = {
    {"read-only", "只读（写入/命令/点击都先问）", "Read-only (asks for writes, commands, clicks)"},
    {"workspace", "工作区内（命令/点击/越界写入先问）", "Workspace (asks for commands, clicks, outside writes)"},
    {"auto", "自动审查（只问命令和越界写入）", "Auto-review (asks only for commands and outside writes)"},
    {"full", "完全权限（不询问）", "Full (never asks)"},
};

QString namedLabel(const NamedValue& value) { return i18n::tr(value.label, value.labelEn); }

// Small quality-of-life pass for the settings combos: the popup is at least as wide
// as its widest entry (English labels are longer than the Chinese ones), the current
// row is clearly highlighted, and keyboard focus draws a visible ring.
void polishCombo(QComboBox* combo) {
    if (!combo) return;
    combo->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
    combo->setMinimumContentsLength(12);
    combo->setCursor(Qt::PointingHandCursor);
    if (QAbstractItemView* popup = combo->view()) {
        popup->setTextElideMode(Qt::ElideNone);
        const QFontMetrics metrics(combo->font());
        int widest = 0;
        for (int i = 0; i < combo->count(); ++i)
            widest = std::max(widest, metrics.horizontalAdvance(combo->itemText(i)));
        popup->setMinimumWidth(std::max(widest + 36, combo->minimumSizeHint().width()));
        popup->setStyleSheet(QStringLiteral(
            "QListView { padding: 4px 2px; }"
            "QListView::item { padding: 5px 10px; }"
            "QListView::item:selected { background: palette(highlight);"
            " color: palette(highlighted-text); }"));
    }
}

}  // namespace

// ===========================================================================
// SettingsContext
// ===========================================================================

SettingsContext::SettingsContext(const std::string& configPath)
    : store_(config_, configPath) {}

SettingsContext::~SettingsContext() = default;

bool SettingsContext::load() {
    // Settings UIs edit the file-backed document only: never blend in the
    // environment override layer (a PC_PROVIDER_*_KEY-only secret must not show
    // up as a stored key, and must never be written back to config.json).
    return store_.load(false);
}
bool SettingsContext::save() { return store_.save(); }
std::string SettingsContext::configPath() const { return ConfigStore::resolvePath(store_.path()); }
std::string SettingsContext::lastError() const { return store_.lastError(); }
void SettingsContext::setStatusCallback(StatusCallback callback) { status_ = std::move(callback); }
void SettingsContext::notify(const QString& message, bool isError) const {
    if (status_) status_(message, isError);
}

// ===========================================================================
// ProviderSettingsPanel
// ===========================================================================

class ProviderSettingsPanel::Impl {
public:
    Impl(SettingsContext& context, QWidget* widget) : ctx(context), self(widget) {}

    void buildUi() {
        auto* root = new QVBoxLayout(self);
        root->setContentsMargins(16, 14, 16, 14);
        root->setSpacing(10);

        auto* titleRow = new QHBoxLayout();
        titleRow->addWidget(makeTitle(i18n::tr("API 与模型", "API & Models"), self));
        titleRow->addStretch(1);
        auto* refreshButton = new QPushButton(i18n::tr("刷新", "Refresh"), self);
        auto* saveButton = new QPushButton(i18n::tr("保存全部修改", "Save All Changes"), self);
        titleRow->addWidget(refreshButton);
        titleRow->addWidget(saveButton);
        root->addLayout(titleRow);
        root->addWidget(makeMuted(
            i18n::tr("管理供应商的 Base URL、API Key 与模型列表，供分级路由选择。"
                           "已保存的 Key 不会显示，留空表示保持原值。", "Manage each provider's Base URL, API key and model list for tier routing. Saved keys are never displayed; leave the field blank to keep the current value."),
            self));

        auto* addBox = new QGroupBox(i18n::tr("添加供应商 / 预设", "Add Provider / Preset"), self);
        auto* addLayout = new QVBoxLayout(addBox);
        auto* addRow = new QHBoxLayout();
        addRow->addWidget(new QLabel(i18n::tr("内置预设", "Built-in Presets"), addBox));
        presetCombo_ = new QComboBox(addBox);
        presetCombo_->setMinimumWidth(230);
        addRow->addWidget(presetCombo_);
        presetAddButton_ = new QPushButton(i18n::tr("添加预设", "Add Preset"), addBox);
        addRow->addWidget(presetAddButton_);
        addRow->addSpacing(10);
        addRow->addWidget(new QLabel(i18n::tr("本地模型", "Local Model"), addBox));
        localCombo_ = new QComboBox(addBox);
        localCombo_->setMinimumWidth(230);
        addRow->addWidget(localCombo_);
        localAddButton_ = new QPushButton(i18n::tr("添加本地模型", "Add Local Model"), addBox);
        addRow->addWidget(localAddButton_);
        addRow->addStretch(1);
        auto* customButton = new QPushButton(i18n::tr("自定义 API…", "Custom API…"), addBox);
        addRow->addWidget(customButton);
        addLayout->addLayout(addRow);

        // Legacy Studio's "known API" menu lists the common presets explicitly.
        // They are all editable after being added; clicking an existing one only
        // scrolls to its card and never rewrites the stored base URL/key/models.
        auto* quickRow = new QHBoxLayout();
        quickRow->addWidget(new QLabel(i18n::tr("常用预设", "Quick Presets"), addBox));
        const char* kQuickPresetIds[] = {"deepseek", "openai", "openrouter", "zhipu",
                                         "paperclip-local", "paperclip-local-vl"};
        for (const char* id : kQuickPresetIds) {
            const Provider* tmpl = nullptr;
            for (const Provider& preset : defaultProviderTemplates())
                if (preset.id == id) {
                    tmpl = &preset;
                    break;
                }
            if (!tmpl) continue;
            const std::string idText(id);
            QString label;
            if (idText == "deepseek") label = QStringLiteral("DeepSeek");
            else if (idText == "openai") label = QStringLiteral("OpenAI");
            else if (idText == "openrouter") label = QStringLiteral("OpenRouter");
            else if (idText == "zhipu") label = i18n::tr("智谱 GLM", "Zhipu GLM");
            else if (idText == "paperclip-local") label = i18n::tr("本地文本", "Local Text");
            else if (idText == "paperclip-local-vl") label = i18n::tr("本地视觉", "Local Vision");
            else label = tmpl->label.empty() ? qs(id) : qs(tmpl->label);
            auto* quick = new QPushButton(label, addBox);
            quick->setToolTip(i18n::tr("添加 %1 预设；已存在时只定位到可编辑卡片，不覆盖现有配置。", "Add the %1 preset; if it already exists you are taken to its editable card and nothing is overwritten.")
                                  .arg(label));
            QObject::connect(quick, &QPushButton::clicked, self, [this, id] { quickPreset(id); });
            quickPresetButtons_.push_back({id, quick});
            quickRow->addWidget(quick);
        }
        quickRow->addStretch(1);
        addLayout->addLayout(quickRow);
        addLayout->addWidget(makeMuted(
            i18n::tr("预设只填充 Base URL 与候选模型：添加后可直接编辑，Key 需自行填写；"
                           "已有供应商不会被自动覆盖。", "Presets fill in only the Base URL and candidate models: you can edit them right away and must supply the API key yourself. Existing providers are never overwritten."),
            addBox));
        root->addWidget(addBox);

        auto* scroll = new QScrollArea(self);
        scroll->setWidgetResizable(true);
        scroll->setFrameShape(QFrame::NoFrame);
        scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
        root->addWidget(scroll, 1);
        scroll_ = scroll;

        rows_.clear();
        listHost_ = new QWidget(scroll);
        listLayout_ = new QVBoxLayout(listHost_);
        listLayout_->setContentsMargins(0, 0, 0, 0);
        listLayout_->setSpacing(10);
        scroll->setWidget(listHost_);

        QObject::connect(refreshButton, &QPushButton::clicked, self, [this] {
            reload();
            ctx.notify(i18n::tr("已刷新界面（未重新读取磁盘）。", "View refreshed (the file was not re-read)."), false);
        });
        QObject::connect(saveButton, &QPushButton::clicked, self, [this] { save(); });
        QObject::connect(presetAddButton_, &QPushButton::clicked, self, [this] { addPreset(); });
        QObject::connect(localAddButton_, &QPushButton::clicked, self, [this] { addLocal(); });
        QObject::connect(customButton, &QPushButton::clicked, self, [this] { addCustomProvider(); });
    }

    void reload() {
        building_ = true;
        Config& config = ctx.config();
        if (!seededTemplates_ && config.providers().empty()) {
            // Legacy Studio initialised the settings page with all presets in
            // memory (not saved until the user edits something).
            for (const Provider& preset : defaultProviderTemplates()) config.setProvider(preset);
            seededTemplates_ = true;
        }

        QWidget* previous = scroll_->takeWidget();
        if (previous) previous->deleteLater();
        rows_.clear();

        listHost_ = new QWidget(scroll_);
        listLayout_ = new QVBoxLayout(listHost_);
        listLayout_->setContentsMargins(0, 0, 0, 0);
        listLayout_->setSpacing(10);
        scroll_->setWidget(listHost_);

        for (const auto& entry : config.providers()) addProviderCard(entry.second);
        listLayout_->addStretch(1);

        building_ = false;
        refreshAddChoosers();
    }

    bool apply() {
        Config& config = ctx.config();
        for (Row& row : rows_) {
            const Provider* existing = config.provider(row.id);
            if (!existing) continue;

            const std::string base = normalizeBaseUrl(ss(row.base->text()));
            if (base.empty()) {
                lastError_ = i18n::tr("供应商「%1」的 Base URL 不能为空。", "The Base URL for provider \"%1\" cannot be empty.").arg(shortProviderId(row.id));
                ctx.notify(lastError_, true);
                return false;
            }

            Provider provider = *existing;
            provider.label = trimCopy(ss(row.label->text()));
            if (provider.label.empty()) provider.label = provider.id;
            provider.baseUrl = base;
            std::vector<std::string> models = splitModels(ss(row.models->text()));
            if (!models.empty()) provider.models = models;
            const QString kind = row.kind->currentData().toString();
            if (!kind.isEmpty()) provider.kind = ss(kind);

            const std::string typedKey = trimCopy(ss(row.key->text()));
            if (row.clearKey->isChecked()) {
                provider.apiKey.clear();
            } else if (!typedKey.empty()) {
                provider.apiKey = typedKey;
            }
            config.setProvider(provider);

            const std::string enabledOption = "provider_enabled_" + row.id;
            if (!row.enabled->isChecked()) {
                config.setOption(enabledOption, "0");
            } else if (config.options().count(enabledOption)) {
                config.setOption(enabledOption, "1");
            }
        }
        return true;
    }

    bool save() {
        if (!apply()) return false;
        if (!ctx.save()) {
            lastError_ = qs(ctx.lastError());
            ctx.notify(i18n::tr("保存失败：", "Save failed: ") + lastError_, true);
            return false;
        }
        lastError_.clear();
        ctx.notify(i18n::tr("供应商设置已保存。", "Provider settings saved."), false);
        reload();
        return true;
    }

    QString lastError() const { return lastError_; }

private:
    struct Row {
        std::string id;
        QLineEdit* label = nullptr;
        QLineEdit* base = nullptr;
        QLineEdit* models = nullptr;
        QLineEdit* key = nullptr;
        QComboBox* kind = nullptr;
        QCheckBox* clearKey = nullptr;
        QCheckBox* enabled = nullptr;
        QLabel* keyState = nullptr;
        QLabel* status = nullptr;
        QFrame* card = nullptr;
    };

    void addProviderCard(const Provider& provider) {
        const bool enabled = ctx.config().optBool("provider_enabled_" + provider.id, true);

        auto* card = new QFrame(listHost_);
        card->setObjectName(QStringLiteral("pcProviderCard"));
        // No per-widget stylesheet: a hard-coded white card stayed white while the global
        // QSS painted its children with the theme ink, so in the dark theme every provider
        // field was near-white text on white (~1.06:1). The card is themed in
        // PaperTheme::stylesheet as QFrame#pcProviderCard.
        card->setFrameShape(QFrame::NoFrame);
        // The card must be inserted into the scroll host's layout; otherwise it
        // keeps its default 100x30 child geometry and the provider editor looks
        // empty (the "preset shows no list/editor" bug).
        listLayout_->addWidget(card);

        auto* outer = new QVBoxLayout(card);
        outer->setContentsMargins(12, 10, 12, 10);
        outer->setSpacing(6);

        Row row;
        row.id = provider.id;
        row.card = card;

        auto* titleRow = new QHBoxLayout();
        titleRow->setSpacing(8);
        auto* mark = new QLabel(card);
        mark->setObjectName(QStringLiteral("providerMark"));
        mark->setPixmap(providerMark(provider.id, qs(provider.label), 20));
        mark->setFixedSize(20, 20);
        titleRow->addWidget(mark);
        auto* nameLabel = new QLabel(providerDisplayName(provider), card);
        QFont nameFont = nameLabel->font();
        nameFont.setBold(true);
        nameLabel->setFont(nameFont);
        titleRow->addWidget(nameLabel);
        if (!provider.source.empty()) {
            auto* sourceLabel = new QLabel(i18n::tr("来自 %1", "From %1").arg(qs(provider.source)), card);
            sourceLabel->setStyleSheet(QStringLiteral("color:#6b7280;"));
            titleRow->addWidget(sourceLabel);
        }
        titleRow->addStretch(1);
        row.status = new QLabel(card);
        titleRow->addWidget(row.status);
        row.enabled = new QCheckBox(i18n::tr("启用", "Enable"), card);
        row.enabled->setChecked(enabled);
        titleRow->addWidget(row.enabled);
        outer->addLayout(titleRow);

        auto* form = new QGridLayout();
        form->setHorizontalSpacing(8);
        form->setVerticalSpacing(6);
        int gridRow = 0;
        auto addField = [&form, &gridRow, card](const QString& name, QWidget* field) {
            auto* label = new QLabel(name, card);
            label->setStyleSheet(QStringLiteral("color:#4b5563;"));
            form->addWidget(label, gridRow, 0);
            form->addWidget(field, gridRow, 1);
            ++gridRow;
        };

        row.label = new QLineEdit(qs(provider.label), card);
        row.label->setPlaceholderText(i18n::tr("显示名称（留空使用 ID）", "Display name (leave blank to use the ID)"));
        addField(i18n::tr("显示名", "Display Name"), row.label);

        row.base = new QLineEdit(qs(provider.baseUrl), card);
        row.base->setObjectName(QStringLiteral("providerBaseUrl"));
        row.base->setPlaceholderText(QStringLiteral("https://api.example.com/v1"));
        addField(QStringLiteral("Base URL"), row.base);

        row.models = new QLineEdit(qs(joinModels(provider.models)), card);
        row.models->setObjectName(QStringLiteral("providerModels"));
        row.models->setPlaceholderText(i18n::tr("逗号分隔，例如 deepseek-chat,deepseek-reasoner", "Comma-separated, e.g. deepseek-chat,deepseek-reasoner"));
        auto* modelsRow = new QWidget(card);
        auto* modelsLayout = new QHBoxLayout(modelsRow);
        modelsLayout->setContentsMargins(0, 0, 0, 0);
        modelsLayout->setSpacing(6);
        modelsLayout->addWidget(row.models, 1);
        auto* fetchButton = new QPushButton(i18n::tr("从厂商获取", "Fetch from Provider"), modelsRow);
        fetchButton->setObjectName(QStringLiteral("providerFetchModels"));
        fetchButton->setFlat(true);
        fetchButton->setToolTip(
            i18n::tr("向该供应商的 /models 接口查询可用模型，勾选后写入模型列表。", "Query the provider's /models endpoint for available models, then tick the ones to add to the model list."));
        modelsLayout->addWidget(fetchButton);
        addField(i18n::tr("模型列表", "Model List"), modelsRow);

        row.kind = new QComboBox(card);
        row.kind->setObjectName(QStringLiteral("providerKind"));
        row.kind->addItem(i18n::tr("文本 (language)", "Text (language)"), QStringLiteral("language"));
        row.kind->addItem(i18n::tr("视觉 (vision)", "Vision (vision)"), QStringLiteral("vision"));
        row.kind->addItem(i18n::tr("多模态 (both)", "Multimodal (both)"), QStringLiteral("both"));
        const int kindIndex = row.kind->findData(qs(provider.kind));
        if (kindIndex >= 0) {
            row.kind->setCurrentIndex(kindIndex);
        } else {
            row.kind->addItem(qs(provider.kind), qs(provider.kind));
            row.kind->setCurrentIndex(row.kind->count() - 1);
        }
        addField(i18n::tr("类型", "Type"), row.kind);

        auto* keyRow = new QHBoxLayout();
        row.key = new QLineEdit(card);
        row.key->setEchoMode(QLineEdit::Password);
        const bool hasKey = !provider.apiKey.empty();
        row.key->setPlaceholderText(hasKey ? i18n::tr("已配置，留空保持原值", "Configured — leave blank to keep the current key")
                                           : i18n::tr("未配置 Key（本地模型可留空）", "No key configured (optional for local models)"));
        keyRow->addWidget(row.key, 1);
        row.keyState = new QLabel(hasKey ? i18n::tr("已配置（不显示）", "Configured (not shown)")
                                         : i18n::tr("未配置", "Not configured"), card);
        row.keyState->setStyleSheet(QStringLiteral("color:#6b7280;"));
        keyRow->addWidget(row.keyState);
        row.clearKey = new QCheckBox(i18n::tr("清除已保存的 Key", "Clear saved key"), card);
        row.clearKey->setEnabled(hasKey);
        keyRow->addWidget(row.clearKey);
        auto* keyLabel = new QLabel(QStringLiteral("API Key"), card);
        keyLabel->setStyleSheet(QStringLiteral("color:#4b5563;"));
        form->addWidget(keyLabel, gridRow, 0);
        form->addLayout(keyRow, gridRow, 1);
        ++gridRow;
        outer->addLayout(form);

        auto* buttonsRow = new QHBoxLayout();
        auto* saveRowButton = new QPushButton(i18n::tr("保存此行", "Save Row"), card);
        buttonsRow->addWidget(saveRowButton);
        auto* testButton = new QPushButton(card);
        testButton->setObjectName(QStringLiteral("providerTestButton"));
        const auto updateTestButton = [kind = row.kind, testButton] {
            const bool image = providerTestUsesImage(kind->currentData().toString());
            testButton->setText(image ? i18n::tr("测试图像", "Test Image") : i18n::tr("测试连接", "Test Connection"));
            testButton->setToolTip(image
                ? i18n::tr("向当前接口发送一张内置测试图片，不发送截图或本地文件。", "Sends one built-in test image to this endpoint; no screenshot or local file is sent.")
                : i18n::tr("向当前接口发送一条简短的文本请求。", "Sends a short text request to this endpoint."));
        };
        updateTestButton();
        QObject::connect(row.kind, &QComboBox::currentIndexChanged, testButton,
                         [updateTestButton](int) { updateTestButton(); });
        auto* testStatus = new QLabel(card);
        testStatus->setObjectName(QStringLiteral("providerTestStatus"));
        testStatus->setTextFormat(Qt::PlainText);
        testStatus->setWordWrap(true);
        buttonsRow->addWidget(testButton);
        outer->addWidget(testStatus);
        QObject::connect(testButton, &QPushButton::clicked, card,
                         [this, row, testButton, testStatus] {
            const QString base = row.base->text().trimmed();
            const QUrl url(base, QUrl::StrictMode);
            const auto host = url.host().toLower();
            const bool loopback = host == QStringLiteral("localhost") ||
                                  host == QStringLiteral("127.0.0.1") || host == QStringLiteral("::1");
            if (!url.isValid() || host.isEmpty() || !url.userInfo().isEmpty() || url.hasQuery() ||
                url.hasFragment() || (url.scheme() != QStringLiteral("https") &&
                !(loopback && url.scheme() == QStringLiteral("http")))) {
                testStatus->setText(i18n::tr("请输入 HTTPS 地址；仅本机允许 HTTP。", "Enter an HTTPS URL; plain HTTP is allowed for localhost only."));
                return;
            }
            QStringList models;
            for (const auto& model : splitModels(ss(row.models->text()))) models.append(qs(model));
            if (models.isEmpty()) {
                testStatus->setText(i18n::tr("请先填写模型 ID。", "Enter a model ID first."));
                return;
            }
            const bool image = providerTestUsesImage(row.kind->currentData().toString());
            bool accepted = true;
            const QString model = models.size() == 1 ? models.first() :
                QInputDialog::getItem(row.card, i18n::tr("测试 API", "Test API"), i18n::tr("模型", "Model"),
                                      models, 0, false, &accepted);
            if (!accepted) return;
            auto key = row.key->text().trimmed();
            if (key.isEmpty() && !row.clearKey->isChecked()) {
                const Provider* saved = ctx.config().provider(row.id);
                if (saved && endpoint::normalizeBaseUrl(saved->baseUrl) == endpoint::normalizeBaseUrl(ss(base)))
                    key = qs(saved->apiKey);
            }
            if (key.contains(QLatin1Char('\r')) || key.contains(QLatin1Char('\n'))) {
                testStatus->setText(i18n::tr("API Key 含无效换行。", "The API key contains an invalid line break."));
                return;
            }
            testButton->setEnabled(false);
            testStatus->setText(image ? i18n::tr("正在测试 %1 的图像能力…", "Testing image support for %1…").arg(model)
                                      : i18n::tr("正在测试 %1…", "Testing %1…").arg(model));
            auto result = std::make_shared<QString>();
            const auto target = endpoint::chatCompletionsUrl(ss(base));
            const auto content = providerTestContent(image, base);
            auto* worker = QThread::create([target, key, model, image, content, result] {
                HttpOptions options;
                options.timeoutSec = 15;
                options.connectTimeoutSec = 5;
                options.followRedirects = false;
                options.headers["Content-Type"] = "application/json";
                if (!key.isEmpty()) options.headers["Authorization"] = "Bearer " + ss(key);
                const QJsonObject payload{{"model", model}, {"stream", false}, {"max_tokens", image ? 256 : 16},
                    {"messages", QJsonArray{QJsonObject{{"role", "user"}, {"content", content}}}}};
                const auto reply = Http::request(target,
                    QJsonDocument(payload).toJson(QJsonDocument::Compact).toStdString(), options);
                if (!reply.error.empty()) *result = i18n::tr("连接失败：网络、TLS 或超时。", "Connection failed: network, TLS or timeout.");
                else if (reply.ok()) {
                    const auto answer = providerTestAnswer(reply.body);
                    if (answer.isEmpty()) {
                        *result = i18n::tr("HTTP %1：响应未返回有效模型消息。", "HTTP %1: the response contained no valid model message.").arg(reply.status);
                    } else if (!image) {
                        *result = i18n::tr("连接成功：%1 (HTTP %2)", "Connected: %1 (HTTP %2)").arg(model).arg(reply.status);
                    } else if (providerTestRecognizedColor(answer)) {
                        *result = i18n::tr("图像测试通过：%1 识别了测试图颜色 (HTTP %2)", "Image test passed: %1 recognised the test image colour (HTTP %2)").arg(model).arg(reply.status);
                    } else {
                        *result = i18n::tr("HTTP %1：已收到模型答复，但未确认图像识别。", "HTTP %1: the model replied but did not confirm image recognition.").arg(reply.status);
                    }
                } else {
                    QString reason;
                    if (reply.status == 401 || reply.status == 403) reason = i18n::tr("鉴权失败或无访问权限", "authentication failed or access denied");
                    else if (reply.status == 400 || reply.status == 404 || reply.status == 422)
                        reason = i18n::tr("检查接口地址、模型 ID 或兼容性", "check the endpoint URL, model ID or compatibility");
                    else if (reply.status == 429) reason = i18n::tr("限流或额度不足", "rate limited or out of quota");
                    else if (reply.status >= 300 && reply.status < 400) reason = i18n::tr("已拒绝重定向", "redirect refused");
                    else reason = i18n::tr("服务端未接受请求", "the server rejected the request");
                    *result = QStringLiteral("HTTP %1：%2").arg(reply.status).arg(reason);
                }
            });
            QObject::connect(worker, &QThread::finished, testButton, [result, testButton, testStatus] {
                testStatus->setText(*result);
                testButton->setEnabled(true);
            }, Qt::QueuedConnection);
            QObject::connect(worker, &QThread::finished, worker, &QObject::deleteLater);
            worker->start();
        });
        QObject::connect(fetchButton, &QPushButton::clicked, card,
                         [this, row, fetchButton, testStatus] {
            const QString base = row.base->text().trimmed();
            const QUrl url(base, QUrl::StrictMode);
            const auto host = url.host().toLower();
            const bool loopback = host == QStringLiteral("localhost") ||
                                  host == QStringLiteral("127.0.0.1") || host == QStringLiteral("::1");
            if (!url.isValid() || host.isEmpty() || !url.userInfo().isEmpty() || url.hasQuery() ||
                url.hasFragment() || (url.scheme() != QStringLiteral("https") &&
                !(loopback && url.scheme() == QStringLiteral("http")))) {
                testStatus->setText(i18n::tr("请输入 HTTPS 地址；仅本机允许 HTTP。", "Enter an HTTPS URL; plain HTTP is allowed for localhost only."));
                return;
            }
            const std::string baseBytes = ss(base);
            const std::string target = pc::modelsEndpoint(baseBytes);
            if (target.empty()) {
                testStatus->setText(i18n::tr("请先填写 Base URL。", "Enter a Base URL first."));
                return;
            }
            auto key = row.key->text().trimmed();
            if (key.isEmpty() && !row.clearKey->isChecked()) {
                const Provider* saved = ctx.config().provider(row.id);
                if (saved && endpoint::normalizeBaseUrl(saved->baseUrl) == endpoint::normalizeBaseUrl(ss(base)))
                    key = qs(saved->apiKey);
            }
            if (key.contains(QLatin1Char('\r')) || key.contains(QLatin1Char('\n'))) {
                testStatus->setText(i18n::tr("API Key 含无效换行。", "The API key contains an invalid line break."));
                return;
            }
            fetchButton->setEnabled(false);
            fetchButton->setText(i18n::tr("获取中…", "Fetching…"));
            testStatus->setText(i18n::tr("正在向 %1 获取模型列表…", "Fetching the model list from %1…").arg(host));
            auto ids = std::make_shared<QStringList>();
            auto failure = std::make_shared<QString>();
            const std::string keyBytes = ss(key);
            auto* worker = QThread::create([baseBytes, keyBytes, ids, failure] {
                const auto catalog = pc::fetchModelCatalog(baseBytes, keyBytes, 15);
                if (!catalog.ok()) {
                    *failure = QString::fromStdString(catalog.error);
                    return;
                }
                for (const auto& entry : catalog.models) ids->append(QString::fromStdString(entry.id));
            });
            QObject::connect(worker, &QThread::finished, fetchButton,
                             [row, fetchButton, testStatus, ids, failure] {
                fetchButton->setEnabled(true);
                fetchButton->setText(i18n::tr("从厂商获取", "Fetch from Provider"));
                if (!failure->isEmpty()) {
                    testStatus->setText(*failure);
                    return;
                }
                if (ids->isEmpty()) {
                    testStatus->setText(i18n::tr("该接口没有返回可用的模型列表。", "This endpoint returned no usable model list."));
                    return;
                }
                QStringList current;
                for (const auto& model : splitModels(ss(row.models->text()))) current.append(qs(model));
                const QString label = row.label->text().trimmed().isEmpty() ? qs(row.id)
                                                                            : row.label->text().trimmed();
                const auto picked = chooseModelsDialog(row.card, label, *ids, current);
                if (picked.isEmpty()) {
                    testStatus->setText(i18n::tr("已获取 %1 个模型，未更改选择。", "Fetched %1 models; your selection was left unchanged.").arg(ids->size()));
                    return;
                }
                row.models->setText(picked.join(QLatin1Char(',')));
                testStatus->setText(i18n::tr("已获取 %1 个模型，已选择 %2 个；保存后生效。", "Fetched %1 models and selected %2; this takes effect once saved.")
                                        .arg(ids->size()).arg(picked.size()));
            }, Qt::QueuedConnection);
            QObject::connect(worker, &QThread::finished, worker, &QObject::deleteLater);
            worker->start();
        });
        auto* consoleButton = new QPushButton(i18n::tr("前往控制台", "Open Console"), card);
        consoleButton->setVisible(!provider.consoleUrl.empty());
        buttonsRow->addWidget(consoleButton);
        buttonsRow->addStretch(1);
        auto* deleteButton = new QPushButton(i18n::tr("删除", "Delete"), card);
        buttonsRow->addWidget(deleteButton);
        outer->addLayout(buttonsRow);

        rows_.push_back(row);
        Row& stored = rows_.back();
        refreshRowState(stored);

        QObject::connect(row.enabled, &QCheckBox::toggled, card, [this](bool) {
            if (building_) return;
            save();
        });
        QObject::connect(saveRowButton, &QPushButton::clicked, card, [this] { save(); });
        QObject::connect(deleteButton, &QPushButton::clicked, card,
                         [this, id = provider.id] { removeProvider(id); });
        if (!provider.consoleUrl.empty()) {
            QObject::connect(consoleButton, &QPushButton::clicked, card,
                             [url = QUrl(qs(provider.consoleUrl))] {
                                 QDesktopServices::openUrl(url);
                             });
        }
    }

    void refreshRowState(Row& row) {
        const Provider* provider = ctx.config().provider(row.id);
        QString text;
        QString color;
        if (!row.enabled->isChecked()) {
            text = i18n::tr("已停用", "Disabled");
            color = QStringLiteral("#6b7280");
        } else if (!provider) {
            text = i18n::tr("不存在", "Missing");
            color = QStringLiteral("#b42318");
        } else if (provider->local) {
            text = i18n::tr("本地", "Local");
            color = QStringLiteral("#1a7f37");
        } else if (!provider->apiKey.empty()) {
            text = i18n::tr("已配置 Key", "Key configured");
            color = QStringLiteral("#1a7f37");
        } else {
            text = i18n::tr("未配置 Key", "No key");
            color = QStringLiteral("#b45309");
        }
        row.status->setText(text);
        row.status->setStyleSheet(QStringLiteral("color:%1;font-weight:600;").arg(color));
    }

    void refreshAddChoosers() {
        presetCombo_->clear();
        for (const Provider& preset : defaultProviderTemplates()) {
            if (preset.local) continue;
            if (ctx.config().provider(preset.id)) continue;
            const QString label = preset.label.empty() ? qs(preset.id) : qs(preset.label);
            presetCombo_->addItem(QStringLiteral("%1  (%2)").arg(label, qs(preset.id)), qs(preset.id));
        }
        presetAddButton_->setEnabled(presetCombo_->count() > 0);

        localCombo_->clear();
        for (const Provider& preset : defaultProviderTemplates()) {
            if (!preset.local) continue;
            if (ctx.config().provider(preset.id)) continue;
            const QString label = preset.label.empty() ? qs(preset.id) : qs(preset.label);
            localCombo_->addItem(QStringLiteral("%1  (%2)").arg(label, qs(preset.id)), qs(preset.id));
        }
        localAddButton_->setEnabled(localCombo_->count() > 0);

        for (const auto& entry : quickPresetButtons_) {
            const bool exists = ctx.config().provider(entry.first) != nullptr;
            entry.second->setToolTip(
                exists ? i18n::tr("「%1」已存在：点击定位到可编辑卡片，不会覆盖现有配置。", "\"%1\" already exists: click to jump to its editable card. Nothing is overwritten.")
                             .arg(qs(entry.first))
                       : i18n::tr("添加内置预设「%1」；添加后可编辑 Base URL / Key / 模型。", "Add the built-in \"%1\" preset; you can then edit its Base URL, key and models.")
                             .arg(qs(entry.first)));
        }
    }

    std::string nextCustomId() const {
        for (int n = 1; n < 1000; ++n) {
            const std::string id = "custom-" + std::to_string(n);
            if (!ctx.config().provider(id)) return id;
        }
        return "custom";
    }

    template <typename Add>
    void addTemplate(const QString& idText, Add add) {
        if (idText.isEmpty()) return;
        if (!apply()) return;
        const std::string id = ss(idText);
        if (ctx.config().provider(id)) {
            ctx.notify(i18n::tr("供应商「%1」已存在。", "Provider \"%1\" already exists.").arg(qs(id)), true);
            return;
        }
        add(id);
        if (!ctx.save()) {
            lastError_ = qs(ctx.lastError());
            ctx.notify(i18n::tr("保存失败：", "Save failed: ") + lastError_, true);
        } else {
            lastError_.clear();
            ctx.notify(i18n::tr("已添加供应商「%1」。", "Provider \"%1\" added.").arg(qs(id)), false);
        }
        reload();
        scrollToProvider(id);
    }

    void scrollToProvider(const std::string& id) {
        if (!scroll_) return;
        // Force layout now so ensureWidgetVisible() sees the card's real
        // position even when the provider was just added below the viewport.
        if (listLayout_) listLayout_->activate();
        for (const Row& row : rows_) {
            if (row.id == id && row.card) {
                scroll_->ensureWidgetVisible(row.card, 24, 24);
                return;
            }
        }
    }

    void quickPreset(const std::string& id) {
        if (const Provider* existing = ctx.config().provider(id)) {
            // Never rewrite an existing provider from a preset. Scroll to its
            // editable card instead so the user can change fields explicitly.
            scrollToProvider(id);
            const QString name = existing->label.empty() ? qs(id) : qs(existing->label);
            ctx.notify(i18n::tr("预设「%1」已存在，已定位到下方可编辑卡片（未覆盖现有配置）。", "Preset \"%1\" already exists; you were taken to its editable card below (nothing overwritten).")
                           .arg(name),
                       false);
            return;
        }

        Provider preset;
        bool found = false;
        for (const Provider& candidate : defaultProviderTemplates()) {
            if (candidate.id == id) {
                preset = candidate;
                found = true;
                break;
            }
        }
        if (!found) return;
        if (!apply()) return;

        ctx.config().setProvider(preset);
        if (!ctx.save()) {
            lastError_ = qs(ctx.lastError());
            ctx.notify(i18n::tr("保存失败：", "Save failed: ") + lastError_, true);
            return;
        }
        lastError_.clear();
        const QString name = preset.label.empty() ? qs(id) : qs(preset.label);
        ctx.notify(i18n::tr("已添加预设「%1」，请填写 API Key 后保存此行。", "Preset \"%1\" added. Enter its API key, then save the row.").arg(name), false);
        reload();
        scrollToProvider(id);
    }

    void addPreset() {
        if (presetCombo_->count() <= 0) return;
        const std::string id = ss(presetCombo_->currentData().toString());
        addTemplate(qs(id), [this, id](const std::string&) {
            for (const Provider& preset : defaultProviderTemplates())
                if (preset.id == id) {
                    ctx.config().setProvider(preset);
                    return;
                }
        });
    }

    void addLocal() {
        if (localCombo_->count() <= 0) return;
        const std::string id = ss(localCombo_->currentData().toString());
        addTemplate(qs(id), [this, id](const std::string&) {
            for (const Provider& preset : defaultProviderTemplates())
                if (preset.id == id) {
                    ctx.config().setProvider(preset);
                    return;
                }
        });
    }

    void addCustomProvider() {
        QDialog dialog(self);
        dialog.setWindowTitle(i18n::tr("自定义 API 供应商", "Custom API Provider"));
        dialog.setMinimumWidth(520);
        auto* form = new QFormLayout(&dialog);

        auto* idEdit = new QLineEdit(qs(nextCustomId()), &dialog);
        idEdit->setPlaceholderText(i18n::tr("小写字母、数字、- 或 _", "Lowercase letters, digits, - or _"));
        auto* labelEdit = new QLineEdit(&dialog);
        labelEdit->setPlaceholderText(i18n::tr("显示名称，例如 My API", "Display name, e.g. My API"));
        auto* baseEdit = new QLineEdit(&dialog);
        baseEdit->setPlaceholderText(QStringLiteral("https://api.example.com/v1"));
        auto* modelsEdit = new QLineEdit(&dialog);
        modelsEdit->setPlaceholderText(QStringLiteral("gpt-4o-mini, ..."));
        auto* keyEdit = new QLineEdit(&dialog);
        keyEdit->setEchoMode(QLineEdit::Password);
        keyEdit->setPlaceholderText(i18n::tr("可留空", "Optional"));
        auto* kindCombo = new QComboBox(&dialog);
        kindCombo->addItem(i18n::tr("文本 (language)", "Text (language)"), QStringLiteral("language"));
        kindCombo->addItem(i18n::tr("视觉 (vision)", "Vision (vision)"), QStringLiteral("vision"));
        kindCombo->addItem(i18n::tr("多模态 (both)", "Multimodal (both)"), QStringLiteral("both"));

        form->addRow(i18n::tr("供应商 ID", "Provider ID"), idEdit);
        form->addRow(i18n::tr("显示名", "Display Name"), labelEdit);
        form->addRow(QStringLiteral("Base URL"), baseEdit);
        form->addRow(i18n::tr("模型列表", "Model List"), modelsEdit);
        form->addRow(QStringLiteral("API Key"), keyEdit);
        form->addRow(i18n::tr("类型", "Type"), kindCombo);
        auto* buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dialog);
        form->addRow(buttons);
        QObject::connect(buttons, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
        QObject::connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);

        while (dialog.exec() == QDialog::Accepted) {
            const std::string base = normalizeBaseUrl(ss(baseEdit->text()));
            if (base.empty()) {
                QMessageBox::warning(&dialog, i18n::tr("缺少 Base URL", "Missing Base URL"),
                                     i18n::tr("请填写供应商的 OpenAI 兼容 Base URL。", "Enter the provider's OpenAI-compatible Base URL."));
                continue;
            }
            const std::string id = sanitizeProviderId(ss(idEdit->text()));
            if (ctx.config().provider(id)) {
                QMessageBox::warning(&dialog, i18n::tr("ID 已存在", "ID Already Exists"),
                                     i18n::tr("供应商 ID「%1」已存在，请换一个。", "Provider ID \"%1\" already exists. Choose a different one.").arg(qs(id)));
                idEdit->setFocus();
                continue;
            }
            if (!apply()) return;

            Provider provider;
            provider.id = id;
            provider.label = trimCopy(ss(labelEdit->text()));
            if (provider.label.empty()) provider.label = id;
            provider.baseUrl = base;
            provider.models = splitModels(ss(modelsEdit->text()));
            if (provider.models.empty()) provider.models.push_back("gpt-4o-mini");
            provider.apiKey = trimCopy(ss(keyEdit->text()));
            provider.kind = ss(kindCombo->currentData().toString());
            ctx.config().setProvider(provider);

            if (!ctx.save()) {
                lastError_ = qs(ctx.lastError());
                ctx.notify(i18n::tr("保存失败：", "Save failed: ") + lastError_, true);
            } else {
                lastError_.clear();
                ctx.notify(i18n::tr("已添加供应商「%1」。", "Provider \"%1\" added.").arg(qs(id)), false);
            }
            reload();
            scrollToProvider(id);
            return;
        }
    }

    void removeProvider(const std::string& id) {
        const Provider* provider = ctx.config().provider(id);
        if (!provider) {
            ctx.notify(i18n::tr("供应商不存在。", "Provider not found."), true);
            return;
        }
        const QString name = provider->label.empty() ? qs(id) : qs(provider->label);
        const auto answer = QMessageBox::question(
            self, i18n::tr("删除供应商", "Delete Provider"),
            i18n::tr("确定删除「%1」？绑定到它的分级路由会被清空。", "Delete \"%1\"? Tier routes bound to it will be cleared.").arg(name),
            QMessageBox::Yes | QMessageBox::No, QMessageBox::No);
        if (answer != QMessageBox::Yes) return;
        if (!apply()) return;
        ctx.config().removeProvider(id);
        if (!ctx.save()) {
            lastError_ = qs(ctx.lastError());
            ctx.notify(i18n::tr("保存失败：", "Save failed: ") + lastError_, true);
        } else {
            lastError_.clear();
            ctx.notify(i18n::tr("已删除供应商「%1」。", "Provider \"%1\" deleted.").arg(name), false);
        }
        reload();
    }

    SettingsContext& ctx;
    QWidget* self = nullptr;
    QScrollArea* scroll_ = nullptr;
    QWidget* listHost_ = nullptr;
    QVBoxLayout* listLayout_ = nullptr;
    QComboBox* presetCombo_ = nullptr;
    QComboBox* localCombo_ = nullptr;
    QPushButton* presetAddButton_ = nullptr;
    QPushButton* localAddButton_ = nullptr;
    std::vector<std::pair<std::string, QPushButton*>> quickPresetButtons_;
    std::vector<Row> rows_;
    bool seededTemplates_ = false;
    bool building_ = false;
    QString lastError_;
};

ProviderSettingsPanel::ProviderSettingsPanel(SettingsContext& context, QWidget* parent)
    : QWidget(parent), impl_(std::make_unique<Impl>(context, this)) {
    impl_->buildUi();
    impl_->reload();
}

ProviderSettingsPanel::~ProviderSettingsPanel() = default;

void ProviderSettingsPanel::reload() { impl_->reload(); }
bool ProviderSettingsPanel::apply() { return impl_->apply(); }
bool ProviderSettingsPanel::save() { return impl_->save(); }
QString ProviderSettingsPanel::lastError() const { return impl_->lastError(); }

// ===========================================================================
// TierRoutingPanel
// ===========================================================================

class TierRoutingPanel::Impl {
public:
    Impl(SettingsContext& context, QWidget* widget) : ctx(context), self(widget) {}

    void buildUi() {
        auto* root = new QVBoxLayout(self);
        root->setContentsMargins(16, 14, 16, 14);
        root->setSpacing(10);

        auto* titleRow = new QHBoxLayout();
        titleRow->addWidget(makeTitle(i18n::tr("分级路由", "Tier Routing"), self));
        titleRow->addStretch(1);
        auto* autoButton = new QPushButton(i18n::tr("自动分配（按已配置 Key）", "Auto-Assign (from configured keys)"), self);
        auto* reloadButton = new QPushButton(i18n::tr("重新加载", "Reload"), self);
        auto* saveButton = new QPushButton(i18n::tr("保存路由", "Save Routes"), self);
        titleRow->addWidget(autoButton);
        titleRow->addWidget(reloadButton);
        titleRow->addWidget(saveButton);
        root->addLayout(titleRow);
        root->addWidget(makeMuted(
            i18n::tr("显式绑定优先；未绑定时由任务策略/旧版路由自动选择（只使用已配置 Key 或本地 Provider）。"
                           "修改供应商或模型后立即写入 Public/config.json。", "Explicit bindings win. Unbound tiers are chosen by task policy and the legacy routes, using only providers that have a configured key or are local. Changing a provider or model writes Public/config.json immediately."),
            self));

        warning_ = new QLabel(self);
        warning_->setWordWrap(true);
        warning_->setStyleSheet(QStringLiteral("color:#b45309;font-weight:600;"));
        warning_->setVisible(false);
        root->addWidget(warning_);

        table_ = new QTableWidget(self);
        table_->setColumnCount(4);
        table_->setHorizontalHeaderLabels({i18n::tr("路由", "Tier"), i18n::tr("供应商", "Provider"),
                                           i18n::tr("模型", "Model"), i18n::tr("生效", "Status")});
        table_->verticalHeader()->setVisible(false);
        table_->horizontalHeader()->setSectionResizeMode(0, QHeaderView::Stretch);
        table_->horizontalHeader()->setSectionResizeMode(1, QHeaderView::Stretch);
        table_->horizontalHeader()->setSectionResizeMode(2, QHeaderView::Stretch);
        table_->horizontalHeader()->setSectionResizeMode(3, QHeaderView::ResizeToContents);
        table_->setSelectionMode(QAbstractItemView::NoSelection);
        table_->setEditTriggers(QAbstractItemView::NoEditTriggers);
        table_->setWordWrap(false);
        table_->verticalHeader()->setDefaultSectionSize(42);
        root->addWidget(table_, 1);

        QObject::connect(autoButton, &QPushButton::clicked, self, [this] { autoAssign(); });
        QObject::connect(reloadButton, &QPushButton::clicked, self, [this] {
            reload();
            ctx.notify(i18n::tr("已重新加载路由。", "Routes reloaded."), false);
        });
        QObject::connect(saveButton, &QPushButton::clicked, self, [this] { save(); });
    }

    void reload() {
        building_ = true;
        table_->setRowCount(0);
        rows_.clear();
        table_->setRowCount(kRouteTierCount);
        for (int i = 0; i < kRouteTierCount; ++i) {
            const TierDef& def = kRouteTiers[i];
            Row row;
            row.tier = def.id;
            row.vision = def.vision;

            auto* label = new QTableWidgetItem(
                QStringLiteral("%1  ·  %2").arg(tierLabel(def), tierPurpose(def)));
            label->setToolTip(qs(def.id));
            label->setFlags(Qt::ItemIsEnabled | Qt::ItemIsSelectable);
            table_->setItem(i, 0, label);

            TierBinding binding;
            if (const auto found = ctx.config().tiers().find(def.id); found != ctx.config().tiers().end())
                binding = found->second;

            row.provider = new QComboBox(table_);
            row.provider->addItem(i18n::tr("（未绑定）", "(unbound)"), QString());
            const std::vector<std::string> ids = configuredProviderIds(ctx.config());
            std::set<std::string> listed;
            for (const std::string& id : ids) {
                const Provider* provider = ctx.config().provider(id);
                if (!provider || !providerFitsTier(*provider, def.vision)) continue;
                row.provider->addItem(providerDisplayName(*provider), qs(id));
                listed.insert(id);
            }
            if (!binding.providerId.empty() && !listed.count(binding.providerId)) {
                const Provider* provider = ctx.config().provider(binding.providerId);
                const QString text = provider
                                         ? providerDisplayName(*provider)
                                         : i18n::tr("%1（未配置）", "%1 (not configured)").arg(qs(binding.providerId));
                row.provider->addItem(text, qs(binding.providerId));
            }
            const int providerIndex = row.provider->findData(qs(binding.providerId));
            row.provider->setCurrentIndex(providerIndex >= 0 ? providerIndex : 0);
            table_->setCellWidget(i, 1, row.provider);

            row.model = new QComboBox(table_);
            table_->setCellWidget(i, 2, row.model);
            populateModel(row, binding.providerId, binding.model);

            row.effective = new QTableWidgetItem(i18n::tr("未配置", "Not configured"));
            row.effective->setFlags(Qt::ItemIsEnabled | Qt::ItemIsSelectable);
            table_->setItem(i, 3, row.effective);
            updateEffective(row);

            rows_.push_back(row);
            Row& stored = rows_.back();
            QObject::connect(stored.provider, QOverload<int>::of(&QComboBox::currentIndexChanged),
                             stored.provider,
                             [this, tier = std::string(def.id)](int) { onProviderChanged(tier); });
            QObject::connect(stored.model, QOverload<int>::of(&QComboBox::currentIndexChanged),
                             stored.model,
                             [this, tier = std::string(def.id)](int) { onModelChanged(tier); });
        }
        building_ = false;
        updateWarning();
    }

    bool apply() {
        for (Row& row : rows_) {
            const std::string providerId = ss(row.provider->currentData().toString());
            std::string model = ss(row.model->currentData().toString());
            if (providerId.empty()) model.clear();
            ctx.config().setTier(row.tier, providerId, model);
        }
        return true;
    }

    bool save() {
        apply();
        if (!ctx.save()) {
            lastError_ = qs(ctx.lastError());
            ctx.notify(i18n::tr("保存路由失败：", "Saving routes failed: ") + lastError_, true);
            return false;
        }
        lastError_.clear();
        ctx.notify(i18n::tr("路由设置已保存。", "Route settings saved."), false);
        reload();
        return true;
    }

    QString lastError() const { return lastError_; }

private:
    struct Row {
        std::string tier;
        bool vision = false;
        QComboBox* provider = nullptr;
        QComboBox* model = nullptr;
        QTableWidgetItem* effective = nullptr;
    };

    Row* findRow(const std::string& tier) {
        for (Row& row : rows_)
            if (row.tier == tier) return &row;
        return nullptr;
    }

    void populateModel(Row& row, const std::string& providerId, const std::string& desired) {
        QSignalBlocker blocker(row.model);
        row.model->clear();
        if (providerId.empty()) {
            row.model->addItem(i18n::tr("（未绑定）", "(unbound)"), QString());
            row.model->setEnabled(false);
            return;
        }
        const std::vector<std::string> candidates = ctx.config().modelCandidates(providerId);
        if (candidates.empty()) {
            row.model->addItem(i18n::tr("（无可用模型）", "(no models available)"), QString());
            row.model->setEnabled(false);
            return;
        }
        for (const std::string& model : candidates) row.model->addItem(qs(model), qs(model));
        int index = row.model->findData(qs(desired));
        if (index < 0 && !desired.empty()) {
            row.model->insertItem(0, qs(desired), qs(desired));
            index = 0;
        }
        if (index < 0) index = 0;
        row.model->setCurrentIndex(index);
        row.model->setEnabled(true);
    }

    void updateEffective(Row& row) {
        const ModelConfig* model = ctx.config().route(row.tier);
        if (model) {
            row.effective->setText(qs(model->model));
            row.effective->setForeground(QBrush(QColor(QStringLiteral("#1a7f37"))));
            row.effective->setToolTip(qs(model->name));
        } else {
            row.effective->setText(i18n::tr("未配置", "Not configured"));
            row.effective->setForeground(QBrush(QColor(QStringLiteral("#b42318"))));
            row.effective->setToolTip(QString());
        }
    }

    void updateWarning() {
        bool usable = false;
        if (const auto found = ctx.config().tiers().find("vision"); found != ctx.config().tiers().end()) {
            const Provider* provider = ctx.config().provider(found->second.providerId);
            usable = provider && !found->second.model.empty() && providerUsable(*provider) &&
                     provider->kind != "language";
        } else {
            usable = ctx.config().route("vision") != nullptr;
        }
        warning_->setVisible(!usable);
        warning_->setText(i18n::tr("视觉模型未配置：请在下方把 vision 绑定到视觉 Provider，或先在「API 与模型」配置一个带 Key 的视觉供应商。", "No vision model configured: bind the vision tier to a vision provider below, or configure a vision provider with a key under API & Models first."));
    }

    void persistTierChange() {
        if (!ctx.save()) {
            lastError_ = qs(ctx.lastError());
            ctx.notify(i18n::tr("保存路由失败：", "Saving routes failed: ") + lastError_, true);
            return;
        }
        lastError_.clear();
        ctx.notify(i18n::tr("路由已更新并保存。", "Routes updated and saved."), false);
    }

    void onProviderChanged(const std::string& tier) {
        if (building_) return;
        Row* row = findRow(tier);
        if (!row) return;
        const std::string providerId = ss(row->provider->currentData().toString());
        std::string model;
        if (!providerId.empty()) {
            if (const Provider* provider = ctx.config().provider(providerId); provider && !provider->models.empty())
                model = provider->models.front();
            if (model.empty()) {
                const std::vector<std::string> candidates = ctx.config().modelCandidates(providerId);
                if (!candidates.empty()) model = candidates.front();
            }
        }
        ctx.config().setTier(tier, providerId, model);
        populateModel(*row, providerId, model);
        updateEffective(*row);
        updateWarning();
        persistTierChange();
    }

    void onModelChanged(const std::string& tier) {
        if (building_) return;
        Row* row = findRow(tier);
        if (!row) return;
        const std::string providerId = ss(row->provider->currentData().toString());
        std::string model = ss(row->model->currentData().toString());
        if (providerId.empty()) model.clear();
        ctx.config().setTier(tier, providerId, model);
        updateEffective(*row);
        updateWarning();
        persistTierChange();
    }

    void autoAssign() {
        Config& config = ctx.config();
        const std::vector<std::string> configured = configuredProviderIds(config);
        if (configured.empty()) {
            ctx.notify(i18n::tr("没有已配置 Key 或本地 Provider，无法自动分配。", "No provider has a configured key and no local provider is available, so automatic assignment is not possible."), true);
            return;
        }
        auto pick = [&config](std::initializer_list<const char*> preferred, bool visionTier) -> std::string {
            for (const char* id : preferred) {
                const Provider* provider = config.provider(id);
                if (provider && providerUsable(*provider) && !provider->models.empty() &&
                    providerFitsTier(*provider, visionTier))
                    return provider->id;
            }
            return {};
        };
        auto pickAny = [&config](bool visionTier) -> std::string {
            for (const auto& entry : config.providers()) {
                const Provider& provider = entry.second;
                if (providerUsable(provider) && !provider.models.empty() &&
                    providerFitsTier(provider, visionTier))
                    return provider.id;
            }
            return {};
        };
        const std::string advanced = pick({"openrouter", "openai"}, false);
        const std::string routine = pick({"deepseek", "moonshot", "qwen", "zhipu"}, false);
        const std::string vision = pick({"zhipu", "qwen", "openai", "paperclip-local-vl", "ollama"}, true);
        const std::string plannerProvider =
            !advanced.empty() ? advanced : (!routine.empty() ? routine : pickAny(false));
        const std::string routineProvider =
            !routine.empty() ? routine : (!advanced.empty() ? advanced : pickAny(false));
        const std::string visionProvider = !vision.empty() ? vision : pickAny(true);
        if (plannerProvider.empty() && routineProvider.empty() && visionProvider.empty()) {
            ctx.notify(i18n::tr("已配置的 Provider 没有可用模型，无法自动分配。", "The configured providers have no usable models, so automatic assignment is not possible."), true);
            return;
        }
        auto bind = [&config](const char* tier, const std::string& providerId) {
            if (providerId.empty()) return;
            const Provider* provider = config.provider(providerId);
            if (!provider || provider->models.empty()) return;
            config.setTier(tier, providerId, provider->models.front());
        };
        bind("planner", plannerProvider);
        bind("chat", routineProvider);
        bind("coding", plannerProvider);
        bind("recon", routineProvider);
        bind("fighter", routineProvider);
        bind("synth", plannerProvider);
        bind("vision", visionProvider);
        if (!ctx.save()) {
            lastError_ = qs(ctx.lastError());
            ctx.notify(i18n::tr("保存路由失败：", "Saving routes failed: ") + lastError_, true);
            return;
        }
        lastError_.clear();
        reload();
        if (visionProvider.empty())
            ctx.notify(i18n::tr("已按已配置 Key 自动分配文本路由；没有可用的视觉 Provider。", "Text tiers were assigned from the configured keys; no usable vision provider is available."), true);
        else
            ctx.notify(i18n::tr("已按已配置 Key 自动分配路由。", "Routes assigned from the configured keys."), false);
    }

    SettingsContext& ctx;
    QWidget* self = nullptr;
    QTableWidget* table_ = nullptr;
    QLabel* warning_ = nullptr;
    std::vector<Row> rows_;
    bool building_ = false;
    QString lastError_;
};

TierRoutingPanel::TierRoutingPanel(SettingsContext& context, QWidget* parent)
    : QWidget(parent), impl_(std::make_unique<Impl>(context, this)) {
    impl_->buildUi();
    impl_->reload();
}

TierRoutingPanel::~TierRoutingPanel() = default;

void TierRoutingPanel::reload() { impl_->reload(); }
bool TierRoutingPanel::apply() { return impl_->apply(); }
bool TierRoutingPanel::save() { return impl_->save(); }
QString TierRoutingPanel::lastError() const { return impl_->lastError(); }

// ===========================================================================
// BasicSettingsPanel
// ===========================================================================

class BasicSettingsPanel::Impl {
public:
    Impl(SettingsContext& context, QWidget* widget) : ctx(context), self(widget) {}

    void buildUi() {
        auto* root = new QVBoxLayout(self);
        root->setContentsMargins(16, 14, 16, 14);
        root->setSpacing(10);

        auto* titleRow = new QHBoxLayout();
        titleRow->addWidget(makeTitle(i18n::tr("基础设置", "General Settings"), self));
        titleRow->addStretch(1);
        auto* refreshButton = new QPushButton(i18n::tr("刷新", "Refresh"), self);
        auto* saveButton = new QPushButton(i18n::tr("保存基础设置", "Save General Settings"), self);
        titleRow->addWidget(refreshButton);
        titleRow->addWidget(saveButton);
        root->addLayout(titleRow);
        root->addWidget(makeMuted(
            i18n::tr("外观、权限、联网搜索与本地视觉设置；保存写入同一份 Public/config.json，"
                           "旧版 Studio 可继续读取。", "Appearance, permissions, web search and local vision. Saving writes the same Public/config.json that the legacy Studio keeps reading."),
            self));

        auto* scroll = new QScrollArea(self);
        scroll->setWidgetResizable(true);
        scroll->setFrameShape(QFrame::NoFrame);
        scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
        root->addWidget(scroll, 1);
        auto* host = new QWidget(scroll);
        auto* page = new QVBoxLayout(host);
        page->setContentsMargins(0, 0, 0, 0);
        page->setSpacing(12);
        scroll->setWidget(host);

        // --- Appearance -----------------------------------------------------
        auto* appearance = new QGroupBox(i18n::tr("外观", "Appearance"), host);
        auto* appearanceForm = new QFormLayout(appearance);
        theme_ = new QComboBox(appearance);
        theme_->addItem(i18n::tr("浅色", "Light"), QStringLiteral("light"));
        theme_->addItem(i18n::tr("深色", "Dark"), QStringLiteral("dark"));
        theme_->addItem(i18n::tr("跟随系统", "Follow System"), QStringLiteral("system"));
        polishCombo(theme_);
        appearanceForm->addRow(i18n::tr("主题", "Theme"), theme_);
        language_ = new QComboBox(appearance);
        // Same list the locale file knows about; the data value is the persisted token.
        for (const QString& label : i18n::langOptionLabels()) {
            language_->addItem(label,
                               i18n::langFromLabelOrKey(label) == i18n::Lang::En
                                   ? QStringLiteral("en")
                                   : QStringLiteral("zh"));
        }
        polishCombo(language_);
        appearanceForm->addRow(i18n::tr("界面语言", "Language"), language_);
        style_ = new QComboBox(appearance);
        style_->addItem(i18n::tr("标准", "Standard"), QStringLiteral("0"));
        style_->addItem(i18n::tr("紧凑", "Compact"), QStringLiteral("1"));
        polishCombo(style_);
        appearanceForm->addRow(i18n::tr("窗口风格", "Window Style"), style_);
        liveVision_ = new QCheckBox(i18n::tr("UI 识别预览（实时画面）", "Live UI Recognition Preview"), appearance);
        appearanceForm->addRow(QString(), liveVision_);
        animations_ = new QCheckBox(i18n::tr("启用界面动画", "Enable interface animations"), appearance);
        appearanceForm->addRow(QString(), animations_);
        appearanceForm->addRow(makeMuted(
            i18n::tr("主题 / 语言 / 风格 / 动画修改后立即应用到宿主窗口并写入配置（与旧版 Studio 一致）；"
                           "“UI 识别预览”只切换当前运行状态，不写入配置文件。", "Theme, language, style and animation changes apply to the host window and are saved right away, as in the legacy Studio. Live UI Recognition Preview only toggles this run and never touches the configuration file."),
            appearance));
        page->addWidget(appearance);

        // --- Browser automation --------------------------------------------
        auto* browserBox = new QGroupBox(i18n::tr("浏览器自动化", "Browser Automation"), host);
        auto* browserLayout = new QVBoxLayout(browserBox);
        browserEnabled_ = new QCheckBox(i18n::tr("启用独立浏览器（browser_* 工具）", "Use a separate browser (browser_* tools)"), browserBox);
        browserLayout->addWidget(browserEnabled_);
        browserLayout->addWidget(makeMuted(
            i18n::tr("开启后 Agent 使用独立的无头 Edge/Chrome 执行网页任务，不占用你的日常浏览器；"
                           "关闭时浏览器工具会拒绝执行。", "When enabled, agents drive a separate headless Edge/Chrome for web tasks without touching your everyday browser; when disabled, browser tools refuse to run."),
            browserBox));
        page->addWidget(browserBox);

        // --- Permissions ----------------------------------------------------
        auto* permissionsBox = new QGroupBox(i18n::tr("安全与权限", "Safety & Permissions"), host);
        auto* permissionsGrid = new QGridLayout(permissionsBox);
        dryRun_ = new QCheckBox(i18n::tr("试运行 dry-run（只规划，不执行真实操作）", "Dry run (plan only, perform no real action)"), permissionsBox);
        autoVerify_ = new QCheckBox(i18n::tr("自动验证每次界面操作", "Verify every UI action automatically"), permissionsBox);
        // The level is the primary control: it decides what is done silently and what is
        // put to the user as a dialog. The legacy switches below can only tighten it.
        permissionMode_ = new QComboBox(permissionsBox);
        for (const NamedValue& mode : kPermissionModes) permissionMode_->addItem(namedLabel(mode), qs(mode.id));
        permissionMode_->setToolTip(i18n::tr(
            "档位只决定哪些动作要先问你，不让任何工具消失；旧的开关只能叠加更严格的限制。",
            "The level only decides what asks you first; it never removes a tool. The legacy switches below can only make it stricter."));
        polishCombo(permissionMode_);
        permissionsGrid->addWidget(new QLabel(i18n::tr("权限档", "Permission level"), permissionsBox), 0, 0);
        permissionsGrid->addWidget(permissionMode_, 0, 1);
        allowUi_ = new QCheckBox(i18n::tr("允许界面操作 (allow_ui)", "Allow UI actions (allow_ui)"), permissionsBox);
        allowShell_ = new QCheckBox(i18n::tr("允许执行命令 (allow_shell)", "Allow shell commands (allow_shell)"), permissionsBox);
        allowFileWrite_ = new QCheckBox(i18n::tr("允许写入文件 (allow_file_write)", "Allow file writes (allow_file_write)"), permissionsBox);
        approvalUi_ = new QCheckBox(i18n::tr("界面操作前需要批准", "Require approval before UI actions"), permissionsBox);
        approvalShell_ = new QCheckBox(i18n::tr("执行命令前需要批准", "Require approval before shell commands"), permissionsBox);
        permissionsGrid->addWidget(dryRun_, 1, 0);
        permissionsGrid->addWidget(autoVerify_, 1, 1);
        permissionsGrid->addWidget(allowUi_, 2, 0);
        permissionsGrid->addWidget(allowShell_, 2, 1);
        permissionsGrid->addWidget(allowFileWrite_, 3, 0);
        permissionsGrid->addWidget(approvalUi_, 3, 1);
        permissionsGrid->addWidget(approvalShell_, 4, 0);
        auto* denyLabel = new QLabel(i18n::tr("拒绝的工具（逗号分隔）", "Blocked tools (comma-separated)"), permissionsBox);
        denyLabel->setStyleSheet(QStringLiteral("color:#4b5563;"));
        denyTools_ = new QLineEdit(permissionsBox);
        denyTools_->setPlaceholderText(i18n::tr("例如 run, click", "e.g. run, click"));
        permissionsGrid->addWidget(denyLabel, 5, 0);
        permissionsGrid->addWidget(denyTools_, 5, 1);
        auto* permissionsNote = makeMuted(
            i18n::tr("保存为 permissions 块（旧版 Studio 读取同一份配置）；参数值立即对下一次任务生效。", "Saved as the permissions block (the legacy Studio reads the same file). Values apply to the next task immediately."),
            permissionsBox);
        permissionsGrid->addWidget(permissionsNote, 6, 0, 1, 2);
        page->addWidget(permissionsBox);

        // --- Web search -----------------------------------------------------
        auto* webBox = new QGroupBox(i18n::tr("联网搜索", "Web Search"), host);
        auto* webForm = new QFormLayout(webBox);
        webProvider_ = new QComboBox(webBox);
        for (const NamedValue& provider : kWebProviders)
            webProvider_->addItem(namedLabel(provider), qs(provider.id));
        polishCombo(webProvider_);
        webForm->addRow(i18n::tr("搜索供应商", "Search Provider"), webProvider_);

        auto* webKeyRow = new QHBoxLayout();
        webKey_ = new QLineEdit(webBox);
        webKey_->setEchoMode(QLineEdit::Password);
        webKeyRow->addWidget(webKey_, 1);
        webClearKey_ = new QCheckBox(i18n::tr("清除已保存的 Key", "Clear saved key"), webBox);
        webKeyRow->addWidget(webClearKey_);
        webKeyState_ = new QLabel(webBox);
        webKeyState_->setStyleSheet(QStringLiteral("color:#6b7280;"));
        webKeyRow->addWidget(webKeyState_);
        webForm->addRow(QStringLiteral("API Key"), webKeyRow);

        webMaxResults_ = new QSpinBox(webBox);
        webMaxResults_->setRange(1, 10);
        webMaxResults_->setSuffix(i18n::tr(" 条", " results"));
        webForm->addRow(i18n::tr("最多结果", "Max Results"), webMaxResults_);
        webEnabled_ = new QCheckBox(i18n::tr("启用联网搜索", "Enable web search"), webBox);
        webForm->addRow(QString(), webEnabled_);
        webDdgFallback_ = new QCheckBox(i18n::tr("Bing RSS 失败后回退 DuckDuckGo", "Fall back to DuckDuckGo if Bing RSS fails"), webBox);
        webForm->addRow(QString(), webDdgFallback_);
        webForm->addRow(makeMuted(
            i18n::tr("Tavily / Brave / SerpAPI 需要 Key；Bing RSS 与 DuckDuckGo 无需 Key，"
                           "但可能被限速。本面板不发起真实请求，测试请用 paperclip.exe --web-search。", "Tavily, Brave and SerpAPI need a key; Bing RSS and DuckDuckGo need none but can be rate-limited. This panel never sends a real request — test with paperclip.exe --web-search."),
            webBox));
        page->addWidget(webBox);

        // --- Local vision ---------------------------------------------------
        auto* visionBox = new QGroupBox(i18n::tr("本地视觉模型", "Local Vision Model"), host);
        auto* visionForm = new QFormLayout(visionBox);
        localVisionTier_ = new QComboBox(visionBox);
        for (const NamedValue& tier : kLocalVisionTiers)
            localVisionTier_->addItem(namedLabel(tier), qs(tier.id));
        polishCombo(localVisionTier_);
        visionForm->addRow(i18n::tr("预设", "Preset"), localVisionTier_);
        localVisionPath_ = new QLineEdit(visionBox);
        localVisionPath_->setPlaceholderText(i18n::tr("选择“自定义模型路径”时填写 GGUF / llama-server 路径", "GGUF / llama-server path, used by the \"Custom model path\" preset"));
        visionForm->addRow(i18n::tr("自定义路径", "Custom Path"), localVisionPath_);
        visionForm->addRow(makeMuted(
            i18n::tr("仅“自定义模型路径”会保存路径；其他预设使用内置的本地视觉配置。", "Only the \"Custom model path\" preset stores a path; the other presets use the built-in local vision configuration."), visionBox));
        page->addWidget(visionBox);

        page->addStretch(1);

        QObject::connect(refreshButton, &QPushButton::clicked, self, [this] {
            reload();
            ctx.notify(i18n::tr("已刷新基础设置。", "General settings refreshed."), false);
        });
        QObject::connect(saveButton, &QPushButton::clicked, self, [this] { save(); });

        // Legacy Studio applies and persists appearance/browser changes
        // immediately; keep that workflow instead of requiring "保存基础设置".
        const auto onAppearanceChanged = [this] { persistAppearance(); };
        QObject::connect(theme_, QOverload<int>::of(&QComboBox::currentIndexChanged), self,
                         [onAppearanceChanged](int) { onAppearanceChanged(); });
        QObject::connect(language_, QOverload<int>::of(&QComboBox::currentIndexChanged), self,
                         [this, onAppearanceChanged](int) {
                             if (updating_) return;
                             // The runtime language and the persisted Public/config.txt line
                             // move together with the picker; the host then rebuilds its text.
                             const i18n::Lang chosen =
                                 i18n::langFromLabelOrKey(language_->currentData().toString());
                             i18n::setLang(chosen);
                             i18n::persistLang(chosen);
                             onAppearanceChanged();
                             if (languageCb_) languageCb_();
                         });
        QObject::connect(style_, QOverload<int>::of(&QComboBox::currentIndexChanged), self,
                         [onAppearanceChanged](int) { onAppearanceChanged(); });
        QObject::connect(animations_, &QCheckBox::toggled, self,
                         [onAppearanceChanged](bool) { onAppearanceChanged(); });
        QObject::connect(liveVision_, &QCheckBox::toggled, self, [this](bool enabled) {
            if (updating_) return;
            if (liveVisionCb_) liveVisionCb_(enabled);
            ctx.notify(enabled ? i18n::tr("已开启 UI 识别预览（仅本次运行）。", "Live UI recognition preview enabled (this run only).")
                               : i18n::tr("已关闭 UI 识别预览（仅本次运行）。", "Live UI recognition preview disabled (this run only)."),
                       false);
        });
        QObject::connect(browserEnabled_, &QCheckBox::toggled, self, [this](bool) {
            if (updating_) return;
            applyBrowserFields();
            persistOptions(i18n::tr("浏览器自动化设置已保存。", "Browser automation settings saved."));
        });
    }

    void reload() {
        updating_ = true;
        const Config& config = ctx.config();
        setComboByData(theme_, qs(config.optStr("studio_theme", "system")));
        setComboByData(language_, i18n::langConfigValue());
        setComboByData(style_, qs(config.optStr("ui_compact", "0")));
        animations_->setChecked(config.optBool("ui_animations", true));
        browserEnabled_->setChecked(config.browserEnabled());
        dryRun_->setChecked(config.agent().dryRun);
        autoVerify_->setChecked(config.agent().autoVerify);
        const std::string modeText = trimCopy(config.optStr("permission_mode", ""));
        setComboByData(permissionMode_, qs(modeText.empty() ? std::string("auto") : modeText));
        allowUi_->setChecked(config.optBool("allow_ui", true));
        allowShell_->setChecked(config.optBool("allow_shell", true));
        allowFileWrite_->setChecked(config.optBool("allow_file_write", true));
        approvalUi_->setChecked(config.optBool("require_approval_ui", false));
        approvalShell_->setChecked(config.optBool("require_approval_shell", false));
        denyTools_->setText(qs(config.optStr("deny_tools")));

        const WebSearchConfig& web = config.webSearch();
        setComboByData(webProvider_, qs(web.provider), 0);
        webMaxResults_->setValue(std::max(1, std::min(10, web.maxResults)));
        webEnabled_->setChecked(web.enabled);
        webDdgFallback_->setChecked(web.ddgFallback);
        webKey_->clear();
        webClearKey_->setChecked(false);
        const bool hasWebKey = !web.apiKey.empty();
        webKey_->setPlaceholderText(hasWebKey ? i18n::tr("已配置，留空保持原值", "Configured — leave blank to keep the current key")
                                              : i18n::tr("需要 Key 的供应商请填写", "Enter a key for providers that need one"));
        webClearKey_->setEnabled(hasWebKey);
        webKeyState_->setText(hasWebKey ? i18n::tr("已配置（不显示）", "Configured (not shown)") : i18n::tr("未配置", "Not configured"));

        setComboByData(localVisionTier_, qs(config.visionModelTier()), 0);
        localVisionPath_->setText(qs(config.vision().localModelPath));
        updating_ = false;
        // Host may need to re-apply the loaded palette/density.
        emitAppearance();
    }

    bool apply() {
        applyAppearanceFields();
        applyBrowserFields();

        Config& config = ctx.config();
        AgentConfig& agent = config.agent();
        agent.dryRun = dryRun_->isChecked();
        agent.autoVerify = autoVerify_->isChecked();
        config.setOption("permission_mode", ss(permissionMode_->currentData().toString()));
        config.setOption("allow_ui", allowUi_->isChecked() ? "1" : "0");
        config.setOption("allow_shell", allowShell_->isChecked() ? "1" : "0");
        config.setOption("allow_file_write", allowFileWrite_->isChecked() ? "1" : "0");
        config.setOption("require_approval_ui", approvalUi_->isChecked() ? "1" : "0");
        config.setOption("require_approval_shell", approvalShell_->isChecked() ? "1" : "0");
        config.setOption("deny_tools", trimCopy(ss(denyTools_->text())));

        WebSearchConfig web = config.webSearch();
        web.provider = ss(webProvider_->currentData().toString());
        const std::string typedKey = trimCopy(ss(webKey_->text()));
        if (webClearKey_->isChecked()) {
            web.apiKey.clear();
        } else if (!typedKey.empty()) {
            web.apiKey = typedKey;
        }
        web.maxResults = webMaxResults_->value();
        web.enabled = webEnabled_->isChecked();
        web.ddgFallback = webDdgFallback_->isChecked();
        config.setWebSearch(web);

        const std::string visionTier = ss(localVisionTier_->currentData().toString());
        const std::string visionPath = visionTier == "custom" ? trimCopy(ss(localVisionPath_->text())) : std::string();
        config.setVisionModelTier(visionTier, visionPath);
        return true;
    }

    bool save() {
        apply();
        if (!ctx.save()) {
            lastError_ = qs(ctx.lastError());
            ctx.notify(i18n::tr("保存基础设置失败：", "Saving general settings failed: ") + lastError_, true);
            return false;
        }
        lastError_.clear();
        ctx.notify(i18n::tr("基础设置已保存。", "General settings saved."), false);
        reload();
        return true;
    }

    QString lastError() const { return lastError_; }

    void setAppearanceCallback(BasicSettingsPanel::AppearanceCallback callback) {
        appearanceCb_ = std::move(callback);
        emitAppearance();
    }

    void setLiveVisionCallback(BasicSettingsPanel::LiveVisionCallback callback) {
        liveVisionCb_ = std::move(callback);
        if (liveVisionCb_) liveVisionCb_(liveVisionEnabled());
    }

    void setLanguageCallback(BasicSettingsPanel::LanguageCallback callback) {
        languageCb_ = std::move(callback);
    }

    bool liveVisionEnabled() const { return liveVision_ && liveVision_->isChecked(); }

    void setLiveVisionEnabled(bool enabled) {
        if (!liveVision_) return;
        QSignalBlocker blocker(liveVision_);
        liveVision_->setChecked(enabled);
    }

private:
    void applyAppearanceFields() {
        Config& config = ctx.config();
        config.setOption("studio_theme", ss(theme_->currentData().toString()));
        config.setOption("ui_language", ss(language_->currentData().toString()));
        config.setOption("ui_compact", ss(style_->currentData().toString()));
        config.setOption("ui_animations", animations_->isChecked() ? "1" : "0");
    }

    void applyBrowserFields() {
        Config& config = ctx.config();
        BrowserConfig browser = config.browser();
        browser.enabled = browserEnabled_->isChecked();
        config.setBrowser(browser);
        config.setOption("browser_automation", browser.enabled ? "1" : "0");
        config.setOption("browser_enabled", browser.enabled ? "1" : "0");
    }

    void emitAppearance() const {
        if (!appearanceCb_ || !theme_ || !language_ || !style_ || !animations_) return;
        appearanceCb_(qs(ss(theme_->currentData().toString())),
                      qs(ss(language_->currentData().toString())),
                      style_->currentData().toString() == QStringLiteral("1"),
                      animations_->isChecked());
    }

    bool persistOptions(const QString& message) {
        if (!ctx.save()) {
            lastError_ = qs(ctx.lastError());
            ctx.notify(i18n::tr("保存失败：", "Save failed: ") + lastError_, true);
            return false;
        }
        lastError_.clear();
        ctx.notify(message, false);
        return true;
    }

    void persistAppearance() {
        if (updating_) return;
        applyAppearanceFields();
        emitAppearance();
        persistOptions(i18n::tr("外观设置已保存。", "Appearance settings saved."));
    }

    SettingsContext& ctx;
    QWidget* self = nullptr;
    QComboBox* theme_ = nullptr;
    QComboBox* language_ = nullptr;
    QComboBox* style_ = nullptr;
    QCheckBox* animations_ = nullptr;
    QCheckBox* liveVision_ = nullptr;
    QCheckBox* browserEnabled_ = nullptr;
    QCheckBox* dryRun_ = nullptr;
    QCheckBox* autoVerify_ = nullptr;
    QComboBox* permissionMode_ = nullptr;
    QCheckBox* allowUi_ = nullptr;
    QCheckBox* allowShell_ = nullptr;
    QCheckBox* allowFileWrite_ = nullptr;
    QCheckBox* approvalUi_ = nullptr;
    QCheckBox* approvalShell_ = nullptr;
    QLineEdit* denyTools_ = nullptr;
    QComboBox* webProvider_ = nullptr;
    QLineEdit* webKey_ = nullptr;
    QCheckBox* webClearKey_ = nullptr;
    QLabel* webKeyState_ = nullptr;
    QSpinBox* webMaxResults_ = nullptr;
    QCheckBox* webEnabled_ = nullptr;
    QCheckBox* webDdgFallback_ = nullptr;
    QComboBox* localVisionTier_ = nullptr;
    QLineEdit* localVisionPath_ = nullptr;
    BasicSettingsPanel::AppearanceCallback appearanceCb_;
    BasicSettingsPanel::LiveVisionCallback liveVisionCb_;
    BasicSettingsPanel::LanguageCallback languageCb_;
    bool updating_ = false;
    QString lastError_;
};

BasicSettingsPanel::BasicSettingsPanel(SettingsContext& context, QWidget* parent)
    : QWidget(parent), impl_(std::make_unique<Impl>(context, this)) {
    impl_->buildUi();
    impl_->reload();
}

BasicSettingsPanel::~BasicSettingsPanel() = default;

void BasicSettingsPanel::reload() { impl_->reload(); }
bool BasicSettingsPanel::apply() { return impl_->apply(); }
bool BasicSettingsPanel::save() { return impl_->save(); }
QString BasicSettingsPanel::lastError() const { return impl_->lastError(); }
void BasicSettingsPanel::setAppearanceCallback(AppearanceCallback callback) {
    impl_->setAppearanceCallback(std::move(callback));
}
void BasicSettingsPanel::setLiveVisionCallback(LiveVisionCallback callback) {
    impl_->setLiveVisionCallback(std::move(callback));
}
void BasicSettingsPanel::setLanguageCallback(LanguageCallback callback) {
    impl_->setLanguageCallback(std::move(callback));
}
bool BasicSettingsPanel::liveVisionEnabled() const { return impl_->liveVisionEnabled(); }
void BasicSettingsPanel::setLiveVisionEnabled(bool enabled) { impl_->setLiveVisionEnabled(enabled); }

// ===========================================================================
// SettingsPanel
// ===========================================================================

class SettingsPanel::Impl {
public:
    explicit Impl(const std::string& configPath) : ctx(configPath) {}

    void buildUi(QWidget* self) {
        auto* root = new QVBoxLayout(self);
        root->setContentsMargins(12, 12, 12, 12);
        root->setSpacing(8);

        auto* titleRow = new QHBoxLayout();
        titleRow->addWidget(makeTitle(i18n::tr("设置", "Settings"), self));
        titleRow->addStretch(1);
        auto* reloadButton = new QPushButton(i18n::tr("重新加载文件", "Reload File"), self);
        auto* saveButton = new QPushButton(i18n::tr("保存全部", "Save All"), self);
        titleRow->addWidget(reloadButton);
        titleRow->addWidget(saveButton);
        root->addLayout(titleRow);

        tabs = new QTabWidget(self);
        provider = new ProviderSettingsPanel(ctx, tabs);
        tier = new TierRoutingPanel(ctx, tabs);
        basic = new BasicSettingsPanel(ctx, tabs);
        tabs->addTab(provider, i18n::tr("API 与模型", "API & Models"));
        tabs->addTab(tier, i18n::tr("分级路由", "Tier Routing"));
        tabs->addTab(basic, i18n::tr("基础设置", "General Settings"));
        root->addWidget(tabs, 1);

        status = new QLabel(self);
        status->setWordWrap(true);
        status->setTextInteractionFlags(Qt::TextSelectableByMouse);
        status->setStyleSheet(QStringLiteral("color:#4b5563;"));
        root->addWidget(status);

        QObject::connect(reloadButton, &QPushButton::clicked, self, [this] { reloadFromDisk(); });
        QObject::connect(saveButton, &QPushButton::clicked, self, [this] { saveAllPanels(); });
    }

    void showStatus(const QString& message, bool isError) {
        if (status) {
            status->setText(message);
            status->setStyleSheet(isError ? QStringLiteral("color:#b42318;")
                                          : QStringLiteral("color:#4b5563;"));
        }
        if (external) external(message, isError);
    }

    bool reloadFromDisk() {
        const bool loaded = ctx.load();
        provider->reload();
        tier->reload();
        basic->reload();
        if (!ctx.lastError().empty()) {
            lastError = qs(ctx.lastError());
            showStatus(i18n::tr("加载失败：", "Load failed: ") + lastError, true);
            return false;
        }
        lastError.clear();
        if (loaded) {
            showStatus(i18n::tr("已重新加载 ", "Reloaded ") + qs(ctx.configPath()), false);
        } else {
            showStatus(i18n::tr("未找到配置文件；首次保存会创建 ", "No configuration file found; the first save creates ") + qs(ctx.configPath()), false);
        }
        return loaded;
    }

    bool saveAllPanels() {
        if (!provider->apply()) {
            lastError = provider->lastError();
            showStatus(lastError.isEmpty() ? i18n::tr("供应商设置校验失败。", "Provider settings failed validation.") : lastError, true);
            return false;
        }
        tier->apply();
        basic->apply();
        if (!ctx.save()) {
            lastError = qs(ctx.lastError());
            showStatus(i18n::tr("保存失败：", "Save failed: ") + lastError, true);
            return false;
        }
        lastError.clear();
        provider->reload();
        tier->reload();
        basic->reload();
        showStatus(i18n::tr("全部设置已保存到 ", "All settings saved to ") + qs(ctx.configPath()), false);
        return true;
    }

    SettingsContext ctx;
    QString lastError;
    SettingsContext::StatusCallback external;
    QTabWidget* tabs = nullptr;
    ProviderSettingsPanel* provider = nullptr;
    TierRoutingPanel* tier = nullptr;
    BasicSettingsPanel* basic = nullptr;
    QLabel* status = nullptr;
};

SettingsPanel::SettingsPanel(QWidget* parent)
    : SettingsPanel(QString::fromLatin1("Public/config.json"), parent) {}

SettingsPanel::SettingsPanel(const QString& configPath, QWidget* parent)
    : QWidget(parent), impl_(std::make_unique<Impl>(ss(configPath))) {
    const bool loaded = impl_->ctx.load();
    const std::string loadError = impl_->ctx.lastError();
    impl_->buildUi(this);
    impl_->ctx.setStatusCallback([this](const QString& message, bool isError) {
        impl_->showStatus(message, isError);
    });
    if (!loadError.empty()) {
        impl_->lastError = qs(loadError);
        impl_->showStatus(i18n::tr("加载配置失败：", "Failed to load configuration: ") + impl_->lastError, true);
    } else if (loaded) {
        impl_->showStatus(i18n::tr("已加载 ", "Loaded ") + qs(impl_->ctx.configPath()), false);
    } else {
        impl_->showStatus(i18n::tr("未找到配置文件；首次保存会创建 ", "No configuration file found; the first save creates ") + qs(impl_->ctx.configPath()),
                          false);
    }
}

SettingsPanel::~SettingsPanel() = default;

bool SettingsPanel::reload() { return impl_->reloadFromDisk(); }
bool SettingsPanel::saveAll() { return impl_->saveAllPanels(); }
QString SettingsPanel::lastError() const { return impl_->lastError; }
QString SettingsPanel::configPath() const { return qs(impl_->ctx.configPath()); }
SettingsContext& SettingsPanel::context() { return impl_->ctx; }
const SettingsContext& SettingsPanel::context() const { return impl_->ctx; }
ProviderSettingsPanel* SettingsPanel::providerPanel() const { return impl_->provider; }
TierRoutingPanel* SettingsPanel::tierPanel() const { return impl_->tier; }
BasicSettingsPanel* SettingsPanel::basicPanel() const { return impl_->basic; }
void SettingsPanel::setAppearanceCallback(BasicSettingsPanel::AppearanceCallback callback) {
    impl_->basic->setAppearanceCallback(std::move(callback));
}
void SettingsPanel::setLiveVisionCallback(BasicSettingsPanel::LiveVisionCallback callback) {
    impl_->basic->setLiveVisionCallback(std::move(callback));
}
void SettingsPanel::setLanguageCallback(BasicSettingsPanel::LanguageCallback callback) {
    impl_->basic->setLanguageCallback(std::move(callback));
}
bool SettingsPanel::liveVisionEnabled() const { return impl_->basic->liveVisionEnabled(); }
void SettingsPanel::setLiveVisionEnabled(bool enabled) { impl_->basic->setLiveVisionEnabled(enabled); }
void SettingsPanel::setStatusCallback(SettingsContext::StatusCallback callback) {
    impl_->external = std::move(callback);
}

}  // namespace pc