#pragma once

namespace pc {

// Static, trusted UTF-8 instructions for the Windows desktop workflow only.
// Append to the system prompt; never mix dialogue or observations into this text.
const char* desktopOperationSkillPrompt() noexcept;

}  // namespace pc
