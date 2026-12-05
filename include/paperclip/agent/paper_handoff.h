#pragma once

#include <functional>
#include <string>
#include <vector>

#include "paperclip/net/model.h"

namespace pc {

struct PaperDraftRequest {
    std::string brief;
    std::vector<std::string> materials;
    std::string previousDraft;
    std::string feedback;
};

struct PaperReviewRequest {
    std::string brief;
    std::string draft;
    std::vector<std::string> materials;
};

struct PaperDraftResult {
    std::string text;
    std::string error;
    bool ok() const { return error.empty() && !text.empty(); }
};

// Approve recommends sending the draft to the human owner; it is not final approval.
enum class PaperReviewDecision { None, Approve, Reject };

struct PaperReviewResult {
    PaperReviewDecision decision = PaperReviewDecision::None;
    std::string note;
    std::string error;
    bool ok() const { return error.empty() && decision != PaperReviewDecision::None; }
};

// Optional test transport; normal callers omit it. The input is one fresh,
// text-only exchange and the selected, configured model.
using PaperHandoffChat = std::function<ChatReply(const ModelConfig&, const std::vector<ChatMessage>&)>;

// Each request is synchronous, independent, and does not access PaperOffice.
// Pass a stable Config snapshot and only text authorized for this department.
PaperDraftResult requestPaperDraft(const Config& config, const PaperDraftRequest& request,
                                   const PaperHandoffChat& chat = {});
PaperReviewResult requestPaperReview(const Config& config, const PaperReviewRequest& request,
                                     const PaperHandoffChat& chat = {});

}  // namespace pc
