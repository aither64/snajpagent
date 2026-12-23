#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Exercise the application hold independently of supervisor recovery policy."""
import array
import json
import os
import queue
import re
import socket
import threading
import time
import unittest

import test_managed_team_fallback as full
import test_managed_team_irc as room


class ManagedRoomHoldTests(full.ManagedTeamFallback):
    def epoch_command(self, owner, side, epoch, operation, reply, latch, offer=False):
        _, _, control, credentials, ids, *_ = owner
        info = os.fstat(latch.fileno())
        record = (2, operation, side, *ids, epoch, room.ENDPOINT, info.st_dev, info.st_ino, 0, 0)
        rights = [(socket.SOL_SOCKET, socket.SCM_RIGHTS,
                   array.array("i", [latch.fileno()]))] if offer else []
        self.assertEqual(control.sendmsg([room.RECORD.pack(*record)], rights), room.RECORD.size)
        if reply is None:
            unexpected = control.recv(room.RECORD.size)
            self.assertEqual(len(unexpected), 0,
                             f"FD5 sent opcode {unexpected[1:2].hex()} before EOF")
        else:
            self.assertEqual(self.reply(control, credentials), (2, reply, *record[2:]))

    def test_whole_cut_holds_input_without_replaying_initial_or_moving_draft(self):
        self.server.fixed_primary = True
        due = queue.Queue()
        finish_seed = threading.Event()
        self.addCleanup(finish_seed.set)
        timer_text = "fixture timer released once"

        def reply(handler, packet, count):
            if count == 1:
                return handler.reply(full.tool_response(count, name="timer", arguments={
                    "delay_ms": 1500, "text": timer_text}))
            if count == 2:
                proof = re.search(r"timer [0-9a-f]{32} scheduled for ([0-9]+)", json.dumps(packet))
                due.put(int(proof[1]) if proof else 0)
                if not finish_seed.wait(8):
                    return handler.send_error(500)
            return handler.reply(full.response(text="synthetic completion"))

        self.server.gateway_handler = reply
        lead = self.owner("lead", fixed_primary=True)
        peer = self.owner("first", peer=True)
        view = lead[0]

        def model_calls():
            return [body for _, body in self.server.calls if body is not None]

        def completed(after):
            return view.until("state", lambda envelope:
                              not envelope["state"]["active"] and
                              envelope["state"].get("last_completed_response", {}).get("seq", 0) >
                              after)["state"]

        def refused(text, **options):
            result = view.result(view.submit(text, **options))
            self.assertEqual((result["status"], result["event"], result["seq"]),
                             ("rejected", "room is held", 0))

        for owner in (lead, peer):
            self.assertIn("irc_room_reconnect_v1", owner[0].capabilities["features"])
        seed = view.result(view.submit(lead[6], request=lead[5]))
        self.assertEqual((seed["status"], seed["event"]), ("committed", "input_received"))
        owners = ((lead, room.HOST), (peer, room.CLIENT))
        draft = "local text kept in its original editor"

        def prepare(epoch):
            controller, latch = self.pair(socket.SOCK_SEQPACKET)
            latch.setblocking(False)
            for owner, side in owners:
                self.epoch_command(owner, side, epoch, 19, 20, latch, offer=True)
            self.attach(lead, peer, epoch, epoch)
            route = self.joined_room(lead)
            for owner, side in reversed(owners):
                self.epoch_command(owner, side, epoch, 21, 22, latch)
            return controller, latch, route

        def retire(epoch, latch):
            for owner, side in owners:
                self.epoch_command(owner, side, epoch, 25, 26, latch)
            for owner, side in reversed(owners):
                self.epoch_command(owner, side, epoch, 23, 24, latch)

        controller, latch, _ = prepare(1)
        refused("before latch")
        self.assertEqual(model_calls(), [])
        controller.shutdown(socket.SHUT_RDWR)
        retire(1, latch)

        controller, latch, route = prepare(2)
        edited = view.replace_draft(view.draft()["revision"], draft)
        self.assertEqual(edited["status"], "accepted")
        self.assertEqual(model_calls(), [])
        self.assertEqual(controller.send(b"\x01"), 1)
        due_ms = due.get(timeout=8)
        self.assertGreater(due_ms, 0)
        controller.shutdown(socket.SHUT_RDWR)
        # Native refusal comes before HOLD, with the old transport still attached.
        refused("after cut")
        refused("held room send", route=route)
        self.assertEqual(view.draft()["text"], draft)
        finish_seed.set()
        idle = completed(seed["seq"])
        # Wait for the real durable timer to become due under native hold.
        while (remaining := due_ms - time.time_ns() // 1_000_000) > 0:
            time.sleep(remaining / 1000)
        self.assertEqual(len(model_calls()), 2)
        retire(2, latch)

        controller, latch, _ = prepare(3)
        refused("while joining")
        self.assertEqual(view.draft()["text"], draft)
        self.assertEqual(len(model_calls()), 2)
        self.assertEqual(controller.send(b"\x01"), 1)
        completed(idle["seq"])
        self.assertEqual(len(model_calls()), 3)
        self.assertIn(timer_text, json.dumps(model_calls()[-1]["input"]))
        fresh = view.result(view.submit("one fresh turn"))
        self.assertEqual((fresh["status"], fresh["event"]), ("committed", "input_received"))
        completed(fresh["seq"])
        calls = model_calls()
        self.assertEqual(len(calls), 4)
        for call in calls:
            self.assertEqual(sum(row.get("role") == "developer" and
                                 row.get("content") == "Scope for fixture role lead."
                                 for row in call["input"]), 1)
        self.assertEqual(view.draft()["text"], draft)


def load_tests(loader, tests, pattern):
    return unittest.TestSuite([ManagedRoomHoldTests(
        "test_whole_cut_holds_input_without_replaying_initial_or_moving_draft")])


if __name__ == "__main__":
    unittest.main()
