#!/usr/bin/env python3
# paperclip/tests/e2e/run_e2e.py
"""Paperclip 端到端验收编排器（Python 标准库，不装依赖、不花钱）。

它做的事情：

1. 启动 ``mock_model_server.py``（OpenAI 兼容，随机端口，剧本驱动）；
2. 用一个**临时配置**把 ``build/bin/paperclip.exe`` 指向 mock 服务器
   （CLI 暂无 ``--config`` 参数：临时替换 ``build/bin/Public/config.txt`` 并在结束后恢复，
   仓库根目录的 ``Public/config.txt`` 完全不碰；如果以后 CLI 支持 ``--config`` 会自动改用参数）；
3. 以 ``--dry-run``（绝不注入真实鼠标键盘）跑 Agent，捕获 stdout/stderr 与 ``UserData/logs``；
4. 断言：退出码、工具调用序列（see→click→DONE ...）、DONE 标记、模型请求次数、
   剧本要求的请求是否带截图/是否触发注入错误、没有崩溃/超时；
5. 输出逐项 PASS/FAIL + 耗时，写 ``tests/e2e/report.txt``，返回 0/1（环境缺失时返回 2）。

用法::

    python tests/e2e/run_e2e.py --self-test        # 只自测 mock server（不需要 paperclip.exe）
    python tests/e2e/run_e2e.py                    # 跑 tests/e2e/scenarios/*.json 全部场景
    python tests/e2e/run_e2e.py --scenario tests/e2e/scenarios/error_retry_done.json
    python tests/e2e/run_e2e.py --no-vision        # 纯文本模式（跳过截图断言）
    python tests/e2e/run_e2e.py --require-vision   # 视觉不可用时截图断言记为 FAIL（默认 SKIP）

退出码：0=全部通过；1=有失败；2=环境缺失（paperclip.exe 不存在/未构建）。
"""

from __future__ import annotations

import argparse
import base64
import hashlib
import json
import os
import re
import shutil
import subprocess
import sys
import time
import urllib.error
import urllib.request
from datetime import datetime
from pathlib import Path
from typing import Any, Dict, List, Optional, Tuple

HERE = Path(__file__).resolve().parent
REPO = HERE.parents[1]

# Windows 下 Python 默认按 locale(cp936) 写管道，这里统一成 UTF-8，避免中文乱码。
for _stream in (sys.stdout, sys.stderr):
    try:
        _stream.reconfigure(encoding="utf-8", errors="replace")  # type: ignore[attr-defined]
    except (AttributeError, ValueError):
        pass

sys.path.insert(0, str(HERE))
import mock_model_server as mock  # noqa: E402  (同目录模块)

DEFAULT_EXE = REPO / "build" / "bin" / "paperclip.exe"
SCENARIOS_DIR = HERE / "scenarios"
RUNS_DIR = HERE / "_runs"
REPORT_PATH = HERE / "report.txt"
PORT_FILE = HERE / "last_port.txt"
SERVER_LOG = HERE / "last_server.log"
REQUESTS_JSONL = HERE / "last_requests.jsonl"

ANSI_RE = re.compile(r"\x1b\[[0-9;]*[A-Za-z]")
# CLI 的 onTool 回调输出：  "  [1] <see> OK"  /  "  [1] <vlm> 失败"
TOOL_LINE_RE = re.compile(r"^\s*\[(\d+)\]\s*<([A-Za-z_][\w]*)>\s*(OK|失败)", re.MULTILINE)
SHOT_LINE_RE = re.compile(r"\[截图\][^\n]*?\((\d+) bytes base64\)")

CRASH_MARKERS = [
    "Traceback (most recent call last)",
    "terminate called",
    "Access violation",
    "Segmentation fault",
    "std::bad_alloc",
    "0xC0000005",
    "STATUS_STACK_BUFFER_OVERRUN",
]


# --------------------------------------------------------------------------- utility
def strip_ansi(text: str) -> str:
    return ANSI_RE.sub("", text or "")


def decode(data: Any) -> str:
    if data is None:
        return ""
    if isinstance(data, bytes):
        return data.decode("utf-8", "replace")
    return str(data)


def is_subsequence(needle: List[str], haystack: List[str]) -> bool:
    it = iter(haystack)
    return all(any(item == want for item in it) for want in needle)


def extract_tool_sequence(stdout: str) -> List[str]:
    return [m.group(2) for m in TOOL_LINE_RE.finditer(strip_ansi(stdout))]


def extract_tool_results(stdout: str) -> List[Dict[str, Any]]:
    """按出现顺序返回 [{"name": ..., "ok": bool}]（失败工具也计入，便于断言工具是否真的落地）。"""
    out: List[Dict[str, Any]] = []
    for m in TOOL_LINE_RE.finditer(strip_ansi(stdout)):
        out.append({"name": m.group(2), "ok": m.group(3) == "OK"})
    return out


def read_jsonl(path: Path) -> List[Dict[str, Any]]:
    records: List[Dict[str, Any]] = []
    try:
        lines = path.read_text(encoding="utf-8", errors="replace").splitlines()
    except OSError:
        return records
    for line in lines:
        line = line.strip()
        if not line:
            continue
        try:
            obj = json.loads(line)
        except json.JSONDecodeError:
            continue
        if isinstance(obj, dict):
            records.append(obj)
    return records


def tail(text: str, lines: int = 30) -> str:
    parts = (text or "").splitlines()
    return "\n".join(parts[-lines:])


# --------------------------------------------------------------------------- checks
class Checker:
    """一条通过的检查 / 失败的检查 / 跳过的检查。"""

    def __init__(self, name: str) -> None:
        self.name = name
        self.checks: List[Dict[str, Any]] = []
        self.skips: List[Dict[str, str]] = []

    def add(self, ok: bool, label: str, detail: str = "") -> None:
        ok = bool(ok)
        self.checks.append({"ok": ok, "label": label, "detail": detail})
        print(f"    [{'PASS' if ok else 'FAIL'}] {label}" + (f"   ({detail})" if detail else ""))

    def skip(self, label: str, detail: str = "") -> None:
        self.skips.append({"label": label, "detail": detail})
        print(f"    [SKIP] {label}" + (f"   ({detail})" if detail else ""))

    @property
    def failures(self) -> List[Dict[str, Any]]:
        return [c for c in self.checks if not c["ok"]]

    @property
    def passed(self) -> bool:
        return not self.failures


class ScenarioResult:
    def __init__(self, name: str, path: Path) -> None:
        self.name = name
        self.path = path
        self.checker = Checker(name)
        self.elapsed = 0.0
        self.exit_code: Optional[int] = None
        self.requests = 0
        self.run_dir: Optional[Path] = None
        self.vision_available: Optional[bool] = None

    @property
    def passed(self) -> bool:
        return self.checker.passed

    def server_report(self) -> str:
        head = f"  -- {self.name}  {'PASS' if self.passed else 'FAIL'}"
        meta = f" ({self.elapsed:.1f}s, exit={self.exit_code}, requests={self.requests})"
        lines = [head + meta]
        for c in self.checker.checks:
            if not c["ok"]:
                lines.append(f"       [FAIL] {c['label']}  {c['detail']}")
        for s in self.checker.skips:
            lines.append(f"       [SKIP] {s['label']}  {s['detail']}")
        return "\n".join(lines)


# --------------------------------------------------------------------------- HTTP helpers
def http_post_json(url: str, obj: Any, timeout: float = 15.0) -> Tuple[int, Any]:
    data = json.dumps(obj, ensure_ascii=False).encode("utf-8")
    req = urllib.request.Request(
        url, data=data, headers={"Content-Type": "application/json"}, method="POST"
    )
    try:
        with urllib.request.urlopen(req, timeout=timeout) as resp:
            return int(resp.status), json.loads(resp.read().decode("utf-8", "replace"))
    except urllib.error.HTTPError as exc:
        body = exc.read().decode("utf-8", "replace")
        try:
            parsed: Any = json.loads(body)
        except json.JSONDecodeError:
            parsed = {"raw": body}
        return int(exc.code), parsed


def http_get_json(url: str, timeout: float = 10.0) -> Tuple[int, Any]:
    req = urllib.request.Request(url, method="GET")
    try:
        with urllib.request.urlopen(req, timeout=timeout) as resp:
            return int(resp.status), json.loads(resp.read().decode("utf-8", "replace"))
    except urllib.error.HTTPError as exc:
        return int(exc.code), {}


# --------------------------------------------------------------------------- self-test
SELF_TEST_SCRIPT: Dict[str, Any] = {
    "name": "self_test",
    "fallback_reply": "DONE",
    "steps": [
        {"match": {"contains": "SELFTEST_GOAL"}, "reply": "<see/>"},
        {"reply": "<click target=\"保存\"/>", "screenshot": True},
        {"status": 500, "reply": ""},
        {"reply": "DONE"},
        # 视觉模型链路：带图请求 + 图片字节数下限断言
        {"reply": "vision ok", "expect_image": True, "image_min_bytes": 20},
        # 纯文本请求：显式要求"不带图"
        {"reply": "text only ok", "expect_image": False},
    ],
}

TINY_PNG_B64 = (
    "iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAYAAAAfFcSJAAAADUlEQVR42mP8z8BQDwAEhQGAhKmMIQAAAABJRU5ErkJggg=="
)


def _selftest_request(text: str, image_b64: Optional[str] = None) -> Dict[str, Any]:
    if image_b64:
        content: Any = [
            {"type": "text", "text": text},
            {
                "type": "image_url",
                "image_url": {"url": "data:image/png;base64," + image_b64},
            },
        ]
    else:
        content = text
    return {
        "model": "mock-vision",
        "max_tokens": 1500,
        "messages": [
            {"role": "system", "content": "paperclip e2e self-test"},
            {"role": "user", "content": content},
        ],
    }


def run_self_test(args: argparse.Namespace) -> bool:
    """不需要 paperclip.exe：验证 mock 服务器本身（剧本/截图/错误注入/统计/落盘）。"""
    print("=== e2e self-test: mock model server（不需要 paperclip.exe） ===")
    checker = Checker("self-test")
    started = time.time()
    server, state, thread = mock.start_in_process(
        mock.normalize_script(SELF_TEST_SCRIPT, source="self_test"),
        port=0,
        port_file=str(PORT_FILE),
        log_file=str(SERVER_LOG),
        requests_file=str(REQUESTS_JSONL),
        verbose=False,
    )
    base = f"http://127.0.0.1:{server.server_address[1]}/v1"
    try:
        # -- 0) 随机端口 + port 文件 --------------------------------------
        port_text = PORT_FILE.read_text(encoding="utf-8").strip() if PORT_FILE.exists() else ""
        checker.add(port_text.isdigit() and int(port_text) > 0, "端口 0 自动分配并写 last_port.txt",
                    f"port={port_text or '?'}")

        # -- 1) 第 1 次请求：文本，match 命中 -----------------------------
        code1, body1 = http_post_json(base + "/chat/completions",
                                      _selftest_request("SELFTEST_GOAL 保存按钮"))
        content1 = ((body1.get("choices") or [{}])[0].get("message") or {}).get("content", "")
        checker.add(code1 == 200, "请求 #1 HTTP 200", f"status={code1}")
        checker.add(content1 == "<see/>", "剧本按序返回第 1 条回复", repr(content1))
        checker.add(bool(body1.get("usage", {}).get("total_tokens", 0)), "响应带 OpenAI usage 字段")
        rec1 = state.records[0] if state.records else {}
        checker.add(rec1.get("match_ok") is True, "match.contains 命中 SELFTEST_GOAL")

        # -- 2) 第 2 次请求：带 image_url，剧本要求截图 -------------------
        code2, body2 = http_post_json(
            base + "/chat/completions", _selftest_request("请点击保存", TINY_PNG_B64)
        )
        content2 = ((body2.get("choices") or [{}])[0].get("message") or {}).get("content", "")
        checker.add(code2 == 200, "请求 #2 HTTP 200", f"status={code2}")
        checker.add(content2 == '<click target="保存"/>', "剧本按序返回第 2 条回复", repr(content2))
        rec2 = state.records[1] if len(state.records) > 1 else {}
        checker.add(rec2.get("has_image") is True, "带图请求被正确识别",
                    f"image_count={rec2.get('image_count')}")
        checker.add(int(rec2.get("image_b64_len", 0)) >= len(TINY_PNG_B64),
                    "记录图片 base64 长度", f"b64={rec2.get('image_b64_len')}")
        checker.add(rec2.get("screenshot_ok") is True, "step.screenshot=true 校验通过")

        # -- 3) 第 3 次请求：注入 HTTP 500 -------------------------------
        code3, body3 = http_post_json(base + "/chat/completions", _selftest_request("触发错误"))
        checker.add(code3 == 500, "错误注入返回 HTTP 500", f"status={code3}")
        checker.add(isinstance(body3.get("error"), dict), "错误体是 OpenAI error 格式")

        # -- 4) 第 4 次请求：DONE，剧本顺序推进 --------------------------
        code4, body4 = http_post_json(base + "/chat/completions", _selftest_request("收尾"))
        content4 = ((body4.get("choices") or [{}])[0].get("message") or {}).get("content", "")
        checker.add(code4 == 200 and content4 == "DONE", "第 4 条回复 DONE", repr(content4))

        # -- 5) 第 5 次请求：视觉模型（带 image_url）----------------------
        png_bytes = base64.b64decode(TINY_PNG_B64)
        code5, body5 = http_post_json(base + "/chat/completions",
                                      _selftest_request("看图回答问题", TINY_PNG_B64))
        content5 = ((body5.get("choices") or [{}])[0].get("message") or {}).get("content", "")
        rec5 = state.records[4] if len(state.records) > 4 else {}
        checker.add(code5 == 200 and content5 == "vision ok", "视觉模型请求返回剧本回复",
                    repr(content5))
        checker.add(rec5.get("vision_request") is True and rec5.get("has_image") is True,
                    "视觉请求识别（has_image/vision_request）")
        checker.add(int(rec5.get("image_bytes_len") or 0) == len(png_bytes),
                    "image_bytes_len == base64 解码后的字节数",
                    f"实际 {rec5.get('image_bytes_len')}，期望 {len(png_bytes)}")
        checker.add(rec5.get("image_sha256") == hashlib.sha256(png_bytes).hexdigest(),
                    "image_sha256 == 解码字节的 sha256",
                    (rec5.get("image_sha256") or "")[:16])
        checker.add(rec5.get("image_ok") is True,
                    "step.expect_image + image_min_bytes 校验通过",
                    f"min={rec5.get('image_min_bytes')} bytes={rec5.get('image_bytes_len')}")
        usage5 = body5.get("usage") or {}
        checker.add(int(usage5.get("prompt_tokens") or 0) > 128,
                    "视觉请求 usage.prompt_tokens 计入图片成本",
                    f"prompt_tokens={usage5.get('prompt_tokens')}")

        # -- 6) 第 6 次请求：纯文本 + expect_image=false ------------------
        code6, body6 = http_post_json(base + "/chat/completions", _selftest_request("纯文本请求"))
        content6 = ((body6.get("choices") or [{}])[0].get("message") or {}).get("content", "")
        rec6 = state.records[5] if len(state.records) > 5 else {}
        checker.add(code6 == 200 and content6 == "text only ok", "纯文本请求返回剧本回复",
                    repr(content6))
        checker.add(rec6.get("image_ok") is True and rec6.get("has_image") is False,
                    "expect_image=false 对纯文本请求通过")

        step_indexes = [r.get("step") for r in state.records]
        checker.add(step_indexes == [1, 2, 3, 4, 5, 6], "剧本按请求顺序推进", str(step_indexes))

        # -- 7) 落盘文件 -------------------------------------------------
        log_text = SERVER_LOG.read_text(encoding="utf-8", errors="replace") if SERVER_LOG.exists() else ""
        checker.add("has_image=true" in log_text, "last_server.log 记录请求摘要（含带图标记）")
        checker.add("vision=true" in log_text and "image_bytes=" in log_text,
                    "last_server.log 记录视觉请求（vision/image_bytes/sha）")
        checker.add(
            "req#06" in log_text and "step=6/6" in log_text,
            "last_server.log 记录步数",
            f"{len(log_text.splitlines())} 行",
        )
        records_jsonl = read_jsonl(REQUESTS_JSONL)
        checker.add(len(records_jsonl) == 6, "last_requests.jsonl 6 条机器可读统计",
                    f"{len(records_jsonl)} 条")
        if records_jsonl:
            checker.add(records_jsonl[0].get("has_image") is False and
                        records_jsonl[1].get("has_image") is True,
                        "统计区分带图/不带图请求")
        # -- 8) /health ---------------------------------------------------
        hcode, hbody = http_get_json(f"http://127.0.0.1:{server.server_address[1]}/health")
        checker.add(hcode == 200 and hbody.get("requests") == 6,
                    "GET /health 请求统计正确", f"requests={hbody.get('requests')}")
        checker.add(int(hbody.get("vision_requests") or 0) >= 1,
                    "GET /health 视觉请求统计正确",
                    f"vision_requests={hbody.get('vision_requests')}")
    finally:
        mock.stop_in_process(server, thread)

    elapsed = time.time() - started
    ok = checker.passed
    print(f"\nSELF-TEST: {'PASS' if ok else 'FAIL'}  "
          f"({len(checker.checks) - len(checker.failures)}/{len(checker.checks)} checks, "
          f"{elapsed:.2f}s)")
    write_report(
        [
            "=== Paperclip e2e report ===",
            f"time: {datetime.now().isoformat(timespec='seconds')}",
            "mode: self-test（mock server only，不需要 paperclip.exe）",
            f"python: {sys.version.split()[0]}",
            "",
            "checks:",
        ]
        + [f"  [{'PASS' if c['ok'] else 'FAIL'}] {c['label']}" + (f"  ({c['detail']})" if c["detail"] else "")
           for c in checker.checks]
        + ["", f"SELF-TEST: {'PASS' if ok else 'FAIL'}  ({elapsed:.2f}s)"]
    )
    return ok


# --------------------------------------------------------------------------- config swap
class ConfigSwap:
    """临时替换文件内容，__exit__ 时恢复原文件（仓库根 Public/config.txt 不碰）。"""

    def __init__(self, files: Dict[Path, Optional[str]]) -> None:
        self.specs: List[Tuple[Path, Path, Optional[str]]] = []
        for path, content in files.items():
            self.specs.append((Path(path), Path(str(path) + ".e2e_bak"), content))

    def __enter__(self) -> "ConfigSwap":
        for path, bak, content in self.specs:
            path.parent.mkdir(parents=True, exist_ok=True)
            if path.exists():
                if bak.exists():
                    bak.unlink()
                path.rename(bak)
            if content is not None:
                path.write_text(content, encoding="utf-8")
        return self

    def __exit__(self, *exc_info: Any) -> bool:
        for path, bak, _content in self.specs:
            if path.exists():
                path.unlink()
            if bak.exists():
                bak.rename(path)
        return False


def build_config(port: int, max_steps: int, shot_width: int = 640) -> str:
    return (
        "# 由 tests/e2e/run_e2e.py 生成：指向本地 mock 模型；测试结束会恢复原文件\n"
        f"vision mock http://127.0.0.1:{port}/v1 sk-e2e-mock mock-vision\n"
        "route vision mock\n"
        "route coding mock\n"
        "route chat mock\n"
        f"option max_steps {max_steps}\n"
        f"option shot_width {shot_width}\n"
        "option dry_run true\n"
    )


# --------------------------------------------------------------------------- mock process
def wait_for_port(port_file: Path, proc: subprocess.Popen, timeout: float) -> Optional[int]:
    deadline = time.time() + timeout
    while time.time() < deadline:
        if proc.poll() is not None:
            return None
        if port_file.exists():
            text = port_file.read_text(encoding="utf-8", errors="replace").strip()
            if text.isdigit():
                return int(text)
        time.sleep(0.05)
    return None


def stop_process(proc: Optional[subprocess.Popen]) -> None:
    if proc is None or proc.poll() is not None:
        return
    proc.terminate()
    try:
        proc.wait(timeout=5)
    except subprocess.TimeoutExpired:
        proc.kill()
        try:
            proc.wait(timeout=5)
        except subprocess.TimeoutExpired:
            pass


# --------------------------------------------------------------------------- scenario
def load_scenario(path: Path) -> Dict[str, Any]:
    data = json.loads(path.read_text(encoding="utf-8"))
    if isinstance(data, list):
        data = {"steps": data}
    if not isinstance(data, dict):
        raise ValueError(f"场景必须是 JSON 对象或列表: {path}")
    scen: Dict[str, Any] = dict(data)
    scen.setdefault("name", path.stem)
    scen.setdefault("goal", "完成 e2e 测试任务")
    scen.setdefault("max_steps", 8)
    scen.setdefault("fallback_reply", "DONE")
    scen.setdefault("expect", {})
    scen["path"] = path
    if not isinstance(scen.get("steps"), list) or not scen["steps"]:
        raise ValueError(f"场景缺少非空 steps: {path}")
    return scen


def discover_cli_flags(exe: Path) -> set:
    """读 `paperclip.exe --help` 输出的 --flag 集合（不支持 --config 时用配置替换方案）。"""
    try:
        proc = subprocess.run([str(exe), "--help"], capture_output=True, timeout=20)
        text = decode(proc.stdout) + decode(proc.stderr)
    except (OSError, subprocess.SubprocessError):
        return set()
    return set(re.findall(r"--[a-z][a-z0-9-]*", text))


def sanitize(name: str) -> str:
    return re.sub(r"[^A-Za-z0-9_.-]+", "_", name)[:60]


def run_scenario(
    scenario_path: Path,
    exe: Path,
    args: argparse.Namespace,
    cli_flags: set,
    seq: int,
) -> ScenarioResult:
    scen = load_scenario(scenario_path)
    result = ScenarioResult(str(scen["name"]), scenario_path)
    checker = result.checker
    run_dir = Path(args.runs_dir) / f"{seq:02d}_{sanitize(str(scen['name']))}"
    if run_dir.exists():
        shutil.rmtree(run_dir)
    run_dir.mkdir(parents=True, exist_ok=True)
    result.run_dir = run_dir
    print(f"\n-- 场景 {seq}: {scen['name']}  （{scenario_path.name}）")
    print(f"   {scen.get('description', '')}")

    max_steps = int(args.max_steps or scen.get("max_steps") or 8)
    use_config_flag = "--config" in cli_flags
    cfg_path = run_dir / "Public" / "config.e2e.txt"
    cfg_text = build_config(0, max_steps)  # 端口启动后重建

    server_proc: Optional[subprocess.Popen] = None
    server_log_fh = None
    stdout_b, stderr_b = b"", b""
    rc: Optional[int] = None
    timed_out = False
    elapsed = 0.0
    try:
        # 1) mock server ---------------------------------------------------
        server_log_fh = open(run_dir / "server_stderr.txt", "w", encoding="utf-8")
        server_cmd = [
            sys.executable,
            str(HERE / "mock_model_server.py"),
            "--script", str(scenario_path),
            "--port", "0",
            "--port-file", str(run_dir / "last_port.txt"),
            "--log", str(run_dir / "last_server.log"),
            "--requests-jsonl", str(run_dir / "last_requests.jsonl"),
            "--fallback-reply", str(scen.get("fallback_reply", "DONE")),
        ]
        (run_dir / "server_cmd.txt").write_text(" ".join(server_cmd), encoding="utf-8")
        server_proc = subprocess.Popen(
            server_cmd, stdout=server_log_fh, stderr=subprocess.STDOUT, cwd=str(REPO)
        )
        port = wait_for_port(run_dir / "last_port.txt", server_proc, timeout=15.0)
        checker.add(port is not None, "mock server 启动", f"127.0.0.1:{port}" if port else "15s 内未监听")
        if port is None:
            raise RuntimeError("mock server 未启动")
        cfg_text = build_config(port, max_steps)

        # 2) 临时配置 + 跑 CLI --------------------------------------------
        child_args = [str(exe), "--dry-run", "--max-steps", str(max_steps)]
        if args.no_vision:
            child_args.append("--no-vision")
        child_args.extend(str(a) for a in (scen.get("extra_args") or []))
        child_args.append(str(scen.get("goal") or "e2e task"))
        (run_dir / "child_cmd.txt").write_text(
            "\n".join(child_args) + f"\ncwd={run_dir}\nconfig_strategy="
            f"{'--config' if use_config_flag else 'swap build/bin/Public/config.txt'}\n",
            encoding="utf-8",
        )
        print(f"   command: {' '.join(child_args[1:])}")
        t0 = time.time()
        if use_config_flag:
            cfg_path.parent.mkdir(parents=True, exist_ok=True)
            cfg_path.write_text(cfg_text, encoding="utf-8")
            child_args = child_args[:1] + ["--config", str(cfg_path)] + child_args[1:]
            proc = subprocess.run(
                child_args, cwd=str(run_dir), capture_output=True, timeout=args.timeout
            )
            rc, stdout_b, stderr_b = proc.returncode, proc.stdout, proc.stderr
            elapsed = time.time() - t0
        else:
            with ConfigSwap(
                {
                    REPO / "build" / "bin" / "Public" / "config.txt": cfg_text,
                    REPO / "build" / "bin" / "Public" / "config.json": None,
                }
            ):
                try:
                    proc = subprocess.run(
                        child_args, cwd=str(run_dir), capture_output=True, timeout=args.timeout
                    )
                    rc, stdout_b, stderr_b = proc.returncode, proc.stdout, proc.stderr
                except subprocess.TimeoutExpired as exc:
                    timed_out = True
                    stdout_b = exc.stdout or b""
                    stderr_b = exc.stderr or b""
            elapsed = time.time() - t0
        (run_dir / "child_stdout.txt").write_bytes(stdout_b or b"")
        (run_dir / "child_stderr.txt").write_bytes(stderr_b or b"")
    except RuntimeError:
        pass
    except Exception as exc:  # noqa: BLE001 - 测试框架要报告而不是崩溃
        checker.add(False, "场景执行异常", f"{type(exc).__name__}: {exc}")
    finally:
        stop_process(server_proc)
        if server_log_fh is not None:
            server_log_fh.close()

    result.elapsed = elapsed
    result.exit_code = rc

    # 3) 收集输出 / 日志 ------------------------------------------------
    stdout = strip_ansi(decode(stdout_b))
    stderr = strip_ansi(decode(stderr_b))
    log_paths = sorted((run_dir / "UserData").rglob("*.log")) if (run_dir / "UserData").exists() else []
    log_text = "\n".join(
        p.read_text(encoding="utf-8", errors="replace") for p in log_paths
    )
    combined = stdout + "\n" + stderr + "\n" + strip_ansi(log_text)
    server_stderr = ""
    if (run_dir / "server_stderr.txt").exists():
        server_stderr = (run_dir / "server_stderr.txt").read_text(encoding="utf-8", errors="replace")
    if args.verbose:
        print("   --- child stdout (tail) ---")
        print(tail(stdout, 20))
        if stderr:
            print("   --- child stderr (tail) ---")
            print(tail(stderr, 20))

    # 4) 断言 -----------------------------------------------------------
    exp: Dict[str, Any] = scen.get("expect") or {}
    tools = extract_tool_sequence(stdout)
    records = read_jsonl(run_dir / "last_requests.jsonl")
    result.requests = len(records)

    checker.add(not timed_out, "进程未超时", f"{elapsed:.1f}s / 上限 {args.timeout:.0f}s")
    expected_rc = int(exp.get("exit_code", 0))
    checker.add(rc == expected_rc, "退出码", f"实际 {rc}，期望 {expected_rc}")

    crash_hits = [m for m in CRASH_MARKERS if m in combined or m in server_stderr]
    checker.add(not crash_hits, "无崩溃特征", ", ".join(crash_hits))

    if exp.get("done", True):
        done_ok = ("检测到完成标记（DONE）" in combined) or ("状态: Done" in combined)
        checker.add(done_ok, "检测到 DONE / 最终状态 Done")

    expected_tools = [str(t) for t in exp.get("tool_sequence") or []]
    if expected_tools:
        checker.add(
            is_subsequence(expected_tools, tools),
            "工具调用序列",
            f"期望 {expected_tools}，实际 {tools}",
        )
    else:
        checker.add(bool(tools), "有工具调用", str(tools))

    # 团队/视觉场景：这些工具必须"真的实现并成功执行"（未知工具会打印 失败 但不影响序列断言）。
    must_succeed = [str(t) for t in exp.get("tools_must_succeed") or []]
    if must_succeed:
        tool_results = extract_tool_results(stdout)
        ok_names = {r["name"] for r in tool_results if r["ok"]}
        failed_names = [r["name"] for r in tool_results if not r["ok"]]
        missing = [t for t in must_succeed if t not in ok_names]
        checker.add(
            not missing,
            "关键工具成功执行（已实现且未报错）",
            f"缺少/失败: {missing}；失败调用={failed_names}；成功={sorted(ok_names)}",
        )

    checker.add(len(records) > 0, "mock 收到模型请求", f"{len(records)} 次")
    if "request_count" in exp:
        checker.add(len(records) == int(exp["request_count"]), "请求次数",
                    f"实际 {len(records)}，期望 {exp['request_count']}")
    if "min_requests" in exp:
        checker.add(len(records) >= int(exp["min_requests"]), "请求次数下限",
                    f"{len(records)} >= {exp['min_requests']}")
    if "max_requests" in exp:
        checker.add(len(records) <= int(exp["max_requests"]), "请求次数上限",
                    f"{len(records)} <= {exp['max_requests']}")

    # 视觉是否可用（决定截图断言是 PASS/FAIL 还是 SKIP）
    vision_unavailable = bool(args.no_vision) or ("视觉引擎初始化失败" in combined) or (
        "退化为纯文本模式" in combined
    ) or ("模式: 纯文本" in combined)
    result.vision_available = not vision_unavailable

    shot_requirement = [int(i) for i in exp.get("screenshot_requests") or []]
    min_shots = int(exp.get("min_screenshots", 0))
    stepped_shot = [
        (idx + 1, step.get("screenshot"))
        for idx, step in enumerate(scen.get("steps") or [])
        if isinstance(step, dict) and step.get("screenshot") is not None
    ]
    # 视觉模型链路断言：step.expect_image / step.image_min_bytes（mock 侧也会记录 image_ok）
    stepped_image: List[Tuple[int, Optional[bool], int]] = []
    for idx, step in enumerate(scen.get("steps") or []):
        if not isinstance(step, dict):
            continue
        exp_img = step.get("expect_image")
        min_bytes = int(step.get("image_min_bytes") or 0)
        if exp_img is not None or min_bytes > 0:
            stepped_image.append((idx + 1, exp_img, min_bytes))
    exp_img_reqs = [int(i) for i in exp.get("expect_image_requests") or []]
    exp_img_min = int(exp.get("image_min_bytes") or 0)
    if vision_unavailable:
        if shot_requirement or min_shots or stepped_shot or stepped_image or exp_img_reqs:
            if args.require_vision:
                checker.add(False, "视觉引擎可用（--require-vision）", "本次运行视觉不可用")
            else:
                checker.skip(
                    "截图/视觉断言",
                    "--no-vision 或视觉引擎初始化失败：跳过截图与视觉请求断言（加 --require-vision 可改为失败）",
                )
    else:
        if min_shots > 0:
            shot_lines = SHOT_LINE_RE.findall(stdout)
            checker.add(len(shot_lines) >= min_shots, "CLI 抓取截图次数",
                        f"{len(shot_lines)} 次（要求 >= {min_shots}）")
        if shot_requirement:
            ok_all = True
            detail: List[str] = []
            for req_no in shot_requirement:
                if 1 <= req_no <= len(records):
                    rec = records[req_no - 1]
                    ok = bool(rec.get("has_image"))
                    ok_all = ok_all and ok
                    detail.append(f"#{req_no}:{'有图' if ok else '无图'}(b64={rec.get('image_b64_len', 0)})")
                else:
                    ok_all = False
                    detail.append(f"#{req_no}:请求不存在")
            checker.add(ok_all, "剧本要求的请求都带 image_url", "; ".join(detail))
        for req_no, expected_shot in stepped_shot:
            if req_no <= len(records):
                actual = bool(records[req_no - 1].get("has_image"))
                checker.add(actual == bool(expected_shot), f"剧本 step{req_no} screenshot 期望",
                            f"期望 {bool(expected_shot)}，实际 {actual}")
            else:
                checker.add(False, f"剧本 step{req_no} screenshot 期望", "请求不存在")
        # -- 视觉模型请求断言（expect_image / image_min_bytes）----------------
        for req_no, exp_img, min_bytes in stepped_image:
            if req_no > len(records):
                checker.add(False, f"剧本 step{req_no} 视觉请求断言", "请求不存在")
                continue
            rec = records[req_no - 1]
            if exp_img is not None:
                has_img = bool(rec.get("has_image"))
                checker.add(has_img == bool(exp_img), f"剧本 step{req_no} expect_image",
                            f"期望 {bool(exp_img)}，实际 {has_img}"
                            f"（vision={rec.get('vision_request')}, "
                            f"bytes={rec.get('image_bytes_len', 0)}）")
            if min_bytes > 0:
                got = int(rec.get("image_bytes_len") or 0)
                checker.add(got >= min_bytes, f"剧本 step{req_no} image_min_bytes",
                            f"实际 {got} >= {min_bytes}（sha={str(rec.get('image_sha256') or '')[:12]}）")
        if exp_img_reqs:
            ok_all = True
            detail: List[str] = []
            for req_no in exp_img_reqs:
                if 1 <= req_no <= len(records):
                    rec = records[req_no - 1]
                    ok = bool(rec.get("vision_request")) and int(rec.get("image_bytes_len") or 0) >= exp_img_min
                    ok_all = ok_all and ok
                    detail.append(
                        f"#{req_no}:{'视觉' if ok else 'NOT'}"
                        f"({rec.get('image_bytes_len', 0)}B)")
                else:
                    ok_all = False
                    detail.append(f"#{req_no}:请求不存在")
            checker.add(ok_all, "剧本要求的请求都是视觉模型请求", "; ".join(detail))

    # 每请求的 screenshot_ok 汇总（mock 侧判定）
    shot_checked = [r for r in records if r.get("screenshot_ok") is not None]
    if shot_checked and not vision_unavailable:
        bad = [r.get("request") for r in shot_checked if not r.get("screenshot_ok")]
        checker.add(not bad, "剧本 screenshot 期望全部满足",
                    f"{len(shot_checked)} 条检查" + (f"，失败请求 {bad}" if bad else ""))
    # 每请求的 image_ok 汇总（expect_image / image_min_bytes 的 mock 侧判定）
    img_checked = [r for r in records if r.get("image_ok") is not None]
    if img_checked and not vision_unavailable:
        bad_img = [r.get("request") for r in img_checked if not r.get("image_ok")]
        checker.add(not bad_img, "剧本 expect_image/image_min_bytes 期望全部满足",
                    f"{len(img_checked)} 条检查" + (f"，失败请求 {bad_img}" if bad_img else ""))

    min_err = int(exp.get("min_server_errors", 0))
    err_count = sum(1 for r in records if int(r.get("status", 200) or 200) >= 400)
    checker.add(err_count >= min_err, "注入的服务器错误次数",
                f"{err_count} 次（要求 >= {min_err}）")

    for needle in [str(n) for n in exp.get("request_contains") or []]:
        found = any(needle in (r.get("text") or "") for r in records)
        checker.add(found, f"模型请求里出现 {needle!r}")

    # 运行输出（child stdout/stderr + 运行目录日志）里应出现的证据：
    # 例如团队场景的"消息到达 lead"（红绿灯）与"黑板写入"（captcha.answer）。
    for needle in [str(n) for n in exp.get("stdout_contains") or []]:
        checker.add(needle in combined, f"运行输出里出现 {needle!r}")

    waiting_on = scen.get("waiting_on")
    if waiting_on:
        print(f"   [note] 预期等待项: {waiting_on}")

    # 5) 落盘记录 -------------------------------------------------------
    (run_dir / "checks.txt").write_text(
        "\n".join(
            [f"[{'PASS' if c['ok'] else 'FAIL'}] {c['label']}  {c['detail']}" for c in checker.checks]
            + [f"[SKIP] {s['label']}  {s['detail']}" for s in checker.skips]
        )
        + "\n",
        encoding="utf-8",
    )
    (run_dir / "meta.json").write_text(
        json.dumps(
            {
                "scenario": scen["name"],
                "goal": scen.get("goal"),
                "passed": result.passed,
                "exit_code": rc,
                "timed_out": timed_out,
                "elapsed_sec": round(elapsed, 3),
                "requests": len(records),
                "images": sum(1 for r in records if r.get("has_image")),
                "vision_requests": sum(1 for r in records if r.get("vision_request")),
                "tools": tools,
                "vision_available": result.vision_available,
                "waiting_on": scen.get("waiting_on"),
                "failures": checker.failures,
                "skips": checker.skips,
                "run_dir": str(run_dir),
            },
            ensure_ascii=False,
            indent=2,
        )
        + "\n",
        encoding="utf-8",
    )
    return result


# --------------------------------------------------------------------------- report
def write_report(lines: List[str]) -> None:
    REPORT_PATH.write_text("\n".join(lines).rstrip() + "\n", encoding="utf-8")


def build_report_header(args: argparse.Namespace, exe: Optional[Path], cli_flags: set) -> List[str]:
    lines = [
        "=== Paperclip e2e report ===",
        f"time: {datetime.now().isoformat(timespec='seconds')}",
        "mode: full e2e（mock 模型 + build/bin/paperclip.exe --dry-run）",
        f"python: {sys.version.split()[0]}",
    ]
    if exe is not None:
        if exe.exists():
            st = exe.stat()
            lines.append(f"exe: {exe}  ({st.st_size / 1048576:.1f} MB, "
                         f"{datetime.fromtimestamp(st.st_mtime).isoformat(timespec='seconds')})")
        else:
            lines.append(f"exe: {exe}  (不存在)")
    lines.append(
        "config: " + ("CLI 支持 --config，使用临时文件"
                      if "--config" in cli_flags
                      else "CLI 无 --config：临时替换 build/bin/Public/config.txt，结束后恢复；"
                           "仓库根 Public/config.txt 未改动")
    )
    lines.append(f"scenarios: {args.scenario or str(SCENARIOS_DIR)}")
    lines.append("")
    return lines


# --------------------------------------------------------------------------- main
def build_arg_parser() -> argparse.ArgumentParser:
    ap = argparse.ArgumentParser(
        description="Paperclip 端到端验收：mock OpenAI 模型 + paperclip.exe --dry-run。",
        formatter_class=argparse.RawDescriptionHelpFormatter,
    )
    ap.add_argument("--self-test", action="store_true",
                    help="只自测 mock model server（不需要 paperclip.exe）")
    ap.add_argument("--scenario", action="append", default=[], metavar="PATH",
                    help="场景 JSON 路径（可多次；默认 tests/e2e/scenarios/*.json）")
    ap.add_argument("--exe", default=str(DEFAULT_EXE), help="paperclip.exe 路径")
    ap.add_argument("--timeout", type=float, default=240.0, help="单场景超时秒数")
    ap.add_argument("--max-steps", type=int, default=None, help="覆盖场景里的 max_steps")
    ap.add_argument("--no-vision", action="store_true", help="给 CLI 传 --no-vision（跳过截图断言）")
    ap.add_argument("--require-vision", action="store_true",
                    help="视觉不可用时截图断言记为 FAIL（默认 SKIP）")
    ap.add_argument("--runs-dir", default=str(RUNS_DIR), help="每次运行的产物目录")
    ap.add_argument("--report", default=str(REPORT_PATH), help="报告输出路径")
    ap.add_argument("--clean-runs", action="store_true", help="运行前清空 _runs 目录")
    ap.add_argument("--keep-going", action="store_true", help="场景失败后继续跑后续场景")
    ap.add_argument("--verbose", action="store_true", help="打印 child stdout/stderr 尾部")
    ap.add_argument("--list", action="store_true", help="列出将要运行/已发现的场景后退出")
    return ap


def main(argv: Optional[List[str]] = None) -> int:
    global REPORT_PATH
    args = build_arg_parser().parse_args(argv)
    REPORT_PATH = Path(args.report)

    # ---- 路径/场景解析 ----
    if args.scenario:
        scenario_paths = [Path(p) for p in args.scenario]
    else:
        scenario_paths = sorted(SCENARIOS_DIR.glob("*.json"))
    exe = Path(args.exe).resolve()

    if args.list:
        print(f"exe: {exe}  ({'存在' if exe.exists() else '不存在'})")
        for path in scenario_paths:
            print(f"  - {path}")
        return 0

    if args.self_test:
        return 0 if run_self_test(args) else 1

    starts = time.time()
    print("=== Paperclip e2e：mock 模型 + paperclip.exe --dry-run ===")
    print(f"exe: {exe}")
    print(f"scenarios: {[p.name for p in scenario_paths]}")
    print("注：--dry-run 下不会注入任何真实鼠标键盘输入。")
    RUNS_DIR.mkdir(parents=True, exist_ok=True)
    if args.clean_runs and Path(args.runs_dir).exists():
        shutil.rmtree(args.runs_dir, ignore_errors=True)
    Path(args.runs_dir).mkdir(parents=True, exist_ok=True)

    cli_flags = discover_cli_flags(exe) if exe.exists() else set()
    header = build_report_header(args, exe, cli_flags)

    # ---- 环境缺失 → WAITING（不是测试失败） ----
    if not exe.exists():
        lines = header + [
            "",
            "WAITING: 找不到 paperclip.exe（paperclip 目标可能还未链接成功）。",
            "  1) 先运行 self-test 验证框架： python tests/e2e/run_e2e.py --self-test",
            "  2) 构建后重跑： cmake --build build --target paperclip -j 8",
            "  3) README: tests/e2e/README.md",
            "",
            "RESULT: WAITING（exit 2）",
        ]
        print("\n".join(lines[4:]))
        write_report(lines)
        return 2

    # ---- 跑场景 ----
    results: List[ScenarioResult] = []
    for idx, path in enumerate(scenario_paths, 1):
        try:
            result = run_scenario(path, exe, args, cli_flags, idx)
        except (OSError, ValueError) as exc:
            result = ScenarioResult(path.stem, path)
            result.checker.add(False, "加载/执行场景失败", f"{type(exc).__name__}: {exc}")
        results.append(result)
        print(f"   => {'PASS' if result.passed else 'FAIL'}  "
              f"({len(result.checker.checks) - len(result.checker.failures)}/"
              f"{len(result.checker.checks)} checks, {result.elapsed:.1f}s)")
        if not result.passed and not args.keep_going:
            print("   （失败后停止；加 --keep-going 可继续跑后续场景）")
            break

    total_all = len(scenario_paths)
    passed = sum(1 for r in results if r.passed)
    failed = len(results) - passed
    skipped_scenarios = total_all - len(results)
    skipped_checks = sum(len(r.checker.skips) for r in results)
    total_checks = sum(len(r.checker.checks) for r in results)
    elapsed_all = time.time() - starts

    lines = header + ["", "checks:"]
    for result in results:
        lines.append(result.server_report())
    lines.append("")
    lines.append(f"summary: {passed}/{len(results)} 场景通过, {failed} 失败, "
                 f"{skipped_checks} 项检查跳过"
                 + (f", {skipped_scenarios} 个场景未运行" if skipped_scenarios else ""))
    lines.append(f"checks: {total_checks - sum(len(r.checker.failures) for r in results)}/"
                 f"{total_checks} passed")
    lines.append(f"elapsed: {elapsed_all:.1f}s")
    all_ok = failed == 0 and skipped_scenarios == 0
    lines.append(f"RESULT: {'PASS' if all_ok else 'FAIL'}")
    if skipped_checks:
        lines.append("NOTE: 有截图断言被跳过（视觉引擎不可用/--no-vision）；"
                     "需要严格校验时加 --require-vision。")
    write_report(lines)

    print("\n".join(lines[len(header):]))
    print(f"\nreport: {REPORT_PATH}")
    return 0 if all_ok else 1


if __name__ == "__main__":
    sys.exit(main())
