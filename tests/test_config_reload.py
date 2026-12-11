#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Live owners adopt shared configuration and credentials only on explicit reload."""
import base64
import http.server
import json
import os
from pathlib import Path
import socket
import subprocess
import sys
import tempfile
import threading
import time

from store_history import journal_paths
from test_provider_https import response
from test_remote_terminal import RemoteProcess


class Handler(http.server.BaseHTTPRequestHandler):
    protocol_version = 'HTTP/1.1'

    def setup(self):
        super().setup()
        self.connection.settimeout(10)
        self.connection.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)

    def log_message(self, *_):
        pass

    def json_reply(self, value):
        payload = json.dumps(value).encode()
        self.send_response(200)
        self.send_header('Content-Type', 'application/json')
        self.send_header('Content-Length', str(len(payload)))
        self.end_headers()
        self.wfile.write(payload)

    def do_POST(self):
        raw = self.rfile.read(int(self.headers['Content-Length']))
        if self.path.startswith('/api/accounts/deviceauth/'):
            self.server.enrollment.append(self.path)
            if self.path.endswith('/usercode'):
                self.json_reply(dict(device_auth_id='fixture-device', user_code='FIXTURE-CODE'))
            else:
                assert self.path.endswith('/token')
                assert json.loads(raw)['device_auth_id'] == 'fixture-device'
                self.json_reply(dict(authorization_code='fixture-code', code_verifier='fixture-pkce'))
            return
        if self.path == '/oauth/token' and raw.startswith(b'grant_type=authorization_code&'):
            self.server.enrollment.append(self.path)
            assert b'code=fixture-code&code_verifier=fixture-pkce' in raw
            claims = {'https://api.openai.com/auth': {'chatgpt_account_id': 'workspace'}}
            encoded = base64.urlsafe_b64encode(json.dumps(claims).encode()).decode().rstrip('=')
            self.json_reply(dict(access_token='fixture-enrolled', id_token='fixture.' + encoded + '.sig',
                                 refresh_token='refresh-fixture-enrolled', expires_in=30))
            return
        body = json.loads(raw)
        if self.path == '/oauth/token':
            self.server.renewals.append(body)
            self.server.renewal_entered.set()
            assert self.server.renewal_release.wait(10), 'fixture renewal was not released'
            self.json_reply(dict(access_token='fixture-renewed',
                                 refresh_token='refresh-renewed', expires_in=3600))
            return
        self.server.requests.append((self.path, self.headers.get('Authorization'),
                                     self.headers.get('ChatGPT-Account-Id'), body))
        self.server.connections.append(self.client_address[1])
        self.server.entered.set()
        assert self.server.release.wait(10), 'fixture response was not released'
        payload = response().replace(b"HTTPS answer once", b"RELOAD_OK")
        self.send_response(200)
        self.send_header('Content-Type', 'text/event-stream')
        self.send_header('Content-Length', str(len(payload)))
        self.end_headers()
        try:
            self.wfile.write(payload)
        except (BrokenPipeError, ConnectionResetError):
            pass  # A queued control may unwind an in-flight request.


class Fixture:
    def __init__(self, binary, root):
        self.binary, self.root = str(binary), root
        root.chmod(0o700)
        self.state = root / 'state'
        self.state.mkdir(mode=0o700)
        (self.state / 'auth').mkdir(mode=0o700)
        self.config = self.state / 'config.ini'
        self.server = http.server.ThreadingHTTPServer(('127.0.0.1', 0), Handler)
        self.server.daemon_threads = False
        self.server.requests, self.server.renewals, self.server.enrollment = [], [], []
        self.server.renewal_entered = threading.Event()
        self.server.renewal_release = threading.Event()
        self.server.renewal_release.set()
        self.server.connections = []
        self.server.entered = threading.Event()
        self.server.release = threading.Event()
        self.server.release.set()
        self.thread = threading.Thread(target=self.server.serve_forever, daemon=True)
        self.thread.start()
        self.base = f'http://127.0.0.1:{self.server.server_port}'
        self.children = []

    def save_config(self, route='old', kind='api_key'):
        base = self.base + '/' + route if kind == 'api_key' else 'https://chatgpt.com/backend-api/codex'
        self.config.write_text('[agent]\nprovider=openai\nmodel=gpt-saved\nreasoning_effort=high\n'
            'read_agents_md=false\nmax_turn_retries=0\n'
            f'[provider openai]\nauth={kind}\nbase_url={base}\nexact_token_count=false\n'
            f'[provider other]\nbase_url={self.base}/other\nexact_token_count=false\n'
            '[ui]\ncolor=never\nmarkdown=false\npager=off\n'
            'prompt={provider}/{model}/{effort}{chat: CHAT>}{rollout-idle: READY>}{rollout-active: BUSY>}\n')
        self.config.chmod(0o600)
        return base

    def key(self, name, token, base, kind='api_key', qualified=False):
        suffix = '.' + kind if qualified else ''
        path = self.state / 'auth' / (name + suffix + '.json')
        path.write_text(json.dumps(dict(kind=kind, base_url=base, access_token=token,
            refresh_token='', account_id='workspace' if kind == 'codex_token' else '',
            expires_at_ms=0)))
        path.chmod(0o600)
        return path

    def start(self, *args, codex=False, ready=b'READY>', state=None):
        child = RemoteProcess(self.root, [self.binary, '--dotdir', str(state or self.state),
            '--no-listen', '--no-client', *args], wrapped=None, winsize=(30, 200),
            extra_env={'EDITOR': 'false', 'SNAJPAGENT_TEST_OPENAI_BASE': self.base if codex else None,
                       'SNAJPAGENT_TEST_AUTH_BASE': self.base, 'NO_PROXY': '127.0.0.1', 'no_proxy': '127.0.0.1'})
        self.children.append(child)
        child.until(ready, 10)
        return child

    def send(self, child, command, marker):
        child.output.clear()
        os.write(child.master, command.encode() + b'\r')
        return child.until(marker.encode(), 10)

    def query(self, child, route, token, model='gpt-saved', account=None):
        before = len(self.server.requests)
        self.send(child, 'answer once', 'RELOAD_OK')
        child.until(b'READY>', 10)
        requests = self.server.requests[before:]
        assert len(requests) == 1, len(requests)
        path, auth, workspace, body = requests[0]
        assert (path, auth, workspace, body['model']) == (route, 'Bearer ' + token, account, model), (path, auth, workspace, body['model'])

    def finish(self, child):
        self.send(child, '/exit', '--resume')
        child.wait(0)
        child.close()
        self.children.remove(child)

    def close(self):
        self.server.release.set()
        self.server.renewal_release.set()
        for child in self.children:
            child.close()
        self.server.shutdown()
        self.server.server_close()
        self.thread.join(5)


def check(binary):
    with tempfile.TemporaryDirectory(prefix='snag-reload-', dir='/tmp') as directory:
        fixture = Fixture(binary, Path(directory).resolve())
        f = fixture
        try:
            base = f.save_config()
            f.key('openai', 'fixture-old', base)
            f.key('other', 'fixture-other-old', f.base + '/other')
            a, b = f.start(), f.start()
            # Change both files before either owner's first request.
            base = f.save_config('new')
            f.key('openai', 'fixture-new', base)
            f.key('other', 'fixture-other-new', f.base + '/other')
            f.query(a, '/old/v1/responses', 'fixture-old')
            f.query(b, '/old/v1/responses', 'fixture-old')
            f.send(a, '/model other/gpt-switched/low', 'READY>')
            f.query(a, '/other/v1/responses', 'fixture-other-old', 'gpt-switched')
            previous_connection = f.server.connections[-1]
            f.send(a, '/configure', 'configuration reloaded:')
            f.query(a, '/other/v1/responses', 'fixture-other-new', 'gpt-switched')
            assert f.server.connections[-1] != previous_connection
            f.query(b, '/old/v1/responses', 'fixture-old')
            f.send(a, '/model openai/gpt-saved/high', 'READY>')
            f.query(a, '/new/v1/responses', 'fixture-new')
            valid = f.config.read_bytes()
            f.config.write_text('[invalid]\nsetting=bad\n')
            f.key('openai', 'fixture-third', base)
            f.send(a, '/configure', 'invalid configuration')
            f.query(a, '/new/v1/responses', 'fixture-new')
            f.config.write_bytes(valid)
            key_path = f.state / 'auth/openai.json'
            key_path.unlink()
            f.send(a, '/configure', 'not logged in')
            f.query(a, '/new/v1/responses', 'fixture-new')
            f.key('openai', 'fixture-third', base)
            f.send(a, '/configure', 'configuration reloaded:')
            f.query(a, '/new/v1/responses', 'fixture-third')
            # Preserve the original local name and its old credential for old binaries.
            old_key = key_path.read_bytes()
            base = f.save_config(kind='codex_token')
            f.key('openai', 'at-fixture-enterprise', base, 'codex_token', qualified=True)
            f.query(a, '/new/v1/responses', 'fixture-third')
            assert key_path.read_bytes() == old_key
            f.query(b, '/old/v1/responses', 'fixture-old')
            f.finish(a)
            f.finish(b)
            journals = journal_paths(f.state)
            token = 'at-fixture-enterprise'
            for journal in journals:
                before = journal.read_bytes()
                child = f.start('--resume', journal.parent.name, codex=True)
                f.query(child, '/responses', token, account='workspace')
                f.key('openai', token + '-next', base, 'codex_token', qualified=True)
                f.query(child, '/responses', token, account='workspace')
                f.send(child, '/configure', 'configuration reloaded:')
                token += '-next'
                f.query(child, '/responses', token, account='workspace')
                f.finish(child)
                assert journal.read_bytes().startswith(before)
                data = journal.read_bytes()
                assert b'at-fixture-enterprise' not in data and b'fixture-third' not in data
            check_active(f)
            check_oauth(f)
            check_cache(f)
            check_secret_files(f)
            check_shared_oauth(f)
            print('configuration reload: owner isolation, model selection, rollback, PAT name and resume: ok')
        finally:
            f.close()


def check_active(f):
    base = f.save_config('active')
    f.key('openai', 'fixture-active-old', base)
    # This isolated case uses the legacy file after the preceding PAT migration.
    child = f.start()
    f.server.entered.clear()
    f.server.release.clear()
    f.send(child, 'answer once', 'BUSY>')
    assert f.server.entered.wait(5)
    before = len(f.server.requests)
    f.key('openai', 'fixture-active-new', base)
    f.send(child, '/configure', '/configure accepted;')
    f.server.release.set()
    child.until(b'configuration reloaded:', 10)
    # The interrupted exchange may be continued automatically at the boundary.
    child.until(b'READY>', 10)
    for request in f.server.requests[before:]:
        assert request[1] == 'Bearer fixture-active-new'
    f.query(child, '/active/v1/responses', 'fixture-active-new')
    f.finish(child)


def check_oauth(f):
    base = f.save_config(kind='chatgpt')

    def oauth(token, account='workspace', expiry=1):
        path = f.state / 'auth/openai.chatgpt.json'
        path.write_text(json.dumps(dict(kind='chatgpt', base_url=base,
            access_token=token, refresh_token='refresh-' + token,
            account_id=account, expires_at_ms=expiry)))
        path.chmod(0o600)
        return path

    # Two owners share normal account renewal without rotating each other out.
    path = oauth('fixture-expired')
    a, b = f.start(codex=True), f.start(codex=True)
    before = len(f.server.renewals)
    f.query(a, '/responses', 'fixture-renewed', account='workspace')
    f.query(b, '/responses', 'fixture-renewed', account='workspace')
    assert len(f.server.renewals) == before + 1
    f.finish(a)
    f.finish(b)
    # A replacement account and a logout remain untouched by a live renewal.
    for replaced in (True, False):
        path = oauth('fixture-expired')
        child = f.start(codex=True)
        if replaced:
            oauth('fixture-different-login', account='another-workspace',
                  expiry=int(time.time() * 1000) + 3600000)
            saved = path.read_bytes()
        else:
            path.unlink()
        f.query(child, '/responses', 'fixture-renewed', account='workspace')
        assert path.read_bytes() == saved if replaced else not path.exists()
        f.finish(child)


def check_shared_oauth(f):
    f.save_config(kind='chatgpt')
    shared = f.root / 'workspace auth'
    shared.mkdir(mode=0o700)
    selected = ('--auth-dir', str(shared))
    workers = [f.root / 'worker-a', f.root / 'worker-b']
    for state in workers:
        state.mkdir(mode=0o700)
        config = state / 'config.ini'
        config.write_bytes(f.config.read_bytes())
        config.chmod(0o600)

    def cli(*args, state=f.state, ok=True):
        env = {**os.environ, 'HOME': str(f.root), 'SNAJPAGENT_TEST_OPENAI_BASE': f.base,
               'SNAJPAGENT_TEST_AUTH_BASE': f.base, 'NO_PROXY': '127.0.0.1', 'no_proxy': '127.0.0.1'}
        env.pop('OPENAI_API_KEY', None)
        result = subprocess.run([f.binary, '--dotdir', str(state), *args], env=env,
                                cwd=f.root, text=True, capture_output=True, timeout=10)
        output = result.stdout + result.stderr
        assert (result.returncode == 0) == ok, output
        assert 'fixture-enrolled' not in output and 'fixture-renewed' not in output
        return output

    # Invalid selectors refuse locally even with a usable default-store login.
    legacy = f.state / 'auth/openai.chatgpt.json'
    legacy.write_text(json.dumps(dict(kind='chatgpt', base_url='https://chatgpt.com/backend-api/codex',
        access_token='fixture-standalone', refresh_token='fixture-standalone-refresh',
        account_id='separate-workspace', expires_at_ms=int(time.time() * 1000) + 3600000)))
    legacy.chmod(0o600)
    old_login = legacy.read_bytes()
    public = f.root / 'public'
    public.mkdir(mode=0o755)
    link = f.root / 'auth-link'
    link.symlink_to(shared, target_is_directory=True)
    before = len(f.server.requests)
    renewal_count = len(f.server.renewals)
    for invalid in ('relative', f.root / 'missing', public, str(link) + '/', legacy):
        for action in (('login', 'openai', '--openai-device-auth'),
                       ('login', 'status', 'openai'), ('logout', 'openai'),
                       ('-e', '--', 'invalid selector')):
            assert '--auth-dir' in cli('--auth-dir', str(invalid), *action, ok=False)
    assert f.server.enrollment == [] and len(f.server.requests) == before
    assert len(f.server.renewals) == renewal_count and legacy.read_bytes() == old_login
    assert list(shared.iterdir()) == [] and list(public.iterdir()) == []

    # Owners started before enrollment see it only after reloading their snapshots.
    a, b = [f.start(*selected, codex=True, state=state) for state in workers]
    cli(*selected, 'login', 'openai', '--openai-device-auth')
    assert f.server.enrollment == ['/api/accounts/deviceauth/usercode',
                                   '/api/accounts/deviceauth/token', '/oauth/token']
    assert 'chatgpt (stored)' in cli(*selected, 'login', 'status', 'openai', state=workers[0])
    assert 'chatgpt (not logged in)' in cli('login', 'status', 'openai', state=workers[0])
    for child in (a, b):
        f.send(child, '/configure', 'configuration reloaded:')

    f.server.renewal_entered.clear()
    f.server.renewal_release.clear()
    before = len(f.server.requests)
    try:
        for child in (a, b):
            child.output.clear()
            os.write(child.master, b'answer with the shared login\r')
        assert f.server.renewal_entered.wait(5)
        for child in (a, b):
            child.until(b'BUSY>', 5)
    finally:
        f.server.renewal_release.set()
    for child in (a, b):
        child.until(b'RELOAD_OK', 10)
        child.until_after(b'RELOAD_OK', b'READY>', 10)
    renewals = f.server.renewals[renewal_count:]
    assert len(renewals) == 1 and renewals[0]['refresh_token'] == 'refresh-fixture-enrolled'
    assert [entry[:3] for entry in f.server.requests[before:]] == [
        ('/responses', 'Bearer fixture-renewed', 'workspace')] * 2
    stored = shared / 'openai.json'
    saved = json.loads(stored.read_text())
    assert saved['access_token'] == 'fixture-renewed' and saved['account_id'] == 'workspace'
    assert saved['refresh_token'] == 'refresh-renewed' and stored.stat().st_mode & 0o077 == 0

    f.finish(a)
    f.finish(b)
    assert b'--auth-dir' in a.output and os.fsencode(shared) in a.output
    journal, = journal_paths(workers[0])
    resumed = f.start(*selected, '--resume', journal.parent.name, codex=True, state=workers[0])
    f.query(resumed, '/responses', 'fixture-renewed', account='workspace')
    f.finish(resumed)
    assert journal_paths(workers[0]) == [journal]
    assert len(f.server.renewals) == renewal_count + 1
    assert all(not (worker / 'auth').exists() for worker in workers)
    before = len(f.server.requests)
    cli(*selected, 'logout', 'openai', state=workers[1])
    assert 'chatgpt (not logged in)' in cli(*selected, 'login', 'status', 'openai')
    assert not stored.exists() and legacy.read_bytes() == old_login
    assert len(f.server.requests) == before and len(f.server.renewals) == renewal_count + 1
    print('shared auth directory: device login, two owner reloads, one rotation, resume and logout: ok')


def check_cache(f):
    base = f.save_config('cache')
    f.key('openai', 'fixture-cache-old', base)
    path = f.state / 'models.json'

    def save_cache(capacity, endpoint=base):
        limits = dict.fromkeys(('auto_compact_input_tokens', 'context_window_tokens',
            'effective_context_window_percent', 'input_context_window_tokens',
            'max_context_window_tokens', 'max_input_tokens', 'max_output_tokens'))
        limits['context_window_tokens'] = capacity
        model = dict(id='gpt-saved', default_effort='high', efforts=['high'], limits=limits,
            count_capability='unknown', observed_hard_input_tokens=0,
            observed_input_tokens=0, observed_input_bytes=0)
        path.write_text(json.dumps(dict(schema_version=1, updated_at_ms=1,
            providers=[dict(name='openai', base_url=endpoint, protocol='openai', models=[model])])))
        path.chmod(0o600)

    def capacity(child, value):
        output = f.send(child, '/status', 'provider model: gpt-saved')
        assert f'context={value}'.encode() in output, output[-2500:]

    save_cache(272000)
    a, b = f.start(), f.start()
    capacity(a, 272000)
    save_cache(512000)
    capacity(a, 272000)
    f.send(a, '/configure', 'configuration reloaded:')
    capacity(a, 512000)
    capacity(b, 272000)
    # A broken cache must not partially adopt new settings or credentials.
    next_base = f.save_config('cache-next')
    f.key('openai', 'fixture-cache-next', next_base)
    path.write_text('{}')
    f.send(a, '/configure', 'model cache is unusable')
    capacity(a, 512000)
    f.query(a, '/cache/v1/responses', 'fixture-cache-old')
    save_cache(1048576, next_base)
    f.send(a, '/configure', 'configuration reloaded:')
    capacity(a, 1048576)
    f.query(a, '/cache-next/v1/responses', 'fixture-cache-next')
    path.unlink()
    f.send(a, '/configure', 'configuration reloaded:')
    capacity(a, 1048576)
    # An active request admits the replacement only at the queued safe boundary.
    f.server.entered.clear()
    f.server.release.clear()
    f.send(a, 'answer once', 'BUSY>')
    assert f.server.entered.wait(5)
    save_cache(2097152, next_base)
    f.send(a, '/configure', '/configure accepted;')
    f.server.release.set()
    a.until(b'configuration reloaded:', 10)
    a.until(b'READY>', 10)
    capacity(a, 2097152)
    f.finish(a)
    f.finish(b)
    path.unlink()
    print('configuration reload: catalog isolation, metadata and rollback: ok')


def check_secret_files(f):
    f.save_config('secrets')
    f.config.write_text(f.config.read_text().replace('[provider openai]\n',
        '[provider openai]\napi_key=provider.key\n') + '[tool]\nsecret=redaction.key\n')
    key = f.state / 'provider.key'
    secret = f.state / 'redaction.key'
    key.write_text('fixture-file-old')
    secret.write_text('fixture-redaction-old')
    child = f.start()
    key.unlink()
    secret.unlink()
    f.query(child, '/secrets/v1/responses', 'fixture-file-old')
    key.write_text('fixture-file-new')
    f.send(child, '/configure', 'redaction.key is unavailable')
    f.query(child, '/secrets/v1/responses', 'fixture-file-old')
    secret.write_text('fixture-redaction-new')
    f.send(child, '/configure', 'configuration reloaded:')
    f.query(child, '/secrets/v1/responses', 'fixture-file-new')
    f.finish(child)
    print('configuration reload: file secrets retained and failed reload rolls back: ok')


if __name__ == '__main__':
    check(Path(sys.argv[1]).resolve())
