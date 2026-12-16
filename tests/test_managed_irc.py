#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Exercise the inherited control on a detached native owner."""
import array
import fcntl
import hashlib
import json
import os
import pty
import select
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
from pathlib import Path

from store_history import read_boundary, read_events
import test_history_helper as history
from test_session_view import BINARY, View, exact
from tmux_terminal import FakeResponses


RECORD = struct.Struct("<BBB32s32sQ256sQQQQ")
CREDS = struct.Struct("3i")
ENDPOINT = b"fixture/0123456789abcdef0123456789abcdef".ljust(256, b"\0")
REGISTER, OFFER, RELEASE, ACCEPTED, RELEASED, ACTIVATE, ACTIVATED = range(1, 8)


def sha256(text):
    return hashlib.sha256(text.encode()).hexdigest()


@unittest.skipUnless(sys.platform == "linux", "managed IRC requires Linux VM")
class ManagedIRCTests(unittest.TestCase):
    wait_terminal = history.ProtectedHistoryTests.wait_terminal
    wait_event = history.ProtectedHistoryTests.wait_event
    stop_managed = history.ProtectedHistoryTests.stop_managed
    managed_new_observer = history.ProtectedHistoryTests.managed_new_observer
    managed_new_frontend = history.ProtectedHistoryTests.managed_new_frontend
    close_new_frontend = staticmethod(history.ProtectedHistoryTests.close_new_frontend)
    terminate_fixture_owner = staticmethod(history.ProtectedHistoryTests.terminate_fixture_owner)

    def pair(self, kind=socket.SOCK_STREAM):
        pair = socket.socketpair(type=kind)
        for sock in pair:
            sock.settimeout(8)
            self.addCleanup(sock.close)
        return pair

    def launch(self, name, opt_in=True, invalid_fd=False, host_packet=None, host_digest=None,
               respond_with=None, mixed=False, login_first=False, tagged_login=False,
               steering_all=False):
        temporary = tempfile.TemporaryDirectory(prefix="sjirc-")
        self.addCleanup(temporary.cleanup)
        root = Path(temporary.name).resolve()
        state = root / "state"
        auth = root / "auth"
        for directory in (state, auth):
            directory.mkdir(mode=0o700)
        request = uuid.uuid4().hex
        prompt = f"synthetic {name} assignment"
        provider = FakeResponses()
        self.addCleanup(provider.close)
        busy, release = threading.Event(), threading.Event()
        self.addCleanup(release.set)

        def respond(handler, wire, sequence):
            if provider.latest_user(wire) == "synthetic busy release":
                busy.set()
                assert release.wait(8), "fixture did not release its response"
            body = (respond_with(provider, wire, sequence) if respond_with else
                    provider.response_body(sequence, "synthetic completion")).encode()
            provider.reply(handler, body, close_header=True)

        provider.runtime_handler = respond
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
[irc]
room_name = lab
model_nick = {name}_agent
operator_nick = {name}_operator
[ui]
color = never
prompt = {{provider}}/{{model}}/{{effort}}{{chat: CHAT>}}{{rollout-idle: READY>}}{{rollout-active: BUSY>}}
"""
        if steering_all:
            config += "\n[model-limit codex-lb/host-model]\nsteering = all\n"
        login = """[provider codex]
auth = chatgpt
base_url = https://chatgpt.com/backend-api/codex
exact_token_count = false
"""
        if login_first:
            config = config.replace("[provider codex-lb]", login + "[provider codex-lb]")
        if mixed:
            config += login
            credential = auth / "codex.chatgpt.json"
            credential.write_text(json.dumps({
                "kind": "chatgpt", "base_url": "https://chatgpt.com/backend-api/codex",
                "access_token": "fixture-subscription-access",
                "refresh_token": "fixture-subscription-refresh", "account_id": "fixture-account",
                "expires_at_ms": int(time.time() * 1000) + 3600000}))
            credential.chmod(0o600)
            if tagged_login:
                os.setxattr(credential, "user.snajpagent.auth-revision", uuid.uuid4().hex.encode())
                gateway_key = root / "gateway.key"
                gateway_key.write_text(provider.credential + "\n")
                gateway_key.chmod(0o600)
                config = config.replace(f'api_key = "{provider.credential}"',
                                        f"api_key = {gateway_key}")
        frozen = root / "frozen.ini"
        frozen.write_text(config)
        frozen.chmod(0o600)
        ready, child_ready = self.pair()
        kind = socket.SOCK_STREAM if invalid_fd and host_packet is None else socket.SOCK_SEQPACKET
        irc, child_irc = self.pair(kind)
        for sock in (irc, child_irc):
            sock.setsockopt(socket.SOL_SOCKET, socket.SO_PASSCRED, 1)
        if host_packet is not None:
            self.assertFalse(opt_in)
            self.assertEqual(irc.send(host_packet), len(host_packet))
        control, child_control = self.pair()
        status, child_status = self.pair(socket.SOCK_DGRAM)
        master, slave = pty.openpty()
        with os.fdopen(master, "rb", buffering=0) as terminal, os.fdopen(slave, "rb") as tty:
            fcntl.ioctl(slave, termios.TIOCSWINSZ, struct.pack("HHHH", 30, 120, 0, 0))
            setup = "import os,sys; os.dup2(4,5); os.close(4); os.execv(sys.argv[1],sys.argv[1:])"
            program = [sys.executable, "-c", setup, str(BINARY)] if host_packet is None else [
                str(BINARY)]
            command = [sys.executable, "-c", history.MANAGED_FRONTEND_CUSTODIAN,
                       str(child_control.fileno()), str(child_status.fileno()),
                       str(child_ready.fileno()), str(child_irc.fileno()), "0", "0",
                       *program, "--internal-managed-new-v1",
                       "--dotdir", str(state), "--config", str(frozen), "--auth-dir", str(auth),
                       "--name", name, "--config-sha256", sha256(config),
                       "--initial-sha256", sha256(request + sha256(prompt))]
            if mixed:
                command.append("--allow-primary-selection")
            if opt_in:
                command.append("--irc-control-v1")
            if host_packet is not None:
                command.extend(("--host-tool-v1", host_digest or
                                hashlib.sha256(host_packet).hexdigest()))
            inherited = (child_control, child_status, child_ready, child_irc)
            process = subprocess.Popen(command, stdin=tty, stdout=tty, stderr=tty, cwd=root,
                pass_fds=tuple(sock.fileno() for sock in inherited),
                env={"HOME": str(root), "LANG": "C.UTF-8", "TERM": "xterm-256color",
                     "NO_PROXY": "127.0.0.1", "no_proxy": "127.0.0.1",
                     "https_proxy": "http://127.0.0.1:1", "ALL_PROXY": "http://127.0.0.1:1"})
            for sock in inherited:
                sock.close()
            try:
                front = history.ManagedFrontend(process, control, status)
            except BaseException:
                control.close()
                process.wait(timeout=12)
                raise
            self.addCleanup(front.close)
            if invalid_fd:
                self.assertEqual(front.wait(8), 2)
                self.assertEqual(ready.recv(1), b"")
                self.assertFalse((state / "sessions").exists())
                return None
            self.assertEqual(exact(ready, 8), b"SA\x05\x02 \x00\x00\x00")
            session = exact(ready, 32)
            self.assertEqual(ready.recv(1), b"")
            journal = state / "sessions" / session.decode() / "journal.bin"
            observer = self.managed_new_observer(journal.parent, front)
            observer.until("state")
            self.wait_terminal(master, b"READY>")
            os.write(master, b"unauthorized terminal input\r")
            self.wait_terminal(master, b"READY>")
        front.wait(8)
        view = View(journal.parent)
        self.addCleanup(view.close)
        view.fixture_frontend = front
        view.fixture_pidfd = observer.fixture_pidfd
        view.fixture_provider = provider
        self.assertEqual(view.capabilities["instance"], observer.capabilities["instance"])
        view.bind()
        instance = view.capabilities["instance"].encode()
        pid, uid, gid = CREDS.unpack(view.peer.getsockopt(socket.SOL_SOCKET, socket.SO_PEERCRED, 12))
        self.assertNotEqual(pid, front.pid)
        if opt_in:
            record = self.reply(irc, (pid, uid, gid))
            self.assertEqual(record, (1, REGISTER, 0, session, instance, 0, bytes(256), 0, 0, 0, 0))
        self.assertEqual(provider.requests, [])
        return view, journal, irc, (pid, uid, gid), (session, instance), request, prompt, busy, release

    def reply(self, sock, creds):
        packet, ancillary, flags, _ = sock.recvmsg(RECORD.size, socket.CMSG_SPACE(CREDS.size),
                                                  socket.MSG_CMSG_CLOEXEC)
        self.assertFalse(flags & (socket.MSG_TRUNC | socket.MSG_CTRUNC))
        self.assertEqual(ancillary, [(socket.SOL_SOCKET, socket.SCM_CREDENTIALS, CREDS.pack(*creds))])
        return RECORD.unpack(packet)

    def send(self, sock, ids, operation, side, transfer, streams=()):
        record = (1, operation, side, *ids, transfer, ENDPOINT, 0, 0, 0, 0)
        rights = [(socket.SOL_SOCKET, socket.SCM_RIGHTS,
                   array.array("i", [item.fileno() for item in streams]))] if streams else []
        self.assertEqual(sock.sendmsg([RECORD.pack(*record)], rights), RECORD.size)
        return record

    def offer(self, sock, ids, creds, side, transfer, streams):
        record = self.send(sock, ids, OFFER, side, transfer, streams)
        topology = []
        for stream in streams:
            info = os.fstat(stream.fileno())
            topology.extend((info.st_dev, info.st_ino))
        self.assertEqual(self.reply(sock, creds), (1, ACCEPTED, *record[2:7], *topology))

    def command(self, sock, ids, creds, operation, side, transfer, result):
        record = self.send(sock, ids, operation, side, transfer)
        self.assertEqual(self.reply(sock, creds), (1, result, *record[2:]))

    def completed(self, view, after=0):
        return view.until("state", lambda msg: not msg["state"]["active"] and
                          msg["state"]["seq"] > after)["state"]["seq"]

    def room_state(self, view, after=0):
        state = view.until("state", lambda msg: msg["state"]["seq"] > after and
                          any(row["joined"] and row["route"]["identity"] == "operator"
                              for row in msg["state"]["channels"]))["state"]
        row = max((row for row in state["channels"] if row["joined"] and
                   row["route"]["identity"] == "operator"), key=lambda row: row["seq"])
        return state, row["route"]

    @staticmethod
    def chat_scope(view, state, route, before=0):
        return {"session": view.capabilities["session"], "instance": view.capabilities["instance"],
                "watermark": {key: state[key] for key in ("seq", "end", "sha256")},
                "route": route, "before": before}

    def read_chat(self, view, state, route, before=0):
        self.assertIn("irc_read", view.capabilities["features"])
        scope = self.chat_scope(view, state, route, before)
        view.send(type="irc_read", **scope)
        reply = view.until("irc_read")
        self.assertEqual(reply["status"], "ok")
        self.assertEqual({key: reply[key] for key in scope if key != "before"},
                         {key: value for key, value in scope.items() if key != "before"})
        self.assertEqual([row["seq"] for row in reply["rows"]],
                         sorted({row["seq"] for row in reply["rows"]}))
        for row in reply["rows"]:
            self.assertEqual(set(row), {"seq", "kind", "stream", "sequence", "nick", "text",
                                        "direction", "send_id", "state", "gap"})
            self.assertIs(type(row["seq"]), int)
            self.assertIs(type(row["sequence"]), int)
            self.assertIs(type(row["gap"]), bool)
        self.assertIs(type(reply["more"]), bool)
        self.assertIs(type(reply["next_before"]), int)
        self.assertEqual(reply["more"], reply["next_before"] > 0)
        return scope, reply

    def test_default_and_invalid_descriptor(self):
        self.launch("invalid", invalid_fd=True)
        view, journal, irc, _, ids, request, prompt, _, _ = self.launch("default", opt_in=False)
        self.assertNotIn("irc_read", view.capabilities["features"])
        agent, operator = self.pair(), self.pair()
        before = journal.read_bytes()
        self.send(irc, ids, OFFER, 1, 1, (agent[0], operator[0]))
        self.assertFalse(select.select([irc, agent[1], operator[1]], [], [], 0)[0])
        self.assertEqual(journal.read_bytes(), before)
        result = view.result(view.submit(prompt, request=request))
        self.assertEqual(result["status"], "committed")
        self.completed(view, result["seq"])
        self.stop_managed(view)

    def test_early_offer_is_retired_without_activity(self):
        view, journal, irc, _, ids, request, prompt, _, _ = self.launch("early")
        agent, operator = self.pair(), self.pair()
        before = journal.read_bytes()
        self.send(irc, ids, OFFER, 1, 1, (agent[0], operator[0]))
        agent[0].close()
        operator[0].close()
        for sock in (irc, agent[1], operator[1]):
            self.assertEqual(sock.recv(1), b"")
        self.assertEqual(journal.read_bytes(), before)
        result = view.result(view.submit(prompt, request=request))
        self.assertEqual(result["status"], "committed")
        self.completed(view, result["seq"])
        self.stop_managed(view)

    def test_detached_roles_release_and_reconnect(self):
        lead = self.launch("lead")
        member = self.launch("member")
        for view, _, _, _, _, request, prompt, _, _ in (lead, member):
            result = view.result(view.submit(prompt, request=request))
            self.assertEqual((result["status"], result["event"]), ("committed", "input_received"))
            self.completed(view, result["seq"])
        for transfer in (1, 2):
            agent, operator = self.pair(), self.pair()
            after = read_events(lead[1])[-1]["seq"]
            for side, (_, journal, irc, creds, ids, *_) in enumerate((lead, member)):
                before = journal.read_bytes()
                self.offer(irc, ids, creds, side, transfer, (agent[side], operator[side]))
                self.assertEqual(journal.read_bytes(), before)
            self.assertFalse(select.select([*agent, *operator], [], [], 0)[0])
            for side, (_, _, irc, creds, ids, *_) in enumerate((lead, member)):
                self.command(irc, ids, creds, ACTIVATE, side, transfer, ACTIVATED)

            deadline = time.monotonic() + 8
            while True:
                events = [row["data"] for row in read_events(lead[1]) if row["seq"] > after and
                          row["type"] in ("irc_event", "irc_event_v2")]
                joined = {row["nick"] for row in events if row["kind"] == "join"}
                modes = [row["text"] for row in events if row["kind"] == "mode"]
                if {"member_agent", "member_operator"} <= joined and "+o member_operator" in modes:
                    self.assertNotIn("+o member_agent", modes)
                    break
                self.assertLess(time.monotonic(), deadline, "both inherited roles must join")
                time.sleep(.02)
            lead_owner, journal, lead_ctl, lead_creds, lead_ids, _, _, busy, release = lead
            if transfer == 1:
                # Controller chat uses the existing exact operator route and receipt.
                initial, route = self.room_state(lead_owner)
                marker = "synthetic room text irc-ui-secret"
                sent = lead_owner.result(lead_owner.submit(marker, route=route))
                self.assertEqual(sent["status"], "committed")
                private = lead_owner.result(lead_owner.command(
                    "/query member_operator synthetic direct irc-ui-secret"))
                self.assertEqual(private["status"], "completed")
                query = private["selection"]
                # Ordinary rollout traffic makes a page with no IRC rows.
                for index in range(16):
                    padded = lead_owner.result(lead_owner.submit(f"synthetic rollout {index}"))
                    self.assertEqual(padded["status"], "committed")
                    self.completed(lead_owner, padded["seq"])
                self.assertGreater(padded["seq"], private["seq"] + 100)
                result = lead_owner.result(lead_owner.submit("synthetic busy release"))
                self.assertEqual(result["status"], "committed")
                self.assertTrue(busy.wait(8))
                draft = lead_owner.draft()
                draft = lead_owner.replace_draft(draft["revision"], "synthetic held draft")["draft"]
                observer = View(journal.parent)
                self.addCleanup(observer.close)
                state, route = self.room_state(observer, result["seq"])
                before = journal.read_bytes()
                scope, sparse = self.read_chat(observer, state, route)
                self.assertEqual(scope["watermark"], read_boundary(journal))
                self.assertEqual(sparse["rows"], [])
                self.assertTrue(sparse["more"])
                self.assertLess(sparse["next_before"], state["seq"])
                _, page = self.read_chat(observer, state, route, sparse["next_before"])
                rows = page["rows"]
                self.assertTrue(any("synthetic room text" in row["text"] for row in rows))
                self.assertFalse(any("synthetic direct" in row["text"] for row in rows))
                _, query_page = self.read_chat(observer, state, query, sparse["next_before"])
                query_rows = query_page["rows"]
                self.assertTrue(any("synthetic direct" in row["text"] for row in query_rows))
                self.assertFalse(any("synthetic room text" in row["text"] for row in query_rows))
                self.assertNotIn("irc-ui-secret", json.dumps(rows + query_rows))
                self.assertEqual(lead_owner.draft(), draft)
                self.assertEqual(journal.read_bytes(), before)
                unavailable = {"type": "irc_read", "status": "unavailable"}
                for bad in (dict(scope, route=dict(route, room="#other")),
                            dict(scope, route=dict(query, identity="agent")),
                            dict(scope, watermark={key: initial[key]
                                for key in ("seq", "end", "sha256")}),
                            dict(scope, watermark=dict(scope["watermark"], end=1)),
                            dict(scope, instance="0" * 32), dict(scope, before=False)):
                    observer.send(type="irc_read", **bad)
                    self.assertEqual(observer.until("irc_read"), unavailable)
                self.command(lead_ctl, lead_ids, lead_creds, RELEASE, 0, transfer, RELEASED)
                observer.send(type="irc_read", **scope)
                self.assertEqual(observer.until("irc_read"), unavailable)
                self.assertEqual(lead_owner.replace_draft(draft["revision"], "", edit=2)["status"],
                                 "accepted")
                release.set()
                self.completed(lead_owner, result["seq"])
            else:
                lead_ctl.close()
            for stream in (*agent, *operator):
                while stream.recv(4096):
                    pass
            self.command(member[2], member[4], member[3], RELEASE, 1, transfer, RELEASED)
        self.check_new_stream_history(member)
        for view, *_ in (lead, member):
            recovered = View(lead[1].parent if view is lead[0] else member[1].parent)
            self.addCleanup(recovered.close)
            self.assertEqual(recovered.capabilities["instance"], view.capabilities["instance"])
            self.stop_managed(view)

    def check_new_stream_history(self, member):
        # A fresh host knows nothing about the old member's retained stream.
        host = self.launch("fresh", mixed=True)
        view, _, _, _, _, request, prompt, _, _ = host
        initial = view.result(view.submit(prompt, request=request))
        self.assertEqual(initial["status"], "committed")
        self.completed(view, initial["seq"])
        agent, operator = self.pair(), self.pair()
        after = read_boundary(member[1])["seq"]
        peers = ((host, 0, 1), (member, 1, 3))
        for (_, _, ctl, creds, ids, *_), side, transfer in peers:
            self.offer(ctl, ids, creds, side, transfer, (agent[side], operator[side]))
        for (_, _, ctl, creds, ids, *_), side, transfer in peers:
            self.command(ctl, ids, creds, ACTIVATE, side, transfer, ACTIVATED)
        for owner, journal, _, _, _, _, _, busy, release in (member, host):
            self.room_state(owner)
            held = owner.result(owner.submit("synthetic busy release"))
            self.assertEqual(held["status"], "committed")
            self.assertTrue(busy.wait(8))
            observer = View(journal.parent)
            self.addCleanup(observer.close)
            state, route = self.room_state(observer, held["seq"])
            scope = self.chat_scope(observer, state, route)
            self.assertEqual(scope["watermark"], read_boundary(journal))
            if journal == member[1]:
                _, page = self.read_chat(observer, state, route)
                gaps = [row for row in page["rows"] if row["gap"] and row["seq"] > after]
                self.assertTrue(gaps)
                self.assertTrue(all(row["kind"] == "history_ready" and not row["text"]
                                    for row in gaps))
            else:
                self.assertIn("irc_read", observer.capabilities["features"])
                observer.send(type="irc_read", **scope)
                self.assertEqual(observer.until("irc_read"),
                                 {"type": "irc_read", "status": "unavailable"})
            release.set()
            self.completed(owner, held["seq"])
        for (_, _, ctl, creds, ids, *_), side, transfer in peers:
            self.command(ctl, ids, creds, RELEASE, side, transfer, RELEASED)
        self.stop_managed(view)

    def test_supervised_room_admits_only_addressed_chat(self):
        private = "synthetic private admission"
        busy, release = threading.Event(), threading.Event()
        self.addCleanup(release.set)

        def reply_to_member(provider, wire, sequence):
            if private in provider.latest_user(wire):
                busy.set()
                assert release.wait(8), "fixture did not release its response"
            return provider.response_body(sequence, "synthetic completion")

        lead = self.launch("lead", steering_all=True)
        member = self.launch("member", respond_with=reply_to_member, steering_all=True)
        self.addCleanup(release.set)
        writers = (lead, member)
        initial = {}
        for owner, _, _, _, _, request, prompt, _, _ in writers:
            receipt = owner.result(owner.submit(prompt, request=request))
            self.assertEqual(receipt["status"], "committed")
            initial[owner] = receipt["seq"]
            self.completed(owner, receipt["seq"])

        def attach(transfer):
            agent, operator = self.pair(), self.pair()
            for side, (_, _, control, credentials, ids, *_) in enumerate(writers):
                self.offer(control, ids, credentials, side, transfer, (agent[side], operator[side]))
            for side, (_, _, control, credentials, ids, *_) in enumerate(writers):
                self.command(control, ids, credentials, ACTIVATE, side, transfer, ACTIVATED)

        def withdraw(transfer):
            for side, (_, _, control, credentials, ids, *_) in enumerate(writers):
                self.command(control, ids, credentials, RELEASE, side, transfer, RELEASED)

        def requests():
            calls = []
            for owner, *_ in writers:
                provider = owner.fixture_provider
                with provider.lock:
                    self.assertIsNone(provider.failure)
                    calls.append(list(provider.requests))
            return calls

        def chat_records(journal, text):
            deadline = time.monotonic() + 5
            while time.monotonic() < deadline:
                events = [row for row in read_events(journal)
                          if row["type"] == "irc_event_v2" and row["data"]["text"] == text]
                if any(row["data"]["routing"]["direction"] == "incoming" or
                       row["data"]["routing"]["state"] == "acknowledged" for row in events):
                    return events
                time.sleep(.02)
            self.fail("missing room message or its correlated delivery")

        def assert_passive(text):
            for _, journal, *_ in writers:
                for row in chat_records(journal, text):
                    self.assertEqual([row["data"][key] for key in ("input", "urgent", "reply")],
                                     [False, False, False])

        def pages():
            pages = []
            for _, journal, *_ in writers:
                view = View(journal.parent)
                try:
                    state, route = self.room_state(view)
                    _, page = self.read_chat(view, state, route)
                    pages.append([row for row in page["rows"] if row["stream"] and row["sequence"]])
                finally:
                    view.close()
            return pages

        def send(view, text, route):
            request = view.submit(text, route=route)
            receipt = view.result(request)
            self.assertEqual((receipt["status"], receipt["event"]), ("committed", "irc_event_v2"))
            self.assertEqual(view.receipt(request), receipt)
            return receipt

        attach(1)
        joined = [self.room_state(writer[0]) for writer in writers]
        baseline = [read_boundary(writer[1])["seq"] for writer in writers]
        self.assertEqual(list(map(len, requests())), [1, 1])

        # Observe both the hosted event and the client's correlated operator delivery.
        passive = ("synthetic hosted room line", "lead_agent_extra is a different nick")
        for writer, (_, route), text in zip(writers, joined, passive):
            send(writer[0], text, route)
            for _, journal, *_ in writers:
                chat_records(journal, text)
        time.sleep(.25)  # Beyond native idle room coalescing.
        self.assertEqual(list(map(len, requests())), [1, 1])
        for text in passive:
            assert_passive(text)
        before_reconnect = [[row for row in rows if row["text"] in passive] for rows in pages()]
        for rows in before_reconnect:
            self.assertEqual([row["text"] for row in rows], list(passive))
        self.assertEqual([(row["stream"], row["sequence"]) for row in before_reconnect[0]],
                         [(row["stream"], row["sequence"]) for row in before_reconnect[1]])

        owner, journal, _, _, _, request, *_ = lead
        peer = member[0]
        chat = "LeAd_AgEnT: synthetic room admission"
        send(peer, chat, joined[1][1])
        admitted = self.wait_event(journal, "irc_admitted", after=baseline[0])
        sources = chat_records(journal, chat)
        self.assertEqual(admitted["data"]["sequences"],
                         [row["seq"] for row in sources if row["data"]["input"]])
        self.assertEqual(len(admitted["data"]["sequences"]), 1)
        self.completed(owner, admitted["seq"])
        protected = self.protected_turns(owner, journal, initial[owner], request)
        self.assertEqual(protected["type"], "protected_turns_page", protected.get("reason"))
        self.assertEqual(protected["proofs"][-1]["input"],
                         {"seq": admitted["seq"], "source": "irc"})
        self.assertEqual(protected["proofs"][-1]["kind"], "direct")
        self.assertEqual(protected["rows"][-1]["text"], "synthetic completion")
        self.assertNotIn(chat, json.dumps(protected["rows"]))
        self.assertEqual(list(map(len, requests())), [2, 1])

        opened = owner.result(owner.command("/query member_agent"))
        self.assertEqual(opened["status"], "completed")
        query = opened["selection"]
        self.assertEqual((query["identity"], query["peer"]), ("operator", "member_agent"))
        send(owner, private, query)
        self.assertTrue(busy.wait(8))
        admitted = self.wait_event(member[1], "irc_admitted", after=baseline[1])
        sources = chat_records(member[1], private)
        self.assertEqual(admitted["data"]["sequences"],
                         [row["seq"] for row in sources if row["data"]["input"]])
        self.assertEqual(len(admitted["data"]["sequences"]), 1)
        observer = View(member[1].parent)
        self.addCleanup(observer.close)
        state = observer.until("state", lambda row: row["state"]["active"] and
                               row["state"]["seq"] > admitted["seq"])["state"]
        observed_query, = (row["route"] for row in state["queries"]
                           if row["route"]["peer"] == "lead_operator")
        scope, private_page = self.read_chat(observer, state, observed_query)
        self.assertEqual([row["text"] for row in private_page["rows"]], [private])
        during_turn = "synthetic room line during an active turn"
        send(owner, during_turn, joined[0][1])
        assert_passive(during_turn)
        withdraw(1)
        observer.send(type="irc_read", **scope)
        self.assertEqual(observer.until("irc_read"), {"type": "irc_read", "status": "unavailable"})
        release.set()
        self.completed(peer, admitted["seq"])
        private_history = self.protected_turns(peer, member[1], initial[peer], member[5])
        self.assertEqual(private_history, {"type": "coverage_hold", "reason": "unsupported",
                                          "rows": []})

        attach(2)
        retained = [[row for row in rows if row["text"] in passive] for rows in pages()]
        self.assertEqual(retained, before_reconnect)
        for writer, mark, addressed, calls in zip(writers, baseline, (chat, private), requests()):
            self.assertEqual(len(calls), 2)
            self.assertEqual(calls[-1]["latest"].count(addressed), 1)
            self.assertFalse(calls[-1]["corrected"])
            for text in (*passive, during_turn):
                self.assertNotIn(text, json.dumps(calls[-1]["body"]["input"]))
            delta = [row["type"] for row in read_events(writer[1]) if row["seq"] > mark]
            for kind in ("irc_admitted", "turn_started", "response_started", "turn_completed"):
                self.assertEqual(delta.count(kind), 1, (writer[1].name, kind))
            self.assertNotIn("steering_added", delta)
            self.assertNotIn("irc_reply_reminder", delta)
        withdraw(2)
        for view, *_ in writers:
            self.stop_managed(view)

    def host_definition(self, name="record_result"):
        return json.dumps({"v": 1, "type": "host_tool", "instructions":
            "Call host_record_result once with the fixture evidence.", "tool": {
                "name": name, "description": "Deliver fixture evidence.", "parameters": {
                    "type": "object", "properties": {"detail": {"type": "string"}},
                    "required": ["detail"], "additionalProperties": False}}}).encode()

    def test_host_tool_detached_exact_call_and_result(self):
        self.host_result(mismatch=False)

    def test_host_tool_loses_mismatched_reply_without_reissue(self):
        self.host_result(mismatch=True)

    def protected_turns(self, view, journal, initial, request, sealed=None):
        bound = read_boundary(journal)
        identify = history.ProtectedHistoryTests.file_identity
        scope = {"watermark": bound, "through": bound["seq"], "before": 0, "turns": 1,
                 "instance": view.capabilities["instance"], "initial": {"seq": initial, "id": request},
                 "directory": identify(journal.parent), "journal": identify(journal)}
        if sealed is not None:
            scope["sealed"] = sealed
        dotdir = journal.parents[2]
        helper = subprocess.run(
            [str(BINARY), "--internal-history-v1", str(dotdir), journal.parent.name, "protected"],
            input=json.dumps(scope, separators=(",", ":")).encode() + b"\n",
            capture_output=True, timeout=12, cwd=dotdir.parent, env={"HOME": str(dotdir.parent)})
        self.assertEqual(helper.returncode, 0)
        ready, page = map(json.loads, helper.stdout.splitlines())
        self.assertEqual(ready, {"type": "protected_ready", "session": journal.parent.name})
        return page

    def test_member_resumes_from_host_tool_turn_without_new_work(self):
        self.host_result(mismatch=False, resume=True)

    def host_result(self, mismatch, resume=False):
        def respond(provider, wire, sequence):
            names = [tool.get("name") for tool in wire["tools"]]
            assert names.count("host_record_result") == (0 if sequence == 2 and mismatch else 1)
            assert "Call host_record_result once" in json.dumps(wire["input"])
            if sequence == 1:
                return provider.function_body(sequence, "one-host-tool", "host_record_result",
                                              {"detail": "fixture evidence"})
            assert ("unknown" if mismatch else "committed") in json.dumps(wire["input"])
            if sequence == 3 and resume:
                assert provider.latest_user(wire) == "explicit resumed assignment"
                return provider.response_body(sequence, "resumed work completed")
            assert sequence == 2
            return provider.response_body(sequence, "host tool completed")

        packet = self.host_definition()
        view, journal, tool, creds, ids, request, prompt, _, _ = self.launch(
            "tool", opt_in=False, host_packet=packet, respond_with=respond, login_first=resume)
        self.assertFalse(select.select([tool], [], [], 0)[0])
        result = view.result(view.submit(prompt, request=request))
        self.assertEqual(result["status"], "committed")
        raw, ancillary, flags, _ = tool.recvmsg(128 * 1024, socket.CMSG_SPACE(CREDS.size))
        self.assertFalse(flags & (socket.MSG_TRUNC | socket.MSG_CTRUNC))
        self.assertEqual(ancillary, [(socket.SOL_SOCKET, socket.SCM_CREDENTIALS, CREDS.pack(*creds))])
        call = json.loads(raw)
        self.assertRegex(call["call_id"], "^[a-f0-9]{32}$")
        turn = next(row["data"]["turn_id"] for row in read_events(journal)
                    if row["type"] == "turn_started")
        self.assertEqual(call, {"v": 1, "type": "call", "session": ids[0].decode(),
            "instance": ids[1].decode(), "turn": turn, "call_id": call["call_id"],
            "name": "record_result", "arguments": {"detail": "fixture evidence"}})
        reply_id = "0" * 32 if mismatch else call["call_id"]
        tool.send(json.dumps(dict(v=1, type="result", call_id=reply_id,
                                 status="committed")).encode())
        self.completed(view, result["seq"])
        if mismatch:
            self.assertEqual(tool.recv(1), b"")
        else:
            self.assertFalse(select.select([tool], [], [], 0)[0])
            protected = self.protected_turns(view, journal, result["seq"], request)
            self.assertEqual(protected["type"], "protected_turns_page", protected.get("reason"))
            self.assertEqual(protected["proofs"][0]["v"], 4)
            self.assertEqual([row["text"] for row in protected["rows"]],
                             [prompt, "Tool started", "Tool finished", "host tool completed"])
            self.assertNotIn("fixture evidence", json.dumps(protected["rows"]))
        if resume:
            self.resume_member(view, journal, result["seq"], request, packet)
        else:
            self.stop_managed(view)

    def prepare_resume(self, view, journal, bound):
        seal = uuid.uuid4().hex
        view.send(type="prepare_shutdown", id=seal, generation=view.generation,
                  session=journal.parent.name, instance=view.capabilities["instance"],
                  watermark=bound)
        return view.result(seal)

    def sealed_resume(self, view, journal, initial, request, bound, original):
        prepared = self.prepare_resume(view, journal, bound)
        self.assertEqual(prepared["status"], "prepared", prepared)
        self.assertTrue(prepared["direct_covered"])
        self.assertEqual((prepared["initial_seq"], prepared["initial_request_id"]),
                         (initial, request))
        view.fixture_frontend.close()
        self.assertTrue(select.select([view.fixture_pidfd], [], [], 5)[0])
        self.assertEqual(journal.read_bytes(), original)

        dotdir = journal.parents[2]
        root = dotdir.parent
        config = root / "frozen.ini"
        stats = [path.stat() for path in (journal.parent, journal.with_name("lock"), journal)]
        cut = ":".join(str(value) for info in stats for value in (info.st_dev, info.st_ino))
        cut += f":{bound['seq']}:{bound['end']}:{bound['sha256']}:{initial}:{request}"
        if revision := prepared.get("auth_revision"):
            cut += ":" + revision
        return prepared, [
            "--internal-managed-new-v1", "--dotdir", str(dotdir),
            "--config", str(config), "--auth-dir", str(root / "auth"),
            "--resume", journal.parent.name, "--config-sha256", sha256(config.read_text()),
            "--resume-cut", cut,
        ]

    def test_selectable_lead_resumes_with_inert_irc_on_direct_proof(self):
        def respond(provider, wire, sequence):
            if sequence == 2:
                self.assertEqual(provider.latest_user(wire), "explicit lead follow-up")
            return provider.response_body(sequence, "synthetic completion")

        view, journal, _, _, _, request, prompt, _, _ = self.launch(
            "selectable", mixed=True, tagged_login=True, respond_with=respond)
        first = view.result(view.submit(prompt, request=request))
        self.assertEqual(first["status"], "committed")
        self.completed(view, first["seq"])
        bound, original = read_boundary(journal), journal.read_bytes()
        root = journal.parents[3]
        key = root / "gateway.key"
        key_value = key.read_bytes()
        key.write_bytes(b"synthetic-changed-gateway-key\n")
        denied = self.prepare_resume(view, journal, bound)
        self.assertEqual(denied["status"], "rejected", denied)
        self.assertEqual((journal.read_bytes(), len(view.fixture_provider.requests)), (original, 1))
        key.write_bytes(key_value)
        prepared, args = self.sealed_resume(view, journal, first["seq"], request, bound, original)
        self.assertIn("auth_revision", prepared)
        args += ["--allow-primary-selection", "--irc-control-v1"]

        control, inherited = self.pair(socket.SOCK_SEQPACKET)
        for endpoint in (control, inherited):
            endpoint.setsockopt(socket.SOL_SOCKET, socket.SO_PASSCRED, 1)
        fd_layout = "import os,sys; os.dup2(4,5); os.close(4); os.execv(sys.argv[1],sys.argv[1:])"
        sid, front, master = self.managed_new_frontend(root, ["-c", fd_layout, str(BINARY), *args],
            binary=sys.executable, auxiliary_fd=inherited.fileno())
        inherited.close()
        self.assertEqual(sid, journal.parent.name)
        observer = self.managed_new_observer(journal.parent, front)
        state = observer.until("state")["state"]
        self.assertEqual({key: state[key] for key in bound}, bound)
        self.assertEqual(state["protected_direct_revision"], state["settings_revision"])
        self.assertNotEqual(view.capabilities["instance"], observer.capabilities["instance"])
        creds = CREDS.unpack(observer.peer.getsockopt(socket.SOL_SOCKET, socket.SO_PEERCRED, 12))
        self.assertEqual(self.reply(control, creds), (1, REGISTER, 0, sid.encode(),
            observer.capabilities["instance"].encode(), 0, bytes(256), 0, 0, 0, 0))
        self.wait_terminal(master.fileno(), b"READY>")
        master.close()
        front.wait(timeout=8)

        owner = View(journal.parent)
        self.addCleanup(owner.close)
        owner.bind()
        plain = owner.direct_request("explicit lead follow-up", bound)
        owner.send(**plain)
        self.assertEqual(owner.result(plain["id"])["status"], "rejected")
        self.assertEqual((journal.read_bytes(), len(view.fixture_provider.requests)), (original, 1))
        followup = owner.direct_request("explicit lead follow-up", bound,
            protected_direct_revision=state["protected_direct_revision"])
        owner.send(**followup)
        result = owner.result(followup["id"])
        self.assertEqual(result["status"], "committed", result)
        self.completed(owner, result["seq"])
        page = self.protected_turns(owner, journal, first["seq"], request, sealed=bound)
        self.assertEqual(page["type"], "protected_turns_page", page)
        self.assertEqual(len(view.fixture_provider.requests), 2)
        self.stop_managed(owner)

    def resume_member(self, view, journal, initial, request, packet):
        bound, original = read_boundary(journal), journal.read_bytes()
        prepared, resume_args = self.sealed_resume(view, journal, initial, request, bound, original)
        self.assertNotIn("auth_revision", prepared)
        root = journal.parents[3]
        resume_args += ["--host-tool-v1", hashlib.sha256(packet).hexdigest()]
        for invalid in True, False:
            tool, inherited = self.pair(socket.SOCK_SEQPACKET)
            for socket_end in (tool, inherited):
                socket_end.setsockopt(socket.SOL_SOCKET, socket.SO_PASSCRED, 1)
            tool.send(self.host_definition("changed_definition") if invalid else packet)
            starting = self.managed_new_frontend(
                root, resume_args, auxiliary_fd=inherited.fileno(), expected_failure=invalid)
            inherited.close()
            self.assertEqual(journal.read_bytes(), original)
            self.assertEqual(len(view.fixture_provider.requests), 2)
        sid, front, master = starting
        self.assertEqual(sid, journal.parent.name)
        observer = self.managed_new_observer(journal.parent, front)
        state = observer.until("state")["state"]
        self.assertEqual({key: state[key] for key in bound}, bound)
        self.assertNotIn("last_completed_response", state)
        self.assertNotEqual(view.capabilities["instance"], observer.capabilities["instance"])
        self.wait_terminal(master.fileno(), b"READY>")
        master.close()
        front.wait(timeout=8)
        owner = View(journal.parent)
        self.addCleanup(owner.close)
        owner.bind()
        followup = owner.direct_request("explicit resumed assignment", bound)
        owner.send(**followup)
        receipt = owner.result(followup["id"])
        self.assertEqual(receipt["status"], "committed", receipt)
        self.completed(owner, receipt["seq"])
        page = self.protected_turns(owner, journal, initial, request, sealed=bound)
        self.assertEqual(page["type"], "protected_turns_page", page.get("reason"))
        self.assertEqual(page["proofs"][-1]["instance"], owner.capabilities["instance"])
        self.assertEqual(page["rows"][-1]["text"], "resumed work completed")
        self.assertFalse(select.select([tool], [], [], 0)[0])
        self.assertEqual(len(view.fixture_provider.requests), 3)
        self.stop_managed(owner)

    def test_host_tool_refuses_wrong_digest_and_collision(self):
        self.launch("digest", opt_in=False, invalid_fd=True, host_packet=self.host_definition(),
                    host_digest="0" * 64)
        self.launch("collision", opt_in=False, invalid_fd=True,
                    host_packet=self.host_definition("exec_command"))


if __name__ == "__main__":
    unittest.main()
