#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Exercise production session creation and resume on the host filesystem."""
import http.server
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import threading
import unittest

from test_provider_https import response


BINARY = Path(sys.argv.pop(1)).resolve()


class Handler(http.server.BaseHTTPRequestHandler):
    def log_message(self, *_):
        pass

    def do_POST(self):
        if self.path != '/v1/responses':
            self.send_error(404)
            return
        self.rfile.read(int(self.headers['Content-Length']))
        self.server.arrived.set()
        if not self.server.release.wait(30):
            self.send_error(504)
            return
        body = response()
        self.send_response(200)
        self.send_header('Content-Type', 'text/event-stream')
        self.send_header('Content-Length', str(len(body)))
        self.end_headers()
        self.wfile.write(body)


class NativeCreation(unittest.TestCase):
    def test_create_lock_and_resume(self):
        with tempfile.TemporaryDirectory(prefix='snag-create-') as name, \
             http.server.ThreadingHTTPServer(('127.0.0.1', 0), Handler) as server:
            root = Path(name).resolve()
            state = root / 'state'
            config = root / 'config.ini'
            config.write_text(
                '[agent]\nprovider = mock\nmodel = host-model\nread_agents_md = false\n'
                'auto_update = false\n[provider mock]\n'
                f'base_url = http://127.0.0.1:{server.server_port}/v1\n'
                'api_key = ${SNAJPAGENT_CREATION_TEST_KEY}\nexact_token_count = false\n'
                'auto_compact_input_tokens = 0\nnative_compaction = false\n'
                'idle_timeout_ms = 30000\nrequest_timeout_ms = 30000\n', encoding='utf-8')
            args = [str(BINARY), '--config', str(config), '--dotdir', str(state)]
            env = {**os.environ, 'NO_PROXY': '127.0.0.1', 'no_proxy': '127.0.0.1',
                   'SNAJPAGENT_CREATION_TEST_KEY': 'fixture-key'}
            server.arrived = threading.Event()
            server.release = threading.Event()
            thread = threading.Thread(target=server.serve_forever)
            thread.start()
            try:
                # The working directory is outside a Git project, so discovery must
                # terminate at the actual filesystem root (including drive roots).
                with subprocess.Popen([*args, '-e', '--', 'create fixture'], cwd=root, env=env,
                                      stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                                      stderr=subprocess.PIPE) as first:
                    try:
                        for _ in range(100):
                            if server.arrived.wait(.1) or first.poll() is not None:
                                break
                        if first.poll() is not None:
                            self.fail(first.communicate())
                        if not server.arrived.is_set():
                            first.kill()
                            self.fail(f'first provider turn did not start: {first.communicate()!r}')
                        sessions = state / 'sessions'
                        session, = (p for p in sessions.iterdir()
                                    if re.fullmatch('[0-9a-f]{32}', p.name))
                        self.assertFalse(list(sessions.glob('.creating-*')))
                        for file in ('journal.bin', 'checkpoint.0', 'checkpoint.1',
                                     'history.idx', 'lock'):
                            self.assertTrue((session / file).is_file(), file)
                        resume = [*args, '--resume', session.name, '-e', '--', 'resume fixture']
                        busy = subprocess.run(resume, cwd=root, env=env, capture_output=True,
                                              timeout=8)
                        self.assertNotEqual(busy.returncode, 0, busy.stdout)
                        self.assertIn(b'session is already open', busy.stderr)
                        server.release.set()
                        out, err = first.communicate(timeout=10)
                        self.assertEqual(first.returncode, 0, err)
                        self.assertIn(b'HTTPS answer once', out)
                    finally:
                        if first.poll() is None:
                            first.kill()
                            first.communicate(timeout=5)
                reopened = subprocess.run(resume, cwd=root, env=env, capture_output=True, timeout=15)
                self.assertEqual(reopened.returncode, 0, reopened.stderr)
                self.assertIn(b'HTTPS answer once', reopened.stdout)
                self.assertFalse(list(sessions.glob('.creating-*')))
            finally:
                server.release.set()
                server.shutdown()
                thread.join()


if __name__ == '__main__':
    unittest.main()
