#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Verify the managed Team IRC contract using the selected native binary."""
import array
import json
import os
from pathlib import Path
import signal
import socket
import time
import unittest

from test_managed_irc import (
    ACCEPTED, ACTIVATE, ACTIVATED, OFFER, RECORD, RELEASE, RELEASED, ManagedIRCTests,
)
from test_managed_startup import ManagedStartupTests
from test_session_view import View


ENDPOINT = b"fixture/0123456789abcdef0123456789abcdef".ljust(256, b"\0")
HOST, CLIENT = range(2)
RUN, RUNNING = 8, 9


def send(test, owner, operation, side, transfer, sockets=()):
    _, _, control, _, ids, *_ = owner
    record = (2, operation, side, *ids, transfer, ENDPOINT, 0, 0, 0, 0)
    rights = [(socket.SOL_SOCKET, socket.SCM_RIGHTS,
               array.array("i", [item.fileno() for item in sockets]))] if sockets else []
    test.assertEqual(control.sendmsg([RECORD.pack(*record)], rights), RECORD.size)
    return record


def offer_pair(test, owner, side, transfer, sockets):
    record = send(test, owner, OFFER, side, transfer, sockets)
    _, _, control, credentials, *_ = owner
    identities = []
    for sock in sockets:
        info = os.fstat(sock.fileno())
        identities.extend((info.st_dev, info.st_ino))
    test.assertEqual(test.reply(control, credentials), (2, ACCEPTED, *record[2:7], *identities))


def command(test, owner, op, side, transfer, acknowledged):
    record = send(test, owner, op, side, transfer)
    _, _, control, credentials, *_ = owner
    test.assertEqual(test.reply(control, credentials), (2, acknowledged, *record[2:]))


class ManagedTeamIRCTests(ManagedStartupTests):
    reply = ManagedIRCTests.reply
    completed = ManagedIRCTests.completed
    room_state = ManagedIRCTests.room_state
    chat_scope = staticmethod(ManagedIRCTests.chat_scope)

    def attach(self, lead, member, host_transfer, client_transfer):
        agent, operator = self.pair(), self.pair()
        for owner, side, transfer, streams in (
                (lead, HOST, host_transfer, (agent[0], operator[0])),
                (member, CLIENT, client_transfer, (agent[1], operator[1]))):
            offer_pair(self, owner, side, transfer, streams)
        command(self, lead, ACTIVATE, HOST, host_transfer, ACTIVATED)
        command(self, member, ACTIVATE, CLIENT, client_transfer, ACTIVATED)
        self.joined_room(member)
        return agent, operator

    def joined_room(self, owner):
        observer = View(owner[1].parent)
        try:
            state = observer.until("state", lambda message: {
                row["route"]["identity"] for row in message["state"]["channels"]
                if row["joined"]} == {"agent", "operator"})["state"]
            return next(row["route"] for row in state["channels"]
                        if row["joined"] and row["route"]["identity"] == "operator")
        finally:
            observer.close()

    def room_message(self, owner, text):
        deadline = time.monotonic() + 8
        while time.monotonic() < deadline:
            observer = View(owner[1].parent)
            try:
                state, route = self.room_state(observer)
                before = 0
                while True:
                    scope = self.chat_scope(observer, state, route, before)
                    observer.send(type="irc_read", **scope)
                    page = observer.until("irc_read")
                    if page["status"] != "ok":
                        break
                    matches = [row for row in page["rows"] if row["text"] == text]
                    if matches:
                        self.assertEqual(len(matches), 1)
                        return matches[0]
                    if not page["more"]:
                        break
                    self.assertLess(page["next_before"], before or state["seq"] + 1)
                    before = page["next_before"]
            finally:
                observer.close()
            time.sleep(.02)
        self.fail(f"missing channel message: {text}")

    def send_room(self, owner, text, route):
        view = owner[0]
        receipt = view.result(view.submit(text, route=route))
        self.assertEqual((receipt["status"], receipt["event"]), ("committed", "irc_event_v2"))

    def assert_role_context(self, provider, name, count=1):
        deadline = time.monotonic() + 8
        while len(provider.requests) < count and time.monotonic() < deadline:
            time.sleep(.02)
        self.assertEqual(len(provider.requests), count)
        for observed in provider.requests:
            request = observed["body"]
            developer = [item["content"] for item in request["input"]
                         if item.get("role") == "developer" and "content" in item]
            self.assertEqual(developer.count(f"Scope for fixture role {name}."), 1)
            self.assertFalse(any(tool.get("name", "").startswith("host_")
                                 for tool in request["tools"]))

    @staticmethod
    def finish_with_text(provider, tool_on_first=False):
        def respond(handler, request, sequence):
            if tool_on_first and sequence == 1:
                reply = provider.function_body(sequence, "room-state", "irc_state", {})
            else:
                reply = provider.response_body(sequence, "synthetic completion")
            provider.reply(handler, reply.encode(), close_header=True)
        provider.runtime_handler = respond

    def test_multiple_peers_share_room_and_reconnect(self):
        lead = self.launch("lead")
        first = self.launch("first", peer=True)
        second = self.launch("second", peer=True)
        idle = second[0].states[-1]
        watermark = {key: idle[key] for key in ("seq", "end", "sha256")}
        second = self.resume_peer("second", second, watermark)
        self.finish_with_text(lead[-1])
        self.finish_with_text(first[-1], tool_on_first=True)
        self.finish_with_text(second[-1])
        receipt = lead[0].result(lead[0].submit(lead[6], request=lead[5]))
        self.assertEqual((receipt["status"], receipt["event"]), ("committed", "input_received"))

        agent, _ = self.attach(lead, first, 1, 1)
        host_route = self.joined_room(lead)
        self.attach(lead, second, 2, 1)
        self.assertEqual(self.joined_room(lead), host_route)
        self.assertEqual([owner[-1].requests for owner in (lead, first, second)], [[], [], []])

        command(self, first, RUN, CLIENT, 0, RUNNING)
        command(self, second, RUN, CLIENT, 0, RUNNING)
        command(self, lead, RUN, HOST, 0, RUNNING)
        command(self, lead, RUN, HOST, 0, RUNNING)
        self.assert_role_context(lead[-1], "lead")
        self.completed(lead[0], receipt["seq"])

        self.send_room(lead, "Public room before disconnect", host_route)
        initial = self.room_message(first, "Public room before disconnect")
        self.assertEqual(initial["stream"], self.room_message(second, initial["text"])["stream"])
        self.send_room(lead, "first: Read the synthetic report", host_route)
        self.assert_role_context(first[-1], "first", count=2)
        self.assertTrue(any(item.get("type") == "function_call_output" and
                            item.get("call_id") == "room-state"
                            for item in first[-1].requests[1]["body"]["input"]))
        self.assertEqual(second[-1].requests, [])

        old_first_route = self.joined_room(first)
        agent[1].shutdown(socket.SHUT_RDWR)
        command(self, first, RELEASE, CLIENT, 1, RELEASED)
        command(self, lead, RELEASE, HOST, 1, RELEASED)
        self.assertEqual(self.joined_room(lead), host_route)

        self.send_room(second, "Public room while first is away", self.joined_room(second))
        gap_message = self.room_message(lead, "Public room while first is away")
        self.assertEqual(gap_message["stream"], initial["stream"])
        self.assertGreater(gap_message["sequence"], initial["sequence"])
        self.attach(lead, first, 3, 2)
        self.assertNotEqual(self.joined_room(first), old_first_route)
        catchup = self.room_message(first, gap_message["text"])
        self.assertEqual((catchup["stream"], catchup["sequence"]),
                         (gap_message["stream"], gap_message["sequence"]))
        self.assertEqual(len(first[-1].requests), 2)
        self.assertEqual(second[-1].requests, [])

        self.send_room(second, "lead: Check the follow-up", self.joined_room(second))
        self.assert_role_context(lead[-1], "lead", count=2)
        self.send_room(lead, "first: Review the follow-up", host_route)
        self.assert_role_context(first[-1], "first", count=3)
        self.assertEqual(second[-1].requests, [])

        self.send_room(lead, "second: Review after native Resume", host_route)
        self.assert_role_context(second[-1], "second")

        command(self, lead, RELEASE, HOST, 0, RELEASED)
        command(self, first, RELEASE, CLIENT, 2, RELEASED)
        command(self, second, RELEASE, CLIENT, 1, RELEASED)

    def test_run_then_immediate_withdrawal(self):
        lead = self.launch("lead")
        peer = self.launch("peer", peer=True)
        view, _, control, credentials, _, request, prompt, provider = lead
        self.finish_with_text(provider)
        receipt = view.result(view.submit(prompt, request=request))
        self.assertEqual((receipt["status"], receipt["event"]), ("committed", "input_received"))
        self.attach(lead, peer, 1, 1)
        self.joined_room(lead)
        command(self, lead, RELEASE, HOST, 0, RELEASED)
        command(self, peer, RELEASE, CLIENT, 1, RELEASED)
        self.assertEqual(provider.requests, [])
        self.assertEqual(view.receipt(request), receipt)

        self.attach(lead, peer, 2, 2)
        stale_route = self.joined_room(lead)
        command(self, peer, RUN, CLIENT, 0, RUNNING)

        # Queue both packets while the disposable owner is stopped. This
        # makes RELEASE readable at the boundary that acknowledges RUN.
        pidfd = view.fixture_pidfd
        status = Path(f"/proc/{credentials[0]}/stat")
        signal.pidfd_send_signal(pidfd, signal.SIGSTOP)
        try:
            deadline = time.monotonic() + 2
            while time.monotonic() < deadline:
                if status.read_text().rsplit(")", 1)[1].split()[0] == "T":
                    break
                time.sleep(.005)
            else:
                self.fail("disposable fixture owner did not stop")
            run = send(self, lead, RUN, HOST, 0)
            release = send(self, lead, RELEASE, HOST, 0)
        finally:
            signal.pidfd_send_signal(pidfd, signal.SIGCONT)
        self.assertEqual(self.reply(control, credentials), (2, RUNNING, *run[2:]))
        self.assertEqual(self.reply(control, credentials), (2, RELEASED, *release[2:]))
        self.assert_role_context(provider, "lead")
        self.completed(view, receipt["seq"])
        self.assertEqual(view.receipt(request), receipt)
        rejected = view.result(view.submit("Room is withdrawn", route=stale_route))
        self.assertEqual(rejected["status"], "rejected")
        self.assertEqual(len(provider.requests), 1)


if __name__ == "__main__":
    suite = unittest.TestSuite([
        ManagedStartupTests("test_idle_peer_history_and_resume"),
        ManagedStartupTests("test_context_on_compaction_retry"),
        ManagedStartupTests("test_leading_only_profile_refuses_context_owner"),
        ManagedTeamIRCTests("test_multiple_peers_share_room_and_reconnect"),
        ManagedTeamIRCTests("test_run_then_immediate_withdrawal"),
    ])
    result = unittest.TextTestRunner(verbosity=2).run(suite)
    raise SystemExit(not result.wasSuccessful() or bool(result.skipped))
