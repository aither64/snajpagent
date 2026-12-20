#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Verify exact Stop evidence against disposable native and JSONL sources."""
import hashlib
import json
import os
import struct
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

if os.name != "posix":
    sys.exit(0)

import fcntl

from store_history import create_legacy, read_boundary, read_events
from test_session_listing import append_event

BINARY = Path(sys.argv[1] if len(sys.argv) > 1 else "./snajpagent").resolve()
TURN, OTHER, RESPONSE, ITEM = "1" * 32, "2" * 32, "3" * 32, "4" * 32
PRIVATE = "private-fixture-content"
KINDS = {"turn_started": 128, "turn_cancel_requested": 130, "turn_recovery": 131,
         "turn_completed": 132, "turn_completed_silent": 133, "turn_interrupted": 134,
         "turn_failed": 135, "response_interrupted": 162}
ORIGINS = ("user", "recovery", "output")
REASONS = ("cancelled", "process_lost", "output_lost", "session_recovered")


def blocks(data, size):
    return (data[i:i + size] for i in range(0, len(data), size))


def encode_batch(data):
    return b"".join(bytes([len(part) + 1]) + part
                    for block in blocks(data, 254) for part in block.split(b"\0")) + b"\0"


def decode_batch(wire):
    result = bytearray()
    for block in blocks(wire, 255):
        codes = []
        at = 0
        while at < len(block):
            code = block[at]
            assert code and at + code <= len(block)
            codes.append(block[at + 1:at + code])
            at += code
        result.extend(b"\0".join(codes))
    return result


def text_field(value):
    data = value.encode()
    return struct.pack("<I", len(data)) + data


class Journal:
    def __init__(self, root, native):
        self.root = root
        self.dotdir = root / "state"
        self.native = native
        self.path = create_legacy(self.dotdir, root, "default", "fixture", "medium")
        self.directory = self.path.parent
        self.session = self.directory.name
        append_event(self.path, "turn_started", self.start())
        if native:
            result = subprocess.run(
                [str(BINARY), "convert", "--dotdir", str(self.dotdir), "--jobs", "1"],
                cwd=root, env={"HOME": str(root)}, capture_output=True, timeout=15)
            assert result.returncode == 0, result.stderr
            self.path = self.path.with_name("journal.bin")
            # Reuse the production converter's typed start payload. The raw fixture
            # writer below exists to construct exact cuts and contradictory suffixes.
            self.previous = 96
            self.start_payload = None
            for frame in self.path.read_bytes()[96:-1].split(b"\0"):
                image = decode_batch(frame)
                at = 112
                while at < len(image) - 80:
                    size, _, _, kind, version, flags = struct.unpack_from("<QQQHHI", image, at)
                    if kind == KINDS["turn_started"]:
                        assert version == 1 and flags == 0
                        self.start_payload = bytes(image[at + 32:at + size])
                    at += size
                self.previous += len(frame) + 1
            assert self.start_payload is not None
            self.previous -= len(frame) + 1
            self.turns = 1
        self.lower = read_boundary(self.path)
        self.bound = self.lower.copy()
        assert read_events(self.path)[-1]["data"]["turn_id"] == TURN

    def start(self, turn=TURN, number=1):
        return dict(turn_id=turn, turn_number=number, input_kind="direct",
                    queue_id=None, queue_seq=None, cwd=str(self.root), read_only=False,
                    instructions=[], text=PRIVATE, config=dict(provider="default",
                        model="fixture", effort="medium", max_parallel_commands=4,
                        parallel_tool_calls=True))

    def append(self, *events):
        if not self.native:
            for kind, data in events:
                append_event(self.path, kind, data)
            end = self.path.read_bytes()
            last = json.loads(end.splitlines()[-1])
            self.bound = dict(seq=last["seq"], end=len(end), sha256=last["event_sha256"])
            return self.bound

        encoded = []
        for kind, data in events:
            if kind == "optional":
                encoded.append((0x8FFE, 1, data))
                continue
            turn = bytes.fromhex(data["turn_id"])
            if kind == "turn_started":
                payload = turn + struct.pack("<Q", data["turn_number"]) + self.start_payload[24:]
                self.turns += 1
            elif kind == "turn_completed":
                payload = turn + bytes.fromhex(data["final_response_id"] + data["final_item_id"])
            elif kind == "turn_completed_silent":
                payload = turn + bytes.fromhex(data["response_id"]) + b"\1"
            elif kind == "turn_interrupted":
                payload = turn + bytes([ORIGINS.index(data["origin"]) + 1,
                                        REASONS.index(data["reason"]) + 1])
            elif kind == "turn_failed":
                payload = turn + b"\2" + text_field(data["message"])
            elif kind == "turn_recovery":
                payload = turn + b"\0" + text_field(data["class"]) + text_field(data["message"])
            elif kind == "response_interrupted":
                payload = turn + bytes.fromhex(RESPONSE) + struct.pack("<IBBI", 1, 1, 1, 0)
            else:
                assert kind == "turn_cancel_requested"
                payload = turn
            encoded.append((KINDS[kind], 0, payload))
        return self.append_binary(encoded)

    def append_binary(self, records):
        first = self.bound["seq"] + 1
        end = self.bound["end"]
        rows = b"".join(struct.pack("<QQQHHI", len(payload) + 32, first + i, 0, kind, 1, flags)
                        + payload for i, (kind, flags, payload) in enumerate(records))
        size = 112 + len(rows) + 80
        seq = first + len(records) - 1
        header = struct.pack("<8sQIIQQ32s8x", b"SNAGBAT", size, len(records), 112,
                             first, self.previous, bytes.fromhex(self.bound["sha256"]))
        footer = struct.pack("<8sQQQQ8x", b"SNAGEND", end, size, seq, self.turns)
        image = header + hashlib.sha256(header).digest() + rows + footer
        digest = hashlib.sha256(image).digest()
        wire = encode_batch(image + digest)
        with self.path.open("ab") as journal:
            journal.write(wire)
        self.previous = end
        self.bound = dict(seq=seq, end=end + len(wire), sha256=digest.hex())
        return self.bound

    def request(self, target=None, through=None, lower=None):
        def identity(path):
            info = path.stat()
            return dict(device=info.st_dev, inode=info.st_ino)
        request = dict(directory=identity(self.directory), journal=identity(self.path),
                       **{"from": lower or self.lower, "through": through or self.bound})
        if target is not None:
            request["turn_id"] = target
        return request

    def command(self):
        return [str(BINARY), "--internal-stop-evidence-v1", str(self.dotdir), self.session]

    def inventory(self):
        return {str(p.relative_to(self.root)): (
            p.lstat().st_ino, p.lstat().st_mode, p.lstat().st_mtime_ns,
            p.read_bytes() if p.is_file() else None)
            for p in self.root.rglob("*")}


def ending(kind, turn=TURN, origin="user", reason="cancelled"):
    data = {"turn_id": turn}
    if kind == "turn_completed":
        data.update(final_response_id=RESPONSE, final_item_id=ITEM)
    elif kind == "turn_completed_silent":
        data.update(response_id=RESPONSE, reason="room_update_quiet")
    elif kind == "turn_interrupted":
        data.update(origin=origin, reason=reason)
    elif kind == "turn_failed":
        data.update({"class": "provider", "message": PRIVATE})
    else:
        raise ValueError(kind)
    return kind, data


class StopEvidenceTests(unittest.TestCase):
    def journal(self, native):
        temporary = tempfile.TemporaryDirectory(prefix="snag-stop-evidence-")
        self.addCleanup(temporary.cleanup)
        return Journal(Path(temporary.name).resolve(), native)

    def reply(self, journal, request, *, terminal=None, settled_chain=False, error=None, wire=None):
        before = journal.inventory()
        result = subprocess.run(journal.command(),
                                input=json.dumps(request).encode() if wire is None else wire,
                                capture_output=True, env={"HOME": str(journal.root)}, timeout=8)
        self.assertEqual(journal.inventory(), before)
        self.assertEqual(result.stderr, b"")
        self.assertNotIn(PRIVATE.encode(), result.stdout)
        self.assertEqual(result.stdout.count(b"\n"), 1)
        self.assertTrue(result.stdout.endswith(b"\n"))
        if error is not None:
            self.assertEqual(result.returncode, 2)
            self.assertEqual(json.loads(result.stdout), {"type": "error", "code": error})
            return
        self.assertEqual(result.returncode, 0, result.stdout)
        expected = {"type": "verified", "session_id": journal.session,
                    **{key: request[key] for key in ("directory", "journal", "from", "through")}}
        reply = json.loads(result.stdout)
        if settled_chain:
            self.assertIs(type(reply.get("settled_chain")), int)
            expected["settled_chain"] = 1
        if terminal is not None:
            expected["terminal"] = terminal
        self.assertEqual(reply, expected)

    def test_exact_terminal_kinds_and_later_turn(self):
        for native in (False, True):
            for kind, origin, reason in [
                ("turn_completed", "", ""), ("turn_completed_silent", "", ""),
                ("turn_failed", "", ""), ("turn_interrupted", "user", "cancelled"),
                ("turn_interrupted", "recovery", "process_lost"),
                ("turn_interrupted", "recovery", "session_recovered"),
                ("turn_interrupted", "output", "output_lost"),
            ]:
                with self.subTest(native=native, kind=kind, reason=reason):
                    source = self.journal(native)
                    end = ending(kind, origin=origin, reason=reason)
                    suffix = (end, ("turn_started", source.start(OTHER, 2)),
                              ending("turn_failed", OTHER))
                    source.append(*suffix)
                    # Bytes outside the admitted prefix are not evidence.
                    with source.path.open("ab") as output:
                        output.write(b"partial-tail")
                    terminal = dict(turn_id=TURN, kind=kind, sequence=source.lower["seq"] + 1,
                                    origin=origin, reason=reason)
                    self.reply(source, source.request(TURN), terminal=terminal)
                    self.reply(source, source.request())

    def test_actual_replay_and_writer_lock(self):
        for native in (False, True):
            with self.subTest(native=native):
                source = self.journal(native)
                terminal_bound = source.append(ending("turn_failed"))
                if native:
                    # Unknown optional bytes are counted without becoming evidence.
                    source.append(("optional", PRIVATE.encode()))
                before = read_events(source.path)
                self.assertEqual(before[-1]["data"]["message"], PRIVATE)
                self.assertEqual(read_boundary(source.path), source.bound)
                with (source.directory / "lock").open("rb+") as writer:
                    fcntl.lockf(writer, fcntl.LOCK_EX | fcntl.LOCK_NB)
                    self.reply(source, source.request(TURN), terminal=dict(
                        turn_id=TURN, kind="turn_failed", sequence=terminal_bound["seq"],
                        origin="", reason=""))
                self.assertEqual(read_events(source.path), before)
                self.assertEqual(read_boundary(source.path), source.bound)

    def test_equal_forked_and_mid_batch_coordinates(self):
        for native in (False, True):
            with self.subTest(native=native):
                source = self.journal(native)
                self.reply(source, source.request())
                self.reply(source, source.request(TURN), error="absent")
                forged = dict(source.lower, sha256="0" * 64)
                self.reply(source, source.request(through=forged), error="invalid_chain")
                self.reply(source, source.request(through=forged, lower=forged),
                           error="invalid_chain")
                source.append(ending("turn_failed"), ("turn_started", source.start(OTHER, 2)))
                cut = dict(source.bound, seq=source.bound["seq"] - 1, end=source.bound["end"] - 3)
                self.reply(source, source.request(TURN, through=cut), error="invalid_chain")
                self.reply(source, source.request(TURN, through=source.lower, lower=source.bound),
                           error="invalid_chain")

    def test_ambiguity_and_non_terminal_events(self):
        for native in (False, True):
            for case in ("later-first", "duplicate", "reuse", "response-only", "malformed",
                         "unsupported"):
                with self.subTest(native=native, case=case):
                    source = self.journal(native)
                    terminal = ending("turn_failed")
                    if case == "later-first":
                        source.append(("turn_started", source.start(OTHER, 2)), terminal)
                    elif case == "duplicate":
                        source.append(terminal, ending("turn_interrupted"))
                    elif case == "reuse":
                        source.append(terminal, ("turn_started", source.start(TURN, 2)))
                    elif case == "response-only":
                        source.append(("turn_cancel_requested", {"turn_id": TURN}),
                                      ("response_interrupted", dict(turn_id=TURN,
                                           response_id=RESPONSE, cycle=1, origin="user",
                                           reason="cancelled", partial_public=[])),
                                      ("turn_recovery", dict(turn_id=TURN, message=PRIVATE,
                                           **{"class": "provider"})))
                    elif case == "unsupported":
                        source.append(terminal)
                        if native:
                            source.append_binary([(0x8FFE, 0, PRIVATE.encode())])
                        else:
                            source.append(("future_turn_metadata", {"private": PRIVATE}))
                    elif native:
                        source.append_binary([(134, 0, bytes.fromhex(TURN) + b"\1\xff")])
                    else:
                        source.append(("turn_interrupted", dict(turn_id=TURN, origin="user",
                                                               reason=PRIVATE)))
                    error = {"response-only": "absent", "unsupported": "unsupported"}
                    self.reply(source, source.request(TURN), error=error.get(case, "invalid_chain"))

    def test_optional_records_count_toward_binary_limit(self):
        source = self.journal(True)
        end = source.append(ending("turn_failed"), *(("optional", b"") for _ in range(99)))
        self.reply(source, source.request(TURN), terminal=dict(
            turn_id=TURN, kind="turn_failed", sequence=end["seq"] - 99, origin="", reason=""))
        source.append(("optional", b""))
        self.reply(source, source.request(TURN), error="limit")

    def test_post_terminal_corruption_and_replacement(self):
        for native in (False, True):
            with self.subTest(native=native):
                source = self.journal(native)
                earlier = source.append(ending("turn_failed"))
                source.append(("turn_started", source.start(OTHER, 2)))
                data = source.path.read_bytes()
                position = earlier["end"] + 12
                source.path.write_bytes(data[:position] + bytes([data[position] ^ 1])
                                        + data[position + 1:])
                self.reply(source, source.request(TURN), error="invalid_chain")
                source.path.write_bytes(data)
                original = source.request(TURN)
                retained = source.path.with_suffix(".original")
                source.path.rename(retained)
                source.path.write_bytes(data)
                source.path.chmod(0o600)
                self.reply(source, original, error="custody")
                source.path.write_bytes(data[:-1])
                self.reply(source, source.request(TURN), error="custody")

    def test_request_frame_custody_and_limits(self):
        source = self.journal(True)
        request = source.request()
        self.reply(source, dict(request, directory=dict(request["directory"], inode=1)),
                   error="custody")
        for invalid in (
            dict(request, turn_id=None),
            dict(request, through=dict(source.lower, seq=0)),
            dict(request, through=dict(source.lower, seq=2**63)),
            dict(request, through=dict(source.lower, sha256="A" * 64)),
            dict(request, unexpected=PRIVATE),
        ):
            self.reply(source, invalid, error="unsupported")
        self.reply(source, request, wire=b'{"from":{},"from":{}}', error="unsupported")
        self.reply(source, request, wire=json.dumps(request).encode() + b" {}", error="unsupported")
        self.reply(source, request, wire=b" " * 2049, error="limit")
        for lower, through in (
            (source.lower, dict(source.lower, seq=source.lower["seq"] + 101,
                                end=source.lower["end"] + 1000)),
            (source.lower, dict(source.lower, seq=source.lower["seq"] + 1,
                                end=source.lower["end"] + 4 * 1024**2 + 1)),
            (dict(source.lower, end=32 * 1024**2 + 1), dict(source.lower, end=32 * 1024**2 + 1)),
        ):
            self.reply(source, source.request(through=through, lower=lower), error="limit")

    def test_settled_chain_across_long_history(self):
        source = self.journal(True)
        lower = source.append(ending("turn_failed"))
        for _ in range(24):
            source.append(*(("optional", b""),) * 100)
        source.append(*(("optional", b""),) * 18)
        request = source.request(lower=lower)
        self.assertEqual(request["through"]["seq"] - request["from"]["seq"], 2418)
        self.reply(source, request, error="limit")
        self.reply(source, dict(request, settled_chain=1), settled_chain=True)

    def test_settled_chain_across_legacy_byte_limits(self):
        source = self.journal(True)
        lower = source.append(ending("turn_failed"))
        mib = 1024**2
        record = ("optional", b"x" * mib)
        for _ in range(5):
            source.append(record)
        request = source.request(lower=lower)
        self.assertGreater(request["through"]["end"] - lower["end"], 4 * mib)
        self.reply(source, request, error="limit")
        self.reply(source, dict(request, settled_chain=1), settled_chain=True)

        for _ in range(27):
            source.append(record)
        lower = source.bound
        source.append(("optional", b""))
        request = source.request(lower=lower)
        self.assertGreater(lower["end"], 32 * mib)
        self.reply(source, request, error="limit")
        self.reply(source, dict(request, settled_chain=1), settled_chain=True)

    def test_settled_chain_requires_exact_request_and_binary_owner(self):
        source = self.journal(True)
        lower = source.append(ending("turn_failed"))
        request = dict(source.request(lower=lower), settled_chain=1)
        self.reply(source, request, settled_chain=True)
        for value in (0, 2, True, 1.0, "1", None):
            with self.subTest(value=value):
                self.reply(source, dict(request, settled_chain=value), error="unsupported")
        for extra in ({"turn_id": TURN}, {"unknown": True}):
            self.reply(source, dict(request, **extra), error="unsupported")
        duplicate = json.dumps(request).encode()[:-1] + b', "settled_chain": 1}'
        self.reply(source, request, wire=duplicate, error="unsupported")

        legacy = self.journal(False)
        legacy.append(ending("turn_failed"))
        self.reply(legacy, dict(legacy.request(), settled_chain=1), error="unsupported")
        other = self.journal(True)
        other.append(ending("turn_failed"))
        for key in ("directory", "journal"):
            self.reply(source, dict(request, **{key: other.request()[key]}), error="custody")
        source.path.write_bytes(other.path.read_bytes())
        self.reply(source, dict(source.request(lower=other.bound, through=other.bound),
                                settled_chain=1), error="invalid_chain")

    def test_settled_chain_requires_both_exact_cuts_and_intact_source(self):
        source = self.journal(True)
        lower = source.append(ending("turn_failed"))
        source.append(("optional", b""))
        upper = source.append(("optional", b""), ("optional", b""))
        request = dict(source.request(lower=lower), settled_chain=1)
        for key in ("from", "through"):
            for change in (dict(sha256="0" * 64), dict(end=request[key]["end"] - 1),
                           dict(seq=request[key]["seq"] - 1)):
                self.reply(source, dict(request, **{key: dict(request[key], **change)}),
                           error="invalid_chain")
        interior = lower["end"] + 12
        data = source.path.read_bytes()
        source.path.write_bytes(data[:interior] + bytes([data[interior] ^ 1]) + data[interior + 1:])
        self.reply(source, request, error="invalid_chain")
        source.path.write_bytes(data[:upper["end"] - 1])
        self.reply(source, request, error="custody")
        source.path.rename(source.path.with_suffix(".original"))
        source.path.write_bytes(data)
        source.path.chmod(0o600)
        self.reply(source, request, error="custody")

    def test_pipe_deadline_without_eof(self):
        source = self.journal(True)
        before = source.inventory()
        with subprocess.Popen(source.command(), stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                              stderr=subprocess.PIPE, env={"HOME": str(source.root)}) as child:
            child.stdin.write(json.dumps(source.request()).encode())
            child.stdin.flush()
            try:
                self.assertEqual(child.wait(timeout=8), 2)
                self.assertEqual(child.stdout.read(), b'{"type":"error","code":"limit"}\n')
                self.assertEqual(child.stderr.read(), b"")
            finally:
                if child.poll() is None:
                    child.kill()
                    child.wait(timeout=2)
        self.assertEqual(source.inventory(), before)


if __name__ == "__main__":
    unittest.main(argv=[sys.argv[0]])
