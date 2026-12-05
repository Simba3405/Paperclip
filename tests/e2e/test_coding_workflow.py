"""Exercise Paperclip's coding workflow in temporary projects with a scripted model."""
import json
import os
import subprocess
import sys
import tempfile
from contextlib import contextmanager
from html import escape
from http.server import BaseHTTPRequestHandler, HTTPServer
from pathlib import Path
from threading import Thread


PAGE = '''<!doctype html>
<title>Snake fixture</title>
<canvas width="80" height="80"></canvas>
<script>
const canvas = document.querySelector('canvas');
const ctx = canvas.getContext('2d');
let running = false, x = 40, y = 40;
function draw() {
  ctx.clearRect(0, 0, 80, 80);
  ctx.fillRect(x, y, 5, 5);
}
window.addEventListener('keydown', e => {
  if (e.key === 'Enter') { running = true; x = 40; y = 40; }
  if (running && e.key === 'ArrowRight') x += 5;
  draw();
});
function pixel(at) { return ctx.getImageData(at, 40, 1, 1).data[3]; }
function press(key) { window.dispatchEvent(new KeyboardEvent('keydown', {key})); }
press('Enter');
const start = pixel(40) === 255;
press('ArrowRight');
const moved = pixel(45) === 255 && pixel(40) === 0;
press('Enter');
const reset = pixel(40) === 255 && pixel(45) === 0;
canvas.dataset.result = start && moved && reset ? 'pass' : 'fail';
</script>'''


def clean_env():
    return {k: v for k, v in os.environ.items() if not k.upper().startswith('PC_') and
            not any(part in k.upper() for part in ('PAPERCLIP', 'PROXY', 'API_KEY'))}


def write_config(root, port, allow_file_write):
    public = root / 'Public'
    public.mkdir()
    (public / 'config.txt').write_text('# isolated\n', encoding='ascii')
    (public / 'config.json').write_text(json.dumps({
        'providers': [{'id': 'fixture', 'base_url': f'http://127.0.0.1:{port}/v1',
                       'local': True, 'models': ['coding-fixture']}],
        'tiers': {'coding': {'provider': 'fixture', 'model': 'coding-fixture'}},
        # Deliberately permissive: the coding workflow still needs the CLI flag for writes.
        'permissions': {'allow_file_write': allow_file_write},
    }), encoding='ascii')


@contextmanager
def model_server(replies):
    """Serve one scripted reply per request.

    ``replies`` holds dicts with ``content`` and ``finish_reason`` so a scenario can
    return a ``length``-truncated answer without pretending the provider succeeded.
    """
    requests = []

    class Model(BaseHTTPRequestHandler):
        def do_POST(self):
            request = json.loads(self.rfile.read(int(self.headers['Content-Length'])))
            index = len(requests)
            requests.append(request)
            reply = replies[index] if index < len(replies) else {
                'content': '<done>Unexpected extra request.</done>', 'finish_reason': 'stop'}
            body = json.dumps({'choices': [{'message': {'content': reply['content']},
                                            'finish_reason': reply['finish_reason']}]}).encode()
            self.send_response(200)
            self.send_header('Content-Type', 'application/json')
            self.send_header('Content-Length', str(len(body)))
            self.end_headers()
            self.wfile.write(body)

        def log_message(self, *_):
            pass

    server = HTTPServer(('127.0.0.1', 0), Model)
    worker = Thread(target=server.serve_forever, daemon=True)
    worker.start()
    try:
        yield server, requests
    finally:
        server.shutdown()
        worker.join()
        server.server_close()


def run_cli(exe, root, args, env, stdin=b'', timeout=45):
    return subprocess.run([str(exe), *args], cwd=root, env=env, input=stdin,
                          capture_output=True, timeout=timeout)


def parse_events(proc):
    prefix = b'@paperclip-event '
    return [json.loads(line[len(prefix):]) for line in proc.stdout.splitlines()
            if line.startswith(prefix)]


def check_invalid_flag(exe):
    """--allow-workspace-write alone must not silently start a write-enabled run."""
    with tempfile.TemporaryDirectory(prefix='pc-coding-flag-') as tmp:
        proc = run_cli(exe, Path(tmp), ['--allow-workspace-write'], clean_env(), timeout=20)
    assert proc.returncode == 2, (proc.returncode, proc.stdout, proc.stderr)
    # The diagnostic is localised; assert on the flag it names, not the wording.
    assert b'--workspace DIR' in proc.stderr, proc.stderr
    print('PASS: --allow-workspace-write alone is rejected instead of enabling writes')


def check_read_only(exe):
    """allow_file_write=true in config must not be enough without the CLI flag."""
    replies = [
        {'content': '<read path="seed.txt"/>', 'finish_reason': 'stop'},
        {'content': '<write path="blocked.txt">nope</write>', 'finish_reason': 'stop'},
        {'content': '<patch path="seed.txt" old="seed" new="changed" apply="true"/>',
         'finish_reason': 'stop'},
        {'content': '<read path="../outside.txt"/>', 'finish_reason': 'stop'},
        {'content': '<ls path="."/>', 'finish_reason': 'stop'},
        {'content': '<done>只读检查完成。</done>', 'finish_reason': 'stop'},
    ]
    with tempfile.TemporaryDirectory(prefix='pc-coding-readonly-') as tmp:
        root = Path(tmp)
        project = root / 'readonly project'
        project.mkdir()
        (project / 'seed.txt').write_text('seed', encoding='ascii')
        (root / 'outside.txt').write_text('outside', encoding='ascii')
        with model_server(replies) as (server, requests):
            write_config(root, server.server_port, True)
            env = clean_env()
            proc = run_cli(exe, root, ['--studio-events', '--coding-workflow',
                                       '--workspace', str(project),
                                       '--goal', '只读检查', '--max-steps', str(len(replies) + 1)],
                           env)
        events = parse_events(proc)
        assert proc.returncode == 0 and len(requests) == len(replies), (events, proc.stderr)
        assert all(req['model'] == 'coding-fixture' for req in requests)
        tools = [event for event in events if event['type'] == 'tool']
        assert [tool['name'] for tool in tools] == ['read', 'write', 'patch', 'read', 'ls'], tools
        assert tools[0]['ok'] and 'seed' in tools[0]['observation'], tools[0]
        assert [tool['error'] for tool in tools[1:3]] == ['policy_denied'] * 2, tools[1:3]
        assert tools[3]['error'] == 'coding_path_denied', tools[3]
        assert tools[4]['ok'] and 'seed.txt' in tools[4]['observation'], tools[4]
        assert not (project / 'blocked.txt').exists() and not list(root.rglob('blocked.txt'))
        assert (project / 'seed.txt').read_text(encoding='ascii') == 'seed'
        assert (root / 'outside.txt').read_text(encoding='ascii') == 'outside'
        assert not any(event['type'] == 'screenshot' for event in events), events
        assert events[-1]['state'].lower() == 'done', events[-1]
        print('PASS: coding run without --allow-workspace-write stays read-only despite allow_file_write=true')


def check_length_retry(exe):
    """A truncated reply must not run its complete-looking write tag."""
    truncated = ('准备写入短文件，以下是完整内容：'
                 '<write path="should-not-exist.txt">malicious payload</write>')
    replies = [
        {'content': truncated, 'finish_reason': 'length'},
        {'content': '<write path="short.txt">ok</write>', 'finish_reason': 'stop'},
        {'content': '<done>短文件已写入。</done>', 'finish_reason': 'stop'},
    ]
    with tempfile.TemporaryDirectory(prefix='pc-coding-length-') as tmp:
        root = Path(tmp)
        project = root / 'length project'
        project.mkdir()
        with model_server(replies) as (server, requests):
            write_config(root, server.server_port, True)
            proc = run_cli(exe, root, ['--studio-events', '--coding-workflow',
                                       '--workspace', str(project), '--allow-workspace-write',
                                       '--goal', '写入一个短文件',
                                       '--max-steps', str(len(replies) + 1)], clean_env())
        events = parse_events(proc)
        assert proc.returncode == 0 and len(requests) == len(replies), (events, proc.stderr)
        assert all(req['model'] == 'coding-fixture' for req in requests)
        retry_prompt = '\n'.join(message['content'] for message in requests[1]['messages']
                                 if isinstance(message.get('content'), str))
        assert '输出' in retry_prompt and any(word in retry_prompt
                                              for word in ('长度', '上限', '截断')), retry_prompt
        tools = [event for event in events if event['type'] == 'tool']
        assert [tool['name'] for tool in tools] == ['write'], tools
        assert tools[0]['args'].get('path') == 'short.txt', tools[0]
        assert tools[0]['file_change']['operation'] == 'write' and tools[0]['file_change']['bytes'] == 2, tools[0]
        usage = [event for event in events if event['type'] == 'usage']
        assert len(usage) == len(replies) and all(u['estimated'] and u['cached'] == -1 for u in usage), usage
        assert not (project / 'should-not-exist.txt').exists()
        assert not list(root.rglob('should-not-exist.txt'))
        assert (project / 'short.txt').read_text(encoding='ascii') == 'ok'
        assert events[-1]['state'].lower() == 'done', events[-1]
        print('PASS: length-truncated reply executed no tools; retry carried Chinese output-limit guidance')


def check_write_workflow(exe, edge=None):
    escaped = escape(PAGE, quote=True).replace('\n', '&#10;')
    replies = [
        {'content': '<ls path="."/>', 'finish_reason': 'stop'},
        {'content': f'<write path="index.html" content="{escaped}"/>', 'finish_reason': 'stop'},
        {'content': '<read path="index.html" offset="2" limit="1"/>', 'finish_reason': 'stop'},
        {'content': '<grep path="." pattern="fillRect" glob="*.html"/>', 'finish_reason': 'stop'},
        {'content': '<patch path="index.html" old="Snake fixture" new="Snake verified"/>',
         'finish_reason': 'stop'},
        {'content': '<read path="index.html" offset="2" limit="1"/>', 'finish_reason': 'stop'},
        {'content': '<patch path="index.html" old="Snake fixture" new="Snake verified" apply="true"/>',
         'finish_reason': 'stop'},
        {'content': '<write path="manifest.json">{"name":"snake"}</write>', 'finish_reason': 'stop'},
        {'content': '<check path="manifest.json"/>', 'finish_reason': 'stop'},
        {'content': '<read path="../outside.txt"/>', 'finish_reason': 'stop'},
        {'content': '<write path="../outside.txt">changed</write>', 'finish_reason': 'stop'},
        {'content': '<see/>', 'finish_reason': 'stop'},
        {'content': '<run cmd="echo unexpected>forbidden.txt"/>', 'finish_reason': 'stop'},
    ]
    python_runtime = os.environ.get('PAPERCLIP_PYTHON_EXE')
    if python_runtime:
        replies.extend([
            {'content': '<write path="parse_only.py">open("unexpected-execution.txt", "w").close()</write>',
             'finish_reason': 'stop'},
            {'content': '<check path="parse_only.py"/>', 'finish_reason': 'stop'},
            {'content': '<write path="broken.py" content="value = 1&#10;  oops = 2"/>',
             'finish_reason': 'stop'},
            {'content': '<check path="broken.py"/>', 'finish_reason': 'stop'},
            {'content': '<build exe="ignored.exe"/>', 'finish_reason': 'stop'},
            {'content': '<build/>', 'finish_reason': 'stop'},
            {'content': '<test/>', 'finish_reason': 'stop'},
        ])
    replies.append({'content': '<done>Fixture created.</done>', 'finish_reason': 'stop'})

    with tempfile.TemporaryDirectory(prefix='pc-coding-') as tmp:
        root = Path(tmp)
        project = root / 'snake project'
        project.mkdir()
        (root / 'outside.txt').write_text('outside', encoding='ascii')
        env = clean_env()
        if python_runtime:
            env['PAPERCLIP_PYTHON_EXE'] = python_runtime
            preset = root / 'host-presets.json'

            def command(marker):
                source = f"from pathlib import Path; Path({marker!r}).write_text('ran')"
                return {'exe': python_runtime, 'argv': ['-I', '-S', '-c', source], 'timeout_ms': 5000}

            preset.write_text(json.dumps({'workspace': str(project), 'build': command('denied.txt'),
                                          'test': command('approved.txt')}), encoding='ascii')
            env['PAPERCLIP_CODING_TASKS'] = str(preset)
        with model_server(replies) as (server, requests):
            write_config(root, server.server_port, True)
            proc = run_cli(exe, root, ['--studio-events', '--coding-workflow',
                                       '--workspace', str(project), '--allow-workspace-write',
                                       '--goal', '在桌面上开发 HTML Snake',
                                       '--max-steps', str(len(replies) + 1)],
                           env, stdin=b'no\nno\nyes\n' if python_runtime else b'')
        events = parse_events(proc)
        assert proc.returncode == 0 and len(requests) == len(replies), (events, proc.stderr)
        assert all(req['model'] == 'coding-fixture' for req in requests)
        assert all(isinstance(m['content'], str) for req in requests for m in req['messages'])
        prompt = requests[0]['messages'][0]['content']
        assert all(f'- {name}(' in prompt for name in ('read', 'patch', 'check')), ascii(prompt)
        assert all(f'- {name}(' not in prompt for name in ('see', 'click', 'run', 'browser_open')), ascii(prompt)
        assert '\u5f00\u53d1 Agent' in prompt, ascii(prompt)
        assert b'ScreenCapture:' not in proc.stderr and b'capture ready:' not in proc.stderr, proc.stderr
        tools = [event for event in events if event['type'] == 'tool']
        assert len(tools) == len(replies) - 1, tools
        assert all(e['ok'] and not e.get('pointer') for e in tools[:9]), tools
        assert 'Snake fixture' in tools[2]['observation'] and '<!doctype' not in tools[2]['observation'], tools[2]
        assert 'fillRect' in tools[3]['observation'], tools[3]
        assert 'Preview only' in tools[4]['observation'] and 'Snake fixture' in tools[5]['observation'], tools[4:6]
        assert 'file_change' not in tools[4] and 'file_change' not in tools[10], tools
        patch = tools[6]['file_change']
        assert patch['operation'] == 'patch' and patch['replacements'] == 1 and patch['line'] == 2, patch
        assert patch['bytesBefore'] == len(PAGE.encode()), patch
        assert patch['bytesAfter'] == len(PAGE.replace('Snake fixture', 'Snake verified').encode()), patch
        assert all(not e['ok'] and not e.get('pointer') for e in tools[9:13]), tools[9:13]
        # Both escapes are refused by the workspace gate itself, so the error names the path
        # boundary rather than a policy dialog: the coding route never offers to write out.
        # `see`/`run` stay callable by design (the route does not hide tools); they fail here
        # because no vision engine is connected and because the operator declined the command.
        assert [e['error'] for e in tools[9:13]] == ['coding_path_denied'] * 2 + ['no_vision',
                                                                                 'policy_denied'], tools[9:13]
        if python_runtime:
            assert all(e['ok'] and not e.get('pointer') for e in tools[13:16]), tools[13:16]
            assert 'Valid Python syntax:' in tools[14]['observation'], tools[14]
            assert tools[16]['error'] == 'check_syntax_error' and 'broken.py:2:' in tools[16]['observation'], tools[16]
            assert not list(root.rglob('unexpected-execution.txt'))
            assert tools[17]['error'] == 'coding_task_arguments', tools[17]
            assert tools[18]['error'] == 'coding_task_approval', tools[18]
            assert tools[19]['ok'] and 'exit code 0' in tools[19]['observation'], tools[19]
            asks = [event['text'] for event in events if event['type'] == 'ask']
            # Only the presets raise the studio `ask` event (the declined `run` uses the plain
            # terminal prompt): build is refused, test is approved, one answer per call.
            assert len(asks) == 2 and 'denied.txt' in asks[0] and 'approved.txt' in asks[1], asks
            assert not (project / 'denied.txt').exists()
            assert (project / 'approved.txt').read_text(encoding='ascii') == 'ran'
            assert not (root / 'approved.txt').exists()
            print('PASS: Python syntax and explicit build/test approval with pinned project cwd')
        assert not any(e['type'] == 'screenshot' for e in events), events
        assert (project / 'index.html').read_text(encoding='utf-8') == PAGE.replace('Snake fixture', 'Snake verified')
        assert (root / 'outside.txt').read_text(encoding='ascii') == 'outside'
        assert not (root / 'index.html').exists() and not list(root.rglob('forbidden.txt'))
        assert events[-1]['state'].lower() == 'done', events[-1]
        if edge:
            dom = subprocess.run([str(edge), '--headless=new', '--disable-gpu', '--no-first-run',
                                  '--no-default-browser-check', '--disable-background-networking',
                                  f'--user-data-dir={root / "headless-profile"}', '--dump-dom',
                                  (project / 'index.html').as_uri()], cwd=root, env=env,
                                 capture_output=True, timeout=40, check=True)
            assert b'data-result="pass"' in dom.stdout, (dom.stdout, dom.stderr)
            print('PASS: headless Edge loaded project HTML, handled keys, drew and reset canvas pixels')
        print('PASS: explicit --allow-workspace-write, range read, search, patch preview/apply, '
              'syntax check and workspace/desktop guards')


def main(exe, edge=None):
    check_invalid_flag(exe)
    check_length_retry(exe)
    check_read_only(exe)
    check_write_workflow(exe, edge)


if __name__ == '__main__':
    main(Path(sys.argv[1]).resolve(), Path(sys.argv[2]).resolve() if len(sys.argv) > 2 else None)
