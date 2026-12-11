#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Stored login commands through the CLI, including Unicode state paths.

On a POSIX host BINARY may be a Wine wrapper that translates --dotdir paths.
Only synthetic credentials are used; these commands need no provider access.
"""

import json
import os
from pathlib import Path
import shlex
import socket
import subprocess
import sys
import tempfile
import time
import unittest


BINARY = str(Path(sys.argv.pop(1)).resolve())
BASE = 'https://chatgpt.com/backend-api/codex'
TOKEN = 'stored-login-fixture-token'


class LoginStorageTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory(prefix='snag-login-')
        self.addCleanup(self.temp.cleanup)
        self.state = Path(self.temp.name) / 'profile-ř' / '.snajpagent'
        self.state.parent.mkdir()
        self.env = dict(os.environ)
        self.env.pop('OPENAI_API_KEY', None)
        # Let the application create its private state directory and file ACLs.
        self.run_cli('-l')
        self.auth = self.state / 'auth' / 'codex.json'
        self.config = self.state / 'config.ini'
        self.config.write_text(f'''[provider codex]
auth = chatgpt
base_url = {BASE}
native_compaction = false
[agent]
provider = codex
model = fixture-model
''', encoding='utf-8')
        self.run_cli('login', 'openrouter', '--with-api-key',
                     secret='bootstrap-fixture-key\n')
        self.saved = dict(kind='chatgpt', base_url=BASE, access_token=TOKEN,
                          refresh_token='fixture-refresh', account_id='fixture-account',
                          expires_at_ms=int(time.time() * 1000) + 3600000)

    def run_cli(self, *args, secret=None, ok=True):
        result = subprocess.run([BINARY, '--dotdir', str(self.state), *args],
                                input=secret, text=True, encoding='utf-8', errors='replace',
                                capture_output=True, env=self.env, timeout=20)
        self.assertEqual(result.returncode, 0 if ok else 2, result.stdout + result.stderr)
        self.assertNotIn(TOKEN, result.stdout + result.stderr)
        return result

    def save(self, **changes):
        self.auth.write_text(json.dumps(dict(self.saved, **changes)), encoding='utf-8')
        self.auth.chmod(0o600)

    def test_missing_auth_directory(self):
        for path in (self.state / 'auth').iterdir():
            path.unlink()
        (self.state / 'auth').rmdir()
        result = self.run_cli('login', 'status', 'codex')
        self.assertIn('chatgpt (not logged in)', result.stdout)
        self.assertFalse((self.state / 'auth').exists())

    def test_stored_login_reuse_and_logout(self):
        for method_path in (False, True):
            with self.subTest(method_path=method_path):
                self.auth = self.state / 'auth' / (
                    'codex.chatgpt.json' if method_path else 'codex.json')
                self.save()
                self.run_cli('login', 'codex')
                result = self.run_cli('login', 'status', 'codex')
                self.assertIn('chatgpt (stored)', result.stdout)
                self.assertEqual(json.loads(self.auth.read_text())['access_token'], TOKEN)
                self.run_cli('logout', 'codex')
                self.assertFalse(self.auth.exists())
                result = self.run_cli('login', 'status', 'codex')
                self.assertIn('chatgpt (not logged in)', result.stdout)
                self.assertTrue((self.state / 'auth' / 'openrouter.json').exists())

    def test_expired_login_and_invalid_saved_tokens(self):
        self.save(expires_at_ms=1)
        result = self.run_cli('login', 'status', 'codex')
        self.assertIn('expired; refresh on use', result.stdout)
        for changes in ({'base_url': 'https://other.invalid'}, {'access_token': 'bad token'}):
            with self.subTest(changes=changes):
                self.save(**changes)
                result = self.run_cli('login', 'status', 'codex', ok=False)
                self.assertIn('credentials are unsafe, invalid, or bound', result.stderr)

    @unittest.skipIf(os.name == 'nt' or 'WINEPREFIX' in os.environ,
                     'POSIX permission modes; Windows uses native ACLs')
    def test_nonprivate_credentials_rejected(self):
        self.save()
        for path, mode, restore in ((self.state, 0o755, 0o700),
                                    (self.auth.parent, 0o755, 0o700),
                                    (self.auth, 0o644, 0o600)):
            with self.subTest(path=path):
                path.chmod(mode)
                try:
                    self.run_cli('login', 'status', 'codex', ok=False)
                finally:
                    path.chmod(restore)

ENROLLMENT_FLAG = '--internal-codex-enrollment-v1'
ENROLLMENT_NOW = 1800000000000
ENROLLMENT_EXEC = """
import os, sys
fd = int(sys.argv[1])
if fd < 0:
    try:
        os.close(3)
    except OSError:
        pass
elif fd == 3:
    os.set_inheritable(3, True)
else:
    os.dup2(fd, 3)
    os.close(fd)
os.environ["LD_PRELOAD"] = os.environ.pop("SNAG_TEST_ENROLLMENT_PRELOAD")
os.execv(sys.argv[2], sys.argv[2:])
"""
# Freeze the real-time clock and optionally pause after the credential read.
# An attempted network socket or connection ends the fixture with a distinct status.
ENROLLMENT_PRELOAD = r"""
#define _GNU_SOURCE 1
#include <dlfcn.h>
#include <errno.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

int clock_gettime(clockid_t clock, struct timespec *time)
{
    if (clock != CLOCK_REALTIME) {
        int (*real_clock)(clockid_t, struct timespec *) = dlsym(RTLD_NEXT, "clock_gettime");
        return real_clock(clock, time);
    }
    const char *gate = getenv("SNAG_TEST_ENROLLMENT_GATE");
    if (gate) {
        int fd = atoi(gate);
        char byte = 'R';
        if (write(fd, &byte, 1) != 1 || read(fd, &byte, 1) != 1 || byte != 'C') _exit(96);
    }
    if (getenv("SNAG_TEST_ENROLLMENT_CLOCK_FAIL")) {
        errno = EIO;
        return -1;
    }
    time->tv_sec = 1800000000;
    time->tv_nsec = 0;
    return 0;
}

uid_t geteuid(void)
{
    uid_t (*real_uid)(void) = dlsym(RTLD_NEXT, "geteuid");
    uid_t uid = real_uid();
    return getenv("SNAG_TEST_ENROLLMENT_WRONG_UID") ? uid + 1 : uid;
}

int socket(int domain, int type, int protocol)
{
    _exit(97);
}

int connect(int fd, const struct sockaddr *address, socklen_t len)
{
    _exit(97);
}
"""


@unittest.skipUnless(sys.platform.startswith('linux') and 'WINEPREFIX' not in os.environ,
                     'private Linux auth-directory FD')
class EnrollmentStorageTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        temp = tempfile.TemporaryDirectory(prefix='snag-enrollment-helper-')
        cls.addClassCleanup(temp.cleanup)
        source = Path(temp.name) / 'fixture.c'
        cls.library = Path(temp.name) / 'fixture.so'
        source.write_text(ENROLLMENT_PRELOAD)
        subprocess.run([*shlex.split(os.environ.get('CC', 'cc')), '-shared', '-fPIC',
                        str(source), '-ldl', '-o', str(cls.library)], check=True, timeout=15)

    def setUp(self):
        temp = tempfile.TemporaryDirectory(prefix='snag-enrollment-')
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)
        self.store = self.root / 'workspace' / 'auth'
        self.other = self.root / 'other-workspace' / 'auth'
        for directory in (self.store, self.other):
            directory.mkdir(mode=0o700, parents=True)
        self.primary = self.store / 'codex.chatgpt.json'
        self.legacy = self.store / 'codex.json'

    def save(self, path, **changes):
        record = dict(kind='chatgpt', base_url=BASE, access_token=TOKEN,
                      refresh_token='enrollment-fixture-refresh',
                      account_id='enrollment-fixture-account',
                      expires_at_ms=ENROLLMENT_NOW + 300000)
        record.update(changes)
        path.write_text(json.dumps(record), encoding='utf-8')
        path.chmod(0o600)

    @staticmethod
    def inventory(directory):
        def identity(path):
            st = path.lstat()
            return (st.st_dev, st.st_ino, st.st_uid, st.st_mode, st.st_nlink,
                    st.st_size, st.st_mtime_ns, st.st_ctime_ns)
        return {p.name: identity(p) for p in directory.iterdir()}

    def start_probe(self, fd, *, gate=None, extra=(), **options):
        python = [sys.executable, '-c', ENROLLMENT_EXEC, str(fd)]
        native = [BINARY, ENROLLMENT_FLAG, *extra]
        env = {'LC_ALL': 'C', 'HOME': str(self.root / 'unused-home'),
               'SNAG_TEST_ENROLLMENT_PRELOAD': str(self.library)}
        fds = (fd,) if fd >= 0 else ()
        if gate is not None:
            fds += (gate,)
            env['SNAG_TEST_ENROLLMENT_GATE'] = str(gate)
        env.update(options)
        return subprocess.Popen([*python, *native], cwd=self.root, env=env, pass_fds=fds,
                                stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                                stderr=subprocess.PIPE)

    def check_probe(self, child, state, *, code=0):
        try:
            stdout, stderr = child.communicate(timeout=5)
        except subprocess.TimeoutExpired:
            child.kill()
            child.communicate()
            self.fail('enrollment probe timed out')
        expected = f'enrollment-v1 {state}\n'.encode('ascii') if state else b''
        self.assertEqual(child.returncode, code, 'unexpected enrollment exit status')
        self.assertTrue(stdout == expected and not stderr, 'unexpected enrollment output')

    def probe(self, state, directory=None, **options):
        selected = self.store if directory is None else directory
        before = self.inventory(selected)
        fd = os.open(selected, os.O_RDONLY | os.O_DIRECTORY)
        try:
            self.check_probe(self.start_probe(fd, **options), state)
        finally:
            os.close(fd)
        self.assertTrue(self.inventory(selected) == before, 'enrollment probe changed the store')

    def test_selected_workspace_and_method_precedence(self):
        self.probe('absent')
        self.save(self.legacy)
        self.probe('valid')
        self.probe('absent', self.other)
        self.save(self.other / self.primary.name, expires_at_ms=ENROLLMENT_NOW)
        self.probe('expired', self.other)
        self.save(self.primary, expires_at_ms=ENROLLMENT_NOW)
        self.probe('expired')
        self.save(self.primary, kind='api_key')
        self.probe('unknown')
        self.primary.unlink()
        self.probe('valid')
        self.assertFalse((self.root / 'unused-home').exists())

    def test_renewal_window_and_clock_failure(self):
        for delta, state in ((-1, 'expired'), (0, 'expired'), (1, 'refresh_due'),
                             (60000, 'refresh_due'), (60001, 'valid')):
            with self.subTest(delta=delta):
                self.save(self.primary, expires_at_ms=ENROLLMENT_NOW + delta)
                self.probe(state)
        self.probe('unknown', SNAG_TEST_ENROLLMENT_CLOCK_FAIL='1')

    def test_unsafe_or_invalid_record_holds_without_legacy_fallback(self):
        self.save(self.legacy)
        for changes in ({'kind': 'codex_token'}, {'base_url': 'https://other.invalid'},
                        {'account_id': ''}, {'refresh_token': ''}, {'access_token': 'bad token'}):
            self.save(self.primary, **changes)
            self.probe('unknown')
        for data in (b'', b'{' + TOKEN.encode(), b' ' * (96 * 1024 + 1)):
            self.primary.write_bytes(data)
            self.probe('unknown')
        self.save(self.primary)
        record = self.primary.read_bytes()
        self.primary.write_bytes(record.ljust(96 * 1024, b' '))
        self.probe('valid')
        self.save(self.primary)
        with self.primary.open('r+b') as file:
            body = file.read()
            file.seek(0)
            file.write(b'{"kind":"chatgpt",' + body[1:])
        self.probe('unknown')
        self.save(self.primary)
        self.primary.chmod(0o640)
        self.probe('unknown')
        self.primary.unlink()
        self.primary.symlink_to(self.legacy)
        self.probe('unknown')
        self.primary.unlink()
        os.link(self.legacy, self.primary)
        self.probe('unknown')
        self.primary.unlink()
        os.mkfifo(self.primary, 0o600)
        self.probe('unknown')
        self.primary.unlink()
        self.primary.mkdir(mode=0o700)
        self.probe('unknown')

    def test_wrong_directory_fd_owner_mode_and_arity(self):
        self.check_probe(self.start_probe(-1), 'unknown')
        self.save(self.primary)
        fd = os.open(self.primary, os.O_RDONLY)
        try:
            self.check_probe(self.start_probe(fd), 'unknown')
        finally:
            os.close(fd)

        self.probe('unknown', SNAG_TEST_ENROLLMENT_WRONG_UID='1')
        self.store.chmod(0o750)
        self.probe('unknown')
        self.store.chmod(0o700)
        before = self.inventory(self.store)
        fd = os.open(self.store, os.O_RDONLY | os.O_DIRECTORY)
        try:
            self.check_probe(self.start_probe(fd, extra=('--help',)), None, code=2)
        finally:
            os.close(fd)
        self.assertTrue(self.inventory(self.store) == before, 'wrong arity changed the store')

    def probe_during(self, change):
        fd = os.open(self.store, os.O_RDONLY | os.O_DIRECTORY)
        gate, peer = socket.socketpair()
        with gate, peer:
            try:
                child = self.start_probe(fd, gate=peer.fileno())
            finally:
                os.close(fd)
            peer.close()
            try:
                gate.settimeout(4)
                self.assertEqual(gate.recv(1), b'R', 'probe did not reach sample boundary')
                change()
                before = self.inventory(self.store)
                gate.sendall(b'C')
                self.check_probe(child, 'unknown')
                self.assertTrue(self.inventory(self.store) == before, 'probe changed concurrent write')
            finally:
                if child.poll() is None:
                    child.kill()
                    child.communicate(timeout=5)

    def test_observed_refresh_reenrollment_and_logout(self):
        staged = self.root / 'replacement'
        for account in ('enrollment-fixture-account', 'replacement-fixture-account'):
            self.save(self.primary)
            self.save(staged, account_id=account, access_token='rotated-fixture-access')
            self.probe_during(lambda: staged.replace(self.primary))
            self.probe('valid')
        self.probe_during(self.primary.unlink)
        self.probe('absent')

    def test_observed_preference_change_and_in_place_write(self):
        self.probe_during(lambda: self.save(self.legacy))
        self.probe('valid')
        self.probe_during(lambda: self.save(self.primary, expires_at_ms=ENROLLMENT_NOW - 1))
        self.probe('expired')

        def modify_selected():
            prior = self.primary.stat()
            self.save(self.primary, expires_at_ms=ENROLLMENT_NOW + 1)
            os.utime(self.primary, ns=(prior.st_atime_ns, prior.st_mtime_ns))

        self.probe_during(modify_selected)
        self.probe('refresh_due')

    def test_observed_directory_replacement(self):
        self.save(self.primary)

        def replace_directory():
            self.store.rename(self.root / 'retired-auth')
            self.store.mkdir(mode=0o700)

        self.probe_during(replace_directory)
        self.probe('absent')
        self.probe('valid', self.root / 'retired-auth')


if __name__ == '__main__':
    unittest.main()
