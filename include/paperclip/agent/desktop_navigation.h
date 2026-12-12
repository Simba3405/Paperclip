#pragma once

#include <string>

namespace pc {

enum class DesktopOpenStatus { Failed, AlreadyOpen, Located, Verified };

struct DesktopOpenResult {
    DesktopOpenStatus status = DesktopOpenStatus::Failed;
    std::string message;
};

// An explicit local workflow. No model, screenshot, chat contents, or text input.
DesktopOpenResult openDesktopItem(const std::string& windowTitle, const std::string& item, bool dryRun = false);

}  // namespace pc
