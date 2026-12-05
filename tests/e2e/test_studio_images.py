"""Verify the CLI Studio image contract against an isolated loopback model."""
import json
import os
import subprocess
import sys
import tempfile
from http.server import BaseHTTPRequestHandler, HTTPServer
from pathlib import Path
from threading import Thread

# Canonical 1x1 PNG accepted by the CLI's size/IHDR validation.
PNG_B64 = ('iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAYAAAAfFcSJAAAADUlEQVR42mP8'
           'z8BQDwAEhQGAhKmMIQAAAABJRU5ErkJggg==')


def image_parts(request):
    """Return (role, url) for every image part in a chat request."""
    found = []
    for message in request['messages']:
        content = message.get('content')
        if not isinstance(content, list):
            continue
        for part in content:
            if part.get('type') == 'image_url':
                found.append((message['role'], part['image_url']['url']))
    return found


def main(executable):
    calls = []

    class Model(BaseHTTPRequestHandler):
        def do_POST(self):
            raw = self.rfile.read(int(self.headers['Content-Length']))
            calls.append((self.path, json.loads(raw)))
            content = '<stat path="Public/config.txt"/>' if len(calls) == 1 else '<done/>'
            body = json.dumps({'choices': [{'message': {'content': content},
                'finish_reason': 'stop'}], 'usage': {'prompt_tokens': 64,
                'completion_tokens': 8}}).encode()
            self.send_response(200)
            self.send_header('Content-Type', 'application/json')
            self.send_header('Content-Length', str(len(body)))
            self.end_headers()
            self.wfile.write(body)

        def log_message(self, *_):
            pass

    with tempfile.TemporaryDirectory(prefix='pc-studio-images-') as tmp, \
            HTTPServer(('127.0.0.1', 0), Model) as server:
        root = Path(tmp)
        public = root / 'Public'
        public.mkdir()
        (public / 'config.txt').write_text('# isolated\n', encoding='ascii')
        base_url = f'http://127.0.0.1:{server.server_port}/v1'
        (public / 'config.json').write_text(json.dumps({
            'providers': [
                {'id': 'fixture', 'base_url': base_url, 'local': True,
                 'kind': 'both', 'models': ['model']},
                {'id': 'plain', 'base_url': base_url, 'local': True,
                 'kind': 'language', 'models': ['model']},
            ],
            'tiers': {'chat': {'provider': 'fixture', 'model': 'model'}},
        }), encoding='ascii')
        env = {k: v for k, v in os.environ.items() if not k.upper().startswith('PC_') and
               not any(s in k.upper() for s in ('PAPERCLIP', 'PROXY', 'API_KEY'))}
        thread = Thread(target=server.serve_forever, daemon=True)
        thread.start()
        try:
            def run(*args, context):
                return subprocess.run([executable, *args], cwd=root, env=env,
                                      input=context, capture_output=True, timeout=20)

            image = json.dumps({'history': ['describe the fixture image'],
                                'images': [PNG_B64]}).encode() + b'\n'

            # Invalid base64 is rejected while parsing stdin, before any model request.
            bad = run('--studio-context-stdin', '--model', 'fixture/model',
                      '--no-vision', '--dry-run', '--max-steps', '2',
                      '--goal', 'describe fixture image',
                      context=json.dumps({'history': ['describe the fixture image'],
                                          'images': ['not-base64!!!']}).encode() + b'\n')
            assert bad.returncode == 1, bad.stderr
            assert '图片 base64 无效' in bad.stderr.decode('utf-8', 'replace')
            assert calls == [], calls

            # A text-only provider is not a valid image route.
            nonvision = run('--studio-context-stdin', '--model', 'plain/model',
                            '--no-vision', '--dry-run', '--max-steps', '2',
                            '--goal', 'describe fixture image', context=image)
            assert nonvision.returncode == 1, nonvision.stderr
            assert '不支持图片' in nonvision.stderr.decode('utf-8', 'replace')
            assert calls == [], calls

            # Images always require an explicit vision-capable route.
            missing = run('--studio-context-stdin', '--no-vision', '--dry-run',
                          '--max-steps', '2', '--goal', 'describe fixture image',
                          context=image)
            assert missing.returncode == 1, missing.stderr
            assert '需要显式 --model' in missing.stderr.decode('utf-8', 'replace')
            assert calls == [], calls

            result = run('--studio-context-stdin', '--model', 'fixture/model',
                         '--no-vision', '--dry-run', '--max-steps', '2',
                         '--goal', 'describe fixture image', context=image)
            assert result.returncode == 0, (result.stdout, result.stderr)
            assert 'Studio 图片: 1 张' in result.stdout.decode('utf-8', 'replace')
            assert len(calls) == 2, calls

            first_path, first = calls[0]
            second_path, second = calls[1]
            assert first_path == second_path == '/v1/chat/completions'
            assert first['model'] == second['model'] == 'model'

            first_images = image_parts(first)
            assert first_images == [('user', 'data:image/png;base64,' + PNG_B64)], first_images
            # The image was attached once, to the first planner request only.
            assert image_parts(second) == []
            assert PNG_B64 not in json.dumps(second)
        finally:
            server.shutdown()
            thread.join()
    print('PASS: base64 PNG attached only to the first request; invalid base64, '
          'nonvision and routed-without-model rejected before HTTP')


if __name__ == '__main__':
    main(Path(sys.argv[1]).resolve())
