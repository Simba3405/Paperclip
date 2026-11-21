// paperclip/src/agent/plugins.cpp
// Plugin manager: manifest parsing, tool registration/execution, skills, agent
// presets, integration scripts and .pcplugin installation.
#include "paperclip/agent/plugins.h"

#include <windows.h>

#include <algorithm>
#include <cstdio>
#include <map>
#include <set>
#include <sstream>

#include "agent_internal.h"
#include "json.hpp"
#include "paperclip/agent/container.h"
#include "paperclip/agent/loop.h"
#include "paperclip/agent/mcp.h"
#include "paperclip/agent/tools.h"
#include "paperclip/core/log.h"
#include "paperclip/core/util.h"
#include "paperclip/platform/process.h"
#include "paperclip/vision/engine.h"

using Json = nlohmann::json;

namespace pc {

namespace {

PluginManager* g_activePluginManager = nullptr;

std::string sanitizeId(const std::string& raw) {
    std::string out;
    for (char c : raw) {
        if (isalnum((unsigned char)c) || c == '_' || c == '-' || c == '.')
            out.push_back(c);
        else
            out.push_back('_');
    }
    if (out.empty()) out = "plugin";
    return out;
}

std::string joinVec(const std::vector<std::string>& parts, const std::string& sep) {
    std::string out;
    for (size_t i = 0; i < parts.size(); i++) {
        if (i) out += sep;
        out += parts[i];
    }
    return out;
}

std::string jsonString(const Json& j, const char* key, const std::string& fallback = "") {
    if (!j.contains(key) || !j[key].is_string()) return fallback;
    return j[key].get<std::string>();
}

std::vector<std::string> jsonStringArray(const Json& j, const char* key) {
    std::vector<std::string> out;
    if (!j.contains(key) || !j[key].is_array()) return out;
    for (auto& v : j[key])
        if (v.is_string()) out.push_back(v.get<std::string>());
    return out;
}

// Immediate subdirectories of `dir` (no recursion), names only.
std::vector<std::string> listSubdirs(const std::string& dir) {
    std::vector<std::string> out;
    std::wstring pattern = utf8ToWide(dir);
    if (!pattern.empty() && pattern.back() != L'\\' && pattern.back() != L'/') pattern += L'\\';
    pattern += L'*';
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(pattern.c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return out;
    do {
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) continue;
        const std::string name = wideToUtf8(fd.cFileName);
        if (name == "." || name == "..") continue;
        out.push_back(name);
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    std::sort(out.begin(), out.end());
    return out;
}

bool readJson(const std::string& path, Json& out, std::string& err) {
    const std::string text = readTextFile(path);
    if (text.empty()) {
        err = "manifest 为空或不存在: " + path;
        return false;
    }
    out = Json::parse(text.begin(), text.end(), nullptr, false);
    if (out.is_discarded() || !out.is_object()) {
        err = "manifest JSON 解析失败: " + path;
        return false;
    }
    return true;
}

std::string resolvePluginsDir(const std::string& preferred) {
    // "plugins" is the default name, not an explicit location: keep searching the
    // common locations when it does not exist in the current directory.
    const bool explicitDir = !preferred.empty() && preferred != "plugins" &&
                             preferred != "Plugins" && preferred != "./plugins" &&
                             preferred != ".\\plugins";
    if (explicitDir) {
        if (dirExists(preferred)) return preferred;
        const std::string rel = moduleDir() + preferred;
        if (dirExists(rel)) return rel;
        return preferred;  // let scan() report the missing dir
    }
    const char* candidates[] = {"plugins", "Plugins"};
    for (const char* c : candidates)
        if (dirExists(c)) return c;
    const std::string exeLocal = moduleDir() + "plugins";
    if (dirExists(exeLocal)) return exeLocal;
    // build/bin -> repo root (and build/ -> repo root) when launched from a build dir
    const std::string up2 = moduleDir() + "..\\..\\plugins";
    if (dirExists(up2)) return up2;
    const std::string up1 = moduleDir() + "..\\plugins";
    if (dirExists(up1)) return up1;
    return "plugins";
}

// Sanitized id for tool names: `mcp__<plugin>__<tool>` must be a valid tool tag.
std::string toolSafeId(const std::string& raw) {
    std::string out;
    for (char c : raw) out.push_back(isalnum((unsigned char)c) || c == '_' ? c : '_');
    return out.empty() ? "plugin" : out;
}

// Resolve manifest-relative paths for the external program ({{plugin_dir}} + args
// like "server.py" / "../../tests/fixtures/fake_mcp_server.py").
std::string resolveMcpPath(const std::string& pluginDir, std::string value) {
    value = replaceAll(value, "{{plugin_dir}}", pluginDir);
    if (value.empty()) return value;
    if (value[0] != '.' && value[0] != '/' && value[0] != '\\' && value.find('/') == std::string::npos &&
        value.find('\\') == std::string::npos)
        return value;  // bare command on PATH (python, node, ...)
    if (fileExists(value)) return value;
    const std::string candidate = pluginDir + "/" + value;
    wchar_t full[MAX_PATH * 2] = {0};
    if (GetFullPathNameW(utf8ToWide(candidate).c_str(), (DWORD)(sizeof(full) / sizeof(wchar_t)), full,
                         nullptr) > 0) {
        const std::string normalized = wideToUtf8(full);
        if (fileExists(normalized)) return normalized;
    }
    return candidate;
}

PluginAgentPreset parseAgent(const Json& a, const std::string& fallbackId) {
    PluginAgentPreset p;
    p.id = jsonString(a, "id", fallbackId);
    p.name = jsonString(a, "name", p.id);
    p.role = jsonString(a, "role", "worker");
    p.goal = jsonString(a, "goal");
    p.systemPrompt = jsonString(a, "system_prompt", jsonString(a, "systemPrompt", ""));
    p.modelTier = jsonString(a, "model_tier",
                             jsonString(a, "modelTask", jsonString(a, "model", "")));
    p.tools = jsonStringArray(a, "tools");
    p.ui = a.value("ui", false);
    return p;
}

PluginToolSpec parseTool(const Json& t, PluginInfo& info) {
    PluginToolSpec spec;
    spec.name = jsonString(t, "name");
    spec.description = jsonString(t, "description");
    spec.command = jsonString(t, "command");
    spec.timeoutMs = t.value("timeout_ms", 30000);
    if (t.contains("args") && t["args"].is_array()) {
        for (auto& a : t["args"]) {
            if (!a.is_object()) continue;
            PluginArgSpec arg;
            arg.name = jsonString(a, "name");
            arg.required = a.value("required", false);
            arg.description = jsonString(a, "description");
            arg.defaultValue = jsonString(a, "default", jsonString(a, "default_value", ""));
            if (!arg.name.empty()) spec.args.push_back(std::move(arg));
        }
    }
    if (spec.name.empty()) {
        info.loadError = "tool 缺少 name 字段";
        return spec;
    }
    std::ostringstream usage;
    usage << "<" << spec.name;
    for (auto& a : spec.args) usage << " " << a.name << "=\"...\"";
    usage << "/>";
    spec.usage = usage.str();
    return spec;
}

}  // namespace

// ------------------------------ impl ------------------------------
struct PluginManager::Impl {
    const Config* config = nullptr;
    std::string dir = "plugins";
    std::map<std::string, PluginInfo> plugins;
    std::set<std::string> registeredToolNames;
    std::map<std::string, std::string> toolOwner;  // tool name -> plugin id
    // External MCP programs declared by plugins (one stdio process per plugin).
    std::map<std::string, std::shared_ptr<McpClient>> mcpClients;
    std::map<std::string, std::vector<McpToolInfo>> mcpToolLists;
    std::string lastError;

    const PluginInfo* find(const std::string& id) const {
        auto it = plugins.find(id);
        return it == plugins.end() ? nullptr : &it->second;
    }
    PluginInfo* findMutable(const std::string& id) {
        auto it = plugins.find(id);
        return it == plugins.end() ? nullptr : &it->second;
    }
};

PluginManager::PluginManager(const Config& config) : impl_(new Impl()) {
    impl_->config = &config;
    setActive(this);
}

PluginManager::~PluginManager() {
    stopAllMcp();
    if (PluginManager::active() == this) setActive(nullptr);
}

// ------------------------------ static active manager ------------------------------
void PluginManager::setActive(PluginManager* manager) { g_activePluginManager = manager; }
PluginManager* PluginManager::active() { return g_activePluginManager; }

void PluginManager::setPluginsDir(const std::string& dir) { impl_->dir = dir; }
const std::string& PluginManager::pluginsDir() const { return impl_->dir; }
const std::string& PluginManager::lastError() const { return impl_->lastError; }

// ------------------------------ scan ------------------------------
int PluginManager::scan(const std::string& pluginsDir) {
    const std::string dir = resolvePluginsDir(pluginsDir.empty() ? impl_->dir : pluginsDir);
    impl_->dir = dir;
    impl_->lastError.clear();
    const std::map<std::string, PluginInfo> previous = impl_->plugins;
    impl_->plugins.clear();

    if (!dirExists(dir)) {
        impl_->lastError = "插件目录不存在: " + dir;
        PC_LOGW("plugin", "%s", impl_->lastError.c_str());
        return 0;
    }

    int valid = 0;
    for (const std::string& name : listSubdirs(dir)) {
        const std::string pluginDir = dir + "/" + name;
        const std::string manifest = pluginDir + "/plugin.json";
        if (!fileExists(manifest)) continue;  // not a plugin directory

        PluginInfo info;
        info.dir = pluginDir;
        info.id = sanitizeId(name);
        Json j;
        std::string err;
        if (!readJson(manifest, j, err)) {
            info.valid = false;
            info.loadError = err;
            impl_->plugins[info.id] = info;
            PC_LOGW("plugin", "插件 %s 加载失败: %s", info.id.c_str(), err.c_str());
            continue;
        }
        info.id = sanitizeId(jsonString(j, "id", info.id));
        info.name = jsonString(j, "name", info.id);
        info.version = jsonString(j, "version", "0.0.0");
        info.description = jsonString(j, "description");
        info.author = jsonString(j, "author");
        info.capabilities = jsonStringArray(j, "capabilities");
        info.skills = jsonStringArray(j, "skills");
        if (j.contains("permissions") && j["permissions"].is_object()) {
            info.permissions.allowShell = j["permissions"].value("allow_shell", true);
            info.permissions.allowFileWrite = j["permissions"].value("allow_file_write", false);
        }
        // ---- plugin external program: MCP stdio server ----
        if (j.contains("mcp") && j["mcp"].is_object()) {
            const Json& m = j["mcp"];
            info.hasMcp = true;
            info.mcpCommand = jsonString(m, "command");
            info.mcpAutoStart = m.value("autoStart", m.value("auto_start", true));
            info.mcpTimeoutMs = m.value("timeoutMs", m.value("timeout_ms", 30000));
            if (info.mcpTimeoutMs <= 0) info.mcpTimeoutMs = 30000;
            if (m.contains("args") && m["args"].is_array()) {
                for (auto& a : m["args"])
                    if (a.is_string()) info.mcpArgs.push_back(a.get<std::string>());
            }
            if (m.contains("env") && m["env"].is_object()) {
                for (auto it = m["env"].begin(); it != m["env"].end(); ++it) {
                    if (it.value().is_string()) info.mcpEnv[it.key()] = it.value().get<std::string>();
                    else if (!it.value().is_null()) info.mcpEnv[it.key()] = it.value().dump();
                }
            }
            if (info.mcpCommand.empty()) {
                info.hasMcp = false;
                info.mcpError = "mcp 块缺少 command";
            }
        }
        // Inline tools + tools/*.json
        if (j.contains("tools") && j["tools"].is_array()) {
            for (auto& t : j["tools"])
                if (t.is_object()) {
                    PluginToolSpec spec = parseTool(t, info);
                    if (!spec.name.empty()) info.tools.push_back(std::move(spec));
                }
        }
        for (const std::string& file : listFiles(pluginDir + "/tools", "json")) {
            Json tj;
            std::string terr;
            if (!readJson(pluginDir + "/tools/" + file, tj, terr)) continue;
            if (tj.is_array()) {
                for (auto& t : tj)
                    if (t.is_object()) {
                        PluginToolSpec spec = parseTool(t, info);
                        if (!spec.name.empty()) info.tools.push_back(std::move(spec));
                    }
            } else if (tj.is_object()) {
                PluginToolSpec spec = parseTool(tj, info);
                if (!spec.name.empty()) info.tools.push_back(std::move(spec));
            }
        }
        // Inline agents + agents/*.json
        if (j.contains("agents") && j["agents"].is_array()) {
            for (auto& a : j["agents"])
                if (a.is_object()) info.agents.push_back(parseAgent(a, info.id + "-agent"));
        }
        for (const std::string& file : listFiles(pluginDir + "/agents", "json")) {
            Json aj;
            std::string aerr;
            if (!readJson(pluginDir + "/agents/" + file, aj, aerr)) continue;
            if (!aj.is_object()) continue;
            info.agents.push_back(parseAgent(aj, fileStem(file)));
        }
        // Integrations
        if (j.contains("integrations") && j["integrations"].is_array()) {
            for (auto& it : j["integrations"]) {
                if (!it.is_object()) continue;
                PluginIntegration integ;
                integ.type = jsonString(it, "type");
                integ.script = jsonString(it, "script");
                integ.description = jsonString(it, "description");
                if (!integ.type.empty()) info.integrations.push_back(std::move(integ));
            }
        }
        // Skills: manifest paths, else everything under skills/*.md
        if (info.skills.empty()) {
            std::vector<std::string> md = listFiles(pluginDir + "/skills", "md");
            std::sort(md.begin(), md.end());
            for (auto& f : md) info.skills.push_back("skills/" + f);
        }
        info.valid = info.loadError.empty();
        if (info.valid) valid++;
        // Preserve runtime enable/disable across reloads.
        auto prev = previous.find(info.id);
        info.enabled = prev == previous.end() ? true : prev->second.enabled;
        if (prev == previous.end() && info.id == "download" && !info.hasMcp &&
            info.integrations.empty() && impl_->config) {
            info.enabled = impl_->config->optBool("plugin.download.enabled", true);
        }
        impl_->plugins[info.id] = info;
        PC_LOGI("plugin", "插件 %s v%s: %d 工具, %d 预设, %d 技能, %d 集成", info.id.c_str(),
                info.version.c_str(), (int)info.tools.size(), (int)info.agents.size(),
                (int)info.skills.size(), (int)info.integrations.size());
    }
    if (valid == 0 && impl_->plugins.empty())
        impl_->lastError = "没有找到任何插件: " + dir;
    PC_LOGI("plugin", "扫描 %s: %d 个有效插件（共 %d 个目录）", dir.c_str(), valid,
            (int)impl_->plugins.size());
    return valid;
}

bool PluginManager::reload() {
    stopAllMcp();
    scan(impl_->dir);
    return impl_->lastError.empty() || !impl_->plugins.empty();
}

bool PluginManager::enable(const std::string& id, bool on) {
    PluginInfo* info = impl_->findMutable(id);
    if (!info) {
        impl_->lastError = "没有名为 \"" + id + "\" 的插件";
        return false;
    }
    info->enabled = on;
    if (!on) {
        stopMcp(id);
    } else if (info->hasMcp && info->mcpAutoStart) {
        startMcp(id);  // record failure in mcpError, do not fail enable()
    }
    return true;
}

bool PluginManager::isEnabled(const std::string& id) const {
    const PluginInfo* info = impl_->find(id);
    return info && info->enabled && info->valid;
}

std::vector<PluginInfo> PluginManager::list() const {
    std::vector<PluginInfo> out;
    out.reserve(impl_->plugins.size());
    for (auto& kv : impl_->plugins) out.push_back(kv.second);
    return out;
}

const PluginInfo* PluginManager::find(const std::string& id) const { return impl_->find(id); }

std::string PluginManager::report() const {
    std::ostringstream os;
    os << "== 插件（" << impl_->plugins.size() << "）== dir=" << impl_->dir << "\n";
    if (impl_->plugins.empty()) {
        os << (impl_->lastError.empty() ? "(没有插件)\n" : impl_->lastError + "\n");
        return os.str();
    }
    for (auto& kv : impl_->plugins) {
        const PluginInfo& p = kv.second;
        os << "- " << (p.enabled ? "[on ] " : "[off] ") << p.id << " v" << p.version
           << (p.valid ? "" : "  [INVALID: " + p.loadError + "]") << "  " << p.name << "\n";
        if (!p.description.empty()) os << "    " << p.description << "\n";
        if (!p.capabilities.empty()) os << "    能力: " << joinVec(p.capabilities, ", ") << "\n";
        if (!p.tools.empty()) {
            std::vector<std::string> names;
            for (auto& t : p.tools) names.push_back(t.name);
            os << "    工具: " << joinVec(names, ", ") << "\n";
        }
        if (!p.agents.empty()) {
            std::vector<std::string> ids;
            for (auto& a : p.agents) ids.push_back(a.id);
            os << "    Agent 预设: " << joinVec(ids, ", ") << "\n";
        }
        if (!p.skills.empty()) os << "    技能: " << joinVec(p.skills, ", ") << "\n";
        if (p.hasMcp) {
            os << "    外挂程序(MCP): command=" << p.mcpCommand
               << " 状态=" << (p.mcpRunning ? ("运行中，工具 " + std::to_string(p.mcpTools) + " 个")
                                            : "未运行")
               << (p.mcpError.empty() ? "" : (" 错误: " + utf8Truncate(p.mcpError, 120))) << "\n";
        }
        if (!p.integrations.empty()) {
            std::vector<std::string> types;
            for (auto& i : p.integrations) types.push_back(i.type);
            os << "    集成: " << joinVec(types, ", ") << "\n";
        }
    }
    return os.str();
}

// ------------------------------ skills ------------------------------
std::string PluginManager::skillText(const std::string& pluginId, const std::string& path) const {
    const PluginInfo* info = impl_->find(pluginId);
    if (!info || !info->valid) return "没有名为 \"" + pluginId + "\" 的有效插件";
    if (path.empty()) {
        std::ostringstream os;
        os << "插件 " << info->id << " 的技能（" << info->skills.size() << "）:\n";
        for (auto& s : info->skills) {
            const std::string full = info->dir + "/" + s;
            std::string first = trim(readTextFile(full));
            const size_t nl = first.find('\n');
            if (nl != std::string::npos) first = first.substr(0, nl);
            os << "  " << s << (first.empty() ? "" : "  — " + utf8Truncate(first, 100)) << "\n";
        }
        return os.str();
    }
    std::string safe = trim(path);
    std::replace(safe.begin(), safe.end(), '\\', '/');
    if (safe.find("..") != std::string::npos) return "非法技能路径";
    std::string full = info->dir + "/" + safe;
    if (!fileExists(full)) full = info->dir + "/skills/" + safe;
    if (!fileExists(full)) return "插件 " + pluginId + " 没有技能文件: " + path;
    std::string text = readTextFile(full);
    if (text.size() > 20000) text = utf8Truncate(text, 20000) + "\n…（技能文件已截断）";
    return text;
}

std::string PluginManager::enabledSkillsSummary(size_t maxChars) const {
    std::ostringstream os;
    int count = 0;
    for (auto& kv : impl_->plugins) {
        const PluginInfo& p = kv.second;
        if (!p.valid || !p.enabled) continue;
        count++;
        os << "- 插件 " << p.name << " [" << p.id << "]";
        if (!p.capabilities.empty()) os << " 能力: " << joinVec(p.capabilities, ",");
        if (!p.tools.empty()) {
            std::vector<std::string> names;
            for (auto& t : p.tools) names.push_back(t.name);
            os << " 工具: " << joinVec(names, ",");
        }
        if (!p.skills.empty()) {
            std::vector<std::string> stems;
            for (auto& s : p.skills) stems.push_back(fileStem(s));
            os << " 技能: " << joinVec(stems, ",");
        }
        os << "\n";
    }
    if (count == 0) return std::string();
    std::string out = "\n## 已启用插件（可用 <plugin_skill plugin=\"id\" path=\"skills/x.md\"/> 读技能）\n" + os.str();
    if (out.size() > maxChars) out = utf8Truncate(out, maxChars) + "\n…（更多插件技能已省略）\n";
    return out;
}

// ------------------------------ tools ------------------------------
void PluginManager::registerTools(ToolRegistry& tools, VisionEngine* vision) {
    (void)vision;
    // Prune tools of plugins that are now disabled/removed: the Studio panel can
    // toggle a plugin at runtime and call registerTools() again to apply it.
    for (auto it = impl_->toolOwner.begin(); it != impl_->toolOwner.end();) {
        if (!isEnabled(it->second)) {
            tools.remove(it->first);
            impl_->registeredToolNames.erase(it->first);
            it = impl_->toolOwner.erase(it);
        } else {
            ++it;
        }
    }
    // External MCP programs: start enabled plugins, stop disabled/removed ones.
    for (auto& kv : impl_->plugins) {
        PluginInfo& info = kv.second;
        if (info.valid && info.enabled && info.hasMcp && !info.mcpCommand.empty() &&
            !impl_->mcpClients.count(info.id))
            startMcp(info.id);
    }
    for (auto it = impl_->mcpClients.begin(); it != impl_->mcpClients.end();) {
        if (!isEnabled(it->first)) {
            it->second->stop();
            impl_->mcpToolLists.erase(it->first);
            if (PluginInfo* info = impl_->findMutable(it->first)) {
                info->mcpRunning = false;
                info->mcpTools = 0;
            }
            it = impl_->mcpClients.erase(it);
        } else {
            ++it;
        }
    }
    // Register tools discovered from each plugin's MCP server: mcp__<plugin>__<tool>.
    for (auto& kv : impl_->mcpToolLists) {
        const std::string pluginId = kv.first;
        const std::string safeId = toolSafeId(pluginId);
        for (const McpToolInfo& tool : kv.second) {
            const std::string toolName = "mcp__" + safeId + "__" + toolSafeId(tool.name);
            const std::string rawTool = tool.name;
            ToolSpec spec;
            spec.name = toolName;
            spec.summary = tool.description.empty()
                               ? ("插件 " + pluginId + " 外挂 MCP 工具: " + rawTool)
                               : tool.description;
            std::string usage = "<" + toolName;
            if (!tool.paramsJson.empty()) usage += " arg1=\"...\"";
            usage += "/>";
            spec.usage = usage;
            spec.params = {"参数键值对（直接作为 tools/call 的 arguments）"};
            spec.heavy = true;
            spec.handler = [this, pluginId, rawTool](const ToolCall& call, ToolContext&) {
                ToolResult r;
                auto it = impl_->mcpClients.find(pluginId);
                if (it == impl_->mcpClients.end() || !it->second || !it->second->running()) {
                    r.ok = false;
                    r.observation = "插件外挂程序未运行：禁用/重载了插件，或 MCP server 启动失败"
                                    "（在插件面板或 --mcp-status 查看错误）。";
                    r.error = "mcp_not_running";
                    return r;
                }
                nlohmann::json args = nlohmann::json::object();
                for (auto& kv2 : call.args) args[kv2.first] = kv2.second;
                std::string text, err;
                bool isError = false;
                if (!it->second->callTool(rawTool, args.dump(), text, isError, err)) {
                    r.ok = false;
                    r.observation = "MCP 工具调用失败（" + pluginId + "/" + rawTool + "）: " + err;
                    r.error = "mcp_call_failed";
                    return r;
                }
                r.ok = !isError;
                r.observation = text;
                if (isError) r.observation += "\n（MCP server 报告该工具执行返回错误 isError=true）";
                return r;
            };
            tools.add(std::move(spec));
            impl_->registeredToolNames.insert(toolName);
            impl_->toolOwner[toolName] = pluginId;
        }
    }
    // Generic tools first (once).
    if (!tools.find("plugin_skill")) {
        ToolSpec spec;
        spec.name = "plugin_skill";
        spec.summary = "读取已启用插件的技能文档（不传 path 则列出技能）。";
        spec.usage = "<plugin_skill plugin=\"download\" path=\"skills/download-manager.md\"/>";
        spec.params = {"plugin:string", "path:string=可空"};
        spec.handler = [this](const ToolCall& call, ToolContext&) {
            const std::string plugin = ToolRegistry::argOf(call, "plugin");
            const std::string path = ToolRegistry::argOf(call, "path");
            if (plugin.empty()) {
                ToolResult bad;
                bad.ok = false;
                bad.observation = "plugin_skill 需要 plugin 参数";
                bad.error = "bad_args";
                return bad;
            }
            const std::string text = skillText(plugin, path);
            ToolResult r;
            r.ok = text.find("没有名为") == std::string::npos &&
                   text.find("非法技能路径") == std::string::npos;
            r.observation = text;
            return r;
        };
        tools.add(std::move(spec));
    }
    if (!tools.find("plugin_integration")) {
        ToolSpec spec;
        spec.name = "plugin_integration";
        spec.summary = "调用插件声明的集成脚本（VS Code / GitHub / Cloudflare 等 CLI 桥）。";
        spec.usage = "<plugin_integration plugin=\"vscode\" type=\"vscode\" action=\"open\" file=\"src/main.cpp\"/>";
        spec.params = {"plugin:string", "type:string", "其余参数会作为 PowerShell 参数传给脚本"};
        spec.handler = [this](const ToolCall& call, ToolContext& ctx) {
            const std::string plugin = ToolRegistry::argOf(call, "plugin");
            const std::string type = ToolRegistry::argOf(call, "type");
            const PluginInfo* info = impl_->find(plugin);
            if (!info || !info->valid) {
                ToolResult r;
                r.ok = false;
                r.observation = "没有名为 \"" + plugin + "\" 的有效插件";
                return r;
            }
            const PluginIntegration* integ = nullptr;
            for (auto& i : info->integrations)
                if (i.type == type) integ = &i;
            if (!integ || integ->script.empty()) {
                ToolResult r;
                r.ok = false;
                r.observation = "插件 " + plugin + " 没有声明集成类型 \"" + type + "\"";
                return r;
            }
            if (!ctx.policy.allowShell) {
                ToolResult r;
                r.ok = false;
                r.observation = "集成脚本需要 shell 权限（allowShell=false）";
                return r;
            }
            std::string cmd = "powershell -NoProfile -ExecutionPolicy Bypass -File \"" + info->dir +
                              "/" + integ->script + "\"";
            for (auto& kv : call.args) {
                if (kv.first == "plugin" || kv.first == "type") continue;
                cmd += " -" + kv.first + " \"" + replaceAll(kv.second, "\"", "'") + "\"";
            }
            if (ctx.dryRun) {
                ToolResult r;
                r.ok = true;
                r.observation = "[dry-run] 将执行集成脚本: " + cmd;
                return r;
            }
            const std::string full = "cmd /c cd /d \"" + info->dir + "\" && " + cmd;
            platform::ProcessResult pr = platform::runCommand(full, 60000);
            std::ostringstream os;
            os << "插件集成 " << plugin << "/" << type << " 退出码=" << pr.exitCode;
            if (!pr.stdoutText.empty()) os << "\n" << utf8Truncate(pr.stdoutText, 3000);
            if (!pr.stderrText.empty()) os << "\nSTDERR: " << utf8Truncate(pr.stderrText, 800);
            ToolResult r;
            r.ok = pr.launched && !pr.timedOut && pr.exitCode == 0;
            r.observation = os.str();
            return r;
        };
        tools.add(std::move(spec));
    }

    // Per-plugin tools.
    for (auto& kv : impl_->plugins) {
        PluginInfo& info = kv.second;
        if (!info.valid || !info.enabled) continue;
        for (size_t ti = 0; ti < info.tools.size(); ti++) {
            const PluginToolSpec tool = info.tools[ti];  // copy for the lambda
            if (tool.name.empty()) continue;
            if (tool.command.empty()) continue;
            const PluginInfo* existing = nullptr;
            if (tools.find(tool.name) && impl_->registeredToolNames.count(tool.name) == 0) {
                PC_LOGW("plugin", "插件工具 %s 与已有工具冲突，跳过", tool.name.c_str());
                (void)existing;
                continue;
            }
            ToolSpec spec;
            spec.name = tool.name;
            spec.summary = tool.description.empty() ? ("插件工具（" + info.name + "）") : tool.description;
            spec.usage = tool.usage;
            for (auto& a : tool.args)
                spec.params.push_back(a.name + (a.required ? ":string=必填" : ":string=可选"));
            spec.heavy = true;
            const std::string pluginId = info.id;
            const std::string pluginDir = info.dir;
            const bool pluginAllowsShell = info.permissions.allowShell;
            spec.handler = [this, pluginId, tool, pluginDir, pluginAllowsShell](const ToolCall& call,
                                                                               ToolContext& ctx) {
                ToolResult r;
                if (!ctx.policy.allowShell) {
                    r.ok = false;
                    r.observation = "插件工具 " + tool.name + " 需要 shell 权限（allowShell=false）";
                    return r;
                }
                if (!pluginAllowsShell) {
                    r.ok = false;
                    r.observation = "插件 " + pluginId + " 声明 allow_shell=false，不能执行命令";
                    return r;
                }
                if (ctx.policy.requireApprovalForShell && ctx.runtime &&
                    ctx.runtime->askHook()) {
                    const std::string answer =
                        ctx.runtime->askHook()("是否允许执行插件工具 " + tool.name + "？(y/n)");
                    const std::string a = toLower(trim(answer));
                    if (a.empty() || (a[0] != 'y' && a != "yes" && a != "是" && a != "允许")) {
                        r.ok = false;
                        r.observation = "用户拒绝了插件工具 " + tool.name;
                        return r;
                    }
                }
                std::string cmd = tool.command;
                cmd = replaceAll(cmd, "{{plugin_dir}}", pluginDir);
                for (auto& arg : tool.args) {
                    std::string value = ToolRegistry::argOf(call, arg.name, arg.defaultValue);
                    if (value.empty() && arg.required) {
                        r.ok = false;
                        r.observation = "插件工具 " + tool.name + " 缺少必填参数 " + arg.name +
                                        "（用法: " + tool.usage + "）";
                        return r;
                    }
                    cmd = replaceAll(cmd, "{{" + arg.name + "}}", value);
                }
                if (ctx.dryRun) {
                    r.ok = true;
                    r.observation = "[dry-run] 将执行插件工具 " + tool.name + ": " + cmd;
                    return r;
                }
                const std::string full = "cmd /c cd /d \"" + pluginDir + "\" && " + cmd;
                platform::ProcessResult pr = platform::runCommand(full, tool.timeoutMs);
                std::ostringstream os;
                os << "插件工具 " << tool.name << "（" << pluginId << "）退出码=" << pr.exitCode
                   << " 用时=" << (int)pr.durationMs << "ms";
                if (pr.timedOut) os << " [超时]";
                if (!pr.stdoutText.empty()) os << "\n" << utf8Truncate(pr.stdoutText, 4000);
                else os << "\n（无输出）";
                if (!pr.stderrText.empty()) os << "\nSTDERR: " << utf8Truncate(pr.stderrText, 1000);
                r.ok = pr.launched && !pr.timedOut && pr.exitCode == 0;
                r.observation = os.str();
                return r;
            };
            tools.add(std::move(spec));
            impl_->registeredToolNames.insert(tool.name);
            impl_->toolOwner[tool.name] = pluginId;
        }
    }
    PC_LOGI("plugin", "已注册 %d 个插件工具", (int)impl_->registeredToolNames.size());
}

// ------------------------------ presets ------------------------------
const PluginAgentPreset* PluginManager::findPreset(const std::string& presetId,
                                                  const PluginInfo** owner) const {
    if (presetId.empty()) return nullptr;
    const size_t colon = presetId.find(':');
    if (colon != std::string::npos) {
        const PluginInfo* info = impl_->find(presetId.substr(0, colon));
        if (!info) return nullptr;
        const std::string agentId = presetId.substr(colon + 1);
        for (auto& a : info->agents)
            if (a.id == agentId || a.name == agentId) {
                if (owner) *owner = info;
                return &a;
            }
        return nullptr;
    }
    // Unique agent id across plugins.
    const PluginAgentPreset* found = nullptr;
    for (auto& kv : impl_->plugins) {
        if (!kv.second.valid) continue;
        for (auto& a : kv.second.agents) {
            if (a.id != presetId && a.name != presetId) continue;
            if (found) return nullptr;  // ambiguous
            found = &a;
            if (owner) *owner = &kv.second;
        }
    }
    return found;
}

std::string PluginManager::spawnPreset(const std::string& presetId,
                                       AgentContainer& container) const {
    const PluginInfo* owner = nullptr;
    const PluginAgentPreset* preset = findPreset(presetId, &owner);
    if (!preset || !owner) {
        return "错误: 未找到 agent 预设 \"" + presetId +
               "\"（先 --plugins 查看可用的插件与预设；格式 plugin:agent）";
    }
    std::string goal = preset->goal;
    if (goal.empty()) goal = preset->name;
    if (!preset->systemPrompt.empty())
        goal = "[系统设定] " + preset->systemPrompt + "\n\n目标: " + goal;
    if (!preset->tools.empty()) {
        std::ostringstream tools;
        tools << "可用工具: " << joinVec(preset->tools, ", ");
        goal += "\n" + tools.str();
    }
    if (!preset->modelTier.empty()) goal += focusMarker(RectI(), preset->modelTier);
    PC_LOGI("plugin", "spawn preset %s -> %s (%s)", presetId.c_str(), preset->id.c_str(),
            owner->id.c_str());
    return container.spawn(preset->id, preset->role, goal, preset->ui);
}

// ------------------------------ plugin external programs (MCP) ------------------------------
void PluginManager::startMcp(const std::string& id) {
    PluginInfo* info = impl_->findMutable(id);
    if (!info || !info->valid || !info->hasMcp || info->mcpCommand.empty()) return;
    if (impl_->mcpClients.count(id)) return;
    McpServerConfig cfg;
    cfg.name = id;
    cfg.command = resolveMcpPath(info->dir, info->mcpCommand);
    for (const std::string& arg : info->mcpArgs) cfg.args.push_back(resolveMcpPath(info->dir, arg));
    cfg.env = info->mcpEnv;
    cfg.timeoutMs = info->mcpTimeoutMs;
    cfg.enabled = true;
    auto client = std::make_shared<McpClient>(cfg);
    std::string err;
    if (!client->start(err) || !client->initialize(err)) {
        info->mcpRunning = false;
        info->mcpTools = 0;
        info->mcpError = err.empty() ? "MCP server 启动/握手失败" : err;
        PC_LOGW("plugin", "插件 %s 外挂程序启动失败: %s", id.c_str(), info->mcpError.c_str());
        client->stop();
        return;
    }
    std::vector<McpToolInfo> tools;
    if (!client->listTools(tools, err)) {
        info->mcpRunning = false;
        info->mcpTools = 0;
        info->mcpError = "tools/list 失败: " + err;
        PC_LOGW("plugin", "插件 %s 外挂程序 tools/list 失败: %s", id.c_str(), err.c_str());
        client->stop();
        return;
    }
    impl_->mcpClients[id] = client;
    impl_->mcpToolLists[id] = tools;
    info->mcpRunning = true;
    info->mcpTools = (int)tools.size();
    info->mcpError.clear();
    PC_LOGI("plugin", "插件 %s 外挂程序已启动 pid=%d，工具 %d 个", id.c_str(), client->pid(),
            (int)tools.size());
}

void PluginManager::stopMcp(const std::string& id) {
    auto it = impl_->mcpClients.find(id);
    if (it != impl_->mcpClients.end()) {
        if (it->second) it->second->stop();
        impl_->mcpClients.erase(it);
    }
    impl_->mcpToolLists.erase(id);
    if (PluginInfo* info = impl_->findMutable(id)) {
        info->mcpRunning = false;
        info->mcpTools = 0;
    }
}

void PluginManager::stopAllMcp() {
    for (auto& kv : impl_->mcpClients)
        if (kv.second) kv.second->stop();
    impl_->mcpClients.clear();
    impl_->mcpToolLists.clear();
    for (auto& kv : impl_->plugins) {
        kv.second.mcpRunning = false;
        kv.second.mcpTools = 0;
    }
}

// ------------------------------ installFrom (dir / URL) ------------------------------
bool PluginManager::installFrom(const std::string& source, std::string* outError) {
    auto fail = [&](const std::string& why) {
        impl_->lastError = why;
        if (outError) *outError = why;
        return false;
    };
    if (source.empty()) return fail("installFrom: 空的安装来源");
    // Local directory: copy it into plugins/<id>/ (manifest id wins over folder name).
    if (dirExists(source)) {
        Json manifest;
        std::string err;
        std::string id;
        if (readJson(source + "/plugin.json", manifest, err))
            id = sanitizeId(jsonString(manifest, "id", fileStem(source)));
        else
            return fail("目录缺少有效的 plugin.json: " + err);
        const std::string destRoot = resolvePluginsDir(impl_->dir);
        ensureDir(destRoot);
        const std::string finalDir = destRoot + "/" + id;
        platform::runCommand("cmd /c if exist \"" + finalDir + "\" rmdir /s /q \"" + finalDir + "\"",
                             30000);
        platform::ProcessResult cp = platform::runCommand(
            "cmd /c xcopy /E /I /Y \"" + source + "\" \"" + finalDir + "\" >nul", 120000);
        if (!cp.launched || cp.exitCode != 0) return fail("复制插件目录失败: " + source);
        scan(destRoot);
        const PluginInfo* info = impl_->find(id);
        if (!info || !info->valid) {
            platform::runCommand("cmd /c if exist \"" + finalDir + "\" rmdir /s /q \"" +
                                     finalDir + "\"",
                                 30000);
            return fail("插件 manifest 校验失败，已回滚: " + (info ? info->loadError : "unknown"));
        }
        PC_LOGI("plugin", "已从目录安装插件 %s -> %s", id.c_str(), finalDir.c_str());
        return true;
    }
    // http(s) / file URL: download then reuse the archive installer (zip via tar).
    const bool isUrl = source.rfind("http://", 0) == 0 || source.rfind("https://", 0) == 0;
    if (!isUrl) return fail("installFrom: 既不是目录也不是 http(s) URL: " + source);
    const std::string destRoot = resolvePluginsDir(impl_->dir);
    ensureDir(destRoot);
    const std::string tmp = destRoot + "/.download_tmp.pcplugin";
    deleteIfExists(tmp);
    platform::ProcessResult dl = platform::runCommand(
        "curl -L --fail --retry 2 --max-time 300 -o \"" + tmp + "\" \"" + source + "\"", 320000);
    if (!dl.launched || dl.exitCode != 0 || !fileExists(tmp)) {
        std::string why = "下载失败（需要 curl）";
        if (!dl.stderrText.empty()) why += ": " + trim(dl.stderrText);
        return fail(why);
    }
    const bool ok = installFromFile(tmp, outError);
    deleteIfExists(tmp);
    return ok;
}

// ------------------------------ .pcplugin install ------------------------------
bool PluginManager::installFromFile(const std::string& pcpluginPath, std::string* outError) {
    auto fail = [&](const std::string& why) {
        impl_->lastError = why;
        if (outError) *outError = why;
        return false;
    };
    if (!fileExists(pcpluginPath)) return fail("文件不存在: " + pcpluginPath);
    const std::string destRoot = resolvePluginsDir(impl_->dir);
    impl_->dir = destRoot;
    ensureDir(destRoot);
    const std::string temp = destRoot + "/.install_tmp";
    platform::runCommand("cmd /c if exist \"" + temp + "\" rmdir /s /q \"" + temp + "\"", 30000);
    ensureDir(temp);

    platform::ProcessResult pr = platform::runCommand(
        "tar -xf \"" + pcpluginPath + "\" -C \"" + temp + "\"", 120000);
    if (!pr.launched || pr.exitCode != 0) {
        std::string why = "解压失败（需要 Windows tar.exe）";
        if (!pr.stderrText.empty()) why += ": " + trim(pr.stderrText);
        return fail(why);
    }
    // Locate the manifest: archive root or a single wrapping directory.
    std::string root = temp;
    if (!fileExists(temp + "/plugin.json")) {
        bool located = false;
        for (const std::string& sub : listSubdirs(temp)) {
            if (fileExists(temp + "/" + sub + "/plugin.json")) {
                root = temp + "/" + sub;
                located = true;
                break;
            }
        }
        if (!located) return fail("压缩包内没有 plugin.json");
    }
    Json manifest;
    std::string jerr;
    std::string id;
    if (readJson(root + "/plugin.json", manifest, jerr))
        id = sanitizeId(jsonString(manifest, "id", fileStem(pcpluginPath)));
    else
        id = sanitizeId(fileStem(pcpluginPath));
    const std::string finalDir = destRoot + "/" + id;
    platform::runCommand("cmd /c if exist \"" + finalDir + "\" rmdir /s /q \"" + finalDir + "\"",
                         30000);
    if (!MoveFileExW(utf8ToWide(root).c_str(), utf8ToWide(finalDir).c_str(),
                     MOVEFILE_COPY_ALLOWED)) {
        return fail("无法移动到 " + finalDir + "（err=" +
                    std::to_string((long long)GetLastError()) + "）");
    }
    platform::runCommand("cmd /c if exist \"" + temp + "\" rmdir /s /q \"" + temp + "\"", 30000);
    scan(destRoot);
    if (const PluginInfo* info = impl_->find(id)) {
        if (info->valid) {
            PC_LOGI("plugin", "已安装插件 %s -> %s", id.c_str(), finalDir.c_str());
            return true;
        }
        return fail("插件已解压但 manifest 无效: " + info->loadError);
    }
    return fail("插件已解压但未能加载");
}

}  // namespace pc
