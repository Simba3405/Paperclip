// paperclip/include/paperclip/net/model_catalog.h
//
// Provider model catalogue: asks an OpenAI-compatible provider for the models
// it exposes so the settings page can offer a picker instead of hand-typed ids.
// The list is fetched on demand, never cached to disk and never persisted.
#pragma once

#include <string>
#include <vector>

namespace pc {

struct ModelCatalogEntry {
    std::string id;
    std::string owner;
};

struct ModelCatalogResult {
    std::vector<ModelCatalogEntry> models;
    long status = 0;
    std::string error;  // human readable, empty on success
    bool ok() const { return error.empty() && status >= 200 && status < 300; }
};

// "https://api.example.com/v1" -> "https://api.example.com/v1/models".
// A trailing slash or an existing "/models" suffix is normalised away, and a
// bare host gets an https:// prefix.
std::string modelsEndpoint(const std::string& baseUrl);

// Accepts {"data":[{"id","owned_by"}]}, {"models":[{"id"}]} and bare arrays of
// ids or objects. Ids are de-duplicated, sorted and capped at 2000 entries.
ModelCatalogResult parseModelCatalog(const std::string& body);

// GET modelsEndpoint(baseUrl). Transport problems surface as status 0 plus a
// short message; HTTP failures carry the status code.
ModelCatalogResult fetchModelCatalog(const std::string& baseUrl, const std::string& apiKey,
                                     int timeoutSec = 15);

}  // namespace pc
