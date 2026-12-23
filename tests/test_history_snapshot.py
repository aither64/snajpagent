#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Verify passive export of a single fully protected exchange."""
import fcntl
import hashlib
import json
import os
import select
import socket
import stat
import subprocess
import sys
import tempfile
import threading
import unittest
import uuid
from pathlib import Path

import test_history_helper as history
import test_managed_irc as managed_irc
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


def private_digest(annotation):
    return digest("\0".join([str(annotation["visible_bytes"]), *annotation["literals"], ""]))


def dated_pair_rows(journal, proof, rows):
    events = {event["seq"]: event for event in read_events(journal)}
    positions = proof["input"]["seq"], proof["terminal"]["seq"]
    return [dict(row, timestamp=history.event_timestamp(events[seq]))
            for row, seq in zip(rows, positions, strict=True)]


@unittest.skipUnless(sys.platform == "linux", "private managed startup requires Linux")
class SnapshotTests(unittest.TestCase):
    managed_new_frontend = history.ProtectedHistoryTests.managed_new_frontend
    managed_new_observer = history.ProtectedHistoryTests.managed_new_observer
    close_new_frontend = staticmethod(history.ProtectedHistoryTests.close_new_frontend)
    terminate_fixture_owner = staticmethod(history.ProtectedHistoryTests.terminate_fixture_owner)
    file_identity = staticmethod(history.ProtectedHistoryTests.file_identity)
    wait_event = history.ProtectedHistoryTests.wait_event
    wait_terminal = history.ProtectedHistoryTests.wait_terminal
    managed_attach = history.ProtectedHistoryTests.managed_attach
    stop_managed = history.ProtectedHistoryTests.stop_managed

    def file_frontend(self, args):
        packet = managed_irc.ManagedIRCTests.host_definition(self)
        parent, child = socket.socketpair(type=socket.SOCK_SEQPACKET)
        self.addCleanup(parent.close)
        with child:
            for endpoint in (parent, child):
                endpoint.setsockopt(socket.SOL_SOCKET, socket.SO_PASSCRED, 1)
            parent.sendall(packet)
            return self.managed_new_frontend(self.root, [
                *args, "--host-tool-v1", hashlib.sha256(packet).hexdigest(),
            ], auxiliary_fd=child.fileno())

    def exchange(self, prompt=PROMPT, answer=ANSWER, refusal=False, annotation=None, policy=False,
                 selectable=False, file_lane=False):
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
        if selectable:
            text += f"""[provider spare]
auth = api_key
base_url = http://127.0.0.1:{provider.port}/v1
api_key = {key}
exact_token_count = false
"""
        configuration = self.root / "frozen.ini"
        configuration.write_text(text)
        configuration.chmod(0o600)
        self.configuration = configuration
        self.configuration_text = text
        request = uuid.uuid4().hex
        commitment = request + digest(prompt)
        if annotation:
            commitment += private_digest(annotation)
        args = [
            "--internal-managed-new-v1", "--dotdir", str(self.dotdir), "--config",
            str(configuration), "--auth-dir", str(authdir), "--name", "Snapshot fixture",
            "--config-sha256", digest(text), "--initial-sha256", digest(commitment),
            *(["--allow-primary-selection"] if selectable else []),
            *(["--goal-policy-v1"] if policy else []),
        ]
        if file_lane:
            sid, front, master = self.file_frontend(args)
        else:
            sid, front, master = self.managed_new_frontend(self.root, args)
        self.session = sid
        directory = self.dotdir / "sessions" / sid
        self.journal = directory / "journal.bin"
        observer = self.managed_new_observer(directory, front)
        if file_lane:
            self.file_front = front
            self.file_observer = observer
        self.wait_terminal(master.fileno(), b"READY>")
        master.close()
        front.wait(timeout=8)
        owner = history.View(directory)
        self.addCleanup(owner.close)
        self.assertEqual(owner.capabilities["instance"], observer.capabilities["instance"])
        owner.bind()
        initial_state = owner.states[-1] if owner.states else owner.until("state")["state"]
        self.assertNotIn("last_completed_response", initial_state)
        if policy:
            self.install_goal_policy(owner, initial_state, prompt, provider)

        options = {"private_input": annotation} if annotation else {}
        if annotation:
            before = read_boundary(self.journal)
            unannotated = owner.result(owner.submit(prompt))
            self.assertEqual(unannotated["status"], "rejected")
            self.assertEqual(read_boundary(self.journal), before)
            self.assertEqual(provider.requests, [])
        result = owner.result(owner.submit(prompt, request=request, **options))
        self.assertEqual((result["status"], result["event"]), ("committed", "input_received"))
        self.closed = self.wait_event(self.journal, "turn_completed")
        expected_seq = self.closed["seq"] + bool(annotation or file_lane)
        state = owner.until("state", lambda message: not message["state"]["active"] and
                            message["state"]["seq"] == expected_seq)["state"]
        if annotation:
            self.assertEqual(owner.result(owner.submit(prompt, request=request, **options)), result)
            changed = dict(annotation, literals=annotation["literals"][::-1])
            owner.submit(prompt, request=request, private_input=changed)
            self.assertEqual(owner.until("error")["message"], "request ID already used")
        if policy:
            self.assertNotIn("managed_new_off_v1", state)
            self.assertEqual(state["managed_goal_policy_v1"]["phase"], "active")
        else:
            marker = "managed_new_select_v1" if selectable else "managed_new_off_v1"
            self.assertEqual(state[marker], 1)
        self.assertEqual(state["active_goal_count"], 0)
        terminal, = [row for row in read_events(self.journal)
                     if row["type"] == "response_completed"]
        self.assertEqual(state["last_completed_response"], {
            "turn_id": terminal["data"]["turn_id"], "response_id": terminal["data"]["response_id"],
            "seq": terminal["seq"], "provider": "codex-lb", "model": "host-model",
            "effort": "medium", "fallback": False,
        })
        refreshed = history.View(directory)
        try:
            self.assertEqual(refreshed.until("state")["state"]["last_completed_response"],
                             state["last_completed_response"])
        finally:
            refreshed.close()
        bound = read_boundary(self.journal)
        self.assertEqual(bound["seq"], expected_seq)
        self.assertEqual(bound["end"], self.journal.stat().st_size)
        self.scope = {"watermark": bound, "first": 1, "last": bound["seq"],
                      "instance": owner.capabilities["instance"],
                      "initial": {"seq": result["seq"], "id": request},
                      "directory": self.file_identity(directory),
                      "journal": self.file_identity(self.journal)}
        self.owner, self.provider = owner, provider
        self.before = self.inventory()

    def install_goal_policy(self, owner, initial, prompt, provider):
        key = "managed_goal_policy_v1"
        self.assertEqual(initial[key], {"selectable": False, "policy_generation": 0,
                                         "enabled": False, "phase": "active"})
        self.assertIn("goal_policy", owner.capabilities["features"])
        before = read_boundary(self.journal)
        target = {key: owner.capabilities[key] for key in ("session", "instance")}
        target.update(type="goal_policy", generation=owner.generation,
                      goal_set_revision=initial["goal_set_revision"], enabled=True)

        def policy(action, generation):
            request = dict(target, action=action, policy_generation=generation,
                           id=uuid.uuid4().hex)
            owner.send(**request)
            result = owner.result(request["id"])
            self.assertEqual(result["expected"],
                             {k: v for k, v in request.items() if k not in
                              ("type", "generation", "id")})
            return request, result

        _, premature = policy("activate", 0)
        self.assertEqual((premature["status"], premature["event"]), ("rejected", "conflict"))
        hold_request, held = policy("hold", 0)
        self.assertEqual((held["status"], held["event"], held["seq"]), ("committed", "", 0))
        self.assertEqual(held[key]["policy_generation"], 1)
        denied = owner.result(owner.submit(prompt))
        self.assertEqual(denied["status"], "rejected")
        self.assertEqual(provider.requests, [])
        _, installed = policy("install", 1)
        self.assertEqual(installed[key]["phase"], "installed")
        _, active = policy("activate", 1)
        self.assertEqual(active[key]["phase"], "active")
        self.assertTrue(active[key]["enabled"])
        for result in held, installed, active:
            self.assertEqual(result["watermark"], before)
            self.assertEqual(result["draft_cleared"], 0)
        owner.send(**hold_request)
        self.assertEqual(owner.result(hold_request["id"]), held)
        state = next((state for state in reversed(owner.states) if state.get(key) == active[key]),
                     None)
        if state is None:
            state = owner.until("state", lambda row: row["state"].get(key) == active[key])["state"]
        self.assertEqual(state["seq"], before["seq"])
        self.assertEqual(read_boundary(self.journal), before)
        self.assertEqual(provider.requests, [])

    def test_goal_policy_changes_before_initial_submit_without_moving_the_journal(self):
        self.exchange(policy=True)
        self.stop_managed(self.owner)

    def test_scoped_goal_edit_preserves_identity_and_held_work(self):
        self.exchange(policy=True)

        def respond(handler, request, sequence):
            if sequence == 2:
                self.assertIn("Fixture goal wording", json.dumps(request["input"]))
                body = self.provider.function_body(sequence, "block-managed-goal", "update_goal",
                    {"action": "block", "text": "Waiting for a fixture", "wait_for": "operator"})
                self.provider.reply(handler, body.encode(), close_header=True)
            elif sequence == 3:
                body = history.ProtectedHistoryTests.snapshot_response(
                    sequence, "Goal is blocked", "plain")
                self.provider.reply(handler, body, close_header=True)
            else:
                self.fail("unexpected goal dispatch")

        self.provider.runtime_handler = respond

        def mutate(state, action, **fields):
            request = dict(type="goal_mutate", id=uuid.uuid4().hex,
                           generation=self.owner.generation,
                           session=self.owner.capabilities["session"],
                           instance=self.owner.capabilities["instance"],
                           policy_generation=state["managed_goal_policy_v1"]["policy_generation"],
                           goal_set_revision=state["goal_set_revision"], action=action, **fields)
            self.owner.send(**request)
            return request, self.owner.result(request["id"])

        snapshot = self.owner.states[-1]
        create, created = mutate(snapshot, "create", objective="Fixture goal wording")
        self.assertEqual((created["status"], created["event"]), ("committed", "goal_started"))
        self.assertEqual(created["expected"]["objective_sha256"], digest("Fixture goal wording"))
        goal_id = created["goal_id"]
        blocked = self.wait_event(self.journal, "goal_blocked", after=created["seq"])
        completed = self.wait_event(self.journal, "turn_completed", after=blocked["seq"])

        def state_after(seq):
            return self.owner.until("state", lambda row: not row["state"]["active"] and
                                    row["state"]["seq"] >= seq)["state"]

        self.owner.send(**create)
        self.assertEqual(self.owner.result(create["id"]), created)
        latest = next((state for state in reversed(self.owner.states)
                       if not state["active"] and state["seq"] >= completed["seq"]), None)
        latest = latest or state_after(completed["seq"])
        _, stale = mutate(snapshot, "edit", goal_id=goal_id, objective="Stale wording")
        self.assertEqual((stale["status"], stale["event"]), ("rejected", "conflict"))
        _, edit = mutate(latest, "edit", goal_id=goal_id, objective="Revised fixture wording")
        self.assertEqual((edit["status"], edit["event"], edit["goal_id"]),
                         ("committed", "goal_reworded", goal_id))
        latest = dict(latest, goal_set_revision=edit["goal_set_revision"])
        _, noop = mutate(latest, "edit", goal_id=goal_id, objective="Revised fixture wording")
        self.assertEqual((noop["status"], noop["seq"], noop["goal_id"]), ("noop", 0, goal_id))
        _, paused = mutate(latest, "pause", goal_id=goal_id)
        self.assertEqual((paused["status"], paused["goal_id"]), ("committed", goal_id))
        latest = dict(latest, goal_set_revision=paused["goal_set_revision"])
        _, cleared = mutate(latest, "clear", goal_id=goal_id)
        self.assertEqual((cleared["status"], cleared["event"]), ("committed", "goal_cancelled"))
        scope = self.owner.goal_scope(state_after(cleared["seq"]))
        self.assertEqual(scope["goal_set_revision"], cleared["seq"])
        page = self.owner.goal_page(scope)
        self.assertEqual(page["status"], "ok", page)
        self.assertEqual([(row["id"], row["status"], row["turns"], row["revision"])
                          for row in page["goals"]], [(goal_id, "cancelled", 1, 2)])
        self.assertEqual(len(self.provider.requests), 3)
        self.stop_managed(self.owner)

    def test_goal_budget_stops_tools_and_charges_one_wrapup(self):
        self.exchange(policy=True)

        def respond(handler, request, sequence):
            if sequence == 2:
                self.assertTrue(request["tools"])
                body = self.provider.functions_body(sequence, [
                    ("held-call", "update_goal", {"action": "complete"}),
                ], input_tokens=39)
            elif sequence == 3:
                self.assertEqual(request["tools"], [])
                self.assertEqual(request["tool_choice"], "none")
                self.assertLessEqual(request["max_output_tokens"], 512)
                body = self.provider.response_body(sequence, "Budget summary")
            else:
                self.fail("unexpected budget dispatch")
            body = body.replace('"usage":{', '"usage":{"input_tokens_details":{"cached_tokens":0},')
            self.provider.reply(handler, body.encode(), close_header=True)

        self.provider.runtime_handler = respond

        def mutate(state, action, **fields):
            request = dict(type="goal_mutate", id=uuid.uuid4().hex,
                           generation=self.owner.generation,
                           session=self.session, instance=self.owner.capabilities["instance"],
                           policy_generation=state["managed_goal_policy_v1"]["policy_generation"],
                           goal_set_revision=state["goal_set_revision"], action=action, **fields)
            self.owner.send(**request)
            return self.owner.result(request["id"])

        def state_after(seq):
            return self.owner.until("state", lambda row: not row["state"]["active"] and
                                    row["state"]["seq"] >= seq)["state"]

        result = mutate(self.owner.states[-1], "create", objective="Fixture budget goal",
                        token_budget=32)
        self.assertEqual((result["status"], result["event"]), ("committed", "goal_started"))
        self.assertEqual(result["expected"]["token_budget"], 32)
        closed = self.wait_event(self.journal, "turn_completed", after=result["seq"])
        state = state_after(closed["seq"])
        owner = self.owner
        scope = owner.goal_scope(state)
        owner.send(type="goal_read", after=None, accounting=True, **scope)
        page = owner.until("goal_page")
        self.assertEqual(page["status"], "ok", page)
        row, = page["goals"]
        self.assertEqual((row["id"], row["status"], row["token_budget"], row["tokens_used"],
                          row["turns"], row["revision"]),
                         (result["goal_id"], "budget_limited", 32, 42, 1, 1))
        self.assertIsInstance(row["active_ms"], int)
        self.assertEqual(state["active_goal_count"], 0)
        journal = read_events(self.journal)
        self.assertFalse(any(row["type"] == "tool_started" for row in journal))
        skipped, = [row for row in journal if row["type"] == "tool_finished"]
        self.assertEqual(skipped["data"]["result"]["status"], "not_run")
        refused = mutate(state, "resume", goal_id=row["id"])
        self.assertEqual((refused["status"], refused["event"]), ("rejected", "unavailable"))
        edited = mutate(state, "edit", goal_id=row["id"], token_budget=None)
        self.assertEqual((edited["status"], edited["goal_id"]), ("committed", row["id"]))
        current = state_after(edited["seq"])
        owner.send(type="goal_read", after=None, accounting=True, **owner.goal_scope(current))
        after, = owner.until("goal_page")["goals"]
        self.assertEqual(after, dict(row, status="paused", token_budget=None))
        self.assertEqual(len(self.provider.requests), 3)
        self.stop_managed(owner)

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
        for frame, request in zip(frames, requests, strict=True):
            if "fork" in request:
                maximum = 896 if "sealed" in request else 768
            else:
                maximum = 640 if "sealed" in request else 512
            self.assertLessEqual(len(frame), maximum)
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
        self.assertEqual(pairs_page["rows"],
                         dated_pair_rows(self.journal, pairs_page["proofs"][0], rows))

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
                              dict(snapshot, snapshot=1.0),
                              dict(snapshot, direct=2), dict(pairs, snapshot=1), snapshot)
        self.assertEqual(denied, [hold("contradiction")] * 6 + [INVALID] * 4 + [exported])
        self.assertEqual(self.replies(dict(snapshot, snapshot=2)), [hold("unsupported")])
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
                pairs = history.ProtectedHistoryTests.pair_request(self.scope, self.scope["watermark"])
                page, = self.replies(dict(pairs, turns=1, final=1))
                self.assertEqual(page["type"], "protected_turns_page", page.get("reason"))
                if label == "masked user":
                    end = self.closed["data"]
                    self.assertEqual(page["final"], {
                        "turn": end["turn_id"], "response": end["final_response_id"],
                        "item": end["final_item_id"], "id": page["rows"][-1]["id"],
                    })
                    self.assertEqual(page["rows"][-1]["text"], answer)
                else:
                    self.assertIsNone(page["final"])
                self.assert_no_effect()
                self.stop_managed(self.owner)

    def source_goals(self, chain):
        self.owner.close()
        terminal = self.managed_attach(self.configuration, self.journal)
        terminal.until(b"READY>", 8)
        os.write(terminal.master, (chain + "\r").encode())
        paused = self.wait_event(self.journal, "goal_paused")
        terminal.until(b"READY>", 8)
        os.close(terminal.master)
        terminal.master = None
        terminal.process.wait(timeout=8)

        self.owner = history.View(self.journal.parent)
        self.addCleanup(self.owner.close)
        state = self.owner.until(
            "state", lambda row: row["state"]["seq"] >= paused["seq"])["state"]
        return state

    def test_goal_snapshot_samples_post_close_metadata(self):
        self.exchange(policy=True)
        pair, = self.replies(dict(self.scope, snapshot=1))
        objective = "Synthetic private Fork objective"
        state = self.source_goals(f"/goal add {objective}; /goal pause")
        observer = self.owner
        self.assertFalse(state["active"])
        self.assertEqual(state["active_goal_count"], 0)
        bound = read_boundary(self.journal)
        before = self.journal.read_bytes()
        scope = dict(self.scope, watermark=bound, last=bound["seq"])
        legacy, exported = self.replies(dict(scope, snapshot=1), dict(scope, snapshot=2))
        self.assertEqual(legacy, hold("unsupported"))
        self.assertEqual(exported, dict(pair, snapshot=2, watermark=bound, last=bound["seq"]))
        self.assertNotIn(objective, json.dumps(exported))

        expected = {"session": self.session, "instance": observer.capabilities["instance"],
                    "watermark": bound, "goal_set_revision": state["goal_set_revision"]}
        observer.send(type="snapshot_ready", **dict(expected, goal_set_revision=0))
        self.assertEqual(observer.until("snapshot_ready"),
                         {"type": "snapshot_ready", "status": "conflict"})
        observer.send(type="snapshot_ready", **expected)
        self.assertEqual(observer.until("snapshot_ready"),
                         {"type": "snapshot_ready", "status": "ok", **expected})
        observer.send(type="snapshot_ready",
                      **{key: value for key, value in expected.items() if key != "goal_set_revision"})
        self.assertEqual(observer.until("snapshot_ready"),
                         {"type": "snapshot_ready", "status": "busy"})
        self.assertEqual(observer.receipt(self.scope["initial"]["id"])["status"], "committed")
        self.assertEqual(self.journal.read_bytes(), before)
        self.assertEqual((len(self.provider.requests), self.provider.catalog_requests), (1, []))
        observer.bind()
        self.stop_managed(observer)

    def test_selectable_owner_samples_exact_idle_cut(self):
        self.exchange(selectable=True)
        observer = history.View(self.journal.parent)
        self.addCleanup(observer.close)
        self.assertIn("snapshot_ready", observer.capabilities["features"])
        bound = self.scope["watermark"]
        scope = {"session": self.session, "instance": observer.capabilities["instance"],
                 "watermark": bound}
        observer.send(type="snapshot_ready", **scope)
        self.assertEqual(observer.until("snapshot_ready"),
                         {"type": "snapshot_ready", "status": "ok", **scope})
        observer.send(type="snapshot_ready", **dict(scope, watermark=dict(bound, sha256="0" * 64)))
        self.assertEqual(observer.until("snapshot_ready"),
                         {"type": "snapshot_ready", "status": "conflict"})
        self.assert_no_effect()
        self.stop_managed(self.owner)

    def test_fork_seed_and_first_child_turn(self):
        self.fork_seed_and_first_child_turn(False)

    def test_goal_fork_seed_and_first_child_turn(self):
        self.fork_seed_and_first_child_turn(True)

    def test_fork_shutdown_sealed_reads_and_resume(self):
        self.fork_seed_and_first_child_turn(False, lifecycle=True)

    def test_goal_fork_shutdown_sealed_reads_and_resume(self):
        self.fork_seed_and_first_child_turn(True, lifecycle=True)

    def fork_seed_and_first_child_turn(self, with_goals, lifecycle=False):
        self.exchange(policy=with_goals)
        goals = None
        if with_goals:
            state = self.source_goals("/goal add Finish fixture goal; /goal complete; "
                                      "/goal add Original wording; /goal set Copy this goal; "
                                      "/goal pause")
            self.owner.bind()
            self.owner.send(type="goal_read", after=None, accounting=True,
                            **self.owner.goal_scope(state))
            rows = self.owner.until("goal_page")["goals"]
            self.assertEqual([row["status"] for row in rows], ["completed", "replaced", "paused"])
            target = rows[-1]["id"]
            edit = dict(type="goal_mutate", action="edit", id=uuid.uuid4().hex,
                        generation=self.owner.generation,
                        policy_generation=state["managed_goal_policy_v1"]["policy_generation"],
                        goal_id=target, token_budget=90, **self.owner.goal_scope(state))
            self.owner.send(**edit)
            result = self.owner.result(edit["id"])
            self.assertEqual(result["status"], "committed", result)
            state = self.owner.until("state",
                lambda row: row["state"]["seq"] >= result["seq"])["state"]
            for objective in ("Withheld wording " + SECRET, "Copy this goal"):
                scoped = dict(edit, id=uuid.uuid4().hex, objective=objective)
                scoped["goal_set_revision"] = state["goal_set_revision"]
                self.owner.send(**scoped)
                changed = self.owner.result(scoped["id"])
                self.assertEqual(changed["status"], "committed", changed)
                state = self.owner.until("state",
                    lambda row: row["state"]["seq"] >= changed["seq"])["state"]
                if SECRET in objective:
                    self.owner.send(type="goal_field", goal_id=target, field="objective",
                                    **self.owner.goal_scope(state))
                    masked = self.owner.until("goal_field")
                    self.assertEqual(masked["status"], "unavailable")
                    self.assertNotIn(SECRET, json.dumps(masked))
            self.owner.send(type="goal_read", after=None, accounting=True,
                            **self.owner.goal_scope(state))
            goals = []
            for row in self.owner.until("goal_page")["goals"]:
                self.owner.send(type="goal_field", goal_id=row["id"], field="objective",
                                **self.owner.goal_scope(state))
                wording = self.owner.until("goal_field")
                self.assertEqual(wording["status"], "ok", wording)
                goals.append({key: row[key] for key in ("id", "status", "revision", "locked",
                    "parent", "replaced_by", "token_budget")} | {"objective": wording["value"]})
            bound = read_boundary(self.journal)
            self.scope.update(watermark=bound, last=bound["seq"])
            self.before = self.inventory()
        passive = history.View(self.journal.parent)
        self.addCleanup(passive.close)
        self.assertIn("snapshot_ready", passive.capabilities["features"])
        scope = {key: self.scope[key] for key in ("watermark", "instance")}
        if with_goals:
            scope["goal_set_revision"] = state["goal_set_revision"]
        passive.send(type="snapshot_ready", session=self.session, **scope)
        ready = passive.until("snapshot_ready")
        self.assertEqual(ready, {"type": "snapshot_ready", "status": "ok",
                                "session": self.session, **scope})
        passive.send(type="snapshot_ready", session=self.session,
                     **dict(scope, watermark=dict(scope["watermark"], sha256="0" * 64)))
        self.assertEqual(passive.until("snapshot_ready"),
                         {"type": "snapshot_ready", "status": "conflict"})

        snapshot, = self.replies(dict(self.scope, snapshot=2 if with_goals else 1))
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
        if with_goals:
            seed.update(version=2, goal_set_revision=scope["goal_set_revision"], goals=goals)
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
                    *(["--goal-policy-v1"] if with_goals else []),
                ], auxiliary_fd=seed_fd, expected_failure=rejected)
            finally:
                os.close(seed_fd)

        denials = [(seed, {"unsealed": True}), (seed, {"substituted": True}),
                   (dict(seed, assistant=SECRET), {})]
        if with_goals:
            denials += [(dict(seed, goals=[dict(goals[0], objective=SECRET), *goals[1:]]), {}),
                        (dict(seed, goals=[*goals[:-1],
                                          dict(goals[-1], parent=uuid.uuid4().hex)]), {})]
        for payload, options in denials:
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
        self.assertFalse(any(row["type"] == "input_received" for row in events))
        self.assertEqual({key: forked["data"][key] for key in seed if key != "goals"},
                         {key: value for key, value in seed.items() if key != "goals"})
        if with_goals:
            original = json.dumps(seed, ensure_ascii=False, separators=(",", ":")).encode()
            self.assertEqual(forked["data"]["seed_sha256"], hashlib.sha256(original).hexdigest())
            inherited = forked["data"]["goals"]
            self.assertEqual([{key: value for key, value in row.items() if key != "child_id"}
                              for row in inherited], goals)
            ids = {row["id"]: row["child_id"] for row in inherited}
            self.assertEqual(len(set(ids) | set(ids.values())), 2 * len(goals))
            first_state = child.states[-1] if child.states else child.until("state")["state"]
            self.assertEqual(first_state["active_goal_count"], 0)
            policy = first_state["managed_goal_policy_v1"]
            self.assertEqual((policy["enabled"], policy["phase"]), (False, "held"))
            child.send(type="goal_read", after=None, accounting=True,
                       **child.goal_scope(first_state))
            copied = child.until("goal_page")["goals"]
            self.assertEqual([row["status"] for row in copied], ["completed", "replaced", "paused"])
            for before, after in zip(goals, copied, strict=True):
                self.assertEqual(after["id"], ids[before["id"]])
                self.assertEqual(after["parent"], ids.get(before["parent"]))
                self.assertEqual(after["replaced_by"], ids.get(before["replaced_by"]))
                self.assertEqual((after["turns"], after["tokens_used"], after["active_ms"]),
                                 (0, 0, 0))
                self.assertEqual(after["token_budget"], before["token_budget"])
            self.activate_manual_fork(child, first_state)
            self.assertEqual(read_boundary(journal),
                             {key: first_state[key] for key in ("seq", "end", "sha256")})
        framed = b"".join(len(value.encode()).to_bytes(8, "big") + value.encode()
                          for value in ("user", PROMPT, "assistant", ANSWER))
        self.assertEqual(forked["data"]["snapshot_sha256"], hashlib.sha256(framed).hexdigest())
        fork_digest_key = "seed_sha256" if with_goals else "snapshot_sha256"
        fork_scope = {key: forked["data"][key]
                      for key in ("source", "watermark", "operation", fork_digest_key)}
        bound = read_boundary(journal)
        request = {"watermark": bound, "instance": child.capabilities["instance"],
                   "fork": fork_scope, "directory": self.file_identity(directory),
                   "journal": self.file_identity(journal), "through": bound["seq"], "before": 0}
        seed_page, = self.replies(request, session=sid, dotdir=child_dotdir)
        cold_seed_page, = self.replies(request, session=sid, dotdir=child_dotdir)
        if with_goals:
            wrong = dict(request, fork=dict(fork_scope, seed_sha256="0" * 64))
            wrong_page, = self.replies(wrong, session=sid, dotdir=child_dotdir)
            self.assertEqual(wrong_page["type"], "coverage_hold")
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

        if lifecycle:
            sealed_request = dict(request, sealed=bound)
            sealed_page, = self.replies(sealed_request, session=sid, dotdir=child_dotdir)
            with self.subTest("seed and setup cut"):
                self.assertEqual(sealed_page, dict(seed_page, request=sealed_request))
            bad_seal = dict(bound, sha256="0" * 64)
            self.assertEqual(self.replies(dict(sealed_request, sealed=bad_seal),
                                          session=sid, dotdir=child_dotdir), [INVALID])
            self.assertEqual(self.replies(dict(sealed_request, initial=self.scope["initial"]),
                                          session=sid, dotdir=child_dotdir), [INVALID])
            child, front = self.replace_fork_owner(child, front, observer, journal, bound,
                forked["data"], with_goals)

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
        page_request = dict(request, watermark=final, through=final["seq"],
                            instance=child.capabilities["instance"])
        if lifecycle:
            page_request["sealed"] = bound
        page, = self.replies(page_request, session=sid, dotdir=child_dotdir)
        cold_page, = self.replies(page_request, session=sid, dotdir=child_dotdir)
        self.assertEqual(cold_page, page)
        self.assertEqual(page["type"], "protected_pairs_page", page.get("reason"))
        self.assertEqual(page["rows"][:2], seed_page["rows"])
        self.assertEqual(page["proofs"][:1], seed_page["proofs"])
        follow_rows = [
            {"id": f"event/{result['seq']}/input_received", "role": "user",
             "text": follow_prompt},
            {"id": page["proofs"][1]["response"] + "/0", "role": "assistant",
             "text": follow_answer},
        ]
        self.assertEqual(page["rows"][2:],
                         dated_pair_rows(journal, page["proofs"][1], follow_rows))
        self.assertFalse(page["more"])
        self.assertEqual(page["next_before"], 0)
        self.assertEqual(len(self.provider.requests), 2)
        if lifecycle:
            journal_events = read_events(journal)
            self.assertEqual([row["data"]["turn_number"] for row in journal_events
                              if row["type"] == "turn_started"], [1])
            self.assertEqual([row["seq"] for row in journal_events
                              if row["type"] == "session_forked"], [2])
            self.assertEqual(page["request"], page_request)
            self.assertEqual(page["proofs"][1]["instance"], child.capabilities["instance"])
            for bad_seal in (dict(bound, end=bound["end"] - 1), page["proofs"][1]["terminal"]):
                wrong, = self.replies(dict(page_request, sealed=bad_seal),
                                      session=sid, dotdir=child_dotdir)
                self.assertEqual((wrong.get("type"), wrong.get("rows")), ("coverage_hold", []))
            current = child.capabilities["instance"]
            child, front = self.replace_fork_owner(child, front, child, journal, final,
                forked["data"], with_goals)
            cold_request = dict(page_request, instance=child.capabilities["instance"], sealed=final)
            cold, = self.replies(cold_request, session=sid, dotdir=child_dotdir)
            self.assertEqual(cold, dict(page, request=cold_request))
            self.assertNotEqual(child.capabilities["instance"], current)
            if not with_goals:
                second_prompt = "After the next restore " + SECRET
                second_answer = "Only this child replied " + SECRET

                def respond_resumed(handler, provider_request, sequence):
                    self.assertEqual(sequence, 3)
                    self.assertEqual(self.provider.latest_user(provider_request), second_prompt)
                    self.provider.reply(handler,
                        history.ProtectedHistoryTests.snapshot_response(
                            sequence, second_answer, "plain"),
                        close_header=True)

                self.provider.runtime_handler = respond_resumed
                next_input = child.direct_request(second_prompt, final)
                child.send(**next_input)
                receipt = child.result(next_input["id"])
                self.assertEqual(receipt["status"], "committed")
                close = self.wait_event(journal, "turn_completed", after=receipt["seq"])
                extended = read_boundary(journal)
                self.assertEqual(extended["seq"], close["seq"])
                latest_request = dict(cold_request, watermark=extended, through=extended["seq"])
                latest, = self.replies(latest_request, session=sid, dotdir=child_dotdir)
                self.assertEqual(latest["proofs"][:2], cold["proofs"])
                self.assertEqual(latest["proofs"][2]["instance"], child.capabilities["instance"])
                self.assertEqual([row["text"] for row in latest["rows"][-2:]], [
                    "After the next restore <redacted:secret>",
                    "Only this child replied <redacted:secret>",
                ])
                self.assertEqual(len(self.provider.requests), 3)
                self.check_restored_fork_queue(child)
            else:
                self.check_restored_fork_private_turns(child, front, journal, cold_request, cold)
        receipt = self.owner.receipt(self.scope["initial"]["id"])
        self.assertEqual((receipt["status"], receipt["seq"]),
                         ("committed", self.scope["initial"]["seq"]))
        if not (lifecycle and with_goals):
            self.stop_managed(child)
        self.stop_managed(self.owner)

    def check_restored_fork_queue(self, child):
        identity = {key: child.capabilities[key] for key in ("session", "instance")}
        for text in ("Queued " + SECRET, "Editable child queue entry"):
            request = uuid.uuid4().hex
            child.send(type="queue", generation=child.generation, id=request,
                       text=text, route="rollout")
            self.assertEqual(child.result(request)["status"], "committed")
        child.send(type="queue_read", after=0, **identity)
        page = child.until("queue_page")
        self.assertFalse(page["armed"])
        self.assertEqual([(row["text"], row["editable"]) for row in page["entries"]], [
            ("Queued <redacted:secret>", False), ("Editable child queue entry", True),
        ])
        for target, expected in zip(page["entries"], ("rejected", "committed"), strict=True):
            edit = dict(type="queue_mutate", action="edit", id=uuid.uuid4().hex,
                        generation=child.generation, text="Edited child queue entry",
                        **identity, **{key: target[key] for key in
                                       ("queue_id", "queue_seq", "text_seq")})
            child.send(**edit)
            self.assertEqual(child.result(edit["id"])["status"], expected)
        child.send(type="queue_read", after=0, **identity)
        self.assertEqual([row["text"] for row in child.until("queue_page")["entries"]],
                         ["Queued <redacted:secret>", "Edited child queue entry"])
        self.assertEqual(len(self.provider.requests), 3)

    def check_restored_fork_private_turns(self, child, front, journal, scope, cold):
        caption = "Read the child file"
        private = "/fixture/private-after-fork-restore.txt"
        annotated = caption + "\n" + private
        last_text = "Continue the child work"
        annotation = dict(visible_bytes=len(caption.encode()), literals=[private])

        def respond(handler, request, sequence):
            self.assertIn(sequence, (3, 4))
            self.assertEqual(self.provider.latest_user(request),
                             annotated if sequence == 3 else last_text)
            body = history.ProtectedHistoryTests.snapshot_response(
                sequence, "Echo " + private + " and " + SECRET, "plain")
            self.provider.reply(handler, body, close_header=True)

        self.provider.runtime_handler = respond
        bound = scope["watermark"]
        inputs = []
        for text, options in ((annotated, {"private_input": annotation}), (last_text, {})):
            sent = child.direct_request(text, bound, **options)
            child.send(**sent)
            result = child.result(sent["id"])
            self.assertEqual((result["status"], result["event"]),
                             ("committed", "input_received"))
            inputs.append(dict(seq=result["seq"], source="submit", request=sent["id"]))
            close = self.wait_event(journal, "turn_completed", after=result["seq"])
            state = child.until("state", lambda row:
                                not row["state"]["active"] and
                                row["state"]["seq"] > close["seq"])["state"]
            bound = {key: state[key] for key in ("seq", "end", "sha256")}
        inputs[0]["private_input_sha256"] = private_digest(annotation)
        frame = dict(scope, watermark=bound, through=bound["seq"], turns=1)
        page, = self.replies(frame, session=child.capabilities["session"],
                             dotdir=journal.parent.parent.parent)
        self.assertEqual(page["type"], "protected_turns_page", page)
        self.assertEqual(page["proofs"][:-2], cold["proofs"])
        self.assertEqual([proof["input"] for proof in page["proofs"][-2:]], inputs)
        self.assertEqual([proof["instance"] for proof in page["proofs"][-2:]],
                         [child.capabilities["instance"]] * 2)
        self.assertEqual([row["text"] for row in page["rows"][-4:]], [
            caption, "Echo <redacted:secret> and <redacted:secret>",
            last_text, "Echo <redacted:secret> and <redacted:secret>",
        ])
        identity = {key: child.capabilities[key] for key in ("session", "instance")}
        operation = uuid.uuid4().hex
        child.send(type="prepare_shutdown", id=operation, generation=child.generation,
                   watermark=bound, **identity)
        prepared = child.result(operation)
        self.assertEqual((prepared["status"], prepared["watermark"], prepared["direct_covered"]),
                         ("prepared", bound, False))
        self.assertEqual(len(self.provider.requests), 4)
        child.close()
        front.close()
        self.assertTrue(select.select([child.fixture_pidfd], [], [], 5)[0])

    def activate_manual_fork(self, child, state):
        policy = state["managed_goal_policy_v1"]
        for action in ("install", "activate"):
            update = dict(type="goal_policy", action=action, enabled=False, id=uuid.uuid4().hex,
                          generation=child.generation,
                          policy_generation=policy["policy_generation"],
                          **child.goal_scope(state))
            child.send(**update)
            self.assertEqual(child.result(update["id"])["status"], "committed")

    def replace_fork_owner(self, child, front, observer, journal, bound, fork, with_goals):
        directory = journal.parent
        dotdir = directory.parent.parent
        original = journal.read_bytes()
        count = len(self.provider.requests)
        catalog_count = len(self.provider.catalog_requests)
        session = child.capabilities["session"]
        instance = child.capabilities["instance"]
        operation = uuid.uuid4().hex

        child.send(type="prepare_shutdown", id=operation, generation=child.generation,
                   session=session, instance=instance, watermark=bound)
        sealed = child.result(operation)
        self.assertEqual((sealed["status"], sealed.get("direct_covered")),
                         ("prepared", True), sealed)
        self.assertEqual((sealed["watermark"], sealed["draft_cleared"],
                          sealed["initial_seq"], sealed["initial_request_id"]),
                         (bound, 0, 2, fork["operation"]))
        passive = history.View(directory)
        self.addCleanup(passive.close)
        self.assertEqual(passive.receipt(operation), sealed)
        passive.close()
        child.close()
        front.close()
        self.assertTrue(select.select([observer.fixture_pidfd], [], [], 5)[0])

        files = [self.file_identity(path) for path in (directory, directory / "lock", journal)]
        prefix = [file[key] for file in files for key in ("dev", "ino")]
        fields = prefix + [str(bound[key]) for key in ("seq", "end", "sha256")]
        args = ["--internal-managed-new-v1", "--dotdir", str(dotdir),
                "--config", str(self.configuration), "--auth-dir", str(self.authdir),
                "--resume", session, "--config-sha256", digest(self.configuration_text),
                "--resume-cut"]
        flags = ["--goal-policy-v1"] if with_goals else []

        def launch(origin, *, policy_flags=flags, rejected=False):
            cut = ":".join([*fields, *origin])
            return self.managed_new_frontend(self.root, [*args, cut, *policy_flags],
                                             expected_failure=rejected)

        mismatched_flags = [] if with_goals else ["--goal-policy-v1"]
        self.assertIsNone(launch(["2", fork["operation"]], policy_flags=mismatched_flags,
                                 rejected=True))
        self.assertIsNone(launch(["2", fork.get("request_id", uuid.uuid4().hex)], rejected=True))
        self.assertIsNone(launch(["1", fork["operation"]], rejected=True))
        key = self.root / "key"
        if count > 1 or with_goals:
            changed = "different-synthetic-key" if count > 1 else fork["goals"][0]["objective"]
            try:
                key.write_text(changed + "\n")
                self.assertIsNone(launch(["2", fork["operation"]], rejected=True))
            finally:
                key.write_text(SECRET + "\n")
        sid, front, master = launch(["2", fork["operation"]])
        self.assertEqual(sid, session)
        observer = self.managed_new_observer(directory, front)
        self.assertNotEqual(observer.capabilities["instance"], instance)
        state = observer.until("state")["state"]
        self.assertEqual({key: state[key] for key in ("seq", "end", "sha256")}, bound)
        if with_goals:
            policy = state["managed_goal_policy_v1"]
            self.assertEqual((policy["enabled"], policy["phase"]), (False, "held"))
            self.assertEqual(state["active_goal_count"], 0)
            for goal in fork["goals"]:
                field = observer.goal_field(observer.goal_scope(state), goal["child_id"], "objective")
                self.assertEqual((field["status"], field.get("value")), ("ok", goal["objective"]))
        self.wait_terminal(master.fileno(), b"READY>")
        master.close()
        front.wait(timeout=8)
        resumed = history.View(directory)
        self.addCleanup(resumed.close)
        resumed.fixture_pidfd = observer.fixture_pidfd
        self.assertEqual(resumed.capabilities["instance"], observer.capabilities["instance"])
        resumed.bind()
        if with_goals:
            held = resumed.direct_request("Keep the restored goal policy held", bound)
            resumed.send(**held)
            self.assertEqual(resumed.result(held["id"])["status"], "rejected")
            self.activate_manual_fork(resumed, state)
        inherited_ids = [fork[key] for key in ("request_id", "operation") if key in fork]
        for inherited_id in inherited_ids:
            duplicate = dict(resumed.direct_request("Do not reuse the Fork identity", bound),
                             id=inherited_id)
            resumed.send(**duplicate)
            self.assertEqual(resumed.result(duplicate["id"])["status"], "rejected")
        self.assertEqual((len(self.provider.requests), journal.read_bytes()), (count, original))
        self.assertEqual(len(self.provider.catalog_requests), catalog_count)
        return resumed, front

    def test_fork_rows_keep_order_across_pages_and_explicit_input(self):
        self.exchange()
        rows = [{"role": "user" if i < 2 or i % 2 else "assistant",
                 "text": f"Inherited row {i}"} for i in range(104)]
        sid = uuid.uuid4().hex
        goal = dict(id=uuid.uuid4().hex, status="active", revision=1, locked=False,
                    parent=None, replaced_by=None, token_budget=90,
                    objective="Check the copied objective")
        seed = dict(version=3, child=sid, source=self.session, operation=uuid.uuid4().hex,
                    watermark=self.scope["watermark"], address="lead", rows=rows,
                    goal_set_revision=1, goals=[goal])
        dotdir = self.root / "role-child"
        dotdir.mkdir(mode=0o700)

        def launch(payload, *, rejected=False):
            encoded = json.dumps(payload, separators=(",", ":")).encode()
            fd = os.memfd_create("role-fork", os.MFD_ALLOW_SEALING)
            try:
                os.write(fd, encoded)
                os.lseek(fd, 0, os.SEEK_SET)
                fcntl.fcntl(fd, fcntl.F_ADD_SEALS,
                            fcntl.F_SEAL_SEAL | fcntl.F_SEAL_SHRINK |
                            fcntl.F_SEAL_GROW | fcntl.F_SEAL_WRITE)
                return self.managed_new_frontend(self.root, [
                    "--internal-managed-new-v1", "--dotdir", str(dotdir),
                    "--config", str(self.configuration), "--auth-dir", str(self.authdir),
                    "--name", "Role fork", "--config-sha256", digest(self.configuration_text),
                    "--fork-sha256", hashlib.sha256(encoded).hexdigest(),
                    "--fork-address", "lead", "--goal-policy-v1",
                ], auxiliary_fd=fd, expected_failure=rejected)
            finally:
                os.close(fd)

        for invalid in (dict(seed, address="peer0"), dict(seed, rows=[]),
                        dict(seed, rows=[dict(role="tool", text="tool payload")]),
                        dict(seed, rows=[dict(role="user", text=SECRET)])):
            self.assertIsNone(launch(invalid, rejected=True))
            self.assertFalse((dotdir / "sessions" / sid).exists())
        _, front, master = launch(seed)
        directory = dotdir / "sessions" / sid
        journal = directory / "journal.bin"
        observer = self.managed_new_observer(directory, front)
        terminal = self.wait_terminal(master.fileno(), b"READY>")
        self.assertIn(rows[0]["text"].encode(), terminal)
        self.assertIn(rows[-1]["text"].encode(), terminal)
        master.close()
        front.wait(timeout=8)
        child = history.View(directory)
        self.addCleanup(child.close)
        child.bind()
        self.assert_no_effect()
        events = read_events(journal)
        self.assertEqual([(row["seq"], row["type"]) for row in events[:2]],
                         [(1, "session_created"), (2, "session_forked")])
        self.assertFalse(any(row["type"] in ("input_received", "turn_started")
                             for row in events))
        event = events[1]["data"]
        self.assertEqual(event["rows"], rows)
        copied, = event["goals"]
        self.assertNotEqual(copied["child_id"], goal["id"])
        self.assertEqual({key: copied[key] for key in goal}, goal)
        state = child.states[-1] if child.states else child.until("state")["state"]
        child.send(type="goal_read", after=None, accounting=True, **child.goal_scope(state))
        copied_state, = child.until("goal_page")["goals"]
        self.assertEqual((copied_state["status"], copied_state["turns"],
                          copied_state["tokens_used"], copied_state["active_ms"]),
                         ("paused", 0, 0, 0))
        self.activate_manual_fork(child, state)
        origin = {key: event[key] for key in ("version", "source", "watermark", "operation",
                                             "seed_sha256")}
        bound = read_boundary(journal)
        request = dict(watermark=bound, instance=child.capabilities["instance"], fork=origin,
                       directory=self.file_identity(directory), journal=self.file_identity(journal),
                       through=bound["seq"], before=0, turns=1)
        newest, = self.replies(request, session=sid, dotdir=dotdir)
        self.assertEqual(newest["type"], "protected_turns_page", newest)
        self.assertEqual(newest["proofs"], [dict(fork=3, seq=2, first=5, total=104)])
        self.assertEqual((newest["next_before"], newest["next_seed_before"], newest["more"]),
                         (2, 5, True))
        older_request = dict(request, before=2, seed_before=5)
        older, = self.replies(older_request, session=sid, dotdir=dotdir)
        self.assertEqual(older["proofs"], [dict(fork=3, seq=2, first=1, total=104)])
        self.assertFalse(older["more"])
        expected = [dict(row, id=f"fork/{sid}/{i}") for i, row in enumerate(rows, 1)]
        self.assertEqual(older["rows"] + newest["rows"], expected)
        wrong, = self.replies(dict(request, fork=dict(origin, seed_sha256="0" * 64)),
                              session=sid, dotdir=dotdir)
        self.assertEqual(wrong["type"], "coverage_hold")
        child, front = self.replace_fork_owner(child, front, observer, journal, bound, event, True)
        follow = "Only this child receives the new prompt"

        def respond(handler, provider_request, sequence):
            self.assertEqual(sequence, 2)
            texts = {row["text"] for row in rows} | {follow}
            actual = [(item["role"], item.get("content")) for item in provider_request["input"]
                      if isinstance(item.get("content"), str) and item["content"] in texts]
            self.assertEqual(actual, [(row["role"], row["text"]) for row in rows]
                             + [("user", follow)])
            self.provider.reply(handler,
                history.ProtectedHistoryTests.snapshot_response(sequence, "Child answer", "plain"),
                close_header=True)

        self.provider.runtime_handler = respond
        sent = child.direct_request(follow, bound)
        child.send(**sent)
        self.assertEqual(child.result(sent["id"])["status"], "committed")
        close = self.wait_event(journal, "turn_completed")
        latest = child.until("state", lambda row: not row["state"]["active"] and
                             row["state"]["seq"] > close["seq"])["state"]
        through = {key: latest[key] for key in ("seq", "end", "sha256")}
        fresh = dict(request, instance=child.capabilities["instance"], watermark=through,
                     through=through["seq"], sealed=bound)
        page, = self.replies(fresh, session=sid, dotdir=dotdir)
        self.assertEqual(page["type"], "protected_turns_page", page)
        self.assertEqual(page["proofs"][-1]["v"], 4)
        self.assertEqual([row["text"] for row in page["rows"][-2:]], [follow, "Child answer"])
        only_older, = self.replies(dict(fresh, before=2, seed_before=5),
                                   session=sid, dotdir=dotdir)
        self.assertEqual(only_older["rows"], expected[:4])
        self.assertEqual(len(self.provider.requests), 2)
        child, _ = self.replace_fork_owner(child, front, child, journal, through, event, True)
        reopened = dict(fresh, instance=child.capabilities["instance"], sealed=through)
        after_reopen, = self.replies(reopened, session=sid, dotdir=dotdir)
        self.assertEqual(after_reopen, dict(page, request=reopened))

    def test_negotiated_turns_cover_tool_cycle_and_read_again(self):
        self.exchange()
        original = self.scope["watermark"]
        pairs = history.ProtectedHistoryTests.pair_request(self.scope, original)
        prior, = self.replies(pairs)
        old, negotiated = self.replies(pairs, dict(pairs, turns=1))
        self.assertEqual(old, prior)
        self.assertEqual(negotiated, dict(prior, type="protected_turns_page",
                                         request=dict(pairs, turns=1)))
        self.assertEqual(self.replies(dict(pairs, turns=True)), [INVALID])
        prompt = "Use one local tool"
        answer = "Tool result received. " + SECRET
        call = "fixture_read_cwd"

        def respond(handler, request, sequence):
            if sequence == 2:
                self.assertEqual(self.provider.latest_user(request), prompt)
                body = self.provider.function_body(sequence, call, "get_cwd", {}).encode()
            elif sequence == 3:
                results = [item for item in request["input"]
                           if item.get("type") == "function_call_output"]
                self.assertEqual([item["call_id"] for item in results], [call])
                self.assertIn(str(self.root), results[0]["output"])
                body = history.ProtectedHistoryTests.snapshot_response(sequence, answer, "plain")
            else:
                self.fail("unexpected synthetic dispatch")
            self.provider.reply(handler, body, close_header=True)

        self.provider.runtime_handler = respond
        admitted = self.owner.direct_request(prompt, original)
        self.owner.send(**admitted)
        receipt = self.owner.result(admitted["id"])
        self.assertEqual((receipt["status"], receipt["event"]), ("committed", "input_received"))
        close = self.wait_event(self.journal, "turn_completed", after=self.closed["seq"])
        final = read_boundary(self.journal)
        self.assertEqual(final["seq"], close["seq"] + 1)
        request = dict(pairs, watermark=final, through=final["seq"], turns=1)
        page, = self.replies(request)
        self.assertEqual(page["type"], "protected_turns_page", page.get("reason"))
        self.assertEqual(page["page_watermark"], final)
        self.assertEqual(page["request"], request)
        self.assertEqual(page["proofs"][0], prior["proofs"][0])
        proof = page["proofs"][1]
        self.assertEqual(set(proof), {"v", "instance", "policy", "turn", "start", "kind",
                                     "outcome", "close", "receipt", "items", "input"})
        self.assertEqual((proof["v"], proof["turn"], proof["kind"], proof["outcome"]),
                         (4, close["data"]["turn_id"], "direct", "turn_completed"))
        self.assertEqual(proof["instance"], self.scope["instance"])
        self.assertEqual(proof["input"], dict(seq=receipt["seq"], source="submit",
                                              request=admitted["id"]))
        self.assertEqual(proof["close"]["seq"], close["seq"])
        self.assertEqual(proof["receipt"], final)
        rows = page["rows"][2:]
        self.assertEqual([row["role"] for row in rows], ["user", "tool", "tool", "assistant"])
        self.assertEqual([row["text"] for row in rows], [
            prompt, "Tool started", "Tool finished", "Tool result received. <redacted:secret>"])
        self.assertEqual([(i["id"], i["role"]) for i in proof["items"]],
                         [(row["id"], row["role"]) for row in rows])
        self.assertNotIn(str(self.root), json.dumps(page))
        self.assertEqual(self.replies(dict(request, turns=1)), [page])
        self.assertEqual(self.replies(pairs), [prior])
        untagged = dict(request)
        del untagged["turns"]
        self.assertEqual(self.replies(untagged), [hold("unsupported")])
        self.assertEqual(len(self.provider.requests), 3)
        self.assertEqual(self.provider.catalog_requests, [])
        self.stop_managed(self.owner)

    def test_private_input_keeps_unmodified_provider_text_and_masks_the_retained_union(self):
        path = "/fixture/private-raw.txt"
        alternate = "/fixture/private-escaped.txt"
        caption = "Read the café file"
        first_text = caption + "\n[private fixture]\n" + path
        initial = dict(visible_bytes=len(caption.encode()), literals=[path, alternate])
        self.exchange(first_text, "First echo: " + path + " and " + alternate,
                      annotation=initial)
        current = self.scope["watermark"]
        pair = history.ProtectedHistoryTests.pair_request(self.scope, current)
        self.assertEqual(self.replies(pair), [hold("unsupported")])
        authored, = self.replies(dict(pair, turns=1))
        self.assertEqual(authored["type"], "protected_turns_page", authored.get("reason"))
        self.assertEqual(authored["proofs"][0]["input"], {
            "seq": self.scope["initial"]["seq"], "source": "submit",
            "request": self.scope["initial"]["id"], "private_input_sha256": private_digest(initial),
        })
        self.assertEqual([row["text"] for row in authored["rows"]],
                         [caption, "First echo: <redacted:secret> and <redacted:secret>"])

        later = "/fixture/private-second.txt"
        direct_text = "Files for the follow-up\n" + later
        private = dict(visible_bytes=0, literals=[later])

        def respond(handler, request, sequence):
            self.assertEqual(sequence, 2)
            self.assertEqual(self.provider.latest_user(request), direct_text)
            self.assertEqual(sum(row.get("content") == first_text for row in request["input"]), 1)
            body = history.ProtectedHistoryTests.snapshot_response(
                sequence, "Echo again: " + path + " and " + later, "plain")
            self.provider.reply(handler, body, close_header=True)

        self.provider.runtime_handler = respond
        controls = [
            (dict(private, visible_bytes=len(direct_text.encode())), "invalid private submission"),
            (dict(private, literals=[later, later]), "invalid private submission"),
        ]
        for annotation, message in controls:
            request = self.owner.direct_request(direct_text, current, private_input=annotation)
            self.owner.send(**request)
            self.assertEqual(self.owner.until("error")["message"], message)
        wrong = self.owner.direct_request(direct_text, current, private_input=private,
                                          instance=uuid.uuid4().hex)
        self.owner.send(**wrong)
        self.assertEqual(self.owner.until("error")["message"],
                         "direct submission targets another owner")
        for text, annotation in (
            (direct_text, dict(private, visible_bytes=direct_text.index(later) + 1)),
            ("x" * (16 * 1024) + later, dict(private, visible_bytes=16 * 1024)),
        ):
            crossed = self.owner.direct_request(text, current, private_input=annotation)
            self.owner.send(**crossed)
            denied = self.owner.result(crossed["id"])
            self.assertEqual(denied["status"], "rejected")
        self.assertEqual(read_boundary(self.journal), current)
        self.assertEqual(len(self.provider.requests), 1)
        request = self.owner.direct_request(direct_text, current, private_input=private)
        self.owner.send(**request)
        receipt = self.owner.result(request["id"])
        self.assertEqual(receipt["status"], "committed")
        self.assertEqual(receipt["expected"]["private_input_sha256"], private_digest(private))
        self.assertEqual(receipt["expected"]["text_sha256"], digest(direct_text))
        closed = self.wait_event(self.journal, "turn_completed", after=current["seq"])
        self.owner.until("state", lambda message: not message["state"]["active"] and
                         message["state"]["seq"] == closed["seq"] + 1)
        self.owner.send(**request)
        self.assertEqual(self.owner.result(request["id"]), receipt)
        del request["private_input"]
        self.owner.send(**request)
        self.assertEqual(self.owner.until("error")["message"], "request ID already used")

        current = read_boundary(self.journal)
        page_request = dict(pair, watermark=current, through=current["seq"], turns=1)
        page, = self.replies(page_request)
        self.assertEqual(page["type"], "protected_turns_page", page.get("reason"))
        self.assertEqual(page["proofs"][1]["input"], dict(
            seq=receipt["seq"], request=request["id"], source="submit",
            private_input_sha256=private_digest(private)))
        self.assertEqual([row["text"] for row in page["rows"][-2:]],
                         ["", "Echo again: <redacted:secret> and <redacted:secret>"])
        wire = json.dumps(page)
        self.assertTrue(all(literal not in wire for literal in (path, alternate, later)))
        self.assertNotIn("[private fixture]", wire)
        self.assertNotIn("Files for the follow-up", wire)
        self.assertEqual(self.replies(page_request), [page])
        self.assertEqual(len(self.provider.requests), 2)
        self.assertEqual(self.provider.catalog_requests, [])
        self.stop_managed(self.owner)

    def test_rejected_file_input_leaves_history_and_resume_unannotated(self):
        self.exchange(file_lane=True)
        owner, journal = self.owner, self.journal
        path = self.root / "rejected-attachment.txt"
        path.write_text("synthetic rejected attachment")
        suffix = "Attached local files:\n" + json.dumps([
            {"name": path.name, "size": path.stat().st_size, "path": str(path)},
        ], indent=2)
        annotation = {"visible_bytes": 0, "literals": [str(path)]}
        measured = "Measure an ordinary turn"
        at_threshold = "Close at the checkpoint threshold"
        after_resume = "Continue without attachments"

        def respond(handler, request, sequence):
            prompt = self.provider.latest_user(request)
            self.assertIn(prompt, (measured, at_threshold, after_resume))
            self.assertNotIn(suffix, [row.get("content") for row in request["input"]])
            answer = str(path) if prompt == after_resume else "Ordinary fixture answer"
            body = history.ProtectedHistoryTests.snapshot_response(sequence, answer, "plain")
            self.provider.reply(handler, body, close_header=True)

        self.provider.runtime_handler = respond

        def plain_turn(controller, prompt, *, checkpoint_due=False):
            request = controller.direct_request(prompt, read_boundary(journal))
            controller.send(**request)
            receipt = controller.result(request["id"])
            self.assertEqual(receipt["status"], "committed", receipt)
            self.assertNotIn("private_input_sha256", receipt["expected"])
            close = self.wait_event(journal, "turn_completed", after=receipt["seq"])
            idle_seq = close["seq"] + (2 if checkpoint_due else 1)
            idle = controller.until("state", lambda message: not message["state"]["active"] and
                                    message["state"]["seq"] == idle_seq)["state"]
            bound = read_boundary(journal)
            self.assertEqual({key: idle[key] for key in ("seq", "end", "sha256")}, bound)
            return bound

        starting = self.scope["watermark"]["seq"]
        stale = plain_turn(owner, measured)
        identity = (owner.capabilities["session"], owner.capabilities["instance"],
                    owner.generation)
        completed = stale["seq"]
        span = completed - starting
        checkpoint = history.ProtectedHistoryTests.checkpoint_sequence(journal)
        threshold = checkpoint + 128
        self.assertLess(completed, threshold - span)
        for seq in range(completed, threshold - span):
            renamed = owner.result(owner.command(f"/session name Fixture {seq}"))
            self.assertEqual((renamed["status"], renamed["outcome"]), ("completed", "ok"))
        # A due checkpoint is published before the next idle input frontier.
        cut = plain_turn(owner, at_threshold, checkpoint_due=True)
        self.assertEqual(cut["seq"], threshold + 1)
        self.assertEqual(history.ProtectedHistoryTests.checkpoint_sequence(journal), cut["seq"])

        journal_before = journal.read_bytes()
        events = read_events(journal)
        provider_calls = len(self.provider.requests)
        self.assertEqual(provider_calls, 3)
        draft = owner.draft()
        attempt = owner.direct_request(suffix, stale, private_input=annotation)
        self.assertEqual(tuple(attempt[key] for key in ("session", "instance", "generation")),
                         identity)
        owner.send(**attempt)
        refused = owner.result(attempt["id"])
        self.assertEqual((refused["operation"], refused["status"], refused["seq"],
                          refused["draft_cleared"], refused["event"]),
                         ("submit_direct", "rejected", 0, 0, "stale direct input frontier"),
                         refused)
        expected = {key: attempt[key]
                    for key in ("session", "instance", "generation", "watermark")}
        expected.update(text_sha256=digest(suffix),
                        private_input_sha256=private_digest(annotation))
        self.assertEqual(refused["expected"], expected)
        self.assertEqual(owner.receipt(attempt["id"]), refused)
        self.assertEqual(owner.draft(), draft)
        self.assertEqual(journal.read_bytes(), journal_before)
        self.assertEqual(read_boundary(journal), cut)
        self.assertEqual(history.ProtectedHistoryTests.checkpoint_sequence(journal), cut["seq"])
        self.assertEqual(read_events(journal), events)
        self.assertEqual(len(self.provider.requests), provider_calls)

        shown = owner.result(owner.command("/history 1"))
        self.assertEqual((shown["status"], shown["outcome"]), ("completed", "ok"), shown)
        operation = uuid.uuid4().hex
        owner.send(type="prepare_shutdown", id=operation, generation=owner.generation,
                   session=self.session, instance=owner.capabilities["instance"], watermark=cut)
        prepared = owner.result(operation)
        self.assertEqual((prepared["status"], prepared["direct_covered"]), ("prepared", True))
        self.file_front.close()
        self.assertTrue(select.select([self.file_observer.fixture_pidfd], [], [], 5)[0])
        original = journal.read_bytes()

        identities = [item.stat() for item in (journal.parent, journal.with_name("lock"), journal)]
        token = ":".join(str(n) for item in identities for n in (item.st_dev, item.st_ino))
        token += ":{seq}:{end}:{sha256}".format(**cut)
        token += ":{seq}:{id}".format(**self.scope["initial"])
        sid, front, master = self.file_frontend([
            "--internal-managed-new-v1", "--dotdir", str(self.dotdir),
            "--config", str(self.configuration), "--auth-dir", str(self.authdir),
            "--resume", self.session, "--config-sha256", digest(self.configuration_text),
            "--resume-cut", token,
        ])
        self.assertEqual(sid, self.session)
        self.wait_terminal(master.fileno(), b"READY>")
        master.close()
        front.wait(timeout=8)
        self.assertEqual(journal.read_bytes(), original)
        resumed = history.View(journal.parent)
        self.addCleanup(resumed.close)
        resumed.bind()
        self.assertEqual(len(self.provider.requests), 3)
        final = plain_turn(resumed, after_resume)
        frame = history.ProtectedHistoryTests.pair_request(self.scope, final)
        frame.update(turns=1, sealed=cut, instance=resumed.capabilities["instance"])
        page, = self.replies(frame)
        self.assertEqual(page["type"], "protected_turns_page", page)
        self.assertEqual([row["text"] for row in page["rows"][-2:]], [after_resume, str(path)])
        self.assertNotIn("private_input_sha256", page["proofs"][-1]["input"])
        self.assertEqual(len(self.provider.requests), 4)
        self.stop_managed(resumed)

    def test_files_survive_managed_shutdown_and_repeated_restore(self):
        self.exchange(file_lane=True)
        owner = self.owner
        front, observer = self.file_front, self.file_observer
        journal = self.journal
        attachment = self.root / 'fixture-"attachment".txt'
        attachment.write_text("synthetic retained file bytes")
        escaped = json.dumps(str(attachment), ensure_ascii=False)[1:-1]
        entry = {"name": attachment.name, "size": attachment.stat().st_size,
                 "path": str(attachment)}
        suffix = "Attached local files:\n" + json.dumps([entry], ensure_ascii=False, indent=2)
        second = self.root / "fixture-second.txt"
        second.write_text("second synthetic retained file")
        another = {"name": second.name, "size": second.stat().st_size, "path": str(second)}
        caption = "Continue with these files"
        followup = caption + "\u00a0\n\nAttached local files:\n"
        followup += json.dumps([entry, another], ensure_ascii=False, indent=2)
        annotation = {"visible_bytes": 0, "literals": [str(attachment), escaped]}
        repeated = {"visible_bytes": len(caption.encode()),
                    "literals": [str(attachment), escaped, str(second)]}

        def reply(handler, request, sequence):
            latest = self.provider.latest_user(request)
            if sequence == 2:
                self.assertEqual(latest, suffix)
                body = self.provider.function_body(
                    sequence, "read-attachment", "read_file",
                    {"path": str(attachment), "start_line": None, "end_line": None}).encode()
            else:
                self.assertIn(suffix, [row.get("content") for row in request["input"]])
                if sequence == 3:
                    self.assertIn("synthetic retained file bytes", json.dumps(request["input"]))
                else:
                    self.assertEqual(latest, followup)
                answer = "Read " + str(attachment) + " and " + escaped
                if sequence == 4:
                    answer += " and " + str(second)
                body = history.ProtectedHistoryTests.snapshot_response(sequence, answer, "plain")
            self.provider.reply(handler, body, close_header=True)

        self.provider.runtime_handler = reply

        def send(text, *, private_input=None):
            options = {"private_input": private_input} if private_input else {}
            request = owner.direct_request(text, read_boundary(journal), **options)
            owner.send(**request)
            receipt = owner.result(request["id"])
            self.assertEqual(receipt["status"], "committed", receipt)
            owner.until("state", lambda envelope:
                        not envelope["state"]["active"] and
                        envelope["state"].get("last_completed_response", {}).get("seq", 0) >
                        receipt["seq"])
            return receipt

        sent = send(suffix, private_input=annotation)
        self.assertEqual(sent["expected"]["private_input_sha256"], private_digest(annotation))
        initial = self.scope["initial"]
        sealed = None
        for expected_requests in (3, 4):
            cut = read_boundary(journal)
            original = journal.read_bytes()
            operation = uuid.uuid4().hex
            owner.send(type="prepare_shutdown", id=operation, generation=owner.generation,
                       session=self.session, instance=owner.capabilities["instance"], watermark=cut)
            proof = owner.result(operation)
            self.assertEqual(proof["status"], "prepared", proof)
            self.assertIs(proof["direct_covered"], True)
            self.assertEqual((proof["initial_seq"], proof["initial_request_id"]),
                             (initial["seq"], initial["id"]))
            page_request = history.ProtectedHistoryTests.pair_request(self.scope, cut)
            page_request.update(turns=1)
            if sealed:
                page_request.update(sealed=sealed, instance=owner.capabilities["instance"])
            page, = self.replies(page_request)
            self.assertEqual(page["type"], "protected_turns_page")
            self.assertEqual(page["proofs"][1]["input"]["private_input_sha256"],
                             private_digest(annotation))
            visible = [row["text"] for row in page["rows"] if row["role"] == "user"]
            self.assertEqual(visible, [PROMPT, ""] if not sealed else [PROMPT, "", caption])
            encoded = json.dumps(page)
            for private in (str(attachment), escaped, str(second), "Attached local files"):
                self.assertNotIn(private, encoded)
            front.close()
            self.assertTrue(select.select([observer.fixture_pidfd], [], [], 5)[0])
            self.assertEqual(journal.read_bytes(), original)
            identities = [path.stat() for path in
                          (journal.parent, journal.with_name("lock"), journal)]
            token = ":".join(str(n) for item in identities for n in (item.st_dev, item.st_ino))
            token += ":{seq}:{end}:{sha256}".format(**cut)
            token += f":{initial['seq']}:{initial['id']}"
            sid, front, master = self.file_frontend([
                "--internal-managed-new-v1", "--dotdir", str(self.dotdir),
                "--config", str(self.configuration), "--auth-dir", str(self.authdir),
                "--resume", self.session, "--config-sha256", digest(self.configuration_text),
                "--resume-cut", token,
            ])
            self.assertEqual(sid, self.session)
            observer = self.managed_new_observer(journal.parent, front)
            terminal = self.wait_terminal(master.fileno(), b"READY>")
            self.assertNotIn(str(attachment).encode(), terminal)
            master.close()
            front.wait(timeout=8)
            owner.close()
            owner = history.View(journal.parent)
            self.addCleanup(owner.close)
            owner.bind()
            self.assertEqual(read_boundary(journal), cut)
            self.assertEqual(len(self.provider.requests), expected_requests)
            if expected_requests == 3:
                follow = send(followup, private_input=repeated)
                self.assertEqual(follow["expected"]["private_input_sha256"], private_digest(repeated))
            sealed = cut
        self.stop_managed(owner)

    def test_negotiated_turns_continue_from_captured_compaction(self):
        self.exchange()
        original = self.scope["watermark"]
        pair = history.ProtectedHistoryTests.pair_request(self.scope, original)
        prior, = self.replies(pair)
        follow = "Continue from the saved summary"
        summary = "Private summary marker " + SECRET
        answer = "Used the existing summary. " + SECRET

        def respond(handler, request, sequence):
            if sequence == 2:
                self.assertTrue(any(row.get("content") == PROMPT for row in request["input"]))
                self.assertNotIn(follow, json.dumps(request))
                body = history.ProtectedHistoryTests.snapshot_response(sequence, summary, "plain")
            elif sequence == 3:
                self.assertEqual(self.provider.latest_user(request), follow)
                self.assertTrue(any(row.get("content") == summary for row in request["input"]))
                body = history.ProtectedHistoryTests.snapshot_response(sequence, answer, "plain")
            else:
                self.fail("unexpected synthetic dispatch")
            self.provider.reply(handler, body, close_header=True)

        self.provider.runtime_handler = respond
        self.owner.send(type="detach", generation=self.owner.generation)
        self.owner.until("detached")
        terminal = self.managed_attach(self.configuration, self.journal)
        terminal.until(b"READY>", 8)
        os.write(terminal.master, b"/compact\r")
        compacted = self.wait_event(self.journal, "compaction_completed", after=original["seq"])
        terminal.until(b"READY>", 8)
        events = read_events(self.journal)
        started, = [row for row in events if row["type"] == "compaction_started"]
        expected_source = started["seq"] - 1
        self.assertEqual(started["data"]["source_seq"], expected_source)
        self.assertGreaterEqual(expected_source, self.closed["seq"])
        self.assertTrue(all(row["type"] in ("control_requested", "control_started",
                                           "session_checkpoint")
                            for row in events if self.closed["seq"] < row["seq"] <= expected_source))
        self.assertEqual(compacted["data"]["source_sha256"], started["data"]["source_sha256"])
        os.close(terminal.master)
        terminal.master = None
        terminal.process.wait(timeout=8)

        owner = history.View(self.journal.parent)
        self.addCleanup(owner.close)
        owner.bind()
        request = owner.direct_request(follow, read_boundary(self.journal))
        owner.send(**request)
        admitted = owner.result(request["id"])
        self.assertEqual(admitted["status"], "committed")
        closed = self.wait_event(self.journal, "turn_completed", after=compacted["seq"])
        owner.until("state", lambda message: not message["state"]["active"] and
                    message["state"]["seq"] >= closed["seq"])
        final = read_boundary(self.journal)
        self.assertEqual(final["seq"], closed["seq"] + 1)
        page, = self.replies(dict(pair, watermark=final, through=final["seq"], turns=1))
        self.assertEqual(page["type"], "protected_turns_page", page.get("reason"))
        self.assertEqual(page["proofs"][0], prior["proofs"][0])
        self.assertEqual(page["proofs"][1]["receipt"], final)
        self.assertEqual([row["text"] for row in page["rows"][-2:]],
                         [follow, "Used the existing summary. <redacted:secret>"])
        self.assertNotIn("Private summary marker", json.dumps(page))
        self.assertEqual(self.replies(pair), [prior])
        self.assertEqual(len(self.provider.requests), 3)
        self.assertEqual(self.provider.catalog_requests, [])
        self.stop_managed(owner)

    def test_negotiated_turns_interrupt_split_output_and_continue(self):
        self.exchange()
        original = self.scope["watermark"]
        pairs = history.ProtectedHistoryTests.pair_request(self.scope, original)
        release = threading.Event()
        second_fragment = threading.Event()
        self.addCleanup(release.set)
        self.addCleanup(second_fragment.set)
        prompt = "Keep the committed partial"
        follow = "Follow the interrupted context"

        def respond(handler, request, sequence):
            if sequence == 3:
                self.assertEqual(self.provider.latest_user(request), follow)
                texts = [row.get("content") for row in request["input"]]
                self.assertIn("Partial " + SECRET, texts)
                self.assertTrue(any("turn: interrupted; origin=user; reason=cancelled." in text
                                    for text in texts if isinstance(text, str)))
                self.provider.reply(handler,
                    history.ProtectedHistoryTests.snapshot_response(sequence, "Continued", "plain"),
                    close_header=True)
                return
            self.assertEqual(sequence, 2)
            self.assertEqual(self.provider.latest_user(request), prompt)
            item = {"id": "cancelled-item", "type": "message", "status": "in_progress",
                    "role": "assistant", "phase": "final_answer", "content": []}
            position = {"item_id": item["id"], "output_index": 0, "content_index": 0}
            opening = event("response.created", response={"id": "fixture-cancel",
                "status": "in_progress", "output": []})
            opening += event("response.output_item.added", output_index=0, item=item)
            opening += event("response.content_part.added", **position,
                             part={"type": "output_text", "text": ""})
            middle = len(SECRET) // 2
            handler.send_response(200)
            handler.send_header("Content-Type", "text/event-stream")
            handler.send_header("Connection", "close")
            handler.end_headers()
            handler.wfile.write(opening +
                event("response.output_text.delta", **position, delta="Partial " + SECRET[:middle]))
            handler.wfile.flush()
            self.assertTrue(second_fragment.wait(8))
            handler.wfile.write(event("response.output_text.delta", **position, delta=SECRET[middle:]))
            handler.wfile.flush()
            self.assertTrue(release.wait(8))

        self.provider.runtime_handler = respond
        admitted = self.owner.direct_request(prompt, original)
        self.owner.send(**admitted)
        receipt = self.owner.result(admitted["id"])
        self.assertEqual((receipt["status"], receipt["event"]), ("committed", "input_received"))
        output = self.wait_event(self.journal, "response_output", after=receipt["seq"])
        second_fragment.set()
        output = self.wait_event(self.journal, "response_output", after=output["seq"])
        cancel_id = uuid.uuid4().hex
        self.owner.send(type="cancel_turn", generation=self.owner.generation, id=cancel_id,
                        turn_id=output["data"]["turn_id"])
        cancelled = self.owner.result(cancel_id)
        self.assertEqual((cancelled["status"], cancelled["event"]),
                         ("committed", "turn_cancel_requested"))
        ended = self.wait_event(self.journal, "turn_interrupted", after=cancelled["seq"])
        release.set()
        bound = read_boundary(self.journal)
        self.assertEqual(bound["seq"], ended["seq"] + 1)
        request = dict(pairs, watermark=bound, through=bound["seq"], turns=1)
        interrupted, = self.replies(request)
        self.assertEqual(interrupted["type"], "protected_turns_page", interrupted.get("reason"))
        self.assertEqual(interrupted["proofs"][-1]["outcome"], "turn_interrupted")
        final_request = dict(request, final=1)
        held_final, = self.replies(final_request)
        self.assertEqual(held_final, dict(interrupted, request=final_request, final=None))
        self.assertEqual([row["text"] for row in interrupted["rows"][-2:]],
                         [prompt, "Partial <redacted:secret>"])
        self.assertEqual(self.owner.receipt(cancel_id), cancelled)
        self.assertEqual(len(self.provider.requests), 2)

        next_input = self.owner.direct_request(follow, bound)
        self.owner.send(**next_input)
        result = self.owner.result(next_input["id"])
        self.assertEqual((result["status"], result["event"]), ("committed", "input_received"))
        closed = self.wait_event(self.journal, "turn_completed", after=result["seq"])
        final = read_boundary(self.journal)
        self.assertEqual(final["seq"], closed["seq"] + 1)
        last_request = dict(pairs, watermark=final, through=final["seq"], turns=1)
        warm = self.replies(request, last_request)
        self.assertEqual(warm, self.replies(request) + self.replies(last_request))
        self.assertEqual(warm[0], interrupted)
        self.assertEqual(warm[1]["proofs"][:-1], interrupted["proofs"])
        self.assertEqual([row["text"] for row in warm[1]["rows"][-2:]], [follow, "Continued"])
        latest_with_final = dict(last_request, final=1)
        old, selected, invalid = self.replies(last_request, latest_with_final,
                                              dict(latest_with_final, before=closed["seq"]))
        self.assertEqual(old, warm[1])
        end = closed["data"]
        self.assertEqual(selected, dict(old, request=latest_with_final, final={
            "turn": end["turn_id"], "response": end["final_response_id"],
            "item": end["final_item_id"], "id": old["rows"][-1]["id"],
        }))
        self.assertEqual(invalid, INVALID)
        self.assertEqual(len(self.provider.requests), 3)
        self.assertEqual(self.provider.catalog_requests, [])
        self.stop_managed(self.owner)

    def test_managed_queue_does_not_arm_paused_backlog_during_active_turn(self):
        self.exchange()

        def queue(text):
            request = uuid.uuid4().hex
            self.owner.send(type="queue", generation=self.owner.generation, id=request,
                            text=text, route="rollout")
            result = self.owner.result(request)
            self.assertEqual((result["status"], result["event"]),
                             ("committed", "future_turn_queued"))
            saved = self.wait_event(self.journal, "future_turn_queued", after=result["seq"] - 1)
            self.assertEqual(saved["seq"], result["seq"])
            return saved["data"]

        earlier = queue("Paused first entry")
        self.assertFalse(earlier["armed"])
        ready = threading.Event()
        release = threading.Event()
        self.addCleanup(release.set)

        def respond(handler, request, sequence):
            self.assertEqual(sequence, 2)
            self.assertEqual(self.provider.latest_user(request), "Explicit active turn")
            ready.set()
            self.assertTrue(release.wait(8))
            body = history.ProtectedHistoryTests.snapshot_response(sequence, "Turn done", "plain")
            self.provider.reply(handler, body, close_header=True)

        self.provider.runtime_handler = respond
        sent = self.owner.result(self.owner.submit("Explicit active turn"))
        self.assertEqual(sent["status"], "committed")
        self.assertTrue(ready.wait(8))
        appended = queue("Second entry while active")
        self.assertNotEqual(appended["while_turn_id"], "")
        self.assertNotEqual(appended["queue_id"], earlier["queue_id"])
        self.assertFalse(appended["armed"])
        identity = {key: self.owner.capabilities[key] for key in ("session", "instance")}
        self.owner.send(type="queue_read", after=0, **identity)
        page = self.owner.until("queue_page")
        self.assertEqual(page["status"], "ok", page)
        self.assertFalse(page["armed"])
        self.assertEqual([row["queue_id"] for row in page["entries"]],
                         [earlier["queue_id"], appended["queue_id"]])
        target = page["entries"][-1]
        change = dict(type="queue_mutate", action="edit", id=uuid.uuid4().hex,
                      generation=self.owner.generation, **identity)
        change.update({key: target[key] for key in ("queue_id", "queue_seq", "text_seq")})
        self.owner.send(**change, text="Edited while active")
        result = self.owner.result(change["id"])
        self.assertEqual((result["status"], result["event"], result["draft_cleared"]),
                         ("committed", "future_turn_edited", 0))
        self.owner.send(type="queue_read", after=0, **identity)
        edited = self.owner.until("queue_page")
        self.assertFalse(edited["armed"])
        self.assertEqual(edited["entries"][-1],
                         dict(target, text="Edited while active", text_seq=result["seq"]))
        release.set()
        self.wait_event(self.journal, "turn_completed", after=sent["seq"])
        self.stop_managed(self.owner)
        self.assertEqual(len(self.provider.requests), 2)

    def test_scoped_queue_pages_edits_and_withdrawals(self):
        self.exchange()
        owner = self.owner
        observer = history.View(self.journal.parent)
        self.addCleanup(observer.close)
        identity = {key: owner.capabilities[key] for key in ("session", "instance")}
        self.assertTrue({"queue_read", "queue_mutate"} <= set(owner.capabilities["features"]))
        start = owner.draft()
        draft = owner.replace_draft(start["revision"], "Retained draft")["draft"]
        queued = []
        for i in range(65):
            text = f"Delayed entry {i}" if i != 63 else "Masked " + SECRET
            request = uuid.uuid4().hex
            owner.send(type="queue", generation=owner.generation, id=request, text=text,
                       route="rollout")
            receipt = owner.result(request)
            self.assertEqual(receipt["status"], "committed", receipt)
            queued.append(receipt["seq"])

        def page(after=0):
            observer.send(type="queue_read", after=after, **identity)
            reply = observer.until("queue_page")
            self.assertEqual(reply["status"], "ok", reply)
            self.assertFalse(reply["armed"])
            return reply

        first = page()
        self.assertTrue(first["more"])
        self.assertEqual([row["queue_seq"] for row in first["entries"]], queued[:64])
        self.assertEqual(first["watermark"], read_boundary(self.journal))
        edge = first["entries"][-1]
        self.assertEqual((edge["text"], edge["editable"]), ("Masked <redacted:secret>", False))
        self.assertNotIn(SECRET, json.dumps(first))
        last = page(edge["queue_seq"])
        self.assertFalse(last["more"])
        self.assertEqual(last["watermark"], first["watermark"])
        only, = last["entries"]
        self.assertEqual(only["queue_seq"], queued[-1])

        def mutation(row, action, **fields):
            return dict(type="queue_mutate", action=action, id=uuid.uuid4().hex,
                        generation=owner.generation, **identity, **fields,
                        **{key: row[key] for key in ("queue_id", "queue_seq", "text_seq")})

        denied = mutation(edge, "edit", text="Masked entry cannot be edited")
        observer.send(**denied)
        refusal = observer.until("error")
        self.assertEqual(refusal, {"type": "error", "id": denied["id"],
                                   "message": "stale controller generation"})
        owner.send(**denied)
        denied_reply = owner.result(denied["id"])
        self.assertEqual((denied_reply["status"], denied_reply["event"]),
                         ("rejected", "unavailable"))
        edit = mutation(only, "edit", text="New queued wording")
        owner.send(**edit)
        changed = owner.result(edit["id"])
        self.assertEqual((changed["status"], changed["event"], changed["draft_cleared"]),
                         ("committed", "future_turn_edited", 0))
        self.assertEqual(changed["expected"], {
            key: value for key, value in edit.items() if key not in ("type", "id", "text")
        } | {"text_sha256": digest(edit["text"])})
        owner.send(**edit)
        self.assertEqual(owner.result(edit["id"]), changed)
        owner.send(**dict(edit, text="Different duplicated text"))
        duplicate = owner.until("error")
        self.assertEqual(duplicate, {"type": "error", "id": edit["id"],
                                     "message": "request ID already used"})
        stale = mutation(only, "withdraw")
        owner.send(**stale)
        rejected = owner.result(stale["id"])
        self.assertEqual((rejected["status"], rejected["event"]), ("rejected", "conflict"))
        current, = page(edge["queue_seq"])["entries"]
        self.assertEqual(current, dict(only, text=edit["text"], text_seq=changed["seq"]))
        withdraw = mutation(current, "withdraw")
        owner.send(**withdraw)
        removed = owner.result(withdraw["id"])
        self.assertEqual((removed["status"], removed["event"], removed["draft_cleared"]),
                         ("committed", "future_turn_cancelled", 0))
        self.assertEqual(observer.receipt(withdraw["id"]), removed)
        unknown = uuid.uuid4().hex
        self.assertEqual(observer.receipt(unknown),
                         {"type": "result", "id": unknown, "status": "unknown"})
        self.assertEqual(page(edge["queue_seq"])["entries"], [])
        self.assertEqual(owner.draft()["revision"], draft["revision"])
        self.assertEqual(owner.draft()["text"], "Retained draft")
        self.assertEqual(len(self.provider.requests), 1)
        self.stop_managed(owner)

    def test_negotiated_turns_publish_edited_queue_and_consumed_steer(self):
        self.exchange()
        original = self.scope["watermark"]
        pairs = history.ProtectedHistoryTests.pair_request(self.scope, original)
        queued_id = uuid.uuid4().hex
        self.owner.send(type="queue", generation=self.owner.generation, id=queued_id,
                        text="Superseded queue entry", route="rollout")
        queued = self.owner.result(queued_id)
        self.assertEqual((queued["status"], queued["event"]), ("committed", "future_turn_queued"))
        self.assertEqual(len(self.provider.requests), 1)
        self.owner.send(type="detach", generation=self.owner.generation)
        self.owner.until("detached")

        terminal = self.managed_attach(self.configuration, self.journal)
        terminal.until(b"READY>", 8)
        os.write(terminal.master, b"/q 1e\r")
        terminal.until(b"edit 1", 8)
        edited_prompt = "Replacement from terminal"
        os.write(terminal.master, b"\x15" + edited_prompt.encode() + b"\r")
        edited = self.wait_event(self.journal, "future_turn_edited", after=queued["seq"])
        self.assertEqual(edited["data"]["text"], edited_prompt)
        self.assertEqual(len(self.provider.requests), 1)

        ready = threading.Event()
        release = threading.Event()
        self.addCleanup(release.set)
        steer_text = "Explicit steer for queued work"

        def respond(handler, request, sequence):
            if sequence == 2:
                self.assertEqual(self.provider.latest_user(request), edited_prompt)
                handler.send_response(200)
                handler.send_header("Content-Type", "text/event-stream")
                handler.send_header("Connection", "close")
                handler.end_headers()
                handler.wfile.write(event("response.created", response={
                    "id": "fixture-steer", "status": "in_progress", "output": [],
                }))
                handler.wfile.flush()
                ready.set()
                self.assertTrue(release.wait(8))
            elif sequence == 3:
                contents = [row.get("content") for row in request["input"]]
                self.assertEqual(contents.count(edited_prompt), 1)
                self.assertEqual(contents.count(steer_text), 1)
                self.assertNotIn("Superseded queue entry", contents)
                self.provider.reply(handler,
                    history.ProtectedHistoryTests.snapshot_response(sequence, "Queue answer", "plain"),
                    close_header=True)
            else:
                self.fail("unexpected synthetic dispatch")

        self.provider.runtime_handler = respond
        os.write(terminal.master, b"/next\r")
        self.assertTrue(ready.wait(8))
        active = self.wait_event(self.journal, "turn_started", after=edited["seq"])
        self.assertEqual(active["data"]["queue_seq"], queued["seq"])
        self.assertEqual(active["data"]["queue_id"], edited["data"]["queue_id"])
        os.close(terminal.master)
        terminal.master = None
        terminal.process.wait(timeout=8)
        owner = history.View(self.journal.parent)
        self.addCleanup(owner.close)
        owner.bind()
        steer_id = uuid.uuid4().hex
        owner.send(type="steer", generation=owner.generation, id=steer_id,
                   turn_id=active["data"]["turn_id"], text=steer_text)
        steer = owner.result(steer_id)
        self.assertEqual((steer["status"], steer["event"]), ("committed", "steering_added"))
        closed = self.wait_event(self.journal, "turn_completed", after=steer["seq"])
        release.set()
        final = read_boundary(self.journal)
        self.assertEqual(final["seq"], closed["seq"] + 1)
        page, = self.replies(dict(pairs, watermark=final, through=final["seq"], turns=1))
        self.assertEqual(page["type"], "protected_turns_page", page.get("reason"))
        self.assertEqual(page["proofs"][-1]["kind"], "queued")
        self.assertNotIn("input", page["proofs"][-1])
        self.assertEqual(page["proofs"][-1]["start"], active["seq"])
        self.assertEqual([row["text"] for row in page["rows"][-3:]],
                         [edited_prompt, steer_text, "Queue answer"])
        self.assertEqual([row["id"] for row in page["rows"][-3:-1]],
                         [f"event/{edited['seq']}/future_turn_edited",
                          f"event/{steer['seq']}/steering_added"])
        self.assertEqual(len(self.provider.requests), 3)
        self.assertEqual(self.provider.catalog_requests, [])
        self.stop_managed(owner)


if __name__ == "__main__":
    unittest.main()
