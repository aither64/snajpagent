# SPDX-License-Identifier: GPL-2.0-only
"""Channel panes share an owner while retaining their exact send destinations."""

import json
import unittest

from test_irc_channels import ChannelFixture
from test_irc_queries import QueryFixture
import test_vm_queries as queries
from tmux_terminal import read_events


class ChannelWorkspaceTests(ChannelFixture):
    snapshots = queries.QueryWorkspaceTests.snapshots
    wait_snapshot = queries.QueryWorkspaceTests.wait_snapshot
    workspace_start = queries.QueryWorkspaceTests.workspace_start
    state = queries.QueryWorkspaceTests.state
    normal = queries.QueryWorkspaceTests.normal

    def setUp(self):
        super().setUp()
        # Inherited channel tests exercise the native terminal, not workspace routing.
        if self._testMethodName in ChannelFixture.__dict__:
            return
        self.path, _ = read_events(self.root / 'state')
        self.sid = self.path.parent.name
        self.term.write(b'/s d\r')
        self.term.wait_exit()
        self.child = self.workspace_start('-N', 'channel-panes')
        self.child.command('attach ' + self.sid)
        self.child.attached()

    def channel(self, room):
        self.child.write(b'i/chat 1/' + room.encode() + b'\r')
        self.child.repaint_until(b'[' + room.encode() + b']')
        self.normal()

    def test_slash_history_uses_the_selected_pane_conversation(self):
        self.server.send('queryop', ':peer!u@fake PRIVMSG #side :pane-public-marker\r\n'
                         ':peer!u@fake PRIVMSG queryop :pane-private-marker\r\n')
        self.wait(lambda: any(e['data'].get('text') == 'pane-private-marker'
                             for e in self.events()))

        def history_report(included, excluded):
            catalogue = self.path.parent / '.view-reports.jsonl'
            previous = catalogue.read_text() if catalogue.exists() else ''
            self.child.output.clear()
            self.child.write(b'i/history 100\r')
            self.wait(lambda: catalogue.exists() and catalogue.read_text() != previous
                      and json.loads(catalogue.read_text().splitlines()[-1])['command']
                      == '/history 100')
            report = json.loads(catalogue.read_text().splitlines()[-1])
            # The retained conversation can already contain the marker. Wait
            # for this command's rendered report before checking its contents.
            self.child.repaint_until(b'IRC history:')
            self.assertIn(b'IRC history:', self.child.output)
            # Standalone scrollback retains output printed in the previous tab.
            # Check privacy in the new immutable command report itself.
            body = (self.path.parent / ('.view-report-' + report['id'])).read_bytes()
            self.assertIn(included, body)
            self.assertNotIn(excluded, body)
            self.assertRegex(body.decode('utf-8'),
                             r'IRC history: [0-9]+ selected conversation records\.\n\Z')
            self.normal()

        self.channel('#side')
        history_report(b'pane-public-marker', b'pane-private-marker')
        self.child.write(b'i/query 1/peer\r')
        self.child.repaint_until(b'[peer]')
        self.normal()
        history_report(b'pane-private-marker', b'pane-public-marker')
        self.child.finish('workspace detach')

    def test_command_chain_sends_to_the_newly_selected_conversation(self):
        self.child.write(b'i/query 1/private-peer; me chain-action; chat 1/#side; '
                         b'me side-action\r')
        self.operator_wire('PRIVMSG private-peer :\x01ACTION chain-action\x01')
        self.operator_wire('PRIVMSG #side :\x01ACTION side-action\x01')
        self.child.repaint_until(b'[#side]')
        self.normal()
        self.child.finish('workspace detach')

    def test_mention_completion_uses_pane_roster_and_shared_tab_choices(self):
        self.server.send('queryop', ':fake 353 queryop = #lab :@queryop team-lab\r\n'
                         ':fake 366 queryop #lab :end\r\n'
                         ':fake 353 queryop = #side :@queryop team-a team-b\r\n'
                         ':fake 366 queryop #side :end\r\n'
                         ':peer!u@fake NOTICE #side :roster-ready\r\n')
        self.channel('#side')
        self.child.repaint_until(b'roster-ready')
        self.child.write(b'i@team-\t\t')
        self.child.repaint_until(b'@team-a')
        self.child.repaint_until(b'@team-b')
        self.child.write(b'a hello\r')
        self.operator_wire('PRIVMSG #side :@team-a hello')
        self.normal()
        self.child.write(b'i/query 1/private-peer\r')
        self.child.repaint_until(b'[private-peer]')
        self.child.write(b'@priv\thello\r')
        self.operator_wire('PRIVMSG private-peer :@private-peer hello')
        self.normal()
        self.child.finish('close')

    def test_cancelled_query_draft_is_retained_only_in_its_conversation(self):
        from test_vm_mouse import current_rows

        child = self.child
        child.write(b'i/query 1/private-peer\r')
        child.repaint_until(b'[private-peer]')
        child.write(b'private-cancelled-draft\x03')
        child.repaint_until(b'private-cancelled-draft^C')
        self.assertEqual(sum('private-cancelled-draft^C' in row
                             for row in current_rows(child).values()), 1)
        self.normal()
        child.command('history')
        child.write(b'/private-cancelled-draft\r')
        child.repaint_until(b'No matches')
        self.channel('#side')
        # Give the reopened frontend more history than fits in its live pane.
        self.server.send('queryop', ''.join(
            f':peer!u@fake PRIVMSG #side :pinned-side-row-{row:02d}\r\n'
            for row in range(48)))
        self.wait(lambda: any(e['data'].get('text') == 'pinned-side-row-47'
                              for e in self.events()))
        child.write(b'?pinned-side-row-00\r')
        child.repaint_until(b'Match')
        child.painted_until(b'pinned-side-row-00')
        child.write(b'/private-cancelled-draft\r')
        child.repaint_until(b'No matches')
        child.command('workspace save')
        self.wait_snapshot(lambda rows: rows and any(
            not window['native'] and not window['history']['follow'] and
            window['history']['key'] and (window['history']['route'] or {}).get('room') == '#side'
            for window in self.state()['windows']))
        child.write(b'i/query 1/private-peer\r')
        child.repaint_until(b'[private-peer]')
        self.normal()
        child.write(b'/private-cancelled-draft\r')
        child.repaint_until(b'Match')
        child.repaint_until(b'private-cancelled-draft^C')
        self.normal()
        child.finish('workspace detach')
        reports = (self.path.parent / '.view-reports.jsonl').read_text().splitlines()
        self.assertEqual(sum(json.loads(report)['command'] == '/query 1/private-peer'
                             for report in reports), 2)
        self.child = self.workspace_start('--resume', 'channel-panes')
        self.child.attached()
        self.child.write(b'/private-cancelled-draft\r')
        self.child.repaint_until(b'Match')
        self.child.repaint_until(b'private-cancelled-draft^C')
        self.assert_no_wire('private-cancelled-draft')
        self.assertFalse(any('private-cancelled-draft' in str(request)
                             for request in self.seen))
        self.child.finish('workspace detach')

    def test_cancelled_query_draft_is_retained_only_in_its_conversation_legacy(self):
        self.test_cancelled_query_draft_is_retained_only_in_its_conversation()

    def test_channel_splits_drafts_wire_and_workspace_resume(self):
        child = self.child
        self.channel('#lab')
        child.write(b'ilab-pane-draft')
        self.normal()
        child.command('vsp')
        child.command('history')
        self.channel('#side')
        child.write(b'iside-pane-draft')
        self.normal()
        child.command('workspace save')
        self.wait_snapshot(lambda rows: rows and
            len(self.state()['windows']) == 2 and
            all(w['history']['route'] for w in self.state()['windows']))
        routes = [w['history']['route'] for w in self.state()['windows']]
        self.assertEqual([r['room'] for r in routes], ['#lab', '#side'])
        buffers = self.state()['buffers']
        self.assertEqual(len(buffers), 1)
        drafts = {b['route']['room']: b['draft'] for b in buffers[0]['buffers']
                  if isinstance(b['route'], dict) and b['route'].get('identity') == 'operator'
                  and 'room' in b['route']}
        self.assertEqual(drafts, {'#lab': 'lab-pane-draft', '#side': 'side-pane-draft'})
        child.write(b'i\r')
        self.operator_wire('PRIVMSG #side :side-pane-draft')
        self.assert_no_wire('lab-pane-draft')
        self.normal()
        child.command('close')
        child.finish('close')
        child = self.workspace_start('--resume', 'channel-panes')
        child.repaint_until(b'lab-pane-draft')
        self.assert_no_wire('lab-pane-draft')
        child.finish('close')

    def test_channel_history_and_private_query_are_separate(self):
        self.server.send('queryop', ':peer!u@fake PRIVMSG #lab :lab-public-body\r\n'
                         ':peer!u@fake PRIVMSG #side :side-public-body\r\n'
                         ':peer!u@fake PRIVMSG queryop :private-hidden-body\r\n')
        self.wait(lambda: any(e['data'].get('text') == 'private-hidden-body' for e in self.events()))
        self.child.write(b'irollout-after-chat-marker\r')
        self.child.repaint_until(b'rollout-after-chat-marker')
        self.assertNotIn(b'lab-public-body', self.child.output)
        self.assertNotIn(b'side-public-body', self.child.output)
        self.assertNotIn(b'private-hidden-body', self.child.output)
        self.normal()
        self.channel('#side')
        self.child.repaint_until(b'side-public-body')
        self.assertNotIn(b'lab-public-body', self.child.output)
        self.assertNotIn(b'private-hidden-body', self.child.output)
        self.child.write(b'/private-hidden-body\r')
        self.child.repaint_until(b'No matches')
        self.child.command('vsp channel-session/' + self.server.endpoint + '/#lab')
        self.child.repaint_until(b'lab-public-body')
        self.child.write(b'i/query 1/peer\r')
        self.child.repaint_until(b'[peer]')
        self.normal()
        self.child.write(b'/private-hidden-body\r')
        self.child.repaint_until(b'Match')
        self.child.repaint_until(b'private-hidden-body')
        self.normal()
        self.child.command('close')
        self.child.finish('close')


class StandaloneFeedbackTests(ChannelFixture):
    workspace_start = queries.QueryWorkspaceTests.workspace_start

    def test_standalone_cancelled_query_draft_replays_in_its_pane(self):
        self.command('/query 1/private-peer', '[private-peer]')
        self.term.write(b'classic-private-draft\x03')
        self.term.until(b'classic-private-draft^C')
        sid = read_events(self.root / 'state')[0].parent.name
        self.term.write(b'/s d\r')
        self.term.wait_exit()
        child = self.workspace_start('-N', 'classic-feedback')
        child.command('attach ' + sid)
        child.attached()
        child.write(b'i/query 1/private-peer\r')
        child.repaint_until(b'[private-peer]')
        child.write(b'\x1b')
        child.command('history')
        child.write(b'/classic-private-draft\r')
        child.repaint_until(b'No matches')
        child.command('buffer channel-session/' + self.server.endpoint + '/private-peer')
        child.write(b'/classic-private-draft\r')
        child.repaint_until(b'Match')
        child.repaint_until(b'classic-private-draft^C')
        self.assert_no_wire('classic-private-draft')
        child.write(b'\x1b')
        child.finish('workspace detach')


class ChannelPrefixWorkspaceTests(ChannelFixture):
    chantypes = '#$'
    workspace_start = queries.QueryWorkspaceTests.workspace_start

    def test_stored_custom_channel_opens_with_retained_history(self):
        self.command('/join 1/$side', '[$side]')
        self.server.send('querybot', ':querybot!u@fake JOIN $side\r\n')
        self.wait(lambda: self.channels().get(('agent', '$side'), {})
                  .get('routing', {}).get('joined'))
        self.channel_message('$side', 'custom-channel-retained-in-pane')
        sid = read_events(self.root / 'state')[0].parent.name
        self.command('/exit')
        self.term.wait_exit()
        child = self.workspace_start('-N', 'custom-channel-history')
        child.command('session ' + sid)
        child.attached()
        child.write(b'i/chat 1/$side\r')
        child.repaint_until(b'[$side]')
        child.repaint_until(b'custom-channel-retained-in-pane')
        child.write(b'\x1b')
        child.finish('close')


class HostedChannelWorkspaceTests(QueryFixture):
    snapshots = queries.QueryWorkspaceTests.snapshots
    wait_snapshot = queries.QueryWorkspaceTests.wait_snapshot
    workspace_start = queries.QueryWorkspaceTests.workspace_start
    state = queries.QueryWorkspaceTests.state
    normal = queries.QueryWorkspaceTests.normal

    def test_hosted_channel_and_query_panes_keep_history_and_drafts(self):
        self.peer.message('hosted-pane-public')
        self.direct('queryop', 'hosted-pane-private')
        self.wait_idle()
        sid = read_events(self.root / 'state')[0].parent.name
        self.term.write(b'/s d\r')
        self.term.wait_exit()
        self.child = self.workspace_start('-N', 'hosted-panes')
        child = self.child
        child.command('attach ' + sid)
        child.attached()
        child.write(b'i/chat 1/#lab\r')
        child.repaint_until(b'[#lab]')
        self.normal()
        child.repaint_until(b'hosted-pane-public')
        child.write(b'/hosted-pane-private\r')
        child.repaint_until(b'No matches')
        child.write(b'ihosted-pane-draft')
        self.normal()
        child.command('vsp')
        child.command('history')
        child.write(b'i/query 1/query-peer\r')
        child.repaint_until(b'[query-peer]')
        self.normal()
        child.write(b'/hosted-pane-private\r')
        child.repaint_until(b'Match')
        child.repaint_until(b'hosted-pane-private')
        child.write(b'ihosted-private-draft')
        self.normal()
        child.command('workspace save')
        self.wait_snapshot(lambda rows: rows and len(self.state()['windows']) == 2 and
            all(w['history']['route'] for w in self.state()['windows']) and
            any(b['draft'] == 'hosted-private-draft' for owner in self.state()['buffers']
                for b in owner['buffers']))
        routes = [w['history']['route'] for w in self.state()['windows']]
        self.assertEqual(routes[0]['room'], '#lab')
        self.assertEqual(routes[1]['peer'], 'query-peer')
        child.command('close')
        child.finish('close')
        self.child = self.workspace_start('--resume', 'hosted-panes')
        self.child.attached()
        self.child.repaint_until(b'hosted-pane-draft')
        self.child.write(b'i\r')
        self.wait_wire(self.peer, b'PRIVMSG #lab :hosted-pane-draft')
        self.peer.drain(.1)
        self.assertNotIn(b'hosted-private-draft', self.peer.buf)
        self.normal()
        self.child.finish('close')


if __name__ == '__main__':
    unittest.main()
