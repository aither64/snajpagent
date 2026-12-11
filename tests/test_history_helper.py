#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Verify the private helper with a native store built without a provider."""
import json
import os
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

from store_history import READER, read_boundary


BINARY = Path(sys.argv[1] if len(sys.argv) > 1 else "./snajpagent").resolve()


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


if __name__ == "__main__":
    unittest.main(argv=[sys.argv[0]])
