// paperclip/src/agent/settings.cpp
// ConfigStore: v2 JSON settings (providers / tiers / vision) with config.txt
// compatibility and environment overrides.
#include "paperclip/agent/settings.h"

#include <windows.h>

#include <cstdio>
#include <map>
#include <set>
#include <string>

#include "json.hpp"
#include "paperclip/core/log.h"
#include "paperclip/core/util.h"

using nlohmann::json;

namespace pc {

namespace {

std::string replaceExtension(const std::string& path, const std::string& ext) {
    const size_t dot = path.find_last_of('.');
    const size_t slash = path.find_last_of("/\\");
    if (dot == std::string::npos || (slash != std::string::npos && dot < slash))
        return path + "." + ext;
    return path.substr(0, dot) + "." + ext;
}

// Top-level keys this build understands; everything else is passed through
// verbatim on save (forward compatibility with newer Studio panels / plugins).
const std::set<std::string>& knownTopLevelKeys() {
    static const std::set<std::string> keys = {
        "schema", "providers", "tiers", "vision", "agent",
        "studio", "models",    "routes", "options", "permissions",
    };
    return keys;
}

std::string extractPassthroughJson(const std::string& path) {
    if (!fileExists(path)) return std::string();
    const json raw = json::parse(readTextFile(path), nullptr, false);
    if (!raw.is_object()) return std::string();
    json passthrough = json::object();
    const std::set<std::string>& known = knownTopLevelKeys();
    for (auto it = raw.begin(); it != raw.end(); ++it)
        if (!known.count(it.key())) passthrough[it.key()] = it.value();
    return passthrough.empty() ? std::string() : passthrough.dump();
}

json providerToJson(const Provider& p) {
    json j;
    j["id"] = p.id;
    j["label"] = p.label;
    j["base_url"] = p.baseUrl;
    j["api_key"] = p.apiKey;
    j["models"] = p.models;
    j["kind"] = p.kind;
    j["local"] = p.local;
    j["console_url"] = p.consoleUrl;
    if (!p.source.empty()) j["source"] = p.source;
    return j;
}

}  // namespace

std::string ConfigStore::resolvePath(const std::string& relative) {
    if (relative.empty()) return relative;
    const bool absolute = (relative.size() > 1 && relative[1] == ':') || relative[0] == '/' ||
                          relative[0] == '\\';
    if (absolute) return relative;
    if (fileExists(relative)) return relative;  // current working directory first
    const std::string inExeDir = moduleDir() + relative;
    if (fileExists(inExeDir)) return inExeDir;
    return relative;
}

ConfigStore::ConfigStore(Config& config, const std::string& jsonPath)
    : config_(config), path_(jsonPath), textPath_(replaceExtension(jsonPath, "txt")) {}

bool ConfigStore::load(bool applyEnvironmentOverrides) {
    lastError_.clear();
    Config fresh;
    bool any = false;

    const std::string txt = resolvePath(textPath_);
    if (fresh.loadText(txt)) any = true;
    const std::string js = resolvePath(path_);
    const bool jsonLoaded = fresh.loadJson(js);
    any = any || jsonLoaded;
    if (!jsonLoaded && !fileExists(js)) {
        // Not an error: a fresh install may have no v2 file yet.
        PC_LOGI("settings", "ConfigStore: %s not found, using config.txt only", js.c_str());
    }
    if (!jsonLoaded && fileExists(js)) lastError_ = "config.json exists but could not be parsed";
    // v1 "option ..." lines in config.txt must reach the typed sections here too;
    // otherwise every option (max_steps, max_minutes, shot_width, cv/uia/ocr) is
    // silently ignored when the app loads through ConfigStore.
    fresh.applyTextOptions();
    // Merge config.txt legacy text/vision rows into providers (keys/baseUrl/models),
    // so settings -> API shows "已配置" for keys that were only in config.txt.
    fresh.mergeLegacyProviders();
    // Routes saved by an older build point at "p:<provider>:<model>"; a provider that
    // is gone (deleted by the user, or never merged because its config.txt key is a
    // placeholder) must not leave the route dangling.
    fresh.repairDanglingRoutes();
    if (applyEnvironmentOverrides) fresh.applyEnvOverrides();
    config_ = fresh;

    // Forward compatibility: remember top-level JSON keys this build does not
    // understand (e.g. a newer Studio panel's prefs) and re-emit them on save().
    passthroughJson_ = jsonLoaded ? extractPassthroughJson(js) : std::string();
    PC_LOGI("settings", "ConfigStore loaded txt=%d json=%d providers=%d tiers=%d passthrough=%d env=%d",
            (int)any, jsonLoaded ? 1 : 0, (int)config_.providers().size(),
            (int)config_.tiers().size(), (int)passthroughJson_.size(),
            applyEnvironmentOverrides ? 1 : 0);
    return any;
}

bool ConfigStore::reload(bool applyEnvironmentOverrides) { return load(applyEnvironmentOverrides); }

bool ConfigStore::apply(const Config& next) {
    config_ = next;
    config_.applyEnvOverrides();
    return save();
}

std::string ConfigStore::exportJson() const {
    const Config& c = config_;
    json j = json::object();
    if (!passthroughJson_.empty()) {
        json passthrough = json::parse(passthroughJson_, nullptr, false);
        if (passthrough.is_object()) j = passthrough;
    }
    j["schema"] = 2;

    json providers = json::array();
    for (auto& kv : c.providers()) providers.push_back(providerToJson(kv.second));
    j["providers"] = providers;

    json tiers = json::object();
    for (auto& kv : c.tiers()) {
        json t;
        t["provider"] = kv.second.providerId;
        t["model"] = kv.second.model;
        tiers[kv.first] = t;
    }
    j["tiers"] = tiers;

    const VisionConfig& v = c.vision();
    json vision;
    vision["enabled"] = v.enabled;
    vision["uia"] = v.enableUia;
    vision["ocr"] = v.enableOcr;
    vision["cv"] = v.enableCv;
    vision["cursor"] = v.includeCursor;
    vision["dxgi"] = v.dxgi;
    vision["output_index"] = v.outputIndex;
    vision["ocr_max_width"] = v.ocrMaxWidth;
    vision["shot_width"] = v.agentShotWidth;
    vision["worker_threads"] = v.workerThreads;
    vision["ocr_on_demand"] = v.ocrOnDemand;
    vision["capture_fps"] = v.captureFps;
    vision["local_model_tier"] = v.localModelTier;
    vision["local_model_path"] = v.localModelPath;
    j["vision"] = vision;

    const AgentConfig& a = c.agent();
    json agent;
    agent["max_steps"] = a.maxSteps;
    agent["max_tokens"] = a.maxTokens;
    agent["max_run_seconds"] = a.maxRunSeconds;
    agent["game_mode"] = a.gameMode;
    agent["max_team_agents"] = a.maxTeamAgents;
    agent["vlm_max_width"] = a.vlmMaxWidth;
    agent["dry_run"] = a.dryRun;
    agent["auto_verify"] = a.autoVerify;
    agent["retries"] = a.retriesPerAction;
    agent["use_grounding"] = a.useGrounding;
    agent["use_local_vision"] = a.useLocalVision;
    agent["default_role"] = a.defaultRole;
    agent["history_token_budget"] = a.historyTokenBudget;
    j["agent"] = agent;

    const StudioConfig& st = c.studio();
    json studio;
    studio["overlay"] = st.enableOverlay;
    studio["start_hidden"] = st.startHidden;
    studio["width"] = st.windowW;
    studio["height"] = st.windowH;
    studio["hotkey_toggle"] = st.hotkeyToggle;
    studio["hotkey_record"] = st.hotkeyRecord;
    j["studio"] = studio;

    // Legacy config.txt models that are now represented by providers are omitted
    // from the saved JSON (avoids duplicate entries); their route aliases are
    // rewritten to the synthetic "p:<provider>:<model>" name so routing still works
    // after providers become the single source of truth.
    std::map<std::string, std::pair<std::string, std::string>> mergedAliases;
    {
        Config probeCopy = c;
        probeCopy.mergeLegacyProviders(&mergedAliases);
    }
    json models = json::object();
    for (auto& kv : c.models()) {
        if (kv.first.rfind("p:", 0) == 0) continue;  // synthetic provider entry
        if (mergedAliases.count(kv.first)) continue;  // merged into a provider
        const ModelConfig& m = kv.second;
        json mm;
        mm["base_url"] = m.baseUrl;
        mm["api_key"] = m.apiKey;
        mm["model"] = m.model;
        mm["vision"] = m.vision;
        mm["max_tokens"] = m.maxTokens;
        mm["timeout_sec"] = m.timeoutSec;
        models[kv.first] = mm;
    }
    if (!models.empty()) j["models"] = models;
    json routes = json::object();
    for (auto& kv : c.routes()) {
        auto it = mergedAliases.find(kv.second);
        if (it != mergedAliases.end())
            routes[kv.first] = "p:" + it->second.first + ":" + it->second.second;
        else
            routes[kv.first] = kv.second;
    }
    if (!routes.empty()) j["routes"] = routes;
    json options = json::object();
    for (auto& kv : c.options()) options[kv.first] = kv.second;
    // Studio compatibility: keep the legacy toggle option in sync both ways
    // (older Studio reads/writes `option browser_automation`).
    options["browser_automation"] = c.browserEnabled() ? "1" : "0";
    options["browser_enabled"] = c.browserEnabled() ? "1" : "0";
    j["options"] = options;

    {
        const BrowserConfig& b = c.browser();
        json browser;
        browser["enabled"] = b.enabled;
        browser["executable"] = b.executable;
        browser["headless"] = b.headless;
        browser["search_engine"] = b.searchEngine;
        browser["max_results"] = b.maxResults;
        browser["start_timeout_ms"] = b.startTimeoutMs;
        j["browser"] = browser;
    }
    {
        const WebSearchConfig& ws = c.webSearch();
        json web;
        web["provider"] = ws.provider;
        web["api_key"] = ws.apiKey;
        web["base_url"] = ws.baseUrl;
        web["max_results"] = ws.maxResults;
        web["timeout_ms"] = ws.timeoutMs;
        web["enabled"] = ws.enabled;
        web["ddg_fallback"] = ws.ddgFallback;
        j["web_search"] = web;
    }

    // Permissions panel (Studio P3): single source of truth for ToolPolicy knobs.
    json permissions;
    permissions["allow_ui"] = c.optBool("allow_ui", true);
    permissions["allow_shell"] = c.optBool("allow_shell", true);
    permissions["allow_file_write"] = c.optBool("allow_file_write", false);
    permissions["require_approval_ui"] = c.optBool("require_approval_ui", false);
    permissions["require_approval_shell"] = c.optBool("require_approval_shell", false);
    permissions["dry_run"] = c.agent().dryRun;  // AgentConfig is the single source of truth
    json denied = json::array();
    for (const std::string& d : split(c.optStr("deny_tools"), ',')) {
        const std::string name = trim(d);
        if (!name.empty()) denied.push_back(name);
    }
    permissions["denied"] = denied;
    j["permissions"] = permissions;

    return j.dump(2, ' ', false, json::error_handler_t::replace);
}

bool ConfigStore::save() const {
    lastError_.clear();
    const std::string target = resolvePath(path_);
    ensureParentDir(target);
    if (passthroughJson_.empty()) passthroughJson_ = extractPassthroughJson(target);
    const std::string temp = target + ".tmp";
    if (!writeTextFile(temp, exportJson())) {
        lastError_ = "cannot write " + temp;
        PC_LOGE("settings", "ConfigStore save failed: %s", lastError_.c_str());
        return false;
    }
    // Atomic replace on Windows (MoveFileExW with REPLACE_EXISTING).
    if (!MoveFileExW(utf8ToWide(temp).c_str(), utf8ToWide(target).c_str(),
                     MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        lastError_ = "cannot replace " + target + " (err=" +
                     std::to_string((long long)GetLastError()) + ")";
        deleteIfExists(temp);
        PC_LOGE("settings", "ConfigStore save failed: %s", lastError_.c_str());
        return false;
    }
    PC_LOGI("settings", "ConfigStore saved %s", target.c_str());
    return true;
}

}  // namespace pc
