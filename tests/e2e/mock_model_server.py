#!/usr/bin/env python3
# paperclip/tests/e2e/mock_model_server.py
"""Paperclip 端到端测试用的 OpenAI 兼容 Mock 模型服务器（纯标准库，不联网、不花钱）。

只实现一个端点：``POST /v1/chat/completions``（任意以 ``/chat/completions`` 结尾的路径都接受）。
按 JSON "剧本" 逐条返回回复，用于离线、可重复地验收 Agent 的工具调用闭环（see/click/type/.../DONE）。

剧本格式：列表或对象二选一 ------------------------------------------------

列表形式（最简）::

    [
      {"match": {"contains": "保存"}, "reply": "<see/>"},
      {"reply": "<click target=\\"保存\\"/>", "screenshot": true},
      {"reply": "DONE"}
    ]

对象形式（run_e2e.py 的场景文件就是这种）::

    {
      "name": "see_click_done",
      "fallback_reply": "DONE",
      "steps": [ ... ]
    }

每条 step 支持的字段：

=============== ==========================================================
reply           str，返回给客户端的 assistant content（默认 ""）
match           {"contains": "关键词"}；检查原始请求体是否包含该子串，
                结果写入统计（用于断言"模型确实看到目标/观察"）
screenshot      bool；期望本次请求带 image_url（记录 expected/actual 供断言）
expect_image    bool；同 screenshot，视觉模型链路用的显式语义（二选一即可）
image_min_bytes int；要求本次请求里的图片解码后字节数 >= 该值（配合 expect_image）
status          int；直接返回该 HTTP 错误码（如 500），用于测试重试
delay_ms        int；响应前 sleep，模拟慢模型/超时
finish_reason   str，默认 "stop"
model           str，覆盖响应里的 model 字段
note            str，仅用于日志
=============== ==========================================================

视觉请求统计：请求 content 里含 image_url（data URI）时，服务器会解码 base64 并记录
``image_bytes_len`` / ``image_sha256`` / ``image_mime`` / ``vision_request``，
用于离线断言"视觉模型确实收到了图、图确实是新截的那张"。

每个请求按顺序消费一条 step；剧本用完后返回 ``fallback_reply``（默认 "DONE"）。

副作用文件（供 run_e2e.py 与人工调试）：
  --port-file      实际监听端口（一行数字，客户端/编排器读它）
  --log            人类可读请求摘要（启动时清空，之后每请求追加 + 同步打印到 stderr）
  --requests-jsonl 每个请求一行 JSON，机器可读统计（has_image / image_b64_len / match_ok / status ...）

单独运行::

    python tests/e2e/mock_model_server.py --script tests/e2e/scenarios/see_click_done.json

退出：Ctrl+C / 被终止即可；调试时也可看 ``last_server.log``。
"""

from __future__ import annotations

import argparse
import base64
import hashlib
import json
import sys
import threading
import time
from datetime import datetime
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from typing import Any, Dict, List, Optional, Tuple

HERE = Path(__file__).resolve().parent

# Windows 下 Python 默认按 locale(cp936) 写管道，这里统一成 UTF-8，避免中文乱码。
for _stream in (sys.stdout, sys.stderr):
    try:
        _stream.reconfigure(encoding="utf-8", errors="replace")  # type: ignore[attr-defined]
    except (AttributeError, ValueError):
        pass


# --------------------------------------------------------------------------- 剧本
def normalize_script(data: Any, source: str = "<memory>") -> Dict[str, Any]:
    """把列表或对象剧本规范化成 {name, steps, fallback_reply}。"""
    if isinstance(data, list):
        obj: Dict[str, Any] = {"steps": data}
    elif isinstance(data, dict):
        obj = dict(data)
        obj["steps"] = list(obj.get("steps") or [])
    else:
        raise ValueError(f"剧本必须是 JSON 列表或对象: {source}")

    steps: List[Dict[str, Any]] = []
    for i, raw in enumerate(obj["steps"]):
        if not isinstance(raw, dict):
            raise ValueError(f"剧本第 {i + 1} 条不是 JSON 对象: {source}")
        status = raw.get("status")
        try:
            status = int(status) if status is not None else 0
        except (TypeError, ValueError):
            raise ValueError(f"剧本第 {i + 1} 条 status 不是整数: {raw.get('status')!r}")
        if status and not (400 <= status <= 599):
            raise ValueError(f"剧本第 {i + 1} 条 status 非法（需 400..599 或省略）: {status}")
        match = raw.get("match")
        if match is not None and not (isinstance(match, dict) and isinstance(match.get("contains"), str)):
            raise ValueError(f"剧本第 {i + 1} 条 match 需为 {{\"contains\": \"...\"}}: {match!r}")
        expect_image = raw.get("expect_image")
        if expect_image is not None and not isinstance(expect_image, bool):
            raise ValueError(f"剧本第 {i + 1} 条 expect_image 需为 bool: {expect_image!r}")
        try:
            image_min_bytes = int(raw.get("image_min_bytes", 0) or 0)
        except (TypeError, ValueError) as exc:
            raise ValueError(
                f"剧本第 {i + 1} 条 image_min_bytes 不是整数: {raw.get('image_min_bytes')!r}"
            ) from exc
        if image_min_bytes < 0:
            raise ValueError(f"剧本第 {i + 1} 条 image_min_bytes 不能为负: {image_min_bytes}")
        steps.append(
            {
                "reply": raw.get("reply", ""),
                "match": match,
                "screenshot": raw.get("screenshot"),
                "expect_image": expect_image,
                "image_min_bytes": image_min_bytes,
                "status": status,
                "delay_ms": int(raw.get("delay_ms", 0) or 0),
                "finish_reason": raw.get("finish_reason", "stop") or "stop",
                "model": raw.get("model"),
                "note": raw.get("note", ""),
            }
        )

    obj["steps"] = steps
    obj.setdefault("fallback_reply", "DONE")
    obj.setdefault("name", Path(source).stem if source else "mock")
    return obj


def load_script(path: str) -> Dict[str, Any]:
    text = Path(path).read_text(encoding="utf-8")
    try:
        data = json.loads(text)
    except json.JSONDecodeError as exc:
        raise ValueError(f"剧本不是合法 JSON: {path}: {exc}") from exc
    return normalize_script(data, source=str(path))


# --------------------------------------------------------------------------- 请求摘要
def _decode_image_payload(url: str) -> bytes:
    """把 image_url.url（data URI 或裸 base64）解码成原始字节；失败返回 b""。"""
    if not isinstance(url, str) or not url:
        return b""
    payload = url
    if payload.startswith("data:"):
        comma = payload.find(",")
        if comma < 0:
            return b""
        header, payload = payload[:comma], payload[comma + 1 :]
        if ";base64" not in header:
            return b""  # 只支持 base64 data URI（OpenAI 视觉协议就是这么传的）
    try:
        return base64.b64decode(payload, validate=False)
    except (ValueError, TypeError):
        return b""


def summarize_request(body: Any, raw_text: str) -> Dict[str, Any]:
    """从 OpenAI chat 请求里提取：是否带图、图片字节数/sha256、文本内容。"""
    has_image = False
    image_count = 0
    image_b64_len = 0
    image_bytes_len = 0
    image_sha256 = ""
    image_mime = ""
    text_parts: List[str] = []
    messages = body.get("messages") if isinstance(body, dict) else None
    if isinstance(messages, list):
        for msg in messages:
            if not isinstance(msg, dict):
                continue
            content = msg.get("content")
            if isinstance(content, str):
                text_parts.append(content)
            elif isinstance(content, list):
                for part in content:
                    if not isinstance(part, dict):
                        continue
                    ptype = part.get("type")
                    if ptype == "text":
                        text_parts.append(str(part.get("text", "")))
                    elif ptype == "image_url":
                        has_image = True
                        image_count += 1
                        iu = part.get("image_url")
                        url = iu.get("url", "") if isinstance(iu, dict) else ""
                        image_b64_len += len(url)
                        if url.startswith("data:") and not image_mime:
                            image_mime = url[5:].split(";", 1)[0]
                        payload = _decode_image_payload(url)
                        image_bytes_len += len(payload)
                        if payload and not image_sha256:
                            image_sha256 = hashlib.sha256(payload).hexdigest()
    return {
        "has_image": has_image,
        "image_count": image_count,
        "image_b64_len": image_b64_len,
        "image_bytes_len": image_bytes_len,
        "image_sha256": image_sha256,
        "image_mime": image_mime,
        "vision_request": bool(has_image and image_bytes_len > 0),
        "messages": len(messages) if isinstance(messages, list) else 0,
        "text": "\n".join(text_parts),
        "raw_text": raw_text,
    }


# --------------------------------------------------------------------------- 状态
class MockState:
    """剧本消费游标 + 请求统计（线程安全）。"""

    def __init__(
        self,
        script: Dict[str, Any],
        log_path: Optional[str] = None,
        requests_path: Optional[str] = None,
        verbose: bool = True,
    ) -> None:
        self.script = script
        self.steps: List[Dict[str, Any]] = script["steps"]
        self.fallback_reply: str = script.get("fallback_reply", "DONE")
        self.name: str = script.get("name", "mock")
        self.verbose = verbose
        self.lock = threading.Lock()
        self.index = 0
        self.records: List[Dict[str, Any]] = []
        self.log_path = Path(log_path) if log_path else None
        self.requests_path = Path(requests_path) if requests_path else None

        if self.log_path is not None:
            self.log_path.parent.mkdir(parents=True, exist_ok=True)
            self.log_path.write_text(
                f"[mock] script={self.name} steps={len(self.steps)} "
                f"started={datetime.now().isoformat(timespec='seconds')}\n",
                encoding="utf-8",
            )
        if self.requests_path is not None:
            self.requests_path.parent.mkdir(parents=True, exist_ok=True)
            self.requests_path.write_text("", encoding="utf-8")

    # -- 取剧本 / 记录统计（调用方持锁或由 next_record 内部加锁） -------------
    def _take_step(self) -> Tuple[Dict[str, Any], Optional[int], bool]:
        idx = self.index
        if idx < len(self.steps):
            self.index += 1
            return self.steps[idx], idx + 1, False
        return (
            {
                "reply": self.fallback_reply,
                "match": None,
                "screenshot": None,
                "expect_image": None,
                "image_min_bytes": 0,
                "status": 0,
                "delay_ms": 0,
                "finish_reason": "stop",
                "model": None,
                "note": "fallback",
            },
            None,
            True,
        )

    def next_record(self, summary: Dict[str, Any]) -> Tuple[Dict[str, Any], Dict[str, Any]]:
        with self.lock:
            step, step_no, fallback = self._take_step()
            request_no = len(self.records) + 1

            contains = (step.get("match") or {}).get("contains") if step.get("match") else None
            match_ok: Optional[bool] = None
            if contains:
                match_ok = contains in summary["raw_text"]

            expected_shot = step.get("screenshot")
            screenshot_ok: Optional[bool] = None
            if expected_shot is not None:
                screenshot_ok = bool(expected_shot) == bool(summary["has_image"])

            # 视觉模型断言：expect_image（bool）/ image_min_bytes（解码后字节数下限）。
            # screenshot 是旧字段，这里作为别名保持向后兼容。
            expected_image = step.get("expect_image")
            if expected_image is None and expected_shot is not None:
                expected_image = expected_shot
            image_min_bytes = int(step.get("image_min_bytes") or 0)
            image_ok: Optional[bool] = None
            if expected_image is not None or image_min_bytes > 0:
                ok = True
                if expected_image is not None:
                    ok = bool(expected_image) == bool(summary["has_image"])
                if image_min_bytes > 0:
                    ok = ok and int(summary["image_bytes_len"]) >= image_min_bytes
                image_ok = ok

            reply = step.get("reply") or ""
            status = int(step.get("status") or 0)
            record: Dict[str, Any] = {
                "request": request_no,
                "step": step_no,
                "fallback": fallback,
                "has_image": bool(summary["has_image"]),
                "image_count": int(summary["image_count"]),
                "image_b64_len": int(summary["image_b64_len"]),
                "image_bytes_len": int(summary["image_bytes_len"]),
                "image_sha256": summary["image_sha256"],
                "image_mime": summary["image_mime"],
                "vision_request": bool(summary["vision_request"]),
                "messages": int(summary["messages"]),
                "match_contains": contains,
                "match_ok": match_ok,
                "screenshot_expected": expected_shot,
                "screenshot_ok": screenshot_ok,
                "expect_image": expected_image,
                "image_min_bytes": image_min_bytes,
                "image_ok": image_ok,
                "status": status if status else 200,
                "reply": reply,
                "reply_len": len(reply),
                "request_bytes": len(summary["raw_text"]),
                # Full conversation text: e2e assertions look for the goal and
                # tool arguments, which often sit past the system prompt.
                "text": summary["text"][:40000],
                "time": datetime.now().isoformat(timespec="milliseconds"),
            }
            self.records.append(record)
            self._write(record)
            return record, step

    # -- 落盘 / 打印 ---------------------------------------------------------
    def _write(self, record: Dict[str, Any]) -> None:
        step_txt = f"{record['step']}/{len(self.steps)}" if record["step"] else f"-/{len(self.steps)}"
        reply_show = record["reply"].replace("\r", " ").replace("\n", " ")[:80]
        sha_show = (record.get("image_sha256") or "")[:12]
        line = (
            f"[mock] req#{record['request']:02d} step={step_txt} "
            f"has_image={'true' if record['has_image'] else 'false'} "
            f"vision={'true' if record.get('vision_request') else 'false'} "
            f"image_b64={record['image_b64_len']} "
            f"image_bytes={record.get('image_bytes_len', 0)} "
            f"sha={sha_show or '-'} "
            f"match={_tri(record['match_ok'])} "
            f"shot={_tri(record['screenshot_ok'])} "
            f"img={_tri(record.get('image_ok'))} "
            f"status={record['status']} reply=\"{reply_show}\""
        )
        if self.log_path is not None:
            with self.log_path.open("a", encoding="utf-8") as fh:
                fh.write(line + "\n")
        if self.requests_path is not None:
            with self.requests_path.open("a", encoding="utf-8") as fh:
                fh.write(json.dumps(record, ensure_ascii=False) + "\n")
        if self.verbose:
            print(line, file=sys.stderr, flush=True)


def _tri(value: Optional[bool]) -> str:
    if value is None:
        return "n/a"
    return "ok" if value else "FAIL"


# --------------------------------------------------------------------------- HTTP
class MockHandler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"
    server_version = "PaperclipMock/1.0"

    # 不需要默认的 stderr 访问日志（我们自己的摘要更有用）。
    def log_message(self, fmt: str, *args: Any) -> None:  # noqa: A003
        return

    # -- helpers ---------------------------------------------------------
    @property
    def state(self) -> MockState:
        return self.server.mock_state  # type: ignore[attr-defined]

    def _send_json(self, code: int, obj: Dict[str, Any]) -> None:
        payload = json.dumps(obj, ensure_ascii=False).encode("utf-8")
        self.send_response(code)
        self.send_header("Content-Type", "application/json; charset=utf-8")
        self.send_header("Content-Length", str(len(payload)))
        self.end_headers()
        self.wfile.write(payload)

    def _send_openai(self, content: str, model: str, finish_reason: str, request_no: int,
                     image_bytes_len: int = 0) -> None:
        content_bytes = len(content.encode("utf-8"))
        # 假 usage，但字段齐全且"视觉请求的 prompt_tokens 明显更大"（图片有固定 token 成本）。
        image_tokens = (256 + max(0, int(image_bytes_len) // 100)) if image_bytes_len > 0 else 0
        prompt_tokens = 128 + image_tokens
        completion_tokens = max(1, content_bytes // 4)
        self._send_json(
            200,
            {
                "id": f"chatcmpl-mock-{request_no}",
                "object": "chat.completion",
                "created": int(time.time()),
                "model": model,
                "choices": [
                    {
                        "index": 0,
                        "message": {"role": "assistant", "content": content},
                        "finish_reason": finish_reason,
                    }
                ],
                "usage": {
                    "prompt_tokens": prompt_tokens,
                    "completion_tokens": completion_tokens,
                    "total_tokens": prompt_tokens + completion_tokens,
                },
            },
        )

    # -- routes ----------------------------------------------------------
    def do_GET(self) -> None:  # noqa: N802
        path = self.path.split("?")[0].rstrip("/")
        if path in ("", "/health"):
            vision_requests = sum(1 for r in self.state.records if r.get("vision_request"))
            self._send_json(
                200,
                {
                    "ok": True,
                    "name": self.state.name,
                    "requests": len(self.state.records),
                    "vision_requests": vision_requests,
                    "steps": len(self.state.steps),
                },
            )
        else:
            self._send_json(404, {"error": {"message": f"unknown path: {self.path}"}})

    def do_POST(self) -> None:  # noqa: N802
        path = self.path.split("?")[0]
        if not path.endswith("/chat/completions"):
            self._send_json(404, {"error": {"message": f"unknown endpoint: {self.path}"}})
            return

        try:
            length = int(self.headers.get("Content-Length") or 0)
        except ValueError:
            length = 0
        raw = self.rfile.read(length) if length > 0 else b""
        raw_text = raw.decode("utf-8", "replace")
        try:
            body: Any = json.loads(raw_text) if raw_text.strip() else {}
        except json.JSONDecodeError:
            body = {}

        summary = summarize_request(body, raw_text)
        record, step = self.state.next_record(summary)

        if int(step.get("delay_ms") or 0) > 0:
            time.sleep(int(step["delay_ms"]) / 1000.0)

        status = int(step.get("status") or 0)
        if status >= 400:
            self._send_json(
                status,
                {
                    "error": {
                        "type": "mock_server_error",
                        "code": status,
                        "message": f"mock injected HTTP {status} for request #{record['request']}",
                    }
                },
            )
            return

        content = step.get("reply") or ""
        model = step.get("model") or (body.get("model") if isinstance(body, dict) else None) or "mock-vision"
        self._send_openai(content, str(model), str(step.get("finish_reason") or "stop"),
                          record["request"], int(record.get("image_bytes_len") or 0))


# --------------------------------------------------------------------------- 启停
def create_server(
    script: Dict[str, Any],
    host: str = "127.0.0.1",
    port: int = 0,
    port_file: Optional[str] = None,
    log_file: Optional[str] = None,
    requests_file: Optional[str] = None,
    verbose: bool = True,
) -> Tuple[ThreadingHTTPServer, MockState]:
    """创建（未启动）服务器；绑定端口后立即写 --port-file。"""
    state = MockState(script, log_path=log_file, requests_path=requests_file, verbose=verbose)
    server = ThreadingHTTPServer((host, port), MockHandler)
    server.daemon_threads = True
    server.mock_state = state  # type: ignore[attr-defined]
    actual_port = server.server_address[1]
    if port_file:
        pf = Path(port_file)
        pf.parent.mkdir(parents=True, exist_ok=True)
        pf.write_text(f"{actual_port}\n", encoding="utf-8")
    print(
        f"[mock] listening on http://{host}:{actual_port}/v1  "
        f"(script={state.name}, steps={len(state.steps)}, "
        f"fallback={state.fallback_reply!r})",
        file=sys.stderr,
        flush=True,
    )
    return server, state


def start_in_process(
    script: Dict[str, Any],
    port: int = 0,
    port_file: Optional[str] = None,
    log_file: Optional[str] = None,
    requests_file: Optional[str] = None,
    verbose: bool = True,
) -> Tuple[ThreadingHTTPServer, MockState, threading.Thread]:
    """在后台线程启动服务器（run_e2e.py --self-test 用）。返回 (server, state, thread)。"""
    server, state = create_server(
        script,
        port=port,
        port_file=port_file,
        log_file=log_file,
        requests_file=requests_file,
        verbose=verbose,
    )
    thread = threading.Thread(target=server.serve_forever, name="mock-http", daemon=True)
    thread.start()
    return server, state, thread


def stop_in_process(server: ThreadingHTTPServer, thread: Optional[threading.Thread] = None) -> None:
    server.shutdown()
    server.server_close()
    if thread is not None:
        thread.join(timeout=5.0)


# --------------------------------------------------------------------------- main
def build_arg_parser() -> argparse.ArgumentParser:
    ap = argparse.ArgumentParser(
        description="Paperclip e2e mock OpenAI-compatible model server (stdlib only)."
    )
    ap.add_argument("--script", required=True, help="JSON 剧本路径（列表或对象形式）")
    ap.add_argument("--host", default="127.0.0.1")
    ap.add_argument("--port", type=int, default=0, help="0 = 自动选择空闲端口（默认）")
    ap.add_argument("--port-file", default=str(HERE / "last_port.txt"))
    ap.add_argument("--log", default=str(HERE / "last_server.log"))
    ap.add_argument("--requests-jsonl", default=str(HERE / "last_requests.jsonl"))
    ap.add_argument("--quiet", action="store_true", help="不打印每请求摘要到 stderr")
    # Overrides the scenario's fallback_reply (the reply used once the scripted
    # steps are exhausted). Useful for driving a CLI that may make extra steps.
    ap.add_argument("--fallback-reply", default=None, help="剧本用完后返回的默认回复")
    return ap


def main(argv: Optional[List[str]] = None) -> int:
    args = build_arg_parser().parse_args(argv)
    try:
        script = load_script(args.script)
    except (OSError, ValueError) as exc:
        print(f"[mock] 加载剧本失败: {exc}", file=sys.stderr)
        return 2

    if getattr(args, "fallback_reply", None) is not None:
        script["fallback_reply"] = args.fallback_reply

    server, _state = create_server(
        script,
        host=args.host,
        port=args.port,
        port_file=args.port_file,
        log_file=args.log,
        requests_file=args.requests_jsonl,
        verbose=not args.quiet,
    )
    try:
        server.serve_forever(poll_interval=0.2)
    except KeyboardInterrupt:
        pass
    finally:
        server.server_close()
        print("[mock] stopped", file=sys.stderr, flush=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())
