#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Verify private history using synthetic native journals and loopback transport."""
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

from store_history import READER, read_boundary, read_events
from test_provider_https import event
from test_remote_terminal import RemoteProcess
from test_session_view import BINARY, View, exact
from tmux_terminal import FakeResponses, write_irc_config


TRANSPORT = Path(__file__).resolve().with_name("snajpagent-transport")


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
        self.addCleanup(self.stop_managed, legacy)
        legacy_state = legacy.states[-1] if legacy.states else legacy.until("state")["state"]
        self.assertNotIn(field, legacy_state)
        self.assertNotIn("managed_new_off_v1", legacy_state)
        self.assertEqual(provider.requests, [])
        self.assertEqual(provider.catalog_requests, [])
        self.assertEqual(journal.read_bytes(), before)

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
        end = read_boundary(journal)
        fresh = View(journal.parent)
        self.addCleanup(fresh.close)
        self.wait_tail_state(fresh, end)
        expected = tail | {"phase": "interrupted", "end_seq": ended["seq"]}
        self.assertEqual(self.live_tail(fresh, end)["tail"], expected)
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
        observer = self.managed_new_observer(journal.parent, front)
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
            self.managed_goal_controls(configuration, journal, owner, observer, provider)
            return
        if goal_failure:
            self.managed_goal_detach(configuration, journal, owner, observer, provider,
                                     entered, release, replied, resumed,
                                     replace=goal_failure == 400)
            return
        terminal = self.wait_event(journal, "response_completed")
        self.assertEqual(len(provider.requests), 1)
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

    def managed_primary_selection_fault(self, sid, journal, owner, observer, provider):
        bound = read_boundary(journal)
        self.wait_tail_state(observer, bound)
        self.assertEqual(self.live_tail(observer, bound)["status"], "empty")
        state = owner.states[-1] if owner.states else owner.until("state")["state"]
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
        finally:
            resource.prlimit(pid, resource.RLIMIT_FSIZE, limits)
        owner.close()

        unknown = observer.receipt(request["id"])
        self.assertEqual((unknown["operation"], unknown["status"], unknown["seq"]),
                         ("select_primary", "unknown", 0))
        self.assertEqual(journal.read_bytes(), before)
        self.assertEqual(self.live_tail(observer, bound)["status"], "unavailable")

        recovered = View(journal.parent)
        self.addCleanup(recovered.close)
        recovered.bind()
        current = recovered.states[-1] if recovered.states else recovered.until("state")["state"]
        held = dict(request, id=uuid.uuid4().hex, generation=recovered.generation,
                    expected_settings_revision=current["settings_revision"])
        recovered.send(**held)
        self.assertEqual(recovered.result(held["id"])["event"],
                         "previous primary selection requires fresh recovery")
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
        self.assertEqual(first_pairs["rows"], initial["rows"])
        self.assertEqual(len(first_pairs["proofs"]), 1)

        state = owner.states[-1] if owner.states else owner.until("state")["state"]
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
        os.write(terminal.master, b"/model list\r")
        terminal.until_after(b"cache-only-model", b"READY>", 8)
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
        sent = owner.result(owner.submit(prompt))
        self.assertEqual((sent["status"], sent["event"]), ("committed", "input_received"))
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
        self.assertEqual(spare_page["rows"][2:], [
            {"id": f"event/{sent['seq']}/input_received", "role": "user",
             "text": "follow up <redacted:secret> then <redacted:secret>"},
            {"id": spare_page["proofs"][1]["response"] + "/0", "role": "assistant",
             "text": "answer <redacted:secret> then <redacted:secret>"},
        ])

        end_state = owner.until("state", lambda message:
            not message["state"]["active"] and message["state"]["seq"] >= spare_bound["seq"])["state"]
        restore_id = uuid.uuid4().hex
        restore = request(original_target, end_state, request_id=restore_id)
        owner.send(**restore)
        second_change = self.wait_event(journal, "model_selection_changed", spare_bound["seq"])
        owner.close()
        recovered = View(journal.parent)
        self.addCleanup(recovered.close)
        result = recovered.receipt(restore_id)
        self.assertEqual((result["operation"], result["status"], result["changed"],
                          result["seq"], result["event"]),
                         ("select_primary", "committed", True, second_change["seq"],
                          "model_selection_changed"))
        self.assertEqual(recovered.receipt(restore_id), result)
        restored = read_boundary(journal)
        restored_page = warm_cold(restored)
        self.assertEqual((restored_page["rows"], restored_page["proofs"]),
                         (spare_page["rows"], spare_page["proofs"]))
        self.assertEqual(len(provider.requests), provider_calls + 1)

        recovered.bind()
        owner = recovered
        provider.credential = key.read_text().strip()
        final = recovered.result(recovered.submit(prompt))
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
        self.assertEqual(final_page["rows"][4:], [
            {"id": f"event/{final['seq']}/input_received", "role": "user",
             "text": "follow up <redacted:secret> then <redacted:secret>"},
            {"id": final_page["proofs"][2]["response"] + "/0", "role": "assistant",
             "text": "answer <redacted:secret> then <redacted:secret>"},
        ])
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
    def split_history_response(sequence, secret, other):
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
        return opening + stream + event("response.completed",
            response={"id": f"fixture-{sequence}", "status": "completed", "output": [completed]})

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
            self.direct_checkpoint_refusal(journal, owner, provider)
            self.direct_checkpoint_after_input(journal, owner, provider)
            self.direct_uncertain_append(journal, owner, provider)
        if mode in ("repeat", "repeat-gap"):
            pager = self.open_protected(root, dotdir, sid, values)
            second_request = self.pair_request(first, second_bound)
            page = self.protected_reply(pager, values, second_request)
            self.assertEqual(page, {
                "type": "protected_pairs_page", "session": sid, "request": second_request,
                "page_watermark": second_bound, "proofs": second["proofs"],
                "rows": second["rows"], "next_before": 0, "more": False,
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
                self.assertEqual(newest["rows"][:4], second["rows"])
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
        outcome = passive.receipt(third["id"])
        deadline = time.monotonic() + 5
        while outcome["status"] == "pending" and time.monotonic() < deadline:
            time.sleep(.02)
            outcome = passive.receipt(third["id"])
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

    def direct_checkpoint_refusal(self, journal, owner, provider):
        # Measure a plain turn, then position the next turn so its final
        # closure reaches the maintenance threshold without running upkeep.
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
        self.wait_event(journal, "turn_completed", threshold - span)
        before = read_boundary(journal)
        self.assertEqual(before["seq"], threshold)
        self.assertEqual(self.checkpoint_sequence(journal), checkpoint)

        draft = owner.draft()
        count = len(provider.requests)
        events = read_events(journal)
        request = owner.direct_request("input held by checkpoint", before)
        owner.send(**request)
        rejected = owner.result(request["id"])
        self.assertEqual((rejected["status"], rejected["seq"], rejected["draft_cleared"]),
                         ("rejected", 0, 0))
        after = read_boundary(journal)
        self.assertEqual(after["seq"], before["seq"] + 1)
        self.assertEqual(self.checkpoint_sequence(journal), after["seq"])
        self.assertEqual(read_events(journal), events)
        self.assertEqual(owner.draft(), draft)
        self.assertEqual(len(provider.requests), count)
        passive = View(journal.parent)
        self.addCleanup(passive.close)
        self.assertEqual(passive.receipt(request["id"]), rejected)
        owner.send(**request)
        self.assertEqual(owner.result(request["id"]), rejected)
        self.assertEqual(read_boundary(journal), after)

        idle = next((state for state in reversed(owner.states) if state["seq"] == after["seq"]),
                    None)
        if idle is None:
            idle = owner.until("state", lambda msg: msg["state"]["seq"] == after["seq"])["state"]
        self.assertFalse(idle["active"])
        observed = {key: idle[key] for key in ("seq", "end", "sha256")}
        self.assertEqual(observed, after)
        fresh = owner.direct_request("fresh authorized input after upkeep", observed)
        owner.send(**fresh)
        committed = owner.result(fresh["id"])
        self.assertEqual((committed["status"], committed["seq"], committed["event"]),
                         ("committed", after["seq"] + 1, "input_received"))
        self.assertEqual(self.wait_event(journal, "input_received", after["seq"])["data"]["text"],
                         fresh["text"])
        self.wait_event(journal, "turn_completed", committed["seq"])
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
        os.write(replacement.master, b"/exit\r")
        replacement.wait(0)

    def managed_goal_controls(self, configuration, journal, owner, observer, provider):
        events = read_events(journal)
        self.assertEqual(sum(row["type"] == "turn_started" for row in events), 1)
        self.assertFalse(any(row["type"].startswith("goal_") for row in events))
        self.assertEqual(len(provider.requests), 4)
        denied = owner.result(owner.command("/goal portal mutation"))
        self.assertNotEqual(denied["status"], "committed")
        self.assertFalse(any(row["type"].startswith("goal_") for row in read_events(journal)))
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
        self.wait_event(journal, "turn_completed", blocked["seq"])
        terminal.until_after(b"idle: goal blocked", b"READY>", 8)
        self.assertEqual(len(provider.requests), 6)
        os.write(terminal.master, b"/goal resume\r")
        complete = self.wait_event(journal, "goal_completed")
        finished = self.wait_event(journal, "turn_completed", complete["seq"])
        observer.until("state", lambda msg: not msg["state"]["active"] and
                       msg["state"]["seq"] >= finished["seq"])
        self.assertEqual(len(provider.requests), 8)
        turns = [row["data"]["input_kind"] for row in read_events(journal)
                 if row["type"] == "turn_started"]
        self.assertEqual(turns, ["direct", "goal", "goal"])
        os.write(terminal.master, b"/exit\r")
        terminal.wait(0)

    def managed_new_frontend(self, root, args, digest=None, report=True, packet=False,
                             cwd=None, write_fault=False):
        if digest is not None:
            args = [*args[:10], digest, *args[11:]]
        receiver, sender = socket.socketpair(type=socket.SOCK_DGRAM if packet else socket.SOCK_STREAM)
        master, slave = pty.openpty()
        master_file = os.fdopen(master, "rb", buffering=0)
        self.addCleanup(master_file.close)
        try:
            receiver.settimeout(8)
            fcntl.ioctl(slave, termios.TIOCSWINSZ, struct.pack("HHHH", 30, 120, 0, 0))
            shim = ("import fcntl, os, sys, termios\n"
                    "os.setsid(); fcntl.ioctl(0, termios.TIOCSCTTY, 0)\n"
                    "if sys.argv[1] != '-':\n"
                    " fd = int(sys.argv[1]); os.dup2(fd, 3)\n"
                    " if fd != 3: os.close(fd)\n"
                    "os.execv(sys.argv[2], sys.argv[2:])")
            if write_fault:
                shim = "import signal\nsignal.signal(signal.SIGXFSZ, signal.SIG_IGN)\n" + shim
            command = [sys.executable, "-c", shim, str(sender.fileno()) if report else "-",
                       str(BINARY), *args]
            proc = subprocess.Popen(command, stdin=slave, stdout=slave, stderr=slave,
                pass_fds=(sender.fileno(),) if report else (), cwd=root if cwd is None else cwd,
                env={"HOME": str(root), "LANG": "C.UTF-8", "TERM": "xterm-256color",
                     "NO_PROXY": "127.0.0.1", "no_proxy": "127.0.0.1",
                     "https_proxy": "http://127.0.0.1:1", "ALL_PROXY": "http://127.0.0.1:1"})
            self.addCleanup(self.close_new_frontend, proc)
            sender.close()
            if digest is not None or not report or packet or cwd is not None:
                self.assertNotEqual(proc.wait(timeout=8), 0)
                if packet:
                    self.assertFalse(select.select([receiver], [], [], 0)[0])
                else:
                    self.assertEqual(receiver.recv(1), b"")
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

    def managed_new_observer(self, session, front):
        view = View(session)
        self.addCleanup(view.close)
        pid, uid, _ = struct.unpack("3i", view.peer.getsockopt(socket.SOL_SOCKET,
                                                              socket.SO_PEERCRED, 12))
        self.assertEqual(uid, os.geteuid())
        stat = Path(f"/proc/{pid}/stat").read_text().rsplit(")", 1)[1].split()
        self.assertEqual(int(stat[1]), front.pid)
        pidfd = os.pidfd_open(pid)
        self.addCleanup(os.close, pidfd)
        self.addCleanup(self.terminate_fixture_owner, pidfd)
        return view

    @staticmethod
    def close_new_frontend(proc):
        if proc.poll() is None:
            proc.terminate()
            proc.wait(timeout=5)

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
        try:
            receiver.settimeout(8)
            fcntl.ioctl(slave, termios.TIOCSWINSZ, struct.pack("HHHH", 30, 120, 0, 0))
            shim = ("import fcntl, os, sys\n"
                    "fds = [fcntl.fcntl(int(arg), fcntl.F_DUPFD_CLOEXEC, 5) "
                    "for arg in sys.argv[1:3]]\n"
                    "os.dup2(fds[0], 3); os.dup2(fds[1], 4)\n"
                    "os.execv(sys.argv[3], sys.argv[3:])")
            args = [sys.executable, "-c", shim, str(sender.fileno()), str(master), str(binary),
                    "--internal-session-owner", str(dotdir), "--new", name,
                    "--auth-dir", str(authdir)]
            launcher = subprocess.Popen(args, stdin=slave, stdout=slave, stderr=slave,
                pass_fds=(sender.fileno(), master), cwd=root,
                env={**os.environ, **offline, "HOME": str(root), "TERM": "xterm-256color"})
            sender.close()
            header = exact(receiver, 8)
            self.assertEqual(header[:4], b"SA\x05\x02")
            self.assertEqual(struct.unpack("<I", header[4:])[0], 32)
            sid = exact(receiver, 32).decode()
            self.assertEqual(launcher.wait(timeout=5), 0)
        finally:
            receiver.close()
            sender.close()
            os.close(slave)
            os.close(master)
        owner = View(dotdir / "sessions" / sid)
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
            self.assertLessEqual(len(frame), 512)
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
