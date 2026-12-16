#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Exercise two managed IRC rooms joined by an independent native contact."""

import array
import os
import socket
import time
import unittest

from store_history import read_events
from test_managed_irc import RECORD
from test_managed_team_irc import CLIENT, HOST, RUN, RUNNING, ManagedTeamIRCTests, command


def label_endpoint(host, client, key):
    return f"contact.2026-12-16-{host}.2026-12-16-{client}/{key * 32}".encode().ljust(256, b"\0")


CONTACT = label_endpoint("one", "two", "1")
SECOND = label_endpoint("one", "three", "2")
FRESH = label_endpoint("one", "two", "3")
OTHER = label_endpoint("two", "one", "3")
LEGACY = b"contact/0123456789abcdef0123456789abcdef".ljust(256, b"\0")
OFFER, ACCEPTED, ACTIVATE, ACTIVATED, RELEASE, RELEASED, PROBE, READY, PENDING = range(10, 19)


class ManagedContactIRCTests(ManagedTeamIRCTests):
    def contact(self, owner, op, side, transfer, sockets=(), endpoint=CONTACT):
        _, _, control, credentials, ids, *_ = owner
        record = (2, op, side, *ids, transfer, endpoint, 0, 0, 0, 0)
        rights = [(socket.SOL_SOCKET, socket.SCM_RIGHTS,
                   array.array("i", [item.fileno() for item in sockets]))] if sockets else []
        self.assertEqual(control.sendmsg([RECORD.pack(*record)], rights), RECORD.size)
        reply = self.reply(control, credentials)
        self.assertEqual((reply[0], *reply[2:7]), (2, *record[2:7]))
        if reply[1] == ACCEPTED:
            expected = []
            for stream in sockets:
                info = os.fstat(stream.fileno())
                expected.extend((info.st_dev, info.st_ino))
            self.assertEqual(reply[7:], tuple(expected))
        else:
            self.assertEqual(reply[7:], (0, 0, 0, 0))
        return reply[1]

    def ready(self, owner, side, transfer, endpoint=CONTACT):
        deadline = time.monotonic() + 8
        while time.monotonic() < deadline:
            reply = self.contact(owner, PROBE, side, transfer, endpoint=endpoint)
            if reply == READY:
                return
            self.assertEqual(reply, PENDING)
            time.sleep(.02)
        self.fail("contact did not join")

    def launch_team(self, name):
        lead = self.launch(name)
        member = self.launch(name + "_peer", peer=True)
        proof = lead[0].result(lead[0].submit(lead[6], request=lead[5]))
        self.assertEqual(proof["status"], "committed")
        self.attach(lead, member, 1, 1)
        route = self.joined_room(lead)
        command(self, member, RUN, CLIENT, 0, RUNNING)
        command(self, lead, RUN, HOST, 0, RUNNING)
        self.completed(lead[0], proof["seq"])
        self.assertIn("irc_contact_v1", lead[0].capabilities["features"])
        return lead, member, route

    def link(self, host, client, transfer, *, crossed=False, host_endpoint=CONTACT,
             client_endpoint=CONTACT):
        agent, operator = self.pair(), self.pair()
        for owner, side, sockets in (
                (host, HOST, (agent[0], operator[0])),
                (client, CLIENT, (operator[1], agent[1]) if crossed else
                                 (agent[1], operator[1]))):
            endpoint = host_endpoint if side == HOST else client_endpoint
            self.assertEqual(self.contact(owner, OFFER, side, transfer, sockets, endpoint),
                             ACCEPTED)
        self.assertEqual(self.contact(host, ACTIVATE, HOST, transfer, endpoint=host_endpoint),
                         ACTIVATED)
        self.assertEqual(self.contact(client, ACTIVATE, CLIENT, transfer, endpoint=client_endpoint),
                         ACTIVATED)
        return agent, operator

    def trigger(self, lead, route, prompt, send, tool="irc_send"):
        provider = lead[-1]
        previous = len(provider.requests)

        def reply(handler, wire, sequence):
            repeated = any(item.get("call_id") in send and item["type"] == "function_call_output"
                           for item in wire.get("input", []))
            if not repeated and prompt in provider.latest_user(wire):
                result = provider.functions_body(sequence, [
                    (key, tool, args) for key, args in send.items()])
            else:
                result = provider.response_body(sequence, "done")
            provider.reply(handler, result.encode(), close_header=True)

        provider.runtime_handler = reply
        self.send_room(lead, prompt, route)
        deadline = time.monotonic() + 8
        while time.monotonic() < deadline:
            outputs = [item for request in provider.requests[previous:]
                       for item in request["body"].get("input", [])
                       if item.get("call_id") in send and item["type"] == "function_call_output"]
            if len(outputs) == len(send):
                return {item["call_id"]: item["output"] for item in outputs}
            time.sleep(.02)
        self.fail(f"missing IRC tool output for {prompt!r}")

    def contact_selectors(self, owner, route, name):
        prompt = f"{name}: find the named contact channels"
        result = self.trigger(owner, route, prompt, {"state": {}}, tool="irc_state")["state"]
        if isinstance(result, list):
            result = "\n".join(item["text"] for item in result if "text" in item)
        contacts = {}
        for line in result.splitlines():
            if line.startswith("channel:") and " joined=true peer_session=" in line:
                selector, _, peer = line.partition(" peer_session=")
                contacts[peer.split()[0]] = selector.split()[0]
        self.assertTrue(contacts, result)
        return contacts

    def journal_chat(self, owner, text):
        return [row["data"] for row in read_events(owner[1])
                if row["type"] == "irc_event_v2" and row["data"]["text"] == text]

    def received(self, owner, text, nick, endpoint=CONTACT):
        deadline = time.monotonic() + 8
        while time.monotonic() < deadline:
            rows = self.journal_chat(owner, text)
            if rows:
                self.assertEqual(len(rows), 1)
                row, = rows
                self.assertEqual((row["nick"], row["endpoint"], row["input"]),
                                 (nick, endpoint.rstrip(b"\0").decode(), True))
                self.assertGreater(row["sequence"], 0)
                return row
            time.sleep(.02)
        self.fail(f"missing contact message {text!r}")

    def test_isolated_native_contact_and_release(self):
        host, host_peer, host_team = self.launch_team("one")
        client, client_peer, client_team = self.launch_team("two")
        self.assertEqual(self.contact(host, PROBE, HOST, 1), PENDING)
        agent, _ = self.link(host, client, 2)
        self.ready(host, HOST, 2)
        self.ready(client, CLIENT, 2)
        self.assertEqual(self.contact(host, PROBE, CLIENT, 2), PENDING)
        self.assertEqual(self.contact(host, PROBE, HOST, 2, endpoint=OTHER), PENDING)
        self.assertEqual(self.contact(host, RELEASE, HOST, 1), PENDING)
        other, _, other_team = self.launch_team("three")
        self.link(host, other, 3, host_endpoint=SECOND, client_endpoint=SECOND)
        self.ready(host, HOST, 3, SECOND)
        self.ready(other, CLIENT, 3, SECOND)
        from_host = self.contact_selectors(host, host_team, "one")
        from_client = self.contact_selectors(client, client_team, "two")
        from_other = self.contact_selectors(other, other_team, "three")
        self.assertEqual(set(from_host), {"2026-12-16-two", "2026-12-16-three"})
        self.assertEqual(set(from_client), {"2026-12-16-one"})
        self.assertEqual(set(from_other), {"2026-12-16-one"})
        host_channel = from_host["2026-12-16-two"]
        other_channel = from_host["2026-12-16-three"]
        self.assertEqual(len({host_channel, other_channel, *from_client.values(),
                              *from_other.values()}), 4)
        self.assertNotIn("irc_contact_v1", host_peer[0].capabilities["features"])

        first = "client: private contact synthetic task"
        broadcast = "synthetic Team broadcast only"
        implicit = "synthetic default Team only"
        passive = "synthetic passive contact text"
        second_task = "client: private contact task for three only"
        self.trigger(host, host_team, "one: fixture call contact send", {
            "contact-out": {"destination": host_channel, "text": first},
            "other-out": {"destination": other_channel, "text": second_task},
            "team-out": {"destination": "all", "text": broadcast},
            "default-out": {"text": implicit},
            "passive-contact": {"destination": host_channel, "text": passive},
        })
        forward = self.received(client, first, "host")
        self.received(other, second_task, "host", SECOND)
        self.assertFalse(self.journal_chat(other, first))
        self.assertFalse(self.journal_chat(client, second_task))
        passive_event, = self.journal_chat(client, passive)
        self.assertFalse(passive_event["input"])
        self.room_message(host_peer, broadcast)
        self.room_message(host_peer, implicit)

        response = "host: private contact synthetic response"
        endpoint = CONTACT.rstrip(b"\0").decode()
        explicit = endpoint.replace("/", "%2F") + "/#contact-" + endpoint.split("/")[1]
        self.trigger(client, client_team, "two: fixture call contact reply", {
            "contact-return": {"destination": explicit, "text": response},
        })
        reply_from_three = "host: private contact response from three"
        self.trigger(other, other_team, "three: fixture call contact reply", {
            "other-return": {"destination": from_other["2026-12-16-one"],
                             "text": reply_from_three},
        })
        reverse = self.received(host, response, "client")
        other_reverse = self.received(host, reply_from_three, "client", SECOND)
        self.assertNotEqual(other_reverse["stream"], reverse["stream"])
        self.assertEqual(reverse["stream"], forward["stream"])
        self.assertGreater(reverse["sequence"], forward["sequence"])
        self.assertFalse(any(self.journal_chat(peer, text)
                             for peer in (host_peer, client_peer) for text in (first, response)))
        self.assertFalse(any(self.journal_chat(client, text) for text in (broadcast, implicit)))

        agent[1].shutdown(socket.SHUT_RDWR)
        self.assertEqual(self.contact(host, RELEASE, HOST, 2), RELEASED)
        self.assertEqual(self.contact(host, RELEASE, HOST, 2), RELEASED)
        self.assertEqual(self.contact(client, RELEASE, CLIENT, 2), RELEASED)
        self.assertEqual(self.contact(host, PROBE, HOST, 2), PENDING)
        after = "client: withheld after withdrawal"
        self.trigger(host, host_team, "one: try stale contact target", {
            "stale-contact": {"destination": host_channel, "text": after},
        })
        self.assertFalse(self.journal_chat(client, after))
        self.assertFalse(self.journal_chat(other, after))
        self.assertEqual(self.contact(host, PROBE, HOST, 3, endpoint=SECOND), READY)
        self.assertEqual(self.contact(other, RELEASE, CLIENT, 3, endpoint=SECOND), RELEASED)
        self.assertEqual(self.contact(host, RELEASE, HOST, 3, endpoint=SECOND), RELEASED)
        self.send_room(host, "Team after withdrawal", host_team)
        self.room_message(host_peer, "Team after withdrawal")

    def test_crossed_stream_roles_never_join(self):
        host, host_peer, host_team = self.launch_team("one")
        client, _, _ = self.launch_team("two")
        legacy_agent, legacy_operator = self.pair(), self.pair()
        self.assertEqual(self.contact(host, OFFER, HOST, 1,
                                     (legacy_agent[0], legacy_operator[0]), LEGACY), PENDING)
        for transfer, crossed, host_endpoint, client_endpoint in (
                (1, True, CONTACT, CONTACT), (2, False, FRESH, OTHER)):
            agent, operator = self.link(host, client, transfer, crossed=crossed,
                                        host_endpoint=host_endpoint,
                                        client_endpoint=client_endpoint)
            for stream in (agent[0], operator[0]):
                while stream.recv(4096):
                    pass
            for owner, side, endpoint in (
                    (host, HOST, host_endpoint), (client, CLIENT, client_endpoint)):
                self.assertEqual(self.contact(owner, PROBE, side, transfer, endpoint=endpoint),
                                 PENDING)
                self.assertEqual(self.contact(owner, RELEASE, side, transfer, endpoint=endpoint),
                                 RELEASED)
        self.send_room(host, "Team after crossed contact", host_team)
        self.room_message(host_peer, "Team after crossed contact")


if __name__ == "__main__":
    suite = unittest.TestSuite(ManagedContactIRCTests(name) for name in (
        "test_isolated_native_contact_and_release", "test_crossed_stream_roles_never_join",
    ))
    raise SystemExit(not unittest.TextTestRunner(verbosity=2).run(suite).wasSuccessful())
