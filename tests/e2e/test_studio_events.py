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
            body = json.dumps({'choices': [{'message': {'content': answer + '\n<done/>'},
                'finish_reason': 'stop'}], 'usage': {'prompt_tokens': 91, 'completion_tokens': 12}}).encode()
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
                           'local': True, 'models': ['local-test']}],
            'tiers': {'chat': {'provider': 'fixture', 'model': 'local-test'}},
        }), encoding='ascii')
        env = {k: v for k, v in os.environ.items() if not k.upper().startswith('PC_') and
               not any(s in k.upper() for s in ('PAPERCLIP', 'PROXY', 'API_KEY'))}
        thread = Thread(target=server.serve_forever, daemon=True)
        thread.start()
        try:
            run = subprocess.run([executable, '--studio-events', '--no-vision', '--dry-run',
                                  '--max-steps', '2', '--goal', goal],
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
        finally:
            release.set()
            server.shutdown()
            thread.join()
        assert run.returncode == 0, (run.stdout, run.stderr)
        assert len(calls) == 2 and any(goal in m['content'] for m in calls[0]['messages'])
        prefix = b'@paperclip-event '
        lines = run.stdout.splitlines()
        assert lines and all(line.startswith(prefix) for line in lines), lines
        events = [json.loads(line[len(prefix):]) for line in lines]
        assert not any(e['type'] == 'ask' for e in events), events
        assert any(e['type'] == 'message' and '验证成功' in e['text'] for e in events), events
        assert any(e['type'] == 'usage' and e['input'] == 91 and e['output'] == 12 for e in events), events
        assert events[-1]['type'] == 'finished' and events[-1]['state'].lower() == 'done', events
        assert b'Paperclip CLI' in run.stderr
        cancelled = [json.loads(line[len(prefix):]) for line in cancel_stdout.splitlines()
                     if line.startswith(prefix)]
        assert cancelled and cancelled[-1]['type'] == 'finished', cancelled
        assert cancelled[-1]['state'] == 'cancelled' and cancelled[-1]['tools'] == 0, cancelled
    print('PASS: framed UTF-8 events, exact goal argument, usage, separated diagnostics and cooperative cancellation')


if __name__ == '__main__':
    main(Path(sys.argv[1]).resolve())
