#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Verify that mixed managed owners keep private IRC replies on the gateway."""

from contextlib import closing
from io import BytesIO
import json
import os
import time
import unittest

import test_managed_team_fallback as mixed
from test_managed_irc import ManagedIRCTests
from test_session_view import View


FIRST_QUERY = "fixture first private question"
FAILED_QUERY = "fixture unavailable private question"
LAST_QUERY = "fixture final private question"


class PrivateProvider(mixed.Provider):
    def do_POST(self):
        size = int(self.headers["Content-Length"])
        data = self.rfile.read(size)
        packet = json.loads(data)
        if [tool.get("name") for tool in packet.get("tools", [])] != ["irc_send"]:
            stream = self.rfile
            with BytesIO(data) as self.rfile:
                try:
                    return super().do_POST()
                finally:
                    self.rfile = stream

        count = self.record(packet)
        if self.path != mixed.GATEWAY_PATH or not self.credential(subscription=False):
            return self.send_error(403)
        chat = packet["input"][-1]["content"]
        if FAILED_QUERY in chat and LAST_QUERY not in chat:
            return self.reply({"error": {"code": "service_unavailable"}}, 503)
        label = "last" if LAST_QUERY in chat else "first"
        reply = f"fixture {label} private reply {mixed.CODEX_KEY}"
        return self.reply(mixed.tool_response(count, name="irc_send", arguments={"text": reply}))


class OpenRoomProvider(PrivateProvider):
    def do_POST(self):
        data = self.rfile.read(int(self.headers["Content-Length"]))
        body = json.loads(data)
        if [tool.get("name") for tool in body.get("tools", [])] == ["irc_send"]:
            stream = self.rfile
            with BytesIO(data) as self.rfile:
                try:
                    return super().do_POST()
                finally:
                    self.rfile = stream
        self.record(body)
        subscription = self.path == mixed.CODEX_PATH + "/responses"
        if self.path not in (mixed.GATEWAY_PATH, mixed.CODEX_PATH + "/responses") or not self.credential(subscription):
            return self.send_error(403)
        stream = mixed.response()
        if "hold response for Team history" not in json.dumps(body["input"]):
            return self.reply(stream)
        opening, rest = stream.split(b"\n\n", 1)
        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream")
        self.send_header("Content-Length", str(len(stream)))
        self.end_headers()
        self.wfile.write(opening + b"\n\n")
        self.wfile.flush()
        self.server.gateway_seen.set()
        if self.server.gateway_release.wait(12):
            self.wfile.write(rest)


class PrivateFallbackTests(mixed.ManagedTeamFallback):
    def wait_reply(self, lead, route, text):
        deadline = time.monotonic() + 8
        while time.monotonic() < deadline:
            with closing(View(lead[1].parent)) as reader:
                state = reader.until("state")["state"]
                reader.send(type="irc_read", **self.chat_scope(reader, state, route))
                page = reader.until("irc_read")
                if page["status"] == "ok" and any(row["text"] == text for row in page["rows"]):
                    self.assert_masked(json.dumps(page))
                    return
            time.sleep(.02)
        self.fail(f"missing private reply {text}")

    def test_private_reply_is_gateway_only_and_masked(self):
        self.server.RequestHandlerClass = PrivateProvider
        lead, peer, initial, _ = self.start_team()
        view = lead[0]
        tail = view.until("state", lambda envelope:
            not envelope["state"]["active"] and
            envelope["state"].get("last_completed_response", {}).get("seq", 0) > initial)["state"]
        before = len(self.server.calls)
        query = view.result(view.command("/query peer"))["selection"]
        self.assertEqual((query["identity"], query["peer"]), ("operator", "peer"))

        self.send_room(lead, f"{FIRST_QUERY} {mixed.CODEX_KEY}", query)
        self.wait_reply(lead, query, "fixture first private reply <redacted:secret>")
        self.send_room(lead, FAILED_QUERY, query)
        deadline = time.monotonic() + 8
        while len(self.server.calls) < before + 2 and time.monotonic() < deadline:
            time.sleep(.02)
        self.assertEqual(len(self.server.calls), before + 2)
        self.send_room(lead, LAST_QUERY, query)
        self.wait_reply(lead, query, "fixture last private reply <redacted:secret>")

        requests = self.server.calls[before:]
        self.assertEqual([path for path, _ in requests], [mixed.GATEWAY_PATH] * 3)
        for _, body in requests:
            self.assertEqual(body["model"], "gpt-6.2-sol")
            self.assertEqual([tool["name"] for tool in body["tools"]], ["irc_send"])
            self.assertNotIn("access_programs", body)
            self.assertNotIn("previous_response_id", body)
            self.assert_masked(json.dumps(body))
        self.assertIn(f"{FIRST_QUERY} <redacted:secret>", requests[0][1]["input"][-1]["content"])
        self.assertNotIn("fixture Team input", json.dumps(requests))

        with closing(View(lead[1].parent)) as reader:
            lead_state = reader.until("state")["state"]
        self.assertGreater(lead_state["seq"], tail["seq"])
        lead_page = self.protected(lead, self.watermark(lead_state),
                                   {"initial": {"seq": initial, "id": lead[5]}})
        self.assertEqual(lead_page["type"], "protected_turns_page")
        self.assertNotIn("private question", json.dumps(lead_page["rows"]))
        self.assertNotIn("private reply", json.dumps(lead_page["rows"]))
        with closing(View(peer[1].parent)) as reader:
            peer_state = reader.until("state")["state"]
        peer_page = self.protected(peer, self.watermark(peer_state),
                                   {"startup": peer_state["startup"]})
        self.assertEqual((peer_page["type"], peer_page["rows"]), ("protected_turns_page", []))


class OpenRoomTests(mixed.ManagedTeamFallback):
    read_chat = ManagedIRCTests.read_chat
    wait_reply = PrivateFallbackTests.wait_reply

    def assert_open_room_history(self, direct):
        self.server.RequestHandlerClass = OpenRoomProvider
        lead, peer, _, _ = self.start_fixed_primary(direct)
        view, journal, *_ = lead
        peer_route = self.joined_room(peer)
        replacement = "fixture-irc-candidate-key"
        earlier = []
        for text in ("first public room message", replacement):
            self.send_room(peer, f"{text} {mixed.CODEX_KEY}", peer_route)
            earlier.append(self.room_message(lead, f"{text} <redacted:secret>"))
        query = view.result(view.command("/query peer"))["selection"]
        private_text = "fixture operator query"
        self.send_room(lead, private_text, query)
        self.wait_reply(lead, query, "fixture first private reply <redacted:secret>")
        with closing(View(journal.parent)) as reader:
            idle, _ = self.room_state(reader, earlier[-1]["seq"] - 1)
        self.server.gateway_release.clear()
        send = view.direct_request("hold response for Team history", self.watermark(idle))
        view.send(**send)
        receipt = view.result(send["id"])
        self.assertEqual(receipt["status"], "committed")
        self.assertTrue(self.server.gateway_seen.wait(5))
        try:
            late = "public message inside the open turn"
            self.send_room(peer, late, peer_route)
            until = time.monotonic() + 4
            late_event = None
            while time.monotonic() < until:
                late_event = next((row for row in mixed.read_events(journal)
                                   if row["type"] == "irc_event_v2" and row["data"].get("text") == late), None)
                if late_event:
                    break
                time.sleep(.02)
            self.assertIsNotNone(late_event, "room message was not committed while the response was open")
            turn = next(row["seq"] for row in mixed.read_events(journal)
                        if row["type"] == "turn_started" and row["seq"] > receipt["seq"])
            with closing(View(journal.parent)) as reader:
                active, route = self.room_state(reader, late_event["seq"] - 1)
                self.assertTrue(active["active"])
                before_reads = journal.read_bytes()
                calls = len(self.server.calls)
                scope, page = self.read_chat(reader, active, route)
                self.assert_masked(json.dumps(page))
                self.assertTrue(all(row["seq"] < turn for row in page["rows"]))
                self.assertTrue(all(row in page["rows"] for row in earlier))
                self.assertFalse(any(row["text"] == private_text for row in page["rows"]))
                _, newest = self.read_chat(reader, active, route, active["seq"])
                self.assertEqual(newest, page)
                _, older = self.read_chat(reader, active, route, earlier[-1]["seq"])
                self.assertIn(earlier[0], older["rows"])
                self.assertNotIn(earlier[1], older["rows"])
                agent_route = next(row["route"] for row in active["channels"]
                                   if row["joined"] and row["route"]["identity"] == "agent")
                foreign_route = {**route, "generation": route["generation"] + 1}
                for refused in ({**scope, "route": agent_route}, {**scope, "route": foreign_route},
                                {**scope, "route": query}, {**scope, "route": query, "retained": 1},
                                {**scope, "before": active["seq"] + 1}):
                    reader.send(type="irc_read", **refused)
                    self.assertEqual(reader.until("irc_read"), {"type": "irc_read", "status": "unavailable"})
                key = self.root / "lead/key"
                saved = key.read_bytes()
                try:
                    key.write_text("changed fixture gateway source\n")
                    reader.send(type="irc_read", **scope)
                    self.assertEqual(reader.until("irc_read"), {"type": "irc_read", "status": "unavailable"})
                finally:
                    key.write_bytes(saved)
                login = self.auth / "codex.chatgpt.json"
                revision_attr = "user.snajpagent.auth-revision"
                saved_login = login.read_bytes()
                saved_revision = os.getxattr(login, revision_attr)
                try:
                    self.write_credential(3600, access=replacement, revision="4" * 32)
                    for _ in range(2):
                        reader.send(type="irc_read", **scope)
                        self.assertEqual(reader.until("irc_read"), {"type": "irc_read", "status": "unavailable"})
                finally:
                    login.write_bytes(saved_login)
                    os.setxattr(login, revision_attr, saved_revision)
                if direct:
                    # The exact open dispatch revision includes the file ctime.
                    reader.send(type="irc_read", **scope)
                    self.assertEqual(reader.until("irc_read"), {"type": "irc_read", "status": "unavailable"})
                else:
                    _, recovered = self.read_chat(reader, active, route)
                    self.assertEqual(recovered, page)
                self.assertEqual(journal.read_bytes(), before_reads)
                self.assertEqual(len(self.server.calls), calls)
        finally:
            self.server.gateway_release.set()

        view.until("state", lambda envelope:
                   not envelope["state"]["active"] and envelope["state"]["seq"] > late_event["seq"])
        self.assertEqual(self.room_message(lead, late)["seq"], late_event["seq"])
        self.assertEqual(self.room_message(lead, earlier[-1]["text"]), earlier[-1])
        self.release_team(lead, peer)

    def test_gateway_open_response_keeps_prior_public_room_readable(self):
        self.assert_open_room_history(None)

    def test_daybreak_open_response_keeps_prior_public_room_readable(self):
        self.assert_open_room_history(True)


if __name__ == "__main__":
    suite = unittest.TestSuite([
        PrivateFallbackTests("test_private_reply_is_gateway_only_and_masked"),
        OpenRoomTests("test_gateway_open_response_keeps_prior_public_room_readable"),
        OpenRoomTests("test_daybreak_open_response_keeps_prior_public_room_readable"),
    ])
    result = unittest.TextTestRunner(verbosity=2).run(suite)
    raise SystemExit(not result.wasSuccessful() or bool(result.skipped))
