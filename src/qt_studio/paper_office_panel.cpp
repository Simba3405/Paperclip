#include "paper_office_panel.h"

#include "i18n.h"

#include "paperclip/agent/settings.h"

#include <QCheckBox>
#include <QComboBox>
#include <QDialog>
#include <QDialogButtonBox>
#include <QElapsedTimer>
#include <QFrame>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QScrollArea>
#include <QSignalBlocker>
#include <QSizePolicy>
#include <QTabWidget>
#include <QThread>
#include <QTimer>
#include <QUrl>
#include <QVBoxLayout>

#include <algorithm>
#include <functional>
#include <utility>

namespace i18n = pc::qtstudio;

namespace pc::qtstudio {
namespace {

constexpr std::array<const char*, 4> ToolNames{"ls", "read", "grep", "stat"};

QLabel* label(const QString& text) {
    auto* result = new QLabel(text);
    result->setTextFormat(Qt::PlainText);
    result->setWordWrap(true);
    return result;
}

void addField(QVBoxLayout* layout, const QString& title, QWidget* field) {
    auto* caption = label(title);
    caption->setBuddy(field);
    field->setAccessibleName(title);
    layout->addWidget(caption);
    layout->addWidget(field);
}

QComboBox* comboBox() {
    auto* combo = new QComboBox;
    combo->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
    combo->setMinimumContentsLength(8);
    return combo;
}

class OfficeDialog final : public QDialog {
public:
    OfficeDialog(QWidget* parent, const QString& title) : QDialog(parent) {
        setWindowTitle(title);
    }

    QLineEdit* line(const QString& title) {
        auto* field = new QLineEdit;
        addField(layout_, title, field);
        return field;
    }

    QPlainTextEdit* text(const QString& title) {
        auto* field = new QPlainTextEdit;
        field->setMinimumHeight(90);
        field->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Expanding);
        addField(layout_, title, field);
        return field;
    }

    QComboBox* choices(const QString& title) {
        auto* field = comboBox();
        addField(layout_, title, field);
        return field;
    }

    QListWidget* modelMaterials(const std::vector<PaperMaterial>& materials) {
        auto* list = new QListWidget;
        list->setObjectName(QStringLiteral("paperHandoffMaterials"));
        list->setSelectionMode(QAbstractItemView::NoSelection);
        list->setMaximumHeight(100);
        for (const auto& material : materials) {
            auto* item = new QListWidgetItem(QString::fromStdString(material.id), list);
            item->setData(Qt::UserRole, QString::fromStdString(material.text));
            item->setCheckState(Qt::Unchecked);
        }
        addField(layout_, i18n::tr("发送给模型的本部门资料（可选）", "Department material sent with the request (optional)"), list);
        if (materials.empty()) list->setEnabled(false);
        return list;
    }

    QPushButton* modelAction(const QString& action, const QString& disclosure) {
        layout_->addWidget(label(disclosure));
        auto* button = new QPushButton(action);
        button->setObjectName(QStringLiteral("paperHandoffSend"));
        button->setAutoDefault(false);
        layout_->addWidget(button);
        modelStatus_ = label({});
        modelStatus_->setObjectName(QStringLiteral("paperHandoffStatus"));
        layout_->addWidget(modelStatus_);
        return button;
    }

    void modelStatus(const QString& text) { modelStatus_->setText(text); }
    void setModelPending(bool pending) { commit_->setEnabled(!pending); }

    bool run(const QString& action, const std::function<QString()>& apply) {
        auto* error = label({});
        error->hide();
        layout_->addWidget(error);
        auto* buttons = new QDialogButtonBox(QDialogButtonBox::Cancel);
        commit_ = buttons->addButton(action, QDialogButtonBox::AcceptRole);
        commit_->setObjectName(QStringLiteral("paperOfficeCommit"));
        commit_->setDefault(true);
        buttons->button(QDialogButtonBox::Cancel)->setText(i18n::tr("取消", "Cancel"));
        layout_->addWidget(buttons);
        connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
        connect(buttons, &QDialogButtonBox::accepted, this, [this, apply, error] {
            const QString message = apply();
            if (message.isEmpty()) {
                accept();
            } else {
                error->setText(message);
                error->show();
            }
        });
        resize(modelStatus_ ? 480 : 320, sizeHint().height());
        return exec() == QDialog::Accepted;
    }

private:
    QVBoxLayout* layout_ = new QVBoxLayout(this);
    QLabel* modelStatus_ = nullptr;
    QPushButton* commit_ = nullptr;
};

std::vector<std::string> checkedMaterials(const QListWidget* list) {
    std::vector<std::string> materials;
    for (int row = 0; row < list->count(); ++row) {
        const auto* item = list->item(row);
        if (item->checkState() == Qt::Checked)
            materials.push_back(item->data(Qt::UserRole).toString().toStdString());
    }
    return materials;
}

// The request and result are the only objects touched off the GUI thread. The
// parentless worker finishes even if the dialog is canceled or the panel closes.
template<class Work, class Present>
void runHandoff(OfficeDialog& dialog, const std::shared_ptr<bool>& busy, QPushButton* send,
                std::initializer_list<QWidget*> controls, Work work, Present present) {
    if (*busy) {
        dialog.modelStatus(i18n::tr("上一项模型请求尚未结束，请稍后重试。", "The previous model request is still running. Try again shortly."));
        return;
    }
    using Result = decltype(work());
    auto result = std::make_shared<Result>();
    std::vector<std::pair<QWidget*, bool>> enabled;
    for (auto* control : controls) {
        enabled.emplace_back(control, control->isEnabled());
    }
    auto* worker = QThread::create([result, work = std::move(work)] {
        try {
            *result = work();
        } catch (...) {
            result->error = "Text model request failed.";
        }
    });
    QObject::connect(worker, &QThread::finished, worker, [busy, worker] {
        *busy = false;
        worker->deleteLater();
    }, Qt::QueuedConnection);
    QObject::connect(worker, &QThread::finished, &dialog,
        [&dialog, result, send, enabled = std::move(enabled), present = std::move(present)] {
            for (const auto& [control, wasEnabled] : enabled) control->setEnabled(wasEnabled);
            send->setEnabled(true);
            dialog.setModelPending(false);
            if (!result->ok()) {
                dialog.modelStatus(i18n::tr("模型请求失败：%1", "Model request failed: %1").arg(QString::fromStdString(result->error)));
                return;
            }
            present(*result);
        }, Qt::QueuedConnection);
    *busy = true;
    send->setEnabled(false);
    dialog.setModelPending(true);
    dialog.modelStatus(i18n::tr("正在等待文本模型…", "Waiting for the text model…"));
    for (auto* control : controls) control->setEnabled(false);
    worker->start();
}

QVBoxLayout* addTab(QTabWidget* tabs, const QString& name) {
    auto* scroll = new QScrollArea;
    scroll->setFrameShape(QFrame::NoFrame);
    scroll->setWidgetResizable(true);
    auto* page = new QWidget;
    auto* layout = new QVBoxLayout(page);
    layout->setContentsMargins(6, 6, 6, 6);
    layout->setSpacing(6);
    scroll->setWidget(page);
    tabs->addTab(scroll, name);
    return layout;
}

QListWidget* addList(QVBoxLayout* layout, const QString& name) {
    auto* list = new QListWidget;
    list->setAccessibleName(name);
    list->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Expanding);
    list->setMinimumHeight(64);
    layout->addWidget(list, 1);
    return list;
}

QPlainTextEdit* addDetail(QVBoxLayout* layout, const QString& name, const QString& empty) {
    auto* detail = new QPlainTextEdit;
    detail->setReadOnly(true);
    detail->setAccessibleName(name);
    detail->setPlaceholderText(empty);
    detail->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Expanding);
    detail->setMinimumHeight(72);
    layout->addWidget(detail, 1);
    return detail;
}

QString stateName(PaperSubmissionState state) {
    switch (state) {
        case PaperSubmissionState::Submitted: return i18n::tr("待审核", "Awaiting review");
        case PaperSubmissionState::Reviewed: return i18n::tr("待人工审批", "Awaiting approval");
        case PaperSubmissionState::Approved: return i18n::tr("已批准", "Approved");
        case PaperSubmissionState::Rejected: return i18n::tr("已驳回", "Rejected");
    }
    return {};
}

QString memberName(const PaperMember& member) {
    return (member.role == PaperRole::Lead ? i18n::tr("主管：%1", "Lead: %1")
                                           : i18n::tr("成员：%1", "Member: %1"))
        .arg(QString::fromStdString(member.id));
}

QString departmentName(const PaperDepartment& department) {
    return QStringLiteral("%1 (%2)").arg(QString::fromStdString(department.name),
                                          QString::fromStdString(department.id));
}

QString currentId(const QListWidget* list) {
    const auto* item = list->currentItem();
    return item ? item->data(Qt::UserRole).toString() : QString();
}

void addRecord(QListWidget* list, const QString& text, const std::string& id) {
    auto* item = new QListWidgetItem(text, list);
    item->setData(Qt::UserRole, QString::fromStdString(id));
    item->setToolTip(text.toHtmlEscaped());
}

void selectRecord(QListWidget* list, const QString& id) {
    for (int row = 0; row < list->count(); ++row) {
        if (list->item(row)->data(Qt::UserRole).toString() == id) {
            list->setCurrentRow(row);
            return;
        }
    }
    if (list->count() > 0) list->setCurrentRow(0);
}

}  // namespace

PaperOfficePanel::PaperOfficePanel(QWidget* parent) : QWidget(parent) {
    auto* layout = new QVBoxLayout(this);
    layout->setContentsMargins(8, 8, 8, 8);
    layout->setSpacing(6);
    auto* scope = label(i18n::tr("临时部门工作区", "Temporary department workspace"));
    scope->setObjectName(QStringLiteral("dimText"));
    scope->setToolTip(i18n::tr("数据仅在本次运行中保留；角色由人工指定，不代表账户认证或绑定运行中的 Agent。", "Data lives only for this run. Roles are assigned by hand: they are not account credentials and are not bound to a running agent."));
    layout->addWidget(scope);
    actor_ = comboBox();
    addField(layout, i18n::tr("当前角色", "Current role"), actor_);
    department_ = comboBox();
    addField(layout, i18n::tr("部门", "Department"), department_);
    department_->setPlaceholderText(i18n::tr("暂无部门", "No departments yet"));
    addDepartment_ = new QPushButton(i18n::tr("新建部门…", "New department…"));
    layout->addWidget(addDepartment_);

    auto* tabs = new QTabWidget;
    tabs->setUsesScrollButtons(true);
    tabs->setElideMode(Qt::ElideNone);
    layout->addWidget(tabs, 1);

    auto* roster = addTab(tabs, i18n::tr("成员", "Members"));
    members_ = addList(roster, i18n::tr("部门成员", "Department members"));
    addWorker_ = new QPushButton(i18n::tr("添加成员…", "Add member…"));
    roster->addWidget(addWorker_);

    auto* work = addTab(tabs, i18n::tr("提交", "Submissions"));
    submissions_ = addList(work, i18n::tr("提交记录", "Submission history"));
    submissionDetail_ = addDetail(work, i18n::tr("提交详情", "Submission details"),
                                  i18n::tr("暂无提交", "No submissions yet"));
    submit_ = new QPushButton(i18n::tr("起草或提交工作…", "Draft or submit work…"));
    decide_ = new QPushButton(i18n::tr("审核工作…", "Review work…"));
    work->addWidget(submit_);
    work->addWidget(decide_);

    auto* materials = addTab(tabs, i18n::tr("素材", "Materials"));
    materials_ = addList(materials, i18n::tr("共享素材", "Shared materials"));
    materialDetail_ = addDetail(materials, i18n::tr("素材详情", "Material details"),
                                i18n::tr("暂无共享素材", "No shared materials yet"));
    share_ = new QPushButton(i18n::tr("共享素材…", "Share material…"));
    materials->addWidget(share_);

    auto* tools = addTab(tabs, i18n::tr("工具池", "Tool pool"));
    tools->addWidget(label(i18n::tr("仅登记只读工具，不授予执行权限。", "Read-only tools are registered here only; no execution rights are granted.")));
    for (size_t i = 0; i < tools_.size(); ++i) {
        auto* box = new QCheckBox(QString::fromLatin1(ToolNames[i]));
        tools_[i] = box;
        tools->addWidget(box);
        connect(box, &QCheckBox::clicked, this, [this] {
            saveTools_->setEnabled(true);
            toolStatus_->setText(i18n::tr("工具池尚未保存", "Tool pool has unsaved changes"));
        });
    }
    saveTools_ = new QPushButton(i18n::tr("保存工具池", "Save tool pool"));
    tools->addWidget(saveTools_);
    toolStatus_ = label(QStringLiteral(" "));
    tools->addWidget(toolStatus_);
    tools->addStretch();

    connect(actor_, &QComboBox::currentIndexChanged, this, [this] { refreshDepartments(); });
    connect(department_, &QComboBox::currentIndexChanged, this, &PaperOfficePanel::refreshDepartment);
    connect(submissions_, &QListWidget::currentItemChanged, this, &PaperOfficePanel::refreshSubmission);
    connect(materials_, &QListWidget::currentItemChanged, this, [this] {
        const auto id = currentId(materials_).toStdString();
        materialDetail_->clear();
        if (id.empty()) return;
        for (const auto& material : office_.materials(actorId(), departmentId())) {
            if (material.id != id) continue;
            materialDetail_->setPlainText(i18n::tr("共享者：%1\n\n%2", "Shared by: %1\n\n%2")
                .arg(QString::fromStdString(material.authorId), QString::fromStdString(material.text)));
            break;
        }
    });
    connect(addDepartment_, &QPushButton::clicked, this, &PaperOfficePanel::addDepartment);
    connect(addWorker_, &QPushButton::clicked, this, &PaperOfficePanel::addWorker);
    connect(submit_, &QPushButton::clicked, this, &PaperOfficePanel::submit);
    connect(decide_, &QPushButton::clicked, this, &PaperOfficePanel::decideSubmission);
    connect(share_, &QPushButton::clicked, this, &PaperOfficePanel::shareMaterial);
    connect(saveTools_, &QPushButton::clicked, this, &PaperOfficePanel::saveToolPool);

    refreshActors();
    refreshDepartments();
}

Config PaperOfficePanel::handoffConfig() const {
    if (testHandoffConfig_) return *testHandoffConfig_;
    Config config;
    ConfigStore(config).load();
    return config;
}

std::string PaperOfficePanel::actorId() const {
    return actor_->currentData().toString().toStdString();
}

std::string PaperOfficePanel::departmentId() const {
    return department_->currentData().toString().toStdString();
}

void PaperOfficePanel::refreshActors() {
    const auto previous = actor_->currentData();
    const auto& owner = office_.ownerId();
    const QSignalBlocker blocker(actor_);
    actor_->clear();
    const auto ownerLabel = QString::fromStdString(owner);
    actor_->addItem(i18n::tr("负责人：%1", "Owner: %1").arg(ownerLabel), ownerLabel);
    for (const auto& department : office_.departments(owner)) {
        for (const auto& member : office_.members(owner, department.id)) {
            actor_->addItem(memberName(member), QString::fromStdString(member.id));
        }
    }
    actor_->setCurrentIndex(std::max(0, actor_->findData(previous)));
}

void PaperOfficePanel::refreshDepartments(const QString& preferred) {
    const auto previous = preferred.isEmpty() ? department_->currentData().toString() : preferred;
    const QSignalBlocker blocker(department_);
    department_->clear();
    for (const auto& department : office_.departments(actorId())) {
        department_->addItem(departmentName(department), QString::fromStdString(department.id));
        if (!department.parentId.empty()) {
            department_->setItemData(department_->count() - 1,
                i18n::tr("上级部门：%1", "Parent department: %1").arg(QString::fromStdString(department.parentId)).toHtmlEscaped(),
                Qt::ToolTipRole);
        }
    }
    department_->setCurrentIndex(department_->count() > 0 ? std::max(0, department_->findData(previous)) : -1);
    department_->setEnabled(department_->count() > 0);
    refreshDepartment();
}

void PaperOfficePanel::refreshDepartment() {
    const auto department = departmentId();
    const auto actor = actorId();
    const bool owner = actor == office_.ownerId();
    const bool hasDepartment = !department.empty();
    const auto lastSubmission = currentId(submissions_);
    const auto lastMaterial = currentId(materials_);
    bool isWorker = false;
    isLead_ = false;
    members_->clear();
    for (const auto& member : office_.members(actor, department)) {
        addRecord(members_, memberName(member), member.id);
        if (member.id != actor) continue;
        isLead_ = member.role == PaperRole::Lead;
        isWorker = member.role == PaperRole::Worker;
    }

    {
        const QSignalBlocker blocker(submissions_);
        submissions_->clear();
        for (const auto& submission : office_.submissions(actor, department)) {
            addRecord(submissions_, QStringLiteral("%1: %2").arg(QString::fromStdString(submission.id),
                                                                 stateName(submission.state)), submission.id);
        }
        selectRecord(submissions_, lastSubmission);
    }
    refreshSubmission();

    materialDetail_->clear();
    materials_->clear();
    for (const auto& material : office_.materials(actor, department)) {
        addRecord(materials_, QString::fromStdString(material.id), material.id);
    }
    selectRecord(materials_, lastMaterial);

    const bool canManage = hasDepartment && (owner || isLead_);
    const auto pool = office_.toolPool(actor, department);
    for (size_t i = 0; i < tools_.size(); ++i) {
        tools_[i]->setEnabled(canManage);
        tools_[i]->setChecked(std::find(pool.begin(), pool.end(), ToolNames[i]) != pool.end());
    }
    saveTools_->setEnabled(false);
    toolStatus_->setText(QStringLiteral(" "));
    addDepartment_->setEnabled(owner);
    addWorker_->setEnabled(canManage);
    submit_->setEnabled(isWorker);
    share_->setEnabled(hasDepartment);
}

void PaperOfficePanel::refreshSubmission() {
    const auto id = currentId(submissions_).toStdString();
    const auto actor = actorId();
    const bool owner = actor == office_.ownerId();
    decide_->setText(owner ? i18n::tr("人工审批…", "Approve manually…") : i18n::tr("审核工作…", "Review work…"));
    decide_->setEnabled(false);
    submissionDetail_->clear();
    if (id.empty()) return;

    for (const auto& submission : office_.submissions(actor, departmentId())) {
        if (submission.id != id) continue;
        const bool canReview = isLead_ && submission.state == PaperSubmissionState::Submitted;
        const bool canApprove = owner && submission.state == PaperSubmissionState::Reviewed;
        decide_->setEnabled(canReview || canApprove);
        QString text = i18n::tr("%1\n提交者：%2\n\n%3", "%1\nSubmitted by: %2\n\n%3")
            .arg(stateName(submission.state), QString::fromStdString(submission.workerId),
                 QString::fromStdString(submission.text));
        if (!submission.reviewerId.empty()) {
            text += i18n::tr("\n\n审核人：%1\n%2", "\n\nReviewed by: %1\n%2")
                .arg(QString::fromStdString(submission.reviewerId), QString::fromStdString(submission.reviewNote));
        }
        if (!submission.approverId.empty()) {
            text += i18n::tr("\n\n审批人：%1\n%2", "\n\nApproved by: %1\n%2")
                .arg(QString::fromStdString(submission.approverId), QString::fromStdString(submission.approvalNote));
        }
        submissionDetail_->setPlainText(text);
        break;
    }
}

void PaperOfficePanel::addDepartment() {
    OfficeDialog dialog(this, i18n::tr("新建部门", "New department"));
    auto* id = dialog.line(i18n::tr("部门编号", "Department ID"));
    auto* name = dialog.line(i18n::tr("部门名称", "Department name"));
    auto* lead = dialog.line(i18n::tr("主管编号", "Lead ID"));
    auto* parent = dialog.choices(i18n::tr("上级部门", "Parent department"));
    parent->addItem(i18n::tr("无（顶级部门）", "None (top-level department)"), QString());
    const auto actor = actorId();
    for (const auto& department : office_.departments(actor)) {
        parent->addItem(departmentName(department), QString::fromStdString(department.id));
    }
    if (dialog.run(i18n::tr("新建部门", "New department"), [&] {
        PaperDepartment record{id->text().trimmed().toStdString(), name->text().trimmed().toStdString(),
                               lead->text().trimmed().toStdString(), parent->currentData().toString().toStdString()};
        if (record.id.empty() || record.name.empty() || record.leadId.empty()) {
            return i18n::tr("请输入部门编号、部门名称和主管编号。", "Enter a department ID, a department name and a lead ID.");
        }
        return office_.addDepartment(actor, std::move(record)) ? QString()
            : i18n::tr("无法新建部门，请使用新部门编号和未分配的主管编号。", "Could not create the department. Use an unused department ID and an unassigned lead ID.");
    })) {
        refreshActors();
        refreshDepartments(id->text().trimmed());
    }
}

void PaperOfficePanel::addWorker() {
    OfficeDialog dialog(this, i18n::tr("添加成员", "Add member"));
    auto* worker = dialog.line(i18n::tr("成员编号", "Member ID"));
    if (dialog.run(i18n::tr("添加成员", "Add member"), [&] {
        return office_.addWorker(actorId(), departmentId(), worker->text().trimmed().toStdString()) ? QString()
            : i18n::tr("无法添加成员，请使用未分配的成员编号。", "Could not add the member. Use an unassigned member ID.");
    })) {
        refreshActors();
        refreshDepartment();
    }
}

void PaperOfficePanel::submit() {
    const auto actor = actorId();
    const auto department = departmentId();
    OfficeDialog dialog(this, i18n::tr("起草或提交工作", "Draft or submit work"));
    auto* id = dialog.line(i18n::tr("提交编号（全局唯一）", "Submission ID (globally unique)"));
    id->setObjectName(QStringLiteral("paperSubmissionId"));
    auto* brief = dialog.line(i18n::tr("起草要求（仅供本次模型请求）", "Draft brief (this request only)"));
    brief->setObjectName(QStringLiteral("paperHandoffBrief"));
    brief->setPlaceholderText(i18n::tr("写明目标、交付格式和限制", "State the goal, the delivery format and any constraints"));
    auto* content = dialog.text(i18n::tr("提交正文", "Submission text"));
    content->setObjectName(QStringLiteral("paperSubmissionText"));
    content->setPlaceholderText(i18n::tr("手动撰写，或先让模型起草再编辑", "Write it yourself, or let the model draft it and edit the result"));
    auto* materials = dialog.modelMaterials(office_.materials(actor, department));
    auto* send = dialog.modelAction(i18n::tr("发送并生成草稿", "Send & generate draft"), i18n::tr("将起草要求和勾选资料发送到已配置的文本模型。生成结果会替换正文；不会自动提交，也不会发送当前正文。", "Sends the brief and the selected material to the configured text model. The draft replaces the submission text; nothing is submitted automatically and the current text is not sent."));
    connect(send, &QPushButton::clicked, &dialog, [this, &dialog, brief, materials, send, content] {
        if (brief->text().trimmed().isEmpty()) {
            dialog.modelStatus(i18n::tr("请先填写起草要求。", "Enter the draft brief first."));
            return;
        }
        PaperDraftRequest request{brief->text().toStdString(), checkedMaterials(materials), {}, {}};
        runHandoff(dialog, handoffBusy_, send, {brief, content, materials},
            [config = handoffConfig(), request = std::move(request), chat = testHandoffChat_] {
                return requestPaperDraft(config, request, chat);
            }, [&dialog, content](const PaperDraftResult& result) {
                content->setPlainText(QString::fromStdString(result.text));
                dialog.modelStatus(i18n::tr("草稿已生成，尚未提交。", "Draft generated. Nothing has been submitted yet."));
            });
    });
    if (dialog.run(i18n::tr("手动提交", "Submit manually"), [&] {
        const auto text = content->toPlainText();
        if (text.trimmed().isEmpty() || id->text().trimmed().isEmpty()) {
            return i18n::tr("请填写提交编号和正文。", "Enter the submission ID and the submission text.");
        }
        return office_.submit(actor, department, id->text().trimmed().toStdString(), text.toStdString()) ? QString()
            : i18n::tr("提交失败。请确认提交编号尚未使用且身份有效。", "Submission failed. Make sure the submission ID is unused and the current role is valid.");
    })) {
        refreshDepartment();
        selectRecord(submissions_, id->text().trimmed());
    }
}

void PaperOfficePanel::decideSubmission() {
    const auto id = currentId(submissions_).toStdString();
    const auto actor = actorId();
    const auto department = departmentId();
    const bool approval = actor == office_.ownerId();
    const auto submissions = office_.submissions(actor, department);
    const auto selected = std::find_if(submissions.begin(), submissions.end(), [&](const auto& item) {
        return item.id == id;
    });
    if (selected == submissions.end() ||
        (approval ? selected->state != PaperSubmissionState::Reviewed
                  : !isLead_ || selected->state != PaperSubmissionState::Submitted)) return;

    OfficeDialog dialog(this, approval ? i18n::tr("人工审批", "Manual approval") : i18n::tr("部门审核", "Department review"));
    auto* outcome = dialog.choices(i18n::tr("决定", "Decision"));
    outcome->setObjectName(QStringLiteral("paperSubmissionDecision"));
    outcome->setPlaceholderText(i18n::tr("请选择决定", "Choose a decision"));
    outcome->addItem(approval ? i18n::tr("批准", "Approve") : i18n::tr("通过审核，送交人工审批", "Pass review and send for approval"), true);
    outcome->addItem(i18n::tr("驳回（终止流程）", "Reject (ends the flow)"), false);
    outcome->setCurrentIndex(-1);
    auto* note = dialog.text(i18n::tr("理由（可编辑）", "Reason (editable)"));
    note->setObjectName(QStringLiteral("paperSubmissionNote"));
    if (!approval) {
        auto* brief = dialog.line(i18n::tr("审核要求（仅供本次模型请求）", "Review brief (this request only)"));
        brief->setObjectName(QStringLiteral("paperHandoffBrief"));
        brief->setPlaceholderText(i18n::tr("写明验收标准和审核重点", "State the acceptance criteria and what to check"));
        auto* materials = dialog.modelMaterials(office_.materials(actor, department));
        auto* send = dialog.modelAction(i18n::tr("发送并获取审核建议", "Send & get review suggestion"), i18n::tr("将审核要求、当前提交正文和勾选资料发送到已配置的文本模型。建议会填入决定和理由，审核仍须手动记录。", "Sends the review brief, the current submission text and the selected material to the configured text model. The suggestion fills in the decision and reason; the review itself must still be recorded by hand."));
        connect(send, &QPushButton::clicked, &dialog,
                [this, &dialog, brief, materials, send, outcome, note, draft = selected->text] {
            if (brief->text().trimmed().isEmpty()) {
                dialog.modelStatus(i18n::tr("请先填写审核要求。", "Enter the review brief first."));
                return;
            }
            PaperReviewRequest request{brief->text().toStdString(), draft, checkedMaterials(materials)};
            runHandoff(dialog, handoffBusy_, send, {brief, materials, outcome, note},
                [config = handoffConfig(), request = std::move(request), chat = testHandoffChat_] {
                    return requestPaperReview(config, request, chat);
                }, [&dialog, outcome, note](const PaperReviewResult& result) {
                    outcome->setCurrentIndex(outcome->findData(result.decision == PaperReviewDecision::Approve));
                    note->setPlainText(QString::fromStdString(result.note));
                    dialog.modelStatus(i18n::tr("模型建议已填入，尚未记录审核。", "Suggestion applied. The review has not been recorded yet."));
                });
        });
    }
    if (dialog.run(approval ? i18n::tr("确认审批", "Confirm approval") : i18n::tr("手动记录审核", "Record review manually"), [&] {
        if (outcome->currentIndex() < 0) return i18n::tr("请先选择决定。", "Choose a decision first.");
        const auto text = note->toPlainText().toStdString();
        const bool accepted = outcome->currentData().toBool();
        const bool saved = approval ? office_.approve(actor, id, accepted, text)
                                    : office_.review(actor, id, accepted, text);
        return saved ? QString() : i18n::tr("无法以当前身份记录该决定。", "This decision cannot be recorded with the current role.");
    })) {
        refreshDepartment();
    }
}

void PaperOfficePanel::shareMaterial() {
    OfficeDialog dialog(this, i18n::tr("共享素材", "Shared materials"));
    auto* id = dialog.line(i18n::tr("素材编号（部门内唯一）", "Material ID (unique within the department)"));
    auto* content = dialog.text(i18n::tr("素材正文", "Material text"));
    if (dialog.run(i18n::tr("共享", "Share"), [&] {
        const auto text = content->toPlainText();
        if (text.trimmed().isEmpty() || id->text().trimmed().isEmpty()) {
            return i18n::tr("请输入素材编号和正文。", "Enter a material ID and the material text.");
        }
        return office_.shareMaterial(actorId(), departmentId(), id->text().trimmed().toStdString(), text.toStdString())
            ? QString() : i18n::tr("无法共享素材，请检查编号是否有效且未被使用。", "Could not share the material. Check that the ID is valid and not already used.");
    })) {
        refreshDepartment();
        selectRecord(materials_, id->text().trimmed());
    }
}

void PaperOfficePanel::saveToolPool() {
    std::vector<std::string> pool;
    for (size_t i = 0; i < tools_.size(); ++i) {
        if (tools_[i]->isChecked()) pool.emplace_back(ToolNames[i]);
    }
    if (!office_.setToolPool(actorId(), departmentId(), pool)) {
        toolStatus_->setText(i18n::tr("无法保存工具池。", "Could not save the tool pool."));
        return;
    }
    saveTools_->setEnabled(false);
    toolStatus_->setText(i18n::tr("已保存至临时工作区", "Saved to the temporary workspace"));
}

bool PaperOfficePanel::verifyModelHandoff(const QString& endpoint) {
    const QUrl url(endpoint, QUrl::StrictMode);
    if (!endpoint.isEmpty() &&
        (!url.isValid() || url.scheme() != QStringLiteral("http") ||
         url.host() != QStringLiteral("127.0.0.1") || url.port() < 1 ||
         !url.userInfo().isEmpty() || url.hasQuery() || url.hasFragment())) return false;

    PaperOfficePanel fixture;
    auto& office = fixture.office_;
    const auto& owner = office.ownerId();
    if (!office.addDepartment(owner, {"fixture-dept", "Fixture", "fixture-lead", {}}) ||
        !office.addDepartment(owner, {"other-dept", "Other", "other-lead", "fixture-dept"}) ||
        !office.addWorker(owner, "fixture-dept", "fixture-worker") ||
        !office.shareMaterial(owner, "fixture-dept", "selected", "fixture selected material") ||
        !office.shareMaterial(owner, "fixture-dept", "unchecked", "unselected material") ||
        !office.shareMaterial(owner, "other-dept", "excluded", "other department material")) return false;

    fixture.testHandoffConfig_ = std::make_unique<Config>();
    auto& config = *fixture.testHandoffConfig_;
    const auto base = endpoint.isEmpty() ? QStringLiteral("http://127.0.0.1:1/v1") : endpoint;
    config.setProvider({"fixture", "Fixture", base.toStdString(), {}, {"fixture-model"}, "language", true, {}, {}});
    config.setTier("chat", "fixture", "fixture-model");
    if (endpoint.isEmpty()) {
        fixture.testHandoffChat_ = [gui = QThread::currentThread()](
            const ModelConfig& model, const std::vector<ChatMessage>& messages) {
            ChatReply reply;
            if (QThread::currentThread() == gui || model.model != "fixture-model" || messages.size() != 2 ||
                messages[0].role != "system" || messages[1].role != "user" ||
                !messages[0].imageBase64.empty() || !messages[1].imageBase64.empty()) return reply;
            const auto data = QJsonDocument::fromJson(QByteArray::fromStdString(messages[1].text)).object();
            const QJsonObject common{{QStringLiteral("brief"), QStringLiteral("fixture brief")},
                {QStringLiteral("materials"), QJsonArray{QStringLiteral("fixture selected material")}}};
            auto draft = common;
            draft.insert(QStringLiteral("previous_draft"), QStringLiteral(""));
            draft.insert(QStringLiteral("feedback"), QStringLiteral(""));
            auto review = common;
            review.insert(QStringLiteral("draft"), QStringLiteral("fixture worker draft"));
            if (data == draft) reply.text = "fixture worker draft";
            else if (data == review) reply.text = R"({"decision":"approve","note":"fixture lead note"})";
            reply.ok = !reply.text.empty();
            reply.finishReason = "stop";
            return reply;
        };
    }
    fixture.refreshActors();
    const auto role = [&](const std::string& actor) {
        fixture.actor_->setCurrentIndex(fixture.actor_->findData(QString::fromStdString(actor)));
        fixture.department_->setCurrentIndex(fixture.department_->findData(QStringLiteral("fixture-dept")));
    };
    const auto records = [&] { return office.submissions(owner, "fixture-dept"); };
    const auto hasState = [&](PaperSubmissionState state) {
        const auto items = records();
        return items.size() == 1 && items.front().state == state;
    };

    // Drive the same modal controls used in the workbench. A failed fixture can
    // close the dialog even if the independently owned HTTP request is pending.
    enum class Step { Wait, Fail, Done };
    const auto drive = [&](QPushButton* entry, auto apply) {
        if (!entry->isEnabled()) return false;
        bool done = false;
        QElapsedTimer elapsed;
        elapsed.start();
        QTimer timer;
        connect(&timer, &QTimer::timeout, &fixture, [&] {
            auto* dialog = fixture.findChild<QDialog*>();
            if (!dialog) return;
            const auto step = elapsed.elapsed() > 10000 ? Step::Fail : apply(dialog);
            if (step == Step::Wait) return;
            timer.stop();
            done = step == Step::Done;
            if (!done || dialog->isVisible()) dialog->reject();
        });
        timer.start(10);
        entry->click();
        return done;
    };
    const auto prepare = [](QDialog* dialog) {
        auto* brief = dialog->findChild<QLineEdit*>(QStringLiteral("paperHandoffBrief"));
        auto* materials = dialog->findChild<QListWidget*>(QStringLiteral("paperHandoffMaterials"));
        if (!brief || !materials || materials->count() != 2) return false;
        brief->setText(QStringLiteral("fixture brief"));
        for (int i = 0; i < materials->count(); ++i) {
            auto* item = materials->item(i);
            if (item->checkState() != Qt::Unchecked) return false;
            if (item->text() == QStringLiteral("selected")) item->setCheckState(Qt::Checked);
            else if (item->text() != QStringLiteral("unchecked")) return false;
        }
        return true;
    };

    role("fixture-worker");
    if (!drive(fixture.submit_, [&, sent = false](QDialog* dialog) mutable {
        auto* send = dialog->findChild<QPushButton*>(QStringLiteral("paperHandoffSend"));
        auto* commit = dialog->findChild<QPushButton*>(QStringLiteral("paperOfficeCommit"));
        auto* id = dialog->findChild<QLineEdit*>(QStringLiteral("paperSubmissionId"));
        auto* content = dialog->findChild<QPlainTextEdit*>(QStringLiteral("paperSubmissionText"));
        if (!send || !commit || !id || !content || !records().empty()) return Step::Fail;
        if (!sent) {
            if (!prepare(dialog)) return Step::Fail;
            id->setText(QStringLiteral("fixture-submission"));
            content->setPlainText(QStringLiteral("unsent editor content"));
            send->click();
            sent = true;
            return !send->isEnabled() && !commit->isEnabled() ? Step::Wait : Step::Fail;
        }
        if (!send->isEnabled()) return Step::Wait;
        if (content->toPlainText() != QStringLiteral("fixture worker draft")) return Step::Fail;
        commit->click();
        return hasState(PaperSubmissionState::Submitted) ? Step::Done : Step::Fail;
    })) return false;

    role(owner);
    if (fixture.decide_->isEnabled()) return false;
    role("fixture-lead");
    if (!drive(fixture.decide_, [&, sent = false](QDialog* dialog) mutable {
        auto* send = dialog->findChild<QPushButton*>(QStringLiteral("paperHandoffSend"));
        auto* commit = dialog->findChild<QPushButton*>(QStringLiteral("paperOfficeCommit"));
        auto* outcome = dialog->findChild<QComboBox*>(QStringLiteral("paperSubmissionDecision"));
        auto* note = dialog->findChild<QPlainTextEdit*>(QStringLiteral("paperSubmissionNote"));
        if (!send || !commit || !outcome || !note || !hasState(PaperSubmissionState::Submitted)) return Step::Fail;
        if (!sent) {
            if (!prepare(dialog) || outcome->currentIndex() != -1) return Step::Fail;
            send->click();
            sent = true;
            return !send->isEnabled() && !commit->isEnabled() ? Step::Wait : Step::Fail;
        }
        if (!send->isEnabled()) return Step::Wait;
        if (!outcome->currentData().toBool() || note->toPlainText() != QStringLiteral("fixture lead note")) return Step::Fail;
        commit->click();
        return hasState(PaperSubmissionState::Reviewed) ? Step::Done : Step::Fail;
    })) return false;

    role(owner);
    return drive(fixture.decide_, [&](QDialog* dialog) {
        auto* commit = dialog->findChild<QPushButton*>(QStringLiteral("paperOfficeCommit"));
        auto* outcome = dialog->findChild<QComboBox*>(QStringLiteral("paperSubmissionDecision"));
        if (!commit || !outcome || outcome->currentIndex() != -1 ||
            dialog->findChild<QPushButton*>(QStringLiteral("paperHandoffSend")) ||
            !hasState(PaperSubmissionState::Reviewed)) return Step::Fail;
        commit->click();
        if (!hasState(PaperSubmissionState::Reviewed)) return Step::Fail;
        outcome->setCurrentIndex(outcome->findData(true));
        commit->click();
        return hasState(PaperSubmissionState::Approved) ? Step::Done : Step::Fail;
    });
}

}  // namespace pc::qtstudio
