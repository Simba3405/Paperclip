// paperclip/src/core/config.cpp
#include "paperclip/core/config.h"

#include <algorithm>
#include <set>
#include <cstdlib>
#include <fstream>
#include <sstream>

#include "json.hpp"
#include "paperclip/core/log.h"
#include "paperclip/core/util.h"

using nlohmann::json;

namespace pc {

// ------------------------------ v1 text format ------------------------------
bool Config::loadText(const std::string& path) {
    std::string text = readTextFile(path);
    if (text.empty()) return false;

    std::istringstream lines(text);
    std::string line;
    while (std::getline(lines, line)) {
        line = trim(line);
        if (line.empty() || line[0] == '#') continue;
        std::istringstream ls(line);
        std::string tag;
        ls >> tag;
        if (tag == "vision" || tag == "text") {
            // v1: vision <name> <base_url> <api_key> <model>
            // v1 legacy (README): vision <base_url> <api_key> <model>  (name auto "default")
            std::vector<std::string> parts;
            std::string tok;
            while (ls >> tok) parts.push_back(tok);
            ModelConfig m;
            m.vision = (tag == "vision");
            if (parts.size() >= 4) {
                m.name = parts[0];
                m.baseUrl = parts[1];
                m.apiKey = parts[2];
                m.model = parts[3];
            } else if (parts.size() == 3) {
                m.name = tag;
                m.baseUrl = parts[0];
                m.apiKey = parts[1];
                m.model = parts[2];
            } else {
                continue;
            }
            models_[m.name] = m;
        } else if (tag == "route") {
            std::string task, name;
            ls >> task >> name;
            if (!task.empty() && !name.empty()) routes_[task] = name;
        } else if (tag == "option") {
            std::string key;
            std::string value;
            ls >> key;
            std::getline(ls, value);
            value = trim(value);
            if (!key.empty()) options_[key] = value;
        }
    }
    // MCP servers via v1 fallback option: option mcp_servers_json <json>
    auto mcpOpt = options_.find("mcp_servers_json");
    if (mcpOpt != options_.end() && !mcpOpt->second.empty()) parseMcpServersJson(mcpOpt->second);
    // Web search via v1 options: option web_search_* ...
    if (options_.count("browser_enabled")) {
        browser_.enabled = optBool("browser_enabled", false);
        browserExplicit_ = true;
    }
    // Studio compatibility alias (studio_settings writes option browser_automation).
    if (!options_.count("browser_enabled") && options_.count("browser_automation"))
        browser_.enabled = optBool("browser_automation", false);
    if (options_.count("browser_executable")) browser_.executable = optStr("browser_executable", "");
    if (options_.count("browser_search_engine"))
        browser_.searchEngine = optStr("browser_search_engine", "duckduckgo");
    if (options_.count("browser_max_results"))
        browser_.maxResults = optInt("browser_max_results", browser_.maxResults);
    if (options_.count("browser_start_timeout_ms"))
        browser_.startTimeoutMs = optInt("browser_start_timeout_ms", browser_.startTimeoutMs);
    if (options_.count("web_search_provider")) webSearch_.provider = optStr("web_search_provider", "auto");
    if (options_.count("web_search_key")) webSearch_.apiKey = optStr("web_search_key", "");
    if (options_.count("web_search_api_key")) webSearch_.apiKey = optStr("web_search_api_key", "");
    if (options_.count("web_search_base_url")) webSearch_.baseUrl = optStr("web_search_base_url", "");
    if (options_.count("web_search_max_results"))
        webSearch_.maxResults = optInt("web_search_max_results", webSearch_.maxResults);
    if (options_.count("web_search_timeout_ms"))
        webSearch_.timeoutMs = optInt("web_search_timeout_ms", webSearch_.timeoutMs);
    if (options_.count("web_search_enabled")) webSearch_.enabled = optBool("web_search_enabled", true);
    if (options_.count("web_search_ddg_fallback"))
        webSearch_.ddgFallback = optBool("web_search_ddg_fallback", true);
    return !models_.empty();
}

// ------------------------------ MCP servers (stdio) ------------------------------
// Accepts a JSON array of server entries, or {"servers":[...]}. Tolerant: any bad
// entry is skipped instead of failing the whole config.
void Config::parseMcpServersJson(const std::string& jsonText) {
    if (jsonText.empty()) return;
    // Project builds with JSON_NOEXCEPTION=1: the throwing overload aborts on bad
    // input, so always use the non-throwing parse here (bad config must not crash).
    json j = json::parse(jsonText, nullptr, false);
    if (j.is_discarded()) return;
    const json* arr = nullptr;
    if (j.is_array()) {
        arr = &j;
    } else if (j.is_object()) {
        if (j.contains("servers") && j["servers"].is_array()) arr = &j["servers"];
        else if (j.contains("mcp_servers") && j["mcp_servers"].is_array()) arr = &j["mcp_servers"];
    }
    if (!arr) return;
    std::vector<McpServerConfig> parsed;
    for (const auto& item : *arr) {
        if (!item.is_object()) continue;
        McpServerConfig s;
        s.name = item.value("name", "");
        s.command = item.value("command", "");
        if (s.name.empty() || s.command.empty()) continue;
        if (item.contains("args") && item["args"].is_array()) {
            for (const auto& a : item["args"]) {
                if (a.is_string()) s.args.push_back(a.get<std::string>());
                else if (!a.is_null()) s.args.push_back(a.dump());
            }
        }
        if (item.contains("env") && item["env"].is_object()) {
            for (auto it = item["env"].begin(); it != item["env"].end(); ++it) {
                if (it.value().is_string()) s.env[it.key()] = it.value().get<std::string>();
                else if (!it.value().is_null()) s.env[it.key()] = it.value().dump();
            }
        }
        s.timeoutMs = item.value("timeoutMs", item.value("timeout_ms", 30000));
        if (s.timeoutMs <= 0) s.timeoutMs = 30000;
        s.enabled = item.value("enabled", true);
        // De-duplicate by name (last one wins) so reload stays deterministic.
        bool replaced = false;
        for (auto& existing : parsed) {
            if (existing.name == s.name) {
                existing = s;
                replaced = true;
                break;
            }
        }
        if (!replaced) parsed.push_back(s);
    }
    mcpServers_ = parsed;
}

// ------------------------------ v2 JSON ------------------------------
static bool jsonHas(const json& j, const char* key) { return j.contains(key) && !j[key].is_null(); }

bool Config::loadJson(const std::string& path) {
    std::string text = readTextFile(path);
    if (text.empty()) return false;
    json j;
    try {
        j = json::parse(text);
    } catch (...) {
        return false;
    }
    if (!j.is_object()) return false;

    if (jsonHas(j, "models") && j["models"].is_object()) {
        for (auto it = j["models"].begin(); it != j["models"].end(); ++it) {
            const json& v = it.value();
            ModelConfig m;
            m.name = it.key();
            m.baseUrl = v.value("base_url", v.value("baseUrl", ""));
            m.apiKey = v.value("api_key", v.value("apiKey", ""));
            m.model = v.value("model", "");
            m.vision = v.value("vision", false);
            m.maxTokens = v.value("max_tokens", 1500);
            m.timeoutSec = v.value("timeout_sec", 120);
            if (m.baseUrl.empty() || m.model.empty()) continue;
            models_[m.name] = m;
        }
    }
    if (jsonHas(j, "routes") && j["routes"].is_object()) {
        for (auto it = j["routes"].begin(); it != j["routes"].end(); ++it)
            if (it.value().is_string()) routes_[it.key()] = it.value().get<std::string>();
    }
    // Optional pricing table: {"gpt-4o-mini": {"input": 0.15, "output": 0.6}, ...}
    if (jsonHas(j, "pricing") && j["pricing"].is_object()) {
        for (auto it = j["pricing"].begin(); it != j["pricing"].end(); ++it) {
            if (!it.value().is_object()) continue;
            ModelPrice price;
            price.inputPerMillion =
                it.value().value("input", it.value().value("input_per_million", 0.0));
            price.outputPerMillion =
                it.value().value("output", it.value().value("output_per_million", 0.0));
            pricing_[it.key()] = price;
        }
    }
    if (jsonHas(j, "options") && j["options"].is_object()) {
        for (auto it = j["options"].begin(); it != j["options"].end(); ++it) {
            if (it.value().is_string())
                options_[it.key()] = it.value().get<std::string>();
            else if (it.value().is_number() || it.value().is_boolean())
                options_[it.key()] = it.value().dump();
        }
    }
    // ---- MCP servers (stdio): top-level array, or v1 fallback option ----
    if (jsonHas(j, "mcp_servers")) {
        parseMcpServersJson(j["mcp_servers"].dump());
    } else {
        auto mcpIt = options_.find("mcp_servers_json");
        if (mcpIt != options_.end() && !mcpIt->second.empty()) parseMcpServersJson(mcpIt->second);
    }
    if (jsonHas(j, "vision") && j["vision"].is_object()) {
        const json& v = j["vision"];
        vision_.enabled = v.value("enabled", vision_.enabled);
        vision_.enableUia = v.value("uia", vision_.enableUia);
        vision_.enableOcr = v.value("ocr", vision_.enableOcr);
        vision_.enableCv = v.value("cv", vision_.enableCv);
        vision_.includeCursor = v.value("cursor", vision_.includeCursor);
        vision_.dxgi = v.value("dxgi", vision_.dxgi);
        vision_.outputIndex = v.value("output_index", vision_.outputIndex);
        vision_.ocrMaxWidth = v.value("ocr_max_width", vision_.ocrMaxWidth);
        vision_.agentShotWidth = v.value("shot_width", vision_.agentShotWidth);
        vision_.workerThreads = v.value("worker_threads", vision_.workerThreads);
        vision_.ocrOnDemand = v.value("ocr_on_demand", vision_.ocrOnDemand);
        vision_.captureFps = v.value("capture_fps", vision_.captureFps);
        vision_.localModelTier = v.value("local_model_tier", vision_.localModelTier);
        vision_.localModelPath = v.value("local_model_path", vision_.localModelPath);
    }
    // ---- v2 providers: object map {"deepseek": {...}} or array [{id:...}] ----
    auto parseProvider = [this](const json& v) {
        Provider p;
        p.id = v.value("id", "");
        p.label = v.value("label", p.id);
        p.baseUrl = v.value("base_url", v.value("baseUrl", ""));
        p.apiKey = v.value("api_key", v.value("apiKey", ""));
        p.kind = v.value("kind", "language");
        p.local = v.value("local", false);
        p.consoleUrl = v.value("console_url", v.value("consoleUrl", ""));
        p.source = v.value("source", "");
        if (v.contains("models") && v["models"].is_array()) {
            for (auto& m : v["models"])
                if (m.is_string()) p.models.push_back(m.get<std::string>());
        }
        p.local = p.local || p.baseUrl.find("127.0.0.1") != std::string::npos ||
                  p.baseUrl.find("localhost") != std::string::npos;
        if (!p.id.empty()) providers_[p.id] = p;
    };
    if (jsonHas(j, "providers")) {
        if (j["providers"].is_object()) {
            for (auto it = j["providers"].begin(); it != j["providers"].end(); ++it) {
                if (!it.value().is_object()) continue;
                json v = it.value();
                if (!v.contains("id")) v["id"] = it.key();
                parseProvider(v);
            }
        } else if (j["providers"].is_array()) {
            for (auto& v : j["providers"])
                if (v.is_object()) parseProvider(v);
        }
    }
    // ---- v2 tiers: {"planner": {"provider":"deepseek","model":"chat"}} or "deepseek/chat" ----
    if (jsonHas(j, "tiers") && j["tiers"].is_object()) {
        for (auto it = j["tiers"].begin(); it != j["tiers"].end(); ++it) {
            TierBinding b;
            if (it.value().is_object()) {
                b.providerId = it.value().value("provider", it.value().value("provider_id", ""));
                b.model = it.value().value("model", "");
            } else if (it.value().is_string()) {
                const std::string text = it.value().get<std::string>();
                const size_t slash = text.find('/');
                if (slash != std::string::npos) {
                    b.providerId = text.substr(0, slash);
                    b.model = text.substr(slash + 1);
                } else {
                    b.providerId = text;
                }
            }
            if (!b.providerId.empty()) tiers_[it.key()] = b;
        }
    }
    bool browserEnabledExplicit = false;
    if (jsonHas(j, "browser") && j["browser"].is_object()) {
        const json& b = j["browser"];
        browserEnabledExplicit = b.contains("enabled");
        if (browserEnabledExplicit) browserExplicit_ = true;
        browser_.enabled = b.value("enabled", browser_.enabled);
        browser_.executable = b.value("executable", browser_.executable);
        browser_.headless = b.value("headless", browser_.headless);
        browser_.searchEngine = b.value("search_engine", browser_.searchEngine);
        browser_.maxResults = b.value("max_results", browser_.maxResults);
        browser_.startTimeoutMs = b.value("start_timeout_ms", browser_.startTimeoutMs);
        // Studio older JSON may use browser.automation instead of browser.enabled.
        if (!b.contains("enabled") && b.contains("automation")) {
            browser_.enabled = b.value("automation", false);
            browserEnabledExplicit = true;
            browserExplicit_ = true;
        }
    }
    if (jsonHas(j, "web_search") && j["web_search"].is_object()) {
        const json& w = j["web_search"];
        webSearch_.provider = w.value("provider", webSearch_.provider);
        webSearch_.apiKey = w.value("api_key", w.value("apiKey", webSearch_.apiKey));
        webSearch_.baseUrl = w.value("base_url", w.value("baseUrl", webSearch_.baseUrl));
        webSearch_.maxResults = w.value("max_results", webSearch_.maxResults);
        webSearch_.timeoutMs = w.value("timeout_ms", webSearch_.timeoutMs);
        webSearch_.enabled = w.value("enabled", webSearch_.enabled);
        webSearch_.ddgFallback = w.value("ddg_fallback", webSearch_.ddgFallback);
    }
    if (jsonHas(j, "agent") && j["agent"].is_object()) {
        const json& v = j["agent"];
        agent_.maxSteps = v.value("max_steps", agent_.maxSteps);
        agent_.maxTokens = v.value("max_tokens", agent_.maxTokens);
        agent_.maxRunSeconds = v.value("max_run_seconds", agent_.maxRunSeconds);
        agent_.gameMode = v.value("game_mode", agent_.gameMode);
        agent_.maxTeamAgents = v.value("max_team_agents", agent_.maxTeamAgents);
        agent_.vlmMaxWidth = v.value("vlm_max_width", agent_.vlmMaxWidth);
        agent_.dryRun = v.value("dry_run", agent_.dryRun);
        agent_.autoVerify = v.value("auto_verify", agent_.autoVerify);
        agent_.retriesPerAction = v.value("retries", agent_.retriesPerAction);
        agent_.useGrounding = v.value("use_grounding", agent_.useGrounding);
        agent_.useLocalVision = v.value("use_local_vision", agent_.useLocalVision);
        agent_.defaultRole = v.value("default_role", agent_.defaultRole);
        agent_.historyTokenBudget = v.value("history_token_budget", agent_.historyTokenBudget);
    }
    // v2 permissions: mirrors the config.txt "option allow_* " knobs so the
    // Studio permissions panel has a single source of truth.
    if (jsonHas(j, "permissions") && j["permissions"].is_object()) {
        const json& v = j["permissions"];
        auto optBoolToStr = [](const json& value) {
            if (value.is_boolean()) return value.get<bool>() ? std::string("1") : std::string("0");
            if (value.is_number()) return std::string(value.get<double>() != 0 ? "1" : "0");
            if (value.is_string()) return value.get<std::string>();
            return std::string();
        };
        if (v.contains("allow_ui")) options_["allow_ui"] = optBoolToStr(v["allow_ui"]);
        if (v.contains("require_approval_ui"))
            options_["require_approval_ui"] = optBoolToStr(v["require_approval_ui"]);
        if (v.contains("require_approval_shell"))
            options_["require_approval_shell"] = optBoolToStr(v["require_approval_shell"]);
        if (v.contains("allow_shell")) options_["allow_shell"] = optBoolToStr(v["allow_shell"]);
        if (v.contains("allow_file_write"))
            options_["allow_file_write"] = optBoolToStr(v["allow_file_write"]);
        if (v.contains("dry_run")) {
            const bool dry = v["dry_run"].is_boolean() ? v["dry_run"].get<bool>() : false;
            agent_.dryRun = dry;
            options_["dry_run"] = dry ? "1" : "0";
        }
        if (v.contains("denied") && v["denied"].is_array()) {
            std::string denied;
            for (auto& d : v["denied"]) {
                if (!d.is_string()) continue;
                if (!denied.empty()) denied += ",";
                denied += d.get<std::string>();
            }
            if (!denied.empty()) options_["deny_tools"] = denied;
        } else if (v.contains("deny_tools") && v["deny_tools"].is_string()) {
            options_["deny_tools"] = v["deny_tools"].get<std::string>();
        }
    }
    if (jsonHas(j, "studio") && j["studio"].is_object()) {
        const json& v = j["studio"];
        studio_.enableOverlay = v.value("overlay", studio_.enableOverlay);
        studio_.startHidden = v.value("start_hidden", studio_.startHidden);
        studio_.windowW = v.value("width", studio_.windowW);
        studio_.windowH = v.value("height", studio_.windowH);
        studio_.windowH = v.value("height", studio_.windowH);
        studio_.hotkeyToggle = v.value("hotkey_toggle", studio_.hotkeyToggle);
        studio_.hotkeyRecord = v.value("hotkey_record", studio_.hotkeyRecord);
    }
    // Studio compatibility: options.browser_automation (when browser.enabled is
    // absent) also enables browser automation.
    if (!browserEnabledExplicit && !options_.count("browser_enabled") &&
        options_.count("browser_automation")) {
        browser_.enabled = optBool("browser_automation", false);
        if (browser_.enabled) browserExplicit_ = false;  // alias, not explicit config
    }
    rebuildProviderModels();
    return true;
}

bool Config::loadDefault() {
    std::string base = moduleDir();
    bool okText = loadText(base + "Public/config.txt");
    if (!okText) okText = loadText("Public/config.txt");
    loadJson(base + "Public/config.json");
    applyTextOptions();
    rebuildProviderModels();
    applyEnvOverrides();
    mergeLegacyProviders();  // config.txt-only installs still get provider rows with keys
    return okText || !models_.empty();
}

void Config::applyTextOptions() {
    // v1 "option <key> <value>" lines -> typed sections (the old config keeps working).
    if (options_.count("max_steps")) agent_.maxSteps = optInt("max_steps", agent_.maxSteps);
    if (options_.count("max_tokens")) agent_.maxTokens = optInt("max_tokens", 0);
    if (options_.count("max_minutes")) agent_.maxRunSeconds = optInt("max_minutes", 0) * 60;
    if (options_.count("game_mode")) agent_.gameMode = optInt("game_mode", 0) != 0;
    if (options_.count("max_team_agents")) agent_.maxTeamAgents = optInt("max_team_agents", 0);
    if (options_.count("vlm_max_width")) agent_.vlmMaxWidth = optInt("vlm_max_width", 1280);
    if (options_.count("shot_width")) vision_.agentShotWidth = optInt("shot_width", vision_.agentShotWidth);
    if (options_.count("dry_run")) agent_.dryRun = optBool("dry_run", agent_.dryRun);
    if (options_.count("ocr")) vision_.enableOcr = optBool("ocr", vision_.enableOcr);
    if (options_.count("uia")) vision_.enableUia = optBool("uia", vision_.enableUia);
    if (options_.count("cv")) vision_.enableCv = optBool("cv", vision_.enableCv);
    if (options_.count("capture_fps")) vision_.captureFps = optDouble("capture_fps", vision_.captureFps);
}

// ------------------------------ accessors ------------------------------
const ModelConfig* Config::route(const std::string& task) const {
    // 1) Explicit v2 tier binding wins when it is actually callable. Do not let
    // an empty preset silently shadow the safe automatic policy fallback.
    auto tier = tiers_.find(task);
    if (tier != tiers_.end() && tier->second.valid()) {
        const Provider* p = provider(tier->second.providerId);
        auto m = models_.find("p:" + tier->second.providerId + ":" + tier->second.model);
        if (m != models_.end() && p && (p->local || !p->apiKey.empty())) return &m->second;
    }

    // 2) Automatic task routing. GPT/OpenRouter is the requested default for
    // advanced work; routine work prefers DeepSeek. Only configured providers are
    // considered, so this policy never invents credentials.
    const std::string policy = routingPolicy();
    if (policy != "off" && policy != "manual" && policy != "none") {
        std::vector<std::pair<std::string, std::vector<std::string>>> candidates;
        const std::string t = toLower(trim(task));
        if (t == "planner" || t == "coding" || t == "synth") {
            if (policy == "deepseek_first" || policy == "cost_saver") {
                candidates = {{"deepseek", {"deepseek-reasoner", "deepseek-chat", "deepseek-flash"}},
                              {"openrouter", {"openai/gpt-4o-mini", "openai/gpt-4o", "openai/gpt-4.1"}},
                              {"openai", {"gpt-4o-mini", "gpt-4o", "gpt-4.1"}}};
            } else {
                candidates = {{"openrouter", {"openai/gpt-4.1", "openai/gpt-4o", "openai/gpt-4o-mini"}},
                              {"openai", {"gpt-4.1", "gpt-4o", "gpt-4o-mini"}},
                              {"deepseek", {"deepseek-reasoner", "deepseek-chat", "deepseek-flash"}}};
            }
        } else if (t == "chat" || t == "fighter") {
            candidates = {{"deepseek", {"deepseek-flash", "deepseek-chat", "deepseek-reasoner"}}};
        }
        for (const auto& group : candidates) {
            const Provider* p = provider(group.first);
            if (p == nullptr || (!p->local && p->apiKey.empty())) continue;
            for (const std::string& model : group.second) {
                if (std::find(p->models.begin(), p->models.end(), model) == p->models.end()) continue;
                auto m = models_.find("p:" + p->id + ":" + model);
                if (m != models_.end()) return &m->second;
            }
        }
    }

    // 3) Legacy route compatibility fallback. Preserve existing explicit routes;
    // a deployed config can still direct tasks to its chosen model.
    auto it = routes_.find(task);
    if (it == routes_.end()) return nullptr;
    auto m = models_.find(it->second);
    return m == models_.end() ? nullptr : &m->second;
}

const ModelConfig* Config::anyVision() const {
    for (auto& kv : models_)
        if (kv.second.vision) return &kv.second;
    return nullptr;
}

const ModelConfig* Config::anyText() const {
    for (auto& kv : models_)
        if (!kv.second.vision) return &kv.second;
    return models_.empty() ? nullptr : &models_.begin()->second;
}

// ------------------------------ providers / tiers (v2) ------------------------------
const Provider* Config::provider(const std::string& id) const {
    auto it = providers_.find(id);
    return it == providers_.end() ? nullptr : &it->second;
}

void Config::rebuildProviderModels() {
    // Drop previous synthetic entries ("p:<id>:<model>") before rebuilding.
    for (auto it = models_.begin(); it != models_.end();) {
        if (it->first.rfind("p:", 0) == 0) it = models_.erase(it);
        else ++it;
    }
    auto addSynthetic = [this](const Provider& p, const std::string& model) {
        if (model.empty()) return;
        ModelConfig m;
        m.name = "p:" + p.id + ":" + model;
        m.baseUrl = p.baseUrl;
        m.apiKey = p.apiKey;
        m.model = model;
        m.vision = p.acceptsVision();
        m.maxTokens = 1500;
        m.timeoutSec = p.local ? 300 : 120;
        models_[m.name] = m;
    };
    for (auto& kv : providers_) {
        for (auto& model : kv.second.models) addSynthetic(kv.second, model);
    }
    // Tier bindings may name a model that is not in provider.models (or came from a
    // PC_TIER_<TIER>_MODEL env override): materialise those too, otherwise route()
    // would fall back to a legacy alias after an env override.
    for (auto& kv : tiers_) {
        if (!kv.second.valid()) continue;
        auto provider = providers_.find(kv.second.providerId);
        if (provider == providers_.end()) continue;
        addSynthetic(provider->second, kv.second.model);
    }
}

void Config::setProvider(const Provider& provider) {
    if (provider.id.empty()) return;
    // Explicitly (re)adding a provider lifts an earlier "dismissed legacy provider"
    // mark: config.txt merging must not fight a provider the user asked for.
    if (provider.source.empty() && isLegacyProviderSuppressed(provider.id)) {
        std::vector<std::string> kept;
        for (const std::string& id : dismissedLegacyProviders())
            if (id != provider.id) kept.push_back(id);
        std::string joined;
        for (const std::string& id : kept) {
            if (!joined.empty()) joined.push_back(',');
            joined += id;
        }
        setOption("legacy_providers_dismissed", joined);
    }
    providers_[provider.id] = provider;
    rebuildProviderModels();
}

bool Config::removeProvider(const std::string& id) {
    const bool legacyDerived =
        providers_.count(id) > 0 && providers_[id].source == "legacy";
    const bool erased = providers_.erase(id) > 0;
    if (erased) {
        for (auto it = tiers_.begin(); it != tiers_.end();) {
            if (it->second.providerId == id) it = tiers_.erase(it);
            else ++it;
        }
        rebuildProviderModels();
        // config.txt still lists the text/vision row this provider was derived from,
        // so the next load/save would merge it back and the card the user just
        // deleted would reappear ("每次重载都多出 ds 和 kimi"). Remember the delete.
        if (legacyDerived) suppressLegacyProvider(id);
    }
    return erased;
}

void Config::setTier(const std::string& tier, const std::string& providerId,
                     const std::string& model) {
    if (tier.empty()) return;
    TierBinding b;
    b.providerId = providerId;
    b.model = model;
    tiers_[tier] = b;
    // Materialise the model even when it is not listed in provider.models (manual
    // model id input, e.g. glm-4v-flash on an account whose /v1/models omits it).
    rebuildProviderModels();
}

void Config::clearTiers() { tiers_.clear(); }

void Config::setVisionModelTier(const std::string& tier, const std::string& path) {
    vision_.localModelTier = tier;
    if (!path.empty() || tier == "custom") vision_.localModelPath = path;
}

void Config::applyEnvOverrides() {
    auto envName = [](std::string id) {
        std::string out;
        for (char c : id) out.push_back(isalnum((unsigned char)c) ? (char)toupper((unsigned char)c) : '_');
        return out;
    };
    for (auto& kv : providers_) {
        const std::string tag = envName(kv.first);
        const std::string key = getEnv("PC_PROVIDER_" + tag + "_KEY", "");
        if (!key.empty()) kv.second.apiKey = key;
        const std::string base = getEnv("PC_PROVIDER_" + tag + "_BASE_URL", "");
        if (!base.empty()) kv.second.baseUrl = base;
    }
    for (auto& kv : tiers_) {
        const std::string tag = envName(kv.first);
        const std::string provider = getEnv("PC_TIER_" + tag + "_PROVIDER", "");
        const std::string model = getEnv("PC_TIER_" + tag + "_MODEL", "");
        if (!provider.empty()) kv.second.providerId = provider;
        if (!model.empty()) kv.second.model = model;
    }
    {
        const std::string enabled = getEnv("PC_BROWSER_ENABLED", "");
        if (!enabled.empty()) browser_.enabled = enabled == "1" || toLower(enabled) == "true";
        const std::string exe = getEnv("PC_BROWSER_PATH", "");
        if (!exe.empty()) browser_.executable = exe;
    }
    {
        const std::string key = getEnv("PC_WEB_SEARCH_KEY", "");
        if (!key.empty()) webSearch_.apiKey = key;
        const std::string provider = getEnv("PC_WEB_SEARCH_PROVIDER", "");
        if (!provider.empty()) webSearch_.provider = provider;
        const std::string baseUrl = getEnv("PC_WEB_SEARCH_BASE_URL", "");
        if (!baseUrl.empty()) webSearch_.baseUrl = baseUrl;
    }
    // Legacy route/model keys for CI: PC_MODEL_<TASK>_NAME sets the legacy alias.
    rebuildProviderModels();
}

namespace {

std::string providerHostOf(const std::string& url) {
    size_t start = url.find("://");
    start = start == std::string::npos ? 0 : start + 3;
    const size_t end = url.find('/', start);
    return toLower(url.substr(start, end == std::string::npos ? std::string::npos : end - start));
}

std::string presetProviderForUrl(const std::string& baseUrl, const std::string& model, bool vision) {
    const std::string host = providerHostOf(baseUrl);
    const std::string m = toLower(model);
    if (host.find("deepseek") != std::string::npos) return "deepseek";
    if (host.find("moonshot") != std::string::npos || m.find("kimi") != std::string::npos ||
        m.find("moonshot") != std::string::npos)
        return "moonshot";
    if (host.find("dashscope") != std::string::npos || host.find("aliyun") != std::string::npos ||
        m.rfind("qwen-vl", 0) == 0)
        return vision ? "qwen-vl" : "qwen";
    if (host.find("bigmodel") != std::string::npos || host.find("zhipu") != std::string::npos ||
        m.rfind("glm-4v", 0) == 0 || m.rfind("glm-4.5v", 0) == 0 ||
        m.rfind("glm-4.6v", 0) == 0)
        return vision ? "glm-4v" : "zhipu";
    if (host.find("generativelanguage") != std::string::npos || m.rfind("gemini", 0) == 0)
        return "gemini";
    if (host.find("openrouter") != std::string::npos) return "openrouter";
    if (host.find("openai") != std::string::npos) return vision ? "openai-vision" : "openai";
    if (host.find("11434") != std::string::npos) return "ollama";
    if (host.find("8081") != std::string::npos) return "paperclip-local-vl";
    if (host.find("127.0.0.1") != std::string::npos || host.find("localhost") != std::string::npos)
        return "paperclip-local";
    std::string safe;
    for (char c : (model.empty() ? host : model))
        safe.push_back(isalnum((unsigned char)c) ? c : '_');
    if (safe.empty()) safe = "txt";
    return "legacy-" + safe;
}

}  // namespace

std::vector<std::string> Config::dismissedLegacyProviders() const {
    std::vector<std::string> out;
    for (const std::string& raw : split(optStr("legacy_providers_dismissed"), ',')) {
        const std::string id = trim(raw);
        if (!id.empty()) out.push_back(id);
    }
    return out;
}

bool Config::isLegacyProviderSuppressed(const std::string& id) const {
    if (id.empty()) return false;
    for (const std::string& raw : split(optStr("legacy_providers_dismissed"), ',')) {
        if (trim(raw) == id) return true;
    }
    return false;
}

void Config::suppressLegacyProvider(const std::string& id) {
    if (id.empty() || isLegacyProviderSuppressed(id)) return;
    std::vector<std::string> list = dismissedLegacyProviders();
    list.push_back(id);
    std::string joined;
    for (const std::string& entry : list) {
        if (!joined.empty()) joined.push_back(',');
        joined += entry;
    }
    setOption("legacy_providers_dismissed", joined);
}

void Config::repairDanglingRoutes() {
    // A save rewrites routes to "p:<provider>:<model>" (see ConfigStore::exportJson).
    // When that provider later disappears — the user deleted it, or its config.txt row
    // only carried a placeholder key and is no longer merged — the route would resolve
    // to nothing and the app would report "no model configured". Point it back at the
    // legacy config.txt alias for the same model id instead (still callable), and keep
    // the original when no equivalent exists (a tier binding may still win).
    for (auto it = routes_.begin(); it != routes_.end(); ++it) {
        const std::string& value = it->second;
        if (value.rfind("p:", 0) != 0) continue;
        if (models_.count(value) > 0) continue;  // provider still materialised
        const size_t second = value.find(':', 2);
        if (second == std::string::npos) continue;
        const std::string model = value.substr(second + 1);
        for (auto& kv : models_) {
            if (kv.first.rfind("p:", 0) == 0) continue;  // synthetic entry
            if (kv.second.model != model) continue;
            it->second = kv.first;
            break;
        }
    }
}

bool Config::isPlaceholderApiKey(const std::string& key) {
    const std::string k = trim(key);
    if (k.empty()) return true;
    // Examples ship "sk-填这里" / "your-key-here" / "<api-key>": CJK text or obvious
    // placeholders must never be reported as a configured credential.
    for (unsigned char c : k)
        if (c >= 0x80) return true;  // non-ASCII (Chinese placeholder text)
    const std::string lower = toLower(k);
    for (const char* marker : {"fill", "here", "placeholder", "your-", "yourkey", "example",
                               "change-me", "change_me", "changeme", "xxx", "todo", "api-key", "<",
                               ">"}) {
        if (lower.find(marker) != std::string::npos) return true;
    }
    return false;
}

void Config::mergeLegacyProviders(
    std::map<std::string, std::pair<std::string, std::string>>* aliasesOut) {
    // Legacy config.txt models (flat aliases, non-synthetic).
    std::vector<std::pair<std::string, ModelConfig>> legacyAliased;
    for (auto& kv : models_) {
        if (kv.first.rfind("p:", 0) == 0) continue;
        legacyAliased.push_back({kv.first, kv.second});
    }
    if (legacyAliased.empty()) return;

    std::vector<std::string> mergedAliases;
    for (auto& pair : legacyAliased) {
        const std::string& alias = pair.first;
        const ModelConfig& m = pair.second;
        if (m.baseUrl.empty() && m.model.empty()) continue;
        const std::string pid = presetProviderForUrl(m.baseUrl, m.model, m.vision);
        // The user deleted this derived provider from Settings -> API; config.txt
        // still lists the row, so re-merging it on every load/save would resurrect
        // the card they just removed. Skip creating it and leave the legacy row
        // visible + routable through the v1 route fallback (deleting the provider
        // must not also delete the model from the picker).
        if (isLegacyProviderSuppressed(pid)) continue;
        // Shipped example rows carry placeholder keys ("sk-填这里"). Merging them into a
        // *new* provider makes Settings -> API grow a "DeepSeek"/"Kimi" card that can
        // never authenticate — exactly the "每次重新加载都多出 ds 和 kimi" report. Such
        // rows stay as legacy model entries (visible in the picker, routable through the
        // v1 route fallback). An empty key is NOT a placeholder: local providers and rows
        // the user has yet to fill in must still produce their card.
        if (provider(pid) == nullptr && !m.apiKey.empty() && isPlaceholderApiKey(m.apiKey))
            continue;
        const Provider* existing = provider(pid);
        Provider p;
        if (existing) {
            p = *existing;
        } else {
            for (const Provider& t : defaultProviderTemplates())
                if (t.id == pid) {
                    p = t;
                    break;
                }
            if (p.id.empty()) {
                p.id = pid;
                p.label = pid;
            }
        }
        // baseUrl: existing value wins; otherwise template value; otherwise legacy row.
        if (p.baseUrl.empty()) {
            for (const Provider& t : defaultProviderTemplates())
                if (t.id == pid && !t.baseUrl.empty()) {
                    p.baseUrl = t.baseUrl;
                    break;
                }
        }
        if (p.baseUrl.empty() && !m.baseUrl.empty()) p.baseUrl = m.baseUrl;
        // Example config.txt rows ship placeholder keys ("sk-填这里"): copying them
        // into the provider would make Settings claim "已配置" for a key that cannot
        // work, so only real-looking credentials are merged.
        if (p.apiKey.empty() && !isPlaceholderApiKey(m.apiKey)) p.apiKey = m.apiKey;
        if (p.kind == "language" && m.vision) p.kind = "vision";
        p.local = p.local || providerHostOf(m.baseUrl).find("127.0.0.1") != std::string::npos ||
                  providerHostOf(m.baseUrl).find("localhost") != std::string::npos;
        bool hasModel = false;
        for (auto& x : p.models) hasModel = hasModel || x == m.model;
        if (!hasModel && !m.model.empty()) p.models.push_back(m.model);
        if (p.source.empty()) p.source = "legacy";
        setProvider(p);
        mergedAliases.push_back(alias);
        if (aliasesOut) (*aliasesOut)[alias] = {p.id, m.model};
    }
    if (!mergedAliases.empty()) {
        std::set<std::string> hidden(mergedAliases.begin(), mergedAliases.end());
        hideLegacyModels(hidden);
        PC_LOGI("config", "merged %d legacy config.txt model(s) into providers",
                (int)mergedAliases.size());
    }
}

bool Config::browserEnabled() const {
    if (browserExplicit_) return browser_.enabled;
    if (browser_.enabled) return true;
    // Studio compatibility: older Studio writes `option browser_automation 1`.
    if (auto it = options_.find("browser_automation"); it != options_.end()) {
        const std::string v = toLower(trim(it->second));
        if (v == "1" || v == "true" || v == "yes" || v == "on") return true;
    }
    if (auto it = options_.find("browser_enabled"); it != options_.end()) {
        const std::string v = toLower(trim(it->second));
        if (v == "1" || v == "true" || v == "yes" || v == "on") return true;
    }
    return false;
}

std::vector<std::string> Config::modelCandidates(const std::string& providerId) const {
    std::vector<std::string> out;
    auto add = [&out](const std::string& model) {
        if (model.empty()) return;
        for (auto& x : out)
            if (x == model) return;
        out.push_back(model);
    };
    if (const Provider* p = provider(providerId)) {
        for (auto& m : p->models) add(m);
    }
    for (auto& kv : tiers_) {
        if (!kv.second.valid()) continue;
        if (!providerId.empty() && kv.second.providerId != providerId) continue;
        add(kv.second.model);
    }
    for (const Provider& t : defaultProviderTemplates()) {
        if (t.id != providerId) continue;
        for (auto& m : t.models) add(m);
    }
    return out;
}

std::string Config::chooseModel(const std::string& providerId,
                                const std::string& requested) const {
    // Manual input / saved user choice wins — never auto-overwrite it, even when the
    // server's /v1/models list does not include it (e.g. glm-4v-flash).
    const std::string wanted = trim(requested);
    if (!wanted.empty()) return wanted;
    const std::vector<std::string> candidates = modelCandidates(providerId);
    if (!candidates.empty()) return candidates.front();
    if (const Provider* p = provider(providerId); p && !p->models.empty()) return p->models.front();
    return std::string();
}

std::string Config::modelKind(const ModelConfig* model) const {
    if (!model) return "language";
    for (auto& kv : providers_) {
        const Provider& p = kv.second;
        bool listsModel = false;
        for (auto& m : p.models) listsModel = listsModel || m == model->model;
        if (listsModel) return p.kind;
    }
    for (auto& kv : providers_) {
        if (!kv.second.baseUrl.empty() && kv.second.baseUrl == model->baseUrl) return kv.second.kind;
    }
    // Legacy config.txt row: vision flag only distinguishes language vs vision.
    return model->vision ? "vision" : "language";
}

std::vector<ModelOption> Config::availableModels() const {
    std::vector<ModelOption> out;
    std::vector<std::pair<std::string, std::string>> seen;
    auto add = [&](const std::string& providerId, const std::string& providerLabel,
                   const std::string& model, const std::string& kind, bool local, bool tierBound,
                   bool configured) {
        if (model.empty()) return;
        for (auto& s : seen)
            if (s.first == providerId && s.second == model) return;
        seen.emplace_back(providerId, model);
        ModelOption o;
        o.providerId = providerId;
        o.label = providerLabel;
        o.model = model;
        o.kind = kind;
        o.local = local;
        o.vision = kind == "vision" || kind == "both";
        o.tierBound = tierBound;
        o.configured = configured;
        if (const Provider* p = provider(providerId)) o.baseUrl = p->baseUrl;
        if (o.baseUrl.empty() && !model.empty()) {
            for (auto& mkv : models_) {
                if (mkv.second.model != model) continue;
                o.baseUrl = mkv.second.baseUrl;
                break;
            }
        }
        out.push_back(std::move(o));
    };
    std::set<std::pair<std::string, std::string>> boundTiers;
    for (auto& kv : tiers_) {
        if (!kv.second.valid()) continue;
        boundTiers.insert({kv.second.providerId, kv.second.model});
    }
    for (auto& kv : providers_) {
        const Provider& p = kv.second;
        for (auto& model : p.models) {
            add(p.id, p.label.empty() ? p.id : p.label, model, p.kind, p.local,
                boundTiers.count({p.id, model}) > 0, p.local || !p.apiKey.empty());
        }
    }
    // Tier models not listed in provider.models still show up (e.g. env overrides).
    for (auto& kv : tiers_) {
        if (!kv.second.valid()) continue;
        const Provider* p = provider(kv.second.providerId);
        add(kv.second.providerId, p ? (p->label.empty() ? p->id : p->label) : kv.second.providerId,
            kv.second.model, p ? p->kind : "language", p ? p->local : false, true,
            p ? (p->local || !p->apiKey.empty()) : false);
    }
    for (auto& kv : models_) {
        if (kv.first.rfind("p:", 0) == 0) continue;  // synthetic provider entry
        if (hiddenLegacyModels_.count(kv.first)) continue;  // merged into a provider
        add("", "legacy", kv.second.model.empty() ? kv.first : kv.second.model,
            kv.second.vision ? "vision" : "language", false, false, !kv.second.apiKey.empty());
    }
    return out;
}

std::string Config::routingPolicy() const {
    return toLower(trim(optStr("task_routing_policy", "balanced")));
}

bool Config::visionConfigured() const {
    const ModelConfig* m = route("vision");
    if (!m) return false;
    const bool localEndpoint = m->baseUrl.find("127.0.0.1") != std::string::npos ||
                               m->baseUrl.find("localhost") != std::string::npos;
    return localEndpoint || !m->apiKey.empty();
}

std::vector<Provider> defaultProviderTemplates() {
    std::vector<Provider> out;
    auto add = [&out](const char* id, const char* label, const char* base, const char* kind,
                      bool local, std::vector<std::string> models, const char* consoleUrl) {
        Provider p;
        p.id = id;
        p.label = label;
        p.baseUrl = base;
        p.kind = kind;
        p.local = local;
        p.models = std::move(models);
        p.consoleUrl = consoleUrl;
        out.push_back(std::move(p));
    };
    // consoleUrl = official console / API-key page ("前往控制台" in the settings UI).
    add("deepseek", "DeepSeek", "https://api.deepseek.com/v1", "language", false,
        {"deepseek-chat", "deepseek-reasoner"}, "https://platform.deepseek.com/api_keys");
    add("moonshot", "Kimi (Moonshot)", "https://api.moonshot.cn/v1", "both", false,
        {"moonshot-v1-8k-vision-preview", "moonshot-v1-32k", "kimi-latest"},
        "https://platform.moonshot.cn/console/api-keys");
    add("openai", "OpenAI", "https://api.openai.com/v1", "both", false,
        {"gpt-4o-mini", "gpt-4o", "gpt-4.1-mini"}, "https://platform.openai.com/api-keys");
    add("qwen", "Qwen (DashScope)", "https://dashscope.aliyuncs.com/compatible-mode/v1", "both",
        false, {"qwen-plus", "qwen-vl-max", "qwen2.5-vl-72b-instruct"},
        "https://bailian.console.aliyun.com/");
    add("zhipu", "智谱 GLM", "https://open.bigmodel.cn/api/paas/v4", "both", false,
        {"glm-4-flash", "glm-4v-flash", "glm-4.6v-flash", "glm-4.5"},
        "https://open.bigmodel.cn/usercenter/apikeys");
    // Cloud vision providers (P1-2): default "route vision/recon" candidates. No key
    // configured -> Studio shows "未配置" and the UI links to the console page.
    add("qwen-vl", "Qwen-VL (DashScope)", "https://dashscope.aliyuncs.com/compatible-mode/v1",
        "vision", false, {"qwen-vl-max", "qwen2.5-vl-72b-instruct", "qwen-vl-plus"},
        "https://bailian.console.aliyun.com/");
    add("glm-4v", "智谱 GLM-4V", "https://open.bigmodel.cn/api/paas/v4", "vision", false,
        {"glm-4v-flash", "glm-4.6v-flash", "glm-4v-plus", "glm-4.5v"},
        "https://open.bigmodel.cn/usercenter/apikeys");
    add("gemini", "Google Gemini", "https://generativelanguage.googleapis.com/v1beta/openai",
        "vision", false, {"gemini-2.0-flash", "gemini-2.5-flash"},
        "https://aistudio.google.com/app/apikey");
    add("openrouter", "OpenRouter", "https://openrouter.ai/api/v1", "both", false,
        {"openai/gpt-4.1", "openai/gpt-4o", "openai/gpt-4o-mini",
         "google/gemini-2.0-flash-001", "qwen/qwen2.5-vl-72b-instruct"},
        "https://openrouter.ai/keys");
    add("openai-vision", "OpenAI Vision", "https://api.openai.com/v1", "vision", false,
        {"gpt-4o-mini", "gpt-4o"}, "https://platform.openai.com/api-keys");
    // Local providers: no console/login needed ("本地运行，无需登录").
    add("ollama", "Ollama (本地)", "http://127.0.0.1:11434/v1", "both", true,
        {"qwen2.5:3b", "qwen2.5-vl:3b", "llama3.2:3b"}, "");
    add("paperclip-local", "Paperclip 本地模型 (llama-server)", "http://127.0.0.1:8080/v1",
        "language", true, {"qwen2.5-1.5b-instruct"}, "");
    add("paperclip-local-vl", "Paperclip 本地视觉 (llama-server)", "http://127.0.0.1:8081/v1",
        "vision", true, {"qwen2.5-vl-3b"}, "");
    return out;
}

int Config::optInt(const std::string& key, int fallback) const {
    auto it = options_.find(key);
    if (it == options_.end()) return fallback;
    try { return std::stoi(it->second); } catch (...) { return fallback; }
}

bool Config::optBool(const std::string& key, bool fallback) const {
    auto it = options_.find(key);
    if (it == options_.end()) return fallback;
    std::string v = toLower(trim(it->second));
    if (v == "1" || v == "true" || v == "yes" || v == "on") return true;
    if (v == "0" || v == "false" || v == "no" || v == "off") return false;
    return fallback;
}

double Config::optDouble(const std::string& key, double fallback) const {
    auto it = options_.find(key);
    if (it == options_.end()) return fallback;
    try { return std::stod(it->second); } catch (...) { return fallback; }
}

std::string Config::optStr(const std::string& key, const std::string& fallback) const {
    auto it = options_.find(key);
    return it == options_.end() ? fallback : it->second;
}

std::string Config::describe() const {
    std::ostringstream os;
    os << "models=" << models_.size() << " routes=" << routes_.size()
       << " vision(uia=" << (vision_.enableUia ? 1 : 0) << " ocr=" << (vision_.enableOcr ? 1 : 0)
       << " cv=" << (vision_.enableCv ? 1 : 0) << " shot=" << vision_.agentShotWidth
       << " fps=" << vision_.captureFps << ") agent(steps=" << agent_.maxSteps
       << " verify=" << (agent_.autoVerify ? 1 : 0) << " grounding=" << (agent_.useGrounding ? 1 : 0)
       << ")";
    if (!providers_.empty() || !tiers_.empty()) {
        os << " providers=" << providers_.size() << " tiers=" << tiers_.size();
        for (auto& kv : tiers_) {
            const ModelConfig* m = route(kv.first);
            os << "\n  tier " << kv.first << " -> " << kv.second.providerId << "/"
               << kv.second.model;
            if (m) os << (m->vision ? " (vision)" : " (text)");
        }
        os << "\n  vision.localModelTier=" << vision_.localModelTier;
    }
    for (auto& kv : routes_) {
        const ModelConfig* m = route(kv.first);
        os << "\n  route " << kv.first << " -> " << kv.second;
        if (m) os << " (" << m->model << (m->vision ? ", vision" : ", text") << ")";
    }
    return os.str();
}

}  // namespace pc
