#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Verify passive export of a single fully protected exchange."""
import fcntl
import hashlib
import json
import os
import stat
import subprocess
import sys
import tempfile
import unittest
import uuid
from pathlib import Path

import test_history_helper as history
from store_history import read_boundary, read_events
from test_provider_https import event
from test_session_view import BINARY
from tmux_terminal import FakeResponses


SECRET = "synthetic-snapshot-key"
PROMPT = "Question <α> with spaces\nSecond line"
ANSWER = "Answer <β>\n\tExact text  ☃"
INVALID = {"type": "error", "code": "invalid"}


def hold(reason):
    return {"type": "coverage_hold", "reason": reason, "rows": []}


def digest(text):
    return hashlib.sha256(text.encode()).hexdigest()


@unittest.skipUnless(sys.platform == "linux", "private managed startup requires Linux")
class SnapshotTests(unittest.TestCase):
    managed_new_frontend = history.ProtectedHistoryTests.managed_new_frontend
    managed_new_observer = history.ProtectedHistoryTests.managed_new_observer
    close_new_frontend = staticmethod(history.ProtectedHistoryTests.close_new_frontend)
    terminate_fixture_owner = staticmethod(history.ProtectedHistoryTests.terminate_fixture_owner)
    file_identity = staticmethod(history.ProtectedHistoryTests.file_identity)
    wait_event = history.ProtectedHistoryTests.wait_event
    wait_terminal = history.ProtectedHistoryTests.wait_terminal
    stop_managed = history.ProtectedHistoryTests.stop_managed

    def exchange(self, prompt=PROMPT, answer=ANSWER, refusal=False):
        scratch = tempfile.TemporaryDirectory(prefix="snag-snapshot-")
        self.addCleanup(scratch.cleanup)
        self.root = Path(scratch.name).resolve()
        self.dotdir = self.root / "state"
        authdir = self.root / "auth"
        self.authdir = authdir
        for directory in (self.dotdir, authdir):
            directory.mkdir(mode=0o700)
        key = self.root / "key"
        key.write_text(SECRET + "\n")
        key.chmod(0o600)

        provider = FakeResponses(credential=SECRET)
        self.addCleanup(provider.close)

        def respond(handler, request, sequence):
            assert sequence == 1 and provider.latest_user(request) == prompt
            if refusal:
                body = event("response.created", response={
                    "id": "fixture-1", "status": "in_progress", "output": [],
                })
                body += event("response.completed", response={
                    "id": "fixture-1", "status": "completed", "output": [{
                        "id": "message", "type": "message", "status": "completed",
                        "role": "assistant", "phase": "final_answer",
                        "content": [{"type": "refusal", "refusal": answer}],
                    }],
                })
            else:
                body = history.ProtectedHistoryTests.snapshot_response(sequence, answer, "plain")
            provider.reply(handler, body, close_header=True)

        provider.runtime_handler = respond
        label = ("{provider}/{model}/{effort}{chat: CHAT>}"
                 "{rollout-idle: READY>}{rollout-active: BUSY>}")
        text = f"""[agent]
provider = codex-lb
model = host-model
reasoning_effort = medium
auto_update = false
read_agents_md = false
[provider codex-lb]
auth = api_key
base_url = http://127.0.0.1:{provider.port}/v1
api_key = {key}
exact_token_count = false
native_compaction = false
auto_compact_input_tokens = 0
[ui]
color = never
prompt = {label}
"""
        configuration = self.root / "frozen.ini"
        configuration.write_text(text)
        configuration.chmod(0o600)
        self.configuration = configuration
        self.configuration_text = text
        request = uuid.uuid4().hex
        sid, front, master = self.managed_new_frontend(self.root, [
            "--internal-managed-new-v1", "--dotdir", str(self.dotdir), "--config",
            str(configuration), "--auth-dir", str(authdir), "--name", "Snapshot fixture",
            "--config-sha256", digest(text), "--initial-sha256", digest(request + digest(prompt)),
        ])
        self.session = sid
        directory = self.dotdir / "sessions" / sid
        self.journal = directory / "journal.bin"
        observer = self.managed_new_observer(directory, front)
        self.wait_terminal(master.fileno(), b"READY>")
        master.close()
        front.wait(timeout=8)
        owner = history.View(directory)
        self.addCleanup(owner.close)
        self.assertEqual(owner.capabilities["instance"], observer.capabilities["instance"])
        owner.bind()

        result = owner.result(owner.submit(prompt, request=request))
        self.assertEqual((result["status"], result["event"]), ("committed", "input_received"))
        self.closed = self.wait_event(self.journal, "turn_completed")
        state = owner.until("state", lambda message: not message["state"]["active"] and
                            message["state"]["seq"] == self.closed["seq"])["state"]
        self.assertEqual(state["managed_new_off_v1"], 1)
        self.assertEqual(state["active_goal_count"], 0)
        bound = read_boundary(self.journal)
        self.assertEqual(bound["seq"], self.closed["seq"])
        self.assertEqual(bound["end"], self.journal.stat().st_size)
        self.scope = {"watermark": bound, "first": 1, "last": bound["seq"],
                      "instance": owner.capabilities["instance"],
                      "initial": {"seq": result["seq"], "id": request},
                      "directory": self.file_identity(directory),
                      "journal": self.file_identity(self.journal)}
        self.owner, self.provider = owner, provider
        self.before = self.inventory()

    def inventory(self):
        entries = {}
        for path in self.dotdir.rglob("*"):
            info = path.lstat()
            data = path.read_bytes() if stat.S_ISREG(info.st_mode) else None
            entries[path] = (info.st_ino, info.st_mode, data)
        return entries

    def replies(self, *requests, binary=BINARY, session=None, dotdir=None):
        frames = [json.dumps(request, separators=(",", ":")).encode() + b"\n"
                  for request in requests]
        self.assertTrue(all(len(frame) <= (768 if "fork" in request else 512)
                            for frame, request in zip(frames, requests)))
        child = subprocess.run([str(binary), "--internal-history-v1", str(dotdir or self.dotdir),
                                session or self.session, "protected"], input=b"".join(frames),
                               capture_output=True, timeout=15, cwd=self.root,
                               env={"HOME": str(self.root)})
        self.assertEqual(child.returncode, 0)
        self.assertNotIn(SECRET.encode(), child.stdout + child.stderr)
        lines = child.stdout.splitlines(keepends=True)
        self.assertEqual(len(lines), len(requests) + 1)
        self.assertTrue(all(len(line) <= 512 * 1024 and line.endswith(b"\n") for line in lines))
        self.assertEqual(json.loads(lines[0]),
                         {"type": "protected_ready", "session": session or self.session})
        return [json.loads(line) for line in lines[1:]]

    def assert_no_effect(self):
        receipt = self.owner.receipt(self.scope["initial"]["id"])
        self.assertEqual((receipt["status"], receipt["seq"]),
                         ("committed", self.scope["initial"]["seq"]))
        current = self.inventory()
        self.assertEqual(current.keys(), self.before.keys())
        self.assertTrue(current == self.before, "snapshot changed the source")
        self.assertEqual(len(self.provider.requests), 1)
        self.assertEqual(self.provider.catalog_requests, [])

    def test_exact_exchange(self):
        self.exchange()
        snapshot = dict(self.scope, snapshot=1)
        direct = dict(self.scope, direct=2)
        pairs = history.ProtectedHistoryTests.pair_request(self.scope, self.scope["watermark"])
        older, exported, newer, direct_page, pairs_page = self.replies(
            self.scope, snapshot, self.scope, direct, pairs)
        self.assertEqual(older["type"], "protected_initial_page")
        self.assertEqual(exported, dict(older, type="protected_snapshot"))
        self.assertEqual(newer, older)
        echoed = {key: value for key, value in self.scope.items() if key != "instance"}
        self.assertEqual({key: exported[key] for key in echoed}, echoed)
        self.assertEqual(exported["session"], self.session)
        self.assertEqual(set(exported), set(echoed) | {"type", "session", "proof", "rows"})
        proof = exported["proof"]
        terminal = next(row for row in read_events(self.journal) if row["type"] == "response_completed")
        finish = self.closed["data"]
        self.assertEqual(proof["turn"], finish["turn_id"])
        self.assertEqual(proof["response"], finish["final_response_id"])
        self.assertEqual(proof["instance"], self.scope["instance"])
        self.assertEqual(proof["policy"], 1)
        self.assertEqual(proof["terminal"]["seq"], terminal["seq"])
        self.assertEqual(proof["receipt"]["seq"], terminal["seq"] + 1)
        self.assertLess(proof["receipt"]["end"], self.scope["watermark"]["end"])
        rows = [
            {"id": f"event/{self.scope['initial']['seq']}/input_received",
             "role": "user", "text": PROMPT},
            {"id": f"{finish['final_response_id']}/0", "role": "assistant", "text": ANSWER},
        ]
        self.assertEqual(exported["rows"], rows)
        self.assertEqual(direct_page["type"], "protected_direct_page")
        self.assertEqual(pairs_page["type"], "protected_pairs_page")
        self.assertEqual(direct_page["rows"], rows)
        self.assertEqual(pairs_page["rows"], rows)

        receipt = proof["receipt"]
        bound = self.scope["watermark"]
        attempts = [
            dict(snapshot, instance="0" * 32),
            dict(snapshot, initial=dict(snapshot["initial"], id="0" * 32)),
            dict(snapshot, directory=dict(snapshot["directory"], ino="1")),
            dict(snapshot, journal=dict(snapshot["journal"], ino="1")),
            dict(snapshot, watermark=dict(bound, sha256="0" * 64)),
            dict(snapshot, watermark=receipt, last=receipt["seq"]),
        ]
        denied = self.replies(*attempts, dict(snapshot, snapshot=True),
                              dict(snapshot, snapshot=1.0), dict(snapshot, snapshot=2),
                              dict(snapshot, direct=2), dict(pairs, snapshot=1), snapshot)
        self.assertEqual(denied, [hold("contradiction")] * 6 + [INVALID] * 5 + [exported])
        predecessor = os.getenv("SNAG_TEST_HISTORY_SNAPSHOT_PREDECESSOR")
        if predecessor:
            self.assertEqual(self.replies(self.scope, snapshot, binary=Path(predecessor)),
                             [older, INVALID])
        self.assert_no_effect()
        self.stop_managed(self.owner)

    def test_stale_extent_keeps_the_old_display_page(self):
        self.exchange()
        older, = self.replies(self.scope)
        self.stop_managed(self.owner)
        self.assertEqual(self.journal.read_bytes(), self.before[self.journal][2])
        with self.journal.open("ab") as journal:
            journal.write(b"synthetic incomplete suffix")
        advanced = self.inventory()
        self.assertEqual(self.replies(dict(self.scope, snapshot=1), self.scope),
                         [hold("contradiction"), older])
        self.assertTrue(self.inventory() == advanced, "snapshot changed the source")
        self.assertEqual(len(self.provider.requests), 1)

    def test_covered_display_previews_that_cannot_be_exported(self):
        for label, prompt, answer, refusal in (
            ("masked user", PROMPT + " " + SECRET, ANSWER, False),
            ("masked assistant", PROMPT, ANSWER + " " + SECRET, False),
            ("clipped assistant", PROMPT, "x" * (16 * 1024 + 1), False),
            ("converted assistant", PROMPT, ANSWER + "\x1b?", False),
            ("refusal", PROMPT, "Synthetic refusal", True),
        ):
            with self.subTest(case=label):
                self.exchange(prompt, answer, refusal)
                display, snapshot = self.replies(self.scope, dict(self.scope, snapshot=1))
                self.assertEqual(display["type"], "protected_initial_page")
                self.assertEqual(snapshot, hold("unsupported"))
                self.assert_no_effect()
                self.stop_managed(self.owner)

    def test_fork_seed_and_first_child_turn(self):
        self.exchange()
        passive = history.View(self.journal.parent)
        self.addCleanup(passive.close)
        self.assertIn("snapshot_ready", passive.capabilities["features"])
        scope = {key: self.scope[key] for key in ("watermark", "instance")}
        passive.send(type="snapshot_ready", session=self.session, **scope)
        ready = passive.until("snapshot_ready")
        self.assertEqual(ready, {"type": "snapshot_ready", "status": "ok",
                                "session": self.session, **scope})
        passive.send(type="snapshot_ready", session=self.session,
                     instance=self.scope["instance"],
                     watermark=dict(self.scope["watermark"], sha256="0" * 64))
        self.assertEqual(passive.until("snapshot_ready"),
                         {"type": "snapshot_ready", "status": "conflict"})

        snapshot, = self.replies(dict(self.scope, snapshot=1))
        self.assertEqual(snapshot["rows"], [
            {"id": f"event/{self.scope['initial']['seq']}/input_received",
             "role": "user", "text": PROMPT},
            {"id": self.closed["data"]["final_response_id"] + "/0",
             "role": "assistant", "text": ANSWER},
        ])
        operation = uuid.uuid4().hex
        child_id = uuid.uuid4().hex
        seed = {"version": 1, "child": child_id, "source": self.session,
                "watermark": self.scope["watermark"], "operation": operation,
                "user": snapshot["rows"][0]["text"],
                "assistant": snapshot["rows"][1]["text"]}
        child_dotdir = self.root / "child"
        child_dotdir.mkdir(mode=0o700)

        def launch(payload, *, unsealed=False, substituted=False, rejected=False):
            encoded = json.dumps(payload, ensure_ascii=False, separators=(",", ":")).encode()
            fork_sha256 = "0" * 64 if substituted else hashlib.sha256(encoded).hexdigest()
            seed_fd = os.memfd_create("snajpagent-fork", os.MFD_ALLOW_SEALING)
            try:
                self.assertEqual(os.write(seed_fd, encoded), len(encoded))
                self.assertEqual(os.lseek(seed_fd, 0, os.SEEK_SET), 0)
                if not unsealed:
                    seals = (fcntl.F_SEAL_SEAL | fcntl.F_SEAL_SHRINK |
                             fcntl.F_SEAL_GROW | fcntl.F_SEAL_WRITE)
                    fcntl.fcntl(seed_fd, fcntl.F_ADD_SEALS, seals)
                return self.managed_new_frontend(self.root, [
                    "--internal-managed-new-v1", "--dotdir", str(child_dotdir), "--config",
                    str(self.configuration), "--auth-dir", str(self.authdir),
                    "--name", "Fork child", "--config-sha256", digest(self.configuration_text),
                    "--fork-sha256", fork_sha256,
                ], auxiliary_fd=seed_fd, expected_failure=rejected)
            finally:
                os.close(seed_fd)

        for payload, options in ((seed, {"unsealed": True}), (seed, {"substituted": True}),
                                 (dict(seed, assistant=SECRET), {})):
            self.assertIsNone(launch(payload, rejected=True, **options))
            self.assertFalse((child_dotdir / "sessions" / child_id).exists())
        self.assert_no_effect()

        sid, front, master = launch(seed)
        self.assertEqual(sid, child_id)
        directory = child_dotdir / "sessions" / sid
        journal = directory / "journal.bin"
        observer = self.managed_new_observer(directory, front)
        self.assertNotIn("snapshot_ready", observer.capabilities["features"])
        terminal = self.wait_terminal(master.fileno(), b"READY>")
        self.assertIn(b"inherited exchange", terminal)
        for line in (PROMPT + "\n" + ANSWER).splitlines():
            self.assertIn(line.strip().encode(), terminal)
        master.close()
        front.wait(timeout=8)
        child = history.View(directory)
        self.addCleanup(child.close)
        self.assertEqual(child.capabilities["instance"], observer.capabilities["instance"])
        child.bind()
        self.assertEqual(len(self.provider.requests), 1)

        events = read_events(journal)
        self.assertEqual([row["type"] for row in events[:3]],
                         ["session_created", "session_forked", "session_named"])
        forked = events[1]
        self.assertEqual(forked["seq"], 2)
        self.assertEqual({key: forked["data"][key] for key in seed}, seed)
        framed = b"".join(len(value.encode()).to_bytes(8, "big") + value.encode()
                          for value in ("user", PROMPT, "assistant", ANSWER))
        self.assertEqual(forked["data"]["snapshot_sha256"], hashlib.sha256(framed).hexdigest())
        fork_scope = {key: forked["data"][key]
                      for key in ("source", "watermark", "operation", "snapshot_sha256")}
        bound = read_boundary(journal)
        request = {"watermark": bound, "instance": child.capabilities["instance"],
                   "fork": fork_scope, "directory": self.file_identity(directory),
                   "journal": self.file_identity(journal), "through": bound["seq"], "before": 0}
        seed_page, = self.replies(request, session=sid, dotdir=child_dotdir)
        cold_seed_page, = self.replies(request, session=sid, dotdir=child_dotdir)
        self.assertEqual(cold_seed_page, seed_page)
        self.assertEqual(seed_page["type"], "protected_pairs_page", seed_page.get("reason"))
        self.assertEqual(seed_page["request"], request)
        self.assertEqual(seed_page["page_watermark"], bound)
        self.assertEqual(seed_page["proofs"], [{"fork": 1, "seq": 2,
            **{key: forked["data"][key]
               for key in ("request_id", "turn_id", "response_id", "item_id")}}])
        self.assertEqual(seed_page["rows"], [
            {"id": f"fork/{forked['data']['request_id']}/user", "role": "user", "text": PROMPT},
            {"id": f"fork/{forked['data']['item_id']}/assistant", "role": "assistant",
             "text": ANSWER},
        ])
        self.assertFalse(seed_page["more"])
        self.assertEqual(seed_page["next_before"], 0)
        predecessor = os.getenv("SNAG_TEST_HISTORY_SNAPSHOT_PREDECESSOR")
        if predecessor:
            self.assertEqual(self.replies(request, binary=Path(predecessor), session=sid, dotdir=child_dotdir),
                             [INVALID])

        follow_prompt = "Child-only follow-up"
        follow_answer = "Child-only answer"

        def respond_child(handler, provider_request, sequence):
            self.assertEqual(sequence, 2)
            self.assertEqual(self.provider.latest_user(provider_request), follow_prompt)
            visible = [(item["role"], item.get("content")) for item in provider_request["input"]
                       if item.get("role") in ("user", "assistant")]
            self.assertEqual([item for item in visible if item[1] in (PROMPT, ANSWER, follow_prompt)],
                             [("user", PROMPT), ("assistant", ANSWER), ("user", follow_prompt)])
            self.provider.reply(handler,
                history.ProtectedHistoryTests.snapshot_response(sequence, follow_answer, "plain"),
                close_header=True)

        self.provider.runtime_handler = respond_child
        stale = child.direct_request(follow_prompt, dict(bound, sha256="0" * 64))
        child.send(**stale)
        self.assertEqual(child.result(stale["id"])["status"], "rejected")
        self.assertEqual(len(self.provider.requests), 1)
        self.assertEqual(read_boundary(journal), bound)
        admitted = child.direct_request(follow_prompt, bound)
        child.send(**admitted)
        result = child.result(admitted["id"])
        self.assertEqual((result["status"], result["event"]), ("committed", "input_received"))
        close = self.wait_event(journal, "turn_completed")
        state = child.until("state", lambda message:
                            not message["state"]["active"] and
                            message["state"]["seq"] == close["seq"])["state"]
        self.assertEqual(state["active_goal_count"], 0)
        final = read_boundary(journal)
        page_request = dict(request, watermark=final, through=final["seq"])
        page, = self.replies(page_request, session=sid, dotdir=child_dotdir)
        cold_page, = self.replies(page_request, session=sid, dotdir=child_dotdir)
        self.assertEqual(cold_page, page)
        self.assertEqual(page["type"], "protected_pairs_page", page.get("reason"))
        self.assertEqual(page["rows"][:2], seed_page["rows"])
        self.assertEqual(page["proofs"][:1], seed_page["proofs"])
        self.assertEqual(page["rows"][2:], [
            {"id": f"event/{result['seq']}/input_received", "role": "user",
             "text": follow_prompt},
            {"id": page["proofs"][1]["response"] + "/0", "role": "assistant",
             "text": follow_answer},
        ])
        self.assertFalse(page["more"])
        self.assertEqual(page["next_before"], 0)
        self.assertEqual(len(self.provider.requests), 2)
        receipt = self.owner.receipt(self.scope["initial"]["id"])
        self.assertEqual((receipt["status"], receipt["seq"]),
                         ("committed", self.scope["initial"]["seq"]))
        self.stop_managed(child)
        self.stop_managed(self.owner)


if __name__ == "__main__":
    unittest.main()
