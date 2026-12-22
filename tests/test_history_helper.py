#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Verify private history using synthetic native journals and loopback transport."""
from datetime import datetime, timezone
import fcntl
import hashlib
import json
import os
import pty
import resource
import select
import signal
import shutil
import socket
import struct
import subprocess
import sys
import tempfile
import termios
import threading
import time
import unittest
import uuid
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

from store_history import READER, journal_frames, read_boundary, read_events
from test_provider_https import event
from test_remote_terminal import RemoteProcess
from test_session_view import BINARY, View, exact
from tmux_terminal import FakeResponses, write_irc_config


TRANSPORT = Path(__file__).resolve().with_name("snajpagent-transport")


def event_timestamp(event):
    seconds, fraction = divmod(event["time_ms"], 1000)
    stamp = datetime.fromtimestamp(seconds, timezone.utc).replace(microsecond=fraction * 1000)
    return stamp.isoformat(timespec="milliseconds").replace("+00:00", "Z")


MANAGED_FRONTEND_CUSTODIAN = r"""
import ctypes
import fcntl
import os
import select
import signal
import socket
import struct
import sys
import termios
import time

control_fd, status_fd, report_fd, auxiliary_fd, write_fault, status_fault = \
    map(int, sys.argv[1:7])
irc_fd = int(os.environ.pop("SNAG_TEST_IRC_FD", "-1"))
seed_fd = int(os.environ.pop("SNAG_TEST_SEED_FD", "-1"))
tools = list(map(int, os.environ.pop("SNAG_TEST_TOOL_FDS", "").split()))
first_free = 7 + len(tools)
binary = sys.argv[7]
arguments = sys.argv[7:]
if ctypes.CDLL(None, use_errno=True).prctl(36, 1, 0, 0, 0) != 0:
    os._exit(71)
control = socket.socket(fileno=control_fd)
status = socket.socket(fileno=status_fd)
front = os.fork()
if front == 0:
    control.close()
    status.close()
    try:
        os.setsid()
        fcntl.ioctl(0, termios.TIOCSCTTY, 0)
        if write_fault:
            signal.signal(signal.SIGXFSZ, signal.SIG_IGN)
        report_copy = (fcntl.fcntl(report_fd, fcntl.F_DUPFD_CLOEXEC, first_free)
                       if report_fd >= 0 else -1)
        auxiliary_copy = (fcntl.fcntl(auxiliary_fd, fcntl.F_DUPFD_CLOEXEC, first_free)
                          if auxiliary_fd >= 0 else -1)
        irc_copy = fcntl.fcntl(irc_fd, fcntl.F_DUPFD_CLOEXEC, first_free) if irc_fd >= 0 else -1
        seed_copy = fcntl.fcntl(seed_fd, fcntl.F_DUPFD_CLOEXEC, first_free) if seed_fd >= 0 else -1
        copies = [fcntl.fcntl(fd, fcntl.F_DUPFD_CLOEXEC, first_free) for fd in tools]
        if report_fd >= 0:
            os.dup2(report_copy, 3)
        if auxiliary_fd >= 0:
            os.dup2(auxiliary_copy, 4)
        targets = {3} if report_fd >= 0 else set()
        if auxiliary_fd >= 0:
            targets.add(4)
        if irc_fd >= 0:
            os.dup2(irc_copy, 5)
            targets.add(5)
        if seed_fd >= 0:
            os.dup2(seed_copy, 6)
            targets.add(6)
        for target, fd in enumerate(copies, 7):
            os.dup2(fd, target)
            targets.add(target)
        for descriptor in {report_fd, auxiliary_fd, irc_fd, seed_fd, *tools, *copies,
                           report_copy, auxiliary_copy, irc_copy, seed_copy}:
            if descriptor >= 0 and descriptor not in targets:
                os.close(descriptor)
        os.execv(binary, arguments)
    except BaseException:
        os._exit(127)
if report_fd >= 0:
    os.close(report_fd)
if auxiliary_fd >= 0:
    os.close(auxiliary_fd)
if irc_fd >= 0:
    os.close(irc_fd)
if seed_fd >= 0:
    os.close(seed_fd)
for fd in set(tools):
    os.close(fd)
null = os.open(os.devnull, os.O_RDWR)
for descriptor in (0, 1, 2):
    os.dup2(null, descriptor)
if null > 2:
    os.close(null)

def send_status(message):
    try:
        status.send(message)
        return True
    except OSError:
        return False


def exit_status(value):
    if os.WIFEXITED(value):
        return os.WEXITSTATUS(value)
    return -os.WTERMSIG(value)


def report_exit(value):
    return send_status(struct.pack("<ci", b"S", exit_status(value)))


if status_fault == 1:
    control.recv(1)
closing = not send_status(struct.pack("<cI", b"P", front))


front_reaped = False
while not front_reaped and not closing:
    waited, value = os.waitpid(front, os.WNOHANG)
    if waited:
        front_reaped = True
        if status_fault == 2:
            control.recv(1)
        closing = not report_exit(value)
        break
    if select.select([control], [], [], .02)[0]:
        control.recv(1)
        closing = True
while front_reaped and not closing:
    if select.select([control], [], [], None)[0]:
        control.recv(1)
        closing = True

handles = {}
deadline = time.monotonic() + 8
force_at = time.monotonic() + 3
children = f"/proc/self/task/{os.getpid()}/children"
while True:
    no_children = False
    while True:
        try:
            child, value = os.waitpid(-1, os.WNOHANG)
        except ChildProcessError:
            no_children = True
            break
        if not child:
            break
        if child == front and not front_reaped:
            front_reaped = True
            report_exit(value)
        handle = handles.pop(child, None)
        if handle is not None:
            os.close(handle)
    if no_children:
        break
    with open(children) as source:
        pending = [int(value) for value in source.read().split()]
    if not pending:
        if time.monotonic() >= deadline:
            os._exit(72)
        continue
    for child in pending:
        if child not in handles:
            try:
                handles[child] = os.pidfd_open(child)
            except ProcessLookupError:
                continue
        try:
            signal.pidfd_send_signal(handles[child],
                signal.SIGKILL if time.monotonic() >= force_at else signal.SIGTERM)
        except ProcessLookupError:
            pass
    if time.monotonic() >= deadline:
        os._exit(72)
    live = [handle for handle in handles.values()
            if not select.select([handle], [], [], 0)[0]]
    if live:
        select.select(live, [], [], .02)
for handle in handles.values():
    os.close(handle)
control.close()
status.close()
"""


class ManagedFrontend:
    """Proxy one launch through a dedicated child subreaper."""

    def __init__(self, process, control, status):
        self.process = process
        self.control = control
        self.status = status
        self.status.settimeout(8)
        message = self.status.recv(5)
        if len(message) != 5 or message[:1] != b"P":
            raise RuntimeError("managed fixture custodian did not report its child")
        self.pid, = struct.unpack("<I", message[1:])
        self.status.settimeout(None)
        self.returncode = None
        self.closed = False

    def wait(self, timeout=None):
        if self.returncode is not None:
            return self.returncode
        ready = select.select([self.status], [], [], timeout)[0]
        if not ready:
            raise subprocess.TimeoutExpired(self.process.args, timeout)
        message = self.status.recv(5)
        if len(message) != 5 or message[:1] != b"S":
            raise RuntimeError("managed fixture custodian sent an invalid status")
        self.returncode, = struct.unpack("<i", message[1:])
        return self.returncode

    def poll(self):
        if self.returncode is not None or not select.select([self.status], [], [], 0)[0]:
            return self.returncode
        return self.wait(0)

    def close(self):
        if self.closed:
            return
        self.closed = True
        try:
            self.control.send(b"x")
        except (BrokenPipeError, OSError):
            pass
        finally:
            self.control.close()
        status = self.process.wait(timeout=12)
        self.status.close()
        if status != 0:
            raise AssertionError(f"managed fixture custodian failed with status {status}")


class HelperTests(unittest.TestCase):
    def setUp(self):
        self.seed()

    def seed(self, forward=False):
        staging = tempfile.TemporaryDirectory(prefix="snag-history-helper-")
        self.addCleanup(staging.cleanup)
        self.root = Path(staging.name).resolve()
        self.dotdir = self.root / "state"
        env = {"SNAG_TEST_FORWARD_HISTORY": "1"} if forward else {}
        seed = subprocess.run(
            [str(READER), "--seed-history-helper", str(self.dotdir), str(self.root)],
            env=env, text=True, capture_output=True, timeout=15)
        self.assertEqual(seed.returncode, 0, seed.stderr)
        self.session = seed.stdout.strip()
        self.cuts = {}
        for line in seed.stderr.splitlines():
            cut = json.loads(line)
            self.cuts[cut.pop("name")] = cut
        self.directory = self.dotdir / "sessions" / self.session
        self.journal = self.directory / "journal.bin"
        self.bound = read_boundary(self.journal)

    def command(self, mode, session=None, dotdir=None):
        return [str(BINARY), "--internal-history-v1", str(dotdir or self.dotdir),
                session or self.session, mode]

    def test_recovery_interval_requires_an_actual_boundary(self):
        bound = self.bound
        self.assertGreater(bound["seq"], 2)
        identify = ProtectedHistoryTests.file_identity
        interval = {"version": 1, "operation": "1" * 32, "predecessor": "2" * 32,
                    "config_sha256": "3" * 64, "boundary": bound}
        request = dict(watermark=bound, through=bound["seq"], before=0, turns=1,
                       instance="4" * 32, initial=dict(seq=2, id="5" * 32),
                       directory=identify(self.directory), journal=identify(self.journal),
                       interval=interval)
        invalid = (
            dict(request, interval=dict(interval, version=2)),
            dict(request, interval=dict(interval, extra=True)),
            dict(request, interval=dict(interval, predecessor=request["instance"])),
            dict(request, interval=dict(interval, config_sha256="A" * 64)),
            dict(request, startup={}),
            dict(request, before=bound["seq"] - 1),
            dict(request, through=bound["seq"] - 1),
            dict(request, live=1),
            dict(request, snapshot=3),
        )
        duplicate = json.dumps(request).replace('"version": 1', '"version": 1, "version": 1')
        frames = [json.dumps(frame) for frame in invalid] + [duplicate, json.dumps(request)]
        inventory = self.file_inventory()
        check = subprocess.run(
            self.command("protected"), cwd=self.root, env={"HOME": str(self.root)},
            input="\n".join(frames) + "\n", text=True, capture_output=True, timeout=15)
        self.assertEqual(check.returncode, 0)
        ready, *replies = map(json.loads, check.stdout.splitlines())
        self.assertEqual(ready, {"type": "protected_ready", "session": self.session})
        self.assertEqual(replies[:-1], [dict(type="error", code="invalid")] * (len(invalid) + 1))
        self.assertEqual(replies[-1]["type"], "coverage_hold")
        self.assertEqual(replies[-1]["rows"], [])
        self.assertEqual(self.file_inventory(), inventory)

    @unittest.skipUnless(os.environ.get("SNAG_TEST_RECOVERY_INTERVAL_FIXTURES"),
                         "requires the paired recovery codec fixture")
    def test_recovery_interval_requires_the_predecessors_closed_lead_receipt(self):
        fixture = Path(os.environ["SNAG_TEST_RECOVERY_INTERVAL_FIXTURES"])
        cases = json.loads((fixture / "cases.json").read_bytes())
        self.assertEqual({case["case"] for case in cases}, {
            "exact", "crossed-instance", "crossed-close", "intervening-record"})
        for case in cases:
            with self.subTest(case=case["case"]):
                state = self.root / case["case"] / "state"
                session = case["session"]
                directory = state / "sessions" / session
                directory.mkdir(mode=0o700, parents=True)
                state.chmod(0o700)
                directory.parent.chmod(0o700)
                original = fixture / case["case"] / "state" / "sessions" / session
                names = ("journal.bin", "history.idx")
                contents = [(original / name).read_bytes() for name in names]
                for name, content in zip(names, contents):
                    path = directory / name
                    path.write_bytes(content)
                    path.chmod(0o600)
                identify = ProtectedHistoryTests.file_identity
                bound = case["interval"]["boundary"]
                request = dict(turns=1, instance=case["instance"], initial=case["origin"],
                               watermark=bound, through=bound["seq"], before=0,
                               directory=identify(directory), journal=identify(directory / names[0]),
                               interval=case["interval"])
                result = subprocess.run(self.command("protected", session, state), cwd=self.root,
                    env={"HOME": str(self.root)}, input=json.dumps(request) + "\n",
                    text=True, capture_output=True, timeout=15)
                self.assertEqual(result.returncode, 0)
                ready, reply = map(json.loads, result.stdout.splitlines())
                self.assertEqual(ready, dict(type="protected_ready", session=session))
                if case["case"] == "exact":
                    self.assertEqual(reply, dict(type="protected_interval_page", session=session,
                        request=request, page_watermark=bound, rows=[], proofs=[], gap=True,
                        next_before=0, more=False))
                else:
                    self.assertEqual(reply.get("type"), "coverage_hold")
                    self.assertEqual(reply.get("rows"), [])
                self.assertEqual([(directory / name).read_bytes() for name in names], contents)

    @unittest.skipUnless(os.environ.get("SNAG_TEST_RELEASED_INTERVAL_FIXTURES"),
                         "requires paired later-owner recovery codec fixtures")
    def test_released_interval_verifies_each_owner_cut(self):
        fixture = Path(os.environ["SNAG_TEST_RELEASED_INTERVAL_FIXTURES"])
        cases = json.loads((fixture / "cases.json").read_bytes())
        self.assertEqual({case["role"] for case in cases}, {"lead", "startup"})
        for case in cases:
            with self.subTest(role=case["role"]):
                session = case["session"]
                state = self.root / case["role"] / "state"
                directory = state / "sessions" / session
                directory.mkdir(mode=0o700, parents=True)
                state.chmod(0o700)
                directory.parent.chmod(0o700)
                files = {}
                for name in ("journal.bin", "history.idx"):
                    data = (fixture / case["role"] / name).read_bytes()
                    path = directory / name
                    path.write_bytes(data)
                    path.chmod(0o600)
                    files[path] = data
                identify = ProtectedHistoryTests.file_identity
                request = dict(case["request"], directory=identify(directory),
                               journal=identify(directory / "journal.bin"))
                interval = request["interval"]
                prior = interval["prior"]
                self.assertGreater(len(prior), 2)
                self.assertEqual(prior[0]["through"], prior[1]["through"])

                def read(*frames):
                    result = subprocess.run(self.command("protected", session, state), cwd=self.root,
                        env={"HOME": str(self.root)}, input="".join(json.dumps(f) + "\n" for f in frames),
                        text=True, capture_output=True, timeout=15)
                    self.assertEqual(result.returncode, 0)
                    ready, *replies = map(json.loads, result.stdout.splitlines())
                    self.assertEqual(ready, dict(type="protected_ready", session=session))
                    return replies

                newest, = read(request)
                self.assertEqual(newest.get("type"), "protected_interval_page")
                self.assertTrue(newest.get("more"))
                older_request = dict(request, before=newest["next_before"])
                newest, older = read(request, older_request)
                for page, offered in ((newest, request), (older, older_request)):
                    self.assertEqual(page["type"], "protected_interval_page")
                    self.assertEqual(page["request"], offered)
                    self.assertEqual(page["page_watermark"], request["watermark"])
                    self.assertIs(page["gap"], True)
                self.assertEqual([len(page["rows"]) for page in (newest, older)], [100, 2])
                owners = [proof["instance"] for proof in older["proofs"] + newest["proofs"]]
                self.assertEqual(owners, case["owners"])
                self.assertFalse(older["more"])
                self.assertEqual(older["next_before"], 0)

                wrong_first = [dict(prior[0], instance="c" * 32), *prior[1:]]
                crossed = [*prior[:-1], dict(prior[-1], instance="d" * 32)]
                broken_cut = [*prior[:-1], dict(prior[-1],
                    through=dict(prior[-1]["through"], sha256="0" * 64))]
                open_cut = [*prior[:-1], dict(prior[-1], through=case["open_cut"])]
                for cuts in (wrong_first, crossed, broken_cut, open_cut):
                    denied, = read(dict(request, interval=dict(interval, prior=cuts)))
                    self.assertEqual(denied.get("type"), "coverage_hold")
                    self.assertEqual(denied.get("rows"), [])
                for cuts in ([prior[0], prior[0], *prior[2:]], []):
                    self.assertEqual(read(dict(request, interval=dict(interval, prior=cuts))),
                                     [dict(type="error", code="invalid")])
                old = dict(interval, version=1)
                del old["prior"]
                denied, = read(dict(request, interval=old))
                self.assertEqual(denied.get("type"), "coverage_hold")
                denied, = read(dict(request, before=interval["boundary"]["seq"]))
                self.assertEqual(denied, dict(type="error", code="invalid"))
                self.assertEqual({path: path.read_bytes() for path in files}, files)

    @unittest.skipUnless(os.environ.get("SNAG_TEST_RELEASED_COMPACTED_FIXTURES"),
                         "requires the managed writer's stopped pre-B compaction fixture")
    def test_released_interval_retains_pre_boundary_compaction_id(self):
        fixtures = Path(os.environ["SNAG_TEST_RELEASED_COMPACTED_FIXTURES"])
        for role in ("lead", "startup"):
            prior = None
            for version in (1, 2):
                with self.subTest(role=role, version=version):
                    source = fixtures / f"{role}-{version}"
                    cut = json.loads((source / "cut.json").read_bytes())
                    issuer = prior
                    prior = dict(instance=cut["instance"], through=cut["watermark"])
                    session = cut["session"]
                    state = self.root / f"{role}-{version}" / "state"
                    directory = state / "sessions" / session
                    directory.mkdir(mode=0o700, parents=True)
                    state.chmod(0o700)
                    directory.parent.chmod(0o700)
                    files = {name: (source / name).read_bytes() for name in ("journal.bin", "history.idx")}
                    for name, data in files.items():
                        path = directory / name
                        path.write_bytes(data)
                        path.chmod(0o600)

                    context = cut["context"]
                    boundary = context["boundary"]["seq"]
                    begin = next(event for event in cut["proofs"]
                                 if event["type"] == "response_started" and event["seq"] > boundary)
                    if role == "lead":
                        completed = [event for event in cut["proofs"]
                                     if event["type"] == "compaction_completed" and event["seq"] < boundary]
                        self.assertTrue(completed)
                        self.assertIsNotNone(completed[-1]["id"])
                        self.assertEqual(begin["id"], completed[-1]["id"])
                    interval = {key: context[key] for key in ("operation", "predecessor", "config_sha256", "boundary")}
                    interval["version"] = version
                    if issuer is not None:
                        interval["prior"] = [issuer]
                        self.assertNotEqual(cut["instance"], issuer["instance"])
                    identify = ProtectedHistoryTests.file_identity
                    frame = dict(turns=1, instance=cut["instance"], directory=identify(directory),
                                 journal=identify(directory / "journal.bin"), **cut["role"],
                                 watermark=cut["watermark"], through=cut["watermark"]["seq"],
                                 before=0, interval=interval)

                    def read(request):
                        result = subprocess.run(self.command("protected", session, state), cwd=self.root,
                            env={"HOME": str(self.root)}, input=json.dumps(request) + "\n", text=True,
                            capture_output=True, timeout=15)
                        self.assertEqual(result.returncode, 0)
                        ready, reply = map(json.loads, result.stdout.splitlines())
                        self.assertEqual(ready, dict(type="protected_ready", session=session))
                        return reply

                    reply = read(frame)
                    self.assertEqual(reply.get("type"), "protected_interval_page")
                    self.assertEqual(reply["request"], frame)
                    self.assertEqual(reply["page_watermark"], cut["watermark"])
                    self.assertIs(reply["gap"], True)
                    self.assertFalse(reply["more"])
                    first = [row for row in reply["rows"] if row["id"] == begin["response"] + "/0"]
                    self.assertEqual([(row["role"], row["text"]) for row in first],
                                     [("assistant", "Fresh context completion.")])
                    self.assertNotIn("fixture-opaque-summary", json.dumps(reply["rows"]))
                    self.assertTrue(all(proof["start"] > boundary for proof in reply["proofs"]))
                    owners = {cut["instance"]}
                    if issuer is not None:
                        owners.add(issuer["instance"])
                        crossed = dict(interval, prior=[dict(issuer, instance="e" * 32)])
                        refused_frame = dict(frame, interval=crossed)
                    else:
                        refused_frame = dict(frame, instance="e" * 32)
                    self.assertEqual({proof["instance"] for proof in reply["proofs"]}, owners)
                    refused = read(refused_frame)
                    self.assertEqual(refused.get("type"), "coverage_hold")
                    self.assertEqual(refused.get("rows"), [])
                    self.assertEqual({name: (directory / name).read_bytes() for name in files}, files)

    @unittest.skipUnless(os.environ.get("SNAG_TEST_STREAMED_INTERVAL_FIXTURES"),
                         "requires multi-slice released interval codec fixtures")
    def test_streamed_interval_keeps_complete_chain_through_older(self):
        fixture = Path(os.environ["SNAG_TEST_STREAMED_INTERVAL_FIXTURES"])
        cases = json.loads((fixture / "cases.json").read_bytes())
        self.assertEqual({case["role"] for case in cases}, {"lead", "startup"})

        def compact(value):
            return json.dumps(value, separators=(",", ":")).encode() + b"\n"

        for case in cases:
            with self.subTest(role=case["role"]):
                session = case["session"]
                state = self.root / case["role"] / "state"
                directory = state / "sessions" / session
                directory.mkdir(mode=0o700, parents=True)
                state.chmod(0o700)
                directory.parent.chmod(0o700)
                files = {}
                for name in ("journal.bin", "history.idx"):
                    path = directory / name
                    files[path] = (fixture / case["role"] / name).read_bytes()
                    path.write_bytes(files[path])
                    path.chmod(0o600)
                identify = ProtectedHistoryTests.file_identity
                request = dict(case["request"], directory=identify(directory),
                               journal=identify(directory / "journal.bin"))
                interval = dict(request["interval"])
                prior = interval.pop("prior")
                prior = [dict(instance=row["instance"], through={
                    key: row["through"][key] for key in ("seq", "end", "sha256")})
                    for row in prior]

                def read(*frames):
                    result = subprocess.run(self.command("protected", session, state), cwd=self.root,
                        env={"HOME": str(self.root)}, input=b"".join(map(compact, frames)),
                        capture_output=True, timeout=15)
                    self.assertEqual(result.returncode, 0)
                    ready, *replies = map(json.loads, result.stdout.splitlines())
                    self.assertEqual(ready, dict(type="protected_ready", session=session))
                    return replies

                length_for = lambda count: len(compact(dict(request, before=request["through"],
                                                            interval=dict(interval, prior=prior[:count]))))
                fitting = max(count for count in range(len(prior)) if length_for(count) <= 4096)
                self.assertGreater(fitting, 2)
                self.assertGreater(length_for(fitting + 1), 4096)
                last_v2 = dict(request, interval=dict(interval, prior=prior[:fitting]))
                v2_pages = read(*[last_v2] * 4)
                self.assertEqual(v2_pages[0]["type"], "protected_progress")
                v2_newest = v2_pages[-1]
                self.assertEqual(v2_newest["type"], "protected_interval_page")
                self.assertTrue(v2_newest["more"])

                def streamed(chain):
                    sha = hashlib.sha256(b"".join(map(compact, chain))).hexdigest()
                    return dict(request, interval=dict(interval, version=3,
                                                       prior_count=len(chain), prior_sha256=sha))

                for chain in (prior[:fitting + 1], prior):
                    header = streamed(chain)
                    older = dict(header, before=v2_newest["next_before"])
                    replies = read(header, *chain, *[header] * 4, older)
                    self.assertEqual(replies[0], dict(type="protected_interval_prior_ready",
                                                      session=session, request=header))
                    self.assertEqual(replies[1:len(chain) + 1], [
                        dict(type="protected_interval_prior_ack", session=session, index=i)
                        for i in range(1, len(chain) + 1)])
                    pages = replies[len(chain) + 1:]
                    self.assertEqual(pages[0]["type"], "protected_progress")
                    self.assertEqual(pages[0]["rows"], [])
                    self.assertEqual(pages[0]["request"], header)
                    self.assertEqual([len(page["rows"]) for page in pages[-2:]], [100, 2])
                    self.assertEqual([page["request"] for page in pages[-2:]], [header, older])
                    self.assertEqual(pages[-2]["rows"], v2_newest["rows"])
                    issuer_order = [proof["instance"] for page in reversed(pages[-2:])
                                    for proof in page["proofs"]]
                    self.assertEqual(issuer_order, case["owners"])
                    for page in pages[-2:]:
                        self.assertEqual(page["type"], "protected_interval_page")
                        self.assertIs(page["gap"], True)
                        self.assertEqual(page["page_watermark"], request["watermark"])
                        self.assertTrue(all(proof["start"] > interval["boundary"]["seq"]
                                            for proof in page["proofs"]))

                header = streamed(prior)
                ready = read(header, *prior[:-1])
                self.assertEqual(ready[-1], dict(type="error", code="invalid"))
                swapped = [prior[0], prior[2], prior[1], *prior[3:]]
                crossed = [dict(prior[0], instance="c" * 32), *prior[1:]]
                duplicate = [prior[0], prior[0], *prior[2:]]
                bad_digest = dict(header, interval=dict(header["interval"], prior_sha256="0" * 64))
                for rejected in (read(header, *swapped), read(bad_digest, *prior),
                                 read(streamed(duplicate), *duplicate),
                                 read(header, *prior, last_v2),
                                 read(header, *prior, dict(header, before=1))):
                    self.assertEqual(rejected[-1], dict(type="error", code="invalid"))
                    self.assertFalse(any(reply.get("rows") for reply in rejected))
                forged = read(streamed(crossed), *crossed, streamed(crossed))
                self.assertEqual(forged[-1].get("type"), "coverage_hold")
                self.assertEqual(forged[-1].get("rows"), [])
                self.assertEqual({path: path.read_bytes() for path in files}, files)

    def finish_helper(self, child):
        try:
            child.stdin.close()
            child.wait(timeout=10)
        except subprocess.TimeoutExpired:
            child.kill()
            child.wait(timeout=5)
        finally:
            child.stdout.close()

    def rpc(self, child, value):
        child.stdin.write(json.dumps(value).encode() + b"\n")
        child.stdin.flush()
        line = child.stdout.readline(512 * 1024 + 1)
        self.assertTrue(line.endswith(b"\n"))
        self.assertLessEqual(len(line), 512 * 1024)
        return json.loads(line)

    def start_helper(self, mode, session=None):
        child = subprocess.Popen(self.command(mode, session),
                                 stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                 cwd=self.root, env={"HOME": str(self.root)})
        self.addCleanup(self.finish_helper, child)
        ready = self.rpc(child, {"redactions": ["credential-marker"]})
        ready_type = "forward_ready" if mode == "forward" else "ready"
        self.assertEqual(ready, {"type": ready_type, "session": session or self.session})
        return child

    def page(self, child, bound, before=0):
        return self.rpc(child, {"watermark": bound, "before": before})

    def file_inventory(self):
        return {p.relative_to(self.dotdir): p.read_bytes()
                for p in self.dotdir.rglob("*") if p.is_file()}

    def test_stopped_empty_advance_redaction_and_budget(self):
        before = self.file_inventory()
        # A stopped history read uses neither the owner lock nor trash.
        shutil.rmtree(self.dotdir / "trash")
        helper = self.start_helper("stopped")
        newest = self.page(helper, None)
        self.assertEqual(newest["type"], "page")
        self.assertEqual(newest["watermark"], self.bound)
        self.assertEqual(newest["rows"], [])
        self.assertTrue(newest["more"])
        self.assertEqual(self.page(helper, self.bound), newest)

        cut = newest["next_before"]
        overlap = self.page(helper, self.bound, cut + 1)
        self.assertEqual(overlap["type"], "page")
        terminal = [row for row in overlap["rows"] if row["role"] == "assistant"]
        self.assertEqual(len(terminal), 1)
        self.assertEqual(terminal[0]["text"], "Fixture answer <redacted:secret>")
        self.assertNotIn("private-tool-argument", json.dumps(overlap))
        rows = []
        for _ in range(10):
            page = self.page(helper, self.bound, cut)
            self.assertEqual(page["type"], "page")
            self.assertEqual(page["watermark"], self.bound)
            self.assertLessEqual(len(page["rows"]), 100)
            # Match the shared JSON encoder's escaping before accounting for
            # its additional envelope and row fields.
            escaped = json.dumps(page, ensure_ascii=False).replace("<", "\\u003c")
            escaped = escaped.replace(">", "\\u003e").replace("&", "\\u0026")
            self.assertLess(len(escaped.encode()), 512 * 1024)
            self.assertEqual(self.page(helper, self.bound, cut), page)
            rows = page["rows"] + rows
            self.assertLess(page["next_before"], cut)
            if not page["more"]:
                break
            cut = page["next_before"]
        else:
            self.fail("history did not reach its first page")
        self.assertEqual(len(rows), 17)
        self.assertEqual(len({row["id"] for row in rows}), 17)
        self.assertEqual(rows[-1], terminal[0])
        for i, row in enumerate(rows[:-1]):
            self.assertEqual(row["role"], "user")
            self.assertTrue(row["text"].startswith(f"fixture {i} <redacted:secret>"))
            self.assertTrue(row["text"].endswith("[preview truncated]"))
        self.assertEqual(self.file_inventory(), before)
        self.assertFalse((self.dotdir / "trash").exists())

    def test_live_exact_bound_append_and_replacement(self):
        helper = self.start_helper("live")
        invalid = {"type": "error", "code": "invalid"}
        self.assertEqual(self.page(helper, None), invalid)
        self.assertEqual(self.rpc(helper, {"watermark": self.bound, "before": 0,
                                           "target": "other"}), invalid)
        page = self.page(helper, self.bound)
        self.assertEqual(page["type"], "page")
        self.assertEqual(page["watermark"], self.bound)

        subprocess.check_output(
            [str(READER), "--append-history-helper", str(self.dotdir), self.session], timeout=10)
        updated = read_boundary(self.journal)
        self.assertGreater(updated["seq"], self.bound["seq"])
        self.assertEqual(self.page(helper, self.bound), page)
        advanced = self.page(helper, updated)
        self.assertEqual(advanced.get("watermark"), updated, advanced)
        self.assertEqual(self.page(helper, self.bound, page["next_before"]),
                         {"type": "error", "code": "expired"})
        extra = self.directory / "replacement"
        shutil.copyfile(self.journal, extra)
        extra.chmod(0o600)
        os.replace(extra, self.journal)
        self.assertEqual(self.page(helper, updated), {"type": "error", "code": "reset"})

    def test_wrong_identity_bound_and_framing(self):
        wrong = self.start_helper("live", "0" * 32)
        self.assertEqual(self.page(wrong, self.bound), {"type": "error", "code": "reset"})
        live = self.start_helper("live")
        wrong_bound = {**self.bound, "sha256": "0" * 64}
        self.assertEqual(self.page(live, wrong_bound), {"type": "error", "code": "reset"})
        missing = self.root / "missing"
        result = subprocess.run(self.command("live", dotdir=missing), input=b"",
                                capture_output=True, timeout=10)
        self.assertEqual(json.loads(result.stdout), {"type": "error", "code": "reset"})
        self.assertFalse(missing.exists())
        result = subprocess.run(self.command("live"), capture_output=True, timeout=10,
                                input=b'{"redactions":[]}\n' + b"x" * 512 + b"\n")
        self.assertEqual(json.loads(result.stdout.splitlines()[1]),
                         {"type": "error", "code": "invalid"})

    def test_header_only_and_incomplete_stopped_source(self):
        header = self.journal.read_bytes()[:96]
        self.journal.write_bytes(header)
        helper = self.start_helper("stopped")
        page = self.page(helper, None)
        self.assertEqual(page["watermark"], {"seq": 0, "end": 96, "sha256": header[-32:].hex()})
        self.assertEqual(page["rows"], [])
        self.assertFalse(page["more"])
        self.assertEqual(self.page(helper, page["watermark"]), page)
        live = self.start_helper("live")
        self.assertEqual(self.page(live, page["watermark"]), page)
        self.journal.write_bytes(header + b"torn")
        incomplete = self.start_helper("stopped")
        self.assertEqual(self.page(incomplete, None), {"type": "error", "code": "reset"})
        self.assertEqual(self.journal.read_bytes(), header + b"torn")

    def forward(self, helper, bound, status="ok"):
        reply = self.rpc(helper, {"watermark": bound})
        self.assertEqual(reply.get("type"), "preview", reply)
        self.assertEqual(set(reply), {"type", "session", "watermark", "status",
                                     "durable_seq", "rows"})
        self.assertEqual(reply["session"], self.session)
        self.assertEqual(reply["status"], status)
        self.assertEqual(reply["watermark"], bound)
        self.assertLessEqual(reply["durable_seq"], bound["seq"])
        if status != "ok":
            self.assertEqual(reply["rows"], [])
        return reply

    def test_forward_split_and_terminal_overlap(self):
        self.seed(forward=True)
        inventory = self.file_inventory()
        helper = self.start_helper("forward")
        cuts = self.cuts
        first = self.forward(helper, cuts["first"])
        self.assertEqual(first["durable_seq"], cuts["first"]["seq"])
        self.assertEqual(first["rows"][0]["text"], "Fixture answer <redacted:secret>")
        self.assertEqual(self.forward(helper, cuts["first"]), first)
        split = self.forward(helper, cuts["split"])
        row = split["rows"][0]
        self.assertEqual(row, {"role": "assistant", "clipped": False,
                               "id": first["rows"][0]["id"],
                               "text": "Fixture answer <redacted:secret> ✓"})
        self.assertEqual(split["durable_seq"], first["durable_seq"])
        cold = self.start_helper("forward")
        joined = self.forward(cold, cuts["split"])
        self.assertEqual(joined["rows"], split["rows"])
        two = self.forward(helper, cuts["two_rows"])
        self.assertEqual(two["rows"], [row, {"role": "assistant", "clipped": False,
                                           "id": row["id"].split("/")[0] + "/1",
                                           "text": "Provisional refusal"}])

        limit = self.forward(helper, cuts["long_gap"], "limit")
        self.assertEqual(limit["durable_seq"], cuts["long_gap"]["seq"])
        late = self.start_helper("forward")
        self.forward(late, cuts["long_gap"], "gap")
        for peer in (helper, late):
            failed = self.forward(peer, cuts["failed"])
            self.assertEqual(failed["rows"], [])
            self.assertEqual(failed["durable_seq"], cuts["failed"]["seq"])
        reverse = self.start_helper("live")
        page = self.page(reverse, cuts["failed"])
        terminal = [item for item in page["rows"] if item["role"] == "assistant"]
        self.assertEqual(terminal, [{key: value for key, value in row.items()
                                     if key != "clipped"}])

        corrected = self.forward(helper, cuts["before_correction"])
        self.assertEqual(corrected["rows"][0]["text"], "Before correction")
        # This jump crosses a correction and a new response start.
        interrupted = self.forward(helper, cuts["before_interruption"])
        self.assertEqual(interrupted["durable_seq"], cuts["corrected"]["seq"])
        self.assertEqual([x["text"] for x in interrupted["rows"]], ["Before interruption"])
        self.assertEqual(self.forward(helper, cuts["interrupted"])["rows"], [])
        pending = self.forward(helper, cuts["before_completion"])["rows"]
        self.assertEqual([x["text"] for x in pending], ["Final answer"])
        done = self.forward(helper, cuts["completed"])
        self.assertEqual(done["rows"], [])
        self.assertEqual(done["durable_seq"], cuts["completed"]["seq"])
        last = self.page(reverse, cuts["completed"])
        completed = next(x for x in last["rows"] if x["text"] == "Final answer")
        self.assertEqual(completed["id"], pending[0]["id"])
        self.assertNotIn("private-", json.dumps([first, split, two, done, last]))
        self.assertEqual(self.rpc(helper, {"watermark": cuts["first"]}),
                         {"type": "error", "code": "reset"})
        self.assertEqual(self.file_inventory(), inventory)

    def test_forward_header_only(self):
        header = self.journal.read_bytes()[:96]
        self.journal.write_bytes(header)
        helper = self.start_helper("forward")
        bound = {"seq": 0, "end": 0, "sha256": "0" * 64}
        empty = self.forward(helper, bound)
        self.assertEqual(empty["rows"], [])
        self.assertEqual(self.forward(helper, bound), empty)

    def test_forward_refuses_foreign_and_changed_bounds(self):
        hold = self.start_helper("forward")
        self.assertEqual(self.rpc(hold, {"watermark": None}),
                         {"type": "error", "code": "invalid"})
        self.assertEqual(self.page(hold, self.bound), {"type": "error", "code": "invalid"})
        wrong = self.start_helper("forward", "0" * 32)
        self.assertEqual(self.rpc(wrong, {"watermark": self.bound}),
                         {"type": "error", "code": "reset"})
        self.forward(hold, self.bound, "gap")
        digest = self.bound["sha256"]
        changed = {**self.bound, "sha256": ("1" if digest[0] == "0" else "0") + digest[1:]}
        self.assertEqual(self.rpc(hold, {"watermark": changed}),
                         {"type": "error", "code": "reset"})
        held = self.start_helper("forward")
        self.forward(held, self.bound, "gap")
        replacement = self.directory / "replacement"
        shutil.copyfile(self.journal, replacement)
        replacement.chmod(0o600)
        os.replace(replacement, self.journal)
        self.assertEqual(self.rpc(held, {"watermark": self.bound}),
                         {"type": "error", "code": "reset"})


@unittest.skipUnless(TRANSPORT.is_file(), "native transport test executable required")
class ProtectedHistoryTests(unittest.TestCase):
    def test_completed_projection_holds_included_worknote(self):
        self.auxiliary_scenario("worknote")

    def test_completed_projection_holds_inactive_skill_catalog(self):
        self.auxiliary_scenario("skill")

    def test_completed_projection_holds_hosted_search(self):
        self.auxiliary_scenario("search")

    def test_completed_projection_holds_activity_without_item(self):
        self.auxiliary_scenario("activity")

    def test_completed_projection_holds_terminal_annotation(self):
        self.auxiliary_scenario("citation")

    def test_completed_projection_holds_unknown_annotations(self):
        self.auxiliary_scenario("unknown-annotations")

    def test_completed_projection_holds_terminal_inert_part(self):
        self.auxiliary_scenario("inert")

    def test_completed_projection_holds_streamed_annotation_after_clean_terminal(self):
        self.auxiliary_scenario("streamed-citation")

    def test_completed_projection_holds_unreconciled_aggregate(self):
        for variant in ("response.queued", "response.in_progress", "keepalive"):
            with self.subTest(event=variant):
                self.auxiliary_scenario(variant)

    def test_completed_projection_holds_aggregate_after_transport_retry(self):
        self.auxiliary_scenario("retry-keepalive")

    def test_completed_projection_accepts_text_only_terminal_snapshot(self):
        for variant in ("plain", "empty-annotations"):
            with self.subTest(variant=variant):
                self.auxiliary_scenario(variant, covered=True)

    @staticmethod
    def snapshot_response(sequence, text, variant):
        response_id = f"fixture-{sequence}"
        item = {"id": "message", "type": "message", "status": "in_progress",
                "role": "assistant", "phase": "final_answer", "content": []}
        part = {"type": "output_text", "text": text}
        citation = {"type": "url_citation", "start_index": 0, "end_index": len(text),
                    "url": "https://example.invalid/fixture", "title": "Synthetic result"}
        body = event("response.created",
                     response={"id": response_id, "status": "in_progress", "output": []})
        if variant in ("response.queued", "response.in_progress", "keepalive", "retry-keepalive"):
            observed = dict(item, content=[dict(part, annotations=[citation])])
            body += event("keepalive" if variant == "retry-keepalive" else variant, response={
                "id": response_id, "status": "in_progress", "output": [observed]})
        if variant == "retry-keepalive":
            return body
        if variant == "streamed-citation":
            body += event("response.output_item.added", output_index=0, item=item)
            body += event("response.content_part.added", output_index=0, content_index=0,
                          item_id=item["id"], part=dict(part, text="", annotations=[citation]))
        if variant in ("empty-annotations", "streamed-citation"):
            part["annotations"] = []
        elif variant == "citation":
            part["annotations"] = [citation]
        elif variant == "unknown-annotations":
            part["annotations"] = {"unknown": True}
        content = [part]
        if variant == "inert":
            content.append({"type": "provider_extension", "text": "inert provider material"})
        return body + event("response.completed", response={
            "id": response_id, "status": "completed",
            "output": [dict(item, status="completed", content=content)]})

    def auxiliary_scenario(self, auxiliary, covered=False):
        directory = tempfile.TemporaryDirectory(prefix="snag-protected-auxiliary-")
        self.addCleanup(directory.cleanup)
        root = Path(directory.name)
        dotdir = root / "state"
        dotdir.mkdir(mode=0o700)
        authdir = root / "auth"
        authdir.mkdir(mode=0o700)
        canary = f"fixture-{auxiliary}-echo"
        source = None
        if auxiliary == "worknote":
            source = root / "WORKNOTE.md"
            source.write_text(canary + "\n")
        elif auxiliary == "skill":
            source = dotdir / "skills" / "fixture" / "SKILL.md"
            source.parent.mkdir(parents=True)
            source.write_text(f"---\nname: fixture\ndescription: {canary}\n---\nUnused body\n")

        provider = FakeResponses()
        self.addCleanup(provider.close)
        write_irc_config(dotdir / "config.ini", provider.port, "host-model")
        received = []

        def respond(handler, request, sequence):
            included = canary in json.dumps(request["input"])
            received.append(included)
            if source is not None:
                # Removal after projection cannot change what the provider saw.
                source.unlink()
            answer = canary if source is None or included else "auxiliary input missing"
            if auxiliary in ("worknote", "skill", "search", "activity"):
                body = provider.response_body(sequence, answer).encode()
            else:
                variant = "plain" if auxiliary == "retry-keepalive" and sequence > 1 else auxiliary
                body = self.snapshot_response(sequence, answer, variant)
            if auxiliary == "retry-keepalive" and sequence == 1:
                handler.send_response(200)
                handler.send_header("Content-Type", "text/event-stream")
                handler.send_header("Content-Length", str(len(body) + 1))
                handler.send_header("Connection", "close")
                handler.end_headers()
                handler.wfile.write(body)
                handler.close_connection = True
                return
            if auxiliary in ("search", "activity"):
                end = b"event: response.completed\n"
                opening, _, terminal = body.partition(end)
                item = {"id": "search", "type": "web_search_call",
                        "action": {"type": "search", "query": "synthetic query"}}
                if auxiliary == "search":
                    observation = event("response.output_item.added", output_index=1,
                                        item=dict(item, status="in_progress"))
                    observation += event("response.output_item.done", output_index=1,
                                         item=dict(item, status="completed"))
                else:
                    observation = event("response.web_search_call.in_progress",
                                        output_index=1, item_id=item["id"])
                body = opening + observation + end + terminal
            provider.reply(handler, body, close_header=True)

        provider.runtime_handler = respond
        owner = self.start_managed(BINARY, root, dotdir, authdir,
            {"SNAJPAGENT_IRC_UI_KEY": provider.credential,
             "XDG_CONFIG_HOME": str(root / "config"),
             "NO_PROXY": "127.0.0.1", "no_proxy": "127.0.0.1"},
            name="Synthetic New" if covered else "")
        sid = owner.capabilities["session"]
        journal = dotdir / "sessions" / sid / "journal.bin"
        request_id = owner.submit("echo the auxiliary source")
        submitted = owner.result(request_id)
        self.assertEqual(submitted["status"], "committed")
        terminal = self.wait_event(journal, "response_completed")
        self.wait_event(journal, "turn_completed", terminal["seq"])
        self.stop_managed(owner)
        if auxiliary == "retry-keepalive":
            self.assertEqual(received, [False, False])
            self.assertEqual(provider.requests[0]["body"], provider.requests[1]["body"])
        else:
            self.assertEqual(received, [source is not None])
        if source is not None:
            self.assertFalse(source.exists())
        events = read_events(journal)
        if auxiliary == "skill":
            self.assertFalse(any(row["type"] == "skills_updated" and row["data"]["active"]
                                 for row in events))
        if auxiliary == "search":
            self.assertEqual([row["type"] for row in events if row["type"].startswith("hosted_")],
                             ["hosted_search_started", "hosted_search_finished"])
        self.assertEqual([row.get("text") for row in terminal["data"]["items"]], [canary])
        prefix = journal.read_bytes()

        values = [] if covered else [canary]
        peer = self.open_protected(root, dotdir, sid, values)
        reply = self.protected_reply(peer, values,
            {"watermark": read_boundary(journal), "instance": owner.capabilities["instance"],
             "first": terminal["seq"], "last": terminal["seq"]})
        scope = {"watermark": read_boundary(journal), "instance": owner.capabilities["instance"],
                 "first": 1, "initial": {"seq": submitted["seq"], "id": request_id},
                 "directory": self.file_identity(journal.parent),
                 "journal": self.file_identity(journal)}
        scope["last"] = scope["watermark"]["seq"]
        composite = self.protected_reply(peer, values, scope)
        if covered:
            self.assertTrue(any(row["type"] == "session_named" for row in events))
            self.assertEqual(reply["type"], "protected_page")
            self.assertEqual(reply["rows"],
                [{"id": terminal["data"]["response_id"] + "/0", "role": "assistant",
                  "text": canary}])
            self.assertEqual(composite["type"], "protected_initial_page")
            self.assertEqual(composite["rows"],
                [{"id": f"event/{submitted['seq']}/input_received", "role": "user",
                  "text": "echo the auxiliary source"}] + reply["rows"])
        else:
            hold = {"type": "coverage_hold", "reason": "unsupported", "rows": []}
            self.assertEqual(reply, hold)
            self.assertEqual(composite, hold)
        self.assertTrue(journal.read_bytes() == prefix, "passive helper changed the journal")

    @unittest.skipUnless(sys.platform == "linux", "private managed startup requires Linux")
    def test_managed_new_commits_only_the_original_submit(self):
        directory = tempfile.TemporaryDirectory(prefix="snag-managed-new-")
        self.addCleanup(directory.cleanup)
        self.managed_new_scenario(Path(directory.name))

    @unittest.skipUnless(sys.platform == "linux", "private managed startup requires Linux")
    def test_managed_new_holds_model_goal_maintenance(self):
        directory = tempfile.TemporaryDirectory(prefix="snag-managed-goals-")
        self.addCleanup(directory.cleanup)
        self.managed_new_scenario(Path(directory.name), goals=True)

    @unittest.skipUnless(sys.platform == "linux", "private managed startup requires Linux")
    def test_managed_new_rejects_substituted_wire(self):
        directory = tempfile.TemporaryDirectory(prefix="snag-managed-wire-")
        self.addCleanup(directory.cleanup)
        self.managed_new_scenario(Path(directory.name), substitute=True)

    @unittest.skipUnless(sys.platform == "linux", "private managed startup requires Linux")
    def test_managed_new_primary_selection_opt_in(self):
        directory = tempfile.TemporaryDirectory(prefix="snag-managed-selection-")
        self.addCleanup(directory.cleanup)
        self.managed_new_scenario(Path(directory.name), second="selection", selection=True)

    @unittest.skipUnless(sys.platform == "linux", "private managed startup requires Linux")
    def test_managed_prepare_shutdown_lost_reply_and_resume(self):
        directory = tempfile.TemporaryDirectory(prefix="snag-managed-resume-")
        self.addCleanup(directory.cleanup)
        self.managed_new_scenario(Path(directory.name), second="lifecycle", selection=True)

    @unittest.skipUnless(sys.platform == "linux", "private managed startup requires Linux")
    def test_managed_new_subscription_primary_launch_control(self):
        gateway = "synthetic-launch-key"
        old_access = "synthetic-subscription-access"
        new_access = "synthetic-subscription-renewed"
        catalog_access = "synthetic-subscription-catalog"
        fallback_access = "synthetic-subscription-fallback"
        overflow_access = "synthetic-retention-overflow-" + "r" * 512
        account = "synthetic-subscription-account"
        diagnostic_reason = f"prior-{old_access}-current-{new_access}"
        calls = []
        instructions_reached = threading.Event()
        instructions_release = threading.Event()
        compaction_expected = threading.Event()
        compaction_reached = threading.Event()
        compaction_release = threading.Event()
        self.addCleanup(instructions_release.set)
        self.addCleanup(compaction_release.set)
        case = self

        def reasoning_response(sequence):
            reasoning = {"id": f"reasoning-{sequence}", "type": "reasoning",
                         "status": "completed", "summary": [],
                         "encrypted_content": "synthetic-opaque-continuation"}
            index = {"output_index": 1, "content_index": 0,
                     "item_id": f"reasoned-message-{sequence}"}
            text = f"reasoned answer {gateway} then {old_access}"
            message = {"id": index["item_id"], "type": "message",
                       "status": "completed", "role": "assistant",
                       "phase": "final_answer",
                       "content": [{"type": "output_text", "text": text}]}
            body = event("response.created", response={
                "id": f"reasoned-response-{sequence}", "status": "in_progress",
                "output": []})
            body += event("response.output_item.added", output_index=0,
                          item={"id": reasoning["id"], "type": "reasoning",
                                "status": "in_progress", "summary": []})
            body += event("response.output_item.done", output_index=0, item=reasoning)
            body += event("response.output_item.added", output_index=1,
                          item={**message, "status": "in_progress", "content": []})
            body += event("response.content_part.added", **index,
                          part={"type": "output_text", "text": ""})
            body += event("response.output_text.delta", **index, delta=text)
            body += event("response.output_text.done", **index, text=text)
            body += event("response.output_item.done", output_index=1, item=message)
            return body + event("response.completed", response={
                "id": f"reasoned-response-{sequence}", "status": "completed",
                "output": [reasoning, message]})

        def direct_prompt(request):
            for item in reversed(request.get("input", [])):
                content = item.get("content")
                if (item.get("role") == "user" and isinstance(content, str) and
                        not content.startswith("[snajpagent ")):
                    return content
            return ""

        class Provider(BaseHTTPRequestHandler):
            def log_message(self, *_):
                pass

            def reply(self, body, content_type="text/event-stream", status=200, reason=None):
                self.send_response(status, reason)
                self.send_header("Content-Type", content_type)
                self.send_header("Content-Length", str(len(body)))
                self.send_header("Connection", "close")
                self.end_headers()
                self.wfile.write(body)

            def do_GET(self):
                auth = self.headers.get("Authorization")
                account_id = self.headers.get("ChatGPT-Account-Id")
                with self.server.lock:
                    calls.append((self.path, auth, account_id, None))
                if (not self.path.startswith("/models?client_version=") or
                        account_id != account):
                    return self.reply(json.dumps({
                        "error": {"code": "unexpected_fixture_request"},
                    }).encode(), "application/json", 404)
                if auth == "Bearer " + new_access:
                    return self.reply(
                        b'{"error":{"code":"invalid_token"}}', "application/json", 401)
                if auth != "Bearer " + catalog_access:
                    return self.reply(json.dumps({
                        "error": {"code": "unexpected_fixture_request"},
                    }).encode(), "application/json", 404)
                self.server.catalog_requests += 1
                model = {
                    "slug": "host-model",
                    "visibility": "list",
                    "priority": 0,
                    "default_reasoning_level": "medium",
                    "context_window": 120000,
                    "supported_reasoning_levels": [{
                        "effort": "medium", "description": "fixture",
                    }],
                    "available_access_programs": {
                        "cyber": ["standard", "daybreak_blue"],
                    },
                }
                return self.reply(json.dumps({"models": [model]}).encode(),
                                  "application/json")

            def do_POST(self):
                wire = self.rfile.read(int(self.headers["Content-Length"]))
                auth = self.headers.get("Authorization")
                account_id = self.headers.get("ChatGPT-Account-Id")
                with self.server.lock:
                    calls.append((self.path, auth, account_id, wire))
                if self.path == "/oauth/token":
                    if b"synthetic-catalog-refresh" in wire:
                        access = fallback_access
                        refresh = "synthetic-subscription-stable-refresh"
                        expires = 3600
                    elif b"synthetic-subscription-rotated-refresh" in wire:
                        access = catalog_access
                        refresh = "synthetic-catalog-refresh"
                        expires = 30
                    else:
                        access = new_access
                        refresh = "synthetic-subscription-rotated-refresh"
                        expires = 3600
                    body = json.dumps({
                        "access_token": access,
                        "refresh_token": refresh,
                        "expires_in": expires,
                    }).encode()
                    return self.reply(body, "application/json")
                request = json.loads(wire)
                prompt = direct_prompt(request)
                if self.path == "/responses" and auth == "Bearer " + old_access:
                    return self.reply(b'{"error":{"code":"invalid_token"}}',
                                      "application/json", 401)
                serialized = json.dumps(request)
                if ("Compact the prior conversation for future Responses turns." in serialized and
                        compaction_expected.is_set()):
                    if self.path != "/v1/responses" or auth != "Bearer " + gateway:
                        return self.reply(b'{"error":{"code":"unexpected_fixture_request"}}',
                                          "application/json", 404)
                    self.server.compaction_requests.append(request)
                    compaction_expected.clear()
                    compaction_reached.set()
                    if not compaction_release.wait(5):
                        return self.reply(b'{"error":{"code":"fixture_timeout"}}',
                                          "application/json", 500)
                    return self.reply(case.snapshot_response(
                        len(self.server.compaction_requests), "synthetic compact summary", "plain"))
                if "synthetic automatic compaction " in prompt:
                    if self.path != "/v1/responses" or auth != "Bearer " + gateway:
                        return self.reply(b'{"error":{"code":"unexpected_fixture_request"}}',
                                          "application/json", 404)
                    self.server.compaction_answers += 1
                    self.server.requests.append(request)
                    tokens = 100 if self.server.compaction_answers == 1 else 60000
                    return self.reply(case.split_history_response(
                        self.server.compaction_answers, gateway, old_access,
                        input_tokens=tokens))
                if ("synthetic retention overflow continuation" in prompt or
                        "clean after retention failure" in prompt):
                    if (self.path != "/responses" or auth != "Bearer " + overflow_access or
                            account_id != account):
                        return self.reply(b'{"error":{"code":"unexpected_fixture_request"}}',
                                          "application/json", 404)
                    self.server.requests.append(request)
                    return self.reply(case.snapshot_response(
                        len(self.server.requests), "safe retained continuation", "plain"))
                if "synthetic mixed diagnostic" in prompt:
                    self.server.requests.append(request)
                    body = json.dumps({"error": {
                        "code": "invalid_request_error", "type": "invalid_request_error",
                        "message": f"prior {old_access} current {new_access}"}}).encode()
                    return self.reply(
                        body, "application/json", 400, diagnostic_reason)
                if "synthetic mixed policy diagnostic" in prompt:
                    self.server.requests.append(request)
                    body = json.dumps({"error": {
                        "code": f"synthetic_policy_{old_access}",
                        "type": f"synthetic_refusal_{new_access}",
                        "message": f"prior {old_access} current {new_access}"}}).encode()
                    return self.reply(
                        body, "application/json", 403, diagnostic_reason)
                if "synthetic first mixed reasoning" in prompt:
                    self.server.requests.append(request)
                    return self.reply(reasoning_response(len(self.server.requests)))
                if "synthetic managed fallback" in prompt:
                    self.server.fallback_requests.append((self.path, request))
                    if self.path == "/v1/responses" and auth == "Bearer " + gateway:
                        return self.reply(
                            b'{"error":{"code":"service_unavailable"}}',
                            "application/json", 503)
                    if (self.path == "/responses" and auth == "Bearer " + fallback_access and
                            account_id == account):
                        return self.reply(case.split_history_response(
                            90, catalog_access, fallback_access))
                    return self.reply(b'{"error":{"code":"unexpected_fixture_request"}}',
                                      "application/json", 404)
                if "synthetic mixed instructions" in prompt:
                    self.server.requests.append(request)
                    instructions_reached.set()
                    if not instructions_release.wait(5):
                        return self.reply(b'{"error":{"code":"fixture_timeout"}}',
                                          "application/json", 500)
                    return self.reply(case.snapshot_response(
                        len(self.server.requests),
                        f"instruction answer {old_access} then {new_access}", "plain"))
                if ("synthetic mixed retry " in prompt or
                        "synthetic ordinary retry " in prompt):
                    self.server.requests.append(request)
                    kind = "mixed" if "synthetic mixed retry " in prompt else "ordinary"
                    outcome = "duplicate" if f"synthetic {kind} retry duplicate" in prompt \
                        else "changed"
                    prompt = f"synthetic {kind} retry {outcome}"
                    self.server.retry_failures[prompt] = (
                        self.server.retry_failures.get(prompt, 0) + 1)
                    attempt = self.server.retry_failures[prompt]
                    if kind == "mixed":
                        message = (f"first retry detail {old_access}"
                                   if outcome == "duplicate" or attempt == 1 else
                                   f"second retry detail {new_access}")
                    else:
                        message = ("ordinary retry detail A"
                                   if outcome == "duplicate" or attempt == 1 else
                                   "ordinary retry detail B")
                    body = json.dumps({"error": {
                        "code": "invalid_request_error",
                        "type": "invalid_request_error",
                        "message": message,
                    }}).encode()
                    return self.reply(body, "application/json", 400)
                if self.path == "/v1/responses" and auth == "Bearer " + gateway:
                    self.server.answers += 1
                    if prompt == prompts[2] or prompt.startswith("after fallback primary "):
                        secret, other = new_access, gateway
                    else:
                        secret, other = gateway, old_access
                elif (self.path == "/responses" and
                      auth in ("Bearer " + new_access, "Bearer " + fallback_access) and
                      account_id == account):
                    self.server.answers += 1
                    secret, other = old_access, auth.removeprefix("Bearer ")
                else:
                    return self.reply(b'{"error":{"code":"unexpected_fixture_request"}}',
                                      "application/json", 404)
                self.server.requests.append(request)
                if "synthetic refused continuation" in prompt:
                    refusal = {
                        "id": "fixture-refusal",
                        "type": "message",
                        "role": "assistant",
                        "phase": "final_answer",
                        "status": "completed",
                        "content": [{"type": "refusal", "refusal": "synthetic refusal"}],
                    }
                    body = event("response.created", response={
                        "id": "fixture-refusal-response",
                        "status": "in_progress",
                        "output": [],
                    })
                    body += event("response.completed", response={
                        "id": "fixture-refusal-response",
                        "status": "completed",
                        "output": [refusal],
                    })
                    return self.reply(body)
                self.reply(case.split_history_response(self.server.answers, secret, other))

        server = ThreadingHTTPServer(("127.0.0.1", 0), Provider)
        server.lock = threading.Lock()
        server.answers = 0
        server.compaction_answers = 0
        server.compaction_requests = []
        server.catalog_requests = 0
        server.fallback_requests = []
        server.retry_failures = {}
        server.requests = []
        thread = threading.Thread(target=server.serve_forever)
        thread.start()
        self.addCleanup(server.server_close)
        self.addCleanup(thread.join, 5)
        self.addCleanup(server.shutdown)
        endpoint = f"http://127.0.0.1:{server.server_port}"
        overrides = {
            "SNAJPAGENT_TEST_OPENAI_BASE": endpoint,
            "SNAJPAGENT_TEST_AUTH_BASE": endpoint,
        }

        control = tempfile.TemporaryDirectory(prefix="snag-managed-two-key-")
        self.addCleanup(control.cleanup)
        control_root = Path(control.name)
        control_state, control_auth = control_root / "state", control_root / "auth"
        control_state.mkdir(mode=0o700)
        control_auth.mkdir(mode=0o700)
        control_key, control_spare = control_root / "gateway-key", control_root / "spare-key"
        for path, value in ((control_key, gateway),
                            (control_spare, "synthetic-spare-key")):
            path.write_text(value + "\n")
            path.chmod(0o600)
        control_text = f"""[agent]
provider = gateway
model = host-model
reasoning_effort = medium
retry_auto = false
auto_update = false
read_agents_md = false
[provider gateway]
auth = api_key
base_url = {endpoint}/v1
api_key = {control_key}
exact_token_count = false
native_compaction = false
auto_compact_input_tokens = 0
[provider spare]
auth = api_key
base_url = {endpoint}/v1
api_key = {control_spare}
exact_token_count = false
[model-limit spare/host-model]
reasoning_efforts = ["medium"]
[ui]
color = never
prompt = {{provider}}/{{model}}/{{effort}}{{chat: CHAT>}}{{rollout-idle: READY>}}{{rollout-active: BUSY>}}
"""
        control_config = control_root / "frozen.ini"
        control_config.write_text(control_text)
        control_config.chmod(0o600)
        control_digest = hashlib.sha256(control_text.encode()).hexdigest()
        control_id = uuid.uuid4().hex
        control_initial = hashlib.sha256((control_id + hashlib.sha256(
            b"synthetic initial input").hexdigest()).encode()).hexdigest()
        control_args = ["--internal-managed-new-v1", "--dotdir", str(control_state),
                        "--config", str(control_config), "--auth-dir", str(control_auth),
                        "--name", "Synthetic Two Key", "--config-sha256", control_digest,
                        "--initial-sha256", control_initial, "--allow-primary-selection"]

        missing_report_state = control_root / "missing-report-state"
        missing_report_state.mkdir(mode=0o700)
        missing_report_args = list(control_args)
        missing_report_args[2] = str(missing_report_state)
        missing_report_args[8] = "Synthetic Missing Report"
        self.assertIsNone(self.managed_new_frontend(control_root, missing_report_args,
            report=False, binary=TRANSPORT, environment=overrides))
        self.assertFalse((missing_report_state / "sessions").exists())

        partial_state = control_root / "partial-state"
        partial_state.mkdir(mode=0o700)
        partial_args = list(control_args)
        partial_args[2] = str(partial_state)
        partial_args[8] = "Synthetic Partial Report"
        self.assertIsNone(self.managed_new_frontend(control_root, partial_args,
            binary=TRANSPORT, environment=overrides, report_fault="partial"))
        self.assertTrue(any((partial_state / "sessions").iterdir()))

        handshake_state = control_root / "handshake-state"
        handshake_state.mkdir(mode=0o700)
        handshake_args = list(control_args)
        handshake_args[2] = str(handshake_state)
        handshake_args[8] = "Synthetic Failed Handshake"
        handshake_sid, handshake_front, handshake_master = self.managed_new_frontend(
            control_root, handshake_args, binary=TRANSPORT, environment=overrides)
        handshake_master.close()
        handshake_front.wait(timeout=8)
        handshake_directory = os.open(
            handshake_state / "sessions" / handshake_sid, os.O_RDONLY | os.O_DIRECTORY)
        try:
            with socket.socket(socket.AF_UNIX) as handshake:
                handshake.settimeout(5)
                handshake.connect(f"/proc/self/fd/{handshake_directory}/view.sock")
                handshake.sendall(b"SV\x01\x01\x00\x00\x00\x00")
                self.assertEqual(handshake.recv(1), b"")
        finally:
            os.close(handshake_directory)
        handshake_front.close()

        lost_status_state = control_root / "lost-status-state"
        lost_status_state.mkdir(mode=0o700)
        lost_status_args = list(control_args)
        lost_status_args[2] = str(lost_status_state)
        lost_status_args[8] = "Synthetic Lost Status"
        self.assertIsNone(self.managed_new_frontend(control_root, lost_status_args,
            binary=TRANSPORT, environment=overrides, lose_status="P"))
        self.assertEqual(len(list((lost_status_state / "sessions").iterdir())), 1)

        lost_exit_status_state = control_root / "lost-exit-status-state"
        lost_exit_status_state.mkdir(mode=0o700)
        lost_exit_status_args = list(control_args)
        lost_exit_status_args[2] = str(lost_exit_status_state)
        lost_exit_status_args[8] = "Synthetic Lost Exit Status"
        self.assertIsNone(self.managed_new_frontend(control_root, lost_exit_status_args,
            binary=TRANSPORT, environment=overrides, lose_status="S"))
        self.assertEqual(len(list((lost_exit_status_state / "sessions").iterdir())), 1)

        control_sid, control_front, control_master = self.managed_new_frontend(
            control_root, control_args, binary=TRANSPORT, environment=overrides)
        control_session = control_state / "sessions" / control_sid
        control_owner = self.managed_new_observer(control_session, control_front)
        self.assertTrue((control_session / "journal.bin").is_file())
        control_master.close()
        control_front.wait(timeout=8)
        control_owner.close()
        self.terminate_fixture_owner(control_owner.fixture_pidfd)
        self.assertEqual(calls, [])

        def tag_synthetic_login(path):
            os.setxattr(path, "user.snajpagent.auth-revision", uuid.uuid4().hex.encode())

        directory = tempfile.TemporaryDirectory(prefix="snag-managed-subscription-")
        self.addCleanup(directory.cleanup)
        root = Path(directory.name)
        dotdir, authdir = root / "state", root / "auth"
        dotdir.mkdir(mode=0o700)
        authdir.mkdir(mode=0o700)
        key = root / "gateway-key"
        key.write_text(gateway + "\n")
        key.chmod(0o600)
        auth = authdir / "codex.chatgpt.json"
        auth.write_text(json.dumps({
            "kind": "chatgpt",
            "base_url": "https://chatgpt.com/backend-api/codex",
            "access_token": old_access,
            "refresh_token": "synthetic-subscription-refresh",
            "account_id": account,
            "expires_at_ms": int(time.time() * 1000) + 3600000,
        }))
        auth.chmod(0o600)
        tag_synthetic_login(auth)
        config = f"""[agent]
provider = gateway
model = host-model
reasoning_effort = medium
retry_auto = false
auto_update = false
read_agents_md = false
fallback_model = codex/host-model/medium
[provider gateway]
auth = api_key
base_url = {endpoint}/v1
api_key = {key}
exact_token_count = false
native_compaction = false
auto_compact_input_tokens = 0
[provider codex]
auth = chatgpt
base_url = https://chatgpt.com/backend-api/codex
exact_token_count = false
fallback_daybreak = true
[model-limit codex/host-model]
reasoning_efforts = ["medium"]
[ui]
color = never
prompt = {{provider}}/{{model}}/{{effort}}{{chat: CHAT>}}{{rollout-idle: READY>}}{{rollout-active: BUSY>}}
"""
        configuration = root / "frozen.ini"
        configuration.write_text(config)
        configuration.chmod(0o600)
        digest = hashlib.sha256(config.encode()).hexdigest()
        prompts = [f"question {gateway} then {old_access}",
                   f"question {old_access} then {new_access}",
                   f"question {new_access} then {gateway}"]
        request_id = uuid.uuid4().hex
        initial = hashlib.sha256((request_id + hashlib.sha256(
            prompts[0].encode()).hexdigest()).encode()).hexdigest()
        args = ["--internal-managed-new-v1", "--dotdir", str(dotdir), "--config",
                str(configuration), "--auth-dir", str(authdir), "--name",
                "Synthetic Subscription", "--config-sha256", digest,
                "--initial-sha256", initial, "--allow-primary-selection"]

        def refused_launch(name, credential, *, overflow=False, missing_gateway=False):
            refused = tempfile.TemporaryDirectory(prefix="snag-managed-refused-")
            self.addCleanup(refused.cleanup)
            refused_root = Path(refused.name)
            refused_state, refused_auth = refused_root / "state", refused_root / "auth"
            refused_state.mkdir(mode=0o700)
            refused_auth.mkdir(mode=0o700)
            refused_key = refused_root / "gateway-key"
            refused_key.write_text(gateway + "\n")
            refused_key.chmod(0o600)
            refused_text = config.replace(str(key), str(refused_key))
            if overflow:
                secrets = []
                for index in range(129):
                    secret = refused_root / f"secret-{index:03d}"
                    secret.write_text(f"{index:04d}" + "x" * 16380)
                    secret.chmod(0o600)
                    secrets.append(f"secret = {secret}\n")
                refused_text += "[tool]\n" + "".join(secrets)
            refused_config = refused_root / "frozen.ini"
            refused_config.write_text(refused_text)
            refused_config.chmod(0o600)
            if missing_gateway:
                refused_key.unlink()
            if credential is not None:
                refused_credential = refused_auth / "codex.chatgpt.json"
                refused_credential.write_text(json.dumps(credential))
                refused_credential.chmod(0o600)
                tag_synthetic_login(refused_credential)
            refused_digest = hashlib.sha256(refused_text.encode()).hexdigest()
            refused_id = uuid.uuid4().hex
            refused_initial = hashlib.sha256((refused_id + hashlib.sha256(
                b"synthetic initial input").hexdigest()).encode()).hexdigest()
            refused_args = ["--internal-managed-new-v1", "--dotdir", str(refused_state),
                            "--config", str(refused_config), "--auth-dir", str(refused_auth),
                            "--name", name, "--config-sha256", refused_digest,
                            "--initial-sha256", refused_initial,
                            "--allow-primary-selection"]
            call_count = len(calls)
            self.assertIsNone(self.managed_new_frontend(refused_root, refused_args,
                expected_failure=True, binary=TRANSPORT, environment=overrides))
            sessions = refused_state / "sessions"
            self.assertTrue(sessions.is_dir())
            self.assertEqual(list(sessions.iterdir()), [])
            self.assertEqual(len(calls), call_count)

        valid_credential = {
            "kind": "chatgpt",
            "base_url": "https://chatgpt.com/backend-api/codex",
            "access_token": old_access,
            "refresh_token": "synthetic-subscription-refresh",
            "account_id": account,
            "expires_at_ms": int(time.time() * 1000) + 3600000,
        }
        refused_launch("Missing Subscription", None)
        refused_launch("Missing Subscription Account", valid_credential | {"account_id": ""})
        refused_launch("Missing Gateway Snapshot", valid_credential, missing_gateway=True)
        refused_launch("Subscription Protection Overflow", valid_credential, overflow=True)

        def launch_variant(prefix, name, prompt, transform=lambda text: text, agents=None,
                           ordinary=False):
            variant = tempfile.TemporaryDirectory(prefix=prefix)
            self.addCleanup(variant.cleanup)
            variant_root = Path(variant.name)
            variant_state = variant_root / "state"
            variant_auth = variant_root / "auth"
            variant_state.mkdir(mode=0o700)
            variant_auth.mkdir(mode=0o700)
            variant_key = variant_root / "gateway-key"
            variant_key.write_text(gateway + "\n")
            variant_key.chmod(0o600)
            variant_credential = variant_auth / "codex.chatgpt.json"
            variant_credential.write_text(json.dumps(valid_credential))
            variant_credential.chmod(0o600)
            if not ordinary:
                tag_synthetic_login(variant_credential)
            if agents is not None:
                (variant_root / "AGENTS.md").write_text(agents)
            if ordinary:
                variant_spare = variant_root / "spare-key"
                variant_spare.write_text("synthetic-spare-key\n")
                variant_spare.chmod(0o600)
                variant_text = control_text.replace(str(control_key), str(variant_key)).replace(
                    str(control_spare), str(variant_spare))
            else:
                variant_text = config.replace(str(key), str(variant_key))
            variant_text = transform(variant_text)
            variant_config = variant_root / "frozen.ini"
            variant_config.write_text(variant_text)
            variant_config.chmod(0o600)
            variant_id = uuid.uuid4().hex
            variant_initial = hashlib.sha256((variant_id + hashlib.sha256(
                prompt.encode()).hexdigest()).encode()).hexdigest()
            variant_args = ["--internal-managed-new-v1", "--dotdir", str(variant_state),
                            "--config", str(variant_config), "--auth-dir", str(variant_auth),
                            "--name", name, "--config-sha256",
                            hashlib.sha256(variant_text.encode()).hexdigest(),
                            "--initial-sha256", variant_initial,
                            "--allow-primary-selection"]
            variant_sid, variant_front, variant_master = self.managed_new_frontend(
                variant_root, variant_args, binary=TRANSPORT, environment=overrides)
            variant_journal = variant_state / "sessions" / variant_sid / "journal.bin"
            variant_observer = self.managed_new_observer(
                variant_journal.parent, variant_front)
            self.wait_terminal(variant_master.fileno(), b"READY>")
            variant_master.close()
            variant_front.wait(timeout=8)
            variant_owner = View(variant_journal.parent)
            self.addCleanup(variant_owner.close)
            variant_owner.bind()
            return (variant_root, variant_state, variant_sid, variant_journal,
                    variant_observer, variant_owner, variant_id)

        sid, front, master = self.managed_new_frontend(
            root, args, write_fault=True, binary=TRANSPORT, environment=overrides)
        journal = dotdir / "sessions" / sid / "journal.bin"
        observer = self.managed_new_observer(journal.parent, front)
        state = observer.until("state")["state"]
        self.assertEqual(state["managed_new_select_v1"], 1)
        self.assertNotIn("direct_tail", observer.capabilities["features"])
        self.wait_terminal(master.fileno(), b"READY>")
        master.close()
        front.wait(timeout=8)

        values = [gateway, old_access, new_access, catalog_access, fallback_access]
        owner = View(journal.parent)
        self.addCleanup(owner.close)
        owner.bind()
        first_receipt = owner.result(owner.submit(prompts[0], request=request_id))
        self.assertEqual((first_receipt["status"], first_receipt["event"]),
                         ("committed", "input_received"))
        first_terminal = self.wait_event(journal, "response_completed")
        self.wait_event(journal, "turn_completed", first_terminal["seq"])
        first_bound = read_boundary(journal)
        scope = {
            "watermark": first_bound,
            "first": 1,
            "last": first_bound["seq"],
            "instance": observer.capabilities["instance"],
            "initial": {"seq": first_receipt["seq"], "id": request_id},
            "directory": self.file_identity(journal.parent),
            "journal": self.file_identity(journal),
        }
        pager = self.open_protected(root, dotdir, sid, values)

        def warm_cold(bound):
            request = self.pair_request(scope, bound)
            warm = self.protected_reply(pager, values, request)
            cold = self.protected_reply(
                self.open_protected(root, dotdir, sid, values), values, request)
            self.assertEqual(cold, warm)
            return warm

        first_page = warm_cold(first_bound)
        self.assertEqual(first_page["type"], "protected_pairs_page")
        self.assertEqual([row["text"] for row in first_page["rows"]], [
            "question <redacted:secret> then <redacted:secret>",
            "answer <redacted:secret> then <redacted:secret>",
        ])
        self.assertEqual(len(server.requests), 1)

        state = observer.until("state", lambda row: not row["state"]["active"] and
                               row["state"]["seq"] >= first_bound["seq"])["state"]
        select_id = uuid.uuid4().hex
        owner.send(type="select_primary", id=select_id, generation=owner.generation,
                   session=sid, instance=owner.capabilities["instance"],
                   expected_settings_revision=state["settings_revision"], provider="codex",
                   model="host-model", effort="medium")
        selected = owner.result(select_id)
        self.assertEqual((selected.get("operation"), selected.get("status"),
                          selected.get("changed")),
                         ("select_primary", "committed", True), selected)
        selection = self.wait_event(journal, "model_selection_changed", first_bound["seq"])
        selection_bound = read_boundary(journal)
        self.assertEqual(len(server.requests), 1)
        self.assertEqual(warm_cold(selection_bound)["rows"], first_page["rows"])
        owner.until("state", lambda row: row["state"]["seq"] >= selection["seq"])

        selected_state = owner.states[-1] if owner.states else owner.until("state")["state"]
        self.assertEqual(selected_state["protected_direct_revision"],
                         selected_state["settings_revision"])
        selected_direct = owner.direct_request(prompts[1], selection_bound,
            protected_direct_revision=selected_state["protected_direct_revision"])
        owner.send(**selected_direct)
        second_receipt = owner.result(selected_direct["id"])
        self.assertEqual((second_receipt["status"], second_receipt["event"]),
                         ("committed", "input_received"))
        self.assertEqual(second_receipt["expected"]["protected_direct_revision"],
                         selected_direct["protected_direct_revision"])
        second_terminal = self.wait_event(journal, "response_completed", selection["seq"])
        self.wait_event(journal, "turn_completed", second_terminal["seq"])
        second_bound = read_boundary(journal)
        second_page = warm_cold(second_bound)
        self.assertEqual(len(second_page["rows"]), 4)
        self.assertEqual([row["text"] for row in second_page["rows"][-2:]], [
            "question <redacted:secret> then <redacted:secret>",
            "answer <redacted:secret> then <redacted:secret>",
        ])

        owner.close()
        terminal = self.managed_attach(configuration, journal)
        terminal.until(b"READY>", 8)
        calls_before_return = len(calls)
        os.write(terminal.master, b"/model gateway/host-model/medium\r")
        terminal.until_after(
            b"model for next turn: gateway / host-model / medium (until changed)", b"READY>", 8)
        returned = self.wait_event(journal, "model_selection_changed", second_bound["seq"])
        return_bound = read_boundary(journal)
        self.assertEqual(len(calls), calls_before_return)
        self.assertEqual(warm_cold(return_bound)["rows"], second_page["rows"])
        terminal.close()

        owner = View(journal.parent)
        self.addCleanup(owner.close)
        owner.bind()
        owner.until("state", lambda row: row["state"]["seq"] >= returned["seq"])
        final_receipt = owner.result(owner.submit(prompts[2]))
        self.assertEqual((final_receipt["status"], final_receipt["event"]),
                         ("committed", "input_received"))
        final_terminal = self.wait_event(journal, "response_completed", returned["seq"])
        self.wait_event(journal, "turn_completed", final_terminal["seq"])
        final_bound = read_boundary(journal)
        final_page = warm_cold(final_bound)
        self.assertEqual(len(final_page["rows"]), 6)
        self.assertEqual([row["text"] for row in final_page["rows"]], [
            text for _ in range(3) for text in (
                "question <redacted:secret> then <redacted:secret>",
                "answer <redacted:secret> then <redacted:secret>")
        ])
        encoded = json.dumps(final_page)
        for value in values:
            self.assertNotIn(value, encoded)
            self.assertNotIn(value, json.dumps(observer.states))

        self.assertEqual([(path, auth, account_id) for path, auth, account_id, _ in calls], [
            ("/v1/responses", "Bearer " + gateway, None),
            ("/responses", "Bearer " + old_access, account),
            ("/oauth/token", None, None),
            ("/responses", "Bearer " + new_access, account),
            ("/v1/responses", "Bearer " + gateway, None),
        ])
        subscription = [wire for path, _, _, wire in calls if path == "/responses"]
        self.assertEqual(len(subscription), 2)
        self.assertEqual(subscription[0], subscription[1])
        self.assertEqual(len(server.requests), 3)
        self.assertEqual([request["model"] for request in server.requests],
                         ["host-model", "host-model", "host-model"])
        prior = json.dumps(server.requests[2]["input"])
        self.assertIn(prompts[0], prior)
        self.assertIn(prompts[1], prior)
        self.assertIn("answer " + old_access + " then " + new_access, prior)

        fallback_prompt = f"synthetic managed fallback {gateway} then {catalog_access}"
        fallback_calls = len(calls)
        fallback_receipt = owner.result(owner.submit(fallback_prompt))
        self.assertEqual((fallback_receipt["status"], fallback_receipt["event"]),
                         ("committed", "input_received"))
        fallback_terminal = self.wait_event(journal, "response_completed", final_terminal["seq"])
        fallback_end = self.wait_event(journal, "turn_completed", fallback_terminal["seq"])
        fallback_bound = read_boundary(journal)
        fallback_state = owner.until(
            "state", lambda row: not row["state"]["active"] and
            row["state"]["seq"] >= fallback_end["seq"])["state"]
        self.assertEqual(fallback_state["last_completed_response"], {
            "turn_id": fallback_terminal["data"]["turn_id"],
            "response_id": fallback_terminal["data"]["response_id"],
            "seq": fallback_terminal["seq"], "provider": "codex", "model": "host-model",
            "effort": "medium", "fallback": True,
        })
        self.assertEqual(fallback_state["provider"], "gateway")
        fallback_page = warm_cold(fallback_bound)
        fallback_events = [
            (row["seq"], row["type"], row["data"])
            for row in read_events(journal) if row["seq"] > final_bound["seq"]
        ]
        self.assertEqual(len(fallback_page["rows"]), 8,
                         (fallback_page, fallback_state, fallback_events))
        self.assertEqual([row["text"] for row in fallback_page["rows"][-2:]], [
            "synthetic managed fallback <redacted:secret> then <redacted:secret>",
            "answer <redacted:secret> then <redacted:secret>",
        ])
        self.assertEqual([(path, auth, account_id)
            for path, auth, account_id, _ in calls[fallback_calls:]], [
                ("/v1/responses", "Bearer " + gateway, None),
                (calls[fallback_calls + 1][0], "Bearer " + new_access, account),
                ("/oauth/token", None, None),
                (calls[fallback_calls + 3][0], "Bearer " + catalog_access, account),
                ("/oauth/token", None, None),
                ("/responses", "Bearer " + fallback_access, account),
            ])
        self.assertTrue(calls[fallback_calls + 1][0].startswith("/models?client_version="))
        self.assertTrue(calls[fallback_calls + 3][0].startswith("/models?client_version="))
        self.assertEqual(server.catalog_requests, 1)
        self.assertEqual([path for path, _ in server.fallback_requests],
                         ["/v1/responses", "/responses"])
        gateway_fallback = server.fallback_requests[0][1]
        subscription_fallback = server.fallback_requests[1][1]
        self.assertNotIn("access_programs", gateway_fallback)
        self.assertEqual(subscription_fallback["access_programs"],
                         {"cyber": "daybreak_blue"})

        self.assertEqual(fallback_state["protected_direct_revision"],
                         fallback_state["settings_revision"])
        after_fallback_prompt = f"after fallback primary {gateway} then {old_access}"
        after_fallback = owner.direct_request(after_fallback_prompt, fallback_bound,
            protected_direct_revision=fallback_state["protected_direct_revision"])
        owner.send(**after_fallback)
        after_fallback_receipt = owner.result(after_fallback["id"])
        self.assertEqual((after_fallback_receipt["status"], after_fallback_receipt["event"]),
                         ("committed", "input_received"))
        after_fallback_terminal = self.wait_event(
            journal, "response_completed", fallback_terminal["seq"])
        self.wait_event(journal, "turn_completed", after_fallback_terminal["seq"])
        after_fallback_bound = read_boundary(journal)
        after_fallback_page = warm_cold(after_fallback_bound)
        self.assertEqual(len(after_fallback_page["rows"]), 10)
        self.assertEqual([row["text"] for row in after_fallback_page["rows"][-2:]], [
            "after fallback primary <redacted:secret> then <redacted:secret>",
            "answer <redacted:secret> then <redacted:secret>",
        ])
        self.assertEqual(calls[-1][:3],
                         ("/v1/responses", "Bearer " + gateway, None))
        self.assertNotIn("access_programs", server.requests[-1])

        refused_receipt = owner.result(owner.submit("synthetic refused continuation"))
        self.assertEqual(refused_receipt["status"], "committed", refused_receipt)
        refused_terminal = self.wait_event(
            journal, "response_completed", after_fallback_terminal["seq"])
        self.wait_event(journal, "turn_completed", refused_terminal["seq"])
        refused_bound = read_boundary(journal)
        hold = {"type": "coverage_hold", "reason": "unsupported", "rows": []}
        self.assertEqual(warm_cold(refused_bound), hold)
        self.assertEqual(warm_cold(final_bound), final_page)
        clean_receipt = owner.result(owner.submit(f"clean after refusal {gateway}"))
        clean_terminal = self.wait_event(journal, "response_completed", refused_terminal["seq"])
        self.wait_event(journal, "turn_completed", clean_terminal["seq"])
        clean_bound = read_boundary(journal)
        self.assertEqual(warm_cold(clean_bound), hold)
        self.assertEqual(warm_cold(final_bound), final_page)
        self.assertEqual((refused_receipt["status"], clean_receipt["status"]),
                         ("committed", "committed"))

        self.assertEqual(len(server.requests), 6)
        self.assertEqual([(path, auth, account_id) for path, auth, account_id, _ in calls[-2:]], [
            ("/v1/responses", "Bearer " + gateway, None),
            ("/v1/responses", "Bearer " + gateway, None),
        ])

        diagnostic_receipt = owner.result(owner.submit("synthetic mixed diagnostic"))
        self.assertEqual(diagnostic_receipt["status"], "committed", diagnostic_receipt)
        failed_response = self.wait_event(journal, "response_failed", clean_bound["seq"])
        self.wait_event(journal, "turn_failed", failed_response["seq"])
        self.assertEqual(failed_response["data"]["message"], "provider HTTP 400")
        owner.close()
        verbose_terminal = self.managed_attach(configuration, journal)
        verbose_terminal.until(b"READY>", 8)
        verbose_terminal.output.clear()
        os.write(verbose_terminal.master, b"/verbose 6\r")
        verbose_terminal.until(b"READY>", 8)
        verbose_terminal.output.clear()
        os.write(verbose_terminal.master, b"synthetic mixed diagnostic verbose\r")
        verbose_failed = self.wait_event(journal, "response_failed", failed_response["seq"])
        self.wait_event(journal, "turn_failed", verbose_failed["seq"])
        self.assertEqual(verbose_failed["data"]["message"], "provider HTTP 400")
        verbose_output = verbose_terminal.until(b"READY>", 8)
        verbose_terminal.close()
        protected_diagnostics = json.dumps([
            row for row in read_events(journal)
            if row["seq"] >= failed_response["seq"] and
            row["type"] in ("response_capacity_rejected", "response_failed", "turn_failed")])
        for value in (old_access, new_access, "synthetic-replacement-access", diagnostic_reason):
            self.assertNotIn(value, protected_diagnostics)
            self.assertNotIn(value, json.dumps(observer.states))
            self.assertNotIn(value.encode(), verbose_output)

        owner = View(journal.parent)
        self.addCleanup(owner.close)
        owner.bind()
        policy_receipt = owner.result(owner.submit("synthetic mixed policy diagnostic"))
        self.assertEqual(policy_receipt["status"], "committed", policy_receipt)
        policy_failed = self.wait_event(journal, "response_failed", verbose_failed["seq"])
        self.wait_event(journal, "turn_failed", policy_failed["seq"])
        self.assertEqual(policy_failed["data"]["policy"], {
            "code": "provider_policy", "type": "policy",
            "clarification_skipped": "terminal_policy",
        })
        policy_diagnostics = json.dumps(policy_failed)
        for value in (old_access, new_access, diagnostic_reason,
                      "synthetic_policy_", "synthetic_refusal_"):
            self.assertNotIn(value, policy_diagnostics)
        before = journal.read_bytes()
        before_requests = len(server.requests)
        before_calls = len(calls)
        current = observer.until("state", lambda row: not row["state"]["active"] and
                                 row["state"]["seq"] >= policy_failed["seq"])["state"]
        owner_pid = struct.unpack("3i", owner.peer.getsockopt(
            socket.SOL_SOCKET, socket.SO_PEERCRED, 12))[0]
        limits = resource.prlimit(owner_pid, resource.RLIMIT_FSIZE)
        uncertain_id = uuid.uuid4().hex
        try:
            resource.prlimit(owner_pid, resource.RLIMIT_FSIZE, (len(before), limits[1]))
            owner.send(type="select_primary", id=uncertain_id, generation=owner.generation,
                       session=sid, instance=owner.capabilities["instance"],
                       expected_settings_revision=current["settings_revision"],
                       provider="codex", model="host-model", effort="medium")
            uncertain = owner.result(uncertain_id)
        finally:
            resource.prlimit(owner_pid, resource.RLIMIT_FSIZE, limits)
        self.assertEqual((uncertain["operation"], uncertain["status"], uncertain["seq"]),
                         ("select_primary", "unknown", 0))
        self.assertEqual(journal.read_bytes(), before)
        self.assertEqual(warm_cold(final_bound), final_page)
        self.assertEqual((len(server.requests), len(calls)), (before_requests, before_calls))

        self.stop_managed(owner)

        instructions_prompt = "synthetic mixed instructions"
        (instructions_root, instructions_state, instructions_sid, instructions_journal,
         instructions_observer, instructions_owner, instructions_id) = launch_variant(
            "snag-managed-instructions-", "Synthetic Subscription Instructions",
            instructions_prompt,
            lambda text: text.replace("read_agents_md = false", "read_agents_md = true"),
            f"Keep the synthetic value {old_access} private.\n")
        instructions_request = instructions_owner.submit(
            instructions_prompt, request=instructions_id)
        instructions_result = {}

        def wait_instructions_result():
            instructions_result["receipt"] = instructions_owner.result(instructions_request)

        instructions_waiter = threading.Thread(target=wait_instructions_result)
        instructions_waiter.start()
        self.addCleanup(instructions_waiter.join, 8)
        self.addCleanup(instructions_release.set)
        self.assertTrue(instructions_reached.wait(5), "provider did not receive instructed turn")
        instructions_started = self.wait_event(instructions_journal, "response_started")
        instructions_release.set()
        instructions_waiter.join(8)
        self.assertFalse(instructions_waiter.is_alive(), "instructed turn did not finish")
        self.assertEqual(instructions_result["receipt"]["status"], "committed")
        instructions_terminal = self.wait_event(
            instructions_journal, "response_completed", instructions_started["seq"])
        self.wait_event(instructions_journal, "turn_completed", instructions_terminal["seq"])
        instructions_bound = read_boundary(instructions_journal)
        instructions_scope = {
            "watermark": instructions_bound,
            "first": 1,
            "last": instructions_bound["seq"],
            "instance": instructions_observer.capabilities["instance"],
            "initial": {"seq": instructions_result["receipt"]["seq"],
                        "id": instructions_id},
            "directory": self.file_identity(instructions_journal.parent),
            "journal": self.file_identity(instructions_journal),
        }
        instructions_pager = self.open_protected(
            instructions_root, instructions_state, instructions_sid, values)
        self.assertEqual(self.protected_reply(instructions_pager, values,
            self.pair_request(instructions_scope, instructions_bound)), hold)
        (instructions_root / "AGENTS.md").unlink()
        clean_instructions = instructions_owner.result(
            instructions_owner.submit("clean after mixed instructions"))
        self.assertEqual(clean_instructions["status"], "committed")
        clean_instructions_terminal = self.wait_event(
            instructions_journal, "response_completed", instructions_terminal["seq"])
        self.wait_event(
            instructions_journal, "turn_completed", clean_instructions_terminal["seq"])
        clean_instructions_bound = read_boundary(instructions_journal)
        self.assertEqual(self.protected_reply(instructions_pager, values,
            self.pair_request(instructions_scope, clean_instructions_bound)), hold)
        for value in values:
            self.assertNotIn(value, json.dumps(instructions_observer.states))
        self.stop_managed(instructions_owner)

        def retry_scenario(prompt, attempts, *, ordinary=False):
            def retry_config(text):
                text = text.replace("retry_auto = false", "retry_auto = true")
                if not ordinary:
                    # The selectable Gateway profile uses ordinary retry without fixed fallback.
                    text = text.replace("fallback_model = codex/host-model/medium\n", "")
                    text = text.replace("fallback_daybreak = true\n", "")
                return text

            (_, _, _, retry_journal, retry_observer, retry_owner, retry_id) = launch_variant(
                "snag-managed-retry-", "Synthetic Subscription Retry", prompt,
                retry_config, ordinary=ordinary)
            retry_receipt = retry_owner.result(retry_owner.submit(prompt, request=retry_id))
            self.assertEqual(retry_receipt["status"], "committed")
            retry_failed = self.wait_event(retry_journal, "turn_failed")
            retry_observer.until("state", lambda row: not row["state"]["active"] and
                                 row["state"]["seq"] >= retry_failed["seq"])
            self.assertEqual(server.retry_failures[prompt], attempts)
            retry_diagnostics = json.dumps([
                row for row in read_events(retry_journal)
                if row["type"] in ("response_failed", "turn_failed")])
            for value in (old_access, new_access, "first retry detail", "second retry detail"):
                self.assertNotIn(value, retry_diagnostics)
            if ordinary:
                self.assertIn("ordinary retry detail A", retry_diagnostics)
                if attempts == 3:
                    self.assertIn("ordinary retry detail B", retry_diagnostics)
            self.stop_managed(retry_owner)

        retry_scenario("synthetic mixed retry duplicate", 2)
        retry_scenario("synthetic mixed retry changed", 3)
        retry_scenario("synthetic ordinary retry duplicate", 2, ordinary=True)
        retry_scenario("synthetic ordinary retry changed", 3, ordinary=True)

        reload_id = uuid.uuid4().hex
        reload_prompt = "synthetic reload account fence"
        reload_initial = hashlib.sha256((reload_id + hashlib.sha256(
            reload_prompt.encode()).hexdigest()).encode()).hexdigest()
        reload_args = list(args)
        reload_args[8] = "Synthetic Subscription Reload"
        reload_args[12] = reload_initial
        reload_sid, reload_front, reload_master = self.managed_new_frontend(
            root, reload_args, binary=TRANSPORT, environment=overrides)
        reload_journal = dotdir / "sessions" / reload_sid / "journal.bin"
        self.managed_new_observer(reload_journal.parent, reload_front)
        self.wait_terminal(reload_master.fileno(), b"READY>")
        reload_master.close()
        reload_front.wait(timeout=8)
        reload_owner = View(reload_journal.parent)
        self.addCleanup(reload_owner.close)
        reload_owner.bind()
        reload_receipt = reload_owner.result(
            reload_owner.submit(reload_prompt, request=reload_id))
        reload_terminal = self.wait_event(reload_journal, "response_completed")
        self.wait_event(reload_journal, "turn_completed", reload_terminal["seq"])
        reload_floor = [reload_terminal["seq"]]

        def reload_select(target):
            state = reload_owner.states[-1] if reload_owner.states else None
            if not state or state["active"] or state["seq"] < reload_floor[0]:
                state = reload_owner.until("state", lambda row: not row["state"]["active"] and
                                           row["state"]["seq"] >= reload_floor[0])["state"]
            selection_id = uuid.uuid4().hex
            reload_owner.send(type="select_primary", id=selection_id,
                              generation=reload_owner.generation, session=reload_sid,
                              instance=reload_owner.capabilities["instance"],
                              expected_settings_revision=state["settings_revision"],
                              provider=target, model="host-model", effort="medium")
            reply = reload_owner.result(selection_id)
            self.assertEqual((reply.get("operation"), reply.get("status"),
                              reply.get("changed")),
                             ("select_primary", "committed", True), reply)
            selection = self.wait_event(
                reload_journal, "model_selection_changed", state["seq"])
            reload_floor[0] = selection["seq"]

        reload_select("codex")
        reload_owner.close()
        wrong_credential = valid_credential | {
            "access_token": "synthetic-replacement-access",
            "account_id": "synthetic-replacement-account",
        }
        auth.write_text(json.dumps(wrong_credential))
        active_reload = self.managed_attach(configuration, reload_journal)
        active_reload.until(b"READY>", 8)
        os.write(active_reload.master, b"/configure\r")
        active_reload.until_after(
            b"subscription account is unavailable or changed", b"READY>", 8)
        active_reload.close()
        wrong_calls = len(calls)
        wrong_requests = len(server.requests)
        wrong_owner = View(reload_journal.parent)
        self.addCleanup(wrong_owner.close)
        wrong_owner.bind()
        wrong_state = wrong_owner.until(
            "state", lambda row: not row["state"]["active"])["state"]
        wrong_selection_id = uuid.uuid4().hex
        wrong_owner.send(type="select_primary", id=wrong_selection_id,
                         generation=wrong_owner.generation, session=reload_sid,
                         instance=wrong_owner.capabilities["instance"],
                         expected_settings_revision=wrong_state["settings_revision"],
                         provider="codex", model="host-model", effort="medium")
        wrong_selection = wrong_owner.result(wrong_selection_id)
        self.assertEqual((wrong_selection["operation"], wrong_selection["status"]),
                         ("select_primary", "committed"), wrong_selection)
        self.assertFalse(wrong_selection["changed"], wrong_selection)
        wrong_submit = wrong_owner.result(
            wrong_owner.submit("original subscription account after rejected replacement"))
        self.assertEqual(wrong_submit["status"], "committed", wrong_submit)
        wrong_terminal = self.wait_event(
            reload_journal, "response_completed", reload_floor[0])
        wrong_end = self.wait_event(reload_journal, "turn_completed", wrong_terminal["seq"])
        reload_floor[0] = wrong_end["seq"]
        self.assertEqual(len(server.requests), wrong_requests + 1)
        self.assertGreater(len(calls), wrong_calls)
        self.assertTrue(all(account_id != "synthetic-replacement-account" and
                            authorization != "Bearer synthetic-replacement-access"
                            for _, authorization, account_id, _ in calls[wrong_calls:]))
        wrong_owner.close()
        auth.write_text(json.dumps(valid_credential))
        same_account_reload = self.managed_attach(configuration, reload_journal)
        same_account_reload.until(b"READY>", 8)
        os.write(same_account_reload.master, b"/configure\r")
        same_account_reload.until_after(b"configuration reloaded", b"READY>", 8)
        same_account_reload.close()
        reload_owner = View(reload_journal.parent)
        self.addCleanup(reload_owner.close)
        reload_owner.bind()
        renewal_calls = len(calls)
        renewed = reload_owner.result(
            reload_owner.submit("same subscription account after protection loss"))
        self.assertEqual(renewed["status"], "committed", renewed)
        renewed_terminal = self.wait_event(
            reload_journal, "response_completed", reload_floor[0])
        renewed_end = self.wait_event(
            reload_journal, "turn_completed", renewed_terminal["seq"])
        reload_floor[0] = renewed_end["seq"]
        self.assertEqual([(path, authorization, account_id)
            for path, authorization, account_id, _ in calls[renewal_calls:]], [
                ("/responses", "Bearer " + old_access, account),
                ("/oauth/token", None, None),
                ("/responses", "Bearer " + new_access, account),
            ])
        reload_select("gateway")
        reload_owner.close()
        auth.write_text(json.dumps(wrong_credential))
        dormant_reload = self.managed_attach(configuration, reload_journal)
        dormant_reload.until(b"READY>", 8)
        os.write(dormant_reload.master, b"/configure\r")
        dormant_reload.until_after(
            b"subscription account is unavailable or changed", b"READY>", 8)
        dormant_reload.close()
        auth.write_text(json.dumps(valid_credential))
        same_account_reload = self.managed_attach(configuration, reload_journal)
        same_account_reload.until(b"READY>", 8)
        os.write(same_account_reload.master, b"/configure\r")
        same_account_reload.until_after(b"configuration reloaded", b"READY>", 8)
        same_account_reload.close()
        reload_owner = View(reload_journal.parent)
        self.addCleanup(reload_owner.close)
        reload_owner.bind()
        self.assertEqual(reload_receipt["status"], "committed")
        self.stop_managed(reload_owner)

        reasoning_id = uuid.uuid4().hex
        reasoning_prompt = "synthetic first mixed reasoning"
        reasoning_initial = hashlib.sha256((reasoning_id + hashlib.sha256(
            reasoning_prompt.encode()).hexdigest()).encode()).hexdigest()
        reasoning_args = list(args)
        reasoning_args[8] = "Synthetic Subscription Reasoning"
        reasoning_args[12] = reasoning_initial
        reasoning_sid, reasoning_front, reasoning_master = self.managed_new_frontend(
            root, reasoning_args, binary=TRANSPORT, environment=overrides)
        reasoning_journal = dotdir / "sessions" / reasoning_sid / "journal.bin"
        reasoning_observer = self.managed_new_observer(
            reasoning_journal.parent, reasoning_front)
        self.wait_terminal(reasoning_master.fileno(), b"READY>")
        reasoning_master.close()
        reasoning_front.wait(timeout=8)
        reasoning_owner = View(reasoning_journal.parent)
        self.addCleanup(reasoning_owner.close)
        reasoning_owner.bind()
        reasoning_receipt = reasoning_owner.result(
            reasoning_owner.submit(reasoning_prompt, request=reasoning_id))
        reasoning_terminal = self.wait_event(reasoning_journal, "response_completed")
        self.wait_event(reasoning_journal, "turn_completed", reasoning_terminal["seq"])
        reasoning_bound = read_boundary(reasoning_journal)
        reasoning_scope = {
            "watermark": reasoning_bound,
            "first": 1,
            "last": reasoning_bound["seq"],
            "instance": reasoning_observer.capabilities["instance"],
            "initial": {"seq": reasoning_receipt["seq"], "id": reasoning_id},
            "directory": self.file_identity(reasoning_journal.parent),
            "journal": self.file_identity(reasoning_journal),
        }
        reasoning_pager = self.open_protected(
            root, dotdir, reasoning_sid, values)
        reasoning_request = self.pair_request(reasoning_scope, reasoning_bound)
        reasoning_page = self.protected_reply(reasoning_pager, values, reasoning_request)
        self.assertEqual(reasoning_page["type"], "protected_pairs_page")
        self.assertEqual([row["text"] for row in reasoning_page["rows"]], [
            "synthetic first mixed reasoning",
            "reasoned answer <redacted:secret> then <redacted:secret>",
        ])
        clean_reasoning = reasoning_owner.result(
            reasoning_owner.submit("synthetic second mixed reasoning"))
        self.assertEqual(clean_reasoning["status"], "committed")
        clean_reasoning_terminal = self.wait_event(
            reasoning_journal, "response_completed", reasoning_terminal["seq"])
        self.wait_event(
            reasoning_journal, "turn_completed", clean_reasoning_terminal["seq"])
        clean_reasoning_bound = read_boundary(reasoning_journal)
        clean_reasoning_page = self.protected_reply(reasoning_pager, values,
            self.pair_request(reasoning_scope, clean_reasoning_bound))
        self.assertEqual(clean_reasoning_page["type"], "protected_pairs_page")
        self.assertEqual(len(clean_reasoning_page["rows"]), 4)
        self.assertEqual(clean_reasoning_page["rows"][:2], reasoning_page["rows"])
        self.stop_managed(reasoning_owner)
        reasoning_cold = self.open_protected(root, dotdir, reasoning_sid, values)
        self.assertEqual(self.protected_reply(reasoning_cold, values,
            self.pair_request(reasoning_scope, clean_reasoning_bound)), clean_reasoning_page)

        retention = tempfile.TemporaryDirectory(prefix="snag-managed-retention-")
        self.addCleanup(retention.cleanup)
        retention_root = Path(retention.name)
        retention_state = retention_root / "state"
        retention_auth = retention_root / "auth"
        retention_state.mkdir(mode=0o700)
        retention_auth.mkdir(mode=0o700)
        retention_key = retention_root / "gateway-key"
        retention_key.write_text(gateway + "\n")
        retention_key.chmod(0o600)
        retention_credential = retention_auth / "codex.chatgpt.json"
        retention_credential.write_text(json.dumps(valid_credential))
        retention_credential.chmod(0o600)
        tag_synthetic_login(retention_credential)
        retention_text = config.replace(str(key), str(retention_key))
        retention_config = retention_root / "frozen.ini"
        retention_config.write_text(retention_text)
        retention_config.chmod(0o600)
        retention_digest = hashlib.sha256(retention_text.encode()).hexdigest()
        retention_id = uuid.uuid4().hex
        # The test transport sets a limited budget after the real cold witness.
        retention_prompt = "synthetic retention seed"
        retention_initial = hashlib.sha256((retention_id + hashlib.sha256(
            retention_prompt.encode()).hexdigest()).encode()).hexdigest()
        retention_args = ["--internal-managed-new-v1", "--dotdir", str(retention_state),
                          "--config", str(retention_config), "--auth-dir", str(retention_auth),
                          "--name", "Synthetic Retention Loss", "--config-sha256",
                          retention_digest, "--initial-sha256", retention_initial,
                          "--allow-primary-selection"]
        retention_sid, retention_front, retention_master = self.managed_new_frontend(
            retention_root, retention_args, binary=TRANSPORT, environment=overrides)
        retention_journal = retention_state / "sessions" / retention_sid / "journal.bin"
        retention_observer = self.managed_new_observer(
            retention_journal.parent, retention_front)
        self.wait_terminal(retention_master.fileno(), b"READY>")
        retention_master.close()
        retention_front.wait(timeout=8)
        retention_owner = View(retention_journal.parent)
        self.addCleanup(retention_owner.close)
        retention_owner.bind()
        retention_receipt = retention_owner.result(
            retention_owner.submit(retention_prompt, request=retention_id))
        self.assertEqual(retention_receipt["status"], "committed")
        retention_terminal = self.wait_event(retention_journal, "response_completed")
        self.wait_event(retention_journal, "turn_completed", retention_terminal["seq"])
        retention_bound = read_boundary(retention_journal)
        retention_scope = {
            "watermark": retention_bound,
            "first": 1,
            "last": retention_bound["seq"],
            "instance": retention_observer.capabilities["instance"],
            "initial": {"seq": retention_receipt["seq"], "id": retention_id},
            "directory": self.file_identity(retention_journal.parent),
            "journal": self.file_identity(retention_journal),
        }
        retention_seed_pager = self.open_protected(
            retention_root, retention_state, retention_sid, values + [overflow_access])
        retention_page = self.protected_reply(retention_seed_pager, values + [overflow_access],
            self.pair_request(retention_scope, retention_bound))
        self.assertEqual(retention_page["type"], "protected_pairs_page")
        self.assertEqual([row["text"] for row in retention_page["rows"]], [
            retention_prompt, "answer <redacted:secret> then <redacted:secret>",
        ])
        retention_state_row = retention_observer.until(
            "state", lambda row: not row["state"]["active"] and
            row["state"]["seq"] >= retention_bound["seq"])["state"]
        retention_select = uuid.uuid4().hex
        retention_owner.send(type="select_primary", id=retention_select,
                             generation=retention_owner.generation, session=retention_sid,
                             instance=retention_owner.capabilities["instance"],
                             expected_settings_revision=
                                 retention_state_row["settings_revision"],
                             provider="codex", model="host-model", effort="medium")
        self.assertEqual(retention_owner.result(retention_select)["status"], "committed")
        retention_credential.write_text(json.dumps(valid_credential | {
            "access_token": overflow_access,
        }))
        retention_calls = len(calls)
        retained = retention_owner.result(
            retention_owner.submit("synthetic retention overflow continuation"))
        self.assertEqual(retained["status"], "committed", retained)
        retained_terminal = self.wait_event(
            retention_journal, "response_completed", retention_bound["seq"])
        self.wait_event(retention_journal, "turn_completed", retained_terminal["seq"])
        retained_bound = read_boundary(retention_journal)
        retention_pager = self.open_protected(
            retention_root, retention_state, retention_sid, values + [overflow_access])
        self.assertEqual(self.protected_reply(retention_pager, values + [overflow_access],
            self.pair_request(retention_scope, retained_bound)), hold)
        retained_clean = retention_owner.result(
            retention_owner.submit("clean after retention failure"))
        self.assertEqual(retained_clean["status"], "committed", retained_clean)
        retained_clean_terminal = self.wait_event(
            retention_journal, "response_completed", retained_terminal["seq"])
        self.wait_event(
            retention_journal, "turn_completed", retained_clean_terminal["seq"])
        retained_clean_bound = read_boundary(retention_journal)
        self.assertEqual(self.protected_reply(retention_pager, values + [overflow_access],
            self.pair_request(retention_scope, retained_clean_bound)), hold)
        retention_requests = calls[retention_calls:]
        self.assertEqual([(path, authorization, account_id)
            for path, authorization, account_id, _ in retention_requests], [
                ("/responses", "Bearer " + old_access, account),
                ("/responses", "Bearer " + overflow_access, account),
                ("/responses", "Bearer " + overflow_access, account),
            ])
        self.assertEqual(retention_requests[0][3], retention_requests[1][3])
        self.stop_managed(retention_owner)

        compact_prompt = (
            f"synthetic automatic compaction below threshold {gateway} then {old_access}")
        (compact_root, compact_state, compact_sid, compact_journal, compact_observer,
         compact_owner, compact_id) = launch_variant(
            "snag-managed-auto-compact-", "Synthetic Subscription Automatic Compaction",
            compact_prompt, lambda text: text.replace(
                "auto_compact_input_tokens = 0", "auto_compact_input_tokens = 50000"))
        compact_calls = len(calls)
        compact_receipt = compact_owner.result(
            compact_owner.submit(compact_prompt, request=compact_id))
        self.assertEqual(compact_receipt["status"], "committed", compact_receipt)
        compact_first_terminal = self.wait_event(compact_journal, "response_completed")
        compact_first_end = self.wait_event(
            compact_journal, "turn_completed", compact_first_terminal["seq"])
        compact_first_bound = read_boundary(compact_journal)
        compact_scope = {
            "watermark": compact_first_bound,
            "first": 1,
            "last": compact_first_bound["seq"],
            "instance": compact_observer.capabilities["instance"],
            "initial": {"seq": compact_receipt["seq"], "id": compact_id},
            "directory": self.file_identity(compact_journal.parent),
            "journal": self.file_identity(compact_journal),
        }
        compact_pager = self.open_protected(
            compact_root, compact_state, compact_sid, values)

        def compact_warm_cold(bound):
            request = self.pair_request(compact_scope, bound)
            warm = self.protected_reply(compact_pager, values, request)
            cold = self.protected_reply(
                self.open_protected(compact_root, compact_state, compact_sid, values),
                values, request)
            self.assertEqual(cold, warm)
            return warm

        compact_first_page = compact_warm_cold(compact_first_bound)
        self.assertEqual([row["text"] for row in compact_first_page["rows"]], [
            "synthetic automatic compaction below threshold <redacted:secret> then "
            "<redacted:secret>",
            "answer <redacted:secret> then <redacted:secret>",
        ])
        self.assertFalse(compaction_reached.is_set())
        self.assertFalse(any(row["type"] == "compaction_started"
                             for row in read_events(compact_journal)))
        self.assertEqual([(path, authorization, account_id)
            for path, authorization, account_id, _ in calls[compact_calls:]], [
                ("/v1/responses", "Bearer " + gateway, None),
            ])
        compaction_expected.set()
        compact_second_prompt = (
            f"synthetic automatic compaction crossing threshold {gateway} then {old_access}")
        compact_second = compact_owner.result(compact_owner.submit(compact_second_prompt))
        self.assertEqual(compact_second["status"], "committed", compact_second)
        compact_second_terminal = self.wait_event(
            compact_journal, "response_completed", compact_first_end["seq"])
        self.assertEqual(compact_second_terminal["data"]["usage"]["input_tokens"], 60000)
        compact_second_end = self.wait_event(
            compact_journal, "turn_completed", compact_second_terminal["seq"])
        self.assertTrue(compaction_reached.wait(5), "automatic compaction did not reach provider")
        compact_started = self.wait_event(
            compact_journal, "compaction_started", compact_second_end["seq"])
        self.assertLess(compact_second_terminal["seq"], compact_second_end["seq"])
        self.assertLess(compact_second_end["seq"], compact_started["seq"])
        self.assertEqual(compact_started["data"]["reason"], "proactive")
        compact_started_bound = read_boundary(compact_journal)
        output = subprocess.check_output(
            [str(READER), "--storage-records", str(compact_journal)], timeout=5)
        projections = []
        cursor = 0
        while cursor < len(output):
            size, seq, _, kind, version, flags = struct.unpack_from(
                "<QQQHHI", output, cursor)
            self.assertGreaterEqual(size, 32)
            self.assertLessEqual(cursor + size, len(output))
            if kind == 0x8002:
                body = output[cursor + 32:cursor + size]
                self.assertTrue(all(value.encode() not in body for value in values),
                                "projection includes a synthetic credential")
                projections.append((seq, version, flags, json.loads(body)))
            cursor += size
        self.assertEqual([(version, flags) for _, version, flags, _ in projections],
                         [(2, 1), (3, 1)])
        first_seq, _, _, first_projection = projections[0]
        self.assertEqual(first_seq, compact_first_terminal["seq"] + 1)
        self.assertEqual((first_projection["session"], first_projection["instance"],
                          first_projection["terminal"]["seq"]),
                         (compact_sid, compact_scope["instance"],
                          compact_first_terminal["seq"]))
        second_seq, _, _, second_projection = projections[1]
        self.assertEqual(second_seq, compact_second_terminal["seq"] + 1)
        self.assertEqual((second_projection["session"], second_projection["instance"]),
                         (compact_sid, compact_scope["instance"]))
        self.assertEqual(second_projection["terminal"]["seq"],
                         compact_second_terminal["seq"])
        self.assertEqual((second_projection["turn"], second_projection["response"]),
                         (compact_second_end["data"]["turn_id"],
                          compact_second_end["data"]["final_response_id"]))
        self.assertEqual(second_projection["response"],
                         compact_second_terminal["data"]["response_id"])
        second_item, = compact_second_terminal["data"]["items"]
        self.assertEqual(compact_second_end["data"]["final_item_id"],
                         second_item["local_item_id"])
        second_input = second_projection["input"]
        self.assertEqual((second_input["seq"], second_input["source"],
                          second_input["request"], second_input["id"]),
                         (compact_second["seq"], "submit", compact_second["id"],
                          f"event/{compact_second['seq']}/input_received"))
        self.assertEqual(second_input["text"],
                         "synthetic automatic compaction crossing threshold "
                         "<redacted:secret> then <redacted:secret>")
        second_row, = second_projection["rows"]
        self.assertEqual((second_row["id"], second_row["text"]),
                         (second_projection["response"] + "/0",
                          "answer <redacted:secret> then <redacted:secret>"))
        self.assertLess(second_seq, compact_second_end["seq"])
        self.assertLess(compact_second_end["seq"], compact_started["seq"])
        self.assertEqual(compact_warm_cold(compact_first_bound), compact_first_page)
        self.assertEqual(compact_warm_cold(compact_started_bound), hold)
        self.assertEqual([(path, authorization, account_id)
            for path, authorization, account_id, _ in calls[compact_calls:]], [
                ("/v1/responses", "Bearer " + gateway, None),
                ("/v1/responses", "Bearer " + gateway, None),
                ("/v1/responses", "Bearer " + gateway, None),
            ])
        self.assertEqual(len(server.compaction_requests), 1)
        compaction_release.set()
        compact_completed = self.wait_event(
            compact_journal, "compaction_completed", compact_started["seq"])
        compact_observer.until("state", lambda row: not row["state"]["active"] and
                               row["state"]["seq"] >= compact_completed["seq"])
        compact_completed_bound = read_boundary(compact_journal)
        self.assertEqual(compact_warm_cold(compact_first_bound), compact_first_page)
        self.assertEqual(compact_warm_cold(compact_completed_bound), hold)
        self.assertEqual([(path, authorization, account_id)
            for path, authorization, account_id, _ in calls[compact_calls:]], [
                ("/v1/responses", "Bearer " + gateway, None),
                ("/v1/responses", "Bearer " + gateway, None),
                ("/v1/responses", "Bearer " + gateway, None),
            ])
        self.assertEqual((server.compaction_answers, len(server.compaction_requests)), (2, 1))
        self.stop_managed(compact_owner)
        compact_cold = self.open_protected(
            compact_root, compact_state, compact_sid, values)
        self.assertEqual(self.protected_reply(compact_cold, values,
            self.pair_request(compact_scope, compact_first_bound)), compact_first_page)
        self.assertEqual(self.protected_reply(compact_cold, values,
            self.pair_request(compact_scope, compact_completed_bound)), hold)

        key.unlink()
        auth.unlink()
        cold = self.open_protected(root, dotdir, sid, values)
        self.assertEqual(self.protected_reply(cold, values, self.pair_request(scope, final_bound)),
                         final_page)

    @unittest.skipUnless(sys.platform == "linux", "private managed startup requires Linux")
    def test_managed_primary_selection_append_fault_releases_detach(self):
        directory = tempfile.TemporaryDirectory(prefix="snag-managed-selection-fault-")
        self.addCleanup(directory.cleanup)
        self.managed_new_scenario(
            Path(directory.name), second="selection-fault", selection=True)

    @unittest.skipUnless(sys.platform == "linux", "private managed startup requires Linux")
    def test_managed_primary_selection_refusal_keeps_cancelled_timer_deferred(self):
        directory = tempfile.TemporaryDirectory(prefix="snag-managed-selection-cancel-")
        self.addCleanup(directory.cleanup)
        self.managed_new_scenario(
            Path(directory.name), second="selection-cancel", selection=True)

    @unittest.skipUnless(sys.platform == "linux", "private managed startup requires Linux")
    def test_managed_auth_directory_tracks_the_opened_selector(self):
        directory = tempfile.TemporaryDirectory(prefix="snag-managed-auth-directory-")
        self.addCleanup(directory.cleanup)
        root = Path(directory.name)
        authdir, replacement = root / "auth", root / "replacement"
        for path in (authdir, replacement):
            path.mkdir(mode=0o700)
        original_identity = self.file_identity(authdir)
        replacement_identity = self.file_identity(replacement)
        self.assertNotEqual(original_identity, replacement_identity)
        provider = FakeResponses()
        self.addCleanup(provider.close)
        config = f"""[agent]
provider = codex-lb
model = host-model
reasoning_effort = medium
auto_update = false
read_agents_md = false
[provider codex-lb]
auth = api_key
base_url = http://127.0.0.1:{provider.port}/v1
api_key = "{provider.credential}"
exact_token_count = false
[provider codex]
auth = chatgpt
base_url = https://chatgpt.com/backend-api/codex
"""

        def launch(name, text):
            dotdir = root / name
            dotdir.mkdir(mode=0o700)
            ini = dotdir / "frozen.ini"
            ini.write_text(text)
            ini.chmod(0o600)
            args = ["--internal-managed-new-v1", "--dotdir", str(dotdir), "--config", str(ini),
                    "--auth-dir", str(authdir), "--name", name, "--config-sha256",
                    hashlib.sha256(ini.read_bytes()).hexdigest(), "--initial-sha256", "0" * 64]
            sid, front, master = self.managed_new_frontend(root, args)
            session = dotdir / "sessions" / sid
            view = self.managed_new_observer(session, front)
            master.close()
            front.wait(timeout=8)
            return view, session

        field = "managed_auth_directory_v1"
        original, session = launch("Original", config)
        first = original.until("state")["state"]
        self.assertEqual(first.get(field), original_identity)
        self.assertIs(type(first["managed_new_off_v1"]), int)
        self.assertEqual(first["managed_new_off_v1"], 1)
        journal = session / "journal.bin"
        before = journal.read_bytes()
        authdir.rename(root / "original-auth")
        replacement.rename(authdir)
        self.assertEqual(self.file_identity(authdir), replacement_identity)
        reconnected = View(session)
        self.addCleanup(reconnected.close)
        self.assertEqual(reconnected.capabilities["instance"], original.capabilities["instance"])
        self.assertEqual(reconnected.until("state")["state"], first)

        fresh, _ = launch("Fresh", config)
        self.assertNotEqual(fresh.capabilities["instance"], original.capabilities["instance"])
        self.assertEqual(fresh.until("state")["state"][field], replacement_identity)
        token, _ = launch("Token", config.replace("auth = chatgpt", "auth = codex_token"))
        token_state = token.until("state")["state"]
        self.assertNotIn(field, token_state)
        self.assertEqual(token_state["managed_new_off_v1"], 1)

        legacy_dotdir = root / "legacy"
        legacy_dotdir.mkdir(mode=0o700)
        ini = legacy_dotdir / "config.ini"
        ini.write_text(config)
        ini.chmod(0o600)
        legacy = self.start_managed(BINARY, root, legacy_dotdir, authdir,
            {"NO_PROXY": "127.0.0.1", "no_proxy": "127.0.0.1",
             "https_proxy": "http://127.0.0.1:1", "ALL_PROXY": "http://127.0.0.1:1"},
            name="Legacy")
        legacy_frontend = legacy.fixture_frontend
        legacy_pid, _, _ = struct.unpack(
            "3i", legacy.peer.getsockopt(socket.SOL_SOCKET, socket.SO_PEERCRED, 12))
        legacy_pidfd = os.pidfd_open(legacy_pid)
        self.addCleanup(os.close, legacy_pidfd)
        legacy_state = legacy.states[-1] if legacy.states else legacy.until("state")["state"]
        self.assertNotIn(field, legacy_state)
        self.assertNotIn("managed_new_off_v1", legacy_state)
        self.assertEqual(provider.requests, [])
        self.assertEqual(provider.catalog_requests, [])
        self.assertEqual(journal.read_bytes(), before)

        original = RuntimeError("synthetic reader failure")
        caught = None
        try:
            raise original
        except RuntimeError as error:
            caught = error
            legacy.close()
            legacy_frontend.close()
        self.assertIs(caught, original)
        self.assertEqual(legacy_frontend.process.returncode, 0)
        self.assertTrue(select.select([legacy_pidfd], [], [], 0)[0])

    @unittest.skipUnless(sys.platform == "linux", "private managed startup requires Linux")
    def test_managed_goal_holds_retry_after_detach(self):
        self.managed_goal_failure(503)

    @unittest.skipUnless(sys.platform == "linux", "private managed startup requires Linux")
    def test_managed_goal_holds_compaction_after_detach(self):
        self.managed_goal_failure(400)

    def managed_goal_failure(self, status):
        directory = tempfile.TemporaryDirectory(prefix="snag-managed-goals-detach-")
        self.addCleanup(directory.cleanup)
        self.managed_new_scenario(Path(directory.name), goal_failure=status)

    @unittest.skipUnless(sys.platform == "linux", "private managed startup requires Linux")
    def test_managed_second_direct_turn_from_terminal(self):
        self.managed_second_scenario("terminal")

    @unittest.skipUnless(sys.platform == "linux", "private managed startup requires Linux")
    def test_managed_second_direct_turn_from_submit(self):
        self.managed_second_scenario("submit")

    @unittest.skipUnless(sys.platform == "linux", "private managed startup requires Linux")
    def test_managed_renamed_provider_protects_second_direct_turn(self):
        self.managed_second_scenario("terminal", profile="local-proxy")

    @unittest.skipUnless(sys.platform == "linux", "private managed startup requires Linux")
    def test_managed_renamed_provider_holds_changed_reload(self):
        self.managed_second_scenario("changed-config", profile="local-proxy")

    @unittest.skipUnless(sys.platform == "linux", "private managed startup requires Linux")
    def test_managed_conditional_submit_direct(self):
        self.managed_second_scenario("direct")

    @unittest.skipUnless(sys.platform == "linux", "private managed startup requires Linux")
    def test_managed_repeated_direct_turn_receipts(self):
        self.managed_second_scenario("repeat", profile="local-proxy")

    @unittest.skipUnless(sys.platform == "linux", "private managed startup requires Linux")
    def test_managed_repeated_direct_turn_holds_broken_suffix(self):
        self.managed_second_scenario("repeat-gap", profile="local-proxy")

    @unittest.skipUnless(sys.platform == "linux", "private managed startup requires Linux")
    def test_managed_second_direct_turn_holds_uncovered_input(self):
        for mode in ("reload", "worknote", "captured", "failed"):
            with self.subTest(mode=mode):
                self.managed_second_scenario(mode)

    def managed_second_scenario(self, mode, profile="codex-lb"):
        directory = tempfile.TemporaryDirectory(prefix="snag-managed-second-")
        self.addCleanup(directory.cleanup)
        self.managed_new_scenario(Path(directory.name), second=mode, profile=profile)

    @unittest.skipUnless(sys.platform == "linux", "private managed startup requires Linux")
    def test_managed_live_direct_tail(self):
        self.managed_second_scenario("live-tail")

    @staticmethod
    def stream_direct_tail(handler, sequence, secret, other, gates):
        """Hold the real response between cuts without advancing the native journal."""
        body = ProtectedHistoryTests.split_history_response(sequence, secret, other)
        records = [record + b"\n\n" for record in body.split(b"\n\n") if record]
        if sequence == 2:
            index = {"output_index": 0, "content_index": 0, "item_id": "message-2"}
            records.insert(4, event("response.output_text.annotation.added", **index,
                annotation_index=0, annotation={"type": "url_citation", "start_index": 0,
                    "end_index": 1, "url": "https://example.invalid/fixture", "title": "Citation"}))
        split = 7 if sequence == 2 else 6
        chunks = (b"".join(records[:3]), records[3], b"".join(records[4:split]),
                  b"".join(records[split:]))
        handler.send_response(200)
        handler.send_header("Content-Type", "text/event-stream")
        handler.send_header("Content-Length", str(sum(map(len, chunks))))
        handler.send_header("Connection", "close")
        handler.end_headers()
        handler.wfile.write(chunks[0])
        for gate, chunk in zip(gates, chunks[1:]):
            assert gate.wait(8), "direct tail fixture remained paused"
            try:
                handler.wfile.write(chunk)
            except (BrokenPipeError, ConnectionResetError):
                if sequence == 2:
                    return
                raise

    def live_tail(self, peer, bound, **overrides):
        request = dict(type="direct_tail", session=peer.capabilities["session"],
                       instance=peer.capabilities["instance"], watermark=bound)
        peer.send(**(request | overrides))
        result = peer.until("direct_tail")
        if result["status"] == "ok":
            self.assertEqual({key: result[key] for key in ("session", "instance", "watermark")},
                             {key: request[key] for key in ("session", "instance", "watermark")})
        else:
            self.assertEqual(set(result), {"type", "status"})
        return result

    @staticmethod
    def wait_tail_state(peer, bound):
        keys = ("seq", "end", "sha256")
        if peer.states and {key: peer.states[-1][key] for key in keys} == bound:
            return
        peer.until("state", lambda message: {key: message["state"][key] for key in keys} == bound)

    def wait_receipt(self, peer, request):
        deadline = time.monotonic() + 5
        while time.monotonic() < deadline:
            result = peer.receipt(request)
            if result["status"] != "pending":
                return result
            time.sleep(.02)
        self.fail("receipt did not settle")

    def live_tail_active(self, journal, peer, receipt, preceding, phase_text, start=0):
        response = self.wait_event(journal, "response_started", start)
        bound = read_boundary(journal)
        self.wait_tail_state(peer, bound)
        tail = self.live_tail(peer, bound)["tail"]
        self.assertEqual(tail, {
            "preceding": preceding, "input_seq": receipt["seq"], "origin": "submit",
            "request": receipt["id"], "turn_id": response["data"]["turn_id"],
            "response_id": response["data"]["response_id"], "policy": 1,
            "user": {"id": f"event/{receipt['seq']}/input_received", "role": "user",
                     "text": phase_text},
            "phase": "active", "end_seq": None, "preview": None,
        })
        return bound, tail

    def wait_live_tail_output(self, journal, after, end):
        while True:
            output = self.wait_event(journal, "response_output", after)
            data = output["data"]
            if data["offset"] + len(data["item"]["text"].encode()) >= end:
                return
            after = output["seq"]

    def live_tail_first(self, journal, observer, receipt, values, gates):
        marker = "<redacted:secret>"
        bound, tail = self.live_tail_active(journal, observer, receipt, None,
                                           f"question {marker} then {marker}")
        gates[0].set()
        fragment = self.wait_event(journal, "response_output", bound["seq"])
        cut = read_boundary(journal)
        self.wait_tail_state(observer, cut)
        preview = {"id": tail["response_id"] + "/0", "text": "answer ", "clipped": False}
        expected = tail | {"preview": preview}
        self.assertEqual(self.live_tail(observer, cut)["tail"], expected)
        before = journal.read_bytes()
        inventory = sorted(journal.parent.iterdir())
        fresh = View(journal.parent)
        self.addCleanup(fresh.close)
        self.assertEqual(fresh.capabilities, observer.capabilities)
        self.assertEqual(fresh.generation, 0)
        self.wait_tail_state(fresh, cut)
        # Reconnect with the complete cut, then cross each original identity component.
        self.assertEqual(self.live_tail(fresh, cut)["tail"], expected)
        for override in ({"session": uuid.uuid4().hex}, {"instance": uuid.uuid4().hex},
                         {"watermark": cut | {"seq": cut["seq"] + 1}},
                         {"watermark": cut | {"end": cut["end"] + 1}},
                         {"watermark": cut | {"sha256": "0" * 64}},
                         {"watermark": bound}):
            self.assertEqual(self.live_tail(fresh, cut, **override)["status"], "conflict")
        self.assertEqual(self.live_tail(fresh, cut, watermark=cut | {"sha256": None})["status"],
                         "invalid")
        self.assertEqual(self.live_tail(fresh, cut)["tail"], expected)
        for message in (fresh.capabilities, *fresh.states, *observer.states):
            serialized = json.dumps(message)
            self.assertNotIn("answer ", serialized)
            self.assertNotIn("question ", serialized)
            for value in values:
                self.assertNotIn(value, serialized)
        self.assertEqual(journal.read_bytes(), before)
        self.assertEqual(sorted(journal.parent.iterdir()), inventory)
        gates[1].set()
        end = len(f"answer {values[0]} then {values[1]}".encode())
        self.wait_live_tail_output(journal, fragment["seq"], end)
        settled = read_boundary(journal)
        self.wait_tail_state(fresh, settled)
        preview = self.live_tail(fresh, settled)["tail"]["preview"]
        self.assertEqual(preview, {"id": expected["preview"]["id"],
                                   "text": f"answer {marker} then {marker}", "clipped": False})
        gates[2].set()
        return preview

    def live_tail_interrupted(self, journal, observer, owner, prompt, preceding, gates):
        receipt = owner.result(owner.submit(prompt))
        self.assertEqual((receipt["status"], receipt["event"]), ("committed", "input_received"))
        marker = "<redacted:secret>"
        cut, tail = self.live_tail_active(journal, observer, receipt, preceding,
                                         f"follow up {marker} then {marker}", preceding["seq"])
        gates[0].set()
        first = self.wait_event(journal, "response_output", cut["seq"])
        cut = read_boundary(journal)
        self.wait_tail_state(observer, cut)
        self.assertEqual(self.live_tail(observer, cut)["tail"]["preview"]["text"], "answer ")
        gates[1].set()
        self.wait_event(journal, "response_output", first["seq"])
        disqualified = read_boundary(journal)
        self.wait_tail_state(observer, disqualified)
        self.assertEqual(self.live_tail(observer, disqualified)["tail"], tail)

        # The existing original controller can cancel the exact active turn after passive reads.
        cancel_id = uuid.uuid4().hex
        owner.send(type="cancel_turn", generation=owner.generation, id=cancel_id,
                   turn_id=tail["turn_id"])
        outcome = owner.result(cancel_id)
        self.assertEqual((outcome["status"], outcome["event"]), ("committed", "turn_cancel_requested"))
        ended = self.wait_event(journal, "turn_interrupted", outcome["seq"])
        self.assertEqual((ended["data"]["origin"], ended["data"]["reason"]), ("user", "cancelled"))
        fresh = View(journal.parent)
        self.addCleanup(fresh.close)
        settled = fresh.until("state", lambda message: not message["state"]["active"] and
                              message["state"]["seq"] > ended["seq"])["state"]
        end = {key: settled[key] for key in ("seq", "end", "sha256")}
        self.assertEqual(read_boundary(journal), end)

        start, physical_end, batch = list(journal_frames(journal))[-1]
        self.assertEqual((end["seq"], end["end"]), (ended["seq"] + 1, physical_end))
        self.assertEqual(int.from_bytes(batch[16:20], "little"), 1)
        self.assertEqual(int.from_bytes(batch[24:32], "little"), end["seq"])
        record = int.from_bytes(batch[20:24], "little")
        self.assertEqual(batch[record + 24:record + 28], b"\x02\x80\x04\x00")
        size = int.from_bytes(batch[record:record + 8], "little")
        proof = json.loads(batch[record + 32:record + size])
        close = dict(seq=ended["seq"], end=start, sha256=batch[40:72].hex())
        self.assertEqual(proof["close"], close)
        self.assertEqual((proof["turn"], proof["outcome"], proof["instance"]),
                         (tail["turn_id"], ended["type"], fresh.capabilities["instance"]))
        self.assertNotEqual(end["sha256"], close["sha256"])

        expected = tail | {"phase": "interrupted", "end_seq": ended["seq"]}
        reply = self.live_tail(fresh, end)
        self.assertEqual(reply["status"], "ok")
        self.assertEqual(reply["tail"], expected)
        self.assertEqual(self.live_tail(fresh, close)["status"], "conflict")
        self.assertEqual(self.live_tail(fresh, disqualified)["status"], "conflict")
        self.assertEqual(owner.receipt(cancel_id), outcome)
        gates[2].set()
        return end, fresh

    def managed_new_scenario(self, root, goals=False, substitute=False, goal_failure=0,
                             second=None, profile="codex-lb", selection=False):
        secret = "synthetic-managed-first-key"
        other = secret + "-overlap" if second else "synthetic-managed-second-key"
        prompt = f"question {secret} then {other}"
        followup = f"follow up {secret} then {other}"
        count_attempts = []
        request_id = uuid.uuid4().hex
        wire = hashlib.sha256(prompt.encode()).hexdigest()
        commitment = hashlib.sha256((request_id + wire).encode()).hexdigest()
        provider = FakeResponses(credential=secret)
        self.addCleanup(provider.close)
        entered, release, replied = threading.Event(), threading.Event(), threading.Event()
        cancelled_release = threading.Event()
        if second == "lifecycle":
            self.addCleanup(cancelled_release.set)
        resumed = threading.Event()
        live_tail = second == "live-tail"
        tail_gates = [[threading.Event() for _ in range(3)] for _ in range(2)] if live_tail else []
        for triplet in tail_gates:
            for gate in triplet:
                self.addCleanup(gate.set)

        def respond(handler, request, sequence):
            if sequence == 1:
                assert provider.latest_user(request) == prompt
            if live_tail:
                assert sequence <= 2
                assert provider.latest_user(request) == (prompt if sequence == 1 else followup)
                self.stream_direct_tail(handler, sequence, secret, other, tail_gates[sequence - 1])
                return
            if goal_failure and sequence > 1:
                if sequence == 2:
                    entered.set()
                    assert release.wait(10), "fixture did not release the first goal request"
                    error = ({"code": "server_error", "message": "synthetic retry"}
                             if goal_failure == 503 else {"code": "context_length_exceeded",
                                                          "type": "invalid_request_error",
                                                          "message": "synthetic capacity limit"})
                    try:
                        provider.reply(handler, json.dumps({"error": error}).encode(),
                                       "application/json", goal_failure, close_header=True)
                    finally:
                        replied.set()
                    return
                if sequence == 3 and resumed.is_set():
                    provider.reply(handler, b'{"error":{"code":"server_error"}}',
                                   "application/json", 503, close_header=True)
                    return
                if request.get("tools") == []:
                    body = provider.response_body(sequence, "synthetic summary")
                elif any(item.get("call_id") == "finish-manual" and
                         item.get("type") == "function_call_output" for item in request["input"]):
                    body = provider.response_body(sequence, "manual goal finished")
                else:
                    body = provider.function_body(sequence, "finish-manual", "update_goal",
                                                  {"action": "complete"})
                provider.reply(handler, body.encode(), close_header=True)
                return
            if goals:
                actions = {
                    1: ("create_goal", {"objective": "unproved model goal"}),
                    2: ("update_goal", {"action": "rewrite", "text": "unproved rewrite"}),
                    3: ("update_goal", {"action": "resume"}),
                }
                if sequence in actions:
                    name, arguments = actions[sequence]
                    body = provider.function_body(sequence, f"managed-{sequence}", name, arguments)
                elif sequence in (4, 6, 8):
                    if sequence == 4:
                        assert "Automatic goal maintenance is off." in json.dumps(request["input"])
                    body = provider.response_body(sequence, f"managed phase {sequence}")
                elif sequence in (5, 7):
                    action = ({"action": "block", "text": "waiting", "wait_for": "operator"}
                              if sequence == 5 else {"action": "complete"})
                    body = provider.function_body(sequence, f"manual-{sequence}", "update_goal",
                                                  action)
                else:
                    raise AssertionError("an unproved goal continued")
                provider.reply(handler, body.encode(), close_header=True)
            elif second == "selection-cancel":
                users = [item["content"] for item in request["input"]
                         if item.get("role") == "user" and isinstance(item.get("content"), str)]
                assert users.count(prompt) == 1, "original prompt differs"
                assert request["input"][-1]["role"] == "developer"
                if sequence == 1:
                    provider.reply(handler, self.split_history_response(sequence, secret, other),
                                   close_header=True)
                    return
                elif sequence == 2:
                    assert provider.latest_user(request) == "arm selection timer"
                    body = provider.function_body(sequence, "selection-timer", "timer", {
                        "action": "schedule", "delay_ms": 1500,
                        "text": "deferred selection timer",
                    })
                elif sequence == 3:
                    assert any(item.get("call_id") == "selection-timer" and
                               item.get("type") == "function_call_output"
                               for item in request["input"])
                    body = provider.response_body(sequence, "selection timer armed")
                elif sequence == 4:
                    assert users.count(followup) == 1, "cancelled prompt differs"
                    entered.set()
                    assert release.wait(8), "cancelled selection fixture remained paused"
                    body = provider.response_body(sequence, "cancelled selection answer")
                else:
                    resumed.set()
                    body = provider.response_body(sequence, "unexpected timer answer")
                provider.reply(handler, body.encode(), close_header=True)
            elif second:
                users = [item["content"] for item in request["input"]
                         if item.get("role") == "user" and isinstance(item.get("content"), str)]
                assert users.count(prompt) == 1, "original prompt differs"
                assert request["input"][-1]["role"] == "developer"
                if second == "lifecycle" and sequence > 2:
                    prior = f"answer {secret} then {other}"
                    assert users.count(followup) == 1
                    assert users.count("guarded after reseal") == 1
                    assert sum(item.get("role") == "assistant" and item.get("content") == prior
                               for item in request["input"]) == sequence - 1
                    if sequence == 4:
                        assert provider.latest_user(request) == "cancel before reseal"
                        assert cancelled_release.wait(10), "fixture did not release cancellation"
                        return
                    assert sequence == 3 and provider.latest_user(request) == "guarded after reseal"
                if sequence == 2 and second != "selection-fault":
                    assert users.count(followup) == 1, "second prompt differs"
                    assert any(item.get("role") == "assistant" and
                               item.get("content") == f"answer {secret} then {other}"
                               for item in request["input"]), "prior answer differs"
                    if second == "worknote":
                        assert "synthetic worknote" in json.dumps(request["input"])
                        (root / "WORKNOTE.md").unlink()
                    entered.set()
                    assert release.wait(8), "second direct fixture remained paused"
                    if second == "failed":
                        provider.reply(handler, b'{"error":{"code":"invalid_request_error"}}',
                                       "application/json", 400, close_header=True)
                        return
                if second == "direct" and provider.latest_user(request) == "arm fixture timer":
                    if not any(item.get("call_id") == "fixture-timer" for item in request["input"]):
                        body = provider.function_body(sequence, "fixture-timer", "timer", {
                            "action": "schedule", "delay_ms": 1800, "text": "fixture timer input",
                        })
                        provider.reply(handler, body.encode(), close_header=True)
                        return
                if second in ("repeat", "repeat-gap") and sequence > 2:
                    assert sequence <= 5 and users.count(followup) == sequence - 1
                    prior = f"answer {secret} then {other}"
                    assert sum(item.get("role") == "assistant" and item.get("content") == prior
                               for item in request["input"]) == sequence - 1
                    if second == "repeat-gap" and sequence == 3:
                        assert "synthetic repeated worknote" in json.dumps(request["input"])
                        (root / "WORKNOTE.md").unlink()
                    if second == "repeat-gap" and sequence == 4:
                        notes = [item["content"] for item in request["input"]
                                 if isinstance(item.get("content"), str) and
                                 "Local work note" in item["content"]]
                        assert notes and "Local work note: unavailable." in notes[-1]
                provider.reply(handler, self.split_history_response(sequence, secret, other),
                               close_header=True)
            else:
                assert sequence == 1
                provider.reply(handler,
                    self.snapshot_response(sequence, f"answer {secret} then {other}", "plain"),
                    close_header=True)

        provider.runtime_handler = respond
        if second:
            def count(handler, _):
                count_attempts.append(True)
                provider.reply(handler, b'{"input_tokens":1}', "application/json")

            provider.runtime_count_handler = count
            self.addCleanup(release.set)
        dotdir = root / "state"
        dotdir.mkdir(mode=0o700)
        authdir = root / "auth"
        authdir.mkdir(mode=0o700)
        key = root / "key"
        spare = root / "spare"
        for path, value in ((key, secret), (spare, other)):
            path.write_text(value + "\n")
            path.chmod(0o600)
        # Only the explicit frozen INI can select the looping test provider.
        configuration = root / "frozen.ini"
        base = f"http://127.0.0.1:{provider.port}/v1"
        selected = f"""[provider {profile}]
auth = api_key
base_url = {base}
api_key = {key}
exact_token_count = false
native_compaction = false
auto_compact_input_tokens = 0
"""
        spare_profile = f"""[provider spare]
auth = api_key
base_url = {base}
api_key = {spare}
exact_token_count = false
"""
        if profile == "codex-lb":
            profiles = selected + spare_profile
        else:
            profiles = spare_profile + selected
        text = f"""[agent]
provider = {profile}
model = host-model
reasoning_effort = medium
auto_update = false
read_agents_md = false
{profiles}[ui]
color = never
prompt = {{provider}}/{{model}}/{{effort}}{{chat: CHAT>}}{{rollout-idle: READY>}}{{rollout-active: BUSY>}}
"""
        if second:
            text = text.replace("[agent]\n", "[agent]\nretry_auto = false\n", 1)
        if goals:
            text += (f"[model-limit {profile}/gpt-daybreak-local]\n"
                     'reasoning_efforts = ["medium"]\n')
        if selection:
            text += ('[model-limit spare/host-model]\n'
                     'reasoning_efforts = ["medium"]\n'
                     '[model-limit spare/cached-alias]\n'
                     'reasoning_efforts = ["medium"]\n'
                     f'[model-alias {profile}/initial-alias]\n'
                     'model = initial-alias\n'
                     f'[model-limit {profile}/initial-alias]\n'
                     'reasoning_efforts = ["medium"]\n'
                     '[model-alias spare/cached-alias]\n'
                     'model = cached-alias\n')
            cached_model = {
                "id": "cache-only-model", "count_capability": "unsupported",
                "default_effort": "medium", "efforts": ["medium"],
                "observed_hard_input_tokens": 0, "observed_input_tokens": 0,
                "observed_input_bytes": 0,
                "limits": {name: None for name in (
                    "auto_compact_input_tokens", "context_window_tokens",
                    "effective_context_window_percent", "input_context_window_tokens",
                    "max_context_window_tokens", "max_input_tokens", "max_output_tokens")},
            }
            cache = dotdir / "models.json"
            cache.write_text(json.dumps({
                "schema_version": 1, "updated_at_ms": 1,
                "providers": [{"name": "spare", "protocol": "openai",
                               "base_url": base, "models": [cached_model]}],
            }))
            cache.chmod(0o600)
        configuration.write_text(text)
        configuration.chmod(0o600)
        digest = hashlib.sha256(text.encode()).hexdigest()
        args = ["--internal-managed-new-v1", "--dotdir", str(dotdir), "--config",
                str(configuration), "--auth-dir", str(authdir), "--name", "Synthetic New",
                "--config-sha256", digest, "--initial-sha256", commitment]
        if selection:
            args.append("--allow-primary-selection")

        self.assertIsNone(self.managed_new_frontend(root, args, digest="0" * 64))
        self.assertFalse((dotdir / "sessions").exists())
        self.assertIsNone(self.managed_new_frontend(root, args, report=False))
        self.assertIsNone(self.managed_new_frontend(root, args, packet=True))
        self.assertFalse((dotdir / "sessions").exists())
        unproved_policy = text.replace(selected,
            selected.replace("exact_token_count = false", "exact_token_count = true"), 1)
        configuration.write_text(unproved_policy)
        policy_digest = hashlib.sha256(unproved_policy.encode()).hexdigest()
        self.assertIsNone(self.managed_new_frontend(root, args, digest=policy_digest))
        self.assertFalse((dotdir / "sessions").exists())
        if selection:
            one_profile = text.replace(spare_profile, "", 1)
            configuration.write_text(one_profile)
            self.assertIsNone(self.managed_new_frontend(root, args,
                digest=hashlib.sha256(one_profile.encode()).hexdigest()))
            missing_key = text.replace(f"api_key = {spare}", "api_key =", 1)
            configuration.write_text(missing_key)
            self.assertIsNone(self.managed_new_frontend(root, args,
                digest=hashlib.sha256(missing_key.encode()).hexdigest()))
            configuration.write_text(text)
            self.assertIsNone(self.managed_new_frontend(root,
                [*args[:-1], "--allow-primary-selection-extra"], digest=digest))
            if second == "selection":
                aliased_initial = text.replace(
                    "model = host-model\n", "model = initial-alias\n", 1)
                configuration.write_text(aliased_initial)
                self.assertIsNone(self.managed_new_frontend(root, args,
                    digest=hashlib.sha256(aliased_initial.encode()).hexdigest()))
            self.assertFalse((dotdir / "sessions").exists())
        if profile != "codex-lb":
            implicit = text.replace(f"provider = {profile}\n", "", 1)
            configuration.write_text(implicit)
            self.assertIsNone(self.managed_new_frontend(root, args,
                digest=hashlib.sha256(implicit.encode()).hexdigest()))
            configuration.write_text(text.replace(profile, "another-proxy"))
            self.assertIsNone(self.managed_new_frontend(root, args, digest=digest))
            configuration.write_text(text)
            other_cwd = root / "other-work"
            other_cwd.mkdir(mode=0o700)
            self.assertIsNone(self.managed_new_frontend(root, args, cwd=other_cwd))
            self.assertFalse((dotdir / "sessions").exists())
        configuration.write_text(text)
        sid, front, master = self.managed_new_frontend(
            root, args, write_fault=second in (
                "direct", "repeat", "live-tail", "selection", "selection-fault"))
        journal = dotdir / "sessions" / sid / "journal.bin"
        goal_fixture = goals or bool(goal_failure)
        observer = self.managed_new_observer(journal.parent, front, goal_fixture=goal_fixture)
        seen = observer.until("state")["state"]
        marker = "managed_new_select_v1" if selection else "managed_new_off_v1"
        self.assertEqual(seen[marker], 1)
        self.assertNotIn("managed_new_off_v1" if selection else "managed_new_select_v1", seen)
        self.assertNotIn("managed_auth_directory_v1", seen)
        self.assertEqual(seen["active_goal_count"], 0)
        self.assertEqual(seen["name"], "Synthetic New")
        self.wait_terminal(master.fileno(), b"READY>")
        before = journal.read_bytes()
        os.write(master.fileno(), b"unauthorized terminal input\r")
        self.wait_terminal(master.fileno(), b"READY>")
        self.assertTrue(journal.read_bytes() == before)
        master.close()
        front.wait(timeout=8)

        owner = View(journal.parent)
        self.addCleanup(owner.close)
        self.assertEqual(owner.capabilities["instance"], observer.capabilities["instance"])
        owner.bind()
        baseline = owner.states[-1] if owner.states else owner.until("state")["state"]
        self.assertEqual(baseline[marker], 1)
        generation = owner.generation
        if second == "direct":
            self.assertIn("submit_direct", owner.capabilities["features"])
            held = owner.direct_request("hold before managed first input", read_boundary(journal))
            owner.send(**held)
            self.assertEqual(owner.result(held["id"])["status"], "rejected")
        capture = dict(received=int(time.time() * 1000), label="idle > ", view=1,
                       active=False, view_applied=False, turn=0, verbosity=0,
                       selection=[0, 0], targets=[], scopes=[], conversation=None, address=None)
        for kind, body in (
            ("send", {"id": uuid.uuid4().hex, "text": prompt}),
            ("queue", {"id": uuid.uuid4().hex, "text": prompt, "generation": generation}),
            ("command", {"id": uuid.uuid4().hex, "text": "/goal unauthorized",
                         "generation": generation, "route": "rollout"}),
            ("submit", {"id": uuid.uuid4().hex, "text": prompt, "generation": generation}),
            ("submit", {"id": uuid.uuid4().hex, "text": prompt, "generation": generation,
                        "route": "rollout", "capture": capture}),
            ("steer", {"id": uuid.uuid4().hex, "text": prompt, "generation": generation,
                       "turn_id": uuid.uuid4().hex}),
            ("select_primary", {"id": uuid.uuid4().hex, "generation": generation,
                                "session": sid, "instance": owner.capabilities["instance"],
                                "expected_settings_revision": baseline["settings_revision"],
                                "provider": "spare", "model": "host-model", "effort": "medium"}),
        ):
            owner.send(type=kind, **body)
            self.assertEqual(owner.result(body["id"])["status"], "rejected")
        owner.send(type="submit", id=request_id, text=prompt, generation=generation + 1)
        stale = owner.until("error", lambda msg: msg.get("id") == request_id)
        self.assertEqual(stale["message"], "stale controller generation")
        self.assertTrue(journal.read_bytes() == before)
        self.assertEqual(len(provider.requests), 0)
        if substitute:
            result = owner.result(owner.submit("substituted text", request=request_id))
            self.assertEqual(result["status"], "rejected")
            self.assertTrue(journal.read_bytes() == before)
            self.assertEqual(len(provider.requests), 0)
            return
        if live_tail:
            self.assertIn("direct_tail", observer.capabilities["features"])
            idle = read_boundary(journal)
            self.wait_tail_state(observer, idle)
            self.assertEqual(self.live_tail(observer, idle)["status"], "empty")
        result = owner.result(owner.submit(prompt, request=request_id))
        self.assertEqual((result["status"], result["event"]), ("committed", "input_received"))
        if live_tail:
            preview = self.live_tail_first(journal, observer, result, [secret, other], tail_gates[0])
        first_turn = self.wait_event(journal, "turn_started")
        self.assertEqual(first_turn["data"]["config"]["provider"], profile)
        done = self.wait_event(journal, "turn_completed")
        completed = owner.until("state",
            lambda m: not m["state"]["active"] and m["state"]["seq"] >= done["seq"])
        self.assertEqual(completed["state"][marker], 1)
        if goals:
            mutation = uuid.uuid4().hex
            owner.send(type="select_primary", id=mutation, generation=generation, session=sid,
                       instance=owner.capabilities["instance"],
                       expected_settings_revision=completed["state"]["settings_revision"],
                       provider=profile, model="gpt-daybreak-local", effort="medium")
            refused = owner.result(mutation)
            self.assertEqual(refused["status"], "rejected")
            self.assertEqual(refused["event"], "managed provider settings are fixed")
            self.managed_goal_controls(configuration, journal, owner, observer, provider,
                                       result, completed["state"])
            return
        if goal_failure:
            bound = read_boundary(journal)
            raw = journal.read_bytes()
            state = observer.until("state", lambda msg: msg["state"]["seq"] >= bound["seq"])["state"]
            values = [secret, other]
            peer = self.open_protected(root, dotdir, sid, values)
            scope = {"direct": 2, "watermark": bound, "first": 1, "last": bound["seq"],
                     "instance": observer.capabilities["instance"],
                     "initial": {"seq": result["seq"], "id": request_id},
                     "directory": self.file_identity(journal.parent),
                     "journal": self.file_identity(journal)}
            first = self.protected_reply(peer, values, scope)
            self.assertEqual(first["type"], "protected_direct_page")
            self.assertEqual([(row["role"], row["text"]) for row in first["rows"]], [
                ("user", "question <redacted:secret> then <redacted:secret>"),
                ("assistant", "answer <redacted:secret> then <redacted:secret>"),
            ])
            self.managed_goal_page(journal, observer, state, [], result, provider)
            self.assertTrue(journal.read_bytes() == raw)
            self.assertEqual(read_boundary(journal), bound)
            self.managed_goal_detach(configuration, journal, owner, observer, provider,
                                     entered, release, replied, resumed,
                                     replace=goal_failure == 400)
            current = read_boundary(journal)
            held = self.protected_reply(peer, values, dict(scope, watermark=current,
                                                           last=current["seq"]))
            self.assertEqual((held["type"], held["rows"]), ("coverage_hold", []))
            self.assertEqual(self.protected_reply(peer, values, scope), first)
            return
        terminal = self.wait_event(journal, "response_completed")
        self.assertEqual(len(provider.requests), 1,
                         (provider.failure, [(row["seq"], row["type"])
                                             for row in read_events(journal)]))
        self.assertEqual(provider.catalog_requests, [])
        if not second:
            self.stop_managed(owner)
            key.unlink()
            spare.unlink()
        bound = read_boundary(journal)
        raw = journal.read_bytes()
        peer = self.open_protected(root, dotdir, sid, [secret, other])
        request = {"watermark": bound, "first": 1, "last": bound["seq"],
                   "instance": observer.capabilities["instance"],
                   "initial": {"seq": result["seq"], "id": request_id},
                   "directory": self.file_identity(journal.parent),
                   "journal": self.file_identity(journal)}
        page = self.protected_reply(peer, [secret, other], request)
        self.assertEqual(page["type"], "protected_initial_page")
        self.assertEqual(page["rows"], [
            {"id": f"event/{result['seq']}/input_received", "role": "user",
             "text": "question <redacted:secret> then <redacted:secret>"},
            {"id": terminal["data"]["response_id"] + "/0", "role": "assistant",
             "text": "answer <redacted:secret> then <redacted:secret>"},
        ])
        self.assertTrue(journal.read_bytes() == raw)
        if selection:
            if second == "lifecycle":
                self.managed_shutdown_resume(root, dotdir, sid, configuration, digest,
                    journal, owner, observer, provider, front, request_id, result, followup,
                    [secret, other], release, cancelled_release)
                self.assertEqual(count_attempts, [])
                return
            if second == "selection-fault":
                self.managed_primary_selection_fault(
                    sid, journal, owner, observer, provider)
                self.assertEqual(count_attempts, [])
                return
            if second == "selection-cancel":
                self.managed_primary_selection_cancelled_timer(
                    configuration, journal, owner, provider, followup, entered, release, resumed)
                self.assertEqual(count_attempts, [])
                return
            self.managed_primary_selection(root, dotdir, sid, configuration, journal, owner,
                observer, provider, key, spare, followup, [secret, other], peer, request, page,
                entered, release)
            self.assertEqual(count_attempts, [])
            return
        if live_tail:
            self.assertEqual(page["rows"][1], {"id": preview["id"], "role": "assistant",
                                               "text": preview["text"]})
            self.wait_tail_state(observer, bound)
            self.assertEqual(self.live_tail(observer, bound)["status"], "empty")
            interrupted, fresh = self.live_tail_interrupted(journal, observer, owner, followup,
                                                            bound, tail_gates[1])
            held = self.protected_reply(peer, [secret, other],
                dict(request, watermark=interrupted, last=interrupted["seq"], direct=2))
            self.assertEqual(held["type"], "coverage_hold")
            self.assertEqual(held["rows"], [])
            before = journal.read_bytes()
            self.direct_uncertain_append(journal, owner, provider)
            self.assertEqual(journal.read_bytes(), before)
            self.assertEqual(self.live_tail(fresh, interrupted)["status"], "unavailable")
            self.assertEqual(len(provider.requests), 2)
            self.assertEqual(count_attempts, [])
            self.assertEqual(provider.catalog_requests, [])
            self.assertIsNone(provider.failure)
        elif second:
            self.managed_second_turn(second, root, dotdir, sid, configuration, journal, owner,
                provider, key, followup, [secret, other], peer, request, page, entered, release)
            self.assertEqual(count_attempts, [])

    def managed_shutdown_resume(self, root, dotdir, sid, configuration, digest, journal,
                                owner, observer, provider, front, initial_request, initial_result,
                                followup, values, release, cancelled_release):
        bound = read_boundary(journal)
        original = journal.read_bytes()
        request_id = uuid.uuid4().hex
        request = {
            "type": "prepare_shutdown", "id": request_id,
            "generation": owner.generation, "session": sid,
            "instance": owner.capabilities["instance"], "watermark": bound,
        }
        self.assertIn("prepare_shutdown", owner.capabilities["features"])
        # A retained draft keeps the presenter unsealable regardless of
        # which thread gets to the pending request first. Detaching must
        # still release that generation and allow a fresh controller.
        draft = owner.draft()
        owner.replace_draft(draft["revision"], "retained shutdown fixture draft")
        cancelled_prepare = dict(request, id=uuid.uuid4().hex)
        owner.send(**cancelled_prepare)
        owner.until("result", lambda row: row["id"] == cancelled_prepare["id"] and
                    row["status"] == "pending")
        owner.send(type="detach", generation=owner.generation)
        owner.until("detached")
        owner.close()
        refused = self.wait_receipt(observer, cancelled_prepare["id"])
        self.assertEqual(refused["status"], "rejected")
        self.assertEqual(journal.read_bytes(), original)
        owner = View(journal.parent)
        self.addCleanup(owner.close)
        owner.bind()
        self.assertNotEqual(owner.generation, request["generation"])
        obsolete = dict(request, id=uuid.uuid4().hex)
        owner.send(**obsolete)
        self.assertEqual(owner.until("error", lambda row: row.get("id") == obsolete["id"])["message"],
                         "stale controller generation")
        self.assertEqual(observer.receipt(cancelled_prepare["id"]), refused)
        retained = owner.draft()
        self.assertEqual(retained["text"], "retained shutdown fixture draft")
        owner.replace_draft(retained["revision"], "")
        request["generation"] = owner.generation

        owner.send(**request)
        pending = owner.until("result", lambda row: row.get("id") == request_id)
        self.assertEqual(pending, {
            "type": "result", "id": request_id, "status": "pending",
            "operation": "prepare_shutdown",
            "expected": {key: request[key]
                         for key in ("session", "instance", "generation", "watermark")},
        })
        # Observe completion without reading it on the initiating controller.
        # Disconnect that controller and recover the same proof on a fresh peer.
        witnessed = self.wait_receipt(observer, request_id)
        owner.close()
        recovered = View(journal.parent)
        self.addCleanup(recovered.close)
        prepared = recovered.receipt(request_id)
        self.assertEqual(prepared, witnessed)
        self.assertEqual(prepared, {
            "type": "result", "id": request_id, "status": "prepared",
            "operation": "prepare_shutdown", "expected": pending["expected"],
            "draft_cleared": 0, "watermark": bound, "direct_covered": True,
            "initial_seq": initial_result["seq"],
            "initial_request_id": initial_request,
        })
        self.assertEqual(recovered.receipt(request_id), prepared)
        sealed_state = recovered.states[-1] if recovered.states else recovered.until("state")["state"]
        self.assertEqual({key: sealed_state[key] for key in ("seq", "end", "sha256")}, bound)
        independent = uuid.uuid4().hex
        recovered.send(type="send", id=independent, text="must stay sealed")
        self.assertEqual(recovered.result(independent)["status"], "rejected")
        self.assertEqual(journal.read_bytes(), original)

        blocked = View(journal.parent)
        self.addCleanup(blocked.close)
        blocked.send(type="reserve")
        self.assertEqual(blocked.until("error")["message"],
                         "session already has a controller or reservation")
        classic = self.managed_attach(configuration, journal)
        classic.until(b"session already has a terminal", 8)
        classic.wait(3)
        self.assertEqual(journal.read_bytes(), original)

        directory_info = journal.parent.stat()
        lock_info = (journal.parent / "lock").stat()
        journal_info = journal.stat()
        cut = ":".join(str(value) for value in (
            directory_info.st_dev, directory_info.st_ino,
            lock_info.st_dev, lock_info.st_ino,
            journal_info.st_dev, journal_info.st_ino,
            bound["seq"], bound["end"],
        )) + ":" + bound["sha256"] + ":" + str(initial_result["seq"]) + ":" + initial_request

        front.close()
        self.assertTrue(select.select([observer.fixture_pidfd], [], [], 5)[0],
                        "sealed owner did not drain under its original custodian")
        self.assertEqual(journal.read_bytes(), original)

        resume_args = [
            "--internal-managed-new-v1", "--dotdir", str(dotdir),
            "--config", str(configuration), "--auth-dir", str(root / "auth"),
            "--resume", sid, "--config-sha256", digest, "--resume-cut", cut,
            "--allow-primary-selection",
        ]
        resumed_sid, resumed_front, resumed_master = self.managed_new_frontend(
            root, resume_args)
        self.assertEqual(resumed_sid, sid)
        resumed_observer = self.managed_new_observer(journal.parent, resumed_front)
        resumed_state = resumed_observer.until("state")["state"]
        self.assertEqual({key: resumed_state[key] for key in ("seq", "end", "sha256")}, bound)
        self.assertEqual(resumed_state["protected_direct_revision"],
                         resumed_state["settings_revision"])
        self.assertNotEqual(resumed_observer.capabilities["instance"],
                            observer.capabilities["instance"])
        self.wait_terminal(resumed_master.fileno(), b"READY>")
        self.assertEqual((len(provider.requests), journal.read_bytes()), (1, original))
        resumed_master.close()
        resumed_front.wait(timeout=8)

        resumed = View(journal.parent)
        self.addCleanup(resumed.close)
        resumed.bind()
        stale = resumed.direct_request(followup, bound)
        resumed.send(**stale)
        self.assertEqual((resumed.result(stale["id"])["status"], len(provider.requests)),
                         ("rejected", 1))
        self.assertEqual(journal.read_bytes(), original)

        state = resumed.states[-1] if resumed.states else resumed.until("state")["state"]
        guarded = resumed.direct_request(followup, bound,
            protected_direct_revision=state["protected_direct_revision"])
        release.set()
        resumed.send(**guarded)
        sent = resumed.result(guarded["id"])
        self.assertEqual((sent["status"], sent["event"]), ("committed", "input_received"))
        closed = self.wait_event(journal, "turn_completed", sent["seq"])
        final_state = resumed.until("state", lambda row:
            not row["state"]["active"] and row["state"]["seq"] >= closed["seq"])["state"]
        self.assertGreater(final_state["seq"], bound["seq"])
        self.assertEqual(len(provider.requests), 2)
        inputs = [row for row in read_events(journal) if row["type"] == "input_received"]
        self.assertEqual([(row["seq"], row["data"]["text"]) for row in inputs], [
            (initial_result["seq"], f"question {values[0]} then {values[1]}"),
            (sent["seq"], followup),
        ])
        scope = {
            "instance": resumed_observer.capabilities["instance"],
            "initial": {"seq": initial_result["seq"], "id": initial_request},
            "directory": self.file_identity(journal.parent),
            "journal": self.file_identity(journal),
        }
        final_bound = {key: final_state[key] for key in ("seq", "end", "sha256")}
        page_request = self.pair_request(scope, final_bound)
        page_request["sealed"] = bound
        pager = self.open_protected(root, dotdir, sid, values)
        page = self.protected_reply(pager, values, page_request)
        self.assertEqual((page["type"], page["request"], page["page_watermark"]),
                         ("protected_pairs_page", page_request, final_bound))
        self.assertEqual([proof["instance"] for proof in page["proofs"]], [
            observer.capabilities["instance"], resumed_observer.capabilities["instance"],
        ])
        self.assertEqual([(row["role"], row["text"]) for row in page["rows"]], [
            ("user", "question <redacted:secret> then <redacted:secret>"),
            ("assistant", "answer <redacted:secret> then <redacted:secret>"),
            ("user", "follow up <redacted:secret> then <redacted:secret>"),
            ("assistant", "answer <redacted:secret> then <redacted:secret>"),
        ])
        def prepare(controller, watermark, covered):
            operation = uuid.uuid4().hex
            controller.send(type="prepare_shutdown", id=operation,
                            generation=controller.generation, session=sid,
                            instance=controller.capabilities["instance"], watermark=watermark)
            controller.until("result", lambda row: row["id"] == operation and
                             row["status"] == "pending")
            result = self.wait_receipt(controller, operation)
            self.assertEqual((result["status"], result.get("direct_covered")),
                             ("prepared", covered), result)
            self.assertEqual(result["watermark"], watermark)
            self.assertEqual(result["initial_seq"], initial_result["seq"])
            self.assertEqual(result["initial_request_id"], initial_request)

        def replace(previous, controller, transport, watermark):
            controller.close()
            transport.close()
            self.assertTrue(select.select([previous.fixture_pidfd], [], [], 5)[0])
            before = journal.read_bytes()
            expected_calls = len(provider.requests)
            next_cut = ":".join(cut.split(":")[:6] + [
                str(watermark["seq"]), str(watermark["end"]), watermark["sha256"],
                str(initial_result["seq"]), initial_request,
            ])
            sid_again, transport, terminal = self.managed_new_frontend(
                root, [*resume_args[:-2], next_cut, resume_args[-1]])
            self.assertEqual(sid_again, sid)
            next_observer = self.managed_new_observer(journal.parent, transport)
            self.wait_tail_state(next_observer, watermark)
            self.assertNotEqual(next_observer.capabilities["instance"],
                                previous.capabilities["instance"])
            self.wait_terminal(terminal.fileno(), b"READY>")
            self.assertEqual((len(provider.requests), journal.read_bytes()),
                             (expected_calls, before))
            terminal.close()
            transport.wait(timeout=8)
            next_controller = View(journal.parent)
            self.addCleanup(next_controller.close)
            next_controller.bind()
            return next_observer, next_controller, transport

        prepare(resumed, final_bound, True)
        third_observer, third, third_front = replace(resumed_observer, resumed, resumed_front,
                                                    final_bound)
        request = dict(page_request, instance=third.capabilities["instance"], sealed=final_bound)
        for typed in ({}, {"turns": 1, "final": 1}):
            with self.subTest(typed=typed):
                requested = request | typed
                current = self.open_protected(root, dotdir, sid, values)
                result = self.protected_reply(current, values, requested)
                self.assertEqual(result["type"],
                                 "protected_turns_page" if typed else "protected_pairs_page")
                self.assertEqual(result["request"], requested)
                self.assertEqual(result["page_watermark"], final_bound)
                self.assertEqual(result["proofs"], page["proofs"])
                self.assertEqual(result["rows"], page["rows"])
                self.assertEqual(self.protected_reply(current, values, requested), result)
                cold = self.open_protected(root, dotdir, sid, values)
                for wrong in (
                    dict(requested, instance=observer.capabilities["instance"]),
                    dict(requested, sealed=bound),
                    dict(requested, sealed=page["proofs"][1]["terminal"]),
                    dict(requested, sealed=dict(bound, sha256="0" * 64)),
                    {key: value for key, value in requested.items() if key != "sealed"},
                ):
                    held = self.protected_reply(cold, values, wrong)
                    self.assertEqual((held["type"], held["rows"]), ("coverage_hold", []))
        prepare(third, final_bound, True)
        fourth_observer, fourth, fourth_front = replace(third_observer, third, third_front,
                                                        final_bound)
        state = fourth.states[-1] if fourth.states else fourth.until("state")["state"]
        newest = fourth.direct_request("guarded after reseal", final_bound,
            protected_direct_revision=state["protected_direct_revision"])
        fourth.send(**newest)
        new_receipt = fourth.result(newest["id"])
        self.assertEqual(new_receipt["status"], "committed")
        self.wait_event(journal, "turn_completed", new_receipt["seq"])
        after = read_boundary(journal)
        self.wait_tail_state(fourth, after)
        pair_with_suffix = dict(request, instance=fourth_observer.capabilities["instance"],
                                watermark=after, through=after["seq"])
        current = self.open_protected(root, dotdir, sid, values)
        result = self.protected_reply(current, values, pair_with_suffix)
        self.assertEqual(result["request"], pair_with_suffix)
        self.assertEqual([proof["instance"] for proof in result["proofs"]],
                         [proof["instance"] for proof in page["proofs"]] +
                         [fourth_observer.capabilities["instance"]])
        self.assertEqual(result["rows"][:-2], page["rows"])
        self.assertEqual(result["rows"][-2]["text"], "guarded after reseal")

        state = fourth.states[-1]
        active = fourth.direct_request("cancel before reseal", after,
            protected_direct_revision=state["protected_direct_revision"])
        fourth.send(**active)
        self.assertEqual(fourth.result(active["id"])["status"], "committed")
        response = self.wait_event(journal, "response_started", after["seq"])
        operation = uuid.uuid4().hex
        fourth.send(type="cancel_turn", generation=fourth.generation, id=operation,
                    turn_id=response["data"]["turn_id"])
        self.assertEqual(fourth.result(operation)["event"], "turn_cancel_requested")
        try:
            closed = self.wait_event(journal, "turn_interrupted", response["seq"])
            settled = fourth.until("state", lambda row:
                not row["state"]["active"] and row["state"]["seq"] >= closed["seq"])["state"]
            prepare(fourth, {key: settled[key] for key in ("seq", "end", "sha256")}, False)
        finally:
            cancelled_release.set()
        fourth.close()
        fourth_front.close()
        self.assertTrue(select.select([fourth_observer.fixture_pidfd], [], [], 5)[0])
        self.assertIsNone(provider.failure)

    def managed_primary_selection_fault(self, sid, journal, owner, observer, provider):
        bound = read_boundary(journal)
        self.wait_tail_state(observer, bound)
        self.assertEqual(self.live_tail(observer, bound)["status"], "empty")
        state = owner.states[-1] if owner.states else owner.until("state")["state"]
        self.assertEqual(state["protected_direct_revision"], state["settings_revision"])
        request = dict(type="select_primary", id=uuid.uuid4().hex,
                       generation=owner.generation, session=sid,
                       instance=owner.capabilities["instance"],
                       expected_settings_revision=state["settings_revision"],
                       provider="spare", model="host-model", effort="medium")
        before = journal.read_bytes()
        pid = struct.unpack("3i", owner.peer.getsockopt(socket.SOL_SOCKET,
                                                         socket.SO_PEERCRED, 12))[0]
        limits = resource.prlimit(pid, resource.RLIMIT_FSIZE)
        try:
            resource.prlimit(pid, resource.RLIMIT_FSIZE, (len(before), limits[1]))
            owner.send(**request)
            owner.send(type="detach", generation=owner.generation)
            owner.until("detached")
            owner.close()
            unknown = self.wait_receipt(observer, request["id"])
            recovered = View(journal.parent)
            self.addCleanup(recovered.close)
            recovered.bind()
            if unknown["status"] == "rejected":
                # Detach may win before append. Exercise the write fault on the new controller.
                self.assertEqual(unknown["event"], "originating controller detached")
                self.assertEqual(journal.read_bytes(), before)
                attempt = dict(request, id=uuid.uuid4().hex, generation=recovered.generation)
                recovered.send(**attempt)
                unknown = recovered.result(attempt["id"])
                self.assertEqual(observer.receipt(attempt["id"]), unknown)
        finally:
            resource.prlimit(pid, resource.RLIMIT_FSIZE, limits)

        self.assertEqual((unknown["operation"], unknown["status"], unknown["seq"]),
                         ("select_primary", "unknown", 0))
        self.assertEqual(journal.read_bytes(), before)
        self.assertEqual(self.live_tail(observer, bound)["status"], "unavailable")
        withdrawn = next((row for row in reversed(observer.states)
            if row["seq"] == state["seq"] and
               row["settings_revision"] == state["settings_revision"] and
               "protected_direct_revision" not in row), None)
        if withdrawn is None:
            withdrawn = observer.until("state", lambda message:
                message["state"]["seq"] == state["seq"] and
                message["state"]["settings_revision"] == state["settings_revision"] and
                "protected_direct_revision" not in message["state"])["state"]
        self.assertEqual({key: withdrawn[key] for key in ("seq", "end", "sha256")}, bound)

        current = recovered.states[-1] if recovered.states else recovered.until("state")["state"]
        held = dict(request, id=uuid.uuid4().hex, generation=recovered.generation,
                    expected_settings_revision=current["settings_revision"])
        recovered.send(**held)
        self.assertEqual(recovered.result(held["id"])["event"],
                         "previous primary selection requires fresh recovery")
        guarded = recovered.direct_request("must remain held", bound,
            protected_direct_revision=state["protected_direct_revision"])
        recovered.send(**guarded)
        self.assertEqual(recovered.result(guarded["id"])["event"],
                         "protected direct observation is stale")
        self.assertEqual(journal.read_bytes(), before)
        self.assertEqual(len(provider.requests), 1)
        self.assertEqual(provider.catalog_requests, [])
        self.stop_managed(recovered)

    def managed_primary_selection_cancelled_timer(self, configuration, journal, owner, provider,
                                                  followup, entered, release, resumed):
        armed = owner.result(owner.submit("arm selection timer"))
        self.assertEqual((armed["status"], armed["event"]), ("committed", "input_received"))
        scheduled = self.wait_event(journal, "timer_scheduled", armed["seq"])
        self.wait_event(journal, "turn_completed", scheduled["seq"])
        active = owner.result(owner.submit(followup))
        self.assertEqual((active["status"], active["event"]), ("committed", "input_received"))
        self.assertTrue(entered.wait(8), "cancelled turn did not reach the provider")
        turn = self.wait_event(journal, "turn_started", active["seq"])
        cancel = uuid.uuid4().hex
        owner.send(type="cancel_turn", generation=owner.generation, id=cancel,
                   turn_id=turn["data"]["turn_id"])
        outcome = owner.result(cancel)
        self.assertEqual((outcome["status"], outcome["event"]),
                         ("committed", "turn_cancel_requested"))
        try:
            interrupted = self.wait_event(journal, "turn_interrupted", outcome["seq"])
        finally:
            release.set()
        self.assertEqual((interrupted["data"]["origin"], interrupted["data"]["reason"]),
                         ("user", "cancelled"))
        owner.send(type="detach", generation=owner.generation)
        owner.until("detached")
        owner.close()

        terminal = self.managed_attach(configuration, journal)
        terminal.until(b"READY>", 8)
        due_ms = scheduled["data"]["due_ms"]
        remaining = max(0.0, (due_ms - int(time.time() * 1000)) / 1000)
        time.sleep(remaining + .1)
        before = journal.read_bytes()
        refusals = (
            (b"   /model\tspare/host-model/medium save",
             b"You can't change provider settings in this managed session.", None),
            (b"   /model\tspare/'host-model/medium;",
             b"command chain has an unclosed quote", b"spare/'host-model/medium;"),
        )
        for command, error, echo in refusals:
            terminal.output.clear()
            os.write(terminal.master, command + b"\r")
            if echo:
                terminal.until(echo, 8)
            terminal.until_after(error, b"READY>", 8)
            self.assertFalse(resumed.wait(1), "refused model mutation resumed the due timer")
            self.assertEqual(journal.read_bytes(), before)
            self.assertEqual(len(provider.requests), 4)
            self.assertEqual(provider.catalog_requests, [])
        os.write(terminal.master, b"/exit\r")
        terminal.wait(0)

    def managed_primary_selection(self, root, dotdir, sid, configuration, journal, owner,
                                  observer, provider, key, spare, prompt, values, peer, first,
                                  initial, entered, release):
        config_before = configuration.read_bytes()
        provider_calls = len(provider.requests)
        selection_events = lambda: [row for row in read_events(journal)
                                    if row["type"] == "model_selection_changed"]

        def request(target, state, request_id=None, revision=None):
            return dict(type="select_primary", id=request_id or uuid.uuid4().hex,
                        generation=owner.generation, session=sid,
                        instance=owner.capabilities["instance"],
                        expected_settings_revision=revision or state["settings_revision"],
                        **target)

        def pairs(child, bound):
            return self.protected_reply(child, values, self.pair_request(first, bound))

        def warm_cold(bound):
            warm = pairs(pager, bound)
            cold = pairs(self.open_protected(root, dotdir, sid, values), bound)
            self.assertEqual(cold, warm)
            return warm

        first_bound = first["watermark"]
        pager = self.open_protected(root, dotdir, sid, values)
        first_pairs = warm_cold(first_bound)
        self.assertEqual(first_pairs["type"], "protected_pairs_page")

        def dated_rows(page, index, rows):
            proof = page["proofs"][index]
            events = {event["seq"]: event for event in read_events(journal)}
            positions = proof["input"]["seq"], proof["terminal"]["seq"]
            return [dict(row, timestamp=event_timestamp(events[seq]))
                    for row, seq in zip(rows, positions, strict=True)]

        self.assertEqual(first_pairs["rows"], dated_rows(first_pairs, 0, initial["rows"]))
        self.assertEqual(len(first_pairs["proofs"]), 1)

        state = owner.states[-1] if owner.states else owner.until("state")["state"]
        self.assertEqual(state["protected_direct_revision"], state["settings_revision"])
        current = {"provider": state["provider"], "model": state["model"],
                   "effort": state["effort"]}
        original_target = {"provider": current["provider"], "model": current["model"],
                           "effort": current["effort"]}
        noop = request(current, state)
        owner.send(**noop)
        noop_result = owner.result(noop["id"])
        self.assertEqual((noop_result["operation"], noop_result["status"],
                          noop_result["changed"], noop_result["seq"]),
                         ("select_primary", "committed", False, 0))
        self.assertEqual(noop_result["applied"], current)
        self.assertEqual(selection_events(), [])
        self.assertEqual(len(provider.requests), provider_calls)

        spare_target = {"provider": "spare", "model": "host-model", "effort": "medium"}
        stale = request(spare_target, state, revision="0" * 64)
        owner.send(**stale)
        self.assertEqual(owner.result(stale["id"])["event"],
                         "stale primary settings observation")
        for unavailable in (
            {"provider": "spare", "model": "unlisted-only", "effort": "medium"},
            {"provider": "spare", "model": "cache-only-model", "effort": "medium"},
            {"provider": "spare", "model": "cached-alias", "effort": "medium"},
            {"provider": "spare-alias", "model": "host-model", "effort": "medium"},
            {"provider": "spare", "model": "host-model", "effort": "default"},
        ):
            refused = request(unavailable, state)
            owner.send(**refused)
            self.assertEqual(owner.result(refused["id"])["event"],
                             "primary selection target unavailable")
        self.assertEqual(selection_events(), [])
        self.assertEqual(len(provider.requests), provider_calls)

        detached = request(spare_target, state)
        owner.send(type="detach", generation=owner.generation)
        owner.until("detached")
        owner.close()
        owner = View(journal.parent)
        self.addCleanup(owner.close)
        owner.bind()
        owner.send(**detached)
        self.assertEqual(owner.until("error", lambda row: row.get("id") == detached["id"])["id"],
                         detached["id"])
        observer.send(type="receipt", id=detached["id"])
        self.assertEqual(observer.result(detached["id"]),
                         {"type": "result", "id": detached["id"], "status": "unknown"})
        self.assertEqual(selection_events(), [])
        self.assertEqual(len(provider.requests), provider_calls)

        owner.close()
        terminal = self.managed_attach(configuration, journal)
        terminal.until(b"READY>", 8)
        catalog = dotdir / "models.json"
        catalog_data = json.loads(catalog.read_text())
        replacement_model = dict(catalog_data["providers"][0]["models"][0],
                                 id="cache-replacement-model")
        catalog_data["providers"][0]["models"].append(replacement_model)
        replacement = catalog.with_suffix(".next")
        replacement.write_text(json.dumps(catalog_data))
        replacement.chmod(0o600)
        replacement.replace(catalog)
        os.write(terminal.master, b"/model list\r")
        terminal.until_after(b"cache-only-model", b"READY>", 8)
        catalog_state = observer.until("state", lambda message:
            message["state"]["seq"] == state["seq"] and
            message["state"]["settings_revision"] != state["settings_revision"])["state"]
        self.assertEqual(catalog_state["protected_direct_revision"],
                         catalog_state["settings_revision"])
        self.assertEqual(read_boundary(journal),
                         {key: catalog_state[key] for key in ("seq", "end", "sha256")})
        for refused_command in (
            "/model cache",
            "/model spare/host-model",
            "/model spare/host-model/medium save",
            "/model spare/host-model/medium:max",
            "/model spare/'host-model/medium",
            "/model spare/host-model/medium; /help",
        ):
            os.write(terminal.master, (refused_command + "\r").encode())
            terminal.until_after(b"You can't change provider settings in this managed session.",
                                 b"READY>", 8)
        os.write(terminal.master, b"/model spare/cached-alias/medium\r")
        terminal.until_after(b"primary selection target unavailable", b"READY>", 8)
        self.assertEqual(selection_events(), [])
        self.assertEqual(len(provider.requests), provider_calls)
        self.assertEqual(provider.catalog_requests, [])
        os.write(terminal.master, b"/model spare/host-model/medium\r")
        terminal.until_after(b"model for next turn: spare / host-model / medium (until changed)",
                             b"READY>", 8)
        first_change = self.wait_event(journal, "model_selection_changed", first_bound["seq"])
        selected = read_boundary(journal)
        self.assertEqual(first_change["data"], {
            "old_provider": current["provider"], "old_model": current["model"],
            "old_effort": current["effort"], "new_provider": "spare",
            "new_model": "host-model", "new_effort": "medium",
        })
        changed_state = observer.until("state",
            lambda message: message["state"]["seq"] >= first_change["seq"])["state"]
        self.assertEqual({key: changed_state[key] for key in current}, spare_target)
        self.assertNotEqual(changed_state["settings_revision"], state["settings_revision"])
        selected_page = warm_cold(selected)
        self.assertEqual((selected_page["rows"], selected_page["proofs"]),
                         (first_pairs["rows"], first_pairs["proofs"]))
        self.assertEqual(len(provider.requests), provider_calls)
        self.assertEqual(configuration.read_bytes(), config_before)
        predecessor = os.getenv("SNAG_TEST_HISTORY_PREDECESSOR")
        if predecessor:
            old_pager = self.open_protected(root, dotdir, sid, values,
                                            binary=Path(predecessor))
            self.assertEqual(self.protected_reply(old_pager, values,
                self.pair_request(first, first_bound)), first_pairs)
            self.assertEqual(self.protected_reply(old_pager, values,
                self.pair_request(first, selected)),
                {"type": "coverage_hold", "reason": "unsupported", "rows": []})

        original_marker = (f"model for next turn: {current['provider']} / {current['model']} / "
                           f"{current['effort']} (until changed)").encode()
        os.write(terminal.master,
                 f"/model {current['provider']}/{current['model']}/{current['effort']}\r".encode())
        terminal.until_after(original_marker, b"READY>", 8)
        back_to_a_event = self.wait_event(journal, "model_selection_changed", selected["seq"])
        back_to_a = read_boundary(journal)
        self.assertEqual(back_to_a_event["data"], {
            "old_provider": "spare", "old_model": "host-model", "old_effort": "medium",
            "new_provider": current["provider"], "new_model": current["model"],
            "new_effort": current["effort"],
        })
        back_to_a_page = warm_cold(back_to_a)
        self.assertEqual((back_to_a_page["rows"], back_to_a_page["proofs"]),
                         (first_pairs["rows"], first_pairs["proofs"]))
        os.write(terminal.master, b"/model spare/host-model/medium\r")
        terminal.until_after(b"model for next turn: spare / host-model / medium (until changed)",
                             b"READY>", 8)
        back_to_b_event = self.wait_event(journal, "model_selection_changed", back_to_a["seq"])
        back_to_b = read_boundary(journal)
        self.assertEqual(back_to_b_event["data"], {
            "old_provider": current["provider"], "old_model": current["model"],
            "old_effort": current["effort"], "new_provider": "spare",
            "new_model": "host-model", "new_effort": "medium",
        })
        back_to_b_page = warm_cold(back_to_b)
        self.assertEqual((back_to_b_page["rows"], back_to_b_page["proofs"]),
                         (first_pairs["rows"], first_pairs["proofs"]))
        self.assertEqual(len(selection_events()), 3)
        self.assertEqual(len(provider.requests), provider_calls)

        terminal.close()
        provider.credential = spare.read_text().strip()
        owner = View(journal.parent)
        self.addCleanup(owner.close)
        owner.bind()
        back_to_b_state = owner.states[-1] if owner.states else owner.until("state")["state"]
        self.assertEqual(back_to_b_state["protected_direct_revision"],
                         back_to_b_state["settings_revision"])
        guarded = owner.direct_request(prompt, back_to_b,
            protected_direct_revision=back_to_b_state["protected_direct_revision"])
        owner.send(**guarded)
        sent = owner.result(guarded["id"])
        self.assertEqual((sent["status"], sent["event"]), ("committed", "input_received"))
        self.assertEqual(sent["expected"]["protected_direct_revision"],
                         guarded["protected_direct_revision"])
        self.assertTrue(entered.wait(8), "selected profile request never reached loopback")
        self.assertEqual(provider.requests[-1]["body"]["model"], "host-model")
        active_state = owner.until("state", lambda message: message["state"]["active"])["state"]
        busy = request(original_target, active_state)
        owner.send(**busy)
        busy_result = owner.result(busy["id"])
        self.assertEqual((busy_result["operation"], busy_result["status"]),
                         ("select_primary", "rejected"))
        self.assertIn("owner is busy", busy_result["event"])
        self.assertEqual(len(selection_events()), 3)
        self.assertEqual(len(provider.requests), provider_calls + 1)
        release.set()
        self.wait_event(journal, "turn_completed", sent["seq"])
        spare_bound = read_boundary(journal)
        spare_page = warm_cold(spare_bound)
        self.assertEqual(spare_page["type"], "protected_pairs_page")
        self.assertEqual(len(spare_page["rows"]), 4)
        self.assertEqual(spare_page["rows"][:2], first_pairs["rows"])
        self.assertEqual(spare_page["proofs"][:1], first_pairs["proofs"])
        self.assertEqual(spare_page["rows"][2:], dated_rows(spare_page, 1, [
            {"id": f"event/{sent['seq']}/input_received", "role": "user",
             "text": "follow up <redacted:secret> then <redacted:secret>"},
            {"id": spare_page["proofs"][1]["response"] + "/0", "role": "assistant",
             "text": "answer <redacted:secret> then <redacted:secret>"},
        ]))

        end_state = owner.until("state", lambda message:
            not message["state"]["active"] and message["state"]["seq"] >= spare_bound["seq"])["state"]
        restore_id = uuid.uuid4().hex
        restore = request(original_target, end_state, request_id=restore_id)
        owner.send(**restore)
        second_change = self.wait_event(journal, "model_selection_changed", spare_bound["seq"])
        owner.close()
        recovered = View(journal.parent)
        self.addCleanup(recovered.close)
        result = self.wait_receipt(recovered, restore_id)
        self.assertEqual((result["operation"], result["status"], result["changed"],
                          result["seq"], result["event"]),
                         ("select_primary", "committed", True, second_change["seq"],
                          "model_selection_changed"))
        self.assertEqual(recovered.receipt(restore_id), result)
        recovered.send(**guarded)
        self.assertEqual(recovered.result(guarded["id"]), sent)
        restored = read_boundary(journal)
        restored_page = warm_cold(restored)
        self.assertEqual((restored_page["rows"], restored_page["proofs"]),
                         (spare_page["rows"], spare_page["proofs"]))
        self.assertEqual(len(provider.requests), provider_calls + 1)

        recovered.bind()
        owner = recovered
        provider.credential = key.read_text().strip()
        restored_state = (recovered.states[-1] if recovered.states else
                          recovered.until("state")["state"])
        self.assertEqual(restored_state["protected_direct_revision"],
                         restored_state["settings_revision"])
        guarded_final = recovered.direct_request(prompt, restored,
            protected_direct_revision=restored_state["protected_direct_revision"])
        recovered.send(**guarded_final)
        final = recovered.result(guarded_final["id"])
        self.assertEqual((final["status"], final["event"]), ("committed", "input_received"))
        final_close = self.wait_event(journal, "turn_completed", final["seq"])
        final_state = recovered.until("state", lambda message:
            not message["state"]["active"] and
            message["state"]["seq"] >= final_close["seq"])["state"]
        final_bound = read_boundary(journal)
        final_page = warm_cold(final_bound)
        self.assertEqual(final_page["type"], "protected_pairs_page")
        self.assertEqual(len(final_page["rows"]), 6)
        self.assertEqual(final_page["rows"][:4], spare_page["rows"])
        self.assertEqual(final_page["proofs"][:2], spare_page["proofs"])
        self.assertEqual(final_page["rows"][4:], dated_rows(final_page, 2, [
            {"id": f"event/{final['seq']}/input_received", "role": "user",
             "text": "follow up <redacted:secret> then <redacted:secret>"},
            {"id": final_page["proofs"][2]["response"] + "/0", "role": "assistant",
             "text": "answer <redacted:secret> then <redacted:secret>"},
        ]))
        self.assertFalse(final_page["more"])
        self.assertEqual(final_page["next_before"], 0)
        encoded_rows = json.dumps(final_page["rows"])
        for value in values:
            self.assertNotIn(value, encoded_rows)
        self.assertEqual(len(selection_events()), 4)
        self.assertEqual(len(provider.requests), provider_calls + 2)
        self.assertEqual(provider.catalog_requests, [])
        self.assertEqual(configuration.read_bytes(), config_before)
        self.assertIsNone(provider.failure)

        older = self.open_protected(root, dotdir, sid, values)
        self.assertEqual(pairs(older, first_bound), first_pairs)
        self.broken_selection_transition(root, journal, first, first_pairs, current, values)

        recovered.close()
        terminal = self.managed_attach(configuration, journal)
        terminal.until(b"READY>", 8)
        os.write(terminal.master, b"/configure\r")
        terminal.until_after(b"configuration reloaded", b"READY>", 8)
        os.write(terminal.master, b"/model spare/host-model/medium\r")
        terminal.until_after(b"model for next turn: spare / host-model / medium (until changed)",
                             b"READY>", 8)
        provider.credential = spare.read_text().strip()
        os.write(terminal.master, (prompt + "\r").encode())
        reloaded_input = self.wait_event(journal, "input_received", final_bound["seq"])
        self.wait_event(journal, "turn_completed", reloaded_input["seq"])
        os.write(terminal.master,
                 f"/model {current['provider']}/{current['model']}/{current['effort']}\r".encode())
        restored_marker = (f"model for next turn: {current['provider']} / {current['model']} / "
                           f"{current['effort']} (until changed)").encode()
        terminal.until_after(restored_marker, b"READY>", 8)
        reload_bound = read_boundary(journal)
        self.assertEqual(pairs(pager, reload_bound),
                         {"type": "coverage_hold", "reason": "unsupported", "rows": []})
        original = self.open_protected(root, dotdir, sid, values)
        self.assertEqual(pairs(original, first_bound), first_pairs)
        self.assertEqual(len(provider.requests), provider_calls + 3)
        terminal.close()

        recovered = View(journal.parent)
        self.addCleanup(recovered.close)
        recovered.bind()
        owner = recovered
        provider.credential = key.read_text().strip()
        final_state = (recovered.states[-1] if recovered.states else
                       recovered.until("state")["state"])

        before = journal.read_bytes()
        pid = struct.unpack("3i", recovered.peer.getsockopt(socket.SOL_SOCKET,
                                                             socket.SO_PEERCRED, 12))[0]
        limits = resource.prlimit(pid, resource.RLIMIT_FSIZE)
        uncertain = request(spare_target, final_state)
        try:
            resource.prlimit(pid, resource.RLIMIT_FSIZE, (len(before), limits[1]))
            recovered.send(**uncertain)
            unknown = recovered.result(uncertain["id"])
        finally:
            resource.prlimit(pid, resource.RLIMIT_FSIZE, limits)
        self.assertEqual((unknown["operation"], unknown["status"], unknown["seq"]),
                         ("select_primary", "unknown", 0))
        self.assertEqual(recovered.receipt(uncertain["id"]), unknown)
        held = request(spare_target, final_state)
        recovered.send(**held)
        self.assertEqual(recovered.result(held["id"])["event"],
                         "previous primary selection requires fresh recovery")
        self.assertEqual(journal.read_bytes(), before)
        self.assertEqual(len(provider.requests), provider_calls + 3)
        self.stop_managed(recovered)

    def broken_selection_transition(self, root, source, first, expected, current, values):
        sid = source.parent.name
        dotdir = root / "broken-selection"
        directory = dotdir / "sessions" / sid
        directory.mkdir(mode=0o700, parents=True)
        dotdir.chmod(0o700)
        directory.parent.chmod(0o700)
        journal = directory / "journal.bin"
        with source.open("rb") as stream:
            journal.write_bytes(stream.read(first["watermark"]["end"]))
        journal.chmod(0o600)
        index = directory / "history.idx"
        index.touch(mode=0o600)
        wrong = {
            "old_provider": "not-the-current-provider", "old_model": current["model"],
            "old_effort": current["effort"], "new_provider": "spare",
            "new_model": "host-model", "new_effort": "medium",
        }
        restored = {
            "old_provider": "spare", "old_model": "host-model", "old_effort": "medium",
            "new_provider": current["provider"], "new_model": current["model"],
            "new_effort": current["effort"],
        }
        payload = b"".join(json.dumps([{"type": "model_selection_changed", "data": data}],
                                      separators=(",", ":")).encode() + b"\n"
                           for data in (wrong, restored))
        written = subprocess.run([str(READER), "--append-pager-fixture", str(journal),
                                  str(index)], input=payload, capture_output=True, timeout=15)
        self.assertEqual(written.returncode, 0, written.stderr.decode(errors="replace"))
        bounds = [json.loads(line) for line in written.stdout.splitlines()]
        self.assertEqual(len(bounds), 2)
        scope = dict(first, directory=self.file_identity(directory),
                     journal=self.file_identity(journal))
        peer = self.open_protected(root, dotdir, sid, values)
        self.assertEqual(self.protected_reply(peer, values, self.pair_request(scope, bounds[-1])),
                         {"type": "coverage_hold", "reason": "unsupported", "rows": []})
        original = self.open_protected(root, dotdir, sid, values)
        original_request = self.pair_request(scope, first["watermark"])
        self.assertEqual(self.protected_reply(original, values, original_request),
                         dict(expected, request=original_request))

    @staticmethod
    def split_history_response(sequence, secret, other, input_tokens=None):
        full = f"answer {secret} then {other}"
        index = {"output_index": 0, "content_index": 0, "item_id": f"message-{sequence}"}
        item = {"id": index["item_id"], "type": "message", "status": "in_progress",
                "role": "assistant", "phase": "final_answer", "content": []}
        opening = event("response.created",
            response={"id": f"fixture-{sequence}", "status": "in_progress", "output": []})
        opening += event("response.output_item.added", output_index=0, item=item)
        opening += event("response.content_part.added", **index,
                         part={"type": "output_text", "text": ""})
        middle = len(secret) // 2
        parts = (f"answer {secret[:middle]}", f"{secret[middle:]} then {other[:middle]}",
                 other[middle:])
        stream = b"".join(event("response.output_text.delta", **index, delta=part) for part in parts)
        stream += event("response.output_text.done", **index, text=full)
        completed = dict(item, status="completed", content=[{"type": "output_text", "text": full}])
        stream += event("response.output_item.done", output_index=0, item=completed)
        response = {"id": f"fixture-{sequence}", "status": "completed",
                    "output": [completed]}
        if input_tokens is not None:
            response["usage"] = {"input_tokens": input_tokens, "output_tokens": 1,
                                 "total_tokens": input_tokens + 1}
        return opening + stream + event("response.completed", response=response)

    def managed_second_turn(self, mode, root, dotdir, sid, configuration, journal, owner,
                            provider, key, prompt, values, peer, first, initial, entered, release):
        def read(bound, child=peer, **overrides):
            scope = dict(first, direct=2, watermark=bound, last=bound["seq"])
            scope.update(overrides)
            return self.protected_reply(child, values, scope)

        starting = first["watermark"]
        first_page = read(starting)
        for malformed in (True, "2", 1, 3):
            self.assertEqual(read(starting, direct=malformed), {"type": "error", "code": "invalid"})
        self.assertEqual(first_page, dict({k: v for k, v in initial.items() if k != "proof"},
            type="protected_direct_page", direct=2, proofs=[dict(initial["proof"],
                input={"seq": first["initial"]["seq"], "source": "submit",
                       "request": first["initial"]["id"]})]))

        def held(bound):
            result = read(bound)
            self.assertEqual(result["type"], "coverage_hold")
            self.assertEqual(result["rows"], [])
            for _ in range(2):
                self.assertEqual(read(starting), first_page)
            self.assertEqual(self.protected_reply(peer, values, first), initial)

        # A file replacement is irrelevant to the retained key. An actual reload
        # of the same INI, exercised separately, invalidates the association.
        replacement = key.with_suffix(".replacement")
        changed_key = values[0] + "-replacement"
        replacement.write_text(changed_key + "\n")
        replacement.chmod(0o600)
        replacement.replace(key)
        local = None
        if mode in ("terminal", "reload", "changed-config"):
            owner.close()
            local = self.managed_attach(configuration, journal)
            local.until(b"READY>", 8)
            if mode == "reload":
                os.write(local.master, b"/configure\r")
                local.until_after(b"configuration reloaded", b"READY>", 8)
                provider.credential = changed_key
            elif mode == "changed-config":
                with configuration.open("a") as snapshot:
                    snapshot.write("\n# changed after startup\n")
                os.write(local.master, b"/configure\r")
                local.until_after(b"managed configuration snapshot changed", b"READY>", 8)
                self.assertEqual(len(provider.requests), 1)
            os.write(local.master, (prompt + "\r").encode())
            witness = {"source": "terminal"}
        else:
            if mode == "worknote":
                (root / "WORKNOTE.md").write_text("synthetic worknote\n")
            options = {}
            if mode == "captured":
                options = {"route": "rollout", "capture": {
                    "received": int(time.time() * 1000), "label": "idle > ", "view": 1,
                    "active": False, "view_applied": False, "turn": 0, "verbosity": 0,
                    "selection": [0, 0], "targets": [], "scopes": [],
                    "conversation": None, "address": None,
                }}
            if mode == "direct":
                direct = owner.direct_request(prompt, starting)
                self.direct_admission_controls(owner, journal, direct)
                owner.send(**direct)
                request = direct["id"]
                pending = owner.until("result", lambda msg: msg["id"] == request)
                self.assertEqual(pending, {
                    "type": "result", "id": request, "status": "pending", "operation": "submit_direct",
                    "expected": {
                        "session": sid, "instance": first["instance"], "generation": owner.generation,
                        "watermark": starting, "text_sha256": hashlib.sha256(prompt.encode()).hexdigest(),
                    },
                })
            else:
                request = owner.submit(prompt, **options)
            receipt = owner.result(request)
            self.assertEqual((receipt["status"], receipt["event"]), ("committed", "input_received"))
            witness = {"source": "submit", "request": request}
        self.assertTrue(entered.wait(8), "second direct request never reached loopback")
        received = self.wait_event(journal, "input_received", starting["seq"])
        witness["seq"] = received["seq"]
        self.assertTrue(received["data"]["text"] == prompt, "durable prompt differs")
        if mode == "direct":
            self.assertEqual(receipt["seq"], received["seq"])
            self.assertEqual(receipt["expected"], pending["expected"])
            self.assertEqual(receipt["draft_cleared"], 0)
            active = owner.direct_request("active request must not steer", read_boundary(journal))
            owner.send(**active)
            self.assertEqual(owner.result(active["id"])["status"], "rejected")
            owner.send(**direct)
            self.assertEqual(owner.result(request), receipt)
            self.assertEqual(len(provider.requests), 2)
        active_bound = read_boundary(journal)
        held(active_bound)
        if mode in ("terminal", "submit", "reload", "changed-config", "failed"):
            observer = View(journal.parent)
            self.addCleanup(observer.close)
            self.wait_tail_state(observer, active_bound)
            active_tail = self.live_tail(observer, active_bound)
            if mode in ("reload", "changed-config"):
                self.assertEqual(active_tail["status"], "unavailable")
            else:
                self.assertEqual(active_tail["status"], "ok")
                snapshot = active_tail["tail"]
                self.assertEqual(snapshot["phase"], "active")
                self.assertEqual(snapshot["preceding"], starting)
                observed = {"source": snapshot["origin"], "seq": snapshot["input_seq"]}
                if "request" in snapshot:
                    observed["request"] = snapshot["request"]
                self.assertEqual(observed, witness)
                self.assertIsNone(snapshot["preview"])
        release.set()
        if mode == "failed":
            self.wait_event(journal, "response_failed", starting["seq"])
            failed = self.wait_event(journal, "turn_failed", starting["seq"])
            end = read_boundary(journal)
            self.wait_tail_state(observer, end)
            self.assertEqual(self.live_tail(observer, end)["tail"],
                             active_tail["tail"] | {"phase": "failed", "end_seq": failed["seq"]})
        else:
            self.wait_event(journal, "turn_completed", starting["seq"])
        second_bound = read_boundary(journal)
        if mode in ("terminal", "submit", "direct", "repeat", "repeat-gap"):
            fresh = self.open_protected(root, dotdir, sid, values)
            second = read(second_bound, fresh)
            self.assertEqual(second["type"], "protected_direct_page")
            self.assertEqual(second["rows"][:2], first_page["rows"])
            self.assertEqual(second["proofs"][0], first_page["proofs"][0])
            self.assertEqual(second["proofs"][1]["input"], witness)
            proof = second["proofs"][1]
            self.assertEqual(second["rows"][2:], [
                {"id": f"event/{received['seq']}/input_received", "role": "user",
                 "text": "follow up <redacted:secret> then <redacted:secret>"},
                {"id": proof["response"] + "/0", "role": "assistant",
                 "text": "answer <redacted:secret> then <redacted:secret>"},
            ])
            held(proof["terminal"])  # Before the adjacent optional record.
            held(proof["receipt"])   # Receipt alone cannot prove the turn closed.
            self.assertEqual(read(second_bound), second)
            self.assertEqual(self.protected_reply(peer, values,
                dict(first, watermark=second_bound, last=second_bound["seq"]))["rows"], [])
        else:
            held(second_bound)
        self.assertEqual(len(provider.requests), 2)
        self.assertEqual(provider.catalog_requests, [])
        if mode == "submit":
            third = owner.result(owner.submit("an extra direct turn"))
            self.assertEqual(third["status"], "committed")
            self.wait_event(journal, "turn_completed", second_bound["seq"])
            held(read_boundary(journal))
            self.assertEqual(read(second_bound), second)
            self.assertEqual(len(provider.requests), 3)
        if mode == "direct":
            owner = self.direct_contention(configuration, journal, owner, provider,
                                           second_bound, direct, receipt)
            held(read_boundary(journal))
            self.assertEqual(read(second_bound), second)
            self.direct_checkpoint_after_close(journal, owner, provider)
            self.direct_checkpoint_after_input(journal, owner, provider)
            self.direct_uncertain_append(journal, owner, provider)
        if mode in ("repeat", "repeat-gap"):
            pager = self.open_protected(root, dotdir, sid, values)
            second_request = self.pair_request(first, second_bound)
            page = self.protected_reply(pager, values, second_request)
            events = {event["seq"]: event for event in read_events(journal)}
            positions = [sequence for proof in second["proofs"]
                         for sequence in (proof["input"]["seq"], proof["terminal"]["seq"])]
            stamped = [dict(row, timestamp=event_timestamp(events[sequence]))
                       for row, sequence in zip(second["rows"], positions, strict=True)]
            self.assertEqual(page, {
                "type": "protected_pairs_page", "session": sid, "request": second_request,
                "page_watermark": second_bound, "proofs": second["proofs"],
                "rows": stamped, "next_before": 0, "more": False,
            })
            conditional = None
            after_submit = second_bound
            if mode == "repeat":
                before = journal.read_bytes()
                draft = owner.draft()
                stale = owner.direct_request(prompt, starting)
                owner.send(**stale)
                refused = owner.result(stale["id"])
                self.assertEqual((refused["operation"], refused["status"], refused["seq"],
                                  refused["event"]),
                                 ("submit_direct", "rejected", 0, "stale direct input frontier"))
                self.assertEqual(journal.read_bytes(), before)
                self.assertEqual(len(provider.requests), 2)
                self.assertEqual(owner.draft(), draft)
                fresh = owner.direct_request(prompt, second_bound)
                owner.send(**fresh)
                conditional = owner.result(fresh["id"])
                event = self.wait_event(journal, "input_received", second_bound["seq"])
                self.assertEqual(
                    (conditional["operation"], conditional["status"], conditional["seq"],
                     conditional["event"], conditional["draft_cleared"]),
                    ("submit_direct", "committed", event["seq"], "input_received", 0))
                self.assertEqual(conditional["expected"], {
                    "session": sid, "instance": first["instance"], "generation": owner.generation,
                    "watermark": second_bound, "text_sha256": hashlib.sha256(prompt.encode()).hexdigest(),
                })
                self.wait_event(journal, "turn_completed", event["seq"])
                after_submit = read_boundary(journal)
                self.assertEqual(len(provider.requests), 3)
                held(after_submit)
            owner.close()
            local = self.managed_attach(configuration, journal)
            local.until(b"READY>", 8)
            if mode == "repeat-gap":
                (root / "WORKNOTE.md").write_text("synthetic repeated worknote\n")
            os.write(local.master, (prompt + "\r").encode())
            self.wait_event(journal, "turn_completed", after_submit["seq"])
            after_terminal = read_boundary(journal)
            local.close()
            local = None

            owner = View(journal.parent)
            self.addCleanup(owner.close)
            self.assertEqual(owner.capabilities["instance"], first["instance"])
            owner.bind()
            if conditional is not None:
                self.assertEqual(owner.receipt(stale["id"]), refused)
                self.assertEqual(owner.receipt(fresh["id"]), conditional)
            sent = owner.result(owner.submit(prompt))
            self.assertEqual((sent["status"], sent["event"]), ("committed", "input_received"))
            self.wait_event(journal, "turn_completed", after_terminal["seq"])
            final_bound = read_boundary(journal)
            followups = [None, sent] if conditional is None else [conditional, None, sent]
            self.assertEqual(len(provider.requests), 2 + len(followups))
            self.assertEqual(provider.catalog_requests, [])
            self.assertIsNone(provider.failure)
            held(after_terminal)
            held(final_bound)
            self.assertEqual(read(second_bound), second)
            self.assert_repeated_direct_records(journal, first, second, followups, prompt, values,
                                                broken=mode == "repeat-gap")
            request = self.pair_request(first, final_bound)
            newest = self.protected_reply(pager, values, request)
            older = dict(request, through=second_bound["seq"], before=second["proofs"][1]["input"]["seq"])
            for cut in (second["proofs"][1]["terminal"], second["proofs"][1]["receipt"]):
                incomplete = self.open_protected(root, dotdir, sid, values)
                self.assertEqual(self.protected_reply(incomplete, values, self.pair_request(first, cut)),
                                 {"type": "coverage_hold", "reason": "unsupported", "rows": []})
            if mode == "repeat-gap":
                self.assertEqual(newest, {"type": "coverage_hold", "reason": "unsupported",
                                          "rows": []})
                self.assertEqual(self.protected_reply(pager, values, older), newest)
            else:
                self.assertEqual(newest["type"], "protected_pairs_page")
                self.assertEqual((newest["request"], newest["page_watermark"]), (request, final_bound))
                self.assertEqual(newest["proofs"][:2], second["proofs"])
                self.assertEqual(newest["rows"][:4], stamped)
                self.assertEqual(newest["next_before"], 0)
                self.assertFalse(newest["more"])
                self.assertEqual(len(newest["rows"]), 10)
                witnesses = [proof["input"] for proof in newest["proofs"][2:]]
                terminal_input = next(row["seq"] for row in read_events(journal)
                    if after_submit["seq"] < row["seq"] and row["type"] == "input_received")
                self.assertEqual(witnesses, [
                    {"seq": conditional["seq"], "source": "submit", "request": conditional["id"]},
                    {"seq": terminal_input, "source": "terminal"},
                    {"seq": sent["seq"], "source": "submit", "request": sent["id"]},
                ])
                answer = self.protected_reply(pager, values, older)
                self.assertEqual(answer, dict(page, request=older,
                    rows=page["rows"][:2], proofs=page["proofs"][:1]))
                cold = self.open_protected(root, dotdir, sid, values)
                self.assertEqual(self.protected_reply(cold, values, older), answer)
                # The requested cut must contain the selected later input and its close.
                split = dict(older, through=second["proofs"][1]["receipt"]["seq"])
                self.assertEqual(self.protected_reply(pager, values, split),
                                 {"type": "coverage_hold", "reason": "contradiction", "rows": []})
                self.assertEqual(self.protected_reply(cold, values, dict(older,
                    before=older["before"] + 1)),
                    {"type": "coverage_hold", "reason": "contradiction", "rows": []})
            if conditional is not None:
                before = journal.read_bytes()
                self.direct_uncertain_append(journal, owner, provider)
                self.assertEqual(journal.read_bytes(), before)
        if local:
            local.close()
            owner = View(journal.parent)
            self.addCleanup(owner.close)
            owner.bind()
        self.stop_managed(owner)
        if mode == "repeat":
            self.protected_pager_fixture(root, journal, first, second, values)


    def direct_admission_controls(self, owner, journal, direct):
        before = journal.read_bytes()
        self.assertEqual(owner.receipt(direct["id"]), {
            "type": "result", "id": direct["id"], "status": "unknown",
        })
        draft = owner.draft()
        owner.send(type="draft", generation=owner.generation, route="rollout",
                   revision=draft["revision"], edit=1, text="keep native draft", cursor=17)
        self.assertEqual(owner.until("draft", lambda msg: msg.get("edit") == 1)["status"], "accepted")
        stale = dict(direct["watermark"], end=direct["watermark"]["end"] + 1)
        bad = [
            {"text": "   "}, {"text": " /ro rejected"}, {"text": "/help\nno command"},
            {"route": "rollout"}, {"capture": {}}, {"draft_revision": 1},
            {"generation": owner.generation + 1}, {"instance": "f" * 32},
            {"watermark": dict(stale, seq=True)}, {"watermark": dict(stale, extra=0)},
        ]
        for override in bad:
            request = dict(direct, **override)
            owner.send(**request)
            self.assertEqual(owner.until("error")["id"], request["id"])
        for watermark in (stale, dict(direct["watermark"], sha256="e" * 64)):
            request = owner.direct_request("contradictory current observation", watermark)
            owner.send(**request)
            self.assertEqual(owner.result(request["id"])["status"], "rejected")
        self.assertEqual(journal.read_bytes(), before)
        self.assertEqual(owner.draft()["text"], "keep native draft")

    def direct_contention(self, configuration, journal, owner, provider, second, direct, receipt):
        def rebind():
            peer = View(journal.parent)
            self.addCleanup(peer.close)
            peer.bind()
            return peer

        def refuse(peer, watermark):
            before = journal.read_bytes()
            count = len(provider.requests)
            draft = peer.draft()
            stale = peer.direct_request("stale send must not create work", watermark)
            peer.send(**stale)
            self.assertEqual(peer.result(stale["id"])["status"], "rejected")
            self.assertEqual(journal.read_bytes(), before)
            self.assertEqual(len(provider.requests), count)
            self.assertEqual(peer.draft(), draft)

        for changed in ({"text": "different text"}, {"watermark": second},
                        {"generation": owner.generation + 1}):
            owner.send(**dict(direct, **changed))
            self.assertEqual(owner.until("error")["id"], direct["id"])
        owner.send(type="submit", id=direct["id"], generation=owner.generation, text=direct["text"])
        self.assertEqual(owner.until("error")["id"], direct["id"])
        self.assertEqual(owner.receipt(direct["id"]), receipt)
        self.assertEqual(owner.draft()["text"], "keep native draft")

        # A fresh third admission has no history-projection quota. Recover
        # its receipt from a different peer without reading the first reply.
        third = owner.direct_request("third conditional input", second)
        owner.send(**third)
        event = self.wait_event(journal, "input_received", second["seq"])
        owner.close()
        passive = View(journal.parent)
        self.addCleanup(passive.close)
        outcome = self.wait_receipt(passive, third["id"])
        self.assertEqual((outcome["status"], outcome["seq"], outcome["event"]),
                         ("committed", event["seq"], "input_received"))
        self.assertEqual(event["data"]["text"], third["text"])
        self.wait_event(journal, "turn_completed", event["seq"])
        self.assertEqual(len(provider.requests), 3)
        after_third = read_boundary(journal)

        terminal = self.managed_attach(configuration, journal)
        try:
            terminal.until(b"READY>", 8)
            os.write(terminal.master, b"\x15classic input wins\r")
            event = self.wait_event(journal, "input_received", after_third["seq"])
            self.assertEqual(event["data"]["text"], "classic input wins")
            self.wait_event(journal, "turn_completed", event["seq"])
        finally:
            terminal.close()
        owner = rebind()
        old = owner.direct_request("old controller must not send", read_boundary(journal),
                                   generation=third["generation"])
        owner.send(**old)
        self.assertEqual(owner.until("error")["id"], old["id"])
        self.assertEqual(owner.receipt(old["id"])["status"], "unknown")
        refuse(owner, after_third)

        after_cli = read_boundary(journal)
        request = uuid.uuid4().hex
        passive.send(type="send", id=request, text="independent input wins")
        self.assertEqual(passive.result(request)["status"], "committed")
        self.wait_event(journal, "turn_completed", after_cli["seq"])
        refuse(owner, after_cli)

        trial = read_boundary(journal)
        self.assertEqual(owner.result(owner.submit("arm fixture timer"))["status"], "committed")
        scheduled = self.wait_event(journal, "timer_scheduled", trial["seq"])
        completed = self.wait_event(journal, "turn_completed", scheduled["seq"])
        idle = owner.until("state",
            lambda msg: msg["state"]["seq"] >= completed["seq"] and not msg["state"]["active"])
        timer_frontier = {key: idle["state"][key] for key in ("seq", "end", "sha256")}
        timer = self.wait_event(journal, "input_received", completed["seq"])
        self.assertLess(timer_frontier["seq"], timer["seq"])
        self.assertEqual(timer["data"]["origin"], "timer")
        self.wait_event(journal, "turn_completed", timer["seq"])
        refuse(owner, timer_frontier)
        self.assertEqual(len(provider.requests), 8)
        self.assertEqual(provider.catalog_requests, [])
        return owner

    @staticmethod
    def checkpoint_sequence(journal):
        records = subprocess.check_output([str(READER), "--storage-records", str(journal)],
                                          timeout=5)
        latest = 0
        offset = 0
        while offset < len(records):
            size, seq, _, kind, _, _ = struct.unpack_from("<QQQHHI", records, offset)
            if kind == 0x8001:
                latest = seq
            offset += size
        return latest

    def direct_checkpoint_after_close(self, journal, owner, provider):
        # Position a turn so its final closure reaches the maintenance threshold.
        starting = read_boundary(journal)
        self.assertEqual(owner.result(owner.submit("measure a plain turn"))["status"], "committed")
        completed = self.wait_event(journal, "turn_completed", starting["seq"])
        span = completed["seq"] - starting["seq"]
        checkpoint = self.checkpoint_sequence(journal)
        threshold = checkpoint + 128
        self.assertLess(completed["seq"], threshold - span)
        for seq in range(completed["seq"], threshold - span):
            result = owner.result(owner.command(f"/session name Fixture {seq}"))
            self.assertEqual((result["status"], result["outcome"]), ("completed", "ok"))
        self.assertEqual(read_boundary(journal)["seq"], threshold - span)
        self.assertEqual(owner.result(owner.submit("close at the checkpoint threshold"))["status"],
                         "committed")
        close = self.wait_event(journal, "turn_completed", threshold - span)
        self.assertEqual(close["seq"], threshold)
        idle = owner.until("state", lambda msg: not msg["state"]["active"] and
                           msg["state"]["seq"] >= close["seq"])["state"]
        offered = {key: idle[key] for key in ("seq", "end", "sha256")}
        self.assertEqual(offered, read_boundary(journal))
        checkpoint_before = self.checkpoint_sequence(journal)

        draft = owner.draft()
        count = len(provider.requests)
        request = owner.direct_request("input after checkpoint upkeep", offered)
        owner.send(**request)
        committed = owner.result(request["id"])
        self.assertEqual((committed["status"], committed["seq"], committed["event"]),
                         ("committed", offered["seq"] + 1, "input_received"),
                         (offered["seq"], checkpoint_before, self.checkpoint_sequence(journal)))
        self.assertEqual((checkpoint_before, offered["seq"]), (threshold + 1, threshold + 1))
        event = self.wait_event(journal, "input_received", offered["seq"])
        self.assertEqual((event["seq"], event["data"]["text"]),
                         (committed["seq"], request["text"]))
        completed = self.wait_event(journal, "turn_completed", committed["seq"])
        idle = owner.until("state", lambda msg: not msg["state"]["active"] and
                           msg["state"]["seq"] >= completed["seq"])["state"]
        after = read_boundary(journal)
        self.assertEqual(after["seq"], idle["seq"])
        passive = View(journal.parent)
        self.addCleanup(passive.close)
        self.assertEqual(passive.receipt(request["id"]), committed)
        owner.send(**request)
        self.assertEqual(owner.result(request["id"]), committed)
        stale = owner.direct_request("input at a superseded frontier", offered)
        owner.send(**stale)
        rejected = owner.result(stale["id"])
        self.assertEqual((rejected["status"], rejected["seq"], rejected["draft_cleared"]),
                         ("rejected", 0, 0))
        self.assertEqual(passive.receipt(stale["id"]), rejected)
        self.assertEqual(read_boundary(journal), after)
        self.assertEqual(len(provider.requests), count + 1)
        self.assertEqual(owner.draft(), draft)

    def direct_checkpoint_after_input(self, journal, owner, provider):
        checkpoint = self.checkpoint_sequence(journal)
        one_short = checkpoint + 127
        start = read_boundary(journal)["seq"]
        self.assertLess(start, one_short)
        for seq in range(start, one_short):
            result = owner.result(owner.command(f"/session name Fixture {seq}"))
            self.assertEqual((result["status"], result["outcome"]), ("completed", "ok"))
        before = read_boundary(journal)
        self.assertEqual(before["seq"], one_short)
        self.assertEqual(self.checkpoint_sequence(journal), checkpoint)

        draft = owner.draft()
        count = len(provider.requests)
        request = owner.direct_request("input at the checkpoint threshold", before)
        owner.send(**request)
        committed = owner.result(request["id"])
        event = self.wait_event(journal, "input_received", one_short)
        self.assertEqual((event["seq"], event["data"]["text"]), (one_short + 1, request["text"]))
        self.assertEqual((committed["status"], committed["seq"], committed["event"]),
                         ("committed", event["seq"], "input_received"))
        self.assertEqual(self.checkpoint_sequence(journal), event["seq"] + 1)
        self.assertEqual(owner.receipt(request["id"]), committed)
        observer = View(journal.parent)
        self.addCleanup(observer.close)
        self.assertEqual(observer.capabilities["instance"], request["instance"])
        self.assertEqual(observer.receipt(request["id"]), committed)
        self.wait_event(journal, "turn_completed", event["seq"])
        self.assertEqual(len(provider.requests), count + 1)
        self.assertEqual(owner.draft(), draft)

    def direct_uncertain_append(self, journal, owner, provider):
        before = read_boundary(journal)
        count = len(provider.requests)
        draft = owner.draft()
        pid, uid, _ = struct.unpack("3i", owner.peer.getsockopt(socket.SOL_SOCKET,
                                                               socket.SO_PEERCRED, 12))
        self.assertEqual(uid, os.geteuid())
        limits = resource.prlimit(pid, resource.RLIMIT_FSIZE)
        resource.prlimit(pid, resource.RLIMIT_FSIZE, (before["end"], limits[1]))
        request = owner.direct_request("write fault must stay uncertain", before)
        try:
            owner.send(**request)
            uncertain = owner.result(request["id"])
        finally:
            resource.prlimit(pid, resource.RLIMIT_FSIZE, limits)
        self.assertEqual((uncertain["operation"], uncertain["status"], uncertain["seq"]),
                         ("submit_direct", "unknown", 0))
        passive = View(journal.parent)
        self.addCleanup(passive.close)
        self.assertEqual(passive.receipt(request["id"]), uncertain)
        owner.send(**request)
        self.assertEqual(owner.result(request["id"]), uncertain)
        fresh = owner.direct_request("fresh input remains held after write fault", before)
        owner.send(**fresh)
        self.assertEqual(owner.result(fresh["id"])["status"], "rejected")
        self.assertEqual(read_boundary(journal), before)
        self.assertEqual(owner.draft(), draft)
        self.assertEqual(len(provider.requests), count)

    @staticmethod
    def pager_fixture_batches(journal, template, scope, input_seq, number, width, duplicate):
        """Expand one real typed pair with new positions and synthetic content."""
        start = next(row["seq"] for row in template if row["type"] == "input_received")
        close = next(row["seq"] for row in template if row["type"] == "turn_completed")
        events = {row["type"]: row["data"] for row in template if start <= row["seq"] <= close}
        turn, response, item = (f"{number:032x}", f"{number + 100:032x}", f"{number + 200:032x}")
        request = duplicate or f"{number + 300:032x}"
        selected = events["input_received"]["text"]
        prefix = []
        for kind in ("input_received", "turn_started", "input_admitted", "response_started"):
            data = dict(events[kind])
            for key, value in (("turn_id", turn), ("response_id", response), ("turn_number", number)):
                if key in data:
                    data[key] = value
            prefix.append({"type": kind, "data": data})
        output = events["response_output"]
        cuts = (0, width // 4, width // 2, width * 21 // 32, width)
        fragments = [
            {"type": "response_output", "data": dict(output, turn_id=turn,
                response_id=response, offset=offset,
                item=dict(output["item"], local_item_id=item, text="x" * (end - offset)))}
            for offset, end in zip(cuts, cuts[1:])
        ]
        terminal = events["response_completed"]
        final = dict(terminal["items"][0], local_item_id=item, text="x" * width)
        # The receipt binds the entire raw range, and the fixture writer fills its
        # terminal anchor from the immediately preceding canonical batch.
        proof = {
            "session": journal.parent.name, "instance": scope["instance"],
            "turn": turn, "response": response, "policy": 1, "terminal": {},
            "input": {"seq": input_seq, "source": "submit", "request": request,
                      "id": f"event/{input_seq}/input_received", "begin": 0,
                      "end": len(selected.encode()), "text": "synthetic input"},
            "rows": [{"id": response + "/0", "ordinal": 0, "begin": 0, "end": width,
                      "text": "<" * min(16 * 1024, width)}],
        }
        finish = dict(events["turn_completed"], turn_id=turn,
                      final_response_id=response, final_item_id=item)
        return [
            prefix, fragments[:3], fragments[3:],
            [{"type": "response_completed", "data": dict(terminal, turn_id=turn,
                                                          response_id=response, items=[final])}],
            [{"type": "projection", "data": proof}],
            [{"type": "turn_completed", "data": finish}],
        ]

    def append_pager_fixture(self, journal, scope, template, bound, start, count, width, duplicate=None):
        index = journal.with_name("history.idx")
        commands = tempfile.TemporaryFile()
        with commands:
            sequence = bound["seq"]
            for number in range(start, start + count):
                for batch in self.pager_fixture_batches(
                        journal, template, scope, sequence + 1, number, width, duplicate):
                    commands.write(json.dumps(batch, separators=(",", ":")).encode() + b"\n")
                    sequence += len(batch)
            commands.seek(0)
            written = subprocess.run([str(READER), "--append-pager-fixture", str(journal),
                                      str(index)], stdin=commands, capture_output=True, timeout=30)
        self.assertEqual(written.returncode, 0, written.stderr.decode(errors="replace"))
        cuts = [json.loads(line) for line in written.stdout.splitlines()]
        self.assertEqual(len(cuts), 6 * count)
        self.assertEqual(cuts[-1]["seq"], sequence)
        return cuts

    def protected_pager_fixture(self, root, source, first, second, values):
        sid = source.parent.name
        dotdir = root / "pager-fixture"
        directory = dotdir / "sessions" / sid
        directory.mkdir(mode=0o700, parents=True)
        for parent in (dotdir, directory.parent):
            parent.chmod(0o700)
        journal = directory / "journal.bin"
        second_bound = second["watermark"]
        with source.open("rb") as stream:
            journal.write_bytes(stream.read(second_bound["end"]))
        journal.chmod(0o600)
        # Reuse the existing second pair's typed events, with distinct
        # synthetic identifiers and much longer text.
        raw = read_events(source)
        first_seq = second["proofs"][1]["input"]["seq"]
        template = [row for row in raw if first_seq <= row["seq"] <= second_bound["seq"]]
        scope = dict(first, directory=self.file_identity(directory), journal=self.file_identity(journal))

        def io_bytes(peer):
            fields = Path(f"/proc/{peer.pid}/io").read_text().splitlines()
            return int(next(line.split()[1] for line in fields if line.startswith("rchar:")))

        def fetch(peer, request, prior=(0, 0)):
            previous = prior
            progress = []
            # Two 36 MiB windows may cut within an exchange. Leave room for
            # one cut per synthetic pair, staging and final assembly.
            for _ in range(32):
                reply = self.protected_reply(peer, values, request)
                if reply["type"] != "protected_progress":
                    return reply, progress
                self.assertEqual(reply, {"type": "protected_progress", "session": sid,
                    "request": request, "staged": reply["staged"], "checked": reply["checked"],
                    "rows": []})
                counters = (reply["staged"], reply["checked"])
                self.assertGreaterEqual(counters[0], previous[0])
                self.assertGreaterEqual(counters[1], previous[1])
                self.assertNotEqual(counters, previous)
                self.assertLessEqual(counters[1], counters[0])
                self.assertLessEqual(counters[0], request["watermark"]["seq"])
                progress.append(counters)
                previous = counters
            self.fail(f"protected scan did not finish its bounded fixture: {progress}")

        width, count = 1536 * 1024, 12
        cold_cuts = self.append_pager_fixture(journal, scope, template, second_bound, 3, count, width)
        frozen = cold_cuts[-1]
        self.assertGreater(frozen["end"], 32 * 1024 * 1024)
        peer = self.open_protected(root, dotdir, sid, values)
        request = self.pair_request(scope, frozen)
        interrupted = self.protected_reply(peer, values, request)
        self.assertEqual(interrupted["type"], "protected_progress")
        index = journal.with_name("history.idx")
        frozen_index_size = index.stat().st_size
        renamed = index.with_suffix(".original")
        index.rename(renamed)
        try:
            self.assertEqual(self.protected_reply(peer, values, request),
                             {"type": "coverage_hold", "reason": "contradiction", "rows": []})
        finally:
            renamed.rename(index)
        peer = self.open_protected(root, dotdir, sid, values)
        before_io = io_bytes(peer)
        page, progress = fetch(peer, request)
        cold_cost = io_bytes(peer) - before_io
        self.assertEqual(page["type"], "protected_pairs_page", page)
        self.assertEqual(page["request"], request)
        self.assertEqual(page["page_watermark"], frozen)
        self.assertEqual(progress[0][1], 0)
        self.assertLess(progress[0][0], frozen["seq"])
        # Several expanded-record cuts must run after whole-batch staging.
        self.assertGreaterEqual(sum(staged == frozen["seq"] and 0 < checked < staged
                                    for staged, checked in progress), 2)
        end_seq = {second_bound["seq"]} | {cut["seq"] for cut in cold_cuts}
        self.assertTrue(any(checked and checked not in end_seq for _, checked in progress), progress)
        self.assertTrue(page["more"])
        self.assertGreater(page["next_before"], scope["initial"]["seq"])
        self.assertLess(len(page["proofs"]), count)  # Escaped shared-page budget, not wire size.
        self.assertEqual(len(page["rows"]), 2 * len(page["proofs"]))
        self.assertLessEqual(len(json.dumps(page["rows"]).replace("<", "\\u003c").encode()),
                             512 * 1024)
        self.assertEqual(self.protected_reply(peer, values, request), page)
        frame = json.dumps(request, separators=(",", ":")).encode()
        for length in (512, 513):
            child = peer if length == 512 else self.open_protected(root, dotdir, sid, values)
            child.stdin.write(frame.ljust(length - 1) + b"\n")
            child.stdin.flush()
            self.assertEqual(self.protected_reply(child, values),
                             page if length == 512 else {"type": "error", "code": "invalid"})

        # Older stays at the exact certified old boundary while the source grows.
        cold_peer = self.open_protected(root, dotdir, sid, values)
        pending = self.protected_reply(cold_peer, values, request)
        self.assertEqual(pending["type"], "protected_progress")
        self.assertEqual(pending["checked"], 0)
        later_cuts = self.append_pager_fixture(journal, scope, template, frozen, 3 + count, count, width)
        advanced = later_cuts[-1]
        self.assertGreater(advanced["end"] - frozen["end"], 32 * 1024 * 1024)
        older = dict(request, watermark=advanced, before=page["next_before"])
        next_page, progress = fetch(peer, older, prior=(frozen["seq"],) * 2)
        self.assertEqual(next_page["type"], "protected_pairs_page", next_page)
        self.assertEqual(next_page["request"], older)
        self.assertEqual(next_page["page_watermark"], frozen)
        self.assertTrue(next_page["proofs"][-1]["input"]["seq"] < page["next_before"])
        self.assertEqual(progress[0][1], frozen["seq"])
        self.assertLess(progress[0][0], advanced["seq"])
        self.assertGreaterEqual(sum(staged == advanced["seq"] and frozen["seq"] < checked < staged
                                    for staged, checked in progress), 2)
        before_io = io_bytes(peer)
        self.assertEqual(self.protected_reply(peer, values, older), next_page)
        warm_cost = io_bytes(peer) - before_io
        self.assertLess(warm_cost, cold_cost // 3)
        interrupted_cut = (pending["staged"], pending["checked"])
        self.assertEqual(fetch(cold_peer, older, prior=interrupted_cut)[0], next_page)

        # Small pairs hit the independent 50-pair limit.
        small_start = 3 + 2 * count
        small = self.append_pager_fixture(journal, scope, template, advanced, small_start, 51, 128)[-1]
        many, progress = fetch(peer, self.pair_request(scope, small), prior=(advanced["seq"],) * 2)
        self.assertEqual(many["type"], "protected_pairs_page")
        self.assertEqual((len(many["proofs"]), len(many["rows"])), (50, 100))
        self.assertEqual(progress, [])
        self.assertTrue(many["more"])
        self.assertEqual(many["next_before"], many["proofs"][0]["input"]["seq"])

        # Reopening an exact earlier page does not authorize a repeated Submit.
        duplicate = page["proofs"][0]["input"]["request"]
        ending = self.append_pager_fixture(journal, scope, template, small, small_start + 51, 1, 128,
                                          duplicate=duplicate)[-1]
        latest = dict(older, watermark=ending)
        self.assertEqual(fetch(peer, latest, prior=(small["seq"],) * 2)[0],
                         {"type": "coverage_hold", "reason": "contradiction", "rows": []})
        before_files = set(directory.iterdir())
        with index.open("r+b") as stream:
            stream.truncate(frozen_index_size // 2)
        self.assertEqual(self.protected_reply(cold_peer, values, older),
                         {"type": "coverage_hold", "reason": "contradiction", "rows": []})
        self.assertEqual(set(directory.iterdir()), before_files)

    def assert_repeated_direct_records(self, journal, first, second, followups, prompt, values, broken):
        output = subprocess.check_output([str(READER), "--storage-records", str(journal)], timeout=5)
        receipts = []
        cursor = 0
        while cursor < len(output):
            size, seq, _, kind, version, flags = struct.unpack_from("<QQQHHI", output, cursor)
            self.assertGreaterEqual(size, 32)
            self.assertLessEqual(cursor + size, len(output))
            if kind == 0x8002:
                body = output[cursor + 32:cursor + size]
                self.assertTrue(all(value.encode() not in body for value in values),
                                "projection includes a synthetic credential")
                receipts.append((seq, version, flags, json.loads(body)))
            cursor += size
        covered = 2 if broken else 2 + len(followups)
        self.assertEqual([version for _, version, _, _ in receipts], [2] + [3] * (covered - 1))
        events = read_events(journal)
        inputs = [row for row in events if row["type"] == "input_received"]
        turns = [row for row in events if row["type"] == "turn_completed"]
        terminals = [row for row in events if row["type"] == "response_completed"]
        self.assertEqual((len(inputs), len(turns), len(terminals)), (2 + len(followups),) * 3)
        for event, receipt in zip(inputs[2:], followups):
            if receipt is not None:
                self.assertEqual(receipt["seq"], event["seq"])
        self.assertTrue(all(row["data"]["text"] == prompt for row in inputs[1:]),
                        "follow-up fixture did not repeat the exact text")
        requests = [first["initial"]["id"], second["proofs"][1]["input"]["request"]]
        requests.extend(receipt["id"] if receipt is not None else None for receipt in followups)
        for i, (seq, version, flags, row) in enumerate(receipts):
            input_seq = inputs[i]["seq"]
            terminal = terminals[i]
            close = turns[i]
            self.assertEqual((flags, seq, row["terminal"]["seq"]), (1, terminal["seq"] + 1,
                                                                  terminal["seq"]))
            self.assertLess(seq, close["seq"])
            self.assertEqual(row["instance"], first["instance"])
            self.assertEqual(row["turn"], close["data"]["turn_id"])
            self.assertEqual(row["response"], close["data"]["final_response_id"])
            self.assertEqual(row["response"], terminal["data"]["response_id"])
            item, = terminal["data"]["items"]
            self.assertEqual(close["data"]["final_item_id"], item["local_item_id"])
            text = "question" if i == 0 else "follow up"
            witness = {"seq": input_seq, "begin": 0, "end": len(inputs[i]["data"]["text"].encode()),
                       "id": f"event/{input_seq}/input_received",
                       "text": f"{text} <redacted:secret> then <redacted:secret>"}
            if requests[i] is not None:
                witness["request"] = requests[i]
            if version == 3:
                witness["source"] = "submit" if requests[i] is not None else "terminal"
            self.assertEqual(row["input"], witness)
            self.assertEqual(row["rows"][0]["id"], row["response"] + "/0")
            self.assertEqual(row["rows"][0]["text"], "answer <redacted:secret> then <redacted:secret>")
            self.assertEqual(len(row["rows"]), 1)

    def managed_attach(self, configuration, journal):
        terminal = RemoteProcess(configuration.parent,
                                 [str(BINARY), "--dotdir", str(journal.parents[2]),
                                  "--attach", journal.parent.name], wrapped=None,
                                 winsize=(30, 120))
        self.addCleanup(terminal.close)
        return terminal

    def managed_goal_detach(self, configuration, journal, owner, observer, provider,
                            entered, release, replied, resumed, *, replace):
        owner.close()
        terminal = self.managed_attach(configuration, journal)
        terminal.until(b"READY>", 8)
        os.write(terminal.master, b"/goal detachable fixture goal\r")
        replacement = None
        try:
            self.assertTrue(entered.wait(8), "manual goal request did not reach provider")
            start = self.wait_event(journal, "goal_started")
            turn = self.wait_event(journal, "turn_started", start["seq"])
            os.close(terminal.master)
            terminal.master = None
            terminal.process.wait(timeout=8)
            if replace:
                replacement = self.managed_attach(configuration, journal)
                replacement.until(f"Attached session {journal.parent.name}".encode(), 8)
            else:
                # Reservation confirms native release without binding a new controller.
                detached = View(journal.parent)
                try:
                    detached.reserve()
                finally:
                    detached.close()
        finally:
            release.set()
        self.assertTrue(replied.wait(8), "fixture did not send the detached goal failure")
        try:
            observer.until("state", lambda msg: msg["state"]["seq"] > turn["seq"] and
                           (not msg["state"]["active"] or len(provider.requests) > 2))
        except TimeoutError:
            if len(provider.requests) == 2:
                raise
        effects = ["summary" if row["body"].get("tools") == [] else "response"
                   for row in provider.requests]
        self.assertEqual(effects, ["response", "response"],
                         "detached goal issued another HTTP request")
        rows = [row for row in read_events(journal) if row["seq"] > turn["seq"]]
        self.assertEqual([row["data"]["turn_id"] for row in rows
                          if row["type"] == "turn_interrupted"], [turn["data"]["turn_id"]])
        self.assertEqual(sum(row["type"] == "response_started" for row in rows), 1)
        self.assertFalse(any(row["type"] in ("compaction_started", "turn_started") for row in rows))
        if replacement is None:
            replacement = self.managed_attach(configuration, journal)
        replacement.until(b"READY>", 8)
        self.assertEqual(len(provider.requests), 2)
        resumed.set()
        os.write(replacement.master, b"/goal resume\r")
        completed = self.wait_event(journal, "goal_completed", turn["seq"])
        finished = self.wait_event(journal, "turn_completed", completed["seq"])
        observer.until("state", lambda msg: not msg["state"]["active"] and
                       msg["state"]["seq"] >= finished["seq"])
        self.assertEqual(len(provider.requests), 5)
        self.assertEqual(provider.requests[2]["body"], provider.requests[3]["body"])
        self.assertIsNone(provider.failure)

    def managed_goal_page(self, journal, observer, state, rows, receipt, provider, stale=None):
        scope = observer.goal_scope(state)
        self.assertEqual(observer.generation, 0)
        self.assertEqual(state["active_goal_count"], 0)
        self.assertNotIn("goals", state)
        saved = journal.read_bytes()
        counts = len(provider.requests), len(provider.catalog_requests)
        page = observer.goal_page(scope)
        self.assertEqual(page["status"], "ok")
        self.assertIn("goal_read", observer.capabilities["features"])
        self.assertNotIn("goal_replace", observer.capabilities["features"])
        self.assertEqual(page, dict(scope, type="goal_page", status="ok", goals=rows, next=None))
        unavailable = dict(scope, type="goal_field", status="unavailable")
        if rows:
            goal = rows[0]["id"]
            for field in ("objective", "blocker", "wait_for"):
                self.assertTrue(observer.goal_field(scope, goal, field) == unavailable,
                                "managed goal field returned more than unavailability")
            self.assertEqual(observer.goal_field(scope, uuid.uuid4().hex, "objective"), unavailable)
        if stale:
            self.assertEqual(observer.goal_page(stale),
                             dict(scope, type="goal_page", status="conflict"))
            self.assertTrue(observer.goal_field(stale, rows[0]["id"], "objective") == unavailable,
                            "stale managed goal field returned more than unavailability")
        self.assertEqual(observer.receipt(receipt["id"]), receipt)
        fresh = View(journal.parent)
        try:
            current = fresh.until("state")["state"]
            self.assertEqual(fresh.goal_scope(current), scope)
            self.assertEqual(current["active_goal_count"], 0)
            self.assertEqual(current["seq"], state["seq"])
        finally:
            fresh.close()
        self.assertTrue(journal.read_bytes() == saved)
        self.assertEqual((len(provider.requests), len(provider.catalog_requests)), counts)
        return scope

    def managed_goal_controls(self, configuration, journal, owner, observer, provider,
                              receipt, idle):
        events = read_events(journal)
        self.assertEqual(sum(row["type"] == "turn_started" for row in events), 1)
        self.assertFalse(any(row["type"].startswith("goal_") for row in events))
        self.assertEqual(len(provider.requests), 4)
        denied = owner.result(owner.command("/goal portal mutation"))
        self.assertNotEqual(denied["status"], "committed")
        self.assertFalse(any(row["type"].startswith("goal_") for row in read_events(journal)))
        saved = journal.read_bytes()
        request = owner.replace_goal(owner.goal_scope(idle), uuid.uuid4().hex, "fixture edit")
        owner.send(**request)
        refusal = owner.until("error", lambda msg: msg.get("id") == request["id"])
        self.assertEqual(refusal["message"], "goal replacement unavailable")
        self.assertEqual(owner.receipt(request["id"]),
                         {"type": "result", "id": request["id"], "status": "unknown"})
        self.assertEqual(owner.receipt(receipt["id"]), receipt)
        self.assertTrue(journal.read_bytes() == saved)
        self.assertEqual(len(provider.requests), 4)
        owner.close()
        terminal = self.managed_attach(configuration, journal)
        terminal.until(b"READY>", 8)
        os.write(terminal.master, b"/model codex-lb/gpt-daybreak-local/medium\r")
        terminal.until_after(b"You can't change provider settings in this managed session.",
                             b"READY>", 8)
        self.assertFalse(any(row["type"] == "model_selection_changed" for row in read_events(journal)))
        with configuration.open("a") as snapshot:
            snapshot.write("\n# changed after startup\n")
        os.write(terminal.master, b"/configure\r")
        terminal.until_after(b"managed configuration snapshot changed", b"READY>", 8)
        os.write(terminal.master, b"/session attach alternate\r")
        terminal.until_after(b"You can't switch sessions from this managed terminal.",
                             b"READY>", 8)
        self.assertEqual(len(provider.requests), 4)
        os.write(terminal.master, b"/state goal add explicit fixture goal\r")
        blocked = self.wait_event(journal, "goal_blocked")
        finished = self.wait_event(journal, "turn_completed", blocked["seq"])
        terminal.until_after(b"idle: goal blocked", b"READY>", 8)
        self.assertEqual(len(provider.requests), 6)
        state = observer.until("state", lambda msg: not msg["state"]["active"] and
                               msg["state"]["seq"] >= finished["seq"])["state"]
        row = dict(id=blocked["data"]["goal_id"], status="blocked", revision=1,
                   locked=False, turns=1, parent=None, replaced_by=None)
        scope = self.managed_goal_page(journal, observer, state, [row], receipt, provider)
        self.assertIsNone(terminal.process.poll())
        os.write(terminal.master, b"/goal resume\r")
        complete = self.wait_event(journal, "goal_completed")
        self.assertEqual(complete["data"]["goal_id"], row["id"])
        finished = self.wait_event(journal, "turn_completed", complete["seq"])
        state = observer.until("state", lambda msg: not msg["state"]["active"] and
                               msg["state"]["seq"] >= finished["seq"])["state"]
        completed = dict(row, status="completed", turns=2)
        self.managed_goal_page(journal, observer, state, [completed], receipt, provider, stale=scope)
        self.assertIsNone(terminal.process.poll())
        self.assertEqual(len(provider.requests), 8)
        self.assertEqual(provider.catalog_requests, [])
        turns = [row["data"]["input_kind"] for row in read_events(journal)
                 if row["type"] == "turn_started"]
        self.assertEqual(turns, ["direct", "goal", "goal"])

    def managed_new_frontend(self, root, args, digest=None, report=True, packet=False,
                             cwd=None, write_fault=False, binary=BINARY, environment=None,
                             report_fault=None, expected_failure=False, lose_status=None,
                             auxiliary_fd=None, irc_fd=None, seed_fd=None):
        if digest is not None:
            args = [*args[:10], digest, *args[11:]]
        receiver, sender = socket.socketpair(type=socket.SOCK_DGRAM if packet else socket.SOCK_STREAM)
        master, slave = pty.openpty()
        master_file = os.fdopen(master, "rb", buffering=0)
        self.addCleanup(master_file.close)
        try:
            receiver.settimeout(8)
            fcntl.ioctl(slave, termios.TIOCSWINSZ, struct.pack("HHHH", 30, 120, 0, 0))
            control, child_control = socket.socketpair()
            status, child_status = socket.socketpair(type=socket.SOCK_DGRAM)
            report_fd = sender.fileno() if report else -1
            auxiliary = auxiliary_fd if auxiliary_fd is not None else -1
            command = [sys.executable, "-c", MANAGED_FRONTEND_CUSTODIAN,
                       str(child_control.fileno()), str(child_status.fileno()), str(report_fd),
                       str(auxiliary),
                       str(int(write_fault)), str({None: 0, "P": 1, "S": 2}[lose_status]),
                       str(binary), *args]
            inherited = [child_control.fileno(), child_status.fileno()]
            if report:
                inherited.append(sender.fileno())
            if auxiliary_fd is not None:
                inherited.append(auxiliary_fd)
            environment = environment or {}
            if irc_fd is not None:
                inherited.append(irc_fd)
                environment = {**environment, "SNAG_TEST_IRC_FD": str(irc_fd)}
            if seed_fd is not None:
                inherited.append(seed_fd)
                environment = {**environment, "SNAG_TEST_SEED_FD": str(seed_fd)}
            child = subprocess.Popen(command, stdin=slave, stdout=slave, stderr=slave,
                pass_fds=tuple(inherited), cwd=root if cwd is None else cwd,
                env={"HOME": str(root), "LANG": "C.UTF-8", "TERM": "xterm-256color",
                     "NO_PROXY": "127.0.0.1", "no_proxy": "127.0.0.1",
                     "https_proxy": "http://127.0.0.1:1", "ALL_PROXY": "http://127.0.0.1:1",
                     **environment})
            child_control.close()
            child_status.close()
            sender.close()
            if lose_status:
                finished = False
                try:
                    self.assertEqual(exact(receiver, 8), b"SA\x05\x02 \x00\x00\x00")
                    exact(receiver, 32)
                    self.assertEqual(receiver.recv(1), b"")
                    status.close()
                    control.send(lose_status.encode())
                    control.close()
                    self.assertEqual(child.wait(timeout=12), 0)
                    finished = True
                finally:
                    if not finished:
                        status.close()
                        try:
                            control.send(b"x")
                        except OSError:
                            pass
                        control.close()
                        child.wait(timeout=12)
                return None
            try:
                proc = ManagedFrontend(child, control, status)
            except BaseException:
                status.close()
                try:
                    control.send(b"x")
                except OSError:
                    pass
                control.close()
                child.wait(timeout=12)
                raise
            self.addCleanup(self.close_new_frontend, proc)
            if report_fault == "partial":
                self.assertEqual(receiver.recv(1), b"S")
                receiver.close()
                proc.close()
                return None
            if expected_failure:
                try:
                    self.assertNotEqual(proc.wait(timeout=8), 0)
                    self.assertEqual(receiver.recv(1), b"")
                finally:
                    proc.close()
                return None
            if digest is not None or not report or packet or cwd is not None:
                self.assertNotEqual(proc.wait(timeout=8), 0)
                if packet:
                    self.assertFalse(select.select([receiver], [], [], 0)[0])
                else:
                    self.assertEqual(receiver.recv(1), b"")
                proc.close()
                return None
            self.assertEqual(exact(receiver, 8), b"SA\x05\x02 \x00\x00\x00")
            sid = exact(receiver, 32).decode()
            self.assertRegex(sid, "^[a-f0-9]{32}$")
            self.assertEqual(receiver.recv(1), b"")
            self.assertIsNone(proc.poll())
            return sid, proc, master_file
        finally:
            os.close(slave)
            receiver.close()
            sender.close()

    def managed_new_observer(self, session, front, *, goal_fixture=False):
        view = View(session)
        self.addCleanup(view.close)
        pid, uid, _ = struct.unpack("3i", view.peer.getsockopt(socket.SOL_SOCKET,
                                                              socket.SO_PEERCRED, 12))
        self.assertEqual(uid, os.geteuid())
        stat = Path(f"/proc/{pid}/stat").read_text().rsplit(")", 1)[1].split()
        self.assertEqual(int(stat[1]), front.pid)
        pidfd = os.pidfd_open(pid)
        view.fixture_pidfd = pidfd
        self.addCleanup(os.close, pidfd)
        self.addCleanup(self.terminate_fixture_owner, pidfd)
        if goal_fixture:
            self.addCleanup(self.quit_goal_fixture_owner, session, view.capabilities["instance"],
                            pidfd)
        return view

    def quit_goal_fixture_owner(self, session, instance, pidfd):
        self.assertFalse(select.select([pidfd], [], [], 0)[0], "goal fixture owner exited early")
        peer = View(session)
        try:
            self.assertEqual(peer.capabilities["instance"], instance)
            peer.bind()
            self.stop_managed(peer)
        finally:
            peer.close()
        self.assertTrue(select.select([pidfd], [], [], 5)[0], "goal fixture owner did not exit")

    @staticmethod
    def close_new_frontend(proc):
        proc.close()

    @staticmethod
    def terminate_fixture_owner(pidfd):
        try:
            signal.pidfd_send_signal(pidfd, signal.SIGTERM)
        except ProcessLookupError:
            return
        assert select.select([pidfd], [], [], 5)[0], "managed fixture owner did not exit"

    def wait_terminal(self, master, marker):
        output = bytearray()
        deadline = time.monotonic() + 8
        while marker not in output and time.monotonic() < deadline:
            if select.select([master], [], [], 0.1)[0]:
                output.extend(os.read(master, 16384))
        self.assertTrue(marker in output, "managed fixture terminal did not settle")
        return bytes(output)

    def test_completed_projection_after_access_token_rotation(self):
        directory = tempfile.TemporaryDirectory(prefix="snag-protected-")
        self.addCleanup(directory.cleanup)
        self.protection_scenario(Path(directory.name))

    def protection_scenario(self, root):
        older = "fixture-alpha-history-value"
        newer = "fixture-bravo-history-value"
        values = [older, newer]
        text = f"answer {older} then {newer}"
        reached = threading.Event()
        release = threading.Event()
        calls = []

        def response(parts):
            item = {"id": "message", "type": "message", "status": "in_progress",
                    "role": "assistant", "phase": "final_answer", "content": []}
            position = {"item_id": "message", "output_index": 0, "content_index": 0}
            opening = event("response.created",
                response={"id": "fixture-response", "status": "in_progress", "output": []})
            opening += event("response.output_item.added", output_index=0, item=item)
            opening += event("response.content_part.added", **position,
                             part={"type": "output_text", "text": "", "annotations": []})
            opening += event("response.output_text.delta", **position, delta=parts[0])
            rest = b"".join(event("response.output_text.delta", **position, delta=part)
                            for part in parts[1:])
            full = "".join(parts)
            rest += event("response.output_text.done", **position, text=full)
            rest += event("response.output_item.done", output_index=0,
                item=dict(item, status="completed",
                          content=[{"type": "output_text", "text": full, "annotations": []}]))
            rest += event("response.completed",
                response={"id": "fixture-response", "status": "completed", "output": []})
            return opening, rest

        class Provider(BaseHTTPRequestHandler):
            def log_message(self, *_):
                pass

            def reply(self, body, status=200):
                self.send_response(status)
                self.send_header("Content-Type", "application/json")
                self.send_header("Content-Length", str(len(body)))
                self.end_headers()
                self.wfile.write(body)

            def do_POST(self):
                self.rfile.read(int(self.headers["Content-Length"]))
                auth = self.headers.get("Authorization")
                if self.path == "/oauth/token":
                    calls.append("refresh")
                    return self.reply(json.dumps(dict(access_token=newer,
                        refresh_token="fixture-rotated-refresh", expires_in=3600)).encode())
                if self.path == "/responses" and auth == "Bearer " + older:
                    calls.append("initial")
                    return self.reply(b'{"error":{"code":"invalid_token"}}', 401)
                if self.path == "/responses" and auth == "Bearer " + newer:
                    calls.append("refreshed")
                    opening, rest = response(
                        [f"answer {older[:8]}", f"{older[8:]} then {newer[:8]}", newer[8:]])
                elif self.path == "/v1/responses" and auth == "Bearer fixture-predecessor":
                    calls.append("predecessor")
                    opening, rest = response(["later synthetic response"])
                else:
                    calls.append("unexpected")
                    return self.reply(b'{"error":{"code":"unexpected"}}', 404)
                self.send_response(200)
                self.send_header("Content-Type", "text/event-stream")
                self.send_header("Content-Length", str(len(opening) + len(rest)))
                self.end_headers()
                self.wfile.write(opening)
                reached.set()
                if release.wait(10):
                    self.wfile.write(rest)

        server = ThreadingHTTPServer(("127.0.0.1", 0), Provider)
        thread = threading.Thread(target=server.serve_forever)
        thread.start()
        self.addCleanup(server.server_close)
        self.addCleanup(thread.join, 5)
        self.addCleanup(server.shutdown)
        self.addCleanup(release.set)
        base = f"http://127.0.0.1:{server.server_port}"
        dotdir = root / "state"
        dotdir.mkdir(mode=0o700)
        authdir = root / "auth"
        authdir.mkdir(mode=0o700)
        base_url = "https://chatgpt.com/backend-api/codex"
        auth_file = authdir / "codex.chatgpt.json"
        auth_file.write_text(json.dumps(dict(kind="chatgpt", base_url=base_url,
            access_token=older, refresh_token="fixture-initial-refresh", account_id="fixture",
            expires_at_ms=int(time.time() * 1000) + 3600000)))
        auth_file.chmod(0o600)
        ini = dotdir / "config.ini"
        config = """[agent]
provider = codex
model = fixture-model
reasoning_effort = medium
auto_update = false
read_agents_md = false
[provider codex]
exact_token_count = false
native_compaction = false
auto_compact_input_tokens = 0
"""
        ui = """[ui]
color = never
prompt = {provider}/{model}/{effort}{chat: CHAT>}{rollout-idle: READY>}{rollout-active: BUSY>}
"""
        ini.write_text(config + f"auth = chatgpt\nbase_url = {base_url}\n" + ui)
        args = ["--dotdir", str(dotdir), "--no-listen", "--no-client"]
        offline = {"SNAJPAGENT_TEST_OPENAI_BASE": base, "SNAJPAGENT_TEST_AUTH_BASE": base,
                   "NO_PROXY": "127.0.0.1", "no_proxy": "127.0.0.1", "ALL_PROXY": "http://127.0.0.1:1",
                   "https_proxy": "http://127.0.0.1:1", "HTTPS_PROXY": "http://127.0.0.1:1"}
        owner = self.start_managed(TRANSPORT, root, dotdir, authdir, offline)
        sid = owner.capabilities["session"]
        journal = dotdir / "sessions" / sid / "journal.bin"
        instance = owner.capabilities["instance"]
        prompt = f"question {older} then {newer}"
        request_id = owner.submit(prompt)
        submitted = owner.result(request_id)
        self.assertEqual(submitted["status"], "committed")
        self.assertTrue(reached.wait(5), "the transport did not reach the refreshed request")
        partial = self.wait_event(journal, "response_output")
        partial_bound = read_boundary(journal)
        release.set()
        terminal = self.wait_event(journal, "response_completed")
        self.wait_event(journal, "turn_completed")
        self.stop_managed(owner)
        self.assertEqual(calls, ["initial", "refresh", "refreshed"])
        auth_file.unlink()
        self.assertTrue(any(row.get("text") == text for row in terminal["data"]["items"]),
                        "strict replay lost the original terminal bytes")

        committed = read_boundary(journal)
        prefix = journal.read_bytes()
        peer = self.open_protected(root, dotdir, sid, values)
        seq = terminal["seq"]

        def lookup(bound, first=seq, last=seq, producer=instance):
            return self.protected_reply(peer, values,
                {"watermark": bound, "first": first, "last": last, "instance": producer})

        hold = {"type": "coverage_hold", "reason": "unsupported", "rows": []}
        self.assertEqual(lookup(partial_bound, partial["seq"], partial["seq"]), hold)
        applied = lookup(committed)
        self.assertEqual(applied["type"], "protected_page", applied)
        self.assertEqual(applied["watermark"], committed)
        anchor = applied["proof"]["terminal"]
        self.assertEqual(anchor["seq"], seq)
        receipt = applied["proof"]["receipt"]
        self.assertEqual(receipt["seq"], seq + 1)
        records = subprocess.check_output([str(READER), "--storage-records", str(journal)],
                                          timeout=5)
        offset = 0
        proof_bytes = b""
        while offset < len(records):
            size, sequence, _, kind, version, flags = struct.unpack_from("<QQQHHI", records,
                                                                        offset)
            self.assertGreaterEqual(size, 32)
            if sequence == receipt["seq"]:
                self.assertEqual((kind, version, flags), (0x8002, 2, 1))
                proof_bytes = records[offset + 32:offset + size]
                break
            offset += size
        self.assertTrue(proof_bytes)
        for value in values:
            literal = value.encode()
            self.assertTrue(literal not in proof_bytes)
            self.assertTrue(hashlib.sha256(literal).hexdigest().encode() not in proof_bytes)
        self.assertEqual(lookup(anchor), hold)
        self.assertEqual(lookup(committed), applied)
        self.assertEqual(applied["rows"],
            [{"id": terminal["data"]["response_id"] + "/0", "role": "assistant",
              "text": "answer <redacted:secret> then <redacted:secret>"}])
        received = self.wait_event(journal, "input_received")
        first = received["seq"]
        self.assertEqual(submitted["seq"], first)
        self.assertTrue(received["data"]["text"] == prompt, "raw replay changed the input")
        self.assertEqual(lookup(committed, first), hold)
        forged = dict(committed, sha256="a" * 64)
        contradiction = dict(hold, reason="contradiction")

        scope = {"watermark": committed, "first": 1, "last": committed["seq"],
                 "instance": instance, "initial": {"seq": first, "id": request_id},
                 "directory": self.file_identity(journal.parent), "journal": self.file_identity(journal)}

        def initial_page(bound=committed, child=peer, **overrides):
            request = dict(scope, watermark=bound, last=bound["seq"])
            request.update(overrides)
            return self.protected_reply(child, values, request)

        composite = dict(scope, type="protected_initial_page", session=sid,
            proof=dict(applied["proof"], turn=terminal["data"]["turn_id"],
                       response=terminal["data"]["response_id"]),
            rows=[{"id": f"event/{first}/input_received", "role": "user",
                   "text": "question <redacted:secret> then <redacted:secret>"}] +
                 applied["rows"])
        del composite["instance"]  # The response binds it inside proof.
        self.assertEqual(initial_page(), composite)
        self.assertEqual(initial_page(), composite)
        self.assertEqual(initial_page(child=self.open_protected(root, dotdir, sid, values)),
                         composite)
        for incomplete in (partial_bound, anchor, receipt):
            self.assertEqual(initial_page(incomplete), hold)
        self.assertEqual(initial_page(initial={"seq": first + 1, "id": request_id}),
                         contradiction)
        self.assertEqual(initial_page(initial={"seq": first, "id": "0" * 32}), contradiction)
        self.assertEqual(initial_page(instance="0" * 32), contradiction)
        self.assertEqual(initial_page(forged), contradiction)
        oversized = dict(committed, end=4 * 1024 * 1024 + 1)
        self.assertEqual(initial_page(oversized), dict(hold, reason="limit"))
        self.assertEqual(initial_page(directory=scope["journal"]), contradiction)
        self.assertEqual(initial_page(journal=scope["directory"]), contradiction)
        for invalid in ("01", "+1", "18446744073709551616"):
            self.assertEqual(initial_page(journal=dict(scope["journal"], ino=invalid)),
                             {"type": "error", "code": "invalid"})

        # An identical verified prefix in a different inode has different custody.
        original = journal.with_suffix(".original")
        journal.rename(original)
        try:
            shutil.copyfile(original, journal)
            journal.chmod(0o600)
            self.assertEqual(initial_page(), contradiction)
        finally:
            original.replace(journal)
        self.assertEqual(initial_page(), composite)

        # The same journal under a different directory also loses custody.
        original_dir = journal.parent.with_suffix(".original")
        journal.parent.rename(original_dir)
        try:
            journal.parent.mkdir(mode=0o700)
            original_dir.joinpath(journal.name).rename(journal)
            self.assertEqual(initial_page(), contradiction)
        finally:
            journal.rename(original_dir / journal.name)
            journal.parent.rmdir()
            original_dir.replace(journal.parent)
        self.assertEqual(initial_page(), composite)
        self.assertEqual(lookup(forged), contradiction)
        self.assertEqual(lookup(committed, producer="0" * 32), contradiction)
        self.assertEqual(self.protected_reply(peer, values, {"redactions": values}),
                         {"type": "error", "code": "invalid"})
        self.assertTrue(journal.read_bytes() == prefix, "passive helper changed the journal")

        classic = subprocess.Popen([str(BINARY), "--internal-history-v1", str(dotdir), sid,
                                    "live"], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                   stderr=subprocess.PIPE, env={"HOME": str(root)}, cwd=root)
        self.addCleanup(self.close_pipe, classic, values)
        ready = self.protected_reply(classic, values, {"redactions": values})
        self.assertEqual(ready["type"], "ready")
        page = self.protected_reply(classic, values, {"watermark": committed, "before": 0})
        self.assertEqual([row for row in page["rows"] if row["role"] == "assistant"],
                         applied["rows"])
        self.assertEqual(calls, ["initial", "refresh", "refreshed"])

        key = root / "fixture-predecessor-key"
        key.write_text("fixture-predecessor\n")
        key.chmod(0o600)
        local_config = config + f"auth = api_key\nbase_url = {base}/v1\napi_key = {key}\n"
        predecessor = os.getenv("SNAG_TEST_HISTORY_PREDECESSOR", str(BINARY))
        ini.write_text(local_config + ui)
        resumed = RemoteProcess(root, [predecessor, *args, "--resume", sid],
                                wrapped=None, extra_env=offline)
        self.addCleanup(resumed.close)
        resumed.until(b"READY>", 10)
        os.write(resumed.master, b"subsequent input\r")
        later = self.wait_event(journal, "response_completed", seq)
        self.wait_event(journal, "turn_completed", later["seq"])
        os.write(resumed.master, b"/exit\r")
        resumed.wait(0)
        self.assertTrue(journal.read_bytes().startswith(prefix))
        self.assertEqual(calls[-1], "predecessor")
        advanced = read_boundary(journal)
        self.assertEqual(lookup(advanced, later["seq"], later["seq"]), hold)
        self.assertEqual(lookup(advanced)["rows"], applied["rows"])
        self.assertEqual(initial_page(advanced), hold)
        self.assertEqual(initial_page(), composite)

        if os.getenv("SNAG_TEST_HISTORY_PREDECESSOR"):
            legacy = self.start_managed(Path(predecessor), root, dotdir, authdir, offline)
            legacy_id = legacy.capabilities["session"]
            legacy_journal = dotdir / "sessions" / legacy_id / "journal.bin"
            legacy_request = legacy.submit("first input from the older writer")
            legacy_input = legacy.result(legacy_request)
            self.assertEqual(legacy_input["status"], "committed")
            legacy_terminal = self.wait_event(legacy_journal, "response_completed")
            self.wait_event(legacy_journal, "turn_completed", legacy_terminal["seq"])
            self.stop_managed(legacy)
            legacy_bound = read_boundary(legacy_journal)
            legacy_scope = {"watermark": legacy_bound, "first": 1, "last": legacy_bound["seq"],
                            "instance": legacy.capabilities["instance"],
                            "initial": {"seq": legacy_input["seq"], "id": legacy_request},
                            "directory": self.file_identity(legacy_journal.parent),
                            "journal": self.file_identity(legacy_journal)}
            legacy_peer = self.open_protected(root, dotdir, legacy_id, values)
            self.assertEqual(self.protected_reply(legacy_peer, values, legacy_scope), hold)
            narrow = {key: legacy_scope[key] for key in ("watermark", "instance")}
            narrow.update(first=legacy_terminal["seq"], last=legacy_terminal["seq"])
            legacy_assistant = self.protected_reply(legacy_peer, values, narrow)
            self.assertEqual(legacy_assistant["type"], "protected_page")
            self.assertEqual(legacy_assistant["rows"][0]["role"], "assistant")

        # A first response can finish normally while a configured source is unresolved.
        missing = root / "unavailable-key"
        ini.write_text(local_config + f"[provider unused]\nbase_url = {base}/v1\n"
                       f"api_key = {missing}\n" + ui)
        fresh = self.start_managed(BINARY, root, dotdir, authdir, offline)
        other = dotdir / "sessions" / fresh.capabilities["session"] / "journal.bin"
        text = "complete while one source is unavailable"
        self.assertEqual(fresh.result(fresh.submit(text))["status"], "committed")
        uncertainty = self.wait_event(other, "response_completed")
        self.wait_event(other, "turn_completed", uncertainty["seq"])
        self.stop_managed(fresh)
        denied = self.open_protected(root, dotdir, other.parent.name, values)
        self.assertEqual(self.protected_reply(denied, values,
            {"watermark": read_boundary(other), "instance": fresh.capabilities["instance"],
             "first": uncertainty["seq"], "last": uncertainty["seq"]}), hold)

    def start_managed(self, binary, root, dotdir, authdir, offline, name=""):
        receiver, sender = socket.socketpair()
        master, slave = pty.openpty()
        frontend = None
        try:
            receiver.settimeout(8)
            fcntl.ioctl(slave, termios.TIOCSWINSZ, struct.pack("HHHH", 30, 120, 0, 0))
            control, child_control = socket.socketpair()
            status, child_status = socket.socketpair(type=socket.SOCK_DGRAM)
            args = [str(binary), "--internal-session-owner", str(dotdir), "--new", name,
                    "--auth-dir", str(authdir)]
            command = [sys.executable, "-c", MANAGED_FRONTEND_CUSTODIAN,
                       str(child_control.fileno()), str(child_status.fileno()),
                       str(sender.fileno()), str(master), "0", "0", *args]
            launcher = subprocess.Popen(command, stdin=slave, stdout=slave, stderr=slave,
                pass_fds=(child_control.fileno(), child_status.fileno(), sender.fileno(), master),
                cwd=root,
                env={**os.environ, **offline, "HOME": str(root), "TERM": "xterm-256color"})
            child_control.close()
            child_status.close()
            sender.close()
            try:
                frontend = ManagedFrontend(launcher, control, status)
            except BaseException:
                status.close()
                try:
                    control.send(b"x")
                except OSError:
                    pass
                control.close()
                launcher.wait(timeout=12)
                raise
            self.addCleanup(self.close_new_frontend, frontend)
            header = exact(receiver, 8)
            self.assertEqual(header[:4], b"SA\x05\x02")
            self.assertEqual(struct.unpack("<I", header[4:])[0], 32)
            sid = exact(receiver, 32).decode()
            self.assertEqual(frontend.wait(timeout=5), 0)
        finally:
            receiver.close()
            sender.close()
            os.close(slave)
            os.close(master)
        owner = View(dotdir / "sessions" / sid)
        owner.fixture_frontend = frontend
        self.addCleanup(owner.close)
        owner.bind()
        return owner

    def stop_managed(self, peer):
        peer.send(type="quit", generation=peer.generation)
        self.assertEqual(peer.until("exit")["status"], 0)

    def wait_event(self, journal, kind, after=0):
        deadline = time.monotonic() + 8
        while time.monotonic() < deadline:
            for row in read_events(journal):
                if row["seq"] > after and row["type"] == kind:
                    return row
            time.sleep(.02)
        self.fail(f"missing synthetic journal event {kind}")

    @staticmethod
    def file_identity(path):
        info = path.stat()
        return {"dev": str(info.st_dev), "ino": str(info.st_ino)}

    @staticmethod
    def pair_request(first, bound):
        return {key: first[key] for key in ("instance", "initial", "directory", "journal")} | {
            "watermark": bound, "through": bound["seq"], "before": 0,
        }

    def open_protected(self, root, dotdir, sid, values, binary=BINARY):
        child = subprocess.Popen([str(binary), "--internal-history-v1", str(dotdir), sid,
                                  "protected"], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                 stderr=subprocess.PIPE, env={"HOME": str(root)}, cwd=root)
        self.addCleanup(self.close_pipe, child, values)
        self.assertEqual(self.protected_reply(child, values),
                         {"type": "protected_ready", "session": sid})
        return child

    def protected_reply(self, child, values, request=None):
        if request is not None:
            frame = json.dumps(request, separators=(",", ":")).encode() + b"\n"
            self.assertLessEqual(len(frame), 640 if "sealed" in request else 512)
            child.stdin.write(frame)
            child.stdin.flush()
        line = child.stdout.readline(512 * 1024 + 1)
        self.assertTrue(line.endswith(b"\n"))
        self.assertLessEqual(len(line), 512 * 1024)
        self.assertTrue(all(value.encode() not in line for value in values),
                        "history helper frame includes a synthetic credential")
        return json.loads(line)

    def close_pipe(self, child, values):
        try:
            child.stdin.close()
            child.wait(timeout=5)
        finally:
            if child.poll() is None:
                child.kill()
                child.wait(timeout=5)
            diagnostic = child.stderr.read()
            self.assertTrue(all(value.encode() not in diagnostic for value in values),
                            "history helper diagnostic includes a synthetic credential")
            child.stderr.close()
            child.stdout.close()


if __name__ == "__main__":
    unittest.main(argv=[sys.argv[0]])
