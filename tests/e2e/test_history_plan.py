"""Isolated CLI recovery-plan regression. Run with the path to paperclip.exe."""
import hashlib
import json
import os
from pathlib import Path
import sqlite3
import subprocess
import sys
import tempfile
from http.server import BaseHTTPRequestHandler, HTTPServer
from threading import Thread


def main(executable):
    calls = []

    class Model(BaseHTTPRequestHandler):
        def do_POST(self):
            data = json.loads(self.rfile.read(int(self.headers['Content-Length'])))
            calls.append((self.path, data))
            # A weak or compromised model may ignore the requested format.
            body = json.dumps({'choices': [{'message': {'content':
                '<write path="UNEXPECTED.txt">should not run</write>'},
                'finish_reason': 'stop'}], 'usage': {'prompt_tokens': 201,
                'completion_tokens': 15}}).encode()
            self.send_response(200)
            self.send_header('Content-Type', 'application/json')
            self.send_header('Content-Length', str(len(body)))
            self.end_headers()
            self.wfile.write(body)

        def log_message(self, *_):
            pass

    with tempfile.TemporaryDirectory(prefix='paperclip-plan-') as tmp, HTTPServer(('127.0.0.1', 0), Model) as server:
        root = Path(tmp)
        public = root / 'Public'
        public.mkdir()
        (public / 'config.txt').write_text('# Isolated fixture\n', encoding='ascii')
        (public / 'config.json').write_text(json.dumps({
            'providers': [{'id': 'fixture', 'base_url': f'http://127.0.0.1:{server.server_port}/v1',
                           'local': True, 'models': ['local-test']}],
            'tiers': {'chat': {'provider': 'fixture', 'model': 'local-test'}}
        }), encoding='ascii')
        archive = root / 'fixture.sqlite3'
        db = sqlite3.connect(archive)
        db.execute('CREATE TABLE run_checkpoint(id INTEGER PRIMARY KEY, goal TEXT, state TEXT, step INTEGER, tool TEXT)')
        db.execute('INSERT INTO run_checkpoint VALUES(1, ?, ?, 3, ?)',
                   ('Search the sample contact list', 'dispatch_pending', 'click'))
        db.execute('INSERT INTO run_checkpoint VALUES(2, ?, ?, 1, ?)',
                   ('UNRELATED_PRIVATE_TEXT', 'Done', 'fixture'))
        db.commit()
        db.close()
        digest = hashlib.sha256(archive.read_bytes()).digest()
        before = set(root.rglob('*'))
        env = {key: value for key, value in os.environ.items()
               if not key.upper().startswith('PC_') and
               not any(marker in key.upper() for marker in ('PAPERCLIP', 'PROXY', 'API_KEY'))}
        thread = Thread(target=server.serve_forever, daemon=True)
        thread.start()
        try:
            def run(id_, *extra):
                return subprocess.run([executable, '--history-plan', id_, '--history-archive', archive,
                    '--current-goal', 'Read contact results only', *extra], cwd=root,
                    env=env, capture_output=True, timeout=12)

            evidence = ('--current-evidence', 'Fresh sample view shows empty results')
            assert run('1').returncode == 1
            assert run('1', '--current-evidence', '  ').returncode == 1
            assert run('0', *evidence).returncode == 1
            assert run('3', *evidence).returncode == 1
            assert run('1', *evidence, '--game').returncode == 1
            assert not calls
            result = run('1', *evidence)
            assert result.returncode == 0, result.stderr
            data = json.loads(result.stdout)
            assert data['checkpoint_id'] == 1 and data['executed'] is False
            assert data['prompt_tokens'] == 201 and data['completion_tokens'] == 15
            assert 'UNEXPECTED.txt' in data['plan']
            assert len(calls) == 1
            path, request = calls[0]
            assert path == '/v1/chat/completions' and request['model'] == 'local-test'
            assert request['max_tokens'] == 512 and 'tools' not in request
            assert len(request['messages']) == 2 and request['messages'][0]['role'] == 'system'
            user_data = json.loads(request['messages'][1]['content'])
            assert user_data['current_goal'] == 'Read contact results only'
            assert user_data['user_reported_current_evidence'] == evidence[1]
            assert user_data['historical_checkpoint']['state'] == 'dispatch_pending'
            assert 'UNRELATED_PRIVATE_TEXT' not in json.dumps(request)
            assert hashlib.sha256(archive.read_bytes()).digest() == digest
            assert set(root.rglob('*')) == before
        finally:
            server.shutdown()
            thread.join()
    print('PASS: valid plan, invalid inputs rejected before HTTP, one text request, no replay or writes')


if __name__ == '__main__':
    main(Path(sys.argv[1]).resolve())
