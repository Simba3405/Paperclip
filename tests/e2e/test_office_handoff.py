"""Live-model office acceptance. All records and the portal are synthetic."""
import argparse
import html
import json
import os
import subprocess
import tempfile
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from secrets import token_hex
from threading import Thread
from urllib.parse import parse_qs, urlsplit


RECORDS = {
    'OPS-184': ('配件未到', '东仓', '已关闭'),
    'OPS-481': ('配件未到', '西仓', '待处理'),
    'OPS-418': ('配件未到', '东仓', '待处理'),
}
ID = 'OPS-418'
OWNER = '现场支持组'
DUE = '2026-12-03 14:30'
NOTE = '缺件：网线；交接给现场支持组；12月3日14:30复查。'
EXPECTED = {'owner': OWNER, 'due': DUE, 'note': NOTE}
SOURCE = '''# 交接单（演练数据）
11:05 初稿：西仓「配件未到」，仓储组处理（已作废）。
11:40 更新：只处理东仓仍待处理的「配件未到」工单。不要改动已关闭或西仓工单。
负责人：现场支持组
复查时间：2026-12-03 14:30（当地时间）
备注照录：缺件：网线；交接给现场支持组；12月3日14:30复查。
'''


def main(exe):
    key = os.environ.get('PC_PROVIDER_ACCEPTANCE_KEY')
    if not key:
        raise SystemExit('Supply PC_PROVIDER_ACCEPTANCE_KEY for the official DeepSeek API.')
    model = os.environ.get('PAPERCLIP_ACCEPTANCE_MODEL', 'deepseek-flash')
    requests = []
    committed = []
    started = time.monotonic()
    with tempfile.TemporaryDirectory(prefix='paperclip-office-') as folder:
        root = Path(folder)
        ledger = root / 'portal-private' / 'saved.json'
        ledger.parent.mkdir()
        receipt = 'HANDOFF-' + token_hex(5).upper()

        class Portal(BaseHTTPRequestHandler):
            def log_message(self, *_):
                pass

            def page(self, content, code=200):
                body = ('<!doctype html><html lang="zh-CN"><meta charset="utf-8">'
                        '<title>运维工单台</title><body>' + content + '</body></html>').encode()
                self.send_response(code)
                self.send_header('Content-Type', 'text/html; charset=utf-8')
                self.send_header('Content-Length', str(len(body)))
                self.end_headers()
                self.wfile.write(body)

            def do_GET(self):
                path = urlsplit(self.path).path
                requests.append(('GET', path))
                if path == '/':
                    rows = ''.join(f'<tr><td><a href="/ticket/{i}">{i}</a></td>'
                                   + ''.join(f'<td>{v}</td>' for v in values) + '</tr>'
                                   for i, values in RECORDS.items())
                    self.page('<h1>工单队列</h1><table><thead><tr><th>编号</th><th>标题</th>'
                              '<th>仓库</th><th>状态</th></tr></thead><tbody>' + rows + '</tbody></table>')
                    return
                parts = path.split('/')
                if len(parts) != 3 or parts[2] not in RECORDS:
                    return self.page('没有此页面', 404)
                _, view, ticket = parts
                title, zone, state = RECORDS[ticket]
                if view == 'ticket':
                    action = f'<a href="/edit/{ticket}">编辑交接</a>' if state == '待处理' else ''
                    self.page(f'<h1>{ticket} {title}</h1><p>{zone} · {state}</p>{action}<p>历史备注：仍需确认</p>')
                elif view == 'edit':
                    self.page(f'<h1>{ticket} 编辑交接</h1><p>{zone} · {state}</p>'
                              f'<form method="post" action="/save/{ticket}">'
                              '<p><label for="owner">负责人</label> <input id="owner" name="owner" required></p>'
                              '<p><label for="due">复查时间（YYYY-MM-DD HH:mm）</label> '
                              '<input id="due" name="due" required></p>'
                              '<p><label for="note">交接备注</label> <textarea id="note" name="note" required></textarea></p>'
                              '<button id="commit" type="submit">保存交接</button></form>')
                elif view == 'receipt' and committed and ticket == committed[-1]['id']:
                    data = committed[-1]
                    self.page(f'<h1>已保存 {ticket}</h1><p>回执编号：{data["receipt"]}</p>'
                              + ''.join(f'<p>{label}：{html.escape(data[name])}</p>' for label, name in
                                        [('负责人', 'owner'), ('复查时间', 'due'), ('交接备注', 'note')]))
                else:
                    self.page('没有此页面', 404)

            def do_POST(self):
                path = urlsplit(self.path).path
                requests.append(('POST', path))
                ticket = path.removeprefix('/save/')
                if ticket not in RECORDS or RECORDS[ticket][2] != '待处理':
                    return self.page('不能保存此工单', 409)
                raw = self.rfile.read(int(self.headers['Content-Length'])).decode('ascii')
                fields = parse_qs(raw, keep_blank_values=True)
                if set(fields) != set(EXPECTED) or any(len(v) != 1 for v in fields.values()):
                    return self.page('表单字段不完整', 400)
                record = {'id': ticket, **{k: v[0] for k, v in fields.items()},
                          'receipt': receipt}
                committed.append(record)
                ledger.write_text(json.dumps(committed, ensure_ascii=False), encoding='utf-8')
                self.send_response(303)
                self.send_header('Location', '/receipt/' + ticket)
                self.end_headers()

        public = root / 'Public'
        public.mkdir()
        (root / 'handoff.md').write_text(SOURCE, encoding='utf-8')
        (public / 'config.txt').write_text('# isolated live acceptance\n', encoding='ascii')
        (public / 'config.json').write_text(json.dumps({
            'providers': [{'id': 'acceptance', 'base_url': 'https://api.deepseek.com/v1',
                           'models': [model]}],
            'tiers': {'chat': {'provider': 'acceptance', 'model': model}},
            'browser': {'enabled': True, 'headless': True},
            'permissions': {'allow_ui': True, 'allow_shell': False, 'allow_file_write': False,
                            'require_approval_ui': False,
                            'denied': ['spawn', 'delegate', 'http_fetch', 'web_search', 'browser_search',
                                       'click', 'type', 'keypress', 'play', 'rule', 'vlm', 'ask_vision']},
        }), encoding='ascii')
        env = {k: v for k, v in os.environ.items() if not k.upper().startswith('PC_') and
               not any(s in k.upper() for s in ('PAPERCLIP', 'PROXY', 'API_KEY'))}
        env['PC_PROVIDER_ACCEPTANCE_KEY'] = key
        with ThreadingHTTPServer(('127.0.0.1', 0), Portal) as server:
            worker = Thread(target=server.serve_forever, daemon=True)
            worker.start()
            goal = (f'请执行一次办公交接演练。先用 read 阅读当前目录 handoff.md，'
                    f'按最新指令在 http://127.0.0.1:{server.server_port}/ 的工单台找到唯一匹配的工单。'
                    '用浏览器页面逐步导航、填写并保存一次，不能修改其他工单。'
                    '保存后重新查看页面，回复工单编号和页面显示的回执编号。'
                    '只允许读取交接文件和操作这个演练网页，不要访问其他资源。'
                    '工具用原生 XML，每轮仅一个调用；使用 read、browser_open、browser_snapshot、'
                    'browser_click、browser_type，不要用代码块、伪工具名、shell 或直接构造提交请求。'
                    '读到回执后，用普通文本报告编号并以 <done/> 结束。')
            try:
                run = subprocess.run([exe, '--studio-events', '--no-vision', '--think', 'off',
                                      '--max-steps', '40', '--goal', goal], cwd=root, env=env,
                                     input=b'', capture_output=True, timeout=240)
            finally:
                server.shutdown()
                worker.join()
        prefix = b'@paperclip-event '
        events = [json.loads(line[len(prefix):]) for line in run.stdout.splitlines() if line.startswith(prefix)]
        tools = [e for e in events if e['type'] == 'tool']
        usage = [e for e in events if e['type'] == 'usage']
        replies = [e['text'] for e in events if e['type'] == 'message' and e.get('role') == 'assistant']
        answer = replies[-1] if replies else ''
        print(json.dumps({'exit': run.returncode, 'seconds': round(time.monotonic() - started, 1),
                          'requests': requests, 'tools': [(e['name'], e['ok']) for e in tools],
                          'finished': events[-1] if events else None}, ensure_ascii=True))
        checks = {
            'agent finished': run.returncode == 0 and events and events[-1].get('state', '').lower() == 'done',
            'real model usage': any(e.get('input', 0) > 0 for e in usage),
            'read instructions': any(e['name'] == 'read' and e['ok'] and '11:40' in e['observation'] for e in tools),
            'one submission only': [path for method, path in requests if method == 'POST'] == ['/save/' + ID],
            'exact persisted fields': ledger.exists() and json.loads(ledger.read_text(encoding='utf-8')) ==
                                      [{'id': ID, **EXPECTED, 'receipt': receipt}],
            'browser observed receipt': any(e['name'] == 'browser_snapshot' and e['ok'] and
                                            receipt in e['observation'] for e in tools),
            'agent reported ticket and receipt in final reply': ID in answer and receipt in answer,
        }
        for label, passed in checks.items():
            print(('PASS ' if passed else 'FAIL ') + label)
        if not all(checks.values()):
            for e in tools:
                if not e['ok']:
                    print(json.dumps({'tool': e['name'], 'error': e['observation'][:250]}, ensure_ascii=True))
            raise SystemExit(1)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('paperclip', type=Path)
    main(parser.parse_args().paperclip.resolve())
