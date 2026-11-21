# -*- coding: utf-8 -*-
"""
Paperclip 自动化测试脚本
用法:
  python tests/test_all.py                # 全部测试（编译 + 自测 + mock 端到端）
  python tests/test_all.py --no-e2e       # 跳过 mock 端到端
每一步打印 PASS/FAIL，结束生成 tests/report.txt，可直接发回给我检查。
"""
import os, sys, subprocess, json, threading, time, argparse, shutil
from http.server import BaseHTTPRequestHandler, HTTPServer

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
REPORT = []
def step(ok, name, detail=""):
    tag = "PASS" if ok else "FAIL"
    line = f"[{tag}] {name}" + (f"  -- {detail}" if detail and not ok else "")
    print(line); REPORT.append(line)
    return ok

def run(cmd, cwd=ROOT, timeout=600):
    env = os.environ.copy()
    env["PATH"] = os.path.join(ROOT, "src") + os.pathsep + env.get("PATH", "")
    p = subprocess.run(cmd, cwd=cwd, shell=isinstance(cmd, str),
                       capture_output=True, text=True, timeout=timeout,
                       encoding="utf-8", errors="replace", env=env)
    return p.returncode, p.stdout, p.stderr

# ---------------- 1. 编译 ----------------
def test_build():
    exe = os.path.join(ROOT, "paperclip.exe" if os.name == "nt" else "paperclip")
    flags = "-O2 -std=c++17 -Wall"
    srcs = "main.cpp src/platform_win.cpp src/tags_builtin.cpp"
    libs = "-lcurl -lgdi32 -lshell32" if os.name == "nt" else "-lcurl"
    rc, out, err = run(f"g++ {flags} {srcs} -o {exe} -Lsrc {libs}")
    step(rc == 0 and os.path.exists(exe), "编译 paperclip", err[-2000:])
    return exe if rc == 0 else None

# ---------------- 2. 内置自测 ----------------
def test_selftest(exe):
    rc, out, err = run(f'"{exe}" --selftest', timeout=120)
    print(out)
    for line in out.splitlines():
        REPORT.append("  " + line)
    step(rc == 0 and "SelfTest PASSED" in out, "内置自测 (base64/json/png/tags/config)", err[-1000:])

# ---------------- 3. Mock API 端到端 ----------------
class MockHandler(BaseHTTPRequestHandler):
    """模拟多模态 API：根据请求脚本依次返回标签，最后 DONE。"""
    script = []
    idx = 0
    lock = threading.Lock()

    def log_message(self, *a): pass

    def do_POST(self):
        n = int(self.headers.get("Content-Length", 0))
        body = json.loads(self.rfile.read(n) or b"{}")
        # 检查是否带图
        has_image = False
        for m in body.get("messages", []):
            c = m.get("content")
            if isinstance(c, list):
                has_image |= any(p.get("type") == "image_url" for p in c)
        with MockHandler.lock:
            reply = MockHandler.script[min(MockHandler.idx, len(MockHandler.script)-1)]
            MockHandler.idx += 1
        resp = {"choices": [{"message": {"role": "assistant", "content": reply}}]}
        data = json.dumps(resp).encode()
        self.send_response(200)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(data)))
        self.end_headers()
        self.wfile.write(data)
        MockHandler.last_had_image = has_image
        MockHandler.any_had_image |= has_image

MockHandler.last_had_image = False
MockHandler.any_had_image = False

def test_e2e_mock(exe):
    # 脚本化模型行为: 看 -> 思考 -> 跑命令 -> 再看 -> 完成
    MockHandler.script = [
        "<see/>",
        "<think>看到桌面了</think><run cmd=\"echo e2e_marker_42\"/>",
        "<see/>",
        "任务完成 DONE",
    ]
    MockHandler.idx = 0
    MockHandler.last_had_image = False
    MockHandler.any_had_image = False
    server = HTTPServer(("127.0.0.1", 18923), MockHandler)
    threading.Thread(target=server.serve_forever, daemon=True).start()
    time.sleep(0.3)

    os.makedirs(os.path.join(ROOT, "Public"), exist_ok=True)
    cfg_backup = None
    cfg_path = os.path.join(ROOT, "Public", "config.txt")
    if os.path.exists(cfg_path):
        cfg_backup = open(cfg_path, encoding="utf-8").read()
    with open(cfg_path, "w", encoding="utf-8") as f:
        f.write(f"vision mock http://127.0.0.1:18923/v1 sk-mock mock-vision\n"
                f"route vision mock\noption max_steps 10\noption shot_width 640\n")
    try:
        rc, out, err = run([exe, "--dry-run", "测试任务"], timeout=120)
        print(out)
        for line in out.splitlines():
            REPORT.append("  " + line)
        step(rc == 0, "mock 端到端: 退出码=0 (DONE)", f"rc={rc} err={err[-500:]}")
        step("e2e_marker_42" in out, "mock 端到端: <run> 被执行并回传")
        step(MockHandler.any_had_image,
             "mock 端到端: <see> 触发截图上传")
        log = os.path.join(ROOT, "UserData", "main.log")
        step(os.path.exists(log) and "DONE" in open(log, encoding="utf-8", errors="replace").read(),
             "mock 端到端: 日志记录完整")
    finally:
        server.shutdown()
        if cfg_backup is not None:
            with open(cfg_path, "w", encoding="utf-8") as f: f.write(cfg_backup)
        elif os.path.exists(cfg_path):
            os.remove(cfg_path)

# ---------------- main ----------------
def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--no-e2e", action="store_true")
    a = ap.parse_args()

    print("=" * 50)
    print("Paperclip 自动化测试")
    print("=" * 50)

    exe = test_build()
    if exe:
        test_selftest(exe)
        if not a.no_e2e:
            test_e2e_mock(exe)

    fails = sum(1 for l in REPORT if l.startswith("[FAIL]"))
    summary = f"\n===== 汇总: {'全部通过' if fails == 0 else str(fails) + ' 项失败'} ====="
    print(summary); REPORT.append(summary)
    with open(os.path.join(ROOT, "tests", "report.txt"), "w", encoding="utf-8") as f:
        f.write("\n".join(REPORT))
    sys.exit(0 if fails == 0 else 1)

if __name__ == "__main__":
    main()
