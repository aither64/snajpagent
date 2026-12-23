#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Exercise held managed startup and its peer History anchor."""

import fcntl
import hashlib
import json
import os
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import unittest
import uuid
from pathlib import Path

import test_history_helper as history
import test_managed_irc as irc
from test_session_view import BINARY, View
from tmux_terminal import FakeResponses, is_summary_request


def sha256(data):
    return hashlib.sha256(data).hexdigest()


@unittest.skipUnless(sys.platform == "linux", "managed startup requires Linux VM")
class ManagedStartupTests(unittest.TestCase):
    pair = irc.ManagedIRCTests.pair
    reply = irc.ManagedIRCTests.reply
    prepare_resume = irc.ManagedIRCTests.prepare_resume
    managed_new_observer = history.ProtectedHistoryTests.managed_new_observer
    managed_new_frontend = history.ProtectedHistoryTests.managed_new_frontend
    close_new_frontend = staticmethod(history.ProtectedHistoryTests.close_new_frontend)
    terminate_fixture_owner = staticmethod(history.ProtectedHistoryTests.terminate_fixture_owner)

    def launch(self, name, *, peer=False, root=None, resume=None, context=None, refused=False,
               provider_options="", prompt="actual fixture user task", environment=None,
               auth_dir=None, goal_policy=False, irc_v2=True, fixed_primary=False, fork=None,
               update_operation=None, context_recovery=None, released_instance=None):
        provider = None
        if root is None:
            temporary = tempfile.TemporaryDirectory(prefix="sjstartup-")
            self.addCleanup(temporary.cleanup)
            root = Path(temporary.name).resolve()
            for entry in ("state", "auth"):
                (root / entry).mkdir(mode=0o700)
            provider = FakeResponses()
            self.addCleanup(provider.close)
            (root / "gateway.key").write_text(provider.credential + "\n")
            (root / "gateway.key").chmod(0o600)
            config = f"""[agent]
provider = gateway
model = host-model
reasoning_effort = medium
auto_update = false
read_agents_md = false
[provider gateway]
auth = api_key
base_url = http://127.0.0.1:{provider.port}/v1
api_key = {root / 'gateway.key'}
exact_token_count = false
{provider_options}[irc]
room_name = team
model_nick = {name}
operator_nick = operator_{name}
"""
            (root / "frozen.ini").write_text(config)
            (root / "frozen.ini").chmod(0o600)
        config = root / "frozen.ini"
        request = uuid.uuid4().hex
        session = ["--name", name]
        seed_fd = None
        if context_recovery:
            sid, cut, operation, predecessor = context_recovery
            session = ["--recover-context-v1", sid]
            startup = ["--recovery-cut", cut, "--recovery-operation", operation,
                       "--recovery-predecessor", predecessor]
        elif resume:
            session = ["--resume", resume[0]]
            startup = ["--resume-cut", resume[1]]
            if update_operation is not None:
                startup.extend(("--update-resume", update_operation))
            if released_instance is not None:
                startup.extend(("--released-recovery-v1", released_instance))
        elif fork:
            data = json.dumps(fork, separators=(",", ":")).encode()
            seed_fd = os.memfd_create("managed-role-seed", os.MFD_ALLOW_SEALING)
            os.write(seed_fd, data)
            os.lseek(seed_fd, 0, os.SEEK_SET)
            fcntl.fcntl(seed_fd, fcntl.F_ADD_SEALS,
                        fcntl.F_SEAL_SEAL | fcntl.F_SEAL_SHRINK |
                        fcntl.F_SEAL_GROW | fcntl.F_SEAL_WRITE)
            startup = ["--fork-sha256", sha256(data), "--fork-address", name]
        elif peer:
            startup = ["--peer"]
        else:
            startup = ["--initial-sha256", sha256((request + sha256(prompt.encode())).encode())]
        if context is None:
            context = json.dumps(dict(v=1, type="host_context",
                                      instructions=f"Scope for fixture role {name}.")).encode()
        context_tx, context_rx = self.pair(socket.SOCK_SEQPACKET)
        control, child_control = self.pair(socket.SOCK_SEQPACKET)
        for endpoint in (context_tx, context_rx, control, child_control):
            endpoint.setsockopt(socket.SOL_SOCKET, socket.SO_PASSCRED, 1)
        context_tx.sendall(context)
        args = ["--internal-managed-new-v1", "--dotdir", str(root / "state"),
                "--config", str(config), "--auth-dir", str(auth_dir or root / "auth"), *session,
                "--config-sha256", sha256(config.read_bytes()), *startup]
        if fixed_primary:
            args.append("--allow-fixed-primary-selection")
        if goal_policy:
            args.append("--goal-policy-v1")
        if irc_v2:
            args.extend(["--host-context-v1", sha256(context), "--irc-control-v2"])
        else:
            args.append("--irc-control-v1")
        try:
            launched = self.managed_new_frontend(root, args,
                auxiliary_fd=context_rx.fileno() if irc_v2 else None,
                irc_fd=child_control.fileno(), expected_failure=refused, environment=environment,
                seed_fd=seed_fd)
        finally:
            if seed_fd is not None:
                os.close(seed_fd)
        context_rx.close()
        child_control.close()
        if refused:
            return None
        if irc_v2:
            self.assertEqual(context_tx.recv(1), b"")
        sid, front, master = launched
        journal = root / "state" / "sessions" / sid / "journal.bin"
        observer = self.managed_new_observer(journal.parent, front)
        observer.until("state")
        master.close()
        front.wait(8)
        view = View(journal.parent)
        self.addCleanup(view.close)
        view.fixture_frontend = front
        view.fixture_pidfd = observer.fixture_pidfd
        view.fixture_provider = provider
        self.assertEqual(view.capabilities["instance"], observer.capabilities["instance"])
        view.until("state")
        view.bind()
        ids = (sid.encode(), view.capabilities["instance"].encode())
        creds = struct.unpack("3i", view.peer.getsockopt(socket.SOL_SOCKET, socket.SO_PEERCRED, 12))
        self.assertEqual(self.reply(control, creds),
                         (2 if irc_v2 else 1, irc.REGISTER, 0, *ids, 0, bytes(256), 0, 0, 0, 0))
        return view, journal, control, creds, ids, request, prompt, provider

    def peer_history(self, view, journal, startup, watermark, sealed=None, *, fork=None):
        identify = history.ProtectedHistoryTests.file_identity
        scope = dict(watermark=watermark, through=watermark["seq"], before=0, turns=1,
                     instance=view.capabilities["instance"],
                     directory=identify(journal.parent), journal=identify(journal))
        if fork:
            scope["fork"] = fork
        else:
            scope["startup"] = startup
        if sealed is not None:
            scope["sealed"] = sealed
        root = journal.parents[3]
        helper = subprocess.run(
            [str(BINARY), "--internal-history-v1", str(root / "state"), journal.parent.name,
             "protected"], input=json.dumps(scope).encode() + b"\n", capture_output=True,
            timeout=10, cwd=root, env={"HOME": str(root)})
        self.assertEqual(helper.returncode, 0, helper.stderr)
        ready, page = map(json.loads, helper.stdout.splitlines())
        self.assertEqual(ready, {"type": "protected_ready", "session": journal.parent.name})
        return page

    def test_idle_peer_history_and_resume(self):
        peer = self.launch("idle", peer=True)
        view, journal, _, _, _, _, _, provider = peer
        state = view.states[-1]
        startup = state["startup"]
        watermark = {key: state[key] for key in ("seq", "end", "sha256")}
        self.assertEqual(set(startup), {"seq", "end", "sha256", "context_sha256"})
        self.assertEqual(startup["seq"], 1)
        self.assertLess(startup["end"], watermark["end"])
        self.assertEqual(view.result(view.submit("premature peer work"))["status"], "rejected")
        self.assertFalse(provider.requests)
        page = self.peer_history(view, journal, startup, watermark)
        self.assertEqual((page["type"], page["rows"], page["proofs"], page["more"]),
                         ("protected_turns_page", [], [], False))
        wrong = {**startup, "sha256": "0" * 64}
        self.assertEqual(self.peer_history(view, journal, wrong, watermark)["type"],
                         "coverage_hold")
        restored, *_ = self.resume_peer("idle", peer, watermark, check_mismatch=True)
        self.assertNotEqual(view.capabilities["instance"], restored.capabilities["instance"])
        self.assertEqual(restored.states[-1]["startup"], startup)
        self.assertEqual(self.peer_history(restored, journal, startup, watermark,
                                         sealed=watermark)["type"], "protected_turns_page")
        self.assertFalse(provider.requests)

    def resume_peer(self, name, peer, watermark, *, check_mismatch=False, update_operation=None):
        view, journal, _, _, _, _, _, provider = peer
        startup = view.states[-1]["startup"]
        prepared = self.prepare_resume(view, journal, watermark)
        self.assertEqual(prepared["status"], "prepared", prepared)
        self.assertEqual(prepared["startup"], startup)
        self.assertIs(prepared["direct_covered"], True)
        self.assertNotIn("initial_seq", prepared)
        self.assertNotIn("initial_request_id", prepared)
        view.fixture_frontend.close()
        files = [path.stat() for path in (journal.parent, journal.with_name("lock"), journal)]
        cut = ":".join(str(value) for info in files for value in (info.st_dev, info.st_ino))
        cut += ":{seq}:{end}:{sha256}".format(**watermark)
        cut += ":peer:{end}:{sha256}:{context_sha256}".format(**startup)
        resume = (journal.parent.name, cut)
        root = journal.parents[3]
        if check_mismatch:
            changed = b'{"v":1,"type":"host_context","instructions":"different"}'
            self.launch(name, root=root, resume=resume, context=changed, refused=True)
        restored = self.launch(name, root=root, resume=resume, update_operation=update_operation)
        return (*restored[:-1], provider)

    def test_update_peer_remains_held_through_room_run(self):
        self.check_update_peer(extra_bytes=False)

    def test_update_peer_rejects_unverified_membership_suffix(self):
        self.check_update_peer(extra_bytes=True)

    def test_update_peer_refuses_chat_before_release(self):
        self.check_update_peer(chat=True)

    def check_update_peer(self, extra_bytes=False, chat=False):
        import test_managed_team_irc as team

        peer = self.launch("member", peer=True)
        journal = peer[1]
        cut = {key: peer[0].states[-1][key] for key in ("seq", "end", "sha256")}
        original = journal.read_bytes()
        operation = uuid.uuid4().hex
        restored = self.resume_peer("member", peer, cut, update_operation=operation)
        view, _, _, _, _, _, _, provider = restored
        expected = {"session": journal.parent.name, "instance": view.capabilities["instance"],
                    "operation_id": operation, "cut": cut}
        held = {"operation_id": operation, "cut": cut, "status": "held"}

        def release(request_id):
            view.send(type="release_update", id=request_id, generation=view.generation, **expected)
            return view.result(request_id)

        self.assertEqual(view.states[-1]["update_resume_v1"], held)
        self.assertEqual(journal.read_bytes(), original)
        self.assertEqual(release(uuid.uuid4().hex)["status"], "rejected")

        lead = self.launch("lead")
        receipt = lead[0].result(lead[0].submit(lead[6], request=lead[5]))
        self.assertEqual(receipt["event"], "input_received")
        agent, operator = self.pair(), self.pair()
        for owner, side, streams in ((lead, team.HOST, (agent[0], operator[0])),
                                     (restored, team.CLIENT, (agent[1], operator[1]))):
            team.offer_pair(self, owner, side, 1, streams)
            team.command(self, owner, irc.ACTIVATE, side, 1, irc.ACTIVATED)
        lead_route = team.ManagedTeamIRCTests.joined_room(self, lead)
        team.ManagedTeamIRCTests.joined_room(self, restored)
        joining = {**held, "status": "joining"}
        state = view.until("state", lambda message:
            message["state"].get("update_resume_v1") == joining)["state"]
        self.assertGreater(state["seq"], cut["seq"])
        self.assertTrue(journal.read_bytes().startswith(original))
        self.assertEqual(release(uuid.uuid4().hex)["status"], "rejected")
        team.command(self, restored, team.RUN, team.CLIENT, 0, team.RUNNING)

        self.assertEqual(view.result(view.submit("unadmitted peer input"))["status"], "rejected")
        self.assertEqual(view.states[-1]["update_resume_v1"], joining)
        self.assertEqual(provider.requests, [])
        if chat:
            team.command(self, lead, team.RUN, team.HOST, 0, team.RUNNING)
            lead[0].until("state", lambda message: not message["state"]["active"] and
                message["state"].get("last_completed_response", {}).get("seq", 0) > receipt["seq"])
            team.ManagedTeamIRCTests.send_room(self, lead, "fixture nonmembership traffic",
                                               lead_route)
            self.assertEqual(restored[2].recv(1), b"")
            self.assertNotIn(b"fixture nonmembership traffic", journal.read_bytes())
            self.assertEqual(release(operation)["status"], "rejected")
            self.assertEqual(provider.requests, [])
            return
        if extra_bytes:
            joined = journal.read_bytes()
            with journal.open("ab") as tail:
                tail.write(b"fixture-unverified-tail")
            self.assertEqual(release(operation)["status"], "rejected")
            self.assertEqual(view.states[-1]["update_resume_v1"], joining)
            self.assertEqual(journal.read_bytes(), joined + b"fixture-unverified-tail")
            self.assertEqual(provider.requests, [])
            return
        self.assertEqual(release(operation)["status"], "committed")
        view.until("state", lambda message:
            message["state"].get("update_resume_v1") == {**held, "status": "released"})
        self.assertEqual(provider.requests, [])

    def test_lead_commits_initial_input_while_dispatch_is_held(self):
        view, _, control, _, ids, request, prompt, provider = self.launch("lead")
        rejected = view.result(view.submit("different input"))
        self.assertEqual(rejected["status"], "rejected")
        receipt = view.result(view.submit(prompt, request=request))
        self.assertEqual((receipt["status"], receipt["event"]), ("committed", "input_received"))
        self.assertEqual(view.receipt(request), receipt)
        self.assertEqual(view.result(view.submit("second input"))["status"], "rejected")
        control.sendall(irc.RECORD.pack(2, 8, 1, *ids, 0, irc.ENDPOINT, 0, 0, 0, 0))
        self.assertEqual(control.recv(1), b"")
        self.assertFalse(provider.requests)

    def test_context_frame_cannot_publish_host_tools(self):
        invalid = b'{"v":1,"type":"host_context","instructions":"scope","tool":{}}'
        self.launch("invalid", peer=True, context=invalid, refused=True)

    def test_leading_only_profile_refuses_context_owner(self):
        self.launch("incompatible", peer=True, refused=True,
                    provider_options="leading_instructions = true\n")

    def test_context_on_compaction_retry(self):
        for native in (False, True):
            with self.subTest(native=native):
                self.check_context_on_compaction_retry(native)

    def check_context_on_compaction_retry(self, native):
        # Share the joined-room handshake with the binary-only Team fixture.
        import test_managed_team_irc as team

        lead = self.launch("lead", provider_options=f"native_compaction = {str(native).lower()}\n")
        peer = self.launch("peer", peer=True)
        view, _, _, _, _, request, prompt, provider = lead
        role = "Scope for fixture role lead."
        summaries = []
        compacted = threading.Event()

        def compact(handler, wire, sequence=None):
            summaries.append(wire["input"])
            if len(summaries) == 1:
                value = {"error": {"code": "context_length_exceeded",
                                   "message": "fixture compaction overflow"}}
                provider.reply(handler, json.dumps(value).encode(), "application/json", 400)
                return
            if native:
                value = {"object": "response.compaction", "output": [
                    {"type": "compaction", "encrypted_content": "opaque-compact-summary"}]}
                provider.reply(handler, json.dumps(value).encode(), "application/json")
            else:
                provider.reply(handler, provider.response_body(sequence, "retained summary").encode())
            compacted.set()

        def respond(handler, wire, sequence):
            if is_summary_request(wire):
                compact(handler, wire, sequence)
            else:
                provider.reply(handler, provider.response_body(sequence, "normal response").encode())

        provider.runtime_handler = respond
        provider.runtime_compact_handler = compact
        receipt = view.result(view.submit(prompt, request=request))
        self.assertEqual(receipt["event"], "input_received")
        agent, operator = self.pair(), self.pair()
        for owner, side, streams in ((lead, team.HOST, (agent[0], operator[0])),
                                     (peer, team.CLIENT, (agent[1], operator[1]))):
            team.offer_pair(self, owner, side, 1, streams)
            team.command(self, owner, irc.ACTIVATE, side, 1, irc.ACTIVATED)
        for owner, side in ((peer, team.CLIENT), (lead, team.HOST)):
            team.ManagedTeamIRCTests.joined_room(self, owner)
            team.command(self, owner, team.RUN, side, 0, team.RUNNING)

        def finished(after):
            return view.until("state", lambda msg: not msg["state"]["active"] and
                msg["state"].get("last_completed_response", {}).get("seq", 0) > after)["state"]

        state = finished(receipt["seq"])
        for index in range(3):
            receipt = view.result(view.submit(f"Seed {index} " + "x" * (28 * 1024)))
            self.assertEqual(receipt["event"], "input_received")
            state = finished(receipt["seq"])
        compact_request = view.command("/compact")
        if not compacted.wait(8):
            self.fail((len(summaries), view.receipt(compact_request)))
        self.assertEqual(len(summaries), 2)
        self.assertLess(len(json.dumps(summaries[1])), len(json.dumps(summaries[0])))
        for items in summaries:
            self.assertEqual([item.get("role") for item in items if item.get("content") == role],
                             ["developer"])
        view.until("state", lambda msg: msg["state"]["seq"] > state["seq"] + 2 and
                   not msg["state"]["active"])
        receipt = view.result(view.submit("After compaction"))
        finished(receipt["seq"])
        latest = provider.requests[-1]["body"]["input"]
        self.assertEqual([item.get("role") for item in latest if item.get("content") == role],
                         ["developer"])


if __name__ == "__main__":
    unittest.main()
