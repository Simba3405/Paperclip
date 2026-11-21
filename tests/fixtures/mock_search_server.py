#!/usr/bin/env python3
"""Mock search / fetch server for offline web_search + http_fetch tests.

Routes:
  GET  /ping                      -> ok
  GET  /page                      -> simple HTML page (title + text)
  GET|POST /search?q=...          -> JSON {"results":[{title,url,snippet}]}
      query containing "empty"    -> {"results": []}
      query containing "error"    -> HTTP 500
      query containing "slow"     -> sleeps 2s then results (timeout tests)

Usage: python mock_search_server.py <port>
Prints "READY <port>" after binding; the test kills the process afterwards.
"""
import json
import sys
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer


class Handler(BaseHTTPRequestHandler):
    def log_message(self, *args):  # quiet
        pass

    def _send(self, code, body, ctype="application/json"):
        data = body.encode("utf-8")
        self.send_response(code)
        self.send_header("Content-Type", ctype + "; charset=utf-8")
        self.send_header("Content-Length", str(len(data)))
        self.end_headers()
        self.wfile.write(data)

    def do_GET(self):
        path = self.path.split("?")[0]
        if path == "/ping":
            return self._send(200, "ok", "text/plain")
        if path == "/page":
            html = (
                "<html><head><title>Paperclip Mock Page</title></head><body>"
                "<h1>Mock page heading</h1><p>Paperclip mock fetch body marker: FOUND_OK</p>"
                "<input id=\"q\" name=\"q\" type=\"text\" />"
                "<button id=\"btn\" onclick=\"document.getElementById('out').innerText='clicked:'+document.getElementById('q').value\">Go</button>"
                "<div id=\"out\"></div>"
                "<script>ignore_me()</script></body></html>"
            )
            return self._send(200, html, "text/html")
        if path.startswith("/badchat"):
            body = json.dumps({"error": {"message": "invalid model glm-4.6v-flash for chat",
                                         "type": "invalid_request_error"}})
            return self._send(400, body)
        if path == "/models" or path == "/v1/models":
            return self._send(200, json.dumps({"object": "list", "data": [{"id": "mystery-chat-model"}]}))
        if path == "/rss":
            rss = (
                "<?xml version=\"1.0\" encoding=\"UTF-8\"?><rss version=\"2.0\"><channel>"
                "<title>Bing Mock</title>"
                "<item><title>Mock RSS Result One</title><link>https://example.com/rss-one</link>"
                "<description>First RSS snippet about Paperclip.</description></item>"
                "<item><title>Mock RSS Result Two</title><link>https://example.com/rss-two</link>"
                "<description>Second RSS snippet &amp; details.</description></item>"
                "</channel></rss>"
            )
            return self._send(200, rss, "application/rss+xml")
        if path == "/rss-error":
            return self._send(500, "mock bing rss blocked")
        if path == "/search":
            q = self.path
            if "slow" in q:
                time.sleep(2.0)
            if "error" in q:
                return self._send(500, "mock search upstream error")
            if "empty" in q:
                return self._send(200, json.dumps({"results": []}))
            payload = {
                "results": [
                    {
                        "title": "Paperclip Mock Result One",
                        "url": "https://example.com/one",
                        "snippet": "First mock snippet about Paperclip.",
                    },
                    {
                        "title": "Paperclip Mock Result Two",
                        "url": "https://example.com/two",
                        "snippet": "Second mock snippet with details.",
                    },
                ]
            }
            return self._send(200, json.dumps(payload))
        return self._send(404, "not found", "text/plain")

    def do_POST(self):
        if self.path == "/slow-chat/v1/chat/completions":
            self.rfile.read(int(self.headers["Content-Length"]))
            time.sleep(6)
            try:
                return self._send(200, '{"choices":[{"message":{"content":"late reply"}}]}')
            except (BrokenPipeError, ConnectionResetError):
                return
        if self.path.startswith("/mock-budget/") and self.path.endswith("/chat/completions"):
            request = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
            mode = self.path.split("/")[2]
            cap = request["max_tokens"]
            content = "<fixture/>" if mode == "over" else f"<done>cap={cap}</done>"
            return self._send(200, json.dumps({"choices": [{
                "message": {"content": content}, "finish_reason": "stop",
            }], "usage": {"prompt_tokens": 100000 if mode == "over" else 123,
                          "completion_tokens": 8}}))
        if self.path.startswith("/mock-finish/") and self.path.endswith("/chat/completions"):
            self.rfile.read(int(self.headers["Content-Length"]))
            mode = self.path.split("/")[2]
            choice = {"message": {"content": "<fixture/><done>observed</done>"}}
            if mode == "empty":
                choice["message"]["content"] = ""
            if mode != "missing":
                choice["finish_reason"] = None if mode == "null" else ("stop" if mode == "empty" else mode)
            return self._send(200, json.dumps({"choices": [choice], "usage": {
                "prompt_tokens": 123, "completion_tokens": 8,
            }}))
        routes = {
            "/mock-gpt/v1/chat/completions": ("openai/gpt-4.1", "mock-gpt-ok"),
            "/mock-deepseek/v1/chat/completions": ("deepseek-flash", "mock-deepseek-ok"),
        }
        if self.path not in routes:
            return self.do_GET()
        expected_model, marker = routes[self.path]
        try:
            request = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
        except (KeyError, ValueError):
            return self._send(400, '{"error":{"message":"expected JSON chat request"}}')
        if request.get("model") != expected_model:
            return self._send(400, '{"error":{"message":"wrong model for this route"}}')
        return self._send(200, json.dumps({"choices": [{
            "message": {"content": f"<done>{marker}</done>"},
            "finish_reason": "stop",
        }]}))


def main():
    port = int(sys.argv[1]) if len(sys.argv) > 1 else 18765
    server = ThreadingHTTPServer(("127.0.0.1", port), Handler)
    print(f"READY {port}", flush=True)
    server.serve_forever()


if __name__ == "__main__":
    main()
