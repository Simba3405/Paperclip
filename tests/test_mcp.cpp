// paperclip/tests/test_mcp.cpp
// Unit + integration tests for the MCP (Model Context Protocol) stdio client.
// Uses tests/fixtures/fake_mcp_server.py (pure Python stdlib); when Python is not
// available the integration cases print [SKIP] instead of failing.
#include "test_framework.h"

#include <windows.h>

#include <cstdlib>
#include <string>
#include <vector>

#include "paperclip/agent/mcp.h"
#include "paperclip/agent/tools.h"
#include "paperclip/core/config.h"
#include "paperclip/core/util.h"
#include "paperclip/platform/process.h"

using namespace pc;

namespace {

std::string mcpTempDir() {
    char buf[MAX_PATH * 2] = {0};
    DWORD n = GetTempPathA((DWORD)sizeof(buf), buf);
    std::string dir = (n > 0 && n < sizeof(buf)) ? std::string(buf) : std::string(".");
    if (!dir.empty() && dir.back() != '\\') dir += '\\';
    dir += "paperclip_test_mcp";
    ensureDir(dir);
    return dir;
}

std::string mcpFixturePath() {
    std::string file = __FILE__;
    const size_t slash = file.find_last_of("/\\");
    std::string dir = slash == std::string::npos ? "." : file.substr(0, slash);
    std::string path = dir + "\\fixtures\\fake_mcp_server.py";
    char full[MAX_PATH * 2] = {0};
    if (_fullpath(full, path.c_str(), sizeof(full))) return full;
    return path;
}

std::string mcpPythonExe() {
    for (const char* candidate : {"python", "py"}) {
        platform::ProcessResult r = platform::runCommand(std::string(candidate) + " --version", 8000);
        if (r.exitCode == 0 && (!r.stdoutText.empty() || !r.stderrText.empty())) return candidate;
    }
    return "";
}

bool mcpReady() {
    return !mcpPythonExe().empty() && fileExists(mcpFixturePath());
}

McpServerConfig fakeServerConfig(const std::string& extraArg = "") {
    McpServerConfig cfg;
    cfg.name = "fake";
    cfg.command = mcpPythonExe();
    cfg.args.push_back(mcpFixturePath());
    if (!extraArg.empty()) cfg.args.push_back(extraArg);
    cfg.timeoutMs = 15000;
    cfg.enabled = true;
    return cfg;
}

ToolResult executeTool(ToolRegistry& registry, const std::string& name,
                       const std::map<std::string, std::string>& args) {
    ToolCall call;
    call.name = name;
    call.args = args;
    ToolContext ctx;
    return registry.execute(call, ctx);
}

}  // namespace

// ------------------------------------------------------------------ config
PC_TEST(mcp, config_json_array_parse) {
    const std::string dir = mcpTempDir();
    const std::string path = dir + "\\mcp_config.json";
    const std::string text = R"({
      "models": {"m1": {"base_url": "https://example.com/v1", "model": "x"}},
      "routes": {"chat": "m1"},
      "mcp_servers": [
        {"name": "filesystem", "command": "npx",
         "args": ["-y", "@modelcontextprotocol/server-filesystem", "D:/work"],
         "env": {"K": "V"}, "timeoutMs": 30000, "enabled": true},
        {"name": "echoer", "command": "python", "args": ["-u", "server.py"], "timeout_ms": 5000},
        {"name": "broken-no-command", "args": ["x"]}
      ]
    })";
    writeTextFile(path, text);
    Config config;
    PC_CHECK(config.loadJson(path));
    const auto& servers = config.mcpServers();
    PC_CHECK(servers.size() == 2);  // malformed entry skipped, no crash
    PC_CHECK_STR_EQ(servers[0].name, "filesystem");
    PC_CHECK_STR_EQ(servers[0].command, "npx");
    PC_CHECK(servers[0].args.size() == 3);
    PC_CHECK_STR_EQ(servers[0].args[1], "@modelcontextprotocol/server-filesystem");
    PC_CHECK(servers[0].env.count("K") == 1 && servers[0].env.at("K") == "V");
    PC_CHECK(servers[0].timeoutMs == 30000);
    PC_CHECK(servers[0].enabled);
    PC_CHECK_STR_EQ(servers[1].name, "echoer");
    PC_CHECK(servers[1].timeoutMs == 5000);
}

PC_TEST(mcp, config_text_option_fallback) {
    const std::string dir = mcpTempDir();
    const std::string path = dir + "\\mcp_config.txt";
    const std::string text =
        "text m1 https://example.com/v1 sk-x model-x\n"
        "route chat m1\n"
        "option mcp_servers_json [{\"name\":\"fs\",\"command\":\"npx\",\"args\":[\"-y\",\"pkg\"]}]\n";
    writeTextFile(path, text);
    Config config;
    PC_CHECK(config.loadText(path));
    PC_CHECK(config.mcpServers().size() == 1);
    PC_CHECK_STR_EQ(config.mcpServers()[0].name, "fs");
}

PC_TEST(mcp, config_bad_json_is_tolerated) {
    Config config;
    config.parseMcpServersJson("{not valid json");
    PC_CHECK(config.mcpServers().empty());
    config.parseMcpServersJson("[42, {\"name\":\"ok\",\"command\":\"cmd\"}]");
    PC_CHECK(config.mcpServers().size() == 1);
    PC_CHECK_STR_EQ(config.mcpServers()[0].name, "ok");
}

// ------------------------------------------------------------------ client
PC_TEST(mcp, client_initialize_and_list_tools) {
    if (!mcpReady()) {
        printf("  [SKIP] python or tests/fixtures/fake_mcp_server.py missing\n");
        return;
    }
    McpServerConfig cfg = fakeServerConfig();
    McpClient client(cfg);
    std::string err;
    PC_CHECK(client.start(err));
    PC_CHECK(client.running());
    PC_CHECK(client.pid() > 0);
    PC_CHECK(client.initialize(err));
    PC_CHECK(!client.protocolVersion().empty());
    PC_CHECK_STR_EQ(client.serverName(), "fake-mcp");
    std::vector<McpToolInfo> tools;
    PC_CHECK(client.listTools(tools, err));
    PC_CHECK(tools.size() >= 4);
    bool hasEcho = false, hasAdd = false;
    for (const auto& t : tools) {
        if (t.name == "echo") {
            hasEcho = true;
            PC_CHECK(t.description.find("Echo") != std::string::npos);
            PC_CHECK(!t.paramsJson.empty());
        }
        if (t.name == "add") hasAdd = true;
    }
    PC_CHECK(hasEcho);
    PC_CHECK(hasAdd);
    client.stop();
    PC_CHECK(!client.running());
}

PC_TEST(mcp, client_call_echo_add_fail) {
    if (!mcpReady()) return;
    McpClient client(fakeServerConfig());
    std::string err;
    PC_CHECK(client.start(err));
    PC_CHECK(client.initialize(err));
    std::string text;
    bool isError = false;
    PC_CHECK(client.callTool("echo", R"({"message":"hello"})", text, isError, err));
    PC_CHECK(!isError);
    PC_CHECK(text.find("echo: hello") != std::string::npos);
    text.clear();
    PC_CHECK(client.callTool("add", R"({"a":2,"b":3})", text, isError, err));
    PC_CHECK(!isError);
    PC_CHECK(text.find("5") != std::string::npos);
    text.clear();
    PC_CHECK(client.callTool("fail", "{}", text, isError, err));
    PC_CHECK(isError);
    PC_CHECK(!text.empty());
    // Unknown tool -> server returns isError (not a transport failure).
    text.clear();
    PC_CHECK(client.callTool("nope", "{}", text, isError, err));
    PC_CHECK(isError);
}

PC_TEST(mcp, client_timeout) {
    if (!mcpReady()) return;
    McpClient client(fakeServerConfig());
    std::string err;
    PC_CHECK(client.start(err));
    PC_CHECK(client.initialize(err));
    std::string text;
    bool isError = false;
    const int64_t start = (int64_t)GetTickCount64();
    const bool ok = client.callTool("slow", R"({"ms":2000})", text, isError, err, 300);
    const int64_t elapsed = (int64_t)GetTickCount64() - start;
    PC_CHECK(!ok);
    PC_CHECK(err.find("timeout") != std::string::npos);
    PC_CHECK(elapsed < 1500);
    client.stop();
}

PC_TEST(mcp, client_crash_detected) {
    if (!mcpReady()) return;
    McpClient client(fakeServerConfig("--crash"));
    std::string err;
    PC_CHECK(client.start(err));
    PC_CHECK(client.initialize(err));
    std::vector<McpToolInfo> tools;
    PC_CHECK(client.listTools(tools, err));
    std::string text;
    bool isError = false;
    PC_CHECK(!client.callTool("echo", R"({"message":"boom"})", text, isError, err, 5000));
    PC_CHECK(!client.running());
    PC_CHECK(err.find("exited") != std::string::npos);
}

PC_TEST(mcp, client_env_and_lsp_framing) {
    if (!mcpReady()) return;
    // env override
    McpServerConfig cfg = fakeServerConfig();
    cfg.env["PC_FAKE_MCP_PREFIX"] = "P:";
    {
        McpClient client(cfg);
        std::string err;
        PC_CHECK(client.start(err));
        PC_CHECK(client.initialize(err));
        std::string text;
        bool isError = false;
        PC_CHECK(client.callTool("echo", R"({"message":"hi"})", text, isError, err));
        PC_CHECK(text.find("echo: P:hi") != std::string::npos);
    }
    // Content-Length framing fallback
    McpClient lsp(fakeServerConfig("--lsp"));
    std::string err;
    PC_CHECK(lsp.start(err));
    PC_CHECK(lsp.initialize(err));
    std::vector<McpToolInfo> tools;
    PC_CHECK(lsp.listTools(tools, err));
    PC_CHECK(tools.size() >= 4);
    std::string text;
    bool isError = false;
    PC_CHECK(lsp.callTool("add", R"({"a":1,"b":41})", text, isError, err));
    PC_CHECK(text.find("42") != std::string::npos);
}

// ------------------------------------------------------------------ manager
PC_TEST(mcp, manager_registers_and_executes_tools) {
    if (!mcpReady()) return;
    Config config;
    config.setMcpServers({fakeServerConfig()});
    McpManager manager(config);
    PC_CHECK(manager.scan() == 1);
    PC_CHECK(manager.startAll() == 1);
    PC_CHECK(manager.totalTools() >= 4);
    PC_CHECK(manager.anyRunning());
    const auto& statuses = manager.statuses();
    PC_CHECK(statuses.size() == 1);
    PC_CHECK(statuses[0].running);
    PC_CHECK(statuses[0].enabled);
    PC_CHECK_STR_EQ(statuses[0].protocolVersion, "2024-11-05");

    ToolRegistry registry;
    PC_CHECK(manager.registerTools(registry) >= 4);
    PC_CHECK(registry.find("mcp__fake__echo") != nullptr);
    PC_CHECK(registry.find("mcp__fake__add") != nullptr);
    const ToolSpec* add = registry.find("mcp__fake__add");
    PC_CHECK(add != nullptr && add->summary.find("Add") != std::string::npos);

    ToolResult r = executeTool(registry, "mcp__fake__echo", {{"message", "hey"}});
    PC_CHECK(r.ok);
    PC_CHECK(r.observation.find("echo: hey") != std::string::npos);
    ToolResult sum = executeTool(registry, "mcp__fake__add", {{"a", "4"}, {"b", "6"}});
    PC_CHECK(sum.ok);
    PC_CHECK(sum.observation.find("10") != std::string::npos);
    ToolResult bad = executeTool(registry, "mcp__fake__fail", {});
    PC_CHECK(!bad.ok);
    PC_CHECK(!bad.error.empty());

    const std::string report = manager.report();
    PC_CHECK(report.find("fake") != std::string::npos);
    PC_CHECK(report.find("[OK]") != std::string::npos);
    PC_CHECK(report.find("tools=") != std::string::npos);
    const std::string statusJson = manager.asJson();
    PC_CHECK(statusJson.find("\"running\":true") != std::string::npos);
    PC_CHECK(statusJson.find("\"toolsCount\"") != std::string::npos);

    manager.stopAll();
    PC_CHECK(!manager.anyRunning());
    ToolResult after = executeTool(registry, "mcp__fake__echo", {{"message", "x"}});
    PC_CHECK(!after.ok);
}

PC_TEST(mcp, manager_disabled_and_reload) {
    if (!mcpReady()) return;
    Config config;
    McpServerConfig off = fakeServerConfig();
    off.name = "off";
    off.enabled = false;
    McpServerConfig on = fakeServerConfig();
    on.name = "on";
    config.setMcpServers({off, on});
    McpManager manager(config);
    PC_CHECK(manager.scan() == 2);
    PC_CHECK(manager.startAll() == 1);
    PC_CHECK(manager.totalTools() >= 4);
    ToolRegistry registry;
    PC_CHECK(manager.registerTools(registry) >= 4);
    PC_CHECK(registry.find("mcp__off__echo") == nullptr);
    PC_CHECK(registry.find("mcp__on__echo") != nullptr);
    PC_CHECK(manager.reload() == 1);
    PC_CHECK(manager.totalTools() >= 4);
    manager.stopAll();
}
