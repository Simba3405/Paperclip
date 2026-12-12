#pragma once

#include <map>
#include <string>
#include <vector>

namespace pc {

struct PaperDepartment {
    std::string id;
    std::string name;
    std::string leadId;
    std::string parentId;  // Empty for a root department.
};

enum class PaperRole { Worker, Lead };

struct PaperMember {
    std::string id;
    PaperRole role = PaperRole::Worker;
};

enum class PaperSubmissionState { Submitted, Reviewed, Approved, Rejected };

struct PaperSubmission {
    std::string id;
    std::string departmentId;
    std::string workerId;
    std::string text;
    PaperSubmissionState state = PaperSubmissionState::Submitted;
    std::string reviewerId;
    std::string reviewNote;
    std::string approverId;
    std::string approvalNote;
};

struct PaperMaterial {
    std::string id;
    std::string departmentId;
    std::string authorId;
    std::string text;
};

// In-memory workbench state, used on one thread or serialized by its caller.
// The host supplies authenticated actor IDs; strings do not authenticate callers.
// Parent links describe structure only and never confer access to child departments.
class PaperOffice {
public:
    explicit PaperOffice(std::string ownerId);
    const std::string& ownerId() const { return ownerId_; }

    // The owner creates departments and their leads. The owner or department
    // lead can add workers. A lead or worker belongs to just one department.
    bool addDepartment(const std::string& actorId, PaperDepartment department);
    bool addWorker(const std::string& actorId, const std::string& departmentId,
                   const std::string& workerId);

    // Only workers can submit. Their own lead reviews, and only the owner
    // decides on reviewed work. A rejection at either stage is terminal.
    bool submit(const std::string& actorId, const std::string& departmentId,
                const std::string& submissionId, const std::string& text);
    bool review(const std::string& actorId, const std::string& submissionId,
                bool accept, const std::string& note = {});
    bool approve(const std::string& actorId, const std::string& submissionId,
                 bool accept, const std::string& note = {});

    // Material is literal text, visible only to that department and the owner.
    // Material IDs are unique within a department; submission IDs are office-wide.
    bool shareMaterial(const std::string& actorId, const std::string& departmentId,
                       const std::string& materialId, const std::string& text);

    // Owner or lead may replace the pool. This is discovery metadata, not a
    // grant or dispatch API. Only exact names ls, read, grep, and stat qualify;
    // invalid replacements leave the old pool intact. Duplicates are collapsed.
    bool setToolPool(const std::string& actorId, const std::string& departmentId,
                     const std::vector<std::string>& toolNames);

    // Snapshots; return empty for unknown actors or inaccessible departments.
    std::vector<PaperDepartment> departments(const std::string& actorId) const;
    std::vector<PaperMember> members(const std::string& actorId,
                                     const std::string& departmentId) const;
    std::vector<PaperSubmission> submissions(const std::string& actorId,
                                             const std::string& departmentId) const;
    std::vector<PaperMaterial> materials(const std::string& actorId,
                                         const std::string& departmentId) const;
    std::vector<std::string> toolPool(const std::string& actorId,
                                      const std::string& departmentId) const;

private:
    struct DepartmentState {
        PaperDepartment department;
        std::vector<std::string> workers;
        std::map<std::string, PaperMaterial> materials;
        std::vector<std::string> toolPool;
    };

    bool isOwner(const std::string& actorId) const;
    bool isAssigned(const std::string& actorId) const;
    bool canManage(const std::string& actorId, const DepartmentState& state) const;
    const DepartmentState* readableDepartment(const std::string& actorId,
                                               const std::string& departmentId) const;

    std::string ownerId_;
    std::map<std::string, DepartmentState> departments_;
    std::map<std::string, PaperSubmission> submissions_;
};

}  // namespace pc
