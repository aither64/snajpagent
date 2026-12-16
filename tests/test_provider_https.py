#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Provider HTTP/1.1 keeps TLS verification, safe retries and connection reuse."""
import http.server
import json
import os
import shutil
import socket
import ssl
import struct
import subprocess
import sys
import tempfile
import threading
from pathlib import Path

from store_history import journal_paths, read_events


def event(kind, **data):
    return ("data: " + json.dumps({"type": kind, **data}) + "\n\n").encode()


def response(partial=False, *, text="HTTPS answer once"):
    item = {"id": "message", "type": "message", "status": "in_progress",
            "role": "assistant", "phase": "final_answer", "content": []}
    position = {"item_id": "message", "output_index": 0, "content_index": 0}
    body = event("response.created", response={"id": "response", "status": "in_progress",
                                              "output": []})
    body += event("response.output_item.added", output_index=0, item=item)
    body += event("response.content_part.added", **position,
                  part={"type": "output_text", "text": "", "annotations": []})
    text = "partial answer" if partial else text
    body += event("response.output_text.delta", **position, delta=text)
    if partial:
        return body
    body += event("response.output_text.done", **position, text=text)
    item = dict(item, status="completed",
                content=[{"type": "output_text", "text": text, "annotations": []}])
    body += event("response.output_item.done", output_index=0, item=item)
    body += event("response.completed", response={"id": "response", "status": "completed",
        "output": [], "usage": {"input_tokens": 1, "output_tokens": 3, "total_tokens": 4}})
    return body


def tool_response(attempt, *, name="exec_command", arguments=None):
    if arguments is None:
        arguments = {"command": "printf fixture", "max_output_bytes": 128}
    item = {"id": f"item-{attempt}", "type": "function_call", "status": "completed",
            "call_id": f"call-{attempt}", "name": name, "arguments": json.dumps(arguments)}
    identity = f"response-{attempt}"
    body = event("response.created", response={"id": identity, "status": "in_progress",
                                               "output": []})
    body += event("response.output_item.added", output_index=0,
                  item=dict(item, status="in_progress", arguments=""))
    body += event("response.function_call_arguments.done", output_index=0,
                  item_id=item["id"], arguments=item["arguments"])
    body += event("response.output_item.done", output_index=0, item=item)
    return body + event("response.completed", response={"id": identity, "status": "completed",
        "output": [item], "usage": {"input_tokens": 1, "output_tokens": 3, "total_tokens": 4}})


def frame(kind, flags, stream, payload=b""):
    return len(payload).to_bytes(3, "big") + bytes([kind, flags]) + struct.pack("!I", stream) + payload


def read_exact(stream, size):
    data = bytearray()
    while len(data) < size:
        part = stream.read(size - len(data))
        assert part, "HTTP/2 fixture peer closed early"
        data.extend(part)
    return bytes(data)


class Handler(http.server.BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def log_message(self, *_):
        pass

    def handle(self):
        self.connection.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        negotiated = self.connection.selected_alpn_protocol()
        self.server.protocols.append(negotiated)
        self.connection.settimeout(8)
        if negotiated != "h2":
            return super().handle()
        # No HTTP/2 dependency: accept one request, then reset its stream with
        # INTERNAL_ERROR, matching a broken gateway's actual framing failure.
        assert read_exact(self.rfile, 24) == b"PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n"
        self.connection.sendall(frame(4, 0, 0))  # SETTINGS
        while True:
            head = read_exact(self.rfile, 9)
            size, kind, flags = int.from_bytes(head[:3], "big"), head[3], head[4]
            stream = int.from_bytes(head[5:], "big") & 0x7fffffff
            read_exact(self.rfile, size)
            if kind == 4 and not flags & 1:
                self.connection.sendall(frame(4, 1, 0))
            if kind in (0, 1) and flags & 1:
                # HPACK indexed :status 200 followed by RST_STREAM.
                self.connection.sendall(frame(1, 4, stream, b"\x88") +
                                        frame(3, 0, stream, struct.pack("!I", 2)))
                self.server.resets += 1
                return

    def reply(self, status, body, content_type="application/json", truncated=False):
        keepalive = (self.server.mode in ("reuse-tools", "reuse-drop") or
                     self.server.mode.startswith("reuse-accepted-close")) and not truncated
        self.send_response(status)
        self.send_header("Content-Type", content_type)
        self.send_header("Content-Length", str(len(body) + (100 if truncated else 0)))
        self.send_header("Connection", "keep-alive" if keepalive else "close")
        self.end_headers()
        self.wfile.write(body)
        self.wfile.flush()
        self.close_connection = not keepalive or (
            self.server.mode == "reuse-drop" and self.server.attempt == 1)

    def do_GET(self):
        self.server.requests.append((self.command, self.path, self.request_version))
        self.reply(200, b'{"data":[{"id":"tls-model"}]}')

    def do_POST(self):
        size = int(self.headers.get("Content-Length", "0"))
        assert len(self.rfile.read(size)) == size
        self.server.requests.append((self.command, self.path, self.request_version))
        if self.path == "/v1/responses/input_tokens":
            if self.server.mode.startswith("count-404"):
                self.reply(404, b'{"error":{"code":"invalid_request_error",'
                           b'"message":"Not Found","param":null,"type":"not_found_error"}}')
            else:
                self.reply(200, b'{"object":"response.input_tokens","input_tokens":7}')
            return
        assert self.path == "/v1/responses", self.path
        mode = self.server.mode
        attempt = self.server.attempt
        self.server.attempt += 1
        if mode.startswith("reuse-accepted-close") and (attempt == 1 or (
                mode.endswith("exhausted") and attempt > 1)):
            self.close_connection = True
            self.connection.shutdown(socket.SHUT_RDWR)
            return
        if mode.startswith("reasoning") and (attempt == 0 or mode == "reasoning-exhausted"):
            body = event("response.created", response={"id": "abandoned",
                "status": "in_progress", "output": []})
            body += event("response.output_item.added", output_index=0,
                item={"id": "thought", "type": "reasoning", "summary": []})
            body += event("response.reasoning_summary_text.delta", output_index=0,
                item_id="thought", summary_index=0, delta="private unfinished reasoning")
            if mode == "reasoning-tool":
                body += event("response.output_item.added", output_index=1,
                    item={"id": "call", "type": "function_call", "status": "in_progress",
                          "call_id": "call", "name": "exec_command", "arguments": ""})
            elif mode == "reasoning-hosted":
                body += event("response.web_search_call.in_progress", output_index=1)
            elif mode == "reasoning-unknown":
                body += event("response.future_activity")
            elif mode == "reasoning-partial-record":
                body += b'data: {"type":'
            self.reply(200, body, "text/event-stream", truncated=True)
            return
        tool = (mode.startswith("reuse-") and attempt < 2 or
                mode == "count-404-auto" and attempt == 0)
        body = tool_response(attempt) if tool else response(mode == "partial")
        if mode == "broken-trailer":
            body += b'data: {"type":'
        elif mode == "late-event":
            body += event("response.output_text.delta", delta="late")
        if mode == "chunked-complete":
            self.send_response(200)
            self.send_header("Content-Type", "text/event-stream")
            self.send_header("Transfer-Encoding", "chunked")
            self.send_header("Connection", "close")
            self.end_headers()
            # The application response is complete; the HTTP zero chunk is lost.
            self.wfile.write(f"{len(body):x}\r\n".encode() + body + b"\r\n")
            self.wfile.flush()
            self.close_connection = True
        else:
            self.reply(200, body, "text/event-stream", truncated=mode in (
                "partial", "complete-cutoff", "broken-trailer", "late-event"))


def check(binary):
    if not ssl.HAS_ALPN or not shutil.which("openssl"):
        print("provider HTTPS: skipped (ALPN or openssl unavailable)", flush=True)
        return
    with tempfile.TemporaryDirectory(prefix="snag-provider-https-") as tmp:
        root = Path(tmp).resolve()
        cert, key = root / "cert.pem", root / "key.pem"
        conf = root / "openssl.cnf"
        conf.write_text("[req]\nprompt=no\ndistinguished_name=dn\nx509_extensions=ext\n"
                        "[dn]\nCN=localhost\n[ext]\nsubjectAltName=DNS:localhost\n"
                        "basicConstraints=critical,CA:TRUE\n"
                        "keyUsage=critical,digitalSignature,keyEncipherment,keyCertSign\n"
                        "extendedKeyUsage=serverAuth\n")
        subprocess.run(["openssl", "req", "-x509", "-newkey", "rsa:2048", "-nodes",
                        "-days", "1", "-keyout", str(key), "-out", str(cert),
                        "-config", str(conf)], check=True, capture_output=True)
        context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        context.load_cert_chain(cert, key)
        context.set_alpn_protocols(["h2", "http/1.1"])
        server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Handler)
        server.daemon_threads = False  # server_close joins all accepted connections.
        server.socket = context.wrap_socket(server.socket, server_side=True)
        server.protocols, server.requests, server.resets = [], [], 0
        thread = threading.Thread(target=server.serve_forever, daemon=True)
        thread.start()
        config = root / "config.ini"
        config.write_text("[agent]\nmodel=tls-model\nread_agents_md=false\nmax_turn_retries=0\n"
            f"[provider fixture]\nbase_url=https://localhost:{server.server_port}/v1\n"
            'api_key="fixture-secret"\nconnect_timeout_ms=2000\nrequest_timeout_ms=5000\n'
            "idle_timeout_ms=3000\nexact_token_count=false\nnative_compaction=false\n"
            "[ui]\ncolor=never\n")
        config.chmod(0o600)
        env = {**os.environ, "HOME": str(root), "SSL_CERT_FILE": str(cert),
               "NO_PROXY": "localhost,127.0.0.1", "no_proxy": "localhost,127.0.0.1"}
        try:
            for name in ("persistent-ca", "persistent-ca-invalid", "persistent-ca-other",
                         "persistent-ca-env", "persistent-ca-hostname",
                         "count-404-auto", "count-404-strict",
                         "complete", "partial", "untrusted", "reasoning",
                         "complete-cutoff", "chunked-complete", "broken-trailer", "late-event",
                         "reasoning-tool", "reasoning-hosted", "reasoning-unknown",
                         "reasoning-partial-record", "reasoning-exhausted",
                         "reuse-tools", "reuse-server-close", "reuse-drop",
                         "reuse-accepted-close", "reuse-accepted-close-retry",
                         "reuse-accepted-close-exhausted"):
                state = root / name
                server.mode, server.attempt = name, 0
                before = len(server.requests)
                connections_before = len(server.protocols)
                case_env = dict(env)
                case_config = config
                if name.startswith("persistent-ca"):
                    if name != "persistent-ca-env":
                        case_env.pop("SSL_CERT_FILE")
                    state.mkdir(mode=0o700)
                    ca = state / "ca"
                    ca.mkdir(mode=0o700)
                    bundle = ca / ("other.pem" if name.endswith("other") else "fixture.pem")
                    bundle.write_bytes(b"invalid CA data" if name.endswith(("invalid", "env"))
                                       else cert.read_bytes())
                    case_config = root / (name + ".ini")
                    case_config.write_text(config.read_text().replace(
                        "exact_token_count=false", "exact_token_count=true"))
                    if name == "persistent-ca-hostname":
                        case_config.write_text(case_config.read_text().replace(
                            "https://localhost:", "https://127.0.0.1:"))
                    case_config.chmod(0o600)
                elif name.startswith("count-404"):
                    case_config = root / (name + ".ini")
                    case_config.write_text(config.read_text().replace(
                        "exact_token_count=false", "exact_token_count=" +
                        ("auto" if name.endswith("auto") else "true")))
                    case_config.chmod(0o600)
                elif name == "reuse-accepted-close":
                    case_config = root / (name + ".ini")
                    case_config.write_text(config.read_text().replace(
                        "max_turn_retries=0", "max_turn_retries=0\nretry_auto=false"))
                    case_config.chmod(0o600)
                elif name == "untrusted":
                    case_env.pop("SSL_CERT_FILE")
                result = subprocess.run([str(binary), "--config", str(case_config), "--dotdir",
                    str(state), "-e", "--", "answer"], env=case_env, cwd=root,
                    capture_output=True, text=True, timeout=15)
                requests = [r for r in server.requests[before:] if r[0] == "POST"]
                if name in ("persistent-ca", "persistent-ca-env"):
                    assert result.returncode == 0, result.stderr
                    assert result.stdout.strip() == "HTTPS answer once", result.stdout
                    assert [r[1] for r in requests] == [
                        "/v1/responses/input_tokens", "/v1/responses"], requests
                elif name.startswith("count-404"):
                    expected = ["/v1/responses/input_tokens"]
                    if name.endswith("auto"):
                        assert result.returncode == 0, result.stderr
                        assert result.stdout.strip() == "HTTPS answer once", result.stdout
                        expected.extend(["/v1/responses", "/v1/responses"])
                    else:
                        assert result.returncode != 0, result
                        assert "HTTP 404" in result.stderr, result.stderr
                    assert [r[1] for r in requests] == expected, requests
                elif name in ("persistent-ca-invalid", "persistent-ca-hostname"):
                    assert result.returncode != 0 and not requests, (result, requests)
                    assert "input-token count failed" in result.stderr, result.stderr
                elif name in ("complete", "reasoning", "complete-cutoff", "chunked-complete"):
                    assert result.returncode == 0, (result.stderr, server.protocols, server.resets)
                    assert result.stdout.strip() == "HTTPS answer once", result.stdout
                    assert len(requests) == (2 if name == "reasoning" else 1), requests
                    path, = journal_paths(state)
                    events = read_events(path)
                    assert sum(e["type"] == "response_completed" for e in events) == 1
                    assert not any(e["type"] == "response_failed" for e in events)
                elif name.startswith("reuse-accepted-close"):
                    path, = journal_paths(state)
                    events = read_events(path)
                    assert sum(e["type"] == "tool_finished" for e in events) == 1
                    connections = len(server.protocols) - connections_before
                    if name.endswith("retry"):
                        assert result.returncode == 0, result.stderr
                        assert result.stdout.strip() == "HTTPS answer once", result.stdout
                        assert len(requests) == 3, requests
                        assert connections == 2, (name, connections)
                        assert result.stderr.count("provider attempt 1/2 failed:") == 1, result.stderr
                        assert sum(e["type"] == "response_completed" for e in events) == 2
                    else:
                        exhausted = name.endswith("exhausted")
                        assert result.returncode != 0, result
                        assert len(requests) == (4 if exhausted else 2), requests
                        assert connections == (3 if exhausted else 1), (name, connections)
                        failure, = [e["data"] for e in events if e["type"] == "response_failed"]
                        assert failure["retry_count"] == (2 if exhausted else 0), failure
                        assert sum(e["type"] == "response_completed" for e in events) == 1
                elif name.startswith("reuse-"):
                    assert result.returncode == 0, result.stderr
                    assert result.stdout.strip() == "HTTPS answer once", result.stdout
                    assert len(requests) == 3, requests
                    connections = len(server.protocols) - connections_before
                    expected = {"reuse-tools": 1, "reuse-server-close": 3, "reuse-drop": 2}[name]
                    assert connections == expected, (name, connections, expected)
                    path, = journal_paths(state)
                    events = read_events(path)
                    assert sum(e["type"] == "tool_finished" for e in events) == 2
                    assert sum(e["type"] == "response_completed" for e in events) == 3
                elif name == "partial":
                    assert result.returncode != 0, result
                    assert "provider transport failed" in result.stderr, result.stderr
                    assert len(requests) == 1, requests
                    path, = journal_paths(state)
                    events = read_events(path)
                    failure, = [e["data"] for e in events if e["type"] == "response_failed"]
                    assert failure["retry_count"] == 0, failure
                    partial, = failure["partial_public"]
                    assert partial["text"] == "partial answer", partial
                    assert not any(e["type"] == "response_completed" for e in events)
                elif name in ("broken-trailer", "late-event"):
                    expected = "mid-event" if name == "broken-trailer" else "follows terminal"
                    assert result.returncode != 0 and expected in result.stderr, result
                    assert len(requests) == 1, requests
                elif name.startswith("reasoning-"):
                    assert result.returncode != 0, result
                    assert "provider transport failed" in result.stderr, result.stderr
                    assert "response incomplete after" in result.stderr, result.stderr
                    expected = 3 if name == "reasoning-exhausted" else 1
                    assert len(requests) == expected, requests
                    if name == "reasoning-exhausted":
                        assert "retried 2 times" in result.stderr, result.stderr
                else:
                    assert result.returncode != 0 and not requests, (result, requests)
                    assert "certificate" in result.stderr.lower(), result.stderr
                assert server.resets == 0 and set(server.protocols) == {"http/1.1"}
                assert all(r[2] == "HTTP/1.1" for r in server.requests)
            print("provider HTTPS: persistent CA, token counting, trust/hostname rejection, "
                  "TLS, safe reasoning retry, completed cutoff retention, "
                  "partial output, malformed trailers and tool-loop connection reuse: ok",
                  flush=True)
        finally:
            server.shutdown()
            server.server_close()
            thread.join(timeout=5)
            assert not thread.is_alive()


if __name__ == "__main__":
    check(Path(sys.argv[1]).resolve())
