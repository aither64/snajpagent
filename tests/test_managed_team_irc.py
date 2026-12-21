#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Verify the managed Team IRC contract using the selected native binary."""
import array
from contextlib import closing
import json
import os
from pathlib import Path
import re
import select
import signal
import socket
import sys
import threading
import time
import unittest
import uuid

from store_history import journal_frames, read_boundary, read_events
from test_managed_irc import (
    ACCEPTED, ACTIVATE, ACTIVATED, OFFER, RECORD, RELEASE, RELEASED, ManagedIRCTests,
)
from test_managed_startup import ManagedStartupTests
from test_history_helper import ProtectedHistoryTests
from test_provider_https import event, response
from test_session_view import View


ENDPOINT = b"fixture/0123456789abcdef0123456789abcdef".ljust(256, b"\0")
HOST, CLIENT = range(2)
RUN, RUNNING = 8, 9
GOAL_WORK_REMINDER = (
    "Check the results you already have and finish any work you can do. "
    "If you need a teammate's result, ask them to report back. "
    "Block this goal only when no authorized step remains. "
    "Say exactly what is missing and who can provide it. "
    "Complete the goal when its work is done."
)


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
    open_protected = ProtectedHistoryTests.open_protected
    protected_reply = ProtectedHistoryTests.protected_reply
    close_pipe = ProtectedHistoryTests.close_pipe

    def enable_goal_policy(self, view):
        scope = view.goal_scope(view.states[-1])
        for action, generation in (("hold", 0), ("install", 1), ("activate", 1)):
            operation = uuid.uuid4().hex
            view.send(type="goal_policy", action=action, enabled=True, id=operation,
                      generation=view.generation, policy_generation=generation, **scope)
            self.assertEqual(view.result(operation)["status"], "committed")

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

    def test_role_fork_keeps_empty_peer_and_room_run_inert(self):
        operation = uuid.uuid4().hex
        lead_seed = dict(version=3, child=uuid.uuid4().hex, source=uuid.uuid4().hex,
                         operation=operation, address="lead",
                         watermark=dict(seq=6, end=800, sha256="a" * 64),
                         rows=[dict(role="user", text="Lead-only inherited prompt"),
                               dict(role="assistant", text="Lead-only inherited answer")])
        peer_seed = dict(lead_seed, child=uuid.uuid4().hex, source=uuid.uuid4().hex,
                         address="peer0", rows=[])
        lead = self.launch("lead", fork=lead_seed)
        peer = self.launch("peer0", fork=peer_seed)
        lead_view, lead_journal, *_, lead_provider = lead
        lead_state = lead_view.states[-1]
        lead_cut = {key: lead_state[key] for key in ("seq", "end", "sha256")}
        prepared = self.prepare_resume(lead_view, lead_journal, lead_cut)
        self.assertEqual((prepared["status"], prepared["direct_covered"],
                          prepared["initial_seq"], prepared["initial_request_id"]),
                         ("prepared", True, 2, operation))
        lead_view.fixture_frontend.close()
        files = [path.stat() for path in (lead_journal.parent, lead_journal.with_name("lock"),
                                          lead_journal)]
        cut_prefix = ":".join(str(value) for info in files for value in (info.st_dev, info.st_ino))
        resume_cut = cut_prefix + ":{seq}:{end}:{sha256}".format(**lead_cut) + ":2:" + operation
        restored_lead = self.launch("lead", root=lead_journal.parents[3],
                                    resume=(lead_seed["child"], resume_cut))
        self.assertNotEqual(restored_lead[0].capabilities["instance"],
                            lead_view.capabilities["instance"])
        lead = (*restored_lead[:-1], lead_provider)
        startup = peer[0].states[-1]["startup"]
        cut = {key: peer[0].states[-1][key] for key in ("seq", "end", "sha256")}
        self.assertEqual(startup["seq"], 1)
        self.assertLess(startup["end"], cut["end"])
        self.assertEqual(peer[0].result(peer[0].submit("Work before RUN"))["status"], "rejected")
        peer = self.resume_peer("peer0", peer, cut)
        self.assertEqual(peer[0].states[-1]["startup"], startup)
        inherited = read_events(peer[1])[1]["data"]
        origin = {key: inherited[key] for key in ("version", "source", "watermark",
                                                 "operation", "seed_sha256")}
        page = self.peer_history(peer[0], peer[1], startup, cut, sealed=cut, fork=origin)
        self.assertEqual(page["type"], "protected_turns_page", page)
        self.assertEqual((page["rows"], page["proofs"], page["more"]),
                         ([], [dict(fork=3, seq=2, first=0, total=0)], False))
        self.attach(lead, peer, 1, 1)
        self.joined_room(lead)
        command(self, peer, RUN, CLIENT, 0, RUNNING)
        command(self, lead, RUN, HOST, 0, RUNNING)
        for owner, seed in ((lead, lead_seed), (peer, peer_seed)):
            self.assertNotIn("snapshot_ready", owner[0].capabilities["features"])
            self.assertNotIn("update_drain_v1", owner[0].capabilities["features"])
            self.assertEqual(owner[-1].requests, [])
            events = read_events(owner[1])
            self.assertEqual([(event["seq"], event["type"]) for event in events[:2]],
                             [(1, "session_created"), (2, "session_forked")])
            self.assertEqual(events[1]["data"]["rows"], seed["rows"])
            self.assertFalse(any(event["type"] in ("input_received", "turn_started")
                                 for event in events))
        peer_view = peer[0]
        self.finish_with_text(peer[-1])
        request = peer_view.submit("Explicit work for the peer")
        receipt = peer_view.result(request)
        self.assertEqual((receipt["status"], receipt["event"]), ("committed", "input_received"))
        self.completed(peer_view, receipt["seq"])
        self.assert_role_context(peer[-1], "peer0")
        self.assertNotIn("Lead-only inherited", json.dumps(peer[-1].requests))
        self.assertEqual(lead[-1].requests, [])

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

    def test_managed_lead_goal_policy(self):
        lead = self.launch("lead", goal_policy=True, prompt="Verify the build configuration.")
        peer = self.launch("peer", peer=True)
        legacy = self.launch("legacy")
        self.launch("invalid-peer", peer=True, goal_policy=True, refused=True)
        view, journal, _, _, _, request, prompt, provider = lead
        marker = "managed_goal_policy_v1"
        initial = view.states[-1]
        self.assertEqual(initial[marker], dict(selectable=False, policy_generation=0,
                         enabled=False, phase="active"))
        self.assertNotIn("managed_new_off_v1", initial)
        self.assertTrue({"goal_policy", "goal_mutate", "goal_read"}.issubset(
            view.capabilities["features"]))
        for owner in (peer, legacy):
            self.assertEqual(owner[0].states[-1]["managed_new_off_v1"], 1)
            self.assertNotIn(marker, owner[0].states[-1])
            self.assertNotIn("goal_mutate", owner[0].capabilities["features"])

        def goal_control(kind, action, scope, revision, **options):
            operation = uuid.uuid4().hex
            view.send(type=kind, id=operation, generation=view.generation, action=action,
                      policy_generation=revision, **scope, **options)
            return view.result(operation)

        scope = view.goal_scope(initial)
        for action, generation, phase in (
                ("hold", 0, "held"), ("install", 1, "installed"), ("activate", 1, "active")):
            result = goal_control("goal_policy", action, scope, generation, enabled=True)
            self.assertEqual((result["status"], result["seq"]), ("committed", 0))
            self.assertEqual(result[marker], dict(selectable=False, policy_generation=1,
                             enabled=True, phase=phase))
            self.assertEqual(result["watermark"]["seq"], initial["seq"])
            if phase == "held":
                self.assertEqual(view.result(view.submit(prompt))["status"], "rejected")
        premature = goal_control("goal_mutate", "create", scope, 1, objective="too early")
        self.assertEqual(premature["status"], "rejected")

        def respond(handler, body, sequence):
            if sequence == 1:
                reply = provider.functions_body(sequence, [
                    ("list", "list_goals", {}),
                    ("create", "create_goal", {"source": "current_request"}),
                ])
            elif sequence == 2:
                output, = [item["output"] for item in body["input"] if
                           item.get("type") == "function_call_output" and item["call_id"] == "create"]
                started = re.fullmatch(r"goal ([0-9a-f]{32}) started; .*", output)
                reply = (provider.function_body(sequence, "rewrite", "update_goal", {
                    "action": "rewrite", "id": started.group(1), "source": "current_request"})
                    if started else provider.response_body(sequence, "create was refused"))
            elif sequence == 3:
                output, = [item["output"] for item in body["input"] if
                           item.get("type") == "function_call_output" and item["call_id"] == "rewrite"]
                self.assertIn("unavailable for this action", output)
                reply = provider.response_body(sequence, "initial response")
            elif sequence == 4:
                reply = provider.function_body(
                    sequence, "forbidden", "create_goal", {"objective": "must not create"})
            elif sequence == 5:
                reply = provider.function_body(sequence, "block", "update_goal", {
                    "action": "block", "text": "wait for operator", "wait_for": "operator"})
            else:
                reply = provider.response_body(sequence, "goal finished")
            reply = reply.replace('"input_tokens":1,',
                                  '"input_tokens":1,"input_tokens_details":{"cached_tokens":0},')
            provider.reply(handler, reply.encode(), close_header=True)

        provider.runtime_handler = respond
        receipt = view.result(view.submit(prompt, request=request))
        self.assertEqual((receipt["status"], receipt["event"]), ("committed", "input_received"))
        self.attach(lead, peer, 1, 1)
        self.joined_room(lead)
        command(self, peer, RUN, CLIENT, 0, RUNNING)
        self.assertFalse(provider.requests)
        command(self, lead, RUN, HOST, 0, RUNNING)
        deadline = time.monotonic() + 8
        while not provider.requests and time.monotonic() < deadline:
            time.sleep(.02)
        self.assertTrue(provider.requests)
        self.assert_managed_goal_schema(provider.requests[0]["body"])
        self.assert_role_context(provider, "lead", 6)
        settled = view.until("state", lambda message: not message["state"]["active"] and
                             not message["state"]["active_goal_count"] and
                             message["state"]["goal_set_revision"] > receipt["seq"])["state"]
        allowed = "Automatic goals are enabled."
        for i, request_row in enumerate(provider.requests):
            self.assertEqual(i == 0, any(allowed in item.get("content", "") for item in
                             request_row["body"]["input"] if item.get("role") == "developer"))
            if i:
                create, = [tool for tool in request_row["body"]["tools"]
                           if tool.get("name") == "create_goal"]
                self.assertEqual(create["parameters"]["required"], ["objective"])
        denied, = [item["output"] for item in provider.requests[4]["body"]["input"] if
                   item.get("type") == "function_call_output" and item["call_id"] == "forbidden"]
        self.assertIn("unavailable for this turn", denied)
        scope = view.goal_scope(settled)
        view.send(type="goal_read", after=None, accounting=True, **scope)
        page = view.until("goal_page")
        goal, = page["goals"]
        self.assertEqual(goal["status"], "blocked")
        self.assertEqual(goal["turns"], 1)
        self.assertEqual(goal["tokens_used"], 6)
        view.close()
        terminal = ProtectedHistoryTests.managed_attach(self, journal.parents[3] / "frozen.ini",
                                                        journal)
        terminal.until("›".encode(), 8)
        goal_id = goal["id"]
        os.write(terminal.master, f"/goal lock {goal_id}\r".encode())
        with closing(View(journal.parent)) as observer:
            locked = observer.until("state", lambda message:
                message["state"]["goal_set_revision"] > settled["goal_set_revision"])["state"]
            protected = observer.goal_page(view.goal_scope(locked))
            self.assertTrue(next(goal["locked"] for goal in protected["goals"]
                                 if goal["id"] == goal_id))
        os.write(terminal.master, f"/goal complete {goal_id}\r".encode())
        with closing(View(journal.parent)) as observer:
            complete = observer.until("state", lambda message:
                message["state"]["goal_set_revision"] > locked["goal_set_revision"])["state"]
            protected = observer.goal_page(view.goal_scope(complete))
            self.assertEqual(next(goal["status"] for goal in protected["goals"]
                                  if goal["id"] == goal_id), "completed")
        terminal.close()
        view = View(journal.parent)
        self.addCleanup(view.close)
        idle = view.until("state")["state"]
        view.bind()

        later_prompt = "Verify that the build succeeds."

        def respond_later(handler, body, sequence):
            if sequence == 7:
                reply = provider.function_body(sequence, "later-list", "list_goals", {})
            elif sequence == 8:
                reply = provider.function_body(sequence, "later-create", "create_goal", {
                    "source": "current_request"})
            elif sequence == 10:
                reply = provider.function_body(sequence, "later-complete", "update_goal", {
                    "action": "complete"})
            else:
                reply = provider.response_body(sequence, "later response")
            provider.reply(handler, reply.encode(), close_header=True)

        provider.runtime_handler = respond_later
        watermark = {key: idle[key] for key in ("seq", "end", "sha256")}
        later = view.direct_request(later_prompt, watermark)
        view.send(**later)
        outcome = view.result(later["id"])
        self.assertEqual((outcome["status"], outcome["event"]), ("committed", "input_received"))
        self.assert_role_context(provider, "lead", 11)
        for request_row in provider.requests[6:8]:
            self.assert_managed_goal_schema(request_row["body"])
        completed = view.until("state", lambda message: not message["state"]["active"] and
                               not message["state"]["active_goal_count"] and
                               message["state"]["goal_set_revision"] > outcome["seq"])["state"]
        scope = view.goal_scope(completed)
        goals = view.goal_page(scope)["goals"]
        self.assertEqual(len(goals), 2)
        newest, = [entry for entry in goals if entry["id"] != goal_id]
        self.assertEqual(newest["status"], "completed")
        self.assertEqual(view.goal_field(scope, newest["id"], "objective")["value"], later_prompt)
        command(self, lead, RELEASE, HOST, 0, RELEASED)
        command(self, peer, RELEASE, CLIENT, 1, RELEASED)

        with closing(View(journal.parent)) as observer:
            released = observer.until("state")["state"]
        denied = goal_control("goal_mutate", "create", view.goal_scope(released), 1,
                              objective="room is gone")
        self.assertEqual(denied["status"], "rejected")
        bound = {key: released[key] for key in ("seq", "end", "sha256")}
        seal = self.prepare_resume(view, journal, bound)
        self.assertEqual(seal["status"], "prepared", seal)
        self.assertTrue(seal["direct_covered"])
        lead[0].fixture_frontend.close()
        self.assertTrue(select.select([lead[0].fixture_pidfd], [], [], 5)[0])
        files = [path.stat() for path in (journal.parent, journal.with_name("lock"), journal)]
        cut = ":".join(str(value) for info in files for value in (info.st_dev, info.st_ino))
        cut += ":{seq}:{end}:{sha256}".format(**bound) + f":{receipt['seq']}:{request}"
        resume = (journal.parent.name, cut)
        root = journal.parents[3]
        self.launch("lead", root=root, resume=resume, refused=True)
        restored = self.launch("lead", root=root, resume=resume, goal_policy=True)
        self.assertEqual(restored[0].states[-1][marker], dict(
            selectable=False, policy_generation=0, enabled=False, phase="held"))
        self.attach(restored, peer, 1, 2)
        self.joined_room(restored)
        command(self, peer, RUN, CLIENT, 0, RUNNING)
        command(self, restored, RUN, HOST, 0, RUNNING)
        with closing(View(journal.parent)) as observer:
            self.assertEqual(observer.until("state")["state"][marker]["phase"], "held")
        self.assertEqual(restored[0].result(restored[0].submit("still held"))["status"], "rejected")
        self.assertEqual(len(provider.requests), 11)
        command(self, restored, RELEASE, HOST, 0, RELEASED)
        command(self, peer, RELEASE, CLIENT, 2, RELEASED)

    def test_managed_goal_does_not_duplicate_blocked_objective(self):
        lead = self.launch("lead", goal_policy=True, prompt="Review the build scripts.")
        peer = self.launch("peer", peer=True)
        view, _, _, _, _, request, original, provider = lead
        self.enable_goal_policy(view)
        distinct = "Check the test scripts."

        def result_of(body, call_id):
            output, = [item["output"] for item in body["input"] if
                       item.get("type") == "function_call_output" and item["call_id"] == call_id]
            return output

        def respond(handler, body, sequence):
            if sequence in (1, 5, 8):
                reply = provider.function_body(sequence, f"create-{sequence}", "create_goal", {
                    "source": "current_request"})
            elif sequence == 3:
                reply = provider.function_body(sequence, "block", "update_goal", {
                    "action": "block", "text": "wait for operator", "wait_for": "operator"})
            elif sequence == 6:
                created = re.fullmatch(r"goal ([0-9a-f]{32}) started; .*", result_of(body, "create-5"))
                if created:
                    reply = provider.function_body(sequence, "block-duplicate", "update_goal", {
                        "action": "block", "id": created.group(1), "text": "wait for operator",
                        "wait_for": "operator"})
                else:
                    reply = provider.function_body(sequence, "literal", "create_goal", {
                        "objective": original})
            elif sequence == 10:
                created = result_of(body, "create-8")
                goal_id = re.fullmatch(r"goal ([0-9a-f]{32}) started; .*", created).group(1)
                reply = provider.function_body(sequence, "complete", "update_goal", {
                    "action": "complete", "id": goal_id})
            else:
                reply = provider.response_body(sequence, "Fixture turn returned.")
            provider.reply(handler, reply.encode(), close_header=True)

        def settled_after(receipt):
            return view.until("state", lambda envelope:
                not envelope["state"]["active"] and not envelope["state"]["active_goal_count"] and
                envelope["state"].get("last_completed_response", {}).get("seq", 0) > receipt
            )["state"]

        def send_fresh(text, state):
            direct = view.direct_request(text, {key: state[key] for key in ("seq", "end", "sha256")})
            view.send(**direct)
            outcome = view.result(direct["id"])
            self.assertEqual((outcome["status"], outcome["event"]), ("committed", "input_received"))
            return outcome["seq"]

        provider.runtime_handler = respond
        receipt = view.result(view.submit(original, request=request))
        self.assertEqual((receipt["status"], receipt["event"]), ("committed", "input_received"))
        self.attach(lead, peer, 1, 1)
        self.joined_room(lead)
        command(self, peer, RUN, CLIENT, 0, RUNNING)
        command(self, lead, RUN, HOST, 0, RUNNING)
        blocked = settled_after(receipt["seq"])
        goal, = view.goal_page(view.goal_scope(blocked))["goals"]
        self.assertEqual(goal["status"], "blocked")

        repeated = send_fresh(original, blocked)
        unchanged = settled_after(repeated)
        self.assertIn("eligible response", result_of(provider.requests[5]["body"], "create-5"))
        self.assertIn("eligible response", result_of(provider.requests[6]["body"], "literal"))
        self.assertEqual(unchanged["goal_set_revision"], blocked["goal_set_revision"])

        final = settled_after(send_fresh(distinct, unchanged))
        scope = view.goal_scope(final)
        goals = view.goal_page(scope)["goals"]
        self.assertEqual(len(goals), 2)
        old, = [entry for entry in goals if entry["id"] == goal["id"]]
        new, = [entry for entry in goals if entry["id"] != goal["id"]]
        self.assertEqual((old["status"], new["status"], new["turns"]), ("blocked", "completed", 1))
        self.assertEqual(view.goal_field(scope, old["id"], "objective")["value"], original)
        self.assertEqual(view.goal_field(scope, new["id"], "objective")["value"], distinct)
        self.assert_managed_goal_work(provider.requests[4]["body"], False)
        self.assert_managed_goal_work(provider.requests[5]["body"], False)
        self.assert_managed_goal_work(provider.requests[8]["body"], True)
        self.assert_managed_goal_work(provider.requests[-1]["body"], False)

    def assert_managed_goal_work(self, body, expected):
        developer = [item.get("content") for item in body["input"]
                     if item.get("role") == "developer"]
        self.assertEqual(developer.count(GOAL_WORK_REMINDER), int(expected))

    def test_managed_goal_work_reminder_stays_with_its_turn(self):
        objective = "Verify the build configuration."
        question = "What is the packaging status?"
        solo = self.launch("solo", goal_policy=True, irc_v2=False, prompt=objective)
        view, journal, _, _, _, request, _, provider = solo
        self.enable_goal_policy(view)
        asking, close_question = threading.Event(), threading.Event()
        self.addCleanup(close_question.set)

        def respond(handler, _body, sequence):
            if sequence == 1:
                reply = provider.function_body(sequence, "create", "create_goal", {
                    "source": "current_request"})
            elif sequence == 2:
                reply = provider.function_body(sequence, "status", "timer", {
                    "text": question, "delay_ms": 1})
            elif sequence == 5:
                reply = provider.function_body(sequence, "complete", "update_goal", {
                    "action": "complete"})
            else:
                if sequence == 4:
                    asking.set()
                    if not close_question.wait(5):
                        return
                reply = provider.response_body(sequence, "Fixture response.")
            provider.reply(handler, reply.encode(), close_header=True)

        provider.runtime_handler = respond
        self.assertEqual(view.result(view.submit(objective, request=request))["status"], "committed")
        self.assertTrue(asking.wait(5))
        try:
            current = view.until("state", lambda message: message["state"]["active"] and
                                 message["state"]["active_goal_count"] == 1)["state"]
            goal, = view.goal_page(view.goal_scope(current))["goals"]
            self.assertEqual((goal["status"], goal["turns"]), ("active", 0))
        finally:
            close_question.set()
        final = view.until("state", lambda message: not message["state"]["active"] and
                           not message["state"]["active_goal_count"] and
                           message["state"]["goal_set_revision"] > current["goal_set_revision"]
                           )["state"]
        completed, = view.goal_page(view.goal_scope(final))["goals"]
        self.assertEqual((completed["id"], completed["status"], completed["turns"]),
                         (goal["id"], "completed", 1))
        direct, after_create, _, unrelated, assigned, after_complete = [
            observed["body"] for observed in provider.requests]
        self.assertIn(question, json.dumps(unrelated["input"]))
        self.assertIn(goal["id"], json.dumps(assigned["input"]))
        events = read_events(journal)
        self.assertEqual([row["data"]["input_kind"] for row in events
                          if row["type"] == "turn_started"], ["direct", "timer", "goal"])
        self.assert_managed_goal_work(direct, False)
        self.assert_managed_goal_work(after_create, True)
        self.assert_managed_goal_work(assigned, True)
        self.assert_managed_goal_work(after_complete, False)
        self.assert_managed_goal_work(unrelated, False)

    def assert_managed_goal_schema(self, body):
        create, = [tool for tool in body["tools"] if tool.get("name") == "create_goal"]
        rewrite, = [tool for tool in body["tools"] if tool.get("name") == "update_goal"]
        parameters = create["parameters"]
        self.assertFalse(parameters["additionalProperties"])
        self.assertEqual(parameters["required"], ["source"])
        self.assertEqual(set(parameters["properties"]), {"source"})
        self.assertEqual(parameters["properties"]["source"]["enum"], ["current_request"])
        self.assertEqual(rewrite["parameters"]["properties"]["source"]["enum"],
                         ["current_request"])
        self.assertFalse(rewrite["parameters"]["additionalProperties"])
        self.assertIn("Required for rewrite",
                      rewrite["parameters"]["properties"]["source"]["description"])
        self.assertTrue(any("Automatic goals are enabled." in item.get("content", "") and
                            "source=current_request" in item.get("content", "")
                            for item in body["input"] if item.get("role") == "developer"))

    def test_managed_checkpoint_after_input_admission(self):
        lead = self.launch("lead", goal_policy=True)
        peer = self.launch("peer", peer=True)
        view, journal, _, _, _, request, first, provider = lead
        self.enable_goal_policy(view)
        self.finish_with_text(provider)
        initial = view.result(view.submit(first, request=request))
        self.assertEqual((initial["status"], initial["event"]), ("committed", "input_received"))
        self.attach(lead, peer, 1, 1)
        self.joined_room(lead)
        route = self.joined_room(peer)
        command(self, peer, RUN, CLIENT, 0, RUNNING)
        command(self, lead, RUN, HOST, 0, RUNNING)

        def settled_after(sequence):
            return view.until("state", lambda envelope:
                not envelope["state"]["active"] and
                envelope["state"].get("last_completed_response", {}).get("seq", 0) > sequence
            )["state"]

        def optional_records():
            records = {}
            for _, _, batch in journal_frames(journal):
                first_record = int.from_bytes(batch[20:24], "little")
                kind = bytes(batch[first_record + 24:first_record + 28])
                if kind in (b"\x01\x80\x02\x00", b"\x02\x80\x04\x00"):
                    sequence = int.from_bytes(batch[24:32], "little")
                    records[sequence] = kind
            return records

        ready = settled_after(initial["seq"])
        checkpoint = b"\x01\x80\x02\x00"
        projection = b"\x02\x80\x04\x00"
        previous = max((seq for seq, kind in optional_records().items()
                        if kind == checkpoint), default=0)
        # A plain Room message contributes one passive event; the addressed
        # request adds the Room event, IRC intent, turn start and admission.
        padding = previous + 128 - ready["seq"] - 4
        self.assertGreater(padding, 0)
        for index in range(padding):
            self.send_room(peer, f"Room cadence {index}", route)
        self.room_message(lead, f"Room cadence {padding - 1}")
        self.assertEqual(read_boundary(journal)["seq"], previous + 124)
        self.assertEqual(len(provider.requests), 1)

        addressed = "lead: Check the fixture output."
        self.send_room(peer, addressed, route)
        idle = settled_after(previous + 124)
        events = {row["seq"]: row for row in read_events(journal)}
        admission = previous + 128
        records = optional_records()
        self.assertEqual(events[admission]["type"], "input_admitted")
        self.assertEqual(records.get(admission + 1), checkpoint)
        self.assertEqual(events[admission + 2]["type"], "response_started")
        terminal, = [seq for seq, row in events.items()
                     if seq > admission and row["type"] == "turn_completed"]
        self.assertEqual(records.get(terminal + 1), projection)

        bound = {key: idle[key] for key in ("seq", "end", "sha256")}
        root = journal.parents[3]
        # Use the same scoped reader as portal History and its fixture helpers.
        values = (provider.credential,)
        reader = self.open_protected(root, root / "state", journal.parent.name, values)
        identify = ProtectedHistoryTests.file_identity
        page = self.protected_reply(reader, values, {
            "instance": view.capabilities["instance"], "watermark": bound, "through": bound["seq"],
            "before": 0, "turns": 1, "initial": {"seq": initial["seq"], "id": request},
            "directory": identify(journal.parent), "journal": identify(journal),
        })
        self.assertEqual(page["type"], "protected_turns_page", page.get("reason"))
        self.assertEqual([proof["v"] for proof in page["proofs"]], [4, 4])
        self.assertEqual(page["rows"][-1]["text"], "synthetic completion")
        room_body = provider.requests[1]["body"]
        self.assertIn(addressed, json.dumps(room_body["input"]))
        create, = [tool for tool in room_body["tools"] if tool.get("name") == "create_goal"]
        self.assertEqual(create["parameters"]["required"], ["objective"])
        self.assertEqual(view.goal_page(view.goal_scope(idle))["goals"], [])

        direct = view.direct_request("Review the fixture scripts.", bound)
        view.send(**direct)
        receipt = view.result(direct["id"])
        self.assertEqual((receipt["status"], receipt["event"]), ("committed", "input_received"))
        settled_after(receipt["seq"])
        self.assertEqual(len(provider.requests), 3)
        self.assert_managed_goal_schema(provider.requests[2]["body"])

    def test_managed_goal_onboards_distinct_direct_before_delegation(self):
        lead = self.launch("lead", goal_policy=True, prompt="Review the build scripts.")
        peer = self.launch("peer", peer=True)
        view, journal, _, _, _, request, first, provider = lead
        self.enable_goal_policy(view)
        second = "Review the packaging scripts."
        objective = "Have the peer check the test scripts and finish the review."
        delegation = "peer: Check the test scripts."
        report = "lead: The test scripts passed the review."
        baseline = "The review checklist is ready."
        (journal.parents[3] / "checklist.txt").write_text(baseline + "\n")
        waits = {1: ("Need the operator's build decision", "operator"),
                 5: ("Need the packaging report", "irc: fixture/peer")}
        checked_results = threading.Event()
        received_report = threading.Event()
        self.addCleanup(received_report.set)
        goal_ids = {}

        def result_of(body, call_id):
            output, = [item["output"] for item in body["input"] if
                       item.get("type") == "function_call_output" and item["call_id"] == call_id]
            return output

        def respond(handler, body, sequence):
            if sequence in (1, 5, 12):
                reply = provider.function_body(sequence, f"create-{sequence}", "create_goal",
                                               {"source": "current_request"})
            elif sequence in (3, 7):
                prior = {3: 1, 7: 5}[sequence]
                reason, destination = waits[prior]
                reply = provider.function_body(sequence, f"block-{sequence}", "update_goal", {
                    "action": "block", "id": goal_ids[prior],
                    "text": reason, "wait_for": destination})
            elif sequence in (2, 6, 13):
                result = result_of(body, f"create-{sequence - 1}")
                matched = re.fullmatch(r"goal ([0-9a-f]{32}) started; .*", result)
                self.assertIsNotNone(matched, result)
                goal_ids[sequence - 1] = matched.group(1)
                if sequence == 13:
                    reply = provider.function_body(sequence, "delegate", "irc_send",
                                                   {"text": delegation})
                else:
                    reply = provider.response_body(sequence, "Fixture turn returned.")
            elif sequence == 10:
                reply = provider.function_body(sequence, "duplicate", "create_goal",
                                               {"source": "current_request"})
            elif sequence == 14:
                reply = provider.function_body(sequence, "available-work", "read_file",
                                               {"path": "checklist.txt"})
            elif sequence == 15:
                self.assertIn(baseline, result_of(body, "available-work"))
                checked_results.set()
                self.assertTrue(received_report.wait(5), "addressed peer reply was not received")
                reply = provider.response_body(sequence, "Delegation complete.")
            elif sequence == 17:
                reply = provider.function_body(sequence, "complete", "update_goal",
                                               {"action": "complete", "id": goal_ids[12]})
            else:
                self.assertIn(sequence, (4, 8, 9, 11, 16, 18))
                reply = provider.response_body(sequence, "Fixture turn returned.")
            reply = reply.replace('"input_tokens":1,',
                                  '"input_tokens":1,"input_tokens_details":{"cached_tokens":0},')
            provider.reply(handler, reply.encode(), close_header=True)

        peer_provider = peer[-1]

        def return_report(handler, body, sequence):
            reply = (peer_provider.function_body(sequence, "report", "irc_send", {"text": report})
                     if sequence == 1 else peer_provider.response_body(sequence, "Review complete."))
            peer_provider.reply(handler, reply.encode(), close_header=True)

        def settled_after(sequence):
            return view.until("state", lambda envelope:
                not envelope["state"]["active"] and not envelope["state"]["active_goal_count"] and
                envelope["state"].get("last_completed_response", {}).get("seq", 0) > sequence
            )["state"]

        def submit_direct(text, state):
            direct = view.direct_request(text, {key: state[key] for key in ("seq", "end", "sha256")})
            view.send(**direct)
            outcome = view.result(direct["id"])
            self.assertEqual((outcome["status"], outcome["event"]), ("committed", "input_received"))
            return outcome["seq"]

        provider.runtime_handler = respond
        peer_provider.runtime_handler = return_report
        receipt = view.result(view.submit(first, request=request))
        self.assertEqual((receipt["status"], receipt["event"]), ("committed", "input_received"))
        self.attach(lead, peer, 1, 1)
        self.joined_room(lead)
        command(self, peer, RUN, CLIENT, 0, RUNNING)
        command(self, lead, RUN, HOST, 0, RUNNING)
        idle = settled_after(receipt["seq"])
        idle = settled_after(submit_direct(second, idle))
        blocked_scope = view.goal_scope(idle)
        blocked = {goal["id"]: goal for goal in view.goal_page(blocked_scope)["goals"]}
        self.assertEqual([goal["status"] for goal in blocked.values()], ["blocked", "blocked"])
        wording = {goal_id: view.goal_field(blocked_scope, goal_id, "objective")["value"]
                   for goal_id in blocked}
        self.assertEqual(set(wording.values()), {first, second})

        idle = settled_after(submit_direct("What is the status of the same build script review?", idle))
        self.assertEqual(len(provider.requests), 9)
        self.assertEqual(view.goal_scope(idle), blocked_scope)
        idle = settled_after(submit_direct(first, idle))
        self.assertIn("eligible response", result_of(provider.requests[10]["body"], "duplicate"))
        self.assertEqual(view.goal_scope(idle), blocked_scope)

        direct_seq = submit_direct(objective, idle)
        self.assertTrue(checked_results.wait(8), "lead did not check available work before the reply")
        self.room_message(peer, delegation)
        self.room_message(lead, report)
        received_report.set()
        final = settled_after(direct_seq)
        self.assert_role_context(peer_provider, "peer", count=2)
        self.assertIn(delegation, json.dumps(peer_provider.requests[0]["body"]["input"]))
        for observed in peer_provider.requests:
            self.assert_managed_goal_work(observed["body"], False)
        self.assertEqual(len(provider.requests), 18)
        self.assertIn(report, json.dumps(provider.requests[15]["body"]["input"]))
        self.assert_managed_goal_schema(provider.requests[11]["body"])
        for sequence in (1, 4, 5, 8, 9, 10, 11, 12, 18):
            self.assert_managed_goal_work(provider.requests[sequence - 1]["body"], False)
        for sequence in (2, 3, 6, 7, 13, 14, 15, 16, 17):
            self.assert_managed_goal_work(provider.requests[sequence - 1]["body"], True)
        for observed in provider.requests[12:]:
            body = observed["body"]
            self.assertFalse(any("Automatic goals are enabled." in item.get("content", "")
                                 for item in body["input"] if item.get("role") == "developer"))
            create, = [tool for tool in body["tools"] if tool.get("name") == "create_goal"]
            self.assertEqual(create["parameters"]["required"], ["objective"])
        scope = view.goal_scope(final)
        goals = {goal["id"]: goal for goal in view.goal_page(scope)["goals"]}
        new_id, = goals.keys() - blocked.keys()
        self.assertEqual((goals[new_id]["status"], goals[new_id]["turns"]), ("completed", 1))
        self.assertEqual(view.goal_field(scope, new_id, "objective")["value"], objective)
        for goal_id, old in blocked.items():
            self.assertEqual(goals[goal_id], old)
            self.assertEqual(view.goal_field(scope, goal_id, "objective")["value"], wording[goal_id])
        for sequence, (reason, destination) in waits.items():
            goal_id = goal_ids[sequence]
            self.assertEqual(view.goal_field(scope, goal_id, "blocker")["value"], reason)
            self.assertEqual(view.goal_field(scope, goal_id, "wait_for")["value"], destination)
        events = read_events(journal)
        start, = [event for event in events if event["type"] == "goal_started" and
                  event["data"]["goal_id"] == new_id]
        delegated, returned = [event for event in events if event["type"] == "irc_event_v2" and
                               event["data"]["text"] in (delegation, report)]
        self.assertEqual((delegated["data"]["text"], returned["data"]["text"]), (delegation, report))
        self.assertLess(direct_seq, start["seq"])
        self.assertLess(start["seq"], delegated["seq"])
        self.assertEqual([event["data"]["input_kind"] for event in events
                          if event["type"] == "turn_started" and event["seq"] > direct_seq],
                         ["direct", "goal"])

        instruction, = [item["content"] for item in provider.requests[11]["body"]["input"]
                        if item.get("role") == "developer" and
                        "Automatic goals are enabled." in item.get("content", "")]
        self.assertIn("before delegating", instruction)
        self.assertIn("Check the tool result", instruction)
        self.assertIn("Blocked goals for other work", instruction)
        self.assertIn("Compare the request with saved goal objectives", instruction)
        self.assertIn("within the existing goal's scope", instruction)

    def test_managed_goal_holds_after_prior_protection_loss(self):
        lead = self.launch("lead", goal_policy=True)
        peer = self.launch("peer", peer=True)
        view, journal, _, _, _, request, first, provider = lead
        self.enable_goal_policy(view)
        self.finish_with_text(provider)
        initial = view.result(view.submit(first, request=request))
        self.assertEqual(initial["status"], "committed")
        self.attach(lead, peer, 1, 1)
        self.joined_room(lead)
        command(self, peer, RUN, CLIENT, 0, RUNNING)
        command(self, lead, RUN, HOST, 0, RUNNING)

        def idle_after(receipt, terminal="turn_completed"):
            return view.until("state", lambda envelope:
                not envelope["state"]["active"] and envelope["state"]["seq"] > receipt["seq"] and
                read_boundary(journal) ==
                {key: envelope["state"][key] for key in ("seq", "end", "sha256")} and
                any(row["type"] == terminal and row["seq"] > receipt["seq"]
                    for row in read_events(journal))
            )["state"]

        def submit_direct(text, state):
            direct = view.direct_request(text, {key: state[key] for key in ("seq", "end", "sha256")})
            view.send(**direct)
            receipt = view.result(direct["id"])
            self.assertEqual((receipt["status"], receipt["event"]), ("committed", "input_received"))
            return receipt

        ready = idle_after(initial)
        self.assert_managed_goal_schema(provider.requests[0]["body"])
        failure = response(partial=True, text="Partial fixture response") + event(
            "response.failed", response={"error": {
                "code": "no_accounts", "message": "fixture provider unavailable",
            }})
        provider.runtime_handler = lambda handler, *_: provider.reply(
            handler, failure, close_header=True)
        failed = idle_after(submit_direct("Check the fixture response.", ready), "turn_failed")
        events = read_events(journal)
        self.assertTrue(any(row["type"] == "response_failed" and row["data"]["partial_public"]
                            for row in events if row["seq"] > ready["seq"]))
        self.assertTrue(any(row["type"] == "turn_failed"
                            for row in events if row["seq"] > ready["seq"]))
        prior_calls = len(provider.requests)

        def propose_denied(handler, body, sequence):
            if sequence == prior_calls + 1:
                create, = [tool for tool in body["tools"] if tool.get("name") == "create_goal"]
                self.assertEqual(create["parameters"]["required"], ["objective"])
                self.assertFalse(any("Automatic goals are enabled." in item.get("content", "")
                                     for item in body["input"] if item.get("role") == "developer"))
                reply = provider.function_body(sequence, "blocked-create", "create_goal",
                                               {"source": "current_request"})
            else:
                self.assertEqual(sequence, prior_calls + 2)
                denied, = [item["output"] for item in body["input"]
                           if item.get("call_id") == "blocked-create" and
                           item.get("type") == "function_call_output"]
                self.assertIn("unavailable for this turn", denied)
                reply = provider.response_body(sequence, "Fixture turn returned.")
            provider.reply(handler, reply.encode(), close_header=True)

        provider.runtime_handler = propose_denied
        final = idle_after(submit_direct("Verify the fixture result.", failed))
        self.assertEqual(len(provider.requests), prior_calls + 2)
        self.assertEqual(view.goal_page(view.goal_scope(final))["goals"], [])

    def test_solo_v1_goals_from_direct_requests(self):
        solo = self.launch("solo", goal_policy=True, irc_v2=False,
                           prompt="Check the build output.")
        view, journal, _, _, _, request, prompt, provider = solo
        marker = "managed_goal_policy_v1"
        self.assertEqual(view.states[-1][marker], dict(
            selectable=False, policy_generation=0, enabled=False, phase="active"))
        self.enable_goal_policy(view)
        question = "What did the build report?"
        followup = "Check the test output."

        def respond(handler, body, sequence):
            if sequence in (1, 6):
                reply = provider.function_body(sequence, f"create-{sequence}", "create_goal", {
                    "source": "current_request"})
            elif sequence in (3, 8):
                reply = provider.function_body(sequence, f"complete-{sequence}", "update_goal", {
                    "action": "complete"})
            else:
                reply = provider.response_body(sequence, "Fixture response")
            reply = reply.replace('"input_tokens":1,',
                                  '"input_tokens":1,"input_tokens_details":{"cached_tokens":0},')
            provider.reply(handler, reply.encode(), close_header=True)

        def idle_after(receipt):
            return view.until("state", lambda envelope:
                not envelope["state"]["active"] and not envelope["state"]["active_goal_count"] and
                envelope["state"].get("last_completed_response", {}).get("seq", 0) > receipt
            )["state"]

        def submit_direct(text, state):
            direct = view.direct_request(text, {key: state[key] for key in ("seq", "end", "sha256")})
            view.send(**direct)
            receipt = view.result(direct["id"])
            self.assertEqual((receipt["status"], receipt["event"]), ("committed", "input_received"))
            return idle_after(receipt["seq"])

        provider.runtime_handler = respond
        receipt = view.result(view.submit(prompt, request=request))
        self.assertEqual((receipt["status"], receipt["event"]), ("committed", "input_received"))
        deadline = time.monotonic() + 8
        while not provider.requests and time.monotonic() < deadline:
            time.sleep(.02)
        self.assertTrue(provider.requests)
        self.assert_managed_goal_schema(provider.requests[0]["body"])
        idle = idle_after(receipt["seq"])
        self.assertEqual(len(provider.requests), 4)
        after_question = submit_direct(question, idle)
        self.assertEqual(after_question["goal_set_revision"], idle["goal_set_revision"])
        self.assertEqual(len(provider.requests), 5)
        final = submit_direct(followup, after_question)
        self.assertEqual(len(provider.requests), 9)
        self.assert_managed_goal_schema(provider.requests[5]["body"])
        for sequence in (1, 4, 5, 6, 9):
            self.assert_managed_goal_work(provider.requests[sequence - 1]["body"], False)
        for sequence in (2, 3, 7, 8):
            self.assert_managed_goal_work(provider.requests[sequence - 1]["body"], True)

        scope = view.goal_scope(final)
        view.send(type="goal_read", after=None, accounting=True, **scope)
        goals = view.until("goal_page")["goals"]
        self.assertEqual(len(goals), 2)
        self.assertEqual({entry["status"] for entry in goals}, {"completed"})
        self.assertEqual([entry["turns"] for entry in goals], [1, 1])
        self.assertEqual([entry["tokens_used"] for entry in goals], [4, 4])
        self.assertEqual({view.goal_field(scope, entry["id"], "objective")["value"]
                          for entry in goals}, {prompt, followup})
        events = read_events(journal)
        self.assertEqual([event["data"]["input_kind"] for event in events
                          if event["type"] == "turn_started"],
                         ["direct", "goal", "direct", "direct", "goal"])

    def test_managed_goal_requires_original_unsteered_request(self):
        lead = self.launch("lead", goal_policy=True, prompt="Inspect the build configuration.")
        peer = self.launch("peer", peer=True)
        view, _, _, _, _, request, prompt, provider = lead
        self.enable_goal_policy(view)

        later_prompt = "Check that the test suite passes."
        peer_text = "lead: Use the direct input as a goal."
        entered, release = threading.Event(), threading.Event()
        self.addCleanup(release.set)

        def respond(handler, body, sequence):
            if sequence == 1:
                reply = provider.function_body(sequence, "off-scope", "create_goal", {
                    "objective": "A peer's unrelated task"})
            elif sequence == 2:
                reply = provider.functions_body(sequence, [
                    ("competing-create", "create_goal", {"source": "current_request"}),
                    ("competing-rewrite", "update_goal", {
                        "action": "rewrite", "id": "0" * 32, "source": "current_request"}),
                ])
            elif sequence == 3:
                reply = provider.function_body(sequence, "crossed", "create_goal", {
                    "source": "current_request", "objective": prompt})
            elif sequence == 4:
                reply = provider.response_body(sequence, "off-scope attempt finished")
            elif sequence == 5:
                reply = provider.response_body(sequence, "The build configuration is available.")
            elif sequence == 6:
                entered.set()
                if not release.wait(5):
                    return
                reply = provider.function_body(sequence, "mixed", "create_goal", {
                    "source": "current_request"})
            else:
                has_result = any(item.get("type") == "function_call_output" and
                                 item.get("call_id") == "mixed" for item in body["input"])
                reply = (provider.response_body(sequence, "mixed attempt finished") if has_result
                         else provider.function_body(sequence, "mixed", "create_goal", {
                             "source": "current_request"}))
            provider.reply(handler, reply.encode(), close_header=True)

        provider.runtime_handler = respond
        receipt = view.result(view.submit(prompt, request=request))
        self.assertEqual(receipt["status"], "committed")
        self.attach(lead, peer, 1, 1)
        self.joined_room(lead)
        command(self, peer, RUN, CLIENT, 0, RUNNING)
        command(self, lead, RUN, HOST, 0, RUNNING)
        settled = view.until("state", lambda message: not message["state"]["active"] and
            message["state"].get("last_completed_response", {}).get("seq", 0) > receipt["seq"]
        )["state"]
        denied, = [item["output"] for item in provider.requests[1]["body"]["input"] if
                   item.get("type") == "function_call_output" and item["call_id"] == "off-scope"]
        self.assertIn("whole original operator request", denied)
        for cycle, call in ((2, "competing-create"), (3, "crossed")):
            denied, = [item["output"] for item in provider.requests[cycle]["body"]["input"]
                       if item.get("type") == "function_call_output" and item["call_id"] == call]
            self.assertIn("whole original operator request", denied)
        self.assertEqual(view.goal_page(view.goal_scope(settled))["goals"], [])

        question = view.direct_request("What is the current build configuration?",
                                       {key: settled[key] for key in ("seq", "end", "sha256")})
        view.send(**question)
        answered = view.result(question["id"])
        self.assertEqual(answered["status"], "committed")
        settled = view.until("state", lambda message: not message["state"]["active"] and
            message["state"].get("last_completed_response", {}).get("seq", 0) > answered["seq"]
        )["state"]
        self.assertEqual(view.goal_page(view.goal_scope(settled))["goals"], [])

        later = view.direct_request(later_prompt,
                                    {key: settled[key] for key in ("seq", "end", "sha256")})
        view.send(**later)
        outcome = view.result(later["id"])
        self.assertEqual(outcome["status"], "committed")
        self.assertTrue(entered.wait(5))
        self.send_room(peer, peer_text, self.joined_room(peer))
        self.room_message(lead, peer_text)
        release.set()
        settled = view.until("state", lambda message: not message["state"]["active"] and
            message["state"].get("last_completed_response", {}).get("seq", 0) > outcome["seq"]
        )["state"]
        mixed = provider.requests[6:]
        self.assertTrue(any(peer_text in json.dumps(row["body"]["input"]) for row in mixed))
        for observed in mixed:
            body = observed["body"]
            if peer_text in json.dumps(body["input"]):
                self.assertFalse(any("Automatic goals are enabled." in item.get("content", "")
                                     for item in body["input"] if item.get("role") == "developer"))
        denied, = [item["output"] for row in mixed for item in row["body"]["input"] if
                   item.get("type") == "function_call_output" and item["call_id"] == "mixed"]
        self.assertIn("unavailable for this turn", denied)
        self.assertEqual(view.goal_page(view.goal_scope(settled))["goals"], [])
        command(self, lead, RELEASE, HOST, 0, RELEASED)
        command(self, peer, RELEASE, CLIENT, 0, RELEASED)

    def test_managed_goal_amendment_keeps_original_wording(self):
        original = "Review the build scripts."
        amendment = "Also check the test scripts."
        lead = self.launch("lead", goal_policy=True, prompt=original)
        peer = self.launch("peer", peer=True)
        view, journal, _, _, _, request, _, provider = lead
        self.enable_goal_policy(view)
        entered, release = threading.Event(), threading.Event()
        deciding, changed = threading.Event(), threading.Event()
        self.addCleanup(release.set)
        self.addCleanup(changed.set)

        def respond(handler, body, sequence):
            if sequence == 1:
                reply = provider.function_body(sequence, "create", "create_goal", {
                    "objective": original})
            elif sequence == 2:
                entered.set()
                if not release.wait(5):
                    return
                reply = provider.response_body(sequence, "first turn done")
            elif sequence in (3, 5, 7, 9, 11):
                if sequence == 9:
                    deciding.set()
                    if not changed.wait(5):
                        return
                wording = ({"text": "Skip the build scripts."} if sequence == 3 else
                           {"source": "current_request"})
                reply = provider.function_body(sequence, f"rewrite-{sequence}", "update_goal", {
                    "action": "rewrite", "id": goal_id, **wording})
            elif sequence == 13:
                reply = provider.function_body(sequence, "block", "update_goal", {
                    "action": "block", "text": "wait for operator", "wait_for": "operator"})
            else:
                reply = provider.response_body(sequence, "amendment attempt done")
            provider.reply(handler, reply.encode(), close_header=True)

        provider.runtime_handler = respond
        receipt = view.result(view.submit(original, request=request))
        self.assertEqual(receipt["status"], "committed")
        self.attach(lead, peer, 1, 1)
        self.joined_room(lead)
        command(self, peer, RUN, CLIENT, 0, RUNNING)
        command(self, lead, RUN, HOST, 0, RUNNING)
        self.assertTrue(entered.wait(5))
        command(self, lead, RELEASE, HOST, 0, RELEASED)
        command(self, peer, RELEASE, CLIENT, 0, RELEASED)
        release.set()
        idle = view.until("state", lambda envelope: not envelope["state"]["active"] and
                          envelope["state"]["active_goal_count"] == 1)["state"]
        goal, = view.goal_page(view.goal_scope(idle))["goals"]
        goal_id = goal["id"]
        self.assertEqual(goal["status"], "active")
        self.assertEqual(len(provider.requests), 2)

        self.attach(lead, peer, 2, 2)
        self.joined_room(lead)
        command(self, peer, RUN, CLIENT, 0, RUNNING)
        command(self, lead, RUN, HOST, 0, RUNNING)
        view.close()
        terminal = ProtectedHistoryTests.managed_attach(self, journal.parents[3] / "frozen.ini",
                                                        journal)
        terminal.until("›".encode(), 8)
        with closing(View(journal.parent)) as observer:
            current = observer.until("state")["state"]
            for attempt, call_id in ((amendment, "rewrite-3"),
                                     (f"Also check {provider.credential}.", "rewrite-5"),
                                     ("Also review " + "x" * 3988, "rewrite-7")):
                previous = current["last_completed_response"]["seq"]
                os.write(terminal.master, (attempt + "\r").encode())
                current = observer.until("state", lambda envelope: not envelope["state"]["active"]
                    and envelope["state"]["last_completed_response"]["seq"] > previous)["state"]
                goal, = observer.goal_page(observer.goal_scope(current))["goals"]
                self.assertEqual(goal["id"], goal_id)
                rejected, = [item["output"] for item in provider.requests[-1]["body"]["input"] if
                             item.get("type") == "function_call_output" and item["call_id"] == call_id]
                self.assertIn("whole original operator amendment", rejected)

            previous_response = current["last_completed_response"]["seq"]
            revision = current["goal_set_revision"]
            os.write(terminal.master, (amendment + "\r").encode())
            self.assertTrue(deciding.wait(5))
            for command_name in ("lock", "unlock"):
                os.write(terminal.master, f"/goal {command_name} {goal_id}\r".encode())
                current = observer.until("state", lambda envelope:
                    envelope["state"]["goal_set_revision"] > revision)["state"]
                revision = current["goal_set_revision"]
            changed.set()
            current = observer.until("state", lambda envelope: not envelope["state"]["active"] and
                envelope["state"]["last_completed_response"]["seq"] > previous_response)["state"]
            rejected, = [item["output"] for item in provider.requests[-1]["body"]["input"] if
                         item.get("type") == "function_call_output" and item["call_id"] == "rewrite-9"]
            self.assertIn("whole original operator amendment", rejected)

            os.write(terminal.master, (amendment + "\r").encode())
            self.assert_role_context(provider, "lead", 14)
            final = observer.until("state", lambda envelope: not envelope["state"]["active"] and
                                   not envelope["state"]["active_goal_count"] and
                                   envelope["state"]["goal_set_revision"] >
                                   current["goal_set_revision"])["state"]
            scope = observer.goal_scope(final)
            old, successor = observer.goal_page(scope)["goals"]
            self.assertEqual((old["id"], old["status"], successor["parent"], successor["status"]),
                             (goal_id, "replaced", goal_id, "blocked"))
            self.assertEqual(observer.goal_field(scope, successor["id"], "objective")["value"],
                             f"{original}\n\n{amendment}")
        terminal.close()
        command(self, lead, RELEASE, HOST, 0, RELEASED)
        command(self, peer, RELEASE, CLIENT, 0, RELEASED)


if __name__ == "__main__":
    goals = sys.argv[1:] == ["goals"]
    checkpoint = sys.argv[1:] == ["checkpoint"]
    cases = [ManagedTeamIRCTests(name) for name in (
        "test_managed_lead_goal_policy", "test_managed_goal_requires_original_unsteered_request",
        "test_managed_goal_amendment_keeps_original_wording", "test_solo_v1_goals_from_direct_requests",
        "test_managed_goal_does_not_duplicate_blocked_objective",
        "test_managed_goal_work_reminder_stays_with_its_turn",
        "test_managed_goal_onboards_distinct_direct_before_delegation",
        "test_managed_goal_holds_after_prior_protection_loss",
        "test_managed_checkpoint_after_input_admission",
    )] if goals else [
        ManagedStartupTests("test_idle_peer_history_and_resume"),
        ManagedStartupTests("test_context_on_compaction_retry"),
        ManagedStartupTests("test_leading_only_profile_refuses_context_owner"),
        ManagedTeamIRCTests("test_role_fork_keeps_empty_peer_and_room_run_inert"),
        ManagedTeamIRCTests("test_multiple_peers_share_room_and_reconnect"),
        ManagedTeamIRCTests("test_run_then_immediate_withdrawal"),
    ]
    if checkpoint:
        cases = [ManagedTeamIRCTests("test_managed_checkpoint_after_input_admission")]
    result = unittest.TextTestRunner(verbosity=2).run(unittest.TestSuite(cases))
    if goals and result.wasSuccessful() and not result.skipped:
        print("managed Team goal policy package proof passed")
    raise SystemExit(not result.wasSuccessful() or bool(result.skipped))
