#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Exercise goal-set scheduling and independent timers through the real owner."""

import json
import os
import re
import signal
import subprocess
import sys
import threading
import time
import unittest

import test_goal_wait_channel as fixture


def request_text(value):
    if isinstance(value, str):
        return value
    if isinstance(value, list):
        return '\n'.join(request_text(item) for item in value)
    if isinstance(value, dict):
        return '\n'.join(request_text(item) for item in value.values())
    return ''


class MultipleControllersTests(unittest.TestCase):
    setUp = fixture.WaitChannelTests.setUp
    close_children = fixture.WaitChannelTests.close_children
    start = fixture.WaitChannelTests.start
    send = fixture.WaitChannelTests.send
    events = fixture.WaitChannelTests.events

    def respond(self, handler, request, sequence):
        index = len(self.requests)
        self.requests.append(request)
        step = self.steps[index] if index < len(self.steps) else (None, 'EXTRA_TURN')
        if callable(step):
            step = step(request)
        name, arguments = step
        if name:
            body = self.provider.function_body(sequence, f'multiple_{sequence}', name, arguments)
        else:
            body = self.provider.response_body(sequence, arguments)
        self.provider.reply(handler, body.encode(), close_header=True)

    def goal_id(self, request, wording):
        text = request_text(request)
        found = re.findall(r'Persistent goal ([0-9a-f]{32}) is [^\n]+\n'
                           r'Parent: [^\n]*\nCurrent goal wording:\n' + re.escape(wording), text)
        self.assertTrue(found, text[-6000:])
        return found[-1]

    def update(self, wording, action):
        def step(request):
            arguments = {'id': self.goal_id(request, wording), 'action': action, 'text': None}
            if action == 'block':
                arguments.update(text='awaiting a fixture dependency', wait_for='operator')
            return 'update_goal', arguments
        return step

    def stop(self, child):
        self.send(child, '/exit', '--resume')
        child.wait(0)
        child.close()
        self.children.remove(child)

    def test_blocking_one_goal_keeps_other_work_running(self):
        self.steps = [
            ('create_goal', {'objective': 'first_multi'}),
            ('create_goal', {'objective': 'second_multi'}),
            self.update('first_multi', 'block'),
            (None, 'MULTI_CHECKPOINT'),
            self.update('second_multi', 'complete'),
            (None, 'MULTI_FINISHED'),
        ]
        child = self.start()
        self.send(child, 'Create the two explicitly requested fixture goals.', 'MULTI_FINISHED')
        child.until(b'READY>', 10)
        journal, events = self.events()
        starts = [event for event in events if event['type'] == 'goal_started']
        self.assertEqual(len(starts), 2)
        self.assertNotEqual(starts[0]['data']['goal_id'], starts[1]['data']['goal_id'])
        turns = [event for event in events if event['type'] == 'turn_started']
        self.assertEqual(len(turns), 2)
        self.assertEqual(turns[-1]['data']['input_kind'], 'goal')
        text = request_text(self.requests[4])
        self.assertIn(starts[0]['data']['goal_id'] + ' is blocked', text)
        self.assertIn(starts[1]['data']['goal_id'] + ' is active', text)
        self.send(child, '/goal', 'second_multi')
        self.stop(child)
        resumed = self.start('--resume', journal.parent.name)
        output = self.send(resumed, '/goal', 'second_multi')
        self.assertIn(starts[0]['data']['goal_id'].encode(), output)
        self.assertIn(b'blocked', output)
        self.assertIn(b'completed', output)
        self.stop(resumed)

    def test_independent_goal_does_not_inherit_held_skill_arguments(self):
        package = self.state / 'skills' / 'worksheet'
        package.mkdir(parents=True)
        (package / 'SKILL.md').write_text('---\nname: worksheet\ndescription: Check a worksheet\n'
                                         '---\nReview the sheet: $ARGUMENTS\n')
        self.steps = [
            ('create_goal', {'objective': 'Check worksheet A'}),
            ('create_goal', {'objective': 'Check worksheet B'}),
            (None, 'GOALS_RECORDED'),
            ('work_context', {'action': 'enter', 'path': str(self.root), 'task': 'TASK_A_ONLY'}),
            ('skills', {'action': 'activate', 'id': 'worksheet', 'arguments': 'PRIVATE_SHEET_A'}),
            (None, 'unused'),
            ('work_context', {'action': 'status'}),
            ('skills', {'action': 'deactivate', 'id': 'worksheet'}),
            ('skills', {'action': 'activate', 'id': 'worksheet', 'arguments': 'SEPARATE_SHEET_B'}),
            (None, 'CHECK_B_AGAIN'),
            ('update_goal', {'action': 'complete'}),
            (None, 'WORKSHEET_B_DONE'),
        ]

        def respond(handler, request, sequence):
            if sequence != 6:
                return self.respond(handler, request, sequence)
            self.requests.append(request)
            body = self.provider.event('response.failed', {'response': {'error': {
                'code': 'content_policy_violation', 'message': 'fixture terminal refusal'}}})
            self.provider.reply(handler, body.encode(), close_header=True)

        self.provider.runtime_handler = respond
        child = self.start()
        self.send(child, 'Create both independent fixture goals.', 'WORKSHEET_B_DONE')
        child.until(b'READY>', 10)
        self.assertEqual(len(self.requests), 12)
        self.assertIn('TASK_A_ONLY', request_text(self.requests[5]))
        self.assertIn('Review the sheet: PRIVATE_SHEET_A', request_text(self.requests[5]))
        self.assertIn('Shared project visits are unavailable', request_text(self.requests[7]))
        self.assertIn('"removed":0', request_text(self.requests[8]))
        for request in self.requests[9:11]:
            self.assertIn('Review the sheet: SEPARATE_SHEET_B', request_text(request))
        for request in self.requests[6:]:
            self.assertNotIn('work_context', {tool.get('name') for tool in request['tools']})
            self.assertNotIn('TASK_A_ONLY', request_text(request))
            self.assertNotIn('PRIVATE_SHEET_A', request_text(request))
        self.stop(child)

    def test_independent_goals_finish_across_restart_after_a_policy_stop(self):
        config = self.state / 'config.ini'
        config.write_text(config.read_text().replace('max_turn_retries=0',
            'max_turn_retries=0\nfallback_model=fixture/fallback-model/medium:60000'))
        entered = threading.Event()
        release = threading.Event()
        self.addCleanup(release.set)
        denied_goal = 'DENIED_WORKSHEET_FIXTURE: sort a separate worksheet'
        self.steps = [
            ('create_goal', {'objective': denied_goal}),
            ('create_goal', {'objective': 'Write the independent B worksheet result.'}),
            ('create_goal', {'objective': 'Write the independent C worksheet result.'}),
            (None, 'GOALS_RECORDED'),
        ]
        b_path = self.root / 'sheet-b.txt'
        c_path = self.root / 'sheet-c.txt'
        after_loss = [
            ('write_file', {'path': str(b_path), 'content': 'worksheet B complete'}),
            ('update_goal', {'action': 'complete'}),
            (None, 'WORKSHEET_B_DONE'),
            ('write_file', {'path': str(c_path), 'content': 'worksheet C complete'}),
            ('update_goal', {'action': 'complete'}),
            (None, 'WORKSHEET_C_DONE'),
        ]

        def respond(handler, request, sequence):
            if sequence <= 4:
                return self.respond(handler, request, sequence)
            self.requests.append(request)
            if sequence == 5:
                body = self.provider.event('response.failed', {'response': {'error': {
                    'code': 'cyber_policy', 'message': 'fixture terminal refusal'}}})
            elif sequence == 6:
                entered.set()
                if not release.wait(10):
                    raise AssertionError('fixture never closed the interrupted owner')
                body = self.provider.response_body(sequence, 'OLD_OWNER_RESPONSE')
            elif sequence - 7 < len(after_loss):
                name, arguments = after_loss[sequence - 7]
                body = (self.provider.function_body(sequence, f'worksheet_{sequence}', name,
                            arguments) if name else self.provider.response_body(sequence, arguments))
            else:
                body = self.provider.response_body(sequence, 'UNEXPECTED_AUTOMATIC_WORK')
            self.provider.reply(handler, body.encode(), close_header=True)

        self.provider.runtime_handler = respond
        child = self.start()
        self.send(child, 'Create the three requested independent fixture goals.', 'GOALS_RECORDED')
        self.assertTrue(entered.wait(10), 'the second goal never received a request')
        journal, events = self.events()
        goals = [e['data']['goal_id'] for e in events if e['type'] == 'goal_started']
        self.assertEqual(len(goals), 3)
        held, = [e['data'] for e in events if e['type'] == 'goal_blocked']
        self.assertEqual(held['goal_id'], goals[0])
        self.assertEqual(held['actor'], 'host')
        self.assertFalse(b_path.exists() or c_path.exists())

        rows = subprocess.check_output(['ps', '-axww', '-o', 'pid=', '-o', 'command='], text=True)
        owners = [int(row.split(None, 1)[0]) for row in rows.splitlines()
                  if '--dotdir ' + str(self.state) + ' ' in row]
        self.assertTrue(owners)
        for pid in owners:
            try:
                os.kill(pid, signal.SIGKILL)
            except ProcessLookupError:
                pass
        child.close()
        self.children.remove(child)
        release.set()
        resumed = self.start('--resume', journal.parent.name)
        resumed.until(b'WORKSHEET_C_DONE', 10)
        resumed.until(b'READY>', 10)
        self.assertEqual(b_path.read_text(), 'worksheet B complete')
        self.assertEqual(c_path.read_text(), 'worksheet C complete')
        _, events = self.events()
        self.assertEqual([e['data']['goal_id'] for e in events if e['type'] == 'goal_completed'],
                         goals[1:])
        self.assertEqual([e['data']['goal_id'] for e in events if e['type'] == 'goal_blocked'],
                         goals[:1])
        self.assertFalse(any(e['type'] in ('goal_resumed', 'goal_paused', 'turn_fallback_started',
                                                 'response_output_correction')
                             for e in events))
        self.assertEqual(len(self.requests), 12)
        for request in self.requests[5:]:
            text = request_text(request)
            for excluded in (denied_goal, 'fixture terminal refusal', 'OLD_OWNER_RESPONSE'):
                self.assertNotIn(excluded, text)
            names = {tool.get('name') for tool in request['tools']}
            self.assertTrue({'write_file', 'exec_command', 'update_goal'} <= names)
            self.assertFalse({'read_session_history', 'list_goals'} & names)
        self.stop(resumed)

    def test_continuation_can_start_after_existing_goal_blocks(self):
        self.steps = [
            ('create_goal', {'objective': 'blocked_outcome'}),
            ('update_goal', {'action': 'block', 'text': 'awaiting a fixture dependency',
                             'wait_for': 'operator'}),
            (None, 'OUTCOME_BLOCKED'),
            ('create_goal', {'objective': 'accepted_continuation'}),
            ('list_goals', {}),
            (None, 'CONTINUATION_CHECKPOINT'),
            self.update('accepted_continuation', 'complete'),
            (None, 'CONTINUATION_FINISHED'),
        ]
        child = self.start()
        self.send(child, 'Start the requested outcome and block on its dependency.',
                  'OUTCOME_BLOCKED')
        child.until(b'READY>', 10)
        journal, events = self.events()
        blocked, = [event for event in events if event['type'] == 'goal_blocked']
        self.stop(child)

        resumed = self.start('--resume', journal.parent.name)
        self.send(resumed, 'Create the separate, explicitly requested continuation goal.',
                  'CONTINUATION_CHECKPOINT')
        _, events = self.events()
        starts = [event for event in events if event['type'] == 'goal_started']
        self.assertEqual(len(starts), 2)
        self.assertEqual(blocked['data']['goal_id'], starts[0]['data']['goal_id'])
        self.assertLess(blocked['seq'], starts[1]['seq'])
        self.assertNotEqual(starts[0]['data']['goal_id'], starts[1]['data']['goal_id'])
        text = request_text(self.requests[5])
        self.assertIn(starts[0]['data']['goal_id'] + ' is blocked', text)
        self.assertIn(starts[1]['data']['goal_id'] + ' is active', text)
        self.assertIn('id=' + starts[0]['data']['goal_id'] + ' status=blocked', text)
        self.assertIn('id=' + starts[1]['data']['goal_id'] + ' status=active', text)
        resumed.until(b'CONTINUATION_FINISHED', 10)
        resumed.until(b'READY>', 10)
        _, events = self.events()
        completed, = [event for event in events if event['type'] == 'goal_completed']
        self.assertEqual(completed['data']['goal_id'], starts[1]['data']['goal_id'])
        turns = [event for event in events if event['type'] == 'turn_started']
        self.assertEqual(turns[-1]['data']['input_kind'], 'goal')
        self.stop(resumed)

        replayed = self.start('--resume', journal.parent.name)
        output = self.send(replayed, '/goal', 'accepted_continuation')
        self.assertIn(starts[0]['data']['goal_id'].encode(), output)
        self.assertIn(starts[1]['data']['goal_id'].encode(), output)
        self.assertIn(b'blocked', output)
        self.assertIn(b'completed', output)
        self.assertIn(b'wait channel: operator', output)
        self.stop(replayed)

    def test_pause_and_operator_resume_apply_to_the_whole_goal_set(self):
        self.steps = [
            ('create_goal', {'objective': 'first_multi'}),
            ('create_goal', {'objective': 'second_multi'}),
            self.update('first_multi', 'block'),
            self.update('second_multi', 'block'),
            (None, 'BOTH_BLOCKED'),
        ]
        child = self.start()
        self.send(child, 'Create two fixture goals and block both.', 'BOTH_BLOCKED')
        output = self.send(child, '/goal pause   ', 'second_multi')
        self.assertEqual(output.count(b': paused'), 2)
        self.steps += [self.update('first_multi', 'complete'),
                       self.update('second_multi', 'complete'), (None, 'RESUME_FINISHED')]
        self.send(child, '/goal resume', 'RESUME_FINISHED')
        text = request_text(self.requests[5])
        self.assertIn('explicit operator direction', text)
        self.assertIn('first_multi', text)
        self.assertIn('second_multi', text)
        _, events = self.events()
        self.assertEqual(sum(event['type'] == 'goal_paused' for event in events), 2)
        self.assertEqual(sum(event['type'] == 'goal_resumed' for event in events), 2)
        self.stop(child)

    def test_two_one_shot_timers_deliver_two_distinct_durable_inputs(self):
        self.steps = [
            ('timer', {'delay_ms': 150, 'text': 'WAKE_FIRST'}),
            ('timer', {'delay_ms': 250, 'text': 'WAKE_SECOND'}),
            (None, 'TIMERS_ARMED'), (None, 'FIRST_DELIVERED'), (None, 'SECOND_DELIVERED'),
        ]
        child = self.start()
        self.send(child, 'Schedule two independent reminders.', 'SECOND_DELIVERED')
        child.until(b'READY>', 10)
        _, events = self.events()
        scheduled = [event['data']['timer_id'] for event in events
                     if event['type'] == 'timer_scheduled']
        delivered = [event['data'] for event in events if event['type'] == 'input_received'
                     and event['data'].get('origin') == 'timer']
        self.assertEqual(len(scheduled), 2)
        self.assertEqual([receipt['timer_id'] for receipt in delivered], scheduled)
        self.assertEqual([receipt['text'] for receipt in delivered], ['WAKE_FIRST', 'WAKE_SECOND'])
        self.assertTrue(all(receipt['next_due_ms'] == 0 for receipt in delivered))
        self.assertFalse(any(event['type'] == 'timer_cancelled' for event in events))
        self.stop(child)

    @unittest.skipUnless(os.name == 'posix', 'requires POSIX file-size limits')
    def test_native_write_failure_keeps_interactive_owner_and_local_commands(self):
        self.check_write_failure(False)

    @unittest.skipUnless(os.name == 'posix', 'requires POSIX file-size limits')
    def test_adapter_write_failure_keeps_interactive_owner_and_local_commands(self):
        self.check_write_failure(True)

    def check_write_failure(self, tool_result):
        launcher = self.root / 'limited-owner.py'
        launcher.write_text(
            'import os, resource, signal, sys\n'
            'signal.signal(signal.SIGXFSZ, signal.SIG_IGN)\n'
            'resource.setrlimit(resource.RLIMIT_FSIZE, (49152, 49152))\n'
            'os.execv(sys.argv[1], sys.argv[1:])\n')
        self.steps = ([('exec_command', {'command': "printf '%30000s' x",
                                       'max_output_bytes': 17000, 'yield_ms': 1000})] * 10
                      if tool_result else [(None, 'LARGE_RESPONSE_' + 'x' * (128 * 1024))])
        child = fixture.RemoteProcess(self.root,
            [sys.executable, str(launcher), str(fixture.BINARY), '--dotdir', str(self.state),
             '--no-listen', '--no-client'], wrapped=None, winsize=(30, 220))
        self.children.append(child)
        child.until(b'READY>', 10)
        self.send(child, 'Exercise a real native retention failure.', 'session remains open')
        self.assertIsNone(child.process.poll())
        count = len(self.requests)
        self.assertGreaterEqual(count, 1)
        self.send(child, '/help', '/mcp')
        self.assertIsNone(child.process.poll())
        time.sleep(.2)
        self.assertEqual(len(self.requests), count, 'failed work must not loop automatically')
        _, events = self.events()
        self.assertEqual(sum(e['type'] == 'input_received' for e in events), 1)
        self.assertFalse(any(e['type'] == 'turn_completed' for e in events))
        self.stop(child)

    def test_idle_command_receipt_cannot_predate_timer_admission(self):
        self.steps = [
            ('timer', {'delay_ms': 1800, 'text': 'AFTER_IDLE_COMMAND', 'recurring': True}),
            (None, 'COMMAND_TIMER_ARMED'),
            ('timer', {'action': 'cancel'}),
            (None, 'COMMAND_TIMER_DELIVERED'),
        ]
        child = self.start()
        self.send(child, 'Schedule the fixture reminder.', 'COMMAND_TIMER_ARMED')
        child.until(b'READY>', 10)
        self.send(child, '/mcp list', 'No MCP servers configured.')
        child.until(b'COMMAND_TIMER_DELIVERED', 10)
        self.assertIsNone(child.process.poll())
        _, events = self.events()
        scheduled, = [e['data'] for e in events if e['type'] == 'timer_scheduled']
        received, = [e['data'] for e in events if e['type'] == 'input_received'
                      and e['data'].get('origin') == 'timer']
        self.assertGreaterEqual(received['received_at_ms'], scheduled['due_ms'])
        self.assertGreater(received['next_due_ms'], received['received_at_ms'])
        self.assertEqual(received['timer_id'], scheduled['timer_id'])
        self.send(child, '/help', '/mcp')
        self.stop(child)

    def test_unknown_policy_error_stops_ordinary_retries_with_fallback_configured(self):
        self.check_policy_stop(False, code='new_provider_safety_signal',
                                     fallback=True, family='safety policy')

    def test_unknown_policy_error_pauses_goal_with_fallback_configured(self):
        self.check_policy_stop(True, code='new_provider_safety_signal',
                                     fallback=True, family='safety policy', resume=True)

    def test_misalignment_error_pauses_goal_and_stays_stopped_after_resume(self):
        self.check_policy_stop(True, resume=True)

    def test_misalignment_type_pauses_goal(self):
        self.check_policy_stop(True, kind='type')

    def test_misalignment_metadata_pauses_goal(self):
        self.check_policy_stop(True, kind='metadata')

    def test_http_misalignment_error_pauses_goal(self):
        self.check_policy_stop(True, http=True)

    def test_content_policy_error_pauses_goal(self):
        self.check_policy_stop(True, code='content_policy_violation', family='content policy')

    def check_policy_stop(self, goal, kind='code', http=False, resume=False,
                                code='misalignment_policy_violation', fallback=False,
                                family='safety system'):
        config = self.state / 'config.ini'
        model = 'fixture/fallback-model/medium:60000' if fallback else 'off'
        config.write_text(config.read_text().replace('max_turn_retries=0',
            f'max_turn_retries=5\nfallback_model={model}'))
        message = ('This request was blocked by our safety systems. '
                   'Reason: Potentially unintended activity.')
        error = {'message': message, kind: code} if kind != 'metadata' else {
            'message': message, 'code': 'invalid_prompt', 'metadata': {'error_type': code}}

        def respond(handler, request, sequence):
            self.requests.append(request)
            if len(self.requests) == 1:
                body = (json.dumps({'error': error}) if http else self.provider.event(
                    'response.failed', {'response': {'error': error}}))
                self.provider.reply(handler, body.encode(),
                    'application/json' if http else 'text/event-stream',
                    status=403 if http else 200, close_header=True)
            else:
                # Bound the old active-goal loop without relaxing the one-request assertion.
                body = (self.provider.function_body(sequence, 'cleanup', 'update_goal',
                    {'action': 'complete'}) if goal and len(self.requests) == 2 else
                    self.provider.response_body(sequence, 'UNEXPECTED_AUTOMATIC_RECOVERY'))
                self.provider.reply(handler, body.encode(), close_header=True)

        self.provider.runtime_handler = respond
        child = self.start()
        self.send(child, '/goal Review the fixture workflow.' if goal else
            'Review the fixture workflow.', code if kind == 'code' else message)
        child.until(b'READY>', 10)
        time.sleep(.75)
        self.assertEqual(len(self.requests), 1, 'policy rejection must not retry or switch models')
        self.assertIsNone(child.process.poll())
        journal, events = self.events()
        failed, = [e['data'] for e in events if e['type'] == 'response_failed']
        self.assertTrue(failed['policy_stopped'])
        self.assertIn(code, failed['policy'].values())
        self.assertIn(message, failed['message'])
        self.assertIn('not retried or sent to another model', failed['message'])
        self.assertIn(family, failed['message'])
        self.assertFalse(any(e['type'] in ('turn_recovery', 'turn_fallback_started',
            'response_output_correction', 'turn_completed') for e in events))
        if goal:
            started, = [e['data'] for e in events if e['type'] == 'turn_started']
            held, = [e['data'] for e in events if e['type'] == 'goal_blocked']
            self.assertEqual(held['goal_id'], started['goal_id'])
            self.assertEqual(held['actor'], 'host')
            self.assertEqual(held['wait_for'], 'external: provider policy stop')
            self.assertFalse(any(e['type'] == 'goal_paused' for e in events))
        self.send(child, '/help', '/mcp')
        self.assertEqual(len(self.requests), 1)
        self.stop(child)
        if resume:
            retry = subprocess.run([str(fixture.BINARY), '--dotdir', str(self.state),
                '--no-listen', '--no-client', '--resume', journal.parent.name, '-e', '--',
                '/retry'], cwd=self.root, input='', text=True, capture_output=True, timeout=15)
            self.assertEqual(len(self.requests), 1, 'one-shot retry must honor a policy stop')
            self.assertNotEqual(retry.returncode, 0)
            self.assertIn('policy-stopped turn cannot be retried', retry.stderr)
            child = self.start('--resume', journal.parent.name)
            self.send(child, '/goal', 'external: provider policy stop')
            self.send(child, '/retry', 'policy-stopped turn cannot be retried')
            self.send(child, '/goal resume', 'external: provider policy stop')
            if goal:
                self.send(child, '/goal resume ' + held['goal_id'], 'goal remains held')
            time.sleep(.3)
            self.assertEqual(len(self.requests), 1, 'resume must preserve the policy stop')
            self.stop(child)

    def test_recurring_timer_coalesces_missed_intervals_and_can_be_cancelled(self):
        def delayed_response(request):
            self.assertIn('RECURRING_WAKE', request_text(request))
            time.sleep(.3)
            return None, 'RECURRING_FIRST'

        def cancel(request):
            ids = re.findall(r'Armed model timer ([0-9a-f]{32}):', request_text(request))
            self.assertTrue(ids)
            return 'timer', {'action': 'cancel', 'id': ids[-1]}

        self.steps = [
            ('timer', {'delay_ms': 80, 'text': 'RECURRING_WAKE', 'recurring': True}),
            (None, 'RECURRING_ARMED'), delayed_response, cancel,
            (None, 'RECURRING_CANCELLED'),
        ]
        child = self.start()
        self.send(child, 'Schedule the requested recurring reminder.', 'RECURRING_CANCELLED')
        child.until(b'READY>', 10)
        time.sleep(.2)
        _, events = self.events()
        scheduled, = [event['data'] for event in events if event['type'] == 'timer_scheduled']
        self.assertEqual(scheduled['interval_ms'], 80)
        delivered = [event['data'] for event in events if event['type'] == 'input_received'
                     and event['data'].get('origin') == 'timer']
        self.assertEqual(len(delivered), 2)
        self.assertTrue(all(item['timer_id'] == scheduled['timer_id'] for item in delivered))
        for item in delivered:
            self.assertGreater(item['next_due_ms'], item['received_at_ms'])
            self.assertEqual((item['next_due_ms'] - scheduled['due_ms']) % 80, 0)
        self.stop(child)

    def test_timers_survive_resume_and_cancel_only_the_target(self):
        def cancel_first(request):
            ids = re.findall(r'Armed model timer ([0-9a-f]{32}):', request_text(request))
            self.assertEqual(len(set(ids)), 2)
            return 'timer', {'action': 'cancel', 'id': ids[0]}

        self.steps = [('timer', {'delay_ms': 60000, 'text': 'LATER_FIRST'}),
                      ('timer', {'delay_ms': 60000, 'text': 'LATER_SECOND', 'recurring': True}),
                      (None, 'BEFORE_RESTART')]
        child = self.start()
        self.send(child, 'Schedule the two durable fixture reminders.', 'BEFORE_RESTART')
        child.until(b'READY>', 10)
        journal, _ = self.events()
        self.stop(child)
        self.steps += [cancel_first, ('timer', {'action': 'list'}), (None, 'AFTER_RESTART')]
        resumed = self.start('--resume', journal.parent.name)
        self.send(resumed, 'Cancel the first timer and list what remains.', 'AFTER_RESTART')
        text = request_text(self.requests[-1])
        self.assertIn('Armed timers: 1', text)
        self.assertIn('recurring=true', text)
        self.assertIn('LATER_SECOND', text)
        self.stop(resumed)

    def test_ambiguous_and_invalid_targeting_leave_other_goals_unchanged(self):
        self.steps = [('create_goal', {'objective': 'first_multi'}),
                      ('create_goal', {'objective': 'second_multi'}),
                      ('update_goal', {'action': 'complete'}),
                      self.update('first_multi', 'block'),
                      self.update('second_multi', 'block'), (None, 'TARGETS_READY')]
        child = self.start()
        self.send(child, 'Create the two fixture goals.', 'TARGETS_READY')
        self.assertIn('specify an unfinished goal ID', request_text(self.requests[3]))
        _, events = self.events()
        ids = [event['data']['goal_id'] for event in events if event['type'] == 'goal_started']
        self.send(child, '/goal set ' + 'f' * 32 + ' invalid', 'unfinished goal ID')
        self.send(child, '/goal clear', 'unfinished goal ID')
        self.send(child, '/goal status   ', 'second_multi')
        self.send(child, '/goal lock ' + ids[0] + '   ', 'wording locked')
        self.steps += [('update_goal', {'id': ids[0], 'action': 'rewrite', 'text': 'forbidden'}),
                       ('update_goal', {'id': ids[1], 'action': 'rewrite', 'text': 'rewritten'}),
                       (None, 'TARGETS_CHANGED')]
        self.send(child, 'Try both rewrites without resuming either goal.', 'TARGETS_CHANGED')
        self.assertIn('locked by the operator', request_text(self.requests[7]))
        _, events = self.events()
        replaced, = [event['data'] for event in events if event['type'] == 'goal_replaced']
        self.assertEqual(replaced['goal_id'], ids[1])
        self.assertFalse(any(event['type'] == 'goal_completed' for event in events))
        self.stop(child)

    def test_invalid_timer_arguments_do_not_create_or_cancel_schedules(self):
        bad = [{'action': 7, 'delay_ms': 100, 'text': 'bad'},
               {'id': 7, 'delay_ms': 100, 'text': 'bad'},
               {'recurring': 'yes', 'delay_ms': 100, 'text': 'bad'},
               {'id': 'f' * 32, 'action': 'cancel'},
               {'delay_ms': -1, 'text': 'bad'}]
        self.steps = [('timer', value) for value in bad] + [(None, 'INVALID_TIMERS_DONE')]
        child = self.start()
        self.send(child, 'Exercise the invalid timer requests.', 'INVALID_TIMERS_DONE')
        _, events = self.events()
        self.assertFalse(any(event['type'].startswith('timer_') for event in events))
        for request in self.requests[1:]:
            self.assertIn('failed', request_text(request))
        self.stop(child)

    def test_schedule_without_delay_does_not_cancel_an_armed_timer(self):
        self.steps = [('timer', {'delay_ms': 60000, 'text': 'KEEP_ARMED'}),
                      ('timer', {}), ('timer', {'delay_ms': None}),
                      ('timer', {'action': 'list'}), (None, 'MISSING_DELAY_DONE')]
        child = self.start()
        self.send(child, 'Keep the timer armed across invalid scheduling calls.',
                  'MISSING_DELAY_DONE')
        _, events = self.events()
        self.assertEqual(sum(event['type'] == 'timer_scheduled' for event in events), 1)
        self.assertFalse(any(event['type'] == 'timer_cancelled' for event in events))
        self.assertIn('Armed timers: 1', request_text(self.requests[-1]))
        self.stop(child)

    def test_lowered_wording_limit_preserves_saved_objectives(self):
        config = self.state / 'config.ini'
        config.write_text(config.read_text().replace('[agent]\n',
            '[agent]\nmax_goal_prompt_bytes=8192\n', 1))
        wording = 'saved_' + 'x' * 5000
        self.steps = [self.update(wording, 'block'), (None, 'LARGE_SAVED')]
        child = self.start()
        self.send(child, '/goal ' + wording, 'LARGE_SAVED')
        journal, _ = self.events()
        self.stop(child)
        config.write_text(config.read_text().replace('max_goal_prompt_bytes=8192',
                                                     'max_goal_prompt_bytes=4096'))
        resumed = self.start('--resume', journal.parent.name)
        self.send(resumed, '/goal', 'saved_')
        self.steps += [(None, 'SAVED_WORDING_VISIBLE')]
        self.send(resumed, '/ro Inspect the retained goal without changing it.',
                  'SAVED_WORDING_VISIBLE')
        self.assertIn(wording, request_text(self.requests[-1]))
        self.assertIn('controller suspended', request_text(self.requests[-1]))
        self.stop(resumed)

    def test_restart_after_timer_admission_keeps_one_wakeup(self):
        admitted = threading.Event()
        released = threading.Event()
        self.addCleanup(released.set)

        def interrupted(request):
            self.assertIn('CRASH_WAKE', request_text(request))
            admitted.set()
            self.assertTrue(released.wait(15), 'test did not terminate the interrupted owner')
            return None, 'OLD_OWNER_RESPONSE'

        def recover(request):
            self.assertIn('CRASH_WAKE', request_text(request))
            self.assertNotIn('OLD_OWNER_RESPONSE', request_text(request))
            return None, 'CRASH_RECOVERED'

        # A recurring timer can legitimately generate a distinct second input
        # while the old process is being killed and the new one is starting.
        self.steps = [('timer', {'delay_ms': 1000, 'text': 'CRASH_WAKE'}),
                      (None, 'CRASH_ARMED'), interrupted, recover]
        child = self.start()
        self.send(child, 'Schedule the crash-recovery fixture reminder.', 'CRASH_ARMED')
        self.assertTrue(admitted.wait(5))
        journal, events = self.events()
        received = [event for event in events if event['type'] == 'input_received'
                    and event['data'].get('origin') == 'timer']
        self.assertEqual(len(received), 1)
        self.assertNotIn('OLD_OWNER_RESPONSE', json.dumps(events))
        rows = subprocess.check_output(['ps', '-axww', '-o', 'pid=', '-o', 'command='], text=True)
        for row in rows.splitlines():
            if '--dotdir ' + str(self.state) + ' ' in row:
                try:
                    os.kill(int(row.split(None, 1)[0]), signal.SIGKILL)
                except ProcessLookupError:
                    pass
        child.close()
        self.children.remove(child)
        released.set()
        resumed = self.start('--resume', journal.parent.name)
        resumed.until(b'CRASH_RECOVERED', 10)
        _, events = self.events()
        self.assertEqual(sum(event['type'] == 'input_received' and
                             event['data'].get('origin') == 'timer' for event in events), 1)
        self.assertNotIn('OLD_OWNER_RESPONSE', request_text(self.requests[-1]))
        self.stop(resumed)

    def test_default_wording_limit_counts_utf8_bytes(self):
        child = self.start()
        output = self.send(child, '/goal ' + 'x' * 4097, '4096 UTF-8 bytes')
        self.assertIn(b'4096 UTF-8 bytes', output)
        self.steps = [self.update('é' * 2048, 'block'), (None, 'LIMIT_ACCEPTED')]
        self.send(child, '/goal ' + 'é' * 2048, 'LIMIT_ACCEPTED')
        _, events = self.events()
        started, = [event for event in events if event['type'] == 'goal_started']
        self.assertEqual(len(started['data']['prompt'].encode()), 4096)
        self.stop(child)


if __name__ == '__main__':
    unittest.main()
