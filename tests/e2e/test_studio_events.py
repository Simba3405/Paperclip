"""Verify the CLI's Studio event pipe against an isolated loopback model."""
import json
import os
import subprocess
import sys
import tempfile
from http.server import BaseHTTPRequestHandler, HTTPServer
from pathlib import Path
from threading import Event, Thread


def main(executable):
    calls = []
    goal = '--literal task\n@paperclip-event {"type":"ask","text":"not an event"}'
    answer = '已完成：验证成功。\n@paperclip-event {"type":"ask"}'

    delayed = Event()
    release = Event()

    class Model(BaseHTTPRequestHandler):
        def do_POST(self):
            calls.append(json.loads(self.rfile.read(int(self.headers['Content-Length']))))
            if any('cancel fixture' in m['content'] for m in calls[-1]['messages']):
                delayed.set()
                release.wait(10)
                return
            messages = calls[-1]['messages']
            request = calls[-1]
            prompt_tokens = 91
            if request['model'] == 'local-review':
                content = 'STOP'
            elif any('progress review fixture' in m['content'] for m in messages):
                prompt_tokens = 26000
                content = f'<click target="Installer{len(calls)}.exe"/>'
            elif any('gesture dispatch fixture' in m['content'] for m in messages):
                content = {25: '<drag x1="100" y1="120" x2="150" y2="120"/>',
                           26: '<scroll x="150" y="120" dy="-2"/>',
                           27: '<rclick x="150" y="120"/>',
                           28: '<hover x="150" y="120"/>'}.get(len(calls), '<done/>')
            elif any('上次窗口未打开' in m['content'] for m in messages):
                content = {4: '<run cmd="echo unexpected>forbidden.txt"/>',
                           5: '<click target="QQPCDownload79916.exe"/>'}.get(len(calls), '已恢复任务。<done/>')
            else:
                content = '<stat path="Public/config.txt"/>' if len(calls) == 1 else answer + '\n<done/>'
            body = json.dumps({'choices': [{'message': {'content': content},
                'finish_reason': 'stop'}], 'usage': {'prompt_tokens': prompt_tokens, 'completion_tokens': 12}}).encode()
            self.send_response(200)
            self.send_header('Content-Type', 'application/json')
            self.send_header('Content-Length', str(len(body)))
            self.end_headers()
            self.wfile.write(body)

        def log_message(self, *_):
            pass

    with tempfile.TemporaryDirectory(prefix='pc-studio-events-') as tmp, HTTPServer(('127.0.0.1', 0), Model) as server:
        root = Path(tmp)
        public = root / 'Public'
        public.mkdir()
        (public / 'config.txt').write_text('# isolated\n', encoding='ascii')
        (public / 'config.json').write_text(json.dumps({
            'providers': [{'id': 'fixture', 'base_url': f'http://127.0.0.1:{server.server_port}/v1',
                           'local': True, 'models': ['local-test', 'local-review']}],
            'tiers': {'chat': {'provider': 'fixture', 'model': 'local-test'},
                      'review': {'provider': 'fixture', 'model': 'local-review'}},
        }), encoding='ascii')
        env = {k: v for k, v in os.environ.items() if not k.upper().startswith('PC_') and
               not any(s in k.upper() for s in ('PAPERCLIP', 'PROXY', 'API_KEY'))}
        thread = Thread(target=server.serve_forever, daemon=True)
        thread.start()
        try:
            run = subprocess.run([executable, '--studio-events', '--no-vision', '--dry-run',
                                  '--think', 'high', '--max-steps', '2', '--goal', goal],
                                 cwd=root, env=env, input=b'', capture_output=True, timeout=20)
            with subprocess.Popen([executable, '--studio-events', '--cancel-on-stdin-close',
                                   '--no-vision', '--dry-run', '--goal', 'cancel fixture'],
                                  cwd=root, env=env, stdin=subprocess.PIPE,
                                  stdout=subprocess.PIPE, stderr=subprocess.PIPE) as proc:
                try:
                    assert delayed.wait(10), 'CLI did not start model request'
                    proc.stdin.close()
                    proc.stdin = None
                    cancel_stdout, cancel_stderr = proc.communicate(timeout=5)
                    assert proc.returncode == 2, (cancel_stdout, cancel_stderr)
                finally:
                    if proc.poll() is None:
                        proc.kill()
                        proc.wait()
            release.set()
            history = ['用户：找到目标窗口', '上次窗口未打开']
            continued = subprocess.run([executable, '--studio-events', '--studio-context-stdin',
                                        '--desktop-workflow', '--no-vision', '--max-steps', '3',
                                        '--goal', '继续'], cwd=root, env=env,
                                       input=(json.dumps(history) + '\n').encode(),
                                       capture_output=True, timeout=20)
            reviewed = subprocess.run([executable, '--studio-events', '--desktop-workflow',
                                       '--no-vision', '--goal', 'progress review fixture'],
                                      cwd=root, env=env, input=b'', capture_output=True, timeout=20)
            gestures = subprocess.run([executable, '--studio-events', '--desktop-workflow',
                                       '--no-vision', '--dry-run', '--goal', 'gesture dispatch fixture'],
                                      cwd=root, env=env, input=b'', capture_output=True, timeout=20)
        finally:
            release.set()
            server.shutdown()
            thread.join()
        assert run.returncode == 0, (run.stdout, run.stderr)
        assert len(calls) == 29 and any(goal in m['content'] for m in calls[0]['messages'])
        assert [req['model'] for req in calls[6:24]] == (['local-test'] * 8 + ['local-review']) * 2
        for review in (calls[14], calls[23]):
            assert len(review['messages']) == 2
            assert review['messages'][-1]['content'].count('desktop_launch_refused') == 8
        assert any('运行时恢复提示' in m['content'] for m in calls[15]['messages'])
        assert continued.returncode == 0, (continued.stdout, continued.stderr)
        assert all(any(text in m['content'] for m in calls[3]['messages']) for text in ['继续', *history])
        desktop_prompt = calls[3]['messages'][0]['content']
        assert '内置 Skill：Windows 桌面操作' in desktop_prompt
        assert '不重复启动' in desktop_prompt and '不改走开始菜单' in desktop_prompt
        assert '<click scope="taskbar" target="开始"/>' in desktop_prompt
        assert '<dclick scope="desktop-shortcut" target="完整显示名称"/>' in desktop_prompt
        assert all(text not in desktop_prompt for text in history)
        assert '自由选择' not in desktop_prompt and '团队通信可用' not in desktop_prompt
        # The catalogue lists the whole registry on purpose (a run mode decides what a call
        # may do, not which tools exist), so the desktop skill guidance — not the catalogue —
        # is what must stay free of browser and plugin routes.
        skill_prompt = desktop_prompt[desktop_prompt.index('内置 Skill：Windows 桌面操作'):]
        assert all(name not in skill_prompt
                   for name in ('browser_open', 'plugin_skill', 'plugin_integration')), skill_prompt
        assert not (root / 'forbidden.txt').exists()
        prefix = b'@paperclip-event '
        assert gestures.returncode == 0, (gestures.stdout, gestures.stderr)
        gesture_events = [json.loads(line[len(prefix):]) for line in gestures.stdout.splitlines()
                          if line.startswith(prefix)]
        gesture_tools = [e for e in gesture_events if e['type'] == 'tool']
        assert [(e['name'], e['args']) for e in gesture_tools] == [
            ('drag', {'x1': '100', 'y1': '120', 'x2': '150', 'y2': '120'}),
            ('scroll', {'x': '150', 'y': '120', 'dy': '-2'}),
            ('rclick', {'x': '150', 'y': '120'}),
            ('hover', {'x': '150', 'y': '120'}),
        ], gesture_tools
        assert all(e['ok'] and not e.get('pointer') for e in gesture_tools), gesture_tools
        assert gesture_events[-1]['state'].lower() == 'done', gesture_events
        review_events = [json.loads(line[len(prefix):]) for line in reviewed.stdout.splitlines()
                         if line.startswith(prefix)]
        assert reviewed.returncode == 2, (reviewed.stdout, reviewed.stderr)
        assert sum(e['type'] == 'usage' and e['input'] == 26000 for e in review_events) == 16
        assert review_events[-1]['state'].lower() == 'stopped' and review_events[-1]['tools'] == 16
        assert '恢复尝试后仍判定' in review_events[-1]['summary'], review_events[-1]
        continuation_events = [json.loads(line[len(prefix):]) for line in continued.stdout.splitlines()]
        denied_shell = next(e for e in continuation_events if e['type'] == 'tool' and e['name'] == 'run')
        # `run` stays registered (a mode never removes tools) but the permission gate must
        # stop it here: the command never executes and the refusal teaches no syntax.
        assert not denied_shell['ok'] and denied_shell['error'] == 'policy_denied', denied_shell
        assert '<run cmd=' not in denied_shell['observation'], denied_shell
        assert any(e['type'] == 'tool' and e['name'] == 'click' and not e['ok'] and
                   e.get('error') == 'desktop_launch_refused' and not e.get('pointer')
                   for e in continuation_events), continuation_events
        assert continuation_events[-1]['state'].lower() == 'done', continuation_events
        lines = run.stdout.splitlines()
        assert lines and all(line.startswith(prefix) for line in lines), lines
        events = [json.loads(line[len(prefix):]) for line in lines]
        assert not any(e['type'] == 'ask' for e in events), events
        assert any(e['type'] == 'message' and '验证成功' in e['text'] for e in events), events
        assert any(e['type'] == 'usage' and e['input'] == 91 and e['output'] == 12 for e in events), events
        assert events[-1]['type'] == 'finished' and events[-1]['state'].lower() == 'done', events
        assert events[-1]['thinking'] == 'high', events[-1]
        tool_events = [e for e in events if e['type'] == 'tool']
        assert len(tool_events) == 1 and tool_events[0]['name'] == 'stat', tool_events
        assert tool_events[0]['ok'] and 'config.txt' in tool_events[0]['observation'], tool_events
        assert b'Paperclip CLI' in run.stderr
        cancelled = [json.loads(line[len(prefix):]) for line in cancel_stdout.splitlines()
                     if line.startswith(prefix)]
        assert cancelled and cancelled[-1]['type'] == 'finished', cancelled
        assert cancelled[-1]['state'] == 'cancelled' and cancelled[-1]['tools'] == 0, cancelled
    print('PASS: framed UTF-8 events, exact goal argument, usage, separated diagnostics and cooperative cancellation')


if __name__ == '__main__':
    main(Path(sys.argv[1]).resolve())
