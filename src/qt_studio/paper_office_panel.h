#pragma once

#include "paperclip/agent/paper_handoff.h"
#include "paperclip/agent/paper_office.h"

#include <QWidget>

#include <array>
#include <memory>

class QCheckBox;
class QComboBox;
class QLabel;
class QListWidget;
class QPlainTextEdit;
class QPushButton;

namespace pc::qtstudio {

// A local, in-memory office. The role selector is not authentication.
class PaperOfficePanel final : public QWidget {
public:
    explicit PaperOfficePanel(QWidget* parent = nullptr);

    // Isolated GUI fixture: empty uses a mock; otherwise use an explicit HTTP loopback endpoint.
    bool verifyModelHandoff(const QString& endpoint = {});

private:
    Config handoffConfig() const;
    std::string actorId() const;
    std::string departmentId() const;
    void refreshActors();
    void refreshDepartments(const QString& preferred = {});
    void refreshDepartment();
    void refreshSubmission();
    void addDepartment();
    void addWorker();
    void submit();
    void decideSubmission();
    void shareMaterial();
    void saveToolPool();

    PaperOffice office_{"local-owner"};
    std::shared_ptr<bool> handoffBusy_ = std::make_shared<bool>(false);  // GUI thread only.
    std::unique_ptr<Config> testHandoffConfig_;
    PaperHandoffChat testHandoffChat_;
    QComboBox* actor_ = nullptr;
    QComboBox* department_ = nullptr;
    QListWidget* members_ = nullptr;
    QListWidget* submissions_ = nullptr;
    QListWidget* materials_ = nullptr;
    QPlainTextEdit* submissionDetail_ = nullptr;
    QPlainTextEdit* materialDetail_ = nullptr;
    QPushButton* addDepartment_ = nullptr;
    QPushButton* addWorker_ = nullptr;
    QPushButton* submit_ = nullptr;
    QPushButton* decide_ = nullptr;
    QPushButton* share_ = nullptr;
    QPushButton* saveTools_ = nullptr;
    QLabel* toolStatus_ = nullptr;
    std::array<QCheckBox*, 4> tools_{};
    bool isLead_ = false;
};

}  // namespace pc::qtstudio
