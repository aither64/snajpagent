#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Exercise the inherited classic terminal stream with a disposable SA/5 peer."""

import fcntl
import os
import pty
import select
import socket
import struct
import subprocess
import sys
import tempfile
import termios
import time
import unittest
from pathlib import Path


BINARY = Path(sys.argv[1] if len(sys.argv) > 1 else "./snajpagent").resolve()
PRIVATE = "--internal-session-attach-fd"
GEOMETRY = struct.pack("<HH", 33, 91)
TERM = "xterm-256color"
BUSY = b"session already has a terminal or attachment reservation"
# Place the passed socket at the same fixed position as Go's ExtraFiles[0].
EXEC = """
import os, sys
fd = int(sys.argv[1])
if fd >= 0:
    if fd != 3:
        os.dup2(fd, 3)
        os.close(fd)
    os.set_inheritable(3, True)
else:
    try:
        os.close(3)
    except OSError:
        pass
os.execve(sys.argv[2], sys.argv[2:], os.environ)
"""


class InheritedAttachTests(unittest.TestCase):
    def setUp(self):
        staging = tempfile.TemporaryDirectory(prefix="snag-attach-")
        self.addCleanup(staging.cleanup)
        self.root = Path(staging.name).resolve()
        self.home = self.root / "home"
        self.home.mkdir(mode=0o700)
        self.master, self.slave = pty.openpty()
        self.addCleanup(os.close, self.master)
        self.addCleanup(os.close, self.slave)
        fcntl.ioctl(self.slave, termios.TIOCSWINSZ, GEOMETRY + b"\0" * 4)
        self.original = termios.tcgetattr(self.slave)

    def tearDown(self):
        self.assertEqual(termios.tcgetattr(self.slave), self.original)
        self.assertEqual(list(self.home.iterdir()), [])
        self.assertEqual(list(self.root.iterdir()), [self.home])

    def connected_peer(self):
        # Unlink the real pathname before exec. Reopening or reconnecting would fail.
        pathname = self.root / "terminal.sock"
        with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as listener:
            listener.bind(str(pathname))
            listener.listen(1)
            child_end = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
            self.addCleanup(child_end.close)
            child_end.connect(str(pathname))
            peer, _ = listener.accept()
        pathname.unlink()
        self.addCleanup(peer.close)
        peer.settimeout(5)
        return child_end, peer

    def start(self, fd=-1, *, args=(PRIVATE,), term=TERM, locale="C.UTF-8", tty=True):
        env = {"HOME": str(self.home), "TERM": term, "LC_ALL": locale}
        if "LOCALE_ARCHIVE" in os.environ:
            env["LOCALE_ARCHIVE"] = os.environ["LOCALE_ARCHIVE"]
        child = subprocess.Popen(
            [sys.executable, "-c", EXEC, str(fd), str(BINARY), *args],
            env=env, cwd=self.root, pass_fds=(fd,) if fd >= 0 else (),
            stdin=self.slave, stdout=self.slave,
            stderr=self.slave if tty else subprocess.PIPE)
        self.addCleanup(self.reap_on_failure, child)
        return child

    def reap_on_failure(self, child):
        if child.poll() is None:
            child.kill()
        child.wait(timeout=5)
        if child.stderr is not None:
            child.stderr.close()

    def start_connected(self, **options):
        child_end, peer = self.connected_peer()
        child = self.start(child_end.fileno(), **options)
        child_end.close()
        return child, peer

    def exact(self, peer, size):
        received = bytearray()
        while len(received) < size:
            part = peer.recv(size - len(received))
            self.assertTrue(part, bytes(received))
            received.extend(part)
        return bytes(received)

    def receive(self, peer):
        header = self.exact(peer, 8)
        self.assertEqual(header[:3], b"SA\x05")
        size, = struct.unpack("<I", header[4:])
        self.assertLessEqual(size, 16384)
        return header[3], self.exact(peer, size)

    def send(self, peer, kind, payload=b""):
        peer.sendall(b"SA\x05" + bytes([kind]) + struct.pack("<I", len(payload)) + payload)

    def screen(self, marker):
        until = time.monotonic() + 5
        output = bytearray()
        while marker not in output:
            remaining = max(0, until - time.monotonic())
            ready, _, _ = select.select([self.master], [], [], remaining)
            self.assertTrue(ready, bytes(output))
            output.extend(os.read(self.master, 4096))
        return bytes(output)

    def bind(self, peer):
        self.assertEqual(self.receive(peer), (1, b""))
        self.send(peer, 2)
        profile = TERM.encode().ljust(256, b"\0") + b"\0" * 768
        self.assertEqual(self.receive(peer), (3, GEOMETRY + profile))
        self.send(peer, 2)
        self.assertEqual(self.receive(peer), (14, b""))
        self.assertEqual(self.receive(peer), (6, GEOMETRY))

    def test_same_stream_attach_display_input_and_detach(self):
        child, peer = self.start_connected()
        self.bind(peer)
        screen = "managed terminal ✓".encode()
        self.send(peer, 5, screen)
        self.assertEqual(self.receive(peer), (13, struct.pack("<H", len(screen))))
        self.screen(screen)
        self.assertEqual(os.write(self.master, b"/s d\r"), 5)
        self.assertEqual(self.receive(peer), (4, b"/s d\r"))
        self.send(peer, 7)
        self.assertEqual(child.wait(timeout=5), 0)
        self.assertEqual(peer.recv(1), b"")

    def test_busy_closes_without_replacing_or_submitting(self):
        child, peer = self.start_connected()
        self.assertEqual(self.receive(peer), (1, b""))
        os.write(self.master, b"y\rprivate queued keys\r")
        self.send(peer, 10, BUSY)
        self.assertEqual(peer.recv(1), b"")
        self.assertEqual(child.wait(timeout=5), 3)
        self.assertNotIn(b"Move it to this terminal", self.screen(BUSY))

    def test_commit_refusal_and_eof_end_the_attempt(self):
        child, peer = self.start_connected()
        self.assertEqual(self.receive(peer), (1, b""))
        self.send(peer, 2)
        self.assertEqual(self.receive(peer)[0], 3)
        self.send(peer, 10, b"fixture refuses commit")
        self.assertEqual(peer.recv(1), b"")
        self.assertEqual(child.wait(timeout=5), 3)
        self.screen(b"fixture refuses commit")
        child, peer = self.start_connected()
        self.assertEqual(self.receive(peer), (1, b""))
        peer.close()
        self.assertEqual(child.wait(timeout=5), 3)

    def test_bound_peer_cannot_switch_or_start_another_handshake(self):
        for kind, payload in ((9, b"0" * 32), (11, b"")):
            with self.subTest(kind=kind):
                child, peer = self.start_connected()
                self.bind(peer)
                self.send(peer, kind, payload)
                self.assertEqual(child.wait(timeout=5), 3)
                self.assertEqual(peer.recv(1), b"")

    def test_fd_shape_validation(self):
        child = self.start()
        self.assertEqual(child.wait(timeout=5), 3)
        self.screen(b"fd 3 must be a connected Unix stream")
        with open(os.devnull, "rb") as file:
            self.assertEqual(self.start(file.fileno()).wait(timeout=5), 3)
        with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as unconnected:
            self.assertEqual(self.start(unconnected.fileno()).wait(timeout=5), 3)
        datagram, other_end = socket.socketpair(socket.AF_UNIX, socket.SOCK_DGRAM)
        with datagram, other_end:
            self.assertEqual(self.start(datagram.fileno()).wait(timeout=5), 3)

    def test_args_and_terminal_preflight_close_fd_without_wire(self):
        for options, status in (
            ({"args": (PRIVATE, "--attach")}, 2),
            ({"term": "dumb"}, 3),
            ({"locale": "C"}, 3),
            ({"tty": False}, 3),
        ):
            with self.subTest(options=options):
                child, peer = self.start_connected(**options)
                self.assertEqual(child.wait(timeout=5), status)
                self.assertEqual(peer.recv(1), b"")


if __name__ == "__main__":
    if not sys.platform.startswith("linux"):
        sys.exit("inherited attach fixture requires Linux")
    unittest.main(argv=[sys.argv[0]])
