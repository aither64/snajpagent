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
        staging = tempfile.TemporaryDirectory(prefix="snag-history-helper-")
        self.addCleanup(staging.cleanup)
        self.root = Path(staging.name).resolve()
        self.dotdir = self.root / "state"
        self.session = subprocess.check_output(
            [str(READER), "--seed-history-helper", str(self.dotdir), str(self.root)],
            text=True, timeout=15).strip()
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
        self.assertEqual(ready, {"type": "ready", "session": session or self.session})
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


if __name__ == "__main__":
    unittest.main(argv=[sys.argv[0]])
