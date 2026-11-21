// paperclip/src/qt_studio/settings_panel.cpp
// Implementation of the independent Qt Widgets settings panels. See the header
// for the safety and integration contract.
#include "settings_panel.h"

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
#include <QMessageBox>
#include <QPushButton>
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

QString providerKindBadge(const std::string& kind) {
    if (kind == "vision") return QStringLiteral("视觉");
    if (kind == "both") return QStringLiteral("多模态");
    return QStringLiteral("文本");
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
// ---------------------------------------------------------------------------
struct TierDef {
    const char* id;
    const char* label;
    const char* purpose;
    bool vision;
};

const TierDef kRouteTiers[] = {
    {"planner", "规划决策", "拆任务 / 选工具", false},
    {"chat", "对话", "快速反应", false},
    {"coding", "代码与命令", "写代码 / 执行命令", false},
    {"vision", "看图识别", "截图 / 验证码", true},
    {"recon", "侦察", "信息收集", false},
    {"fighter", "执行动作", "点击 / 输入", false},
    {"synth", "总结", "整理输出", false},
};
const int kRouteTierCount = static_cast<int>(sizeof(kRouteTiers) / sizeof(kRouteTiers[0]));

struct NamedValue {
    const char* id;
    const char* label;
};

const NamedValue kWebProviders[] = {
    {"auto", "自动（先 Bing RSS，再匿名 DuckDuckGo）"},
    {"bing", "Bing RSS（无需 Key）"},
    {"ddg", "匿名 DuckDuckGo（无需 Key）"},
    {"tavily", "Tavily"},
    {"brave", "Brave Search"},
    {"serpapi", "SerpAPI"},
};

const NamedValue kLocalVisionTiers[] = {
    {"builtin", "内置（OCR / 模板）"},
    {"tiny", "Tiny 视觉模型"},
    {"balanced", "均衡视觉模型"},
    {"vl3b", "3B 视觉模型"},
    {"vl7b", "7B 视觉模型"},
    {"custom", "自定义模型路径"},
};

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
        titleRow->addWidget(makeTitle(QStringLiteral("API 与模型"), self));
        titleRow->addStretch(1);
        auto* refreshButton = new QPushButton(QStringLiteral("刷新"), self);
        auto* saveButton = new QPushButton(QStringLiteral("保存全部修改"), self);
        titleRow->addWidget(refreshButton);
        titleRow->addWidget(saveButton);
        root->addLayout(titleRow);
        root->addWidget(makeMuted(
            QStringLiteral("管理供应商的 Base URL、API Key 与模型列表，供分级路由选择。"
                           "本面板不发起任何真实 API 请求；连通性请用 paperclip.exe --models 检查。"
                           "已保存的 Key 不会显示，留空表示保持原值。"),
            self));

        auto* addBox = new QGroupBox(QStringLiteral("添加供应商 / 预设"), self);
        auto* addLayout = new QVBoxLayout(addBox);
        auto* addRow = new QHBoxLayout();
        addRow->addWidget(new QLabel(QStringLiteral("内置预设"), addBox));
        presetCombo_ = new QComboBox(addBox);
        presetCombo_->setMinimumWidth(230);
        addRow->addWidget(presetCombo_);
        presetAddButton_ = new QPushButton(QStringLiteral("添加预设"), addBox);
        addRow->addWidget(presetAddButton_);
        addRow->addSpacing(10);
        addRow->addWidget(new QLabel(QStringLiteral("本地模型"), addBox));
        localCombo_ = new QComboBox(addBox);
        localCombo_->setMinimumWidth(230);
        addRow->addWidget(localCombo_);
        localAddButton_ = new QPushButton(QStringLiteral("添加本地模型"), addBox);
        addRow->addWidget(localAddButton_);
        addRow->addStretch(1);
        auto* customButton = new QPushButton(QStringLiteral("自定义 API…"), addBox);
        addRow->addWidget(customButton);
        addLayout->addLayout(addRow);

        // Legacy Studio's "known API" menu lists the common presets explicitly.
        // They are all editable after being added; clicking an existing one only
        // scrolls to its card and never rewrites the stored base URL/key/models.
        auto* quickRow = new QHBoxLayout();
        quickRow->addWidget(new QLabel(QStringLiteral("常用预设"), addBox));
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
            else if (idText == "zhipu") label = QStringLiteral("智谱 GLM");
            else if (idText == "paperclip-local") label = QStringLiteral("本地文本");
            else if (idText == "paperclip-local-vl") label = QStringLiteral("本地视觉");
            else label = tmpl->label.empty() ? qs(id) : qs(tmpl->label);
            auto* quick = new QPushButton(label, addBox);
            quick->setToolTip(QStringLiteral("添加 %1 预设；已存在时只定位到可编辑卡片，不覆盖现有配置。")
                                  .arg(label));
            QObject::connect(quick, &QPushButton::clicked, self, [this, id] { quickPreset(id); });
            quickPresetButtons_.push_back({id, quick});
            quickRow->addWidget(quick);
        }
        quickRow->addStretch(1);
        addLayout->addLayout(quickRow);
        addLayout->addWidget(makeMuted(
            QStringLiteral("预设只填充 Base URL 与候选模型：添加后可直接编辑，Key 需自行填写；"
                           "已有供应商不会被自动覆盖。"),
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
            ctx.notify(QStringLiteral("已刷新界面（未重新读取磁盘）。"), false);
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
                lastError_ = QStringLiteral("供应商「%1」的 Base URL 不能为空。").arg(shortProviderId(row.id));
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
            ctx.notify(QStringLiteral("保存失败：") + lastError_, true);
            return false;
        }
        lastError_.clear();
        ctx.notify(QStringLiteral("供应商设置已保存。"), false);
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
        card->setStyleSheet(QStringLiteral(
            "#pcProviderCard { border: 1px solid #d7dbe2; border-radius: 6px; background: #ffffff; }"));
        card->setFrameShape(QFrame::NoFrame);

        auto* outer = new QVBoxLayout(card);
        outer->setContentsMargins(12, 10, 12, 10);
        outer->setSpacing(6);

        Row row;
        row.id = provider.id;
        row.card = card;

        auto* titleRow = new QHBoxLayout();
        auto* nameLabel = new QLabel(providerDisplayName(provider), card);
        QFont nameFont = nameLabel->font();
        nameFont.setBold(true);
        nameLabel->setFont(nameFont);
        titleRow->addWidget(nameLabel);
        if (!provider.source.empty()) {
            auto* sourceLabel = new QLabel(QStringLiteral("来自 %1").arg(qs(provider.source)), card);
            sourceLabel->setStyleSheet(QStringLiteral("color:#6b7280;"));
            titleRow->addWidget(sourceLabel);
        }
        titleRow->addStretch(1);
        row.status = new QLabel(card);
        titleRow->addWidget(row.status);
        row.enabled = new QCheckBox(QStringLiteral("启用"), card);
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
        row.label->setPlaceholderText(QStringLiteral("显示名称（留空使用 ID）"));
        addField(QStringLiteral("显示名"), row.label);

        row.base = new QLineEdit(qs(provider.baseUrl), card);
        row.base->setPlaceholderText(QStringLiteral("https://api.example.com/v1"));
        addField(QStringLiteral("Base URL"), row.base);

        row.models = new QLineEdit(qs(joinModels(provider.models)), card);
        row.models->setPlaceholderText(QStringLiteral("逗号分隔，例如 deepseek-chat,deepseek-reasoner"));
        addField(QStringLiteral("模型列表"), row.models);

        row.kind = new QComboBox(card);
        row.kind->addItem(QStringLiteral("文本 (language)"), QStringLiteral("language"));
        row.kind->addItem(QStringLiteral("视觉 (vision)"), QStringLiteral("vision"));
        row.kind->addItem(QStringLiteral("多模态 (both)"), QStringLiteral("both"));
        const int kindIndex = row.kind->findData(qs(provider.kind));
        if (kindIndex >= 0) {
            row.kind->setCurrentIndex(kindIndex);
        } else {
            row.kind->addItem(qs(provider.kind), qs(provider.kind));
            row.kind->setCurrentIndex(row.kind->count() - 1);
        }
        addField(QStringLiteral("类型"), row.kind);

        auto* keyRow = new QHBoxLayout();
        row.key = new QLineEdit(card);
        row.key->setEchoMode(QLineEdit::Password);
        const bool hasKey = !provider.apiKey.empty();
        row.key->setPlaceholderText(hasKey ? QStringLiteral("已配置，留空保持原值")
                                           : QStringLiteral("未配置 Key（本地模型可留空）"));
        keyRow->addWidget(row.key, 1);
        row.keyState = new QLabel(hasKey ? QStringLiteral("已配置（不显示）")
                                         : QStringLiteral("未配置"), card);
        row.keyState->setStyleSheet(QStringLiteral("color:#6b7280;"));
        keyRow->addWidget(row.keyState);
        row.clearKey = new QCheckBox(QStringLiteral("清除已保存的 Key"), card);
        row.clearKey->setEnabled(hasKey);
        keyRow->addWidget(row.clearKey);
        auto* keyLabel = new QLabel(QStringLiteral("API Key"), card);
        keyLabel->setStyleSheet(QStringLiteral("color:#4b5563;"));
        form->addWidget(keyLabel, gridRow, 0);
        form->addLayout(keyRow, gridRow, 1);
        ++gridRow;
        outer->addLayout(form);

        auto* buttonsRow = new QHBoxLayout();
        auto* saveRowButton = new QPushButton(QStringLiteral("保存此行"), card);
        buttonsRow->addWidget(saveRowButton);
        auto* consoleButton = new QPushButton(QStringLiteral("前往控制台"), card);
        consoleButton->setVisible(!provider.consoleUrl.empty());
        buttonsRow->addWidget(consoleButton);
        buttonsRow->addStretch(1);
        auto* deleteButton = new QPushButton(QStringLiteral("删除"), card);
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
            text = QStringLiteral("已停用");
            color = QStringLiteral("#6b7280");
        } else if (!provider) {
            text = QStringLiteral("不存在");
            color = QStringLiteral("#b42318");
        } else if (provider->local) {
            text = QStringLiteral("本地");
            color = QStringLiteral("#1a7f37");
        } else if (!provider->apiKey.empty()) {
            text = QStringLiteral("已配置 Key");
            color = QStringLiteral("#1a7f37");
        } else {
            text = QStringLiteral("未配置 Key");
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
                exists ? QStringLiteral("「%1」已存在：点击定位到可编辑卡片，不会覆盖现有配置。")
                             .arg(qs(entry.first))
                       : QStringLiteral("添加内置预设「%1」；添加后可编辑 Base URL / Key / 模型。")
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
            ctx.notify(QStringLiteral("供应商「%1」已存在。").arg(qs(id)), true);
            return;
        }
        add(id);
        if (!ctx.save()) {
            lastError_ = qs(ctx.lastError());
            ctx.notify(QStringLiteral("保存失败：") + lastError_, true);
        } else {
            lastError_.clear();
            ctx.notify(QStringLiteral("已添加供应商「%1」。").arg(qs(id)), false);
        }
        reload();
    }

    void quickPreset(const std::string& id) {
        if (const Provider* existing = ctx.config().provider(id)) {
            // Never rewrite an existing provider from a preset. Scroll to its
            // editable card instead so the user can change fields explicitly.
            for (const Row& row : rows_) {
                if (row.id == id && row.card) {
                    scroll_->ensureWidgetVisible(row.card);
                    break;
                }
            }
            const QString name = existing->label.empty() ? qs(id) : qs(existing->label);
            ctx.notify(QStringLiteral("预设「%1」已存在，已定位到下方可编辑卡片（未覆盖现有配置）。")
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
            ctx.notify(QStringLiteral("保存失败：") + lastError_, true);
            return;
        }
        lastError_.clear();
        const QString name = preset.label.empty() ? qs(id) : qs(preset.label);
        ctx.notify(QStringLiteral("已添加预设「%1」，请填写 API Key 后保存此行。").arg(name), false);
        reload();
        for (const Row& row : rows_) {
            if (row.id == id && row.card) {
                scroll_->ensureWidgetVisible(row.card);
                break;
            }
        }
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
        dialog.setWindowTitle(QStringLiteral("自定义 API 供应商"));
        dialog.setMinimumWidth(520);
        auto* form = new QFormLayout(&dialog);

        auto* idEdit = new QLineEdit(qs(nextCustomId()), &dialog);
        idEdit->setPlaceholderText(QStringLiteral("小写字母、数字、- 或 _"));
        auto* labelEdit = new QLineEdit(&dialog);
        labelEdit->setPlaceholderText(QStringLiteral("显示名称，例如 My API"));
        auto* baseEdit = new QLineEdit(&dialog);
        baseEdit->setPlaceholderText(QStringLiteral("https://api.example.com/v1"));
        auto* modelsEdit = new QLineEdit(&dialog);
        modelsEdit->setPlaceholderText(QStringLiteral("gpt-4o-mini, ..."));
        auto* keyEdit = new QLineEdit(&dialog);
        keyEdit->setEchoMode(QLineEdit::Password);
        keyEdit->setPlaceholderText(QStringLiteral("可留空"));
        auto* kindCombo = new QComboBox(&dialog);
        kindCombo->addItem(QStringLiteral("文本 (language)"), QStringLiteral("language"));
        kindCombo->addItem(QStringLiteral("视觉 (vision)"), QStringLiteral("vision"));
        kindCombo->addItem(QStringLiteral("多模态 (both)"), QStringLiteral("both"));

        form->addRow(QStringLiteral("供应商 ID"), idEdit);
        form->addRow(QStringLiteral("显示名"), labelEdit);
        form->addRow(QStringLiteral("Base URL"), baseEdit);
        form->addRow(QStringLiteral("模型列表"), modelsEdit);
        form->addRow(QStringLiteral("API Key"), keyEdit);
        form->addRow(QStringLiteral("类型"), kindCombo);
        auto* buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dialog);
        form->addRow(buttons);
        QObject::connect(buttons, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
        QObject::connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);

        while (dialog.exec() == QDialog::Accepted) {
            const std::string base = normalizeBaseUrl(ss(baseEdit->text()));
            if (base.empty()) {
                QMessageBox::warning(&dialog, QStringLiteral("缺少 Base URL"),
                                     QStringLiteral("请填写供应商的 OpenAI 兼容 Base URL。"));
                continue;
            }
            const std::string id = sanitizeProviderId(ss(idEdit->text()));
            if (ctx.config().provider(id)) {
                QMessageBox::warning(&dialog, QStringLiteral("ID 已存在"),
                                     QStringLiteral("供应商 ID「%1」已存在，请换一个。").arg(qs(id)));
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
                ctx.notify(QStringLiteral("保存失败：") + lastError_, true);
            } else {
                lastError_.clear();
                ctx.notify(QStringLiteral("已添加供应商「%1」。").arg(qs(id)), false);
            }
            reload();
            return;
        }
    }

    void removeProvider(const std::string& id) {
        const Provider* provider = ctx.config().provider(id);
        if (!provider) {
            ctx.notify(QStringLiteral("供应商不存在。"), true);
            return;
        }
        const QString name = provider->label.empty() ? qs(id) : qs(provider->label);
        const auto answer = QMessageBox::question(
            self, QStringLiteral("删除供应商"),
            QStringLiteral("确定删除「%1」？绑定到它的分级路由会被清空。").arg(name),
            QMessageBox::Yes | QMessageBox::No, QMessageBox::No);
        if (answer != QMessageBox::Yes) return;
        if (!apply()) return;
        ctx.config().removeProvider(id);
        if (!ctx.save()) {
            lastError_ = qs(ctx.lastError());
            ctx.notify(QStringLiteral("保存失败：") + lastError_, true);
        } else {
            lastError_.clear();
            ctx.notify(QStringLiteral("已删除供应商「%1」。").arg(name), false);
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
        titleRow->addWidget(makeTitle(QStringLiteral("分级路由"), self));
        titleRow->addStretch(1);
        auto* autoButton = new QPushButton(QStringLiteral("自动分配（按已配置 Key）"), self);
        auto* reloadButton = new QPushButton(QStringLiteral("重新加载"), self);
        auto* saveButton = new QPushButton(QStringLiteral("保存路由"), self);
        titleRow->addWidget(autoButton);
        titleRow->addWidget(reloadButton);
        titleRow->addWidget(saveButton);
        root->addLayout(titleRow);
        root->addWidget(makeMuted(
            QStringLiteral("显式绑定优先；未绑定时由任务策略/旧版路由自动选择（只使用已配置 Key 或本地 Provider）。"
                           "修改供应商或模型后立即写入 Public/config.json。"),
            self));

        warning_ = new QLabel(self);
        warning_->setWordWrap(true);
        warning_->setStyleSheet(QStringLiteral("color:#b45309;font-weight:600;"));
        warning_->setVisible(false);
        root->addWidget(warning_);

        table_ = new QTableWidget(self);
        table_->setColumnCount(4);
        table_->setHorizontalHeaderLabels({QStringLiteral("路由"), QStringLiteral("供应商"),
                                           QStringLiteral("模型"), QStringLiteral("生效")});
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
            ctx.notify(QStringLiteral("已重新加载路由。"), false);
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
                QStringLiteral("%1  ·  %2").arg(qs(def.label), qs(def.purpose)));
            label->setToolTip(qs(def.id));
            label->setFlags(Qt::ItemIsEnabled | Qt::ItemIsSelectable);
            table_->setItem(i, 0, label);

            TierBinding binding;
            if (const auto found = ctx.config().tiers().find(def.id); found != ctx.config().tiers().end())
                binding = found->second;

            row.provider = new QComboBox(table_);
            row.provider->addItem(QStringLiteral("（未绑定）"), QString());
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
                                         : QStringLiteral("%1（未配置）").arg(qs(binding.providerId));
                row.provider->addItem(text, qs(binding.providerId));
            }
            const int providerIndex = row.provider->findData(qs(binding.providerId));
            row.provider->setCurrentIndex(providerIndex >= 0 ? providerIndex : 0);
            table_->setCellWidget(i, 1, row.provider);

            row.model = new QComboBox(table_);
            table_->setCellWidget(i, 2, row.model);
            populateModel(row, binding.providerId, binding.model);

            row.effective = new QTableWidgetItem(QStringLiteral("未配置"));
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
            ctx.notify(QStringLiteral("保存路由失败：") + lastError_, true);
            return false;
        }
        lastError_.clear();
        ctx.notify(QStringLiteral("路由设置已保存。"), false);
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
            row.model->addItem(QStringLiteral("（未绑定）"), QString());
            row.model->setEnabled(false);
            return;
        }
        const std::vector<std::string> candidates = ctx.config().modelCandidates(providerId);
        if (candidates.empty()) {
            row.model->addItem(QStringLiteral("（无可用模型）"), QString());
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
            row.effective->setText(QStringLiteral("未配置"));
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
        warning_->setText(QStringLiteral(
            "视觉模型未配置：请在下方把 vision 绑定到视觉 Provider，或先在「API 与模型」配置一个带 Key 的视觉供应商。"));
    }

    void persistTierChange() {
        if (!ctx.save()) {
            lastError_ = qs(ctx.lastError());
            ctx.notify(QStringLiteral("保存路由失败：") + lastError_, true);
            return;
        }
        lastError_.clear();
        ctx.notify(QStringLiteral("路由已更新并保存。"), false);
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
            ctx.notify(QStringLiteral("没有已配置 Key 或本地 Provider，无法自动分配。"), true);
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
            ctx.notify(QStringLiteral("已配置的 Provider 没有可用模型，无法自动分配。"), true);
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
            ctx.notify(QStringLiteral("保存路由失败：") + lastError_, true);
            return;
        }
        lastError_.clear();
        reload();
        if (visionProvider.empty())
            ctx.notify(QStringLiteral("已按已配置 Key 自动分配文本路由；没有可用的视觉 Provider。"), true);
        else
            ctx.notify(QStringLiteral("已按已配置 Key 自动分配路由。"), false);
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
        titleRow->addWidget(makeTitle(QStringLiteral("基础设置"), self));
        titleRow->addStretch(1);
        auto* refreshButton = new QPushButton(QStringLiteral("刷新"), self);
        auto* saveButton = new QPushButton(QStringLiteral("保存基础设置"), self);
        titleRow->addWidget(refreshButton);
        titleRow->addWidget(saveButton);
        root->addLayout(titleRow);
        root->addWidget(makeMuted(
            QStringLiteral("外观、权限、联网搜索与本地视觉设置；保存写入同一份 Public/config.json，"
                           "旧版 Studio 可继续读取。"),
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
        auto* appearance = new QGroupBox(QStringLiteral("外观"), host);
        auto* appearanceForm = new QFormLayout(appearance);
        theme_ = new QComboBox(appearance);
        theme_->addItem(QStringLiteral("浅色"), QStringLiteral("light"));
        theme_->addItem(QStringLiteral("深色"), QStringLiteral("dark"));
        theme_->addItem(QStringLiteral("跟随系统"), QStringLiteral("system"));
        appearanceForm->addRow(QStringLiteral("主题"), theme_);
        language_ = new QComboBox(appearance);
        language_->addItem(QStringLiteral("中文"), QStringLiteral("zh"));
        language_->addItem(QStringLiteral("English（占位）"), QStringLiteral("en"));
        appearanceForm->addRow(QStringLiteral("界面语言"), language_);
        style_ = new QComboBox(appearance);
        style_->addItem(QStringLiteral("标准"), QStringLiteral("0"));
        style_->addItem(QStringLiteral("紧凑"), QStringLiteral("1"));
        appearanceForm->addRow(QStringLiteral("窗口风格"), style_);
        liveVision_ = new QCheckBox(QStringLiteral("UI 识别预览（实时画面）"), appearance);
        appearanceForm->addRow(QString(), liveVision_);
        animations_ = new QCheckBox(QStringLiteral("启用界面动画"), appearance);
        appearanceForm->addRow(QString(), animations_);
        appearanceForm->addRow(makeMuted(
            QStringLiteral("主题 / 语言 / 风格 / 动画修改后立即应用到宿主窗口并写入配置（与旧版 Studio 一致）；"
                           "“UI 识别预览”只切换当前运行状态，不写入配置文件。"),
            appearance));
        page->addWidget(appearance);

        // --- Browser automation --------------------------------------------
        auto* browserBox = new QGroupBox(QStringLiteral("浏览器自动化"), host);
        auto* browserLayout = new QVBoxLayout(browserBox);
        browserEnabled_ = new QCheckBox(QStringLiteral("启用独立浏览器（browser_* 工具）"), browserBox);
        browserLayout->addWidget(browserEnabled_);
        browserLayout->addWidget(makeMuted(
            QStringLiteral("开启后 Agent 使用独立的无头 Edge/Chrome 执行网页任务，不占用你的日常浏览器；"
                           "关闭时浏览器工具会拒绝执行。"),
            browserBox));
        page->addWidget(browserBox);

        // --- Permissions ----------------------------------------------------
        auto* permissionsBox = new QGroupBox(QStringLiteral("安全与权限"), host);
        auto* permissionsGrid = new QGridLayout(permissionsBox);
        dryRun_ = new QCheckBox(QStringLiteral("试运行 dry-run（只规划，不执行真实操作）"), permissionsBox);
        autoVerify_ = new QCheckBox(QStringLiteral("自动验证每次界面操作"), permissionsBox);
        allowUi_ = new QCheckBox(QStringLiteral("允许界面操作 (allow_ui)"), permissionsBox);
        allowShell_ = new QCheckBox(QStringLiteral("允许执行命令 (allow_shell)"), permissionsBox);
        allowFileWrite_ = new QCheckBox(QStringLiteral("允许写入文件 (allow_file_write)"), permissionsBox);
        approvalUi_ = new QCheckBox(QStringLiteral("界面操作前需要批准"), permissionsBox);
        approvalShell_ = new QCheckBox(QStringLiteral("执行命令前需要批准"), permissionsBox);
        permissionsGrid->addWidget(dryRun_, 0, 0);
        permissionsGrid->addWidget(autoVerify_, 0, 1);
        permissionsGrid->addWidget(allowUi_, 1, 0);
        permissionsGrid->addWidget(allowShell_, 1, 1);
        permissionsGrid->addWidget(allowFileWrite_, 2, 0);
        permissionsGrid->addWidget(approvalUi_, 2, 1);
        permissionsGrid->addWidget(approvalShell_, 3, 0);
        auto* denyLabel = new QLabel(QStringLiteral("拒绝的工具（逗号分隔）"), permissionsBox);
        denyLabel->setStyleSheet(QStringLiteral("color:#4b5563;"));
        denyTools_ = new QLineEdit(permissionsBox);
        denyTools_->setPlaceholderText(QStringLiteral("例如 run, click"));
        permissionsGrid->addWidget(denyLabel, 4, 0);
        permissionsGrid->addWidget(denyTools_, 4, 1);
        auto* permissionsNote = makeMuted(
            QStringLiteral("保存为 permissions 块（旧版 Studio 读取同一份配置）；参数值立即对下一次任务生效。"),
            permissionsBox);
        permissionsGrid->addWidget(permissionsNote, 5, 0, 1, 2);
        page->addWidget(permissionsBox);

        // --- Web search -----------------------------------------------------
        auto* webBox = new QGroupBox(QStringLiteral("联网搜索"), host);
        auto* webForm = new QFormLayout(webBox);
        webProvider_ = new QComboBox(webBox);
        for (const NamedValue& provider : kWebProviders)
            webProvider_->addItem(qs(provider.label), qs(provider.id));
        webForm->addRow(QStringLiteral("搜索供应商"), webProvider_);

        auto* webKeyRow = new QHBoxLayout();
        webKey_ = new QLineEdit(webBox);
        webKey_->setEchoMode(QLineEdit::Password);
        webKeyRow->addWidget(webKey_, 1);
        webClearKey_ = new QCheckBox(QStringLiteral("清除已保存的 Key"), webBox);
        webKeyRow->addWidget(webClearKey_);
        webKeyState_ = new QLabel(webBox);
        webKeyState_->setStyleSheet(QStringLiteral("color:#6b7280;"));
        webKeyRow->addWidget(webKeyState_);
        webForm->addRow(QStringLiteral("API Key"), webKeyRow);

        webMaxResults_ = new QSpinBox(webBox);
        webMaxResults_->setRange(1, 10);
        webMaxResults_->setSuffix(QStringLiteral(" 条"));
        webForm->addRow(QStringLiteral("最多结果"), webMaxResults_);
        webEnabled_ = new QCheckBox(QStringLiteral("启用联网搜索"), webBox);
        webForm->addRow(QString(), webEnabled_);
        webDdgFallback_ = new QCheckBox(QStringLiteral("Bing RSS 失败后回退 DuckDuckGo"), webBox);
        webForm->addRow(QString(), webDdgFallback_);
        webForm->addRow(makeMuted(
            QStringLiteral("Tavily / Brave / SerpAPI 需要 Key；Bing RSS 与 DuckDuckGo 无需 Key，"
                           "但可能被限速。本面板不发起真实请求，测试请用 paperclip.exe --web-search。"),
            webBox));
        page->addWidget(webBox);

        // --- Local vision ---------------------------------------------------
        auto* visionBox = new QGroupBox(QStringLiteral("本地视觉模型"), host);
        auto* visionForm = new QFormLayout(visionBox);
        localVisionTier_ = new QComboBox(visionBox);
        for (const NamedValue& tier : kLocalVisionTiers)
            localVisionTier_->addItem(qs(tier.label), qs(tier.id));
        visionForm->addRow(QStringLiteral("预设"), localVisionTier_);
        localVisionPath_ = new QLineEdit(visionBox);
        localVisionPath_->setPlaceholderText(QStringLiteral("选择“自定义模型路径”时填写 GGUF / llama-server 路径"));
        visionForm->addRow(QStringLiteral("自定义路径"), localVisionPath_);
        visionForm->addRow(makeMuted(
            QStringLiteral("仅“自定义模型路径”会保存路径；其他预设使用内置的本地视觉配置。"), visionBox));
        page->addWidget(visionBox);

        page->addStretch(1);

        QObject::connect(refreshButton, &QPushButton::clicked, self, [this] {
            reload();
            ctx.notify(QStringLiteral("已刷新基础设置。"), false);
        });
        QObject::connect(saveButton, &QPushButton::clicked, self, [this] { save(); });

        // Legacy Studio applies and persists appearance/browser changes
        // immediately; keep that workflow instead of requiring "保存基础设置".
        const auto onAppearanceChanged = [this] { persistAppearance(); };
        QObject::connect(theme_, QOverload<int>::of(&QComboBox::currentIndexChanged), self,
                         [onAppearanceChanged](int) { onAppearanceChanged(); });
        QObject::connect(language_, QOverload<int>::of(&QComboBox::currentIndexChanged), self,
                         [onAppearanceChanged](int) { onAppearanceChanged(); });
        QObject::connect(style_, QOverload<int>::of(&QComboBox::currentIndexChanged), self,
                         [onAppearanceChanged](int) { onAppearanceChanged(); });
        QObject::connect(animations_, &QCheckBox::toggled, self,
                         [onAppearanceChanged](bool) { onAppearanceChanged(); });
        QObject::connect(liveVision_, &QCheckBox::toggled, self, [this](bool enabled) {
            if (updating_) return;
            if (liveVisionCb_) liveVisionCb_(enabled);
            ctx.notify(enabled ? QStringLiteral("已开启 UI 识别预览（仅本次运行）。")
                               : QStringLiteral("已关闭 UI 识别预览（仅本次运行）。"),
                       false);
        });
        QObject::connect(browserEnabled_, &QCheckBox::toggled, self, [this](bool) {
            if (updating_) return;
            applyBrowserFields();
            persistOptions(QStringLiteral("浏览器自动化设置已保存。"));
        });
    }

    void reload() {
        updating_ = true;
        const Config& config = ctx.config();
        setComboByData(theme_, qs(config.optStr("studio_theme", "system")));
        setComboByData(language_, qs(config.optStr("ui_language", "zh")));
        setComboByData(style_, qs(config.optStr("ui_compact", "0")));
        animations_->setChecked(config.optBool("ui_animations", true));
        browserEnabled_->setChecked(config.browserEnabled());
        dryRun_->setChecked(config.agent().dryRun);
        autoVerify_->setChecked(config.agent().autoVerify);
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
        webKey_->setPlaceholderText(hasWebKey ? QStringLiteral("已配置，留空保持原值")
                                              : QStringLiteral("需要 Key 的供应商请填写"));
        webClearKey_->setEnabled(hasWebKey);
        webKeyState_->setText(hasWebKey ? QStringLiteral("已配置（不显示）") : QStringLiteral("未配置"));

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
            ctx.notify(QStringLiteral("保存基础设置失败：") + lastError_, true);
            return false;
        }
        lastError_.clear();
        ctx.notify(QStringLiteral("基础设置已保存。"), false);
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
            ctx.notify(QStringLiteral("保存失败：") + lastError_, true);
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
        persistOptions(QStringLiteral("外观设置已保存。"));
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
        titleRow->addWidget(makeTitle(QStringLiteral("设置"), self));
        titleRow->addStretch(1);
        auto* reloadButton = new QPushButton(QStringLiteral("重新加载文件"), self);
        auto* saveButton = new QPushButton(QStringLiteral("保存全部"), self);
        titleRow->addWidget(reloadButton);
        titleRow->addWidget(saveButton);
        root->addLayout(titleRow);

        tabs = new QTabWidget(self);
        provider = new ProviderSettingsPanel(ctx, tabs);
        tier = new TierRoutingPanel(ctx, tabs);
        basic = new BasicSettingsPanel(ctx, tabs);
        tabs->addTab(provider, QStringLiteral("API 与模型"));
        tabs->addTab(tier, QStringLiteral("分级路由"));
        tabs->addTab(basic, QStringLiteral("基础设置"));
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
            showStatus(QStringLiteral("加载失败：") + lastError, true);
            return false;
        }
        lastError.clear();
        if (loaded) {
            showStatus(QStringLiteral("已重新加载 ") + qs(ctx.configPath()), false);
        } else {
            showStatus(QStringLiteral("未找到配置文件；首次保存会创建 ") + qs(ctx.configPath()), false);
        }
        return loaded;
    }

    bool saveAllPanels() {
        if (!provider->apply()) {
            lastError = provider->lastError();
            showStatus(lastError.isEmpty() ? QStringLiteral("供应商设置校验失败。") : lastError, true);
            return false;
        }
        tier->apply();
        basic->apply();
        if (!ctx.save()) {
            lastError = qs(ctx.lastError());
            showStatus(QStringLiteral("保存失败：") + lastError, true);
            return false;
        }
        lastError.clear();
        provider->reload();
        tier->reload();
        basic->reload();
        showStatus(QStringLiteral("全部设置已保存到 ") + qs(ctx.configPath()), false);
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
        impl_->showStatus(QStringLiteral("加载配置失败：") + impl_->lastError, true);
    } else if (loaded) {
        impl_->showStatus(QStringLiteral("已加载 ") + qs(impl_->ctx.configPath()), false);
    } else {
        impl_->showStatus(QStringLiteral("未找到配置文件；首次保存会创建 ") + qs(impl_->ctx.configPath()),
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
bool SettingsPanel::liveVisionEnabled() const { return impl_->basic->liveVisionEnabled(); }
void SettingsPanel::setLiveVisionEnabled(bool enabled) { impl_->basic->setLiveVisionEnabled(enabled); }
void SettingsPanel::setStatusCallback(SettingsContext::StatusCallback callback) {
    impl_->external = std::move(callback);
}

}  // namespace pc
