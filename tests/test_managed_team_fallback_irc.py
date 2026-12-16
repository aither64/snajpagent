#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Verify that mixed managed owners keep private IRC replies on the gateway."""

from contextlib import closing
from io import BytesIO
import json
import time
import unittest

import test_managed_team_fallback as mixed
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


if __name__ == "__main__":
    suite = unittest.TestSuite([
        PrivateFallbackTests("test_private_reply_is_gateway_only_and_masked"),
    ])
    result = unittest.TextTestRunner(verbosity=2).run(suite)
    raise SystemExit(not result.wasSuccessful() or bool(result.skipped))
