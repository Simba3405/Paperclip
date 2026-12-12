// paperclip/include/paperclip/agent/plugins.h
// Paperclip plugin system (proprietary format).
//
// Layout (directory plugin):
//   plugins/<id>/plugin.json
//   plugins/<id>/skills/*.md
//   plugins/<id>/agents/*.json      (optional; manifest can also inline agents)
//   plugins/<id>/tools/*.json       (optional; manifest can also inline tools)
//   plugins/<id>/scripts/*.ps1|*.py
//   plugins/<id>/integrations/*.ps1 (VS Code / GitHub / Cloudflare bridges)
//   plugins/<id>/data/
//
// Single-file plugins: `<name>.pcplugin` = ZIP with the same structure (installed by
// extracting into plugins/<id>/).
#pragma once

#include <map>
#include <memory>
#include <string>
#include <vector>

#include "paperclip/core/config.h"

namespace pc {

class ToolRegistry;
class VisionEngine;
class AgentContainer;

struct PluginArgSpec {
    std::string name;
    bool required = false;
    std::string description;
    std::string defaultValue;
};

struct PluginToolSpec {
    std::string name;
    std::string description;
    std::string command;            // executed via cmd /c in the plugin directory
    std::vector<PluginArgSpec> args;
    int timeoutMs = 30000;
    std::string usage;              // optional example, falls back to generated
};

struct PluginIntegration {
    std::string type;               // "vscode" | "github" | "cloudflare" | ...
    std::string script;             // relative path inside the plugin dir
    std::string description;
};

struct PluginAgentPreset {
    std::string id;
    std::string name;
    std::string role = "worker";
    std::string goal;
    std::string systemPrompt;
    std::string modelTier;          // planner/vision/recon/fighter/synth/chat (route key)
    std::vector<std::string> tools; // tool names this preset may use (doc only)
    bool ui = false;                // drives the real desktop (serialised by the container)
};

struct PluginPermissions {
    bool allowShell = true;
    bool allowFileWrite = false;
};

struct PluginInfo {
    std::string id;
    std::string name;
    std::string version = "0.0.0";
    std::string description;
    std::string author;
    std::string dir;                    // absolute/relative plugin directory
    std::vector<std::string> capabilities;
    std::vector<std::string> skills;    // relative skill paths
    std::vector<PluginToolSpec> tools;
    std::vector<PluginIntegration> integrations;
    std::vector<PluginAgentPreset> agents;
    PluginPermissions permissions;
    // ---- external program: MCP stdio server (optional "mcp" manifest block) ----
    bool hasMcp = false;
    bool mcpAutoStart = true;
    int mcpTimeoutMs = 30000;
    std::string mcpCommand;
    std::vector<std::string> mcpArgs;
    std::map<std::string, std::string> mcpEnv;
    bool mcpRunning = false;            // process started + initialized
    int mcpTools = 0;                   // tools discovered from tools/list
    std::string mcpError;               // why it is not running (visible in UI)

    bool enabled = true;
    bool valid = false;                 // manifest parsed successfully
    std::string loadError;              // why it is invalid
};

// Loads plugins, registers their tools and (optionally) spawns preset agents.
// Ownership: the manager lives for the whole session; the ToolRegistry must not
// outlive it (tool handlers capture the manager).
class PluginManager {
public:
    explicit PluginManager(const Config& config);
    ~PluginManager();
    PluginManager(const PluginManager&) = delete;
    PluginManager& operator=(const PluginManager&) = delete;

    // Scan `plugins/` (resolved against cwd, then exe dir). Returns count of valid
    // plugins found. Bad manifests are kept in list() with valid=false.
    int scan(const std::string& pluginsDir = "");
    // Re-scan the previously configured directory.
    bool reload();

    // Runtime enable/disable (does not touch manifest files).
    bool enable(const std::string& id, bool on);
    bool isEnabled(const std::string& id) const;

    std::vector<PluginInfo> list() const;
    const PluginInfo* find(const std::string& id) const;
    std::string report() const;

    // Register every enabled plugin tool into the registry (plus the generic
    // plugin_skill / plugin_integration tools). Idempotent across reloads.
    void registerTools(ToolRegistry& tools, VisionEngine* vision);

    // Read a skill markdown file of a plugin (empty path lists the skills).
    std::string skillText(const std::string& pluginId, const std::string& path) const;
    // Short "enabled plugins + skills" block for the system prompt.
    std::string enabledSkillsSummary(size_t maxChars = 1200) const;

    // Agent presets: find by "<plugin>:<agent>" or by unique agent id.
    const PluginAgentPreset* findPreset(const std::string& presetId, const PluginInfo** owner) const;
    std::string spawnPreset(const std::string& presetId, AgentContainer& container) const;

    // Install a `.pcplugin` ZIP: extract, validate, move to plugins/<id>/.
    bool installFromFile(const std::string& pcpluginPath, std::string* outError = nullptr);

    // Install from a directory or an http(s) URL (`.pcplugin` / `.zip`, e.g. a
    // GitHub repo archive): download -> extract -> validate -> rollback on failure.
    bool installFrom(const std::string& source, std::string* outError = nullptr);

    void setPluginsDir(const std::string& dir);
    const std::string& pluginsDir() const;
    const std::string& lastError() const;

    // Active manager: used by loop.cpp to inject the enabled skills summary.
    static void setActive(PluginManager* manager);
    static PluginManager* active();

private:
    // Start/stop the plugin's external MCP program (stdio JSON-RPC). Failures are
    // recorded in PluginInfo::mcpError and only disable that plugin's MCP tools.
    void startMcp(const std::string& id);
    void stopMcp(const std::string& id);
    void stopAllMcp();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace pc
