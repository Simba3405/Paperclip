"""Exercise the Qt provider card against a loopback HTTP fixture."""
import base64
import json
import os
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
import struct
import subprocess
import sys
from threading import Thread
import zlib


VISION_ROUTES = {
    "/vision/v1/chat/completions": (200, "Red."),
    "/vision-reject/v1/chat/completions": (400, "Red"),
    "/vision-empty/v1/chat/completions": (200, "  \t"),
    "/vision-unconfirmed/v1/chat/completions": (200, "I cannot tell if it is red."),
    "/zhipu/api/paas/v4/chat/completions": (200, [{"type": "text", "text": "**RED**"}]),
}


def check_image_request(path, payload):
    assert set(payload) == {"model", "stream", "max_tokens", "messages"}, payload
    message, = payload["messages"]
    assert message["role"] == "user", message
    image, prompt = message["content"]
    assert image["type"] == "image_url" and set(image["image_url"]) == {"url"}, image
    assert prompt["type"] == "text" and "dominant color" in prompt["text"], prompt
    assert "red" not in prompt["text"].lower(), prompt
    url = image["image_url"]["url"]
    prefix = "data:image/png;base64,"
    if not path.startswith("/zhipu/"):
        assert url.startswith(prefix), url
        url = url[len(prefix):]
    png = base64.b64decode(url, validate=True)  # Rejects a data-URI prefix on the Zhipu route.
    assert len(png) < 1024 and png.startswith(b"\x89PNG\r\n\x1a\n"), png[:8]
    chunks = []
    offset = 8
    while offset < len(png):
        length, kind = struct.unpack_from(">I4s", png, offset)
        data = png[offset + 8:offset + 8 + length]
        crc, = struct.unpack_from(">I", png, offset + 8 + length)
        assert crc == zlib.crc32(kind + data), kind
        chunks.append((kind, data))
        offset += 12 + length
    assert [kind for kind, _ in chunks] == [b"IHDR", b"IDAT", b"IEND"], chunks
    assert struct.unpack(">IIBBBBB", chunks[0][1]) == (96, 96, 8, 2, 0, 0, 0)
    row = b"\0" + b"\xff\0\0" * 96  # Unfiltered RGB scanline.
    assert zlib.decompress(chunks[1][1]) == row * 96, "Expected the built-in solid red image"


def main():
    requests = []

    class Handler(BaseHTTPRequestHandler):
        def log_message(self, *_):
            pass

        def do_GET(self):
            requests.append(("GET", self.path))
            self.send_error(404)

        def do_POST(self):
            payload = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
            requests.append(("POST", self.path, self.headers.get("Authorization"), payload))
            scenario = self.path.split("/")[1]
            code = {"office": 200, "ok": 200, "auth": 401, "redirect": 302}.get(scenario, 404)
            text = "OK"
            if scenario == "office":
                data = json.loads(payload["messages"][1]["content"])
                text = (json.dumps({"decision": "approve", "note": "fixture lead note"})
                        if "draft" in data else "fixture worker draft")
            if self.path in VISION_ROUTES:
                code, text = VISION_ROUTES[self.path]
            body = json.dumps({"choices": [{"finish_reason": "stop", "message": {
                "role": "assistant", "content": text}}]}).encode()
            self.send_response(code)
            if code == 302:
                self.send_header("Location", "/unexpected")
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)

    with ThreadingHTTPServer(("127.0.0.1", 0), Handler) as server:
        thread = Thread(target=server.serve_forever, daemon=True)
        thread.start()
        try:
            env = {**os.environ, "NO_PROXY": "127.0.0.1"}
            result = subprocess.run(
                [str(Path(sys.argv[1]).resolve()), "--smoke", "--smoke-api",
                 f"http://127.0.0.1:{server.server_port}"],
                env=env, timeout=65, capture_output=True,
            )
            assert result.returncode == 0, (result.returncode, result.stdout, result.stderr)
        finally:
            server.shutdown()
            thread.join()

    paths = [f"/{name}/v1/chat/completions" for name in ("office", "office", "ok", "auth", "redirect")]
    paths.extend(VISION_ROUTES)
    assert [(item[0], item[1]) for item in requests] == [("POST", path) for path in paths], requests
    for _, path, authorization, payload in requests:
        assert authorization is None, "The fixture must not receive any saved key"
        assert payload["model"] == "fixture-model" and payload["stream"] is False, payload
        if path in VISION_ROUTES:
            check_image_request(path, payload)
        elif not path.startswith("/office/"):
            assert payload["messages"] == [{"role": "user", "content": "Reply OK."}], payload
    common = {"brief": "fixture brief", "materials": ["fixture selected material"]}
    for request, expected in zip(requests[:2], (
        {**common, "previous_draft": "", "feedback": ""},
        {**common, "draft": "fixture worker draft"},
    )):
        payload = request[3]
        assert "tools" not in payload and "functions" not in payload, payload
        messages = payload["messages"]
        assert [msg["role"] for msg in messages] == ["system", "user"], messages
        assert all(isinstance(msg["content"], str) for msg in messages), messages
        assert json.loads(messages[1]["content"]) == expected, messages
    print("PASS: Qt text/vision/both and draft -> review -> human approval; image schema, rejection, "
          "and recognition verified; no tools, redirects, or saved key")


if __name__ == "__main__":
    main()
