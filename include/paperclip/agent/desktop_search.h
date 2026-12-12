#pragma once

#include <string>

namespace pc {

// Extract the app's display name from a recognized Windows Search UIA label.
// An empty result means the label alone is not sufficient to launch it.
std::string windowsSearchAppName(const std::string& accessibleName);

// QQ exposes contacts and related search as different UIA rows.
std::string qqContactName(const std::string& accessibleName, const std::string& className);
std::string qqContactLookupKey(const std::string& name);
bool qqRelatedSearchRow(const std::string& className);

}  // namespace pc
