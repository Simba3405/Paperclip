#include "paperclip/agent/paper_office.h"

#include <algorithm>
#include <utility>

namespace pc {
namespace {

bool hasText(const std::string& value) {
    return value.find_first_not_of(" \t\r\n\f\v") != std::string::npos;
}

bool validId(const std::string& id) {
    return !id.empty() && id.front() != ' ' && id.back() != ' ' &&
           std::none_of(id.begin(), id.end(), [](unsigned char ch) {
               return ch < 0x20 || ch == 0x7f;
           });
}

bool includes(const std::vector<std::string>& values, const std::string& value) {
    return std::find(values.begin(), values.end(), value) != values.end();
}

bool isReadOnlyToolName(const std::string& name) {
    return name == "ls" || name == "read" || name == "grep" || name == "stat";
}

}  // namespace

PaperOffice::PaperOffice(std::string ownerId)
    : ownerId_(validId(ownerId) ? std::move(ownerId) : std::string()) {}

bool PaperOffice::isOwner(const std::string& actorId) const {
    return !ownerId_.empty() && actorId == ownerId_;
}

bool PaperOffice::isAssigned(const std::string& actorId) const {
    for (const auto& entry : departments_) {
        const auto& state = entry.second;
        if (state.department.leadId == actorId || includes(state.workers, actorId)) return true;
    }
    return false;
}

bool PaperOffice::canManage(const std::string& actorId, const DepartmentState& state) const {
    return isOwner(actorId) || actorId == state.department.leadId;
}

const PaperOffice::DepartmentState* PaperOffice::readableDepartment(
    const std::string& actorId, const std::string& departmentId) const {
    const auto it = departments_.find(departmentId);
    if (it == departments_.end()) return nullptr;
    const auto& state = it->second;
    if (!canManage(actorId, state) && !includes(state.workers, actorId)) return nullptr;
    return &state;
}

bool PaperOffice::addDepartment(const std::string& actorId, PaperDepartment department) {
    if (!isOwner(actorId) || !validId(department.id) || !hasText(department.name) ||
        !validId(department.leadId) || isOwner(department.leadId) ||
        departments_.count(department.id) || isAssigned(department.leadId)) {
        return false;
    }
    // The parent already exists and cannot be changed, so no cycle can form.
    if (!department.parentId.empty() && !departments_.count(department.parentId)) return false;

    const std::string id = department.id;
    return departments_.emplace(id, DepartmentState{std::move(department), {}, {}, {}}).second;
}

bool PaperOffice::addWorker(const std::string& actorId, const std::string& departmentId,
                            const std::string& workerId) {
    const auto it = departments_.find(departmentId);
    if (it == departments_.end() || !canManage(actorId, it->second) ||
        !validId(workerId) || isOwner(workerId) || isAssigned(workerId)) {
        return false;
    }
    it->second.workers.push_back(workerId);
    return true;
}

bool PaperOffice::submit(const std::string& actorId, const std::string& departmentId,
                         const std::string& submissionId, const std::string& text) {
    const auto it = departments_.find(departmentId);
    if (it == departments_.end() || !includes(it->second.workers, actorId) ||
        !validId(submissionId) || !hasText(text) || submissions_.count(submissionId)) {
        return false;
    }
    PaperSubmission submission;
    submission.id = submissionId;
    submission.departmentId = departmentId;
    submission.workerId = actorId;
    submission.text = text;
    return submissions_.emplace(submissionId, std::move(submission)).second;
}

bool PaperOffice::review(const std::string& actorId, const std::string& submissionId,
                         bool accept, const std::string& note) {
    const auto it = submissions_.find(submissionId);
    if (it == submissions_.end() || it->second.state != PaperSubmissionState::Submitted) return false;

    auto& submission = it->second;
    if (departments_.at(submission.departmentId).department.leadId != actorId) return false;

    submission.reviewerId = actorId;
    submission.reviewNote = note;
    submission.state = accept ? PaperSubmissionState::Reviewed : PaperSubmissionState::Rejected;
    return true;
}

bool PaperOffice::approve(const std::string& actorId, const std::string& submissionId,
                          bool accept, const std::string& note) {
    if (!isOwner(actorId)) return false;
    const auto it = submissions_.find(submissionId);
    if (it == submissions_.end() || it->second.state != PaperSubmissionState::Reviewed) return false;

    auto& submission = it->second;
    submission.approverId = actorId;
    submission.approvalNote = note;
    submission.state = accept ? PaperSubmissionState::Approved : PaperSubmissionState::Rejected;
    return true;
}

bool PaperOffice::shareMaterial(const std::string& actorId, const std::string& departmentId,
                                const std::string& materialId, const std::string& text) {
    if (!validId(materialId) || !hasText(text) || !readableDepartment(actorId, departmentId)) {
        return false;
    }
    auto& materials = departments_.at(departmentId).materials;
    if (materials.count(materialId)) return false;
    return materials.emplace(materialId, PaperMaterial{materialId, departmentId, actorId, text}).second;
}

bool PaperOffice::setToolPool(const std::string& actorId, const std::string& departmentId,
                              const std::vector<std::string>& toolNames) {
    const auto it = departments_.find(departmentId);
    if (it == departments_.end() || !canManage(actorId, it->second)) return false;

    std::vector<std::string> pool;
    for (const auto& name : toolNames) {
        if (!isReadOnlyToolName(name)) return false;
        if (!includes(pool, name)) pool.push_back(name);
    }
    it->second.toolPool = std::move(pool);
    return true;
}

std::vector<PaperDepartment> PaperOffice::departments(const std::string& actorId) const {
    std::vector<PaperDepartment> result;
    for (const auto& entry : departments_) {
        const auto& state = entry.second;
        if (canManage(actorId, state) || includes(state.workers, actorId)) {
            result.push_back(state.department);
        }
    }
    return result;
}

std::vector<PaperMember> PaperOffice::members(const std::string& actorId,
                                              const std::string& departmentId) const {
    const auto* state = readableDepartment(actorId, departmentId);
    if (!state) return {};

    std::vector<PaperMember> result;
    result.reserve(1 + state->workers.size());
    result.push_back({state->department.leadId, PaperRole::Lead});
    for (const auto& worker : state->workers) result.push_back({worker, PaperRole::Worker});
    return result;
}

std::vector<PaperSubmission> PaperOffice::submissions(const std::string& actorId,
                                                      const std::string& departmentId) const {
    if (!readableDepartment(actorId, departmentId)) return {};

    std::vector<PaperSubmission> result;
    for (const auto& entry : submissions_) {
        if (entry.second.departmentId == departmentId) result.push_back(entry.second);
    }
    return result;
}

std::vector<PaperMaterial> PaperOffice::materials(const std::string& actorId,
                                                  const std::string& departmentId) const {
    const auto* state = readableDepartment(actorId, departmentId);
    if (!state) return {};

    std::vector<PaperMaterial> result;
    result.reserve(state->materials.size());
    for (const auto& entry : state->materials) result.push_back(entry.second);
    return result;
}

std::vector<std::string> PaperOffice::toolPool(const std::string& actorId,
                                               const std::string& departmentId) const {
    const auto* state = readableDepartment(actorId, departmentId);
    return state ? state->toolPool : std::vector<std::string>{};
}

}  // namespace pc
