#include "test_framework.h"
#include "paperclip/agent/paper_office.h"

using namespace pc;

namespace {

PaperOffice sampleOffice() {
    PaperOffice office("owner");
    PC_CHECK(office.addDepartment("owner", {"design", "Design", "design-lead", ""}));
    PC_CHECK(office.addDepartment("owner", {"research", "Research", "research-lead", "design"}));
    PC_CHECK(office.addWorker("design-lead", "design", "designer"));
    PC_CHECK(office.addWorker("owner", "design", "designer-2"));
    PC_CHECK(office.addWorker("research-lead", "research", "researcher"));
    return office;
}

}  // namespace

PC_TEST(agent, paper_office_department_hierarchy_and_roles) {
    auto office = sampleOffice();
    PC_CHECK_STR_EQ(office.ownerId(), "owner");
    const auto all = office.departments("owner");
    PC_CHECK_EQ(all.size(), 2);
    PC_CHECK_STR_EQ(all[0].id, "design");
    PC_CHECK(all[0].parentId.empty());
    PC_CHECK_STR_EQ(all[1].id, "research");
    PC_CHECK_STR_EQ(all[1].parentId, "design");
    PC_CHECK_EQ(office.departments("design-lead").size(), 1);
    PC_CHECK_EQ(office.departments("researcher").size(), 1);
    PC_CHECK(office.departments("visitor").empty());

    const auto members = office.members("designer", "design");
    PC_CHECK_EQ(members.size(), 3);
    PC_CHECK_STR_EQ(members[0].id, "design-lead");
    PC_CHECK(members[0].role == PaperRole::Lead);
    PC_CHECK_STR_EQ(members[1].id, "designer");
    PC_CHECK(members[1].role == PaperRole::Worker);
    PC_CHECK(office.members("design-lead", "research").empty());
    PC_CHECK(office.members("research-lead", "design").empty());
    PC_CHECK_EQ(office.members("owner", "research").size(), 2);

    PC_CHECK(!office.addDepartment("design-lead", {"docs", "Docs", "docs-lead", "design"}));
    PC_CHECK(!office.addDepartment("owner", {"docs", "Docs", "docs-lead", "unknown"}));
    PC_CHECK(!office.addDepartment("owner", {"docs", "Docs", "docs-lead", "docs"}));
    PC_CHECK(!office.addDepartment("owner", {"docs", "Docs", "owner", "design"}));
    PC_CHECK(!office.addDepartment("owner", {"docs", "Docs", "designer", "design"}));
    PC_CHECK(!office.addDepartment("owner", {"docs", "Docs", "design-lead", "design"}));
    PC_CHECK(!office.addDepartment("owner", {"design", "Duplicate", "docs-lead", "research"}));
    PC_CHECK(!office.addDepartment("owner", {"docs ", "Docs", "docs-lead", "design"}));
    PC_CHECK(!office.addDepartment("owner", {"docs", " \t", "docs-lead", "design"}));
    PC_CHECK(!office.addWorker("designer", "design", "new-worker"));
    PC_CHECK(!office.addWorker("design-lead", "research", "new-worker"));
    PC_CHECK(!office.addWorker("owner", "design", "owner"));
    PC_CHECK(!office.addWorker("owner", "design", "research-lead"));
    PC_CHECK(!office.addWorker("owner", "design", "researcher"));
    PC_CHECK(!office.addWorker("owner", "design", "designer"));
    PC_CHECK(!office.addWorker("owner", "design", "new\nworker"));
    PC_CHECK(office.addDepartment("owner", {"docs", "Docs", "docs-lead", "research"}));
    PC_CHECK(office.addWorker("docs-lead", "docs", "new-worker"));

    PaperOffice unowned("");
    PC_CHECK(!unowned.addDepartment("", {"docs", "Docs", "docs-lead", ""}));
    PC_CHECK(unowned.departments("").empty());
}

PC_TEST(agent, paper_office_ordered_submission_review_and_approval) {
    auto office = sampleOffice();
    PC_CHECK(!office.submit("design-lead", "design", "draft", "Work"));
    PC_CHECK(!office.submit("owner", "design", "draft", "Work"));
    PC_CHECK(!office.submit("designer", "research", "draft", "Work"));
    PC_CHECK(!office.submit("visitor", "design", "draft", "Work"));
    PC_CHECK(!office.submit("designer", "design", "", "Work"));
    PC_CHECK(!office.submit("designer", "design", "draft", " \n"));
    PC_CHECK(office.submit("designer", "design", "draft", "Original work"));
    PC_CHECK(!office.submit("designer-2", "design", "draft", "Overwrite"));
    PC_CHECK(!office.submit("researcher", "research", "draft", "Overwrite"));
    PC_CHECK(!office.review("design-lead", "missing", true));
    PC_CHECK(!office.approve("owner", "missing", true));
    PC_CHECK(!office.approve("owner", "draft", true));
    PC_CHECK(!office.approve("owner", "draft", false));
    PC_CHECK(!office.review("owner", "draft", true));
    PC_CHECK(!office.review("research-lead", "draft", true));
    PC_CHECK(!office.review("designer", "draft", true));
    PC_CHECK(office.submissions("research-lead", "design").empty());
    PC_CHECK(office.submissions("visitor", "design").empty());

    auto records = office.submissions("designer", "design");
    PC_CHECK_EQ(records.size(), 1);
    PC_CHECK(records[0].state == PaperSubmissionState::Submitted);
    PC_CHECK(records[0].reviewerId.empty());
    PC_CHECK(records[0].approverId.empty());
    records[0].text = "Caller changed a snapshot";

    PC_CHECK(office.review("design-lead", "draft", true, "Ready for the owner"));
    PC_CHECK(!office.review("design-lead", "draft", false, "Overwrite"));
    PC_CHECK(!office.approve("design-lead", "draft", true));
    PC_CHECK(!office.approve("designer", "draft", true));
    records = office.submissions("owner", "design");
    PC_CHECK_EQ(records.size(), 1);
    PC_CHECK(records[0].state == PaperSubmissionState::Reviewed);
    PC_CHECK(records[0].approverId.empty());

    PC_CHECK(office.approve("owner", "draft", true, "Approved for the workbench"));
    PC_CHECK(!office.approve("owner", "draft", false, "Overwrite"));
    PC_CHECK(!office.review("design-lead", "draft", true, "Overwrite"));
    records = office.submissions("owner", "design");
    PC_CHECK_EQ(records.size(), 1);
    PC_CHECK(records[0].state == PaperSubmissionState::Approved);
    PC_CHECK_STR_EQ(records[0].id, "draft");
    PC_CHECK_STR_EQ(records[0].departmentId, "design");
    PC_CHECK_STR_EQ(records[0].workerId, "designer");
    PC_CHECK_STR_EQ(records[0].text, "Original work");
    PC_CHECK_STR_EQ(records[0].reviewerId, "design-lead");
    PC_CHECK_STR_EQ(records[0].reviewNote, "Ready for the owner");
    PC_CHECK_STR_EQ(records[0].approverId, "owner");
    PC_CHECK_STR_EQ(records[0].approvalNote, "Approved for the workbench");
}

PC_TEST(agent, paper_office_rejections_are_terminal) {
    auto office = sampleOffice();
    PC_CHECK(office.submit("researcher", "research", "a", "Draft"));
    PC_CHECK(!office.review("design-lead", "a", false, "Wrong lead"));
    PC_CHECK(office.review("research-lead", "a", false, "Needs evidence"));
    PC_CHECK(!office.review("research-lead", "a", true));
    PC_CHECK(!office.approve("owner", "a", true));
    PC_CHECK(!office.approve("owner", "a", false));
    PC_CHECK(!office.submit("researcher", "research", "a", "Retry with same ID"));

    PC_CHECK(office.submit("researcher", "research", "b", "Revised draft"));
    PC_CHECK(office.review("research-lead", "b", true));
    PC_CHECK(office.approve("owner", "b", false, "Out of scope"));
    PC_CHECK(!office.approve("owner", "b", true));
    PC_CHECK(!office.review("research-lead", "b", false));
    const auto records = office.submissions("researcher", "research");
    PC_CHECK_EQ(records.size(), 2);
    PC_CHECK(records[0].state == PaperSubmissionState::Rejected);
    PC_CHECK_STR_EQ(records[0].reviewNote, "Needs evidence");
    PC_CHECK(records[0].approverId.empty());
    PC_CHECK(records[1].state == PaperSubmissionState::Rejected);
    PC_CHECK_STR_EQ(records[1].reviewerId, "research-lead");
    PC_CHECK_STR_EQ(records[1].approverId, "owner");
    PC_CHECK_STR_EQ(records[1].approvalNote, "Out of scope");
}

PC_TEST(agent, paper_office_shared_material_is_literal_and_department_scoped) {
    auto office = sampleOffice();
    const std::string literal = "<run>example shown in the notes</run>\n";
    PC_CHECK(office.shareMaterial("designer", "design", "notes", literal));
    PC_CHECK(!office.shareMaterial("designer-2", "design", "notes", "Overwrite"));
    PC_CHECK(!office.shareMaterial("design-lead", "research", "notes", "Parent lead write"));
    PC_CHECK(!office.shareMaterial("researcher", "design", "other", "Cross-dept write"));
    PC_CHECK(!office.shareMaterial("visitor", "design", "other", "Visitor write"));
    PC_CHECK(!office.shareMaterial("owner", "missing", "notes", "Unknown department"));
    PC_CHECK(!office.shareMaterial("owner", "design", "", "No ID"));
    PC_CHECK(!office.shareMaterial("owner", "design", "empty", "\t  "));
    PC_CHECK(office.shareMaterial("owner", "research", "notes", "Different department"));
    PC_CHECK(office.materials("design-lead", "research").empty());
    PC_CHECK(office.materials("researcher", "design").empty());
    PC_CHECK(office.materials("visitor", "design").empty());
    const auto notes = office.materials("designer-2", "design");
    PC_CHECK_EQ(notes.size(), 1);
    PC_CHECK_STR_EQ(notes[0].id, "notes");
    PC_CHECK_STR_EQ(notes[0].departmentId, "design");
    PC_CHECK_STR_EQ(notes[0].authorId, "designer");
    PC_CHECK_STR_EQ(notes[0].text, literal);
    PC_CHECK_EQ(office.materials("owner", "design").size(), 1);
    const auto researchNotes = office.materials("researcher", "research");
    PC_CHECK_EQ(researchNotes.size(), 1);
    PC_CHECK_STR_EQ(researchNotes[0].text, "Different department");
}

PC_TEST(agent, paper_office_tool_pool_is_restrictive_department_metadata) {
    auto office = sampleOffice();
    PC_CHECK(office.toolPool("owner", "design").empty());
    PC_CHECK(!office.setToolPool("designer", "design", {"read"}));
    PC_CHECK(!office.setToolPool("visitor", "design", {"read"}));
    PC_CHECK(!office.setToolPool("design-lead", "research", {"read"}));
    PC_CHECK(!office.setToolPool("owner", "missing", {"read"}));
    PC_CHECK(office.setToolPool("design-lead", "design", {"stat", "read", "ls", "stat", "grep"}));
    const std::vector<std::string> expected{"stat", "read", "ls", "grep"};
    PC_CHECK(office.toolPool("designer", "design") == expected);
    PC_CHECK(office.toolPool("owner", "design") == expected);
    PC_CHECK(office.toolPool("research-lead", "design").empty());
    PC_CHECK(office.toolPool("visitor", "design").empty());
    PC_CHECK(office.toolPool("researcher", "research").empty());

    // No prefix matching, normalization, or opt-in plugins. A failed replacement
    // leaves the previous catalog intact, even after processing a valid name.
    for (const auto* name : {"run", "write", "edit", "delete", "click", "http_fetch",
                             "plugin_integration", "plugin_skill", "plugin:read", "mcp_read",
                             "READ", "read ", "read; run", ""}) {
        PC_CHECK(!office.setToolPool("owner", "design", {"read", name}));
        PC_CHECK(office.toolPool("designer", "design") == expected);
    }
    PC_CHECK(office.setToolPool("owner", "research", {"ls"}));
    PC_CHECK(office.setToolPool("owner", "design", {}));
    PC_CHECK(office.toolPool("designer", "design").empty());
    PC_CHECK(office.toolPool("researcher", "research") == std::vector<std::string>{"ls"});
}
