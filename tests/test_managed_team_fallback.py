#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Qualify managed Teams with the production binary and disposable providers."""

from contextlib import closing
import errno
import fcntl
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
import os
from pathlib import Path
import select
import shlex
import signal
import ssl
import subprocess
import sys
import tempfile
import threading
import time
import unittest
import uuid

from store_history import journal_frames, read_boundary, read_events
from test_history_helper import ProtectedHistoryTests
from test_managed_irc import RELEASE, RELEASED
from test_managed_team_irc import CLIENT, HOST, RUN, RUNNING, ManagedTeamIRCTests, command
from test_provider_https import event, response, tool_response
from test_session_view import BINARY, View


CODEX_BASE = "https://chatgpt.com/backend-api/codex"
CODEX_PATH = "/backend-api/codex"
GATEWAY_PATH = "/v1/responses"
FALLBACK_MODEL = "gpt-6-luna"
OTHER_MODEL = "fixture-other-model"
GATEWAY_KEY = "fixture-native-team-gateway-key"
CODEX_KEY = "fixture-native-team-subscription-key"
RENEWED_KEY = "fixture-native-team-renewed-key"
REFRESH_KEY = "fixture-native-team-refresh-key"
OAUTH_PATH = "/oauth/token"
ACCOUNT = "fixture-native-team-account"
REVISION = "3" * 32
WATERMARK = ("seq", "end", "sha256")
SEARCH_DETAIL = "private hosted search fixture detail"
SEARCH_SOURCE = "https://example.test/hidden-search-source"


def hosted_search_response(sequence):
    if sequence == 1:
        return tool_response(1, name="irc_state", arguments={})
    body = response(text=f"hosted search answer {sequence} {CODEX_KEY}")
    if sequence != 2:
        return body

    completion = b'data: {"type": "response.completed"'
    opening, _, terminal = body.partition(completion)
    search = {"id": "search", "type": "web_search_call",
              "action": {"type": "search", "query": SEARCH_DETAIL}}
    activity = event("response.output_item.added", output_index=1,
                     item=dict(search, status="in_progress"))
    activity += event("response.output_item.done", output_index=1,
                      item=dict(search, status="completed", sources=[SEARCH_SOURCE]))
    return opening + activity + completion + terminal


def assistant_rows(count):
    identity = f"response-{count}"
    packet = event("response.created", response={"id": identity, "status": "in_progress", "output": []})
    for index in range(count):
        item = {"id": f"message-{index}", "type": "message", "status": "in_progress",
                "role": "assistant", "phase": "final_answer" if index == count - 1 else "commentary",
                "content": []}
        position = {"item_id": item["id"], "output_index": index, "content_index": 0}
        text = f"Assistant entry {index}"
        part = {"type": "output_text", "text": text, "annotations": []}
        packet += event("response.output_item.added", output_index=index, item=item)
        packet += event("response.content_part.added", **position, part=dict(part, text=""))
        packet += event("response.output_text.delta", **position, delta=text)
        packet += event("response.output_text.done", **position, text=text)
        packet += event("response.output_item.done", output_index=index,
                        item=dict(item, status="completed", content=[part]))
    return packet + event("response.completed", response={
        "id": identity, "status": "completed", "output": [],
        "usage": {"input_tokens": 1, "output_tokens": count, "total_tokens": count + 1}})


class Provider(BaseHTTPRequestHandler):
    def log_message(self, *_):
        pass

    def setup(self):
        super().setup()
        self.connection.settimeout(5)

    def reply(self, body, status=200):
        content_type = "text/event-stream"
        if isinstance(body, dict):
            body = json.dumps(body).encode()
            content_type = "application/json"
        self.send_response(status)
        self.send_header("Content-Type", content_type)
        self.send_header("Content-Length", str(len(body)))
        try:
            self.end_headers()
            self.wfile.write(body)
        except (BrokenPipeError, ConnectionResetError):
            # The cancellation fixture closes its in-flight request.
            pass

    def do_CONNECT(self):
        if (self.path not in ("chatgpt.com:443", "auth.openai.com:443") or
                isinstance(self.connection, ssl.SSLSocket)):
            self.send_error(403)
            return
        self.send_response(200, "Connection established")
        self.end_headers()
        self.wfile.flush()
        with self.server.tls.wrap_socket(self.connection, server_side=True) as tunnel:
            type(self)(tunnel, self.client_address, self.server)

    def record(self, body=None):
        with self.server.lock:
            self.server.calls.append((self.path, body))
            return sum(path == self.path for path, _ in self.server.calls)

    def credential(self, subscription):
        wanted = self.server.codex_key if subscription else GATEWAY_KEY
        account = ACCOUNT if subscription else None
        return (self.headers.get("Authorization") == "Bearer " + wanted and
                self.headers.get("ChatGPT-Account-Id") == account and
                isinstance(self.connection, ssl.SSLSocket) == subscription and
                (not subscription or self.headers.get("Host") == "chatgpt.com"))

    def do_GET(self):
        self.record()
        if not self.path.startswith(CODEX_PATH + "/models?client_version=") or not self.credential(
                subscription=True):
            self.send_error(403)
            return
        self.server.catalog_seen.set()
        if not self.server.catalog_release.wait(12):
            return self.reply({"error": {"code": "fixture_timeout"}}, 500)
        models = [{
            "slug": FALLBACK_MODEL,
            "visibility": "list",
            "priority": 0,
            "context_window": 120000,
            "default_reasoning_level": "low",
            "supported_reasoning_levels": [{"effort": "low", "description": "fixture"}],
            "available_access_programs": {"cyber": self.server.catalog_programs},
        }]
        if self.server.fixed_primary:
            models.append(dict(models[0], slug=OTHER_MODEL, priority=1,
                               default_reasoning_level="high",
                               supported_reasoning_levels=[
                                   {"effort": "high", "description": "fixture"}],
                               available_access_programs={"cyber": self.server.other_programs}))
        self.reply({"models": models})

    def do_POST(self):
        packet = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
        if self.path == OAUTH_PATH:
            self.record()
            if (not self.server.renew or not isinstance(self.connection, ssl.SSLSocket) or
                    self.headers.get("Host") != "auth.openai.com" or
                    self.headers.get("Authorization") is not None or
                    packet.get("grant_type") != "refresh_token" or
                    packet.get("refresh_token") != REFRESH_KEY):
                self.send_error(403)
                return
            self.server.codex_key = RENEWED_KEY
            self.reply({"access_token": RENEWED_KEY, "expires_in": 3600})
            return
        count = self.record(packet)
        if self.path == GATEWAY_PATH and self.credential(subscription=False):
            if self.server.runtime_response:
                return self.reply(self.server.runtime_response(count))
            if self.server.hosted_search:
                return self.reply(hosted_search_response(count))
            if self.server.fill_with_messages:
                return self.reply(assistant_rows(98 + count))
            if self.server.long_tool_cycles:
                cycles = self.server.long_tool_cycles
                if count <= cycles:
                    return self.reply(tool_response(count, name="irc_state", arguments={}))
                if count == cycles + 2:
                    return self.reply({"error": {"code": "service_unavailable"}}, 503)
                return self.reply(response(text=f"answer {count} {GATEWAY_KEY} then {CODEX_KEY}"))
            if self.server.direct:
                tools = [tool.get("name") for tool in packet.get("tools", [])]
                if tools != ["irc_send"]:
                    return self.send_error(403)
                return self.reply(tool_response(count, name="irc_send",
                    arguments={"text": f"direct private reply {CODEX_KEY}"}))
            if self.server.renew and count == 1:
                return self.reply(tool_response(10, name="irc_state", arguments={}))
            if count == (2 if self.server.renew else 1):
                self.server.gateway_seen.set()
                if not self.server.gateway_release.wait(8):
                    return self.reply({"error": {"code": "fixture_timeout"}}, 500)
                return self.reply({"error": {"code": self.server.failure}}, 503)
            answer = f"answer {CODEX_KEY} and {RENEWED_KEY}" if self.server.renew else None
            return self.reply(response(text=answer) if answer else response())
        if self.path == CODEX_PATH + "/responses" and self.credential(subscription=True):
            if self.server.runtime_response:
                return self.reply(self.server.runtime_response(count))
            if self.server.hosted_search:
                sequence = sum(path == self.path for path, _ in self.server.calls)
                return self.reply(hosted_search_response(sequence))
            if self.server.direct:
                if self.server.direct_partial:
                    return self.reply(response(partial=True))
                if sum(path == self.path for path, _ in self.server.calls) == 1:
                    if self.server.withdraw_after_tool:
                        self.server.catalog_programs = ["standard"]
                    if self.server.direct_goal_objective:
                        return self.reply(tool_response(11, name="create_goal",
                            arguments={"objective": self.server.direct_goal_objective}))
                    arguments = {"after_updates": 1} if self.server.direct_tool == "irc_compact" else {}
                    if self.server.direct_tool == "exec_command":
                        process = ('import time; from pathlib import Path; '
                                   'Path("process-started").write_text("started\\n"); time.sleep(30)')
                        arguments = {"cmd": f"exec {shlex.quote(sys.executable)} -c {shlex.quote(process)}",
                                     "yield_time_ms": 200}
                    return self.reply(tool_response(11, name=self.server.direct_tool, arguments=arguments))
                return self.reply(response(text=f"direct answer {GATEWAY_KEY} then {CODEX_KEY}"))
            return self.reply(tool_response(11, name="irc_state", arguments={}))
        self.send_error(404)


class ManagedTeamFallback(ManagedTeamIRCTests):
    def setUp(self):
        root = tempfile.TemporaryDirectory(prefix="sjfallback-")
        self.addCleanup(root.cleanup)
        self.root = Path(root.name)
        cert, key = self.root / "cert.pem", self.root / "key.pem"
        subprocess.run(["openssl", "req", "-x509", "-newkey", "rsa:2048", "-nodes", "-days", "1",
                        "-subj", "/CN=chatgpt.com", "-addext",
                        "subjectAltName=DNS:chatgpt.com,DNS:auth.openai.com",
                        "-keyout", str(key), "-out", str(cert)],
                       check=True, capture_output=True, timeout=5)
        tls = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        tls.load_cert_chain(cert, key)
        self.server = ThreadingHTTPServer(("127.0.0.1", 0), Provider)
        self.server.daemon_threads = False
        self.server.tls = tls
        self.server.lock = threading.Lock()
        self.server.calls = []
        self.server.failure = "service_unavailable"
        self.server.runtime_response = None
        self.server.long_tool_cycles = 0
        self.server.fill_with_messages = False
        self.server.renew = False
        self.server.direct = False
        self.server.hosted_search = False
        self.server.fixed_primary = False
        self.server.other_programs = ["standard", "daybreak_blue"]
        self.server.direct_tool = "irc_state"
        self.server.direct_goal_objective = None
        self.server.direct_partial = False
        self.server.withdraw_after_tool = False
        self.server.codex_key = CODEX_KEY
        self.server.gateway_seen = threading.Event()
        self.server.gateway_release = threading.Event()
        self.server.gateway_release.set()
        self.server.catalog_seen = threading.Event()
        self.server.catalog_release = threading.Event()
        self.server.catalog_release.set()
        self.server.catalog_programs = ["standard", "daybreak_red", "daybreak_blue"]
        thread = threading.Thread(target=self.server.serve_forever)
        thread.start()
        self.addCleanup(self.server.server_close)
        self.addCleanup(thread.join, 5)
        self.addCleanup(self.server.shutdown)
        self.addCleanup(self.server.gateway_release.set)
        self.addCleanup(self.server.catalog_release.set)
        self.endpoint = f"http://127.0.0.1:{self.server.server_port}"
        self.environment = {"SSL_CERT_FILE": str(cert), "HTTPS_PROXY": self.endpoint,
                            "https_proxy": self.endpoint, "ALL_PROXY": self.endpoint}
        self.auth = self.root / "auth"
        self.auth.mkdir(mode=0o700)
        self.write_credential(3600)

    def write_credential(self, expires_seconds, *, access=CODEX_KEY, revision=REVISION,
                         account=ACCOUNT):
        credential = self.auth / "codex.chatgpt.json"
        credential.write_text(json.dumps({
            "kind": "chatgpt", "base_url": CODEX_BASE, "access_token": access,
            "refresh_token": REFRESH_KEY, "account_id": account,
            "expires_at_ms": int(time.time() * 1000) + expires_seconds * 1000,
        }))
        credential.chmod(0o600)
        os.setxattr(credential, "user.snajpagent.auth-revision", revision.encode())

    def owner(self, name, peer=False, *, direct=None, refused=False, irc_v2=True, goal_policy=False,
              fixed_primary=False, fork=None, recovery=False,
              prompt=f"fixture Team input {GATEWAY_KEY} then {CODEX_KEY}"):
        root = self.root / name
        root.mkdir(mode=0o700)
        (root / "state").mkdir(mode=0o700)
        gateway = root / "key"
        gateway.write_text(GATEWAY_KEY + "\n")
        gateway.chmod(0o600)
        config = root / "frozen.ini"
        primary = "codex-lb" if direct is None else "codex"
        model = "gpt-6.2-sol" if direct is None else FALLBACK_MODEL
        effort = "high" if direct is None else "low"
        fallback = f"fallback_model = codex/{FALLBACK_MODEL}/low\n" if direct is None and irc_v2 else ""
        retry = "retry_auto = true\nmax_turn_retries = 1" if recovery else "retry_auto = false"
        daybreak = ("fallback_daybreak = true\n" if direct is None else
                    "primary_daybreak = true\n" if direct else "")
        private_pair = (f'[model-limit codex-lb/{FALLBACK_MODEL}]\nreasoning_efforts = ["low"]\n'
                        if direct is not None else "")
        other_pairs = (f'[model-limit codex-lb/{OTHER_MODEL}]\nreasoning_efforts = ["high"]\n'
                       f'[model-limit codex/{OTHER_MODEL}]\nreasoning_efforts = ["high"]\n'
                       if fixed_primary else "")
        config.write_text(f"""[agent]
provider = {primary}
model = {model}
reasoning_effort = {effort}
{fallback}{retry}
auto_update = false
read_agents_md = false
[provider codex-lb]
auth = api_key
base_url = {self.endpoint}/v1
api_key = {gateway}
exact_token_count = false
[provider codex]
auth = chatgpt
base_url = {CODEX_BASE}
exact_token_count = false
{daybreak}[model-limit codex/{FALLBACK_MODEL}]
reasoning_efforts = ["low"]
{private_pair}{other_pairs}[irc]
room_name = team
model_nick = {name}
operator_nick = operator_{name}
""")
        config.chmod(0o600)
        return self.launch(name, peer=peer, root=root, auth_dir=self.auth,
                           prompt=prompt,
                           environment=self.environment, refused=refused, irc_v2=irc_v2,
                           goal_policy=goal_policy, fixed_primary=fixed_primary, fork=fork)

    @staticmethod
    def watermark(state):
        return {key: state[key] for key in WATERMARK}

    def protected(self, owner, bound, anchor, *, sealed=None, before=0):
        view, journal, *_ = owner
        identify = ProtectedHistoryTests.file_identity
        # A sealed-only reader is distinct from the original journal producer.
        instance = uuid.uuid4().hex if sealed is not None else view.capabilities["instance"]
        request = dict(instance=instance, watermark=bound,
                       through=bound["seq"], before=before, turns=1,
                       directory=identify(journal.parent), journal=identify(journal), **anchor)
        if sealed is not None:
            request["sealed"] = sealed
        root = journal.parents[3]
        helper = subprocess.run(
            [str(BINARY), "--internal-history-v1", str(root / "state"), journal.parent.name,
             "protected"], input=json.dumps(request).encode() + b"\n", capture_output=True,
            timeout=10, cwd=root, env={"HOME": str(root)})
        self.assertEqual(helper.returncode, 0)
        self.assert_masked(helper.stdout.decode())
        ready, page = map(json.loads, helper.stdout.splitlines())
        self.assertEqual(ready, {"type": "protected_ready", "session": journal.parent.name})
        return page

    def assert_masked(self, value):
        for literal in (GATEWAY_KEY, CODEX_KEY, RENEWED_KEY, REFRESH_KEY, ACCOUNT):
            self.assertFalse(literal in value, "credential in protected readback")

    def start_team(self):
        lead, peer = self.owner("lead"), self.owner("peer", peer=True)
        for owner in (lead, peer):
            self.assertEqual(owner[0].states[-1]["managed_new_off_v1"], 1)
        receipt = lead[0].result(lead[0].submit(lead[6], request=lead[5]))
        self.assertEqual((receipt["status"], receipt["event"]), ("committed", "input_received"))
        self.attach(lead, peer, 1, 1)
        route = self.joined_room(lead)
        self.assertEqual(self.server.calls, [])
        command(self, peer, RUN, CLIENT, 0, RUNNING)
        command(self, lead, RUN, HOST, 0, RUNNING)
        return lead, peer, receipt["seq"], route

    def assert_exchange(self, lead, initial):
        view = lead[0]
        tail = view.until("state", lambda envelope:
            not envelope["state"]["active"] and
            envelope["state"].get("last_completed_response", {}).get("seq", 0) > initial)["state"]
        self.assertEqual(tail["provider"], "codex-lb")
        model_requests = [(path, body) for path, body in self.server.calls if body is not None]
        expected_paths = [GATEWAY_PATH, CODEX_PATH + "/responses", GATEWAY_PATH]
        expected_models = ["gpt-6.2-sol", FALLBACK_MODEL, "gpt-6.2-sol"]
        if self.server.renew:
            expected_paths.insert(0, GATEWAY_PATH)
            expected_models.insert(0, "gpt-6.2-sol")
        self.assertEqual([path for path, _ in model_requests], expected_paths)
        self.assertEqual(len([path for path, _ in self.server.calls
                              if path.startswith(CODEX_PATH + "/models?")]), 1)
        primary, fallback, continuation = [body for _, body in model_requests[-3:]]
        self.assertEqual([body["model"] for _, body in model_requests], expected_models)
        self.assertNotIn("access_programs", primary)
        self.assertEqual(fallback["access_programs"], {"cyber": "daybreak_blue"})
        self.assertEqual(fallback["reasoning"]["effort"], "low")
        self.assertNotIn("access_programs", continuation)
        for _, body in model_requests:
            self.assertEqual(sum(row.get("role") == "developer" and
                                 row.get("content") == "Scope for fixture role lead."
                                 for row in body["input"]), 1)
        def assert_tool_result(body, call):
            results = [row for row in body["input"] if
                       row.get("type") == "function_call_output" and row.get("call_id") == call]
            self.assertEqual(len(results), 1)
            self.assertIn("IRC room snapshot", json.dumps(results[0]))

        assert_tool_result(continuation, "call-11")
        if self.server.renew:
            for body in (primary, fallback, continuation):
                assert_tool_result(body, "call-10")
        return tail

    def release_team(self, lead, peer):
        command(self, lead, RELEASE, HOST, 0, RELEASED)
        command(self, peer, RELEASE, CLIENT, 0, RELEASED)

    def seal(self, owner):
        old_view, journal, *transport = owner
        old_view.close()
        view = View(journal.parent)
        self.addCleanup(view.close)
        idle_state = view.until("state")["state"]
        self.assertFalse(idle_state["active"])
        view.bind()
        cut = self.watermark(idle_state)
        proof = self.prepare_resume(view, journal, cut)
        self.assertEqual(proof["status"], "prepared", proof)
        old_view.fixture_frontend.close()
        self.assertTrue(select.select([old_view.fixture_pidfd], [], [], 5)[0])
        return (view, journal, *transport), cut, proof, idle_state

    def idle_after_terminal(self, view, journal, receipt, terminal="turn_completed"):
        deadline = time.monotonic() + 8
        while time.monotonic() < deadline:
            for row in read_events(journal):
                if row["seq"] > receipt["seq"] and row["type"] == terminal:
                    return view.until("state", lambda message: not message["state"]["active"] and
                                      message["state"]["seq"] >= row["seq"])["state"]
            time.sleep(.02)
        self.fail(f"missing {terminal} after input {receipt['seq']}")

    @staticmethod
    def turn_receipts(journal):
        # Optional public projections occupy a batch of their own. The semantic
        # decoder omits these records, including their input and close proofs.
        for _, _, batch in journal_frames(journal):
            first = int.from_bytes(batch[20:24], "little")
            if batch[first + 24:first + 28] == b"\x02\x80\x04\x00":
                size = int.from_bytes(batch[first:first + 8], "little")
                yield json.loads(batch[first + 32:first + size])

    def test_fresh_direct_preserves_future_timer_and_blocked_goal(self):
        self.assert_direct_preserves_future_timer(recurring=False)

    def test_fresh_direct_preserves_recurring_timer_and_blocked_goal(self):
        self.assert_direct_preserves_future_timer(recurring=True)

    def assert_direct_preserves_future_timer(self, *, recurring):
        wait_event = ProtectedHistoryTests.wait_event
        wake_text = "Resume the scheduled fixture work"

        def respond(sequence):
            if sequence == 2:
                return tool_response(sequence, name="create_goal",
                                     arguments={"source": "current_request"})
            if sequence == 3:
                return tool_response(sequence, name="update_goal", arguments={
                    "action": "block", "text": "wait for fixture operator", "wait_for": "operator"})
            if sequence == 4:
                return tool_response(sequence, name="timer",
                                     arguments={"delay_ms": 60000, "text": "superseded wake"})
            if sequence == 5:
                original = wait_event(self, journal, "timer_scheduled")
                return tool_response(sequence, name="timer", arguments={
                    "id": original["data"]["timer_id"], "delay_ms": 3000, "text": wake_text,
                    "recurring": recurring})
            return response(text=f"Timer fixture answer {sequence}")

        self.server.runtime_response = respond
        self.server.fixed_primary = True
        lead = self.owner("lead", goal_policy=True, fixed_primary=True)
        peer = self.owner("peer", peer=True)
        view, journal, _, _, _, request, prompt, _ = lead
        self.enable_goal_policy(view)
        initial = view.result(view.submit(prompt, request=request))
        self.assertEqual((initial["status"], initial["event"]), ("committed", "input_received"))
        self.attach(lead, peer, 1, 1)
        self.joined_room(lead)
        command(self, peer, RUN, CLIENT, 0, RUNNING)
        command(self, lead, RUN, HOST, 0, RUNNING)

        def direct(text, state):
            packet = view.direct_request(text, self.watermark(state))
            view.send(**packet)
            receipt = view.result(packet["id"])
            self.assertEqual((receipt["status"], receipt["event"], receipt["seq"]),
                             ("committed", "input_received", state["seq"] + 1), receipt)
            return packet, receipt

        original = self.idle_after_terminal(view, journal, initial)
        _, schedule = direct("Track the fixture, block the goal, and set a timer", original)
        settled = self.idle_after_terminal(view, journal, schedule)
        scope = view.goal_scope(settled)
        goal, = view.goal_page(scope)["goals"]
        self.assertEqual(goal["status"], "blocked")
        scheduled = [row for row in read_events(journal) if row["type"] == "timer_scheduled"]
        self.assertEqual(len(scheduled), 2)
        self.assertEqual(scheduled[0]["data"]["timer_id"], scheduled[1]["data"]["timer_id"])

        stale = view.direct_request("An older cut must still be refused", self.watermark(original))
        view.send(**stale)
        refusal = view.result(stale["id"])
        self.assertEqual((refusal["status"], refusal["event"], refusal["seq"]),
                         ("rejected", "stale direct input frontier", 0))
        packet, fresh = direct("One plain message before the timer", settled)
        self.assertEqual(view.receipt(packet["id"]), fresh)
        view.send(**packet)
        self.assertEqual(view.result(packet["id"]), fresh)
        first = wait_event(self, journal, "turn_completed", fresh["seq"])
        wake = wait_event(self, journal, "input_received", first["seq"])
        timer = scheduled[1]["data"]
        self.assertEqual((wake["data"]["origin"], wake["data"]["timer_id"], wake["data"]["text"]),
                         ("timer", timer["timer_id"], wake_text))
        received = wake["data"]["received_at_ms"]
        interval = timer.get("interval_ms", 0)
        self.assertEqual(bool(interval), recurring)
        self.assertGreaterEqual(received, timer["due_ms"])
        next_due = received + interval - (received - timer["due_ms"]) % interval if interval else 0
        self.assertEqual(wake["data"]["next_due_ms"], next_due)
        self.idle_after_terminal(view, journal, wake)
        events = read_events(journal)
        self.assertEqual([row["seq"] for row in events if row["type"] == "input_received"
                          and row["data"].get("origin") == "timer"], [wake["seq"]])
        self.assertEqual([row["seq"] for row in events if row["type"] == "input_received"
                          and row["data"]["text"] == packet["text"]], [fresh["seq"]])
        self.assertFalse(any(row["type"] in ("timer_cancelled", "goal_resumed") for row in events))

    def test_fresh_direct_goal_after_settled_provider_failure(self):
        failed_prompt = "Check the first fixture configuration."
        goal_prompt = "Verify the next fixture configuration."
        lost_prompt = "Check the fixture with partial output."
        denied_prompt = "Verify the fixture after protection loss."
        failure = event("response.failed", response={"error": {
            "code": "no_accounts", "message": "fixture provider unavailable",
        }})

        def respond(sequence):
            if sequence in (2, 3):
                return failure
            if sequence == 4:
                return tool_response(sequence, name="create_goal",
                                     arguments={"source": "current_request"})
            if sequence == 6:
                return tool_response(sequence, name="update_goal", arguments={"action": "complete"})
            if sequence in (8, 9):
                return response(partial=True) + failure
            if sequence == 10:
                return tool_response(sequence, name="create_goal",
                                     arguments={"source": "current_request"})
            return response(text=f"fixture answer {sequence} {GATEWAY_KEY} {CODEX_KEY}")

        self.server.runtime_response = respond
        self.server.fixed_primary = True
        lead = self.owner("lead", goal_policy=True, fixed_primary=True, recovery=True)
        peer = self.owner("peer", peer=True)
        view, journal, _, _, _, request, prompt, _ = lead
        self.enable_goal_policy(view)
        initial = view.result(view.submit(prompt, request=request))
        self.assertEqual((initial["status"], initial["event"]), ("committed", "input_received"))
        self.attach(lead, peer, 1, 1)
        self.joined_room(lead)
        command(self, peer, RUN, CLIENT, 0, RUNNING)
        command(self, lead, RUN, HOST, 0, RUNNING)

        def submit(text, state):
            cut = self.watermark(state)
            self.assertEqual(cut, read_boundary(journal))
            self.assertNotIn("protected_direct_revision", state)
            packet = view.direct_request(text, cut)
            view.send(**packet)
            receipt = view.result(packet["id"])
            self.assertEqual((receipt["status"], receipt["event"], receipt["seq"]),
                             ("committed", "input_received", cut["seq"] + 1), receipt)
            return receipt

        anchor = {"initial": {"seq": initial["seq"], "id": request}}
        settled = self.idle_after_terminal(view, journal, initial)
        before = self.protected(lead, self.watermark(settled), anchor)
        self.assertEqual(before["type"], "protected_turns_page", before)
        pair = {key: settled[key] for key in ("provider", "model", "effort")}
        selection = self.send_primary_selection(view, pair["provider"], pair["model"],
                                                pair["effort"], settled["settings_revision"])
        selected = view.result(selection)
        self.assertEqual((selected["status"], selected["changed"], selected["applied"],
                          selected["boundary"]),
                         ("committed", False, pair, self.watermark(settled)), selected)
        failed_input = submit(failed_prompt, settled)
        failed = self.idle_after_terminal(view, journal, failed_input, "turn_failed")
        failed_events = [event for event in read_events(journal) if event["seq"] > failed_input["seq"]]
        self.assertEqual([event["type"] for event in failed_events if event["type"] in
                          ("response_failed", "turn_recovery", "turn_failed", "goal_started")],
                         ["response_failed", "turn_recovery", "response_failed", "turn_failed"])
        self.assertEqual(failed["active_goal_count"], 0)
        self.assertEqual(len(self.server.calls), 3)
        self.assertEqual([row["start"] for row in self.turn_receipts(journal)], [initial["seq"]])

        fresh = submit(goal_prompt, failed)
        goal_state = view.until("state", lambda message:
            not message["state"]["active"] and not message["state"]["active_goal_count"] and
            message["state"]["goal_set_revision"] > fresh["seq"] and
            message["state"].get("last_completed_response", {}).get("seq", 0) > fresh["seq"])["state"]
        scope = view.goal_scope(goal_state)
        goal, = view.goal_page(scope)["goals"]
        self.assertEqual(goal["status"], "completed")
        self.assertEqual(view.goal_field(scope, goal["id"], "objective")["value"], goal_prompt)
        self.assertEqual([path for path, _ in self.server.calls], [GATEWAY_PATH] * 7)
        create, = [tool for tool in self.server.calls[3][1]["tools"]
                   if tool.get("name") == "create_goal"]
        self.assertEqual(create["parameters"]["required"], ["source"])
        self.assertEqual(self.protected(lead, self.watermark(goal_state), anchor)["type"],
                         "coverage_hold")
        initial_turn, fresh_turn, goal_turn = self.turn_receipts(journal)
        self.assertEqual(initial_turn["start"], initial["seq"])
        self.assertEqual(fresh_turn["input"], dict(source="submit", request=fresh["id"], seq=fresh["seq"]))
        self.assertEqual(goal_turn["kind"], "goal")
        self.assert_masked(json.dumps([initial_turn, fresh_turn, goal_turn]))

        lost = self.idle_after_terminal(view, journal, submit(lost_prompt, goal_state), "turn_failed")
        denied = self.idle_after_terminal(view, journal, submit(denied_prompt, lost))
        self.assertEqual(denied["goal_set_revision"], goal_state["goal_set_revision"])
        self.assertEqual([path for path, _ in self.server.calls], [GATEWAY_PATH] * 11)
        create, = [tool for tool in self.server.calls[9][1]["tools"]
                   if tool.get("name") == "create_goal"]
        self.assertEqual(create["parameters"]["required"], ["objective"])
        events = read_events(journal)
        self.assertEqual([event["data"]["text"] for event in events if
                          event["type"] == "input_received"],
                         [prompt, failed_prompt, goal_prompt, lost_prompt, denied_prompt])
        self.assertTrue(any(event["type"] == "response_failed" and
                            goal_state["seq"] < event["seq"] <= lost["seq"] and
                            event["data"]["partial_public"] for event in events))
        self.release_team(lead, peer)
        view.close()
        with closing(View(journal.parent)) as owner:
            state = owner.until("state")["state"]
            owner.bind()
            proof = self.prepare_resume(owner, journal, self.watermark(state))
            self.assertEqual(proof["status"], "rejected", proof)
            self.assertEqual(proof["event"], "protected Team history is unavailable")

    def test_solo_v1_fresh_direct_after_settled_provider_failure(self):
        self.assert_solo_v1_failure_continuity(direct=False)

    def test_gateway_solo_v1_fresh_direct_after_settled_provider_failure(self):
        self.assert_solo_v1_failure_continuity(direct=None)

    def assert_solo_v1_failure_continuity(self, direct):
        self.server.direct = direct is not None
        path, secret = (CODEX_PATH + "/responses", CODEX_KEY) if self.server.direct else (
            GATEWAY_PATH, GATEWAY_KEY)
        failure = event("response.failed", response={"error": {
            "code": "no_accounts", "message": "fixture provider unavailable",
        }})
        self.server.runtime_response = lambda sequence: (
            failure if sequence <= 2 else response(text=f"fresh answer {secret}"))
        solo = self.owner("solo", direct=direct, irc_v2=False, goal_policy=True, recovery=True)
        view, journal, _, _, _, request, prompt, _ = solo
        self.enable_goal_policy(view)
        initial = view.result(view.submit(prompt, request=request))
        self.assertEqual(initial["status"], "committed")
        failed = self.idle_after_terminal(view, journal, initial, "turn_failed")
        self.assertEqual([row["type"] for row in read_events(journal) if row["type"] in
                          ("response_failed", "turn_recovery", "turn_failed")],
                         ["response_failed", "turn_recovery", "response_failed", "turn_failed"])
        self.assertEqual(list(self.turn_receipts(journal)), [])
        cut = self.watermark(failed)
        self.assertEqual(cut, read_boundary(journal))
        self.assertNotIn("protected_direct_revision", failed)
        send = view.direct_request("Fresh Solo request after a closed failure", cut)
        view.send(**send)
        fresh = view.result(send["id"])
        self.assertEqual((fresh["status"], fresh["event"], fresh["seq"]),
                         ("committed", "input_received", cut["seq"] + 1), fresh)
        done = self.idle_after_terminal(view, journal, fresh)
        turn, = self.turn_receipts(journal)
        self.assertEqual(turn["input"], dict(source="submit", request=send["id"], seq=fresh["seq"]))
        self.assertEqual(turn["rows"][-1]["text"], "fresh answer <redacted:secret>")
        self.assertEqual([endpoint for endpoint, body in self.server.calls if body is not None],
                         [path] * 3)
        self.assertNotIn("protected_direct_revision", done)
        anchor = {"initial": {"seq": initial["seq"], "id": request}}
        self.assertEqual(self.protected(solo, self.watermark(done), anchor)["type"], "coverage_hold")
        stopped = self.prepare_resume(view, journal, self.watermark(done))
        if self.server.direct:
            self.assertEqual((stopped["status"], stopped["event"]),
                             ("rejected", "protected Team history is unavailable"))
        else:
            self.assertEqual(stopped["status"], "prepared", stopped)
            self.assertFalse(stopped["direct_covered"])

    def test_long_tool_turn_keeps_history_fallback_and_resume(self):
        cycles = 51
        self.server.long_tool_cycles = cycles
        lead, peer, initial, _ = self.start_team()
        view, journal, *_ = lead
        tail = view.until("state", lambda envelope:
            not envelope["state"]["active"] and
            envelope["state"].get("last_completed_response", {}).get("seq", 0) > initial
        )["state"]
        anchor = {"initial": {"seq": initial, "id": lead[5]}}
        page = self.protected(lead, self.watermark(tail), anchor)
        self.assertEqual(page["type"], "protected_turns_page", page.get("reason"))
        self.assertEqual([proof["v"] for proof in page["proofs"]], [4])
        rows = page["rows"]
        self.assertEqual([row["role"] for row in rows], ["user"] + ["tool"] * 98 + ["assistant"])
        self.assertEqual([row["text"] for row in rows[1:-1]], ["Tool started", "Tool finished"] * 49)
        self.assertEqual(rows[0]["text"],
                         "fixture Team input <redacted:secret> then <redacted:secret>")
        self.assertEqual(rows[-1]["text"], f"answer {cycles + 1} <redacted:secret> then <redacted:secret>")
        self.assertEqual(len([body for path, body in self.server.calls if path == GATEWAY_PATH]),
                         cycles + 1)

        send = view.direct_request("Follow up after the long turn", self.watermark(tail))
        view.send(**send)
        receipt = view.result(send["id"])
        self.assertEqual(receipt["status"], "committed", receipt)
        view.until("state", lambda envelope:
            not envelope["state"]["active"] and
            envelope["state"].get("last_completed_response", {}).get("seq", 0) > receipt["seq"])
        paths = [path.split("?", 1)[0] for path, _ in self.server.calls]
        self.assertEqual(paths[cycles + 1:],
                         [GATEWAY_PATH, CODEX_PATH + "/models", CODEX_PATH + "/responses", GATEWAY_PATH])

        self.release_team(lead, peer)
        stopped, cut, proof, _ = self.seal(lead)
        self.assertIs(proof["direct_covered"], True)
        newest = self.protected(stopped, cut, anchor, sealed=cut)
        self.assertEqual([group["v"] for group in newest["proofs"]], [4])
        self.assertTrue(newest["more"])
        older = self.protected(stopped, cut, anchor, sealed=cut, before=newest["next_before"])
        self.assertEqual((older["rows"], older["proofs"], older["more"]),
                         (rows, page["proofs"], False))

        files = [path.stat() for path in (journal.parent, journal.with_name("lock"), journal)]
        identities = ":".join(str(value) for info in files for value in (info.st_dev, info.st_ino))
        resume_cut = (identities + ":{seq}:{end}:{sha256}".format(**cut) +
                      f":{initial}:{lead[5]}:{proof['auth_revision']}")
        restored = self.launch("lead", root=journal.parents[3],
                               resume=(journal.parent.name, resume_cut), auth_dir=self.auth,
                               environment=self.environment)
        self.assertFalse(restored[0].states[-1]["active"])
        self.assertEqual(len(self.server.calls), len(paths))

    def assert_hosted_search_keeps_full_protection(self, direct):
        self.server.hosted_search = True
        lead, peer, initial, tail = self.start_fixed_primary(direct)
        view, journal, *_ = lead
        anchor = {"initial": {"seq": initial, "id": lead[5]}}
        events = read_events(journal)
        self.assertEqual([row["type"] for row in events if row["type"].startswith("hosted_")],
                         ["hosted_search_started", "hosted_search_finished"])
        self.assertIn(SEARCH_DETAIL, json.dumps(events))
        self.assertIn(SEARCH_SOURCE, json.dumps(events))
        page = self.protected(lead, self.watermark(tail), anchor)
        self.assertEqual(page["type"], "protected_turns_page", page)
        self.assertEqual([proof["v"] for proof in page["proofs"]], [4])
        self.assertEqual([row["text"] for row in page["rows"][1:]],
                         ["Tool started", "Tool finished",
                          "hosted search answer 2 <redacted:secret>"])
        self.assertNotIn(SEARCH_DETAIL, json.dumps(page))
        self.assertNotIn(SEARCH_SOURCE, json.dumps(page))

        send = view.direct_request("Follow up after hosted search", self.watermark(tail))
        view.send(**send)
        receipt = view.result(send["id"])
        self.assertEqual(receipt["status"], "committed", receipt)
        later = view.until("state", lambda envelope:
            not envelope["state"]["active"] and
            envelope["state"].get("last_completed_response", {}).get("seq", 0) > receipt["seq"]
        )["state"]
        newest = self.protected(lead, self.watermark(later), anchor)
        self.assertEqual([proof["v"] for proof in newest["proofs"]], [4, 4])
        self.assertEqual(newest["proofs"][0], page["proofs"][0])
        self.assertEqual(newest["rows"][:-2], page["rows"])
        self.assertEqual([row["text"] for row in newest["rows"][-2:]],
                         ["Follow up after hosted search", "hosted search answer 3 <redacted:secret>"])
        requests = [(path, body) for path, body in self.server.calls if body is not None]
        self.assertEqual([path for path, _ in requests],
                         [CODEX_PATH + "/responses" if direct else GATEWAY_PATH] * 3)
        self.assertEqual(sum(row.get("type") == "function_call_output" and
                             row.get("call_id") == "call-1" for row in requests[1][1]["input"]), 1)

        self.send_room(lead, f"Room after hosted search {CODEX_KEY}", self.joined_room(lead))
        self.room_message(peer, "Room after hosted search <redacted:secret>")
        request = "lead: Check the hosted search follow-up"
        self.send_room(peer, request, self.joined_room(peer))
        view.until("state", lambda envelope:
            not envelope["state"]["active"] and
            envelope["state"].get("last_completed_response", {}).get("seq", 0) > later["seq"])
        self.room_message(lead, request)
        self.assertIn(request, json.dumps(self.server.calls[-1][1]))
        self.release_team(lead, peer)
        _, _, proof, _ = self.seal(lead)
        self.assertTrue(proof["direct_covered"])

    def test_fixed_gateway_hosted_search_keeps_full_protection(self):
        self.assert_hosted_search_keeps_full_protection(None)

    def test_fixed_daybreak_hosted_search_keeps_full_protection(self):
        self.assert_hosted_search_keeps_full_protection(True)

    def cold_owner_witness(self, owner, *, enrolled=True):
        view, journal, *_ = owner
        instance = view.capabilities["instance"]
        path = journal.with_name(".managed-cold.json")
        raw = path.read_text()
        witness = json.loads(raw)
        self.assertEqual(raw, json.dumps(witness, separators=(",", ":")) + "\n")
        fields = {"schema", "session", "instance", "directory", "lock", "journal", "startup"}
        if enrolled:
            fields.add("auth_revision")
        self.assertEqual(set(witness), fields)
        self.assertEqual((witness["schema"], witness["session"], witness["instance"]),
                         (1, journal.parent.name, instance))
        self.assertEqual(path.stat().st_mode & 0o777, 0o600)
        self.assert_masked(raw)
        for field, inode in (("directory", journal.parent), ("lock", journal.with_name("lock")),
                             ("journal", journal)):
            self.assertEqual(witness[field], ProtectedHistoryTests.file_identity(inode))
        return witness

    def test_gateway_only_cold_witness_has_no_enrollment(self):
        peer = self.launch("gateway-peer", peer=True)
        witness = self.cold_owner_witness(peer, enrolled=False)
        self.assertEqual(witness["startup"], read_boundary(peer[1]))
        self.assertFalse(peer[-1].requests)

    def test_cold_owner_enrollment_survives_an_unprepared_stop(self):
        self.server.hosted_search = True
        lead, peer, initial, tail = self.start_fixed_primary(None)
        view, journal, *_ = lead
        peer_view, peer_journal, *_ = peer
        witness = self.cold_owner_witness(lead)
        peer_witness = self.cold_owner_witness(peer)
        self.assertLess(witness["startup"]["seq"], initial)
        revision = witness["auth_revision"]
        self.assertEqual(peer_witness["auth_revision"], revision)
        startup = peer_view.states[-1]["startup"]
        calls = len(self.server.calls)

        def memberships(state):
            return {row["route"]["identity"]: row["route"]["membership"]
                    for row in state["channels"] if row["joined"] and
                    row["connected"][row["route"]["identity"]]}

        prior_rooms = []
        for path in (journal, peer_journal):
            with closing(View(path.parent)) as observer:
                prior = memberships(observer.until("state")["state"])
                self.assertEqual(set(prior), {"agent", "operator"})
                prior_rooms.append(prior)

        for owner in (view, peer_view):
            signal.pidfd_send_signal(owner.fixture_pidfd, signal.SIGKILL)
        for owner in (view, peer_view):
            self.assertTrue(select.select([owner.fixture_pidfd], [], [], 5)[0])

        def prefix(path, proof):
            files = [proof[name][key] for name in ("directory", "lock", "journal")
                     for key in ("dev", "ino")]
            return ":".join(files) + ":{seq}:{end}:{sha256}".format(**read_boundary(path))

        lead_cut = prefix(journal, witness) + f":{initial}:{lead[5]}"
        peer_cut = (prefix(peer_journal, peer_witness) +
                    ":peer:{end}:{sha256}:{context_sha256}".format(**startup))
        launch = dict(root=journal.parents[3], auth_dir=self.auth, environment=self.environment,
                      goal_policy=True, fixed_primary=True)
        wrong_revision = ("4" if revision[0] != "4" else "5") + revision[1:]
        for cut in (lead_cut, f"{lead_cut}:{wrong_revision}"):
            self.launch("lead", resume=(journal.parent.name, cut), refused=True, **launch)
        self.assertEqual(self.cold_owner_witness(lead), witness)
        restored = self.launch("lead", resume=(journal.parent.name, f"{lead_cut}:{revision}"),
                               **launch)
        peer_restored = self.launch("peer", root=peer_journal.parents[3], auth_dir=self.auth,
                                    environment=self.environment,
                                    resume=(peer_journal.parent.name, f"{peer_cut}:{revision}"))
        self.assertEqual(len(self.server.calls), calls)
        for original, successor in ((witness, restored), (peer_witness, peer_restored)):
            next_witness = self.cold_owner_witness(successor)
            self.assertEqual(next_witness["session"], original["session"])
            self.assertNotEqual(next_witness["instance"], original["instance"])
            self.assertEqual(next_witness["auth_revision"], revision)

        self.attach(restored, peer_restored, 1, 1)
        for successor, prior in zip((restored, peer_restored), prior_rooms):
            with closing(View(successor[1].parent)) as observer:
                observer.until("state", lambda row: (current := memberships(row["state"])) and
                               current.keys() == prior.keys() and
                               all(current[key] != prior[key] for key in current))
        command(self, peer_restored, RUN, CLIENT, 0, RUNNING)
        command(self, restored, RUN, HOST, 0, RUNNING)
        new_view = restored[0]
        scope = new_view.goal_scope(new_view.states[-1])
        enabled = tail["managed_goal_policy_v1"]["enabled"]
        for action, generation in (("hold", 0), ("install", 1), ("activate", 1)):
            operation = uuid.uuid4().hex
            new_view.send(type="goal_policy", action=action, enabled=enabled, id=operation,
                          generation=new_view.generation, policy_generation=generation, **scope)
            self.assertEqual(new_view.result(operation)["status"], "committed")
        received = new_view.result(new_view.submit("One new request after cold rejoin"))
        self.assertEqual(received["status"], "committed", received)
        self.completed(new_view, received["seq"])
        self.assertEqual(len(self.server.calls), calls + 1)
        events = read_events(journal)
        self.assertEqual([row["seq"] for row in events if row["type"] == "input_received"],
                         [initial, received["seq"]])

    def test_substantive_rows_keep_the_projection_limit(self):
        self.server.fill_with_messages = True
        lead, peer, initial, _ = self.start_team()
        view = lead[0]

        def settled(sequence):
            return view.until("state", lambda envelope:
                not envelope["state"]["active"] and
                envelope["state"].get("last_completed_response", {}).get("seq", 0) > sequence
            )["state"]

        anchor = {"initial": {"seq": initial, "id": lead[5]}}
        tail = settled(initial)
        page = self.protected(lead, self.watermark(tail), anchor)
        self.assertEqual(page["type"], "protected_turns_page", page.get("reason"))
        self.assertEqual([row["role"] for row in page["rows"]], ["user"] + ["assistant"] * 99)
        self.assertEqual([row["text"] for row in page["rows"][1:]],
                         [f"Assistant entry {index}" for index in range(99)])

        send = view.direct_request("Follow up with more public messages", self.watermark(tail))
        view.send(**send)
        receipt = view.result(send["id"])
        self.assertEqual(receipt["status"], "committed", receipt)
        overflow = self.protected(lead, self.watermark(settled(receipt["seq"])), anchor)
        self.assertEqual(overflow["type"], "coverage_hold")
        self.assertEqual([path for path, _ in self.server.calls], [GATEWAY_PATH, GATEWAY_PATH])
        self.release_team(lead, peer)

    def test_exact_fallback_then_gateway_and_covered_peer_cut(self):
        lead, peer, initial, route = self.start_team()
        tail = self.assert_exchange(lead, initial)
        lead_anchor = {"initial": {"seq": initial, "id": lead[5]}}
        lead_page = self.protected(lead, self.watermark(tail), lead_anchor)
        self.assertEqual(lead_page["type"], "protected_turns_page", lead_page.get("reason"))
        self.assertEqual([row["text"] for row in lead_page["rows"]],
                         ["fixture Team input <redacted:secret> then <redacted:secret>",
                          "Tool started", "Tool finished", "HTTPS answer once"])
        invalid = {"initial": {"seq": initial, "id": "0" * 32}}
        self.assertEqual(self.protected(lead, self.watermark(tail), invalid)["type"],
                         "coverage_hold")

        raw_secrets = f"{GATEWAY_KEY} and {CODEX_KEY}"
        masked_secrets = "<redacted:secret> and <redacted:secret>"
        old_room = f"passive fixture Team chat {masked_secrets}"
        self.send_room(lead, f"passive fixture Team chat {raw_secrets}", route)
        old = self.room_message(peer, old_room)
        self.assertEqual(old["nick"], "operator_lead")

        peer_view = peer[0]
        opened = peer_view.result(peer_view.command("/query operator_lead"))
        self.assertEqual(opened["status"], "completed")
        query = opened["selection"]
        self.assertEqual((query["identity"], query["peer"]), ("operator", "operator_lead"))
        query_message = f"operator query {masked_secrets}"
        receipt = peer_view.result(peer_view.submit(f"operator query {raw_secrets}", route=query))
        self.assertEqual((receipt["status"], receipt["event"]), ("committed", "irc_event_v2"))
        self.assertEqual(self.server.calls[-1][0], GATEWAY_PATH)
        self.assertEqual(len(self.server.calls), 4)

        self.release_team(lead, peer)
        stopped_peer, peer_bound, proof, idle_state = self.seal(peer)
        peer_view, peer_journal, *_ = stopped_peer
        startup = idle_state["startup"]
        self.assertIs(proof["direct_covered"], True)
        self.assertEqual(proof["startup"], startup)
        self.assertNotIn("initial_seq", proof)
        self.assertTrue(proof["auth_revision"].startswith(REVISION + "."))
        page = self.protected(stopped_peer, peer_bound, {"startup": startup}, sealed=peer_bound)
        self.assertEqual((page["type"], page["rows"], page["proofs"], page["more"]),
                         ("protected_turns_page", [], [], False))

        stored = b"".join(frame for _, _, frame in journal_frames(peer_journal))
        self.assertTrue(old_room.encode() in stored, "missing masked room body in journal")
        self.assertTrue(query_message.encode() in stored, "missing masked query body in journal")
        self.assert_masked(stored.decode(errors="replace"))

        files = [path.stat() for path in
                 (peer_journal.parent, peer_journal.with_name("lock"), peer_journal)]
        prefix = ":".join(str(value) for info in files for value in (info.st_dev, info.st_ino))
        cut = (prefix + ":{seq}:{end}:{sha256}".format(**peer_bound) +
               ":peer:{end}:{sha256}:{context_sha256}".format(**startup))
        root = peer_journal.parents[3]
        for invalid in (cut, cut + ":" + proof["auth_revision"].replace(REVISION, "4" * 32)):
            self.launch("peer", root=root, resume=(peer_journal.parent.name, invalid),
                        refused=True, environment=self.environment, auth_dir=self.auth)
        resumed = self.launch("peer", root=root,
                              resume=(peer_journal.parent.name, cut + ":" + proof["auth_revision"]),
                              environment=self.environment, auth_dir=self.auth)
        self.assertEqual(resumed[0].states[-1]["startup"], startup)
        self.assertNotEqual(resumed[0].capabilities["instance"], peer_view.capabilities["instance"])

        with closing(View(resumed[1].parent)) as reader:
            scope = self.chat_scope(reader, reader.until("state")["state"], query)
            reader.send(type="irc_read", retained=1, **scope)
            page = reader.until("irc_read")
            self.assertEqual((page["status"], page["retained"]), ("ok", 1))
            self.assert_masked(json.dumps(page))
            self.assertTrue(any(row["text"] == query_message for row in page["rows"]))
            for wrong in ({**query, "peer": "operator_other"}, {**query, "identity": "agent"}):
                reader.send(type="irc_read", retained=1, **{**scope, "route": wrong})
                self.assertEqual(reader.until("irc_read")["status"], "unavailable")

        self.attach(lead, resumed, 2, 1)
        route = self.joined_room(lead)
        command(self, resumed, RUN, CLIENT, 0, RUNNING)
        command(self, lead, RUN, HOST, 0, RUNNING)
        self.send_room(lead, f"passive chat after Resume {raw_secrets}", route)
        fresh = self.room_message(resumed, f"passive chat after Resume {masked_secrets}")
        self.assertEqual(fresh["nick"], "operator_lead")
        self.assertLessEqual(old["seq"], peer_bound["seq"])
        self.assertGreater(fresh["seq"], peer_bound["seq"])
        with closing(View(resumed[1].parent)) as reader:
            state, route = self.room_state(reader, fresh["seq"] - 1)
            reader.send(type="irc_read", **self.chat_scope(reader, state, route))
            latest = reader.until("irc_read")
            reader.send(type="irc_read",
                        **self.chat_scope(reader, state, route, peer_bound["seq"] + 1))
            older = reader.until("irc_read")
        self.assertEqual((latest["status"], older["status"]), ("ok", "ok"))
        self.assert_masked(json.dumps([latest, older]))
        # Rejoining can append an IRC history copy of the same stream message.
        retained = [row for row in latest["rows"] if row["text"] == old_room]
        self.assertEqual(len(retained), 1)
        self.assertEqual((retained[0]["stream"], retained[0]["sequence"], retained[0]["nick"]),
                         (old["stream"], old["sequence"], old["nick"]))
        self.assertEqual([row for row in latest["rows"] if row["text"] == fresh["text"]],
                         [fresh])
        self.assertIn(old, older["rows"])
        self.assertTrue(all(row["seq"] <= peer_bound["seq"] for row in older["rows"]))
        self.assertEqual(len(self.server.calls), 4)
        self.release_team(lead, resumed)

    def test_shared_renewal_retains_masked_chat_and_cold_proofs(self):
        self.write_credential(45)
        self.server.renew = True
        lead, peer, initial, route = self.start_team()
        self.assert_exchange(lead, initial)
        self.assertEqual([path for path, _ in self.server.calls].count(OAUTH_PATH), 1)
        self.assertNotEqual(os.getxattr(self.auth / "codex.chatgpt.json",
                                      "user.snajpagent.auth-revision"), REVISION.encode())
        self.send_room(lead, f"room after renewal {CODEX_KEY}", route)
        text = "room after renewal <redacted:secret>"
        self.assertEqual(self.room_message(peer, text)["nick"], "operator_lead")
        with closing(View(lead[1].parent)) as reader:
            state = reader.until("state")["state"]
            reader.send(type="irc_read", **self.chat_scope(reader, state, route))
            page = reader.until("irc_read")
        self.assertEqual(page["status"], "ok")
        self.assert_masked(json.dumps(page))
        # The sender's page also contains its pending and delivered send receipts.
        self.assertTrue(any(row["nick"] == "operator_lead" and row["text"] == text
                            for row in page["rows"]))
        self.assertEqual(len(self.server.calls), 6)

        self.release_team(lead, peer)
        stopped_lead, lead_bound, lead_proof, _ = self.seal(lead)
        stopped_peer, peer_bound, peer_proof, idle_state = self.seal(peer)
        for proof in (lead_proof, peer_proof):
            self.assertIs(proof["direct_covered"], False)
            self.assertNotIn("auth_revision", proof)
        self.assertEqual((lead_proof["initial_seq"], lead_proof["initial_request_id"]),
                         (initial, lead[5]))
        self.assertEqual(peer_proof["startup"], idle_state["startup"])
        lead_anchor = {"initial": {"seq": initial, "id": lead[5]}}
        lead_page = self.protected(stopped_lead, lead_bound, lead_anchor, sealed=lead_bound)
        self.assertEqual(lead_page["type"], "protected_turns_page", lead_page.get("reason"))
        self.assertEqual(lead_page["rows"][-1]["text"],
                         "answer <redacted:secret> and <redacted:secret>")
        peer_page = self.protected(stopped_peer, peer_bound, {"startup": idle_state["startup"]},
                                   sealed=peer_bound)
        self.assertEqual((peer_page["type"], peer_page["rows"], peer_page["proofs"],
                          peer_page["more"]), ("protected_turns_page", [], [], False))

    def assert_no_fallback(self, *, cancel=False):
        self.server.gateway_release.clear()
        lead, _, initial, _ = self.start_team()
        view = lead[0]
        self.assertTrue(self.server.gateway_seen.wait(8))
        active = view.until("state", lambda envelope: envelope["state"]["active"])["state"]
        self.assertGreater(active["seq"], initial)
        if cancel:
            view.send(type="cancel", generation=view.generation)
            view.until("control")
        self.server.gateway_release.set()
        view.until("state", lambda envelope: not envelope["state"]["active"] and
                   envelope["state"]["seq"] > active["seq"])
        self.assertEqual([path for path, _ in self.server.calls], [GATEWAY_PATH])

    def test_denial_never_uses_subscription(self):
        self.server.failure = "content_filter"
        self.assert_no_fallback()

    def test_cancel_never_uses_subscription(self):
        self.assert_no_fallback(cancel=True)

    def finish_catalog_lookup(self, *, cancel):
        self.server.catalog_release.clear()
        lead, peer, initial, _ = self.start_team()
        view = lead[0]
        self.assertTrue(self.server.catalog_seen.wait(8), "missing authenticated fallback catalog")
        active = view.until("state", lambda envelope: envelope["state"]["active"] and
                            envelope["state"]["seq"] > initial and
                            envelope["state"].get("fallback_daybreak", {}).get("status") ==
                            "checking")["state"]
        if cancel:
            request_id = uuid.uuid4().hex
            view.send(type="cancel_turn", generation=view.generation, id=request_id,
                      turn_id=active["active_turn_id"])
            proof = view.result(request_id)
            self.assertEqual((proof["status"], proof["event"]),
                             ("committed", "turn_cancel_requested"))
        else:
            self.server.catalog_release.set()
        settled = view.until("state", lambda envelope: not envelope["state"]["active"] and
                             envelope["state"]["seq"] > active["seq"])["state"]
        self.server.catalog_release.set()
        daybreak = settled["fallback_daybreak"]
        self.assertEqual((daybreak["turn_id"], daybreak["status"]),
                         (active["active_turn_id"], "interrupted" if cancel else "unavailable"))
        return lead, peer, initial, active, settled

    def assert_catalog_calls(self):
        with self.server.lock:
            paths = [path.split("?", 1)[0] for path, _ in self.server.calls]
        self.assertEqual(paths, [GATEWAY_PATH, CODEX_PATH + "/models"])

    def assert_catalog_exit(self, *, cancel):
        lead, peer, initial, active, settled = self.finish_catalog_lookup(cancel=cancel)
        anchor = {"initial": {"seq": initial, "id": lead[5]}}
        masked_input = "fixture Team input <redacted:secret> then <redacted:secret>"
        with self.subTest(stage="live History"):
            page = self.protected(lead, self.watermark(settled), anchor)
            self.assertEqual(page["type"], "protected_turns_page", page.get("reason"))
            turn, = page["proofs"]
            self.assertEqual((turn["v"], turn["turn"], turn["outcome"]),
                             (4, active["active_turn_id"], "turn_interrupted"))
            self.assertEqual([row["text"] for row in page["rows"] if row["role"] == "user"],
                             [masked_input])
        self.release_team(lead, peer)
        with self.subTest(stage="Prepare and sealed History"):
            stopped, bound, proof, _ = self.seal(lead)
            self.assertIs(proof["direct_covered"], True)
            self.assertEqual((proof["initial_seq"], proof["initial_request_id"]),
                             (initial, lead[5]))
            sealed = self.protected(stopped, bound, anchor, sealed=bound)
            self.assertEqual(sealed["type"], "protected_turns_page", sealed.get("reason"))
            self.assertEqual((sealed["rows"], sealed["proofs"]), (page["rows"], page["proofs"]))
            journal = lead[1]
            request = {"turn_id": active["active_turn_id"], "from": self.watermark(active),
                       "through": bound}
            for name, path in (("directory", journal.parent), ("journal", journal)):
                info = path.stat()
                request[name] = {"device": info.st_dev, "inode": info.st_ino}
            result = subprocess.run(
                [str(BINARY), "--internal-stop-evidence-v1", str(journal.parents[2]),
                 journal.parent.name], input=json.dumps(request).encode(),
                capture_output=True, timeout=8, env={"HOME": str(journal.parents[3])})
            evidence = json.loads(result.stdout)
            self.assertEqual((result.returncode, evidence["type"]), (0, "verified"), evidence)
            self.assertEqual(evidence["terminal"], {
                "turn_id": active["active_turn_id"], "kind": "turn_interrupted",
                "sequence": turn["close"]["seq"], "origin": "user" if cancel else "recovery",
                "reason": "cancelled",
            })
        self.assert_catalog_calls()

    def test_cancel_during_fallback_catalog_preserves_history(self):
        self.assert_catalog_exit(cancel=True)

    def test_missing_daybreak_entitlement_never_sends_response(self):
        self.server.catalog_programs = ["standard"]
        self.assert_catalog_exit(cancel=False)

    def test_malformed_daybreak_advertisement_cannot_prove_withdrawal(self):
        self.server.catalog_programs = "standard"
        lead, peer, initial, _, settled = self.finish_catalog_lookup(cancel=False)
        anchor = {"initial": {"seq": initial, "id": lead[5]}}
        with self.subTest(stage="live History"):
            page = self.protected(lead, self.watermark(settled), anchor)
            self.assertEqual(page["type"], "coverage_hold")
        self.release_team(lead, peer)
        old_view, journal, *_ = lead
        old_view.close()
        with closing(View(journal.parent)) as view:
            idle_state = view.until("state")["state"]
            view.bind()
            proof = self.prepare_resume(view, journal, self.watermark(idle_state))
            self.assertEqual(proof["status"], "rejected", proof)
        self.assert_catalog_calls()

    def assert_direct_team(self, daybreak):
        self.server.direct = True
        lead = self.owner("lead", direct=daybreak, goal_policy=daybreak)
        peer = self.owner("peer", peer=True, direct=daybreak)
        for owner in (lead, peer):
            state = owner[0].states[-1]
            self.assertEqual((state["provider"], state["model"], state["effort"]),
                             ("codex", FALLBACK_MODEL, "low"))
            self.assertIn("managed_auth_directory_v1", state)
        if daybreak:
            policy = lead[0].states[-1]["managed_goal_policy_v1"]
            self.assertEqual(policy, dict(selectable=False, policy_generation=0,
                                          enabled=False, phase="active"))
        receipt = lead[0].result(lead[0].submit(lead[6], request=lead[5]))
        initial = receipt["seq"]
        self.assertEqual((receipt["status"], receipt["event"]), ("committed", "input_received"))
        self.attach(lead, peer, 1, 1)
        route = self.joined_room(lead)
        command(self, peer, RUN, CLIENT, 0, RUNNING)
        self.assertEqual(len(self.server.calls), 2)
        self.assertTrue(all(path.startswith(CODEX_PATH + "/models?") and body is None
                            for path, body in self.server.calls))
        command(self, lead, RUN, HOST, 0, RUNNING)
        tail = lead[0].until("state", lambda envelope:
            not envelope["state"]["active"] and
            envelope["state"].get("last_completed_response", {}).get("seq", 0) > initial)["state"]
        self.assertEqual(tail["last_completed_response"]["provider"], "codex")
        self.assertFalse(tail["last_completed_response"]["fallback"])
        requests = [(path, body) for path, body in self.server.calls if body is not None]
        self.assertEqual([path for path, _ in requests], [CODEX_PATH + "/responses"] * 2)
        for _, body in requests:
            self.assertEqual((body["model"], body["reasoning"]["effort"]), (FALLBACK_MODEL, "low"))
            if daybreak:
                self.assertEqual(body["access_programs"], {"cyber": "daybreak_blue"})
            else:
                self.assertNotIn("access_programs", body)
        self.assertEqual(len([row for row in requests[-1][1]["input"] if
                              row.get("type") == "function_call_output" and
                              row.get("call_id") == "call-11"]), 1)
        anchor = {"initial": {"seq": initial, "id": lead[5]}}
        self.assertEqual(self.protected(lead, self.watermark(tail), anchor)["type"],
                         "protected_turns_page")
        self.send_room(lead, f"direct room {GATEWAY_KEY} and {CODEX_KEY}", route)
        self.room_message(peer, "direct room <redacted:secret> and <redacted:secret>")
        private_count = 0
        if daybreak:
            query = lead[0].result(lead[0].command("/query peer"))["selection"]
            self.send_room(lead, f"direct private question {CODEX_KEY}", query)
            deadline = time.monotonic() + 8
            while time.monotonic() < deadline:
                with closing(View(lead[1].parent)) as reader:
                    state = reader.until("state")["state"]
                    reader.send(type="irc_read", **self.chat_scope(reader, state, query))
                    page = reader.until("irc_read")
                if page["status"] == "ok" and any(
                        row["text"] == "direct private reply <redacted:secret>"
                        for row in page["rows"]):
                    self.assert_masked(json.dumps(page))
                    break
                time.sleep(.02)
            else:
                self.fail("missing isolated private gateway reply")
            path, body = self.server.calls[-1]
            self.assertEqual(path, GATEWAY_PATH)
            self.assertEqual((body["model"], body["reasoning"]["effort"]),
                             (FALLBACK_MODEL, "low"))
            self.assertNotIn("access_programs", body)
            self.assertNotIn("previous_response_id", body)
            self.assert_masked(json.dumps(body))
            private_count = 1
        self.release_team(lead, peer)
        sealed, cut, proof, _ = self.seal(lead)
        self.assertTrue(proof["direct_covered"])
        self.assertEqual(self.protected(sealed, cut, anchor, sealed=cut)["type"],
                         "protected_turns_page")
        journal = lead[1]
        files = [path.stat() for path in (journal.parent, journal.with_name("lock"), journal)]
        identities = ":".join(str(value) for info in files for value in (info.st_dev, info.st_ino))
        resume_cut = (identities + ":{seq}:{end}:{sha256}".format(**cut) +
                      f":{initial}:{lead[5]}:{proof['auth_revision']}")
        restored = self.launch("lead", root=journal.parents[3],
                               resume=(journal.parent.name, resume_cut), auth_dir=self.auth,
                               environment=self.environment, goal_policy=daybreak)
        self.assertEqual(restored[0].states[-1]["provider"], "codex")
        if daybreak:
            self.assertEqual(restored[0].states[-1]["managed_goal_policy_v1"]["phase"], "held")
        self.assertEqual(sum(body is not None for _, body in self.server.calls), 2 + private_count)

    def test_direct_standard(self):
        self.server.catalog_programs = ["standard"]
        self.assert_direct_team(False)

    def test_direct_daybreak(self):
        self.assert_direct_team(True)

    def start_fixed_primary(self, direct):
        self.server.direct = bool(direct)
        self.server.fixed_primary = True
        lead = self.owner("lead", direct=direct, fixed_primary=True, goal_policy=True)
        peer = self.owner("peer", peer=True, direct=direct)
        view = lead[0]
        receipt = view.result(view.submit(lead[6], request=lead[5]))
        initial = receipt["seq"]
        self.attach(lead, peer, 1, 1)
        self.joined_room(lead)
        command(self, peer, RUN, CLIENT, 0, RUNNING)
        command(self, lead, RUN, HOST, 0, RUNNING)
        state = view.until("state", lambda envelope:
            not envelope["state"]["active"] and
            envelope["state"].get("last_completed_response", {}).get("seq", 0) > initial)["state"]
        return lead, peer, initial, state

    @staticmethod
    def send_primary_selection(view, target, model, effort, revision):
        operation = uuid.uuid4().hex
        view.send(type="select_primary", id=operation, generation=view.generation,
                  session=view.capabilities["session"], instance=view.capabilities["instance"],
                  expected_settings_revision=revision, provider=target, model=model, effort=effort)
        return operation

    def assert_fixed_primary_selection(self, direct):
        lead, peer, initial, state = self.start_fixed_primary(direct)
        view, journal, *_ = lead
        config = journal.parents[3] / "frozen.ini"
        original_config = config.read_bytes()
        original_peer = tuple(peer[0].states[-1][key] for key in ("provider", "model", "effort"))
        provider = "codex" if direct else "codex-lb"

        def select_pair(target, model, effort, revision):
            operation = self.send_primary_selection(view, target, model, effort, revision)
            return view.result(operation)

        revision = state["settings_revision"]
        other_provider = "codex-lb" if direct else "codex"
        self.assertEqual(select_pair(other_provider, OTHER_MODEL, "high", revision)["status"],
                         "rejected")
        self.assertEqual(select_pair(provider, OTHER_MODEL, "low", revision)["status"], "rejected")
        if direct:
            self.server.other_programs = ["standard"]
            rejected = select_pair(provider, OTHER_MODEL, "high", revision)
            self.assertEqual(rejected["status"], "rejected")
            self.server.other_programs = ["standard", "daybreak_blue"]
        selected = select_pair(provider, OTHER_MODEL, "high", revision)
        self.assertEqual((selected["status"], selected["event"]),
                         ("committed", "model_selection_changed"), selected)
        self.assertEqual(select_pair(provider, OTHER_MODEL, "high", revision)["status"], "rejected")
        self.assertEqual(config.read_bytes(), original_config)

        next_input = view.result(view.submit("fixture selected primary"))
        self.assertEqual(next_input["status"], "committed")
        view.until("state", lambda envelope:
            not envelope["state"]["active"] and
            envelope["state"].get("last_completed_response", {}).get("seq", 0) > next_input["seq"])
        path, wire = self.server.calls[-1]
        self.assertEqual(path, CODEX_PATH + "/responses" if direct else GATEWAY_PATH)
        self.assertEqual((wire["model"], wire["reasoning"]["effort"]), (OTHER_MODEL, "high"))
        self.assertNotIn("previous_response_id", wire)
        self.assertEqual(tuple(peer[0].states[-1][key] for key in ("provider", "model", "effort")),
                         original_peer)

        self.release_team(lead, peer)
        _, cut, proof, _ = self.seal(lead)
        self.assertTrue(proof["direct_covered"])
        paths = (journal.parent, journal.with_name("lock"), journal)
        identities = ":".join(str(value) for path in paths
                              for value in (path.stat().st_dev, path.stat().st_ino))
        resume_cut = (identities + ":{seq}:{end}:{sha256}".format(**cut) +
                      f":{initial}:{lead[5]}:{proof['auth_revision']}")
        restored, *_ = self.launch("lead", root=journal.parents[3],
                                   resume=(journal.parent.name, resume_cut), auth_dir=self.auth,
                                   environment=self.environment, goal_policy=True,
                                   fixed_primary=True)
        self.assertEqual(tuple(restored.states[-1][key] for key in ("provider", "model", "effort")),
                         (provider, OTHER_MODEL, "high"))

    def test_fixed_gateway_primary_selection(self):
        self.assert_fixed_primary_selection(None)

    def test_fixed_daybreak_primary_selection(self):
        self.assert_fixed_primary_selection(True)

    def test_fixed_primary_expired_login_refuses_without_renewal(self):
        self.write_credential(7)
        lead, _, _, state = self.start_fixed_primary(True)
        view, journal, *_ = lead
        login = self.auth / "codex.chatgpt.json"
        before = login.read_bytes()
        revision = login.stat().st_ctime_ns
        expires = json.loads(before)["expires_at_ms"] / 1000
        self.assertLess(time.time(), expires)
        time.sleep(max(0, expires - time.time()) + .02)
        self.server.renew = True
        calls = len(self.server.calls)
        journal_size = journal.stat().st_size
        operation = self.send_primary_selection(view, "codex", OTHER_MODEL, "high",
                                                state["settings_revision"])
        result = view.result(operation)
        self.assertEqual(len(self.server.calls), calls, "Settings attempted catalog or OAuth")
        self.assertEqual(login.stat().st_ctime_ns, revision)
        self.assertEqual(login.read_bytes(), before)
        self.assertEqual((result["status"], result["seq"]), ("rejected", 0))
        self.assertEqual(journal.stat().st_size, journal_size)

    def test_fixed_primary_catalog_allows_detach_and_rebind(self):
        lead, _, _, state = self.start_fixed_primary(True)
        view, journal, *_ = lead
        journal_size = journal.stat().st_size
        self.server.catalog_seen.clear()
        self.server.catalog_release.clear()
        try:
            operation = self.send_primary_selection(view, "codex", OTHER_MODEL, "high",
                                                    state["settings_revision"])
            self.assertTrue(self.server.catalog_seen.wait(3))
            view.peer.settimeout(2)
            view.send(type="detach", generation=view.generation)
            view.until("detached")
            successor = View(journal.parent)
            self.addCleanup(successor.close)
            successor.bind()
            self.assertNotEqual(view.generation, successor.generation)
        finally:
            self.server.catalog_release.set()
        deadline = time.monotonic() + 3
        while True:
            result = successor.receipt(operation)
            if result["status"] != "pending" or time.monotonic() >= deadline:
                break
            time.sleep(.02)
        self.assertEqual((result["status"], result["seq"]), ("rejected", 0))
        unchanged = successor.states[-1] if successor.states else successor.until("state")["state"]
        self.assertEqual(unchanged["settings_revision"], state["settings_revision"])
        self.assertEqual(journal.stat().st_size, journal_size)

    def test_fixed_primary_refuses_login_expiry_during_catalog(self):
        self.write_credential(7)
        lead, _, _, state = self.start_fixed_primary(True)
        view, journal, *_ = lead
        login = self.auth / "codex.chatgpt.json"
        revision = login.stat().st_ctime_ns
        expires = json.loads(login.read_bytes())["expires_at_ms"] / 1000
        calls = len(self.server.calls)
        journal_size = journal.stat().st_size
        self.server.catalog_seen.clear()
        self.server.catalog_release.clear()
        try:
            operation = self.send_primary_selection(view, "codex", OTHER_MODEL, "high",
                                                    state["settings_revision"])
            self.assertTrue(self.server.catalog_seen.wait(3))
            self.assertLess(time.time(), expires)
            time.sleep(max(0, expires - time.time()) + .02)
        finally:
            self.server.catalog_release.set()
        result = view.result(operation)
        self.assertEqual((result["status"], result["seq"]), ("rejected", 0))
        self.assertEqual(len(self.server.calls), calls + 1)
        self.assertEqual(login.stat().st_ctime_ns, revision)
        self.assertEqual(journal.stat().st_size, journal_size)

    def test_direct_solo(self):
        self.server.direct = True
        self.server.renew = True
        self.write_credential(-1)
        solo = self.owner("solo", direct=True, irc_v2=False)
        view = solo[0]
        self.assertEqual(view.states[-1]["managed_new_off_v1"], 1)
        self.assertEqual(len(self.server.calls), 2)
        self.assertEqual(self.server.calls[0], (OAUTH_PATH, None))
        self.assertTrue(self.server.calls[1][0].startswith(CODEX_PATH + "/models?"))
        receipt = view.result(view.submit(solo[6], request=solo[5]))
        self.assertEqual(receipt["status"], "committed")
        tail = view.until("state", lambda envelope:
            not envelope["state"]["active"] and
            envelope["state"].get("last_completed_response", {}).get("seq", 0) > receipt["seq"]
        )["state"]
        requests = [(path, body) for path, body in self.server.calls if body is not None]
        self.assertEqual([path for path, _ in requests], [CODEX_PATH + "/responses"] * 2)
        self.assertTrue(all(body["access_programs"] == {"cyber": "daybreak_blue"}
                            for _, body in requests))
        self.assertEqual(tail["last_completed_response"]["provider"], "codex")

    def test_direct_solo_role_fork_keeps_irc_v1_and_resumes(self):
        self.server.direct = True
        rows = [dict(role="user", text="Inherited Solo Direct prompt"),
                dict(role="assistant", text="Inherited Solo Direct answer")]
        seed = dict(version=3, child=uuid.uuid4().hex, source=uuid.uuid4().hex,
                    operation=uuid.uuid4().hex, address="lead",
                    watermark=dict(seq=6, end=800, sha256="a" * 64), rows=rows)
        self.launch("lead", fork=seed, irc_v2=False, refused=True)
        self.owner("peer0", direct=False, irc_v2=False,
                   fork=dict(seed, address="peer0", rows=[]), refused=True)
        solo = self.owner("lead", direct=False, irc_v2=False, fork=seed)
        view, journal, *_ = solo
        self.assertEqual(journal.parent.name, seed["child"])
        state = view.states[-1]
        self.assertFalse(state["active"])
        self.assertFalse(any(row["joined"] for row in state.get("channels", [])))
        self.assertEqual(self.server.calls, [])
        events = read_events(journal)
        self.assertEqual([(event["seq"], event["type"]) for event in events[:2]],
                         [(1, "session_created"), (2, "session_forked")])
        self.assertFalse(any(event["type"] in ("input_received", "turn_started")
                             for event in events))
        fork = events[1]["data"]
        anchor = {"fork": {key: fork[key] for key in ("version", "source", "watermark",
                                                     "operation", "seed_sha256")}}
        inherited = [dict(row, id=f"fork/{seed['child']}/{i}")
                     for i, row in enumerate(rows, 1)]
        page = self.protected(solo, self.watermark(state), anchor)
        self.assertEqual(page["rows"], inherited)

        stopped, cut, proof, _ = self.seal(solo)
        self.assertTrue(proof["direct_covered"])
        self.assertEqual((proof["initial_seq"], proof["initial_request_id"]),
                         (2, seed["operation"]))
        self.assertEqual(self.protected(stopped, cut, anchor, sealed=cut)["rows"], inherited)
        files = [path.stat() for path in (journal.parent, journal.with_name("lock"), journal)]
        identities = ":".join(str(value) for info in files for value in (info.st_dev, info.st_ino))
        resume_cut = (identities + ":{seq}:{end}:{sha256}".format(**cut) +
                      f":2:{seed['operation']}:{proof['auth_revision']}")
        restored = self.launch("lead", root=journal.parents[3], irc_v2=False,
                               resume=(seed["child"], resume_cut), auth_dir=self.auth,
                               environment=self.environment)
        view = restored[0]
        self.assertNotEqual(view.capabilities["instance"], stopped[0].capabilities["instance"])
        self.assertEqual(self.watermark(view.states[-1]), cut)
        self.assertEqual(self.protected(restored, cut, anchor)["rows"], inherited)
        self.assertEqual(self.server.calls, [])

        send = view.direct_request("Explicit Solo Direct follow-up", cut)
        view.send(**send)
        receipt = view.result(send["id"])
        self.assertEqual((receipt["status"], receipt["event"]), ("committed", "input_received"))
        end = view.until("state", lambda envelope:
            not envelope["state"]["active"] and
            envelope["state"].get("last_completed_response", {}).get("seq", 0) > receipt["seq"]
        )["state"]
        responses = [body for path, body in self.server.calls if path == CODEX_PATH + "/responses"]
        self.assertTrue(responses)
        context = json.dumps(responses[0]["input"])
        for row in rows:
            self.assertEqual(context.count(row["text"]), 1)
        self.assertEqual(context.count(send["text"]), 1)
        events = read_events(journal)
        self.assertEqual([event["seq"] for event in events if event["type"] == "input_received"],
                         [receipt["seq"]])
        page = self.protected(restored, self.watermark(end), anchor)
        self.assertEqual(page["rows"][:len(inherited)], inherited)

    def test_legacy_enrollment_gets_one_revision_on_fresh_lead(self):
        tag = "user.snajpagent.auth-revision"
        login = self.auth / "codex.chatgpt.json"
        legacy = self.auth / "codex.json"
        login.rename(legacy)
        self.write_credential(3600)
        os.removexattr(login, tag)
        original = login.read_bytes()
        before = login.stat()

        fd = os.open(self.auth, os.O_RDONLY | os.O_DIRECTORY)
        try:
            probe = subprocess.run(
                [sys.executable, "-c",
                 "import os,sys; os.dup2(int(sys.argv[1]),3); os.execv(sys.argv[2],sys.argv[2:])",
                 str(fd), str(BINARY), "--internal-codex-enrollment-v1"], pass_fds=(fd,),
                env={"HOME": str(self.root), "LC_ALL": "C"}, capture_output=True, timeout=5)
        finally:
            os.close(fd)
        self.assertEqual((probe.returncode, probe.stdout), (0, b"enrollment-v1 valid\n"))
        self.assertEqual(login.stat().st_ctime_ns, before.st_ctime_ns)

        self.owner("missinglock", refused=True)
        lock = self.auth / "codex.lock"
        self.assertFalse(lock.exists())
        lock.touch(mode=0o600)
        directory = self.auth.stat()

        self.owner("peer", peer=True, refused=True)
        with lock.open("r+") as writer:
            fcntl.lockf(writer, fcntl.LOCK_EX | fcntl.LOCK_NB)
            self.owner("busy", refused=True)
        with self.assertRaises(OSError) as missing:
            os.getxattr(login, tag)
        self.assertEqual(missing.exception.errno, errno.ENODATA)
        self.assertEqual(login.stat().st_ctime_ns, before.st_ctime_ns)

        os.setxattr(login, tag, b"broken")
        self.owner("malformed", refused=True)
        self.assertEqual(os.getxattr(login, tag), b"broken")
        os.removexattr(login, tag)

        self.owner("first")
        revision = os.getxattr(login, tag)
        self.assertRegex(revision, rb"^[0-9a-f]{32}$")
        updated = login.stat()
        self.assertEqual((updated.st_dev, updated.st_ino, updated.st_mtime_ns),
                         (before.st_dev, before.st_ino, before.st_mtime_ns))
        self.assertEqual(login.read_bytes(), original)
        self.assertEqual(os.getxattr(legacy, tag), REVISION.encode())
        with lock.open("r+") as writer:
            fcntl.lockf(writer, fcntl.LOCK_EX | fcntl.LOCK_NB)
            self.owner("repeat")
        self.assertEqual(os.getxattr(login, tag), revision)
        self.assertEqual(login.stat().st_ctime_ns, updated.st_ctime_ns)
        self.assertEqual(self.auth.stat().st_ctime_ns, directory.st_ctime_ns)
        self.assertEqual(self.server.calls, [])

    def test_direct_start_with_legacy_enrollment(self):
        tag = "user.snajpagent.auth-revision"
        login = self.auth / "codex.chatgpt.json"
        legacy = self.auth / "codex.json"
        os.removexattr(login, tag)
        login.rename(legacy)
        (self.auth / "codex.lock").touch(mode=0o600)
        self.server.direct = True
        owner = self.owner("lead", direct=False)
        self.assertRegex(os.getxattr(legacy, tag), rb"^[0-9a-f]{32}$")
        self.assertFalse(login.exists())
        self.assertEqual(owner[0].states[-1]["provider"], "codex")
        self.assertEqual(len(self.server.calls), 1)
        path, body = self.server.calls[0]
        self.assertTrue(path.startswith(CODEX_PATH + "/models?"))
        self.assertIsNone(body)

    def test_direct_missing_program(self):
        self.server.catalog_programs = ["standard"]
        self.owner("lead", direct=True, refused=True)
        self.assertEqual(len(self.server.calls), 1)
        path, body = self.server.calls[0]
        self.assertTrue(path.startswith(CODEX_PATH + "/models?"))
        self.assertIsNone(body)

    def test_direct_rotation_during_catalog_holds_dispatch(self):
        self.assert_direct_unsent_recovery(rotate=True)

    def test_direct_withdrawn_program_preserves_resume(self):
        self.assert_direct_unsent_recovery(rotate=False, after_tool=False)

    def test_direct_withdrawn_program_after_tool_preserves_resume(self):
        self.assert_direct_unsent_recovery(rotate=False, after_tool=True)

    def test_direct_resume_cannot_initialize_missing_revision(self):
        self.assert_direct_unsent_recovery(rotate=False, remove_revision=True)

    def test_direct_withdrawal_with_running_process_stays_held(self):
        self.server.direct = True
        self.server.direct_tool = "exec_command"
        self.server.withdraw_after_tool = True
        solo = self.owner("solo", direct=True, irc_v2=False)
        view, journal, *_ = solo
        receipt = view.result(view.submit(solo[6], request=solo[5]))
        self.assertEqual(receipt["status"], "committed")
        self.completed(view, receipt["seq"])
        self.assertEqual((journal.parents[3] / "process-started").read_text(), "started\n")
        self.assertEqual([path.split("?", 1)[0] for path, _ in self.server.calls],
                         [CODEX_PATH + "/models", CODEX_PATH + "/models",
                          CODEX_PATH + "/responses", CODEX_PATH + "/models"])
        bound = self.watermark(view.states[-1])
        anchor = {"initial": {"seq": receipt["seq"], "id": solo[5]}}
        with self.subTest(stage="live History"):
            self.assertEqual(self.protected(solo, bound, anchor)["type"], "coverage_hold")
        with self.subTest(stage="covered shutdown"):
            proof = self.prepare_resume(view, journal, bound)
            self.assertEqual(proof["status"], "rejected", proof)
            self.assertNotIn("auth_revision", proof)
        with self.subTest(stage="stopped History"):
            view.fixture_frontend.close()
            self.assertTrue(select.select([view.fixture_pidfd], [], [], 5)[0])
            self.assertEqual(self.protected(solo, bound, anchor)["type"], "coverage_hold")

    def assert_direct_unsent_recovery(self, *, rotate, after_tool=False, remove_revision=False):
        self.server.direct = True
        solo = self.owner("solo", direct=True, irc_v2=False)
        self.server.withdraw_after_tool = after_tool
        self.server.catalog_seen.clear()
        self.server.catalog_release.clear()
        view = solo[0]
        receipt = view.result(view.submit(solo[6], request=solo[5]))
        self.assertEqual(receipt["status"], "committed")
        self.assertTrue(self.server.catalog_seen.wait(5))
        if rotate:
            self.write_credential(3600, access=RENEWED_KEY, revision="4" * 32)
        elif not after_tool:
            self.server.catalog_programs = ["standard"]
        self.server.catalog_release.set()
        self.completed(view, receipt["seq"])
        requests = [path for path, body in self.server.calls if body is not None]
        self.assertEqual(requests, [CODEX_PATH + "/responses"] if after_tool else [])
        self.assertEqual(len(self.server.calls), 4 if after_tool else 2)
        interrupted = view.states[-1]
        bound = self.watermark(interrupted)
        anchor = {"initial": {"seq": receipt["seq"], "id": solo[5]}}
        page = self.protected(solo, bound, anchor)
        self.assertEqual(page["type"], "protected_turns_page")
        self.assertEqual([row["role"] for row in page["rows"]],
                         ["user", "tool", "tool"] if after_tool else ["user"])
        self.assertEqual(page["proofs"][0]["outcome"], "turn_interrupted")
        self.server.codex_key = RENEWED_KEY if rotate else CODEX_KEY
        self.server.catalog_programs = ["standard", "daybreak_blue"]
        send = view.direct_request(f"Explicit new work {self.server.codex_key}", bound)
        view.send(**send)
        second = view.result(send["id"])
        self.assertEqual(second["status"], "committed", second)
        view.until("state", lambda envelope:
            not envelope["state"]["active"] and
            envelope["state"].get("last_completed_response", {}).get("seq", 0) > second["seq"])
        responses = [body for path, body in self.server.calls if path == CODEX_PATH + "/responses"]
        self.assertEqual(len(responses), 2)
        sealed, cut, proof, _ = self.seal(solo)
        self.assertEqual(proof["direct_covered"], not rotate)
        self.assertEqual("auth_revision" in proof, not rotate)
        cold = self.protected(sealed, cut, anchor, sealed=cut)
        self.assertEqual(cold["type"], "protected_turns_page")
        self.assertEqual({group["outcome"] for group in cold["proofs"]},
                         {"turn_completed", "turn_interrupted"})
        if rotate:
            return
        self.assertTrue(proof["auth_revision"].startswith(REVISION + "."))
        journal = solo[1]
        files = [path.stat() for path in (journal.parent, journal.with_name("lock"), journal)]
        identities = ":".join(str(value) for info in files for value in (info.st_dev, info.st_ino))
        resume_cut = (identities + ":{seq}:{end}:{sha256}".format(**cut) +
                      f":{receipt['seq']}:{solo[5]}:{proof['auth_revision']}")
        if remove_revision:
            login = self.auth / "codex.chatgpt.json"
            tag = "user.snajpagent.auth-revision"
            (self.auth / "codex.lock").touch(mode=0o600)
            os.removexattr(login, tag)
            ctime = login.stat().st_ctime_ns
            self.launch("solo", root=journal.parents[3],
                        resume=(journal.parent.name, resume_cut), auth_dir=self.auth,
                        environment=self.environment, irc_v2=False, refused=True)
            self.assertEqual(login.stat().st_ctime_ns, ctime)
            return
        restored = self.launch("solo", root=journal.parents[3],
                               resume=(journal.parent.name, resume_cut), auth_dir=self.auth,
                               environment=self.environment, irc_v2=False)
        self.assertEqual(restored[0].states[-1]["provider"], "codex")
        self.assertEqual(sum(body is not None for _, body in self.server.calls), 2)

    def test_direct_irc_compaction_is_unavailable(self):
        self.server.direct = True
        self.server.direct_tool = "irc_compact"
        solo = self.owner("solo", direct=False, irc_v2=False)
        view = solo[0]
        receipt = view.result(view.submit(solo[6], request=solo[5]))
        self.assertEqual(receipt["status"], "committed")
        self.completed(view, receipt["seq"])
        requests = [body for path, body in self.server.calls if path == CODEX_PATH + "/responses"]
        self.assertTrue(requests)
        self.assertTrue(all(tool.get("name") != "irc_compact"
                            for body in requests for tool in body["tools"]))
        self.assertEqual(len(requests), 2)
        self.assertIn("IRC compaction is unavailable when you start on Codex subscription.",
                      json.dumps(requests[1]["input"]))

    def test_direct_withdrawal_after_goal_requires_pause(self):
        self.server.direct = True
        prompt = "Verify that the build succeeds."
        self.server.direct_goal_objective = prompt
        self.server.withdraw_after_tool = True
        lead = self.owner("lead", direct=True, goal_policy=True, prompt=prompt)
        peer = self.owner("peer", peer=True, direct=True)
        view, journal, *_ = lead
        self.enable_goal_policy(view)
        receipt = view.result(view.submit(prompt, request=lead[5]))
        self.assertEqual(receipt["status"], "committed")
        self.attach(lead, peer, 1, 1)
        self.joined_room(lead)
        view.close()
        terminal = ProtectedHistoryTests.managed_attach(self, journal.parents[3] / "frozen.ini",
                                                        journal)
        terminal.until("›".encode(), 8)
        command(self, peer, RUN, CLIENT, 0, RUNNING)
        command(self, lead, RUN, HOST, 0, RUNNING)
        terminal.until(b"The subscription request was not sent. "
                       b"Pause any active goal before sending a new message when access returns.", 4)
        terminal.close()

        with closing(View(journal.parent)) as controller:
            self.completed(controller, receipt["seq"])
            interrupted = controller.states[-1]
            self.assertEqual(interrupted["active_goal_count"], 1)
            bound = self.watermark(interrupted)
            anchor = {"initial": {"seq": receipt["seq"], "id": lead[5]}}
            page = self.protected(lead, bound, anchor)
            self.assertEqual(page["type"], "protected_turns_page")
            self.assertEqual(page["proofs"][0]["outcome"], "turn_interrupted")
            controller.bind()
            send = controller.direct_request("Check the recovery path.", bound)
            controller.send(**send)
            denied = controller.result(send["id"])
            self.assertEqual((denied["status"], denied["event"]), ("rejected", "owner is busy"))
            scope = controller.goal_scope(interrupted)
            goal, = controller.goal_page(scope)["goals"]
            pause = uuid.uuid4().hex
            controller.send(type="goal_mutate", action="pause", id=pause, goal_id=goal["id"],
                            generation=controller.generation, policy_generation=1, **scope)
            paused = controller.result(pause)
            self.assertEqual((paused["status"], paused["event"]), ("committed", "goal_paused"))
            settled = controller.until("state", lambda message:
                message["state"]["seq"] >= paused["seq"] and
                not message["state"]["active_goal_count"])["state"]
            goal_after, = controller.goal_page(controller.goal_scope(settled))["goals"]
            self.assertEqual((goal_after["id"], goal_after["status"]), (goal["id"], "paused"))
            self.assertEqual([path for path, body in self.server.calls if body is not None],
                             [CODEX_PATH + "/responses"])
            self.server.catalog_programs = ["standard", "daybreak_blue"]
            send = controller.direct_request("Check the recovery path.", self.watermark(settled))
            controller.send(**send)
            second = controller.result(send["id"])
            self.assertEqual(second["status"], "committed")
            self.completed(controller, second["seq"])
        self.assertEqual([path for path, body in self.server.calls if body is not None],
                         [CODEX_PATH + "/responses"] * 2)
        self.release_team(lead, peer)
        sealed, cut, proof, _ = self.seal(lead)
        self.assertTrue(proof["direct_covered"])
        cold = self.protected(sealed, cut, anchor, sealed=cut)
        self.assertEqual(cold["type"], "protected_turns_page")
        self.assertEqual({group["outcome"] for group in cold["proofs"]},
                         {"turn_completed", "turn_interrupted"})

    def test_direct_terminal_readonly_preserves_history(self):
        self.server.direct = True
        solo = self.owner("solo", direct=False, irc_v2=False)
        view, journal, *_ = solo
        receipt = view.result(view.submit(solo[6], request=solo[5]))
        self.assertEqual(receipt["status"], "committed")
        self.completed(view, receipt["seq"])
        view.close()
        terminal = ProtectedHistoryTests.managed_attach(self, journal.parents[3] / "frozen.ini",
                                                        journal)
        terminal.until("›".encode(), 8)
        before = journal.read_bytes()
        calls = len(self.server.calls)
        refusal = b"Read-only prompts are unavailable when you start on Codex subscription."
        for line in (b"/ro unsupported fixture query\r", b"/q /ro unsupported fixture query\r"):
            with self.subTest(line=line):
                terminal.output.clear()
                os.write(terminal.master, line)
                terminal.until(refusal, 4)
                self.assertEqual(journal.read_bytes(), before)
                self.assertEqual(len(self.server.calls), calls)

        os.write(terminal.master, b"/q ordinary fixture task\r")
        terminal.until(b"queued (/next or /q c)", 4)
        os.write(terminal.master, b"/q 1e\r")
        terminal.until("edit 1 ›".encode(), 4)
        before = journal.read_bytes()
        terminal.output.clear()
        os.write(terminal.master, b"\x15/ro unsupported fixture replacement\r")
        terminal.until(refusal, 4)
        self.assertEqual(journal.read_bytes(), before)
        self.assertEqual(len(self.server.calls), calls)

    def test_direct_changed_account_stays_held(self):
        self.server.direct = True
        solo = self.owner("solo", direct=True, irc_v2=False)
        view = solo[0]
        self.server.catalog_seen.clear()
        self.server.catalog_release.clear()
        receipt = view.result(view.submit(solo[6], request=solo[5]))
        self.assertEqual(receipt["status"], "committed")
        self.assertTrue(self.server.catalog_seen.wait(5))
        self.write_credential(3600, access=RENEWED_KEY, revision="4" * 32,
                              account="another-fixture-account")
        self.server.catalog_release.set()
        self.completed(view, receipt["seq"])
        self.assertFalse(any(body is not None for _, body in self.server.calls))
        bound = self.watermark(view.states[-1])
        anchor = {"initial": {"seq": receipt["seq"], "id": solo[5]}}
        self.assertEqual(self.protected(solo, bound, anchor)["type"], "coverage_hold")

    def test_direct_partial_response_stays_held(self):
        self.server.direct = True
        self.server.direct_partial = True
        solo = self.owner("solo", direct=True, irc_v2=False)
        view = solo[0]
        receipt = view.result(view.submit(solo[6], request=solo[5]))
        self.assertEqual(receipt["status"], "committed")
        self.completed(view, receipt["seq"])
        self.assertEqual([path for path, body in self.server.calls if body is not None],
                         [CODEX_PATH + "/responses"])
        bound = self.watermark(view.states[-1])
        anchor = {"initial": {"seq": receipt["seq"], "id": solo[5]}}
        self.assertEqual(self.protected(solo, bound, anchor)["type"], "coverage_hold")


if __name__ == "__main__":
    direct = sys.argv[1:] == ["direct"]
    fixed_primary = sys.argv[1:] == ["fixed-primary"]
    hosted_search = sys.argv[1:] == ["hosted-search"]
    cases = ("test_fixed_gateway_hosted_search_keeps_full_protection",
             "test_fixed_daybreak_hosted_search_keeps_full_protection") if hosted_search else (
             "test_fixed_gateway_primary_selection", "test_fixed_daybreak_primary_selection",
             "test_fixed_primary_expired_login_refuses_without_renewal",
             "test_fixed_primary_catalog_allows_detach_and_rebind",
             "test_fixed_primary_refuses_login_expiry_during_catalog",
             ) if fixed_primary else (
             "test_direct_standard", "test_direct_daybreak", "test_direct_solo",
             "test_solo_v1_fresh_direct_after_settled_provider_failure",
             "test_direct_solo_role_fork_keeps_irc_v1_and_resumes",
             "test_direct_missing_program", "test_direct_start_with_legacy_enrollment",
             "test_direct_rotation_during_catalog_holds_dispatch",
             "test_direct_withdrawn_program_preserves_resume",
             "test_direct_withdrawn_program_after_tool_preserves_resume",
             "test_direct_resume_cannot_initialize_missing_revision",
             "test_direct_withdrawal_after_goal_requires_pause",
             "test_direct_withdrawal_with_running_process_stays_held",
             "test_direct_irc_compaction_is_unavailable",
             "test_direct_terminal_readonly_preserves_history",
             "test_direct_changed_account_stays_held", "test_direct_partial_response_stays_held",
             "test_fixed_daybreak_hosted_search_keeps_full_protection",
             "test_fixed_daybreak_primary_selection",
             "test_fixed_primary_expired_login_refuses_without_renewal",
             "test_fixed_primary_catalog_allows_detach_and_rebind",
             "test_fixed_primary_refuses_login_expiry_during_catalog",
             ) if direct else (
        "test_exact_fallback_then_gateway_and_covered_peer_cut",
        "test_fresh_direct_goal_after_settled_provider_failure",
        "test_fresh_direct_preserves_future_timer_and_blocked_goal",
        "test_fresh_direct_preserves_recurring_timer_and_blocked_goal",
        "test_gateway_solo_v1_fresh_direct_after_settled_provider_failure",
        "test_long_tool_turn_keeps_history_fallback_and_resume",
        "test_substantive_rows_keep_the_projection_limit",
        "test_legacy_enrollment_gets_one_revision_on_fresh_lead",
        "test_shared_renewal_retains_masked_chat_and_cold_proofs",
        "test_denial_never_uses_subscription",
        "test_cancel_never_uses_subscription",
        "test_cancel_during_fallback_catalog_preserves_history",
        "test_missing_daybreak_entitlement_never_sends_response",
        "test_malformed_daybreak_advertisement_cannot_prove_withdrawal",
        "test_fixed_gateway_primary_selection",
        "test_fixed_gateway_hosted_search_keeps_full_protection",
        "test_cold_owner_enrollment_survives_an_unprepared_stop",
        "test_gateway_only_cold_witness_has_no_enrollment",
    )
    suite = unittest.TestSuite(ManagedTeamFallback(name) for name in cases)
    result = unittest.TextTestRunner(verbosity=2).run(suite)
    if result.wasSuccessful() and not result.skipped:
        if hosted_search:
            print("managed Full hosted search package proof passed")
        elif fixed_primary:
            print("managed Team fixed primary selection package proof passed")
        else:
            print("managed direct subscription package proof passed" if direct else "managed Team fallback: ok")
    raise SystemExit(not result.wasSuccessful() or bool(result.skipped))
