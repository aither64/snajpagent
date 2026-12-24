#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Verify stopped evidence against disposable native and JSONL sources."""
from contextlib import nullcontext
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


ROOM_ENDPOINT = "team/" + "a" * 32
ROOM_CONNECTION = "b" * 32
ROOM_GENERATION = 7


def room_event(kind, *, identity=None, channel=True, generation=ROOM_GENERATION,
               connection=ROOM_CONNECTION, endpoint=ROOM_ENDPOINT, local=False,
               text="endpoint removed", nick="fixture", input_flag=False, source="",
               channel_membership=True, rejoin=True):
    """Encode the N binary IRC forms using synthetic admitted route identities."""
    room = "#team" if channel else ""
    flags = 8 | 64 | (2 if local else 0) | (32 if input_flag else 0)
    payload = struct.pack("<BHQ", kind, flags, 1)
    payload += b"".join(text_field(field) for field in (endpoint, room, nick, text))
    if identity is None:
        return 208, 0, payload
    membership = local and channel and channel_membership
    route_flags = (4 if membership else 0) | (8 if membership and kind == 1 else 0)
    if membership and rejoin:
        route_flags |= 16
    payload += struct.pack("<BQBBBB", route_flags, generation, identity, int(channel), 0, 0)
    payload += bytes.fromhex(connection) + bytes([1 + 2 * identity + int(channel)]) * 16
    payload += b"".join(text_field(field) for field in ("", room, source))
    if membership:
        payload += bytes([10 + identity]) * 16
    return 215, 0, payload


def room_close_records(lead):
    rows = [room_event(5, identity=1, nick=f"fixture-{peer}") for peer in range(14)] if lead else []
    rows += [room_event(2, identity=identity, channel=channel, local=True,
                        generation=ROOM_GENERATION + 1)
             for identity in (1, 0) for channel in (False, True)]
    return rows + [room_event(2)]


class StopEvidenceTests(unittest.TestCase):
    def journal(self, native):
        temporary = tempfile.TemporaryDirectory(prefix="snag-stop-evidence-")
        self.addCleanup(temporary.cleanup)
        return Journal(Path(temporary.name).resolve(), native)

    def reply(self, journal, request, *, terminal=None, error=None, wire=None, expected=None,
              lock=None):
        before = journal.inventory()
        with ((journal.directory / "lock").open("rb+") if lock else nullcontext()) as fd:
            if lock:
                # Reading the inventory closes an fd on this inode, so take
                # the process lock only after that snapshot.
                fcntl.lockf(fd, lock | fcntl.LOCK_NB)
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
        if expected is None:
            expected = {"type": "verified", "session_id": journal.session,
                        **{key: request[key] for key in ("directory", "journal", "from", "through")}}
            if terminal is not None:
                expected["terminal"] = terminal
        self.assertEqual(json.loads(result.stdout), expected)

    def cold_request(self, source, instance, revision=None):
        bounds = source.request()
        lock = (source.directory / "lock").stat()
        files = dict(directory=bounds["directory"], lock=dict(device=lock.st_dev, inode=lock.st_ino),
                     journal=bounds["journal"])
        witness = dict(schema=1, session=source.session, instance=instance, **{
            name: dict(dev=str(info["device"]), ino=str(info["inode"]))
            for name, info in files.items()}, startup=source.lower)
        if revision is not None:
            witness["auth_revision"] = revision
        path = source.directory / ".managed-cold.json"
        pending = path.with_suffix(".tmp")
        pending.write_text(json.dumps(witness, separators=(",", ":")) + "\n")
        pending.chmod(0o600)
        pending.replace(path)
        request = dict(operation="settled_eof", instance_id=instance, **files)
        return request, path, witness

    def test_settled_eof_reads_exact_stopped_witness(self):
        source = self.journal(True)
        source.append(("turn_cancel_requested", {"turn_id": TURN}), ending("turn_interrupted"))
        (source.directory / "history.idx").unlink()
        prior = None
        for instance, revision in ((TURN, None), (OTHER, "3" * 32 + ".1.2.3.4")):
            with self.subTest(instance=instance):
                request, _, _ = self.cold_request(source, instance, revision)
                expected = dict(request)
                del expected["operation"]
                expected.update(type="settled_eof", session_id=source.session,
                                through=read_boundary(source.path))
                if revision is not None:
                    expected["auth_revision"] = revision
                self.reply(source, request, expected=expected, lock=fcntl.LOCK_SH)
                if prior:
                    self.reply(source, prior, error="custody")
                prior = request
                source.lower = source.bound.copy()

    def test_settled_eof_refuses_wrong_owner_busy_or_unsettled(self):
        source = self.journal(True)
        request, witness_path, witness = self.cold_request(source, TURN)
        self.reply(source, request, error="unsupported")
        source.append(("turn_cancel_requested", {"turn_id": TURN}), ending("turn_interrupted"))

        self.reply(source, dict(request, instance_id=OTHER), error="custody")
        foreign_lock = dict(request["lock"], inode=request["lock"]["inode"] + 1)
        self.reply(source, dict(request, lock=foreign_lock), error="custody")
        self.reply(source, request, error="custody", lock=fcntl.LOCK_EX)
        witness_path.chmod(0o644)
        self.reply(source, request, error="custody")
        witness_path.chmod(0o600)

        moved = witness_path.with_suffix(".saved")
        witness_path.replace(moved)
        self.reply(source, request, error="custody")
        witness_path.symlink_to(moved.name)
        self.reply(source, request, error="custody")
        moved.replace(witness_path)

        witness_path.write_text(json.dumps(dict(witness, auth_revision="invalid")) + "\n")
        self.reply(source, request, error="custody")
        startup = dict(witness["startup"], sha256="0" * 64)
        witness_path.write_text(json.dumps(dict(witness, startup=startup)) + "\n")
        self.reply(source, request, error="invalid_chain")
        witness_path.write_text(json.dumps(witness) + "\n")
        with source.path.open("ab") as journal:
            journal.write(b"uncommitted-tail")
        self.reply(source, request, error="invalid_chain")
        moved = source.path.with_suffix(".saved")
        source.path.replace(moved)
        source.path.write_bytes(moved.read_bytes())
        source.path.chmod(0o600)
        self.reply(source, request, error="custody")

    def test_update_eof_requires_exact_stopped_witness(self):
        source = self.journal(True)
        request, _, _ = self.cold_request(source, TURN)
        request["operation"] = "update_eof"
        self.reply(source, request, error="unsupported")
        source.append(("turn_cancel_requested", {"turn_id": TURN}), ending("turn_interrupted"))
        expected = {key: value for key, value in request.items() if key != "operation"}
        expected.update(type="update_eof", session_id=source.session, through=source.bound)
        self.reply(source, request, expected=expected)
        self.reply(source, dict(request, instance_id=OTHER), error="custody")
        self.reply(source, request, error="custody", lock=fcntl.LOCK_EX)
        self.reply(source, dict(request, cut=source.bound), error="unsupported")
        with source.path.open("ab") as journal:
            journal.write(b"uncommitted-tail")
        self.reply(source, request, error="invalid_chain")

    def room_close_fixture(self, lead, rows=None):
        source = self.journal(True)
        source.append(("turn_cancel_requested", {"turn_id": TURN}), ending("turn_interrupted"))
        admitted = source.append_binary([
            room_event(1, identity=identity, local=True)
            for identity in (1, 0)
        ])
        for row in room_close_records(lead) if rows is None else rows:
            source.append_binary([row])
        request = dict(source.request(lower=admitted), operation="room_close",
                       role="lead" if lead else "member", endpoint=ROOM_ENDPOINT,
                       connection=ROOM_CONNECTION, generation=ROOM_GENERATION)
        return source, request

    def test_room_close_verifies_full_lead_and_member_eof(self):
        for lead in (True, False):
            with self.subTest(lead=lead):
                source, request = self.room_close_fixture(lead)
                expected = {key: value for key, value in request.items() if key != "operation"}
                self.reply(source, request, expected=dict(
                    expected, type="room_close", session_id=source.session))

    def test_room_close_refuses_crossed_identity_and_non_eof(self):
        source, request = self.room_close_fixture(True)
        for changes, error in (
            ({"role": "member"}, "unsupported"),
            ({"endpoint": "team/" + "c" * 32}, "unsupported"),
            ({"connection": "c" * 32}, "unsupported"),
            ({"generation": ROOM_GENERATION - 1}, "unsupported"),
            ({"directory": dict(request["directory"], inode=1)}, "custody"),
            ({"journal": dict(request["journal"], inode=1)}, "custody"),
            ({"from": dict(request["from"], sha256="0" * 64)}, "invalid_chain"),
            ({"from": dict(request["from"], end=request["from"]["end"] - 1)}, "invalid_chain"),
            ({"through": dict(request["through"], sha256="0" * 64)}, "invalid_chain"),
        ):
            with self.subTest(changes=changes):
                self.reply(source, request | changes, error=error)
        upto = source.path.stat().st_size
        source.append_binary([room_event(2)])
        self.reply(source, request, error="invalid_chain")
        with source.path.open("rb+") as journal:
            journal.truncate(upto + 1)
        self.reply(source, request, error="invalid_chain")

    def test_room_close_refuses_non_teardown_records(self):
        rows = room_close_records(False)
        for crossed in (
            [room_event(5, identity=1), *rows],
            [room_event(7, identity=1, input_flag=True), *rows],
            [room_event(2, identity=1, channel=False, local=True,
                        generation=ROOM_GENERATION + 1, source="fixture-source"), *rows[1:]],
            [(0x8FFE, 1, b"optional"), *rows],
            [rows[0], *rows],
            rows[:-2] + rows[-1:],
            rows[:-1] + [room_event(2, text="endpoint removed; discarded 1 unsent transport bytes")],
            rows + [rows[-1]],
        ):
            with self.subTest(case=crossed[0][0], count=len(crossed)):
                source, request = self.room_close_fixture(False, crossed)
                self.reply(source, request, error="unsupported")

    def test_room_close_requires_rejoin_membership_for_both_channels(self):
        for lead in (True, False):
            for identity, offset in ((1, -4), (0, -2)):
                for flags in ({"channel_membership": False}, {"rejoin": False}):
                    with self.subTest(lead=lead, identity=identity, flags=flags):
                        rows = room_close_records(lead)
                        rows[offset] = room_event(2, identity=identity, local=True,
                                                  generation=ROOM_GENERATION + 1, **flags)
                        source, request = self.room_close_fixture(lead, rows)
                        self.reply(source, request, error="unsupported")

    def recovery_boundary(self, source, role, predecessor, successor):
        cut = source.bound.copy()
        operation, config = "5" * 32, "6" * 64
        record = (bytes.fromhex(operation + source.session + predecessor + successor + config) +
                  struct.pack("<BQQ", 1 if role == "lead" else 2, cut["seq"], cut["end"]) +
                  bytes.fromhex(cut["sha256"]))
        boundary = source.append_binary([(228, 0, record)])
        return dict(status="held", operation=operation, predecessor=predecessor,
                    config_sha256=config, role=role, cut=cut, boundary=boundary)

    def recovery_source(self, role):
        source = self.journal(True)
        source.append(("turn_cancel_requested", {"turn_id": TURN}), ending("turn_interrupted"))
        legacy, _, witness = self.cold_request(source, TURN)
        proof = self.recovery_boundary(source, role, TURN, OTHER)
        witness.update(instance=OTHER, startup=proof["boundary"], context_recovery_v1=proof)
        lock = source.directory / "lock"
        os.link(lock, source.directory / "lock.recovery")
        return source, legacy, witness

    def write_recovery_witness(self, source, request, witness):
        path = source.directory / f"managed-cold-recovery-v1.{request['instance_id']}.json"
        path.write_text(json.dumps(witness, separators=(",", ":")) + "\n")
        path.chmod(0o600)

    def test_settled_eof_binds_recovery_witness_to_one_boundary(self):
        for role in ("lead", "startup"):
            with self.subTest(role=role):
                source, legacy, witness = self.recovery_source(role)
                witness["auth_revision"] = "3" * 32 + ".1.2.3.4"
                first = dict(legacy, instance_id=OTHER)
                later = dict(first, instance_id=RESPONSE)
                for request in (first, later):
                    with self.subTest(instance=request["instance_id"]):
                        current = dict(witness, instance=request["instance_id"])
                        self.write_recovery_witness(source, request, current)
                        expected = dict(request, type="settled_eof", session_id=source.session,
                                        through=source.bound, auth_revision=witness["auth_revision"])
                        del expected["operation"]
                        self.reply(source, request, expected=expected, lock=fcntl.LOCK_SH)

                source.append(("turn_started", source.start(RESPONSE, 2)),
                              ending("turn_interrupted", RESPONSE))
                current = dict(current, startup=source.bound)
                self.write_recovery_witness(source, later, current)
                source.append(("turn_started", source.start(ITEM, 3)),
                              ending("turn_interrupted", ITEM))
                self.reply(source, later, expected=dict(expected, through=source.bound))
                self.write_recovery_witness(source, later,
                                            dict(current, startup=dict(current["startup"], sha256="f" * 64)))
                self.reply(source, later, error="invalid_chain")
                self.write_recovery_witness(source, later, current)
                self.write_recovery_witness(source, first, dict(witness, startup=source.bound))
                self.reply(source, first, error="invalid_chain")
                self.recovery_boundary(source, role, RESPONSE, ITEM)
                self.reply(source, later, error="invalid_chain")

    def test_settled_eof_refuses_crossed_recovery_and_unsettled_tail(self):
        source, legacy, witness = self.recovery_source("lead")
        request = dict(legacy, instance_id=OTHER)
        guard = source.directory / "lock.recovery"
        proof = witness["context_recovery_v1"]
        self.write_recovery_witness(source, request, witness)
        self.reply(source, legacy, error="custody")
        self.reply(source, dict(request, operation="update_eof"), error="unsupported")
        self.reply(source, request, error="custody", lock=fcntl.LOCK_EX)
        for crossed in (dict(witness, instance=RESPONSE), dict(witness, directory=witness["lock"])):
            self.write_recovery_witness(source, request, crossed)
            self.reply(source, request, error="custody")
        for change in (dict(status="released"), dict(operation=ITEM), dict(predecessor=ITEM),
                       dict(role="startup"), dict(config_sha256="f" * 64),
                       dict(cut=dict(proof["cut"], sha256="f" * 64)),
                       dict(boundary=dict(proof["boundary"], sha256="f" * 64))):
            self.write_recovery_witness(source, request,
                                        dict(witness, context_recovery_v1=dict(proof, **change)))
            self.reply(source, request, error="invalid_chain")
        self.write_recovery_witness(source, request, witness)
        guard.unlink()
        self.reply(source, request, error="custody")
        self.reply(source, legacy, error="invalid_chain")
        guard.symlink_to("lock")
        self.reply(source, request, error="custody")
        guard.unlink()
        os.link(source.directory / "lock", guard)

        source.append(("turn_started", source.start(RESPONSE, 2)))
        self.reply(source, request, error="unsupported")
        with source.path.open("ab") as journal:
            journal.write(b"uncommitted-tail")
        self.reply(source, request, error="invalid_chain")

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
                self.reply(source, source.request(TURN), lock=fcntl.LOCK_EX, terminal=dict(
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
