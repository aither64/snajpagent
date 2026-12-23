# SPDX-License-Identifier: GPL-2.0-only
"""Real workspace -> native owner -> durable journal/provider integration."""

import base64
import copy
import hashlib
import json
import os
import re
import shutil
import signal
import subprocess
import sys
import threading
import time
import unittest
import uuid
from pathlib import Path

import test_vm_frontend as frontend
from test_vm_frontend import rollout
from test_session_listing import canonical

# Each standalone fixture consumes a binary argument at import time. The
# frontend has already consumed ours; preserve unittest's optional selectors.
arguments = sys.argv
sys.argv = sys.argv[:1]
import test_session_view as owners
sys.argv = arguments


owners.BINARY = frontend.BINARY


class ControlTests(unittest.TestCase):
    snapshots = frontend.WorkspaceTests.snapshots

    def start(self, *args, **kwargs):
        child = frontend.WorkspaceTests.start(self, *args, **kwargs)
        self.terminals.append(child)
        return child

    def wait_snapshot(self, predicate):
        # A newly named workspace first contains its empty picker snapshot.
        def ready(rows):
            for child in self.terminals:
                while child.read(0):
                    pass
            return rows and next(iter(rows.values()))['state'].get('buffers') and predicate(rows)
        return frontend.WorkspaceTests.wait_snapshot(self, ready)

    def setUp(self):
        self.terminals = []
        self.owner = owners.SessionViewTests()
        self.owner.setUp()
        self.addCleanup(self.owner.tearDown)
        self.root = self.owner.root
        if self._testMethodName == 'test_history_scan_keeps_other_live_pane_refreshing':
            # This held response overlaps a 128 MiB scan, rather than testing
            # the mock provider's ordinary five-second HTTP retry deadline.
            text = self.owner.config.read_text().replace(
                'idle_timeout_ms = 3000', 'idle_timeout_ms = 40000')
            text = text.replace('request_timeout_ms = 5000', 'request_timeout_ms = 45000')
            self.owner.config.write_text(text)
            os.write(self.owner.initial.master, b'/configure\r')
            self.owner.initial.until(b'configuration reloaded:')
        self.owner.detach()

    @unittest.skipUnless(sys.platform.startswith('linux'), 'requires Linux process CPU accounting')
    def test_attach_after_reading_history_sleeps_when_idle(self):
        child = self.start('-N', 'idle-history')
        child.command('attach ' + self.owner.sid)
        child.attached()
        child.write(b'iidle-history-seed\r')
        child.repaint_until(b'semantic-answer')
        self.escape(child)
        child.command('history ' + self.owner.sid)
        self.wait_snapshot(lambda rows:
            not next(iter(rows.values()))['state']['windows'][0]['native'] and
            next(iter(rows.values()))['state']['windows'][0]['history']['key'])
        child.command('attach')
        child.attached()
        pid = child.state()['pid']

        def cpu_seconds():
            fields = Path(f'/proc/{pid}/stat').read_text().rsplit(')', 1)[1].split()
            return (int(fields[11]) + int(fields[12])) / os.sysconf('SC_CLK_TCK')

        # The history poll deadline expires after one second. Allow startup
        # checkpoints to finish before measuring the otherwise idle manager.
        until = time.monotonic() + 1.5
        while time.monotonic() < until:
            child.read(.05)
        before = cpu_seconds()
        until = time.monotonic() + 2
        while time.monotonic() < until:
            child.read(.05)
        used = cpu_seconds() - before
        self.assertLess(used, .25, 'expired semantic-history deadline spins the native manager')
        child.finish()
        self.owner.status('detached')
        self.assertEqual(self.owner.identity(), self.owner.owner_identity)


    def inputs(self):
        return [event for event in self.owner.events() if event['type'] == 'input_received']

    def wait_for(self, predicate, timeout=5):
        # A terminal host drains output while waiting for an owner. Otherwise
        # PTY backpressure can stop the real frontend before it submits input.
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            for child in self.terminals:
                child.read(.01)
            result = predicate()
            if result:
                return result
        self.fail('condition did not become true while draining terminal output')

    def wait_event(self, kind, after_seq=0):
        def event():
            rows = [row for row in self.owner.events()
                    if row['type'] == kind and row['seq'] > after_seq]
            return rows[-1] if rows else None
        return self.wait_for(event, timeout=10)

    def escape(self, child):
        child.write(b'\x1b')
        time.sleep(.06)
        child.repaint_until(b'NORMAL')

    def wait_synced(self, text):
        digest = hashlib.sha256(text.encode()).hexdigest()
        return self.wait_snapshot(lambda rows:
            (rollout(next(iter(rows.values()))['state']['buffers'][0]).get('base') or {}).get('sha256')
            == digest)

    def presentation(self, command):
        """Wait for the ordinary frontend's committed echo, not a VM report."""
        path = self.owner.directory / '.view-presentation.snb'
        deadline = time.monotonic() + 5
        records = []
        while time.monotonic() < deadline:
            for child in self.terminals:
                child.read(.01)
            if not path.exists():
                continue
            result = subprocess.run(
                [str(Path(__file__).with_name('test_render')), '--read-presentation',
                 str(path), self.owner.sid], capture_output=True, check=True,
                text=True, timeout=5)
            records = [row['data'] for row in json.loads(result.stdout)]
            if any(row['op'] == 'submitted' and row['text'] == command for row in records):
                return records
        self.fail(f'ordinary frontend did not retain {command!r}: {records}')

    def owner_draft(self, text=None):
        peer = self.owner.view()
        peer.bind()
        draft = peer.draft()
        if text is not None:
            draft = peer.replace_draft(draft['revision'], text)['draft']
        peer.send(type='detach', generation=peer.generation)
        peer.until('detached')
        peer.close()
        self.owner.status('detached')
        return draft

    def workspace_save_and_leave(self, name, command):
        child = self.start('-N', name)
        child.command('attach ' + self.owner.sid)
        child.attached()
        child.command('vsp')
        child.write(b'ikeep this draft')
        self.wait_synced('keep this draft')
        self.escape(child)
        child.command('w')
        child.repaint_until(b'Workspace saved')
        saved = next(iter(self.snapshots().values()))
        self.assertEqual(len(saved['state']['windows']), 2)
        identity = self.owner.identity()
        child.finish(command)
        self.owner.status('detached')
        self.assertEqual(self.owner.identity(), identity)
        self.assertEqual(self.owner_draft()['text'], 'keep this draft')
        resumed = self.start('--resume', name, expect=b'Workspace restored')
        resumed.attached()
        saved = next(iter(self.snapshots().values()))
        self.assertEqual(len(saved['state']['windows']), 2)
        resumed.finish('workspace detach')
        self.assertEqual(self.inputs(), [])

    def test_workspace_quit_and_write_preserve_sessions_and_layout(self):
        self.workspace_save_and_leave('quit-workspace', 'qa')

    @unittest.skipIf(os.name == 'nt', 'requires native pane subprocesses')
    def test_live_panes_do_not_load_a_second_history_projection(self):
        child = self.start('-N', 'native-no-projection')
        child.command('attach ' + self.owner.sid)
        child.attached()
        child.command('vsp')
        child.attached()
        self.escape(child)
        child.command('w')
        child.repaint_until(b'Workspace saved')
        saved = next(iter(self.snapshots().values()))['state']['windows']
        self.assertEqual(len(saved), 2)
        self.assertTrue(all(window['native'] for window in saved))
        self.assertEqual([window['history']['key'] for window in saved], ['', ''])

        # Explicit history navigation still opens the retained document.
        child.command('history ' + self.owner.sid)
        self.wait_snapshot(lambda rows: any(
            not window['native'] and window.get('history', {}).get('key')
            for window in next(iter(rows.values()))['state']['windows']))
        child.command('attach')
        child.attached()
        child.finish()
        self.owner.status('detached')
        self.assertEqual(self.owner.identity(), self.owner.owner_identity)

    @unittest.skipUnless(sys.platform.startswith('linux'), 'requires Linux process CPU accounting')
    def test_workspace_detach_sleeps_while_owner_finishes(self):
        child = self.start('-N', 'idle-detach')
        child.command('attach ' + self.owner.sid)
        child.attached()
        child.command('vsp')
        child.write(b'ikeep this draft')
        self.wait_synced('keep this draft')
        self.escape(child)
        child.command('w')
        child.repaint_until(b'Workspace saved')
        pid = child.state()['pid']

        def cpu_seconds():
            fields = Path(f'/proc/{pid}/stat').read_text().rsplit(')', 1)[1].split()
            return (int(fields[11]) + int(fields[12])) / os.sysconf('SC_CLK_TCK')

        # Stop only this fixture owner after its draft receipt. The workspace
        # must wait for detach acknowledgement after joining both frontends.
        os.kill(self.owner.owner, signal.SIGSTOP)
        try:
            child.command('workspace detach')
            child.repaint_until(b'Saving drafts and detaching workspace')
            before = cpu_seconds()
            until = time.monotonic() + 1
            while time.monotonic() < until:
                child.read(.05)
            used = cpu_seconds() - before
            self.assertIsNone(child.process.poll())
        finally:
            os.kill(self.owner.owner, signal.SIGCONT)
        child.process.wait(5)
        self.assertEqual(child.process.returncode, 0)
        self.owner.status('detached')
        self.assertEqual(self.owner.identity(), self.owner.owner_identity)
        self.assertEqual(self.owner_draft()['text'], 'keep this draft')
        self.assertEqual(self.inputs(), [])
        self.assertLess(used, .25, 'closed frontend channels spin while detaching')

    def close_split_with_quit(self, command):
        child = self.start('-N', 'quit-pane')
        child.command('attach ' + self.owner.sid)
        child.attached()
        child.command('vsp')
        child.write(b'ikeep this draft')
        self.wait_synced('keep this draft')
        self.escape(child)
        identity = self.owner.identity()
        child.command(command)
        self.wait_snapshot(lambda rows:
                           len(next(iter(rows.values()))['state']['windows']) == 1)
        self.assertIsNone(child.process.poll())
        self.owner.status('attached')
        child.repaint_until(b'keep this draft')
        child.finish(command)
        self.owner.status('detached')
        self.assertEqual(self.owner.identity(), identity)
        self.assertEqual(self.owner_draft()['text'], 'keep this draft')
        self.assertEqual(self.inputs(), [])

    def test_quit_closes_only_focused_pane_and_preserves_draft(self):
        self.close_split_with_quit('q')

    def test_force_quit_closes_only_focused_pane_and_preserves_draft(self):
        self.close_split_with_quit('q!')

    def test_session_picker_does_not_wait_for_an_unresponsive_owner(self):
        # Prime metadata, then make it stale while retaining its append-only source.
        self.owner.status('detached')
        self.owner_draft('draft while owner is paused')
        os.kill(self.owner.owner, signal.SIGSTOP)
        try:
            started = time.monotonic()
            child = self.start('-N', 'quick-picker')
            child.repaint_until(self.owner.sid[:8].encode(), timeout=.75)
            self.assertLess(time.monotonic() - started, .9)
            child.finish('qa')
        finally:
            os.kill(self.owner.owner, signal.SIGCONT)
        self.owner.status('detached')

    def test_workspace_write_exit_preserves_sessions_and_layout(self):
        self.workspace_save_and_leave('write-exit-workspace', 'x')

    def test_presentation_state_advances_without_a_model_history_event(self):
        child = self.start('-N', 'output-position')
        child.command('attach ' + self.owner.sid)
        child.attached()
        observer = owners.View(self.owner.directory)
        self.addCleanup(observer.close)
        before = observer.until('state')['state']
        position = before['presentation']
        self.assertGreater(position['origin'], 0)
        self.assertLessEqual(position['origin'], before['seq'] + 1)
        child.write(b'i/help\r')
        self.presentation('/help')
        after = observer.until('state', lambda m:
            m['state']['presentation']['tail'][1] > position['tail'][1])['state']
        self.assertEqual(after['seq'], before['seq'])
        self.assertEqual(after['presentation']['origin'], position['origin'])
        self.assertGreater(after['presentation']['tail'][0], position['tail'][0])
        self.assertLessEqual(after['presentation']['tail'][0],
                            (self.owner.directory / '.view-presentation.snb').stat().st_size)
        self.assertEqual(self.inputs(), [])
        self.escape(child)
        child.finish('workspace detach')

    def test_panes_replay_native_notices_and_exact_submission_labels(self):
        child = self.start('-N', 'native-output', rows=30)
        child.command('attach ' + self.owner.sid)
        child.attached()
        from test_vm_mouse import current_rows
        deadline = time.monotonic() + 5
        while time.monotonic() < deadline:
            child.read(.1)
            rows = '\n'.join(current_rows(child).values())
            if 'Attached session ' + self.owner.sid in ' '.join(rows.split()):
                break
        self.assertIn('Attached session ' + self.owner.sid, ' '.join(rows.split()))
        child.write(b'i/fast off\r')
        deadline = time.monotonic() + 5
        while time.monotonic() < deadline:
            child.read(.1)
            cells = current_rows(child)
            rows = '\n'.join(cells.values())
            output_row = next((row for row, text in cells.items()
                               if 'Fast mode: OFF' in text), None)
            if output_row is not None and '›' in cells.get(output_row + 2, ''):
                break
        self.assertIn('Fast mode: OFF', rows)
        self.assertRegex(rows, r'fake/host-model/[^\n]+/fast off')
        self.assertEqual(rows.count('/fast off'), 1)
        cells = current_rows(child)
        output_row = next(row for row, text in cells.items() if 'Fast mode: OFF' in text)
        prompt_row = max(row for row, text in cells.items()
                         if 'fake/host-model/medium' in text and '›' in text)
        self.assertEqual(prompt_row, output_row + 2,
                         'pane prompt must use the standalone output separator')
        self.assertFalse(cells.get(output_row + 1, '').strip())
        self.escape(child)
        child.finish('workspace detach')

    def test_owner_output_wakes_the_pane_before_the_snapshot_poll(self):
        child = self.start('-N', 'live-output', rows=30)
        child.command('attach ' + self.owner.sid)
        child.attached()
        from test_vm_mouse import current_rows
        deadline = time.monotonic() + 5
        while time.monotonic() < deadline:
            child.read(.02)
            rows = '\n'.join(current_rows(child).values())
            if 'Attached session ' + self.owner.sid in ' '.join(rows.split()):
                break
        else:
            self.fail('initial retained output did not load')
        requested = threading.Event()

        def respond(handler, request, sequence):
            requested.set()
            self.owner.release.wait(10)
            self.owner.provider.reply(handler, self.owner.provider.response_body(
                sequence, 'spontaneous-output-marker').encode(), close_header=True)

        self.owner.provider.runtime_handler = respond
        command = 'show-input-immediately'
        started = time.monotonic()
        child.write(b'i' + command.encode() + b'\r')
        self.wait_for(requested.is_set)
        found = False
        while time.monotonic() - started < 5:
            child.read(.01)
            # Match the committed submission, not the empty active prompt.
            found = any(re.search(r'^\s+[0-9:]+ fake/host-model/.*' + command, row)
                        for row in current_rows(child).values())
            if found:
                break
        self.assertTrue(found, 'submitted input did not load')
        child.read(.1)
        started = time.monotonic()
        self.owner.release.set()
        found = False
        while time.monotonic() - started < .6:
            child.read(.01)
            found = 'spontaneous-output-marker' in '\n'.join(current_rows(child).values())
            if found:
                break
        self.assertTrue(found, 'owner output waited for the one-second snapshot poll')
        self.escape(child)
        child.finish('workspace detach')

    def test_owner_retains_typed_command_output_in_both_interfaces(self):
        def records():
            path = self.owner.directory / '.view-presentation.snb'
            if not path.exists():
                return []
            result = subprocess.run([str(Path(__file__).with_name('test_render')),
                                     '--read-presentation', str(path), self.owner.sid],
                                    capture_output=True, check=True, text=True, timeout=5)
            return [row['data'] for row in reversed(json.loads(result.stdout))]

        child = self.start('-N', 'retained-output')
        child.command('attach ' + self.owner.sid)
        child.attached()
        child.write(b'i/fast off\r')
        self.presentation('/fast off')
        self.wait_for(lambda: any(row['op'] == 'host' and 'Fast mode: OFF' in row['text']
                                  for row in records()))
        output = records()
        submitted = [(i, row) for i, row in enumerate(output)
                     if row['op'] == 'submitted' and row['text'] == '/fast off']
        self.assertEqual(len(submitted), 1, output)
        at, echo = submitted[0]
        self.assertIn('fake/host-model/', echo['label'])
        self.assertTrue(any(row['op'] == 'host' and 'Fast mode: OFF' in row['text']
                            for row in output[at + 1:]), output)
        self.escape(child)
        child.finish('workspace detach')
        classic = owners.RemoteProcess(self.root, [str(frontend.BINARY), '--dotdir',
            str(self.root / 'state'), '-A', self.owner.sid], wrapped=None,
            extra_env=self.owner.env)
        self.owner.children.append(classic)
        classic.until(b'Attached session', 5)
        os.write(classic.master, b'/fast on\r')
        classic.until(b'Fast mode: ON', 5)
        output = records()
        submitted = [(i, row) for i, row in enumerate(output)
                     if row['op'] == 'submitted' and row['text'] == '/fast on']
        self.assertEqual(len(submitted), 1, output)
        at, echo = submitted[0]
        self.assertIn('fake/host-model/', echo['label'])
        self.assertTrue(any(row['op'] == 'host' and 'Fast mode: ON' in row['text']
                            for row in output[at + 1:]), output)
        self.assertEqual(self.inputs(), [])
        self.owner.finish(classic, b'/session detach')

    def test_insert_controls_match_standalone_editor(self):
        # Independent expectations are the standalone key contract. The matched
        # PTY captures cover its physical output; this checks VM's actual draft.
        cases = [
            (b'/sta', '/sta', b'\t', '/stat'),
            (b'\x1b[200~first\nsecond\x1b[201~', 'first\nsecond', b'\x15', ''),
            (b'abc', 'abc', b'\x03', ''),
            (b'abc', 'abc', b'\x01x\x05y', 'xabcy'),
            ('é👩‍💻X'.encode(), 'é👩‍💻X', b'\x1b[D\x7f', 'éX'),
        ]
        child = self.start('-N', 'insert-parity')
        child.command('attach ' + self.owner.sid)
        child.attached()
        child.write(b'i')
        try:
            for initial, before, keys, expected in cases:
                child.write(b'\x15' + initial)
                self.wait_synced(before)
                child.write(keys)
                deadline = time.monotonic() + 3
                actual = None
                while time.monotonic() < deadline:
                    child.read(.02)
                    rows = self.snapshots()
                    if rows and next(iter(rows.values()))['state'].get('buffers'):
                        actual = rollout(next(iter(rows.values()))[
                            'state']['buffers'][0])['draft']
                        if actual == expected:
                            break
                self.assertEqual(actual, expected, keys)
        finally:
            child.write(b'\x1b')
            child.read(.08)
            child.finish('workspace detach')
        self.assertEqual(self.owner.identity(), self.owner.owner_identity)
        self.assertEqual(self.owner.provider.requests, [])

    def test_retry_failed_turn_stays_in_the_pane(self):
        provider = self.owner.provider

        def respond(handler, request, sequence):
            if sequence == 1:
                provider.reply(handler, b'{"error":{"message":"retry-pane-failure"}}',
                               content_type='application/json', status=503)
            else:
                provider.reply(handler, provider.response_body(
                    sequence, 'retry-pane-recovered').encode())

        provider.runtime_handler = respond
        child = self.start('-N', 'retry-pane', rows=24, columns=120)
        child.command('attach ' + self.owner.sid)
        child.attached()
        child.write(b'i/retry auto off\r')
        child.until(b'Automatic retry: OFF')
        child.write(b'fail once\r')
        child.until(b'retry-pane-failure')
        child.write(b'/retry\r')
        child.until(b'retry-pane-recovered', 10)
        self.wait_synced('')
        child.write(b'/retry\r')
        child.until(b'no failed turn to retry')
        self.escape(child)
        child.finish('workspace detach')
        self.assertEqual(len(provider.requests), 2)
        self.assertEqual(self.owner.identity(), self.owner.owner_identity)

    def test_held_submission_can_leave_editor_without_losing_typeahead(self):
        child = self.start('-N', 'held-editor-checkpoint')
        child.command('attach ' + self.owner.sid)
        child.attached()
        following = 'retained-typeahead-' * 20
        os.kill(self.owner.owner, signal.SIGSTOP)
        try:
            child.write(b'ifrozen submission\r' + following.encode())
            self.wait_snapshot(lambda rows:
                rollout(next(iter(rows.values()))['state']['buffers'][0])['pending'])
            self.escape(child)
            self.assertEqual(self.inputs(), [])
        finally:
            os.kill(self.owner.owner, signal.SIGCONT)
        self.wait_event('input_received')
        self.wait_synced(following)
        self.assertEqual(len(self.inputs()), 1)
        self.assertEqual(self.inputs()[0]['data']['text'], 'frozen submission')
        child.finish('workspace detach')
        self.assertEqual(self.owner.identity(), self.owner.owner_identity)

    def test_local_feedback_can_leave_editor_while_owner_is_paused(self):
        child = self.start('-N', 'held-local-feedback')
        child.command('attach ' + self.owner.sid)
        child.attached()
        os.kill(self.owner.owner, signal.SIGSTOP)
        try:
            child.write(b'i/verbose 3\r')
            child.until(b'verbosity: 3')
            self.escape(child)
            self.assertEqual(self.inputs(), [])
        finally:
            os.kill(self.owner.owner, signal.SIGCONT)
        self.presentation('/verbose 3')
        self.wait_snapshot(lambda rows: not rollout(next(iter(rows.values()))[
            'state']['buffers'][0])['pending'])
        child.finish('workspace detach')
        self.assertEqual(self.owner.identity(), self.owner.owner_identity)

    def local_command_escape(self, count):
        child = self.start('-N', f'local-command-escape-{count}')
        child.command('attach ' + self.owner.sid)
        child.attached()
        self.assertEqual(self.owner.identity(), self.owner.owner_identity)
        commands = [f'/verbose {i % 4}' for i in range(1, count + 1)]
        os.kill(self.owner.owner, signal.SIGSTOP)
        try:
            child.output.clear()
            child.write(b'i' + '\r'.join(commands).encode() + b'\r\x1b')
            child.repaint_until(b'NORMAL', timeout=7)
            self.assertNotIn(b'checkpoint unavailable', child.output)
        finally:
            os.kill(self.owner.owner, signal.SIGCONT)
        self.wait_snapshot(lambda rows: next(iter(rows.values()))['state'][
            'windows'][0]['history']['verbosity'] == count % 4)
        self.wait_for(lambda: all('native_input' not in saved['state'] and
                                 not rollout(saved['state']['buffers'][0])['pending']
                                 for saved in self.snapshots().values()), timeout=30)
        records = self.presentation(commands[-1])
        self.assertEqual([row['text'] for row in reversed(records)
                          if row['op'] == 'submitted' and row['text'].startswith('/verbose ')],
                         commands)
        child.finish('workspace detach')
        self.assertEqual(self.owner.identity(), self.owner.owner_identity)

    def test_escape_after_local_commands_does_not_wait_for_the_owner(self):
        self.local_command_escape(3)

    def test_escape_after_a_full_frontend_queue_does_not_wait_for_the_owner(self):
        self.local_command_escape(65)

    def test_escape_services_owner_updates_during_frontend_checkpoint(self):
        child = self.start('-N', 'checkpoint-owner-updates', rows=24, columns=180)
        child.command('attach ' + self.owner.sid)
        child.attached()
        for iteration in range(12):
            level = iteration % 4
            child.output.clear()
            child.write(f'i/verbose {level}\r/verbose\r'.encode())
            child.until(f'verbosity: {level}'.encode())
            self.escape(child)
            self.assertNotIn(b'checkpoint unavailable', child.output)
            self.wait_for(lambda: all(not rollout(saved['state']['buffers'][0])['pending']
                                     for saved in self.snapshots().values()))
        child.finish('workspace detach')
        self.assertEqual(self.inputs(), [])
        self.assertEqual(self.owner.provider.requests, [])
        self.assertEqual(self.owner.identity(), self.owner.owner_identity)

    def test_quit_preserves_captured_commands_when_the_owner_cannot_respond(self):
        child = self.start('-N', 'captured-detach')
        child.command('attach ' + self.owner.sid)
        child.attached()
        pending = b'/verbose 1\r/verbose 2\r/verbose 3\r'
        os.kill(self.owner.owner, signal.SIGSTOP)
        try:
            child.write(b'i/verbose 1\r')
            self.wait_snapshot(lambda rows: any(base64.b64decode(row['input'], validate=True)
                == b'/verbose 1\r' for row in next(iter(rows.values()))['state'].get(
                    'native_input', [])))
            child.write(b'/verbose 2\r/verbose 3\r\x1b')
            child.repaint_until(b'NORMAL', timeout=7)
            child.command('qa')
            self.wait_for(lambda: child.process.poll() is not None, timeout=12)
            child.finish()
            saved = next(iter(self.snapshots().values()))['state']
            self.assertEqual(len(saved['native_input']), 1)
            self.assertEqual(base64.b64decode(saved['native_input'][0]['input'], validate=True),
                             pending)
        finally:
            os.kill(self.owner.owner, signal.SIGCONT)
        self.owner.status('detached')
        self.assertEqual(self.inputs(), [])
        self.assertEqual(self.owner.provider.requests, [])
        self.assertEqual(self.owner.identity(), self.owner.owner_identity)

    def test_captured_commands_recover_as_unsent_text_after_manager_failure(self):
        child = self.start('-N', 'captured-recovery')
        child.command('attach ' + self.owner.sid)
        child.attached()
        pending = b'/verbose 1\r/verbose 2\r/verbose 3\r'
        os.kill(self.owner.owner, signal.SIGSTOP)
        try:
            child.write(b'i/verbose 1\r')
            self.wait_snapshot(lambda rows: any(base64.b64decode(row['input'], validate=True)
                == b'/verbose 1\r' for row in next(iter(rows.values()))['state'].get(
                    'native_input', [])))
            child.write(b'/verbose 2\r/verbose 3\r\x1b')
            child.repaint_until(b'NORMAL', timeout=7)
            child.command('w')
            child.repaint_until(b'Workspace saved')
            saved = next(iter(self.snapshots().values()))['state']
            self.assertEqual(len(saved['native_input']), 1)
            self.assertEqual(base64.b64decode(saved['native_input'][0]['input'], validate=True),
                             pending)
            child.command('recover')
            child.repaint_until(b'Frontend commands still await owner receipts')
            child.signal(signal.SIGKILL)
            child.wait_exit()
            self.assertEqual(child.state()['returncode'], -signal.SIGKILL)
        finally:
            os.kill(self.owner.owner, signal.SIGCONT)
        self.owner.status('detached')
        self.assertEqual(self.owner.identity(), self.owner.owner_identity)
        resumed = self.start('--resume', 'captured-recovery', expect=b'Retained frontend input')
        resumed.repaint_until(b'Retained frontend input')
        resumed.command('w')
        resumed.repaint_until(b'Workspace saved')
        saved = next(iter(self.snapshots().values()))['state']
        self.assertEqual(base64.b64decode(saved['native_input'][0]['input'], validate=True),
                         pending)
        resumed.command('recover')
        resumed.repaint_until(b'Frontend input recovered as unsent text')
        saved = self.wait_snapshot(lambda rows: 'native_input' not in
                                   next(iter(rows.values()))['state'])
        self.assertEqual(rollout(next(iter(saved.values()))['state']['buffers'][0])['draft'],
                         pending.decode().replace('\r', '\n'))
        self.assertEqual(self.inputs(), [])
        self.assertEqual(self.owner.provider.requests, [])
        resumed.finish('workspace detach')
        self.assertEqual(self.owner.identity(), self.owner.owner_identity)

    def test_verbose_changes_future_output_only_in_the_submitting_pane(self):
        provider = self.owner.provider

        def respond(handler, request, sequence):
            if sequence % 2:
                body = provider.function_body(sequence, f'pane-verbosity-{sequence}', 'exec_command', {
                    'cmd': f"printf 'visible-tool-body-{sequence}\\n'", 'yield_time_ms': 10000,
                    'max_output_tokens': 100})
            else:
                body = provider.response_body(sequence, 'verbosity-answer')
            provider.reply(handler, body.encode())

        provider.runtime_handler = respond
        child = self.start('-N', 'pane-verbosity', rows=24, columns=180)
        child.command('attach ' + self.owner.sid)
        child.attached()
        child.command('vsp')
        child.write(b'irun tool\r')
        child.until(b'verbosity-answer')
        observer = self.owner.view()
        observer.until('state', lambda message: not message['state']['active'] and
                       message['state']['prompt']['states'] == 0)
        observer.close()
        deadline = time.monotonic() + .75
        while time.monotonic() < deadline:
            child.read(.02)
        child.output.clear()
        self.assertEqual(self.owner.identity(), self.owner.owner_identity)
        os.kill(self.owner.owner, signal.SIGSTOP)
        try:
            child.write(b'/verbose 3\r')
            self.wait_snapshot(lambda rows: sorted(
                w['history']['verbosity'] for w in
                next(iter(rows.values()))['state']['windows']) == [0, 3])
            self.escape(child)
            child.write(b'\x17h')
            child.read(.1)
        finally:
            os.kill(self.owner.owner, signal.SIGCONT)
        child.until(b'verbosity: 3')
        from test_vm_mouse import current_rows

        child.repaint_until(b'verbosity: 3')
        self.assertFalse(any('visible-tool-body-1' in row
                             for row in current_rows(child).values()))
        saved = self.wait_snapshot(lambda rows: sorted(
            w['history']['verbosity'] for w in
            next(iter(rows.values()))['state']['windows']) == [0, 3])
        self.assertTrue(saved)
        presentation = subprocess.run(
            [str(Path(__file__).with_name('test_render')), '--read-presentation',
             str(self.owner.directory / '.view-presentation.snb'), self.owner.sid],
            capture_output=True, check=True, text=True, timeout=5)
        labels = [row['data']['label'] for row in json.loads(presentation.stdout)
                  if row['data']['op'] == 'submitted' and row['data']['text'] == '/verbose 3']
        self.assertEqual(len(labels), 1)
        self.assertRegex(labels[0], r'^\s+[0-9:]+ fake/host-model/')
        child.output.clear()
        child.write(b'\x17lirun another tool\r')
        child.until(b'verbosity-answer')
        child.repaint_until(b'visible-tool-body-3')
        rows = current_rows(child)
        self.assertTrue(any('visible-tool-body-3' in row[90:] for row in rows.values()), rows)
        self.assertFalse(any('visible-tool-body-3' in row[:89] for row in rows.values()), rows)
        child.write(b'/verbose\r')
        child.until(b'verbosity: 3')
        self.escape(child)
        child.finish('workspace detach')
        self.assertEqual(len(provider.requests), 4)

    def test_cancelled_draft_is_retained_without_submitting_it(self):
        from test_vm_mouse import current_rows

        child = self.start('-N', 'cancelled-draft', columns=140)
        child.command('attach ' + self.owner.sid)
        child.attached()
        child.write(b'icancelled sample\x03')
        self.wait_synced('')
        self.escape(child)
        child.repaint_until(b'cancelled sample^C')
        self.assertEqual(sum('cancelled sample^C' in row
                             for row in current_rows(child).values()), 1)
        child.write(b'inext draft')
        self.wait_synced('next draft')
        self.escape(child)
        child.finish('workspace detach')
        resumed = self.start('--resume', 'cancelled-draft',
                             expect=b'Workspace restored', columns=140)
        resumed.attached()
        resumed.repaint_until(b'cancelled sample^C')
        self.assertEqual(sum('cancelled sample^C' in row
                             for row in current_rows(resumed).values()), 1)
        resumed.finish('workspace detach')
        self.assertEqual(self.inputs(), [])
        self.assertEqual(self.owner.provider.requests, [])

    def test_insert_paste_normalizes_cr_and_cancels_before_terminator(self):
        child = self.start('-N', 'paste-input')
        child.command('attach ' + self.owner.sid)
        child.attached()
        child.write(b'ihead\x1b[200~first\rsecond\x1b[201~tail')
        self.wait_synced('headfirst\nsecondtail')
        child.write(b'\x1b[200~unfinished paste\x03')
        self.wait_synced('')
        child.repaint_until(b'unfinished paste^C')
        child.write(b'next draft')
        self.wait_synced('next draft')
        self.escape(child)
        child.finish('workspace detach')
        self.assertEqual(self.owner.provider.requests, [])
        self.assertEqual(self.owner.identity(), self.owner.owner_identity)

    def test_insert_history_and_reverse_search_use_session_history(self):
        from test_vm_mouse import current_rows

        child = self.start('-N', 'input-history')
        child.command('attach ' + self.owner.sid)
        child.attached()
        child.write(b'i/fast off\r')
        child.repaint_until(b'Fast mode: OFF')
        child.write(b'\x10')
        self.wait_synced('/fast off')
        child.write(b'\x0e')
        self.wait_synced('')
        child.write(b'\x12fast')
        self.wait_synced('/fast off')
        child.write(b'\x07')
        self.wait_synced('')
        query = 'x' * 20000 + 'search-query-tail'
        child.write(b'\x1b[200~' + query.encode() + b'\x1b[201~')
        self.wait_synced(query)
        child.write(b'\x01')
        self.wait_snapshot(lambda rows:
            rollout(next(iter(rows.values()))['state']['buffers'][0])['cursor'] == 0)
        child.repaint_until(b'INSERT')
        child.write(b'\x12')
        deadline = time.monotonic() + 5
        while time.monotonic() < deadline:
            child.read(.05)
            if any("search-query-tail': " in row for row in current_rows(child).values()):
                break
        self.assertTrue(any("search-query-tail': " in row
                            for row in current_rows(child).values()))
        child.write(b'\x07X')
        self.wait_synced('X' + query)
        child.write(b'\x03')
        self.wait_synced('')
        self.escape(child)
        child.finish('workspace detach')
        self.assertEqual(self.owner.provider.requests, [])

    def test_insert_tab_queues_without_steering_active_response(self):
        started = threading.Event()

        def respond(handler, request, sequence):
            started.set()
            self.owner.release.wait(15)
            try:
                self.owner.provider.reply(handler, self.owner.provider.response_body(
                    sequence, 'held response complete').encode(), close_header=True)
            except (BrokenPipeError, ConnectionResetError):
                pass

        self.owner.provider.runtime_handler = respond
        self.addCleanup(self.owner.release.set)
        child = self.start('-N', 'queue-input')
        child.command('attach ' + self.owner.sid)
        child.attached()
        child.write(b'iactive request\r')
        self.wait_for(started.is_set)
        child.until('»'.encode())
        child.write(b'later request\t')
        deadline = time.monotonic() + 5
        queued = []
        while not queued and time.monotonic() < deadline:
            child.read(.02)
            queued = [event for event in self.owner.events()
                      if event['type'] == 'future_turn_queued']
        self.assertEqual([row['data']['text'] for row in queued], ['later request'],
                         (self.snapshots(), bytes(child.output[-3000:])))
        self.assertFalse(any(row['type'] == 'steering_added' for row in self.owner.events()))
        self.assertEqual(len(self.owner.provider.requests), 1)
        for draft in (b'abc', b'\x1b[200~unfinished', b'\x1b[200~\xf0\x9f', b'\x1b[200~'):
            child.write(draft + b'\x03')
            self.wait_synced('')
            self.assertFalse(any(row['type'] == 'turn_cancel_requested'
                                 for row in self.owner.events()))
        child.write(b'\x03')
        self.wait_event('turn_cancel_requested')
        self.owner.release.set()
        self.escape(child)
        child.finish('workspace detach')

    def test_insert_cancel_waits_for_inflight_draft_write(self):
        started = threading.Event()

        def held(handler, request, sequence):
            started.set()
            self.owner.release.wait(20)
            self.owner.provider.reply(handler,
                self.owner.provider.response_body(sequence, 'cancel-write-answer').encode(),
                close_header=True)

        self.owner.provider.runtime_handler = held
        self.addCleanup(self.owner.release.set)
        child = self.start('-N', 'cancel-write')
        child.command('attach ' + self.owner.sid)
        child.attached()
        child.write(b'iactive request\r')
        self.wait_for(started.is_set)
        child.until('»'.encode())
        os.kill(self.owner.owner, signal.SIGSTOP)
        try:
            child.write(b'\x1b[200~' + b'x' * 200000 + b'\x1b[201~')
            self.wait_snapshot(lambda rows:
                len(rollout(next(iter(rows.values()))['state']['buffers'][0])['draft']) == 200000)
            child.write(b'\x15\x03')
            child.read(.1)
        finally:
            os.kill(self.owner.owner, signal.SIGCONT)
        try:
            self.wait_event('turn_cancel_requested')
        except AssertionError:
            child.read(.1)
            self.fail(('cancellation was not delivered', bytes(child.output[-2500:]),
                       [event['type'] for event in self.owner.events()]))
        child.write(b'after-cancellation')
        self.wait_synced('after-cancellation')
        self.assertEqual([event['data']['text'] for event in self.inputs()], ['active request'])
        self.owner.release.set()
        self.escape(child)
        child.finish('workspace detach')
        self.owner.status('detached')
        self.assertEqual(self.owner.identity(), self.owner.owner_identity)

    def test_empty_native_history_reaches_its_logical_start(self):
        self.assertEqual(self.owner.journal.name, 'journal.bin')
        child = self.start('-N', 'native-start', columns=140)
        child.command('attach ' + self.owner.sid)
        child.attached()
        from test_vm_mouse import current_rows
        child.repaint_until(b'Attached session ' + self.owner.sid.encode())
        first_row = current_rows(child)[0]
        child.write(b'gg')
        self.wait_snapshot(lambda rows:
            not next(iter(rows.values()))['state']['windows'][0]['history']['follow'])
        child.repaint_until(b'Attached session ' + self.owner.sid.encode())
        self.assertEqual(current_rows(child)[0], first_row)
        child.write(b'G')
        self.wait_snapshot(lambda rows:
            next(iter(rows.values()))['state']['windows'][0]['history']['follow'])
        child.write(b'iempty-pane-draft')
        self.wait_synced('empty-pane-draft')
        self.escape(child)
        child.finish('workspace detach')
        self.assertEqual(self.inputs(), [])

    def test_click_empty_pane_focuses_without_an_extra_key(self):
        from test_vm_mouse import mouse

        child = self.start('-N', 'empty-focus', rows=20, columns=120)
        child.command('attach ' + self.owner.sid)
        child.attached()
        child.command('vsp')
        self.wait_snapshot(lambda rows:
            next(iter(rows.values()))['state']['focus'] == 2)
        # Let attachment and empty document loading settle before the click.
        child.read(.2)
        mouse(child, 1, 1)
        mouse(child, 1, 1, release=True)
        self.wait_snapshot(lambda rows:
            next(iter(rows.values()))['state']['focus'] == 1)
        self.assertEqual(self.inputs(), [])
        self.escape(child)
        child.finish('workspace detach')

    def test_click_enters_pane_insert_and_escape_separates_workspace_commands(self):
        from test_vm_mouse import mouse

        child = self.start('-N', 'click-input', rows=20, columns=120)
        child.command('attach ' + self.owner.sid)
        child.attached()
        child.command('vsp')
        self.wait_snapshot(lambda rows: next(iter(rows.values()))['state']['focus'] == 2)
        mouse(child, 1, 1)
        mouse(child, 1, 1, release=True)
        child.write(b'/fast')
        self.wait_synced('/fast')
        self.escape(child)
        child.command('workspace name command-scope')
        self.wait_snapshot(lambda rows: next(iter(rows.values()))['name'] == 'command-scope')
        self.assertEqual(self.inputs(), [])
        self.assertEqual(rollout(next(iter(self.snapshots().values()))[
            'state']['buffers'][0])['draft'], '/fast')
        # INSERT keeps colon text in the session draft; Ex is reached via Esc.
        child.write(b'A :literal')
        self.wait_synced('/fast :literal')
        self.escape(child)
        child.write(b'\tIbegin ')
        self.wait_synced('begin /fast :literal')
        self.escape(child)
        child.write(b':workspace name canceled')
        child.repaint_until(b'workspace name canceled')
        child.write(b'\x1b')
        child.read(.08)
        child.write(b'A!')
        self.wait_synced('begin /fast :literal!')
        self.escape(child)
        self.assertEqual(next(iter(self.snapshots().values()))['name'], 'command-scope')
        child.finish('workspace detach')

    def test_click_keeps_follow_until_scrolling_or_dragging(self):
        from test_vm_mouse import mouse, position

        child = self.start('-N', 'click-follow', rows=24, columns=140)
        child.command('attach ' + self.owner.sid)
        child.attached()
        child.write(b'ifollow seed\r')
        child.repaint_until(b'semantic-answer')
        self.escape(child)
        child.write(b'\tG')
        row, column = position(child, 'semantic-answer')
        mouse(child, row, column)
        mouse(child, row, column, release=True)
        child.write(b'unsent')
        state = next(iter(self.wait_synced('unsent').values()))['state']
        self.assertTrue(state['windows'][0]['history']['follow'])
        self.escape(child)
        row, column = position(child, 'semantic-answer')
        mouse(child, row, column)
        mouse(child, row, column + 4, button=32)
        mouse(child, row, column + 4, release=True)
        self.wait_snapshot(lambda rows:
            not next(iter(rows.values()))['state']['windows'][0]['history']['follow'])
        child.write(b'\x1b')
        child.read(.08)
        mouse(child, row, column)
        mouse(child, row, column, release=True)
        child.write(b'A')
        state = next(iter(self.wait_synced('unsentA').values()))['state']
        self.assertFalse(state['windows'][0]['history']['follow'])
        self.assertEqual(len(self.inputs()), 1)
        self.escape(child)
        child.finish('workspace detach')

    def test_native_drag_copies_the_painted_cells_back_to_the_shared_editor(self):
        from test_vm_mouse import mouse, position

        child = self.start('-N', 'native-drag-copy', rows=24, columns=140)
        child.command('attach ' + self.owner.sid)
        child.attached()
        child.write(b'icopy seed\r')
        child.repaint_until(b'semantic-answer')
        self.escape(child)
        row, column = position(child, 'semantic-answer')
        mouse(child, row, column)
        mouse(child, row, column + len('semantic-answer') - 1, button=32)
        mouse(child, row, column + len('semantic-answer') - 1, release=True)
        self.wait_snapshot(lambda rows: not next(iter(rows.values()))['state']
                           ['windows'][0]['history']['follow'])
        child.write(b'yP')
        self.wait_synced('semantic-answer')
        self.assertEqual(len(self.inputs()), 1)
        self.escape(child)
        child.finish('workspace detach')

    def test_same_size_repaint_preserves_inflight_native_drag(self):
        from test_vm_mouse import mouse, position

        child = self.start('-N', 'native-repaint-drag', rows=24, columns=140)
        child.command('attach ' + self.owner.sid)
        child.attached()
        child.write(b'icopy seed\r')
        child.repaint_until(b'semantic-answer')
        self.escape(child)
        row, column = position(child, 'semantic-answer')
        child.output.clear()
        mouse(child, row, column)
        child.until(b'INSERT')
        # A same-size SIGWINCH must repaint without invalidating mouse capture.
        # Await that full physical frame before continuing the held drag.
        child.output.clear()
        child.signal(signal.SIGWINCH)
        child.until(b'\x1b[2J')
        mouse(child, row, column + len('semantic-answer') - 1, button=32)
        mouse(child, row, column + len('semantic-answer') - 1, release=True)
        child.write(b'yP')
        self.wait_synced('semantic-answer')
        self.assertEqual(len(self.inputs()), 1)
        self.escape(child)
        child.finish('workspace detach')

    def test_geometry_change_cancels_inflight_native_drag(self):
        from test_vm_mouse import mouse, position

        child = self.start('-N', 'native-resize-drag', rows=24, columns=140)
        child.command('attach ' + self.owner.sid)
        child.attached()
        child.write(b'icopy seed\r')
        child.repaint_until(b'semantic-answer')
        self.escape(child)
        row, column = position(child, 'semantic-answer')
        child.output.clear()
        mouse(child, row, column)
        child.until(b'INSERT')
        # Changed geometry invalidates captured cell coordinates.
        child.output.clear()
        child.resize(25, 140)
        child.until(b'\x1b[2J')
        mouse(child, row, column + len('semantic-answer') - 1, button=32)
        mouse(child, row, column + len('semantic-answer') - 1, release=True)
        child.write(b'yP')
        self.wait_synced('yP')
        self.assertEqual(len(self.inputs()), 1)
        self.escape(child)
        child.finish('workspace detach')

    def test_native_drag_copy_keeps_whole_unicode_cells(self):
        from test_vm_mouse import mouse, position

        text = 'prefix👩‍💻ésuffix'
        self.owner.provider.runtime_handler = lambda handler, request, sequence: self.owner.provider.reply(
            handler, self.owner.provider.response_body(sequence, text).encode(), close_header=True)
        child = self.start('-N', 'native-unicode-copy', rows=24, columns=140)
        child.command('attach ' + self.owner.sid)
        child.attached()
        child.write(b'icopy unicode\r')
        child.repaint_until('suffix'.encode())
        self.escape(child)
        row, column = position(child, 'prefix')
        # Start on the second cell of the emoji; end on the combining cluster.
        mouse(child, row, column + 7)
        mouse(child, row, column + 8, button=32)
        mouse(child, row, column + 8, release=True)
        child.write(b'yP')
        self.wait_synced('👩‍💻é')
        self.assertEqual(len(self.inputs()), 1)
        self.escape(child)
        child.finish('workspace detach')

    def test_native_drag_copy_keeps_the_standalone_rendered_line_breaks(self):
        from test_vm_mouse import mouse, position

        text = 'copybegin' + 'x' * 90 + '\ncopyend'
        self.owner.provider.runtime_handler = lambda handler, request, sequence: self.owner.provider.reply(
            handler, self.owner.provider.response_body(sequence, text).encode(), close_header=True)
        child = self.start('-N', 'native-wrap-copy', rows=24, columns=55)
        child.command('attach ' + self.owner.sid)
        child.attached()
        child.write(b'icopy wraps\r')
        child.repaint_until(b'copyend')
        self.escape(child)
        first = position(child, 'copybegin')
        last = position(child, 'copyend')
        self.assertGreater(last[0] - first[0], 1)
        mouse(child, *first)
        mouse(child, last[0], last[1] + len('copyend') - 1, button=32)
        mouse(child, last[0], last[1] + len('copyend') - 1, release=True)
        child.write(b'yP')
        # The ordinary renderer emits explicit line breaks and indentation.
        # Terminal selection copies those painted rows, not the source Markdown.
        self.wait_synced(text[:53] + '\n  ' + text[53:].replace('\n', '\n  '))
        self.assertEqual(len(self.inputs()), 1)
        self.escape(child)
        child.finish('workspace detach')

    def test_native_drag_selection_adjusts_with_keyboard_before_copy(self):
        from test_vm_mouse import mouse, position

        child = self.start('-N', 'native-adjust-copy', rows=24, columns=140)
        child.command('attach ' + self.owner.sid)
        child.attached()
        child.write(b'icopy seed\r')
        child.repaint_until(b'semantic-answer')
        self.escape(child)
        row, column = position(child, 'semantic-answer')
        mouse(child, row, column)
        mouse(child, row, column + len('semantic-answer') - 1, button=32)
        mouse(child, row, column + len('semantic-answer') - 1, release=True)
        child.write(b'hyP')
        self.wait_synced('semantic-answe')
        self.assertEqual(len(self.inputs()), 1)
        self.escape(child)
        child.finish('workspace detach')

    def test_native_escape_cancels_drag_without_replacing_the_register(self):
        from test_vm_mouse import mouse, position

        child = self.start('-N', 'native-cancel-copy', rows=24, columns=140)
        child.command('attach ' + self.owner.sid)
        child.attached()
        child.write(b'icopy seed\r')
        child.repaint_until(b'semantic-answer')
        self.escape(child)
        row, column = position(child, 'semantic-answer')
        mouse(child, row, column)
        mouse(child, row, column + len('semantic-answer') - 1, button=32)
        mouse(child, row, column + len('semantic-answer') - 1, release=True)
        child.write(b'y')
        mouse(child, row, column)
        mouse(child, row, column + 7, button=32)
        mouse(child, row, column + 7, release=True)
        self.escape(child)
        child.output.clear()
        child.write(b'yP')
        self.wait_synced('semantic-answer')
        self.assertEqual(len(self.inputs()), 1)
        self.escape(child)
        child.finish('workspace detach')

    def test_uppercase_i_enters_composer_from_history(self):
        child = self.start('-N', 'insert-start')
        child.command('attach ' + self.owner.sid)
        child.attached()
        child.write(b'i  suffix')
        self.wait_synced('  suffix')
        self.escape(child)
        child.write(b'\tIprefix ')
        self.wait_synced('  prefix suffix')
        self.escape(child)
        self.assertEqual(self.inputs(), [])
        child.finish('workspace detach')

    def test_sixteen_panes_echo_without_waiting_for_owner_draft_ack(self):
        from test_vm_mouse import mouse

        child = self.start('-N', 'input-fairness', rows=80, columns=240)
        child.command('attach ' + self.owner.sid)
        child.attached()
        child.write(b'ihistory before typing\r')
        child.repaint_until(b'semantic-answer')
        self.escape(child)
        child.finish('workspace detach')
        path, = (self.root / 'state/workspaces').glob('*/workspace.json')
        saved = json.loads(path.read_text())
        window = saved['state']['windows'][0]
        saved['state']['windows'] = [dict(copy.deepcopy(window), id=i) for i in range(1, 17)]

        def layout(ids, depth=0):
            if len(ids) == 1:
                return {'window': ids[0]}
            middle = len(ids) // 2
            return {'split': 'vertical' if depth % 2 == 0 else 'horizontal', 'weight': 5000,
                    'first': layout(ids[:middle], depth + 1),
                    'second': layout(ids[middle:], depth + 1)}

        saved['state']['layout'] = layout(list(range(1, 17)))
        path.write_text(json.dumps(saved))
        child = self.start('--resume', 'input-fairness', rows=80, columns=240,
                           expect=b'Workspace restored')
        child.attached()
        child.read(.2)
        mouse(child, 1, 1)
        mouse(child, 1, 1, release=True)
        # The real owner is deliberately unable to acknowledge draft edits.
        # Keyboard echo must remain local and no second key may repair a frame.
        os.kill(self.owner.owner, signal.SIGSTOP)
        try:
            for letter in b'KEYBOARD':
                child.output.clear()
                started = time.monotonic()
                child.write(bytes([letter]))
                child.until(bytes([letter]), timeout=.5)
                self.assertLess(time.monotonic() - started, .5)
        finally:
            os.kill(self.owner.owner, signal.SIGCONT)
        self.wait_synced('KEYBOARD')
        self.assertEqual(len(self.inputs()), 1)
        self.assertEqual(self.owner.identity(), self.owner.owner_identity)
        self.escape(child)
        child.finish('workspace detach')

    def test_submission_returns_held_pane_to_visible_prompt_history(self):
        from test_vm_mouse import current_rows, mouse

        child = self.start('-N', 'submitted-history', rows=24, columns=140)
        child.command('attach ' + self.owner.sid)
        child.attached()
        child.write(b'ifirst prompt\r')
        child.repaint_until(b'semantic-answer')
        self.escape(child)
        child.write(b'\tgg')
        self.wait_snapshot(lambda rows:
            not next(iter(rows.values()))['state']['windows'][0]['history']['follow'])
        started = threading.Event()

        def respond(handler, request, sequence):
            started.set()
            self.owner.release.wait(15)
            self.owner.provider.reply(handler,
                self.owner.provider.response_body(sequence, 'second answer').encode(),
                close_header=True)

        self.owner.provider.runtime_handler = respond
        self.addCleanup(self.owner.release.set)
        mouse(child, 0, 2)
        mouse(child, 0, 2, release=True)
        child.write(b'submitted-history-marker\r')
        self.wait_snapshot(lambda rows:
            next(iter(rows.values()))['state']['windows'][0]['history']['follow'] and
            len(self.inputs()) == 2)
        self.wait_for(started.is_set)
        child.repaint_until(b'submitted-history-marker')
        self.assertTrue(any('› submitted-history-marker' in row
                            for row in current_rows(child).values()), bytes(child.output))
        self.assertEqual(rollout(next(iter(self.snapshots().values()))[
            'state']['buffers'][0])['draft'], '')
        self.owner.release.set()
        deadline = time.monotonic() + 5
        while not any('second answer' in row for row in current_rows(child).values()):
            self.assertLess(time.monotonic(), deadline, bytes(child.output))
            child.read(.02)
        self.escape(child)
        child.finish('workspace detach')

    def check_live_prompts(self, split):
        child = self.start('-N', 'pane-prompts', rows=24, columns=160)
        child.command('attach ' + self.owner.sid)
        child.attached()
        child.command(split)
        from test_vm_mouse import current_rows

        marker = 'fake/host-model/medium   0% ›'
        deadline = time.monotonic() + 5
        while sum(line.count(marker) for line in current_rows(child).values()) < 2:
            self.assertLess(time.monotonic(), deadline)
            child.read(.02)
        child.write(b'iunsent-pane-draft')
        self.wait_synced('unsent-pane-draft')
        child.repaint_until(b'unsent-pane-draft')
        deadline = time.monotonic() + 5
        while sum(line.count('unsent-pane-draft')
                  for line in current_rows(child).values()) < 2:
            self.assertLess(time.monotonic(), deadline, current_rows(child))
            child.read(.02)
        rows = current_rows(child)
        self.assertEqual(sum(line.count(marker + ' unsent-pane-draft')
                             for line in rows.values()), 2, rows)
        self.escape(child)
        self.assertEqual(self.inputs(), [])
        child.finish('workspace detach')

    def test_live_prompt_is_visible_in_each_pane(self):
        self.check_live_prompts('vsp')

    def test_live_prompt_is_visible_in_each_horizontal_pane(self):
        self.check_live_prompts('split')

    def test_follow_cursor_is_at_prompt_without_an_extra_key(self):
        from test_vm_mouse import current_rows, mouse, positions

        def prompt_cursor(child, occurrence=0, rows=24):
            marker = 'fake/host-model/medium'
            deadline = time.monotonic() + 5
            actual = expected = None
            while time.monotonic() < deadline:
                child.read(.02)
                label = re.escape(marker) + r'[^›»]*[›»] '
                prompts = [(row, match.end()) for row, text in current_rows(child).items()
                           for match in re.finditer(label, text) if row < rows - 1]
                # Committed input echoes contain the same label above the live editor.
                prompts = list({column: (row, column) for row, column in prompts}.values())
                prompts.sort(key=lambda position: position[1])
                cursor = re.findall(rb'\x1b\[(\d+);(\d+)H\x1b\[\?25([hl])',
                                    child.output)
                if len(prompts) > occurrence and cursor:
                    row, column = prompts[occurrence]
                    expected = row, column, b'h'
                    y, x, visible = cursor[-1]
                    actual = int(y) - 1, int(x) - 1, visible
                    if actual == expected:
                        return
            self.assertIsNotNone(expected, (prompts, rows))
            self.assertEqual(actual, expected, 'cursor needs another input or redraw')

        child = self.start('-N', 'idle-cursor', rows=24, columns=160)
        child.command('attach ' + self.owner.sid)
        child.attached()
        prompt_cursor(child)
        child.write(b'icursor-check\r')
        child.repaint_until(b'semantic-answer')
        child.write(b'\x1b')
        child.read(.08)
        child.write(b'\t')
        prompt_cursor(child)
        row, column = positions(child, 'semantic-answer', repaint=False)[0]
        mouse(child, row, column + 2)
        mouse(child, row, column + 3, button=32)
        mouse(child, row, column + 3, release=True)
        self.wait_snapshot(lambda rows:
            not next(iter(rows.values()))['state']['windows'][0]['history']['follow'])
        cursor = re.findall(rb'\x1b\[(\d+);(\d+)H\x1b\[\?25h', child.output)[-1]
        self.assertEqual(tuple(int(value) - 1 for value in cursor), (row, column + 3))
        child.write(b'\x1b')
        child.read(.08)
        child.write(b'G')
        prompt_cursor(child)
        child.command('vsp')
        self.wait_snapshot(lambda rows: next(iter(rows.values()))['state']['focus'] == 2)
        prompt_cursor(child, 1)
        mouse(child, 22, 1)
        mouse(child, 22, 1, release=True)
        self.wait_snapshot(lambda rows: next(iter(rows.values()))['state']['focus'] == 1)
        prompt_cursor(child)
        self.escape(child)
        child.write(b'\x17\x0c')
        self.wait_snapshot(lambda rows: next(iter(rows.values()))['state']['focus'] == 2)
        prompt_cursor(child, 1)
        child.resize(40, 200)
        prompt_cursor(child, 1, rows=40)
        child.finish('workspace detach')
        child = self.start('--resume', 'idle-cursor', expect=b'Workspace restored',
                           rows=40, columns=200)
        prompt_cursor(child, 1, rows=40)
        self.assertEqual(len(self.inputs()), 1)
        child.finish('workspace detach')

    def test_prompt_flows_after_short_output_and_uses_standalone_draft_height(self):
        from test_vm_mouse import current_rows

        child = self.start('-N', 'flowing-composer', rows=24, columns=100)
        child.command('attach ' + self.owner.sid)
        child.attached()
        child.write(b'iheight-check\r')
        child.repaint_until(b'semantic-answer')
        deadline = time.monotonic() + 5
        prompt = answer = None
        while time.monotonic() < deadline:
            child.read(.02)
            rows = current_rows(child)
            answer = next((y for y, text in rows.items() if 'semantic-answer' in text), None)
            prompt = max((y for y, text in rows.items()
                          if 'fake/host-model/medium' in text and '›' in text), default=None)
            if answer is not None and prompt is not None and answer < prompt <= answer + 2:
                break
        self.assertIsNotNone(answer)
        self.assertIsNotNone(prompt)
        self.assertGreater(prompt, answer)
        self.assertLessEqual(prompt, answer + 2, rows)
        draft = '\n'.join(f'draft-line-{i:02d}' for i in range(16))
        child.write(b'\x1b[200~' + draft.encode() + b'\x1b[201~')
        self.wait_synced(draft)
        child.read(.1)
        rows = current_rows(child)
        visible = [text for text in rows.values() if 'draft-line-' in text]
        self.assertEqual(len(visible), 16, rows)
        self.escape(child)
        child.finish('workspace detach')

    def test_prompt_colors_follow_mouse_focus_without_an_extra_key(self):
        from test_vm_mouse import mouse

        child = self.start('-N', 'focus-colors', rows=20, columns=120,
                           extra_env={'NO_COLOR': None})
        child.command('attach ' + self.owner.sid)
        child.attached()
        child.command('vsp')
        self.wait_snapshot(lambda rows: next(iter(rows.values()))['state']['focus'] == 2)
        # Focus belongs to the workspace; both application prompts retain the
        # standalone colors, including across an idle mouse-focus change.
        def prompt_styles():
            actual = {}
            row = x = 0
            style = b'0'
            for part in re.split(r'(\x1b\[[0-9;?]*[A-Za-z])',
                                 child.output.decode('utf-8', 'replace')):
                cup = re.fullmatch(r'\x1b\[(\d+);(\d+)H', part)
                sgr = re.fullmatch(r'\x1b\[([0-9;]+)m', part)
                if cup:
                    row, x = (int(value) - 1 for value in cup.groups())
                elif sgr:
                    style = sgr[1].encode()
                elif not part.startswith('\x1b['):
                    if 'fake/host-model/medium' in part:
                        actual[x >= 60] = style
                    x += len(part)
            return actual

        self.wait_for(lambda: len(prompt_styles()) == 2)
        before = prompt_styles()
        self.assertEqual(before[False], before[True])
        self.assertNotIn(b'7', before[False].split(b';'))
        mouse(child, 1, 1)
        mouse(child, 1, 1, release=True)
        self.wait_snapshot(lambda rows: next(iter(rows.values()))['state']['focus'] == 1)
        self.assertEqual(prompt_styles(), before)
        self.assertEqual(self.inputs(), [])
        self.escape(child)
        child.finish('workspace detach')

    def test_prompt_wrap_and_mouse_hit_preserve_unicode_draft(self):
        from test_vm_mouse import mouse, position

        child = self.start('-N', 'prompt-hit', rows=24, columns=100)
        child.command('attach ' + self.owner.sid)
        child.attached()
        child.write('ihead 界 tail'.encode())
        self.wait_synced('head 界 tail')
        row, column = position(child, 'head 界 tail')
        mouse(child, row, column + 6)
        mouse(child, row, column + 6, release=True)
        child.write(b'X')
        self.wait_synced('head X界 tail')
        child.resize(8, 1)
        child.read(.1)
        child.resize(24, 100)
        child.repaint_until('head X界 tail'.encode())
        self.escape(child)
        child.finish('workspace detach')

    def test_session_uses_the_standalone_prompt_without_a_second_status_bar(self):
        from test_vm_mouse import current_rows

        child = self.start('-N', 'prompt-status', rows=24, columns=140)
        child.command('attach ' + self.owner.sid)
        child.attached()
        child.repaint_until(b'host-model/medium')
        frame = '\n'.join(current_rows(child).values())
        self.assertIn('host-model/medium', frame)
        self.assertNotIn('[' + self.owner.sid[:8] + ']', frame)
        self.assertNotIn('history v', frame)
        self.assertNotIn('FOLLOW committed', frame)
        self.assertNotIn(' seq ', frame)
        child.command('detach')
        child.repaint_until(b'view only; :attach')
        child.command('attach ' + self.owner.sid)
        child.attached()
        child.write(b'iinteractive prompt')
        self.wait_synced('interactive prompt')
        child.repaint_until(b'interactive prompt')
        self.escape(child)
        child.finish('workspace detach')

    def test_prompt_follows_owner_configuration_and_activity(self):
        child = self.start('-N', 'configured-prompt', rows=24, columns=140)
        child.command('attach ' + self.owner.sid)
        child.attached()
        template = ('{model}/{effort} {context}% '
                    '{chat:C>}{rollout-idle:I>}{rollout-active:A>}')
        with self.owner.config.open('a') as stream:
            stream.write('prompt = ' + template + '\n')
        child.write(b'i/configure\r')
        child.repaint_until(b'configuration reloaded:')
        self.escape(child)
        child.command('history ' + self.owner.sid)
        child.repaint_until(b'host-model/medium 0% I>')
        started = threading.Event()

        def respond(handler, request, sequence):
            started.set()
            self.owner.release.wait(15)
            self.owner.provider.reply(handler,
                self.owner.provider.response_body(sequence, 'prompt-state-answer').encode(),
                close_header=True)

        self.owner.provider.runtime_handler = respond
        self.addCleanup(self.owner.release.set)
        child.write(b'iprompt-state-request\r')
        deadline = time.monotonic() + 5
        while not started.is_set():
            child.read(.02)
            self.assertLess(time.monotonic(), deadline)
        child.repaint_until(b'A>')
        self.owner.release.set()
        child.repaint_until(b'prompt-state-answer')
        child.repaint_until(b'I>')
        self.escape(child)
        child.finish('workspace detach')

    def test_workspace_identity_preserves_the_full_owner_prompt(self):
        from test_vm_mouse import current_rows, mouse, position

        child = self.start('-N', 'full-owner-prompt', rows=24, columns=100)
        child.command('set mouse')
        child.command('attach ' + self.owner.sid)
        child.attached()
        name = 'n' * 240
        template = 'p' * 300 + 'PROMPT-END>'
        child.write(b'i/session name ' + name.encode() + b'\r')
        child.repaint_until(b'session name: ')
        with self.owner.config.open('a') as stream:
            stream.write('prompt = ' + 'p' * 300 +
                         '{chat:C>}{rollout-idle:PROMPT-END>}{rollout-active:A>}\n')
        child.write(b'/configure\r')
        child.repaint_until(b'configuration reloaded:')
        child.repaint_until(b'PROMPT-END>')
        rows = current_rows(child)
        frame = ''.join(rows[y].rstrip() for y in sorted(rows))
        self.assertIn(template, frame)
        self.assertNotIn('[' + name + '] ', frame)
        child.write(b'complete draft')
        self.wait_synced('complete draft')
        child.write(b'\x1b[A')
        self.wait_snapshot(lambda rows:
            rollout(next(iter(rows.values()))['state']['buffers'][0])['cursor'] == 0)
        self.wait_synced('complete draft')
        child.write(b'\x05')
        self.wait_snapshot(lambda rows:
            rollout(next(iter(rows.values()))['state']['buffers'][0])['cursor']
            == len('complete draft'))
        row, column = position(child, 'complete draft')
        mouse(child, row, column)
        mouse(child, row, column, release=True)
        self.wait_snapshot(lambda rows:
            rollout(next(iter(rows.values()))['state']['buffers'][0])['cursor'] == 0)
        child.write(b'X')
        self.wait_synced('Xcomplete draft')
        self.escape(child)
        child.finish('workspace detach')
        self.assertEqual(self.owner_draft()['text'], 'Xcomplete draft')

    def test_prompt_clock_advances_on_submission_and_spinner_animates_without_input(self):
        child = self.start('-N', 'prompt-lifetime', columns=140)
        child.command('attach ' + self.owner.sid)
        child.attached()

        def clock_fields():
            peer = self.owner.view()
            try:
                return peer.until('state')['state']['prompt']['values'][-3:]
            finally:
                peer.close()

        before = clock_fields()
        deadline = time.monotonic() + 1.1
        while time.monotonic() < deadline:
            child.read(.02)
        child.write(b'i/fast on\r')
        child.until(b'Fast mode: ON')
        self.assertNotEqual(clock_fields(), before)
        started = threading.Event()

        def respond(handler, request, sequence):
            started.set()
            self.owner.release.wait(15)
            self.owner.provider.reply(handler,
                self.owner.provider.response_body(sequence, 'animated-answer').encode(),
                close_header=True)

        self.owner.provider.runtime_handler = respond
        self.addCleanup(self.owner.release.set)
        child.write(b'animate prompt\r')
        self.wait_for(started.is_set)
        child.output.clear()
        deadline = time.monotonic() + .8
        while time.monotonic() < deadline:
            child.read(.02)
        visible = bytes(child.output).decode(errors='replace')
        self.assertGreaterEqual(len(set(visible) & set('◴◷◶◵')), 2, visible)
        self.owner.release.set()
        child.repaint_until(b'animated-answer')
        self.escape(child)
        child.finish('workspace detach')

    def test_history_observer_uses_committed_tail_without_control(self):
        child = self.start('-N', 'observed', columns=200)
        child.command('history ' + self.owner.sid)
        child.repaint_until(b'view only; :attach')
        self.owner.status('detached')
        peer = self.owner.view()
        peer.bind()
        request = peer.submit('observer-watermark-marker')
        self.assertEqual(peer.result(request)['status'], 'committed')
        child.repaint_until(b'observer-watermark-marker')
        child.repaint_until(b'view only; :attach')
        child.write(b'gg')
        child.repaint_until(b'; HOLD')
        peer.send(type='detach', generation=peer.generation)
        peer.until('detached')
        peer.close()
        child.command('detach')
        child.repaint_until(b'Session detached')
        child.command('attach')
        child.attached()
        child.write(b'iobserver-controller-draft')
        self.wait_synced('observer-controller-draft')
        child.repaint_until(b'observer-controller-draft')
        self.assertEqual([event['data']['text'] for event in self.inputs()],
                         ['observer-watermark-marker'])
        self.assertEqual(self.owner.identity(), self.owner.owner_identity)
        self.escape(child)
        child.finish('close')
        self.owner.status('detached')

    def test_history_scan_keeps_other_live_pane_refreshing(self):
        # Build a bounded projection fixture with a valid hash chain. Only the
        # separate native owner submits real turns; this stored source is read-only.
        stored = frontend.WorkspaceTests()
        stored.setUp()
        self.addCleanup(stored.doCleanups)
        journal = stored.seed_session('scan-start-marker', legacy=True)
        last = json.loads(journal.read_bytes().splitlines()[-1])
        filler = canonical({'items': [{'kind': 'assistant', 'phase': 'final',
            'text': 'history row with Unicode é界\n' * 6000}],
            'response_id': 'response-placeholder'}).encode()

        def append(stream, packed):
            nonlocal last
            response = f'{last["seq"]:032x}'.encode()
            packed = packed.replace(b'response-placeholder', response)
            started = canonical({'response_id': response.decode()}).encode()
            for kind, data in [('response_started', started), ('response_completed', packed)]:
                event = dict(data='data-placeholder', prev_sha256=last['event_sha256'],
                    seq=last['seq'] + 1, session_id=last['session_id'],
                    time_ms=last['time_ms'] + 1, type=kind, v=2,
                    checkpoint_offset=last['checkpoint_offset'])
                unsigned = canonical(event).encode().replace(b'"data-placeholder"', data, 1)
                event['event_sha256'] = hashlib.sha256(unsigned).hexdigest()
                stream.write(canonical(event).encode().replace(b'"data-placeholder"', data, 1)
                             + b'\n')
                last = event

        with journal.open('ab') as stream:
            while stream.tell() < 128 * 1024 * 1024:
                append(stream, filler)
            append(stream, canonical({'items': [{'kind': 'assistant', 'phase': 'final',
                'text': 'scan-tail-marker'}], 'response_id': 'response-placeholder'}).encode())
        destination = self.root / 'state/sessions' / journal.parent.name
        shutil.copytree(journal.parent, destination)
        journal = destination / journal.name
        before = journal.stat()
        started = threading.Event()
        requests = []

        def respond(handler, request, sequence):
            requests.append(request)
            started.set()
            if not self.owner.release.wait(35):
                return
            text = 'live output row\n' * 20000 + 'live-scan-complete'
            self.owner.provider.reply(handler,
                self.owner.provider.response_body(sequence, text).encode(), close_header=True)

        self.owner.provider.runtime_handler = respond
        self.addCleanup(self.owner.release.set)
        child = self.start('-N', 'scan-live', rows=24, columns=160)
        child.command('attach ' + self.owner.sid)
        child.attached()
        child.write(b'ilive-scan-request\r')
        deadline = time.monotonic() + 5
        while not started.is_set():
            child.read(.01)
            self.assertLess(time.monotonic(), deadline)
        self.escape(child)
        child.command('sp')
        child.command('history ' + journal.parent.name)
        # Opening the 128 MiB source can itself exceed five seconds. The
        # live response must still finish before the concurrent search ends.
        child.repaint_until(b'scan-tail-marker', timeout=15)
        child.write(b'?no-such-scan-marker\r')
        child.repaint_until(b'events; Ctrl-C cancels', timeout=15)
        self.owner.release.set()
        child.repaint_until(b'live-scan-complete', timeout=10)
        self.wait_event('turn_completed')
        self.assertIn(b'Searching', child.output)
        self.assertNotIn(b'No matches', child.output)
        self.assertEqual(len(requests), 1)
        self.assertEqual(len(self.inputs()), 1)
        child.write(b'\x03')
        child.repaint_until(b'Search canceled', timeout=10)
        child.resize(3, 18)
        child.read(.1)
        child.resize(24, 160)
        child.repaint_until(b'live-scan-complete', timeout=10)
        child.repaint_until(b'scan-tail-marker', timeout=15)
        child.finish('qa!')
        after = journal.stat()
        self.assertEqual((after.st_size, after.st_mtime_ns), (before.st_size, before.st_mtime_ns))

    def test_owner_draft_adoption_and_final_edit_flushed_on_close(self):
        self.owner_draft('retained 👩‍💻')
        child = self.start('-N', 'owner-draft')
        child.command('attach ' + self.owner.sid)
        child.attached()
        self.wait_synced('retained 👩‍💻')
        child.repaint_until('retained 👩‍💻'.encode())
        # No autosave pause between the last edit and clean detach.
        child.write(b'A-final\x1b:close\r')
        child.wait_exit()
        self.owner.status('detached')
        self.assertEqual(self.owner_draft()['text'], 'retained 👩‍💻-final')
        saved = next(iter(self.snapshots().values()))['state']
        self.assertEqual(saved['v'], 16)
        self.assertEqual(rollout(saved['buffers'][0])['draft'], 'retained 👩‍💻-final')
        self.assertTrue(saved['windows'][0]['native'])
        self.assertTrue(saved['buffers'][0]['control'])
        self.assertEqual(self.inputs(), [])

    def test_conflicting_workspace_and_owner_edits_preserve_both_choices(self):
        child = self.start('-N', 'conflict')
        child.command('attach ' + self.owner.sid)
        child.attached()
        child.write(b'ibase draft')
        self.wait_synced('base draft')
        self.escape(child)
        child.finish('close')
        path, = (self.root / 'state' / 'workspaces').glob('*/workspace.json')
        for choice in ('owner', 'local'):
            saved = json.loads(path.read_text())
            rollout(saved['state']['buffers'][0])['draft'] = 'local ' + choice
            rollout(saved['state']['buffers'][0])['cursor'] = len('local ' + choice)
            path.write_text(json.dumps(saved))
            self.owner_draft('owner ' + choice)
            resumed = self.start('--resume', 'conflict', expect=b'Workspace restored')
            resumed.repaint_until(b'Draft conflict')
            rows = self.wait_snapshot(lambda rows:
                rollout(next(iter(rows.values()))['state']['buffers'][0]).get('conflict') is not None)
            buffer = rollout(next(iter(rows.values()))['state']['buffers'][0])
            self.assertEqual(buffer['draft'], 'local ' + choice)
            self.assertEqual(buffer['conflict']['text'], 'owner ' + choice)
            resumed.finish('close')
            self.owner.status('detached')
            self.owner_draft('later owner edit')
            previous = json.loads(path.read_text())['activity_ms']
            resumed = self.start('--resume', 'conflict', expect=b'Workspace restored')
            resumed.repaint_until(b'Draft conflict')
            resumed.command('workspace save')
            self.wait_snapshot(lambda rows: next(iter(rows.values()))['activity_ms'] > previous)
            self.assertEqual(rollout(json.loads(path.read_text())['state']['buffers'][0])['conflict']['text'],
                             'owner ' + choice)
            resumed.command('draft ' + choice)
            expected = choice + ' ' + choice
            self.wait_synced(expected)
            resumed.finish('close')
            self.owner.status('detached')
            self.assertEqual(self.owner_draft()['text'], expected)
        self.assertEqual(self.inputs(), [])

    def test_one_sided_offline_edit_and_old_workspace_snapshot(self):
        child = self.start('-N', 'offline')
        child.command('attach ' + self.owner.sid)
        child.attached()
        child.write(b'ione side')
        self.wait_synced('one side')
        self.escape(child)
        child.finish('close')
        path, = (self.root / 'state' / 'workspaces').glob('*/workspace.json')
        saved = json.loads(path.read_text())
        rollout(saved['state']['buffers'][0])['draft'] = 'local offline edit'
        rollout(saved['state']['buffers'][0])['cursor'] = len('local offline edit')
        path.write_text(json.dumps(saved))
        resumed = self.start('--resume', 'offline', expect=b'Workspace restored')
        self.wait_synced('local offline edit')
        resumed.finish('close')
        self.assertEqual(self.owner_draft()['text'], 'local offline edit')
        self.owner_draft('owner changed')
        resumed = self.start('--resume', 'offline', expect=b'Workspace restored')
        self.wait_synced('owner changed')
        resumed.finish('close')
        saved = json.loads(path.read_text())
        saved['state']['v'] = 3
        saved['state'].pop('classic')
        saved['state'].pop('native_input', None)
        # Format 3 stored attachment intent on the semantic connection.
        self.assertTrue(saved['state']['windows'][0]['native'])
        for window in saved['state']['windows']:
            window.pop('native')
            window.get('history', {}).pop('source', None)
            window.get('history', {}).pop('route', None)
        buffer = rollout(saved['state']['buffers'][0])
        owner = saved['state']['buffers'][0]
        saved['state']['buffers'][0] = {
            'session': owner['session'], 'control': True,
            'draft': buffer['draft'], 'cursor': buffer['cursor'], 'pending': buffer['pending']}
        buffer = saved['state']['buffers'][0]
        buffer['draft'], buffer['cursor'] = '', 0
        path.write_text(json.dumps(saved))
        resumed = self.start('--resume', 'offline', expect=b'Workspace restored')
        self.wait_synced('owner changed')
        resumed.finish('close')
        self.assertEqual(self.inputs(), [])

    def restore_offline_conflict(self, name, owner_text):
        child = self.start('-N', name)
        child.command('attach ' + self.owner.sid)
        child.attached()
        child.write(b'ibase draft')
        self.wait_synced('base draft')
        self.escape(child)
        child.finish('close')
        self.owner.status('detached')
        path, = (self.root / 'state' / 'workspaces').glob('*/workspace.json')
        saved = json.loads(path.read_text())
        buffer = rollout(saved['state']['buffers'][0])
        buffer['draft'], buffer['cursor'] = 'local copy', len('local copy')
        path.write_text(json.dumps(saved))
        self.owner_draft(owner_text)
        child = self.start('--resume', name, expect=b'Workspace restored')
        child.repaint_until(b'Draft conflict')
        rows = self.wait_snapshot(lambda rows:
            rollout(next(iter(rows.values()))['state']['buffers'][0])['conflict'] is not None)
        state = next(iter(rows.values()))['state']
        self.assertEqual(rollout(state['buffers'][0])['draft'], 'local copy')
        self.assertEqual(rollout(state['buffers'][0])['conflict']['text'], owner_text)
        return child

    def test_session_force_quit_discards_both_conflicting_drafts(self):
        child = self.restore_offline_conflict('discard-conflict', 'owner copy')
        child.finish('session quit!')
        self.owner.status('stored')
        buffer = rollout(next(iter(self.snapshots().values()))['state']['buffers'][0])
        self.assertEqual(buffer['draft'], '')
        self.assertIsNone(buffer['conflict'])
        self.assertEqual(self.inputs(), [])

    def test_detached_conflict_can_restore_retained_owner_copy(self):
        child = self.restore_offline_conflict('offline-choice', 'retained owner copy')
        child.command('detach')
        child.repaint_until(b'Detached; unresolved draft retained')
        self.owner.status('detached')
        child.command('draft owner')
        self.wait_snapshot(lambda rows:
            rollout(next(iter(rows.values()))['state']['buffers'][0])['draft'] == 'retained owner copy' and
            rollout(next(iter(rows.values()))['state']['buffers'][0])['conflict'] is None)
        child.finish('close')
        self.assertEqual(self.owner_draft()['text'], 'retained owner copy')
        self.assertEqual(self.inputs(), [])

    def test_unacknowledged_edit_survives_frontend_loss(self):
        child = self.start('-N', 'unacknowledged')
        child.command('attach ' + self.owner.sid)
        child.attached()
        child.write(b'iacknowledged')
        self.wait_synced('acknowledged')
        os.kill(self.owner.owner, signal.SIGSTOP)
        try:
            child.write(b'-suffix')
            self.wait_snapshot(lambda rows:
                rollout(next(iter(rows.values()))['state']['buffers'][0])['draft'] == 'acknowledged-suffix')
            child.signal(signal.SIGTERM)
            child.wait_exit()
        finally:
            os.kill(self.owner.owner, signal.SIGCONT)
        self.owner.status('detached')
        resumed = self.start('--resume', 'unacknowledged', expect=b'Workspace restored')
        self.wait_synced('acknowledged-suffix')
        resumed.finish('close')
        self.owner.status('detached')
        self.assertEqual(self.owner_draft()['text'], 'acknowledged-suffix')
        self.assertEqual(self.inputs(), [])

    def test_suspend_flushes_owner_draft_and_reconnects(self):
        child = self.start('-N', 'suspended-draft')
        child.command('attach ' + self.owner.sid)
        child.attached()
        child.write(b'isuspend draft')
        self.escape(child)
        child.write(b'\x1a')
        deadline = time.monotonic() + 5
        while time.monotonic() < deadline and child.state().get('state') != 'stopped':
            child.read()
        self.assertEqual(child.state().get('state'), 'stopped')
        self.owner.status('detached')
        self.assertEqual(self.owner_draft()['text'], 'suspend draft')
        # A different controller may edit while the workspace is suspended.
        self.owner_draft('edited during suspend')
        child.signal(signal.SIGCONT)
        self.wait_synced('edited during suspend')
        child.repaint_until(b'edited during suspend')
        child.finish('close')
        self.assertEqual(self.inputs(), [])

    def test_workspace_switch_flushes_shared_owner_and_preserves_source(self):
        target = self.start('-N', 'destination')
        target.finish()
        child = self.start('-N', 'source')
        child.command('attach ' + self.owner.sid)
        child.attached()
        child.write(b'ifinal source draft\x1b:vsp\r:workspaces\rG\r')
        deadline = time.monotonic() + 5
        while time.monotonic() < deadline:
            child.read()
            rows = frontend.WorkspaceTests.cli(self, '-l').stdout
            if b'\tdestination\topen\t' in rows:
                break
        self.assertIn(b'\tdestination\topen\t', rows)
        # The destination lock is acquired before the source draft is flushed.
        # Restoration acknowledges the completed save and actual switch.
        child.until(b'Workspace restored')
        self.owner.status('detached')
        self.assertEqual(self.owner_draft()['text'], 'final source draft')
        source = next(x for x in self.snapshots().values() if x['name'] == 'source')
        self.assertEqual(rollout(source['state']['buffers'][0])['draft'], 'final source draft')
        self.assertFalse(source['state']['buffers'][0]['control'])
        self.assertTrue(any(window['native'] for window in source['state']['windows']))
        child.finish()
        resumed = self.start('--resume', 'source', expect=b'Workspace restored',
                             rows=24, columns=180)
        resumed.attached()
        self.owner.status('attached')
        resumed.repaint_until(b'final source draft')
        resumed.finish('workspace detach')
        self.owner.status('detached')
        self.assertEqual(self.owner_draft()['text'], 'final source draft')
        self.assertEqual(self.inputs(), [])

    def test_model_none_discards_workspace_input_and_releases_composer(self):
        child = self.start('-N', 'model-none')
        child.command('attach ' + self.owner.sid)
        child.attached()
        child.write(b'i/model none\r')
        child.repaint_until(b'model: none')
        self.wait_snapshot(lambda rows:
            rollout(next(iter(rows.values()))['state']['buffers'][0])['pending'] is None)
        child.write(b'discard workspace input\r')
        child.repaint_until(b'Input discarded: model none')
        self.wait_snapshot(lambda rows:
            rollout(next(iter(rows.values()))['state']['buffers'][0])['pending'] is None and
            rollout(next(iter(rows.values()))['state']['buffers'][0])['draft'] == '')
        self.assertEqual(self.inputs(), [])
        child.write(b'/model host-model\r')
        child.repaint_until(b'model for next turn: fake / host-model')
        child.write(b'new workspace input\r')
        event = self.wait_event('input_received')
        self.assertEqual(event['data']['text'], 'new workspace input')
        self.assertEqual(len(self.inputs()), 1)
        self.escape(child)
        child.finish('workspace detach')

    def test_picker_attach_unicode_paste_submit_and_newer_draft(self):
        child = self.start('-N', 'composing')
        child.until(self.owner.sid[:8].encode())
        child.write(b'G\r')
        child.attached()
        self.owner.status('attached')
        child.write('iAe\u0301'.encode() + b'\x7f')
        child.write(b'\x1b[200~' + '👩‍💻\n:qa\nliteral'.encode() + b'\x1b[201~')
        self.wait_snapshot(lambda rows: rollout(next(iter(rows.values()))['state']['buffers'][0])['draft']
                           == 'A👩‍💻\n:qa\nliteral')
        child.write(b'\rnext-draft')
        event = self.wait_event('input_received')
        self.assertEqual(event['data']['text'], 'A👩‍💻\n:qa\nliteral')
        self.wait_snapshot(lambda rows:
                           rollout(next(iter(rows.values()))['state']['buffers'][0])['pending'] is None and
                           rollout(next(iter(rows.values()))['state']['buffers'][0])['draft'] == 'next-draft')
        self.assertEqual(len(self.inputs()), 1)
        self.escape(child)
        child.command('session quit')
        child.repaint_until(b'Unsent draft')
        self.assertIsNone(child.process.poll())
        child.finish('close')
        self.owner.status('detached')
        resumed = self.start('--resume', 'composing', expect=b'Workspace restored')
        resumed.attached()
        resumed.repaint_until(b'next-draft')
        resumed.command('detach')
        self.owner.status('detached')
        resumed.finish()

    def test_shared_split_controller_close_and_normal_quit(self):
        child = self.start('-N', 'splits')
        child.command('attach ' + self.owner.sid)
        child.attached()
        child.command('vsp')
        child.write(b'ishared-draft')
        self.escape(child)
        child.command('workspace save')
        rows = self.wait_snapshot(lambda rows:
                                  len(next(iter(rows.values()))['state']['windows']) == 2)
        self.assertEqual(len(next(iter(rows.values()))['state']['buffers']), 1)
        child.command('close')
        self.owner.status('attached')
        child.repaint_until(b'shared-draft')
        child.command('attach missing-session')
        child.command('session quit')
        child.repaint_until(b'Unsent draft')
        child.finish('qa!')
        self.owner.status('stored')

    def test_rejected_command_keeps_text_and_recover_never_resubmits(self):
        child = self.start('-N', 'rejection')
        child.command('attach ' + self.owner.sid)
        child.attached()
        # /config is now an ordinary frontend command. Use the same rejected
        # command chain as the real editor's recovery regression instead.
        command = '/fast on; search retained'
        child.write(b'i' + command.encode() + b'\r')
        child.repaint_until(b'/search command separately')
        rows = self.wait_synced(command)
        self.assertIsNone(rollout(next(iter(rows.values()))['state']['buffers'][0])['pending'])
        self.assertEqual(self.inputs(), [])
        self.escape(child)
        child.command('recover')
        child.repaint_until(b'Recovery needs an empty draft')
        rows = self.wait_synced(command)
        self.assertIsNone(rollout(next(iter(rows.values()))['state']['buffers'][0])['pending'])
        self.assertEqual(self.inputs(), [])
        self.assertFalse(any(event['type'] == 'service_tier_changed'
                             for event in self.owner.events()))
        self.assertEqual(self.owner.provider.requests, [])
        child.finish('close')
        self.owner.status('detached')
        self.assertEqual(self.owner_draft()['text'], command)

    def test_saved_unknown_receipt_is_retained_without_resubmission(self):
        child = self.start('-N', 'uncertain')
        child.command('attach ' + self.owner.sid)
        child.attached()
        peer = self.owner.view()
        instance = peer.capabilities['instance']
        child.finish('close')
        path, = (self.root / 'state' / 'workspaces').glob('*/workspace.json')
        saved = json.loads(path.read_text())
        rollout(saved['state']['buffers'][0])['pending'] = {
            'id': uuid.uuid4().hex, 'instance': instance, 'text': 'possibly-admitted-text'}
        path.write_text(json.dumps(saved))
        resumed = self.start('--resume', 'uncertain', expect=b'Workspace restored')
        resumed.repaint_until(b'Submission outcome unknown')
        self.owner.status('attached')
        resumed.attached()
        self.assertEqual(self.inputs(), [])
        resumed.command('sessions quit')
        resumed.repaint_until(b'Unsent draft or unresolved submission')
        resumed.command('recover')
        resumed.repaint_until(b'Submission recovered')
        self.assertEqual(self.inputs(), [])
        resumed.finish('close')

    def test_signal_detaches_preserves_draft_and_idle_emits_no_frames(self):
        child = self.start('-N', 'signal-draft')
        child.command('attach ' + self.owner.sid)
        child.attached()
        child.write(b'idurable-unsent')
        self.wait_snapshot(lambda rows:
                           rollout(next(iter(rows.values()))['state']['buffers'][0])['draft']
                           == 'durable-unsent')
        while child.read(.1):
            pass
        self.assertEqual(child.read(1.2), b'')
        child.signal(signal.SIGTERM)
        child.wait_exit()
        self.owner.status('detached')
        resumed = self.start('--resume', 'signal-draft', expect=b'Workspace restored')
        resumed.attached()
        resumed.repaint_until(b'durable-unsent')
        resumed.finish('close')

    def test_workspace_detach_waits_for_owner_and_preserves_splits(self):
        # Use a narrow viewport where the split prompts can wrap.
        child = self.start('-N', 'detach-workspace', columns=60)
        child.command('attach ' + self.owner.sid)
        child.attached()
        child.command('vsp')
        child.command('sp')
        child.command('workspace save')
        saved = self.wait_snapshot(lambda rows: rows and
            len(next(iter(rows.values()))['state']['windows']) == 3)
        sid, = saved
        windows = saved[sid]['state']['windows']
        self.assertTrue(all(pane['native'] and pane['history']['session'] == self.owner.sid
                            for pane in windows))

        # Prove the focused pane is exchanging drafts, then start the held
        # edit from an acknowledged empty draft.
        child.write(b'ix')
        self.wait_synced('x')
        child.write(b'\x7f')
        self.wait_synced('')
        os.kill(self.owner.owner, signal.SIGSTOP)
        try:
            child.write(b'preserve workspace draft')
            self.escape(child)
            child.write(b':workspace d\t\r')
            child.read(.25)
            self.assertIsNone(child.process.poll())
            self.assertNotIn(b'You can resume this workspace', child.output)
        finally:
            os.kill(self.owner.owner, signal.SIGCONT)
        child.wait_exit()
        self.assertEqual(child.process.returncode, 0)
        self.owner.status('detached')
        self.assertEqual(self.owner_draft()['text'], 'preserve workspace draft')
        rows = self.snapshots()
        self.assertEqual(list(rows), [sid])
        frontend.WorkspaceTests.resume_hint(self, child, sid)
        self.assertEqual(len(rows[sid]['state']['windows']), 3)
        self.assertEqual(rows[sid]['state']['layout'], saved[sid]['state']['layout'])
        resumed = self.start('--resume', sid, expect=b'Workspace restored')
        resumed.attached()
        resumed.repaint_until(b'preserve workspace draft')
        self.assertEqual(self.owner.identity(), self.owner.owner_identity)
        resumed.finish('workspace detach')

    def test_detach_notice_waits_for_owner_acknowledgement(self):
        child = self.start('-N', 'detach-ack', columns=160)
        child.command('attach ' + self.owner.sid)
        child.attached()
        os.kill(self.owner.owner, signal.SIGSTOP)
        try:
            child.write(b'ipreserve before detach')
            self.escape(child)
            child.command('detach')
            child.repaint_until(b'Saving owner draft before detach', timeout=1)
            self.assertNotIn(b'Detached; owner continues', child.output)
        finally:
            os.kill(self.owner.owner, signal.SIGCONT)
        child.repaint_until(b'Detached; owner continues')
        child.repaint_until((':attach ' + self.owner.sid).encode())
        self.owner.status('detached')
        self.assertEqual(self.owner_draft()['text'], 'preserve before detach')
        child.command('attach ' + self.owner.sid)
        child.attached()
        self.owner.status('attached')
        self.assertEqual(self.owner.identity(), self.owner.owner_identity)
        child.finish('close')

    def test_undo_stops_at_submitted_and_adopted_draft_boundaries(self):
        child = self.start('-N', 'undo-boundaries')
        child.command('attach ' + self.owner.sid)
        child.attached()
        child.write(b'iadmitted text\rnext draft')
        self.wait_event('input_received')
        self.wait_snapshot(lambda rows:
            rollout(next(iter(rows.values()))['state']['buffers'][0])['pending'] is None and
            rollout(next(iter(rows.values()))['state']['buffers'][0])['draft'] == 'next draft')
        self.escape(child)
        child.write(b'uu')
        child.command('workspace name after-undo')
        rows = self.wait_snapshot(lambda rows: next(iter(rows.values()))['name'] == 'after-undo')
        self.assertEqual(rollout(next(iter(rows.values()))['state']['buffers'][0])['draft'], '')
        child.write(b'ilocal draft')
        self.escape(child)
        child.command('detach')
        child.repaint_until(b'Detached; owner continues')
        self.owner_draft('remote replacement')
        child.command('attach')
        child.repaint_until(b'Owner draft restored')
        child.attached()
        child.write(b'u')
        child.command('workspace name after-adoption')
        rows = self.wait_snapshot(lambda rows:
                                  next(iter(rows.values()))['name'] == 'after-adoption')
        self.assertEqual(rollout(next(iter(rows.values()))['state']['buffers'][0])['draft'],
                         'remote replacement')
        self.assertEqual(len(self.inputs()), 1)
        child.finish('close')

    def test_receipt_after_frontend_loss_does_not_repeat_prompt(self):
        child = self.start('-N', 'lost-receipt')
        child.command('attach ' + self.owner.sid)
        child.attached()
        child.write(b'iexactly-once-after-reconnect')
        self.wait_synced('exactly-once-after-reconnect')
        os.kill(self.owner.owner, signal.SIGSTOP)
        try:
            child.write(b'\rnewer-text')
            self.wait_snapshot(lambda rows:
                               rollout(next(iter(rows.values()))['state']['buffers'][0])['pending'] and
                               rollout(next(iter(rows.values()))['state']['buffers'][0])['draft']
                               == 'newer-text')
            # Drain the test terminal, let the queued wire request leave, then
            # hold only this disposable frontend before allowing owner admission.
            deadline = time.monotonic() + .2
            while time.monotonic() < deadline:
                child.read(.02)
            child.signal(signal.SIGSTOP)
        finally:
            os.kill(self.owner.owner, signal.SIGCONT)
        self.wait_event('input_received')
        child.signal(signal.SIGTERM)
        child.signal(signal.SIGCONT)
        child.wait_exit()
        self.owner.status('detached')
        resumed = self.start('--resume', 'lost-receipt', expect=b'Workspace restored')
        resumed.repaint_until(b'newer-text')
        self.wait_snapshot(lambda rows:
                           rollout(next(iter(rows.values()))['state']['buffers'][0])['pending'] is None)
        self.assertEqual(rollout(next(iter(self.snapshots().values()))['state']['buffers'][0])['draft'],
                         'newer-text')
        self.assertEqual(len(self.inputs()), 1)
        resumed.finish('close')

    def test_insert_joining_graphemes_keeps_resumable_cursor(self):
        child = self.start('-N', 'clusters')
        child.command('history ' + self.owner.sid)
        child.write('i👩💻'.encode() + b'\x1b[D' + '\u200d'.encode())
        rows = self.wait_snapshot(lambda rows:
                                  rollout(next(iter(rows.values()))['state']['buffers'][0])['draft'] == '👩‍💻')
        self.assertEqual(rollout(next(iter(rows.values()))['state']['buffers'][0])['cursor'], len('👩‍💻'.encode()))
        self.escape(child)
        child.finish('close')
        resumed = self.start('--resume', 'clusters', expect=b'Workspace restored')
        resumed.write(b'A\x7f')
        self.wait_snapshot(lambda rows:
                           rollout(next(iter(rows.values()))['state']['buffers'][0])['draft'] == '')
        self.escape(resumed)
        resumed.finish()

    def test_fast_escape_control_key_leaves_insert_before_workspace_command(self):
        child = self.start('-N', 'escape-redraw')
        child.command('attach ' + self.owner.sid)
        child.attached()
        child.write(b'ipreserve this\x1b\x0c:workspace save\r')
        child.until(b'Workspace saved')
        self.wait_snapshot(lambda rows:
            rollout(next(iter(rows.values()))['state']['buffers'][0])['draft'] ==
            'preserve this')
        self.assertEqual(self.inputs(), [])
        child.finish('close')
        self.owner.status('detached')

    def test_fast_escape_colon_leaves_insert_without_submitting(self):
        child = self.start('-N', 'fast-escape')
        child.command('attach ' + self.owner.sid)
        child.attached()
        child.write(b'ipreserve this\x1b:workspace save\r')
        self.wait_snapshot(lambda rows:
                           rollout(next(iter(rows.values()))['state']['buffers'][0])['draft']
                           == 'preserve this')
        self.assertEqual(self.inputs(), [])
        child.finish('close')
        self.owner.status('detached')


if __name__ == '__main__':
    unittest.main()
