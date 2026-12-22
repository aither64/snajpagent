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
from test_session_view import BINARY, RemoteProcess, View, exact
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
               steering_all=False, packets=(), alias=False):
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
            channels = []
            children = []
            for packet in packets:
                if alias and channels:
                    channel, child = channels[0], children[0]
                else:
                    channel, child = self.pair(socket.SOCK_SEQPACKET)
                    for sock in (channel, child):
                        sock.setsockopt(socket.SOL_SOCKET, socket.SO_PASSCRED, 1)
                self.assertEqual(channel.send(packet), len(packet))
                channels.append(channel)
                children.append(child)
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
            extra_env = {}
            if packets:
                for packet in packets:
                    command.extend(("--host-tool-v2", hashlib.sha256(packet).hexdigest()))
                inherited += tuple(set(children))
                extra_env["SNAG_TEST_TOOL_FDS"] = " ".join(str(s.fileno()) for s in children)
            process = subprocess.Popen(command, stdin=tty, stdout=tty, stderr=tty, cwd=root,
                pass_fds=tuple(sock.fileno() for sock in inherited),
                env={**extra_env, "HOME": str(root), "LANG": "C.UTF-8", "TERM": "xterm-256color",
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
            # Keep the owner pidfd, but stop queuing state on this startup-only peer.
            observer.close()
        front.wait(8)
        view = View(journal.parent)
        self.addCleanup(view.close)
        view.fixture_frontend = front
        view.fixture_pidfd = observer.fixture_pidfd
        view.fixture_provider = provider
        view.fixture_tools = channels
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
        host = self.launch("fresh", mixed=True, tagged_login=True)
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
        attempts = len(view.fixture_provider.requests)
        unsupported = "synthetic private input with a selectable login"
        opened = member[0].result(member[0].command("/query fresh_agent"))
        self.assertEqual(opened["status"], "completed")
        sent = member[0].result(member[0].submit(unsupported, route=opened["selection"]))
        self.assertEqual(sent["status"], "committed")
        deadline = time.monotonic() + 5
        while time.monotonic() < deadline:
            received = [row for row in read_events(host[1]) if row["type"] == "irc_event_v2" and
                        row["data"]["text"] == unsupported]
            if received:
                self.assertFalse(any(row["data"]["input"] for row in received))
                break
            time.sleep(.02)
        else:
            self.fail("unsupported-profile query did not reach its native journal")
        time.sleep(.15)
        self.assertEqual(len(view.fixture_provider.requests), attempts)
        for (_, _, ctl, creds, ids, *_), side, transfer in peers:
            self.command(ctl, ids, creds, RELEASE, side, transfer, RELEASED)
        self.stop_managed(view)

    def test_supervised_room_admits_only_addressed_chat(self):
        private = "synthetic private admission irc-ui-secret"
        private_chunk = "synthetic second private chunk"
        canceled = "synthetic private cancellation"
        private_reply = "synthetic private reply <redacted:secret>"
        reverse_text = "synthetic reply from the other operator"
        reverse_reply = "synthetic reply to the other operator"
        agent_text = "synthetic direct input from the agent socket"
        agent_reply = "synthetic reply to an agent"
        invalid_text = "synthetic invalid private replies"
        after_invalid = "synthetic private request after failed reply"
        after_invalid_reply = "synthetic reply after invalid output"
        followup_text = "public after replacement"
        tool_ids = {"private-state-check", "private-history-check"}
        busy, release = threading.Event(), threading.Event()

        def private_reply_only(provider, wire, sequence):
            if [tool.get("name") for tool in wire["tools"]] != ["irc_send"]:
                outputs = [item for item in wire["input"]
                           if item.get("type") == "function_call_output" and
                           item.get("call_id") in tool_ids]
                if outputs:
                    assert {item["call_id"] for item in outputs} == tool_ids
                    content = json.dumps(outputs)
                    assert "IRC room snapshot" in content and "[session history id=" in content
                    assert all(marker not in content for marker in
                               (private, private_chunk, private_reply, canceled, reverse_text,
                                reverse_reply, agent_text, agent_reply))
                elif any(item.get("content") == followup_text for item in wire["input"]):
                    return provider.functions_body(sequence, [
                        ("private-state-check", "irc_state", {}),
                        ("private-history-check", "read_session_history",
                         {"event_types": ["irc_event_v2"], "limit": 50, "detail_bytes": 2048}),
                    ])
                return provider.response_body(sequence, "synthetic completion")
            latest = provider.latest_user(wire)
            line = latest.rstrip("\n").rsplit("\n", 1)[-1]
            if canceled in line:
                busy.set()
                assert release.wait(8), "fixture did not release its response"
            if invalid_text in line:
                # IRC formatting must not join literal fragments after masking.
                return provider.function_body(sequence, "unsafe-private-reply", "irc_send",
                                              {"text": "irc-ui-secr\x02et"})
            reply = "synthetic private reply irc-ui-secret"
            if reverse_text in latest:
                reply = reverse_reply
            if agent_text in latest:
                reply = agent_reply
            if after_invalid in line:
                reply = after_invalid_reply
            return provider.function_body(sequence, "one-private-reply", "irc_send", {"text": reply})

        lead = self.launch("lead", respond_with=private_reply_only, steering_all=True)
        member = self.launch("member", respond_with=private_reply_only, steering_all=True)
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
            return agent[1]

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

        def chat_records(journal, text, notice=False):
            deadline = time.monotonic() + 5
            while time.monotonic() < deadline:
                events = [row for row in read_events(journal)
                          if row["type"] == "irc_event_v2" and row["data"]["text"] == text]
                if any(row["data"]["routing"]["direction"] == "incoming" or
                       row["data"]["routing"]["state"] == "acknowledged" or
                       (notice and row["data"]["routing"]["state"] == "written")
                       for row in events):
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
        coding_hold = peer.result(peer.submit("synthetic busy release"))
        self.assertEqual(coding_hold["status"], "committed")
        self.assertTrue(member[7].wait(8))
        send(owner, private + "\n" + private_chunk, query)
        assert_passive(private)
        assert_passive(private_chunk)
        self.assertEqual(list(map(len, requests())), [2, 2])
        member[8].set()
        self.completed(peer, coding_hold["seq"])
        deadline = time.monotonic() + 5
        while list(map(len, requests())) == [2, 2] and time.monotonic() < deadline:
            time.sleep(.02)
        self.assertEqual(list(map(len, requests())), [2, 3])
        for _, journal_path, *_ in writers:
            replies = chat_records(journal_path, private_reply, notice=True)
            self.assertTrue(all(row["data"]["kind"] == "notice" and
                                row["data"]["routing"]["conversation_kind"] == "query"
                                for row in replies))
        captured = requests()
        self.assertEqual(list(map(len, captured)), [2, 3])
        body = captured[1][-1]["body"]
        self.assertEqual([(item["type"], item["role"]) for item in body["input"]],
                         [("message", "developer"), ("message", "user")])
        self.assertTrue(all(type(item["content"]) is str for item in body["input"]))
        reply_tool, = body["tools"]
        self.assertEqual((reply_tool["type"], reply_tool["name"], reply_tool["strict"]),
                         ("function", "irc_send", True))
        self.assertEqual(reply_tool["parameters"], {
            "type": "object", "properties": {"text": {"type": "string"}},
            "required": ["text"], "additionalProperties": False})
        self.assertEqual(body["reasoning"]["effort"], "medium")
        self.assertEqual(body["model"], "host-model")
        self.assertFalse(any(key in body for key in ("previous_response_id", "prompt_cache_key")))
        self.assertEqual(captured[1][-1]["latest"].count(private), 1)
        self.assertEqual(captured[1][-1]["latest"].count(private_chunk), 1)
        self.assertFalse(any(text in json.dumps(body["input"]) for text in
                             (member[6], chat, *passive)))

        reverse = peer.result(peer.command("/query lead_agent"))["selection"]
        send(peer, reverse_text, reverse)
        for _, journal_path, *_ in writers:
            replies = chat_records(journal_path, reverse_reply, notice=True)
            self.assertTrue(all(row["data"]["kind"] == "notice" and
                                row["data"]["routing"]["conversation_kind"] == "query"
                                for row in replies))
        self.assertEqual(list(map(len, requests())), [3, 3])

        send(owner, canceled, query)
        self.assertTrue(busy.wait(8))
        assert_passive(canceled)
        observer = View(member[1].parent)
        self.addCleanup(observer.close)
        state = observer.until("state", lambda row: row["state"]["seq"] ==
                               read_boundary(member[1])["seq"])["state"]
        self.assertIsNone(state["active_turn_id"])
        self.assertFalse(any(row["route"]["identity"] == "agent" for row in state["queries"]))
        source = chat_records(member[1], private)[-1]["data"]["routing"]
        forged = {"identity": "agent", "connection": source["connection_id"],
                  "conversation": source["conversation_id"], "generation": source["generation"],
                  "peer": source["peer"]}
        observer.send(type="irc_read", retained=1, **self.chat_scope(observer, state, forged))
        self.assertEqual(observer.until("irc_read"), {"type": "irc_read", "status": "unavailable"})
        during_turn = "synthetic room line during a private request"
        send(owner, during_turn, joined[0][1])
        assert_passive(during_turn)
        public_overlap = "member_agent: synthetic public overlap"
        after = read_boundary(member[1])["seq"]
        send(owner, public_overlap, joined[0][1])
        self.completed(peer, after)
        self.assertFalse(release.is_set())
        withdraw(1)
        release.set()
        self.assertIn("irc_private_v1", owner.capabilities["features"])
        saved = View(lead[1].parent)
        self.addCleanup(saved.close)
        state = saved.until("state", lambda row: row["state"]["seq"] ==
                            read_boundary(lead[1])["seq"])["state"]
        self.assertFalse(next(row["connected"]["operator"] for row in state["queries"]
                              if row["route"] == query))
        scope = self.chat_scope(saved, state, query)
        saved.send(type="irc_read", **scope)
        self.assertEqual(saved.until("irc_read"), {"type": "irc_read", "status": "unavailable"})
        saved.send(type="irc_read", retained=1, **scope)
        private_page = saved.until("irc_read")
        self.assertEqual((private_page["status"], private_page["retained"]), ("ok", 1))
        self.assertTrue(any(row["text"] == private_reply for row in private_page["rows"]))
        self.assertTrue(any(row["text"] == private.replace("irc-ui-secret", "<redacted:secret>")
                            for row in private_page["rows"]))
        self.assertFalse(any("irc-ui-secret" in row["text"] for row in private_page["rows"]))
        self.assertEqual(sum(row["text"] == private_reply for row in private_page["rows"]), 1)

        for writer in writers:
            protected = self.protected_turns(writer[0], writer[1], initial[writer[0]], writer[5])
            self.assertEqual(protected["type"], "protected_turns_page")
        after = read_boundary(member[1])["seq"]
        direct = peer.result(peer.submit("public after private"))
        self.assertEqual(direct["status"], "committed")
        self.completed(peer, after)
        private_history = self.protected_turns(peer, member[1], initial[peer], member[5])
        self.assertEqual(private_history["type"], "protected_turns_page")
        self.assertEqual(private_history["rows"][-1]["text"], "synthetic completion")
        self.assertFalse(any(marker in json.dumps(private_history["rows"]) for marker in
                             (private, private_reply, canceled, reverse_text, reverse_reply)))

        agent_wire = attach(2)
        retained = [[row for row in rows if row["text"] in passive] for rows in pages()]
        self.assertEqual(retained, before_reconnect)

        # Send through the fixture's already registered agent stream. The
        # shared irc_send tool has no permission to initiate this query.
        agent_wire.sendall(f"PRIVMSG lead_agent :{agent_text}\r\n".encode())
        agent_answers = [chat_records(writer[1], agent_reply, notice=True) for writer in writers]
        self.assertTrue(any(row["data"]["routing"]["direction"] == "incoming" and
                            row["data"]["routing"]["identity"] == "agent"
                            for row in agent_answers[1]))
        self.assertTrue(all(row["data"]["kind"] == "notice" and
                            row["data"]["routing"]["conversation_kind"] == "query"
                            for rows in agent_answers for row in rows))
        invalid = owner.result(owner.command("/query member_agent"))["selection"]
        send(owner, invalid_text, invalid)
        assert_passive(invalid_text)
        deadline = time.monotonic() + 5
        while list(map(len, requests())) == [4, 6] and time.monotonic() < deadline:
            time.sleep(.02)
        self.assertEqual(list(map(len, requests())), [4, 7])
        send(owner, after_invalid, invalid)
        chat_records(lead[1], after_invalid_reply, notice=True)
        chat_records(member[1], after_invalid_reply, notice=True)
        calls_by_writer = requests()
        self.assertEqual(list(map(len, calls_by_writer)), [4, 8])
        self.assertEqual(calls_by_writer[1][-1]["latest"].count(invalid_text), 1)
        for writer, mark, calls in zip(writers, baseline, calls_by_writer):
            coding = [call for call in calls[1:] if len(call["body"]["tools"]) != 1]
            self.assertEqual(len(coding), 1 if writer == lead else 3)
            for call in coding:
                self.assertFalse(call["corrected"])
                for text in (*passive, during_turn, private, private_chunk, private_reply, canceled,
                             reverse_text, reverse_reply, agent_text, agent_reply):
                    self.assertFalse(text in json.dumps(call["body"]["input"]))
            delta = [row["type"] for row in read_events(writer[1]) if row["seq"] > mark]
            for kind in ("turn_started", "response_started", "turn_completed"):
                self.assertEqual(delta.count(kind), len(coding), kind)
            self.assertEqual(delta.count("irc_admitted"), 1)
            self.assertNotIn("steering_added", delta)
            self.assertNotIn("irc_reply_reminder", delta)
        withdraw(2)
        for _, journal_path, *_ in writers:
            self.assertFalse(any(row["type"] == "irc_event_v2" and
                                 row["data"]["kind"] == "notice" and
                                 row["data"]["text"] == "irc-ui-secret"
                                 for row in read_events(journal_path)))
        self.stop_managed(peer)

        # A fresh owner uses the original participant directory and the
        # controller's closed cut. It never reconnects or replays private work.
        bound, original = read_boundary(journal), journal.read_bytes()
        _, args = self.sealed_resume(owner, journal, initial[owner], request, bound, original)
        control, inherited = self.pair(socket.SOCK_SEQPACKET)
        for endpoint in (control, inherited):
            endpoint.setsockopt(socket.SOL_SOCKET, socket.SO_PASSCRED, 1)
        fd_layout = "import os,sys; os.dup2(4,5); os.close(4); os.execv(sys.argv[1],sys.argv[1:])"
        sid, front, master = self.managed_new_frontend(
            journal.parents[3], ["-c", fd_layout, str(BINARY), *args, "--irc-control-v1"],
            binary=sys.executable, auxiliary_fd=inherited.fileno())
        inherited.close()
        self.assertEqual(sid, journal.parent.name)
        replacement = self.managed_new_observer(journal.parent, front)
        state = replacement.until("state")["state"]
        self.assertEqual({key: state[key] for key in bound}, bound)
        self.assertNotEqual(owner.capabilities["instance"], replacement.capabilities["instance"])
        creds = CREDS.unpack(replacement.peer.getsockopt(socket.SOL_SOCKET, socket.SO_PEERCRED, 12))
        self.assertEqual(self.reply(control, creds), (1, REGISTER, 0, sid.encode(),
            replacement.capabilities["instance"].encode(), 0, bytes(256), 0, 0, 0, 0))
        replacement.send(type="irc_read", retained=1,
                         **self.chat_scope(replacement, state, query))
        restored = replacement.until("irc_read")
        self.assertEqual((restored["status"], restored["retained"]), ("ok", 1))
        self.assertEqual(restored["rows"], private_page["rows"])

        self.wait_terminal(master.fileno(), b"READY>")
        os.write(master.fileno(), f"/query query:{query['conversation']}\r".encode())
        self.wait_terminal(master.fileno(), b"CHAT>")
        os.write(master.fileno(), b"/history 20\r")
        terminal = self.wait_terminal(master.fileno(), b"selected conversation records.")
        self.assertTrue(private_reply.encode() in terminal)
        self.assertFalse(b"irc-ui-secret" in terminal)
        self.assertEqual(read_boundary(journal), bound)
        self.assertEqual(len(owner.fixture_provider.requests), 4)
        master.close()
        front.wait(timeout=8)
        resumed = View(journal.parent)
        self.addCleanup(resumed.close)
        resumed.bind()
        followup = resumed.direct_request(followup_text, bound)
        resumed.send(**followup)
        receipt = resumed.result(followup["id"])
        self.assertEqual(receipt["status"], "committed")
        self.completed(resumed, receipt["seq"])
        restored_public = self.protected_turns(resumed, journal, initial[owner], request,
                                               sealed=bound)
        self.assertEqual(restored_public["type"], "protected_turns_page")
        self.assertEqual(restored_public["rows"][-1]["text"], "synthetic completion")
        self.assertEqual(len(owner.fixture_provider.requests), 6)
        coding = owner.fixture_provider.requests[-1]["body"]["input"]
        self.assertFalse(any(text in json.dumps(coding) for text in
                             (private, private_reply, canceled, reverse_text, reverse_reply,
                              agent_text, agent_reply)))
        self.stop_managed(resumed)

    def host_definition(self, name="record_result"):
        return json.dumps({"v": 1, "type": "host_tool", "instructions":
            "Call host_record_result once with the fixture evidence.", "tool": {
                "name": name, "description": "Deliver fixture evidence.", "parameters": {
                    "type": "object", "properties": {"detail": {"type": "string"}},
                    "required": ["detail"], "additionalProperties": False}}}).encode()

    def definition_v2(self, name):
        tool = json.loads(self.host_definition(name))["tool"]
        tool["parameters"]["properties"]["optional"] = {"type": "string"}
        return json.dumps({"v": 2, "type": "host_tool", "tool": tool}).encode()

    def test_host_v2_startup(self):
        one, two = self.definition_v2("one"), self.definition_v2("two")
        invalid = [one.replace(b'"object"', b'"array"'), one.replace(b'"v": 2', b'"v": 1'),
                   one.replace(b'"v": 2', b'"v": 2, "v": 2'), self.definition_v2("exec_command"),
                   self.definition_v2("host_reserved"), self.host_definition("one")]
        for packet in invalid + [one]:
            self.launch("bad", invalid_fd=True, opt_in=False, host_packet=self.host_definition(),
                        packets=[one, packet])
        self.launch("alias", invalid_fd=True, opt_in=False, host_packet=self.host_definition(),
                    packets=[one, two], alias=True)
        self.launch("duplicate", invalid_fd=True, opt_in=False, host_packet=self.host_definition(),
                    packets=[self.definition_v2("record_result")])

    def test_host_v2_output(self):
        def respond(provider, wire, sequence):
            tools = [t for t in wire["tools"] if t.get("name") == "host_build_status"]
            assert len(tools) == 1 and tools[0]["strict"] is False
            assert tools[0]["parameters"]["required"] == ["detail"]
            assert "optional" in tools[0]["parameters"]["properties"]
            if sequence > 1:
                assert messages[sequence - 2] in str(wire["input"])
            if sequence <= len(replies):
                return provider.function_body(sequence, "build-" + str(sequence),
                                              "host_build_status", {"detail": "build"})
            return provider.response_body(sequence, "checked build")

        replies = [("committed", {"state": "passed"}), ("committed", "complete"),
                   ("rejected", "missing"), ("unknown", "inspect first")]
        messages = ['{"state":"passed"}', "complete", "rejected: missing", "unknown: inspect first"]
        view, _, _, _, _, request, prompt, _, _ = self.launch(
            "build", opt_in=False, respond_with=respond, packets=[self.definition_v2("build_status")])
        tool, = view.fixture_tools
        result = view.result(view.submit(prompt, request=request))
        for status, output in replies:
            call = json.loads(tool.recv(128 * 1024))
            self.assertEqual((call["v"], call["name"]), (2, "build_status"))
            self.assertEqual(call["arguments"], {"detail": "build"})
            tool.send(json.dumps(dict(v=2, type="result", call_id=call["call_id"],
                                      status=status, output=output)).encode())
        self.completed(view, result["seq"])
        self.assertEqual(len(view.fixture_provider.requests), len(replies) + 1)
        self.stop_managed(view)

    def test_host_v2_isolation(self):
        def respond(provider, wire, sequence):
            names = [tool.get("name") for tool in wire["tools"]]
            assert names.count("host_record_result") == names.count("host_weather") == 1
            assert names.count("host_lookup") == int(sequence == 1)
            if sequence > 1:
                assert ["unknown", "sunny", "committed"][sequence - 2] in str(wire["input"])
            if sequence <= 3:
                name = ["lookup", "weather", "record_result"][sequence - 1]
                return provider.function_body(sequence, name, "host_" + name, {"detail": "a"})
            return provider.response_body(sequence, "finished")

        view, _, report, _, _, request, prompt, _, _ = self.launch(
            "isolated", opt_in=False, host_packet=self.host_definition(), respond_with=respond,
            packets=[self.definition_v2("lookup"), self.definition_v2("weather")])
        first, second = view.fixture_tools
        result = view.result(view.submit(prompt, request=request))
        for channel, name in [(first, "lookup"), (second, "weather"), (report, "record_result")]:
            call = json.loads(channel.recv(128 * 1024))
            self.assertEqual(call["name"], name)
            reply = dict(v=call["v"], type="result", status="committed", call_id=call["call_id"])
            if channel != report:
                reply.update(output="sunny")
            if channel == first:
                reply.update(call_id="0" * 32)
            channel.send(json.dumps(reply).encode())
        self.completed(view, result["seq"])
        self.assertEqual(first.recv(1), b"")
        self.assertEqual(len(view.fixture_provider.requests), 4)
        self.stop_managed(view)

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

    def test_update_resume_holds_until_exact_release(self):
        view, journal, _, _, _, request, prompt, _, _ = self.launch("update")
        receipt = view.result(view.submit(prompt, request=request))
        self.assertEqual(receipt["status"], "committed")
        self.completed(view, receipt["seq"])

        def queue_page(owner):
            owner.send(type="queue_read", after=0, session=journal.parent.name,
                       instance=owner.capabilities["instance"])
            page = owner.until("queue_page")
            self.assertEqual(page["status"], "ok", page)
            return page

        def enqueue(text):
            queued = uuid.uuid4().hex
            view.send(type="queue", generation=view.generation, id=queued, route="rollout",
                      text=text)
            self.assertEqual(view.result(queued)["event"], "future_turn_queued")

        enqueue("first parked queue row")
        enqueue("removed parked queue row")
        queued = queue_page(view)
        self.assertFalse(queued["armed"])
        self.assertEqual(len(queued["entries"]), 2)
        for action, row in zip(("edit", "withdraw"), queued["entries"]):
            fields = {key: row[key] for key in ("queue_id", "queue_seq", "text_seq")}
            if action == "edit":
                fields["text"] = "edited parked queue row"
            change = uuid.uuid4().hex
            view.send(type="queue_mutate", action=action, id=change, generation=view.generation,
                      session=journal.parent.name, instance=view.capabilities["instance"], **fields)
            self.assertEqual(view.result(change)["status"], "committed")
        parked = queue_page(view)
        self.assertFalse(parked["armed"])
        self.assertEqual(len(parked["entries"]), 1)
        entry = parked["entries"][0]
        self.assertTrue(entry["editable"])
        self.assertEqual(entry["text"], "edited parked queue row")
        self.assertGreater(entry["text_seq"], entry["queue_seq"])
        cut, original = read_boundary(journal), journal.read_bytes()
        self.assertEqual(parked["watermark"], cut)
        self.assertEqual(self.prepare_resume(view, journal, cut)["status"], "rejected")
        self.stop_managed(view)
        self.assertTrue(select.select([view.fixture_pidfd], [], [], 5)[0])
        self.assertEqual(journal.read_bytes(), original)
        root = journal.parents[3]
        config = root / "frozen.ini"
        stats = [path.stat() for path in (journal.parent, journal.with_name("lock"), journal)]
        instance = view.capabilities["instance"]
        files = {name: {"device": stat.st_dev, "inode": stat.st_ino}
                 for name, stat in zip(("directory", "lock", "journal"), stats)}
        stop_command = [str(BINARY), "--internal-stop-evidence-v1", str(root / "state"),
                        journal.parent.name]
        discovery = dict(operation="update_eof", instance_id=instance, **files)
        result = subprocess.run(stop_command, input=json.dumps(discovery).encode() + b"\n",
                                capture_output=True, timeout=7)
        self.assertEqual(result.returncode, 0, result.stdout)
        self.assertEqual(json.loads(result.stdout), dict(type="update_eof", instance_id=instance,
            session_id=journal.parent.name, through=cut, **files))
        discovery["operation"] = "settled_eof"
        result = subprocess.run(stop_command, input=json.dumps(discovery).encode() + b"\n",
                                capture_output=True, timeout=7)
        self.assertEqual(result.returncode, 2)
        self.assertEqual(json.loads(result.stdout), {"type": "error", "code": "unsupported"})
        self.assertEqual(journal.read_bytes(), original)
        suffix = ":".join(str(value) for info in stats for value in (info.st_dev, info.st_ino))
        suffix += f":{cut['seq']}:{cut['end']}:{cut['sha256']}:{receipt['seq']}:{request}"
        args = ["--internal-managed-new-v1", "--dotdir", str(root / "state"),
                "--config", str(config), "--auth-dir", str(root / "auth"), "--resume",
                journal.parent.name, "--config-sha256", sha256(config.read_text()),
                "--resume-cut", suffix]

        operation = uuid.uuid4().hex
        control, inherited = self.pair(socket.SOCK_SEQPACKET)
        for endpoint in (control, inherited):
            endpoint.setsockopt(socket.SOL_SOCKET, socket.SO_PASSCRED, 1)
        layout = "import os,sys; os.dup2(4,5); os.close(4); os.execv(sys.argv[1],sys.argv[1:])"
        sid, front, master = self.managed_new_frontend(journal.parents[3],
            ["-c", layout, str(BINARY), *args, "--update-resume", operation, "--irc-control-v1"],
            binary=sys.executable, auxiliary_fd=inherited.fileno())
        inherited.close()
        self.assertEqual(sid, journal.parent.name)
        observer = self.managed_new_observer(journal.parent, front)
        self.assertIn("update_resume_v1", observer.capabilities["features"])
        held = {"operation_id": operation, "cut": cut, "status": "held"}
        state = observer.until("state")["state"]
        self.assertEqual(state["update_resume_v1"], held)
        self.assertEqual({key: state[key] for key in cut}, cut)
        self.wait_terminal(master.fileno(), b"READY>")
        master.close()
        front.wait(timeout=8)

        owner = View(journal.parent)
        self.addCleanup(owner.close)
        owner.bind()
        expected = {"session": sid, "instance": owner.capabilities["instance"],
                    "operation_id": operation, "cut": cut}
        self.assertNotEqual(view.capabilities["instance"], expected["instance"])
        self.assertNotIn("update_resume_v1", view.capabilities["features"])
        blocked = owner.direct_request("unadmitted held work", cut)
        owner.send(**blocked)
        self.assertEqual(owner.result(blocked["id"])["status"], "rejected")

        def send_release(request_id, **changes):
            owner.send(**(dict(type="release_update", id=request_id, generation=owner.generation,
                               **expected) | changes))

        for changes in ({"operation_id": uuid.uuid4().hex},
                        {"cut": {**cut, "sha256": "0" * 64}}):
            wrong = uuid.uuid4().hex
            send_release(wrong, **changes)
            self.assertEqual(owner.result(wrong)["status"], "rejected")
            self.assertEqual(journal.read_bytes(), original)
        self.assertEqual(len(view.fixture_provider.requests), 1)

        owner.send(**(dict(type="release_update", id=operation, generation=owner.generation + 1,
                           **expected)))
        self.assertEqual(owner.until("error")["id"], operation)
        self.assertEqual(journal.read_bytes(), original)
        send_release(operation)
        released = {**held, "status": "released"}
        state = observer.until("state", lambda message:
            message["state"].get("update_resume_v1") == released)["state"]
        self.assertEqual({key: state[key] for key in cut}, cut)
        accepted = dict(type="result", operation="release_update", expected=expected,
                        id=operation, status="committed", seq=0, event="", draft_cleared=0)
        owner.close()
        owner = View(journal.parent)
        self.addCleanup(owner.close)
        owner.bind()
        self.assertEqual(owner.receipt(operation), accepted)
        send_release(operation)
        self.assertEqual(owner.result(operation), accepted)
        self.assertEqual(journal.read_bytes(), original)
        self.assertEqual(len(view.fixture_provider.requests), 1)
        self.assertEqual(queue_page(owner)["entries"], [entry])

        # Release does not arm a parked queue. A fresh explicit /next consumes it once.
        owner.send(type="detach", generation=owner.generation)
        owner.until("detached")
        terminal = RemoteProcess(root, [str(BINARY), "--dotdir", str(root / "state"),
                                       "--resume", sid], wrapped=None)
        self.addCleanup(terminal.close)
        terminal.until(b"Attached session")
        os.write(terminal.master, b"/next\r")
        queued_turn = self.wait_event(journal, "turn_started", cut["seq"])
        self.assertEqual(queued_turn["data"]["input_kind"], "queued")
        self.assertEqual(queued_turn["data"]["text"], entry["text"])
        self.completed(observer, queued_turn["seq"])
        os.write(terminal.master, b"/s d\r")
        terminal.wait(0)
        owner = View(journal.parent)
        self.addCleanup(owner.close)
        owner.until("state")
        owner.bind()
        self.assertEqual(queue_page(owner)["entries"], [])
        self.assertEqual(owner.states[-1]["update_resume_v1"], released)
        projected = self.protected_turns(owner, journal, receipt["seq"], request, sealed=cut)
        self.assertEqual(projected["type"], "protected_turns_page", projected)
        self.assertEqual([row["text"] for row in projected["rows"]].count(entry["text"]), 1)
        self.assertEqual(len(view.fixture_provider.requests), 2)

        followup = owner.direct_request("explicit follow-up after release", read_boundary(journal))
        owner.send(**followup)
        result = owner.result(followup["id"])
        self.assertEqual(result["status"], "committed", result)
        self.completed(owner, result["seq"])
        self.assertEqual(owner.states[-1]["update_resume_v1"], released)
        self.assertEqual(len(view.fixture_provider.requests), 3)
        self.stop_managed(owner)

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

    def test_selectable_lead_prepares_cold_after_login_replacement(self):
        def respond(provider, _wire, sequence):
            self.assertEqual(sequence, 1)
            return provider.response_body(sequence, "synthetic completion " + provider.credential)

        view, journal, _, _, _, request, prompt, _, _ = self.launch(
            "selectable", mixed=True, tagged_login=True, respond_with=respond)
        initial = view.result(view.submit(prompt, request=request))
        self.assertEqual(initial["status"], "committed")
        self.completed(view, initial["seq"])
        bound = read_boundary(journal)
        index = journal.with_name("history.idx")
        original = journal.read_bytes(), index.read_bytes()
        before = self.protected_turns(view, journal, initial["seq"], request)
        self.assertEqual(before["type"], "protected_turns_page")
        self.assertEqual(before["page_watermark"], bound)
        self.assertEqual(len(before["proofs"]), 1)
        self.assertTrue([row["text"] for row in before["rows"]] ==
                        [prompt, "synthetic completion <redacted:secret>"])

        root = journal.parents[3]
        auth = root / "auth"
        login = auth / "codex.chatgpt.json"

        def replace_login(account="fixture-account"):
            replacement = auth / "synthetic-replacement"
            replacement.write_text(json.dumps({
                "kind": "chatgpt", "base_url": "https://chatgpt.com/backend-api/codex",
                "access_token": "fixture-renewed-access", "refresh_token": "fixture-renewed-refresh",
                "account_id": account, "expires_at_ms": int(time.time() * 1000) + 3600000,
            }))
            replacement.chmod(0o600)
            os.setxattr(replacement, "user.snajpagent.auth-revision", uuid.uuid4().hex.encode())
            replacement.replace(login)

        def refused(watermark=bound):
            reply = self.prepare_resume(view, journal, watermark)
            self.assertEqual(reply["status"], "rejected")
            self.assertNotIn("auth_revision", reply)
            self.assertTrue((journal.read_bytes(), index.read_bytes()) == original)

        with self.subTest(source="other account"):
            replace_login("fixture-other-account")
            refused()
        with self.subTest(source="missing login"):
            login.unlink()
            refused()
        with self.subTest(source="other directory"):
            old = root / "original-auth"
            auth.rename(old)
            auth.mkdir(mode=0o700)
            replace_login()
            refused()
            login.unlink()
            auth.rmdir()
            old.rename(auth)
        replace_login()
        with self.subTest(source="missing revision"):
            os.removexattr(login, "user.snajpagent.auth-revision")
            refused()
            replace_login()
        with self.subTest(source="changed gateway"):
            key = root / "gateway.key"
            key.write_text("synthetic changed gateway\n")
            refused()
            key.write_text(view.fixture_provider.credential + "\n")
        with self.subTest(source="stale cut"):
            refused(dict(bound, seq=bound["seq"] - 1))
        with self.subTest(source="pending draft"):
            draft = view.draft()
            view.replace_draft(draft["revision"], "retained fixture draft")
            refused()
            draft = view.draft()
            self.assertEqual(draft["text"], "retained fixture draft")
            view.replace_draft(draft["revision"], "", edit=2)

        self.assertTrue(self.protected_turns(view, journal, initial["seq"], request) == before)
        seal = uuid.uuid4().hex
        expected = dict(generation=view.generation, session=journal.parent.name,
                        instance=view.capabilities["instance"], watermark=bound)
        view.send(type="prepare_shutdown", id=seal, **expected)
        view.until("result", lambda row: row["id"] == seal and row["status"] == "pending")

        observer = View(journal.parent)
        self.addCleanup(observer.close)
        deadline = time.monotonic() + 5
        while time.monotonic() < deadline:
            receipt = observer.receipt(seal)
            if receipt["status"] != "pending":
                break
            time.sleep(.02)
        else:
            self.fail("shutdown preparation did not settle")
        view.close()
        recovered = View(journal.parent)
        self.addCleanup(recovered.close)
        self.assertEqual(recovered.capabilities["instance"], expected["instance"])
        self.assertEqual(recovered.receipt(seal), receipt)
        self.assertEqual(receipt["status"], "prepared", receipt.get("event"))
        self.assertEqual(receipt, {
            "type": "result", "id": seal, "status": "prepared", "operation": "prepare_shutdown",
            "expected": expected, "draft_cleared": 0, "watermark": bound, "direct_covered": False,
            "initial_seq": initial["seq"], "initial_request_id": request,
        })
        view.fixture_frontend.close()
        self.assertTrue(select.select([view.fixture_pidfd], [], [], 5)[0])
        self.assertTrue((journal.read_bytes(), index.read_bytes()) == original)
        self.assertTrue(self.protected_turns(view, journal, initial["seq"], request) == before)
        self.assertEqual(len(view.fixture_provider.requests), 1)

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
