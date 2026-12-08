"""The reports desk: a local page for triaging FM2 and PGR4 bug reports and reading shared play.logs.

  py tools/reports/app.py [port]      then open http://127.0.0.1:8790 (reports-desk.cmd does both)

Serves desk.html and a JSON API over reports.py, so anything the page does is a gh call on the private repo.
Only listens on 127.0.0.1. Every call takes ?game=fm2|pgr4 (fm2 if left out). The same API is handy from scripts:
  GET  /api/issues?state=all|open|closed      GET /api/issue/<n>?source=reports|project
       (issues from both the reports repo and the game's own repo; source says which an issue is in)
  GET  /api/logs                              GET /api/log?path=logs/...   (text and summary)
  GET  /api/stats                             hardware across installs (newest log of each)
  GET  /api/live                              FM2 Live: who's online, auctions, activity, Cloudflare usage (live.py)
  POST /api/issue/<n>?source=reports|project  {"state": "open"|"closed", "reason"?, "addLabel"?, "removeLabel"?, "comment"?}
  POST /api/log/delete {"path": "logs/..."}

Logs with nothing in them (reports.is_empty) are deleted from the repo in the background as the log list loads.
Logs are cached on disk once read (reports.CACHE_DIR), and background reads stop while the account's API limit is
near (reports.RESERVE): opening the desk must not use up the hour the report Workers and releases share.
"""
import json
import os
import sys
import threading
import time
from concurrent.futures import ThreadPoolExecutor
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import parse_qs, urlparse

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import live  # noqa: E402
import reports  # noqa: E402

HERE = os.path.dirname(os.path.abspath(__file__))
# Per game (reports.GAMES): the stats cache, logs already read for the empty check, empty logs found (deleted, or being deleted)
_stats = {g: {'at': 0, 'data': None} for g in reports.GAMES}
_checked = {g: set() for g in reports.GAMES}
_empty = {g: set() for g in reports.GAMES}
_purge_lock = {g: threading.Lock() for g in reports.GAMES}
# A log bigger than this has words in it: only smaller ones are read for the empty check (GitHub's tree gives sizes),
# so opening the desk doesn't download every log in the repo
EMPTY_MAX = 4096
# Logs read per install to find its hardware: an install that never got the game running has none in any of them
HARDWARE_TRIES = 3


def purge_empty(game, all_logs):
    """Reads each small log not yet checked and deletes the empty ones. Runs in the background."""
    if not _purge_lock[game].acquire(blocking=False):
        return
    reports.use(game)
    checked, empty_logs = _checked[game], _empty[game]
    try:
        todo = [l for l in all_logs if l['path'] not in checked and l.get('size', 0) <= EMPTY_MAX]
        def check(l):
            reports.use(game)
            try:
                empty = reports.is_empty(reports.log_text(l['path'], bulk=True))
            except reports.GhError:
                return
            checked.add(l['path'])
            if empty:
                empty_logs.add(l['path'])
                try:
                    reports.delete_log(l['path'], l['sha'])
                    print(f'Deleted empty log {l["path"]}', flush=True)
                except reports.GhError as e:
                    print(f'Could not delete empty log {l["path"]}: {e}', flush=True)
        with ThreadPoolExecutor(8) as pool:
            list(pool.map(check, todo))
        if todo:
            _stats[game]['at'] = 0
    finally:
        _purge_lock[game].release()


def logs():
    all_logs = reports.logs()
    threading.Thread(target=purge_empty, args=(reports.game(), all_logs), daemon=True).start()
    return [l for l in all_logs if l['path'] not in _empty[reports.game()]]


def stats():
    # Each install's newest log that names its hardware (a session can end before the system lines),
    # summarised (logs are cached once read); at most once a minute. Installs that never logged their
    # hardware (most never got the game running) are only counted, with the reason their newest log gives.
    cache = _stats[reports.game()]
    if cache['data'] and time.time() - cache['at'] < 60:
        return cache['data']
    per_install = {}
    all_logs = logs()
    for l in all_logs:
        per_install.setdefault(l['install'], []).append(l)  # newest first
    game = reports.game()
    try:
        versions = reports.log_versions()  # for logs that don't name their version (PGR4's)
    except reports.GhError:
        versions = {}
    def summary(install_logs):
        reports.use(game)
        try:
            return hardware(install_logs)
        except reports.GhError:
            return None  # not read yet (the API limit): left out until a later refresh
    def hardware(install_logs):
        for l in install_logs[:HARDWARE_TRIES]:
            s = reports.log_summary(reports.log_text(l['path'], bulk=True))
            if s['gpu'] or s['os']:
                return {'install': l['install'], 'date': l['date'], 'path': l['path'], 'gpu': s['gpu'], 'cpu': s['cpu'], 'os': s['os'],
                        'wine': s['wine'], 'version': s['version'] or versions.get(l['id'], ''), 'zeroCopy': s['zeroCopy'], 'fps': s['fps']['median'],
                        'settings': s['settings'], 'errors': len(s['errors'])}
        text = reports.log_text(install_logs[0]['path'], bulk=True)
        fatal = next((line[line.find(']') + 1:].strip() for line in text.splitlines() if 'FATAL' in line), '')
        return {'install': install_logs[0]['install'], 'noHardware': True, 'reason': 'title update missing' if 'title update' in fatal else 'other'}
    with ThreadPoolExecutor(8) as pool:
        results = [r for r in pool.map(summary, per_install.values()) if r]
    old = {r['install'] for r in results if too_old(r.get('version'))}
    data = {'logs': sum(l['install'] not in old for l in all_logs), 'old': old,
            'installs': [r for r in results if not r.get('noHardware') and r['install'] not in old],
            'noHardware': [r for r in results if r.get('noHardware')]}
    cache.update(at=time.time(), data=data)
    return data


# Per game: older builds aren't relevant any more; their issues, installs and logs are left out
MIN_VERSION = {'fm2': (0, 8, 0), 'pgr4': (0, 0, 0)}


def too_old(v):
    """True for a version before MIN_VERSION; anything that isn't a version is kept."""
    parts = []
    for p in (v or '').lstrip('v').split('.'):
        digits = ''.join(c for c in p if c.isdigit()) if p[:1].isdigit() else ''
        if not digits:
            break
        parts.append(int(digits))
    return bool(parts) and tuple(parts) < MIN_VERSION[reports.game()]


def source(q):
    s = q.get('source', 'reports')
    if s not in reports.issue_repos():
        raise ValueError('Unknown issue source.')
    return s


class Handler(BaseHTTPRequestHandler):
    def send(self, code, body, kind='application/json'):
        data = body if isinstance(body, bytes) else json.dumps(body).encode()
        self.send_response(code)
        self.send_header('content-type', kind)
        self.send_header('cache-control', 'no-store')
        self.end_headers()
        self.wfile.write(data)

    def do_GET(self):
        u = urlparse(self.path)
        q = {k: v[0] for k, v in parse_qs(u.query).items()}
        try:
            reports.use(q.get('game', 'fm2'))
            if u.path in ('/', '/index.html'):
                with open(os.path.join(HERE, 'desk.html'), 'rb') as f:
                    return self.send(200, f.read(), 'text/html; charset=utf-8')
            if u.path == '/api/issues':
                return self.send(200, [i for i in reports.all_issues(q.get('state', 'all')) if not too_old(i.get('version'))])
            if u.path.startswith('/api/issue/'):
                return self.send(200, reports.issue(int(u.path.rsplit('/', 1)[1]), source(q)))
            if u.path == '/api/logs':
                # Each log with when it arrived and its PC (the CPU and GPU its install logged).
                old = stats()['old']
                rows = [l for l in logs() if l['install'] not in old]
                try:
                    times = reports.log_times()
                except reports.GhError:
                    times = {}
                hw = {i['install']: i for i in stats()['installs']}
                for l in rows:
                    l['time'] = times.get(l['id'])
                    h = hw.get(l['install'])
                    l['cpu'], l['gpu'] = (h['cpu'], h['gpu']) if h else ('', '')
                return self.send(200, rows)
            if u.path == '/api/log':
                text = reports.log_text(q.get('path', ''))
                return self.send(200, {'path': q['path'], 'text': text, 'summary': reports.log_summary(text)})
            if u.path == '/api/live':  # FM2 only
                return self.send(200, {'status': live.status(), 'usage': live.usage()})
            if u.path == '/api/stats':
                return self.send(200, {k: v for k, v in stats().items() if k != 'old'})
            return self.send(404, {'error': 'Not found.'})
        except reports.GhError as e:
            return self.send(502, {'error': str(e)})
        except (ValueError, KeyError) as e:
            return self.send(400, {'error': str(e)})

    def do_POST(self):
        u = urlparse(self.path)
        # The page only, not other sites the browser has open (they can't set this header without a preflight).
        if self.headers.get('x-desk') != '1':
            return self.send(403, {'error': 'Forbidden.'})
        try:
            body = json.loads(self.rfile.read(int(self.headers.get('content-length') or 0)) or b'{}')
            q = {k: v[0] for k, v in parse_qs(u.query).items()}
            reports.use(q.get('game', 'fm2'))
            if u.path.startswith('/api/issue/'):
                n = int(u.path.rsplit('/', 1)[1])
                src = source(q)
                repo = reports.issue_repos()[src]
                if body.get('comment'):
                    reports.comment(n, body['comment'], repo)
                if body.get('addLabel'):
                    reports.add_label(n, body['addLabel'], repo)
                if body.get('removeLabel'):
                    reports.remove_label(n, body['removeLabel'], repo)
                if body.get('state'):
                    reports.set_state(n, body['state'], body.get('reason'), repo)
                return self.send(200, reports.issue(n, src))
            if u.path == '/api/log/delete':
                reports.delete_log(body['path'])
                _empty[reports.game()].add(body['path'])  # keeps it out of the list until GitHub's tree catches up
                _stats[reports.game()]['at'] = 0
                return self.send(200, {'deleted': body['path']})
            return self.send(404, {'error': 'Not found.'})
        except reports.GhError as e:
            return self.send(502, {'error': str(e)})
        except (ValueError, KeyError) as e:
            return self.send(400, {'error': str(e)})

    def log_message(self, *a):
        pass


def main():
    port = int(sys.argv[1]) if len(sys.argv) > 1 else 8790
    print(f'Reports desk: http://127.0.0.1:{port}  (Ctrl+C to stop)', flush=True)
    ThreadingHTTPServer(('127.0.0.1', port), Handler).serve_forever()


if __name__ == '__main__':
    main()
