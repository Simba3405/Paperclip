// paperclip/src/net/model_catalog.cpp
#include "paperclip/net/model_catalog.h"

#include <algorithm>
#include <cctype>

#include "json.hpp"
#include "paperclip/net/http.h"

namespace pc {
namespace {

std::string trim(const std::string& text) {
    size_t begin = 0;
    while (begin < text.size() && std::isspace(static_cast<unsigned char>(text[begin]))) ++begin;
    size_t end = text.size();
    while (end > begin && std::isspace(static_cast<unsigned char>(text[end - 1]))) --end;
    return text.substr(begin, end - begin);
}

std::string shorten(std::string text, size_t limit) {
    if (text.size() > limit) {
        text.resize(limit);
        text += "…";
    }
    for (char& c : text)
        if (c == '\r' || c == '\n') c = ' ';
    return text;
}

}  // namespace

std::string modelsEndpoint(const std::string& baseUrl) {
    std::string url = trim(baseUrl);
    while (!url.empty() && (url.back() == '/' || url.back() == '\\')) url.pop_back();
    while (url.size() >= 7 && url.compare(url.size() - 7, 7, "/models") == 0) {
        url.erase(url.size() - 7);
        while (!url.empty() && url.back() == '/') url.pop_back();
    }
    url = trim(url);
    if (url.empty()) return {};
    if (url.find("://") == std::string::npos) url = "https://" + url;
    return url + "/models";
}

ModelCatalogResult parseModelCatalog(const std::string& body) {
    ModelCatalogResult result;
    // The project builds with JSON_NOEXCEPTION=1, where the throwing overload aborts on
    // malformed input; always parse with the error-code overload and inspect the result.
    const nlohmann::json root = nlohmann::json::parse(body, nullptr, false);
    if (root.is_discarded()) {
        result.error = "invalid json";
        return result;
    }
    const nlohmann::json* items = nullptr;
    if (root.is_array()) {
        items = &root;
    } else if (root.is_object()) {
        for (const char* key : {"data", "models", "result"}) {
            const auto it = root.find(key);
            if (it != root.end() && it->is_array()) {
                items = &(*it);
                break;
            }
        }
    }
    if (!items) {
        result.error = "invalid json";
        return result;
    }
    std::vector<ModelCatalogEntry> entries;
    for (const auto& item : *items) {
        ModelCatalogEntry entry;
        if (item.is_string()) {
            entry.id = trim(item.get<std::string>());
        } else if (item.is_object()) {
            for (const char* key : {"id", "name", "model"}) {
                const auto it = item.find(key);
                if (it != item.end() && it->is_string()) {
                    entry.id = trim(it->get<std::string>());
                    if (!entry.id.empty()) break;
                }
            }
            const auto owner = item.find("owned_by");
            if (owner != item.end() && owner->is_string()) entry.owner = trim(owner->get<std::string>());
        }
        if (entry.id.empty()) continue;
        const bool duplicate = std::any_of(entries.begin(), entries.end(),
                                           [&entry](const ModelCatalogEntry& other) { return other.id == entry.id; });
        if (duplicate) continue;
        entry.id = shorten(entry.id, 200);
        entry.owner = shorten(entry.owner, 200);
        entries.push_back(entry);
        if (entries.size() >= 2000) break;
    }
    std::sort(entries.begin(), entries.end(), [](const ModelCatalogEntry& a, const ModelCatalogEntry& b) {
        return a.id < b.id;
    });
    result.models = std::move(entries);
    result.status = 200;
    return result;
}

ModelCatalogResult fetchModelCatalog(const std::string& baseUrl, const std::string& apiKey, int timeoutSec) {
    ModelCatalogResult result;
    const std::string url = modelsEndpoint(baseUrl);
    if (url.empty()) {
        result.error = "empty base url";
        return result;
    }
    std::vector<std::string> headers{"Accept: application/json"};
    if (!apiKey.empty()) headers.push_back("Authorization: Bearer " + apiKey);
    const HttpResponse reply = Http::get(url, headers, timeoutSec);
    result.status = reply.status;
    if (!reply.error.empty()) {
        result.error = shorten("transport: " + reply.error, 300);
        return result;
    }
    if (!reply.ok()) {
        result.error = shorten("http " + std::to_string(reply.status) + ": " + reply.body, 300);
        return result;
    }
    auto parsed = parseModelCatalog(reply.body);
    parsed.status = reply.status;
    return parsed;
}

}  // namespace pc
