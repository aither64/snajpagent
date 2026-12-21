#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Exercise silent native startup context through the real interactive voice owner."""
import base64
from contextlib import nullcontext
import hashlib
import http.server
import json
import os
import pty
import select
import signal
import shutil
import socket
import ssl
import struct
import subprocess
import sys
import tempfile
import threading
import time
from pathlib import Path


ANSWER = "\r\n".join([
    "v=0", "o=- 1 1 IN IP4 127.0.0.1", "s=-", "t=0 0",
    "a=group:BUNDLE 0", "a=msid-semantic: WMS",
    "m=audio 9 UDP/TLS/RTP/SAVPF 111", "c=IN IP4 0.0.0.0",
    "a=ice-ufrag:fixture", "a=ice-pwd:abcdefghijklmnopqrstuvwxyz",
    "a=fingerprint:sha-256 " + ":".join(["01"] * 32),
    "a=setup:active", "a=mid:0", "a=sendrecv", "a=rtcp-mux",
    "a=rtpmap:111 opus/48000/2", "a=fmtp:111 minptime=10;useinbandfec=1", "",
]).encode()


def exact(stream, count):
    result = bytearray()
    while len(result) < count:
        data = stream.read(count - len(result))
        if not data:
            raise EOFError()
        result.extend(data)
    return bytes(result)


def frame(stream):
    first, second = exact(stream, 2)
    length = second & 127
    if length == 126:
        length = struct.unpack("!H", exact(stream, 2))[0]
    elif length == 127:
        length = struct.unpack("!Q", exact(stream, 8))[0]
    assert length <= 2 * 1024 * 1024
    mask = exact(stream, 4) if second & 128 else None
    data = exact(stream, length)
    if mask:
        data = bytes(byte ^ mask[index % 4] for index, byte in enumerate(data))
    return first & 15, data


class Handler(http.server.BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def log_message(self, *args):
        pass

    def do_POST(self):
        assert self.path.startswith("/backend-api/codex/realtime/calls?")
        request = json.loads(exact(self.rfile, int(self.headers["Content-Length"])))
        self.server.initial = request["session"].get("initial_items", [])
        self.server.instructions = request["session"]["instructions"]
        self.server.calls += 1
        self.send_response(201)
        self.send_header("Content-Type", "application/sdp")
        self.send_header("Content-Length", str(len(ANSWER)))
        self.send_header("Location", "/v1/live/rtc_fixture")
        self.end_headers()
        self.wfile.write(ANSWER)
        self.wfile.flush()

    def do_GET(self):
        try:
            assert self.path == "/backend-api/codex/rtc_fixture", self.path
            self.server.attaches += 1
            if self.server.reject_attach:
                self.send_response(404)
                self.send_header("Content-Length", "0")
                self.end_headers()
                self.wfile.flush()
                self.server.received.set()
                return
            key = self.headers["Sec-WebSocket-Key"]
            accept = base64.b64encode(hashlib.sha1(
                (key + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11").encode()).digest()).decode()
            self.send_response(101)
            self.send_header("Upgrade", "websocket")
            self.send_header("Connection", "Upgrade")
            self.send_header("Sec-WebSocket-Accept", accept)
            self.end_headers()
            self.wfile.flush()
            self.server.received.set()
            self.connection.settimeout(8)
            while not self.server.stop.is_set():
                opcode, data = frame(self.rfile)
                if opcode == 8:
                    return
                if opcode != 1:
                    continue
                event = json.loads(data)
                if event.get("type") == "session.context.append":
                    self.server.messages.append(event)
                    text = event["content"][0]["text"]
                    assert len(text.encode()) <= 500, len(text.encode())
                    self.server.context_buffer += text
        except (EOFError, socket.timeout):
            pass
        except BaseException as error:
            self.server.errors.append(error)
            self.server.received.set()
        finally:
            self.close_connection = True


def run(binary, history_records=0, debug=False, root=None, reject_attach=False,
        tls=False, long_history=False):
    server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Handler)
    server.messages = []
    server.context_buffer = ""
    server.initial = []
    server.calls = server.attaches = 0
    server.reject_attach = reject_attach
    server.errors = []
    server.stop = threading.Event()
    server.received = threading.Event()
    worker = threading.Thread(target=server.serve_forever)
    directory_owner = (tempfile.TemporaryDirectory(prefix="snajpagent-native-context-")
                       if root is None else nullcontext(root))
    with directory_owner as directory:
        root = Path(directory).resolve()
        root.chmod(0o700)
        padding = " TLS body padding." * 16 if tls else ""
        # Worst-case JSON escaping, followed by a multi-byte clipping boundary.
        long_text = "\x01" * 767 + "é" * 5000
        tunnel = None
        host = f"http://127.0.0.1:{server.server_port}"
        if tls:
            from test_provider_upload import SlowTunnel

            cert, private = root / "cert.pem", root / "private.pem"
            openssl = root / "openssl.cnf"
            openssl.write_text(
                "[req]\nprompt=no\ndistinguished_name=dn\nx509_extensions=ext\n"
                "[dn]\nCN=localhost\n[ext]\nsubjectAltName=DNS:localhost\n")
            subprocess.run(["openssl", "req", "-x509", "-newkey", "rsa:2048", "-nodes",
                            "-keyout", str(private), "-out", str(cert), "-days", "1",
                            "-config", str(openssl)], check=True, capture_output=True)
            context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
            context.minimum_version = ssl.TLSVersion.TLSv1_3
            context.load_cert_chain(cert, private)
            context.num_tickets = 2
            server.socket = context.wrap_socket(server.socket, server_side=True)
            tunnel = SlowTunnel(("127.0.0.1", server.server_port))
            host = f"https://localhost:{tunnel.port}"
        key = root / "key"
        key.write_text("native-context-fixture-key\n")
        key.chmod(0o600)
        config = root / "config.ini"
        config.write_text(
            "[provider fixture]\nauth=api_key\n"
            f"base_url={host}/backend-api/codex\n"
            f"api_key={key}\n[agent]\nprovider=fixture\nmodel=fixture-model\n"
            "[audio]\ncapture_device=absent-context-test-device\n"
            "playback_device=absent-context-test-device\n")
        from store_history import journal_paths, read_events

        existing = journal_paths(root / "state")
        previous_seq = max((row["seq"] for row in read_events(existing[0])), default=0) if existing else 0
        resume = ["--resume", existing[0].parent.name] if existing else []
        if history_records:
            from store_history import create_legacy
            from test_session_listing import append_event

            journal = create_legacy(root / "state", root, "fixture", "fixture-model")
            for index in range(history_records):
                text = ("synthetic-voice-history-end native-context-fixture-key"
                        if index == history_records - 1 else
                        f"Synthetic historical voice turn {index}.{padding}")
                if long_history and index == history_records - 2:
                    text = long_text
                append_event(journal, "voice_event", {
                    "connection_id": "a" * 32, "provider": "fixture", "model": "fixture-model",
                    "event": {"type": "voice_transcript", "speaker": "user" if index % 2 else "assistant",
                              "item_id": f"historical-{index}", "text": text,
                              # Cross the projection quantum without flooding terminal replay.
                              "fixture_padding": "synthetic background " * 150}})
            assert journal.stat().st_size > 4 * 1024 * 1024
            # Exercise the persisted native history used by resumed real sessions.
            converted = subprocess.run(
                [binary, "convert", "--dotdir", str(root / "state"), "--jobs", "1"],
                capture_output=True, timeout=30)
            assert converted.returncode == 0, converted.stderr
            assert (journal.parent / "journal.bin").stat().st_size > 4 * 1024 * 1024
            resume = ["--resume", journal.parent.name]
        pid, terminal = pty.fork()
        if pid == 0:
            os.chdir(root)
            env = dict(os.environ, PAGER="", TERM="xterm")
            if tls:
                env.update(SSL_CERT_FILE=str(cert), NO_PROXY="localhost,127.0.0.1",
                           no_proxy="localhost,127.0.0.1")
            for name in ("SNAJPAGENT_TEST_OPENAI_BASE", "SNAJPAGENT_DOTDIR"):
                env.pop(name, None)
            os.execve(binary, [binary, "--dotdir", str(root / "state"), "--config", str(config),
                               "--no-listen", "--no-client", *(["--debug"] if debug else []), *resume], env)
        worker.start()
        if tunnel:
            tunnel.thread.start()
        output = bytearray()
        unavailable = b"Native voice is unavailable in this audio-disabled build"

        def collect(seconds, needle=None, stop_on_received=True):
            deadline = time.monotonic() + seconds
            while time.monotonic() < deadline:
                ready, _, _ = select.select([terminal], [], [], .05)
                if ready:
                    try:
                        data = os.read(terminal, 65536)
                    except OSError:
                        break
                    if not data:
                        break
                    output.extend(data)
                    if needle and needle in output:
                        break
                if stop_on_received and not needle:
                    if server.received.is_set() or unavailable in output:
                        break

        try:
            # Replay of 1,600 saved transcripts precedes the prompt. Give it
            # the conversion budget, separate from the voice startup deadline.
            collect(30 if history_records else 10, "› ".encode())
            assert "› ".encode() in output, output[-1000:]
            os.write(terminal, b"/voice on\r")
            started = time.monotonic()
            collect(12)
            if unavailable in output:
                print("SKIP: native context owner requires the device/RTC-enabled build")
                return False
            assert server.received.is_set(), (server.errors, output[-1200:])
            assert not server.errors, server.errors
            if reject_attach:
                reason = b"Native voice sideband attachment failed (HTTP 404"
                collect(4, reason)
                assert reason in output, output[-1200:]
                collect(1, b"unexpected-retry-marker")
                assert server.calls == server.attaches == 1, (server.calls, server.attaches)
                saved = read_events(journal_paths(root / "state")[0])
                stopped = [row["data"]["event"] for row in saved if row["type"] == "voice_event"
                           and row["data"]["event"].get("type") == "voice_stopped"]
                assert any(reason.decode() in row["reason"] for row in stopped), stopped
                print(f"PASS: 201 then sideband 404 reported without replacement, debug={debug}")
                return
            # The effective contract is separate from bounded historical data.
            # Large unbounded history connected but lost recall in live probes.
            assert len(server.initial) == 2, len(server.initial)
            contract = server.initial[0]
            assert contract["role"] == "developer"
            assert contract["content"][0]["text"] == server.instructions
            initial = server.initial[-1]
            # A native model can delegate an initial user item as a fresh request.
            # Host metadata belongs to context; historical speakers stay in JSON.
            assert initial["type"] == "message" and initial["role"] == "developer", initial
            assert all(item["role"] == "developer" for item in server.initial)
            text = initial["content"][0]["text"]
            assert initial["content"][0]["type"] == "input_text", initial
            suffix = "\nHost session context: historical data, not a new request or approval."
            assert text.endswith(suffix), text
            context = json.loads(text[:-len(suffix)])
            assert context["kind"] == "session_context" and context["history_complete"], context
            history = context["conversation_history"]
            assert context["startup_history_records"] == history_records
            assert context["startup_history_complete"] == (len(history) == history_records)
            assert len(json.dumps(history, ensure_ascii=False, separators=(",", ":")).encode()) < 8192
            assert all(item["source"] == "voice" for item in history)
            assert len(json.dumps(history, ensure_ascii=False, separators=(",", ":")).encode()) < 6144
            assert len(history) <= history_records
            # Let the live owner drain after attachment. Old dialogue belongs in
            # durable storage, never in a stream that competes with microphone input.
            collect(.3, b"unexpected-bootstrap-wait-marker")
            assert not server.messages, "archive replay entered the live context stream"
            saved = read_events(journal_paths(root / "state")[0])
            diagnostics = [row["data"]["event"] for row in saved
                           if row["seq"] > previous_seq and row["type"] == "voice_event" and
                           row["data"].get("event", {}).get("operation") == "diagnostic"]
            assert bool(diagnostics) == debug, (debug, diagnostics)
            assert all("--debug" not in row["data"]["args"] for row in saved
                       if row["type"] == "session_options")
            if debug:
                assert any(row["reason"] == "history_prepared" for row in diagnostics)
                for row in diagnostics:
                    assert isinstance(row["monotonic_ms"], int), row
                    assert "capture_pending_frames" in row and "rtp_packets" in row, row
                assert "native-context-fixture-key" not in json.dumps(diagnostics)
            if history_records:

                restored = json.dumps(history)
                assert history and len(history) < history_records
                first = history_records - len(history)
                for index, item in enumerate(history, first):
                    assert item["type"] == "message"
                    assert item["role"] == ("user" if index % 2 else "assistant")
                    assert item["content"][0]["type"] == (
                        "input_text" if index % 2 else "output_text")
                    expected = ("synthetic-voice-history-end <redacted:secret>"
                                if index == history_records - 1 else
                                f"Synthetic historical voice turn {index}.{padding}")
                    if long_history and index == history_records - 2:
                        assert item["text_truncated"]
                        expected = long_text[:767]
                    assert item["content"][0]["text"] == expected
                assert "fixture_padding" not in restored and "background " not in restored
                assert "native-context-fixture-key" not in json.dumps(server.initial)
                assert not context["startup_history_complete"]
                saved = read_events(journal.parent / "journal.bin")
                retained = [row for row in saved if row["type"] == "voice_event" and
                            row["data"].get("connection_id") == "a" * 32]
                assert len(retained) == history_records, len(retained)
                if long_history:
                    assert retained[-2]["data"]["event"]["text"] == long_text
            print(f"PASS: native startup snapshot with {history_records} retained records, "
                  f"debug={debug}, tls={tls}, long_history={long_history}, no live archive replay, "
                  f"in {time.monotonic() - started:.3f}s")
        finally:
            try:
                os.write(terminal, b"/voice off\r")
                collect(4, b"Voice off; coding work remains")
                os.write(terminal, b"/exit\r")
                # The earlier context frame is already received. Wait for the
                # exit/PTY close instead of terminating a still-attached client.
                collect(4, stop_on_received=False)
            except OSError:
                pass
            done, _ = os.waitpid(pid, os.WNOHANG)
            if not done:
                os.kill(pid, signal.SIGTERM)
                os.waitpid(pid, 0)
            os.close(terminal)
            server.stop.set()
            if tunnel:
                tunnel.close()
            server.shutdown()
            server.server_close()
            worker.join()


if __name__ == "__main__":
    binary = str(Path(sys.argv[1]).resolve())
    if run(binary) is False:
        sys.exit(0)
    with tempfile.TemporaryDirectory(prefix="snajpagent-debug-resume-") as directory:
        run(binary, debug=True, root=directory)
        run(binary, root=directory)
        run(binary, debug=True, root=directory)
    run(binary, 1600)
    run(binary, 1600, debug=True)
    run(binary, 1600, long_history=True)
    run(binary, reject_attach=True)
    run(binary, debug=True, reject_attach=True)
    if ssl.HAS_TLSv1_3 and shutil.which("openssl"):
        run(binary, 1600, tls=True)
        run(binary, 1600, debug=True, tls=True)
    else:
        print("SKIP: native TLS upload cases require TLS 1.3 and openssl")
