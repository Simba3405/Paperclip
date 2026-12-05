"""Exercise Studio's Send button and the real CLI with an isolated loopback model."""
from contextlib import nullcontext
import json
import os
import shutil
import subprocess
import sys
import tempfile
from http.server import BaseHTTPRequestHandler, HTTPServer
from pathlib import Path
from threading import Thread


def main(dist, *, disposable=False):
    calls = []

    class Model(BaseHTTPRequestHandler):
        def log_message(self, *_):
            pass

        def do_POST(self):
            payload = json.loads(self.rfile.read(int(self.headers['Content-Length'])))
            calls.append((self.path, payload))
            content = ('<click target="QQPCDownload79916.exe"/>' if len(calls) == 1
                       else 'fixture finished\n<done/>')
            data = json.dumps({'choices': [{'message': {'content': content}, 'finish_reason': 'stop'}],
                               'usage': {'prompt_tokens': 91, 'completion_tokens': 12,
                                         **({'prompt_tokens_details': {'cached_tokens': 17}}
                                            if len(calls) == 1 else {})}}).encode()
            self.send_response(200)
            self.send_header('Content-Type', 'application/json')
            self.send_header('Content-Length', str(len(data)))
            self.end_headers()
            self.wfile.write(data)

    # The child CLI can still be tearing down when the studio exits, which briefly keeps a lock
    # on the copied executables; a cleanup hiccup must not fail an otherwise passing fixture.
    workspace = (nullcontext() if disposable
                 else tempfile.TemporaryDirectory(prefix='pc-studio-pipe-', ignore_cleanup_errors=True))
    with workspace as temp, HTTPServer(('127.0.0.1', 0), Model) as server:
        root = dist if disposable else Path(temp) / 'app'
        if not disposable:
            shutil.copytree(dist, root, ignore=shutil.ignore_patterns('UserData', 'config.json'))
        elif (root / 'Public' / 'config.json').exists() or (root / 'UserData' / 'sessions').exists():
            raise ValueError('--disposable requires a fresh, disposable package extraction')
        public = root / 'Public'
        (public / 'config.txt').write_text('# isolated fixture\n', encoding='ascii')
        (public / 'config.json').write_text(json.dumps({
            'providers': [{'id': 'fixture', 'base_url': f'http://127.0.0.1:{server.server_port}/v1',
                           'local': True, 'models': ['local-test']}],
            'tiers': {'chat': {'provider': 'fixture', 'model': 'local-test'}},
        }), encoding='ascii')
        env = {k: v for k, v in os.environ.items() if not k.upper().startswith('PC_') and
               not any(s in k.upper() for s in ('PAPERCLIP', 'PROXY', 'API_KEY'))}
        thread = Thread(target=server.serve_forever, daemon=True)
        thread.start()
        try:
            # The full workbench smoke runs first (it is part of --smoke) and takes about a
            # minute of software rendering here, so the budget covers the suite, not just the pipe.
            result = subprocess.run([str(root / 'paperclip_qt_studio.exe'), '--smoke', '--smoke-agent-pipe'],
                                    cwd=root, env=env, capture_output=True, timeout=180)
            assert result.returncode == 0, (result.returncode, result.stdout, result.stderr)
        finally:
            server.shutdown()
            thread.join()
    assert len(calls) == 2 and all(path == '/v1/chat/completions' for path, _ in calls), calls
    prompt = '\n'.join(message['content'] for message in calls[0][1]['messages'])
    assert 'desktop pipe fixture' in prompt
    # A run mode narrows what a call may do; it does not remove tools, so the catalogue above
    # still lists them. What must not leak into the desktop Skill section is the browser/plugin
    # tooling: desktop mode points at the Windows skill instead.
    skill = prompt[prompt.index('内置 Skill：Windows 桌面操作'):]
    assert all(name not in skill for name in ('browser_open', 'plugin_skill', 'plugin_integration')), skill
    print('PASS: Qt Send -> CLI desktop policy -> rejected installer -> collapsed chat group')


if __name__ == '__main__':
    import argparse

    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('package', type=Path)
    parser.add_argument('--disposable', action='store_true')
    args = parser.parse_args()
    main(args.package.resolve(), disposable=args.disposable)
