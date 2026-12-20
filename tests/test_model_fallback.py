#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Configured fallback through real HTTP, owner journal and shared prompt state."""

import json
import os
import select
import threading
import time
import unittest

import test_session_view as session


# Provider-specific refusal families remain terminal with fallback configured.
TERMINAL_REFUSALS = (
    ('vendor.new_policy_refusal', 'policy'),
    ('new_provider_safety_signal', 'safety policy'),
)


def refuse(provider, handler, sequence, code):
    body = provider.function_body(
        sequence, 'unexecuted', 'read_file', {'path': '/missing-fallback-fixture'})
    body = body.split('event: response.completed')[0]
    body += provider.event('response.unknown_activity', {})
    response = {'error': {'code': code, 'message': 'synthetic provider policy decision'}}
    response['output'] = [{'type': 'function_call', 'id': f'fc_irc_ui_{sequence}_0',
                           'call_id': 'unexecuted', 'name': 'read_file',
                           'arguments': '{"path":"/missing-fallback-fixture"}',
                           'status': 'completed'}]
    body += provider.event('response.failed', {'response': response})
    provider.reply(handler, body.encode(), close_header=True)


class ModelFallbackTests(unittest.TestCase):
    def setUp(self):
        self.owner = session.SessionViewTests(
            "test_legacy_observer_is_a_committed_prefix" if self._testMethodName.endswith("_legacy")
            else "runTest")
        self.owner.setUp()
        self.addCleanup(self.owner.tearDown)
        self.provider = self.owner.provider
        self.release = threading.Event()
        self.addCleanup(self.release.set)
        self.entered = threading.Event()

    def command(self, text, notice='Fallback:'):
        child = self.owner.initial
        child.output.clear()
        os.write(child.master, text.encode() + b'\r')
        child.until(notice.encode(), 5)

    def inspect_setting(self, command, notice):
        settings = {'service_tier_changed', 'retry_auto_changed', 'fallback_changed'}
        before = [e for e in self.owner.events() if e['type'] in settings]
        config = self.owner.config.read_bytes()
        requests = len(self.provider.requests)
        for _ in range(2):
            self.command(command, notice)
        self.assertEqual([e for e in self.owner.events() if e['type'] in settings], before)
        self.assertEqual(self.owner.config.read_bytes(), config)
        self.assertEqual(len(self.provider.requests), requests)

    def malformed_primary_fallback(self, http_status, reason):
        marker = 'raw-primary-payload-not-for-display'
        self.command('/fallback fake/two-model/high')
        self.command('/retry auto off', 'Automatic retry: OFF')

        def respond(handler, request, sequence):
            if sequence == 1:
                if http_status == 200:
                    body = f'data: {{{marker}}}\n\n'.encode()
                    self.provider.reply(handler, body, close_header=True)
                else:
                    self.provider.reply(handler, f'{{{marker}}}'.encode(), 'text/plain',
                                        status=http_status, close_header=True)
                return
            self.provider.reply(handler, self.provider.response_body(
                sequence, 'fallback finished').encode(), close_header=True)

        child = self.owner.initial
        self.provider.runtime_handler = respond
        child.output.clear()
        os.write(child.master, b'continue the active task\r')
        self.completed()
        events = self.owner.events()
        failed, = [e['data'] for e in events if e['type'] == 'response_failed']
        self.assertIn(reason, failed['message'])
        self.assertNotIn(marker, failed['message'])
        completed, = [e['data'] for e in events if e['type'] == 'response_completed']
        self.assertIn('fallback finished', [item.get('text') for item in completed['items']])
        child.until(b'Primary request failed:', 5)
        self.assertNotIn(marker.encode(), bytes(child.output))
        self.assertEqual(self.models(), ['host-model', 'two-model'])

    def test_fallback_keeps_malformed_stream_reason(self):
        self.malformed_primary_fallback(200, 'invalid Responses JSON record')

    def test_fallback_keeps_http_status_when_body_is_unreadable(self):
        self.malformed_primary_fallback(502, 'provider HTTP 502 with an invalid JSON error body')

    def test_fast_confirmation_is_only_the_state(self):
        for command, state in [('/fast', 'OFF'), ('/fast on', 'ON'),
                               ('/fast status', 'ON'), ('/fast off', 'OFF')]:
            self.command(command, 'Fast mode: ' + state)
            self.assertRegex(bytes(self.owner.initial.output),
                             ('Fast mode: ' + state + r'\r?\n').encode())
            self.assertNotIn(b'model and effort unchanged', bytes(self.owner.initial.output))

    def test_bare_fast_inspects_default_and_explicit_settings(self):
        self.inspect_setting('/fast', 'Fast mode: OFF')
        for value, state in [('on', 'ON'), ('off', 'OFF')]:
            self.command('/fast ' + value, 'Fast mode: ' + state)
            self.inspect_setting('/fast', 'Fast mode: ' + state)

    def test_ultrafast_uses_catalog_support_for_each_model_after_resume(self):
        self.provider.catalog_data = [
            {'id': 'host-model', 'metadata': {'service_tiers': [{'id': 'priority'}]}},
            {'id': 'two-model', 'service_tiers': [{'id': 'priority'}, {'id': 'ultrafast'}]},
        ]
        self.command('/fast on', 'Fast mode: ON')
        self.command('/fast ultra', 'Ultrafast is not available for fake/host-model')
        self.inspect_setting('/fast status', 'Fast mode: ON')
        self.assertEqual(self.provider.catalog_requests, ['/v1/models'])
        self.command('/model fake/two-model/high', 'model for next turn')
        self.command('/fast ultra', 'Fast mode: ULTRA (requested)')
        child = self.owner.initial
        os.write(child.master, b'first tier check\r')
        child.until(b'semantic-answer')
        child.until_after(b'semantic-answer', '›'.encode())
        self.assertEqual(self.provider.requests[-1]['body']['service_tier'], 'ultrafast')
        self.command('/model fake/host-model/medium', 'model for next turn')
        self.owner.finish(child, b'/exit')
        resumed = self.owner.start(['--resume', self.owner.sid])
        self.owner.initial = resumed
        resumed.until('›'.encode())
        resumed.output.clear()
        self.inspect_setting('/fast status', 'ULTRA requested, not available for fake/host-model')
        os.write(resumed.master, b'second tier check\r')
        resumed.until_after(b'second tier check', b'semantic-answer')
        resumed.until_after(b'semantic-answer', '›'.encode())
        self.assertNotIn('service_tier', self.provider.requests[-1]['body'])
        self.command('/model fake/two-model/high', 'model for next turn')
        os.write(resumed.master, b'third tier check\r')
        resumed.until_after(b'third tier check', b'semantic-answer')
        self.assertEqual(self.provider.requests[-1]['body']['service_tier'], 'ultrafast')
        self.assertEqual(self.provider.catalog_requests, ['/v1/models'])

    def test_ultrafast_status_uses_completion_label_not_requested_tier(self):
        names = {1: 'default', 2: 'ultrafast'}

        def reply(handler, request, sequence):
            chunks = []
            for block in self.provider.response_body(sequence, 'tier-check-done').split('\n\n'):
                if not block:
                    continue
                event = json.loads(block.split('\ndata: ', 1)[1])
                if event['type'] == 'response.created':
                    event['response']['service_tier'] = 'auto'
                elif event['type'] == 'response.completed' and sequence in names:
                    event['response']['service_tier'] = names[sequence]
                chunks.append(self.provider.event(event['type'], event))
            self.provider.reply(handler, ''.join(chunks).encode(), close_header=True)

        self.provider.runtime_handler = reply
        self.command('/fast ultra', 'Fast mode: ULTRA')
        child = self.owner.initial
        for i, label in enumerate(('default', 'ultrafast', 'not reported'), 1):
            child.output.clear()
            os.write(child.master, f'tier probe {i}\r'.encode())
            child.until(b'tier-check-done')
            if i == 1:
                child.until(b'Provider reported tier default; requested ultrafast')
            child.until_after(b'tier-check-done', '›'.encode())
            self.command('/status', 'requested=ultrafast · reported=' + label)
            self.assertEqual(len(self.provider.requests), i)
            self.assertEqual(self.provider.requests[-1]['body']['service_tier'], 'ultrafast')

    def test_bare_retry_keeps_configuration_default_reloadable(self):
        self.inspect_setting('/retry auto', 'Automatic retry: ON (configuration)')
        config = self.owner.config
        config.write_text(config.read_text().replace('[agent]\n', '[agent]\nretry_auto=false\n'))
        self.command('/configure', 'configuration reloaded')
        self.inspect_setting('/retry auto', 'Automatic retry: OFF (configuration)')
        self.command('/retry auto on', 'Automatic retry: ON (session override)')
        self.inspect_setting('/retry auto', 'Automatic retry: ON (session override)')

    def test_bare_voice_inspects_without_starting_capture(self):
        self.inspect_setting('/voice', 'Voice: OFF')

    def test_bare_fallback_preserves_selected_model_and_off(self):
        self.inspect_setting('/fallback', 'Fallback: off')
        self.command('/fallback fake/two-model/high')
        self.inspect_setting('/fallback', 'two-model')
        self.command('/fallback off')
        self.inspect_setting('/fallback', 'Fallback: off')

    def deny(self, handler, sequence, yellow=False, code='server_error'):
        # Unknown provider activity makes this a terminal error under the
        # existing classifier. Its incomplete local call must never execute.
        if not yellow:
            return refuse(self.provider, handler, sequence, code)
        body = self.provider.event('response.failed', {'response': {
            'error': {'code': code, 'message': 'synthetic provider policy decision'}}})
        self.provider.reply(handler, body.encode(), close_header=True)

    def models(self):
        return [request['model'] for request in self.provider.requests]

    def completed(self, count=1):
        deadline = time.monotonic() + 10
        while time.monotonic() < deadline:
            events = [event for event in self.owner.events() if event['type'] == 'turn_completed']
            if len(events) >= count:
                return events[-1]
            time.sleep(.02)
        self.fail(('missing completion', self.owner.events()[-5:], self.models()))

    def test_reasoning_only_retries_do_not_replay_discarded_output(self):
        self.command('/retry auto on', 'Automatic retry: ON')

        def respond(handler, request, sequence):
            if sequence <= 2:
                item = {'type': 'reasoning', 'id': f'rs_empty_{sequence}', 'summary': [],
                        'content': [{'type': 'reasoning_text', 'text': 'Discarded draft.'}]}
                done = self.provider.event('response.output_item.done', {
                    'output_index': 0, 'item': item})
                body = self.provider.response_envelope(sequence, [done])
            else:
                body = self.provider.response_body(sequence, 'retry finished')
            self.provider.reply(handler, body.encode(), close_header=True)

        self.provider.runtime_handler = respond
        os.write(self.owner.initial.master, b'Finish the inventory worksheet.\r')
        self.completed()
        self.owner.finish(self.owner.initial, b'/exit')
        resumed = self.owner.start(['--resume', self.owner.sid])
        self.addCleanup(lambda: self.owner.finish(resumed, b'/exit')
                        if resumed.process.poll() is None else None)
        resumed.until('›'.encode(), 15)
        os.write(resumed.master, b'Review the worksheet again.\r')
        self.completed(2)

        self.assertEqual(len(self.provider.requests), 4)
        for request in self.provider.requests[1:]:
            self.assertFalse(any(item.get('id', '').startswith('rs_empty_')
                                 for item in request['body']['input']))
        events = self.owner.events()
        completions = [e['data'] for e in events if e['type'] == 'response_completed']
        self.assertEqual([len(e['items']) for e in completions[:2]], [0, 0])
        self.assertTrue(all(e['continuation'] for e in completions[:2]))
        self.assertEqual(len([e for e in events if e['type'] == 'turn_recovery']), 2)
        self.owner.finish(resumed, b'/exit')

    def test_switch_preserves_tools_updates_prompt_and_returns_to_primary(self):
        self.command('/fallback fake/two-model/high:100000')
        self.assertEqual(self.provider.requests, [])
        self.command('/retry auto off', 'Automatic retry: OFF')
        self.command('/context 60000', 'selected=60000')
        fixture = self.owner.root / 'input.txt'
        fixture.write_text('retained-tool-result')

        def respond(handler, request, sequence):
            if sequence == 1:
                body = self.provider.function_body(sequence, 'read_once', 'read_file',
                                                   {'path': str(fixture)})
            elif sequence == 2:
                return self.deny(handler, sequence)
            elif sequence == 3:
                self.entered.set()
                self.release.wait(10)
                body = self.provider.response_body(sequence, 'fallback-finished')
            else:
                body = self.provider.response_body(sequence, 'primary-finished')
            self.provider.reply(handler, body.encode(), close_header=True)

        self.provider.runtime_handler = respond
        peer = None if session.OMITTED else self.owner.view()
        os.write(self.owner.initial.master, b'run first turn\r')
        self.assertTrue(self.entered.wait(8), self.models())
        if peer:
            state = peer.until('state', lambda message:
                               message['state']['prompt']['values'][1:3] == ['two-model', 'high'])
            self.assertEqual(state['state']['prompt']['values'][0], 'fake')
        self.owner.initial.until(b'fake/two-model/high')
        fallback_request = self.provider.requests[-1]['body']
        results = [item['output'] for item in fallback_request['input']
                   if item.get('type') == 'function_call_output']
        self.assertTrue(any('retained-tool-result' in result for result in results), results)
        call, = [item for item in fallback_request['input']
                 if item.get('type') == 'function_call']
        self.assertEqual(call['name'], 'read_file')
        self.assertEqual(json.loads(call['arguments'])['path'], str(fixture))
        self.release.set()
        self.completed()
        if peer:
            peer.until('state', lambda message:
                       message['state']['prompt']['values'][1] == 'host-model')
        os.write(self.owner.initial.master, b'run next turn\r')
        self.completed(2)
        self.assertEqual(self.models(), ['host-model', 'host-model', 'two-model', 'host-model'])
        events = self.owner.events()
        switched, = [e['data'] for e in events if e['type'] == 'turn_fallback_started']
        self.assertEqual(switched['context_tokens'], 100000)
        self.assertEqual(len([e for e in events if e['type'] == 'tool_started']), 1)
        requests = [e['data'] for e in events if e['type'] == 'response_started']
        self.assertEqual(requests[2]['hard_input_tokens'], 90000)
        self.assertEqual(requests[3]['hard_input_tokens'], 54000)
        self.assertFalse(any(e['type'] == 'model_selection_changed' for e in events))

    def test_same_identity_fallback_applies_its_own_context(self):
        self.command('/fallback fake/host-model/medium:100000')

        def respond(handler, request, sequence):
            if sequence == 1:
                return self.deny(handler, sequence)
            self.provider.reply(handler, self.provider.response_body(sequence, 'done').encode(),
                                close_header=True)

        self.provider.runtime_handler = respond
        os.write(self.owner.initial.master, b'same identity fixture\r')
        self.completed()
        self.assertEqual(self.models(), ['host-model', 'host-model'])
        requests = [e['data'] for e in self.owner.events() if e['type'] == 'response_started']
        self.assertEqual(requests[1]['hard_input_tokens'], 90000)
        self.assertIsNone(requests[0]['hard_input_tokens'])

    def fallback_call(self, model='two-model', repeat=False):
        self.command('/context 60000', 'selected=60000')
        self.command(f'/fallback fake/{model}/medium:100000')
        fixture = self.owner.root / 'fallback-input.txt'
        fixture.write_text('fallback-tool-result')

        def respond(handler, request, sequence):
            if sequence == 1 or (repeat and sequence == 3):
                return self.deny(handler, sequence)
            if sequence == 2 or (repeat and sequence == 4):
                body = self.provider.function_body(sequence, f'fallback_read_{sequence}',
                                                   'read_file', {'path': str(fixture)})
            else:
                self.entered.set()
                self.release.wait(10)
                body = self.provider.response_body(sequence, 'primary-finished')
            self.provider.reply(handler, body.encode(), close_header=True)

        self.provider.runtime_handler = respond
        peer = None if session.OMITTED else self.owner.view()
        os.write(self.owner.initial.master, b'per-call fallback fixture\r')
        self.assertTrue(self.entered.wait(8), self.models())
        expected = ['host-model', model, 'host-model']
        if repeat:
            expected += [model, 'host-model']
        self.assertEqual(self.models(), expected)
        if peer:
            peer.until('state', lambda message:
                       message['state']['prompt']['values'][1:3] == ['host-model', 'medium'])
        requests = [e['data'] for e in self.owner.events() if e['type'] == 'response_started']
        self.assertEqual([r['hard_input_tokens'] for r in requests],
                         [54000, 90000, 54000, 90000, 54000] if repeat
                         else [54000, 90000, 54000])
        results = [item['output'] for item in self.provider.requests[-1]['body']['input']
                   if item.get('type') == 'function_call_output']
        self.assertEqual(sum('fallback-tool-result' in result for result in results),
                         2 if repeat else 1)
        self.release.set()
        self.completed()
        events = self.owner.events()
        self.assertEqual(sum(e['type'] == 'turn_started' for e in events), 1)
        self.assertEqual(sum(e['type'] == 'turn_fallback_started' for e in events),
                         2 if repeat else 1)
        self.assertEqual(sum(e['type'] == 'tool_started' for e in events),
                         2 if repeat else 1)

    def test_fallback_tool_continuation_uses_primary_in_same_turn(self):
        self.fallback_call()

    def compacted_fallback_call(self, reject_tail=False):
        provider = self.provider
        fixture = self.owner.root / 'fallback-result.txt'
        fixture.write_text('fallback-result-marker')
        archive = 'archive-marker-seed'
        summaries = []
        attempts = 0

        def compact(handler, request):
            summaries.append(request['model'])
            provider.reply(handler, json.dumps({'object': 'response.compaction', 'output': [
                {'type': 'compaction', 'encrypted_content': 'capsule-' + request['model']},
            ]}).encode(), 'application/json')

        def count(handler, request):
            tokens = (110000 if len(provider.requests) >= 2 and
                      archive in json.dumps(request['input']) else 300)
            provider.reply(handler, json.dumps({'object': 'response.input_tokens',
                                                'input_tokens': tokens}).encode(),
                           'application/json')

        def respond(handler, request, sequence):
            nonlocal attempts
            compacted = [item.get('encrypted_content') for item in request['input']
                         if item.get('type') == 'compaction']
            if sequence == 1:
                body = provider.response_body(sequence, archive)
            elif sequence == 2:
                assert compacted == ['capsule-host-model'], compacted
                body = provider.event('response.failed', {'response': {
                    'error': {'code': 'server_error', 'message': 'fixture upstream failure'}}})
            elif request['model'] == 'two-model':
                attempts += 1
                if reject_tail and attempts == 1:
                    body = provider.event('response.failed', {'response': {
                        'error': {'code': 'context_length_exceeded',
                                  'message': 'fixture capacity rejection'}}})
                else:
                    body = provider.function_body(sequence, 'fallback_checkpoint_read',
                                                  'read_file', {'path': str(fixture)})
            else:
                body = provider.response_body(sequence, 'primary-finished')
            provider.reply(handler, body.encode(), close_header=True)

        provider.runtime_compact_handler = compact
        provider.runtime_count_handler = count
        provider.runtime_handler = respond
        child = self.owner.initial
        config = self.owner.config
        config.write_text(config.read_text().replace('native_compaction = false',
                                                     'native_compaction = true'))
        self.command('/configure', 'configuration reloaded')
        self.command('/retry auto off', 'Automatic retry: OFF')
        os.write(child.master, b'seed archive\r')
        self.completed()
        self.command('/compact', 'Compacted')
        config.write_text(config.read_text().replace('exact_token_count = false',
                                                     'exact_token_count = true'))
        self.command('/configure', 'configuration reloaded')
        self.command('/fallback fake/two-model/high:100000')
        os.write(child.master, b'continue the original task\r')
        self.completed(2)
        self.assertEqual(summaries, ['host-model'], 'fallback replaced the primary checkpoint')
        self.assertEqual(self.models(), ['host-model', 'host-model', 'two-model'] +
                         (['two-model'] if reject_tail else []) + ['host-model'])
        for request in provider.requests[2:-1]:
            encoded = json.dumps(request['body']['input'])
            self.assertNotIn('capsule-host-model', encoded)
            self.assertNotIn('archive-marker-', encoded)
            self.assertIn('continue the original task', encoded)
        final = json.dumps(provider.requests[-1]['body']['input'])
        self.assertIn('capsule-host-model', final)
        self.assertIn('fallback-result-marker', final)
        self.assertNotIn('archive-marker-', final)
        events = self.owner.events()
        self.assertEqual(sum(e['type'] == 'tool_started' for e in events), 1)
        self.assertFalse(any(e['type'] == 'context_rebased' for e in events))

    def test_fallback_keeps_the_primary_checkpoint(self):
        self.compacted_fallback_call()

    def test_fallback_capacity_recovery_keeps_the_primary_checkpoint(self):
        self.compacted_fallback_call(reject_tail=True)

    def test_same_identity_fallback_restores_primary_context_in_same_turn(self):
        self.fallback_call('host-model')

    def test_separate_failed_calls_can_fallback_in_same_turn(self):
        self.fallback_call(repeat=True)

    def test_access_denial_switches_once_then_policy_stops(self):
        def respond(handler, request, sequence):
            if sequence == 1:
                body = b'{"error":{"code":"access_denied","type":"permission_error"}}'
                return self.provider.reply(handler, body, 'application/json', status=403,
                                           close_header=True)
            self.deny(handler, sequence, yellow=True, code='content_filter')

        self.assert_policy_stop(respond, ['host-model', 'two-model'], 'content_filter')

    def test_fallback_policy_refusal_does_not_return_to_primary(self):
        def respond(handler, request, sequence):
            if sequence == 1:
                return self.deny(handler, sequence, code='server_error')
            if sequence == 2:
                return self.deny(handler, sequence, yellow=True, code='cyber_policy')
            self.provider.reply(handler, self.provider.response_body(sequence, 'unexpected').encode(),
                                close_header=True)

        self.assert_policy_stop(respond, ['host-model', 'two-model'], 'cyber_policy')

    def explicit_selection(self, command, notice):
        self.command('/context 60000', 'selected=60000')
        self.command('/fallback fake/host-model/medium:100000')
        continued = threading.Event()

        def respond(handler, request, sequence):
            if sequence == 1:
                return self.deny(handler, sequence)
            if sequence == 2:
                self.entered.set()
                self.release.wait(10)
            else:
                continued.set()
            try:
                self.provider.reply(handler, self.provider.response_body(sequence, 'done').encode(),
                                    close_header=True)
            except (BrokenPipeError, ConnectionResetError):
                pass

        self.provider.runtime_handler = respond
        os.write(self.owner.initial.master, b'explicit selection fixture\r')
        self.assertTrue(self.entered.wait(5))
        self.command(command, notice)
        try:
            self.assertTrue(continued.wait(3), self.models())
        finally:
            self.release.set()
        self.completed()
        requests = [e['data'] for e in self.owner.events() if e['type'] == 'response_started']
        self.assertEqual(requests[-1]['hard_input_tokens'], 54000)
        switches = [e for e in self.owner.events() if e['type'] == 'turn_model_changed']
        self.assertEqual(len(switches), 1)

    def selection_during_command_wait(self, command, notice, expected_model, hard_limit=None):
        provider = self.provider
        handle = None

        def respond(handler, request, sequence):
            if sequence == 1:
                body = provider.function_body(sequence, 'start', 'exec_command', {
                    'command': 'echo started >> launches; read line && echo "$line" > received',
                    'yield_ms': 10,
                })
            elif sequence == 2:
                body = provider.response_body(sequence, 'WAITING_FOR_INPUT')
            elif sequence == 3:
                body = provider.function_body(sequence, 'finish', 'write_stdin', {
                    'handle': handle, 'data': 'same-command\n', 'eof': True, 'yield_ms': 5000,
                })
            else:
                body = provider.response_body(sequence, 'SELECTION_SETTLED')
            provider.reply(handler, body.encode(), close_header=True)

        provider.runtime_handler = respond
        self.command('/retry auto off', 'Automatic retry: OFF')
        self.command('Start a command and ask for input.', 'WAITING_FOR_INPUT')
        self.assertEqual(self.models(), ['host-model', 'host-model'])
        result, = [event['data']['result'] for event in self.owner.events()
                   if event['type'] == 'tool_finished']
        self.assertEqual(result['status'], 'running')
        handle = result['handle']
        self.command(command, notice)
        self.owner.initial.until(b'SELECTION_SETTLED', 5)
        self.completed()
        self.assertEqual(self.models(), ['host-model', 'host-model', expected_model, expected_model])
        self.assertEqual((self.owner.root / 'launches').read_text(), 'started\n')
        self.assertEqual((self.owner.root / 'received').read_text(), 'same-command\n')
        events = self.owner.events()
        self.assertFalse(any(event['type'] == 'process_closed' for event in events))
        self.assertEqual(sum(event['type'] == 'turn_started' for event in events), 1)
        if hard_limit is not None:
            requests = [event['data'] for event in events if event['type'] == 'response_started']
            self.assertEqual(requests[2]['hard_input_tokens'], hard_limit)

    def test_model_selection_wakes_ordinary_command_wait(self):
        self.selection_during_command_wait('/model fake/two-model/high',
                                           'model for next response', 'two-model')

    def test_context_selection_wakes_ordinary_command_wait(self):
        self.selection_during_command_wait('/context 60000', 'selected=60000', 'host-model', 54000)

    def test_explicit_context_clears_same_model_fallback_context(self):
        self.explicit_selection('/context 60000', 'selected=60000')

    def test_explicit_effort_clears_same_model_fallback_context(self):
        self.explicit_selection('/effort medium', 'effort for next response')

    def test_explicit_model_clears_same_model_fallback_context(self):
        self.explicit_selection('/model fake/host-model/medium:60000', 'model for next response')

    def switch_during_retry(self, goal):
        def respond(handler, request, sequence):
            if request['model'] == 'host-model':
                error = {'code': 'model_not_found',
                         'message': f'synthetic model failure {sequence}'}
                body = json.dumps({'error': error}).encode()
                handler.send_response(400)
                handler.send_header('Content-Length', str(len(body)))
                handler.end_headers()
                handler.wfile.write(body)
                return
            self.entered.set()
            self.release.wait(10)
            self.provider.reply(handler, self.provider.response_body(sequence, 'done').encode(),
                                close_header=True)

        self.provider.runtime_handler = respond
        text = '/goal retry selection fixture' if goal else 'retry selection fixture'
        os.write(self.owner.initial.master, text.encode() + b'\r')
        deadline = time.monotonic() + 10
        while time.monotonic() < deadline:
            recoveries = [e for e in self.owner.events() if e['type'] == 'turn_recovery']
            if len(recoveries) == 4:
                break
            child = self.owner.initial
            if select.select([child.master], [], [], .02)[0]:
                child.output.extend(os.read(child.master, 65536))
        self.assertEqual(len(recoveries), 4, bytes(self.owner.initial.output))
        # The fourth failure starts a two-second wait. An explicit selection
        # must start the replacement promptly, without waiting out that timer.
        self.command('/model fake/two-model/high', 'model for next response')
        self.assertTrue(self.entered.wait(1), self.models())
        self.owner.initial.until(b'fake/two-model/high', 1)
        if not session.OMITTED:
            peer = self.owner.view()
            peer.until('state', lambda message:
                       message['state']['prompt']['values'][1:3] == ['two-model', 'high'])
        self.assertEqual(self.models(), ['host-model'] * 4 + ['two-model'])
        events = self.owner.events()
        self.assertEqual(sum(e['type'] == 'turn_started' for e in events), 1)
        self.assertEqual(sum(e['type'] == 'turn_model_changed' for e in events), 1)
        self.assertIn('retry selection fixture', json.dumps(self.provider.requests[-1]['body']))
        if goal:
            self.command('/goal pause', 'Goal paused')
        self.release.set()
        self.completed()

    def test_model_change_wakes_turn_retry(self):
        self.switch_during_retry(False)

    def test_model_change_wakes_active_goal_retry(self):
        self.switch_during_retry(True)

    def assert_policy_stop(self, respond, models, code):
        self.command('/fallback fake/two-model/high')
        self.provider.runtime_handler = respond
        os.write(self.owner.initial.master, b'review the fixture worksheet\r')
        self.owner.wait_event('turn_failed')
        self.assertEqual(self.models(), models)
        events = self.owner.events()
        failed = [e['data'] for e in events if e['type'] == 'response_failed'][-1]
        self.assertTrue(failed['policy_stopped'])
        self.assertEqual(failed['policy']['code'], code)
        self.assertEqual(sum(e['type'] == 'turn_fallback_started' for e in events), len(models) - 1)
        self.assertFalse(any(e['type'] in ('response_output_correction', 'tool_started')
                             for e in events))

    def test_empty_cyber_policy_failure_is_terminal(self):
        def respond(handler, request, sequence):
            if sequence == 1:
                return self.deny(handler, sequence, yellow=True, code='cyber_policy')
            self.provider.reply(handler, self.provider.response_body(sequence, 'unexpected').encode(),
                                close_header=True)

        self.assert_policy_stop(respond, ['host-model'], 'cyber_policy')

    def test_fallback_failure_stops_without_switching_again(self):
        self.command('/fallback fake/two-model/high')
        self.command('/retry auto off', 'Automatic retry: OFF')
        self.provider.runtime_handler = lambda handler, request, sequence: self.deny(handler, sequence)
        os.write(self.owner.initial.master, b'failed fallback fixture\r')
        self.owner.wait_event('turn_failed')
        self.assertEqual(self.models(), ['host-model', 'two-model'])
        self.assertEqual(len([e for e in self.owner.events()
                              if e['type'] == 'turn_fallback_started']), 1)

    def test_named_policy_failure_does_not_use_configured_fallback(self):
        code = 'content_policy_violation'

        def respond(handler, request, sequence):
            if sequence == 1:
                return refuse(self.provider, handler, sequence, code)
            self.provider.reply(handler, self.provider.response_body(sequence, 'unexpected').encode(),
                                close_header=True)

        self.assert_policy_stop(respond, ['host-model'], code)
        self.command('/retry', 'The policy-stopped turn cannot be retried.')
        self.owner.finish(self.owner.initial, b'/exit')
        resumed = self.owner.start(['--resume', self.owner.sid])
        self.addCleanup(lambda: self.owner.finish(resumed, b'/exit')
                        if resumed.process.poll() is None else None)
        resumed.until('›'.encode(), 15)
        os.write(resumed.master, b'/retry\r')
        resumed.until(b'The policy-stopped turn cannot be retried.')
        self.assertEqual(self.models(), ['host-model'])
        os.write(resumed.master, b'Write a separate fixture worksheet.\r')
        self.completed()
        self.assertEqual(self.models(), ['host-model', 'host-model'])
        self.owner.finish(resumed, b'/exit')

    def test_policy_failure_closes_turn_with_running_command(self):
        self.command('/fallback fake/two-model/high')

        def respond(handler, request, sequence):
            if sequence == 1:
                body = self.provider.function_body(sequence, 'sleeping', 'exec_command', {
                    'command': 'sleep 15', 'workdir': str(self.owner.root), 'yield_ms': 1,
                    'timeout_ms': None, 'max_output_tokens': 100, 'stdin': None, 'pty': False})
                return self.provider.reply(handler, body.encode(), close_header=True)
            if sequence == 2:
                return self.deny(handler, sequence, yellow=True, code='content_filter')
            self.provider.reply(handler, self.provider.response_body(sequence, 'fresh result').encode(),
                                close_header=True)

        self.provider.runtime_handler = respond
        os.write(self.owner.initial.master, b'Run the harmless sleep fixture.\r')
        self.owner.wait_event('response_failed')
        self.owner.wait_event('turn_failed')
        self.assertEqual(self.models(), ['host-model', 'host-model'])
        events = self.owner.events()
        self.assertEqual([e['data']['cause'] for e in events if e['type'] == 'process_closed'],
                         ['provider_failure'])
        self.assertFalse(any(e['type'] == 'turn_recovery' for e in events))
        self.command('/retry', 'The policy-stopped turn cannot be retried.')
        self.assertEqual(self.models(), ['host-model', 'host-model'])

    def overload(self, handler):
        body = self.provider.event('response.failed', {'response': {'error': {
            'code': 'server_is_overloaded', 'message': 'fixture temporary overload'}}})
        self.provider.reply(handler, body.encode(), close_header=True)

    def test_repeated_fallback_overload_retries_the_same_call(self):
        self.command('/fallback fake/two-model/high')
        self.command('/retry auto on', 'Automatic retry: ON')
        times = []
        # One call has three transport attempts (initial plus two retries).
        # An ordinary server failure switches; repeated overload keeps the fallback.
        transport_attempts = 3
        failed_calls = 4
        failed_attempts = transport_attempts * failed_calls

        def respond(handler, request, sequence):
            times.append(time.monotonic())
            if sequence <= transport_attempts:
                return self.deny(handler, sequence, yellow=True)
            if sequence <= failed_attempts:
                return self.overload(handler)
            self.provider.reply(handler, self.provider.response_body(
                sequence, 'finished after overload').encode(), close_header=True)

        self.provider.runtime_handler = respond
        child = self.owner.initial
        child.output.clear()
        os.write(child.master, b'Finish the harmless worksheet fixture.\r')
        # Drain the retry output and wait for the idle prompt before sending again.
        child.until_after(b'Fallback for this API call:', '›'.encode(), 15)
        self.completed()
        self.assertEqual(self.models(), ['host-model'] * transport_attempts +
                         ['two-model'] * (failed_attempts - transport_attempts + 1))
        for group, minimum in enumerate((.20, .40, .80), start=2):
            boundary = group * transport_attempts
            self.assertGreaterEqual(times[boundary] - times[boundary - 1], minimum)
        events = self.owner.events()
        self.assertEqual(sum(e['type'] == 'turn_fallback_started' for e in events), 1)
        failures = [e['data'] for e in events if e['type'] == 'response_failed']
        self.assertEqual([e['retry_count'] for e in failures], [2] * failed_calls)
        self.assertEqual(sum(e['type'] == 'turn_recovery' for e in events), failed_calls - 1)
        self.assertFalse(any(e['type'] in ('turn_failed', 'tool_started') for e in events))
        os.write(child.master, b'Check the next worksheet fixture.\r')
        self.completed(2)
        self.assertEqual(self.models()[-1], 'host-model')

    def disable_turn_retries(self):
        config = self.owner.config
        config.write_text(config.read_text().replace('[agent]\n', '[agent]\nmax_turn_retries=0\n'))
        self.command('/configure', 'configuration reloaded:')

    def check_provider_wait(self, *, fallback=False, quota=False, limit=False, count=False):
        config = self.owner.config
        settings = 'max_turn_retries=0\n'
        if limit:
            key = 'overlimit' if quota else 'overloaded'
            settings += f'max_turn_retries_{key}=1\n'
        text = config.read_text().replace('[agent]\n', '[agent]\n' + settings)
        if count:
            text = text.replace('exact_token_count = false', 'exact_token_count = true')
        config.write_text(text)
        self.command('/configure', 'configuration reloaded:')
        self.command('/fallback fake/two-model/high')
        times = []

        def unavailable(handler):
            times.append(time.monotonic())
            if quota:
                error = {'code': 'insufficient_quota', 'type': 'rate_limit_error'}
                body = json.dumps({'error': error}).encode()
                return self.provider.reply(handler, body, 'application/json', status=429,
                                           close_header=True)
            body = self.provider.event('response.failed', {'response': {'error': {
                'code': 'service_unavailable', 'message': 'server overloaded'}}})
            self.provider.reply(handler, body.encode(), close_header=True)

        def counter(handler, request):
            if request['model'] == 'two-model' and not times:
                return unavailable(handler)
            body = b'{"object":"response.input_tokens","input_tokens":32}'
            self.provider.reply(handler, body, 'application/json', close_header=True)

        def respond(handler, request, sequence):
            if fallback and sequence == 1:
                return self.deny(handler, sequence, yellow=True, code='model_not_found')
            if not count and len(times) < (2 if limit or not quota else 1):
                return unavailable(handler)
            body = self.provider.response_body(sequence, 'worksheet recovered')
            self.provider.reply(handler, body.encode(), close_header=True)

        self.provider.runtime_handler = respond
        if count:
            self.provider.runtime_count_handler = counter
        os.write(self.owner.initial.master, b'Check the worksheet.\r')
        self.owner.wait_event('turn_failed' if limit else 'turn_completed')
        expected = ['host-model'] if fallback else []
        expected += ['two-model' if fallback else 'host-model'] * (
            1 if count else 2 if limit or quota else 3)
        self.assertEqual(self.models(), expected)
        events = self.owner.events()
        self.assertEqual(sum(e['type'] == 'turn_fallback_started' for e in events), int(fallback))
        self.assertEqual(sum(e['type'] == 'turn_recovery' for e in events),
                         1 if limit or quota or count else 2)
        self.assertTrue(times)
        if len(times) > 1:
            self.assertGreaterEqual(times[1] - times[0], 4.9 if quota else .2)
        if not limit:
            self.assertFalse(any(e['type'] == 'turn_failed' for e in events))
            self.assertTrue(all(e['data']['turn_retry_attempts'] == 0 for e in events
                                if e['type'] == 'response_failed'))

    def test_primary_quota_stays_on_primary(self):
        self.check_provider_wait(quota=True)

    def test_fallback_quota_stays_on_fallback(self):
        self.check_provider_wait(quota=True, fallback=True)

    def test_fallback_count_quota_keeps_the_route(self):
        self.check_provider_wait(quota=True, fallback=True, count=True)

    def test_primary_overload_stays_on_primary(self):
        self.check_provider_wait()

    def test_primary_quota_respects_explicit_limit(self):
        self.check_provider_wait(quota=True, limit=True)

    def test_fallback_overload_respects_explicit_limit(self):
        self.check_provider_wait(fallback=True, limit=True)

    def test_fallback_after_activity_uses_turn_recovery_not_pending_retry(self):
        self.command('/fallback fake/two-model/high')
        self.command('/retry auto on', 'Automatic retry: ON')

        def respond(handler, request, sequence):
            if sequence == 1:
                return self.deny(handler, sequence, yellow=True, code='invalid_request_error')
            if sequence == 2:
                # The fallback proposed a tool, then failed with a temporary error.
                return self.deny(handler, sequence, code='server_error')
            body = self.provider.response_body(sequence, 'worksheet recovered')
            self.provider.reply(handler, body.encode(), close_header=True)

        self.provider.runtime_handler = respond
        os.write(self.owner.initial.master, b'Check the worksheet.\r')
        self.completed()
        self.assertEqual(self.models(), ['host-model', 'two-model', 'host-model'])
        events = self.owner.events()
        failed = [e['data'] for e in events if e['type'] == 'response_failed']
        self.assertEqual([e['retry_count'] for e in failed], [0, 0])
        self.assertEqual([e['turn_retry_attempts'] for e in failed], [0, 1])
        recovery, = [e['data'] for e in events if e['type'] == 'turn_recovery']
        self.assertEqual(recovery['retry_attempts'], 1)
        self.assertFalse(any(e['type'] == 'tool_started' for e in events))

    def test_temporary_fallback_failures_outlast_the_turn_budget(self):
        self.disable_turn_retries()
        self.command('/fallback fake/two-model/high')
        fixture = self.owner.root / 'input.txt'
        fixture.write_text('read exactly once')

        def respond(handler, request, sequence):
            if sequence == 1:
                body = self.provider.function_body(sequence, 'once', 'read_file',
                                                   {'path': str(fixture)})
            elif sequence == 2:
                return self.deny(handler, sequence)
            elif sequence <= 5:
                return self.deny(handler, sequence, yellow=True, code='rate_limit_exceeded')
            elif sequence <= 8:
                return self.provider.reply(handler, b'{}', 'application/json', status=503,
                                           close_header=True)
            else:
                body = self.provider.response_body(sequence, 'worksheet recovered')
            self.provider.reply(handler, body.encode(), close_header=True)

        self.provider.runtime_handler = respond
        child = self.owner.initial
        child.output.clear()
        os.write(child.master, b'Read the worksheet.\r')
        child.until_after(b'Fallback for this API call:', '›'.encode(), 15)
        self.assertEqual(self.models(), ['host-model'] * 2 + ['two-model'] * 7)
        self.completed()
        events = [event['type'] for event in self.owner.events()]
        self.assertEqual(events.count('turn_recovery'), 2)
        self.assertEqual(events.count('turn_fallback_started'), 1)
        failures = [e['data'] for e in self.owner.events() if e['type'] == 'response_failed']
        self.assertEqual([e['turn_retry_attempts'] for e in failures], [0, 0, 0])
        self.assertEqual(events.count('tool_started'), 1)
        self.assertNotIn('turn_failed', events)
        results = [item['output'] for item in self.provider.requests[-1]['body']['input']
                   if item.get('type') == 'function_call_output']
        self.assertTrue(any('read exactly once' in result for result in results))

    def test_ctrl_c_cancels_the_pending_fallback_after_overload(self):
        self.command('/fallback fake/two-model/high')
        self.command('/retry auto on', 'Automatic retry: ON')
        def respond(handler, request, sequence):
            if sequence == 1:
                return self.deny(handler, sequence, yellow=True, code='model_not_found')
            self.overload(handler)

        self.provider.runtime_handler = respond
        os.write(self.owner.initial.master, b'Finish the harmless worksheet fixture.\r')
        self.owner.initial.until(b'Fallback unavailable; retrying the pending call', 10)
        os.write(self.owner.initial.master, b'\x03')
        self.owner.wait_event('turn_interrupted')
        count = len(self.provider.requests)
        time.sleep(.65)
        self.assertEqual(len(self.provider.requests), count)
        events = self.owner.events()
        self.assertEqual(sum(e['type'] == 'turn_fallback_started' for e in events), 1)
        self.assertFalse(any(e['type'] in ('turn_completed', 'tool_started') for e in events))

    def test_fallback_overload_does_not_override_retry_off(self):
        self.command('/fallback fake/two-model/high')
        self.command('/retry auto off', 'Automatic retry: OFF')
        def respond(handler, request, sequence):
            if sequence == 1:
                return self.deny(handler, sequence, yellow=True, code='model_not_found')
            self.overload(handler)

        self.provider.runtime_handler = respond
        os.write(self.owner.initial.master, b'Finish the harmless worksheet fixture.\r')
        self.owner.wait_event('turn_failed')
        self.assertEqual(self.models(), ['host-model', 'two-model'])

    def test_non_policy_provider_failure_triggers_fallback(self):
        self.command('/fallback fake/two-model/high')

        def respond(handler, request, sequence):
            if request['model'] == 'host-model':
                return self.deny(handler, sequence, code='server_error')
            self.provider.reply(handler,
                                self.provider.response_body(sequence, 'fallback-finished').encode(),
                                close_header=True)

        self.provider.runtime_handler = respond
        os.write(self.owner.initial.master, b'upstream failure fallback fixture\r')
        self.completed()
        self.assertEqual(self.models(), ['host-model', 'two-model'])
        self.assertEqual(len([event for event in self.owner.events()
                              if event['type'] == 'turn_fallback_started']), 1)

    def resume_fallback(self):
        self.disable_turn_retries()
        self.command('/fallback fake/two-model/high:100000')

        def respond(handler, request, sequence):
            if sequence == 1:
                return self.deny(handler, sequence)
            self.entered.set()
            self.release.wait(10)
            try:
                self.provider.reply(handler, self.provider.response_body(sequence, 'old').encode(),
                                    close_header=True)
            except (BrokenPipeError, ConnectionResetError):
                pass

        self.provider.runtime_handler = respond
        os.write(self.owner.initial.master, b'resume fallback fixture\r')
        self.assertTrue(self.entered.wait(5))
        self.assertEqual(self.models(), ['host-model', 'two-model'])
        # Exit retains the unfinished turn, unlike cancelling it with Ctrl-C.
        self.owner.finish(self.owner.initial, b'/exit')
        self.owner.status('stored')
        self.release.set()
        self.provider.runtime_handler = lambda handler, request, sequence: self.provider.reply(
            handler, self.provider.response_body(sequence, 'resumed-fallback').encode(),
            close_header=True)
        resumed = self.owner.start(['--resume', self.owner.sid])
        self.addCleanup(lambda: self.owner.finish(resumed, b'/exit')
                        if resumed.process.poll() is None else None)
        resumed.until(b'resumed-fallback')
        self.completed()
        self.assertEqual(self.models(), ['host-model', 'two-model', 'host-model'])
        os.write(resumed.master, b'next primary turn\r')
        self.completed(2)
        self.assertEqual(self.models()[-1], 'host-model')
        self.owner.finish(resumed, b'/exit')

    def test_unfinished_fallback_returns_to_primary_on_native_checkpoint_resume(self):
        self.resume_fallback()

    def test_unfinished_fallback_returns_to_primary_on_resume_legacy(self):
        self.resume_fallback()

    def test_off_during_fallback_retains_serving_call_and_disables_next_switch(self):
        self.command('/fallback fake/two-model/high')

        def respond(handler, request, sequence):
            if sequence == 1 or sequence == 3:
                return self.deny(handler, sequence)
            self.entered.set()
            self.release.wait(10)
            self.provider.reply(handler, self.provider.response_body(sequence, 'done').encode(),
                                close_header=True)

        self.provider.runtime_handler = respond
        os.write(self.owner.initial.master, b'off during fallback fixture\r')
        self.assertTrue(self.entered.wait(5))
        self.command('/fallback off save', 'configuration saved:')
        self.assertIn('fallback_model = off', self.owner.config.read_text())
        self.release.set()
        self.completed()
        self.command('/retry auto off', 'Automatic retry: OFF')
        os.write(self.owner.initial.master, b'next turn with fallback off\r')
        self.owner.wait_event('turn_failed')
        self.assertEqual(self.models(), ['host-model', 'two-model', 'host-model'])

    def test_cancellation_restores_primary_and_next_turn_can_fallback(self):
        self.command('/fallback fake/two-model/high')

        def respond(handler, request, sequence):
            if request['model'] == 'host-model':
                return self.deny(handler, sequence)
            if sequence == 2:
                self.entered.set()
                self.release.wait(10)
            try:
                self.provider.reply(handler, self.provider.response_body(sequence, 'done').encode(),
                                close_header=True)
            except (BrokenPipeError, ConnectionResetError):
                pass

        self.provider.runtime_handler = respond
        os.write(self.owner.initial.master, b'cancel fallback fixture\r')
        self.assertTrue(self.entered.wait(5))
        os.write(self.owner.initial.master, b'\x03')
        self.owner.wait_event('turn_interrupted')
        self.release.set()
        os.write(self.owner.initial.master, b'new turn after cancel\r')
        self.completed()
        self.assertEqual(self.models(), ['host-model', 'two-model', 'host-model', 'two-model'])

    def test_save_off_resume_and_invalid_selector(self):
        before = self.owner.config.read_text()
        self.command('/fallback fake/two-model/high:0 save', '4000000000')
        self.assertEqual(self.owner.config.read_text(), before)
        self.command('/fallback fake/two-model/high:100000 s', 'configuration saved:')
        saved = self.owner.config.read_text()
        self.assertIn('fallback_model = fake/"two-model"/"high":100000', saved)
        self.assertIn('model = host-model', saved)
        self.command('/fallback off')
        self.owner.finish(self.owner.initial, b'/exit')
        self.owner.status('stored')
        resumed = self.owner.start(['--resume', self.owner.sid])
        resumed.until('›'.encode())
        os.write(resumed.master, b'/fallback\r')
        resumed.until(b'Fallback: off')
        self.owner.finish(resumed, b'/exit')
        fresh = self.owner.start([])
        fresh.until('›'.encode())
        os.write(fresh.master, b'/fallback\r')
        fresh.until(b'Fallback: fake/"two-model"/"high":100000')
        self.owner.finish(fresh, b'/exit')
        self.assertEqual(self.models(), [])


class RefusalAliasTests(unittest.TestCase):
    def test_refusal_aliases_are_terminal_and_explained(self):
        for code, family in TERMINAL_REFUSALS:
            with self.subTest(code=code):
                owner = session.SessionViewTests('runTest')
                owner.setUp()
                try:
                    owner.provider.runtime_handler = (
                        lambda handler, request, sequence, value=code: refuse(
                            owner.provider, handler, sequence, value))
                    os.write(owner.initial.master, b'/fallback fake/two-model/high\r')
                    owner.initial.until(b'Fallback: fake/"two-model"/"high"', 5)
                    os.write(owner.initial.master, b'refusal alias fixture\r')
                    owner.wait_event('turn_failed')
                    self.assertEqual([request['model'] for request in owner.provider.requests],
                                     ['host-model'])
                    failed = [event['data'] for event in owner.events()
                              if event['type'] == 'response_failed'][-1]
                    self.assertIn(family, failed['message'])
                    self.assertIn('not retried or sent to another model', failed['message'])
                finally:
                    owner.tearDown()


if __name__ == '__main__':
    unittest.main()
