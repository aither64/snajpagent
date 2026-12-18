#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Verify protected first-turn compaction on a managed Team writer."""

import json
import unittest

import test_managed_team_fallback as mixed


ROOM_MESSAGE = "Team progress before compaction"
SUMMARY = "Private compact fixture summary"


class CompactProvider(mixed.Provider):
    def do_GET(self):
        if self.path != "/v1/models":
            return super().do_GET()
        self.record()
        if not self.credential(subscription=False):
            return self.send_error(403)
        return self.reply({"data": [{"id": "gpt-6.2-sol",
                                     "metadata": {"context_window": 120000}}]})

    def do_POST(self):
        body = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
        count = self.record(body)
        if not self.credential(subscription=False):
            return self.send_error(403)
        if self.path == mixed.GATEWAY_PATH + "/compact":
            return self.reply({"object": "response.compaction", "output": [
                {"type": "message", "role": "user", "content": [
                    {"type": "input_text", "text": SUMMARY}]},
                {"type": "compaction", "encrypted_content": "fixture-opaque-summary"},
            ]})
        if self.path != mixed.GATEWAY_PATH:
            return self.send_error(404)
        if count == 1:
            packet = mixed.tool_response(1, name="irc_send", arguments={"text": ROOM_MESSAGE})
            events = [json.loads(line[6:]) for line in packet.splitlines() if line.startswith(b"data: ")]
            terminal = events.pop()
            search = {"id": "search", "type": "web_search_call",
                      "action": {"type": "search", "query": mixed.SEARCH_DETAIL}}
            done = dict(search, status="completed", sources=[mixed.SEARCH_SOURCE])
            terminal["response"]["output"].append(done)
            terminal["response"]["usage"].update(input_tokens=20000, total_tokens=20003)
            packet = b"".join(mixed.event(event.pop("type"), **event) for event in events)
            packet += mixed.event("response.output_item.added", output_index=1,
                                  item=dict(search, status="in_progress"))
            packet += mixed.event("response.output_item.done", output_index=1, item=done)
            return self.reply(packet + mixed.event(terminal.pop("type"), **terminal))
        answer = "Answer after compact" if count == 2 else "Answer after the next Send"
        return self.reply(mixed.response(text=f"{answer} {mixed.CODEX_KEY}"))


class FirstCompactTests(mixed.ManagedTeamFallback):
    def launch(self, name, **options):
        if name == "lead":
            source = options["root"] / "frozen.ini"
            source.write_text(source.read_text().replace(
                "[provider codex-lb]\n", "[provider codex-lb]\nauto_compact_input_tokens = 10000\n"))
        return super().launch(name, **options)

    def test_first_turn_keeps_coverage_after_compaction(self):
        self.server.RequestHandlerClass = CompactProvider
        lead, peer, initial, idle = self.start_fixed_primary(None)
        view, journal, *_ = lead
        events = mixed.read_events(journal)
        first = next(event for event in events if event["type"] == "turn_started")
        compactions = [event for event in events if event["type"] == "compaction_started"]
        self.assertEqual(len(compactions), 1,
                         ([event["type"] for event in events], [path for path, _ in self.server.calls]))
        started, = compactions
        completed, = [event for event in events if event["type"] == "compaction_completed"]
        closed, = [event for event in events if event["type"] == "turn_completed"]
        phases = [next(event["seq"] for event in events if event["type"] == kind)
                  for kind in ("hosted_search_started", "hosted_search_finished", "tool_finished")]
        self.assertEqual(phases, sorted(set(phases)))
        self.assertLess(first["seq"], phases[0])
        self.assertLessEqual(phases[-1], started["data"]["source_seq"])
        self.assertLess(started["data"]["source_seq"], started["seq"])
        self.assertLess(started["seq"], completed["seq"])
        self.assertEqual(started["data"]["reason"], "proactive")
        self.assertEqual(started["data"]["model"], "gpt-6.2-sol")
        self.assertEqual(started["data"]["compaction_model"], "gpt-6.2-sol")
        for field in ("compact_id", "source_sha256", "continuation_scope"):
            self.assertEqual(completed["data"][field], started["data"][field])
        self.assertLess(completed["seq"], closed["seq"])
        self.assertEqual(closed["data"]["turn_id"], first["data"]["turn_id"])
        self.assertEqual(self.room_message(peer, ROOM_MESSAGE)["nick"], "lead")
        requests = [(path, body) for path, body in self.server.calls if body is not None]
        self.assertEqual([path for path, _ in requests], [
            mixed.GATEWAY_PATH, mixed.GATEWAY_PATH + "/compact", mixed.GATEWAY_PATH])
        self.assertIn("fixture-opaque-summary", json.dumps(requests[-1][1]["input"]))

        anchor = {"initial": {"seq": initial, "id": lead[5]}}
        page = self.protected(lead, self.watermark(idle), anchor)
        self.assertEqual(page["type"], "protected_turns_page", page)
        self.assertEqual([proof["v"] for proof in page["proofs"]], [4])
        self.assertEqual(idle["seq"], closed["seq"] + 1)
        self.assertEqual([row["text"] for row in page["rows"][1:]],
                         ["Tool started", "Tool finished", "Answer after compact <redacted:secret>"])
        for hidden in (SUMMARY, mixed.SEARCH_DETAIL, mixed.SEARCH_SOURCE, ROOM_MESSAGE):
            self.assertNotIn(hidden, json.dumps(page["rows"]))

        send = view.direct_request("Next Send after compact", self.watermark(idle))
        view.send(**send)
        receipt = view.result(send["id"])
        self.assertEqual(receipt["status"], "committed", receipt)
        later = view.until("state", lambda envelope: not envelope["state"]["active"] and
                          envelope["state"].get("last_completed_response", {}).get("seq", 0) >
                          receipt["seq"])["state"]
        newest = self.protected(lead, self.watermark(later), anchor)
        self.assertEqual([proof["v"] for proof in newest["proofs"]], [4, 4])
        self.assertEqual(newest["proofs"][0], page["proofs"][0])
        self.assertEqual(newest["rows"][:-2], page["rows"])
        self.assertEqual([row["text"] for row in newest["rows"][-2:]],
                         ["Next Send after compact", "Answer after the next Send <redacted:secret>"])
        self.assertEqual(len([body for _, body in self.server.calls if body is not None]), 4)
        self.release_team(lead, peer)


if __name__ == "__main__":
    suite = unittest.TestSuite([FirstCompactTests("test_first_turn_keeps_coverage_after_compaction")])
    result = unittest.TextTestRunner(verbosity=2).run(suite)
    raise SystemExit(not result.wasSuccessful() or bool(result.skipped))
