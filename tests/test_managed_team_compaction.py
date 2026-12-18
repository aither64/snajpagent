#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Verify protected first-turn compaction on a managed Team writer."""

import json
import threading
import unittest
import uuid

from store_history import read_boundary
from test_history_helper import ProtectedHistoryTests
from test_managed_irc import ManagedIRCTests
import test_managed_team_fallback as mixed
from test_session_view import View
from tmux_terminal import FakeResponses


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
        if name == "lead" and options.get("resume") is None:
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

        self.release_team(lead, peer)
        _, cut, proof, _ = self.seal(lead)
        self.assertIs(proof["direct_covered"], True)
        self.assertEqual((proof["initial_seq"], proof["initial_request_id"]), (initial, lead[5]))
        files = [path.stat() for path in (journal.parent, journal.with_name("lock"), journal)]
        identities = ":".join(str(value) for info in files for value in (info.st_dev, info.st_ino))
        resume_cut = (identities + ":{seq}:{end}:{sha256}".format(**cut) +
                      f":{initial}:{lead[5]}:{proof['auth_revision']}")
        original = journal.read_bytes()
        original_calls = list(self.server.calls)
        old_instance = view.capabilities["instance"]
        restored = self.launch("lead", root=journal.parents[3],
                               resume=(journal.parent.name, resume_cut), auth_dir=self.auth,
                               environment=self.environment, goal_policy=True, fixed_primary=True)
        view, resumed_journal, *_ = restored
        self.assertEqual(resumed_journal, journal)
        self.assertNotEqual(view.capabilities["instance"], old_instance)
        self.assertEqual(self.watermark(view.states[-1]), cut)
        self.assertEqual(journal.read_bytes(), original)
        self.assertEqual(self.server.calls, original_calls)

        self.attach(restored, peer, 1, 2)
        self.joined_room(restored)
        mixed.command(self, peer, mixed.RUN, mixed.CLIENT, 0, mixed.RUNNING)
        mixed.command(self, restored, mixed.RUN, mixed.HOST, 0, mixed.RUNNING)
        state = view.states[-1]
        self.assertEqual(state["managed_goal_policy_v1"]["phase"], "held")
        for action, generation in (("hold", 0), ("install", 1), ("activate", 1)):
            operation = uuid.uuid4().hex
            view.send(type="goal_policy", action=action, enabled=False, id=operation,
                      generation=view.generation, policy_generation=generation,
                      **view.goal_scope(state))
            policy = view.result(operation)
            self.assertEqual(policy["status"], "committed", policy)
        self.assertEqual(policy["managed_goal_policy_v1"]["phase"], "active")
        self.assertEqual(self.server.calls, original_calls)
        followup = "Next Send after compact"
        send = view.direct_request(followup, policy["watermark"])
        view.send(**send)
        receipt = view.result(send["id"])
        self.assertEqual((receipt["status"], receipt["event"]), ("committed", "input_received"))
        view.until("state", lambda envelope: not envelope["state"]["active"] and
                          envelope["state"].get("last_completed_response", {}).get("seq", 0) >
                          receipt["seq"])
        newest = ManagedIRCTests.protected_turns(self, view, journal, initial, lead[5], sealed=cut)
        self.assertEqual(newest["type"], "protected_turns_page", newest.get("reason"))
        self.assertEqual([proof["v"] for proof in newest["proofs"]], [4, 4])
        self.assertEqual(newest["proofs"][0], page["proofs"][0])
        self.assertEqual(newest["proofs"][1]["instance"], view.capabilities["instance"])
        self.assertEqual(newest["rows"][:-2], page["rows"])
        self.assertEqual([row["text"] for row in newest["rows"][-2:]],
                         [followup, "Answer after the next Send <redacted:secret>"])
        self.assertEqual(journal.read_bytes()[:len(original)], original)
        self.assertEqual([event["seq"] for event in mixed.read_events(journal)
                          if event["type"] == "input_received"], [initial, receipt["seq"]])
        sent, = [(path, body) for path, body in self.server.calls[len(original_calls):]
                 if body is not None]
        self.assertEqual(sent[0], mixed.GATEWAY_PATH)
        self.assertEqual(FakeResponses.latest_user(sent[1]), followup)
        self.release_team(restored, peer)


class PeerCaptionProvider(CompactProvider):
    def do_POST(self):
        body = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
        self.record(body)
        if not self.credential(subscription=False):
            return self.send_error(403)
        if self.server.caption_phase == "setup":
            return self.reply(mixed.response(text="Settled lead setup"))
        if self.server.caption_phase == "irc":
            self.hold("irc")
            return self.reply(mixed.response(text="Settled peer IRC"))
        if self.path == mixed.GATEWAY_PATH + "/compact":
            self.hold("compact_again" if self.server.caption_seen["compact"].is_set() else "compact")
            return self.reply({"object": "response.compaction", "output": [
                {"type": "message", "role": "user", "content": [
                    {"type": "input_text", "text": SUMMARY}]},
                {"type": "compaction", "encrypted_content": "fixture-opaque-summary"},
            ]})
        if self.path != mixed.GATEWAY_PATH:
            return self.send_error(404)
        for attempt, stage in enumerate(self.server.caption_tool_stages, 1):
            if not self.server.caption_seen[stage].is_set():
                self.hold(stage)
                packet = mixed.tool_response(attempt, name="irc_state", arguments={})
                events = [json.loads(line[6:]) for line in packet.splitlines()
                          if line.startswith(b"data: ")]
                events[-1]["response"]["usage"].update(input_tokens=20000, total_tokens=20003)
                return self.reply(b"".join(mixed.event(event.pop("type"), **event) for event in events))
        self.hold("final")
        return self.reply(mixed.response(text="Settled peer Direct"))

    def hold(self, stage):
        self.server.caption_seen[stage].set()
        if not self.server.caption_release[stage].wait(8):
            raise TimeoutError("caption fixture did not release " + stage)


class PeerCaptionTests(mixed.ManagedTeamFallback):
    def launch(self, name, **options):
        if name == "peer":
            source = options["root"] / "frozen.ini"
            source.write_text(source.read_text().replace(
                "[provider codex-lb]\n", "[provider codex-lb]\nauto_compact_input_tokens = 10000\n"))
        return super().launch(name, **options)

    def peer_caption(self, prior_irc):
        self.server.RequestHandlerClass = PeerCaptionProvider
        self.server.caption_phase = "setup"
        self.server.caption_tool_stages = ("first", "second") if prior_irc else ("first",)
        stages = ("irc", "first", "compact", "second", "compact_again", "final")
        self.server.caption_seen = {stage: threading.Event() for stage in stages}
        self.server.caption_release = {stage: threading.Event() for stage in self.server.caption_seen}
        for release in self.server.caption_release.values():
            self.addCleanup(release.set)
        lead, peer, _, _ = self.start_fixed_primary(None)
        view, journal, *_ = peer
        self.assertIn("direct_tail", view.capabilities["features"])
        self.assertNotIn("direct_tail", lead[0].capabilities["features"])
        observer = View(journal.parent)
        self.addCleanup(observer.close)
        startup = view.states[-1]["startup"]

        def live_tail(bound, **overrides):
            return ProtectedHistoryTests.live_tail(self, observer, bound, **overrides)

        def held_cut(stage):
            self.assertTrue(self.server.caption_seen[stage].wait(8), stage)
            bound = read_boundary(journal)
            ProtectedHistoryTests.wait_tail_state(observer, bound)
            return bound

        if prior_irc:
            self.server.caption_phase = "irc"
            route = self.joined_room(lead)
            self.send_room(lead, "peer: Check the prior role history", route)
            self.assertEqual(live_tail(held_cut("irc"))["status"], "empty")
            self.server.caption_release["irc"].set()
            view.until("state", lambda message:
                not message["state"]["active"] and
                message["state"].get("last_completed_response", {}).get("seq", 0) > startup["seq"])
        preceding = read_boundary(journal)
        ProtectedHistoryTests.wait_tail_state(view, preceding)
        self.assertEqual(live_tail(preceding)["status"], "empty")
        self.server.caption_phase = "direct"
        prompt = f"Peer Direct {mixed.GATEWAY_KEY} then {mixed.CODEX_KEY}"
        send = view.direct_request(prompt, preceding)
        view.send(**send)
        receipt = view.result(send["id"])
        self.assertEqual((receipt["status"], receipt["seq"]), ("committed", preceding["seq"] + 1))
        first_cut = held_cut("first")
        first = next(event for event in mixed.read_events(journal)
                     if event["seq"] > receipt["seq"] and event["type"] == "response_started")
        expected = {
            "preceding": preceding, "input_seq": receipt["seq"], "origin": "submit",
            "request": receipt["id"], "turn_id": first["data"]["turn_id"],
            "response_id": first["data"]["response_id"], "policy": 1,
            "user": {"id": f"event/{receipt['seq']}/input_received", "role": "user",
                     "text": "Peer Direct <redacted:secret> then <redacted:secret>"},
            "phase": "active", "end_seq": None, "preview": None,
        }
        self.assertEqual(live_tail(first_cut)["tail"], expected)
        self.assertEqual(live_tail(first_cut, session=lead[0].capabilities["session"])["status"], "conflict")
        self.server.caption_release["first"].set()
        compact_cut = held_cut("compact")
        self.assertEqual(live_tail(compact_cut)["tail"], expected)
        self.server.caption_release["compact"].set()
        if prior_irc:
            # The first compact can cover the older IRC group. Cover the
            # Direct turn's own response and tools in the next compact.
            self.assertEqual(live_tail(held_cut("second"))["tail"], expected)
            self.server.caption_release["second"].set()
            self.assertEqual(live_tail(held_cut("compact_again"))["tail"], expected)
            self.server.caption_release["compact_again"].set()
        final_cut = held_cut("final")
        self.assertEqual(live_tail(final_cut)["tail"], expected)
        self.assertEqual(live_tail(compact_cut)["status"], "conflict")
        self.server.caption_release["final"].set()
        idle = observer.until("state", lambda message: not message["state"]["active"])["state"]
        self.assertEqual(live_tail(self.watermark(idle))["status"], "empty")
        events = mixed.read_events(journal)
        started = next(event for event in events if event["seq"] > receipt["seq"] and event["type"] == "turn_started")
        compacted = [event for event in events if event["seq"] > started["seq"] and event["type"] == "compaction_started"]
        self.assertTrue(any(event["data"]["source_seq"] >= started["seq"] for event in compacted))
        self.assertEqual([event["seq"] for event in events if event["type"] == "input_received"], [receipt["seq"]])
        cut, anchor = self.watermark(idle), {"startup": startup}
        page = self.protected(peer, cut, anchor)
        self.assertEqual(page["type"], "protected_turns_page", page.get("reason"))
        self.assertEqual([proof["v"] for proof in page["proofs"]], [4] * (1 + prior_irc))
        user, = [row for row in page["rows"] if row["role"] == "user"]
        self.assertEqual({key: user[key] for key in expected["user"]}, expected["user"])
        self.release_team(lead, peer)

    def test_caption_on_first_peer_direct(self):
        self.peer_caption(False)

    def test_caption_on_peer_direct_after_irc(self):
        self.peer_caption(True)


if __name__ == "__main__":
    suite = unittest.TestSuite([FirstCompactTests("test_first_turn_keeps_coverage_after_compaction"),
                                PeerCaptionTests("test_caption_on_first_peer_direct"),
                                PeerCaptionTests("test_caption_on_peer_direct_after_irc")])
    result = unittest.TextTestRunner(verbosity=2).run(suite)
    raise SystemExit(not result.wasSuccessful() or bool(result.skipped))
