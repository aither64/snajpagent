# SPDX-License-Identifier: GPL-2.0-only
"""Hosted room selectors use the same commands and exact routes as clients."""

import json
import os
import re
import subprocess
import tempfile
import unittest
from pathlib import Path

from irc_client import IRCClient
from store_history import journal_paths
from test_irc_queries import QueryFixture
from test_remote_terminal import RemoteProcess
from test_vm_frontend import BINARY
from tmux_terminal import FakeResponses, free_loopback_port, read_events, write_irc_config


class LaunchTopicTests(unittest.TestCase):
    def test_resume_from_long_working_directory(self):
        provider = FakeResponses()
        self.addCleanup(provider.close)

        def respond(handler, request, sequence):
            provider.reply(handler, provider.response_body(sequence, 'fixture answer').encode(),
                           close_header=True)
            handler.close_connection = True

        provider.runtime_handler = respond
        with tempfile.TemporaryDirectory(prefix='snag-topic-') as name:
            root = Path(name).resolve()
            config, state = root / 'config.ini', root / 'state'
            write_irc_config(config, provider.port, 'host-model')
            env = {'SNAJPAGENT_IRC_UI_KEY': 'irc-ui-secret', 'PAGER': '',
                   'NO_PROXY': '127.0.0.1', 'no_proxy': '127.0.0.1'}
            parent = root / ('d' * 180)
            # Start a three-byte character at byte 276 so the 277-byte prefix
            # budget would split it if the topic were cut by bytes alone.
            stem = parent / ('x' * (276 - len(os.fsencode(parent)) - 1))
            cwd = Path(str(stem) + '界' * 12)
            cwd.mkdir(parents=True)
            prefix = [str(BINARY), '--dotdir', str(state), '--config', str(config)]
            seed = subprocess.run([*prefix, '-e', '--', 'ping'], cwd=cwd,
                env={**os.environ, **env, 'HOME': str(cwd)}, capture_output=True, timeout=15)
            self.assertEqual(seed.returncode, 0, seed.stderr)
            journal, = journal_paths(state)
            for hosted in (False, True):
                with self.subTest(hosted=hosted):
                    port = free_loopback_port()
                    network = ['-s', f'127.0.0.1:{port}', '-r', 'lab'] if hosted else ['--no-listen']
                    term = RemoteProcess(root, [*prefix, '--resume', journal.parent.name,
                        '--view', 'rollout', *network], wrapped=None, extra_env=env)
                    try:
                        term.until('›'.encode(), 8)
                        if hosted:
                            peer = IRCClient(port, 'topic-reader')
                            try:
                                topic = os.fsencode(stem) + b'...'
                                peer.wait(b' 332 topic-reader #lab :' + topic + b'\r\n')
                            finally:
                                peer.close()
                        os.write(term.master, b'/exit\r')
                        term.wait(0)
                    finally:
                        term.close()


class HostedChannelTests(QueryFixture):
    def test_large_room_nickname_completion(self):
        # Long names exceed the legacy 4096-byte completion snapshot without
        # turning this terminal test into the separate 1024-socket stress test.
        for index in range(160):
            peer = self.connect('capacity-member-%04d-full-name' % index)
            while self.term.read(0):
                pass
        self.term.write(b'/chat 1/#lab\r')
        self.term.until(f'chat 127.0.0.1:{self.port} #lab'.encode())
        self.term.output.clear()
        self.term.write(b'@capacity-member-0159-f\t')
        self.term.until(b'@capacity-member-0159-full-name ')
        self.term.write(b'\x15/exit\r')
        self.term.wait_exit()
        self.assertEqual(self.term.process.returncode, 0)

    def test_resume_chat_history_is_on_demand(self):
        with self.config.open('a') as out:
            out.write('resume_history_turns = 0\n')
        self.command('/chat 1/#lab', f'chat 127.0.0.1:{self.port} #lab')
        self.command('saved-room-history-marker')
        self.wire('PRIVMSG #lab :saved-room-history-marker')
        sid = read_events(self.root / 'state')[0].parent.name
        self.command('/exit')
        self.term.wait_exit()
        self.assertEqual(self.term.process.returncode, 0)
        self.peer.close()
        self.observer.close()
        self.term = self.start('--resume', sid)
        self.wait_idle()
        self.term.write(b'/session\r')
        self.term.until(b'current session:')
        self.assertNotIn(b'saved-room-history-marker', self.term.output)
        self.assertNotIn(b'history replayed', self.term.output)
        self.command('/history', 'IRC history:')
        self.assertIn(b'saved-room-history-marker', self.term.output)
        self.peer = self.connect('query-peer')
        self.peer.wait(b'PRIVMSG #lab :saved-room-history-marker', timeout=5)
        self.command('live-after-resume-marker')
        self.wire('PRIVMSG #lab :live-after-resume-marker')
        self.assertIn(b'live-after-resume-marker', self.term.output)

    def test_chat_history_preserves_private_scope_and_records_legacy(self):
        self.test_chat_history_preserves_private_scope_and_records()

    def test_chat_history_preserves_private_scope_and_records(self):
        self.direct('queryop', 'operator-history-secret')
        self.command('/chat 1/#lab', f'chat 127.0.0.1:{self.port} #lab')
        self.command('public-history-marker')
        self.wire('PRIVMSG #lab :public-history-marker')
        before = [e for e in self.events() if e['type'] in ('irc_event', 'irc_event_v2')]
        self.command('/history 100', 'IRC history:')
        self.assertIn(b'public-history-marker', self.term.output)
        self.assertNotIn(b'operator-history-secret', self.term.output)
        self.command('/query 1/query-peer', '[query-peer]')
        self.command('/history 100', 'IRC history:')
        self.assertIn(b'operator-history-secret', self.term.output)
        self.assertNotIn(b'public-history-marker', self.term.output)
        self.command('/history 0', 'IRC history:')
        self.assertNotIn(b'operator-history-secret', self.term.output)
        self.command('/history invalid', 'usage: /history [N]')
        after = [e for e in self.events() if e['type'] in ('irc_event', 'irc_event_v2')]
        self.assertEqual(before, after)

    def audit_send(self, text='sent-corpus-audit-marker'):
        channel = self.channels()['agent']['routing']['conversation_id']
        issued = False
        compacted = []

        def respond(handler, request, sequence):
            nonlocal issued
            self.seen.append(request)
            if not request.get('tools'):
                compacted.append(request)
                wire = self.provider.response_body(sequence, 'conversation summarized')
            elif not issued:
                issued = True
                wire = self.provider.function_body(sequence, 'send-audit', 'irc_send',
                    dict(destination='channel:' + channel, text=text,
                         notice=False))
            else:
                wire = self.provider.response_body(sequence, 'send audit done')
            self.provider.reply(handler, wire.encode(), close_header=True)
            handler.close_connection = True

        self.provider.runtime_handler = respond
        def native_compact(handler, request):
            self.provider.reply(handler, b'{"error":{"message":"native unavailable"}}',
                'application/json', status=404, close_header=True)
        self.provider.runtime_compact_handler = native_compact
        self.submit('audit-one-send')
        for line in text.splitlines():
            self.wire('PRIVMSG #lab :' + line, 'querybot')
        after_send = self.seen[-1]
        results = [item['output'] for item in after_send['input']
                   if item.get('type') == 'function_call_output']
        return after_send, results, compacted

    def test_send_receipts_settle_in_one_result_without_context_replay(self):
        after_send, results, _ = self.audit_send()
        self.assertIn('acknowledged', json.dumps(results))
        self.assertEqual(json.dumps(after_send['input']).count('sent-corpus-audit-marker'), 1)

    def test_compaction_does_not_reinsert_send_receipts(self):
        _, _, compacted = self.audit_send()
        self.command('/compact', 'Compacted')
        self.wait(lambda: bool(compacted))
        self.assertEqual(json.dumps(compacted[-1]['input']).count('sent-corpus-audit-marker'), 1)
        self.assertNotIn('delivery=pending', json.dumps(compacted[-1]['input']))
        self.assertNotIn('delivery=written', json.dumps(compacted[-1]['input']))
        self.submit('after-compaction-audit')
        self.assertNotIn('sent-corpus-audit-marker', json.dumps(self.seen[-1]['input']))

    def test_send_chunks_share_one_aggregate_result(self):
        request, results, _ = self.audit_send('batch-first-corpus\nbatch-second-corpus')
        self.assertEqual(len(results), 1)
        self.assertIn('2 acknowledged by server', results[0])
        for text in ('batch-first-corpus', 'batch-second-corpus'):
            self.assertEqual(json.dumps(request['input']).count(text), 1)

    def test_native_channel_batch_keeps_each_message_once(self):
        self.peer.sock.sendall(b'PRIVMSG #lab :same-audit-corpus\r\n' * 2)
        self.wait(lambda: sum(e['data'].get('text') == 'same-audit-corpus' and
            e['data'].get('input', False) for e in self.events()) == 2)
        sources = {e['seq'] for e in self.events() if e['data'].get('text') == 'same-audit-corpus'
                   and e['data'].get('input', False)}
        self.wait(lambda: sources.issubset({seq for e in self.events()
            if e['type'] == 'irc_admitted' for seq in e['data']['sequences']}))
        self.wait_idle()
        self.submit('inspect-two-messages')
        input_text = json.dumps(self.seen[-1]['input'])
        self.assertEqual(input_text.count('same-audit-corpus'), 2)
        self.assertEqual(input_text.count('event=message sender=query-peer'), 2)

    def channels(self):
        result = {}
        for event in self.events():
            route = event['data'].get('routing', {})
            if route.get('conversation_kind') == 'channel':
                result[route['identity']] = event['data']
        return result

    def command(self, text, expected=None):
        self.term.output.clear()
        self.term.write(b'\x15' + text.encode() + b'\r')
        if expected:
            self.term.until(expected.encode())

    def wire(self, text, nick='queryop'):
        self.wait_wire(self.peer, text.encode())
        self.peer.drain(.05)
        rows = [line for line in self.peer.buf.split(b'\r\n') if text.encode() in line]
        self.assertEqual(len(rows), 1, rows)
        self.assertIn(b':' + nick.encode() + b'!', rows[0])
        self.wait_idle()

    def test_channel_commands_and_private_isolation(self):
        self.command('/chat 1/#LAB', f'chat 127.0.0.1:{self.port} #lab')
        self.command('hosted-plain')
        self.wire('PRIVMSG #lab :hosted-plain')
        copies = [e['data'] for e in self.events() if e['data'].get('text') == 'hosted-plain']
        self.assertEqual(sum(e.get('input', False) for e in copies), 1)
        self.command('/notice 1/#lab hosted-notice')
        self.wire('NOTICE #lab :hosted-notice')
        self.command('/me hosted-action')
        self.wire('PRIVMSG #lab :\x01ACTION hosted-action\x01')
        self.command('/names', 'observer')
        self.command('/topic hosted-topic')
        self.wire('TOPIC #lab :hosted-topic')
        self.command('/topic', 'hosted-topic')
        self.command('/join 1/#other', 'only hosts #lab')
        self.command('/query 1/query-peer', '[query-peer]')
        self.command('hosted-private')
        self.wire('PRIVMSG query-peer :hosted-private')
        self.observer.drain(.1)
        self.assertNotIn(b'hosted-private', self.observer.buf)

    def test_local_channel_echo_is_rendered_once(self):
        self.command('/chat 1/#lab', f'chat 127.0.0.1:{self.port} #lab')
        for command, body, frame in (
                ('same-message', 'same-message', 'PRIVMSG #lab :same-message'),
                ('same-message', 'same-message', 'PRIVMSG #lab :same-message'),
                ('/notice 1/#lab notice-body', 'notice-body', 'NOTICE #lab :notice-body'),
                ('/me action-body', 'action-body', 'PRIVMSG #lab :\x01ACTION action-body\x01')):
            self.peer.buf.clear()
            self.command(command)
            self.wire(frame)
            self.term.write(b'/session\r')
            self.term.until(b'session:')
            text = re.sub(rb'\x1b\[[0-?]*[ -/]*[@-~]', b'', bytes(self.term.output))
            rows = [line for line in text.splitlines() if re.match(rb'^\d{2}:\d{2}:\d{2} ', line)
                    and b'queryop ' in line and body.encode() in line]
            self.assertEqual(len(rows), 1, (command, text))
        copies = [e['data'] for e in self.events() if e['data'].get('text') == 'same-message']
        self.assertEqual(sum(e.get('input', False) for e in copies), 2)

    def test_part_rejoin_rotates_membership_and_keeps_agent(self):
        self.command('/chat 1/#lab', f'chat 127.0.0.1:{self.port} #lab')
        before = self.channels()['operator']['routing']
        self.command('/part', 'part')
        self.wait(lambda: not self.channels()['operator']['routing']['joined'])
        self.assertTrue(self.channels()['agent']['routing']['joined'])
        self.command('parted-forbidden', 'membership changed')
        self.command('/join 1/#lab')
        self.wait(lambda: self.channels()['operator']['routing']['joined'])
        after = self.channels()['operator']['routing']
        self.assertEqual(before['conversation_id'], after['conversation_id'])
        self.assertNotEqual(before['membership'], after['membership'])
        self.command('rejoined-public')
        self.wire('PRIVMSG #lab :rejoined-public')
        self.peer.drain(.1)
        self.assertNotIn(b'parted-forbidden', self.peer.buf)

    def test_tab_preserves_channel_query_and_rollout_drafts(self):
        self.command('/chat 1/#lab', f'chat 127.0.0.1:{self.port} #lab')
        self.command('/query 1/query-peer', '[query-peer]')
        self.term.write(b'query-draft\t')
        self.term.repaint_until(b'host-model/medium')
        self.term.write(b'rollout-draft\x1b[Z')
        self.term.repaint_until(b'query-draft')
        self.term.write(b'\x1b[Z')
        self.term.repaint_until(b'[#lab]')
        self.term.write(b'channel-draft\t')
        self.term.repaint_until(b'query-draft')
        self.term.write(b'\r')
        self.wire('PRIVMSG query-peer :query-draft')
        self.term.write(b'\x1b[Z\r')
        self.wire('PRIVMSG #lab :channel-draft')
        self.assertNotIn(b'rollout-draft', self.peer.buf)

    def test_model_exact_channel_send(self):
        self.wait(lambda: len(self.channels()) == 2)
        channel = self.channels()['agent']['routing']['conversation_id']
        issued = []

        def respond(handler, request, sequence):
            self.seen.append(request)
            if not issued:
                issued.append(True)
                self.reply_call(handler, sequence, 'hosted', 'channel:' + channel,
                                'hosted-model-action', action=True)
            else:
                wire = self.provider.response_body(sequence, 'hosted fixture done')
                self.provider.reply(handler, wire.encode(), close_header=True)
            handler.close_connection = True

        self.provider.runtime_handler = respond
        self.submit('send-hosted')
        self.wire('PRIVMSG #lab :\x01ACTION hosted-model-action\x01', 'querybot')
        self.assertNotIn('tool_error', json.dumps(self.seen))

    def test_resume_keeps_room_history_and_part_intent(self):
        self.command('/chat 1/#lab', f'chat 127.0.0.1:{self.port} #lab')
        self.command('/me retained-hosted-action')
        self.wire('PRIVMSG #lab :\x01ACTION retained-hosted-action\x01')
        self.command('/part', 'part')
        self.wait(lambda: not self.channels()['operator']['routing']['joined'])
        before = self.channels()['operator']['routing']
        sid = read_events(self.root / 'state')[0].parent.name
        self.command('/exit')
        self.term.wait_exit()
        self.assertEqual(self.term.process.returncode, 0)
        self.peer.close()
        self.observer.close()
        self.term = self.start('--resume', sid)
        self.wait(lambda: self.channels()['operator']['routing']['generation'] >
                  before['generation'])
        after = self.channels()['operator']['routing']
        self.assertFalse(after['joined'])
        self.assertEqual(before['conversation_id'], after['conversation_id'])
        self.assertNotEqual(before['membership'], after['membership'])
        self.peer = self.connect('query-peer')
        self.peer.wait(b'PRIVMSG #lab :\x01ACTION retained-hosted-action\x01', timeout=5)
        self.peer.wait(b' BATCH -', timeout=5)
        self.peer.drain(.1)
        self.assertEqual(self.peer.buf.count(b'retained-hosted-action'), 1)
        self.command('/join 1/#lab')
        self.wait(lambda: self.channels()['operator']['routing']['joined'])
        self.command('after-hosted-resume')
        self.wire('PRIVMSG #lab :after-hosted-resume')


if __name__ == '__main__':
    unittest.main()
