// paperclip/include/paperclip/agent/mcp.h
// Model Context Protocol (MCP) stdio client: spawn third-party MCP servers and
// register their tools into Paperclip's ToolRegistry as mcp__<server>__<tool>.
//
// Transport: JSON-RPC 2.0 over the server's stdin/stdout. Messages are newline
// delimited JSON by default; LSP-style `Content-Length: N\r\n\r\n<json>` framing
// is also accepted on input. stderr is captured separately for diagnostics.
//
// Lifecycle: McpManager scans Config::mcpServers(), starts enabled servers,
// performs initialize / notifications/initialized / tools/list, and keeps the
// client objects alive for the whole session (tool handlers capture them).
#pragma once

#include <map>
#include <memory>
#include <string>
#include <vector>

#include "paperclip/core/config.h"

namespace pc {

class ToolRegistry;

struct McpToolInfo {
    std::string name;            // raw tool name from tools/list
    std::string description;
    std::string inputSchemaJson; // JSON object text (from inputSchema)
    std::string paramsJson;      // JSON Schema "properties" text (may be empty)
};

struct McpServerStatus {
    std::string name;
    bool enabled = false;
    bool running = false;
    bool initialized = false;
    std::string protocolVersion;
    std::string serverName;
    std::string serverVersion;
    int toolsCount = 0;
    int pid = 0;
    std::string lastError;
};

// One server process (owned by McpManager; also usable directly in tests/selftest).
class McpClient {
public:
    explicit McpClient(McpServerConfig config);
    ~McpClient();
    McpClient(const McpClient&) = delete;
    McpClient& operator=(const McpClient&) = delete;

    bool start(std::string& err);
    void stop();
    bool running() const;
    int pid() const;
    const McpServerConfig& config() const;

    // JSON-RPC request; result is the "result" member. timeoutMs<=0 -> config timeout.
    bool request(const std::string& method, const std::string& paramsJson,
                 std::string& resultJson, std::string& err, int timeoutMs = 0);

    // MCP handshake: initialize -> notifications/initialized.
    bool initialize(std::string& err, int timeoutMs = 0);
    bool listTools(std::vector<McpToolInfo>& out, std::string& err, int timeoutMs = 0);
    // tools/call; textOut = concatenated content text; isError from result.isError.
    bool callTool(const std::string& toolName, const std::string& argsJson,
                  std::string& textOut, bool& isError, std::string& err,
                  int timeoutMs = 0);

    std::string protocolVersion() const;
    std::string serverName() const;
    std::string serverVersion() const;
    std::string stderrTail(size_t maxBytes = 2000) const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// Scans config, starts servers, exposes status + registers MCP tools.
class McpManager {
public:
    explicit McpManager(const Config& config);
    ~McpManager();

    // Re-read Config::mcpServers() (clears current state, does not start).
    int scan();
    // Start every enabled server, initialize, list tools.
    int startAll();
    void stopAll();
    // stopAll + scan + startAll.
    int reload();

    bool startServer(const std::string& name);
    void stopServer(const std::string& name);

    // Wrap all discovered tools as ToolSpec handlers (names mcp__<server>__<tool>).
    // The registry must not outlive this manager.
    int registerTools(ToolRegistry& registry);

    const std::vector<McpServerStatus>& statuses() const;
    std::string report() const;   // multi-line human readable, for --mcp-status
    std::string asJson() const;   // compact JSON (for Studio/automation)
    bool anyRunning() const;
    int totalTools() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace pc
