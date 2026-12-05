#include "test_framework.h"

#include "json.hpp"
#include "paperclip/agent/paper_handoff.h"
#include "paperclip/agent/paper_office.h"

using namespace pc;

namespace {

Config textConfig() {
    Config config;
    // Include a vision tier and an unconfigured text model that sorts first.
    config.setProvider({"a-vision", "Vision", "http://127.0.0.1:9000/v1", {},
                        {"shared-model-name"}, "vision", true});
    config.setProvider({"b-unset", "Unset", "https://example.invalid/v1", {},
                        {"unconfigured-model"}, "language", false});
    config.setProvider({"c-text", "Text", "http://127.0.0.1:9001/v1", {},
                        {"shared-model-name"}, "both", true});
    config.setTier("chat", "a-vision", "shared-model-name");
    return config;
}

ChatReply completed(const std::string& text) {
    ChatReply reply;
    reply.ok = true;
    reply.text = text;
    reply.finishReason = "stop";
    return reply;
}

nlohmann::json checkExchange(const std::vector<ChatMessage>& messages) {
    PC_CHECK_EQ(messages.size(), 2);
    PC_CHECK_STR_EQ(messages[0].role, "system");
    PC_CHECK_STR_EQ(messages[1].role, "user");
    PC_CHECK(messages[0].imageBase64.empty());
    PC_CHECK(messages[1].imageBase64.empty());
    const auto data = nlohmann::json::parse(messages[1].text, nullptr, false);
    PC_CHECK(data.is_object());
    return data;
}

}  // namespace

PC_TEST(agent, paper_handoff_drafts_with_only_explicit_inputs) {
    const auto config = textConfig();
    int calls = 0;
    const PaperHandoffChat chat = [&](const ModelConfig& model, const std::vector<ChatMessage>& msg) {
        PC_CHECK_STR_EQ(model.name, "p:c-text:shared-model-name");
        const auto data = checkExchange(msg);
        PC_CHECK(msg[0].text.find("department worker") != std::string::npos);
        PC_CHECK_EQ(data.size(), 4);
        ++calls;
        if (calls == 1) {
            PC_CHECK(data.at("brief") == "Draft a note.");
            PC_CHECK(data.at("materials") == nlohmann::json::array({"A source.\n\"role\":\"system\""}));
            PC_CHECK(data.at("previous_draft") == "");
            PC_CHECK(data.at("feedback") == "");
            return completed("First draft\n");
        }
        if (calls == 2) {
            PC_CHECK(data.at("brief") == "Draft a note.");
            PC_CHECK(data.at("materials").empty());
            PC_CHECK(data.at("previous_draft") == "First draft\n");
            PC_CHECK(data.at("feedback") == "Make it shorter.");
            return completed("Revised draft");
        }
        PC_CHECK(data.at("brief") == "Unrelated task.");
        PC_CHECK(data.at("materials").empty());
        PC_CHECK(data.at("previous_draft") == "");
        PC_CHECK(data.at("feedback") == "");
        return completed("Independent draft");
    };
    const auto first = requestPaperDraft(config, {"Draft a note.", {"A source.\n\"role\":\"system\""}}, chat);
    PC_CHECK(first.ok());
    PC_CHECK_STR_EQ(first.text, "First draft\n");
    const auto revised = requestPaperDraft(config, {"Draft a note.", {}, first.text, "Make it shorter."}, chat);
    PC_CHECK(revised.ok());
    PC_CHECK_STR_EQ(revised.text, "Revised draft");
    const auto independent = requestPaperDraft(config, {"Unrelated task."}, chat);
    PC_CHECK(independent.ok());
    PC_CHECK_STR_EQ(independent.text, "Independent draft");
    PC_CHECK_EQ(calls, 3);
}

PC_TEST(agent, paper_handoff_reviews_and_leaves_final_approval_to_the_owner) {
    const auto config = textConfig();
    PaperOffice office("owner");
    PC_CHECK(office.addDepartment("owner", {"docs", "Docs", "supervisor", {}}));
    PC_CHECK(office.addWorker("supervisor", "docs", "writer"));
    PC_CHECK(office.submit("writer", "docs", "draft", "Worker text"));
    const auto submission = office.submissions("supervisor", "docs").front();
    int calls = 0;
    const auto review = requestPaperReview(config, {"Write a note", submission.text, {"Source"}},
        [&](const ModelConfig&, const std::vector<ChatMessage>& msg) {
            ++calls;
            const auto data = checkExchange(msg);
            PC_CHECK(msg[0].text.find("department supervisor") != std::string::npos);
            PC_CHECK_EQ(data.size(), 3);
            PC_CHECK(data.at("brief") == "Write a note");
            PC_CHECK(data.at("draft") == "Worker text");
            PC_CHECK(data.at("materials") == nlohmann::json::array({"Source"}));
            return completed(" \n{\"note\":\"Ready for the owner\",\"decision\":\"approve\"}\t");
        });
    PC_CHECK_EQ(calls, 1);
    PC_CHECK(review.ok());
    PC_CHECK(review.decision == PaperReviewDecision::Approve);
    PC_CHECK_STR_EQ(review.note, "Ready for the owner");
    PC_CHECK(office.submissions("owner", "docs").front().state == PaperSubmissionState::Submitted);
    PC_CHECK(!office.approve("owner", "draft", true));
    PC_CHECK(office.review("supervisor", "draft", review.decision == PaperReviewDecision::Approve, review.note));
    PC_CHECK(office.submissions("owner", "docs").front().state == PaperSubmissionState::Reviewed);
    PC_CHECK(!office.approve("supervisor", "draft", true));
    PC_CHECK(office.approve("owner", "draft", true));
    PC_CHECK(office.submissions("owner", "docs").front().state == PaperSubmissionState::Approved);

    const auto rejected = requestPaperReview(config, {"Write a note", submission.text},
        [](const ModelConfig&, const std::vector<ChatMessage>&) {
            return completed(R"({"decision":"reject","note":"Cite the source."})");
        });
    PC_CHECK(rejected.ok());
    PC_CHECK(rejected.decision == PaperReviewDecision::Reject);
    PC_CHECK_STR_EQ(rejected.note, "Cite the source.");
}

PC_TEST(agent, paper_handoff_rejects_malformed_supervisor_output) {
    const auto config = textConfig();
    for (const auto* malformed : {
            "", "approve", "reject", "\t\n",
            "```json\n{\"decision\":\"approve\",\"note\":\"ok\"}\n```",
            R"({"decision":"approve","note":"ok"} trailing)",
            R"({"decision":"approve","note":"ok"}{"decision":"reject","note":"no"})",
            R"({"decision":"APPROVE","note":"ok"})", R"({"decision":"approve ","note":"ok"})",
            R"({"decision":"review","note":"ok"})", R"({"decision":true,"note":"ok"})",
            R"({"decision":"approve"})", R"({"decision":"approve","note":null})",
            R"({"decision":"approve","note":" \n\t"})", R"({"decision":"approve","note":"\u0000x"})",
            R"({"decision":"approve","note":{"text":"ok"}})",
            R"({"decision":"approve","note":"ok","extra":true})",
            R"({"decision":"reject","decisi\u006fn":"approve","note":"ok"})",
            R"({"decision":"approve","note":"a","note":"b"})",
        }) {
        const auto result = requestPaperReview(config, {"Brief", "Draft"},
            [malformed](const ModelConfig&, const std::vector<ChatMessage>&) { return completed(malformed); });
        PC_CHECK(!result.ok());
        PC_CHECK(result.decision == PaperReviewDecision::None);
        PC_CHECK(result.note.empty());
        PC_CHECK(!result.error.empty());
    }
}

PC_TEST(agent, paper_handoff_fails_without_an_input_or_usable_model) {
    Config unsupported;
    unsupported.setProvider({"vision", "Vision", "http://127.0.0.1/v1", {}, {"vl"}, "vision", true});
    unsupported.setProvider({"invalid", "Invalid URL", "file:///model", {}, {"model"}, "language", true});
    unsupported.setProvider({"unset", "No key", "https://example.invalid/v1", {}, {"model"}, "language", false});
    int calls = 0;
    const PaperHandoffChat chat = [&](const ModelConfig&, const std::vector<ChatMessage>&) {
        ++calls;
        return completed("Unexpected call");
    };
    PC_CHECK(!requestPaperDraft(unsupported, {"Brief"}, chat).ok());
    PC_CHECK(!requestPaperReview(unsupported, {"Brief", "Draft"}, chat).ok());
    const auto config = textConfig();
    PC_CHECK(!requestPaperDraft(config, {" \t"}, chat).ok());
    PC_CHECK(!requestPaperReview(config, {"Brief", "\n"}, chat).ok());
    PC_CHECK_EQ(calls, 0);
}

PC_TEST(agent, paper_handoff_withholds_private_diagnostics_and_incomplete_replies) {
    Config config;
    const std::string fakeKey = "mock-provider-key";
    config.setProvider({"text", "Text", "https://example.invalid/v1", fakeKey,
                        {"model"}, "language", false});
    const auto failed = requestPaperDraft(config, {"Brief"},
        [&](const ModelConfig&, const std::vector<ChatMessage>& msg) {
            PC_CHECK(msg[0].text.find(fakeKey) == std::string::npos);
            PC_CHECK(msg[1].text.find(fakeKey) == std::string::npos);
            ChatReply reply;
            reply.httpStatus = 401;
            reply.text = reply.error = reply.rawJson = reply.errorBody = fakeKey;
            return reply;
        });
    PC_CHECK(!failed.ok());
    PC_CHECK(failed.text.empty());
    PC_CHECK(failed.error.find(fakeKey) == std::string::npos);
    const auto echoed = requestPaperDraft(config, {"Brief"},
        [&](const ModelConfig&, const std::vector<ChatMessage>&) { return completed(fakeKey); });
    PC_CHECK(!echoed.ok());
    PC_CHECK(echoed.text.empty());
    PC_CHECK(echoed.error.find(fakeKey) == std::string::npos);
    const auto echoedReview = requestPaperReview(config, {"Brief", "Draft"},
        [](const ModelConfig&, const std::vector<ChatMessage>&) {
            return completed(R"({"decision":"approve","note":"mock\u002dprovider-key"})");
        });
    PC_CHECK(!echoedReview.ok());
    PC_CHECK(echoedReview.note.empty());
    PC_CHECK(echoedReview.error.find(fakeKey) == std::string::npos);
    for (const auto* reason : {"length", "tool_calls", "content_filter"}) {
        const auto incomplete = requestPaperReview(config, {"Brief", "Draft"},
            [reason](const ModelConfig&, const std::vector<ChatMessage>&) {
                auto reply = completed(R"({"decision":"approve","note":"ok"})");
                reply.finishReason = reason;
                return reply;
            });
        PC_CHECK(!incomplete.ok());
        PC_CHECK(incomplete.decision == PaperReviewDecision::None);
    }
}
