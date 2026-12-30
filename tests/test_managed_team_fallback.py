#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Qualify managed Teams with the production binary and disposable providers."""

from contextlib import closing, contextmanager
import base64
import errno
import fcntl
import hashlib
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
import os
from pathlib import Path
import re
import select
import shlex
import shutil
import signal
import socket
import ssl
import struct
import subprocess
import sys
import tempfile
import threading
import time
import unittest
from unittest.mock import patch
import uuid

from store_history import READER, journal_frames, read_boundary, read_events
from test_history_helper import ProtectedHistoryTests, event_timestamp
from test_history_snapshot import digest, private_digest
from test_managed_irc import RELEASE, RELEASED
from test_managed_team_irc import (
    ACTIVATE, ACTIVATED, CLIENT, HOST, RUN, RUNNING, ManagedTeamIRCTests, command, offer_pair,
)
from test_provider_https import event, response, tool_response
from test_session_view import BINARY, View, connect, exact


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
HOSTED_SEARCH_DETAIL = "private hosted search fixture detail"


def long_tool_response(hosted_search=False, *, input_tokens=None, tools=50, text=None,
                       detail_tools=None):
    if input_tokens is None:
        input_tokens = 20000 if hosted_search else 1
    identifier = "fixture-many-tools"
    text = text or f"Public commentary {GATEWAY_KEY} then {CODEX_KEY}"
    part = {"type": "output_text", "text": text, "annotations": []}
    message = {"id": "public-comment", "type": "message", "role": "assistant",
               "phase": "commentary", "status": "in_progress", "content": []}
    position = {"item_id": message["id"], "output_index": 0, "content_index": 0}
    body = event("response.created", response={"id": identifier, "status": "in_progress",
                                             "output": []})
    body += event("response.output_item.added", output_index=0, item=message)
    body += event("response.content_part.added", **position, part=dict(part, text=""))
    body += event("response.output_text.delta", **position, delta=text)
    body += event("response.output_text.done", **position, text=text)
    message = dict(message, status="completed", content=[part])
    body += event("response.output_item.done", output_index=0, item=message)
    items = [message]
    for ordinal in range(1, tools + 1):
        name, arguments = detail_tools[ordinal - 1] if detail_tools else ("irc_state", {})
        item = {"id": f"tool-{ordinal}", "type": "function_call", "status": "completed",
                "call_id": f"call-{ordinal}", "name": name, "arguments": json.dumps(arguments)}
        items.append(item)
        body += event("response.output_item.added", output_index=ordinal,
                      item=dict(item, status="in_progress", arguments=""))
        body += event("response.function_call_arguments.done", output_index=ordinal,
                      item_id=item["id"], arguments=item["arguments"])
        body += event("response.output_item.done", output_index=ordinal, item=item)
    if hosted_search:
        search = {"id": "fixture-search", "type": "web_search_call",
                  "action": {"type": "search", "query": HOSTED_SEARCH_DETAIL}}
        body += event("response.output_item.added", output_index=len(items),
                      item=dict(search, status="in_progress"))
        search["status"] = "completed"
        body += event("response.output_item.done", output_index=len(items), item=search)
        items.append(search)
    return body + event("response.completed", response={"id": identifier, "status": "completed",
        "output": items, "usage": {"input_tokens": input_tokens, "output_tokens": 3,
                                    "total_tokens": input_tokens + 3}})


def page_budget_response(texts):
    identifier = "page-budget"
    body = event("response.created", response={"id": identifier, "status": "in_progress",
                                               "output": []})
    items = []
    for ordinal, text in enumerate(texts):
        phase = "final_answer" if ordinal + 1 == len(texts) else "commentary"
        item = {"id": f"budget-{ordinal}", "type": "message", "status": "in_progress",
                "role": "assistant", "phase": phase, "content": []}
        position = {"item_id": item["id"], "output_index": ordinal, "content_index": 0}
        part = {"type": "output_text", "text": text, "annotations": []}
        body += event("response.output_item.added", output_index=ordinal, item=item)
        body += event("response.content_part.added", **position, part=dict(part, text=""))
        body += event("response.output_text.delta", **position, delta=text)
        body += event("response.output_text.done", **position, text=text)
        item = dict(item, status="completed", content=[part])
        body += event("response.output_item.done", output_index=ordinal, item=item)
        items.append(item)
    return body + event("response.completed", response={"id": identifier, "status": "completed",
        "output": items, "usage": {"input_tokens": 1, "output_tokens": 3, "total_tokens": 4}})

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

    def reply(self, body, status=200, *, retry_after=None):
        content_type = "text/event-stream"
        if isinstance(body, dict):
            body = json.dumps(body).encode()
            content_type = "application/json"
        self.send_response(status)
        self.send_header("Content-Type", content_type)
        self.send_header("Content-Length", str(len(body)))
        if retry_after is not None:
            self.send_header("Retry-After", str(retry_after))
        try:
            self.end_headers()
            self.wfile.write(body)
        except (BrokenPipeError, ConnectionResetError):
            # The cancellation fixture closes its in-flight request.
            pass

    def reply_held_prefix(self):
        prefix = event("response.created",
                       response={"id": "response", "status": "in_progress", "output": []})
        for ordinal in range(self.server.held_prefix_items):
            last = ordinal + 1 == self.server.held_prefix_items
            item = {"id": f"prefix-{ordinal}", "type": "message", "status": "in_progress",
                    "role": "assistant", "phase": "final_answer" if last else "commentary",
                    "content": []}
            position = {"item_id": item["id"], "output_index": ordinal, "content_index": 0}
            text = f"Pending {CODEX_KEY[:7]}" if last else "Earlier provisional item"
            part = {"type": "output_text", "text": text, "annotations": []}
            prefix += event("response.output_item.added", output_index=ordinal, item=item)
            prefix += event("response.content_part.added", **position, part=dict(part, text=""))
            prefix += event("response.output_text.delta", **position, delta=text)
            if not last:
                prefix += event("response.output_text.done", **position, text=text)
                prefix += event("response.output_item.done", output_index=ordinal,
                                item=dict(item, status="completed", content=[part]))
        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream")
        self.send_header("Connection", "close")
        self.end_headers()
        self.wfile.write(prefix)
        self.wfile.flush()
        self.server.gateway_seen.set()
        self.server.gateway_release.wait(8)

    def reply_held_search(self):
        body = response(text=f"Public final {CODEX_KEY} then {GATEWAY_KEY}")
        opening, terminal = body.removesuffix(b"\n\n").rsplit(b"\n\n", 1)
        opening += b"\n\n"
        terminal += b"\n\n"
        search = {"id": "fixture-search", "type": "web_search_call",
                  "action": {"type": "search", "query": HOSTED_SEARCH_DETAIL}}
        opening += event("response.output_item.added", output_index=1,
                         item=dict(search, status="in_progress"))
        opening += event("response.output_item.done", output_index=1,
                         item=dict(search, status="completed"))
        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream")
        self.send_header("Content-Length", str(len(opening) + len(terminal)))
        self.end_headers()
        self.wfile.write(opening)
        self.wfile.flush()
        self.server.gateway_seen.set()
        if self.server.gateway_release.wait(8):
            self.wfile.write(terminal)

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
        if (self.server.display_compaction and self.path == "/v1/models" and
                self.credential(subscription=False)):
            return self.reply({"data": [{"id": "gpt-6.2-sol",
                                        "metadata": {"context_window": 120000}}]})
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
        if self.server.timer_steps and self.path == GATEWAY_PATH and self.credential(False):
            arguments = self.server.timer_steps.pop(0)
            return self.reply(response() if arguments is None else
                              tool_response(count, name="timer", arguments=arguments))
        if self.server.timer_text and self.path == GATEWAY_PATH and self.credential(False):
            stage = count - self.server.timer_start
            if self.server.timer_goal:
                if count == 1:
                    return self.reply(tool_response(count, name="create_goal",
                        arguments={"objective": self.server.timer_goal}))
                if count == 2:
                    return self.reply(tool_response(count, name="update_goal", arguments={
                        "action": "block", "text": self.server.timer_goal_blocker,
                        "wait_for": self.server.timer_goal_wait}))
                stage -= 2
            if stage == 1:
                return self.reply(tool_response(count, name="timer",
                    arguments={"delay_ms": 60000, "text": "superseded fixture timer"}))
            if stage == 2:
                match = re.search(r"timer ([0-9a-f]{32}) scheduled", json.dumps(packet))
                if match is None:
                    return self.send_error(500)
                return self.reply(tool_response(count, name="timer",
                    arguments={"id": match[1], "delay_ms": 3000, "text": self.server.timer_text}))
            if stage == 5 and self.server.after_timer_release is not None:
                self.server.after_timer_seen.set()
                if not self.server.after_timer_release.wait(10):
                    return self.send_error(500)
            return self.reply(response(text="Visible fixture reply" if stage != 4 else
                f"Timer reply echoes {self.server.timer_text}"))
        if self.server.display_compaction and self.credential(subscription=False):
            if self.path == GATEWAY_PATH + "/compact":
                if self.server.room_prior_compaction and count > 1:
                    return self.send_error(404)
                self.server.compaction_seen.set()
                if not self.server.compaction_release.wait(10):
                    return self.send_error(500)
                return self.reply({"object": "response.compaction", "output": [
                    {"type": "compaction", "encrypted_content": "fixture-opaque-summary"}]})
            if self.path == GATEWAY_PATH:
                if self.server.room_prior_compaction and count == 2:
                    return self.reply(long_tool_response(tools=1, input_tokens=20000))
                if self.server.steer_before_compaction:
                    if count == 1:
                        return self.reply_held_prefix()
                    if count == 2:
                        return self.reply(long_tool_response(hosted_search=True))
                if count == 1 and not self.server.extra_compact_responses:
                    self.server.gateway_seen.set()
                    if not self.server.gateway_release.wait(10):
                        return self.send_error(500)
                    if self.server.compacting_goal is not None:
                        return self.reply(tool_response(count, name="create_goal",
                            arguments={"objective": self.server.compacting_goal}))
                    return self.reply(long_tool_response(hosted_search=True,
                        text=self.server.snapshot_commentary))
                if self.server.compacting_goal is not None and count == 2:
                    self.server.before_goal_compaction.set()
                    if not self.server.goal_compaction_input_release.wait(10):
                        return self.send_error(500)
                    return self.reply(long_tool_response(hosted_search=True))
                if self.server.room_release is not None:
                    self.server.room_response_seen.set()
                    if not self.server.room_release.wait(10):
                        return self.send_error(500)
                if self.server.compacting_goal is not None and count == 4:
                    self.server.compacted_goal_work.set()
                    if not self.server.compacted_goal_release.wait(10):
                        return self.send_error(500)
                    return self.reply(tool_response(count, name="update_goal", arguments={
                        "action": "block", "text": "wait for fixture operator", "wait_for": "operator"}))
                if ((self.server.steered_followup and count == 4) or
                        count in self.server.extra_compact_responses):
                    return self.reply(long_tool_response(input_tokens=20000,
                        text=self.server.snapshot_commentary))
                return self.reply(response(text=self.server.snapshot_final or
                    f"Public final {CODEX_KEY} then {GATEWAY_KEY}"))
        if self.path == GATEWAY_PATH and self.credential(subscription=False):
            if self.server.gateway_handler:
                return self.server.gateway_handler(self, packet, count)
            if self.server.runtime_response:
                return self.reply(self.server.runtime_response(count))
            if self.server.hosted_search_full:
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
            if self.server.hosted_search:
                return self.reply_held_search()
            if self.server.page_budget_body is not None:
                return self.reply(self.server.page_budget_body if count == 1 else response())
            if self.server.long_tools:
                if count == self.server.long_tool_start:
                    return self.reply(long_tool_response(tools=self.server.long_tool_count,
                                                         text=self.server.long_tool_text,
                                                         detail_tools=self.server.detail_tools))
                if self.server.long_action == "cancel":
                    return self.reply_held_prefix()
                if self.server.long_action == "fail":
                    return self.reply({"error": {"code": "invalid_request_error",
                                                  "message": f"private diagnostic {REFRESH_KEY}"}},
                                      400)
                if self.server.long_action == "correct_then_cancel":
                    self.server.long_action = "cancel"
                    return self.reply(response(text=""))
                self.server.gateway_seen.set()
                if not self.server.gateway_release.wait(8):
                    return self.send_error(500)
                return self.reply(response(text=self.server.gateway_final_text))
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
            if self.server.hosted_search_full:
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
                return self.reply(response(text=self.server.snapshot_final or
                    f"direct answer {GATEWAY_KEY} then {CODEX_KEY}"))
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
        self.server.snapshot_commentary = None
        self.server.snapshot_final = None
        self.server.daemon_threads = False
        self.server.tls = tls
        self.server.lock = threading.Lock()
        self.server.calls = []
        self.server.failure = "service_unavailable"
        self.server.gateway_handler = None
        self.server.runtime_response = None
        self.server.long_tool_cycles = 0
        self.server.fill_with_messages = False
        self.server.renew = False
        self.server.direct = False
        self.server.page_budget_body = None
        self.server.long_tools = False
        self.server.long_tool_start = 1
        self.server.long_tool_count = 50
        self.server.long_tool_text = None
        self.server.gateway_final_text = f"Public final {CODEX_KEY} then {GATEWAY_KEY}"
        self.server.detail_tools = None
        self.server.hosted_search = False
        self.server.hosted_search_full = False
        self.server.display_compaction = False
        self.server.steer_before_compaction = False
        self.server.compacting_goal = None
        self.server.before_goal_compaction = threading.Event()
        self.server.goal_compaction_input_release = threading.Event()
        self.server.goal_compaction_input_release.set()
        self.server.compacted_goal_work = threading.Event()
        self.server.compacted_goal_release = threading.Event()
        self.addCleanup(self.server.compacted_goal_release.set)
        self.server.steered_followup = False
        self.server.extra_compact_responses = ()
        self.server.room_release = None
        self.server.room_prior_compaction = False
        self.server.room_response_seen = threading.Event()
        self.server.compaction_seen = threading.Event()
        self.server.compaction_release = threading.Event()
        self.addCleanup(self.server.compaction_release.set)
        self.server.long_action = None
        self.server.held_prefix_items = 1
        self.server.fixed_primary = False
        self.server.other_programs = ["standard", "daybreak_blue"]
        self.server.direct_tool = "irc_state"
        self.server.timer_text = None
        self.server.timer_steps = []
        self.server.timer_goal = None
        self.server.timer_goal_blocker = "wait for fixture operator"
        self.server.timer_goal_wait = "operator"
        self.server.timer_start = 0
        self.server.after_timer_seen = threading.Event()
        self.server.after_timer_release = None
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
        self.display_reader = BINARY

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
              retry_limit=None, turn_retry_limit=1, gateway_idle=None,
              prompt=f"fixture Team input {GATEWAY_KEY} then {CODEX_KEY}", read_agents=False):
        root = self.root / name
        root.mkdir(mode=0o700)
        (root / "state").mkdir(mode=0o700)
        if read_agents:
            (root / "AGENTS.md").write_text("Internal fixture instruction marker.\n")
        gateway = root / "key"
        gateway.write_text(GATEWAY_KEY + "\n")
        gateway.chmod(0o600)
        config = root / "frozen.ini"
        primary = "codex-lb" if direct is None else "codex"
        model = "gpt-6.2-sol" if direct is None else FALLBACK_MODEL
        effort = "high" if direct is None else "low"
        fallback = f"fallback_model = codex/{FALLBACK_MODEL}/low\n" if direct is None and irc_v2 else ""
        retry = (f"retry_auto = true\nmax_turn_retries = {turn_retry_limit}" if recovery
                 else "retry_auto = false")
        if retry_limit is not None:
            retry += f"\nmax_turn_retries_overloaded = {retry_limit}"
        idle = f"idle_timeout_ms = {gateway_idle}\n" if gateway_idle else ""
        daybreak = ("fallback_daybreak = true\n" if direct is None else
                    "primary_daybreak = true\n" if direct else "")
        private_pair = (f'[model-limit codex-lb/{FALLBACK_MODEL}]\nreasoning_efforts = ["low"]\n'
                        if direct is not None else "")
        compact = "auto_compact_input_tokens = 10000\n" if self.server.display_compaction else ""
        other_pairs = (f'[model-limit codex-lb/{OTHER_MODEL}]\nreasoning_efforts = ["high"]\n'
                       f'[model-limit codex/{OTHER_MODEL}]\nreasoning_efforts = ["high"]\n'
                       if fixed_primary else "")
        config.write_text(f"""[agent]
provider = {primary}
model = {model}
reasoning_effort = {effort}
{fallback}{retry}
auto_update = false
read_agents_md = {str(read_agents).lower()}
[provider codex-lb]
auth = api_key
base_url = {self.endpoint}/v1
api_key = {gateway}
exact_token_count = false
{idle}{compact}[provider codex]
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

    def protected(self, owner, bound, anchor, *, sealed=None, live=False, through=None, before=0,
                  timing=False, final=False, prior_bound=None, activity=False, reader=None):
        view, journal, *_ = owner
        identify = ProtectedHistoryTests.file_identity
        # A sealed-only reader is distinct from the original journal producer.
        instance = uuid.uuid4().hex if sealed is not None else view.capabilities["instance"]
        request = dict(instance=instance, watermark=bound,
                       through=bound["seq"] if through is None else through, before=before, turns=1,
                       directory=identify(journal.parent), journal=identify(journal), **anchor)
        if sealed is not None:
            request["sealed"] = sealed
        if live:
            request["live"] = 1
        requests = []
        if prior_bound is not None:
            requests.append(dict(request, watermark=prior_bound, through=prior_bound["seq"], live=1))
        if timing:
            request["timing"] = int(timing)
            if timing == 2 and requests:
                requests[0]["timing"] = 2
        if final:
            request["final"] = 1
        if activity:
            request["activity"] = 1
        requests.append(request)
        root = journal.parents[3]
        helper = subprocess.run(
            [str(reader or BINARY), "--internal-history-v1", str(root / "state"), journal.parent.name,
             "protected"], input="".join(json.dumps(item) + "\n" for item in requests).encode(),
            capture_output=True,
            timeout=10, cwd=root, env={"HOME": str(root)})
        self.assertEqual(helper.returncode, 0)
        self.assert_masked(helper.stdout.decode())
        ready, *pages = map(json.loads, helper.stdout.splitlines())
        self.assertEqual(ready, {"type": "protected_ready", "session": journal.parent.name})
        self.assertEqual(len(pages), len(requests))
        if prior_bound is not None:
            self.assertEqual(pages[0]["type"], "protected_turns_page")
            self.assertEqual(pages[0]["page_watermark"], prior_bound)
            if timing == 2:
                self.assertEqual(pages[0]["request"]["timing"], 2)
            else:
                self.assertNotIn("timing", pages[0])
        return pages[-1]

    def assert_turn_timing(self, journal, page, terminal=None):
        expected = {"turn_id": None, "started_at_ms": None, "completed_at_ms": None}
        events = [event for event in read_events(journal)
                  if event["seq"] <= page["page_watermark"]["seq"]]
        start = next(event for event in reversed(events) if event["type"] == "turn_started")
        expected["turn_id"] = start["data"]["turn_id"]
        expected["started_at_ms"] = start["time_ms"]
        if terminal is not None:
            ended, = (event for event in events if event["type"] == terminal and
                      event["data"]["turn_id"] == expected["turn_id"])
            expected["completed_at_ms"] = ended["time_ms"]
        self.assertEqual(page["request"]["timing"], 1)
        self.assertEqual(page["timing"], expected)

    def assert_row_timestamps(self, events, page):
        events = {event["seq"]: event for event in events
                  if event["seq"] <= page["page_watermark"]["seq"]}
        terminal = {event["data"]["response_id"]: event for event in events.values()
                    if event["type"] in ("response_completed", "response_interrupted")}
        for row in page["rows"]:
            parts = row["id"].split("/")
            if parts[0] == "event":
                event = events[int(parts[1])]
                self.assertEqual(event["type"], parts[2])
            else:
                event = terminal.get(parts[0])
                if event is None:
                    self.assertNotIn("timestamp", row)
                    continue
            self.assertEqual(row["timestamp"], event_timestamp(event))

    def assert_masked(self, value):
        for literal in (GATEWAY_KEY, CODEX_KEY, RENEWED_KEY, REFRESH_KEY, ACCOUNT):
            self.assertFalse(literal in value, "credential in protected readback")

    def start_team(self, *, peer_recovery=False, **lead_options):
        lead = self.owner("lead", **lead_options)
        peer = self.owner("peer", peer=True, recovery=peer_recovery)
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
            if sequence == 2:
                return failure
            if sequence == 3:
                return tool_response(sequence, name="create_goal",
                                     arguments={"source": "current_request"})
            if sequence == 5:
                return tool_response(sequence, name="update_goal", arguments={"action": "complete"})
            if sequence == 7:
                return response(partial=True) + failure
            if sequence == 8:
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
                         ["response_failed", "turn_failed"])
        self.assertEqual(failed["active_goal_count"], 0)
        self.assertEqual(len(self.server.calls), 2)
        first_turn, failed_turn = self.turn_receipts(journal)
        self.assertEqual(first_turn["start"], initial["seq"])
        self.assertEqual((failed_turn["start"], failed_turn["outcome"]),
                         (failed_input["seq"], "turn_failed"))

        fresh = submit(goal_prompt, failed)
        goal_state = view.until("state", lambda message:
            not message["state"]["active"] and not message["state"]["active_goal_count"] and
            message["state"]["goal_set_revision"] > fresh["seq"] and
            message["state"].get("last_completed_response", {}).get("seq", 0) > fresh["seq"])["state"]
        scope = view.goal_scope(goal_state)
        goal, = view.goal_page(scope)["goals"]
        self.assertEqual(goal["status"], "completed")
        self.assertEqual(view.goal_field(scope, goal["id"], "objective")["value"], goal_prompt)
        self.assertEqual([path for path, _ in self.server.calls], [GATEWAY_PATH] * 6)
        create, = [tool for tool in self.server.calls[2][1]["tools"]
                   if tool.get("name") == "create_goal"]
        self.assertEqual(create["parameters"]["required"], ["source"])
        self.assertEqual(self.protected(lead, self.watermark(goal_state), anchor)["type"],
                         "protected_turns_page")
        initial_turn, _, fresh_turn, goal_turn = self.turn_receipts(journal)
        self.assertEqual(initial_turn["start"], initial["seq"])
        self.assertEqual(fresh_turn["input"], dict(source="submit", request=fresh["id"], seq=fresh["seq"]))
        self.assertEqual(goal_turn["kind"], "goal")
        self.assert_masked(json.dumps([initial_turn, fresh_turn, goal_turn]))

        lost = self.idle_after_terminal(view, journal, submit(lost_prompt, goal_state), "turn_failed")
        denied = self.idle_after_terminal(view, journal, submit(denied_prompt, lost))
        self.assertEqual(denied["goal_set_revision"], goal_state["goal_set_revision"])
        self.assertEqual([path for path, _ in self.server.calls], [GATEWAY_PATH] * 9)
        create, = [tool for tool in self.server.calls[7][1]["tools"]
                   if tool.get("name") == "create_goal"]
        self.assertEqual(create["parameters"]["required"], ["objective"])
        events = read_events(journal)
        self.assertEqual([event["data"]["text"] for event in events if
                          event["type"] == "input_received"],
                         [prompt, failed_prompt, goal_prompt, lost_prompt, denied_prompt])
        self.assertTrue(any(event["type"] == "response_failed" and
                            goal_state["seq"] < event["seq"] <= lost["seq"] and
                            event["data"]["partial_public"] for event in events))
        self.assertEqual(len(list(self.turn_receipts(journal))), 4)
        self.assertEqual(self.protected(lead, self.watermark(denied), anchor)["type"],
                         "coverage_hold")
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

    def test_image_tool_preserves_protected_history(self):
        image = Path(self.auth).parent / "sample.png"
        image.write_bytes(base64.b64decode(
            "iVBORw0KGgoAAAANSUhEUgAAAIAAAACACAIAAABMXPacAAABGUlEQVR4nO3RQQ2DAAAEQSzUJLaR"
            "0irgQ0jvsXNZAZfM8bXpjvWB+gCMB2A8AOMBGA/AeADGAzAegPEAjAdgPADjARgPwHgAxgMw3hOA"
            "z3npLgAA2gEA0A4AgHYAALQDAKAdAADtAABoBwBAOwAA2gEA0A4AgHYAALQDAKAdAADtAABoBwBA"
            "OwAA2gEA0A4AgHYAALQDAKAdAADtAABoBwBAOwAA2gEA0A4AgHYAALQDAKAdAADtAABoBwBAOwAA"
            "2gEA0A4AgHYAALQDAKAdAADtAABoBwBAOwAA2gEA0A4AgHYAALQDAKAdAADtAABo9w8Ae3EAxgMw"
            "HoDxAIwHYDwA4wEYD8B4AMYDMB6A8QCMB2A8AOMBGO8HR50HZTXPDzUAAAAASUVORK5CYII="
        ))
        self.server.runtime_response = lambda _: response(text="Ready")
        lead, _, initial, _ = self.start_fixed_primary(None)
        view, journal, *_ = lead
        start = len(self.server.calls)
        replies = iter([
            tool_response(1, name="view_image", arguments={"path": str(image)}),
            response(text="Blue square"),
            response(text="Next answer"),
        ])
        self.server.runtime_response = lambda _: next(replies)
        for text, answer in (("Inspect the image", "Blue square"), ("Continue", "Next answer")):
            receipt = view.result(view.submit(text))
            self.assertEqual(receipt["status"], "committed")
            state = self.idle_after_terminal(view, journal, receipt)
            calls = [body for path, body in self.server.calls[start:] if path.endswith("/responses")]
            self.assertIn("input_image", json.dumps(calls[1]["input"]))
            page = self.protected(lead, self.watermark(state),
                                  {"initial": {"seq": initial, "id": lead[5]}})
            self.assertEqual(page["type"], "protected_turns_page", page.get("reason"))
            self.assertIn(answer, [row["text"] for row in page["rows"]])
            self.assertNotIn("data:image", json.dumps(page))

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
        self.server.hosted_search_full = True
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

    def test_recovery_owner_holds_fresh_context_until_exact_release(self):
        self.check_recovery_owner_recut()

    def test_recovery_room_refuses_release_with_changed_retired_head(self):
        self.check_recovery_owner_recut(change_retired_head=True)

    def test_released_recovery_owner_can_prepare_and_reopen(self):
        self.check_recovery_owner_recut(lasting=True)

    def test_released_recovery_owner_holds_on_changed_run_evidence(self):
        self.check_recovery_owner_recut(lasting=True, change_run_evidence=True)

    def check_recovery_owner_recut(self, *, change_retired_head=False, lasting=False,
                                   change_run_evidence=False):
        from test_managed_room_hold import ManagedRoomHoldTests

        old_lead, old_peer, initial, _ = self.start_fixed_primary(None)
        if lasting:
            self.server.display_compaction = True
            self.server.compaction_release.set()
            old_view, old_journal, *_ = old_lead
            before = read_boundary(old_journal)
            compact = old_view.result(old_view.command("/compact"))
            self.assertEqual(compact["status"], "completed", compact)
            ProtectedHistoryTests.wait_event(
                self, old_journal, "compaction_completed", before["seq"])
            self.server.display_compaction = False
        owners = (old_lead, old_peer)
        originals = []
        for owner in owners:
            view, journal, *_ = owner
            witness = self.cold_owner_witness(owner)
            originals.append((witness, view.states[-1].get("startup"), journal.read_bytes()))
            signal.pidfd_send_signal(view.fixture_pidfd, signal.SIGKILL)
        for owner in owners:
            self.assertTrue(select.select([owner[0].fixture_pidfd], [], [], 5)[0])
        calls = len(self.server.calls)
        successors = []
        for number, (owner, original) in enumerate(zip(owners, originals)):
            _, journal, *_ = owner
            witness, startup, prefix = original
            cut = read_boundary(journal)
            file_pin = ":".join(witness[name][field] for name in ("directory", "lock", "journal")
                                for field in ("dev", "ino"))
            role = ("peer:{end}:{sha256}:{context_sha256}".format(**startup)
                    if startup else f"{initial}:{old_lead[5]}")
            pins = (file_pin + ":{seq}:{end}:{sha256}".format(**cut) +
                    f":{role}:{witness['auth_revision']}")
            predecessor = witness["instance"]
            operation = uuid.uuid4().hex
            launch = dict(root=journal.parents[3], auth_dir=self.auth,
                          environment=self.environment, goal_policy=number == 0,
                          fixed_primary=number == 0,
                          context_recovery=(journal.parent.name, pins, operation, predecessor))
            self.launch("lead" if not number else "peer", refused=True, **launch)
            self.assertEqual(journal.read_bytes(), prefix)

            self.guard_recovery_lock(journal)
            restored = self.launch("lead" if not number else "peer", **launch)
            view = restored[0]
            self.assertIn("context_recovery_v1", view.capabilities["features"])
            self.assertIn("irc_room_reconnect_v1", view.capabilities["features"])
            self.assertNotIn("update_resume_v1", view.capabilities["features"])
            state = view.states[-1]
            context = state["context_recovery_v1"]
            for catalog in ("channels", "queries", "connections"):
                self.assertEqual(state[catalog], [])
            self.assertEqual(context, dict(operation=operation, predecessor=predecessor,
                config_sha256=self.config_hash(journal.parents[3]),
                role="startup" if startup else "lead", cut=cut, boundary=self.watermark(state),
                status="held"))
            self.assertEqual(state["seq"], cut["seq"] + 1)
            instance = view.capabilities["instance"]
            self.assertNotEqual(instance, predecessor)
            raw = journal.read_bytes()
            self.assertTrue(raw.startswith(prefix))
            last = read_events(journal)[-1]
            self.assertEqual((last["type"], last["seq"]), ("context_recovery_boundary", state["seq"]))
            self.assertEqual(last["data"]["successor"], instance)
            self.assertEqual(self.cold_owner_witness(owner), witness)
            proof = json.loads(journal.with_name(
                f"managed-cold-recovery-v1.{instance}.json").read_bytes())
            self.assertEqual(proof["instance"], instance)
            self.assertEqual(proof["context_recovery_v1"], context)
            self.assertEqual(view.result(view.submit("hold before RUN"))["status"], "rejected")
            if lasting:
                refused = self.prepare_resume(view, journal, self.watermark(state))
                self.assertEqual(refused["status"], "rejected", refused)
            args = {k: val for k, val in context.items() if k != "status"}
            self.recovery_release(view, journal, args, "rejected")
            self.assertEqual(journal.read_bytes(), raw)
            successors.append((restored, args, launch))
        self.assertEqual(len(self.server.calls), calls)

        lead, peer = (item[0] for item in successors)
        seats = ((lead, HOST), (peer, CLIENT))
        # Restore the lead's policy while the separate owner hold remains in force.
        self.assertEqual(lead[0].states[-1]["managed_goal_policy_v1"]["phase"], "held")
        self.enable_goal_policy(lead[0])

        def epoch_command(owner, side, epoch, operation, reply, latch, offer=False):
            ManagedRoomHoldTests.epoch_command(
                self, owner, side, epoch, operation, reply, latch, offer)

        def joined(state, connection):
            return state["context_recovery_v1"]["status"] == "joining" and {
                channel["route"]["identity"] for channel in state["channels"]
                if channel["joined"] and channel["route"]["connection"] == connection
            } == {"agent", "operator"}

        retired_connections = {}
        joining_frames = {}
        for epoch in (1, 2):
            controller, latch = self.pair(socket.SOCK_SEQPACKET)
            latch.setblocking(False)
            for owner, side in seats:
                epoch_command(owner, side, epoch, 19, 20, latch, offer=True)
            pairs = self.attach(lead, peer, epoch, epoch)
            connections = [self.joined_room(owner)["connection"] for owner, _ in seats]
            for owner, side in reversed(seats):
                epoch_command(owner, side, epoch, 21, 22, latch)
            for owner, args, _ in successors:
                self.recovery_release(owner[0], owner[1], args, "rejected")
            self.assertEqual(controller.send(b"\x01"), 1)
            for (owner, _, _), connection in zip(successors, connections):
                view = owner[0]
                if epoch == 2:
                    self.assertNotEqual(connection, retired_connections[view])
                if not joined(view.states[-1], connection):
                    view.until("state", lambda row: joined(row["state"], connection))
                if epoch == 1:
                    retired_connections[view] = connection
                    joining_frames[view] = len(view.states) - 1
                self.assertEqual(view.result(view.submit("hold after enable"))["status"],
                                 "rejected")
            if epoch == 1:
                controller.shutdown(socket.SHUT_RDWR)
                for pair in pairs:
                    for stream in pair:
                        stream.shutdown(socket.SHUT_RDWR)
                for owner, args, _ in successors:
                    self.recovery_release(owner[0], owner[1], args, "rejected")
                for owner, side in seats:
                    epoch_command(owner, side, epoch, 25, 26, latch)
                if change_retired_head:
                    journal = peer[1]
                    prefix = journal.read_bytes()
                    with journal.open("ab") as changed:
                        changed.write(b"\0")
                        changed.flush()
                        os.fsync(changed.fileno())
                    epoch_command(peer, CLIENT, epoch, 23, None, latch)
                    self.assertEqual(journal.read_bytes(), prefix + b"\0")
                    self.assertEqual(len(self.server.calls), calls)
                    return
                for owner, side in reversed(seats):
                    epoch_command(owner, side, epoch, 23, 24, latch)
                for owner, args, _ in successors:
                    view = owner[0]
                    self.recovery_release(view, owner[1], args, "rejected")
                    if any(row["joined"] for row in view.states[-1]["channels"]):
                        view.until("state", lambda row:
                                   not any(channel["joined"] for channel in row["state"]["channels"]))
        self.assertEqual(len(self.server.calls), calls)
        for owner, args, _ in reversed(successors):
            view, journal, *_ = owner
            self.assertEqual({row["context_recovery_v1"]["status"]
                              for row in view.states[joining_frames[view]:]}, {"joining"})
            self.assertEqual(view.result(view.submit("hold after RUN"))["status"], "rejected")
            changed = dict(args, boundary={**args["boundary"], "sha256": "0" * 64})
            self.recovery_release(view, journal, changed, "rejected")
            if lasting and owner is lead:
                self.assert_snapshot_ready(owner, "busy")
            draft = view.draft()
            view.replace_draft(draft["revision"], "Retained fixture draft")
            before = view.draft()
            receipt = self.recovery_release(view, journal, args, "committed")
            self.assertEqual(receipt["seq"], 0)
            self.assertEqual(receipt["expected"], {
                **args, "generation": view.generation, "session": journal.parent.name,
                "instance": view.capabilities["instance"],
            })
            with closing(View(journal.parent)) as observer:
                observer.until("state", lambda row:
                    row["state"]["context_recovery_v1"]["status"] == "released")
                self.assertEqual(observer.receipt(receipt["id"]), receipt)
            self.recovery_release(view, journal, args, "rejected")
            self.assertEqual(view.draft(), before)
        self.assertEqual(len(self.server.calls), calls)

        self.server.runtime_response = lambda _: response(text="Fresh context completion.")
        view = lead[0]
        prompt = "Explicit fresh context request."
        if lasting:
            self.assert_recovery_send_ready(lead)
            self.check_recovery_turn(lead, prompt, old_lead[6])
            self.assertNotIn("fixture-opaque-summary", json.dumps(self.server.calls[calls:]))
        else:
            receipt = view.result(view.submit(prompt))
            self.assertEqual(receipt["status"], "committed")
            self.completed(view, receipt["seq"])
        prompt = "Explicit fresh follow-up."
        if lasting:
            self.check_recovery_turn(lead, prompt, old_lead[6], "Explicit fresh context request.")
        else:
            receipt = view.result(view.submit(prompt))
            self.assertEqual(receipt["status"], "committed")
            self.completed(view, receipt["seq"])
        seen = json.dumps(self.server.calls[calls:])
        self.assertIn("Explicit fresh context request.", seen)
        self.assertIn("Explicit fresh follow-up.", seen)
        self.assertNotIn(old_lead[6], seen)
        self.assertNotIn("hold before RUN", seen)
        self.assertNotIn("hold after RUN", seen)
        events = read_events(lead[1])
        self.assertEqual(sum(event["type"] == "context_recovery_boundary" for event in events), 1)
        if lasting:
            peer_prompt = "Explicit fresh Startup work."
            self.check_recovery_turn(peer, peer_prompt, old_lead[6])
            self.server.display_compaction = True
            self.server.compaction_release.set()
            before = read_boundary(lead[1])
            compact = view.result(view.command("/compact"))
            self.assertEqual(compact["status"], "completed", compact)
            completion = ProtectedHistoryTests.wait_event(
                self, lead[1], "compaction_completed", before["seq"])
            self.assertGreater(completion["seq"], before["seq"])
            self.server.display_compaction = False
            for owner, _ in seats:
                view = owner[0]
                view.replace_draft(view.draft()["revision"], "")
                refused = self.prepare_resume(view, owner[1], read_boundary(owner[1]))
                self.assertEqual(refused["status"], "rejected", refused)
            self.check_released_reopen(seats, old_lead, initial, controller, latch, epoch,
                                       epoch_command, successors, change_run_evidence)
            return
        for owner, _, launch in successors:
            signal.pidfd_send_signal(owner[0].fixture_pidfd, signal.SIGKILL)
            self.assertTrue(select.select([owner[0].fixture_pidfd], [], [], 5)[0])
            content = owner[1].read_bytes()
            self.launch("reissue", refused=True, **launch)
            self.assertEqual(owner[1].read_bytes(), content)

    def check_released_reopen(self, seats, old_lead, initial, controller, latch, epoch,
                              epoch_command, successors, change_run_evidence):
        contexts = [entry[1] for entry in successors]
        original_instances = [entry[0][0].capabilities["instance"] for entry in successors]
        for round_number in (1, 2):
            controller.shutdown(socket.SHUT_RDWR)
            for owner, side in seats:
                epoch_command(owner, side, epoch, 25, 26, latch)
            for owner, _ in seats:
                refused = self.prepare_resume(owner[0], owner[1], read_boundary(owner[1]))
                self.assertEqual(refused["status"], "rejected", refused)
            for owner, side in reversed(seats):
                epoch_command(owner, side, epoch, 23, 24, latch)

            next_owners = []
            calls = len(self.server.calls)
            for (owner, side), context, original_instance in zip(seats, contexts, original_instances):
                view, journal, *_ = owner
                instance = view.capabilities["instance"]
                root = journal.parents[3]
                bound = read_boundary(journal)
                self.assertEqual(self.prepare_resume(view, journal, context["boundary"])["status"],
                                 "rejected")
                prepared = self.prepare_resume(view, journal, bound)
                self.assertEqual(prepared["status"], "prepared", (side, prepared))
                self.assertTrue(prepared["direct_covered"], prepared)
                self.assertEqual(prepared["watermark"], bound)
                if side == HOST:
                    self.assert_snapshot_ready(owner, "unavailable")
                if side == CLIENT:
                    self.assertEqual(prepared["startup"], view.states[-1]["startup"])
                    role = "peer:{end}:{sha256}:{context_sha256}".format(**prepared["startup"])
                else:
                    self.assertEqual((prepared["initial_seq"], prepared["initial_request_id"]),
                                     (initial, old_lead[5]))
                    role = f"{initial}:{old_lead[5]}"
                revision = prepared["auth_revision"]
                self.assertTrue(revision.startswith(REVISION + "."))
                prefix = journal.read_bytes()
                index = journal.with_name("history.idx")
                indexed = index.read_bytes()
                view.fixture_frontend.close()
                self.assertTrue(select.select([view.fixture_pidfd], [], [], 5)[0])
                self.assertEqual(journal.read_bytes(), prefix)
                witness_path = journal.with_name(f"managed-cold-recovery-v1.{instance}.json")
                raw_witness = witness_path.read_bytes()
                witness = json.loads(raw_witness)
                self.assertEqual(witness["context_recovery_v1"], {**context, "status": "held"})
                files = {key: {"device": int(witness[key]["dev"]),
                               "inode": int(witness[key]["ino"])}
                         for key in ("directory", "lock", "journal")}
                discovery = dict(operation="settled_eof", instance_id=instance, **files)
                helper = [str(BINARY), "--internal-stop-evidence-v1", str(root / "state"),
                          journal.parent.name]
                reply = subprocess.run(helper, input=json.dumps(discovery).encode() + b"\n",
                                       capture_output=True, timeout=7)
                self.assertEqual(reply.returncode, 0, reply.stdout)
                self.assertEqual(json.loads(reply.stdout), dict(type="settled_eof",
                    instance_id=instance, session_id=journal.parent.name, through=bound,
                    auth_revision=revision, **files))
                pins = ":".join(witness[key][part] for key in files for part in ("dev", "ino"))
                cut = pins + ":{seq}:{end}:{sha256}".format(**bound)
                launch = dict(root=root, auth_dir=self.auth, environment=self.environment,
                              goal_policy=side == HOST, fixed_primary=side == HOST,
                              resume=(journal.parent.name, f"{cut}:{role}:{revision}"))
                self.launch("lead" if side == HOST else "peer", refused=True, **launch)
                self.launch("lead" if side == HOST else "peer", refused=True,
                            released_instance=uuid.uuid4().hex, **launch)
                if round_number == 1:
                    self.cross_released_source(side, launch, journal, witness_path, raw_witness,
                                               instance)
                name = "lead" if side == HOST else "peer"
                reopened = self.launch(name, released_instance=instance, **launch)
                current = reopened[0]
                new_instance = current.capabilities["instance"]
                self.assertNotIn(new_instance, (instance, original_instance) if round_number > 1
                                 else (instance,))
                self.assertIn("irc_room_reconnect_v1", current.capabilities["features"])
                self.assertNotIn("update_resume_v1", current.capabilities["features"])
                self.assertEqual(current.states[-1]["context_recovery_v1"]["status"], "held")
                if side == HOST:
                    self.assert_snapshot_ready(reopened, "busy")
                else:
                    self.assertNotIn("snapshot_ready", current.capabilities["features"])
                new_witness = json.loads(journal.with_name(
                    f"managed-cold-recovery-v1.{new_instance}.json").read_bytes())
                self.assertEqual(new_witness, {**witness, "instance": new_instance, "startup": bound})
                self.assertEqual(witness_path.read_bytes(), raw_witness)
                self.assertEqual(journal.read_bytes(), prefix)
                self.assertEqual(index.read_bytes(), indexed)
                refused = current.result(current.submit("hold on later Resume"))
                self.assertEqual(refused["status"], "rejected")
                self.assertEqual(self.prepare_resume(current, journal, bound)["status"], "rejected")
                self.recovery_release(current, journal, context, "rejected")
                next_owners.append((reopened, side))
            self.assertEqual(len(self.server.calls), calls)

            seats = next_owners
            lead, peer = (seat[0] for seat in seats)
            self.enable_goal_policy(lead[0])
            epoch = 1
            controller, latch = self.pair(socket.SOCK_SEQPACKET)
            latch.setblocking(False)
            for owner, side in seats:
                epoch_command(owner, side, epoch, 19, 20, latch, offer=True)
            self.attach(lead, peer, epoch, epoch)
            for owner, _ in seats:
                self.joined_room(owner)
                owner[0].until("state", lambda row:
                    row["state"]["context_recovery_v1"]["status"] == "joining")
            if change_run_evidence:
                # Both reopened owners already reported JOIN. The mutations
                # precede the RUN exchange and its one shared activation byte.
                lead_journal, peer_journal = lead[1], peer[1]
                bounds = [read_boundary(path) for path in (lead_journal, peer_journal)]
                lead_prefix, peer_prefix = (path.read_bytes() for path in
                                           (lead_journal, peer_journal))
                config = lead_journal.parents[3] / "frozen.ini"
                replacement = config.with_suffix(".replacement")
                replacement.write_bytes(config.read_bytes())
                replacement.chmod(0o600)
                replacement.replace(config)
                with peer_journal.open("ab") as stream:
                    stream.write(b"\0")
                    stream.flush()
                    os.fsync(stream.fileno())
            for owner, side in reversed(seats):
                epoch_command(owner, side, epoch, 21, 22, latch)
            self.assertEqual(len(self.server.calls), calls)
            self.assertEqual(controller.send(b"\x01"), 1)
            if change_run_evidence:
                for (owner, side), bound in zip(seats, bounds):
                    with self.subTest(side=side):
                        view, journal, *_ = owner
                        request = view.direct_request("hold on changed RUN evidence", bound)
                        view.send(**request)
                        reply = view.result(request["id"])
                        with closing(View(journal.parent)) as observer:
                            state = observer.until("state")["state"]
                            self.assertEqual(state["context_recovery_v1"]["status"], "joining")
                        self.assertEqual((reply["status"], reply["seq"]), ("rejected", 0))
                        if side == HOST:
                            self.assert_snapshot_ready(owner, "busy")
                        self.assertTrue(all(state["context_recovery_v1"]["status"] != "released"
                                            for state in view.states))
                self.assertEqual(len(self.server.calls), calls)
                self.assertEqual(lead_journal.read_bytes(), lead_prefix)
                self.assertEqual(peer_journal.read_bytes(), peer_prefix + b"\0")
                return
            for owner, _ in seats:
                owner[0].until("state", lambda row:
                    row["state"]["context_recovery_v1"]["status"] == "released")
            for owner, side in seats:
                prompt = f"Later context {round_number} seat {side}."
                previous = "Explicit fresh Startup work." if side == CLIENT else (
                    "fixture-opaque-summary")
                if side == HOST:
                    self.assert_recovery_send_ready(owner)
                self.check_recovery_turn(owner, prompt, old_lead[6], previous)

        self.server.timer_steps = [{"delay_ms": 60000, "text": "Retained fixture timer"}, None]
        view, journal, *_ = lead
        request = view.direct_request("Schedule the fixture timer.", read_boundary(journal))
        view.send(**request)
        receipt = view.result(request["id"])
        self.assertEqual(receipt["status"], "committed", receipt)
        self.idle_after_terminal(view, journal, receipt)
        self.assertTrue(any(event["type"] == "timer_scheduled" and event["seq"] > receipt["seq"]
                            for event in read_events(journal)))
        self.assert_snapshot_ready(lead, "busy")

    def assert_recovery_send_ready(self, owner):
        view, *_ = owner
        self.assertNotIn("update_drain_v1", view.capabilities["features"])
        self.assertNotIn("update_goal_pause_v1", view.capabilities["features"])
        state = view.states[-1]
        self.assertGreater(state["goal_set_revision"], 0)
        self.assert_snapshot_ready(owner, "conflict", goal_set_revision=state["goal_set_revision"])
        self.assert_snapshot_ready(owner)
        self.assert_snapshot_ready(owner, "conflict", instance="0" * 32)
        stale = state["context_recovery_v1"]["boundary"]
        self.assert_snapshot_ready(owner, "conflict", watermark=stale)

    def check_recovery_turn(self, owner, prompt, pre_boundary, previous=None):
        view, journal, *_ = owner
        calls = len(self.server.calls)
        request = view.direct_request(prompt, read_boundary(journal))
        view.send(**request)
        receipt = view.result(request["id"])
        expected = {key: request[key] for key in ("session", "instance", "generation", "watermark")}
        expected["text_sha256"] = hashlib.sha256(prompt.encode()).hexdigest()
        self.assertEqual(receipt, dict(type="result", operation="submit_direct",
            id=request["id"], status="committed", seq=request["watermark"]["seq"] + 1,
            event="input_received", expected=expected, draft_cleared=0))
        self.completed(view, receipt["seq"])
        with closing(View(journal.parent)) as observer:
            self.assertEqual(observer.capabilities["instance"], request["instance"])
            self.assertEqual(observer.receipt(request["id"]), receipt)
        events = read_events(journal)
        turn = next(event for event in events if event["type"] == "turn_started" and
                    event["seq"] > receipt["seq"])
        terminals = [event for event in events if event["type"] == "turn_completed" and
                     event["data"]["turn_id"] == turn["data"]["turn_id"]]
        self.assertEqual(len(terminals), 1)
        requests = [packet for _, packet in self.server.calls[calls:] if packet is not None]
        self.assertEqual(len(requests), 1)
        wire = json.dumps(requests[0]["input"])
        self.assertEqual(wire.count(prompt), 1)
        self.assertNotIn(pre_boundary, wire)
        self.assertNotIn("hold on later Resume", wire)
        if previous:
            self.assertIn(previous, wire)
        proofs = [proof for proof in self.turn_receipts(journal)
                  if (proof.get("input") or {}).get("request") == receipt["id"]]
        self.assertEqual(len(proofs), 1)
        self.assertEqual(proofs[0]["instance"], view.capabilities["instance"])
        self.assertEqual(proofs[0]["input"]["seq"], receipt["seq"])
        self.assertEqual(proofs[0]["close"]["seq"], terminals[0]["seq"])
        self.assert_masked(json.dumps(proofs[0]["rows"]))
        self.assertEqual(sum(event["type"] == "context_recovery_boundary"
                             for event in events), 1)

    def cross_released_source(self, side, launch, journal, witness, raw_witness, instance):
        name = "lead" if side == HOST else "peer"
        original = journal.read_bytes()
        index = journal.with_name("history.idx")
        indexed = index.read_bytes()
        altered = json.loads(raw_witness)
        altered["context_recovery_v1"]["role"] = "startup" if side == HOST else "lead"
        witness.write_text(json.dumps(altered) + "\n")
        self.launch(name, refused=True, released_instance=instance, **launch)
        witness.write_bytes(raw_witness)

        guard = journal.with_name("lock.recovery")
        guard.unlink()
        self.launch(name, refused=True, released_instance=instance, **launch)
        self.guard_recovery_lock(journal)

        with journal.open("ab") as stream:
            stream.write(b"\0")
        self.launch(name, refused=True, released_instance=instance, **launch)
        self.assertEqual(journal.read_bytes(), original + b"\0")
        with journal.open("r+b") as stream:
            stream.truncate(len(original))
        self.assertEqual(index.read_bytes(), indexed)

    def test_recovery_owner_death_at_boundary_prevents_relaunch(self):
        peer = self.owner("peer", peer=True)
        view, journal, *_ = peer
        witness = self.cold_owner_witness(peer)
        startup = view.states[-1]["startup"]
        signal.pidfd_send_signal(view.fixture_pidfd, signal.SIGKILL)
        self.assertTrue(select.select([view.fixture_pidfd], [], [], 5)[0])
        prefix = journal.read_bytes()
        cut = read_boundary(journal)
        self.guard_recovery_lock(journal)
        pins = ":".join(witness[name][field] for name in ("directory", "lock", "journal")
                        for field in ("dev", "ino"))
        pins += ":{seq}:{end}:{sha256}".format(**cut)
        pins += ":peer:{end}:{sha256}:{context_sha256}".format(**startup)
        pins += ":" + witness["auth_revision"]
        operation = uuid.uuid4().hex
        launch = dict(root=journal.parents[3], auth_dir=self.auth,
                      context_recovery=(journal.parent.name, pins, operation, witness["instance"]))
        source = self.root / "death-before-witness.c"
        source.write_text(r'''
#include <dlfcn.h>
#include <signal.h>
#include <string.h>

int linkat(int olddir, const char *old, int newdir, const char *name, int flags)
{
    const char prefix[] = "managed-cold-recovery-v1.";
    if (!strncmp(name, prefix, sizeof(prefix) - 1))
        raise(SIGKILL);
    int (*actual)(int, const char *, int, const char *, int) = dlsym(RTLD_NEXT, "linkat");
    return actual(olddir, old, newdir, name, flags);
}
''')
        library = self.root / "death-before-witness.so"
        subprocess.run([*shlex.split(os.environ.get("CC", "cc")), "-shared", "-fPIC",
                        str(source), "-ldl", "-o", str(library)], check=True, timeout=15)
        calls = len(self.server.calls)
        self.launch("peer", refused=True, **launch,
                    environment={**self.environment, "LD_PRELOAD": str(library)})
        self.assertFalse(list(journal.parent.glob("managed-cold-recovery-v1.*.json")))
        self.assertEqual(self.cold_owner_witness(peer), witness)
        after = journal.read_bytes()
        index = journal.with_name("history.idx")
        index_after = index.read_bytes()
        self.assertTrue(after.startswith(prefix))
        suffix = [item for item in read_events(journal) if item["seq"] > cut["seq"]]
        self.assertEqual([(item["seq"], item["type"], item["data"]["operation"]) for item in suffix],
                         [(cut["seq"] + 1, "context_recovery_boundary", operation)])
        self.launch("peer", refused=True, **launch, environment=self.environment)
        self.assertEqual(journal.read_bytes(), after)
        self.assertEqual(index.read_bytes(), index_after)
        self.assertEqual(len(self.server.calls), calls)

    @staticmethod
    def guard_recovery_lock(journal):
        os.link(journal.with_name("lock"), journal.with_name("lock.recovery"))
        directory = os.open(journal.parent, os.O_RDONLY | os.O_DIRECTORY)
        try:
            os.fsync(directory)
        finally:
            os.close(directory)

    @staticmethod
    def config_hash(root):
        return hashlib.sha256((root / "frozen.ini").read_bytes()).hexdigest()

    def recovery_release(self, view, journal, fields, status):
        request = uuid.uuid4().hex
        view.send(type="release_context_recovery", id=request, generation=view.generation,
                  session=journal.parent.name, instance=view.capabilities["instance"], **fields)
        receipt = view.result(request)
        self.assertEqual(receipt["status"], status, receipt)
        return receipt

    def test_gateway_only_cold_witness_has_no_enrollment(self):
        peer = self.launch("gateway-peer", peer=True)
        witness = self.cold_owner_witness(peer, enrolled=False)
        self.assertEqual(witness["startup"], read_boundary(peer[1]))
        self.assertFalse(peer[-1].requests)

    def test_cold_owner_enrollment_survives_an_unprepared_stop(self):
        self.check_cold_owner_enrollment(update=False)

    def test_update_owner_enrollment_and_room_stay_held_until_release(self):
        self.check_cold_owner_enrollment(update=True)

    def test_update_snapshot_ready_for_peers_and_resumed_owners(self):
        self.check_cold_owner_enrollment(update=True, snapshot=True)

    def test_update_drain_keeps_room_and_finishes_admitted_turn(self):
        lead, peer, _, _ = self.start_fixed_primary(None)
        view, journal, *_ = peer
        route = self.joined_room(lead)
        operation = uuid.uuid4().hex
        report, waiting = "Synthetic completed report", "@peer Answer after the drain abort"
        entered, release = threading.Event(), threading.Event()
        self.addCleanup(release.set)
        provider_calls = sum(path == GATEWAY_PATH for path, _ in self.server.calls)

        def finish(count):
            step = count - provider_calls
            if step == 1:
                entered.set()
                release.wait(8)
                return tool_response(count, name="irc_send", arguments={"text": report})
            return response(text="Synthetic finished turn")

        self.server.runtime_response = finish
        request = view.submit("Finish the admitted synthetic report")
        committed = view.result(request)
        self.assertEqual(committed["status"], "committed")
        self.assertTrue(entered.wait(5))
        with closing(View(journal.parent)) as competitor:
            competitor.send(type="reserve")
            competitor.until("error")
        view.close()

        with closing(View(journal.parent)) as drain:
            self.assertIn("update_drain_v1", drain.capabilities["features"])
            drain.reserve()
            scope = dict(generation=drain.generation, operation_id=operation,
                         session=drain.capabilities["session"],
                         instance=drain.capabilities["instance"])
            for wrong in (dict(scope, generation=drain.generation + 1),
                          dict(scope, session=lead[0].capabilities["session"]),
                          dict(scope, instance=uuid.uuid4().hex)):
                drain.send(type="drain_update", **wrong)
                drain.until("error")
            drain.send(type="drain_update", **scope)
            ack = dict(type="update_draining", **scope)
            self.assertEqual(drain.until("update_draining"), ack)
            with closing(connect(journal.parent, "terminal.sock")) as classic:
                # SA/5 STATUS remains detached under an unbound reservation.
                classic.sendall(b"SA\x05\x13\x00\x00\x00\x00")
                self.assertEqual(exact(classic, 9), b"SA\x05\x13\x01\x00\x00\x00\x00")
            drain.send(type="commit", generation=drain.generation)
            drain.until("error")
            drain.send(type="drain_update", **dict(scope, operation_id=uuid.uuid4().hex))
            drain.until("error")
            self.assert_snapshot_ready(peer, "busy")
            with closing(View(journal.parent)) as observer:
                observer.send(type="reserve")
                observer.until("error")
                observer.send(type="send", id=uuid.uuid4().hex, text="Refuse fresh input")
                observer.until("error")
                self.assertEqual(observer.receipt(request), committed)

            release.set()
            with closing(View(journal.parent)) as observer:
                observer.until("state", lambda row: not row["state"]["active"] and
                    row["state"].get("last_completed_response", {}).get("seq", 0) >
                    committed["seq"])
            self.room_message(lead, report)
            self.assert_snapshot_ready(peer)
            drain.send(type="drain_update", **scope)
            self.assertEqual(drain.until("update_draining"), ack)
            self.send_room(lead, waiting, route)
            self.room_message(peer, waiting)
            self.assert_snapshot_ready(peer, "busy")
            self.assertFalse(select.select([drain.peer], [], [], .1)[0])
            self.assertEqual(sum(path == GATEWAY_PATH for path, _ in self.server.calls),
                             provider_calls + 2)

        finished = ProtectedHistoryTests.wait_event(
            self, journal, "turn_completed", after=committed["seq"])
        later = ProtectedHistoryTests.wait_event(
            self, journal, "turn_completed", after=finished["seq"])
        events = [row for row in read_events(journal) if row["seq"] <= later["seq"]]
        self.assertEqual(sum(row["type"] == "input_received" for row in events), 1)
        self.assertEqual(sum(row["type"] == "irc_admitted" and bool(row["data"].get("input"))
                             for row in events), 1)
        results = [row for row in events if row["type"] == "tool_finished"]
        self.assertEqual([row["data"]["result"]["status"] for row in results], ["succeeded"])
        self.assertEqual(sum(path == GATEWAY_PATH for path, _ in self.server.calls),
                         provider_calls + 3)

        # A client can lose its acknowledgement. EOF must still release
        # the matching reservation without touching newer control.
        with closing(View(journal.parent)) as lost:
            lost.until("state")
            lost.reserve()
            lost.send(type="drain_update", **dict(scope, generation=lost.generation))
            self.assertTrue(select.select([lost.peer], [], [], 5)[0])
        with closing(View(journal.parent)) as fresh:
            fresh.reserve()
            fresh.send(type="drain_update", **scope)
            fresh.until("error")
            fresh.send(type="commit", generation=fresh.generation)
            fresh.until("bound")

    def pause_update_fixture_goal(self, lead):
        view, journal, *_ = lead
        entered, release = threading.Event(), threading.Event()
        self.addCleanup(release.set)

        def finish(_):
            entered.set()
            release.wait(8)
            return response(text="Synthetic finished goal turn")

        self.server.runtime_response = finish
        state = view.states[-1]
        create = uuid.uuid4().hex
        view.send(type="goal_mutate", action="create", id=create, objective="Synthetic paused goal",
                  generation=view.generation, policy_generation=0, **view.goal_scope(state))
        self.assertEqual(view.result(create)["status"], "committed")
        self.assertTrue(entered.wait(5))
        try:
            response_started = ProtectedHistoryTests.wait_event(
                self, journal, "response_started", after=state["seq"])
            state = view.until("state", lambda row: row["state"]["active"] and
                               row["state"]["goal_set_revision"] ==
                               response_started["seq"])["state"]
            pause = uuid.uuid4().hex
            view.send(type="pause_active_goals", id=pause, turn_id=state["active_turn_id"],
                      generation=view.generation, **view.goal_scope(state))
            paused = view.result(pause)
            self.assertEqual(paused["status"], "committed", paused)
        finally:
            release.set()
        state = view.until("state", lambda row: not row["state"]["active"] and
                           row["state"]["seq"] >= paused["watermark"]["seq"])["state"]
        goal, = view.goal_page(view.goal_scope(state))["goals"]
        self.assertEqual(goal["status"], "paused")
        return goal, state

    def test_update_drain_abort_preserves_paused_goal_and_queue(self):
        lead, _, _, _ = self.start_fixed_primary(None)
        view, journal, *_ = lead
        goal, state = self.pause_update_fixture_goal(lead)
        queued = uuid.uuid4().hex
        view.send(type="queue", generation=view.generation, id=queued, text="Keep this queued")
        self.assertEqual(view.result(queued)["status"], "committed")
        view.close()
        before = journal.read_bytes()
        calls = len(self.server.calls)
        with closing(View(journal.parent)) as drain:
            drain.reserve()
            drain.send(type="drain_update", generation=drain.generation,
                       session=drain.capabilities["session"], instance=drain.capabilities["instance"],
                       operation_id=uuid.uuid4().hex)
            drain.until("update_draining")
            self.assert_snapshot_ready(lead, "busy", goal_set_revision=state["goal_set_revision"])
        with closing(View(journal.parent)) as observer:
            observer.reserve()
            self.assertEqual(observer.goal_page(observer.goal_scope(state))["goals"], [goal])
            self.assertEqual(journal.read_bytes(), before)
            self.assertEqual(len(self.server.calls), calls)

    def reserve_update_interrupt(self, journal, operation=None):
        drain = View(journal.parent)
        self.addCleanup(drain.close)
        self.assertIn("update_interrupt_v1", drain.capabilities["features"])
        drain.reserve()
        scope = dict(generation=drain.generation, operation_id=operation or uuid.uuid4().hex,
                     session=drain.capabilities["session"], instance=drain.capabilities["instance"])
        drain.send(type="drain_update", **scope)
        self.assertEqual(drain.until("update_draining"), dict(type="update_draining", **scope))
        return drain, scope

    def test_update_interrupt_pauses_only_the_current_active_goal_set(self):
        lead, _, initial, _ = self.start_fixed_primary(None)
        view, journal, *_ = lead
        sibling, state = self.pause_update_fixture_goal(lead)
        entered, release = threading.Event(), threading.Event()
        self.addCleanup(release.set)

        def finish(_):
            entered.set()
            release.wait(8)
            return response(text="Synthetic goal response")

        self.server.runtime_response = finish
        request = uuid.uuid4().hex
        view.send(type="goal_mutate", action="create", id=request, objective="Synthetic active goal",
                  generation=view.generation, policy_generation=0, **view.goal_scope(state))
        self.assertEqual(view.result(request)["status"], "committed")
        self.assertTrue(entered.wait(5))
        opened = ProtectedHistoryTests.wait_event(self, journal, "response_started", after=state["seq"])
        active = view.until("state", lambda row: row["state"]["goal_set_revision"] == opened["seq"])["state"]
        target = dict(turn_id=active["active_turn_id"], goal_set_revision=active["goal_set_revision"])
        view.close()
        before = journal.read_bytes()
        for crossed in (dict(target, turn_id=uuid.uuid4().hex),
                        dict(target, goal_set_revision=state["goal_set_revision"])):
            drain, scope = self.reserve_update_interrupt(journal)
            with closing(drain):
                drain.send(type="interrupt_update", **scope, **crossed)
                self.assertEqual(drain.until("error")["message"], "update interruption target changed")
            self.assertEqual(journal.read_bytes(), before)

        drain, scope = self.reserve_update_interrupt(journal)
        with closing(drain), closing(View(journal.parent)) as observer:
            observer.send(type="interrupt_update", **scope, **target)
            observer.until("error")
            drain.send(type="interrupt_update", **dict(scope, operation_id=uuid.uuid4().hex), **target)
            drain.until("error")
            drain.send(type="interrupt_update", **scope, **target)
            self.assertEqual(drain.receive(),
                             dict(type="update_interrupt_accepted", **scope, **target))
            drain.send(type="interrupt_update", **scope, **target)
            self.assertEqual(drain.until("error")["message"], "update interruption already issued")
            close = ProtectedHistoryTests.wait_event(self, journal, "turn_interrupted", after=opened["seq"])
            settled = observer.until("state", lambda row: not row["state"]["active"] and
                                     row["state"]["seq"] > close["seq"])["state"]
            revision = settled["goal_set_revision"]
            self.assert_snapshot_ready(lead, goal_set_revision=revision)
            self.assert_snapshot_ready(lead, goal_set_revision=revision)
            gateway = journal.parents[3] / "key"
            gateway.write_text("changed-fixture-gateway-key\n")
            try:
                self.assert_snapshot_ready(lead, "unavailable", goal_set_revision=revision)
            finally:
                gateway.write_text(GATEWAY_KEY + "\n")
            goals = {goal["id"]: goal for goal in observer.goal_page(observer.goal_scope(settled))["goals"]}
            self.assertEqual(goals.pop(sibling["id"]), sibling)
            goal, = goals.values()
            self.assertEqual(goal["status"], "paused")
            new = [row for row in read_events(journal) if row["seq"] > opened["seq"]]
            pauses = [row["data"] for row in new if row["type"] == "goal_paused"]
            self.assertEqual(pauses, [dict(goal_id=goal["id"], reason="turn_stopped")])
            self.assertEqual(sum(row["type"] == "turn_cancel_requested" for row in new), 1)
            self.assert_update_interrupt_proof(lead, active, close,
                {"initial": {"seq": initial, "id": lead[5]}})

        release.set()
        with closing(View(journal.parent)) as fresh:
            fresh.reserve()
            self.assert_snapshot_ready(lead, "busy", goal_set_revision=revision)

    def test_update_interrupt_closes_foreground_command(self):
        self.check_update_interrupt_command(yielded=False)

    def test_update_interrupt_holds_queued_default_room_send(self):
        self.check_update_interrupt_after_queued_room_send(numbered=False)

    def test_update_interrupt_holds_queued_numbered_room_send(self):
        self.check_update_interrupt_after_queued_room_send(numbered=True)

    def check_update_interrupt_after_queued_room_send(self, *, numbered):
        blocked, followup, finish = threading.Event(), threading.Event(), threading.Event()
        outgoing = bytearray()
        member_stream = []

        def attach(lead, member, host_transfer, client_transfer):
            host, server = self.pair()
            client, peer = self.pair()
            operator = self.pair()
            client.setsockopt(socket.SOL_SOCKET, socket.SO_SNDBUF, 4096)
            member_stream.append(client)
            stop = threading.Event()

            def bridge():
                while not stop.is_set():
                    inputs = [server] if blocked.is_set() else [server, peer]
                    readable, _, _ = select.select(inputs, [], [], .01)
                    for source in readable:
                        if source is peer and blocked.is_set():
                            continue
                        chunk = source.recv(65536)
                        if not chunk:
                            return
                        if source is peer:
                            outgoing.extend(chunk)
                            server.sendall(chunk)
                        else:
                            peer.sendall(chunk)

            relay = threading.Thread(target=bridge)
            relay.start()

            def close_relay():
                stop.set()
                relay.join(2)
                self.assertFalse(relay.is_alive())

            self.addCleanup(close_relay)
            for owner, side, transfer, sockets in (
                    (lead, HOST, host_transfer, (host, operator[0])),
                    (member, CLIENT, client_transfer, (client, operator[1]))):
                offer_pair(self, owner, side, transfer, sockets)
                command(self, owner, ACTIVATE, side, transfer, ACTIVATED)
            self.joined_room(member)

        with patch.object(self, "attach", attach):
            lead, member, _, _ = self.start_fixed_primary(None)
        view, journal, *_ = member
        self.addCleanup(blocked.clear)
        self.addCleanup(finish.set)
        # Exceed the socket's write buffer with individually valid Room lines.
        bodies = [f"Queued synthetic Room line {i:02} " + "x" * 360 for i in range(32)]
        arguments = {"text": "\n".join(bodies)}
        if numbered:
            arguments.update(destination="1", notice=True)
        calls = sum(path == GATEWAY_PATH for path, _ in self.server.calls)

        def respond(count):
            if count == calls + 1:
                return tool_response(count, name="irc_send", arguments=arguments)
            followup.set()
            finish.wait(8)
            return response(text="Synthetic natural Room completion")

        self.server.runtime_response = respond
        blocked.set()
        receipt = view.result(view.submit("Run the synthetic Room queue once"))
        self.assertEqual(receipt["status"], "committed")
        self.assertTrue(followup.wait(5))
        result = ProtectedHistoryTests.wait_event(self, journal, "tool_finished", after=receipt["seq"])
        self.assertEqual(result["data"]["result"]["status"], "succeeded", result)
        deadline = time.monotonic() + 3
        while select.select([], member_stream, [], 0)[1] and time.monotonic() < deadline:
            time.sleep(.01)
        self.assertFalse(select.select([], member_stream, [], 0)[1], "Room writer never backed up")
        self.assertNotIn(bodies[0].encode(), outgoing)
        active = view.until("state", lambda row: row["state"]["active"] and
                            row["state"]["seq"] >= result["seq"])["state"]
        view.close()
        drain, scope = self.reserve_update_interrupt(journal)
        target = dict(turn_id=active["active_turn_id"],
                      goal_set_revision=active["goal_set_revision"])
        refusal = dict(type="error", message="update interruption is not eligible")
        with closing(drain):
            drain.send(type="interrupt_update", **scope, **target)
            self.assertEqual(drain.receive(), refusal)
            self.assert_snapshot_ready(member, "busy")

        later, later_scope = self.reserve_update_interrupt(journal)
        with closing(later):
            blocked.clear()
            self.room_message(lead, bodies[-1])
            # A socket flush and ordinary Room echo still supply no receipt.
            later.send(type="interrupt_update", **later_scope, **target)
            self.assertEqual(later.receive(), refusal)
            finish.set()
            with closing(View(journal.parent)) as observer:
                self.idle_after_terminal(observer, journal, receipt)
            self.assert_snapshot_ready(member)
            records = [row for row in read_events(journal) if row["seq"] > receipt["seq"]]
            self.assertFalse(any(row["type"] in ("goal_paused", "turn_cancel_requested")
                                 for row in records))
            kind = b"NOTICE" if numbered else b"PRIVMSG"
            prefix = kind + b" #team :"
            frames = [line[len(prefix):].decode() for line in outgoing.split(b"\r\n")
                      if line.startswith(prefix)]
            self.assertEqual(frames, bodies)
            self.assertEqual(sum(path == GATEWAY_PATH for path, _ in self.server.calls), calls + 2)

        if not numbered:
            # The same owner can interrupt a later turn that never used the raw route.
            finish.clear()
            followup.clear()
            with closing(View(journal.parent)) as next_view:
                next_view.bind()
                next_receipt = next_view.result(next_view.submit("Run the next synthetic turn"))
                self.assertEqual(next_receipt["status"], "committed")
                self.assertTrue(followup.wait(5))
                next_turn = next_view.until("state", lambda row: row["state"]["active"])["state"]
                self.assertNotEqual(next_turn["active_turn_id"], target["turn_id"])
            next_drain, next_scope = self.reserve_update_interrupt(journal)
            with closing(next_drain):
                request = dict(next_scope, turn_id=next_turn["active_turn_id"],
                               goal_set_revision=next_turn["goal_set_revision"])
                next_drain.send(type="interrupt_update", **request)
                self.assertEqual(next_drain.receive(), dict(type="update_interrupt_accepted", **request))
                finish.set()
                with closing(View(journal.parent)) as observer:
                    self.idle_after_terminal(observer, journal, next_receipt, "turn_interrupted")
                self.assert_snapshot_ready(member)
                frames = [line[len(prefix):].decode() for line in outgoing.split(b"\r\n")
                          if line.startswith(prefix)]
                self.assertEqual(frames, bodies)

    def test_update_interrupt_holds_room_send_until_exact_ack(self):
        self.check_update_room_send_receipts("acknowledged")

    def test_update_stays_held_on_uncertain_room_send(self):
        self.check_update_room_send_receipts("uncertain")

    def test_update_stays_held_on_stock_member_room_write(self):
        self.check_update_room_send_receipts("written")

    def test_update_accepts_hosted_room_send_receipt(self):
        self.check_update_room_send_receipts("hosted")

    def test_protected_provider_failure_holds_pending_room_ack(self):
        self.check_update_room_send_receipts("acknowledged", provider_failure=True)

    def check_update_room_send_receipts(self, outcome, *, provider_failure=False):
        hosted = outcome == "hosted"
        labeled = outcome in ("acknowledged", "uncertain")
        bodies = ("First synthetic Room delivery", "Second synthetic Room delivery")
        written, wrong_ack_processed = threading.Event(), threading.Event()
        frames = []
        transport = []

        def attach_with_receipt(lead, member, host_transfer, client_transfer):
            host, server = self.pair()
            client, peer = self.pair()
            operator = self.pair()
            stop = threading.Event()
            transport.append(peer)

            def bridge():
                # The native fixture host supplies Room custody and true
                # delivery. Only the fixture negotiates and withholds the
                # otherwise standard labeled-response ACK on the agent link.
                buffers = {server: bytearray(), peer: bytearray()}
                while not stop.is_set():
                    readable, _, _ = select.select([server, peer], [], [], .05)
                    for source in readable:
                        chunk = source.recv(65536)
                        if not chunk:
                            return
                        pending = buffers[source]
                        pending.extend(chunk)
                        while (end := pending.find(b"\r\n")) >= 0:
                            line = bytes(pending[:end])
                            del pending[:end + 2]
                            if source is server:
                                if labeled and (b" CAP * LS :" in line or b" CAP * ACK :" in line):
                                    line += b" labeled-response"
                                peer.sendall(line + b"\r\n")
                            else:
                                if labeled and line.startswith(b"CAP REQ :"):
                                    line = line.replace(b" labeled-response", b"")
                                if line == b"PONG :update-receipt-fixture":
                                    wrong_ack_processed.set()
                                    continue
                                if any(body.encode() in line for body in bodies):
                                    frames.append(line)
                                    if len(frames) == len(bodies):
                                        written.set()
                                server.sendall(line + b"\r\n")

            relay = threading.Thread(target=bridge)
            relay.start()

            def close_relay():
                stop.set()
                relay.join(2)
                self.assertFalse(relay.is_alive())

            self.addCleanup(close_relay)
            for owner, side, transfer, sockets in (
                    (lead, HOST, host_transfer, (host, operator[0])),
                    (member, CLIENT, client_transfer, (client, operator[1]))):
                offer_pair(self, owner, side, transfer, sockets)
                command(self, owner, ACTIVATE, side, transfer, ACTIVATED)
            self.joined_room(member)

        with patch.object(self, "attach", attach_with_receipt):
            lead, member, _, _ = self.start_fixed_primary(None)
        sender, recipient = (lead, member) if hosted else (member, lead)
        view, journal, *_ = sender
        with closing(View(journal.parent)) as observer:
            joined = observer.until("state", lambda row: any(
                channel["joined"] and channel["route"]["identity"] == "agent"
                for channel in row["state"]["channels"]))["state"]
        route = next(row["route"] for row in joined["channels"]
                     if row["joined"] and row["route"]["identity"] == "agent")
        allowed, provider_open = threading.Event(), threading.Event()
        self.addCleanup(allowed.set)
        calls = sum(path == GATEWAY_PATH for path, _ in self.server.calls)

        def respond(count):
            if count == calls + 1:
                provider_open.set()
                self.assertTrue(allowed.wait(8))
                return tool_response(count, name="irc_send",
                    arguments={"destination": "channel:" + route["conversation"], "text": "\n".join(bodies)})
            if provider_failure:
                return event("response.failed", response={"error": {"code": "no_accounts"}})
            return response(text="Synthetic Room follow-up")

        self.server.runtime_response = respond
        if provider_failure:
            before = read_boundary(journal)
            anchor = {"startup": view.states[-1]["startup"]}
            self.send_room(lead, "@peer Run one synthetic Room delivery", self.joined_room(lead))
            self.assertTrue(provider_open.wait(5))
            allowed.set()
            self.assertTrue(written.wait(5))
            _, rows = self.gateway_closed(sender, before["seq"] + 1)
            close, = (row for row in rows if row["type"] == "turn_failed")
            self.assertEqual(close["data"]["class"], "provider")
            self.assertEqual([row["data"]["result"]["status"] for row in rows
                              if row["type"] == "tool_finished"], ["succeeded"])
            self.assertEqual(len(frames), len(bodies))
            self.assertFalse(any(row["type"] == "irc_event_v2" and
                                 row["data"]["routing"]["state"] == "acknowledged" for row in rows))
            self.assertEqual(list(self.turn_receipts(journal)), [])
            self.assertEqual(self.protected(sender, read_boundary(journal), anchor)["type"],
                             "coverage_hold")
            self.assertEqual(sum(path == GATEWAY_PATH for path, _ in self.server.calls), calls + 2)
            self.release_team(lead, member)
            return

        receipt = view.result(view.submit("Run one synthetic Room delivery"))
        self.assertEqual(receipt["status"], "committed")
        self.assertTrue(provider_open.wait(5))
        active = view.until("state", lambda row: row["state"]["active"])["state"]
        view.close()
        drain, scope = self.reserve_update_interrupt(journal)
        with closing(drain):
            allowed.set()
            labels = []
            if not hosted:
                self.assertTrue(written.wait(5))
            if labeled:
                for frame in frames:
                    label = re.fullmatch(rb"@label=([a-f0-9]{32}) PRIVMSG #team :.+", frame)
                    self.assertIsNotNone(label, frames)
                    labels.append(label[1])
                drain.send(type="interrupt_update", **scope, turn_id=active["active_turn_id"],
                           goal_set_revision=active["goal_set_revision"])
                self.assertEqual(drain.receive()["type"], "error")

            with closing(View(journal.parent)) as observer:
                self.idle_after_terminal(observer, journal, receipt)
                self.assert_snapshot_ready(sender, "ok" if hosted else "busy")
                for body in bodies:
                    self.room_message(recipient, body)
                if labeled:
                    self.check_labeled_room_receipts(
                        sender, observer, transport[0], labels, bodies, outcome, wrong_ack_processed)
                records = [row for row in read_events(journal) if row["seq"] > receipt["seq"]]
                self.assertEqual([row["data"]["result"]["status"] for row in records
                                  if row["type"] == "tool_finished"], ["succeeded"])
                self.assertFalse(any(row["type"] in ("goal_paused", "turn_cancel_requested")
                                     for row in records))
                pending = [row["data"]["text"] for row in records if row["type"] == "irc_event_v2" and
                           row["data"]["routing"]["state"] == "pending"]
                self.assertEqual(pending, list(bodies))
                if hosted:
                    acknowledged = [row["data"]["text"] for row in records if row["type"] == "irc_event_v2" and
                                    row["data"]["routing"]["state"] == "acknowledged"]
                    self.assertEqual(acknowledged, list(bodies))
                else:
                    unconfirmed = [row["data"]["text"] for row in records if row["type"] == "irc_event_v2" and
                                   row["data"]["routing"]["state"] == "written"]
                    self.assertEqual(unconfirmed, list(bodies))
                    self.assertEqual(len(frames), len(bodies))
        later, _ = self.reserve_update_interrupt(journal)
        with closing(later):
            self.assert_snapshot_ready(sender, "ok" if outcome in ("hosted", "acknowledged") else "busy")
            self.assertEqual(sum(path == GATEWAY_PATH for path, _ in self.server.calls), calls + 2)

    def check_labeled_room_receipts(
            self, sender, observer, stream, labels, bodies, outcome, wrong_ack_processed):
        def wait_receipt(label, status):
            observer.until("state", lambda state: any(
                node["type"] == "irc_event_v2" and node["seq"] <= state["state"]["seq"] and
                node["data"]["routing"]["state"] == status and
                node["data"]["routing"]["send_id"] == label.decode()
                for node in read_events(sender[1])))

        stream.sendall(b"@label=" + uuid.uuid4().hex.encode() + b" :fixture ACK\r\n"
                       b"PING :update-receipt-fixture\r\n")
        self.assertTrue(wrong_ack_processed.wait(5))
        send_ids = {label.decode() for label in labels}
        self.assertFalse(any(row["type"] == "irc_event_v2" and
                             row["data"]["routing"]["send_id"] in send_ids and
                             row["data"]["routing"]["state"] == "acknowledged"
                             for row in read_events(sender[1])))
        self.assert_snapshot_ready(sender, "busy")
        stream.sendall(b"@label=" + labels[0] + b" :fixture ACK\r\n")
        wait_receipt(labels[0], "acknowledged")
        self.assert_snapshot_ready(sender, "busy")
        if outcome == "uncertain":
            # Two echoes in one labeled response do not identify
            # a unique final server body.
            echo = b"@batch=receipt :peer!u@fixture PRIVMSG #team :" + bodies[1].encode() + b"\r\n"
            stream.sendall(b"@label=" + labels[1] + b" :fixture BATCH +receipt labeled-response\r\n"
                           + echo + echo + b":fixture BATCH -receipt\r\n")
        else:
            stream.sendall(b"@label=" + labels[1] + b" :fixture ACK\r\n")
        wait_receipt(labels[1], outcome)
        self.assert_snapshot_ready(sender, "busy" if outcome == "uncertain" else "ok")

    def test_update_interrupt_pauses_idle_goals_after_natural_close(self):
        self.check_update_goal_pause("old")

    def test_update_goal_pause_proves_scoped_natural_close(self):
        self.check_update_goal_pause("proof")

    def test_update_goal_pause_with_disabled_policy_has_no_proof(self):
        self.check_update_goal_pause("null")

    def test_update_goal_pause_after_unconfirmed_room_send_has_no_proof(self):
        self.check_update_goal_pause("raw")

    def test_update_goal_pause_does_not_repeat_after_lost_reply(self):
        self.check_update_goal_pause("lost")

    def check_update_goal_pause(self, form):
        lead, peer, _, initial_state = self.start_fixed_primary(None)
        view, journal, *_ = lead
        if form != "old":
            self.assertIn("update_goal_pause_v1", view.capabilities["features"])
            self.assertNotIn("update_goal_pause_v1", peer[0].capabilities["features"])
        sibling = self.pause_update_fixture_goal(lead)[0] if form == "proof" else None
        policy = int(form != "null")
        if policy:
            self.enable_goal_policy(view)
        entered, release = threading.Event(), threading.Event()
        self.addCleanup(release.set)
        report = "Synthetic queue-only goal report"
        calls = sum(path == GATEWAY_PATH for path, _ in self.server.calls)

        def finish(count):
            if policy and count == calls + 1:
                return tool_response(count, name="create_goal", arguments={"source": "current_request"})
            if form == "raw" and count == calls + 2:
                return tool_response(count, name="irc_send", arguments={"text": report})
            entered.set()
            release.wait(8)
            return response(text="Synthetic naturally finished turn")

        self.server.runtime_response = finish
        if policy:
            request = view.submit("Set the fixture goal")
        else:
            request = uuid.uuid4().hex
            view.send(type="goal_mutate", id=request, action="create", objective="Synthetic fixture goal",
                      generation=view.generation, policy_generation=0, **view.goal_scope(initial_state))
        receipt = view.result(request)
        self.assertEqual(receipt["status"], "committed")
        self.assertTrue(entered.wait(5))
        active = view.until("state", lambda row: row["state"]["active"])["state"]
        view.close()
        drain, scope = self.reserve_update_interrupt(journal)
        with closing(drain), closing(View(journal.parent)) as observer:
            if form == "proof":
                drain.send(type="interrupt_update", **scope, goal_pause_proof=True,
                           turn_id=active["active_turn_id"], goal_set_revision=active["goal_set_revision"])
                drain.until("error")
            release.set()
            close = ProtectedHistoryTests.wait_event(self, journal, "turn_completed", after=receipt["seq"])
            idle = observer.until("state", lambda row: not row["state"]["active"] and
                                  row["state"]["seq"] > close["seq"])["state"]
            self.assertEqual(idle["active_goal_count"], 1)
            if form == "raw":
                self.room_message(peer, report)
            if form == "proof":
                idle = self.checkpoint_before_goal_pause(peer, journal, observer, idle)
            goal, = [row for row in observer.goal_page(observer.goal_scope(idle))["goals"]
                     if row["status"] == "active"]
            target = dict(turn_id="", goal_set_revision=idle["goal_set_revision"])
            before = journal.read_bytes()
            if form == "proof":
                for extras in (dict(goal_pause_proof=False),
                               dict(goal_pause_proof=None),
                               dict(goal_pause_proof=True, extra=True)):
                    drain.send(type="interrupt_update", **scope, **target, **extras)
                    self.assertEqual(drain.receive()["type"], "error")
                for crossed in (dict(scope, operation_id=uuid.uuid4().hex),
                                dict(scope, session=peer[0].capabilities["session"]),
                                dict(scope, instance=uuid.uuid4().hex),
                                dict(scope, generation=scope["generation"] + 1)):
                    drain.send(type="interrupt_update", **crossed, **target, goal_pause_proof=True)
                    self.assertEqual(drain.receive()["type"], "error")
                self.assertEqual(journal.read_bytes(), before)
            opt_in = {} if form == "old" else {"goal_pause_proof": True}
            drain.send(type="interrupt_update", **scope, **target, **opt_in)
            if form == "lost":
                self.assertTrue(select.select([drain.peer], [], [], 5)[0])
                drain.close()
            else:
                reply = drain.receive()
            paused = observer.until("state", lambda row: row["state"]["active_goal_count"] == 0)["state"]
            self.assert_snapshot_ready(lead, goal_set_revision=paused["goal_set_revision"])
            records = [row for row in read_events(journal) if row["seq"] > idle["seq"]]
            pause, = [row for row in records if row["type"] == "goal_paused"]
            self.assertEqual(pause["data"], dict(goal_id=goal["id"], reason="turn_stopped"))
            self.assertNotIn("turn_cancel_requested", [row["type"] for row in records])
            self.assertEqual(paused["goal_set_revision"], pause["seq"])
            if sibling:
                goals = observer.goal_page(observer.goal_scope(paused))["goals"]
                self.assertIn(sibling, goals)
            self.assertEqual(sum(path == GATEWAY_PATH for path, _ in self.server.calls),
                             calls + 1 + policy + (form == "raw"))
            if form != "lost":
                expected = dict(type="update_interrupt_accepted", **scope, **target)
                if form == "proof":
                    watermark = read_boundary(journal)
                    self.assertLess(target["goal_set_revision"], self.latest_checkpoint_sequence(journal))
                    self.assertLessEqual(pause["seq"], watermark["seq"])
                    expected["goal_pause_proof"] = dict(goal_id=goal["id"], revision=goal["revision"],
                        policy_generation=policy, seq=pause["seq"], watermark=watermark)
                elif form in ("null", "raw"):
                    expected["goal_pause_proof"] = None
                self.assertEqual(reply, expected)
                drain.send(type="interrupt_update", **scope, **target, **opt_in)
                self.assertEqual(drain.until("error")["message"], "update interruption already issued")

        if form == "lost":
            before = journal.read_bytes()
            fresh, fresh_scope = self.reserve_update_interrupt(journal, operation=scope["operation_id"])
            with closing(fresh):
                fresh.send(type="interrupt_update", **fresh_scope, turn_id="",
                           goal_set_revision=paused["goal_set_revision"], goal_pause_proof=True)
                self.assertEqual(fresh.until("error")["message"], "update interruption target changed")
            self.assertEqual(journal.read_bytes(), before)

    @staticmethod
    def latest_checkpoint_sequence(journal):
        # Native checkpoint receipts are absent from semantic history.
        sequence = 0
        for _, _, batch in journal_frames(journal):
            first = int.from_bytes(batch[20:24], "little")
            if batch[first + 24:first + 28] == b"\x01\x80\x02\x00":
                sequence = int.from_bytes(batch[24:32], "little")
        return sequence

    def checkpoint_before_goal_pause(self, peer, journal, observer, idle):
        # Trigger regular checkpoint upkeep with passive Room events. The
        # goal pause is a closure event and does not trigger upkeep itself.
        prior = self.latest_checkpoint_sequence(journal)
        self.assertGreater(prior, 0)
        route = self.joined_room(peer)
        for seq in range(idle["seq"] + 1, prior + 129):
            self.send_room(peer, f"Synthetic checkpoint filler {seq}", route)
            idle = observer.until("state", lambda row: row["state"]["seq"] >= seq)["state"]
        checkpoint = self.latest_checkpoint_sequence(journal)
        self.assertGreater(checkpoint, prior)
        self.assertEqual(idle["seq"], checkpoint)
        return idle

    def test_update_interrupt_collects_yielded_command_after_lost_ack(self):
        self.check_update_interrupt_command(yielded=True)

    def test_user_stop_keeps_its_ordinary_snapshot_deferral(self):
        self.check_update_interrupt_command(yielded=False, user_stop=True)

    def check_update_interrupt_command(self, yielded, *, user_stop=False):
        _, peer, _, _ = self.start_fixed_primary(None)
        view, journal, *_ = peer
        workspace = journal.parents[3]
        counter = workspace / "update-command-counter"
        script = ("from pathlib import Path; import sys, time; "
                  "with_counter = Path(sys.argv[1]).open('a'); with_counter.write('effect\\n'); "
                  "with_counter.close(); time.sleep(15)")
        shell = f"exec {shlex.join([sys.executable, '-c', script, str(counter)])}"
        seen, release = threading.Event(), threading.Event()
        self.addCleanup(release.set)
        calls = sum(path == GATEWAY_PATH for path, _ in self.server.calls)

        def respond(count):
            if count == calls + 1:
                return tool_response(count, arguments={"command": shell, "yield_ms": 0 if yielded else 15000})
            seen.set()
            release.wait(8)
            return response(text="Synthetic response after yield")

        self.server.runtime_response = respond
        receipt = view.result(view.submit("Run the synthetic command once"))
        self.assertEqual(receipt["status"], "committed")
        started = ProtectedHistoryTests.wait_event(self, journal, "tool_started", after=receipt["seq"])
        deadline = time.monotonic() + 4
        while not counter.exists() and time.monotonic() < deadline:
            time.sleep(.01)
        self.assertEqual(counter.read_text(), "effect\n")
        if yielded:
            self.assertTrue(seen.wait(5))
            result = ProtectedHistoryTests.wait_event(self, journal, "tool_finished", after=started["seq"])
            self.assertEqual(result["data"]["result"]["status"], "running")
        active = view.until("state", lambda row: row["state"]["active"] and
                            row["state"]["seq"] >= started["seq"])["state"]
        if user_stop:
            request = uuid.uuid4().hex
            view.send(type="cancel_turn", generation=view.generation, id=request,
                      turn_id=active["active_turn_id"])
            result = view.result(request)
            self.assertEqual((result["status"], result["event"]), ("committed", "turn_cancel_requested"))
            drain = None
        else:
            view.close()
            drain, scope = self.reserve_update_interrupt(journal)
            target = dict(turn_id=active["active_turn_id"], goal_set_revision=active["goal_set_revision"])
            drain.send(type="interrupt_update", **scope, **target)
            if not yielded:
                self.assertEqual(drain.until("update_interrupt_accepted"),
                                 dict(type="update_interrupt_accepted", **scope, **target))
        with closing(View(journal.parent)) as observer:
            close = ProtectedHistoryTests.wait_event(self, journal, "turn_interrupted", after=started["seq"])
            observer.until("state", lambda row: not row["state"]["active"] and
                           row["state"]["seq"] > close["seq"])
            records = [row for row in read_events(journal) if started["seq"] < row["seq"] < close["seq"]]
            terminal = "process_closed" if yielded else "tool_finished"
            outcomes = [row["data"]["result"]["status"] for row in records if row["type"] == terminal]
            self.assertEqual(outcomes, ["cancelled"])
            self.assert_update_interrupt_proof(peer, active, close, {"startup": active["startup"]})
            self.assert_snapshot_ready(peer, "busy" if user_stop else "ok")
            if yielded:
                # The dedicated drain socket has no unsolicited frames.
                self.assertTrue(select.select([drain.peer], [], [], 5)[0])
            if drain:
                drain.close()
            else:
                view.close()

        release.set()
        with closing(View(journal.parent)) as fresh:
            fresh.reserve()
            self.assert_snapshot_ready(peer, "busy")
            self.assertEqual(counter.read_text(), "effect\n")
            self.assertEqual(sum(path == GATEWAY_PATH for path, _ in self.server.calls),
                             calls + 1 + yielded)

    def assert_update_interrupt_proof(self, owner, active, close, anchor):
        self.assertEqual(close["data"], dict(turn_id=active["active_turn_id"],
                                             origin="user", reason="cancelled"))
        page = self.protected(owner, read_boundary(owner[1]), anchor)
        self.assertEqual(page["type"], "protected_turns_page", page)
        proof, = (item for item in page["proofs"] if item.get("turn") == active["active_turn_id"])
        self.assertEqual((proof["v"], proof["turn"], proof["outcome"], proof["close"]["seq"]),
                         (4, active["active_turn_id"], "turn_interrupted", close["seq"]))

    def assert_snapshot_ready(self, owner, status="ok", *, joining=False, **overrides):
        _, journal, *_ = owner
        bound = read_boundary(journal)
        before = journal.read_bytes()
        calls = len(self.server.calls)
        with closing(View(journal.parent)) as observer:
            self.assertIn("snapshot_ready", observer.capabilities["features"])
            scope = dict(session=observer.capabilities["session"],
                         instance=observer.capabilities["instance"],
                         watermark=bound)
            scope.update(overrides)
            observer.send(type="snapshot_ready", **scope)
            expected = dict(type="snapshot_ready", status=status)
            if status == "ok":
                expected.update(scope)
            self.assertEqual(observer.until("snapshot_ready"), expected)
        if joining:
            self.assertTrue(journal.read_bytes().startswith(before))
            suffix = [item["type"] for item in read_events(journal) if item["seq"] > bound["seq"]]
            self.assertLessEqual(set(suffix), {"irc_event_v2", "session_checkpoint"})
        else:
            self.assertEqual(journal.read_bytes(), before)
        self.assertEqual(len(self.server.calls), calls)

    def test_update_goal_resume_rejects_later_room_event(self):
        self.check_cold_owner_enrollment(update=True, goal_resume="stale")

    def test_update_goal_resume_at_exact_verified_head(self):
        self.check_cold_owner_enrollment(update=True, goal_resume="exact")

    def test_ordinary_goal_resume_after_room_growth(self):
        self.check_cold_owner_enrollment(update=True, goal_resume="ordinary")

    def check_cold_owner_enrollment(self, update, snapshot=False, goal_resume=None):
        self.server.hosted_search = True
        lead, peer, initial, tail = self.start_fixed_primary(None)
        view, journal, *_ = lead
        peers = {"peer": peer}
        if goal_resume:
            paused_goal, _ = self.pause_update_fixture_goal(lead)
            self.enable_goal_policy(view)
            tail = view.until("state", lambda row:
                row["state"]["managed_goal_policy_v1"]["enabled"])["state"]
        if update:
            file_path = "/fixture/retained-update-file"
            caption = "Read the attached synthetic file"
            text = caption + "\n\nAttached files\n" + json.dumps(
                [{"name": "retained-update-file", "size": 1, "path": file_path}], indent=2)
            self.server.runtime_response = lambda _: response(text=f"Read {file_path}")
            file_input = view.direct_request(text, self.watermark(tail),
                private_input={"visible_bytes": len(caption.encode()), "literals": [file_path]})
            view.send(**file_input)
            receipt = view.result(file_input["id"])
            self.assertEqual(receipt["status"], "committed", receipt)
            self.completed(view, receipt["seq"])
            self.server.runtime_response = None
            second = self.owner("second", peer=True)
            if snapshot:
                self.assert_snapshot_ready(second, "busy")
            self.attach(lead, second, 2, 1)
            if snapshot:
                self.assert_snapshot_ready(second, "busy", joining=True)
            command(self, second, RUN, CLIENT, 0, RUNNING)
            peers["second"] = second
        owners = [lead, *peers.values()]
        if snapshot:
            for owner in owners:
                self.assert_snapshot_ready(owner)
            self.assert_snapshot_ready(peer, "conflict", session=view.capabilities["session"])
        witnesses = [self.cold_owner_witness(owner) for owner in owners]
        witness = witnesses[0]
        self.assertLess(witness["startup"]["seq"], initial)
        revision = witness["auth_revision"]
        self.assertTrue(all(item["auth_revision"] == revision for item in witnesses))
        calls = len(self.server.calls)

        def memberships(state):
            return {row["route"]["identity"]: row["route"]["membership"]
                    for row in state["channels"] if row["joined"] and
                    row["connected"][row["route"]["identity"]]}

        prior_rooms = []
        for _, path, *_ in owners:
            with closing(View(path.parent)) as observer:
                prior = memberships(observer.until("state")["state"])
                self.assertEqual(set(prior), {"agent", "operator"})
                prior_rooms.append(prior)

        for owner, *_ in owners:
            signal.pidfd_send_signal(owner.fixture_pidfd, signal.SIGKILL)
        for owner, *_ in owners:
            self.assertTrue(select.select([owner.fixture_pidfd], [], [], 5)[0])

        def prefix(path, proof):
            files = [proof[name][key] for name in ("directory", "lock", "journal")
                     for key in ("dev", "ino")]
            return ":".join(files) + ":{seq}:{end}:{sha256}".format(**read_boundary(path))

        lead_cut = prefix(journal, witness) + f":{initial}:{lead[5]}"
        operation_id = uuid.uuid4().hex if update else None
        originals = {path: (path.read_bytes(), read_boundary(path)) for _, path, *_ in owners}
        before_instances = {path: view.capabilities["instance"] for view, path, *_ in owners}
        launch = dict(root=journal.parents[3], auth_dir=self.auth, environment=self.environment,
                      goal_policy=True, fixed_primary=True, update_operation=operation_id)
        wrong_revision = ("4" if revision[0] != "4" else "5") + revision[1:]
        for cut in (lead_cut, f"{lead_cut}:{wrong_revision}"):
            self.launch("lead", resume=(journal.parent.name, cut), refused=True, **launch)
        self.assertEqual(self.cold_owner_witness(lead), witness)
        restored = self.launch("lead", resume=(journal.parent.name, f"{lead_cut}:{revision}"),
                               **launch)
        restored_peers = []
        for (role, (peer_view, path, *_)), proof in zip(peers.items(), witnesses[1:]):
            startup = peer_view.states[-1]["startup"]
            cut = (prefix(path, proof) +
                   ":peer:{end}:{sha256}:{context_sha256}".format(**startup) + f":{revision}")
            restored_peers.append(self.launch(role, root=path.parents[3], auth_dir=self.auth,
                environment=self.environment, update_operation=operation_id,
                resume=(path.parent.name, cut)))
        successors = [restored, *restored_peers]
        self.assertEqual(len(self.server.calls), calls)
        for original, successor in zip(witnesses, successors):
            next_witness = self.cold_owner_witness(successor)
            self.assertEqual(next_witness["session"], original["session"])
            self.assertNotEqual(next_witness["instance"], original["instance"])
            self.assertEqual(next_witness["auth_revision"], revision)
            if update:
                restored_view, restored_path, *_ = successor
                before, cut = originals[restored_path]
                state = restored_view.states[-1]
                self.assertEqual(state["update_resume_v1"],
                    {"status": "held", "operation_id": operation_id, "cut": cut})
                self.assertEqual(restored_path.read_bytes(), before)
                if snapshot:
                    self.assert_snapshot_ready(successor, "busy")

        for transfer, peer_restored in enumerate(restored_peers, start=1):
            self.attach(restored, peer_restored, transfer, 1)
        for successor, prior in zip(successors, prior_rooms):
            with closing(View(successor[1].parent)) as observer:
                observer.until("state", lambda row: (current := memberships(row["state"])) and
                               current.keys() == prior.keys() and
                               all(current[key] != prior[key] for key in current))
        for peer_restored in restored_peers:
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
        if update:
            self.assertEqual(len(self.server.calls), calls)
            for successor in [*restored_peers, restored]:
                successor_view, path, *_ = successor
                before, cut = originals[path]
                self.assertTrue(path.read_bytes().startswith(before))
                self.assertEqual(successor_view.result(
                    successor_view.submit("Unadmitted work in the held room"))["status"], "rejected")
                self.assertEqual(successor_view.states[-1]["update_resume_v1"],
                    {"status": "joining", "operation_id": operation_id, "cut": cut})
                if snapshot:
                    self.assert_snapshot_ready(successor, "busy")
                suffix = [item for item in read_events(path) if item["seq"] > cut["seq"]]
                self.assertTrue(suffix)
                self.assertLessEqual({item["type"] for item in suffix},
                                     {"irc_event_v2", "session_checkpoint"})
                successor_view.send(type="release_update", id=operation_id,
                    generation=successor_view.generation, session=path.parent.name,
                    instance=successor_view.capabilities["instance"], operation_id=operation_id,
                    cut=cut)
                accepted = successor_view.result(operation_id)
                self.assertEqual(accepted["status"], "committed", accepted)
                successor_view.until("state", lambda message:
                    message["state"].get("update_resume_v1") ==
                        {"status": "released", "operation_id": operation_id, "cut": cut})
                if snapshot:
                    self.assert_snapshot_ready(successor)
                    self.assert_snapshot_ready(successor, "conflict", watermark=cut)
                    self.assert_snapshot_ready(successor, "conflict",
                                               instance=before_instances[path])
        if goal_resume:
            self.check_released_goal_resume(restored, restored_peers[0], paused_goal, goal_resume)
            return
        received = new_view.result(new_view.submit("One new request after cold rejoin"))
        self.assertEqual(received["status"], "committed", received)
        self.completed(new_view, received["seq"])
        self.assertEqual(len(self.server.calls), calls + 1)
        events = read_events(journal)
        expected_inputs = [initial, received["seq"]]
        if update:
            file_seq = receipt["seq"]
            expected_inputs.insert(1, file_seq)
            sealed = originals[journal][1]
            protected = self.protected(restored, sealed,
                {"initial": {"seq": initial, "id": lead[5]}}, sealed=sealed)
            self.assertEqual(protected["type"], "protected_turns_page", protected)
            self.assertIn(caption, [row["text"] for row in protected["rows"]])
            self.assertIn("Read <redacted:secret>", [row["text"] for row in protected["rows"]])
            self.assertNotIn(file_path, json.dumps(protected["rows"]))
        self.assertEqual([row["seq"] for row in events if row["type"] == "input_received"],
                         expected_inputs)
        if snapshot:
            self.assert_snapshot_ready(restored)
            self.assert_snapshot_coverage_and_room(restored, restored_peers)

    def check_released_goal_resume(self, lead, peer, paused_goal, form):
        controller, journal, *_ = lead
        self.assertIn("update_goal_resume_v1", controller.capabilities["features"])
        self.assertNotIn("update_goal_resume_v1", peer[0].capabilities["features"])
        with closing(View(journal.parent)) as observe:
            verified = read_boundary(journal)
            state = observe.until("state", lambda row: row["state"]["seq"] >= verified["seq"])["state"]
            self.assertEqual(self.watermark(state), verified)
            self.assertEqual(state["update_resume_v1"]["status"], "released")
            self.assert_snapshot_ready(lead, goal_set_revision=state["goal_set_revision"],
                                       watermark=verified)
            goal_scope = controller.goal_scope(state)
            goal_id = paused_goal["id"]
            self.assertEqual(observe.goal_page(goal_scope)["goals"], [paused_goal])
            request = dict(type="goal_mutate", action="resume", goal_id=goal_id,
                generation=controller.generation,
                policy_generation=state["managed_goal_policy_v1"]["policy_generation"],
                **goal_scope)

            if form in ("stale", "ordinary"):
                self.append_passive_room_event(peer, observe, journal, state)
            else:
                for bad, detail in (
                        (dict(verified, seq=verified["seq"] + 1), "conflict"),
                        (dict(verified, end=verified["end"] + 1), "conflict"),
                        (dict(verified, sha256="0" * 64), "conflict"),
                        (dict(verified, extra=True), "invalid update goal watermark"),
                        (dict(verified, seq=0), "invalid update goal watermark"),
                        (None, "invalid update goal watermark")):
                    attempted = uuid.uuid4().hex
                    controller.send(**request, id=attempted, update_watermark=bad)
                    receipt = controller.until("error") if detail != "conflict" else controller.result(attempted)
                    if detail == "conflict":
                        self.assertEqual((receipt["status"], receipt["event"]), ("rejected", detail))
                    else:
                        self.assertEqual(receipt["message"], detail)
                    self.assertEqual(read_boundary(journal), verified)
                attempted = uuid.uuid4().hex
                controller.send(**dict(request, action="pause"), id=attempted,
                                update_watermark=verified)
                self.assertEqual(controller.until("error")["message"], "invalid update goal watermark")

            current = read_boundary(journal)
            finish = threading.Event()
            self.addCleanup(finish.set)
            calls = len(self.server.calls)

            def finish_goal(_):
                finish.wait(6)
                return response(text="Synthetic goal continuation")

            self.server.runtime_response = finish_goal
            attempted = uuid.uuid4().hex
            try:
                bound = {} if form == "ordinary" else {"update_watermark": verified}
                controller.send(**request, id=attempted, **bound)
                receipt = controller.result(attempted)
                self.assertEqual(receipt["expected"], {
                    key: value for key, value in (request | bound).items()
                    if key not in ("type", "generation")
                })
                resumed = [item for item in read_events(journal)
                           if item["seq"] > verified["seq"] and item["type"] == "goal_resumed"]
                if form == "stale":
                    self.assertEqual((receipt["status"], receipt["event"]), ("rejected", "conflict"))
                    self.assertEqual(resumed, [])
                    self.assertEqual(observe.goal_page(goal_scope)["goals"], [paused_goal])
                    self.assertEqual(len(self.server.calls), calls)
                else:
                    self.assertEqual((receipt["status"], receipt["event"]), ("committed", "goal_resumed"))
                    self.assertEqual(receipt["seq"], current["seq"] + 1)
                    self.assertEqual([item["seq"] for item in resumed], [receipt["seq"]])
                with closing(View(journal.parent)) as passive:
                    self.assertEqual(passive.receipt(attempted), receipt)
            finally:
                finish.set()

    def append_passive_room_event(self, peer, observer, journal, state):
        body = "Synthetic passive Room delivery between readiness and Resume"
        calls = sum(path == GATEWAY_PATH for path, _ in self.server.calls)

        def reply(count):
            if count == calls + 1:
                return tool_response(count, name="irc_send", arguments={"text": body})
            return response(text="Synthetic peer report completed")

        self.server.runtime_response = reply
        view = peer[0]
        sent = view.result(view.submit("Write the synthetic Room report"))
        self.assertEqual(sent["status"], "committed")
        self.completed(view, sent["seq"])
        advanced = observer.until("state", lambda row: row["state"]["seq"] > state["seq"])["state"]
        self.assertFalse(advanced["active"])
        self.assertEqual(advanced["goal_set_revision"], state["goal_set_revision"])
        self.assertEqual(advanced["managed_goal_policy_v1"], state["managed_goal_policy_v1"])
        suffix = [item for item in read_events(journal) if item["seq"] > state["seq"]]
        self.assertEqual([(item["type"], item["data"]["text"]) for item in suffix],
                         [("irc_event_v2", body)])

    def assert_snapshot_coverage_and_room(self, lead, peers):
        view, journal, *_ = lead
        failure = event("response.failed", response={"error": {
            "code": "no_accounts", "message": "fixture provider unavailable"}})
        entered, release = threading.Event(), threading.Event()

        def partial_failure(_):
            entered.set()
            release.wait(8)
            return response(partial=True) + failure

        self.server.runtime_response = partial_failure
        refused = view.result(view.submit("Synthetic partial provider failure"))
        try:
            self.assertEqual(refused["status"], "committed")
            self.assertTrue(entered.wait(5))
            self.assert_snapshot_ready(lead, "busy")
        finally:
            release.set()
        self.idle_after_terminal(view, journal, refused, "turn_failed")
        self.server.runtime_response = lambda _: response(text="Synthetic later completion")
        fresh = view.result(view.submit("Complete one independent turn"))
        self.assertEqual(fresh["status"], "committed")
        self.idle_after_terminal(view, journal, fresh)
        self.joined_room(lead)
        self.assert_snapshot_ready(lead, "unavailable")

        peer = peers[-1]
        old_route = self.joined_room(peer)
        command(self, peer, RELEASE, CLIENT, 1, RELEASED)
        command(self, lead, RELEASE, HOST, 2, RELEASED)
        self.assert_snapshot_ready(peer, "unavailable")
        self.attach(lead, peer, 3, 2)
        with closing(View(peer[1].parent)) as observer:
            observer.until("state", lambda message: any(
                row["joined"] and row["connected"]["operator"] and
                row["route"]["identity"] == "operator" and
                row["route"]["membership"] != old_route["membership"]
                for row in message["state"]["channels"]))
        self.assert_snapshot_ready(peer, "unavailable", joining=True)
        command(self, peer, RUN, CLIENT, 0, RUNNING)
        self.assert_snapshot_ready(peer)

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

    def gateway_closed(self, owner, after):
        view, journal, *_ = owner
        terminal_kind = {"turn_completed", "turn_failed", "turn_interrupted"}
        deadline = time.monotonic() + 8
        close = None
        while close is None and time.monotonic() < deadline:
            rows = [row for row in read_events(journal) if row["seq"] >= after]
            close = next((row for row in rows if row["type"] in terminal_kind), None)
            if close is None:
                time.sleep(.02)
        self.assertIsNotNone(close, "missing settled gateway turn")
        terminal = view.until("state", lambda envelope: not envelope["state"]["active"] and
                              envelope["state"]["seq"] >= close["seq"])["state"]
        return terminal, rows

    def assert_gateway_transport(self, fault, *, completes, requests, recovery=True):
        stalled = threading.Event()
        self.addCleanup(stalled.set)
        command_text = "Single fixture effect"

        def gateway(handler, _packet, count):
            if count == 1:
                return handler.reply(tool_response(1, name="irc_send",
                                                  arguments={"text": command_text}))
            if fault == "exhaust" or count == 2:
                if fault in ("drop", "exhaust"):
                    handler.close_connection = True
                    return
                if fault in ("timeout", "trailer"):
                    body = (event("response.created", response={
                        "id": "stalled", "status": "in_progress", "output": []
                    }) if fault == "timeout" else response(text="Completed before trailer loss"))
                    handler.send_response(200)
                    handler.send_header("Content-Type", "text/event-stream")
                    handler.send_header("Content-Length", str(len(body) + 1))
                    handler.end_headers()
                    handler.wfile.write(body)
                    handler.wfile.flush()
                    if fault == "timeout":
                        stalled.wait(4)
                    return
                if fault == "visible":
                    return handler.reply(response(partial=True))
                if fault == "tool":
                    body = tool_response(2, name="irc_send",
                                         arguments={"text": "Uncommitted second effect"})
                    return handler.reply(body.removesuffix(b"\n\n").rsplit(b"\n\n", 1)[0] + b"\n\n")
                if fault == "split":
                    return handler.reply(b'data: {"type":"response.out')
                if fault == "hosted":
                    return handler.reply(event("response.web_search_call.in_progress"))
                if fault == "delay":
                    time.sleep(.35)
            return handler.reply(response(text="Completed gateway exchange"))

        self.server.gateway_handler = gateway
        lead, peer, initial, _ = self.start_team(
            recovery=recovery, gateway_idle=1000 if fault == "timeout" else None)
        _, rows = self.gateway_closed(lead, initial)
        stalled.set()
        types = [row["type"] for row in rows]
        for name in ("input_received", "turn_started", "tool_started", "tool_finished"):
            self.assertEqual(types.count(name), 1, (name, types))
        self.assertEqual([path for path, _ in self.server.calls], [GATEWAY_PATH] * requests)
        self.assertEqual(types.count("turn_completed"), int(completes), types)
        self.assertEqual(types.count("turn_failed"), int(not completes), types)
        self.assertEqual(types.count("response_started"), 2, types)
        self.assertNotIn("turn_recovery", types)
        _, original, *repeats = [body for _, body in self.server.calls]
        self.assertTrue(all(call == original for call in repeats))
        self.room_message(peer, command_text)
        self.release_team(lead, peer)

    def test_gateway_reconnects_after_clean_disconnect(self):
        self.assert_gateway_transport("drop", completes=True, requests=3)

    def test_gateway_accepts_delayed_response(self):
        self.assert_gateway_transport("delay", completes=True, requests=2)

    def test_gateway_does_not_reconnect_after_visible_output(self):
        self.assert_gateway_transport("visible", completes=False, requests=2)

    def test_gateway_does_not_reconnect_after_tool_activity(self):
        self.assert_gateway_transport("tool", completes=False, requests=2)

    def test_gateway_does_not_reconnect_after_split_frame(self):
        self.assert_gateway_transport("split", completes=False, requests=2)

    def test_gateway_does_not_reconnect_after_hosted_activity(self):
        self.assert_gateway_transport("hosted", completes=False, requests=2)

    def test_gateway_exhausts_retry_before_any_connection(self):
        with closing(socket.socket()) as refused:
            refused.bind(("127.0.0.1", 0))
            self.endpoint = f"http://127.0.0.1:{refused.getsockname()[1]}"
            lead, peer, initial, _ = self.start_team(recovery=True)
            _, rows = self.gateway_closed(lead, initial)
            self.assertEqual(self.server.calls, [])
            types = [row["type"] for row in rows]
            self.assertEqual(types.count("response_started"), 1)
            failure, = (row["data"] for row in rows if row["type"] == "response_failed")
            self.assertEqual(failure["retry_count"], 2)
            self.assertEqual(types.count("turn_failed"), 1)
            self.assertNotIn("turn_recovery", types)
            self.release_team(lead, peer)

    def test_gateway_reconnects_after_clean_idle_timeout(self):
        self.assert_gateway_transport("timeout", completes=True, requests=3)

    def test_gateway_preserves_complete_response_after_trailer_loss(self):
        self.assert_gateway_transport("trailer", completes=True, requests=2)

    def test_gateway_transport_retry_exhaustion_closes_once(self):
        self.assert_gateway_transport("exhaust", completes=False, requests=4)

    def assert_gateway_transport_backoff_stops(self, *, cancel):
        dropped = threading.Event()

        def gateway(handler, _packet, count):
            if count > 1:
                return handler.reply(response(text="Unexpected replay"))
            body = event("response.created",
                         response={"id": "stopped", "status": "in_progress", "output": []})
            handler.send_response(200)
            handler.send_header("Content-Type", "text/event-stream")
            handler.send_header("Content-Length", str(len(body) + 1))
            handler.send_header("Retry-After", "2")
            handler.end_headers()
            handler.wfile.write(body)
            handler.wfile.flush()
            handler.connection.shutdown(socket.SHUT_WR)
            dropped.set()

        self.server.gateway_handler = gateway
        lead, peer, initial, _ = self.start_team(recovery=True)
        self.assertTrue(dropped.wait(5))
        view, _, *_ = lead
        if cancel:
            active = view.until("state", lambda envelope: envelope["state"]["active"])["state"]
            request = uuid.uuid4().hex
            view.send(type="cancel_turn", generation=view.generation, id=request,
                      turn_id=active["active_turn_id"])
            receipt = view.result(request)
            self.assertEqual((receipt["status"], receipt["event"]),
                             ("committed", "turn_cancel_requested"))
        else:
            self.write_credential(3600, account="different-fixture-account")
        _, rows = self.gateway_closed(lead, initial)
        types = [row["type"] for row in rows]
        self.assertEqual([path for path, _ in self.server.calls], [GATEWAY_PATH])
        self.assertEqual(types.count("turn_interrupted" if cancel else "turn_failed"), 1)
        self.assertNotIn("turn_completed", types)
        self.assertNotIn("turn_recovery", types)
        self.release_team(lead, peer)

    def test_gateway_transport_backoff_can_be_cancelled(self):
        self.assert_gateway_transport_backoff_stops(cancel=True)

    def test_gateway_transport_rechecks_authorization_before_reconnect(self):
        self.assert_gateway_transport_backoff_stops(cancel=False)

    def test_gateway_reconnects_admitted_call_under_update_drain(self):
        self.check_gateway_reconnect_under_update(interrupt=False)

    def test_update_interrupt_stops_pending_gateway_reconnect(self):
        self.check_gateway_reconnect_under_update(interrupt=True)

    def wait_for_gateway_retry_warning(self, presentation, after):
        deadline = time.monotonic() + 4
        while time.monotonic() < deadline:
            frames = journal_frames(presentation)
            while True:
                try:
                    start, _, batch = next(frames)
                except (StopIteration, ValueError):
                    # A concurrent append can temporarily lack its final delimiter.
                    break
                if start < after:
                    continue
                count, record = struct.unpack_from("<II", batch, 16)
                self.assertEqual((count, record), (1, 112))
                size, _, _, kind, version, flags = struct.unpack_from("<QQQHHI", batch, record)
                if (kind, version, flags) != (1, 1, 0):
                    continue
                self.assertLessEqual(record + 32, record + size)
                self.assertLessEqual(record + size, len(batch) - 80)
                row = json.loads(batch[record + 32:record + size])
                if (row.get("op") == "warning" and
                        (row.get("text") or "").startswith("provider attempt 1/2 failed:")):
                    return
            time.sleep(.01)
        self.fail("missing retained native retry diagnostic after clean drop")

    def check_gateway_reconnect_under_update(self, *, interrupt):
        self.server.gateway_handler = lambda handler, *_: handler.reply(
            response(text="Synthetic initial response"))
        lead, peer, initial, _ = self.start_fixed_primary(None, recovery=True)
        view, journal, *_ = lead
        counter = journal.parents[3] / "gateway-update-counter"
        shell = f"printf 'effect\\n' >> {shlex.quote(str(counter))}"
        pending, drop, dropped = threading.Event(), threading.Event(), threading.Event()
        self.addCleanup(drop.set)
        calls = len(self.server.calls)
        gateway_calls = sum(path == GATEWAY_PATH for path, _ in self.server.calls)

        def gateway(handler, _packet, count):
            if count == gateway_calls + 1:
                return handler.reply(tool_response(count, arguments={"command": shell}))
            if count == gateway_calls + 2:
                body = event("response.created", response={
                    "id": "update-backoff", "status": "in_progress", "output": [],
                })
                handler.send_response(200)
                handler.send_header("Content-Type", "text/event-stream")
                handler.send_header("Content-Length", str(len(body) + 1))
                handler.send_header("Retry-After", "3")
                handler.end_headers()
                handler.wfile.write(body)
                handler.wfile.flush()
                pending.set()
                if drop.wait(7):
                    handler.connection.shutdown(socket.SHUT_WR)
                    dropped.set()
                return
            return handler.reply(response(text="Synthetic reconnected response"))

        self.server.gateway_handler = gateway
        receipt = view.result(view.submit("Run one fixture command"))
        self.assertEqual(receipt["status"], "committed")
        self.assertTrue(pending.wait(5))
        self.assertEqual(counter.read_text(), "effect\n")
        active = view.until("state", lambda row: row["state"]["active"] and
                            row["state"]["seq"] > receipt["seq"])["state"]
        view.close()
        drain, scope = self.reserve_update_interrupt(journal)
        with closing(drain), closing(View(journal.parent)) as observer:
            presentation = journal.parent / ".view-presentation.snb"
            presentation_end = presentation.stat().st_size if interrupt else 0
            drop.set()
            self.assertTrue(dropped.wait(5))
            if interrupt:
                self.wait_for_gateway_retry_warning(presentation, presentation_end)
                self.assertEqual(len(self.server.calls), calls + 2)
                target = dict(turn_id=active["active_turn_id"],
                              goal_set_revision=active["goal_set_revision"])
                drain.send(type="interrupt_update", **scope, **target)
                self.assertEqual(drain.until("update_interrupt_accepted"),
                                 dict(type="update_interrupt_accepted", **scope, **target))
            idle, rows = self.gateway_closed((observer, journal), receipt["seq"])
            kinds = [row["type"] for row in rows]
            for kind in ("input_received", "turn_started", "tool_started", "tool_finished"):
                self.assertEqual(kinds.count(kind), 1, (kind, kinds))
            self.assertEqual(kinds.count("response_started"), 2)
            self.assertNotIn("turn_failed", kinds)
            self.assertNotIn("turn_recovery", kinds)
            requests = self.server.calls[calls:]
            self.assertEqual([path for path, _ in requests], [GATEWAY_PATH] * (2 if interrupt else 3))
            if interrupt:
                self.assertEqual(kinds.count("turn_cancel_requested"), 1)
                self.assertNotIn("turn_completed", kinds)
                close, = (row for row in rows if row["type"] == "turn_interrupted")
                self.assertGreaterEqual(idle["seq"], close["seq"])
                self.assert_update_interrupt_proof(lead, active, close,
                    {"initial": {"seq": initial, "id": lead[5]}})
            else:
                self.assertEqual(kinds.count("turn_completed"), 1)
                self.assertNotIn("turn_interrupted", kinds)
                self.assertEqual(requests[1][1], requests[2][1])
            self.assertEqual(counter.read_text(), "effect\n")
            self.assert_snapshot_ready(lead)
            self.assert_snapshot_ready(peer)
        self.release_team(lead, peer)

    def test_gateway_transport_retry_off(self):
        self.assert_gateway_transport("drop", completes=False, requests=2, recovery=False)

    def test_gateway_reconnects_worker_once_after_scoped_assignment(self):
        def gateway(handler, _packet, count):
            if count == 2:
                return handler.reply(tool_response(2, name="irc_send",
                                                  arguments={"text": "Single worker effect"}))
            if count == 3:
                handler.close_connection = True
                return
            return handler.reply(response(text="Completed gateway exchange"))

        self.server.gateway_handler = gateway
        lead, peer, initial, route = self.start_team(peer_recovery=True)
        self.gateway_closed(lead, initial)
        start = read_boundary(peer[1])["seq"]
        self.send_room(lead, "@peer synthetic scoped task", route)
        terminal, rows = self.gateway_closed(peer, start + 1)
        types = [row["type"] for row in rows]
        for kind in ("irc_admitted", "turn_started", "tool_started", "tool_finished",
                     "turn_completed"):
            self.assertEqual(types.count(kind), 1, (kind, types))
        self.assertEqual(terminal["active_goal_count"], 0)
        self.assertEqual(types.count("response_started"), 2, types)
        self.assertEqual([path for path, _ in self.server.calls], [GATEWAY_PATH] * 4)
        self.assertEqual(self.server.calls[2][1], self.server.calls[3][1])
        self.room_message(lead, "Single worker effect")
        self.release_team(lead, peer)

    def test_gateway_reconnects_after_an_existing_protected_gap(self):
        def gateway(handler, _packet, count):
            if count == 1:
                return handler.reply(response(partial=True))
            if count == 2:
                handler.close_connection = True
                return
            return handler.reply(response(text="Completed after the earlier gap"))

        self.server.gateway_handler = gateway
        lead, peer, initial, _ = self.start_team(recovery=True)
        first, rows = self.gateway_closed(lead, initial)
        self.assertEqual(rows[-1]["type"], "turn_failed")
        anchor = {"initial": {"seq": initial, "id": lead[5]}}
        self.assertEqual(self.protected(lead, self.watermark(first), anchor)["type"], "coverage_hold")
        view, journal, *_ = lead
        submit = view.result(view.submit("New request after the earlier failure"))
        self.assertEqual((submit["status"], submit["event"]), ("committed", "input_received"))
        terminal, rows = self.gateway_closed(lead, submit["seq"])
        types = [row["type"] for row in rows]
        self.assertEqual([kind for kind in types if kind in
                          ("input_received", "turn_started", "response_started", "turn_completed")],
                         ["input_received", "turn_started", "response_started", "turn_completed"])
        self.assertEqual([path for path, _ in self.server.calls], [GATEWAY_PATH] * 3)
        self.assertEqual(self.server.calls[1][1], self.server.calls[2][1])
        self.assertEqual(self.protected(lead, self.watermark(terminal), anchor)["type"],
                         "coverage_hold")
        self.assertEqual(list(self.turn_receipts(journal)), [])
        self.release_team(lead, peer)

    def assert_gateway_rejection_stops(self, status, error, *, requests=1, retry_limit=None,
                                       turn_retry_limit=1, recovery=True, during_wait=None):
        self.server.gateway_handler = lambda handler, _packet, _count: handler.reply(
            {"error": error}, status, retry_after=2 if during_wait else None)
        lead, peer, initial, _ = self.start_team(recovery=recovery, retry_limit=retry_limit,
                                                 turn_retry_limit=turn_retry_limit)
        view, journal, *_ = lead
        if during_wait:
            wait = ProtectedHistoryTests.wait_event(self, journal, "turn_recovery", after=initial)
            if during_wait == "stop":
                active = view.until("state", lambda envelope: envelope["state"]["active"] and
                                    envelope["state"]["seq"] >= wait["seq"])["state"]
                request = uuid.uuid4().hex
                view.send(type="cancel_turn", generation=view.generation, id=request,
                          turn_id=active["active_turn_id"])
                receipt = view.result(request)
                self.assertEqual((receipt["status"], receipt["event"]),
                                 ("committed", "turn_cancel_requested"))
            else:
                self.write_credential(3600, account="different-fixture-account")
        _, rows = self.gateway_closed(lead, initial)
        types = [row["type"] for row in rows]
        self.assertEqual([path for path, _ in self.server.calls], [GATEWAY_PATH] * requests)
        self.assertEqual(types.count("turn_started"), 1)
        self.assertEqual(types.count("turn_interrupted" if during_wait == "stop" else "turn_failed"), 1)
        self.assertNotIn("turn_completed", types)
        self.assertEqual(types.count("turn_recovery"), requests - 1 + bool(during_wait))
        self.release_team(lead, peer)

    def test_gateway_rejection_can_be_cancelled_before_repeat(self):
        self.assert_gateway_rejection_stops(429, {"code": "rate_limit_exceeded"},
                                            during_wait="stop")

    def test_gateway_rejection_rechecks_authorization_after_wait(self):
        self.assert_gateway_rejection_stops(429, {"code": "rate_limit_exceeded"},
                                            during_wait="account")

    def test_gateway_rejection_does_not_make_retry_a_fresh_fallback(self):
        def gateway(handler, _packet, count):
            if count == 1:
                return handler.reply({"error": {"code": "rate_limit_exceeded"}}, 429)
            return handler.reply({"error": {"code": "service_unavailable"}}, 503)

        self.server.gateway_handler = gateway
        lead, peer, initial, _ = self.start_team(recovery=True)
        _, rows = self.gateway_closed(lead, initial)
        types = [row["type"] for row in rows]
        self.assertEqual([path for path, _ in self.server.calls], [GATEWAY_PATH] * 2)
        self.assertEqual(types.count("turn_recovery"), 1)
        self.assertEqual(types.count("turn_failed"), 1)
        self.assertNotIn("turn_fallback_started", types)
        self.release_team(lead, peer)

    def test_gateway_rejection_respects_overload_limit(self):
        self.assert_gateway_rejection_stops(429, {"code": "rate_limit_exceeded"},
                                            requests=2, retry_limit=1)

    def test_gateway_transient_rejection_respects_turn_budget(self):
        self.assert_gateway_rejection_stops(500, {"code": "internal_server_error"}, requests=2)

    def test_gateway_conflicting_temporary_classes_do_not_repeat(self):
        self.assert_gateway_failure_does_not_repeat(
            {"error": {"code": "rate_limit_exceeded", "reason": "internal_server_error"}},
            500, turn_retry_limit=0)

    def test_gateway_http_status_does_not_change_structured_retry_budget(self):
        self.assert_gateway_failure_does_not_repeat(
            {"error": {"code": "internal_server_error", "reason": "server_error"}},
            429, turn_retry_limit=0)

    def test_gateway_aligned_overload_facts_use_overload_budget(self):
        self.assert_gateway_rejection_stops(
            429, {"code": "rate_limit_exceeded", "reason": "slow_down"},
            requests=2, retry_limit=1, turn_retry_limit=0)

    def test_gateway_rejection_respects_retry_off(self):
        self.assert_gateway_rejection_stops(429, {"code": "rate_limit_exceeded"}, recovery=False)

    def test_gateway_rejection_requires_structured_classification(self):
        self.assert_gateway_rejection_stops(429, {"message": "fixture status only"})

    def test_gateway_credit_exhaustion_does_not_repeat(self):
        self.assert_gateway_rejection_stops(429, {"code": "insufficient_quota"})

    def test_gateway_retries_clean_rejection_after_tool(self):
        self.assert_gateway_repeats_clean_rejection(stream=False)

    def assert_gateway_failure_does_not_repeat(self, body, status=200, *, policy=False,
                                              partial=False, turn_retry_limit=1):
        def gateway(handler, _packet, count):
            if count == 1:
                return handler.reply(body, status)
            return handler.reply(response(text="Unexpected replay"))

        self.server.gateway_handler = gateway
        lead, peer, initial, _ = self.start_team(recovery=True, turn_retry_limit=turn_retry_limit)
        _, rows = self.gateway_closed(lead, initial)
        self.assertEqual([path for path, _ in self.server.calls], [GATEWAY_PATH])
        self.assertEqual([row["type"] for row in rows if row["type"].startswith("turn_")],
                         ["turn_started", "turn_failed"])
        failed, = [row["data"] for row in rows if row["type"] == "response_failed"]
        self.assertEqual(failed["policy_stopped"], policy)
        self.assertEqual(bool(failed["partial_public"]), partial)
        self.release_team(lead, peer)

    def test_gateway_overload_cannot_mask_policy_reason(self):
        self.assert_gateway_failure_does_not_repeat(
            {"error": {"code": "rate_limit_exceeded", "reason": "content_filter"}},
            429, policy=True)

    def test_gateway_stream_overload_cannot_mask_policy_reason(self):
        started = event("response.created",
                        response={"id": "current", "status": "in_progress", "output": []})
        failed = event("response.failed", reason="blocked_by_policy", response={
            "id": "current", "status": "failed", "output": [],
            "error": {"code": "rate_limit_exceeded"},
        })
        self.assert_gateway_failure_does_not_repeat(started + failed, policy=True)

    def test_gateway_generic_error_cannot_certify_nested_rejection(self):
        started = event("response.created",
                        response={"id": "current", "status": "in_progress", "output": []})
        crossed = event("error", response={"id": "another", "status": "failed", "output": [],
                                           "error": {"code": "rate_limit_exceeded"}})
        self.assert_gateway_failure_does_not_repeat(started + crossed)

    def test_gateway_generic_error_with_response_id_is_not_request_rejection(self):
        crossed = event("error", response_id="another", code="rate_limit_exceeded")
        self.assert_gateway_failure_does_not_repeat(crossed)

    def test_gateway_failed_snapshot_requires_terminal_state(self):
        started = event("response.created",
                        response={"id": "current", "status": "in_progress", "output": []})
        incomplete = event("response.failed", response={
            "id": "current", "status": "in_progress", "output": [],
            "error": {"code": "rate_limit_exceeded"},
        })
        self.assert_gateway_failure_does_not_repeat(started + incomplete)

    def test_gateway_failed_snapshot_requires_matching_identity(self):
        started = event("response.created",
                        response={"id": "current", "status": "in_progress", "output": []})
        crossed = event("response.failed", response={
            "id": "another", "status": "failed", "output": [],
            "error": {"code": "rate_limit_exceeded"},
        })
        self.assert_gateway_failure_does_not_repeat(started + crossed)

    def test_gateway_conflicting_nonpolicy_reason_is_not_a_clean_rejection(self):
        self.assert_gateway_failure_does_not_repeat(
            {"error": {"code": "rate_limit_exceeded", "reason": "permission_denied"}}, 429)

    def test_gateway_rejection_after_partial_output_does_not_repeat(self):
        failed = event("response.failed", response={
            "id": "response", "status": "failed", "output": [],
            "error": {"code": "rate_limit_exceeded"},
        })
        self.assert_gateway_failure_does_not_repeat(response(partial=True) + failed, partial=True)

    def test_gateway_retries_complete_stream_rejection_after_tool(self):
        self.assert_gateway_repeats_clean_rejection(stream=True)

    def assert_gateway_repeats_clean_rejection(self, *, stream):
        def gateway(handler, _packet, count):
            if count == 1:
                return handler.reply(tool_response(1, name="irc_send",
                                                  arguments={"text": "Single fixture effect"}))
            if count == 2:
                error = {"code": "rate_limit_exceeded"}
                if stream:
                    opened = dict(id="reject", status="in_progress", output=[])
                    closed = dict(opened, status="failed", error=error)
                    return handler.reply(event("response.created", response=opened) +
                                         event("response.failed", response=closed))
                return handler.reply({"error": error}, 429)
            return handler.reply(response(text="Completed after clean rejection"))

        self.server.gateway_handler = gateway
        lead, peer, initial, _ = self.start_team(recovery=True)
        view, journal, *_ = lead
        terminal, rows = self.gateway_closed(lead, initial)
        types = [row["type"] for row in rows]
        self.assertIn("turn_completed", types, types)
        self.assertNotIn("turn_failed", types)
        for name in ("input_received", "turn_started", "tool_started", "tool_finished",
                     "response_failed", "turn_recovery", "turn_completed"):
            self.assertEqual(types.count(name), 1, name)
        self.assertEqual([path for path, _ in self.server.calls], [GATEWAY_PATH] * 3)
        _, rejected, repeated = [body for _, body in self.server.calls]
        self.assertEqual(repeated["input"], rejected["input"])
        outputs = [item for item in repeated["input"]
                   if item.get("type") == "function_call_output"]
        self.assertEqual([item["call_id"] for item in outputs], ["call-1"])
        completed_usage = [row["data"]["usage"]["total_tokens"] for row in rows
                           if row["type"] == "response_completed"]
        self.assertEqual(completed_usage, [4, 4])
        self.room_message(peer, "Single fixture effect")
        page = self.protected(lead, self.watermark(terminal),
                              {"initial": {"seq": initial, "id": lead[5]}})
        self.assertEqual(page["type"], "protected_turns_page", page)
        self.assertEqual(page["rows"][-1]["text"], "Completed after clean rejection")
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

    def test_live_history_keeps_only_receipted_turns_at_the_frozen_bound(self):
        self.server.direct = True
        solo = self.owner("solo", direct=False, irc_v2=False)
        view = solo[0]

        def working(send):
            self.server.catalog_seen.clear()
            self.server.catalog_release.clear()
            view.send(**send)
            receipt = view.result(send["id"])
            self.assertEqual(receipt["status"], "committed")
            self.assertTrue(self.server.catalog_seen.wait(5))
            state = view.until("state", lambda envelope:
                envelope["state"]["active"] and envelope["state"]["seq"] > receipt["seq"]
            )["state"]
            return (receipt["seq"], self.watermark(state))

        def finish(seq):
            self.server.catalog_release.set()
            state = view.until("state", lambda envelope:
                not envelope["state"]["active"] and
                envelope["state"].get("last_completed_response", {}).get("seq", 0) > seq
            )["state"]
            return self.watermark(state)

        first = dict(type="submit", generation=view.generation, id=solo[5], text=solo[6])
        initial, bound = working(first)
        anchor = {"initial": {"seq": initial, "id": solo[5]}}
        self.assertEqual(self.protected(solo, bound, anchor)["type"], "coverage_hold")
        empty = self.protected(solo, bound, anchor, live=True, timing=True)
        self.assertEqual(empty["type"], "protected_turns_page")
        self.assertEqual((empty["page_watermark"], empty["proofs"], empty["rows"], empty["more"]),
                         (bound, [], [], False))
        self.assertEqual(empty["request"]["live"], 1)
        self.assert_turn_timing(solo[1], empty)

        idle = finish(initial)
        first_page = self.protected(solo, idle, anchor, timing=True, final=True, prior_bound=bound)
        self.assertEqual(first_page["type"], "protected_turns_page")
        self.assertIn("final", first_page)
        self.assert_turn_timing(solo[1], first_page, "turn_completed")
        second = view.direct_request("Second synthetic request", idle)
        view.send(**second)
        receipt = view.result(second["id"])
        self.assertEqual(receipt["status"], "committed")
        idle = finish(receipt["seq"])
        finished = self.protected(solo, idle, anchor)
        self.assertEqual(len(finished["proofs"]), 2)

        third, frozen = working(view.direct_request(f"Still working on {CODEX_KEY}", idle))
        working_page = self.protected(solo, frozen, anchor, live=True)
        self.assertEqual(working_page["page_watermark"], frozen)
        self.assertEqual(working_page["proofs"], finished["proofs"])
        self.assertEqual(working_page["rows"], finished["rows"])

        latest = finish(third)
        complete = self.protected(solo, latest, anchor)
        self.assertEqual(len(complete["proofs"]), 3)
        older = self.protected(solo, latest, anchor, live=True, through=frozen["seq"],
                               before=receipt["seq"])
        self.assertEqual(older["page_watermark"], frozen)
        self.assertEqual(older["proofs"], first_page["proofs"])
        self.assertEqual(older["rows"], first_page["rows"])
        self.assertNotIn("timing", older)
        refusal = self.protected(solo, latest, anchor, live=True, through=frozen["seq"],
                                 before=receipt["seq"], timing=True)
        self.assertEqual(refusal, {"type": "error", "code": "invalid"})
        events = read_events(solo[1])
        for page in (first_page, working_page, complete, older):
            self.assert_row_timestamps(events, page)

    def test_strict_history_keeps_messages_in_a_long_tool_turn(self):
        self.server.long_tools = True
        lead, _, initial, _ = self.start_team()
        view, journal, *_ = lead
        state = view.until("state", lambda envelope:
            not envelope["state"]["active"] and
            envelope["state"].get("last_completed_response", {}).get("seq", 0) > initial
        )["state"]
        anchor = {"initial": {"seq": initial, "id": lead[5]}}
        page = self.protected(lead, self.watermark(state), anchor, final=True, timing=True)
        self.assertEqual(page["type"], "protected_turns_page", page.get("reason"))
        self.assertEqual([proof["v"] for proof in page["proofs"]], [4])
        self.assertEqual(len(page["rows"]), 100)
        self.assertEqual([row["text"] for row in page["rows"] if row["role"] != "tool"], [
            "fixture Team input <redacted:secret> then <redacted:secret>",
            "Public commentary <redacted:secret> then <redacted:secret>",
            "Public final <redacted:secret> then <redacted:secret>",
        ])
        self.assertIsNone(page["final"])
        self.assert_turn_timing(journal, page, "turn_completed")
        self.assert_row_timestamps(read_events(journal), page)

    def test_public_display_reads_active_and_closed_long_turn(self):
        self.assert_public_display_retains_history(failed=False)

    def test_history_activity_counts_actual_tools_at_the_verified_cut(self):
        self.server.long_tools = True
        compound = "sed -n p /dev/null && printf '%s' '<fixture>'; exit 7"
        oversized = "printf '%s' '" + '"' * 180 + "'"
        nested = "./fixture-dir/file name.txt"
        patch_target = "fixture-dir/patch target.txt"
        masked_command = f"printf '%s' '{GATEWAY_KEY}'"
        self.server.detail_tools = [
            ("exec_command", {"command": compound}),
            ("exec_command", {"command": "sed -n p /dev/null"}),
            ("exec_command", {"command": oversized, "timeout_ms": 1500}),
            ("exec_command", {"command": masked_command}),
            ("read_file", {"path": f"{GATEWAY_KEY}.txt", "start_line": 2, "end_line": 4}),
            ("read_file", {"path": nested, "start_line": 2, "end_line": 4}),
            ("apply_patch", {"patch": f"*** Begin Patch\n*** Add File: {patch_target}\n"
                                     "+private-patch-body\n*** End Patch\n"}),
        ]
        tool_count = len(self.server.detail_tools)
        self.server.long_tool_count = tool_count
        self.server.gateway_release.clear()
        lead = self.owner("lead")
        peer = self.owner("peer", peer=True)
        files = self.root / "lead" / "fixture-dir"
        files.mkdir()
        (files / "file name.txt").write_text("private-file-body\n" * 4)
        receipt = lead[0].result(lead[0].submit(lead[6], request=lead[5]))
        self.assertEqual((receipt["status"], receipt["event"]), ("committed", "input_received"))
        initial = receipt["seq"]
        self.attach(lead, peer, 1, 1)
        route = self.joined_room(lead)
        command(self, peer, RUN, CLIENT, 0, RUNNING)
        command(self, lead, RUN, HOST, 0, RUNNING)
        view, journal, *_ = lead
        anchor = {"initial": {"seq": initial, "id": lead[5]}}
        setup = self.public_display_setup(journal, initial)
        inputs = [f"{initial}:{hashlib.sha256(lead[6].encode()).hexdigest()}\n"]

        self.assertTrue(self.server.gateway_seen.wait(7))
        last_finish = max(row["seq"] for row in read_events(journal)
                          if row["type"] == "tool_finished")
        active = view.until("state", lambda row: row["state"]["active"] and
                            row["state"]["seq"] >= last_finish)["state"]
        bound = self.watermark(active)
        strict = self.protected(lead, bound, anchor, live=True, timing=True, activity=True)
        self.assertEqual(strict["type"], "protected_turns_page", strict)
        self.assertEqual((strict["rows"], strict["proofs"]), ([], []))
        working = strict["activity"]
        self.assertEqual(working["turn_id"], strict["timing"]["turn_id"])
        self.assertEqual((working["assistant_messages"], working["tool_calls"]), (1, tool_count))
        markers = working["tool_rows"]
        self.assertEqual([row["text"] for row in markers].count("Tool started"), tool_count)
        self.assertEqual([row["text"] for row in markers].count("Tool finished"), tool_count)
        events = {row["seq"]: row for row in read_events(journal)}
        proposals = {item["call_id"]: item for event in events.values()
                     if event["type"] == "response_completed" for item in event["data"]["items"]
                     if item["kind"] == "tool_call"}
        starts = {}
        outcomes = set()
        public_markers = []
        for row in markers:
            seq = int(row["id"].split("/")[1])
            event = events[seq]
            call = event["data"]["call_id"]
            proposal = proposals[call]
            name = proposal["name"]
            if event["type"] == "tool_started":
                starts[call] = seq
            detail = {"name": name, "start_seq": starts[call]}
            if name == "read_file":
                detail["operation"] = {"start_line": 2, "end_line": 4}
            if proposal["arguments"].get("command") == oversized:
                detail["operation"] = {"timeout_ms": 1500}
            if event["type"] == "tool_finished":
                result = event["data"]["result"]
                detail.update(status=result["status"], duration_ms=result["duration_ms"])
                if result["status"] in ("succeeded", "failed"):
                    detail["exit_code"] = result["exit_code"]
                if name == "exec_command":
                    outcomes.add((detail["status"], detail["exit_code"]))
            self.assertEqual(row["tool"], detail)
            shown = dict(detail)
            called = proposal["arguments"].get("command")
            if called == "sed -n p /dev/null":
                shown["operation"] = {"command_prefix": "sed", "command": called}
            elif called == compound:
                shown["operation"] = {"command": called}
            if proposal["arguments"].get("path") == nested:
                shown["operation"] = dict(detail["operation"], paths=[nested])
            if name == "apply_patch":
                shown["operation"] = {"added_files": 1, "updated_files": 0, "deleted_files": 0,
                                      "paths": [patch_target]}
            public_markers.append(dict(row, tool=shown))
        self.assertTrue({("succeeded", 0), ("failed", 7)} <= outcomes)
        self.assertNotIn(compound, json.dumps(strict))
        self.assertNotIn(nested, json.dumps(strict))
        self.assertNotIn(patch_target, json.dumps(strict))
        self.assertNotIn("private-patch-body", json.dumps(strict))
        self.assert_row_timestamps(list(events.values()), dict(strict, rows=markers))
        display = self.public_display(journal, setup, inputs, bound, activity=True)
        self.assertEqual(display["type"], "protected_public_page", display)
        self.assertEqual(display["activity"], dict(working, tool_rows=[]))
        self.assertEqual([row for row in display["rows"] if row["role"] == "tool"], public_markers)
        self.assertNotIn("private-file-body", json.dumps(display))
        self.assertNotIn("private-patch-body", json.dumps(display))
        self.assertNotIn("activity", self.protected(lead, bound, anchor, live=True))

        measured = self.protected(lead, bound, anchor, live=True, timing=2, activity=True)
        measured_display = self.public_display(journal, setup, inputs, bound, activity=True,
                                               session_timing=True)
        created = read_events(journal)[0]["time_ms"]
        started = strict["timing"]["started_at_ms"]
        opened = dict(coverage_start_ms=created, complete=True, working_ms=0,
                      idle_ms=started - created, unclassified_ms=0,
                      tail="working", tail_at_ms=started)
        self.assertEqual(measured["totals"], opened)
        self.assertEqual(measured_display["totals"], opened)
        self.assertEqual(measured["rows"], strict["rows"])
        self.assertEqual(measured_display["rows"], display["rows"])
        self.assertEqual(measured["timing"], strict["timing"])
        self.assertNotIn("totals", strict)
        self.assertNotIn("totals", display)

        self.server.gateway_release.set()
        idle = view.until("state", lambda row: not row["state"]["active"] and
                          row["state"]["seq"] > bound["seq"])["state"]
        newest = self.watermark(idle)
        closed = self.protected(lead, newest, anchor, timing=True, activity=True,
                                prior_bound=bound)
        self.assertEqual(closed["type"], "protected_turns_page", closed)
        self.assertEqual(closed["activity"], dict(working, assistant_messages=2, tool_rows=[]))
        self.assertEqual([row for row in closed["rows"] if row["role"] == "tool"], markers)
        public = self.public_display(journal, setup, inputs, newest, activity=True)
        self.assertEqual(public["activity"], closed["activity"])
        self.assertEqual([row for row in public["rows"] if row["role"] == "tool"], public_markers)
        self.assertEqual(self.protected(lead, newest, anchor, before=bound["seq"], activity=True),
                         {"type": "error", "code": "invalid"})

        measured_idle = self.protected(lead, newest, anchor, timing=2, activity=True,
                                       prior_bound=bound)
        measured_public = self.public_display(journal, setup, inputs, newest, activity=True,
                                              session_timing=True)
        ended = closed["timing"]["completed_at_ms"]
        idle_totals = dict(opened, working_ms=ended - started, tail="idle", tail_at_ms=ended)
        self.assertEqual(measured_idle["totals"], idle_totals)
        self.assertEqual(measured_public["totals"], idle_totals)
        stepped = dict(setup, read_steps=1)
        with self.public_display_connection(journal, stepped) as (ready, read):
            self.assertEqual(ready["read_steps"], 1)
            self.assertEqual(read(public["request"]), public)
            # A request for optional totals alone keeps the proved v1 page.
            self.assertEqual(read(measured_public["request"]),
                             dict(public, request=measured_public["request"]))
            self.assertEqual(read(public["request"]), public)
        self.assertEqual(self.public_display(journal, stepped, inputs, newest, activity=True,
                                             session_timing=True), measured_public)
        older_timing = dict(measured_public["request"], before=bound["seq"])
        _, denied = self.public_display_exchange(journal, stepped, [older_timing])
        self.assertEqual(denied, dict(type="coverage_hold", reason="contradiction", rows=[]))
        self.assertEqual(measured_idle["rows"], closed["rows"])
        self.assertEqual(measured_idle["next_before"], closed["next_before"])
        self.assertEqual(self.protected(lead, newest, anchor, before=bound["seq"], timing=2),
                         {"type": "error", "code": "invalid"})
        measured_final = self.protected(lead, newest, anchor, timing=2, final=True)
        legacy_final = self.protected(lead, newest, anchor, timing=True, final=True)
        self.assertEqual(measured_final["totals"], idle_totals)
        self.assertEqual(measured_final["final"], legacy_final["final"])

        peer_view, peer_journal, *_ = peer
        startup = {"startup": peer_view.states[-1]["startup"]}
        empty = self.protected(peer, read_boundary(peer_journal), startup, live=True, activity=True)
        self.assertIsNone(empty["activity"])
        self.assertEqual(empty["rows"], [])
        peer_bound = read_boundary(peer_journal)
        peer_created = read_events(peer_journal)[0]["time_ms"]
        peer_timing = self.protected(peer, peer_bound, startup, live=True, timing=2)
        self.assertEqual(peer_timing["totals"], dict(coverage_start_ms=peer_created,
            complete=True, working_ms=0, idle_ms=0, unclassified_ms=0,
            tail="idle", tail_at_ms=peer_created))

        # The role's existing IRC operations remain marker-only.
        self.server.detail_tools = None
        self.server.long_tool_count = 2
        self.server.long_tool_start = 3
        self.server.gateway_seen.clear()
        self.server.gateway_release.clear()
        self.send_room(lead, "@peer synthetic scoped task", route)
        self.assertTrue(self.server.gateway_seen.wait(7))
        last_finish = max(row["seq"] for row in read_events(peer_journal)
                          if row["type"] == "tool_finished")
        active = peer_view.until("state", lambda row: row["state"]["active"] and
                                 row["state"]["seq"] >= last_finish)["state"]
        peer_page = self.protected(peer, self.watermark(active), startup, live=True, activity=True)
        sample = peer_page["activity"]
        self.assertEqual(sample["turn_id"], active["active_turn_id"])
        self.assertNotEqual(sample["turn_id"], working["turn_id"])
        self.assertEqual((sample["assistant_messages"], sample["tool_calls"]), (1, 2))
        self.assertEqual([row["text"] for row in sample["tool_rows"]],
                         ["Tool started", "Tool finished"] * 2)
        self.assertNotIn("synthetic scoped task", json.dumps(peer_page))

        self.server.gateway_release.set()
        peer_idle = peer_view.until("state", lambda row: not row["state"]["active"] and
                                    row["state"]["seq"] > active["seq"])["state"]
        peer_closed = self.protected(peer, self.watermark(peer_idle), startup, activity=True)
        self.assertEqual(peer_closed["activity"], dict(sample, assistant_messages=2, tool_rows=[]))
        self.assertTrue(all(row["role"] != "user" for row in peer_closed["rows"]))
        self.assertTrue(all("tool" not in marker for marker in sample["tool_rows"]))

        # A later turn moves the newest cut past the first group. Its cursor
        # can still read the older action from the original durable events.
        now = read_boundary(journal)
        follow = view.direct_request("Next synthetic tool display page", now)
        view.send(**follow)
        committed = view.result(follow["id"])
        self.assertEqual(committed["status"], "committed")
        seq = committed["seq"]
        digest = hashlib.sha256(follow["text"].encode()).hexdigest()
        inputs.append(f"{seq}:{now['end']}:{now['sha256']}:{digest}\n")
        later = view.until("state", lambda row: not row["state"]["active"] and
                           row["state"]["seq"] > seq)["state"]
        latest = self.watermark(later)
        older = self.protected(lead, latest, anchor, before=seq)
        self.assertEqual(older["type"], "protected_turns_page")
        self.assertEqual([row for row in older["rows"] if row["role"] == "tool"], markers)
        public_older = self.public_display(journal, setup, inputs, latest, before=seq)
        self.assertEqual(public_older["type"], "protected_public_page")
        self.assertEqual([row for row in public_older["rows"] if row["role"] == "tool"], public_markers)

        # Replay the next synthetic turn on a separate indexed fixture with
        # one mismatched start digest. The optional detail must disappear.
        mismatched_path = "mismatched-read.txt"
        copy = self.root / "mismatch" / "state" / "sessions" / journal.parent.name
        copy.mkdir(mode=0o700, parents=True)
        for directory in (copy.parent, copy.parent.parent):
            directory.chmod(0o700)
        copied_journal = copy / journal.name
        copied_index = copy / "history.idx"
        shutil.copy2(journal, copied_journal)
        shutil.copy2(journal.with_name("history.idx"), copied_index)
        self.assertEqual(read_boundary(copied_journal), latest)
        self.server.detail_tools = [("read_file", {"path": mismatched_path})]
        self.server.long_tool_start = 1 + sum(path == GATEWAY_PATH for path, _ in self.server.calls)
        self.server.long_tool_count = len(self.server.detail_tools)
        follow = view.direct_request("Next synthetic tool proof", latest)
        view.send(**follow)
        committed = view.result(follow["id"])
        self.assertEqual(committed["status"], "committed")
        seq = committed["seq"]
        digest = hashlib.sha256(follow["text"].encode()).hexdigest()
        inputs.append(f"{seq}:{latest['end']}:{latest['sha256']}:{digest}\n")
        view.until("state", lambda row: not row["state"]["active"] and row["state"]["seq"] > seq)
        changed = [record for record in read_events(journal) if record["seq"] >= seq]
        start, = (record["data"] for record in changed if record["type"] == "tool_started")
        self.assertNotEqual(start["action_sha256"], "f" * 64)
        start["action_sha256"] = "f" * 64
        batches = "".join(json.dumps([{"type": record["type"], "data": record["data"]}]) + "\n"
                          for record in changed)
        appended = subprocess.run([str(READER), "--append-pager-fixture", str(copied_journal),
                                   str(copied_index)], input=batches, text=True, capture_output=True,
                                  check=True, timeout=5)
        cut = json.loads(appended.stdout.splitlines()[-1])
        projected = self.public_display(copied_journal, setup, inputs, cut)
        self.assertEqual(projected["type"], "protected_public_page")
        mismatched = [row for row in projected["rows"]
                      if row["role"] == "tool" and int(row["id"].split("/")[1]) > seq]
        self.assertEqual([row["text"] for row in mismatched], ["Tool started", "Tool finished"])
        self.assertTrue(all("tool" not in row for row in mismatched))

    def test_history_activity_keeps_yielded_command_running(self):
        self.server.long_tools = True
        self.server.long_tool_count = 1
        self.server.detail_tools = [
            ("exec_command", {"command": "sleep 1", "yield_ms": 0}),
        ]
        self.server.gateway_release.clear()
        lead, _, initial, _ = self.start_team()
        view, journal, *_ = lead
        anchor = {"initial": {"seq": initial, "id": lead[5]}}
        self.assertTrue(self.server.gateway_seen.wait(7))
        finish = next(row for row in read_events(journal) if row["type"] == "tool_finished")
        active = view.until("state", lambda row: row["state"]["active"] and
                            row["state"]["seq"] >= finish["seq"])["state"]
        page = self.protected(lead, self.watermark(active), anchor, live=True, activity=True)
        self.assertEqual(page["type"], "protected_turns_page")
        start, end = page["activity"]["tool_rows"]
        self.assertEqual(start["tool"]["operation"], {"yield_ms": 0})
        self.assertEqual(end["tool"], {"name": "exec_command", "start_seq": start["tool"]["start_seq"],
                                       "status": "running", "duration_ms": finish["data"]["result"]["duration_ms"],
                                       "operation": {"yield_ms": 0}})
        self.assertNotIn(finish["data"]["result"]["handle"], json.dumps(page))
        self.server.gateway_release.set()

    def test_strict_history_keeps_hosted_search_out_of_the_projection(self):
        self.server.hosted_search = True
        self.server.gateway_release.clear()
        lead, _, initial, _ = self.start_team()
        view, journal, *_ = lead
        anchor = {"initial": {"seq": initial, "id": lead[5]}}

        self.assertTrue(self.server.gateway_seen.wait(7))
        finish = ProtectedHistoryTests.wait_event(self, journal, "hosted_search_finished")
        active = view.until("state", lambda row: row["state"]["active"] and
                            row["state"]["seq"] >= finish["seq"])["state"]
        search_events = [record for record in read_events(journal)
                         if record["type"].startswith("hosted_search_")]
        self.assertEqual([record["type"] for record in search_events],
                         ["hosted_search_started", "hosted_search_finished"])
        self.assertIn(HOSTED_SEARCH_DETAIL, json.dumps(search_events))
        working = self.protected(lead, self.watermark(active), anchor,
                                 live=True, timing=True, activity=True)
        self.assertEqual((working["type"], working["rows"]), ("protected_turns_page", []))
        self.assert_turn_timing(journal, working)
        self.assertEqual(working["activity"], {"turn_id": working["timing"]["turn_id"],
                                               "assistant_messages": 0, "tool_calls": 0,
                                               "tool_rows": []})

        self.server.gateway_release.set()
        idle = view.until("state", lambda row: not row["state"]["active"] and
                          row["state"]["seq"] > active["seq"])["state"]
        bound = self.watermark(idle)
        closed = self.protected(lead, bound, anchor, final=True, timing=True, activity=True)
        self.assertEqual(closed["type"], "protected_turns_page", closed)
        self.assertEqual([proof["v"] for proof in closed["proofs"]], [4])
        self.assertEqual([row["text"] for row in closed["rows"] if row["role"] != "tool"], [
            "fixture Team input <redacted:secret> then <redacted:secret>",
            "Public final <redacted:secret> then <redacted:secret>",
        ])
        self.assertNotIn(HOSTED_SEARCH_DETAIL, json.dumps(closed))
        self.assert_turn_timing(journal, closed, "turn_completed")
        self.assertEqual(closed["activity"], dict(working["activity"], assistant_messages=1))

    def test_first_protected_close_after_checkpoint_at_compaction_start(self):
        self.check_first_protected_close_at_compaction_cadence(checkpoint_after_start=True)

    def test_first_protected_close_after_checkpoint_at_compaction_completion(self):
        self.check_first_protected_close_at_compaction_cadence(checkpoint_after_start=False)

    def check_first_protected_close_at_compaction_cadence(self, *, checkpoint_after_start):
        self.server.display_compaction = self.server.fixed_primary = True
        self.server.steer_before_compaction = True
        self.server.held_prefix_items = 0
        self.server.gateway_release.clear()
        self.server.compaction_release.set()
        lead, peer, initial, _ = self.start_team(fixed_primary=True)
        view, journal, *_ = lead
        anchor = {"initial": {"seq": initial, "id": lead[5]}}
        self.assertTrue(self.server.gateway_seen.wait(7))
        response_start = ProtectedHistoryTests.wait_event(self, journal, "response_started")
        self.assertEqual(response_start["seq"], 16)

        # One passive Room event moves the compaction start onto upkeep cadence.
        padding = 4 if checkpoint_after_start else 3
        route = self.joined_room(peer)
        for ordinal in range(padding):
            self.send_room(peer, f"Compaction cadence {ordinal}", route)
        target = response_start["seq"] + padding
        active = view.until("state", lambda row: row["state"]["seq"] >= target)["state"]
        self.assertEqual(read_boundary(journal)["seq"], target)
        self.send_room(peer, "@lead fixture Room instruction", route)
        steer = dict(type="steer", id=uuid.uuid4().hex, turn_id=active["active_turn_id"],
                     generation=view.generation, text="Fixture operator steering")
        view.send(**steer)
        receipt = view.result(steer["id"])
        self.assertEqual((receipt["status"], receipt["event"]), ("committed", "steering_added"))
        ProtectedHistoryTests.wait_event(self, journal, "response_interrupted", after=receipt["seq"])
        self.server.gateway_release.set()

        first = ProtectedHistoryTests.wait_event(self, journal, "turn_completed")
        view.until("state", lambda row: not row["state"]["active"] and
                   row["state"]["seq"] >= first["seq"])
        cut = read_boundary(journal)
        events = read_events(journal)
        started, = [event for event in events if event["type"] == "compaction_started"]
        completed, = [event for event in events if event["type"] == "compaction_completed"]
        positions = (started["seq"], completed["seq"], self.latest_checkpoint_sequence(journal),
                     first["seq"])
        self.assertEqual(positions, (131, 133, 132, 138) if checkpoint_after_start else
                         (130, 131, 132, 137))
        self.assertEqual([event["seq"] for event in events if event["type"] == "input_received"],
                         [initial])
        self.assertEqual(sum(event["type"] == "irc_admitted" for event in events), 1)
        self.assertEqual(sum(event["type"] == "hosted_search_finished" for event in events), 1)
        self.assertEqual([event["data"]["result"]["status"] for event in events
                          if event["type"] == "tool_finished"], ["succeeded"] * 50)
        final = self.protected(lead, cut, anchor)
        self.assertEqual(final["type"], "protected_turns_page", final.get("reason"))
        self.assertEqual([proof["v"] for proof in final["proofs"]], [4])
        self.assertEqual(cut["seq"], first["seq"] + 1)
        _, _, batch = list(journal_frames(journal))[-1]
        record = int.from_bytes(batch[20:24], "little")
        self.assertEqual(int.from_bytes(batch[24:32], "little"), cut["seq"])
        self.assertEqual(batch[record + 24:record + 28], b"\x02\x80\x04\x00")
        self.assertEqual(final["rows"][-1]["text"],
                         "Public final <redacted:secret> then <redacted:secret>")

        crossed = {"initial": {"seq": initial, "id": uuid.uuid4().hex}}
        self.assertEqual(self.protected(lead, cut, crossed)["type"], "coverage_hold")
        direct = view.direct_request("Follow up after the protected compacted turn", cut)
        view.send(**direct)
        receipt = view.result(direct["id"])
        self.assertEqual((receipt["status"], receipt["event"]), ("committed", "input_received"))
        later = view.until("state", lambda row: not row["state"]["active"] and
                           row["state"].get("last_completed_response", {}).get("seq", 0) >
                           receipt["seq"])["state"]
        newest = self.protected(lead, self.watermark(later), anchor)
        self.assertEqual(newest["type"], "protected_turns_page", newest.get("reason"))
        self.assertTrue(newest["more"])
        older = self.protected(lead, self.watermark(later), anchor, before=newest["next_before"])
        self.assertEqual((older["rows"], older["proofs"]), (final["rows"], final["proofs"]))

    def test_public_display_reads_first_turn_during_compaction_with_team_steering(self):
        self.server.display_compaction = True
        self.server.gateway_release.clear()
        lead, peer, initial, _ = self.start_team()
        view, journal, *_ = lead
        setup = self.public_display_setup(journal, initial)
        inputs = [f"{initial}:{hashlib.sha256(lead[6].encode()).hexdigest()}\n"]

        self.assertTrue(self.server.gateway_seen.wait(7))
        self.send_room(peer, "@lead private fixture steering marker", self.joined_room(peer))
        self.server.gateway_release.set()
        ProtectedHistoryTests.wait_event(self, journal, "irc_admitted")
        try:
            self.assertTrue(self.server.compaction_seen.wait(10), (
                [path for path, _ in self.server.calls],
                [(row["type"], row["data"].get("class"), row["data"].get("reason"))
                 for row in read_events(journal) if not row["type"].startswith("tool_")][-60:]))
            compact = ProtectedHistoryTests.wait_event(self, journal, "compaction_started")
            state = view.until("state", lambda row: row["state"]["active"] and
                               row["state"]["seq"] >= compact["seq"])["state"]
            cut = self.watermark(state)
            events = read_events(journal)
            start, = (row for row in events if row["type"] == "turn_started")
            self.assertLess(start["seq"], compact["data"]["source_seq"])
            self.assertTrue(any(row["type"] == "hosted_search_finished" for row in events))
            page = self.public_display(journal, setup, inputs, cut, activity=True)
            self.assertEqual(page["type"], "protected_public_page")
            self.assertEqual([(row["role"], row["text"]) for row in page["rows"]
                              if row["role"] != "tool"], [
                ("user", "fixture Team input <redacted:secret> then <redacted:secret>"),
                ("assistant", "Public commentary <redacted:secret> then <redacted:secret>"),
            ])
            self.assert_turn_timing(journal, page)
            self.assertIsNone(page["final_id"])
            self.assertEqual((page["activity"]["assistant_messages"],
                              page["activity"]["tool_calls"]), (1, 50))
            self.assertNotIn(HOSTED_SEARCH_DETAIL, json.dumps(page))
            self.assertNotIn("private fixture steering marker", json.dumps(page))
            self.assertEqual(self.public_display(journal, setup, ["wrong digest"], cut)["type"],
                             "coverage_hold")
        finally:
            self.server.compaction_release.set()
        idle = view.until("state", lambda row: not row["state"]["active"] and
                          row["state"]["seq"] > cut["seq"])["state"]
        latest = self.watermark(idle)
        events = read_events(journal)
        sources = {seq for row in events if row["type"] == "irc_admitted"
                   for seq in row["data"]["sequences"]}
        self.assertTrue(any(row["type"] == "response_started" and row["data"]["irc_seq"] in sources
                            for row in events))
        closed = self.public_display(journal, setup, inputs, latest)
        self.assertEqual(closed["type"], "protected_public_page")
        self.assertEqual(closed["rows"][-1]["text"],
                         "Public final <redacted:secret> then <redacted:secret>")
        self.assertEqual(closed["final_id"], closed["rows"][-1]["id"])
        self.assert_turn_timing(journal, closed, "turn_completed")
        anchor = {"initial": {"seq": initial, "id": lead[5]}}
        strict = self.protected(lead, latest, anchor)
        self.assertEqual(strict["type"], "protected_turns_page", strict.get("reason"))
        self.assertEqual(strict["page_watermark"], latest)
        self.assertEqual(strict["request"]["initial"], anchor["initial"])

        turn = start["data"]["turn_id"]
        close, = (row for row in events if row["type"] == "turn_completed" and
                  row["data"]["turn_id"] == turn)
        proof, = strict["proofs"]
        self.assertEqual((proof["v"], proof["turn"], proof["start"], proof["outcome"]),
                         (4, turn, initial, close["type"]))
        self.assertEqual(proof["instance"], view.capabilities["instance"])
        self.assertEqual(proof["close"]["seq"], close["seq"])
        receipt_seq = close["seq"] + 1
        self.assertEqual(proof["receipt"]["seq"], receipt_seq)
        receipt_batch, = (batch for _, _, batch in journal_frames(journal)
                          if int.from_bytes(batch[24:32], "little") == receipt_seq)
        record = int.from_bytes(receipt_batch[20:24], "little")
        self.assertEqual(receipt_batch[record + 24:record + 28], b"\x02\x80\x04\x00")

        self.assertEqual(strict["rows"][-1]["text"], closed["rows"][-1]["text"])
        wire = json.dumps(strict)
        self.assertNotIn(HOSTED_SEARCH_DETAIL, wire)
        self.assertNotIn("private fixture steering marker", wire)
        snapshot = self.role_snapshot(lead, latest, anchor, setup=setup, inputs=inputs)
        self.assertEqual(snapshot["type"], "coverage_hold")
        older = self.public_display(journal, setup, inputs, latest, frozen=cut, before=cut["seq"])
        self.assertEqual(older["rows"], page["rows"])

    def test_compacted_public_display_reads_only_the_selected_goal_objective(self):
        objective = "fixture-build-objective"
        self.server.display_compaction = True
        self.server.compacting_goal = objective
        self.server.goal_compaction_input_release.clear()
        self.addCleanup(self.server.goal_compaction_input_release.set)
        self.server.room_release = threading.Event()
        self.addCleanup(self.server.room_release.set)
        lead = self.owner("lead", goal_policy=True, prompt=objective)
        peer = self.owner("peer", peer=True)
        view, journal, *_ = lead
        self.enable_goal_policy(view)
        receipt = view.result(view.submit(objective, request=lead[5]))
        self.assertEqual(receipt["status"], "committed")
        self.attach(lead, peer, 1, 1)
        self.joined_room(lead)
        command(self, peer, RUN, CLIENT, 0, RUNNING)
        command(self, lead, RUN, HOST, 0, RUNNING)

        setup = self.public_display_setup(journal, receipt["seq"])
        inputs = [f"{receipt['seq']}:{hashlib.sha256(objective.encode()).hexdigest()}\n"]

        def selected(goal, scope):
            return {key: goal[key] for key in ("id", "status", "revision", "parent", "replaced_by")} | {
                "goal_set_revision": scope["goal_set_revision"]}

        self.assertTrue(self.server.before_goal_compaction.wait(7))
        events = read_events(journal)
        created, = (row for row in events if row["type"] == "goal_started")
        following, = (row for row in events if row["type"] == "response_started" and
                      row["seq"] > created["seq"])
        self.assertFalse(any(row["type"] == "compaction_started" for row in events))
        early = view.until("state", lambda envelope: envelope["state"]["active"] and
                           envelope["state"]["seq"] >= following["seq"])["state"]
        early_cut = self.watermark(early)
        scope = view.goal_scope(early)
        goal, = view.goal_page(scope)["goals"]
        self.assertEqual(scope["goal_set_revision"], created["seq"])
        self.assertEqual(view.goal_field(scope, goal["id"], "objective")["status"], "unavailable")
        selection = selected(goal, scope)
        early_reply = self.public_display(journal, setup, inputs, early_cut, goal_objective=selection)
        self.assertEqual(early_reply["type"], "protected_goal_objective", early_reply)
        self.assertEqual(early_reply["objective"], objective)
        stale = dict(selection, goal_set_revision=created["seq"] - 1)
        self.assertEqual(self.public_display(journal, setup, inputs, early_cut,
                                             goal_objective=stale)["type"], "coverage_hold")

        self.server.goal_compaction_input_release.set()
        self.assertTrue(self.server.compaction_seen.wait(7))
        first_compact = ProtectedHistoryTests.wait_event(self, journal, "compaction_started")
        self.assertLess(created["seq"], first_compact["seq"])
        compacting = view.until("state", lambda row: row["state"]["active"] and
                                 row["state"]["seq"] >= first_compact["seq"])["state"]
        compacting_scope = view.goal_scope(compacting)
        compacting_goal, = view.goal_page(compacting_scope)["goals"]
        compacting_reply = self.public_display(journal, setup, inputs, self.watermark(compacting),
                                              goal_objective=selected(compacting_goal, compacting_scope))
        self.assertEqual(compacting_reply["type"], "protected_goal_objective", compacting_reply)
        self.assertEqual(compacting_reply["objective"], objective)

        self.server.compaction_release.set()
        self.assertTrue(self.server.room_response_seen.wait(7))
        compact = ProtectedHistoryTests.wait_event(self, journal, "compaction_completed")
        active = view.until("state", lambda envelope: envelope["state"]["active"] and
                            envelope["state"]["seq"] > compact["seq"])["state"]
        cut = self.watermark(active)
        scope = view.goal_scope(active)
        goal, = view.goal_page(scope)["goals"]
        self.assertEqual(scope["goal_set_revision"], created["seq"])

        def read(selection, bound=cut, setup=setup, field=None):
            return self.public_display(journal, setup, inputs, bound, goal_objective=selection,
                                       goal_field=field)

        selection = selected(goal, scope)
        ordinary = self.public_display(journal, setup, inputs, cut)
        self.assertEqual(ordinary["type"], "protected_public_page", ordinary)
        expected = read(selection)
        self.assertEqual(expected["type"], "protected_goal_objective", expected)
        self.assertEqual(expected["objective"], objective)
        self.assertEqual(expected.keys(), {"type", "session", "request", "page_watermark", "objective"})
        self.assertEqual(expected["page_watermark"], cut)
        self.assertEqual(read(selection, field="blocker")["type"], "coverage_hold")
        for key, changed in (("id", "f" * 32), ("status", "paused"), ("revision", goal["revision"] + 1),
                             ("goal_set_revision", created["seq"] - 1), ("parent", "e" * 32)):
            with self.subTest(field=key):
                self.assertEqual(read(dict(selection, **{key: changed}))["type"], "coverage_hold")
        self.assertEqual(read(selection, dict(cut, end=cut["end"] - 1))["type"], "coverage_hold")
        mixed = self.public_display(journal, setup, inputs, cut, goal_objective=selection, activity=True)
        self.assertEqual(mixed["type"], "coverage_hold")

        self.server.room_release.set()
        self.assertTrue(self.server.compacted_goal_work.wait(7))
        with closing(View(journal.parent)) as observer:
            work = observer.until("state")["state"]
            self.assertTrue(work["active"])
            self.assertGreater(work["goal_set_revision"], scope["goal_set_revision"])
            work_scope = observer.goal_scope(work)
            observed = observer.goal_page(work_scope)
            self.assertEqual(observed["status"], "ok", observed)
            work_goal, = observed["goals"]
        self.assertEqual(work_goal["revision"], goal["revision"])
        self.assertEqual(read(selected(work_goal, work_scope), self.watermark(work))["objective"],
                         objective)
        self.assertEqual(read(selection, self.watermark(work))["type"], "coverage_hold")
        self.server.compacted_goal_release.set()
        blocked = ProtectedHistoryTests.wait_event(self, journal, "goal_blocked")
        idle = view.until("state", lambda envelope: not envelope["state"]["active"] and
                          envelope["state"]["seq"] > blocked["seq"])["state"]

        revised = "Review the fixture test scripts as well."
        scope = view.goal_scope(idle)
        blocked_goal, = view.goal_page(scope)["goals"]
        blocked_selection, blocked_cut = selected(blocked_goal, scope), self.watermark(idle)
        for field in ("blocker", "wait_for"):
            field_page = read(blocked_selection, blocked_cut, field=field)
            self.assertEqual(field_page["type"], "protected_goal_field")
            self.assertEqual(field_page["value"],
                             blocked["data"]["reason" if field == "blocker" else field])
            self.assertEqual(set(field_page),
                             {"type", "session", "request", "page_watermark", "value"})
            self.assertEqual(field_page["request"]["goal_field"], field)
            self.assertEqual(field_page["page_watermark"], blocked_cut)
        self.assertEqual(read(blocked_selection, blocked_cut, field="objective")["type"],
                         "coverage_hold")
        self.assertEqual(read(blocked_selection, blocked_cut, field=1)["type"], "coverage_hold")
        self.assertEqual(read(dict(blocked_selection, revision=blocked_goal["revision"] + 1),
                              blocked_cut, field="wait_for")["type"], "coverage_hold")
        self.assertEqual(self.public_display(journal, setup, inputs, blocked_cut,
                                             goal_field="blocker")["type"], "coverage_hold")

        selectors = [dict(goal_objective=blocked_selection, goal_field=field)
                     for field in ("wait_for", "objective", "blocker")]
        identify = ProtectedHistoryTests.file_identity
        grouped = dict(watermark=blocked_cut, directory=identify(journal.parent),
                       journal=identify(journal), through=blocked_cut["seq"], before=0,
                       input_sha256=hashlib.sha256("".join(inputs).encode()).hexdigest(),
                       goal_fields=selectors)
        stepped = dict(setup, read_steps=1)
        ready, fields = self.public_display_exchange(journal, stepped, [grouped])
        self.assertEqual(ready, dict(type="display_ready", session=journal.parent.name,
                                     timer_wakes=1, read_steps=1))
        self.assertEqual(fields, dict(type="protected_goal_fields", session=journal.parent.name,
                                      request=grouped, page_watermark=blocked_cut,
                                      values=[blocked["data"]["wait_for"], objective,
                                              blocked["data"]["reason"]]))
        wrong = dict(goal_objective=dict(blocked_selection, revision=blocked_goal["revision"] + 1),
                     goal_field="blocker")
        for bad in ([selectors[0], wrong], [selectors[0], selectors[0]], [],
                    [dict(selectors[0], goal_field="unknown")]):
            _, denied = self.public_display_exchange(journal, stepped,
                                                      [dict(grouped, goal_fields=bad)])
            self.assertEqual(denied, dict(type="coverage_hold", reason="contradiction", rows=[]))
        _, denied = self.public_display_exchange(journal, setup, [grouped])
        self.assertEqual(denied, dict(type="error", code="invalid"))
        for invalid in (True, "1", 0):
            self.assertEqual(self.public_display_exchange(journal, dict(setup, read_steps=invalid),
                                                          []),
                             [dict(type="error", code="unavailable")])

        copied = self.root / "goal-index" / "state" / "sessions" / journal.parent.name
        copied.mkdir(mode=0o700, parents=True)
        for parent in (copied.parent, copied.parent.parent, copied.parent.parent.parent):
            parent.chmod(0o700)
        copied_journal = copied / "journal.bin"
        copied_index = copied / "history.idx"
        with journal.open("rb") as source:
            copied_journal.write_bytes(source.read(blocked_cut["end"]))
        copied_journal.chmod(0o600)
        copied_index.touch(mode=0o600)

        # A multi-record append adds a valid suffix to the exact blocked cut.
        banners = [{"type": "banner_updated", "data": {"text": f"fixture banner {i}"}}
                   for i in range(3)]
        appended = subprocess.run(
            [str(READER), "--append-pager-fixture", str(copied_journal), str(copied_index)],
            input=json.dumps(banners) + "\n", text=True, capture_output=True, check=True,
            timeout=5)
        later = json.loads(appended.stdout)
        self.assertEqual(later["seq"], blocked_cut["seq"] + len(banners))

        def verify_copied(bound):
            return self.public_display(copied_journal, setup, inputs, bound,
                                       goal_objective=blocked_selection, goal_field="blocker")

        for bound in (blocked_cut, later):
            verified = verify_copied(bound)
            self.assertEqual(verified["type"], "protected_goal_field")
            self.assertEqual(verified["value"], blocked["data"]["reason"])
            self.assertEqual(verified["page_watermark"], bound)

        valid_index = copied_index.read_bytes()
        # The private index starts with a 112-byte header and two 96-byte
        # leaves followed by their first 32-byte parent.
        for label, offset in (("entry", 112), ("parent", 112 + 2 * 96)):
            with self.subTest(index=label):
                damaged = bytearray(valid_index)
                damaged[offset] ^= 1
                copied_index.write_bytes(damaged)
                self.assertEqual(verify_copied(blocked_cut)["type"], "coverage_hold")
        copied_index.write_bytes(valid_index[:112])
        self.assertEqual(verify_copied(blocked_cut)["type"], "coverage_hold")
        copied_index.write_bytes(valid_index)
        self.assertEqual(verify_copied(blocked_cut)["type"], "protected_goal_field")

        # Replay the verified prefix with the old typed blocker event, which
        # had no wait_for field. The reader must prove and return explicit null.
        old_blocker = {key: value for key, value in blocked["data"].items() if key != "wait_for"}
        old_blocker["reason"] = "x" * (16 * 1024 + 1)
        start = next(start for start, _, batch in journal_frames(journal)
                     if int.from_bytes(batch[24:32], "little") == blocked["seq"])
        copied = self.root / "legacy-goal" / "state" / "sessions" / journal.parent.name
        copied.mkdir(mode=0o700, parents=True)
        for parent in (copied.parent, copied.parent.parent):
            parent.chmod(0o700)
        legacy = copied / "journal.bin"
        with journal.open("rb") as source:
            legacy.write_bytes(source.read(start))
        legacy.chmod(0o600)
        index = copied / "history.idx"
        index.touch(mode=0o600)
        appended = subprocess.run(
            [str(READER), "--append-pager-fixture", str(legacy), str(index)],
            input=json.dumps([{"type": "goal_blocked", "data": old_blocker}]) + "\n",
            text=True, capture_output=True, check=True, timeout=5)
        legacy_cut = json.loads(appended.stdout)
        legacy_selection = dict(blocked_selection, goal_set_revision=legacy_cut["seq"])
        legacy_wait = self.public_display(legacy, setup, inputs, legacy_cut,
            goal_objective=legacy_selection, goal_field="wait_for")
        self.assertEqual(legacy_wait["type"], "protected_goal_field")
        self.assertIsNone(legacy_wait["value"])
        self.assertEqual(self.public_display(legacy, setup, inputs, legacy_cut,
            goal_objective=legacy_selection, goal_field="blocker")["type"], "coverage_hold")

        # Withdraw the sampled gateway credential after setup on the same
        # child. A valid selected field still requires the final source check.
        root = journal.parents[3]
        gateway = root / "key"
        with subprocess.Popen(
            [str(self.display_reader), "--internal-history-v1", str(root / "state"),
             journal.parent.name, "display"], cwd=root, env={"HOME": str(root)}, text=True,
            stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
        ) as helper:
            try:
                helper.stdin.write(json.dumps(setup) + "\n")
                helper.stdin.flush()
                self.assertTrue(select.select([helper.stdout], [], [], 5)[0])
                self.assertEqual(json.loads(helper.stdout.readline())["type"], "display_ready")
                gateway.write_text(RENEWED_KEY + "\n")
                withdrawn, diagnostic = helper.communicate(
                    json.dumps(field_page["request"]) + "\n", timeout=5)
                self.assertEqual(helper.returncode, 0)
                self.assertEqual(json.loads(withdrawn)["type"], "coverage_hold")
                self.assert_masked(withdrawn + diagnostic)
            finally:
                if helper.poll() is None:
                    helper.kill()
                gateway.write_text(GATEWAY_KEY + "\n")

        op = uuid.uuid4().hex
        view.send(type="goal_mutate", action="edit", id=op, goal_id=goal["id"], objective=revised,
                  generation=view.generation, policy_generation=1, **scope)
        edited = view.result(op)
        self.assertEqual(edited["status"], "committed", edited)
        edited_state = view.until("state", lambda envelope:
            envelope["state"]["goal_set_revision"] == edited["seq"])["state"]
        edited_scope = view.goal_scope(edited_state)
        edited_goal, = view.goal_page(edited_scope)["goals"]
        self.assertGreater(edited_goal["revision"], goal["revision"])
        setup = self.public_display_setup(journal, receipt["seq"])
        self.assertEqual(read(selected(edited_goal, edited_scope), self.watermark(edited_state), setup)["objective"],
                         revised)
        self.assertEqual(read(selection, self.watermark(edited_state), setup)["type"], "coverage_hold")

        replaced_text = "fixture-result-objective"
        view.close()
        terminal = ProtectedHistoryTests.managed_attach(self, journal.parents[3] / "frozen.ini", journal)
        terminal.until("›".encode(), 8)
        os.write(terminal.master, f"/goal set {goal['id']} {replaced_text}\r".encode())
        replacement = ProtectedHistoryTests.wait_event(self, journal, "goal_replaced")
        with closing(View(journal.parent)) as observer:
            final = observer.until("state")["state"]
            self.assertGreaterEqual(final["goal_set_revision"], replacement["seq"])
            final_scope = observer.goal_scope(final)
            old, successor = observer.goal_page(final_scope)["goals"]
        self.assertEqual((old["status"], old["replaced_by"], successor["parent"]),
                         ("replaced", successor["id"], old["id"]))
        self.assertEqual(read(selected(old, final_scope), self.watermark(final), setup)["objective"], revised)
        successor_selection, latest = selected(successor, final_scope), self.watermark(final)
        self.assertEqual(read(successor_selection, latest, setup)["objective"], replaced_text)
        self.assertEqual(read(selected(old, final_scope), latest, setup, field="blocker")["type"],
                         "coverage_hold")
        # Replacement keeps the blocked status and its native waiting reason.
        successor_wait = read(successor_selection, latest, setup, field="wait_for")
        self.assertEqual(successor_wait["type"], "protected_goal_field")
        self.assertEqual(successor_wait["value"], blocked["data"]["wait_for"])

        gateway = journal.parents[3] / "key"
        gateway.write_text(replaced_text + "\n")
        try:
            masked = read(successor_selection, latest, setup)
            self.assertEqual(masked["type"], "coverage_hold")
            self.assertNotIn(replaced_text, json.dumps(masked))
        finally:
            gateway.write_text(GATEWAY_KEY + "\n")
        self.assertEqual(read(successor_selection, latest, setup)["objective"], replaced_text)
        self.write_credential(7200, access=replaced_text)
        try:
            masked_setup = self.public_display_setup(journal, receipt["seq"])
            masked = read(successor_selection, latest, masked_setup)
            self.assertEqual(masked["type"], "coverage_hold")
            self.assertNotIn(replaced_text, json.dumps(masked))
        finally:
            self.write_credential(7200)
        restored = self.public_display_setup(journal, receipt["seq"])
        self.assertEqual(read(successor_selection, latest, restored)["objective"], replaced_text)
        terminal.close()
        command(self, lead, RELEASE, HOST, 0, RELEASED)
        command(self, peer, RELEASE, CLIENT, 0, RELEASED)

    def test_compacted_room_reads_the_same_public_stream_at_the_active_cut(self):
        self.server.display_compaction = True
        self.server.gateway_release.clear()
        self.server.room_release = threading.Event()
        self.addCleanup(self.server.room_release.set)
        endpoint = b"team/0123456789abcdef0123456789abcdef".ljust(256, b"\0")
        with patch("test_managed_team_irc.ENDPOINT", endpoint):
            lead, peer, initial, route = self.start_team()
        view, journal, *_ = lead
        peer_view = peer[0]
        peer_route = self.joined_room(peer)
        setup = dict(self.public_display_setup(journal, initial),
                     room=dict(instance=view.capabilities["instance"], route=route))
        inputs = [f"{initial}:{hashlib.sha256(lead[6].encode()).hexdigest()}\n"]

        def journal_chat(marker, kind="channel"):
            deadline = time.monotonic() + 6
            while time.monotonic() < deadline:
                for row in read_events(journal):
                    data = row["data"]
                    routing = data.get("routing", {})
                    if (row["type"] == "irc_event_v2" and
                            routing.get("conversation_kind") == kind and
                            routing.get("direction") == "incoming" and
                            marker in data.get("text", "")):
                        return row["seq"]
                time.sleep(.02)
            self.fail(f"missing synthetic {kind} event {marker}")

        def state_at(seq, active):
            return view.until("state", lambda row: row["state"]["seq"] >= seq and
                              bool(row["state"]["active"]) == active)["state"]

        self.assertTrue(self.server.gateway_seen.wait(7))
        self.send_room(peer, f"earlier room marker {CODEX_KEY}", peer_route)
        self.send_room(peer, f"@lead compacted room marker {GATEWAY_KEY}", peer_route)
        first = journal_chat("earlier room marker")
        second = journal_chat("compacted room marker")
        self.assertLess(first, second)
        opened = peer_view.result(peer_view.command("/query operator_lead"))
        self.assertEqual(opened["status"], "completed")
        private = peer_view.result(peer_view.submit("sender-private query marker",
                                                   route=opened["selection"]))
        self.assertEqual(private["status"], "committed")
        journal_chat("sender-private query marker", kind="query")
        self.server.gateway_release.set()

        self.assertTrue(self.server.compaction_seen.wait(10))
        compact = ProtectedHistoryTests.wait_event(self, journal, "compaction_started")
        uncompacted = self.watermark(state_at(compact["seq"], True))
        self.server.compaction_release.set()
        self.assertTrue(self.server.room_response_seen.wait(10))
        completed = ProtectedHistoryTests.wait_event(self, journal, "compaction_completed")
        self.send_room(peer, "late room marker", peer_route)
        late = journal_chat("late room marker")
        self.assertLess(completed["seq"], late)
        active = state_at(late, True)
        cut = self.watermark(active)
        view.send(type="irc_read", **self.chat_scope(view, active, route))
        self.assertEqual(view.until("irc_read"), {"type": "irc_read", "status": "unavailable"})

        calls = len(self.server.calls)
        original = journal.read_bytes()
        page = self.public_display(journal, setup, inputs, cut)
        self.assertEqual(page["type"], "irc_read")
        self.assertEqual(self.public_display(journal, dict(setup, read_steps=1), inputs, cut),
                         page)
        self.assertEqual(set(page), {"type", "status", "session", "instance", "watermark",
                                     "route", "rows", "next_before", "more"})
        self.assertEqual((page["status"], page["session"], page["instance"], page["watermark"],
                          page["route"]), ("ok", journal.parent.name, setup["room"]["instance"],
                                            cut, route))
        rows = [row for row in page["rows"] if row["kind"] in ("message", "notice")]
        self.assertEqual([row["seq"] for row in rows], [first, second])
        self.assertEqual([row["text"] for row in rows], [
            "earlier room marker <redacted:secret>",
            "@lead compacted room marker <redacted:secret>",
        ])
        self.assertEqual({row["nick"] for row in rows}, {"operator_peer"})
        self.assertEqual(len({(row["stream"], row["sequence"]) for row in rows}), 2)
        self.assertNotIn("sender-private query marker", json.dumps(page))
        older = self.public_display(journal, setup, inputs, cut, before=second)
        self.assertEqual(older["watermark"], cut)
        self.assertEqual(self.public_display(journal, dict(setup, read_steps=1), inputs, cut,
                                             before=second), older)
        self.assertEqual([row for row in older["rows"] if row["kind"] == "message"], rows[:1])
        self.assertEqual(self.public_display(journal, setup, inputs, uncompacted)["type"],
                         "coverage_hold")
        self.assertEqual(self.public_display(journal, setup, ["wrong digest"], cut)["type"],
                         "coverage_hold")
        self.assertEqual(self.public_display(journal, setup, inputs, cut, frozen=uncompacted,
                                             before=second)["type"], "coverage_hold")
        wrong = dict(setup, room=dict(setup["room"], route=dict(route, identity="agent")))
        self.assertEqual(self.public_display(journal, wrong, inputs, cut),
                         {"type": "error", "code": "unavailable"})
        crossed_route = dict(route, endpoint="team/" + "f" * 32)
        crossed = dict(setup, room=dict(setup["room"], route=crossed_route))
        self.assertEqual(self.public_display(journal, crossed, inputs, cut)["type"], "coverage_hold")
        self.assertEqual(len(self.server.calls), calls)
        self.assertEqual(journal.read_bytes(), original)

        self.server.room_release.set()
        terminal = ProtectedHistoryTests.wait_event(self, journal, "turn_completed")
        idle = state_at(terminal["seq"], False)
        closed = self.public_display(journal, setup, inputs, self.watermark(idle))
        self.assertEqual([row["seq"] for row in closed["rows"] if row["kind"] == "message"],
                         [first, second, late])
        self.assertNotIn("Public final", json.dumps(closed))

    def test_room_reads_after_compaction_of_prior_history(self):
        wait_event = ProtectedHistoryTests.wait_event
        self.server.display_compaction = True
        self.server.room_prior_compaction = True
        self.server.extra_compact_responses = (2,)
        self.server.compaction_release.set()
        endpoint = b"team/0123456789abcdef0123456789abcdef".ljust(256, b"\0")
        with patch("test_managed_team_irc.ENDPOINT", endpoint):
            lead, peer, initial, route = self.start_team()
        view, journal, *_ = lead
        peer_view = peer[0]
        peer_route = self.joined_room(peer)
        setup = dict(self.public_display_setup(journal, initial),
                     room=dict(instance=view.capabilities["instance"], route=route))
        inputs = [f"{initial}:{digest(lead[6])}\n"]

        def state_at(seq, active):
            return view.until("state", lambda row: row["state"]["seq"] >= seq and
                              row["state"]["active"] == active)["state"]

        def chat(marker, *, kind="channel"):
            deadline = time.monotonic() + 6
            while time.monotonic() < deadline:
                for row in read_events(journal):
                    data = row["data"]
                    routing = data.get("routing", {})
                    if (row["type"] == "irc_event_v2" and routing.get("direction") == "incoming" and
                            routing.get("conversation_kind") == kind and marker in data.get("text", "")):
                        return row["seq"]
                time.sleep(.02)
            self.fail(f"missing synthetic Room {kind} event")

        first_turn = wait_event(self, journal, "turn_completed", initial)
        self.send_room(peer, f"earlier room marker {CODEX_KEY}", peer_route)
        earlier = chat("earlier room marker")
        no_summary = self.watermark(state_at(max(first_turn["seq"], earlier), False))
        self.assertEqual(self.public_display(journal, setup, inputs, no_summary,
                                             timer_wakes=True)["type"], "coverage_hold")
        compact_request = view.command("/compact")
        completion = wait_event(self, journal, "compaction_completed", no_summary["seq"])
        self.assertEqual(view.result(compact_request)["status"], "completed")
        transfer = self.role_snapshot(lead, read_boundary(journal),
                                      {"initial": {"seq": initial, "id": lead[5]}},
                                      setup=self.public_display_setup(journal, initial),
                                      inputs=inputs)
        self.assertEqual(transfer["type"], "coverage_hold")
        self.send_room(peer, f"later room marker {GATEWAY_KEY}", peer_route)
        later = chat("later room marker")
        opened = peer_view.result(peer_view.command("/query operator_lead"))
        private = peer_view.result(peer_view.submit("sender-private query marker",
                                                   route=opened["selection"]))
        self.assertEqual(private["status"], "committed")
        private_seq = chat("sender-private query marker", kind="query")
        state_at(max(later, private_seq), False)
        bound = read_boundary(journal)

        self.server.room_release = threading.Event()
        self.addCleanup(self.server.room_release.set)
        request = view.direct_request("Second synthetic Room turn", bound)
        view.send(**request)
        direct = view.result(request["id"])
        self.assertEqual((direct["status"], direct["event"]), ("committed", "input_received"))
        inputs.append(f"{direct['seq']}:{bound['end']}:{bound['sha256']}:{digest(request['text'])}\n")
        turn = wait_event(self, journal, "turn_started", direct["seq"])
        interrupted = wait_event(self, journal, "compaction_interrupted", turn["seq"])
        self.assertTrue(self.server.room_response_seen.wait(7))
        events = read_events(journal)
        starts = {row["data"]["compact_id"]: row for row in events
                  if row["type"] == "compaction_started"}
        self.assertLess(starts[completion["data"]["compact_id"]]["data"]["source_seq"], turn["seq"])
        self.assertGreaterEqual(
            starts[interrupted["data"]["compact_id"]]["data"]["source_seq"], turn["seq"])
        self.assertEqual([row["seq"] for row in events if row["type"] == "compaction_completed"],
                         [completion["seq"]])

        self.send_room(peer, "unpublished room marker", peer_route)
        late = chat("unpublished room marker")
        active = self.watermark(state_at(late, True))
        newest = self.public_display(journal, setup, inputs, active)
        self.assertEqual(newest["type"], "irc_read")
        rows = [row for row in newest["rows"] if row["kind"] == "message"]
        self.assertEqual([row["seq"] for row in rows], [earlier, later])
        self.assertEqual([row["text"] for row in rows], [
            "earlier room marker <redacted:secret>", "later room marker <redacted:secret>"])
        self.assertNotIn("sender-private query marker", json.dumps(newest))
        self.assertNotIn("Public commentary", json.dumps(newest))
        older = self.public_display(journal, setup, inputs, active, before=later)
        self.assertEqual([row for row in older["rows"] if row["kind"] == "message"], rows[:1])
        self.assertEqual(self.public_display(journal, setup, inputs[:-1], active)["type"],
                         "coverage_hold")
        crossed = dict(setup, room=dict(setup["room"], route=dict(route, endpoint="team/" + "f" * 32)))
        self.assertEqual(self.public_display(journal, crossed, inputs, active)["type"],
                         "coverage_hold")

        self.server.room_release.set()
        terminal = wait_event(self, journal, "turn_completed", turn["seq"])
        closed_bound = self.watermark(state_at(terminal["seq"], False))
        closed = self.public_display(journal, setup, inputs, closed_bound)
        self.assertEqual([row["seq"] for row in closed["rows"] if row["kind"] == "message"],
                         [earlier, later, late])
        self.assert_one_shot_room_deduplicates_evicted_keys(journal, setup, inputs, closed_bound,
                                                           earlier)

    def assert_one_shot_room_deduplicates_evicted_keys(self, journal, setup, inputs, bound, earlier):
        template = next(row["data"] for row in read_events(journal) if row["seq"] == earlier)

        def chat(stream, number):
            return {"type": "irc_event_v2", "data": dict(template, stream=stream, sequence=number)}

        stream_a, stream_b = "a" * 32, "b" * 32
        first = [chat(stream_a, 1), chat(stream_b, 1)]
        # Move both keys beyond the pending and visible row windows.
        unique = first + [chat(stream_a, number) for number in range(2, 242)]
        records = unique + first * 16
        copy = self.root / "room-eviction" / "state" / "sessions" / journal.parent.name
        copy.mkdir(mode=0o700, parents=True)
        for directory in copy.parents[:3]:
            directory.chmod(0o700)
        copied_journal = copy / journal.name
        with journal.open("rb") as source:
            copied_journal.write_bytes(source.read(bound["end"]))
        copied_journal.chmod(0o600)
        index = copy / "history.idx"
        index.touch(mode=0o600)
        appended = subprocess.run(
            [str(READER), "--append-pager-fixture", str(copied_journal), str(index)],
            input="".join(json.dumps(records[i:i + 8]) + "\n" for i in range(0, len(records), 8)),
            text=True, capture_output=True, check=True, timeout=5)
        cut = json.loads(appended.stdout.splitlines()[-1])

        identify = ProtectedHistoryTests.file_identity
        request = dict(watermark=cut, directory=identify(copy), journal=identify(copied_journal),
                       through=cut["seq"], before=0, input_sha256=digest("".join(inputs)))
        read_costs = []
        with self.public_display_connection(copied_journal, setup, read_costs=read_costs) as (ready, read):
            self.assertEqual(ready["type"], "display_ready")
            self.assertNotIn("read_steps", ready)
            older = read(dict(request, before=bound["seq"] + len(unique) + 1))
            newest = read(request)
        self.assertEqual(older["type"], "irc_read")
        last_unique = bound["seq"] + len(unique)
        self.assertEqual([row["seq"] for row in older["rows"]],
                         list(range(last_unique - 99, last_unique + 1)))
        self.assertEqual(newest, older)
        # Both requests verify the same cut. Visiting the duplicate suffix
        # must not reread the earlier journal once per evicted key.
        _, older_cost, newest_cost = read_costs
        self.assertLess(newest_cost, 2 * older_cost, "one-shot Room reread the evicted keys' prefix")

    def test_room_reads_after_native_timer_wake(self):
        self.assert_room_reads_after_native_timer_wake(compacted=True)

    def test_uncompacted_room_reads_after_native_timer_wake(self):
        self.assert_room_reads_after_native_timer_wake(compacted=False)

    def assert_room_reads_after_native_timer_wake(self, *, compacted):
        wait_event = ProtectedHistoryTests.wait_event
        self.server.display_compaction = compacted
        self.server.room_prior_compaction = compacted
        self.server.extra_compact_responses = (2,) if compacted else ()
        if not compacted:
            # Keep the initial turn on the gateway without triggering compaction.
            self.server.page_budget_body = response()
        self.server.compaction_release.set()
        endpoint = b"team/0123456789abcdef0123456789abcdef".ljust(256, b"\0")
        with patch("test_managed_team_irc.ENDPOINT", endpoint):
            lead, peer, initial, route = self.start_team()
        view, journal, *_ = lead
        peer_route = self.joined_room(peer)
        setup = dict(self.public_display_setup(journal, initial),
                     room=dict(instance=view.capabilities["instance"], route=route))
        inputs = [f"{initial}:{digest(lead[6])}\n"]
        timer_text = "operator_peer"

        def idle_after(seq):
            return self.watermark(view.until("state", lambda envelope:
                not envelope["state"]["active"] and envelope["state"]["seq"] >= seq)["state"])

        def room_row(marker):
            deadline = time.monotonic() + 6
            while time.monotonic() < deadline:
                for event in read_events(journal):
                    data = event["data"]
                    route = data.get("routing", {})
                    if (event["type"] == "irc_event_v2" and route.get("direction") == "incoming" and
                            route.get("conversation_kind") == "channel" and marker in data.get("text", "")):
                        return event["seq"]
                time.sleep(.02)
            self.fail(f"missing synthetic Room marker {marker}")

        first = wait_event(self, journal, "turn_completed", initial)
        idle_after(first["seq"])
        self.send_room(peer, f"before timer {timer_text} {CODEX_KEY}", peer_route)
        early = room_row("before timer")
        no_summary = idle_after(early)
        for timer_wakes in (False, True):
            self.assertEqual(self.public_display(journal, setup, inputs, no_summary,
                                                 timer_wakes=timer_wakes)["type"], "coverage_hold")
        bound = no_summary
        if compacted:
            command = view.command("/compact")
            summary = wait_event(self, journal, "compaction_completed", early)
            self.assertEqual(view.result(command)["status"], "completed")
            bound = idle_after(summary["seq"])
        else:
            # The first armed cut must qualify on a recurring record alone.
            self.server.timer_steps = [
                {"delay_ms": 60000, "text": "superseded fixture timer", "recurring": True},
            ]
        with self.server.lock:
            self.server.timer_start = sum(path == GATEWAY_PATH for path, _ in self.server.calls)
            self.server.timer_text = timer_text
        request = view.direct_request("Schedule the fixture timer", bound)
        view.send(**request)
        direct = view.result(request["id"])
        self.assertEqual((direct["status"], direct["event"]), ("committed", "input_received"))
        inputs.append(f"{direct['seq']}:{bound['end']}:{bound['sha256']}:{digest(request['text'])}\n")
        scheduled_turn = wait_event(self, journal, "turn_completed", direct["seq"])
        wake = wait_event(self, journal, "input_received", scheduled_turn["seq"])
        timer_turn = wait_event(self, journal, "turn_started", wake["seq"])
        terminal = wait_event(self, journal, "turn_completed", timer_turn["seq"])
        self.assertEqual((wake["data"]["origin"], wake["data"]["next_due_ms"],
                          timer_turn["data"]["input_kind"]), ("timer", 0, "timer"))
        schedule = [row for row in read_events(journal) if row["type"] == "timer_scheduled"]
        self.assertEqual([row["data"]["timer_id"] for row in schedule], [wake["data"]["timer_id"]] * 2)
        self.assertLess(early, schedule[0]["seq"])
        idle_after(terminal["seq"])
        if not compacted:
            self.assertFalse(any(row["type"].startswith("compaction_") for row in read_events(journal)))
            self.assertEqual(schedule[0]["data"]["interval_ms"], 60000)
            self.assertNotIn("interval_ms", schedule[1]["data"])

            def cut_after(seq):
                end, next_batch = next((start, batch) for start, _, batch in journal_frames(journal)
                                       if int.from_bytes(batch[24:32], "little") == seq + 1)
                return dict(seq=seq, end=end, sha256=next_batch[40:72].hex())

            for seq in (schedule[0]["seq"], scheduled_turn["seq"]):
                with self.subTest(armed=seq):
                    armed = cut_after(seq)
                    page = self.public_display(journal, setup, inputs, armed, timer_wakes=True)
                    self.assertEqual((page["type"], page.get("watermark")), ("irc_read", armed))
                    self.assertTrue(all(row["seq"] <= seq for row in page["rows"]))
            pending = cut_after(wake["seq"])
            self.assertEqual(self.public_display(journal, setup, inputs, pending, timer_wakes=True)["type"],
                             "coverage_hold")
        self.send_room(peer, f"after timer {timer_text} {GATEWAY_KEY}", peer_route)
        late = room_row("after timer")
        tip = idle_after(late)
        active = view.states[-1]
        self.assertEqual(self.watermark(active), tip)
        view.send(type="irc_read", **self.chat_scope(view, active, route))
        self.assertEqual(view.until("irc_read"), {"type": "irc_read", "status": "unavailable"})

        original = journal.read_bytes()
        calls = len(self.server.calls)
        page = self.public_display(journal, setup, inputs, tip, timer_wakes=True)
        self.assertEqual(page["type"], "irc_read")
        self.assertEqual(set(page), {"type", "status", "session", "instance", "watermark",
                                     "route", "rows", "next_before", "more"})
        self.assertEqual((page["status"], page["watermark"], page["route"]), ("ok", tip, route))
        if not compacted:
            stepped = self.public_display(journal, dict(setup, read_steps=1), inputs, tip,
                                          timer_wakes=True)
            self.assertEqual(stepped, page)
        rows = [row for row in page["rows"] if row["kind"] == "message"]
        self.assertEqual([row["seq"] for row in rows], [early, late])
        self.assertEqual([row["text"] for row in rows], [
            "before timer <redacted:secret> <redacted:secret>",
            "after timer <redacted:secret> <redacted:secret>"])
        self.assertEqual([row["nick"] for row in rows], ["<redacted:secret>"] * 2)
        older = self.public_display(journal, setup, inputs, tip, before=late, timer_wakes=True)
        self.assertEqual(older["watermark"], tip)
        self.assertEqual([row for row in older["rows"] if row["kind"] == "message"], rows[:1])
        for reply in (page, older):
            self.assertNotIn(timer_text, json.dumps(reply))
            self.assertNotIn(wake["data"]["timer_id"], json.dumps(reply))
            self.assertNotIn("Timer reply echoes", json.dumps(reply))
        for options in ({}, {"timer_wakes": 2}, {"future_timer": True},
                        {"timer_wakes": True, "future_timer": True}):
            self.assertEqual(self.public_display(journal, setup, inputs, tip, **options)["type"],
                             "coverage_hold")
        self.assertEqual(self.public_display(journal, setup, inputs[:-1], tip, timer_wakes=True)["type"],
                         "coverage_hold")
        crossed = dict(setup, room=dict(setup["room"], route=dict(route, endpoint="team/" + "f" * 32)))
        self.assertEqual(self.public_display(journal, crossed, inputs, tip, timer_wakes=True)["type"],
                         "coverage_hold")

        copy = self.root / "invalid-wake" / "state" / "sessions" / journal.parent.name
        copy.mkdir(mode=0o700, parents=True)
        for directory in (copy.parent, copy.parent.parent):
            directory.chmod(0o700)
        copied_journal = copy / journal.name
        copied_index = copy / "history.idx"
        shutil.copy2(journal, copied_journal)
        shutil.copy2(journal.with_name("history.idx"), copied_index)
        self.assertEqual(read_boundary(copied_journal), tip)
        self.assertEqual(self.public_display(copied_journal, setup, inputs, tip,
                                             timer_wakes=True)["type"], "irc_read")
        # A second wake has no armed schedule to consume.
        appended = subprocess.run(
            [str(READER), "--append-pager-fixture", str(copied_journal), str(copied_index)],
            input=json.dumps([{"type": wake["type"], "data": wake["data"]}]) + "\n",
            text=True, capture_output=True, check=True, timeout=5)
        invalid = json.loads(appended.stdout)
        self.assertEqual(self.public_display(copied_journal, setup, inputs, invalid,
                                             timer_wakes=True)["type"], "coverage_hold")
        self.assertEqual(journal.read_bytes(), original)
        self.assertEqual(len(self.server.calls), calls)

    def test_public_display_checks_steering_after_a_compacted_turn(self):
        self.server.display_compaction = True
        self.server.steered_followup = True
        self.server.gateway_release.clear()
        self.server.compaction_release.set()
        endpoint = b"team/0123456789abcdef0123456789abcdef".ljust(256, b"\0")
        with patch("test_managed_team_irc.ENDPOINT", endpoint):
            lead, peer, initial, route = self.start_team()
        view, journal, *_ = lead
        setup = self.public_display_setup(journal, initial)
        inputs = [f"{initial}:{hashlib.sha256(lead[6].encode()).hexdigest()}\n"]

        self.assertTrue(self.server.gateway_seen.wait(7))
        self.send_room(peer, "@lead prior fixture channel update", self.joined_room(peer))
        self.server.gateway_release.set()
        close = ProtectedHistoryTests.wait_event(self, journal, "turn_completed")
        first_compact = ProtectedHistoryTests.wait_event(self, journal, "compaction_completed")
        self.assertLess(first_compact["seq"], close["seq"])
        view.until("state", lambda row: not row["state"]["active"] and
                   row["state"]["seq"] >= close["seq"])
        first = read_boundary(journal)
        original = self.public_display(journal, setup, inputs, first)
        self.assertEqual(original["type"], "protected_public_page")
        self.assertIsNotNone(original["final_id"])

        self.server.compaction_seen.clear()
        self.server.compaction_release.clear()
        self.server.room_release = threading.Event()
        self.addCleanup(self.server.room_release.set)
        self.addCleanup(self.server.compaction_release.set)
        plain = f"Second fixture prompt {GATEWAY_KEY}"
        send = view.direct_request(plain, first)
        view.send(**send)
        accepted = view.result(send["id"])
        self.assertEqual(accepted["status"], "committed", accepted)
        seq = accepted["seq"]
        digest = hashlib.sha256(plain.encode()).hexdigest()
        inputs.append(f"{seq}:{first['end']}:{first['sha256']}:{digest}\n")
        self.assertTrue(self.server.room_response_seen.wait(7))
        state = view.until("state", lambda row: row["state"]["active"] and
                           row["state"]["seq"] > seq)["state"]
        before = self.public_display(journal, setup, inputs, self.watermark(state))
        self.assertEqual(before["type"], "protected_public_page", before)
        self.assertEqual(self.display_messages(before)[:-1], self.display_messages(original))
        self.assertEqual(before["rows"][-1]["text"], "Second fixture prompt <redacted:secret>")

        steer = dict(type="steer", id=uuid.uuid4().hex, turn_id=state["active_turn_id"],
                     generation=view.generation, text=f"//fixture steering {CODEX_KEY}")
        view.send(**steer)
        receipt = view.result(steer["id"])
        self.assertEqual((receipt["status"], receipt["event"], receipt["turn_id"]),
                         ("committed", "steering_added", steer["turn_id"]))
        steered = read_boundary(journal)
        digest = hashlib.sha256(steer["text"][1:].encode()).hexdigest()
        line = f"steer:{receipt['seq']}:{steer['turn_id']}:{steer['id']}:{digest}\n"
        room = dict(setup, room=dict(instance=view.capabilities["instance"], route=route))
        for lane in (setup, room):
            for bad in (inputs, inputs + [line.replace(digest, "0" * 64)],
                        inputs + [line.replace(steer["turn_id"], "f" * 32)], inputs + [line, line]):
                self.assertEqual(self.public_display(journal, lane, bad, steered)["type"],
                                 "coverage_hold")
        inputs.append(line)
        active = self.public_display(journal, setup, inputs, steered)
        self.assertEqual(active["type"], "protected_public_page", active)
        self.assertEqual(self.display_messages(active)[:-1], self.display_messages(before))
        self.assertEqual(active["rows"][-1]["id"], f"event/{receipt['seq']}/steering_added")
        self.assertEqual(active["rows"][-1]["text"], "/fixture steering <redacted:secret>")
        self.assert_turn_timing(journal, active)
        self.assertEqual(active["final_id"], original["final_id"])
        self.assertEqual(self.public_display(journal, room, inputs, steered)["type"], "irc_read")

        self.server.room_release.set()
        try:
            self.assertTrue(self.server.compaction_seen.wait(10))
            compact = ProtectedHistoryTests.wait_event(self, journal, "compaction_started",
                                                       after=first_compact["seq"])
            events = read_events(journal)
            interrupted = next(row for row in events if row["type"] == "response_interrupted" and
                               row["seq"] > receipt["seq"])
            arrived = next(row for row in events if row["type"] == "response_completed" and
                           row["seq"] > interrupted["seq"])
            self.assertLess(interrupted["seq"], arrived["seq"])
            self.assertLess(arrived["seq"], compact["seq"])
            self.assertEqual(compact["data"]["predecessor_compact_id"],
                             first_compact["data"]["compact_id"])
            during = self.public_display(journal, setup, inputs, read_boundary(journal))
            self.assertEqual(during["type"], "protected_public_page", during)
            active_messages = self.display_messages(active)
            self.assertEqual(self.display_messages(during)[:len(active_messages)], active_messages)
        finally:
            self.server.compaction_release.set()

        terminal = ProtectedHistoryTests.wait_event(self, journal, "turn_completed",
                                                    after=receipt["seq"])
        view.until("state", lambda row: not row["state"]["active"] and
                   row["state"]["seq"] >= terminal["seq"])
        bound = read_boundary(journal)
        closed = self.public_display(journal, setup, inputs, bound)
        self.assertEqual(closed["type"], "protected_public_page", closed)
        self.assertEqual(self.display_messages(closed)[:-1], self.display_messages(during))
        self.assertEqual(closed["final_id"], closed["rows"][-1]["id"])
        self.assert_turn_timing(journal, closed, "turn_completed")
        older = self.public_display(journal, setup, inputs, bound, frozen=steered,
                                    before=receipt["seq"])
        self.assertEqual(older["rows"], before["rows"])
        public_room = self.public_display(journal, room, inputs, bound)
        self.assertEqual(public_room["type"], "irc_read", public_room)
        channel, = [row for row in public_room["rows"]
                    if row["text"] == "@lead prior fixture channel update"]
        older_room = self.public_display(journal, room, inputs, bound, before=channel["seq"])
        self.assertEqual(older_room["type"], "irc_read", older_room)
        self.assertEqual(older_room["watermark"], bound)
        self.assertTrue(all(row["seq"] < channel["seq"] for row in older_room["rows"]))
        self.assertNotIn("/fixture steering", json.dumps(public_room))
        strict = self.protected(lead, bound, {"initial": {"seq": initial, "id": lead[5]}})
        self.assertEqual(strict["type"], "protected_turns_page")
        self.assertEqual(strict["page_watermark"], bound)

    def role_snapshot(self, owner, bound, anchor, *, setup=None, inputs=()):
        view, journal, *_ = owner
        identify = ProtectedHistoryTests.file_identity
        request = dict(snapshot=3, instance=view.capabilities["instance"], watermark=bound,
                       directory=identify(journal.parent), journal=identify(journal), **anchor)
        mode = "display" if setup else "protected"
        frames = []
        if setup:
            frames.append(setup)
            request["input_sha256"] = hashlib.sha256("".join(inputs).encode()).hexdigest()
        frames.append(request)
        root = journal.parents[3]
        reader = self.display_reader if setup else BINARY
        helper = subprocess.run(
            [str(reader), "--internal-history-v1", str(root / "state"), journal.parent.name, mode],
            input="".join(json.dumps(frame) + "\n" for frame in frames).encode(),
            capture_output=True, timeout=10, cwd=root, env={"HOME": str(root)})
        self.assertEqual(helper.returncode, 0)
        self.assert_masked(helper.stdout.decode())
        frames = [json.loads(line) for line in helper.stdout.splitlines()]
        unavailable = {"type": "error", "code": "unavailable"}
        if setup and frames == [unavailable]:
            return unavailable
        ready, snapshot = frames
        expected = {"type": f"{mode}_ready", "session": journal.parent.name}
        if setup and "startup" not in setup:
            expected["timer_wakes"] = 1
        self.assertEqual(ready, expected)
        if snapshot["type"] == "protected_role_snapshot":
            self.assertEqual(set(snapshot), {"type", "session", "request", "rows"})
            self.assertEqual((snapshot["session"], snapshot["request"]),
                             (journal.parent.name, request))
        return snapshot

    def test_role_snapshot_strict_ready_direct(self):
        self.server.direct = True
        self.server.snapshot_final = "Direct fixture answer."
        solo = self.owner("solo", direct=True, irc_v2=False, prompt="Direct operator prompt.")
        view = solo[0]
        receipt = view.result(view.submit(solo[6], request=solo[5]))
        self.assertEqual(receipt["status"], "committed")
        tail = view.until("state", lambda envelope:
            not envelope["state"]["active"] and
            envelope["state"].get("last_completed_response", {}).get("seq", 0) >
            receipt["seq"])["state"]
        anchor = {"initial": dict(seq=receipt["seq"], id=solo[5])}
        snapshot = self.role_snapshot(solo, self.watermark(tail), anchor)
        self.assertEqual(snapshot["type"], "protected_role_snapshot", snapshot)
        user, assistant = snapshot["rows"]
        self.assertEqual(user["text"], solo[6])
        self.assertEqual(user["input"]["id"], solo[5])
        self.assertEqual(assistant, dict(role="assistant", text="Direct fixture answer."))

    def test_role_snapshot_strict_fixed_fallback(self):
        lead, _, initial, _ = self.start_team(prompt="Original operator prompt.")
        tail = self.assert_exchange(lead, initial)
        bound = self.watermark(tail)
        anchor = {"initial": dict(seq=initial, id=lead[5])}
        snapshot = self.role_snapshot(lead, bound, anchor)
        self.assertEqual(snapshot["type"], "protected_role_snapshot", snapshot)
        user, assistant = snapshot["rows"]
        self.assertEqual(user["text"], lead[6])
        self.assertEqual(user["input"]["id"], lead[5])
        self.assertEqual(assistant, dict(role="assistant", text="HTTPS answer once"))

    def test_role_snapshot_retained_compact_and_received_steer(self):
        self.check_role_snapshot_compact(retained=True)

    def test_role_snapshot_strict_compact_and_received_steer(self):
        self.check_role_snapshot_compact(retained=False)

    def check_role_snapshot_compact(self, *, retained):
        self.server.display_compaction = self.server.steered_followup = True
        self.server.snapshot_commentary = "Fixture commentary."
        self.server.snapshot_final = "Fixture final."
        self.server.gateway_release.clear()
        self.server.compaction_release.set()
        lead, peer, initial, _ = self.start_team(prompt="Original operator prompt.")
        view, journal, *_ = lead
        setup = self.public_display_setup(journal, initial) if retained else None
        inputs = [f"{initial}:{hashlib.sha256(lead[6].encode()).hexdigest()}\n"]
        anchor = {"initial": dict(seq=initial, id=lead[5])}
        self.assertTrue(self.server.gateway_seen.wait(7))
        self.send_room(peer, "@lead private snapshot channel context", self.joined_room(peer))
        active = read_boundary(journal)
        self.assertEqual(self.role_snapshot(lead, active, anchor, setup=setup, inputs=inputs)["type"],
                         "coverage_hold")
        self.server.gateway_release.set()
        first_close = ProtectedHistoryTests.wait_event(self, journal, "turn_completed")
        first_compact = ProtectedHistoryTests.wait_event(self, journal, "compaction_completed")
        self.assertLess(first_compact["seq"], first_close["seq"])
        view.until("state", lambda row: not row["state"]["active"] and
                   row["state"]["seq"] >= first_close["seq"])
        first = read_boundary(journal)
        before = self.role_snapshot(lead, first, anchor, setup=setup, inputs=inputs)
        self.assertEqual(before["type"], "protected_role_snapshot", before)
        self.assertEqual([(row["role"], row["text"]) for row in before["rows"]],
                         [("user", lead[6]), ("assistant", "Fixture commentary."),
                          ("assistant", "Fixture final.")])
        self.assertEqual(before["rows"][0]["input"], dict(seq=initial, event="input_received",
                            turn_id=first_close["data"]["turn_id"], id=lead[5]))

        self.server.room_release = threading.Event()
        self.addCleanup(self.server.room_release.set)
        plain = "Follow-up operator prompt."
        send = view.direct_request(plain, first)
        view.send(**send)
        accepted = view.result(send["id"])
        self.assertEqual(accepted["status"], "committed")
        digest = hashlib.sha256(plain.encode()).hexdigest()
        inputs.append(f"{accepted['seq']}:{first['end']}:{first['sha256']}:{digest}\n")
        self.assertTrue(self.server.room_response_seen.wait(7))
        state = view.until("state", lambda row: row["state"]["active"])["state"]
        steer = dict(type="steer", id=uuid.uuid4().hex, turn_id=state["active_turn_id"],
                     generation=view.generation, text="Follow-up operator steering.")
        view.send(**steer)
        receipt = view.result(steer["id"])
        self.assertEqual(receipt["status"], "committed")
        digest = hashlib.sha256(steer["text"].encode()).hexdigest()
        inputs.append(f"steer:{receipt['seq']}:{steer['turn_id']}:{steer['id']}:{digest}\n")
        self.server.room_release.set()
        terminal = ProtectedHistoryTests.wait_event(self, journal, "turn_completed",
                                                    after=receipt["seq"])
        view.until("state", lambda row: not row["state"]["active"] and
                   row["state"]["seq"] >= terminal["seq"])
        current = read_boundary(journal)
        closed = self.role_snapshot(lead, current, anchor, setup=setup, inputs=inputs)
        self.assertEqual(closed["type"], "protected_role_snapshot", closed)
        self.assertEqual(closed["rows"][:len(before["rows"])], before["rows"])
        direct, steered = [row for row in closed["rows"][len(before["rows"]):]
                           if row["role"] == "user"]
        direct_proof = dict(seq=accepted["seq"], event="input_received", turn_id=steer["turn_id"])
        if not retained:
            direct_proof["id"] = send["id"]
        self.assertEqual(direct, dict(role="user", text=plain, input=direct_proof))
        self.assertEqual(steered, dict(role="user", text=steer["text"], input=dict(
            seq=receipt["seq"], event="steering_added", turn_id=steer["turn_id"], id=steer["id"])))
        self.assertNotIn(HOSTED_SEARCH_DETAIL, json.dumps(closed))
        self.assertNotIn("private snapshot channel context", json.dumps(closed))
        self.assertEqual(self.role_snapshot(lead, first, anchor, setup=setup,
                                            inputs=inputs[:1])["type"], "coverage_hold")
        if retained:
            self.assertEqual(self.role_snapshot(lead, current, anchor, setup=setup,
                                                inputs=inputs[:-1])["type"], "coverage_hold")
            private = dict(visible_bytes=0, literals=["/fixture/private-file"])
            private_inputs = [dict(seq=accepted["seq"], private_input=private)]
            file_line = f"file:{inputs[1].rstrip()}:{private_digest(private)}\n"
            attached = self.role_snapshot(lead, current, anchor,
                                          inputs=[inputs[0], file_line, inputs[2]],
                                          setup=dict(setup, private_inputs=private_inputs))
            self.assertEqual(attached, dict(type="coverage_hold", reason="contradiction", rows=[]))
        else:
            wrong = {"initial": dict(seq=initial, id=uuid.uuid4().hex)}
            self.assertEqual(self.role_snapshot(lead, current, wrong)["type"], "coverage_hold")

        peer_view, peer_journal, *_ = peer
        peer_bound = read_boundary(peer_journal)
        peer_anchor = {"startup": peer_view.states[-1]["startup"]}
        peer_snapshot = self.role_snapshot(peer, peer_bound, peer_anchor)
        self.assertEqual((peer_snapshot["type"], peer_snapshot["rows"]),
                         ("protected_role_snapshot", []))
        crossed = {"startup": {**peer_anchor["startup"], "sha256": "0" * 64}}
        self.assertEqual(self.role_snapshot(peer, peer_bound, crossed)["type"], "coverage_hold")

        if not retained:
            peer_text = "Independent peer operator prompt."
            send = peer_view.direct_request(peer_text, peer_bound)
            peer_view.send(**send)
            receipt = peer_view.result(send["id"])
            self.assertEqual(receipt["status"], "committed")
            terminal = ProtectedHistoryTests.wait_event(self, peer_journal, "turn_completed",
                                                        after=receipt["seq"])
            peer_view.until("state", lambda row: not row["state"]["active"] and
                            row["state"]["seq"] >= terminal["seq"])
            snapshot = self.role_snapshot(peer, read_boundary(peer_journal), peer_anchor)
            self.assertEqual(snapshot["type"], "protected_role_snapshot", snapshot)
            self.assertEqual(snapshot["rows"], [
                dict(role="user", text=peer_text, input=dict(seq=receipt["seq"],
                     event="input_received", turn_id=terminal["data"]["turn_id"], id=send["id"])),
                dict(role="assistant", text="Fixture final."),
            ])

    def start_compacting_startup_peer(self):
        self.server.display_compaction = True
        self.server.extra_compact_responses = (2, 4)
        self.server.compaction_release.set()
        lead = self.owner("lead")
        peer = self.owner("peer", peer=True, read_agents=True)
        view, journal, *_ = peer
        startup = view.states[-1]["startup"]
        # The reader fixture captures the already settled Startup boundary
        # before IRC Attach. The paired production writer's witness is external.
        witness = self.watermark(view.states[-1])
        self.assertEqual((startup["seq"], witness["seq"]), (1, 4))
        setup = self.public_display_setup(journal, startup=startup, witness=witness)
        receipt = lead[0].result(lead[0].submit(lead[6], request=lead[5]))
        self.assertEqual(receipt["status"], "committed")
        endpoint = b"team/0123456789abcdef0123456789abcdef".ljust(256, b"\0")
        with patch("test_managed_team_irc.ENDPOINT", endpoint):
            self.attach(lead, peer, 1, 1)
            route = self.joined_room(lead)
            command(self, peer, RUN, CLIENT, 0, RUNNING)
            command(self, lead, RUN, HOST, 0, RUNNING)
        self.completed(lead[0], receipt["seq"])

        return lead, peer, route, setup

    def test_public_display_reads_compacted_startup_peer(self):
        lead, peer, route, setup = self.start_compacting_startup_peer()
        view, journal, *_ = peer
        startup, witness = setup["startup"], setup["witness"]

        self.send_room(lead, "Shared fixture chatter", route)
        first_text = f"peer: First fixture question {GATEWAY_KEY}"
        self.send_room(lead, first_text, route)
        first = ProtectedHistoryTests.wait_event(self, journal, "turn_completed")
        events = read_events(journal)
        started = next(row for row in events if row["type"] == "turn_started")
        self.assertTrue(started["data"]["instructions"])
        compacts = [row["seq"] for row in events if row["type"] == "compaction_completed"]
        self.assertEqual(len(compacts), 1, (
            [path for path, _ in self.server.calls],
            [row["type"] for row in events if not row["type"].startswith("tool_")]))
        self.assertLess(compacts[0], first["seq"])
        view.until("state", lambda row: not row["state"]["active"] and
                   row["state"]["seq"] >= first["seq"])
        first_cut = read_boundary(journal)
        self.assertEqual(self.protected(peer, first_cut, {"startup": startup})["type"],
                         "coverage_hold")
        first_page = self.public_display(journal, setup, [], first_cut, activity=True)
        self.assertEqual(first_page["type"], "protected_public_page", first_page)
        self.assert_turn_timing(journal, first_page, "turn_completed")
        admission = next(row for row in events if row["type"] == "irc_admitted")
        source, = admission["data"]["sequences"]
        original = next(row["data"] for row in events if row["seq"] == source)
        shared = next(row["data"] for row in read_events(lead[1])
                      if row["type"] == "irc_event_v2" and
                      row["data"]["stream"] == original["stream"] and
                      row["data"]["sequence"] == original["sequence"])
        self.assertEqual(shared["text"], "peer: First fixture question <redacted:secret>")
        participant, = [row for row in first_page["rows"] if row["role"] == "team"]
        self.assertEqual(participant, dict(
            id=f"event/{admission['seq']}/irc_admitted/{source}", role="team",
            text="peer: First fixture question <redacted:secret>",
            timestamp=event_timestamp(next(row for row in events if row["seq"] == source)),
            irc={key: original[key] for key in ("endpoint", "stream", "sequence", "nick")}))
        self.assertTrue(any(row["role"] == "tool" for row in first_page["rows"]))

        self.server.compaction_seen.clear()
        self.server.compaction_release.clear()
        try:
            self.send_room(lead, "peer: Second private fixture question", route)
            self.assertTrue(self.server.compaction_seen.wait(7))
            second = ProtectedHistoryTests.wait_event(self, journal, "compaction_started",
                                                      after=first["seq"])
            state = view.until("state", lambda row: row["state"]["active"] and
                               row["state"]["seq"] >= second["seq"])["state"]
            cut = self.watermark(state)
            active = self.public_display(journal, setup, [], cut, activity=True)
            self.assertEqual(active["type"], "protected_public_page", active)
            self.assert_turn_timing(journal, active)
            self.assertEqual((active["activity"]["assistant_messages"],
                              active["activity"]["tool_calls"]), (1, 50))
            self.assertEqual(active["final_id"], first_page["final_id"])
            earlier = self.public_display(journal, setup, [], cut, frozen=first_cut,
                                          before=first_cut["seq"])
            self.assertEqual(earlier["rows"], first_page["rows"])
            self.assertNotIn("activity", earlier)
        finally:
            self.server.compaction_release.set()

        terminal = ProtectedHistoryTests.wait_event(self, journal, "turn_completed",
                                                    after=second["seq"])
        idle = view.until("state", lambda row: not row["state"]["active"] and
                          row["state"]["seq"] >= terminal["seq"])["state"]
        latest = self.watermark(idle)
        closed = self.public_display(journal, setup, [], latest, activity=True)
        self.assertEqual(closed["type"], "protected_public_page", closed)
        self.assert_turn_timing(journal, closed, "turn_completed")
        self.assertIsNotNone(closed["final_id"])
        self.assertEqual([row["text"] for row in closed["rows"] if row["role"] == "assistant"], [
            "Public commentary <redacted:secret> then <redacted:secret>",
            "Public final <redacted:secret> then <redacted:secret>",
            "Public commentary <redacted:secret> then <redacted:secret>",
            "Public final <redacted:secret> then <redacted:secret>",
        ])
        self.assertEqual([row["text"] for row in closed["rows"] if row["role"] == "team"],
                         [participant["text"], "peer: Second private fixture question"])
        for text in ("Shared fixture chatter", "Scope for fixture role", "AGENTS.md",
                     "Internal fixture instruction marker", HOSTED_SEARCH_DETAIL):
            self.assertNotIn(text, json.dumps([active, closed, earlier]))
        wrong = dict(setup, startup=dict(startup, sha256="0" * 64))
        self.assertEqual(self.public_display(journal, wrong, [], latest)["type"], "coverage_hold")
        for bad in (dict(witness, sha256="0" * 64), first_cut):
            self.assertEqual(self.public_display(journal, dict(setup, witness=bad), [], latest)["type"],
                             "coverage_hold")
        missing = dict(setup)
        del missing["witness"]
        self.assertEqual(self.public_display(journal, missing, [], latest),
                         {"type": "error", "code": "unavailable"})
        self.assertEqual(self.public_display(journal, setup, ["wrong digest"], latest)["type"],
                         "coverage_hold")
        self.assertEqual(self.public_display(journal, dict(setup, initial_seq=2), [], latest),
                         {"type": "error", "code": "unavailable"})
        before_witness = self.public_display(journal, setup, [], latest,
                                             frozen=self.watermark(startup), before=startup["seq"])
        self.assertEqual(before_witness["type"], "coverage_hold")
        transfer = self.role_snapshot(peer, latest, {"startup": startup}, setup=setup)
        self.assertEqual(transfer["type"], "coverage_hold")
        self.write_credential(3600, revision="4" * 32)
        self.assertEqual(self.public_display(journal, setup, [], latest),
                         {"type": "error", "code": "unavailable"})

    def test_role_snapshot_retained_compact_startup_peer(self):
        self.server.snapshot_commentary = "Peer fixture commentary."
        self.server.snapshot_final = "Peer fixture final."
        lead, peer, route, setup = self.start_compacting_startup_peer()
        view, journal, *_ = peer
        startup = setup["startup"]
        anchor = dict(startup=startup)

        def wait_close(after=0):
            close = ProtectedHistoryTests.wait_event(self, journal, "turn_completed", after=after)
            view.until("state", lambda row: not row["state"]["active"] and
                       row["state"]["seq"] >= close["seq"])
            return close["seq"], read_boundary(journal)

        def transfer(bound, *, source=setup, origin=anchor, inputs=()):
            return self.role_snapshot(peer, bound, origin, setup=source, inputs=inputs)

        self.send_room(lead, "peer: Internal IRC prompt fixture", route)
        first, bound = wait_close()
        events = read_events(journal)
        started = next(row for row in events if row["type"] == "turn_started")
        compact = next(row for row in events if row["type"] == "compaction_completed")
        self.assertTrue(started["data"]["instructions"])
        self.assertLess(started["seq"], compact["seq"])
        self.assertLess(compact["seq"], first)
        self.assertEqual(self.role_snapshot(peer, bound, anchor)["type"], "coverage_hold")
        original = transfer(bound)
        self.assertEqual(original["type"], "protected_role_snapshot", original)
        rows = [dict(role="assistant", text="Peer fixture commentary."),
                dict(role="assistant", text="Peer fixture final.")]
        self.assertEqual(original["rows"], rows)

        attached = dict(setup, private_inputs=[
            dict(seq=bound["seq"], private_input=dict(visible_bytes=0,
                                                     literals=["/fixture/private-file"])),
        ])
        self.assertEqual(transfer(bound, source=attached),
                         {"type": "error", "code": "unavailable"})
        crossed = dict(startup=dict(startup, context_sha256="f" * 64))
        bad_witness = dict(setup, witness=dict(setup["witness"], sha256="0" * 64))
        for denied in (transfer(bound, origin=crossed), transfer(bound, source=bad_witness),
                       transfer(bound, inputs=["not empty"]),
                       transfer(bound, origin=dict(anchor, before=1))):
            self.assertEqual(denied["type"], "coverage_hold")
            self.assertEqual(denied["rows"], [])

        self.server.compaction_seen.clear()
        self.server.compaction_release.clear()
        try:
            self.send_room(lead, "peer: Another internal IRC prompt", route)
            self.assertTrue(self.server.compaction_seen.wait(7))
            second = ProtectedHistoryTests.wait_event(self, journal, "compaction_started",
                                                     after=first)
            active = view.until("state", lambda row: row["state"]["active"] and
                                row["state"]["seq"] >= second["seq"])["state"]
            self.assertEqual(transfer(self.watermark(active))["type"], "coverage_hold")
            self.assertEqual(transfer(bound)["type"], "coverage_hold")
        finally:
            self.server.compaction_release.set()
        close, tip = wait_close(after=second["seq"])
        full = transfer(tip)
        self.assertEqual(full["type"], "protected_role_snapshot", full)
        self.assertEqual(full["rows"], rows + rows)
        self.assertEqual(read_boundary(journal), tip)
        changed_auth = dict(setup, auth_revision_sha256="0" * 64)
        self.assertEqual(transfer(tip, source=changed_auth),
                         {"type": "error", "code": "unavailable"})

        self.server.snapshot_final = f"Masked fixture final {GATEWAY_KEY} then {CODEX_KEY}"
        self.send_room(lead, "peer: Check masked synthetic completion", route)
        _, masked_cut = wait_close(after=close)
        display = self.public_display(journal, setup, [], masked_cut)
        self.assertEqual(display["type"], "protected_public_page", display)
        self.assertEqual(display["rows"][-1]["text"],
                         "Masked fixture final <redacted:secret> then <redacted:secret>")
        denied = transfer(masked_cut)
        self.assertEqual(denied["type"], "coverage_hold")
        self.assertEqual(denied["rows"], [])

    def test_public_display_reads_earlier_page_after_provider_failure(self):
        self.assert_public_display_retains_history(failed=True)

    def test_public_display_reports_startup_peer_timer_until_cancelled(self):
        lead, peer, route, setup = self.start_compacting_startup_peer()
        view, journal, *_ = peer
        timer_texts = ("later member fixture timer", "earlier member fixture timer")
        previous = read_boundary(journal)

        def finish(prompt, steps):
            self.server.timer_steps = [*steps, None]
            self.send_room(lead, f"peer: {prompt}", route)
            close = ProtectedHistoryTests.wait_event(
                self, journal, "turn_completed", after=previous["seq"])
            state = view.until("state", lambda row: not row["state"]["active"] and
                               row["state"]["seq"] >= close["seq"])["state"]
            return self.watermark(state)

        previous = finish("Schedule work", [
            {"delay_ms": 120000, "text": timer_texts[0]},
            {"delay_ms": 60000, "text": timer_texts[1]},
        ])
        later, earlier = [row["data"] for row in read_events(journal)
                          if row["type"] == "timer_scheduled"]
        legacy = self.public_display(journal, setup, [], previous, activity=True)
        self.assertEqual(legacy["type"], "protected_public_page")
        self.assertNotIn("timer_due_ms", legacy)
        for invalid in (0, 2, True, None, "1"):
            denied = self.public_display(journal, dict(setup, timer_due=invalid), [], previous)
            self.assertEqual(denied, {"type": "error", "code": "unavailable"})
        setup = dict(setup, timer_due=1)
        newest = self.public_display(journal, setup, [], previous, activity=True)
        self.assertEqual(newest["type"], "protected_public_page")
        self.assert_turn_timing(journal, newest, "turn_completed")
        self.assertEqual(newest["timer_due_ms"], earlier["due_ms"])
        self.assertEqual(newest["activity"]["tool_calls"], 2)
        self.assertEqual({key: value for key, value in newest.items() if key != "timer_due_ms"},
                         legacy)
        measured = self.public_display(journal, setup, [], previous, activity=True,
                                       session_timing=True)
        self.assertEqual(measured["type"], "protected_public_page")
        self.assertEqual(measured["timer_due_ms"], newest["timer_due_ms"])
        self.assertEqual(measured["activity"], newest["activity"])
        self.assertEqual(measured["rows"], newest["rows"])
        created = read_events(journal)[0]["time_ms"]
        started = newest["timing"]["started_at_ms"]
        ended = newest["timing"]["completed_at_ms"]
        self.assertEqual(measured["totals"], dict(coverage_start_ms=created,
            complete=True, working_ms=ended - started, idle_ms=started - created,
            unclassified_ms=0, tail="idle", tail_at_ms=ended))

        scheduled = previous
        previous = finish("Cancel the first wake", [
            {"action": "cancel", "id": earlier["timer_id"]},
        ])
        newest = self.public_display(journal, setup, [], previous)
        self.assertEqual(newest["timer_due_ms"], later["due_ms"])
        older = self.public_display(journal, setup, [], previous, frozen=scheduled,
                                    before=scheduled["seq"])
        self.assertEqual(older["type"], "protected_public_page")
        self.assertNotIn("timer_due_ms", older)
        self.assertEqual(self.public_display(journal, setup, [], previous,
                                             timer_wakes=True)["type"], "coverage_hold")
        for value in (*timer_texts, later["timer_id"], earlier["timer_id"]):
            self.assertNotIn(value, json.dumps([newest, older]))

        previous = finish("Cancel the last wake", [{"action": "cancel"}])
        newest = self.public_display(journal, setup, [], previous)
        self.assertEqual(newest["type"], "protected_public_page")
        self.assertNotIn("timer_due_ms", newest)
        self.assertEqual([row["data"]["timer_id"] for row in read_events(journal)
                          if row["type"] == "timer_cancelled"],
                         [earlier["timer_id"], later["timer_id"]])

    def test_public_display_retains_send_after_native_timer_wake(self):
        wait_event = ProtectedHistoryTests.wait_event
        self.server.timer_text = "private timer prompt fixture"
        lead, _, initial, _ = self.start_team()
        view, journal, *_ = lead
        setup = self.public_display_setup(journal, initial)
        inputs = [f"{initial}:{digest(lead[6])}\n"]

        def idle_after(seq):
            view.until("state", lambda envelope:
                not envelope["state"]["active"] and envelope["state"]["seq"] >= seq)
            return read_boundary(journal)

        first = wait_event(self, journal, "turn_completed")
        before = idle_after(first["seq"])
        scheduled = [row["data"] for row in read_events(journal)
                     if row["type"] == "timer_scheduled"]
        self.assertEqual(len(scheduled), 2)
        self.assertEqual(scheduled[0]["timer_id"], scheduled[1]["timer_id"])
        proof = self.public_display(journal, setup, inputs, before, future_timer=True)
        self.assertEqual(set(proof), {"type", "session", "request", "page_watermark", "due_ms"})
        self.assertEqual((proof["type"], proof["due_ms"]),
                         ("protected_future_timer", scheduled[1]["due_ms"]))
        compat = self.public_display(journal, setup, inputs, before, timer_wakes=True)
        self.assertEqual(compat["type"], "protected_public_page")
        self.assertNotIn("timer_due_ms", compat)
        setup = dict(setup, timer_due=1)
        armed = self.public_display(journal, setup, inputs, before, timer_wakes=True)
        self.assertEqual(armed["timer_due_ms"], scheduled[1]["due_ms"])
        self.assert_turn_timing(journal, armed, "turn_completed")
        compat = self.public_display(journal, setup, inputs, before)
        self.assertEqual(compat["type"], "protected_public_page")
        self.assertNotIn("timer_due_ms", compat)
        self.assertEqual(self.public_display(journal, setup, [], before,
                                             future_timer=True)["type"], "coverage_hold")

        fired = wait_event(self, journal, "input_received", first["seq"])
        self.assertEqual((fired["data"]["origin"], fired["data"]["timer_id"],
                          fired["data"]["next_due_ms"]), ("timer", scheduled[1]["timer_id"], 0))
        terminal = wait_event(self, journal, "turn_completed", fired["seq"])
        after = idle_after(terminal["seq"])
        self.assertEqual(self.public_display(journal, setup, inputs, after,
                                             future_timer=True)["due_ms"], 0)
        expired = self.public_display(journal, setup, inputs, before, timer_wakes=True)
        self.assertEqual(expired["type"], "protected_public_page")
        self.assertNotIn("timer_due_ms", expired)
        newest = self.public_display(journal, setup, inputs, after, timer_wakes=True)
        older = self.public_display(journal, setup, inputs, after, timer_wakes=True,
                                    before=fired["seq"])
        for page in (newest, older):
            self.assertEqual(page["type"], "protected_public_page")
            self.assertNotIn("timer_due_ms", page)
            self.assertEqual([row["id"] for row in page["rows"] if row["role"] == "user"],
                             [f"event/{initial}/input_received"])
            self.assertNotIn(self.server.timer_text, json.dumps(page))
            self.assertNotIn(scheduled[1]["timer_id"], json.dumps(page))
        self.assertTrue(any(row["text"] == "Timer reply echoes <redacted:secret>"
                            for row in newest["rows"]))
        self.assertEqual(self.public_display(journal, setup, inputs, after)["type"],
                         "coverage_hold")

        text = "One fresh message after the timer"
        direct = view.direct_request(text, after)
        view.send(**direct)
        sent = view.result(direct["id"])
        self.assertEqual((sent["status"], sent["event"], sent["seq"]),
                         ("committed", "input_received", after["seq"] + 1))
        inputs.append(f"{sent['seq']}:{after['end']}:{after['sha256']}:{digest(text)}\n")
        final = wait_event(self, journal, "turn_completed", sent["seq"])
        page = self.public_display(journal, setup, inputs, idle_after(final["seq"]),
                                   timer_wakes=True)
        self.assertEqual([row["id"] for row in page["rows"] if row["role"] == "user"],
                         [f"event/{initial}/input_received", f"event/{sent['seq']}/input_received"])

    def test_public_display_reports_rearmed_recurring_timer(self):
        self.server.timer_steps = [
            {"delay_ms": 4000, "text": "recurring fixture timer", "recurring": True},
            {"delay_ms": 120000, "text": "later fixture timer"},
            None,
        ]
        lead, _, initial, _ = self.start_team()
        view, journal, *_ = lead
        setup = dict(self.public_display_setup(journal, initial), timer_due=1)
        inputs = [f"{initial}:{digest(lead[6])}\n"]
        wait_event = ProtectedHistoryTests.wait_event
        first = wait_event(self, journal, "turn_completed", after=initial)
        before = self.watermark(view.until("state", lambda row: not row["state"]["active"] and
                                           row["state"]["seq"] >= first["seq"])["state"])
        scheduled, later = [row["data"] for row in read_events(journal)
                            if row["type"] == "timer_scheduled"]
        armed = self.public_display(journal, setup, inputs, before, timer_wakes=True)
        self.assertEqual(armed["timer_due_ms"], scheduled["due_ms"])
        with self.public_display_connection(journal, setup) as (ready, read):
            self.assertEqual(ready["timer_due"], 1)
            self.assertEqual(read(armed["request"]), armed)
            fired = wait_event(self, journal, "input_received", after=first["seq"])
            expired = {key: value for key, value in armed.items() if key != "timer_due_ms"}
            self.assertEqual(read(armed["request"]), expired)
        next_due = fired["data"]["next_due_ms"]
        self.assertEqual(fired["data"]["timer_id"], scheduled["timer_id"])
        self.assertGreater(next_due, scheduled["due_ms"])
        self.assertLess(next_due, later["due_ms"])
        expired = self.public_display(journal, setup, inputs, before, timer_wakes=True)
        self.assertEqual(expired["type"], "protected_public_page")
        self.assertNotIn("timer_due_ms", expired)
        closed = wait_event(self, journal, "turn_completed", after=fired["seq"])
        newest = self.watermark(view.until("state", lambda row: not row["state"]["active"] and
                                           row["state"]["seq"] >= closed["seq"])["state"])
        page = self.public_display(journal, setup, inputs, newest, timer_wakes=True)
        self.assertEqual(page["timer_due_ms"], next_due)
        self.assertEqual(self.public_display(journal, dict(setup, read_steps=1), inputs, newest,
                                             timer_wakes=True), page)
        self.assert_turn_timing(journal, page, "turn_completed")

    def test_public_display_reads_blocked_goal_after_native_timer_wake(self):
        self.assert_objective_after_timer(masked=False)

    def test_public_display_reads_native_plain_after_timer_wake(self):
        wait_event = ProtectedHistoryTests.wait_event
        objective = "Keep the synthetic goal while scheduled work runs"
        timer_text = "private scheduled fixture canary"
        late_literal = "fixture literal declared by a later timer"
        self.server.timer_goal = objective
        self.server.timer_text = timer_text
        self.server.display_compaction = True
        self.server.compaction_release.set()
        self.server.after_timer_release = threading.Event()
        self.addCleanup(self.server.after_timer_release.set)
        endpoint = b"team/0123456789abcdef0123456789abcdef".ljust(256, b"\0")
        lead = self.owner("lead", goal_policy=True, prompt=objective)
        peer = self.owner("peer", peer=True)
        view, journal, *_ = lead
        self.enable_goal_policy(view)
        receipt = view.result(view.submit(lead[6], request=lead[5]))
        initial = receipt["seq"]
        self.assertEqual((receipt["status"], receipt["event"]), ("committed", "input_received"))
        with patch("test_managed_team_irc.ENDPOINT", endpoint):
            self.attach(lead, peer, 1, 1)
            route = self.joined_room(lead)
            command(self, peer, RUN, CLIENT, 0, RUNNING)
            command(self, lead, RUN, HOST, 0, RUNNING)
        setup = self.public_display_setup(journal, initial)
        inputs = [f"{initial}:{digest(lead[6])}\n"]
        plain = dict(setup, managed_plain=[])

        first = wait_event(self, journal, "turn_completed", initial)
        marker = "Fixture public Room across Attach"
        self.send_room(peer, marker, self.joined_room(peer))
        wake = wait_event(self, journal, "input_received", first["seq"])
        self.assertEqual((wake["data"]["origin"], wake["data"]["next_due_ms"]), ("timer", 0))
        after_wake = wait_event(self, journal, "turn_completed", wake["seq"])
        idle = view.until("state", lambda envelope:
            not envelope["state"]["active"] and envelope["state"]["seq"] >= after_wake["seq"])["state"]
        scope = view.goal_scope(idle)
        goal, = view.goal_page(scope)["goals"]
        self.assertEqual(goal["status"], "blocked")
        before_attach = read_boundary(journal)
        version = view.capabilities["instance"]
        view.close()
        terminal = ProtectedHistoryTests.managed_attach(self, journal.parents[3] / "frozen.ini",
                                                        journal)
        terminal.until("›".encode(), 8)
        text = f"Continue with {timer_text} and {late_literal}"
        os.write(terminal.master, (text + "\r").encode())
        self.assertTrue(self.server.after_timer_seen.wait(7))
        submitted = wait_event(self, journal, "input_received", before_attach["seq"])
        self.assertEqual(submitted["data"]["text"], text)
        self.assertNotIn("origin", submitted["data"])
        begun = wait_event(self, journal, "response_started", submitted["seq"])
        terminal.close()
        observer = View(journal.parent)
        self.addCleanup(observer.close)
        self.assertEqual(observer.capabilities["instance"], version)
        active = observer.until("state", lambda envelope:
            envelope["state"]["active"] and envelope["state"]["seq"] >= begun["seq"])["state"]
        open_cut = self.watermark(active)

        def verify_page(page, managed=()):
            self.assertEqual(page["type"], "protected_public_page")
            rows = [row for row in page["rows"] if row["role"] == "user"]
            self.assertEqual([row["id"] for row in rows], [
                f"event/{seq}/input_received" for seq in (initial, submitted["seq"], *managed)])
            self.assertEqual([row.get("source") for row in rows],
                             [None, "native_plain", *([None] * len(managed))])
            self.assertEqual(rows[1]["text"], f"Continue with <redacted:secret> and {late_literal}")
            self.assertNotIn(timer_text, json.dumps(page))
            self.assertNotIn(wake["data"]["timer_id"], json.dumps(page))

        try:
            self.assertEqual(self.public_display(journal, setup, inputs, open_cut,
                                                 timer_wakes=True)["type"], "coverage_hold")
            verify_page(self.public_display(journal, plain, inputs, open_cut, timer_wakes=True))
            self.assertEqual(self.public_display(journal, plain, inputs, open_cut,
                                                 future_timer=True)["type"], "coverage_hold")
        finally:
            self.server.after_timer_release.set()
        closed = wait_event(self, journal, "turn_completed", submitted["seq"])
        state = observer.until("state", lambda envelope:
            not envelope["state"]["active"] and envelope["state"]["seq"] >= closed["seq"])["state"]
        bound = read_boundary(journal)
        verify_page(self.public_display(journal, plain, inputs, bound, timer_wakes=True))
        self.assertEqual(self.public_display(journal, plain, inputs, bound)["type"], "coverage_hold")
        older = self.public_display(journal, plain, inputs, bound, before=submitted["seq"],
                                    timer_wakes=True)
        self.assertEqual(older["type"], "protected_public_page")
        self.assertEqual([row["id"] for row in older["rows"] if row["role"] == "user"],
                         [f"event/{initial}/input_received"])
        self.assertEqual(self.public_display(journal, plain, inputs, bound,
                                             future_timer=True)["due_ms"], 0)
        selected = {key: goal.get(key) for key in ("id", "revision", "status", "parent", "replaced_by")}
        selected["goal_set_revision"] = state["goal_set_revision"]
        selected_page = self.public_display(journal, plain, inputs, bound, goal_objective=selected,
                                            timer_wakes=True)
        self.assertEqual(selected_page["type"], "protected_goal_objective")
        self.assertEqual(selected_page["objective"], objective)

        observer.bind()
        compact = observer.result(observer.command("/compact"))
        self.assertEqual(compact["status"], "completed")
        summary = wait_event(self, journal, "compaction_completed", closed["seq"])
        room = dict(plain, room=dict(instance=version, route=route))
        bound = read_boundary(journal)
        self.assertGreaterEqual(bound["seq"], summary["seq"])
        page = self.public_display(journal, room, inputs, bound, timer_wakes=True)
        self.assertEqual(page["type"], "irc_read")
        self.assertIn(marker, [row["text"] for row in page["rows"]])
        self.assertNotIn("native_plain", json.dumps(page))

        caption = "Another fixture attachment"
        literal = "/fixture/private-attachment"
        annotation = dict(visible_bytes=len(caption), literals=[literal])
        attached = observer.direct_request(f"{caption}\n{literal}", bound, private_input=annotation)
        observer.send(**attached)
        self.assertEqual(observer.result(attached["id"])["status"], "rejected")
        self.assertEqual(read_boundary(journal), bound)

        direct = observer.direct_request("One fresh managed message", bound)
        observer.send(**direct)
        managed = observer.result(direct["id"])
        seq = managed["seq"]
        self.assertEqual((managed["status"], managed["event"], seq),
                         ("committed", "input_received", bound["seq"] + 1))
        managed_inputs = inputs + [f"{seq}:{bound['end']}:{bound['sha256']}:{digest(direct['text'])}\n"]
        final = wait_event(self, journal, "turn_completed", seq)
        observer.until("state", lambda envelope:
            not envelope["state"]["active"] and envelope["state"]["seq"] >= final["seq"])
        tip = read_boundary(journal)
        known = dict(plain, managed_plain=[seq])
        head = self.public_display(journal, known, managed_inputs, tip, timer_wakes=True)
        prior = self.public_display(journal, known, managed_inputs, tip, frozen=bound,
                                    before=bound["seq"], timer_wakes=True)
        verify_page(head, managed=[seq])
        verify_page(prior)
        self.assertEqual(self.public_display(journal, known, managed_inputs, tip,
                                             future_timer=True)["due_ms"], 0)
        scope = observer.goal_scope(observer.states[-1])
        current_goal, = observer.goal_page(scope)["goals"]
        selection = {key: current_goal[key] for key in
                     ("id", "status", "revision", "parent", "replaced_by")}
        selection["goal_set_revision"] = scope["goal_set_revision"]
        field = self.public_display(journal, known, managed_inputs, tip,
                                    timer_wakes=True, goal_objective=selection)
        self.assertEqual(field["type"], "protected_goal_objective")
        self.assertEqual(field["objective"], objective)
        group_request = dict(field["request"])
        del group_request["goal_objective"]
        group_request["goal_fields"] = [{"goal_objective": selection, "goal_field": "objective"}]
        group = dict(type="protected_goal_fields", session=journal.parent.name,
                     request=group_request, page_watermark=tip, values=[objective])

        opted = dict(setup, read_steps=1,
                     managed_plain_window=dict(count=1, sha256=digest(f"{seq}\n")))
        demands = []
        active_request = None

        def provide(frame):
            self.assertEqual(frame, dict(type="display_inputs_needed", session=journal.parent.name,
                request=active_request, kind="managed_plain", offset=0))
            demands.append(frame["offset"])
            return json.dumps(dict(type="display_inputs", kind="managed_plain",
                                   offset=0, entries=[seq]))

        with self.public_display_connection(journal, opted, provide) as (ready, read):
            self.assertEqual(ready["read_steps"], 1)
            for expected in (head, prior, field, group, head):
                active_request = expected["request"]
                self.assertEqual(read(active_request), expected)
        self.assertEqual(demands, [0] * 5)

        joined = dict(known, room=room["room"])
        room_head = self.public_display(journal, joined, managed_inputs, tip, timer_wakes=True)
        self.assertEqual(room_head["type"], "irc_read")
        before = next(row["seq"] for row in room_head["rows"] if row["text"] == marker)
        room_older = self.public_display(journal, joined, managed_inputs, tip, before=before,
                                        timer_wakes=True)
        self.assertEqual(room_older["type"], "irc_read")
        room_request = dict(head["request"])
        del room_request["timing"]
        demands = []
        opted_room = dict(opted, room=room["room"])
        with self.public_display_connection(journal, opted_room, provide) as (ready, read):
            self.assertEqual(ready["read_steps"], 1)
            for boundary, expected in ((0, room_head), (before, room_older)):
                active_request = dict(room_request, before=boundary)
                self.assertEqual(read(active_request), expected)
        self.assertEqual(demands, [0, 0])

        for checked, lines in ((known, inputs), (plain, managed_inputs),
                               (dict(plain, managed_plain=[seq + 1]), managed_inputs)):
            self.assertEqual(self.public_display(journal, checked, lines, tip,
                                                 timer_wakes=True)["type"], "coverage_hold")
        for malformed in (None, {}, [seq, seq], [seq, submitted["seq"]], [initial], [str(seq)]):
            bad = dict(plain, managed_plain=malformed)
            self.assertEqual(self.public_display(journal, bad, managed_inputs, tip,
                                                 timer_wakes=True)["type"], "error")

        # Extend only a disposable copy. The late schedule adds a mask after
        # the native input has been reduced, even on an earlier Older cut.
        copied = self.root / "late-literal" / "state" / "sessions" / journal.parent.name
        copied.mkdir(mode=0o700, parents=True)
        for directory in copied.parents[:3]:
            directory.chmod(0o700)
        copied_journal = copied / "journal.bin"
        copied_index = copied / "history.idx"
        with journal.open("rb") as stream:
            copied_journal.write_bytes(stream.read(tip["end"]))
        copied_journal.chmod(0o600)
        copied_index.touch(mode=0o600)
        # Escaped banner records charge more than one 32 MiB reducer budget
        # without displacing either selected input from the visible window.
        banner = {"type": "banner_updated", "data": {"text": '"' * 4096}}
        schedule = {"type": "timer_scheduled", "data": {
            "timer_id": "bc" * 16, "due_ms": final["time_ms"] + 60000, "text": late_literal,
        }}
        with tempfile.TemporaryFile(dir=self.root) as commands:
            batch = (json.dumps([banner] * 8) + "\n").encode()
            for _ in range(520):
                commands.write(batch)
            commands.write((json.dumps([schedule]) + "\n").encode())
            commands.seek(0)
            append = subprocess.run(
                [str(READER), "--append-pager-fixture", str(copied_journal), str(copied_index)],
                stdin=commands, capture_output=True, check=True, timeout=15)
        later = json.loads(append.stdout.splitlines()[-1])
        identify = ProtectedHistoryTests.file_identity
        newest_request = dict(head["request"], watermark=later, through=later["seq"],
                              directory=identify(copied), journal=identify(copied_journal))
        older_request = dict(newest_request, through=tip["seq"], before=seq)
        del older_request["timing"]
        target = f"event/{submitted['seq']}/input_received"

        for query in (newest_request, older_request):
            with self.subTest(older=bool(query["before"])):
                active_request = query
                references = []
                for window in (False, True):
                    offered = opted if window else dict(known, read_steps=1)
                    with self.public_display_connection(
                            copied_journal, offered, provide if window else None) as (_, read):
                        buffered = False
                        while True:
                            result = read(query)
                            if result["type"] != "protected_progress":
                                break
                            self.assertEqual(result["request"], query)
                            self.assertEqual(result["rows"], [])
                            buffered |= submitted["seq"] <= result["checked"] < later["seq"]
                        self.assertTrue(buffered, "fixture did not yield between input and schedule")
                    self.assertEqual(result["type"], "protected_public_page")
                    row, = (row for row in result["rows"] if row["id"] == target)
                    self.assertEqual(row["source"], "native_plain")
                    self.assertFalse(late_literal in json.dumps(result),
                                     "late timer literal escaped final masking")
                    self.assertTrue(row["text"] ==
                                    "Continue with <redacted:secret> and <redacted:secret>",
                                    "final native plain mask differs")
                    references.append(result)
                self.assertTrue(references[0] == references[1], "windowed page differs from inline")


    def test_public_display_holds_goal_matching_a_private_timer_prompt(self):
        self.assert_objective_after_timer(masked=True)

    def assert_objective_after_timer(self, *, masked):
        wait_event = ProtectedHistoryTests.wait_event
        goal_text = "Keep the synthetic goal while scheduled work runs"
        timer_text = goal_text if masked else "Private timer objective fixture"
        self.server.timer_goal = goal_text
        self.server.timer_text = timer_text
        if masked:
            self.server.timer_goal_blocker = f"Masked blocker {GATEWAY_KEY}"
            self.server.timer_goal_wait = f"external: {CODEX_KEY}"
        lead = self.owner("lead", goal_policy=True, prompt=goal_text)
        peer = self.owner("peer", peer=True)
        view, journal, *_ = lead
        self.enable_goal_policy(view)
        initial = view.result(view.submit(lead[6], request=lead[5]))
        self.assertEqual((initial["status"], initial["event"]), ("committed", "input_received"))
        self.attach(lead, peer, 1, 1)
        self.joined_room(lead)
        command(self, peer, RUN, CLIENT, 0, RUNNING)
        command(self, lead, RUN, HOST, 0, RUNNING)
        setup = self.public_display_setup(journal, initial["seq"])
        inputs = [f"{initial['seq']}:{digest(lead[6])}\n"]

        first = wait_event(self, journal, "turn_completed", initial["seq"])
        wake = wait_event(self, journal, "input_received", first["seq"])
        self.assertEqual((wake["data"]["origin"], wake["data"]["next_due_ms"]), ("timer", 0))
        terminal = wait_event(self, journal, "turn_completed", wake["seq"])
        state = view.until("state", lambda envelope:
            not envelope["state"]["active"] and
            envelope["state"]["seq"] >= terminal["seq"])["state"]
        bound = self.watermark(state)
        scope = view.goal_scope(state)
        row, = view.goal_page(scope)["goals"]
        self.assertEqual(row["status"], "blocked")
        self.assertEqual(view.goal_field(scope, row["id"], "objective")["status"], "unavailable")

        selected = {key: row.get(key) for key in ("id", "revision", "status", "parent", "replaced_by")}
        selected["goal_set_revision"] = scope["goal_set_revision"]
        withheld = self.public_display(journal, setup, inputs, bound, goal_objective=selected)
        self.assertEqual(withheld["type"], "coverage_hold")
        reply = self.public_display(journal, setup, inputs, bound, goal_objective=selected,
                                    timer_wakes=True)
        for field, value in (("blocker", self.server.timer_goal_blocker),
                             ("wait_for", self.server.timer_goal_wait)):
            field_reply = self.public_display(journal, setup, inputs, bound,
                goal_objective=selected, goal_field=field, timer_wakes=True)
            if masked:
                self.assertEqual(field_reply["type"], "coverage_hold")
                self.assertNotIn(value, json.dumps(field_reply))
            else:
                self.assertEqual(field_reply["type"], "protected_goal_field")
                self.assertEqual(field_reply["value"], value)
        if masked:
            self.assertEqual(reply["type"], "coverage_hold")
            self.assertNotIn(timer_text, json.dumps(reply))
            return
        self.assertEqual(reply["type"], "protected_goal_objective")
        self.assertEqual(set(reply), {"type", "session", "request", "page_watermark", "objective"})
        self.assertEqual(reply["objective"], goal_text)
        self.assertNotIn(timer_text, json.dumps(reply))
        self.assertNotIn(wake["data"]["timer_id"], json.dumps(reply))
        for bad in (dict(selected, revision=row["revision"] + 1),
                    dict(selected, id="f" * 32)):
            self.assertEqual(self.public_display(journal, setup, inputs, bound,
                                                 goal_objective=bad, timer_wakes=True)["type"],
                             "coverage_hold")
        self.assertEqual(self.public_display(journal, setup, [], bound, goal_objective=selected,
                                             timer_wakes=True)["type"], "coverage_hold")
        # The next batch header carries the exact anchor at the committed wake,
        # before the owner admits it as a turn.
        wake_end, next_batch = next((start, batch) for start, _, batch in journal_frames(journal)
                                   if int.from_bytes(batch[24:32], "little") == wake["seq"] + 1)
        pending = {"seq": wake["seq"], "end": wake_end, "sha256": next_batch[40:72].hex()}
        self.assertEqual(self.public_display(journal, setup, inputs, pending, goal_objective=selected,
                                             timer_wakes=True)["type"], "coverage_hold")
        self.assertEqual(self.public_display(journal, setup, inputs, bound, goal_objective=selected,
                                             future_timer=True)["type"], "coverage_hold")

    def earlier_bound(self, owner, initial_seq, cut, **changes):
        view, journal, *_ = owner
        identify = ProtectedHistoryTests.file_identity
        request = dict(watermark=cut, instance=view.capabilities["instance"],
                       initial={"seq": initial_seq, "id": owner[5]},
                       directory=identify(journal.parent), journal=identify(journal))
        request.update(changes)
        wire = json.dumps(request, separators=(",", ":")).encode()
        root = journal.parents[3]
        result = subprocess.run(
            [str(self.display_reader), "--internal-history-v1", str(root / "state"),
             journal.parent.name, "earlier"], input=wire + b"\n", capture_output=True,
            timeout=7, cwd=root, env={"HOME": str(root)})
        self.assertEqual(result.returncode, 0)
        self.assert_masked(result.stdout.decode())
        self.assert_masked(result.stderr.decode())
        hello, terminal = result.stdout.splitlines()
        self.assertEqual(json.loads(hello), {"type": "protected_earlier_ready",
                                            "session": journal.parent.name})
        frame = json.loads(terminal)
        if frame["type"] == "protected_earlier_bound":
            self.assertEqual(set(frame), {"type", "session", "request", "page_watermark"})
            self.assertEqual((frame["session"], frame["request"]), (journal.parent.name, request))
            self.assertIn(b'"request":' + wire + b',', terminal)
        return frame

    def test_earlier_bound_requires_a_proved_gap(self):
        self.server.long_tools = True
        self.server.long_tool_count = 1
        lead, peer, initial, _ = self.start_team()
        view, journal, *transport = lead
        hold = {"type": "coverage_hold", "reason": "unsupported", "rows": []}

        def finish(after):
            view.until("state", lambda envelope:
                not envelope["state"]["active"] and
                envelope["state"].get("last_completed_response", {}).get("seq", 0) > after)
            return read_boundary(journal)

        first = finish(initial)
        anchor = {"initial": {"seq": initial, "id": lead[5]}}
        first_page = self.protected(lead, first, anchor)
        earlier_cut = first_page["proofs"][-1]["receipt"]
        self.assertEqual(self.earlier_bound(lead, initial, first), hold)
        self.server.gateway_seen.clear()
        self.server.gateway_release.clear()
        second = view.direct_request("Second synthetic input", first)
        view.send(**second)
        accepted = view.result(second["id"])
        self.assertEqual(accepted["status"], "committed")
        self.assertTrue(self.server.gateway_seen.wait(7))
        self.assertEqual(self.earlier_bound(lead, initial, read_boundary(journal)), hold)
        self.server.gateway_release.set()
        newest = finish(accepted["seq"])
        close = ProtectedHistoryTests.wait_event(self, journal, "turn_completed", after=accepted["seq"])
        self.assertGreater(newest["seq"], close["seq"])
        self.assertEqual(self.earlier_bound(lead, initial, newest), hold)

        newest_page = self.protected(lead, newest, anchor)
        newest_receipt = newest_page["proofs"][-1]["receipt"]
        self.server.long_action = "fail"
        failed = view.direct_request("Synthetic provider refusal", newest)
        view.send(**failed)
        accepted = view.result(failed["id"])
        self.assertEqual(accepted["status"], "committed")
        terminal = ProtectedHistoryTests.wait_event(
            self, journal, "turn_failed", after=accepted["seq"])
        self.assertEqual(terminal["data"]["class"], "provider")
        view.until("state", lambda envelope:
            not envelope["state"]["active"] and envelope["state"]["seq"] >= terminal["seq"])
        failed_cut = read_boundary(journal)
        earlier = self.earlier_bound(lead, initial, failed_cut)
        self.assertEqual(earlier["type"], "protected_earlier_bound")
        self.assertEqual(earlier["page_watermark"], newest_receipt)

        directory = self.root / "no-receipt" / "state" / "sessions" / journal.parent.name
        directory.mkdir(mode=0o700, parents=True)
        for parent in (directory.parent, directory.parent.parent, directory.parent.parent.parent):
            parent.chmod(0o700)
        copy = directory / journal.name
        index = directory / "history.idx"
        cut, = (start for start, _, frame in journal_frames(journal)
                if int.from_bytes(frame[24:32], "little") == close["seq"] + 1)
        copy.write_bytes(journal.read_bytes()[:cut])
        copy.chmod(0o600)
        index.touch(mode=0o600)
        detached = (view, copy, *transport)
        append = [str(READER), "--append-pager-fixture", str(copy), str(index)]
        subprocess.run(append, input=b"", check=True, capture_output=True, timeout=5)
        pending = read_boundary(copy)
        self.assertEqual(pending["seq"], close["seq"])
        self.assertEqual(self.earlier_bound(detached, initial, pending), hold)

        wrong = [{"type": "projection", "data": {}}]
        result = subprocess.run(append, input=(json.dumps(wrong) + "\n").encode(), check=True,
                                capture_output=True, timeout=5)
        refused = json.loads(result.stdout)
        self.assertEqual(self.earlier_bound(detached, initial, refused), hold)
        # Restore the private fixture to the still-unreceipted close.
        with copy.open("r+b") as output:
            output.truncate(pending["end"])
        index.write_bytes(b"")
        subprocess.run(append, input=b"", check=True, capture_output=True, timeout=5)

        event = [{"type": "banner_updated", "data": {"text": "Private fixture growth"}}]
        wire = (json.dumps(event) + "\n").encode()
        grown = []
        for _ in range(2):
            added = subprocess.run(append, input=wire, check=True, capture_output=True, timeout=5)
            grown.append(json.loads(added.stdout))
        for bound in grown:
            result = self.earlier_bound(detached, initial, bound)
            self.assertEqual(result["type"], "protected_earlier_bound")
            self.assertEqual(result["page_watermark"], earlier_cut)
        earlier = self.protected(detached, earlier_cut, anchor)
        self.assertEqual(earlier["type"], "protected_turns_page")
        self.assertEqual(earlier["page_watermark"], earlier_cut)
        self.assertTrue(earlier["rows"])
        self.assertEqual(self.protected(detached, grown[-1], anchor), hold)

        for crossed in (dict(instance="e" * 32), dict(initial=dict(seq=initial, id="f" * 32)),
                        dict(directory=ProtectedHistoryTests.file_identity(journal.parent)),
                        dict(journal=ProtectedHistoryTests.file_identity(journal)),
                        dict(watermark=dict(grown[-1], sha256="d" * 64))):
            with self.subTest(keys=tuple(crossed)):
                denied = self.earlier_bound(detached, initial, grown[-1], **crossed)
                self.assertEqual((denied["type"], denied["rows"]), ("coverage_hold", []))
        self.assertEqual(self.earlier_bound(detached, initial, grown[-1], before=initial),
                         {"type": "error", "code": "invalid"})

        # One interior batch must end at the supplied sequence, not merely contain it.
        batch = subprocess.run(append, input=(json.dumps(event * 2) + "\n").encode(),
                               check=True, capture_output=True, timeout=5)
        current = json.loads(batch.stdout)
        self.assertEqual(current["seq"], grown[-1]["seq"] + 2)
        later = subprocess.run(append, input=wire, check=True, capture_output=True, timeout=5)
        later_cut = json.loads(later.stdout)
        for bound, frontier in ((grown[-1], earlier_cut), (grown[-1], grown[0]),
                                (later_cut, current)):
            with self.subTest(frontier=frontier["seq"]):
                result = self.earlier_bound(detached, initial, bound, frontier=frontier)
                self.assertEqual(result["type"], "protected_earlier_bound")
                self.assertEqual(result["page_watermark"], earlier_cut)
                self.assertEqual(result["request"]["watermark"], bound)
        for frontier in (dict(earlier_cut, sha256="e" * 64),
                         dict(grown[0], end=grown[0]["end"] - 1),
                         dict(grown[0], sha256="e" * 64),
                         dict(current, seq=current["seq"] - 1),
                         dict(earlier_cut, seq=earlier_cut["seq"] - 1),
                         dict(grown[0], end=earlier_cut["end"]),
                         dict(later_cut, end=later_cut["end"] - 1),
                         later_cut, dict(later_cut, seq=later_cut["seq"] + 1)):
            with self.subTest(denied_frontier=frontier["seq"]):
                self.assertEqual(self.earlier_bound(detached, initial, later_cut, frontier=frontier),
                                 {"type": "coverage_hold", "reason": "contradiction", "rows": []})
        for malformed in (None, {}, dict(grown[0], extra=True), dict(grown[0], seq=0)):
            self.assertEqual(self.earlier_bound(detached, initial, later_cut, frontier=malformed),
                             {"type": "error", "code": "invalid"})
        original_journal = ProtectedHistoryTests.file_identity(copy)
        data = bytearray(index.read_bytes())
        data[-1] ^= 1
        index.write_bytes(data)
        self.assertEqual(self.earlier_bound(detached, initial, later_cut),
                         {"type": "coverage_hold", "reason": "contradiction", "rows": []})
        self.assertEqual(self.earlier_bound(detached, initial, later_cut, frontier=grown[0]),
                         {"type": "coverage_hold", "reason": "contradiction", "rows": []})
        data[-1] ^= 1
        index.write_bytes(data)
        replacement = copy.with_name("replacement.bin")
        replacement.write_bytes(copy.read_bytes())
        replacement.chmod(0o600)
        replacement.replace(copy)
        self.assertEqual(self.earlier_bound(detached, initial, grown[-1], journal=original_journal),
                         {"type": "coverage_hold", "reason": "contradiction", "rows": []})
        # A known recovery record after an earlier gap still denies this original-only mode.
        recovery = [{"type": "context_recovery_boundary", "data": {
            "operation": "a" * 32, "session": copy.parent.name,
            "predecessor": view.capabilities["instance"], "successor": "b" * 32,
            "config_sha256": "c" * 64, "role": "lead", "cut": later_cut}}]
        added = subprocess.run(append, input=(json.dumps(recovery) + "\n").encode(),
                               check=True, capture_output=True, timeout=5)
        self.assertEqual(self.earlier_bound(detached, initial, json.loads(added.stdout)), hold)
        self.release_team(lead, peer)

    def test_retained_provider_failure_proof_and_ordinary_submit(self):
        self.server.long_tools = True
        self.server.long_tool_count = 1
        lead, _, initial, _ = self.start_team()
        view, journal, *_ = lead
        setup = self.public_display_setup(journal, initial)
        inputs = [f"{initial}:{digest(lead[6])}\n"]

        def idle_after(seq):
            view.until("state", lambda envelope:
                not envelope["state"]["active"] and envelope["state"]["seq"] >= seq)
            return read_boundary(journal)

        first = ProtectedHistoryTests.wait_event(self, journal, "turn_completed")
        before = idle_after(first["seq"])
        self.server.long_action = "fail"
        failed_text = "Fixture prompt for provider failure"
        direct = view.direct_request(failed_text, before)
        view.send(**direct)
        accepted = view.result(direct["id"])
        self.assertEqual((accepted["status"], accepted["event"], accepted["seq"]),
                         ("committed", "input_received", before["seq"] + 1))
        seq = accepted["seq"]
        wire_sha = digest(failed_text)
        inputs.append(f"{seq}:{before['end']}:{before['sha256']}:{wire_sha}\n")
        terminal = ProtectedHistoryTests.wait_event(self, journal, "turn_failed", after=seq)
        self.assertEqual(terminal["data"]["class"], "provider")
        failed = idle_after(terminal["seq"])
        query = dict(seq=seq, predecessor=before, wire_sha256=wire_sha)

        def prove(bound, **changes):
            return self.public_display(journal, setup, inputs, bound,
                                       failed_direct=dict(query, **changes))

        proof = prove(failed)
        self.assertEqual(set(proof),
                         {"type", "session", "request", "page_watermark", "turn_id", "failed_seq"})
        self.assertEqual((proof["type"], proof["turn_id"], proof["failed_seq"]),
                         ("protected_failed_direct", terminal["data"]["turn_id"], terminal["seq"]))
        for bad in (dict(wire_sha256="0" * 64),
                    dict(predecessor=dict(before, sha256="0" * 64)), dict(seq=initial)):
            self.assertEqual(prove(failed, **bad)["type"], "coverage_hold")
        self.assertEqual(self.public_display(journal, setup, inputs[:-1], failed,
                                             failed_direct=query)["type"], "coverage_hold")
        self.assertEqual(self.public_display(journal, setup, inputs, failed, failed_direct=query,
                                             activity=True)["type"], "coverage_hold")

        for bound, guard, detail in (
                (before, {}, "stale direct input frontier"),
                (failed, {"protected_direct_revision": "0" * 64},
                 "protected direct observation is stale")):
            refused = view.direct_request("Reject a stale conditional submission", bound, **guard)
            view.send(**refused)
            denied = view.result(refused["id"])
            self.assertEqual((denied["status"], denied["seq"], denied["event"]),
                             ("rejected", 0, detail))
        self.assertEqual(read_boundary(journal), failed)

        self.server.long_action = None
        ordinary = f"New ordinary prompt with {GATEWAY_KEY}"
        request = view.submit(ordinary)
        received = view.result(request)
        self.assertEqual((received["status"], received["event"], received["seq"]),
                         ("committed", "input_received", failed["seq"] + 1))
        self.assertNotIn("expected", received)
        self.assertEqual(view.receipt(request), received)
        seq = received["seq"]
        closed = ProtectedHistoryTests.wait_event(self, journal, "turn_completed", after=seq)
        latest = idle_after(closed["seq"])
        self.assertEqual(prove(failed)["type"], "coverage_hold")
        self.assertEqual(prove(latest)["type"], "coverage_hold")
        self.assertEqual(self.public_display(journal, setup, inputs, latest)["type"],
                         "coverage_hold")
        inputs.append(f"{seq}:{failed['end']}:{failed['sha256']}:{digest(ordinary)}\n")
        newest = self.public_display(journal, setup, inputs, latest)
        masked = [row for row in newest["rows"] if row["id"] == f"event/{seq}/input_received"]
        self.assertEqual([row["text"] for row in masked], ["New ordinary prompt with <redacted:secret>"])
        self.assertEqual(self.public_display(journal, setup, inputs, latest), newest)

        follow = view.direct_request("Fresh conditional follow-up", latest)
        view.send(**follow)
        direct_again = view.result(follow["id"])
        seq = direct_again["seq"]
        self.assertEqual((direct_again["status"], direct_again["event"], seq),
                         ("committed", "input_received", latest["seq"] + 1))
        inputs.append(f"{seq}:{latest['end']}:{latest['sha256']}:{digest(follow['text'])}\n")
        terminal = ProtectedHistoryTests.wait_event(self, journal, "turn_completed", after=seq)
        grown = idle_after(terminal["seq"])
        older = self.public_display(journal, setup, inputs, grown,
                                    frozen=latest, before=latest["seq"])
        self.assertEqual(older["rows"], newest["rows"])

    def test_public_display_keeps_verified_file_captions_and_masks(self):
        self.server.long_tools = True
        self.server.long_tool_count = 1
        lead, _, initial, _ = self.start_team()
        view, journal, *_ = lead
        setup = self.public_display_setup(journal, initial)
        inputs = [f"{initial}:{digest(lead[6])}\n"]
        private_inputs = []
        self.addCleanup(self.server.gateway_release.set)

        def idle_after(seq):
            return self.watermark(view.until("state", lambda envelope:
                not envelope["state"]["active"] and
                envelope["state"].get("last_completed_response", {}).get("seq", 0) > seq
            )["state"])

        def page(bound, **kwargs):
            return self.public_display(journal, dict(setup, private_inputs=private_inputs),
                                       inputs, bound, **kwargs)

        def send(bound, text, annotation=None):
            fields = {"private_input": annotation} if annotation else {}
            request = view.direct_request(text, bound, **fields)
            view.send(**request)
            receipt = view.result(request["id"])
            self.assertEqual((receipt["status"], receipt["event"]), ("committed", "input_received"))
            seq = receipt["seq"]
            self.assertEqual(seq, bound["seq"] + 1)
            suffix = f"{seq}:{bound['end']}:{bound['sha256']}:{digest(text)}"
            if annotation:
                self.assertEqual(receipt["expected"]["private_input_sha256"],
                                 private_digest(annotation))
                private_inputs.append(dict(seq=seq, private_input=annotation))
                inputs.append(f"file:{suffix}:{private_digest(annotation)}\n")
            else:
                inputs.append(suffix + "\n")
            return seq

        first = idle_after(initial)
        earlier = self.public_display(journal, setup, inputs, first)
        self.assertEqual(earlier["type"], "protected_public_page")
        path, second, later = "/fixture/file-1", "/fixture/file-2", "/fixture/file-3"
        caption = f"Read café {path}"
        annotation = dict(visible_bytes=len(caption.encode()), literals=[path, second])
        self.server.gateway_seen.clear()
        self.server.gateway_release.clear()
        with self.server.lock:
            self.server.long_tool_start = 1 + sum(path == GATEWAY_PATH
                                                   for path, _ in self.server.calls)
            self.server.long_tool_text = f"Read {second} using {CODEX_KEY}"
        self.server.gateway_final_text = f"Echo {path} and {second} and {GATEWAY_KEY}"
        seq = send(first, f"{caption}\n[private fixture]\n{path}\n{second}", annotation)
        self.assertTrue(self.server.gateway_seen.wait(7))

        active = read_boundary(journal)
        in_flight = page(active)
        self.assertEqual(in_flight["type"], "protected_public_page", in_flight)
        rows = self.display_messages(in_flight)
        self.assertEqual(rows[:-2], self.display_messages(earlier))
        attached = rows[-2]
        self.assertEqual((attached["id"], attached["text"]),
                         (f"event/{seq}/input_received", "Read café <redacted:secret>"))
        self.assertEqual(rows[-1]["text"], "Read <redacted:secret> using <redacted:secret>")
        self.assertTrue(any(row["text"] == "Tool finished" for row in in_flight["rows"]))
        for bad in (None, [dict(seq=seq + 1, private_input=annotation)],
                    [dict(seq=seq, private_input=dict(annotation, literals=[path]))]):
            wrong = dict(setup, private_inputs=bad) if bad else setup
            denied = self.public_display(journal, wrong, inputs, active)
            self.assertEqual(denied, dict(type="coverage_hold", reason="unsupported", rows=[]))
        crossed = dict(annotation, visible_bytes=len("Read café /".encode()))
        crossed_setup = dict(setup, private_inputs=[dict(seq=seq, private_input=crossed)])
        crossed_inputs = [inputs[0], inputs[-1].replace(private_digest(annotation),
                                                        private_digest(crossed))]
        self.assertEqual(self.public_display(journal, crossed_setup, crossed_inputs, active),
                         dict(type="coverage_hold", reason="unsupported", rows=[]))
        stale = [inputs[0], inputs[-1].replace(first["sha256"], "0" * 64)]
        self.assertEqual(self.public_display(journal, dict(setup, private_inputs=private_inputs),
                                             stale, active),
                         dict(type="coverage_hold", reason="unsupported", rows=[]))

        self.server.gateway_release.set()
        closed = idle_after(seq)
        reloaded = page(closed)
        closed_rows = self.display_messages(reloaded)
        self.assertEqual(closed_rows[:-1], rows)
        self.assertEqual(closed_rows[-1]["text"],
                         "Echo <redacted:secret> and <redacted:secret> and <redacted:secret>")
        self.assertEqual(page(closed), reloaded)

        self.server.gateway_final_text = f"Echo {later} and {path}"
        file_only = send(closed, "[private fixture]\n" + later,
                         dict(visible_bytes=0, literals=[later]))
        second_cut = idle_after(file_only)
        self.server.gateway_final_text = f"Keep masking {later} and {second}"
        plain = send(second_cut, f"Plain follow-up quoting {later}")
        latest = idle_after(plain)
        newest = page(latest)
        self.assertEqual(self.public_display(journal,
            dict(setup, private_inputs=private_inputs, read_steps=1), inputs, latest), newest)
        rows = self.display_messages(newest)
        self.assertEqual(rows[:-4], closed_rows)
        self.assertEqual([(row["role"], row["text"]) for row in rows[-4:]], [
            ("user", ""),
            ("assistant", "Echo <redacted:secret> and <redacted:secret>"),
            ("user", "Plain follow-up quoting <redacted:secret>"),
            ("assistant", "Keep masking <redacted:secret> and <redacted:secret>"),
        ])
        self.assertEqual(rows[-4]["id"], f"event/{file_only}/input_received")
        older = page(latest, frozen=closed, before=closed["seq"])
        self.assertEqual(self.display_messages(older), closed_rows)
        for checked in (in_flight, reloaded, newest, older):
            wire = json.dumps(checked)
            for literal in (path, second, later, "[private fixture]", "private_inputs"):
                self.assertNotIn(literal, wire)

        manifest = "".join(f"{row['seq']}:{private_digest(row['private_input'])}\n"
                           for row in private_inputs)
        commitment = dict(count=len(private_inputs), sha256=digest(manifest))
        windowed = dict(setup, read_steps=1, private_inputs_window=commitment)

        for mode, expected in (("matching", newest), ("exact-fit", newest),
                               ("crossed-digest", dict(type="coverage_hold", reason="contradiction",
                                                       rows=[])),
                               ("replayed-offset", dict(type="coverage_hold", reason="contradiction",
                                                       rows=[])),
                               ("over-limit", dict(type="coverage_hold", reason="contradiction",
                                                   rows=[]))):
            with self.subTest(window=mode):
                offsets = []

                def answer(frame):
                    offset = frame["offset"]
                    self.assertEqual(frame, dict(type="display_inputs_needed",
                        session=journal.parent.name, request=newest["request"],
                        kind="private_inputs", offset=len(offsets)))
                    offsets.append(offset)
                    repeated = mode == "replayed-offset" and offset
                    reply = dict(type="display_inputs", kind="private_inputs",
                                 offset=0 if repeated else offset,
                                 entries=[private_inputs[offset]])
                    wire = json.dumps(reply, separators=(",", ":"))
                    if mode == "exact-fit" or mode == "over-limit":
                        wire = wire.ljust(32767 + (mode == "over-limit"))
                    return wire

                offered = windowed
                if mode == "crossed-digest":
                    offered = dict(windowed, private_inputs_window=dict(commitment, sha256="0" * 64))
                with self.public_display_connection(journal, offered, answer) as (ready, read):
                    self.assertEqual(ready["read_steps"], 1)
                    self.assertEqual(read(newest["request"]), expected)
                self.assertEqual(offsets, [0] if mode == "over-limit" else [0, 1])

        demands = []
        wanted = None

        def fresh_windows(frame):
            self.assertEqual(frame["request"], wanted)
            self.assertEqual(frame["offset"], 0)
            demands.append(frame["kind"])
            return json.dumps(dict(type="display_inputs", kind="private_inputs",
                                   offset=0, entries=private_inputs))

        with self.public_display_connection(journal, windowed, fresh_windows) as (_, read):
            for expected in (newest, older, newest):
                wanted = expected["request"]
                self.assertEqual(read(wanted), expected)
        self.assertEqual(demands, ["private_inputs"] * 3)

        for bad in (dict(windowed, private_inputs=private_inputs), dict(windowed, read_steps=0)):
            self.assertEqual(self.public_display_exchange(journal, bad, []),
                             [dict(type="error", code="unavailable")])

        extra = dict(seq=latest["seq"] + 1, private_input=annotation)
        unconsumed = self.public_display(journal,
            dict(setup, private_inputs=[*private_inputs, extra]), inputs, latest)
        self.assertEqual(unconsumed, dict(type="coverage_hold", reason="unsupported", rows=[]))
        invalid_setup = {"type": "error", "code": "unavailable"}
        for invalid in ([private_inputs[0], private_inputs[0]], private_inputs[::-1],
                        [dict(seq=initial, private_input=annotation)]):
            self.assertEqual(self.public_display(journal, dict(setup, private_inputs=invalid),
                                                 inputs, latest), invalid_setup)

    def test_public_display_reads_frozen_page_after_overflow_and_cancel(self):
        self.assert_public_display_retains_history(failed=False, preview_items=101)

    def test_public_display_preserves_row_times_across_pages(self):
        self.assert_public_display_retains_history(failed=False, pages_only=True)

    @staticmethod
    def display_messages(page):
        return [row for row in page["rows"] if row["role"] != "tool"]

    def public_display_setup(self, journal, initial=None, *, startup=None, witness=None):
        login = self.auth / "codex.chatgpt.json"
        stat = login.stat()
        sec, nanos = divmod(stat.st_ctime_ns, 1_000_000_000)
        revision = f"{REVISION}.{stat.st_dev}.{stat.st_ino}.{sec}.{nanos}"
        login_witness = hashlib.sha256(revision.encode()).hexdigest()
        root = journal.parents[3]
        configuration = root / "frozen.ini"
        anchor = dict(startup=startup, witness=witness) if startup else dict(initial_seq=initial)
        return dict(config=str(configuration),
                    config_sha256=hashlib.sha256(configuration.read_bytes()).hexdigest(),
                    auth_dir=str(self.auth),
                    auth_directory=ProtectedHistoryTests.file_identity(self.auth),
                    auth_revision_sha256=login_witness, **anchor)

    def public_display(self, journal, setup, inputs, bound, *, frozen=None, before=0, activity=False,
                       goal_objective=None, failed_direct=None, timer_wakes=False,
                       future_timer=False, goal_field=None, session_timing=False):
        identify = ProtectedHistoryTests.file_identity
        frozen = frozen or bound
        request = dict(watermark=bound, directory=identify(journal.parent),
                       journal=identify(journal), through=frozen["seq"], before=before,
                       input_sha256=hashlib.sha256("".join(inputs).encode()).hexdigest())
        if future_timer:
            request["future_timer"] = 1
        if failed_direct is not None:
            request["failed_direct"] = failed_direct
        elif goal_objective is not None:
            request["goal_objective"] = goal_objective
        elif not future_timer and not before and "room" not in setup:
            request["timing"] = 2 if session_timing else 1
        if goal_field is not None:
            request["goal_field"] = goal_field
        if activity:
            request["activity"] = 1
        if timer_wakes:
            request["timer_wakes"] = int(timer_wakes)
        reply = self.public_display_exchange(journal, setup, [request])
        if reply == [{"type": "error", "code": "unavailable"}]:
            return reply[0]
        ready, page = reply
        expected = {"type": "display_ready", "session": journal.parent.name}
        if "startup" not in setup:
            expected["timer_wakes"] = 1
        if setup.get("timer_due") == 1:
            expected["timer_due"] = 1
        if setup.get("read_steps") == 1:
            expected["read_steps"] = 1
        self.assertEqual(ready, expected)
        if page["type"] in ("protected_public_page", "protected_goal_objective", "protected_goal_field",
                            "protected_failed_direct", "protected_future_timer"):
            self.assertEqual((page["request"], page["page_watermark"]), (request, frozen))
        return page

    def public_display_exchange(self, journal, setup, requests):
        root = journal.parents[3]
        helper = subprocess.run(
            [str(self.display_reader), "--internal-history-v1", str(root / "state"), journal.parent.name,
             "display"], input="".join(json.dumps(frame) + "\n"
                                      for frame in [setup, *requests]).encode(),
            capture_output=True, timeout=10, cwd=root, env={"HOME": str(root)})
        self.assertEqual(helper.returncode, 0)
        self.assert_masked(helper.stdout.decode())
        return [json.loads(line) for line in helper.stdout.splitlines()]

    @contextmanager
    def public_display_connection(self, journal, setup, window_reply=None, *, read_costs=None):
        root = journal.parents[3]
        with subprocess.Popen(
            [str(self.display_reader), "--internal-history-v1", str(root / "state"),
             journal.parent.name, "display"], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
            cwd=root, env={"HOME": str(root)}, text=True,
        ) as helper:
            def bytes_read():
                stats = Path(f"/proc/{helper.pid}/io").read_text().splitlines()
                return int(next(line.split()[1] for line in stats if line.startswith("rchar:")))

            def exchange(frame):
                before = bytes_read() if read_costs is not None else 0
                wire = json.dumps(frame)
                while True:
                    helper.stdin.write(wire + "\n")
                    helper.stdin.flush()
                    line = helper.stdout.readline()
                    self.assert_masked(line)
                    reply = json.loads(line)
                    if reply["type"] != "display_inputs_needed" or window_reply is None:
                        if read_costs is not None:
                            read_costs.append(bytes_read() - before)
                        return reply
                    wire = window_reply(reply)

            try:
                yield exchange(setup), exchange
            finally:
                helper.stdin.close()
                self.assertEqual(helper.wait(timeout=10), 0)

    def test_large_protected_groups_keep_text_when_timestamps_fill_the_page(self):
        rows = 30
        # Size the response for the existing HTML-escaped public page budget.
        # The same large response and its input also cross the strict budget
        # once all optional timestamps are present.
        empty_rows = [dict(id="0" * 32 + f"/{i}", role="assistant", text="")
                      for i in range(rows)]
        metadata = sum(len(json.dumps(row, separators=(",", ":"))) + 65 for row in empty_rows)
        text_bytes = (512 * 1024 - 1024 - 2 * 160 - 192 - metadata) // 6
        width, extra = divmod(text_bytes, rows)
        texts = ["<" * (width + (i < extra)) for i in range(rows)]
        self.server.page_budget_body = page_budget_response(texts)
        lead, _, initial, _ = self.start_team()
        view, journal, *_ = lead
        setup = self.public_display_setup(journal, initial)
        digest = hashlib.sha256(lead[6].encode()).hexdigest()
        inputs = [f"{initial}:{digest}\n"]
        anchor = {"initial": {"seq": initial, "id": lead[5]}}

        def finish(seq):
            state = view.until("state", lambda row: not row["state"]["active"] and
                               row["state"].get("last_completed_response", {}).get("seq", 0) >
                               seq)["state"]
            return self.watermark(state)

        def assert_rows(page):
            answers = [row for row in page["rows"] if row["role"] == "assistant"]
            self.assertEqual([row["text"] for row in answers], texts)
            dated = [row for row in answers if "timestamp" in row]
            self.assertGreater(len(dated), 0)
            self.assertLess(len(dated), rows)
            return dated

        bound = finish(initial)
        strict = self.protected(lead, bound, anchor, timing=True, final=True)
        display = self.public_display(journal, setup, inputs, bound)
        self.assertEqual([(page["type"], page.get("reason")) for page in (strict, display)],
                         [("protected_turns_page", None), ("protected_public_page", None)])
        strict_dated, display_dated = assert_rows(strict), assert_rows(display)
        self.assertEqual(self.protected(lead, bound, anchor)["rows"], strict["rows"])
        self.assertEqual(self.public_display(journal, setup, inputs, bound)["rows"], display["rows"])

        send = view.direct_request("Next bounded page", bound)
        view.send(**send)
        receipt = view.result(send["id"])
        self.assertEqual(receipt["status"], "committed")
        seq = receipt["seq"]
        digest = hashlib.sha256(send["text"].encode()).hexdigest()
        inputs.append(f"{seq}:{bound['end']}:{bound['sha256']}:{digest}\n")
        latest = finish(seq)
        strict_new = self.protected(lead, latest, anchor)
        display_new = self.public_display(journal, setup, inputs, latest, activity=True)
        self.assertTrue(strict_new["more"])
        self.assertTrue(display_new["more"])
        older = self.protected(lead, latest, anchor, through=latest["seq"],
                               before=strict_new["next_before"])
        public_older = self.public_display(journal, setup, inputs, latest,
                                          before=display_new["next_before"])
        self.assertEqual(older["rows"], strict["rows"])
        # Older can also fit the input because it carries no timing metadata.
        self.assertEqual(public_older["rows"][0]["id"], f"event/{initial}/input_received")
        self.assertEqual(public_older["rows"][1:], display["rows"])
        events = read_events(journal)
        self.assert_row_timestamps(events, dict(strict, rows=strict_dated))
        self.assert_row_timestamps(events, dict(display, rows=display_dated))

        newest_request = display_new["request"]
        older_request = public_older["request"]
        ready, first, repeat, warm_older = self.public_display_exchange(
            journal, setup, [newest_request, newest_request, older_request])
        self.assertEqual(ready, dict(type="display_ready", session=journal.parent.name, timer_wakes=1))
        self.assertEqual((first, repeat, warm_older), (display_new, display_new, public_older))

        seq_before_append = latest["seq"]
        send = view.direct_request("Next native cut", latest)
        view.send(**send)
        receipt = view.result(send["id"])
        self.assertEqual(receipt["status"], "committed")
        seq = receipt["seq"]
        self.assertGreater(seq, seq_before_append)
        digest = hashlib.sha256(send["text"].encode()).hexdigest()
        inputs.append(f"{seq}:{latest['end']}:{latest['sha256']}:{digest}\n")
        advanced = finish(seq)
        frozen_older = self.public_display(journal, setup, inputs, advanced, frozen=latest,
                                           before=display_new["next_before"])
        self.assertEqual(frozen_older["type"], "protected_public_page")
        self.assertEqual(frozen_older["rows"], public_older["rows"])
        self.assertEqual(frozen_older["page_watermark"], latest)
        advanced_new = self.public_display(journal, setup, inputs, advanced, activity=True)
        self.assertEqual(advanced_new["type"], "protected_public_page")
        _, warm, changed, recovered, appended, old = self.public_display_exchange(journal, setup, [
            newest_request, dict(newest_request, input_sha256="0" * 64),
            newest_request, advanced_new["request"], frozen_older["request"],
        ])
        self.assertEqual((warm, recovered), (display_new, display_new))
        self.assertEqual(changed["type"], "coverage_hold")
        self.assertEqual((appended, old), (advanced_new, frozen_older))

        copied = self.root / "page-index" / "state" / "sessions" / journal.parent.name
        copied.mkdir(mode=0o700, parents=True)
        for parent in copied.parents[:3]:
            parent.chmod(0o700)
        copied_journal = copied / journal.name
        copied_index = copied / "history.idx"
        shutil.copy2(journal, copied_journal)
        shutil.copy2(journal.with_name("history.idx"), copied_index)

        def verify_copy():
            return self.public_display(copied_journal, setup, inputs, advanced, frozen=latest,
                                       before=display_new["next_before"])

        valid_index = copied_index.read_bytes()
        copied_new = self.public_display(copied_journal, setup, inputs, advanced, activity=True)
        self.assertEqual(copied_new["type"], "protected_public_page")
        with self.public_display_connection(copied_journal, setup) as (_, read):
            request = copied_new["request"]
            self.assertEqual(read(request), copied_new)
            copied_index.write_bytes(valid_index[:112])
            self.assertEqual(read(request)["type"], "coverage_hold")
            self.assertEqual(verify_copy()["type"], "coverage_hold")
            copied_index.write_bytes(valid_index)
            self.assertEqual(verify_copy()["rows"], public_older["rows"])
            self.assertEqual(read(request), copied_new)
            gateway = journal.parents[3] / "key"
            gateway.write_text("changed-fixture-key\n")
            self.assertEqual(read(request)["type"], "coverage_hold")
            gateway.write_text(GATEWAY_KEY + "\n")
            self.assertEqual(read(request), copied_new)
            with copied_journal.open("r+b") as damaged:
                damaged.seek(latest["end"] - 1)
                last = damaged.read(1)
                damaged.seek(-1, os.SEEK_CUR)
                damaged.write(bytes([last[0] ^ 1]))
            self.assertEqual(read(request)["type"], "coverage_hold")
            self.assertEqual(verify_copy()["type"], "coverage_hold")
            shutil.copy2(journal, copied_journal)
            self.assertEqual(read(request), copied_new)
            replacement = copied_journal.with_suffix(".replacement")
            shutil.copy2(copied_journal, replacement)
            replacement.replace(copied_journal)
            self.assertEqual(read(request)["type"], "coverage_hold")

    def assert_public_display_retains_history(self, *, failed, preview_items=1, pages_only=False):
        self.server.long_tools = True
        self.server.held_prefix_items = preview_items
        self.server.gateway_release.clear()
        login = self.auth / "codex.chatgpt.json"
        lead, _, initial, _ = self.start_team()
        view, journal, *_ = lead
        root = journal.parents[3]
        setup = self.public_display_setup(journal, initial)
        login_witness = setup["auth_revision_sha256"]

        text_sha = hashlib.sha256(lead[6].encode()).hexdigest()
        inputs = [f"{initial}:{text_sha}\n"]
        displayed = []

        def display(bound, *, frozen=None, before=0, valid_inputs=True):
            witnessed = inputs if valid_inputs else []
            page = self.public_display(journal, setup, witnessed, bound, frozen=frozen, before=before)
            if page["type"] == "protected_public_page":
                displayed.append(page)
            return page

        def send_after(bound, text):
            send = view.direct_request(text, bound)
            view.send(**send)
            receipt = view.result(send["id"])
            self.assertEqual(receipt["status"], "committed", receipt)
            seq = receipt["seq"]
            text_sha = hashlib.sha256(send["text"].encode()).hexdigest()
            return seq, f"{seq}:{bound['end']}:{bound['sha256']}:{text_sha}\n"

        self.assertTrue(self.server.gateway_seen.wait(7))
        active = view.until("state", lambda row: row["state"]["active"] and
                            row["state"].get("last_completed_response", {}).get("seq", 0) > initial)
        working = display(self.watermark(active["state"]))
        self.assertEqual(working["type"], "protected_public_page", working)
        self.assert_turn_timing(journal, working)
        self.assertEqual({key: value for key, value in working["rows"][0].items() if key != "timestamp"}, {
            "id": f"event/{initial}/input_received", "role": "user",
            "text": "fixture Team input <redacted:secret> then <redacted:secret>"})
        self.assertIsNone(working["final_id"])
        self.assertEqual([row["text"] for row in self.display_messages(working)[1:]],
                         ["Public commentary <redacted:secret> then <redacted:secret>"])
        self.server.gateway_release.set()
        idle = view.until("state", lambda row:
            not row["state"]["active"] and row["state"]["seq"] > active["state"]["seq"])["state"]
        bound = self.watermark(idle)
        closed = display(bound)
        self.assertEqual(closed["type"], "protected_public_page", closed)
        self.assert_turn_timing(journal, closed, "turn_completed")
        self.assertEqual(working["timing"]["started_at_ms"], closed["timing"]["started_at_ms"])
        self.assertEqual(self.display_messages(closed)[:2], self.display_messages(working))
        self.assertEqual([row["text"] for row in self.display_messages(closed)[2:]],
                         ["Public final <redacted:secret> then <redacted:secret>"])
        self.assertEqual(closed["final_id"], closed["rows"][-1]["id"])
        markers = [record for record in read_events(journal)
                   if record["type"] in ("tool_started", "tool_finished")]
        self.assertEqual(len(markers), 100)
        strict = self.protected(lead, bound, {"initial": {"seq": initial, "id": lead[5]}})
        if strict["type"] == "coverage_hold":
            self.assertEqual(strict, {"type": "coverage_hold", "reason": "unsupported", "rows": []})
        else:
            self.assertEqual(strict["type"], "protected_turns_page")
            self.assertEqual(len(strict["proofs"]), 1)

        seq, witness = send_after(bound, f"Next public request {CODEX_KEY} then {GATEWAY_KEY}")
        idle = view.until("state", lambda row: not row["state"]["active"] and
                          row["state"].get("last_completed_response", {}).get("seq", 0) >
                          seq)["state"]
        followed = self.watermark(idle)
        self.assertEqual(display(followed)["type"], "coverage_hold")
        inputs.append(witness)
        latest = display(followed)
        self.assertEqual(latest["type"], "protected_public_page", latest)
        latest_messages = self.display_messages(latest)
        self.assertEqual(latest_messages[:3], self.display_messages(closed))
        self.assertEqual({key: value for key, value in latest_messages[3].items() if key != "timestamp"}, {
            "id": f"event/{seq}/input_received", "role": "user",
            "text": "Next public request <redacted:secret> then <redacted:secret>"})
        self.assert_turn_timing(journal, latest, "turn_completed")
        self.assertNotEqual(latest["timing"]["turn_id"], closed["timing"]["turn_id"])
        self.assertEqual(len({row["id"] for row in latest_messages}), 5)
        self.assertEqual(latest["final_id"], latest["rows"][-1]["id"])
        self.assertEqual(display(followed, valid_inputs=False)["type"], "coverage_hold")

        if pages_only:
            older = display(followed, frozen=bound, before=bound["seq"])
            self.assertEqual(older["type"], "protected_public_page")
            self.assertEqual(older["rows"], closed["rows"])
            self.assertEqual(display(followed), latest)
            events = read_events(journal)
            for page in displayed:
                self.assert_row_timestamps(events, page)
            return

        self.server.long_action = "fail" if failed else "correct_then_cancel"
        self.server.gateway_seen.clear()
        self.server.gateway_release.clear()
        seq, witness = send_after(followed, "Unsuccessful public request")
        inputs.append(witness)
        if not failed:
            self.assertTrue(self.server.gateway_seen.wait(7))
            correction = ProtectedHistoryTests.wait_event(self, journal,
                "response_output_correction", after=seq)
            continued = ProtectedHistoryTests.wait_event(self, journal, "response_started",
                                                        after=correction["seq"])
            self.assertIn(correction["data"]["correction_id"], continued["data"]["steering_ids"])
            prefix = ProtectedHistoryTests.wait_event(self, journal, "response_output", after=seq)
            last = prefix if preview_items == 1 else ProtectedHistoryTests.wait_event(
                self, journal, "response_output", after=prefix["seq"] + preview_items - 2)
            self.assertEqual(last["data"]["index"], preview_items - 1)
            self.assertEqual(last["data"]["response_id"], prefix["data"]["response_id"])
            active = view.until("state", lambda row: row["state"]["active"] and
                                row["state"]["seq"] >= last["seq"])["state"]
            preview = display(self.watermark(active))
            self.assertEqual(preview["type"], "protected_public_page", preview)
            for row in preview["rows"]:
                self.assertNotIn(correction["data"]["text"], row["text"])
            if preview_items == 1:
                self.assertEqual(preview["rows"][-1]["text"], "Pending <redacted:secret>")
            else:
                self.assertEqual(self.display_messages(preview)[:-1], latest_messages)
                self.assertEqual({key: value for key, value in preview["rows"][-1].items() if key != "timestamp"}, {
                    "id": f"event/{seq}/input_received", "role": "user",
                    "text": "Unsuccessful public request"})
            self.assertEqual(preview["final_id"], latest["final_id"])
            view.send(type="cancel", generation=view.generation)
            view.until("control")
        close = ProtectedHistoryTests.wait_event(
            self, journal, "turn_failed" if failed else "turn_interrupted", after=seq)
        idle = view.until("state", lambda row: not row["state"]["active"] and
                          row["state"]["seq"] >= close["seq"])["state"]
        self.server.gateway_release.set()
        after_close = self.watermark(idle)
        older = display(after_close, frozen=bound, before=bound["seq"])
        self.assertEqual(older["type"], "protected_public_page", older)
        self.assertEqual((older["rows"], older["final_id"]), (closed["rows"], closed["final_id"]))
        newest = display(after_close)
        self.assertEqual(newest["type"], "protected_public_page", newest)
        self.assertEqual(self.display_messages(newest)[:-1], latest_messages)
        self.assertEqual({key: value for key, value in newest["rows"][-1].items() if key != "timestamp"}, {
            "id": f"event/{seq}/input_received", "role": "user",
            "text": "Unsuccessful public request"})
        self.assertEqual(newest["final_id"], latest["final_id"])
        events = read_events(journal)
        for page in displayed:
            self.assert_row_timestamps(events, page)

        key = root / "key"
        key.write_text("changed-fixture-key\n")
        self.assertEqual(display(after_close)["type"], "coverage_hold")
        key.write_text(GATEWAY_KEY + "\n")
        self.assertEqual(display(after_close)["type"], "protected_public_page")
        del setup["auth_revision_sha256"]
        self.assertEqual(display(after_close), {"type": "error", "code": "unavailable"})
        setup["auth_revision_sha256"] = login_witness
        login.unlink()
        self.write_credential(3600, access=RENEWED_KEY, revision="4" * 32)
        self.assertEqual(display(after_close), {"type": "error", "code": "unavailable"})
        self.assert_turn_timing(journal, newest, close["type"])
        self.assertNotIn("timing", older)

    def start_fixed_primary(self, direct, *, recovery=False, peer_recovery=False,
                            retry_limit=None):
        self.server.direct = bool(direct)
        self.server.fixed_primary = True
        lead = self.owner("lead", direct=direct, fixed_primary=True, goal_policy=True,
                          recovery=recovery, retry_limit=retry_limit)
        peer = self.owner("peer", peer=True, direct=direct, recovery=peer_recovery,
                          retry_limit=retry_limit)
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

    def assert_protected_provider_failure(self, origin, *, room_effect=None):
        self.server.gateway_handler = lambda handler, *_: handler.reply(
            response(text="Earlier fixture answer"))
        lead, peer, initial, _ = self.start_fixed_primary(None, recovery=True,
                                                         peer_recovery=True, retry_limit=1)
        target = peer if origin == "peer" else lead
        sender = lead if target is peer else peer
        view, journal, *_ = target
        anchor = ({"startup": view.states[-1]["startup"]} if target is peer else
                  {"initial": {"seq": initial, "id": lead[5]}})
        counter = journal.parents[3] / "provider-failure-counter"
        shell = f"printf 'effect\\n' >> {shlex.quote(str(counter))}"
        tool = origin != "peer"
        prior_calls = len(self.server.calls)

        def reject(handler, _packet, count):
            if tool and count == prior_calls + 1:
                if room_effect == "topic":
                    reply = tool_response(count, name="irc_topic",
                                          arguments={"topic": "Synthetic queued topic"})
                elif room_effect == "message":
                    reply = tool_response(count, name="irc_send",
                                          arguments={"text": "Single fixture Room effect"})
                else:
                    reply = tool_response(count, arguments={"command": shell})
                return handler.reply(reply)
            return handler.reply({"error": {"code": "rate_limit_exceeded"}}, 429, retry_after=1)

        self.server.gateway_handler = reject
        before = read_boundary(journal)
        prompt = f"Ordinary fixture input {GATEWAY_KEY}"
        if origin == "submit":
            if room_effect:
                request = view.submit(prompt)
            else:
                direct = view.direct_request(prompt, before)
                view.send(**direct)
                request = direct["id"]
            result = view.result(request)
            self.assertEqual((result["status"], result["event"]), ("committed", "input_received"))
        else:
            self.send_room(sender, f"@{origin} {prompt}", self.joined_room(sender))
        _, rows = self.gateway_closed(target, before["seq"] + 1)
        kind = "input_received" if origin == "submit" else "irc_admitted"
        admission, = (row for row in rows if row["type"] == kind and
                      (kind == "input_received" or row["data"].get("input")))
        close, = (row for row in rows if row["type"] == "turn_failed")
        self.assertEqual(close["data"]["class"], "provider")
        if origin != "submit":
            source, = admission["data"]["sequences"]
            original, = (row for row in rows if row["type"] == "irc_event_v2" and
                         row["seq"] == source)
            self.assertTrue(original["data"]["input"])
            self.assertIn("Ordinary fixture input <redacted:secret>", original["data"]["text"])
        requests = self.server.calls[prior_calls:]
        self.assertEqual([path for path, _ in requests], [GATEWAY_PATH] * (2 + tool))
        self.assertEqual(requests[-2][1]["input"], requests[-1][1]["input"])
        if room_effect:
            finished, = (row["data"]["result"] for row in rows
                         if row["type"] == "tool_finished")
            self.assertEqual(finished["status"], "succeeded", finished)
            if room_effect == "message":
                self.room_message(peer, "Single fixture Room effect")
        elif tool:
            self.assertEqual(counter.read_text(), "effect\n")
        failed_cut = read_boundary(journal)
        if origin == "submit" and not room_effect:
            seq = admission["seq"]
            self.assertEqual(seq, before["seq"] + 1)
            wire_sha = digest(prompt)
            inputs = [f"{initial}:{digest(lead[6])}\n",
                      f"{seq}:{before['end']}:{before['sha256']}:{wire_sha}\n"]
            setup = self.public_display_setup(journal, initial)
            query = dict(seq=seq, predecessor=before, wire_sha256=wire_sha)
            bound_query = dict(query, request_id=request, instance=view.capabilities["instance"])
            lookup = self.public_display(journal, setup, inputs, failed_cut,
                                         failed_direct=bound_query)
            self.assertEqual((lookup["type"], lookup["failed_seq"]),
                             ("protected_failed_direct", close["seq"]))
            stepped = dict(setup, read_steps=1)
            self.assertEqual(self.public_display(journal, stepped, inputs, failed_cut,
                                                 failed_direct=lookup["request"]["failed_direct"]),
                             lookup)
            timed = dict(lookup["request"], timing=2)
            _, refused = self.public_display_exchange(journal, stepped, [timed])
            self.assertEqual(refused["type"], "coverage_hold")
            self.assertEqual(refused["rows"], [])
            self.assertEqual(self.public_display(journal, setup, inputs, failed_cut,
                                                 failed_direct=dict(bound_query,
                                                                    extra="unexpected"))["type"],
                             "coverage_hold")
            self.assertEqual(self.public_display(journal, setup, inputs, failed_cut,
                                                 failed_direct=query)["type"], "coverage_hold")
            for field in ("request_id", "instance"):
                with self.subTest(field=field):
                    wrong = "1" * 32 if bound_query[field] != "1" * 32 else "2" * 32
                    for invalid in (wrong, None, "A" * 32):
                        crossed = dict(bound_query, **{field: invalid})
                        self.assertEqual(self.public_display(journal, setup, inputs, failed_cut,
                                                             failed_direct=crossed)["type"],
                                         "coverage_hold")
                    missing = {key: value for key, value in bound_query.items() if key != field}
                    self.assertEqual(self.public_display(journal, setup, inputs, failed_cut,
                                                         failed_direct=missing)["type"],
                                     "coverage_hold")
            receipt, = (proof for proof in self.turn_receipts(journal)
                        if proof["outcome"] == "turn_failed")
            self.assertEqual(receipt["input"], dict(seq=seq, source="submit", request=request))
            self.assertEqual(receipt["instance"], bound_query["instance"])
            copy = self.root / "failed-lookup" / "state" / "sessions" / journal.parent.name
            copy.mkdir(mode=0o700, parents=True)
            for directory in (copy.parent, copy.parent.parent):
                directory.chmod(0o700)
            copied_journal = copy / journal.name
            copied_index = copy / "history.idx"
            with journal.open("rb") as source:
                copied_journal.write_bytes(source.read(receipt["close"]["end"]))
            copied_journal.chmod(0o600)
            copied_index.touch(mode=0o600)
            self.assertEqual(read_boundary(copied_journal), receipt["close"])
            self.assertEqual(self.public_display(copied_journal, setup, inputs, receipt["close"],
                                                 failed_direct=bound_query)["type"],
                             "coverage_hold")
            # Place the same receipt one sequence too late in a valid private copy.
            records = ([dict(type="banner_updated", data=dict(text="Fixture intervening event"))],
                       [dict(type="turn_projection", data=receipt)])
            appended = subprocess.run(
                [str(READER), "--append-pager-fixture", str(copied_journal), str(copied_index)],
                input="".join(json.dumps(batch) + "\n" for batch in records), text=True,
                capture_output=True, check=True, timeout=5)
            delayed = json.loads(appended.stdout.splitlines()[-1])
            self.assertEqual(delayed["seq"], close["seq"] + 2)
            self.assertEqual(read_boundary(copied_journal), delayed)
            self.assertEqual(self.public_display(copied_journal, setup, inputs, delayed,
                                                 failed_direct=bound_query)["type"],
                             "coverage_hold")

        self.server.gateway_handler = lambda handler, *_: handler.reply(
            response(text="Independent fixture answer"))
        if origin == "submit":
            result = view.result(view.submit("Independent fixture input"))
            self.assertEqual(result["status"], "committed")
        else:
            self.send_room(sender, f"@{origin} Independent fixture input",
                           self.joined_room(sender))
        self.gateway_closed(target, failed_cut["seq"] + 1)
        cut = read_boundary(journal)
        if origin == "submit" and not room_effect:
            next_sha = digest("Independent fixture input")
            later_inputs = inputs + [
                f"{result['seq']}:{failed_cut['end']}:{failed_cut['sha256']}:{next_sha}\n"]
            self.assertEqual(self.public_display(journal, setup, later_inputs, cut,
                                                 failed_direct=bound_query)["type"],
                             "coverage_hold")
        receipts = list(self.turn_receipts(journal))
        failed = [receipt for receipt in receipts if receipt["outcome"] == "turn_failed"]
        if room_effect:
            self.assertEqual(failed, [], "unproved Room effect earned a failed receipt")
            self.assertEqual(self.protected(target, cut, anchor)["type"], "coverage_hold")
            self.assertEqual(len(self.server.calls), prior_calls + 4)
            self.release_team(lead, peer)
            return
        self.assertEqual(len(failed), 1, "provider close lacks an adjacent protected receipt")
        receipt, = failed
        self.assertEqual((receipt["close"]["seq"], receipt["turn"], receipt["start"]),
                         (close["seq"], close["data"]["turn_id"], admission["seq"]))
        self.assertEqual(receipt["input"]["seq"], admission["seq"])
        self.assertEqual(receipt["input"]["source"], "submit" if origin == "submit" else "irc")
        self.assertEqual("request" in receipt["input"], origin == "submit")
        self.assertEqual(self.protected(target, receipt["close"], anchor,
                                        reader=self.display_reader)["type"], "coverage_hold")
        page = self.protected(target, failed_cut, anchor, final=True, reader=self.display_reader)
        self.assertEqual(page["type"], "protected_turns_page", page)
        self.assertIsNone(page["final"])
        proof, = (proof for proof in page["proofs"] if proof.get("outcome") == "turn_failed")
        self.assertEqual(proof["receipt"]["seq"], close["seq"] + 1)
        self.assertEqual(proof["input"], receipt["input"])
        expected = ["Tool started", "Tool finished"] if tool else []
        if origin == "submit":
            expected.insert(0, "Ordinary fixture input <redacted:secret>")
        item_ids = {item["id"] for item in proof["items"]}
        self.assertEqual([row["text"] for row in page["rows"] if row["id"] in item_ids], expected)
        newest = self.protected(target, cut, anchor, final=True, reader=self.display_reader)
        self.assertEqual(newest["type"], "protected_turns_page", newest)
        self.assertEqual(newest["rows"][-1]["text"], "Independent fixture answer")
        older = self.protected(target, cut, anchor, before=newest["proofs"][-1]["start"],
                               reader=self.display_reader)
        self.assertEqual(older["type"], "protected_turns_page", older)
        self.assertEqual(older["proofs"], page["proofs"])
        self.assertEqual([(row["id"], row["text"]) for row in older["rows"]],
                         [(row["id"], row["text"]) for row in page["rows"]])
        self.assertEqual(self.role_snapshot(target, cut, anchor)["type"], "coverage_hold")
        self.release_team(lead, peer)
        if origin == "submit":
            stopped, sealed, prepared, _ = self.seal(lead)
            self.assertTrue(prepared["direct_covered"])
            stopped_page = self.protected(stopped, sealed, anchor, sealed=sealed,
                                          final=True, reader=self.display_reader)
            self.assertEqual(stopped_page["type"], "protected_turns_page", stopped_page)
            self.assertEqual(stopped_page["proofs"], newest["proofs"])
            paths = (journal.parent, journal.with_name("lock"), journal)
            identities = ":".join(str(value) for path in paths
                                  for value in (path.stat().st_dev, path.stat().st_ino))
            resume = (identities + ":{seq}:{end}:{sha256}".format(**sealed) +
                      f":{initial}:{lead[5]}:{prepared['auth_revision']}")
            restored, *_ = self.launch("lead", root=journal.parents[3],
                                       resume=(journal.parent.name, resume),
                                       auth_dir=self.auth, environment=self.environment,
                                       goal_policy=True, fixed_primary=True)
            self.assertEqual(self.watermark(restored.states[-1]), sealed)
            self.assertEqual(len(self.server.calls), prior_calls + 3 + tool)

    def test_protected_provider_failure_after_lead_submit(self):
        self.assert_protected_provider_failure("submit")

    def test_protected_provider_failure_after_lead_room_input(self):
        self.assert_protected_provider_failure("lead")

    def test_protected_provider_failure_after_startup_room_input(self):
        self.assert_protected_provider_failure("peer")

    def test_protected_provider_failure_holds_raw_room_send(self):
        self.assert_protected_provider_failure("submit", room_effect="message")

    def test_protected_provider_failure_holds_untracked_room_topic(self):
        self.assert_protected_provider_failure("submit", room_effect="topic")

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

    def test_direct_requires_linked_dispatch_guard(self):
        libraries = subprocess.run(["ldd", str(BINARY)], capture_output=True, text=True,
                                   timeout=5)
        if "libcurl.so" not in libraries.stdout:
            self.skipTest("libcurl version interposition requires a dynamic libcurl fixture")
        source = self.root / "curl_without_prereq.c"
        source.write_text(r'''
#include <curl/curl.h>
#include <dlfcn.h>
#include <stdlib.h>

curl_version_info_data *curl_version_info(CURLversion age)
{
    curl_version_info_data *(*actual)(CURLversion) = dlsym(RTLD_NEXT, "curl_version_info");
    if (!actual) abort();
    curl_version_info_data *linked = actual(age);
    if (!linked || linked->version_num < 0x075000) return linked;
    static _Thread_local curl_version_info_data version;
    version = *linked;
    version.version_num = 0x074f00;
    return &version;
}
''')
        library = self.root / "curl_without_prereq.so"
        headers = subprocess.check_output(["pkg-config", "--cflags", "libcurl"], text=True,
                                          timeout=5)
        subprocess.run([*shlex.split(os.environ.get("CC", "cc")), *shlex.split(headers),
                        "-shared", "-fPIC", str(source), "-ldl", "-o", str(library)],
                       check=True, timeout=15)
        self.environment["LD_PRELOAD"] = str(library)
        self.server.direct = True
        self.owner("solo", direct=True, refused=True, irc_v2=False)
        self.assertEqual(self.server.calls, [])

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
    activity = sys.argv[1:] == ["activity"]
    snapshot = sys.argv[1:] == ["fork-source"]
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
             "test_live_history_keeps_only_receipted_turns_at_the_frozen_bound",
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
        "test_image_tool_preserves_protected_history",
        "test_gateway_retries_clean_rejection_after_tool",
        "test_gateway_retries_complete_stream_rejection_after_tool",
        "test_gateway_overload_cannot_mask_policy_reason",
        "test_gateway_stream_overload_cannot_mask_policy_reason",
        "test_gateway_generic_error_cannot_certify_nested_rejection",
        "test_gateway_generic_error_with_response_id_is_not_request_rejection",
        "test_gateway_failed_snapshot_requires_terminal_state",
        "test_gateway_failed_snapshot_requires_matching_identity",
        "test_gateway_conflicting_nonpolicy_reason_is_not_a_clean_rejection",
        "test_gateway_rejection_after_partial_output_does_not_repeat",
        "test_gateway_transport_backoff_can_be_cancelled",
        "test_gateway_transport_rechecks_authorization_before_reconnect",
        "test_gateway_reconnects_admitted_call_under_update_drain",
        "test_update_interrupt_stops_pending_gateway_reconnect",
        "test_gateway_reconnects_after_clean_idle_timeout",
        "test_gateway_does_not_reconnect_after_hosted_activity",
        "test_gateway_exhausts_retry_before_any_connection",
        "test_gateway_preserves_complete_response_after_trailer_loss",
        "test_gateway_transport_retry_exhaustion_closes_once",
        "test_gateway_transport_retry_off",
        "test_gateway_reconnects_worker_once_after_scoped_assignment",
        "test_gateway_reconnects_after_an_existing_protected_gap",
        "test_gateway_rejection_can_be_cancelled_before_repeat",
        "test_gateway_rejection_rechecks_authorization_after_wait",
        "test_gateway_rejection_does_not_make_retry_a_fresh_fallback",
        "test_gateway_rejection_respects_overload_limit",
        "test_gateway_transient_rejection_respects_turn_budget",
        "test_gateway_conflicting_temporary_classes_do_not_repeat",
        "test_gateway_http_status_does_not_change_structured_retry_budget",
        "test_gateway_aligned_overload_facts_use_overload_budget",
        "test_gateway_rejection_respects_retry_off",
        "test_gateway_rejection_requires_structured_classification",
        "test_gateway_credit_exhaustion_does_not_repeat",
        "test_gateway_reconnects_after_clean_disconnect",
        "test_gateway_accepts_delayed_response",
        "test_gateway_does_not_reconnect_after_visible_output",
        "test_gateway_does_not_reconnect_after_tool_activity",
        "test_gateway_does_not_reconnect_after_split_frame",
        "test_exact_fallback_then_gateway_and_covered_peer_cut",
        "test_fresh_direct_goal_after_settled_provider_failure",
        "test_protected_provider_failure_after_lead_submit",
        "test_protected_provider_failure_after_lead_room_input",
        "test_protected_provider_failure_after_startup_room_input",
        "test_protected_provider_failure_holds_raw_room_send",
        "test_protected_provider_failure_holds_untracked_room_topic",
        "test_protected_provider_failure_holds_pending_room_ack",
        "test_fresh_direct_preserves_future_timer_and_blocked_goal",
        "test_fresh_direct_preserves_recurring_timer_and_blocked_goal",
        "test_gateway_solo_v1_fresh_direct_after_settled_provider_failure",
        "test_long_tool_turn_keeps_history_fallback_and_resume",
        "test_substantive_rows_keep_the_projection_limit",
        "test_legacy_enrollment_gets_one_revision_on_fresh_lead",
        "test_strict_history_keeps_messages_in_a_long_tool_turn",
        "test_history_activity_counts_actual_tools_at_the_verified_cut",
        "test_strict_history_keeps_hosted_search_out_of_the_projection",
        "test_public_display_reads_active_and_closed_long_turn",
        "test_public_display_reads_compacted_startup_peer",
        "test_public_display_keeps_verified_file_captions_and_masks",
        "test_earlier_bound_requires_a_proved_gap",
        "test_retained_provider_failure_proof_and_ordinary_submit",
        "test_first_protected_close_after_checkpoint_at_compaction_start",
        "test_first_protected_close_after_checkpoint_at_compaction_completion",
        "test_public_display_reads_first_turn_during_compaction_with_team_steering",
        "test_compacted_public_display_reads_only_the_selected_goal_objective",
        "test_compacted_room_reads_the_same_public_stream_at_the_active_cut",
        "test_room_reads_after_compaction_of_prior_history",
        "test_room_reads_after_native_timer_wake",
        "test_uncompacted_room_reads_after_native_timer_wake",
        "test_public_display_checks_steering_after_a_compacted_turn",
        "test_public_display_reads_earlier_page_after_provider_failure",
        "test_public_display_reports_startup_peer_timer_until_cancelled",
        "test_public_display_retains_send_after_native_timer_wake",
        "test_public_display_reports_rearmed_recurring_timer",
        "test_public_display_reads_blocked_goal_after_native_timer_wake",
        "test_public_display_holds_goal_matching_a_private_timer_prompt",
        "test_public_display_reads_frozen_page_after_overflow_and_cancel",
        "test_large_protected_groups_keep_text_when_timestamps_fill_the_page",
        "test_shared_renewal_retains_masked_chat_and_cold_proofs",
        "test_denial_never_uses_subscription",
        "test_cancel_never_uses_subscription",
        "test_cancel_during_fallback_catalog_preserves_history",
        "test_missing_daybreak_entitlement_never_sends_response",
        "test_malformed_daybreak_advertisement_cannot_prove_withdrawal",
        "test_fixed_gateway_primary_selection",
        "test_fixed_gateway_hosted_search_keeps_full_protection",
        "test_cold_owner_enrollment_survives_an_unprepared_stop",
        "test_update_owner_enrollment_and_room_stay_held_until_release",
        "test_update_snapshot_ready_for_peers_and_resumed_owners",
        "test_update_drain_keeps_room_and_finishes_admitted_turn",
        "test_update_drain_abort_preserves_paused_goal_and_queue",
        "test_gateway_only_cold_witness_has_no_enrollment",
    )
    if activity:
        cases = ("test_history_activity_counts_actual_tools_at_the_verified_cut",
                 "test_history_activity_keeps_yielded_command_running")
    if snapshot:
        cases = ("test_role_snapshot_retained_compact_and_received_steer",
                 "test_role_snapshot_retained_compact_startup_peer",
                 "test_role_snapshot_strict_compact_and_received_steer",
                 "test_role_snapshot_strict_fixed_fallback",
                 "test_role_snapshot_strict_ready_direct")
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
