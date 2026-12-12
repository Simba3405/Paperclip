#include "paperclip/agent/desktop_search.h"

#include "paperclip/core/util.h"

namespace pc {

std::string windowsSearchAppName(const std::string& accessibleName) {
    // These are row-label formats, not a search for an app-related word anywhere
    // in a result. Unrecognized providers/localizations must remain read-only.
    if (accessibleName.size() > 512 || accessibleName.find_first_of("\r\n\t") != std::string::npos ||
        accessibleName.find('\0') != std::string::npos) return {};
    const auto normalized = replaceAll(trim(accessibleName), u8"，", ",");
    const auto first = normalized.find(',');
    if (first == std::string::npos) return {};
    const auto second = normalized.find(',', first + 1);
    auto name = trim(normalized.substr(0, first));
    if (name.empty()) return {};
    auto category = trim(normalized.substr(first + 1, second == std::string::npos ? second : second - first - 1));
    for (char& ch : category) if (ch >= 'A' && ch <= 'Z') ch += 'a' - 'A';
    if (category != "app" && category != u8"应用") return {};
    if (second != std::string::npos) {
        auto hint = trim(normalized.substr(second + 1));
        for (char& ch : hint) if (ch >= 'A' && ch <= 'Z') ch += 'a' - 'A';
        if (hint != "press right to see options" && hint != "press right arrow to see options" &&
            hint != u8"按右键查看选项" && hint != u8"按向右键查看选项") return {};
    }
    return name;
}

namespace {
bool hasClassToken(const std::string& classes, const std::string& token) {
    const auto parts = split(classes, ' ');
    for (const auto& part : parts) if (part == token) return true;
    return false;
}
}  // namespace

bool qqRelatedSearchRow(const std::string& className) {
    return hasClassToken(className, "related-search-list__item");
}

std::string qqContactName(const std::string& accessibleName, const std::string& className) {
    if (accessibleName.size() > 512 || accessibleName.find_first_of("\r\n\t") != std::string::npos ||
        accessibleName.find('\0') != std::string::npos || qqRelatedSearchRow(className) ||
        hasClassToken(className, "create-group-item") ||
        (!hasClassToken(className, "search-result-list") && !hasClassToken(className, "search-result-item")))
        return {};
    const auto label = trim(accessibleName);
    const std::string suffix = u8" 联系人";
    if (label.size() <= suffix.size() || label.compare(label.size() - suffix.size(), suffix.size(), suffix) != 0)
        return {};
    return trim(label.substr(0, label.size() - suffix.size()));
}

std::string qqContactLookupKey(const std::string& name) {
    auto key = replaceAll(replaceAll(name, " ", ""), u8"　", "");
    for (char& ch : key) if (ch >= 'A' && ch <= 'Z') ch += 'a' - 'A';
    return key;
}

}  // namespace pc
