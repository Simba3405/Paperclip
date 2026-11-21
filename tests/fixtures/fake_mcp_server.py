#!/usr/bin/env python3
"""Fake MCP (Model Context Protocol) stdio server used by Paperclip tests/selftest.

Pure standard library; speaks JSON-RPC 2.0 over stdin/stdout, newline-delimited
JSON by default (MCP stdio transport). Flags:
  --crash         exit(3) when a tool is called (simulates a crashed server)
  --lsp           emit responses with LSP-style `Content-Length: N\\r\\n\\r\\n` framing
  --name NAME     override server name reported in initialize (default "fake-mcp")

Tools:
  echo  {"message": string}            -> "echo: <message>" (env PC_FAKE_MCP_PREFIX is prepended)
  add   {"a": number, "b": number}     -> sum as text
  slow  {"ms": number}                 -> sleep(ms/1000) then "slept <ms> ms"
  fail  {}                             -> returns content + isError=true

Every request is logged to stderr (captured by the client's stderr tail).
"""
import json
import os
import sys
import time

CRASH = "--crash" in sys.argv
LSP = "--lsp" in sys.argv
SERVER_NAME = "fake-mcp"
if "--name" in sys.argv:
    try:
        SERVER_NAME = sys.argv[sys.argv.index("--name") + 1]
    except IndexError:
        pass

PREFIX = os.environ.get("PC_FAKE_MCP_PREFIX", "")


def log(msg):
    sys.stderr.write("[fake-mcp] " + msg + "\n")
    sys.stderr.flush()


def send(obj):
    payload = json.dumps(obj, ensure_ascii=False)
    if LSP:
        raw = payload.encode("utf-8")
        sys.stdout.buffer.write(
            b"Content-Length: " + str(len(raw)).encode() + b"\r\n\r\n" + raw
        )
    else:
        sys.stdout.write(payload + "\n")
    sys.stdout.flush()
    log("-> " + payload[:200])


def text_result(text, is_error=False):
    return {"content": [{"type": "text", "text": text}], "isError": is_error}


def tool_list():
    return {
        "tools": [
            {
                "name": "echo",
                "description": "Echo back the provided message (fake MCP test tool).",
                "inputSchema": {
                    "type": "object",
                    "properties": {"message": {"type": "string", "description": "text to echo"}},
                    "required": ["message"],
                },
            },
            {
                "name": "add",
                "description": "Add two numbers (fake MCP test tool).",
                "inputSchema": {
                    "type": "object",
                    "properties": {
                        "a": {"type": "integer", "description": "first"},
                        "b": {"type": "integer", "description": "second"},
                    },
                    "required": ["a", "b"],
                },
            },
            {
                "name": "slow",
                "description": "Sleep for the given milliseconds, then reply (timeout tests).",
                "inputSchema": {
                    "type": "object",
                    "properties": {"ms": {"type": "integer"}},
                },
            },
            {
                "name": "fail",
                "description": "Always returns an error result (isError=true).",
                "inputSchema": {"type": "object", "properties": {}},
            },
        ]
    }


def call_tool(name, args):
    if CRASH:
        log("crash mode: exiting on tools/call " + name)
        sys.stdout.flush()
        os._exit(3)
    if name == "echo":
        message = str(args.get("message", ""))
        return text_result("echo: " + PREFIX + message)
    if name == "add":
        try:
            total = int(args.get("a", 0)) + int(args.get("b", 0))
        except (TypeError, ValueError):
            return text_result("add: bad arguments", True)
        return text_result(str(total))
    if name == "slow":
        try:
            ms = int(args.get("ms", 0))
        except (TypeError, ValueError):
            ms = 0
        time.sleep(max(0, ms) / 1000.0)
        return text_result("slept %d ms" % ms)
    if name == "fail":
        return text_result("intentional failure", True)
    return text_result("unknown tool: " + name, True)


def main():
    log("start name=%s crash=%s lsp=%s prefix=%r" % (SERVER_NAME, CRASH, LSP, PREFIX))
    while True:
        line = sys.stdin.readline()
        if not line:
            log("stdin closed, exit")
            return 0
        line = line.strip()
        if not line:
            continue
        try:
            msg = json.loads(line)
        except Exception as exc:  # noqa: BLE001 - test fixture
            log("bad json: %s" % exc)
            continue
        method = msg.get("method", "")
        msg_id = msg.get("id", None)
        if msg_id is not None and method:
            log("request id=%s method=%s" % (msg_id, method))
            if method == "initialize":
                send(
                    {
                        "jsonrpc": "2.0",
                        "id": msg_id,
                        "result": {
                            "protocolVersion": "2024-11-05",
                            "capabilities": {"tools": {}},
                            "serverInfo": {"name": SERVER_NAME, "version": "1.0.0"},
                        },
                    }
                )
            elif method == "tools/list":
                send({"jsonrpc": "2.0", "id": msg_id, "result": tool_list()})
            elif method == "tools/call":
                params = msg.get("params") or {}
                result = call_tool(params.get("name", ""), params.get("arguments") or {})
                send({"jsonrpc": "2.0", "id": msg_id, "result": result})
            elif method == "ping":
                send({"jsonrpc": "2.0", "id": msg_id, "result": {}})
            else:
                send(
                    {
                        "jsonrpc": "2.0",
                        "id": msg_id,
                        "error": {"code": -32601, "message": "method not found: " + method},
                    }
                )
        # notifications (e.g. notifications/initialized) need no response.


if __name__ == "__main__":
    sys.exit(main())
