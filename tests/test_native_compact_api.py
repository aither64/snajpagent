#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Native compact API contract, capability negotiation and retained failure state."""
import http.server
import json
import os
import subprocess
import sys
import tempfile
import termios
import threading
import time
from pathlib import Path

from store_history import create_legacy, journal_paths, read_events
from test_session_listing import append_event
from test_access_token import response
from test_remote_terminal import RemoteProcess
from tmux_terminal import wait_event_count


class Handler(http.server.BaseHTTPRequestHandler):
    def log_message(self, *_):
        pass

    def reply(self, status, body):
        self.send_response(status)
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        try:
            self.wfile.write(body)
        except (BrokenPipeError, ConnectionResetError):
            pass  # The synchronized cancellation cases deliberately close the caller.

    def do_GET(self):
        assert self.path == "/v1/models", self.path
        if self.server.catalog_delay:
            self.server.catalog_gets += 1
            self.server.catalog_entered.set()
            assert self.server.catalog_release.wait(10)
        if self.server.catalog_status != 200:
            self.reply(self.server.catalog_status, b'{}')
            return
        metadata = dict(getattr(self.server, "catalog_metadata", {"context_window": 1000000}))
        if self.server.v2:
            metadata["native_compaction_protocol"] = "responses_v2"
        body = {"data": [{"id": "gpt-fixture", "metadata": metadata},
                         {"id": "other-model", "metadata": {
                             "native_compaction_protocol": "responses_v2"}}]}
        self.reply(200, json.dumps(body).encode())

    def do_POST(self):
        raw = self.rfile.read(int(self.headers["Content-Length"]))
        body = json.loads(raw)
        assert self.headers.get("Authorization") == "Bearer fixture-secret"
        assert not self.headers.get("ChatGPT-Account-Id")
        if self.path == "/v1/responses/input_tokens":
            self.server.count_requests.append(body)
            tokens = 1024
            if (getattr(self.server, "switch_count", False) and
                    body["model"] == "other-model" and
                    "history-before-switch" in raw.decode() and
                    "switch-current-input" in raw.decode()):
                tokens = 100000
            self.reply(200, json.dumps({"object": "response.input_tokens", "input_tokens": tokens}).encode())
            return
        self.server.requests.append((self.path, body, dict(self.headers), raw))
        if self.path == "/v1/responses":
            if getattr(self.server, "reject_creates", 0):
                self.server.reject_creates -= 1
                self.reply(400, json.dumps({"error": {"code": "context_length_exceeded",
                            "type": "invalid_request_error", "message": "fixture capacity rejection"}}).encode())
                return
            body = response()
            if getattr(self.server, "response_text", None) is not None:
                body = body.replace(b"HTTPS answer once", self.server.response_text.encode())
            if getattr(self.server, "input_usage", None) is not None:
                assert b'"input_tokens": 1' in body and b'"total_tokens": 4' in body
                body = body.replace(b'"input_tokens": 1',
                                    f'"input_tokens": {self.server.input_usage}'.encode())
                body = body.replace(b'"total_tokens": 4',
                                    f'"total_tokens": {self.server.input_usage + 3}'.encode())
            if getattr(self.server, "omit_input_usage", False):
                body = body.replace(b'"input_tokens": 1', b'"input_tokens": null').replace(
                    b'"total_tokens": 4', b'"total_tokens": null')
            self.reply(200, body)
            return
        assert self.path == "/v1/responses/compact", self.path
        if getattr(self.server, "compact_prior_status", 0):
            status, self.server.compact_prior_status = self.server.compact_prior_status, 0
            self.reply(status, json.dumps({"error": {"code": "server_error",
                "type": "server_error", "message": "transient before timeout"}}).encode())
            return
        if getattr(self.server, "compact_timeout", False):
            self.server.compact_timeouts.append(raw)
            if self.server.compact_timeout == "always" or len(self.server.compact_timeouts) == 1:
                if getattr(self.server, "compact_headers", False):
                    self.send_response(200)
                    self.send_header("Content-Type", "application/json")
                    self.send_header("Content-Length", "1000000")
                    self.end_headers()
                # Keep the HTTP body silent beyond the client's request deadline.
                self.server.compact_release.wait(10)
                self.close_connection = True
                return
        if self.server.failure == 429:
            code = getattr(self.server, "failure_code", "proxy_overloaded")
            self.reply(429, json.dumps({"error": {"code": code,
                "type": "rate_limit_error", "message": "fixture compact lane overloaded"}}).encode())
            return
        compact_error = getattr(self.server, "compact_error", None)
        if compact_error:
            self.reply(400, json.dumps(compact_error).encode())
            return
        if self.server.failure:
            error = {"error": {"code": "server_error" if self.server.failure == 500 else "not_found",
                               "type": "server_error", "message": "fixture-native-failure"}}
            self.reply(self.server.failure, json.dumps(error).encode())
            return
        if len(self.server.requests) == getattr(self.server, "compact_delay_at", 0):
            self.server.compact_entered.set()
            assert self.server.compact_release.wait(10)
        capsule = {"type": "compaction", "encrypted_content": "opaque-api-continuation"}
        output = self.server.invalid_output if self.server.invalid_output is not None else [
            {"type": "message", "role": "user", "content": [{"type": "input_text", "text": "retained native window"}]},
            capsule]
        self.reply(200, json.dumps({"object": "response.compaction", "output": output}).encode())


def check_catalogue_cancel(root, journal, server, prefix, env):
    warning = b"compaction interrupted; previous context retained"
    compact_events = ("compaction_started", "compaction_completed", "compaction_interrupted")
    previous = [e for e in read_events(journal) if e["type"] in compact_events]
    for terminal in ("dumb", "xterm-256color"):
        server.requests.clear()
        server.count_requests.clear()
        server.catalog_gets = 0
        server.catalog_entered = threading.Event()
        server.catalog_release = threading.Event()
        server.catalog_delay = True
        trace = root / f"catalogue-{terminal}.trace"
        child = RemoteProcess(
            root, [*prefix, "--resume", journal.parent.name], wrapped=None,
            extra_env={**env, "TERM": terminal, "SNAJPAGENT_TERM_TRACE": str(trace)},
            winsize=(24, 100),
        )
        try:
            child.until("›".encode(), timeout=10)
            os.write(child.master, b"/compact\r")
            assert server.catalog_entered.wait(5), "optional discovery never started"
            mode = termios.tcgetattr(child.slave)[3]
            flags = termios.ICANON | termios.ISIG
            assert mode & flags == (flags if terminal == "dumb" else 0), (terminal, mode)
            os.write(child.master, b"\x03")
            child.until(warning, timeout=10)
            assert not server.requests and not server.count_requests
            server.catalog_release.set()
            os.write(child.master, b"/exit\r")
            child.wait(0)
        finally:
            server.catalog_release.set()
            child.close()
            server.catalog_delay = False
        assert server.catalog_gets == 1, (terminal, server.catalog_gets)
        assert b"provider attempt " not in child.output
        assert not server.requests and not server.count_requests
        assert "src=cancel_line" not in trace.read_text()
        assert [e for e in read_events(journal) if e["type"] in compact_events] == previous


def check(binary):
    for v2, catalog_status in ((False, 200), (False, 404), (False, 405), (True, 200)):
        with tempfile.TemporaryDirectory(prefix="snag-native-api-") as directory:
            root = Path(directory).resolve()
            state = root / "state"
            config = root / "config.ini"
            server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Handler)
            server.requests, server.v2, server.failure = [], v2, 0
            server.count_requests = []
            server.catalog_status = catalog_status
            server.catalog_delay = False
            server.catalog_entered, server.catalog_release = threading.Event(), threading.Event()
            server.invalid_output = None
            thread = threading.Thread(target=server.serve_forever, daemon=True)
            thread.start()
            text = ("[agent]\nmodel=gpt-fixture\nreasoning_effort=xhigh\n"
                    "read_agents_md=false\nmax_turn_retries=0\n"
                    "max_turn_retries_overloaded=1\n"
                    f"[provider fixture]\nbase_url=http://127.0.0.1:{server.server_port}/v1\n"
                    'api_key="fixture-secret"\nconnect_timeout_ms=2000\nrequest_timeout_ms=5000\n'
                    "idle_timeout_ms=3000\nexact_token_count=false\nnative_compaction=true\n"
                    "[ui]\ncolor=never\n")
            if v2:
                text = text.replace("exact_token_count=false", "exact_token_count=true")
            config.write_text(text)
            config.chmod(0o600)
            env = {**os.environ, "PAGER": "", "HOME": str(root), "NO_PROXY": "127.0.0.1",
                   "no_proxy": "127.0.0.1", "SNAJPAGENT_DOTDIR": str(state)}
            env.pop("OPENAI_API_KEY", None)
            prefix = [str(binary), "--dotdir", str(state), "--config", str(config), "-m", "fixture/gpt-fixture"]

            def run(*args, prompt="Keep the original native context.", ok=True):
                result = subprocess.run([*prefix, *args], input=prompt, text=True,
                                        capture_output=True, cwd=root, env=env, timeout=20)
                assert (result.returncode == 0) == ok, (args, result.returncode, result.stderr)
                assert "fixture-secret" not in result.stdout + result.stderr
                return result

            try:
                run("-e")
                journal, = journal_paths(state)
                sid = journal.parent.name
                foreground = server.requests[-1][1]
                server.requests.clear()
                server.count_requests.clear()
                child = RemoteProcess(root, [*prefix, "--resume", sid], wrapped=None,
                                      extra_env=env, winsize=(24, 100))
                try:
                    child.until("›".encode(), timeout=10)
                    os.write(child.master, b"/compact\r")
                    child.until(b"Compacted", timeout=10)
                    os.write(child.master, b"/exit\r")
                    child.wait(0)
                finally:
                    child.close()
                compact, = server.requests
                assert compact[0] == "/v1/responses/compact"
                assert compact[2].get("session_id") == sid
                body = compact[1]
                assert not any(i.get("type") == "compaction_trigger" for i in body["input"])
                if v2:
                    assert body["reasoning"] == foreground["reasoning"]
                    assert body["tools"] == foreground["tools"]
                    assert body["parallel_tool_calls"] == foreground["parallel_tool_calls"]
                    counted = [r for r in server.count_requests if r.get("input") == body["input"]]
                    assert counted and counted[0]["tools"] == body["tools"]
                    assert counted[0]["reasoning"] == body["reasoning"]
                    assert "prompt_cache_key" not in counted[0]
                else:
                    assert "reasoning" not in body and "tools" not in body
                    assert "parallel_tool_calls" not in body
                events = read_events(journal)
                assert events[-1]
                done = [e for e in events if e["type"] == "compaction_completed"]
                assert len(done) == 1 and done[0]["data"]["output"][-1] == {
                    "type": "compaction", "encrypted_content": "opaque-api-continuation"}
                if catalog_status == 200:
                    config.write_text(text)
                    run("--resume", sid, "-e", prompt="Keep this turn for catalogue cancellation.")
                    check_catalogue_cancel(root, journal, server, prefix, env)

                for status in (500, 404, 429):
                    config.write_text(text)
                    server.failure = 0
                    run("--resume", sid, "-e", prompt="Preserve this complete turn: " + "a" * 10000)
                    before = read_events(journal)
                    before_done = [e for e in before if e["type"] == "compaction_completed"]
                    config.write_text(text.replace("native_compaction=true", "native_compaction=true\nauto_compact_input_tokens=1"))
                    server.requests.clear()
                    server.failure = status
                    unavailable = status == 404
                    result = run("--resume", sid, "-e", prompt="Continue with the same context.",
                                 ok=unavailable)
                    diagnostic = {404: "native compaction unavailable", 429: "compact lane overloaded",
                                  500: "fixture-native-failure"}[status]
                    assert diagnostic in result.stderr, result.stderr
                    requests = server.requests[:-1] if unavailable else server.requests
                    assert requests and all(r[0] == "/v1/responses/compact" for r in requests)
                    assert len({r[3] for r in requests}) == 1, "failure changed the source before retry"
                    if status == 429:
                        assert len(requests) == 2, "expected one paced overload retry"
                    if unavailable:
                        assert server.requests[-1][0] == "/v1/responses"
                        assert b"Preserve this complete turn" in server.requests[-1][3]
                    after = read_events(journal)
                    assert after[:len(before)] == before
                    assert [e for e in after if e["type"] == "compaction_completed"] == before_done
                    assert any(e["type"] == "compaction_interrupted" for e in after[len(before):])
                for bad_output in (
                    [{"type": "message", "role": "assistant", "content": "plain-text"}],
                    [{"type": "compaction", "encrypted_content": "valid"}, {"type": "message"}],
                    [{"type": "compaction", "encrypted_content": "valid"},
                     {"type": "message", "role": "user", "content": [{"type": "input_text"}]}],
                    [{"type": "compaction", "encrypted_content": "valid"},
                     {"type": "compaction", "encrypted_content": ""}],
                    [{"type": "compaction", "encrypted_content": "first"},
                     {"type": "compaction", "encrypted_content": "second"}],
                ):
                    server.failure = 0
                    server.invalid_output = bad_output
                    server.requests.clear()
                    before_done = [e for e in read_events(journal) if e["type"] == "compaction_completed"]
                    result = run("--resume", sid, "-e", prompt="Keep native state intact.", ok=False)
                    assert "encrypted" in result.stderr or "compact output" in result.stderr
                    after = read_events(journal)
                    assert [e for e in after if e["type"] == "compaction_completed"] == before_done
                    assert all(r[0] == "/v1/responses/compact" for r in server.requests)
            finally:
                server.shutdown()
                server.server_close()
                thread.join(timeout=5)
    print("Native compact API: capability-scoped parameters, standard API, native output and retained failures: ok")


def check_smaller_model_rate_limit(binary, code="proxy_overloaded"):
    """A busy compact lane must not strand an over-budget smaller-model turn."""
    with tempfile.TemporaryDirectory(prefix="snag-switch-compact-429-") as directory:
        root = Path(directory).resolve()
        state, config = root / "state", root / "config.ini"
        server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Handler)
        server.requests, server.count_requests = [], []
        server.v2, server.failure, server.catalog_status = True, 0, 200
        server.catalog_delay, server.invalid_output, server.switch_count = False, None, True
        server.failure_code = code
        thread = threading.Thread(target=server.serve_forever, daemon=True)
        thread.start()
        config.write_text(
            "[agent]\nmodel=gpt-fixture\nreasoning_effort=xhigh\n"
            "read_agents_md=false\nmax_turn_retries=0\nretry_auto=false\n"
            f"[provider fixture]\nbase_url=http://127.0.0.1:{server.server_port}/v1\n"
            'api_key="fixture-secret"\nexact_token_count=true\nnative_compaction=true\n'
            "[model-limit fixture/gpt-fixture]\nmax_input_tokens=1000000\n"
            "[model-limit fixture/other-model]\nmax_input_tokens=50000\n"
            "[ui]\ncolor=never\n")
        config.chmod(0o600)
        env = {**os.environ, "PAGER": "", "HOME": str(root), "SNAJPAGENT_DOTDIR": str(state),
               "NO_PROXY": "127.0.0.1", "no_proxy": "127.0.0.1", "OPENAI_API_KEY": None}
        prefix = [str(binary), "--dotdir", str(state), "--config", str(config)]
        child = RemoteProcess(root, prefix, wrapped=None, extra_env=env, winsize=(24, 180))
        try:
            child.until("›".encode(), timeout=10)
            os.write(child.master, b"history-before-switch: retain the completed work\r")
            child.until_after(b"once", "›".encode(), timeout=10)
            journal, = journal_paths(state)
            server.requests.clear()
            server.failure = 429
            child.output.clear()
            os.write(child.master, b"/compact\r")
            child.until_after(b"previous context retained", "›".encode(), timeout=10)
            assert [r[0] for r in server.requests] == ["/v1/responses/compact"]
            assert not any(e["type"] == "context_rebased" for e in read_events(journal))
            before = read_events(journal)[-1]["seq"]
            server.requests.clear()
            child.output.clear()
            os.write(child.master, b"/model fixture/other-model/xhigh:default\r")
            child.until_after(b"model for next turn", "›".encode(), timeout=10)
            child.output.clear()
            os.write(child.master, b"switch-current-input: continue the accepted work\r")
            if code != "proxy_overloaded":
                child.until_after(b"turn failed", "›".encode(), timeout=10)
                os.write(child.master, b"/exit\r")
                child.wait(0)
                after = [e for e in read_events(journal) if e["seq"] > before]
                assert not any(e["type"] in ("context_rebased", "turn_completed") for e in after)
                assert sum(e["type"] == "compaction_interrupted" for e in after) == 1
                assert [r[0] for r in server.requests] == ["/v1/responses/compact"]
                print(f"Smaller model {code}: no history fallback or normal request: ok")
                return
            child.until_after(b"once", "›".encode(), timeout=10)
            os.write(child.master, b"/exit\r")
            child.wait(0)
            after = [e for e in read_events(journal) if e["seq"] > before]
            turn, = [e for e in after if e["type"] == "turn_started"]
            done, = [e for e in after if e["type"] == "turn_completed"]
            rebase, = [e for e in after if e["type"] == "context_rebased"]
            assert rebase["data"]["turn_id"] == turn["data"]["turn_id"] == done["data"]["turn_id"]
            assert not any(e["type"] in ("turn_failed", "turn_recovery", "tool_started") for e in after)
            compact = [r for r in server.requests if r[0].endswith("/compact")]
            request, = [r for r in server.requests if r[0] == "/v1/responses"]
            assert len(compact) == 1, len(compact)
            assert request[1]["model"] == "other-model"
            assert b"switch-current-input" in request[3]
            assert b"history-before-switch" not in request[3]
            assert len([e for e in after if e["type"] == "compaction_interrupted"]) == 1
            server.requests.clear()
            result = subprocess.run([*prefix, "--resume", journal.parent.name, "-e"],
                input="Continue after recovered switch.", text=True, capture_output=True,
                env={k: v for k, v in env.items() if v is not None}, cwd=root, timeout=20)
            assert result.returncode == 0, result.stderr
            request, = server.requests
            assert request[1]["model"] == "other-model"
            assert b"history-before-switch" not in request[3]
        finally:
            child.close()
            server.shutdown()
            server.server_close()
            thread.join(timeout=5)
    print("Smaller model: native429, same-turn recovery, retained input and resume: ok")


def check_usage_limit_with_goal(binary, *, goal=True, exit_during_next_compaction=False):
    with tempfile.TemporaryDirectory(prefix="snag-compact-usage-") as directory:
        root = Path(directory).resolve()
        state, config = root / "state", root / "config.ini"
        server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Handler)
        server.requests, server.count_requests = [], []
        server.v2, server.failure, server.catalog_status = False, 0, 200
        server.catalog_delay, server.invalid_output = False, None
        server.failure_code = "usage_limit_reached"
        server.omit_input_usage = True
        if exit_during_next_compaction:
            server.compact_delay_at = 4
            server.compact_entered = threading.Event()
            server.compact_release = threading.Event()
        thread = threading.Thread(target=server.serve_forever, daemon=True)
        thread.start()
        text = ("[agent]\nmodel=gpt-fixture\nread_agents_md=false\nmax_turn_retries=0\n"
                f"[provider fixture]\nbase_url=http://127.0.0.1:{server.server_port}/v1\n"
                'api_key="fixture-secret"\nnative_compaction=true\nexact_token_count=false\n'
                "auto_compact_input_tokens=0\n[ui]\ncolor=never\nresume_history_turns=0\n")
        config.write_text(text)
        config.chmod(0o600)
        env = {**os.environ, "HOME": str(root), "PAGER": "", "NO_PROXY": "127.0.0.1",
               "no_proxy": "127.0.0.1", "OPENAI_API_KEY": None}
        prefix = [str(binary), "--dotdir", str(state), "--config", str(config)]
        child = None
        try:
            journal = create_legacy(state, root, "fixture", "gpt-fixture")
            sid = journal.parent.name
            native_env = {k: v for k, v in env.items() if v is not None}
            for index in range(5):
                result = subprocess.run([*prefix, "--resume", sid, "-e"],
                    input=f"archive-{index}:" + "x" * 24000, text=True, capture_output=True,
                    cwd=root, env=native_env, timeout=15)
                assert result.returncode == 0, result.stderr
            failed_prompt = "preserve this prompt"
            if goal:
                failed_prompt = "Retain completed fixture work."
                append_event(journal, "goal_started", {"goal_id": "a" * 32,
                             "prompt": failed_prompt})
            result = subprocess.run([str(binary), "convert", "--dotdir", str(state)],
                capture_output=True, cwd=root, env=native_env, timeout=15)
            assert result.returncode == 0, result.stderr
            journal = journal.with_name("journal.bin")
            config.write_text(text.replace("auto_compact_input_tokens=0",
                                           "auto_compact_input_tokens=10000"))
            server.requests.clear()
            server.failure = 429
            child = RemoteProcess(root, [*prefix, "--resume", sid], wrapped=None,
                                  extra_env=env, winsize=(24, 180))
            child.until("›".encode(), timeout=10)
            if not goal:
                os.write(child.master, failed_prompt.encode() + b"\r")
            child.until(b"usage_limit_reached", timeout=10)
            time.sleep(1.0)
            assert [r[0] for r in server.requests] == ["/v1/responses/compact"], (
                "quota reissued the compact request without backing off", len(server.requests))
            server.failure = 0
            child.until_after(b"Compacted", b"once", timeout=30)
            if goal:
                # Stop the next goal turn only after proving this one recovered.
                events = read_events(journal)
                interrupted, = [e for e in events if e["type"] == "compaction_interrupted"]
                assert interrupted["data"]["reason"] == "error"
                turn_start = next(e for e in reversed(events)
                                  if e["seq"] < interrupted["seq"] and e["type"] == "turn_started")
                turn_id = turn_start["data"]["turn_id"]
                previous = sum(e["seq"] < interrupted["seq"] and e["type"] == "turn_completed"
                               for e in events)
                settled = wait_event_count(state, "turn_completed", previous + 1)
                assert any(e["seq"] > interrupted["seq"] and e["type"] == "turn_completed" and
                           e["data"]["turn_id"] == turn_id for e in settled), (
                    "compaction recovery did not complete its original turn", turn_id)
                if exit_during_next_compaction:
                    assert server.compact_entered.wait(5), "next goal did not start compaction before exit"
                else:
                    os.write(child.master, b"/goal pause\r")
                    child.until(b"Goal paused", timeout=10)
            os.write(child.master, b"/exit\r")
            child.wait(0)
            events = read_events(journal)
            if goal:
                interrupted = next(e for e in events if e["type"] == "compaction_interrupted")
                recovered = next(e for e in events if e["seq"] > interrupted["seq"] and
                                 e["type"] == "turn_completed" and e["data"]["turn_id"] == turn_id)
                assert [e for e in events if e["seq"] <= recovered["seq"] and
                        e["type"] == "compaction_interrupted"] == [interrupted]
                compact_id = interrupted["data"]["compact_id"]
                attempt = [e for e in events if e["type"] in (
                    "compaction_started", "compaction_interrupted", "compaction_completed") and
                    e["data"]["compact_id"] == compact_id]
                assert [e["type"] for e in attempt] == ["compaction_started", "compaction_interrupted"], (
                    "original compact must have one start and one interruption")
                assert turn_start["seq"] < attempt[0]["seq"] < interrupted["seq"] and attempt[1] == interrupted
                pending = [e for e in events if interrupted["seq"] <= e["seq"] <= recovered["seq"]]
                assert any(e["type"] == "turn_recovery" and e["data"]["turn_id"] == turn_id for e in pending)
                assert not any(e["type"] in ("goal_paused", "goal_blocked", "turn_failed")
                               for e in pending)
                assert [r[0] for r in server.requests][:3] == [
                    "/v1/responses/compact", "/v1/responses/compact", "/v1/responses"]
                if exit_during_next_compaction:
                    later = [e for e in events if e["seq"] > recovered["seq"]]
                    next_turn, = [e for e in later if e["type"] == "turn_started"]
                    next_compact, = [e for e in later if e["type"] == "compaction_started"]
                    next_interruption, = [e for e in later if e["type"] == "compaction_interrupted"]
                    assert next_turn["data"]["input_kind"] == "goal" and next_turn["data"]["turn_id"] != turn_id
                    assert next_turn["seq"] < next_compact["seq"] < next_interruption["seq"]
                    assert next_compact["data"]["compact_id"] != compact_id
                    assert next_interruption["data"]["compact_id"] == next_compact["data"]["compact_id"]
                    assert next_interruption["data"]["reason"] == "user"
                    assert [r[0] for r in server.requests][3:] == ["/v1/responses/compact"]
            else:
                interrupted, = [e for e in events if e["type"] == "compaction_interrupted"]
                recovered = next(e for e in events if e["seq"] > interrupted["seq"] and
                                 e["type"] == "turn_completed")
                pending = [e for e in events if interrupted["seq"] <= e["seq"] <= recovered["seq"]]
                assert any(e["type"] == "turn_recovery" for e in pending)
                assert not any(e["type"] in ("goal_paused", "goal_blocked", "turn_failed")
                               for e in pending)
                assert [r[0] for r in server.requests][:3] == [
                    "/v1/responses/compact", "/v1/responses/compact", "/v1/responses"]
            for _, _, _, raw in server.requests:
                assert b"usage_limit_reached" not in raw
                assert b"snajpagent recovery" not in raw, "failure was sent back to the model"
            prompt_requests = server.requests[:3] if goal else server.requests
            assert any(failed_prompt.encode() in row[3] for row in prompt_requests)
        finally:
            if exit_during_next_compaction:
                server.compact_release.set()
            if child:
                child.close()
            server.shutdown()
            server.server_close()
            thread.join(timeout=5)
    print(f"Usage-limit diagnostic is operator-only, goal={goal}: ok")


def check_context_limits(binary):
    cases = (
        ({}, 784800, 706320, 0),
        ({"input_context_window": 272000}, 272000, 244800, 1),
        ({"input_context_window": 600000}, 600000, 540000, 0),
        ({"input_context_window": 600000, "max_input_tokens": 800000}, 600000, 540000, 0),
        ({"max_input_tokens": 800000, "max_output_tokens": 128000}, 744000, 669600, 0),
        ({}, 784800, 0, 0),
    )
    for declared, budget, threshold, compacts in cases:
        with tempfile.TemporaryDirectory(prefix="snag-native-limits-") as directory:
            root = Path(directory).resolve()
            state, config = root / "state", root / "config.ini"
            server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Handler)
            server.requests, server.count_requests = [], []
            server.v2, server.failure, server.catalog_status = True, 0, 200
            server.catalog_delay, server.invalid_output, server.input_usage = False, None, 300000
            server.catalog_metadata = {"context_window": 272000, "max_context_window": 872000,
                                       **declared}
            thread = threading.Thread(target=server.serve_forever, daemon=True)
            thread.start()
            config.write_text("[agent]\nmodel=gpt-fixture\nreasoning_effort=xhigh\n"
                              "read_agents_md=false\nmax_turn_retries=0\n"
                              f"[provider fixture]\nbase_url=http://127.0.0.1:{server.server_port}/v1\n"
                              'api_key="fixture-secret"\nexact_token_count=false\nnative_compaction=true\n'
                              f"auto_compact_input_tokens={'auto' if threshold else '0'}\n"
                              "connect_timeout_ms=2000\nrequest_timeout_ms=5000\nidle_timeout_ms=3000\n"
                              "[ui]\ncolor=never\n")
            config.chmod(0o600)
            env = {**os.environ, "PAGER": "", "HOME": str(root), "SNAJPAGENT_DOTDIR": str(state),
                   "NO_PROXY": "127.0.0.1", "no_proxy": "127.0.0.1", "OPENAI_API_KEY": None}
            prefix = [str(binary), "--dotdir", str(state), "--config", str(config),
                      "-m", "fixture/gpt-fixture"]
            child = RemoteProcess(root, prefix, wrapped=None, extra_env=env, winsize=(24, 180))
            try:
                child.until("›".encode(), timeout=10)
                os.write(child.master, b"/model cache\r")
                child.until(b"cache updated:", timeout=10)
                os.write(child.master, b"/context max\r")
                expected = f"input-budget={budget} · compact={threshold}".encode()
                child.until(expected, timeout=10)
                os.write(child.master, b"Exercise the selected native input budget.\r")
                child.until_after(b"once", "›".encode(), timeout=10)
                if not compacts:
                    child.output.clear()
                    os.write(child.master, b"/context\r")
                    child.until_after(b"context for next turn:", "›".encode(), timeout=10)
                    advice = b"last measured input has reached an active limit" in child.output
                    assert not advice, child.output
                if not threshold:
                    # Disabling the soft policy still leaves the hard budget guard active.
                    for window, needs_compact in ((333334, False), (272000, True)):
                        child.output.clear()
                        os.write(child.master, f"/context {window}\r".encode())
                        child.until_after(b"context for next turn:", "›".encode(), timeout=10)
                        advice = b"last measured input has reached an active limit" in child.output
                        assert advice == needs_compact, (window, child.output)
                os.write(child.master, b"/exit\r")
                child.wait(0)
                journal, = journal_paths(state)
                events = read_events(journal)
                starts = [e for e in events if e["type"] == "response_started"]
                assert len(starts) == 1 and starts[0]["data"]["hard_input_tokens"] == budget
                responses = [e for e in events if e["type"] == "response_completed"]
                assert len(responses) == 1 and responses[0]["data"]["usage"]["input_tokens"] == 300000
                completed = [e for e in events if e["type"] == "compaction_completed"]
                assert len(completed) == compacts, (declared, completed)
                assert len([r for r in server.requests if r[0] == "/v1/responses/compact"]) == compacts
                assert b"fixture-secret" not in child.output
            finally:
                child.close()
                server.shutdown()
                server.server_close()
                thread.join(timeout=5)
    print("Native context limits: default, maximum, independent ceilings and automatic compaction: ok")


def check_catalog_refresh(binary):
    with tempfile.TemporaryDirectory(prefix="snag-context-refresh-") as directory:
        root = Path(directory).resolve()
        state, config = root / "state", root / "config.ini"
        server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Handler)
        server.requests, server.count_requests = [], []
        server.v2, server.failure, server.catalog_status = True, 0, 200
        server.catalog_delay, server.invalid_output, server.input_usage = False, None, 300000
        server.catalog_metadata = {"context_window": 272000, "max_context_window": 872000,
                                   "input_context_window": 272000}
        thread = threading.Thread(target=server.serve_forever, daemon=True)
        thread.start()
        config.write_text("[agent]\nmodel=gpt-fixture\nreasoning_effort=max\n"
                          "read_agents_md=false\nmax_turn_retries=0\n"
                          f"[provider fixture]\nbase_url=http://127.0.0.1:{server.server_port}/v1\n"
                          'api_key="fixture-secret"\nexact_token_count=false\nnative_compaction=true\n'
                          "[ui]\ncolor=never\n")
        config.chmod(0o600)
        env = {**os.environ, "PAGER": "", "HOME": str(root), "SNAJPAGENT_DOTDIR": str(state),
               "NO_PROXY": "127.0.0.1", "no_proxy": "127.0.0.1", "OPENAI_API_KEY": None}
        prefix = [str(binary), "--dotdir", str(state), "--config", str(config)]
        child = RemoteProcess(root, prefix, wrapped=None, extra_env=env, winsize=(24, 180))

        def command(text, expected):
            child.output.clear()
            os.write(child.master, text.encode() + b"\r")
            initial = child.until(expected.encode(), timeout=10)
            return initial + child.until_after(expected.encode(), "›".encode(), timeout=10)

        try:
            child.until("›".encode(), timeout=10)
            command("/model cache", "cache updated:")
            server.catalog_metadata.pop("input_context_window")
            # Selection uses the saved catalog until an explicit refresh.
            for selector in ("/model fixture/gpt-fixture/max:max", "/context max"):
                shown = command(selector, "input-budget=272000")
                assert b"input_context_window_tokens=272000" in shown, shown
                assert b"/model cache" in shown, shown
                assert not server.requests
            command("/model cache", "cache updated:")
            for selector in ("/context max", "/model fixture/gpt-fixture/max:max"):
                shown = command(selector, "input-budget=784800")
                assert b"compact=706320" in shown, shown
                assert b"input_context_window_tokens=272000" not in shown
            command("Exercise refreshed maximum context", "once")
            os.write(child.master, b"/exit\r")
            child.wait(0)
            journal, = journal_paths(state)
            events = read_events(journal)
            assert not any(e["type"] == "compaction_started" for e in events)
            starts = [e["data"] for e in events if e["type"] == "response_started"]
            assert len(starts) == 1 and starts[0]["hard_input_tokens"] == 784800
            assert starts[0]["effort"] == "max"
            child.close()
            child = RemoteProcess(root, [*prefix, "--resume", journal.parent.name], wrapped=None,
                                  extra_env=env, winsize=(24, 180))
            child.until("›".encode(), timeout=10)
            shown = command("/context", "input-budget=784800")
            assert b"max (advertised maximum)" in shown, shown
            os.write(child.master, b"/exit\r")
            child.wait(0)
            assert len(server.requests) == 1
        finally:
            child.close()
            server.shutdown()
            server.server_close()
            thread.join(timeout=5)
    print("Context maximum: stale ceiling diagnostic, explicit refresh, model suffix and resume: ok")


def check_default_context_advice(binary):
    """A measured input below the selected soft threshold must not claim compaction is next."""
    with tempfile.TemporaryDirectory(prefix="snag-context-default-advice-") as directory:
        root = Path(directory).resolve()
        state, config = root / "state", root / "config.ini"
        server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Handler)
        server.requests, server.count_requests = [], []
        server.v2, server.failure, server.catalog_status = True, 0, 200
        server.catalog_delay, server.invalid_output, server.input_usage = False, None, 272000
        server.catalog_metadata = {"context_window": 272000, "max_context_window": 872000}
        thread = threading.Thread(target=server.serve_forever, daemon=True)
        thread.start()
        config.write_text(
            "[agent]\nmodel=gpt-fixture\nreasoning_effort=xhigh\n"
            "read_agents_md=false\nmax_turn_retries=0\n"
            f"[provider fixture]\nbase_url=http://127.0.0.1:{server.server_port}/v1\n"
            'api_key="fixture-secret"\nexact_token_count=false\nnative_compaction=true\n'
            "[model-limit fixture/gpt-fixture]\ncontext_window_tokens=500000\n"
            "[ui]\ncolor=never\n")
        config.chmod(0o600)
        env = {**os.environ, "PAGER": "", "HOME": str(root), "SNAJPAGENT_DOTDIR": str(state),
               "NO_PROXY": "127.0.0.1", "no_proxy": "127.0.0.1", "OPENAI_API_KEY": None}
        child = RemoteProcess(root, [str(binary), "--dotdir", str(state), "--config", str(config)],
                              wrapped=None, extra_env=env, winsize=(24, 180))
        try:
            child.until("›".encode(), timeout=10)
            os.write(child.master, b"ping\r")
            child.until(b"once", timeout=10)
            child.until("›".encode(), timeout=10)
            start = len(child.output)
            os.write(child.master, b"/context default\r")
            child.until(b"selected=500000", timeout=10)
            child.until(b"input-budget=450000", timeout=10)
            child.until(b"compact=405000 (auto)", timeout=10)
            advice = bytes(child.output[start:])
            assert b"the next request compacts first" not in advice, advice
            assert b"last measured input has reached an active limit" not in advice, advice
            os.write(child.master, b"/exit\r")
            child.wait(0)
        finally:
            child.close()
            server.shutdown()
            server.server_close()
            thread.join(timeout=5)
    print("Context default advice: 272000 below the 405000 threshold: ok")


def check_local_compact_bounds(binary):
    """Local envelope overflow must shrink before a provider attempt."""
    text_bytes = 2 * 1024 * 1024 - 2500
    with tempfile.TemporaryDirectory(prefix="snag-compact-local-") as directory:
        root = Path(directory).resolve()
        state, config = root / "state", root / "config.ini"
        server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Handler)
        server.requests, server.count_requests = [], []
        server.v2, server.failure, server.catalog_status = True, 0, 200
        server.catalog_delay, server.invalid_output = False, None
        thread = threading.Thread(target=server.serve_forever, daemon=True)
        thread.start()
        config.write_text("[agent]\nmodel=gpt-fixture\nread_agents_md=false\n"
                          "max_turn_retries=0\n"
                          f"[provider fixture]\nbase_url=http://127.0.0.1:{server.server_port}/v1\n"
                          'api_key="fixture-secret"\nexact_token_count=false\n'
                          "native_compaction=true\nauto_compact_input_tokens=0\n"
                          "[ui]\ncolor=never\nresume_history_turns=0\n")
        config.chmod(0o600)
        env = {**os.environ, "PAGER": "", "HOME": str(root), "SNAJPAGENT_DOTDIR": str(state),
               "NO_PROXY": "127.0.0.1", "no_proxy": "127.0.0.1"}
        env.pop("OPENAI_API_KEY", None)
        prefix = [str(binary), "--dotdir", str(state), "--config", str(config)]
        child = None
        try:
            journal = create_legacy(state, root, "fixture", "gpt-fixture")
            result = subprocess.run([*prefix, "--resume", journal.parent.name, "-e"],
                                    input="retained source", text=True, capture_output=True,
                                    cwd=root, env=env, timeout=20)
            assert result.returncode == 0, result.stderr
            completed = next(e["data"] for e in read_events(journal)
                             if e["type"] == "response_completed")
            completed["items"][0]["text"] = "x" * text_bytes
            events = read_events(journal)
            first = events[0]
            journal.write_text(json.dumps(first, separators=(",", ":")) + "\n")
            # Six individually valid groups fit the source budget, but their
            # native tool/reasoning envelope crosses the 12 MiB wire limit.
            for number in range(6):
                for event in events[1:]:
                    data = dict(completed if event["type"] == "response_completed"
                                else event["data"])
                    if "turn_id" in data:
                        data["turn_id"] = f"{number + 1:032x}"
                    if "response_id" in data:
                        data["response_id"] = f"{number + 100:032x}"
                    if "final_response_id" in data:
                        data["final_response_id"] = f"{number + 100:032x}"
                    if "turn_number" in data:
                        data["turn_number"] = number + 1
                    append_event(journal, event["type"], data)
            before = journal.read_bytes()
            server.requests.clear()
            child = RemoteProcess(root, [*prefix, "--resume", journal.parent.name],
                                  wrapped=None, extra_env=env, winsize=(24, 100))
            child.until("›".encode(), timeout=20)
            child.output.clear()
            os.write(child.master, b"/compact\r")
            child.until(b"Compacted", timeout=30)
            os.write(child.master, b"/exit\r")
            child.wait(0)
            compact, = server.requests
            assert compact[0] == "/v1/responses/compact"
            assert len(compact[3]) < 12 * 1024 * 1024
            assert len(compact[3]) < 8 * 1024 * 1024, "source was not reduced"
            assert journal.read_bytes().startswith(before), "compaction rewrote source history"
            events = read_events(journal)
            assert sum(e["type"] == "compaction_started" for e in events) == 1
            assert sum(e["type"] == "compaction_completed" for e in events) == 1
        finally:
            if child:
                child.close()
            server.shutdown()
            server.server_close()
            thread.join(timeout=5)

def check_compact_byte_ratios(binary, mode, exact=True):
    with tempfile.TemporaryDirectory(prefix="snag-compact-ratio-") as directory:
        root = Path(directory).resolve()
        state, config = root / "state", root / "config.ini"
        server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Handler)
        server.requests, server.count_requests = [], []
        server.v2, server.failure, server.catalog_status = True, 0, 200
        server.catalog_delay, server.input_usage = False, 50000
        server.invalid_output = [{"type": "compaction", "encrypted_content": "opaque-context"}]
        thread = threading.Thread(target=server.serve_forever, daemon=True)
        thread.start()
        config.write_text("[agent]\nmodel=gpt-fixture\nreasoning_effort=max\n"
                          "read_agents_md=false\nmax_turn_retries=0\n"
                          f"[provider fixture]\nbase_url=http://127.0.0.1:{server.server_port}/v1\n"
                          'api_key="fixture-secret"\n'
                          f"exact_token_count={'true' if exact else 'false'}\n"
                          f"native_compaction={'true' if mode == 'source' else 'false'}\n"
                          "auto_compact_input_tokens=0\n"
                          "[model-limit fixture/gpt-fixture]\nmax_input_tokens=100000\n"
                          "[ui]\ncolor=never\n")
        config.chmod(0o600)
        env = {**os.environ, "PAGER": "", "HOME": str(root), "SNAJPAGENT_DOTDIR": str(state),
               "NO_PROXY": "127.0.0.1", "no_proxy": "127.0.0.1"}
        env.pop("OPENAI_API_KEY", None)
        prefix = [str(binary), "--dotdir", str(state), "--config", str(config)]
        markers = [f"complete-source-{n}" for n in range(3 if mode == "source" else 1)]
        child = None
        try:
            sid = None
            for marker in markers:
                resume = ["--resume", sid] if sid else []
                result = subprocess.run([*prefix, *resume, "-e"], cwd=root, env=env,
                                        input=marker + " " + "x" * 200000,
                                        capture_output=True, text=True, timeout=30)
                assert result.returncode == 0, result.stderr
                journal, = journal_paths(state)
                sid = journal.parent.name
            creates = len(server.requests)
            if mode == "output":
                server.response_text = "fitting-summary " + "x" * 150000
            child = RemoteProcess(root, [*prefix, "--resume", sid], wrapped=None,
                                  extra_env=env, winsize=(24, 180))
            child.until("›".encode(), timeout=10)
            if mode == "source":
                child.output.clear()
                os.write(child.master, b"/context 10000\r")
                child.until_after(b"context for next turn:", "›".encode(), timeout=10)
            child.output.clear()
            os.write(child.master, b"/compact\r")
            child.until_after(b"Compacted", "›".encode(), timeout=20)
            os.write(child.master, b"/exit\r")
            child.wait(0)
            compacts = [body for path, body, _, _ in server.requests[creates:]]
            assert len(compacts) == 1, ("encoded bytes triggered a second compact", len(compacts))
            assert all(marker in json.dumps(compacts[0]["input"]) for marker in markers), (
                "byte/token ratio trimmed a source whose exact count fits",
                [marker for marker in markers if marker in json.dumps(compacts[0]["input"])])
            if exact:
                assert any(count["input"] == compacts[0]["input"]
                           for count in server.count_requests)
            else:
                assert not server.count_requests
            completed = [e["data"] for e in read_events(journal)
                         if e["type"] == "compaction_completed"]
            assert len(completed) == 1
            assert completed[0]["output_count_method"] == ("exact" if exact else "unknown")
        finally:
            if child is not None:
                child.close()
            server.shutdown()
            server.server_close()
            thread.join(timeout=5)
    print(f"Compact {mode}, exact={exact}: byte ratios do not select or reduce context: ok")


def check_post_turn_usage(binary):
    with tempfile.TemporaryDirectory(prefix="snag-post-turn-usage-") as directory:
        root = Path(directory).resolve()
        server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Handler)
        server.requests, server.count_requests = [], []
        server.v2, server.catalog_status, server.catalog_delay = True, 200, False
        server.invalid_output = [{"type": "compaction", "encrypted_content": "measured-summary"}]
        thread = threading.Thread(target=server.serve_forever, daemon=True)
        thread.start()
        try:
            for exact in (False, True):
                for usage, threshold, failure in ((4999, 5000, 0), (5000, 5000, 0),
                                                  (5001, 5000, 0), (9000, 0, 0),
                                                  (5000, 5000, 404), (None, 1000, 0)):
                    case = root / f"{exact}-{usage}-{threshold}-{failure}"
                    case.mkdir(mode=0o700)
                    state, config = case / "state", case / "config.ini"
                    config.write_text("[agent]\nmodel=gpt-fixture\nreasoning_effort=max\n"
                                      "read_agents_md=false\nmax_turn_retries=0\n"
                                      f"[provider fixture]\nbase_url=http://127.0.0.1:{server.server_port}/v1\n"
                                      'api_key="fixture-secret"\nnative_compaction=true\n'
                                      f"exact_token_count={'true' if exact else 'false'}\n"
                                      f"auto_compact_input_tokens={threshold}\n"
                                      "[model-limit fixture/gpt-fixture]\nmax_input_tokens=10000\n"
                                      "[ui]\ncolor=never\n")
                    config.chmod(0o600)
                    env = {**os.environ, "PAGER": "", "HOME": str(case), "SNAJPAGENT_DOTDIR": str(state),
                           "NO_PROXY": "127.0.0.1", "no_proxy": "127.0.0.1"}
                    env.pop("OPENAI_API_KEY", None)
                    server.requests.clear()
                    server.count_requests.clear()
                    server.input_usage, server.failure = usage, failure
                    server.omit_input_usage = usage is None
                    result = subprocess.run([str(binary), "--dotdir", str(state),
                        "--config", str(config), "-e"], input="Use the completed response usage.",
                        cwd=case, env=env, capture_output=True, text=True, timeout=20)
                    assert result.returncode == 0, (case.name, result.stderr)
                    assert result.stdout.strip() == "HTTPS answer once", result.stdout
                    journal, = journal_paths(state)
                    events = read_events(journal)
                    request, = [e for e in events if e["type"] == "response_started"]
                    assert request["data"]["input_tokens_bound"] == (1024 if exact else 0)
                    assert request["data"]["count_method"] == ("exact" if exact else "unknown")
                    reply, = [e for e in events if e["type"] == "response_completed"]
                    assert reply["data"]["usage"]["input_tokens"] == usage
                    turn, = [e for e in events if e["type"] == "turn_completed"]
                    started = [e for e in events if e["type"] == "compaction_started"]
                    completed = [e for e in events if e["type"] == "compaction_completed"]
                    interrupted = [e for e in events if e["type"] == "compaction_interrupted"]
                    measured = usage if usage is not None else (1024 if exact else 0)
                    attempt = bool(threshold and measured >= threshold)
                    assert len(started) == int(attempt), (case.name, started)
                    assert len(completed) == int(attempt and not failure), (case.name, completed)
                    assert len(interrupted) == int(attempt and bool(failure))
                    if attempt:
                        assert started[0]["seq"] > turn["seq"]
                        assert started[0]["data"]["reason"] == "proactive"
                    assert not any(e["type"] in ("context_rebased", "turn_recovery", "turn_failed")
                                   for e in events)
                    assert [path for path, _, _, _ in server.requests] == (
                        ["/v1/responses"] + ["/v1/responses/compact"] * int(attempt))
                    expected_counts = 1 + len(started) + len(completed) if exact else 0
                    assert len(server.count_requests) == expected_counts
                    print(f"Post-turn usage exact={exact}, input={usage}, threshold={threshold}, "
                          f"failure={failure}: ok", flush=True)
        finally:
            server.shutdown()
            server.server_close()
            thread.join(timeout=5)


def check_compact_timeout(binary, always=False, automatic=False, *, retry=True, headers=False,
                          goal=False, prior_status=0):
    with tempfile.TemporaryDirectory(prefix="snag-compact-timeout-") as directory:
        root = Path(directory).resolve()
        state, config = root / "state", root / "config.ini"
        server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Handler)
        server.requests, server.count_requests, server.compact_timeouts = [], [], []
        server.v2, server.catalog_status, server.catalog_delay = True, 200, False
        server.failure, server.invalid_output = 0, None
        server.input_usage = 50000
        server.compact_headers = headers
        server.compact_release = threading.Event()
        thread = threading.Thread(target=server.serve_forever, daemon=True)
        thread.start()
        text = ("[agent]\nmodel=gpt-fixture\nread_agents_md=false\nmax_turn_retries=2\n"
                f"[provider fixture]\nbase_url=http://127.0.0.1:{server.server_port}/v1\n"
                'api_key="fixture-secret"\nnative_compaction=true\nexact_token_count=false\n'
                "request_timeout_ms=1000\nconnect_timeout_ms=1000\nidle_timeout_ms=1000\n"
                "auto_compact_input_tokens=0\n[ui]\ncolor=never\nresume_history_turns=0\n")
        if not retry:
            text = text.replace("max_turn_retries=2", "max_turn_retries=2\nretry_auto=false")
        config.write_text(text)
        config.chmod(0o600)
        env = {**os.environ, "PAGER": "", "HOME": str(root), "SNAJPAGENT_DOTDIR": str(state),
               "NO_PROXY": "127.0.0.1", "no_proxy": "127.0.0.1"}
        env.pop("OPENAI_API_KEY", None)
        prefix = [str(binary), "--dotdir", str(state), "--config", str(config)]
        child = None
        try:
            if goal:
                assert automatic and always and retry
                create_legacy(state, root, "fixture", "gpt-fixture")
            for index in range(5):
                result = subprocess.run([*prefix, "-e", *(["--resume", "--last"] if index or goal else [])],
                                        input=f"retained-{index}:" + "x" * 24000, text=True,
                                        capture_output=True, cwd=root, env=env, timeout=10)
                assert result.returncode == 0, result.stderr
            journal, = journal_paths(state)
            if goal:
                append_event(journal, "goal_started", {"goal_id": "a" * 32,
                             "prompt": "Keep the explicitly requested fixture goal active."})
            original = read_events(journal)
            server.requests.clear()
            server.compact_timeout = "always" if always else "once"
            server.compact_prior_status = prior_status
            server.input_usage = 1
            if automatic:
                config.write_text(text.replace("auto_compact_input_tokens=0",
                                               "auto_compact_input_tokens=30000"))
                if goal:
                    child = RemoteProcess(root, [*prefix, "--resume", journal.parent.name],
                                          wrapped=None, extra_env=env, winsize=(24, 180))
                    child.until("›".encode(), timeout=10)
                    os.write(child.master, b"continue without replay\r")
                    marker = b"compaction source cannot shrink"
                    shown = child.until(marker, timeout=20)
                    shown += child.until_after(marker, "›".encode(), timeout=5)
                    # The active goal must not restart the whole bounded operation.
                    time.sleep(1.5)
                else:
                    result = subprocess.run([*prefix, "--resume", journal.parent.name, "-e"],
                                            input="continue without replay", text=True,
                                            capture_output=True, cwd=root, env=env, timeout=12)
                    assert (result.returncode != 0) == (always or not retry), result.stderr
                    shown = (result.stdout + result.stderr).encode()
            else:
                child = RemoteProcess(root, [*prefix, "--resume", journal.parent.name],
                                      wrapped=None, extra_env=env, winsize=(24, 180))
                child.until("›".encode(), timeout=10)
                os.write(child.master, b"/compact\r")
                failed = always or not retry
                shown = child.until(b"compaction failed" if failed else b"Compacted", timeout=20)
                if failed:
                    shown += child.until_after(b"compaction failed", "›".encode(), timeout=5)
            attempts = [body for path, body, _, _ in server.requests
                        if path == "/v1/responses/compact"]
            if prior_status:
                # The transient HTTP failure can replay within its one durable
                # attempt. The later timeout must start smaller source fitting.
                attempts = attempts[1:]
            assert (2 <= len(attempts) < 16) if retry else len(attempts) == 1, (len(attempts), shown)
            encoded = [json.dumps(body, sort_keys=True).encode() for body in attempts]
            events = read_events(journal)
            started = [e["data"] for e in events if e["type"] == "compaction_started"]
            assert len(started) == len(encoded), (started, len(encoded))
            # A completed checkpoint renews source selection. Failed attempts
            # against the same predecessor must shrink instead of replaying.
            for index in range(1, len(encoded)):
                if started[index]["predecessor_compact_id"] == started[index - 1]["predecessor_compact_id"]:
                    assert len(encoded[index]) < len(encoded[index - 1]), [len(x) for x in encoded]
                    assert encoded[index] != encoded[index - 1], "identical timed-out request was retried"
            assert events[:len(original)] == original, "source history changed"
            completed = [e for e in events if e["type"] == "compaction_completed"]
            assert bool(completed) == (retry and not always)
            assert not any(e["type"] in ("turn_recovery", "turn_fallback_started",
                                         "response_capacity_rejected") for e in events)
            if goal:
                assert any(e["type"] == "turn_failed" for e in events)
                assert not any(e["type"] in ("goal_paused", "goal_completed", "goal_cancelled")
                               for e in events)
            if always and retry:
                assert b"cannot shrink" in shown or b"no smaller complete history prefix" in shown, shown
            assert b"Timeout was reached" in shown, shown
        finally:
            server.compact_release.set()
            if child is not None:
                child.close()
            server.shutdown()
            server.server_close()
            thread.join(timeout=5)
    print(f"Compact timeout always={always}, automatic={automatic}, retry={retry}, "
          f"headers={headers}, goal={goal}, prior_status={prior_status}: "
          "bounded smaller attempts: ok", flush=True)


def check_compact_unavailable(binary, *, reject=False):
    with tempfile.TemporaryDirectory(prefix="snag-compact-unavailable-") as directory:
        root = Path(directory).resolve()
        state, config = root / "state", root / "config.ini"
        server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Handler)
        server.requests, server.count_requests = [], []
        server.v2, server.catalog_status, server.catalog_delay = True, 200, False
        server.failure, server.invalid_output = 0, None
        server.input_usage = 50000
        thread = threading.Thread(target=server.serve_forever, daemon=True)
        thread.start()
        text = ("[agent]\nmodel=gpt-fixture\nread_agents_md=false\nmax_turn_retries=0\n"
                "retry_auto=false\n"
                f"[provider fixture]\nbase_url=http://127.0.0.1:{server.server_port}/v1\n"
                'api_key="fixture-secret"\nnative_compaction=true\nexact_token_count=false\n'
                "auto_compact_input_tokens=0\n[ui]\ncolor=never\n")
        config.write_text(text)
        config.chmod(0o600)
        env = {**os.environ, "HOME": str(root), "NO_PROXY": "127.0.0.1", "no_proxy": "127.0.0.1"}
        prefix = [str(binary), "--dotdir", str(state), "--config", str(config), "-e"]

        def run(prompt, *extra):
            return subprocess.run([*prefix, *extra], input=prompt, text=True, capture_output=True,
                                  cwd=root, env=env, timeout=15)

        try:
            assert run("history kept intact").returncode == 0
            journal, = journal_paths(state)
            original = read_events(journal)
            server.requests.clear()
            server.failure = 503
            server.reject_creates = int(reject)
            if not reject:
                config.write_text(text.replace("auto_compact_input_tokens=0",
                                               "auto_compact_input_tokens=30000"))
            result = run("continue without replay", "--resume", journal.parent.name)
            assert result.returncode == 0, (result.returncode, result.stderr)
            events = read_events(journal)
            assert events[:len(original)] == original
            tail = events[len(original):]
            assert [e["data"]["reason"] for e in tail if e["type"] == "compaction_interrupted"] == [
                "endpoint_unavailable"]
            assert any(e["type"] == "turn_completed" for e in tail)
            assert not any(e["type"] in ("turn_recovery", "turn_failed", "compaction_completed")
                           for e in tail)
            assert any(e["type"] == "context_rebased" for e in tail) == reject
            paths = [path for path, _, _, _ in server.requests]
            assert paths == (["/v1/responses"] if reject else []) + [
                "/v1/responses/compact", "/v1/responses"], paths
            wire = server.requests[-1][3]
            assert b"continue without replay" in wire
            assert (b"history kept intact" in wire) != reject
        finally:
            server.shutdown()
            server.server_close()
            thread.join(timeout=5)
    print(f"Unavailable native compaction, provider rejection={reject}: ok", flush=True)


def check_proactive_compact_bad_request(binary, *, failure_code="invalid_value",
                                        hard=False, transient=False, error_extra=None,
                                        envelope_extra=None):
    with tempfile.TemporaryDirectory(prefix="snag-proactive-compact-400-") as directory:
        root = Path(directory).resolve()
        state, config = root / "state", root / "config.ini"
        server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Handler)
        server.requests, server.count_requests = [], []
        server.v2, server.catalog_status, server.catalog_delay = True, 200, False
        server.failure, server.invalid_output, server.input_usage = 0, None, 50000
        thread = threading.Thread(target=server.serve_forever, daemon=True)
        thread.start()
        text = ("[agent]\nmodel=gpt-fixture\nread_agents_md=false\nmax_turn_retries=0\n"
                f"[provider fixture]\nbase_url=http://127.0.0.1:{server.server_port}/v1\n"
                'api_key="fixture-secret"\nnative_compaction=true\nexact_token_count=false\n'
                "auto_compact_input_tokens=0\n[ui]\ncolor=never\n")
        config.write_text(text)
        config.chmod(0o600)
        env = {**os.environ, "HOME": str(root), "PAGER": "", "NO_PROXY": "127.0.0.1",
               "no_proxy": "127.0.0.1"}
        prefix = [str(binary), "--dotdir", str(state), "--config", str(config)]
        child = None
        try:
            journal = create_legacy(state, root, "fixture", "gpt-fixture")
            sid = journal.parent.name
            result = subprocess.run([*prefix, "--resume", sid, "-e"], input="Retain this history.",
                                    text=True, capture_output=True, cwd=root, env=env, timeout=15)
            assert result.returncode == 0, result.stderr
            append_event(journal, "goal_started", {"goal_id": "a" * 32,
                         "prompt": "Continue from retained history."})
            previous = sum(e["type"] == "turn_completed" for e in read_events(journal))
            result = subprocess.run([str(binary), "convert", "--dotdir", str(state)],
                                    capture_output=True, cwd=root, env=env, timeout=15)
            assert result.returncode == 0, result.stderr
            journal = journal.with_name("journal.bin")
            cut = read_events(journal)[-1]["seq"]
            active_config = text.replace("auto_compact_input_tokens=0",
                                         "auto_compact_input_tokens=30000")
            if hard:
                active_config += "\n[model-limit fixture/gpt-fixture]\nmax_input_tokens=40000\n"
            config.write_text(active_config)
            server.requests.clear()
            server.input_usage = 1
            server.response_text = "Fixture continued with the retained goal."
            if transient:
                server.compact_prior_status = 500
            else:
                error = {"type": "invalid_request_error", "code": failure_code,
                         "message": "fixture validation error fixture-secret",
                         **(error_extra or {})}
                server.compact_error = {"error": error, **(envelope_extra or {})}
            child = RemoteProcess(root, [*prefix, "--resume", sid], wrapped=None,
                                  extra_env=env, winsize=(24, 180))
            validates = (failure_code in ("invalid_value", None) and
                         error_extra is None and envelope_extra is None)
            if not hard and (transient or validates):
                child.until(b"Fixture continued with the retained goal.", timeout=8)
                events = wait_event_count(state, "turn_completed", previous + 1)
                turn_done = next(e for e in events if e["seq"] > cut and
                                 e["type"] == "turn_completed")
                tail = [e for e in events if cut < e["seq"] <= turn_done["seq"]]
                turn, = [e for e in tail if e["type"] == "turn_started"]
                start, = [e for e in tail if e["type"] == "compaction_started"]
                close_event = "compaction_completed" if transient else "compaction_interrupted"
                stop, = [e for e in tail if e["type"] == close_event]
                sent, = [e for e in tail if e["type"] == "response_started"]
                assert start["data"]["reason"] == "proactive"
                assert stop["data"]["compact_id"] == start["data"]["compact_id"]
                assert turn["seq"] < start["seq"] < stop["seq"] < sent["seq"] < turn_done["seq"]
                assert turn["data"]["turn_id"] == sent["data"]["turn_id"] == turn_done["data"]["turn_id"]
                assert not any(e["type"] in ("context_rebased",
                    "turn_failed", "turn_recovery", "goal_paused", "goal_blocked") for e in tail)
                if transient:
                    assert not any(e["type"] == "compaction_interrupted" for e in tail)
                    assert [r[0] for r in server.requests[:3]] == [
                        "/v1/responses/compact", "/v1/responses/compact", "/v1/responses"]
                    assert server.requests[0][3] == server.requests[1][3]
                    assert b"opaque-api-continuation" in server.requests[2][3]
                else:
                    assert stop["data"]["reason"] == "error"
                    assert not any(e["type"] == "compaction_completed" for e in tail)
                    assert [r[0] for r in server.requests[:2]] == [
                        "/v1/responses/compact", "/v1/responses"]
                    assert b"Retain this history." in server.requests[1][3]
                    assert b"fixture validation error" not in server.requests[1][3]
                    assert b"fixture-secret" not in child.output
            else:
                if failure_code == "content_filter":
                    expected_event = "goals_paused"
                elif failure_code == "context_length_exceeded":
                    expected_event = "compaction_interrupted"
                else:
                    expected_event = "turn_recovery"
                events = wait_event_count(state, expected_event, 1)
                if failure_code == "content_filter":
                    assert not any(e["type"] == "turn_recovery" and e["seq"] > cut for e in events)
                started = next(e for e in events if e["type"] == "compaction_started")
                stopped = next(e for e in events if e["type"] == "compaction_interrupted")
                expected = "context_rejected" if failure_code == "context_length_exceeded" else "error"
                assert started["data"]["reason"] == ("hard_budget" if hard else "proactive")
                assert stopped["data"]["reason"] == expected
                assert not any(e["type"] == "response_started" and e["seq"] > cut for e in events)
                assert all(row[0] == "/v1/responses/compact" for row in server.requests)
            os.write(child.master, b"/exit\r")
            child.wait(0)
        finally:
            if child is not None:
                child.close()
            server.shutdown()
            server.server_close()
            thread.join(timeout=5)
    print(f"Proactive compact code={failure_code}, hard={hard}, transient={transient}, "
          f"error_extra={error_extra}, envelope_extra={envelope_extra}: ok", flush=True)


def check_proactive_compact_controls(binary):
    for code in ("invalid_value", None, "invalid_api_key", "server_error", "content_filter",
                 "insufficient_quota", "context_length_exceeded", "unknown_failure", [],
                 401, 429):
        check_proactive_compact_bad_request(binary, failure_code=code)
    check_proactive_compact_bad_request(binary, error_extra={"status": 429})
    check_proactive_compact_bad_request(binary, error_extra={"param": []})
    check_proactive_compact_bad_request(binary, envelope_extra={"error_type": "authentication_error"})
    check_proactive_compact_bad_request(binary, hard=True)
    check_proactive_compact_bad_request(binary, transient=True)


if __name__ == "__main__":
    binary = Path(sys.argv[1]).resolve()
    for reject in (False, True):
        check_compact_unavailable(binary, reject=reject)
    check_proactive_compact_controls(binary)
    for goal in (False, True):
        check_usage_limit_with_goal(binary, goal=goal)
    check_usage_limit_with_goal(binary, exit_during_next_compaction=True)
    for automatic in (False, True):
        for always in (False, True):
            check_compact_timeout(binary, always, automatic)
        check_compact_timeout(binary, automatic=automatic, retry=False)
        check_compact_timeout(binary, automatic=automatic, headers=True)
    check_compact_timeout(binary, always=True, automatic=True, goal=True)
    for status in (429, 503):
        check_compact_timeout(binary, prior_status=status)
    check_smaller_model_rate_limit(binary)
    check_smaller_model_rate_limit(binary, code="insufficient_quota")
    check_smaller_model_rate_limit(binary, code="cyber_policy")
    check_local_compact_bounds(binary)
    check(binary)
    check_context_limits(binary)
    check_catalog_refresh(binary)
    check_default_context_advice(binary)
    for mode in ("source", "output"):
        for exact in (False, True):
            check_compact_byte_ratios(binary, mode, exact)
    check_post_turn_usage(binary)
