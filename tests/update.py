#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Focused real-executable updater tests; private loopback server only."""
import fcntl
import hashlib
import http.server
import json
import os
from pathlib import Path
import select
import shutil
import subprocess
import sys
import tempfile
import threading
import time

old, new, local, stable, aside, letter, letter_dev = (Path(p).resolve() for p in sys.argv[1:])
marker = b"\nsnajpagent-update-v1\nsnajpagent\nlinux-x86_64\nhttps://publisher.test\n"
assert marker in old.read_bytes() and marker in new.read_bytes()
assert marker not in local.read_bytes()
assert "0.99.2-aaaaaaa 0 https://publisher.test/latest-dev/" in subprocess.check_output([old, "--defaults"], text=True)
assert "0.99.8 1 https://publisher.test/latest/" in subprocess.check_output([stable, "--defaults"], text=True)
assert " 0 " in subprocess.check_output([local, "--defaults"], text=True)

class Handler(http.server.BaseHTTPRequestHandler):
    def log_message(self, *_):
        pass
    def do_GET(self):
        server = self.server
        with server.guard:
            server.paths.append(self.path)
        server.requested.set()
        if self.path.endswith(".json"):
            data = json.dumps(server.meta).encode()
        else:
            data = server.data
            server.binary_requested.set()
        try:
            if not server.response_ready.wait(15):
                return
            time.sleep(server.delay)
            self.send_response(200)
            self.send_header("Content-Length", str(len(data)))
            self.end_headers()
            if server.chunk_delay and not self.path.endswith(".json"):
                self.wfile.write(data[:1024]); self.wfile.flush()
                time.sleep(server.chunk_delay)
                self.wfile.write(data[1024:])
            else:
                self.wfile.write(data)
        except (BrokenPipeError, ConnectionResetError):
            pass

server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Handler)
server.daemon_threads = True
server.guard = threading.Lock()
server.requested = threading.Event()
server.binary_requested = threading.Event()
server.response_ready = threading.Event()
server.response_ready.set()
server.paths = []
url = f"http://127.0.0.1:{server.server_port}/latest-dev/snajpagent-linux-x86_64"
thread = threading.Thread(target=server.serve_forever, daemon=True)
thread.start()

# Honour TMPDIR when the environment provides it; otherwise use the
# system default so the check also runs where TMPDIR is unset.
with tempfile.TemporaryDirectory(prefix="update-", dir=os.environ.get("TMPDIR")) as root:
    root = Path(root)
    def reset(label, data=None, **changes):
        home = root / label
        home.mkdir(mode=0o700)
        executable = home / "snajpagent"
        shutil.copyfile(old, executable)
        executable.chmod(0o750)
        server.data = new.read_bytes() if data is None else data
        server.meta = dict(name="snajpagent", target="linux-x86_64", version="0.99.2-bbbbbbb",
                           url=url, sha256=hashlib.sha256(server.data).hexdigest(),
                           size=len(server.data), changelog="https://publisher.test/downloads.html#changelog")
        server.meta.update(changes)
        server.delay = server.chunk_delay = 0
        server.paths = []
        server.requested.clear(); server.binary_requested.clear()
        return executable
    def run(exe, timeout="10000"):
        result = subprocess.run([exe, url, timeout], capture_output=True, text=True, timeout=15)
        assert result.returncode == 0, result.stderr
        return result
    def unchanged(exe, result):
        assert exe.read_bytes() == old.read_bytes()
        assert "updated ===" not in result.stderr
        assert not (exe.parent / ".snajpagent.update-new").exists()
    exe = reset("success")
    # A new downloaded inode must not inherit old executable xattrs.
    attribute = "user.snajpagent-update-fixture"
    if sys.platform == "darwin":
        subprocess.run(["/usr/bin/xattr", "-w", attribute, "old-file-metadata", exe], check=True)
    else:
        os.setxattr(exe, attribute, b"old-file-metadata")
    # Startup must be visible while the updater is still waiting for its reply.
    server.response_ready.clear()
    with subprocess.Popen([exe, url, "10000"], stdout=subprocess.PIPE,
                          stderr=subprocess.PIPE, text=True) as p:
        try:
            assert select.select([p.stdout], [], [], 5)[0], "startup blocked on update reply"
            assert p.stdout.readline().strip() == "running 0.99.2-aaaaaaa"
        finally:
            server.response_ready.set()
        out, err = p.communicate(timeout=15)
    assert p.returncode == 0 and "old process still running 0.99.2-aaaaaaa" in out
    assert err.count("=== snajpagent updated ===") == 1 and "#changelog" in err
    assert exe.read_bytes() == new.read_bytes() and exe.stat().st_mode & 0o777 == 0o750
    attributes = (subprocess.check_output(["/usr/bin/xattr", exe], text=True).splitlines()
                  if sys.platform == "darwin" else os.listxattr(exe))
    assert attribute not in attributes
    assert subprocess.check_output([exe, "-V"], text=True).strip() == "0.99.2-bbbbbbb"
    result = run(exe)
    assert not result.stderr and server.paths.count(url.split(str(server.server_port), 1)[1]) == 1
    print("PASS: background startup, real self-replacement, old process survives, one banner, permissions, next launch")
    stable_url = f"http://127.0.0.1:{server.server_port}/latest/snajpagent-linux-x86_64"
    assert "0.99.8b 1 https://publisher.test/latest/" in subprocess.check_output(
        [letter, "--defaults"], text=True)
    home = root / "letter-release"
    home.mkdir(mode=0o700)
    exe = home / "snajpagent"
    shutil.copyfile(stable, exe)
    exe.chmod(0o750)
    server.data = letter.read_bytes()
    server.meta = dict(name="snajpagent", target="linux-x86_64", version="0.99.8b",
                       url=stable_url, sha256=hashlib.sha256(server.data).hexdigest(),
                       size=len(server.data), changelog="https://publisher.test/downloads.html#changelog")
    result = subprocess.run([exe, stable_url, "10000"], capture_output=True, text=True, timeout=15)
    assert result.returncode == 0 and "=== snajpagent updated ===" in result.stderr, result.stderr
    assert exe.read_bytes() == letter.read_bytes()
    assert subprocess.check_output([exe, "-V"], text=True).strip() == "0.99.8b"
    server.data = stable.read_bytes()
    server.meta.update(version="0.99.8", sha256=hashlib.sha256(server.data).hexdigest(),
                       size=len(server.data))
    result = subprocess.run([exe, stable_url, "10000"], capture_output=True, text=True, timeout=15)
    assert result.returncode == 0 and "updated ===" not in result.stderr
    assert exe.read_bytes() == letter.read_bytes()
    print("PASS: stable 0.99.8 upgrades to 0.99.8b; letter release does not downgrade")
    home = root / "letter-development"
    home.mkdir(mode=0o700)
    exe = home / "snajpagent"
    shutil.copyfile(old, exe)
    exe.chmod(0o750)
    server.data = letter_dev.read_bytes()
    server.meta.update(version="0.99.8b-ccccccc", url=url,
                       sha256=hashlib.sha256(server.data).hexdigest(), size=len(server.data))
    result = run(exe)
    assert "=== snajpagent updated ===" in result.stderr, result.stderr
    assert exe.read_bytes() == letter_dev.read_bytes()
    server.data = letter.read_bytes()
    server.meta.update(version="0.99.8b", url=stable_url,
                       sha256=hashlib.sha256(server.data).hexdigest(), size=len(server.data))
    result = subprocess.run([exe, stable_url, "10000"], capture_output=True, text=True, timeout=15)
    assert result.returncode == 0 and "=== snajpagent updated ===" in result.stderr, result.stderr
    assert exe.read_bytes() == letter.read_bytes()
    server.data = letter_dev.read_bytes()
    server.meta.update(version="0.99.8b-ccccccc", url=url,
                       sha256=hashlib.sha256(server.data).hexdigest(), size=len(server.data))
    result = run(exe)
    assert "updated ===" not in result.stderr and exe.read_bytes() == letter.read_bytes()
    print("PASS: letter-suffixed development updates and stable promotion without stable downgrade")
    for label, changes in [
        ("hash", dict(sha256="0" * 64)), ("size", dict(size=len(new.read_bytes()) + 1)),
        ("target", dict(target="windows-arm64")), ("name", dict(name="other")),
        ("old-version", dict(version="0.99.1")), ("same-version", dict(version="0.99.2-aaaaaaa")),
        ("version-invalid", dict(version="broken")), ("insecure", dict(url="http://example.com/update")),
    ]:
        exe = reset(label, **changes); unchanged(exe, run(exe))
    for index, bad in enumerate(["+0.99.2", "-1.99.2", "0.99.+2", "00.99.2", "0.99.2-a",
                                 "4294967296.99.2", "9" * 80 + ".1.2", "0.99.2-deadbeef-dirty"]):
        exe = reset(f"bad-version-{index}", version=bad); unchanged(exe, run(exe))
    for label, data in [("identity", new.read_bytes().replace(b"linux-x86_64", b"wrong-target")),
                        ("publisher", new.read_bytes().replace(b"https://publisher.test", b"https://wrongpubr.test"))]:
        exe = reset(label, data=data); unchanged(exe, run(exe))
    print("PASS: integrity, size, publisher/target, version and HTTPS failures leave executable intact")
    exe = reset("stop-banner")
    result = subprocess.run([exe, url, "10000"], capture_output=True, text=True,
                            env=dict(os.environ, SNAJPAGENT_TEST_STOP_BANNER="1"), timeout=15)
    assert result.returncode == 0 and result.stderr.count("updated ===") == 1
    assert exe.read_bytes() == new.read_bytes()
    exe = reset("cancel"); server.delay = 1
    unchanged(exe, run(exe, "30"))
    time.sleep(1.1)
    exe = reset("concurrent"); server.delay = 0.2
    p = subprocess.Popen([exe, url, "10000"], stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    assert server.requested.wait(3)
    q = subprocess.Popen([exe, url, "10000"], stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    po, pe = p.communicate(timeout=15); qo, qe = q.communicate(timeout=15)
    assert p.returncode == q.returncode == 0 and (pe + qe).count("updated ===") == 1
    assert len(server.paths) == 2
    exe = reset("killed"); server.chunk_delay = 1
    p = subprocess.Popen([exe, url, "10000"], stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
    assert server.binary_requested.wait(3)
    p.kill(); p.communicate(timeout=3)
    assert exe.read_bytes() == old.read_bytes()
    server.chunk_delay = 0
    result = run(exe)
    assert "updated ===" in result.stderr and exe.read_bytes() == new.read_bytes()
    print("PASS: cancellation, concurrent instances and recovery after interrupted download")
    exe = reset("aside")
    shutil.copyfile(aside, exe)
    result = run(exe)
    assert "updated ===" in result.stderr and exe.read_bytes() == new.read_bytes()
    backup = exe.parent / ".snajpagent.update-old.exe"
    assert backup.read_bytes() == aside.read_bytes()
    exe = reset("aside-crash")
    shutil.copyfile(aside, exe)
    result = subprocess.run([exe, url, "10000"], capture_output=True,
                            env=dict(os.environ, SNAJPAGENT_TEST_RENAME_CRASH="1"), timeout=10)
    assert result.returncode == 79 and not exe.exists()
    backup = exe.parent / ".snajpagent.update-old.exe"
    assert backup.read_bytes() == aside.read_bytes()
    with (exe.parent / ".snajpagent.update-lock").open("a") as lock:
        fcntl.lockf(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
        result = run(backup)
        assert not result.stderr and not exe.exists() and backup.exists()
    result = run(backup)
    assert not result.stderr and exe.read_bytes() == aside.read_bytes()
    result = run(exe)
    assert "updated ===" in result.stderr and exe.read_bytes() == new.read_bytes()
    print("PASS: rename-aside replacement and recovery after interrupted installation")
    exe = reset("local")
    shutil.copyfile(local, exe)
    result = run(exe)
    assert not result.stderr and not server.paths
    print("PASS: ordinary local build has no updater traffic")
server.shutdown(); server.server_close(); thread.join()
