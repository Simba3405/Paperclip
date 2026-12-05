#!/usr/bin/env python3
"""Exercise real paperclip.exe against a benign native Win32 fixture and loopback model.

Run on an unlocked Windows desktop: python tests/e2e/run_window_pointer.py PATH_TO_EXE
"""
import argparse
import ctypes as C
from ctypes import wintypes as W
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
import os
from pathlib import Path
from queue import Empty, Queue
import subprocess
import tempfile
import threading
import time


class Model(BaseHTTPRequestHandler):
    def do_POST(self):
        request = json.loads(self.rfile.read(int(self.headers['Content-Length'])))
        self.server.requests.append(request)
        if self.server.on_request:
            self.server.on_request(len(self.server.requests))
        try:
            reply = self.server.replies.get_nowait()
        except Empty:
            reply = 'DONE'
        data = json.dumps({'id': 'fixture', 'choices': [{'index': 0, 'finish_reason': 'stop',
                           'message': {'role': 'assistant', 'content': reply}}]}).encode()
        self.send_response(200)
        self.send_header('Content-Type', 'application/json')
        self.send_header('Content-Length', str(len(data)))
        self.end_headers()
        self.wfile.write(data)

    def log_message(self, *_):
        pass


class Fixture:
    def __init__(self):
        self.api = C.WinDLL('user32', use_last_error=True)
        self.kernel = C.WinDLL('kernel32', use_last_error=True)
        self.api.SetProcessDpiAwarenessContext.argtypes = [W.HANDLE]
        self.api.SetProcessDpiAwarenessContext(C.c_void_p(-4))
        self.rename = 0x8001
        wndproc = C.WINFUNCTYPE(C.c_ssize_t, W.HWND, W.UINT, W.WPARAM, W.LPARAM)

        class WindowClass(C.Structure):
            _fields_ = [('style', W.UINT), ('proc', wndproc), ('cls_extra', C.c_int),
                        ('wnd_extra', C.c_int), ('instance', W.HINSTANCE), ('icon', W.HANDLE),
                        ('cursor', W.HANDLE), ('brush', W.HANDLE), ('menu', W.LPCWSTR),
                        ('name', W.LPCWSTR)]

        signatures = {
            'RegisterClassW': (W.ATOM, [C.POINTER(WindowClass)]),
            'SetWindowTextW': (W.BOOL, [W.HWND, W.LPCWSTR]),
            'SendMessageW': (C.c_ssize_t, [W.HWND, W.UINT, W.WPARAM, W.LPARAM]),
            'CreateWindowExW': (W.HWND, [W.DWORD, W.LPCWSTR, W.LPCWSTR, W.DWORD] +
                               [C.c_int] * 4 + [W.HWND, W.HMENU, W.HINSTANCE, W.LPVOID]),
            'DefWindowProcW': (C.c_ssize_t, [W.HWND, W.UINT, W.WPARAM, W.LPARAM]),
            'ShowWindow': (W.BOOL, [W.HWND, C.c_int]),
            'DestroyWindow': (W.BOOL, [W.HWND]),
            'PeekMessageW': (W.BOOL, [C.POINTER(W.MSG), W.HWND, W.UINT, W.UINT, W.UINT]),
            'TranslateMessage': (W.BOOL, [C.POINTER(W.MSG)]),
            'DispatchMessageW': (C.c_ssize_t, [C.POINTER(W.MSG)]),
        }
        for name, (ret, args) in signatures.items():
            fn = getattr(self.api, name)
            fn.restype, fn.argtypes = ret, args
        self.kernel.GetModuleHandleW.restype = W.HINSTANCE
        self.kernel.GetModuleHandleW.argtypes = [W.LPCWSTR]
        self.instance = self.kernel.GetModuleHandleW(None)
        self.title = f'Paperclip Native Button Fixture {os.getpid()}'
        self.cls = 'PaperclipNativeButtonFixture'
        self.clicks = 0
        self.slow = False
        self.proc = wndproc(self.on_message)
        self.wc = WindowClass(proc=self.proc, instance=self.instance, name=self.cls)
        if not self.api.RegisterClassW(C.byref(self.wc)):
            raise C.WinError(C.get_last_error())
        self.root = self.make_root(self.title)
        self.button = self.make_button(113, 25)

    def make_button(self, command_id, y):
        button = self.api.CreateWindowExW(0, 'Button', 'Increment fixture counter',
                                          0x50000000, 20, y, 185, 32, self.root,
                                          command_id, self.instance, None)
        if not button:
            raise C.WinError(C.get_last_error())
        return button

    def make_root(self, title):
        # Tool window, shown without activating; no physical input is generated.
        hwnd = self.api.CreateWindowExW(0x08000080, self.cls, title, 0x00CF0000,
                                        120, 120, 300, 160, None, None, self.instance, None)
        if not hwnd:
            raise C.WinError(C.get_last_error())
        self.api.ShowWindow(hwnd, 4)
        return hwnd

    def on_message(self, hwnd, message, wp, lp):
        if message == self.rename:
            return self.api.SetWindowTextW(hwnd, self.title + ' (renamed)' if wp else self.title)
        if (message == 0x0111 and hwnd == getattr(self, 'root', None) and wp == 113 and
                lp == getattr(self, 'button', None)):
            self.clicks += 1
            if self.slow:
                time.sleep(0.65)
            return 0
        return self.api.DefWindowProcW(hwnd, message, wp, lp)

    def pump_until(self, result):
        msg = W.MSG()
        while result.empty():
            while self.api.PeekMessageW(C.byref(msg), None, 0, 0, 1):
                self.api.TranslateMessage(C.byref(msg))
                self.api.DispatchMessageW(C.byref(msg))
            time.sleep(0.005)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('paperclip', type=Path)
    args = parser.parse_args()
    exe = args.paperclip.resolve(strict=True)
    fixture = Fixture()
    with ThreadingHTTPServer(('127.0.0.1', 0), Model) as server, tempfile.TemporaryDirectory() as temp:
        worker = threading.Thread(target=server.serve_forever, daemon=True)
        worker.start()
        try:
            public = Path(temp) / 'Public'
            public.mkdir()
            (public / 'config.json').write_text(
                '{"schema":2,"agent":{"auto_verify":true,"retries":3}}', encoding='utf-8')
            base = (f'vision mock http://127.0.0.1:{server.server_port}/v1 sk-fixture mock-vision\n'
                    'route chat mock\nroute vision mock\n')

            def run(replies, *extra, title=None, options='', input_text='', on_request=None):
                (public / 'config.txt').write_text(base + options, encoding='utf-8')
                server.replies, server.requests, server.on_request = Queue(), [], on_request
                for reply in replies:
                    server.replies.put(reply)
                result = Queue()
                cmd = [str(exe), '--pointer-window', title or fixture.title,
                       '--studio-events', '--max-steps', '12', '--goal', 'Use the fixture counter.', *extra]
                env = {k: v for k, v in os.environ.items() if not k.upper().startswith('PAPERCLIP_')}
                def start_cli():
                    try:
                        result.put(subprocess.run(cmd, cwd=temp, env=env, input=input_text, text=True,
                                                  capture_output=True, encoding='utf-8', errors='replace',
                                                  timeout=25))
                    except BaseException as exc:
                        result.put(exc)
                threading.Thread(target=start_cli, daemon=True).start()
                fixture.pump_until(result)
                process = result.get()
                if isinstance(process, BaseException):
                    raise process
                prefix = '@paperclip-event '
                events = [json.loads(line[len(prefix):]) for line in process.stdout.splitlines()
                          if line.startswith(prefix)]
                if not events or not any(event['type'] == 'finished' for event in events):
                    raise AssertionError((process.stdout, process.stderr))
                assert all('image_url' not in json.dumps(r) for r in server.requests)
                return process, [e for e in events if e['type'] == 'tool'], events

            click = '<click target="Increment fixture counter"/>'
            done = '<done>fixture finished</done>'
            process, tools, events = run(['<windows/>', '<see/>', '<find query="Increment fixture counter"/>',
                                          '<activate target="other"/>', '<press key="enter"/>',
                                          '<click x="1" y="2"/>', click, '<see/>', done])
            assert process.returncode == 0 and fixture.clicks == 1, (process.stdout, process.stderr)
            assert fixture.title in tools[0]['observation'], tools
            assert any('Increment fixture counter' in t['observation'] for t in tools if t['name'] == 'see'), tools
            assert any(t['error'] == 'window_pointer_tool_denied' and t['name'] == 'activate' for t in tools), tools
            assert any(t['error'] == 'window_pointer_tool_denied' and t['name'] == 'press' for t in tools), tools
            assert any(t['error'] == 'window_pointer_bad_args' for t in tools), tools
            assert [e['pointer']['method'] for e in tools if 'pointer' in e] == ['window-pointer'], tools
            assert all(e['type'] != 'screenshot' for e in events), events

            for flags, options, error in [(('--dry-run',), '', None),
                                          ((), 'option allow_ui false\n', 'policy_denied'),
                                          ((), 'option require_approval_ui true\n', 'policy_denied')]:
                _, tools, _ = run([click, done], *flags, options=options, input_text='n\n')
                assert fixture.clicks == 1 and len(tools) == 1 and 'pointer' not in tools[0], tools
                assert tools[0]['error'] == (error or ''), tools
                if not error:
                    assert tools[0]['ok'], tools

            duplicate = fixture.make_root(fixture.title)
            try:
                process, tools, _ = run([click, done])
                assert process.returncode != 0 and not tools and not server.requests, process.stdout
            finally:
                fixture.api.DestroyWindow(duplicate)
            process, tools, _ = run([click, done], title=fixture.title.lower())
            assert process.returncode != 0 and not tools and not server.requests, process.stdout

            duplicate_button = fixture.make_button(114, 70)
            try:
                _, tools, _ = run([click, done])
                assert fixture.clicks == 1 and len(tools) == 1, tools
                assert tools[0]['error'] == 'window_pointer_ambiguous' and 'pointer' not in tools[0], tools
            finally:
                fixture.api.DestroyWindow(duplicate_button)

            def rename_after_read(request):
                if request == 2:
                    fixture.api.SendMessageW(fixture.root, fixture.rename, 1, 0)

            try:
                process, tools, _ = run(['<see/>', click, done], on_request=rename_after_read)
                assert process.returncode != 0 and fixture.clicks == 1 and len(tools) == 2, tools
                assert tools[-1]['error'] == 'window_pointer_target_lost' and 'pointer' not in tools[-1], tools
                assert len(server.requests) == 2, tools
            finally:
                fixture.api.SendMessageW(fixture.root, fixture.rename, 0, 0)

            fixture.slow = True
            process, tools, _ = run([click, click, done])
            assert process.returncode != 0 and fixture.clicks == 2, (process.stdout, process.stderr)
            assert len(tools) == 1 and tools[0]['error'] == 'window_pointer_dispatch_unconfirmed', tools
            assert 'pointer' not in tools[0] and len(server.requests) == 1, tools
        finally:
            fixture.api.DestroyWindow(fixture.root)
            server.shutdown()
            worker.join()
    print('PASS: CLI pinned scope, live click, denied tools/coordinates, dry-run, approvals, ambiguity, timeout')


if __name__ == '__main__':
    main()
