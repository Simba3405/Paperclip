// paperclip/include/paperclip/core/config.h
// Typed application configuration. Loaded from Public/config.txt (v1 compatible,
// line based) and optionally overridden by Public/config.json (v2, richer).
//
// v2 additions (settings backend): named providers, tier bindings (planner/vision/
// recon/fighter/synth/chat), and the local vision-model tier/path. Legacy fields
// and methods are unchanged so existing code keeps working.
#pragma once

#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace pc {

struct ModelConfig {
    std::string name;       // alias used by routes
    std::string baseUrl;    // OpenAI compatible endpoint
    std::string apiKey;      // may be overridden by PC_PROVIDER_<ID>_KEY
    std::string model;      // model id
    bool vision = false;    // accepts image input
    int maxTokens = 1500;
    int timeoutSec = 120;
    std::map<std::string, std::string> extra;
};

// One remote/local model provider (settings panel entry).
struct Provider {
    std::string id;                 // "deepseek", "ollama", ...
    std::string label;              // human readable, shown in the UI
    std::string baseUrl;            // OpenAI-compatible endpoint
    std::string apiKey;             // empty = not configured (never hardcode keys)
    std::vector<std::string> models;  // known model ids for this provider
    std::string kind = "language"; // language | vision | both
    bool local = false;            // loopback/CPU model (no key needed)
    // Official console / API-key page, opened by the settings page ("前往控制台").
    // Empty for local providers (the UI shows "本地运行，无需登录").
    std::string consoleUrl;
    // Where this provider came from: "" (defaults/UI), "config" (config.json), or
    // "legacy" (merged from a config.txt text/vision line; settings shows "来自 config.txt").
    std::string source;

    bool acceptsVision() const { return kind == "vision" || kind == "both"; }
};

// A capability tier bound to one provider+model ("planner", "vision", ...).
struct TierBinding {
    std::string providerId;
    std::string model;
    bool valid() const { return !providerId.empty() && !model.empty(); }
};

// One selectable model for the Studio model-picker / "models" list.
struct ModelOption {
    std::string providerId;   // empty for legacy flat models
    std::string label;        // provider label
    std::string model;        // model id
    std::string baseUrl;      // endpoint shown in the model picker / diagnostics
    std::string kind = "language";  // language | vision | both
    bool local = false;
    bool vision = false;
    bool tierBound = false;   // referenced by a tier binding
    // True when the model can actually be called: provider has an API key, is a
    // local model, or the legacy config.txt row has a key. Studio filters on this.
    bool configured = false;
};

// Optional per-model pricing for the token dashboard (USD per 1M tokens).
struct ModelPrice {
    double inputPerMillion = 0;
    double outputPerMillion = 0;
    bool known() const { return inputPerMillion > 0 || outputPerMillion > 0; }
};

// One third-party MCP (Model Context Protocol) server, spawned over stdio.
// Config sources (in priority order): Public/config.json top-level "mcp_servers"
// array, then `option mcp_servers_json <json>` (v1 config fallback).
struct McpServerConfig {
    std::string name;                      // unique id, used in tool names mcp__<name>__<tool>
    std::string command;                   // executable (npx / uvx / python / .exe ...)
    std::vector<std::string> args;         // command line arguments
    std::map<std::string, std::string> env; // extra environment variables (inherit rest)
    int timeoutMs = 30000;                 // per-request timeout (initialize/tools/call)
    bool enabled = true;
};

// Headless browser automation (agent tools browser_*), implemented by
// platform::Browser (CDP). Disabled by default: Studio Basic switch writes
// "browser": {"enabled": true} into Public/config.json.
struct BrowserConfig {
    bool enabled = false;
    std::string executable;      // empty = auto-detect Edge/Chrome (PC_BROWSER_PATH)
    bool headless = true;
    std::string searchEngine = "duckduckgo";  // bing|google|duckduckgo (public result page)
    int maxResults = 8;
    int startTimeoutMs = 20000;
};

// Web search provider settings (agent tool <web_search>).
// provider: auto | tavily | brave | serpapi | ddg (DuckDuckGo anonymous fallback).
struct WebSearchConfig {
    std::string provider = "auto";  // auto = use keyed provider when configured, else ddg
    std::string apiKey;             // Brave/Tavily/SerpAPI key (env PC_WEB_SEARCH_KEY overrides)
    std::string baseUrl;            // optional endpoint override (tests / self-hosted proxy)
    int maxResults = 5;
    int timeoutMs = 8000;
    bool enabled = true;
    bool ddgFallback = true;  // Bing RSS failed -> try DuckDuckGo anonymous HTML
};

struct VisionConfig {
    bool enabled = true;
    bool enableUia = true;
    bool enableOcr = true;
    bool enableCv = true;
    bool includeCursor = true;
    bool dxgi = true;              // false forces GDI capture
    int outputIndex = -1;          // -1 = primary
    int ocrMaxWidth = 1600;        // downscale before OCR
    int agentShotWidth = 1280;     // screenshot width given to the multimodal model
    int workerThreads = 2;
    bool ocrOnDemand = false;      // only run OCR when a query needs it
    double captureFps = 15.0;
    // Local vision-model preset: builtin|tiny|balanced|vl3b|vl7b|custom
    std::string localModelTier = "builtin";
    std::string localModelPath;    // custom GGUF/llama-server path (tier=custom)
};

struct AgentConfig {
    // 0 = no hard step cap (long serial tasks). Budgets below are the safety valve.
    int maxSteps = 0;
    long long maxTokens = 0;      // 0 = unlimited
    int maxRunSeconds = 0;        // 0 = unlimited
    bool gameMode = false;
    int maxTeamAgents = 0;         // 0 = unlimited (model creates as many as needed); >0 = user cap
    int vlmMaxWidth = 1280;        // downscale screen crops before sending to a VLM
    bool dryRun = false;
    bool autoVerify = true;        // verify every UI action
    int retriesPerAction = 2;
    bool useGrounding = true;      // click by element instead of raw coords
    bool useLocalVision = true;
    std::string defaultRole = "build";
    int historyTokenBudget = 12000;
};

struct StudioConfig {
    bool enableOverlay = true;
    bool startHidden = false;
    int windowW = 1440;
    int windowH = 900;
    std::string hotkeyToggle = "ctrl+alt+p";
    std::string hotkeyRecord = "ctrl+alt+r";
};

class Config {
public:
    // Load v1 text config. Returns false only when the file is missing/empty.
    bool loadText(const std::string& path);
    // Load v2 JSON config; merges over the text config.
    bool loadJson(const std::string& path);
    // Load "Public/config.txt" then optional "Public/config.json" relative to app dir.
    bool loadDefault();
    // Apply the v1 "option <key> <value>" lines stored by loadText() into the typed
    // sections (max_steps, max_minutes, shot_width, cv/uia/ocr ...). Every loader that
    // uses config.txt must call this: ConfigStore::load() used to skip it, so editing
    // "option max_steps" in config.txt silently did nothing.
    void applyTextOptions();

    // --- models / routing (v1 semantics kept for compatibility) ---
    // Priority: explicit tier binding -> task policy (advanced/routine when enabled and keyed) -> legacy route.
    // GPT/OpenRouter is preferred for planner/coding/synth; DeepSeek for chat/fighter/recon.
    // Policy only selects providers with configured API key or local providers; never invents keys.
    const ModelConfig* route(const std::string& task) const;
    std::string routingPolicy() const;
    const ModelConfig* anyVision() const;
    const ModelConfig* anyText() const;
    const std::map<std::string, ModelConfig>& models() const { return models_; }
    bool hasModelFor(const std::string& task) const { return route(task) != nullptr; }

    // --- providers / tiers (v2 settings backend) ---
    const std::map<std::string, Provider>& providers() const { return providers_; }
    const Provider* provider(const std::string& id) const;
    void setProvider(const Provider& provider);
    bool removeProvider(const std::string& id);
    const std::map<std::string, TierBinding>& tiers() const { return tiers_; }
    void setTier(const std::string& tier, const std::string& providerId, const std::string& model);
    void clearTiers();
    // Local vision model preset (see VisionConfig::localModelTier).
    const std::string& visionModelTier() const { return vision_.localModelTier; }
    void setVisionModelTier(const std::string& tier, const std::string& path = "");

    // Environment overrides: PC_PROVIDER_<ID>_KEY / _BASE_URL, PC_TIER_<TIER>_PROVIDER /
    // _MODEL (useful for CI). Call after loading files.
    void applyEnvOverrides();

    // --- options (v1 "option key value") ---
    int optInt(const std::string& key, int fallback) const;
    bool optBool(const std::string& key, bool fallback) const;
    std::string optStr(const std::string& key, const std::string& fallback = "") const;
    double optDouble(const std::string& key, double fallback) const;
    void setOption(const std::string& key, const std::string& value) { options_[key] = value; }
    const std::map<std::string, std::string>& options() const { return options_; }
    const std::map<std::string, std::string>& routes() const { return routes_; }
    // Optional per-model pricing (USD per 1M tokens) for the token dashboard.
    const std::map<std::string, ModelPrice>& pricing() const { return pricing_; }
    // Merge config.txt legacy text/vision model rows into providers (apiKey/baseUrl/
    // models), mapping by host/model to the built-in provider ids. Aliases stay
    // routable; optional out map: legacy model alias -> (providerId, modelId).
    void mergeLegacyProviders(
        std::map<std::string, std::pair<std::string, std::string>>* aliasesOut = nullptr);
    // Legacy config.txt "text/vision" rows are re-merged on *every* load, so a user
    // who deletes the derived provider (Settings -> API) would get it straight back
    // after the next reload/save. Deleting one records it here (persisted as the
    // "legacy_providers_dismissed" option) and mergeLegacyProviders() skips it.
    void suppressLegacyProvider(const std::string& id);
    bool isLegacyProviderSuppressed(const std::string& id) const;
    // Providers the user deleted from Settings -> API (derived from config.txt rows).
    // Persisted as the "legacy_providers_dismissed" option (comma separated ids).
    std::vector<std::string> dismissedLegacyProviders() const;
    // Routes saved as "p:<provider>:<model>" by an earlier build must survive the
    // provider going away (deleted, or no longer merged because its config.txt key is
    // a placeholder): rewrite them to the equivalent legacy alias. Called after load.
    void repairDanglingRoutes();
    // Placeholder keys shipped in config.txt examples ("sk-填这里", "your-key", CJK
    // text) must never be treated as a configured credential.
    static bool isPlaceholderApiKey(const std::string& key);
    // Hide legacy config.txt model aliases that were merged into providers (they stay
    // callable through routes, but must not show as duplicate model entries).
    void hideLegacyModels(const std::set<std::string>& aliases) {
        for (auto& a : aliases) hiddenLegacyModels_.insert(a);
    }
    // Every selectable (provider, model) pair: providers + tiers + legacy models.
    std::vector<ModelOption> availableModels() const;
    // "language" | "vision" | "both" for a resolved model (provider-aware).
    std::string modelKind(const ModelConfig* model) const;
    // Model candidates for a Provider dropdown: configured provider.models, then
    // tier-bound models, then built-in preset candidates (dedup, config order first).
    // Includes models that /v1/models does not list (e.g. glm-4v-flash on DashScope/
    // BigModel accounts) and never drops the user's configured model.
    std::vector<std::string> modelCandidates(const std::string& providerId) const;
    // Chooser policy: an explicitly requested model id is ALWAYS preserved (manual
    // input / saved user choice); otherwise fall back to provider config -> tier ->
    // preset candidate. Never auto-overwrites a user-selected model with a "detected"
    // one, and never returns empty when the provider has candidates.
    std::string chooseModel(const std::string& providerId, const std::string& requested) const;
    // True when route("vision") resolves to a usable model (local models need no key).
    bool visionConfigured() const;

    // --- third-party MCP servers (stdio) ---
    BrowserConfig& browser() { return browser_; }
    const BrowserConfig& browser() const { return browser_; }
    // Effective switch: browser.enabled plus the Studio compatibility option
    // `browser_automation` (older Studio writes option browser_automation 1/0).
    bool browserEnabled() const;
    void setBrowser(const BrowserConfig& config) {
        browser_ = config;
        browserExplicit_ = true;  // explicit even when disabled=false
    }
    WebSearchConfig& webSearch() { return webSearch_; }
    const WebSearchConfig& webSearch() const { return webSearch_; }
    // Studio settings panel: set the whole struct, then ConfigStore::save() persists it.
    void setWebSearch(const WebSearchConfig& config) { webSearch_ = config; }
    const std::vector<McpServerConfig>& mcpServers() const { return mcpServers_; }
    void setMcpServers(const std::vector<McpServerConfig>& servers) { mcpServers_ = servers; }
    // Parse a JSON array (or {"servers":[...]}) of MCP server entries; tolerant:
    // malformed entries are skipped (no exception).
    void parseMcpServersJson(const std::string& jsonText);
    void setPrice(const std::string& modelId, double inputPerMillion, double outputPerMillion) {
        ModelPrice price;
        price.inputPerMillion = inputPerMillion;
        price.outputPerMillion = outputPerMillion;
        pricing_[modelId] = price;
    }
    void setRoute(const std::string& task, const std::string& modelName) { routes_[task] = modelName; }

    // --- typed sections ---
    VisionConfig& vision() { return vision_; }
    const VisionConfig& vision() const { return vision_; }
    AgentConfig& agent() { return agent_; }
    const AgentConfig& agent() const { return agent_; }
    StudioConfig& studio() { return studio_; }
    const StudioConfig& studio() const { return studio_; }

    // Human-readable summary of what is configured (no secrets).
    std::string describe() const;

private:
    // Providers/tiers are materialised as synthetic ModelConfig entries named
    // "p:<providerId>:<model>" so route() can hand out stable pointers.
    void rebuildProviderModels();

    std::map<std::string, ModelConfig> models_;
    std::map<std::string, std::string> routes_;
    std::map<std::string, std::string> options_;
    std::map<std::string, Provider> providers_;
    std::map<std::string, TierBinding> tiers_;
    std::map<std::string, ModelPrice> pricing_;
    std::set<std::string> hiddenLegacyModels_;
    std::vector<McpServerConfig> mcpServers_;
    WebSearchConfig webSearch_;
    BrowserConfig browser_;
    bool browserExplicit_ = false;  // browser.enabled came from explicit config/API
    VisionConfig vision_;
    AgentConfig agent_;
    StudioConfig studio_;
};

// Provider presets for the settings UI (base URLs + model lists only; no keys).
std::vector<Provider> defaultProviderTemplates();

}  // namespace pc
