#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Availability fallback with authenticated Daybreak discovery over loopback."""

import hashlib
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
import os
from pathlib import Path
import tempfile
import threading
import unittest

from store_history import journal_paths, read_events
from test_provider_https import response, tool_response
from test_remote_terminal import RemoteProcess
from test_session_view import BINARY, OMITTED, View


CODEX_BASE = 'https://chatgpt.com/backend-api/codex'
ACCOUNT = 'fixture-subscription-account'
GATEWAY = 'Bearer fixture-gateway-key'
SUBSCRIPTION = 'Bearer fixture-renewed-key'
PRIMARY = '/v1/responses'
DIRECT = '/responses'
CATALOG = '/models?client_version=0.159.2'


class Provider(BaseHTTPRequestHandler):
    def log_message(self, *_):
        pass

    def reply(self, body, status=200):
        content_type = 'text/event-stream'
        if isinstance(body, dict):
            body = json.dumps(body).encode()
            content_type = 'application/json'
        self.send_response(status)
        self.send_header('Content-Type', content_type)
        self.send_header('Content-Length', str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def record(self, body=None):
        identity = (self.headers.get('Authorization'), self.headers.get('ChatGPT-Account-Id'))
        with self.server.lock:
            self.server.calls.append((self.path, identity, body))
            return sum(path == PRIMARY for path, _, _ in self.server.calls)

    def do_GET(self):
        self.record()
        if self.path != CATALOG or self.headers.get('ChatGPT-Account-Id') != ACCOUNT:
            return self.reply({'error': {'code': 'unauthorized'}}, 403)
        model = dict(slug=self.server.model, visibility='list', priority=0,
                     default_reasoning_level='high', context_window=120000,
                     supported_reasoning_levels=[{'effort': 'high', 'description': 'fixture'}])
        if self.server.advertisement is not None:
            model['available_access_programs'] = {'cyber': self.server.advertisement}
        return self.reply({'models': [model]})

    def do_POST(self):
        wire = self.rfile.read(int(self.headers['Content-Length']))
        body = json.loads(wire)
        count = self.record(body)
        if self.path == PRIMARY:
            if self.server.failure is not None:
                code, status = self.server.failure
                return self.reply({'error': code}, status)
            if count == 1:
                return self.reply(tool_response(11))
            if count == 2:
                return self.reply({'error': {'code': 'service_unavailable'}}, 503)
            return self.reply(response())
        if self.path == '/oauth/token':
            return self.reply(dict(access_token='fixture-renewed-key',
                                   refresh_token='fixture-renewed-refresh', expires_in=3600))
        if self.path == DIRECT and self.server.reject:
            return self.reply({'error': {'code': 'fixture_option_rejected'}}, 400)
        if self.path == DIRECT:
            self.server.direct_sha256 = hashlib.sha256(wire).hexdigest()
            if body.get('model') == 'gpt-daybreak-subscription':
                return self.reply(response())
            return self.reply(tool_response(22))
        return self.reply({'error': {'code': 'unexpected_route'}}, 404)


@unittest.skipIf(OMITTED, 'SV/1 requires the native VM build')
class FallbackDaybreak(unittest.TestCase):
    def setUp(self):
        root = tempfile.TemporaryDirectory(prefix='snag-daybreak-')
        self.addCleanup(root.cleanup)
        self.root = Path(root.name)
        self.state = self.root / 'state'
        self.state.mkdir(mode=0o700)
        auth = self.state / 'auth'
        auth.mkdir(mode=0o700)
        self.auth = auth / 'codex.chatgpt.json'
        self.key = self.root / 'gateway-key'
        self.key.write_text('fixture-gateway-key\n')
        self.key.chmod(0o600)
        self.credentials()
        self.server = ThreadingHTTPServer(('127.0.0.1', 0), Provider)
        self.server.calls, self.server.lock = [], threading.Lock()
        self.server.reject, self.server.failure = False, None
        self.server.model = 'fixture-subscription'
        self.server.advertisement = ['standard', 'daybreak_red', 'daybreak_blue']
        thread = threading.Thread(target=self.server.serve_forever, daemon=True)
        thread.start()
        self.addCleanup(self.server.server_close)
        self.addCleanup(thread.join, 5)
        self.addCleanup(self.server.shutdown)
        self.base = f'http://127.0.0.1:{self.server.server_port}'
        self.ini = self.state / 'config.ini'
        self.ini.write_text(f'''[agent]
provider = gateway
model = fixture-primary
reasoning_effort = high
max_turn_retries = 2
read_agents_md = false
auto_update = false
[provider gateway]
base_url = {self.base}
api_key = {self.key}
exact_token_count = false
auto_compact_input_tokens = 0
[provider codex]
base_url = {CODEX_BASE}
auth = chatgpt
fallback_daybreak = true
exact_token_count = false
auto_compact_input_tokens = 0
[ui]
color = never
markdown = false
pager = off
prompt = {{provider}}/{{model}}/{{effort}}{{chat: CHAT>}}{{rollout-idle: READY>}}{{rollout-active: BUSY>}}
''')
        self.argv = [str(BINARY), '--dotdir', str(self.state), '--no-listen', '--no-client']
        self.offline = {'SNAJPAGENT_TEST_OPENAI_BASE': self.base,
                        'SNAJPAGENT_TEST_AUTH_BASE': self.base, 'NO_PROXY': '127.0.0.1',
                        'no_proxy': '127.0.0.1', 'HTTPS_PROXY': 'http://127.0.0.1:1',
                        'https_proxy': 'http://127.0.0.1:1', 'ALL_PROXY': 'http://127.0.0.1:1'}

    def credentials(self, account=ACCOUNT):
        self.auth.write_text(json.dumps(dict(kind='chatgpt', base_url=CODEX_BASE,
            access_token='fixture-expired-key', refresh_token='fixture-original-refresh',
            account_id=account, expires_at_ms=1)))
        self.auth.chmod(0o600)

    def launch(self, *args):
        child = RemoteProcess(self.root, self.argv + list(args), wrapped=None,
                              winsize=(30, 200), extra_env=self.offline)
        self.addCleanup(child.close)
        child.until(b'READY>', 8)
        return child

    def command(self, child, text, expect):
        child.output.clear()
        os.write(child.master, text.encode() + b'\r')
        child.until(expect, 8)

    def start_fallback(self, effort='high'):
        child = self.launch('-N', 'daybreak-fixture')
        journal, = journal_paths(self.state)
        view = View(journal.parent)
        self.addCleanup(view.close)
        self.assertIn('fallback_daybreak', view.capabilities['features'])
        self.command(child, f'/fallback codex/fixture-subscription/{effort}', b'Fallback:')
        return child, journal, view

    def exchanges(self):
        return [(path, identity) for path, identity, _ in self.server.calls]

    def finish(self, child):
        self.command(child, '/exit', b'--resume')
        child.wait(0)
        child.close()

    def test_exact_wire_and_durable_return_to_primary(self):
        child, journal, view = self.start_fallback()
        self.command(child, 'Say hello', b'HTTPS answer')
        child.until_after(b'HTTPS answer', b'READY>', 8)
        state = view.until('state', lambda event: event['state'].get('fallback_daybreak', {})
                           .get('status') == 'accepted')['state']['fallback_daybreak']
        self.assertEqual(state['program'], 'daybreak_blue')
        reconnected = View(journal.parent)
        self.addCleanup(reconnected.close)
        self.assertEqual(reconnected.until('state')['state']['fallback_daybreak'], state)
        self.assertEqual(self.exchanges(), [(PRIMARY, (GATEWAY, None)),
            (PRIMARY, (GATEWAY, None)), ('/oauth/token', (None, None)),
            (CATALOG, (SUBSCRIPTION, ACCOUNT)), (DIRECT, (SUBSCRIPTION, ACCOUNT)),
            (PRIMARY, (GATEWAY, None))])
        bodies = [body for path, _, body in self.server.calls if path in (PRIMARY, DIRECT)]
        self.assertEqual([body.get('access_programs') for body in bodies],
                         [None, None, {'cyber': 'daybreak_blue'}, None])
        for body, call in ((bodies[2], 'call-11'), (bodies[3], 'call-22')):
            self.assertEqual(sum(row.get('type') == 'function_call_output' and
                                 row.get('call_id') == call for row in body['input']), 1)
        self.finish(child)
        events = read_events(journal)
        self.assertEqual(sum(e['type'] == 'tool_started' for e in events), 2)
        started, = [e['data'] for e in events if e['type'] == 'response_started' and
                    e['data']['response_id'] == state['response_id']]
        self.assertEqual(started['request_sha256'], self.server.direct_sha256)
        self.assertNotIn('daybreak_program', started)
        self.assertNotIn(ACCOUNT, json.dumps(state))
        self.assertNotIn('fixture-renewed-key', json.dumps(events))
        resumed = self.launch('--resume', journal.parent.name)
        self.assertIn(b'gateway/fixture-primary/high', resumed.output)
        peer = View(journal.parent)
        self.addCleanup(peer.close)
        self.assertNotIn('fallback_daybreak', peer.until('state')['state'])
        self.command(resumed, '/fallback', b'fixture-subscription')
        self.finish(resumed)

    def test_catalog_absent_and_rejection_fail_closed(self):
        for name in ('program', 'model', 'effort', 'account', 'rejected'):
            with self.subTest(name=name):
                self.server.calls.clear()
                self.server.advertisement = ['standard'] if name == 'program' else ['daybreak_red']
                self.server.model = 'another-model' if name == 'model' else 'fixture-subscription'
                self.server.reject = name == 'rejected'
                self.credentials('fixture-other-account' if name == 'account' else ACCOUNT)
                child = self.launch()
                self.command(child, '/fallback codex/fixture-subscription/' +
                    ('low' if name == 'effort' else 'high'), b'Fallback:')
                self.command(child, 'Say hello', b'fixture_option_rejected' if name == 'rejected'
                             else b'Fallback Daybreak unavailable')
                child.until(b'READY>', 8)
                self.finish(child)
                self.assertEqual([path for path, _, _ in self.server.calls],
                    [PRIMARY, PRIMARY, '/oauth/token', CATALOG] +
                    ([DIRECT] if name == 'rejected' else []))
                if name == 'rejected':
                    self.assertEqual(self.server.calls[-1][2]['access_programs'],
                                     {'cyber': 'daybreak_red'})

    def test_prefixed_subscription_primary_uses_the_ordinary_request(self):
        child = self.launch()
        model = 'gpt-daybreak-subscription'
        self.command(child, f'/model codex/{model}/high', f'codex/{model}/high'.encode())
        self.assertEqual(self.exchanges(), [])
        self.command(child, 'Use the selected subscription model', b'HTTPS answer')
        child.until_after(b'HTTPS answer', b'READY>', 8)
        self.assertEqual(self.exchanges(),
                         [('/oauth/token', (None, None)), (DIRECT, (SUBSCRIPTION, ACCOUNT))])
        request = self.server.calls[-1][2]
        self.assertEqual(request['model'], model)
        self.assertNotIn('access_programs', request)
        self.finish(child)

    def test_denial_and_ambiguous_server_error_keep_primary(self):
        for error, status in (({'code': 'authorization_denied'}, 403),
                              ({'code': 'content_filter'}, 503),
                              ({'code': 'server_error', 'reason': 'content_filter'}, 503),
                              ({}, 503)):
            with self.subTest(error=error, status=status):
                self.server.calls.clear()
                self.server.failure = (error, status)
                child = self.launch()
                self.command(child, '/retry auto off', b'Automatic retry: OFF')
                self.command(child, '/fallback codex/fixture-subscription/high', b'Fallback:')
                self.command(child, 'Say hello', b'provider HTTP' if not error else
                             next(iter(error.values())).encode())
                child.until(b'READY>', 8)
                self.finish(child)
                self.assertEqual(self.exchanges(), [(PRIMARY, (GATEWAY, None))])


if __name__ == '__main__':
    unittest.main()
