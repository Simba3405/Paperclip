// paperclip/tests/test_model_catalog.cpp
// Unit tests for the provider model catalogue helpers (no network access).
#include "test_framework.h"

#include <string>

#include "paperclip/net/model_catalog.h"

using namespace pc;

PC_TEST(model_catalog, endpoint_normalisation) {
    PC_CHECK_STR_EQ(modelsEndpoint("https://api.example.com/v1"), "https://api.example.com/v1/models");
    PC_CHECK_STR_EQ(modelsEndpoint("https://api.example.com/v1/"), "https://api.example.com/v1/models");
    PC_CHECK_STR_EQ(modelsEndpoint("https://api.example.com/v1/models"), "https://api.example.com/v1/models");
    PC_CHECK_STR_EQ(modelsEndpoint("api.example.com"), "https://api.example.com/models");
    PC_CHECK_STR_EQ(modelsEndpoint("  "), "");
}

PC_TEST(model_catalog, parses_openai_shape) {
    const auto result = parseModelCatalog(
        R"({"object":"list","data":[{"id":"b-model","owned_by":"acme"},{"id":"a-model","owned_by":"acme"}]})");
    PC_CHECK(result.ok());
    PC_CHECK_EQ(result.models.size(), size_t{2});
    PC_CHECK_STR_EQ(result.models[0].id, "a-model");
    PC_CHECK_STR_EQ(result.models[1].id, "b-model");
    PC_CHECK_STR_EQ(result.models[0].owner, "acme");
}

PC_TEST(model_catalog, parses_models_and_bare_arrays) {
    const auto wrapped = parseModelCatalog(R"({"models":[{"id":"glm-4"},{"name":"glm-4-flash"}]})");
    PC_CHECK_EQ(wrapped.models.size(), size_t{2});
    const auto bareIds = parseModelCatalog(R"(["alpha","beta"])");
    PC_CHECK_EQ(bareIds.models.size(), size_t{2});
    PC_CHECK_STR_EQ(bareIds.models[0].id, "alpha");
    const auto bareObjects = parseModelCatalog(R"([{"model":"m1"}])");
    PC_CHECK_EQ(bareObjects.models.size(), size_t{1});
    PC_CHECK_STR_EQ(bareObjects.models[0].id, "m1");
}

PC_TEST(model_catalog, dedupes_and_skips_empty_ids) {
    const auto result = parseModelCatalog(R"({"data":[{"id":"x"},{"id":"x"},{"id":""},{}]})");
    PC_CHECK_EQ(result.models.size(), size_t{1});
    PC_CHECK_STR_EQ(result.models[0].id, "x");
}

PC_TEST(model_catalog, rejects_malformed_body) {
    PC_CHECK(!parseModelCatalog("not json").ok());
    PC_CHECK(!parseModelCatalog("").ok());
    PC_CHECK(!parseModelCatalog(R"({"object":"list"})").ok());
}

PC_TEST(model_catalog, empty_catalogue_is_valid) {
    const auto result = parseModelCatalog(R"({"data":[]})");
    PC_CHECK(result.ok());
    PC_CHECK(result.models.empty());
}

PC_TEST(model_catalog, fetch_rejects_empty_base_url) {
    const auto result = fetchModelCatalog("", "key", 1);
    PC_CHECK(!result.ok());
    PC_CHECK_STR_EQ(result.error, "empty base url");
    PC_CHECK_EQ(result.status, 0L);
}
