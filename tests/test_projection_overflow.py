#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Model changes recover bounded requests from an incompatible compacted archive."""
import copy
import hashlib
import json
import os
import select
import subprocess
import sys
import tempfile
import threading
import time
from pathlib import Path

from store_history import create_legacy, read_events
from test_remote_terminal import RemoteProcess
from test_session_listing import canonical
from tmux_terminal import FakeResponses, write_irc_config


def expand_history(journal, turns, answer_bytes=2 * 1024 * 1024 - 128):
    events = read_events(journal)
    template = [e for e in events if e['type'] in (
        'turn_started', 'response_started', 'response_completed', 'turn_completed')]
    assert len(template) == 4, [e['type'] for e in events]
    ids = {template[0]['data']['turn_id'], template[1]['data']['response_id'],
           template[-1]['data']['final_item_id']}
    previous = events[-1]
    with journal.open('ab') as out:
        for turn in range(2, turns):
            replacements = {old: hashlib.md5(f'{turn}:{old}'.encode()).hexdigest() for old in ids}
            for source in template:
                data = copy.deepcopy(source['data'])
                for key, value in data.items():
                    if isinstance(value, str) and value in replacements:
                        data[key] = replacements[value]
                if source['type'] == 'turn_started':
                    data['turn_number'] = turn
                    data['text'] = f'fixture question {turn}'
                if source['type'] == 'response_completed':
                    item, = data['items']
                    item['local_item_id'] = replacements[item['local_item_id']]
                    item['text'] = f'fixture answer {turn}: ' + 'x' * answer_bytes
                event = dict(data=data, prev_sha256=previous['event_sha256'],
                             seq=previous['seq'] + 1, session_id=previous['session_id'],
                             time_ms=previous['time_ms'] + 1, type=source['type'], v=previous['v'])
                if 'checkpoint_offset' in previous:
                    event['checkpoint_offset'] = previous['checkpoint_offset']
                def encode():
                    return canonical(event).encode()
                event['event_sha256'] = hashlib.sha256(encode()).hexdigest()
                out.write(encode() + b'\n')
                previous = event


def check(binary, native, turns=20, context=12000000, exact=False, reject_restored=False):
    provider = FakeResponses()
    summaries = []
    counts = []
    rejected = []
    restoration = ('Earlier compacted context is unavailable under the selected '
                   'provider binding.')
    rebase = turns == 26 or reject_restored

    def count(handler, request):
        counts.append(request)
        provider.reply(handler, json.dumps({
            'object': 'response.input_tokens', 'input_tokens': 42000,
        }).encode(), 'application/json')

    provider.runtime_count_handler = count
    def compact(handler, request):
        summaries.append(request)
        provider.reply(handler, json.dumps({'object': 'response.compaction', 'output': [
            {'type': 'compaction', 'encrypted_content': f'opaque-{request["model"]}'}]
        }).encode(), 'application/json')
    provider.runtime_compact_handler = compact
    def respond(handler, request, sequence):
        if reject_restored and any(restoration in str(item.get('content', ''))
                                   for item in request['input']):
            rejected.append(request)
            provider.reply(handler, json.dumps({'error': {'type': 'invalid_request_error',
                'code': 'context_length_exceeded', 'message': 'fixture archive exceeds context'}
            }).encode(), 'application/json', 400)
            return
        provider.reply(handler, provider.response_body(sequence, 'fixture finished').encode())

    provider.runtime_handler = respond
    try:
        with tempfile.TemporaryDirectory(prefix='snag-projection-overflow-') as directory:
            root = Path(directory).resolve()
            state, config = root / 'state', root / 'config.ini'
            write_irc_config(config, provider.port, 'host-model')
            config.write_text(config.read_text().replace('native_compaction = false',
                'native_compaction = true').replace(
                '[agent]\n', '[agent]\nmax_turn_retries=0\n').replace(
                '[ui]\n', '[ui]\nresume_history_turns=0\n'))
            if exact:
                config.write_text(config.read_text().replace(
                    'exact_token_count = false', 'exact_token_count = true'))
            env = {**os.environ, 'HOME': str(root), 'SNAJPAGENT_IRC_UI_KEY': 'irc-ui-secret'}
            prefix = [str(binary), '--config', str(config), '--dotdir', str(state)]
            journal = create_legacy(state, root, 'fake', 'host-model')
            sid = journal.parent.name
            def run(*args):
                result = subprocess.run([*prefix, '--resume', sid, *args], cwd=root, env=env,
                                        capture_output=True, timeout=60)
                assert result.returncode == 0, result.stderr.decode(errors='replace')[-3000:]
                return result
            run('-e', '--', 'seed question')
            expand_history(journal, turns)
            print('oversized fixture archive ready', flush=True)
            if native:
                result = subprocess.run([str(binary), 'convert', '--dotdir', str(state)],
                                        cwd=root, env=env, capture_output=True, timeout=60)
                assert result.returncode == 0, result.stderr
                journal = journal.with_name('journal.bin')
            child = RemoteProcess(root, [*prefix, '--resume', sid], wrapped=None,
                                  extra_env=env, winsize=(24, 100))
            try:
                child.until('›'.encode(), timeout=30)
                print('compact owner ready', flush=True)
                old_compacts = 5 if turns == 26 else 1
                for _ in range(old_compacts):
                    child.output.clear()
                    os.write(child.master, b'/compact\r')
                    child.until(b'Compacted', timeout=30)
                print('old binding compacted', flush=True)
                os.write(child.master, b'/exit\r')
                child.wait(0)
            finally:
                child.close()
            assert len(summaries) == old_compacts, len(summaries)
            # A different binding restores ordinary archive text. Only a real
            # wire overflow or token measurement can require its reduction.
            run('-e', '--', 'same model continuation')
            assert restoration not in json.dumps(provider.requests[-1]['body']['input'])
            assert any(i.get('encrypted_content') == 'opaque-host-model'
                       for i in provider.requests[-1]['body']['input']), (
                [(e['type'], e['data'].get('source_seq'), e['data'].get('reason'))
                 for e in read_events(journal) if e['type'].startswith('compaction_') or
                 e['type'] == 'context_rebased'],
                [(len(json.dumps(r).encode()), len(r['input'])) for r in summaries])
            result = run('-m', f'fake/two-model/high:{context}', '-e', '--',
                         'new model continuation')
            request = provider.requests[-1]['body']
            if rebase:
                assert len(summaries) == old_compacts, 'automatic fitting rewound the checkpoint'
                assert len(rejected) == int(reject_restored)
                assert 'fixture answer ' not in json.dumps(request['input'])
                assert 'read_session_history' in json.dumps(request['input'])
            elif turns in (3, 14):
                assert json.dumps(request['input']).count(restoration) == 1, (
                    'archive restoration lacks one explicit binding notice', turns, native)
                assert len(summaries) == old_compacts, (
                    'byte estimate forced token-budget compaction', len(summaries), exact)
                request_bytes = len(json.dumps(request).encode())
                if turns == 14 or context == 100000:
                    assert request_bytes > context * 4, (request_bytes, context)
                if exact:
                    assert any(r['input'] == request['input'] for r in counts)
            else:
                assert b'Compacted' in result.stderr + result.stdout
                assert len(summaries) >= 2
            assert all(len(json.dumps(r).encode()) < 12 * 1024 * 1024 for r in summaries)
            assert request['model'] == 'two-model'
            assert 'new model continuation' in json.dumps(request['input'])
            assert 'opaque-host-model' not in json.dumps(request['input'])
            events = read_events(journal)
            rebases = [event for event in events if event['type'] == 'context_rebased']
            assert len(rebases) == int(rebase), rebases
            if turns == 20:
                assert 'opaque-two-model' in json.dumps(request['input'])
            assert not any(e['type'] in ('turn_failed', 'turn_recovery') for e in events)
            assert events[-1]['type'] != 'turn_failed'
            assert provider.failure is None, provider.failure
            print('projection recovery', 'native' if native else 'legacy', turns,
                  'exact' if exact else 'unknown', 'PASS', flush=True)
    finally:
        provider.close()


def check_source_fit(binary, native, exact, reject_all=False, model_switch=None):
    provider = FakeResponses()
    sources, compacts = [], []
    hard, target = 12000000, 80000

    def fits(request):
        size = len(json.dumps(request['input'], separators=(',', ':')).encode())
        if not any(item.get('type') == 'compaction' for item in request['input']):
            sources.append(size)
        return not reject_all and size <= target

    def count(handler, request):
        if model_switch and any(item.get('role') == 'system' for item in request['input']):
            provider.reply(handler, json.dumps({'object': 'response.input_tokens',
                'input_tokens': 42 if request['model'] == 'host-model' else 42000
            }).encode(), 'application/json')
            return
        provider.reply(handler, json.dumps({'object': 'response.input_tokens',
            'input_tokens': 42 if fits(request) else hard + 1}).encode(), 'application/json')

    def compact(handler, request):
        compacts.append(request)
        if not exact and not fits(request):
            provider.reply(handler, json.dumps({'error': {'type': 'invalid_request_error',
                'code': 'context_length_exceeded', 'message': 'fixture source too large'}}).encode(),
                'application/json', 400)
        else:
            provider.reply(handler, json.dumps({'object': 'response.compaction', 'output': [
                {'type': 'compaction', 'encrypted_content': 'fitting-prefix'}]}).encode(),
                'application/json')

    provider.runtime_handler = lambda h, r, n: provider.reply(
        h, provider.response_body(n, 'seed answer').encode())
    provider.runtime_count_handler = lambda h, r: provider.reply(h, json.dumps({
        'object': 'response.input_tokens', 'input_tokens': 42}).encode(), 'application/json')
    try:
        with tempfile.TemporaryDirectory(prefix='snag-source-fit-') as directory:
            root = Path(directory).resolve()
            state, config = root / 'state', root / 'config.ini'
            write_irc_config(config, provider.port, 'host-model')
            config.write_text(config.read_text().replace('native_compaction = false',
                'native_compaction = true').replace('[ui]\n', '[ui]\nresume_history_turns=0\n'))
            if exact:
                config.write_text(config.read_text().replace(
                    'exact_token_count = false', 'exact_token_count = true'))
            env = {**os.environ, 'PAGER': '', 'HOME': str(root),
                   'SNAJPAGENT_IRC_UI_KEY': 'irc-ui-secret'}
            prefix = [str(binary), '--config', str(config), '--dotdir', str(state)]
            journal = create_legacy(state, root, 'fake', 'host-model')
            sid = journal.parent.name
            seed = subprocess.run([*prefix, '--resume', sid, '-e', '--', 'seed question'],
                                  cwd=root, env=env, capture_output=True, timeout=30)
            assert seed.returncode == 0, seed.stderr
            expand_history(journal, 40 if model_switch else 2200, answer_bytes=5000)
            archive_tail = read_events(journal)[-1]['seq']
            if native:
                result = subprocess.run([str(binary), 'convert', '--dotdir', str(state)],
                                        cwd=root, env=env, capture_output=True, timeout=60)
                assert result.returncode == 0, result.stderr
                journal = journal.with_name('journal.bin')
            provider.runtime_count_handler = count
            provider.runtime_compact_handler = compact
            if model_switch:
                config.write_text(config.read_text().replace('auto_compact_input_tokens = 0',
                    'auto_compact_input_tokens = 40000'))
                if model_switch == 'resume':
                    resumed = subprocess.run([*prefix, '--resume', sid, '-m',
                        'fake/two-model/high:100000', '-e', '--', 'continue after model switch'],
                        cwd=root, env=env, capture_output=True, timeout=30)
                    assert resumed.returncode == 0, resumed.stderr
                else:
                    assert model_switch == 'active'
                    held, release = threading.Event(), threading.Event()

                    def respond(handler, request, sequence):
                        if request['model'] == 'two-model':
                            body = provider.response_body(sequence, 'active switch finished')
                        elif not any(item.get('type') == 'function_call_output'
                                     for item in request['input']):
                            body = provider.function_body(sequence, 'active_switch_tool',
                                'exec_command', {'command': 'printf active-tool-progress',
                                                 'yield_ms': 1000})
                        else:
                            held.set()
                            release.wait(15)
                            body = provider.response_body(sequence, 'old model released')
                        try:
                            provider.reply(handler, body.encode(), close_header=True)
                        except (BrokenPipeError, ConnectionResetError):
                            pass

                    provider.runtime_handler = respond
                    child = RemoteProcess(root, [*prefix, '--resume', sid], wrapped=None,
                                          extra_env=env, winsize=(24, 180))
                    try:
                        child.until('›'.encode(), timeout=10)
                        child.output.clear()
                        os.write(child.master, b'continue after model switch\r')
                        deadline = time.monotonic() + 15
                        while not held.is_set() and time.monotonic() < deadline:
                            child.remember_children()
                            if select.select([child.master], [], [], .05)[0]:
                                child.output.extend(os.read(child.master, 65536))
                        assert held.is_set(), bytes(child.output)
                        os.write(child.master, b'/model fake/two-model/high:100000\r')
                        child.until(b'finished', timeout=15)
                        child.until_after(b'finished', '›'.encode(), timeout=10)
                        os.write(child.master, b'/exit\r')
                        child.wait(0)
                    finally:
                        release.set()
                        child.close()
                events = read_events(journal)
                completed = [e for e in events if e['type'] == 'compaction_completed']
                assert len(completed) == 1, ('repeated proactive compaction', len(completed))
                assert completed[0]['seq'] < next(e['seq'] for e in events
                    if e['type'] == 'response_started' and e['data']['model'] == 'two-model')
                request = provider.requests[-1]['body']
                assert request['model'] == 'two-model'
                assert 'fitting-prefix' in json.dumps(request['input'])
                assert 'fixture answer 39:' in json.dumps(request['input'])
                assert 'continue after model switch' in json.dumps(request['input'])
                if model_switch == 'active':
                    assert 'active-tool-progress' in json.dumps(request['input'])
                    active_turn = [e for e in events if e['type'] == 'turn_started'][-1]
                    active_events = [e for e in events if e['seq'] > active_turn['seq']]
                    assert len([e for e in active_events if e['type'] == 'tool_finished']) == 1
                    assert len([e for e in active_events if e['type'] == 'turn_completed']) == 1
                    assert not any(e['type'] == 'response_completed' and
                        completed[0]['seq'] < e['seq'] < next(start['seq'] for start in events
                        if start['type'] == 'response_started' and
                        start['data']['model'] == 'two-model') for e in active_events)
                assert not any(e['type'] in ('context_rebased', 'turn_failed') for e in events)
                assert provider.failure is None, provider.failure
                print('model switch', model_switch, 'native' if native else 'legacy',
                      'continues after one proactive prefix: PASS', flush=True)
                return
            child = RemoteProcess(root, [*prefix, '--resume', sid], wrapped=None,
                                  extra_env=env, winsize=(24, 180))
            try:
                child.until('›'.encode(), timeout=10)
                child.output.clear()
                os.write(child.master, f'/context {hard}\r'.encode())
                child.until_after(b'selected=12000000', '›'.encode(), timeout=10)
                child.output.clear()
                os.write(child.master, b'/compact\r')
                deadline = time.monotonic() + 60
                while time.monotonic() < deadline:
                    child.remember_children()
                    if select.select([child.master], [], [], .05)[0]:
                        child.output.extend(os.read(child.master, 65536))
                    output = bytes(child.output)
                    if b'Compacted' in output or b'previous context retained' in output:
                        break
                assert b'Compacted' in output or b'previous context retained' in output, output
                os.write(child.master, b'/exit\r')
                child.wait(0)
            finally:
                child.close()
            events = read_events(journal)
            completed = [e for e in events if e['type'] == 'compaction_completed']
            assert len(sources) > 8, ('fitting prefix abandoned after eight attempts', sources)
            assert sources[-1] < target, sources
            assert len(sources) <= sources[0].bit_length() + 1, sources
            assert all(a > b for a, b in zip(sources, sources[1:])), sources
            assert len(completed) == (0 if reject_all else 1), completed
            assert len(provider.requests) == 1, 'manual fitting created an ordinary response'
            assert not any(e['type'] in ('context_rebased', 'turn_failed') for e in events)
            if not reject_all:
                assert 'seed question' in json.dumps(compacts[-1]['input'])
                started = [e for e in events if e['type'] == 'compaction_started'][-1]['data']
                assert started['source_seq'] < archive_tail
            elif exact:
                assert not compacts
            provider.runtime_count_handler = lambda h, r: provider.reply(h, json.dumps({
                'object': 'response.input_tokens', 'input_tokens': 42}).encode(), 'application/json')
            resumed = subprocess.run([*prefix, '--resume', sid, '-e', '--', 'continue after fit'],
                                     cwd=root, env=env, capture_output=True, timeout=30)
            assert resumed.returncode == 0, resumed.stderr
            final_input = json.dumps(provider.requests[-1]['body']['input'])
            assert 'fixture answer 2199:' in final_input, 'fitting discarded uncovered history'
            assert ('fitting-prefix' in final_input) == (not reject_all)
            assert 'continue after fit' in final_input
            assert provider.failure is None, provider.failure
            print('source fitting', 'native' if native else 'legacy',
                  'exact' if exact else 'rejected', 'irreducible' if reject_all else 'fits',
                  'PASS', flush=True)
    finally:
        provider.close()


def check_capacity_recovery(binary, native, mode, switch=False, reject_all=False, tool_turns=1,
                            restart=False):
    provider = FakeResponses()
    compacts, ordinary, rejected = [], [], []
    hard = 54000
    seeded = False
    tool_calls = 0
    compact_held, release_compact = threading.Event(), threading.Event()

    def size(request):
        return (len(json.dumps(request['input'], separators=(',', ':')).encode()) + 3) // 4

    def reject(handler):
        provider.reply(handler, json.dumps({'error': {'type': 'invalid_request_error',
            'code': 'context_length_exceeded', 'message': 'fixture context capacity exceeded'}
        }).encode(), 'application/json', 400)

    def count(handler, request):
        if seeded and mode == 'counter_rejection' and any(
                i.get('role') == 'system' for i in request['input']) and size(request) > hard:
            rejected.append(request)
            reject(handler)
            return
        provider.reply(handler, json.dumps({'object': 'response.input_tokens',
            'input_tokens': size(request)}).encode(), 'application/json')

    def compact(handler, request):
        compacts.append(request)
        if restart and len(compacts) == 1:
            compact_held.set()
            assert release_compact.wait(20), 'owner did not exit during capacity compaction'
        try:
            provider.reply(handler, json.dumps({'object': 'response.compaction', 'output': [
                {'type': 'compaction', 'encrypted_content': 'capacity-checkpoint'}]}).encode(),
                'application/json')
        except (BrokenPipeError, ConnectionResetError):
            if not (restart and request is compacts[0]):
                raise

    def respond(handler, request, sequence):
        nonlocal tool_calls
        if not request.get('tools'):
            compacts.append(request)
            body = provider.response_body(sequence, 'capacity-checkpoint')
        elif not seeded:
            body = provider.response_body(sequence, 'seed answer')
        else:
            ordinary.append(request)
            if request['model'] != 'one-model' and (reject_all or (
                    mode in ('rejection', 'estimated_rejection') and size(request) > hard)):
                rejected.append(request)
                reject(handler)
                return
            if tool_calls < tool_turns:
                tool_calls += 1
                body = provider.function_body(sequence, f'capacity-read-{tool_calls}', 'read_file',
                                              {'path': str(fixture)})
            else:
                body = provider.response_body(sequence, 'capacity recovered')
        # Synthetic expanded history has no trustworthy cumulative input count.
        # Do not let the seed's one-token fixture usage anchor that archive.
        body = body.replace('"input_tokens":1,', '"input_tokens":null,').replace(
            '"total_tokens":2', '"total_tokens":null')
        provider.reply(handler, body.encode())

    provider.runtime_handler = respond
    provider.runtime_count_handler = count
    provider.runtime_compact_handler = compact
    try:
        with tempfile.TemporaryDirectory(prefix='snag-capacity-recovery-') as directory:
            root = Path(directory).resolve()
            state, config = root / 'state', root / 'config.ini'
            fixture = root / 'input.txt'
            fixture.write_text('retained capacity tool result ' + 'tool-data ' * 600)
            write_irc_config(config, provider.port, 'host-model')
            text = config.read_text().replace('[agent]\n',
                '[agent]\nmax_turn_retries=0\nfallback_model=fake/one-model/medium:100000\n')
            if native:
                text = text.replace('native_compaction = false', 'native_compaction = true')
            if mode in ('exact', 'counter_rejection'):
                text = text.replace('exact_token_count = false', 'exact_token_count = true')
            config.write_text(text)
            env = {**os.environ, 'HOME': str(root), 'SNAJPAGENT_IRC_UI_KEY': 'irc-ui-secret'}
            prefix = [str(binary), '--config', str(config), '--dotdir', str(state)]
            journal = create_legacy(state, root, 'fake', 'host-model')
            sid = journal.parent.name
            result = subprocess.run([*prefix, '--resume', sid, '-e', '--', 'seed question'],
                                    cwd=root, env=env, capture_output=True, timeout=30)
            assert result.returncode == 0, result.stderr
            expand_history(journal, 90, answer_bytes=10000)
            if native:
                result = subprocess.run([str(binary), 'convert', '--dotdir', str(state)],
                                        cwd=root, env=env, capture_output=True, timeout=30)
                assert result.returncode == 0, result.stderr
                journal = journal.with_name('journal.bin')
            before = read_events(journal)[-1]['seq']
            if switch:
                child = RemoteProcess(root, [*prefix, '--resume', sid], wrapped=None,
                                      extra_env=env)
                try:
                    child.until(b'host-model', timeout=30)
                    child.output.clear()
                    os.write(child.master, b'/compact\r')
                    child.until(b'Compacted', timeout=30)
                    os.write(child.master, b'/exit\r')
                    child.wait(0)
                finally:
                    child.close()
                before = read_events(journal)[-1]['seq']
            if mode in ('estimated', 'estimated_rejection'):
                config.write_text(config.read_text().replace('auto_compact_input_tokens = 0',
                                                            'auto_compact_input_tokens = 40000'))
            seeded = True
            model = 'two-model' if switch else 'host-model'
            launch = [*prefix, '--resume', sid, '-m', f'fake/{model}/medium:60000']
            if restart:
                child = RemoteProcess(root, launch, wrapped=None, extra_env=env, winsize=(24, 180))
                try:
                    child.until('›'.encode(), timeout=10)
                    os.write(child.master, b'first capacity attempt\r')
                    assert compact_held.wait(15), 'first rejection did not start fitting'
                    child.output.clear()
                    os.write(child.master, b'\x03')
                    child.until_after(b'turn interrupted', '›'.encode(), timeout=15)
                    os.write(child.master, b'/exit\r')
                    child.wait(0)
                finally:
                    release_compact.set()
                    child.close()
                events = [e for e in read_events(journal) if e['seq'] > before]
                assert sum(e['type'] == 'response_capacity_rejected' for e in events) == 1
                assert not any(e['type'] == 'compaction_completed' for e in events)
            result = subprocess.run([*launch, '-e', '--', 'continue capacity fixture'],
                cwd=root, env=env, capture_output=True, timeout=60)
            events = [e for e in read_events(journal) if e['seq'] > before]
            assert not any(e['type'] == 'turn_fallback_started' for e in events), events[-6:]
            assert all(r['model'] == model for r in ordinary), [r['model'] for r in ordinary]
            completed = [e for e in events if e['type'] == 'compaction_completed']
            if switch and mode == 'estimated':
                assert not completed, 'soft threshold needlessly replaced a checkpoint'
                if native:
                    assert 'fixture answer 89:' in json.dumps(ordinary[0]['input'])
            elif mode == 'estimated':
                first = next(e['seq'] for e in events if e['type'] == 'response_started')
                before_first = sum(e['seq'] < first for e in completed)
                assert before_first == 1, ('speculative compaction delayed response', before_first)
                assert 'fixture answer 89:' in json.dumps(ordinary[0]['input'])
            elif mode in ('exact', 'counter_rejection'):
                assert len(completed) >= 2, (
                    'must fit in multiple stages', len(completed), result.stderr)
            else:
                assert len(completed) == (2 if mode == 'estimated_rejection' else 1), (
                    'unmeasured capacity recovery kept summarizing', len(completed))
                assert len(rejected) == (3 if reject_all else 2), len(rejected)
            starts = [e for e in events if e['type'] == 'compaction_started']
            if mode == 'estimated_rejection':
                # A confirmed rejection gets another fitting step if needed,
                # but a successful checkpoint already pays the proactive cost
                # for this pending response. Do not follow it with a soft pass.
                fitted = False
                for event in events:
                    if event['type'] == 'compaction_started':
                        assert event['data']['reason'] != 'proactive' or not fitted, (
                            'speculative compaction after fitting', event['seq'])
                    elif event['type'] == 'compaction_completed':
                        fitted = True
                    elif event['type'] == 'response_started':
                        fitted = False
            cuts = [e['data']['source_seq'] for e in starts[int(restart):]]
            assert all(a < b for a, b in zip(cuts, cuts[1:])), cuts
            assert len(ordinary) < tool_turns + 20, ('repeated capacity loop', len(ordinary))
            if reject_all:
                assert result.returncode == 4, result.stderr
                assert any(e['type'] == 'turn_failed' and e['data']['class'] == 'context'
                           for e in events), events[-4:]
            else:
                assert result.returncode == 0, result.stderr
                assert sum(e['type'] == 'context_rebased' for e in events) == int(
                    mode in ('rejection', 'estimated_rejection'))
                assert any(e['type'] == 'turn_completed' for e in events)
                assert tool_calls == tool_turns, tool_calls
                assert sum(e['type'] == 'tool_finished' for e in events) == tool_turns
                if tool_turns > 1:
                    assert any(cut > before for cut in cuts), 'active tool history never compacted'
                outputs = [i['output'] for i in ordinary[-1]['input']
                           if i.get('type') == 'function_call_output']
                assert any('retained capacity tool result' in r for r in outputs), outputs
                if mode in ('exact', 'counter_rejection'):
                    assert all(size(r) <= hard for r in ordinary), [size(r) for r in ordinary]
                if mode in ('estimated', 'exact'):
                    assert not rejected, len(rejected)
                else:
                    assert rejected, 'fixture did not exercise rejection'
                if mode in ('exact', 'counter_rejection'):
                    first = next(e['seq'] for e in events if e['type'] == 'response_completed')
                    assert sum(e['seq'] < first for e in completed) >= 2
            assert provider.failure is None, provider.failure
            print('capacity stages', 'native' if native else 'summary', mode,
                  'binding switch' if switch else 'same binding',
                  'irreducible' if reject_all else 'recovered', 'PASS', flush=True)
    finally:
        provider.close()


def check_minimal_recovery_usage(binary, mode):
    provider = FakeResponses()
    ordinary, compacts, counts = [], [], []
    active = False
    budget, prior_usage = 54000, 90000
    seed_prompt = 'archived recovery fixture'
    current_prompt = 'current recovery fixture'

    def reply_error(handler, status, code, error_type):
        provider.reply(handler, json.dumps({'error': {'code': code, 'type': error_type,
            'message': code}}).encode(), 'application/json', status)

    def compact(handler, request):
        compacts.append(request)
        reply_error(handler, 429, 'proxy_overloaded', 'rate_limit_error')

    def count(handler, request):
        counts.append(request)
        items = request['input']
        ordinary_request = any(i.get('role') == 'system' for i in items)
        has_result = any(i.get('type') == 'function_call_output' for i in items)
        recovery = seed_prompt not in json.dumps(items)
        oversized = active and ordinary_request and (has_result or recovery)
        provider.reply(handler, json.dumps({'object': 'response.input_tokens',
            'input_tokens': budget + 1 if oversized else 42}).encode(), 'application/json')

    def respond(handler, request, sequence):
        if not active:
            body = provider.response_body(sequence, 'archived answer')
        else:
            ordinary.append(request)
            if len(ordinary) == 1:
                body = provider.functions_body(sequence, [('recovery-tool', 'exec_command',
                    {'command': 'printf recovery-tool-output', 'yield_ms': 1000})],
                    input_tokens=prior_usage)
            elif mode == 'rejected':
                reply_error(handler, 400, 'context_length_exceeded', 'invalid_request_error')
                return
            else:
                body = provider.response_body(sequence, 'recovery finished')
        provider.reply(handler, body.encode())

    provider.runtime_handler = respond
    provider.runtime_compact_handler = compact
    provider.runtime_count_handler = count
    try:
        with tempfile.TemporaryDirectory(prefix='snag-minimal-usage-') as directory:
            root = Path(directory).resolve()
            state, config = root / 'state', root / 'config.ini'
            write_irc_config(config, provider.port, 'host-model')
            text = config.read_text().replace('[agent]\n', '[agent]\nmax_turn_retries=0\n')
            text = text.replace('native_compaction = false', 'native_compaction = true')
            if mode == 'exact':
                text = text.replace('exact_token_count = false', 'exact_token_count = true')
            config.write_text(text)
            env = {**os.environ, 'HOME': str(root), 'SNAJPAGENT_IRC_UI_KEY': 'irc-ui-secret'}
            prefix = [str(binary), '--config', str(config), '--dotdir', str(state)]

            def run(prompt, *args):
                return subprocess.run([*prefix, *args, '-e', '--', prompt], cwd=root, env=env,
                                      capture_output=True, timeout=30)

            result = run(seed_prompt)
            assert result.returncode == 0, result.stderr
            journal, = state.glob('sessions/*/journal.bin')
            before = read_events(journal)[-1]['seq']
            active = True
            result = run(current_prompt, '--resume', journal.parent.name,
                         '-m', 'fake/host-model/medium:60000')
            events = [e for e in read_events(journal) if e['seq'] > before]
            usage = [e['data']['usage']['input_tokens'] for e in events
                     if e['type'] == 'response_completed']
            assert usage and usage[0] == prior_usage, (usage, result.stderr)
            assert len(compacts) == 1, (len(compacts), result.stderr)
            assert sum(e['type'] == 'tool_finished' for e in events) == 1
            assert seed_prompt in json.dumps(ordinary[0]['input'])
            if mode == 'exact':
                assert result.returncode == 4, result.stderr
                assert b'minimal recovery request input count 54001 (exact) exceeds hard budget 54000' in (
                    result.stderr + result.stdout)
                assert len(ordinary) == 1, len(ordinary)
                assert any(current_prompt in json.dumps(r['input']) and
                           seed_prompt not in json.dumps(r['input']) for r in counts)
                assert not any(e['type'] == 'context_rebased' for e in events)
            else:
                assert not counts, counts
                assert len(ordinary) == 2, (len(ordinary), result.stderr)
                recovered = json.dumps(ordinary[-1]['input'])
                assert current_prompt in recovered and seed_prompt not in recovered
                assert sum(e['type'] == 'context_rebased' for e in events) == 1
                started = [e['data'] for e in events if e['type'] == 'response_started']
                assert started[-1]['hard_input_tokens'] == budget, started[-1]
                assert started[-1]['count_method'] == 'unknown'
                assert started[-1]['input_tokens_bound'] == 0
                if mode == 'rejected':
                    assert result.returncode == 4, result.stderr
                    assert any(e['type'] == 'turn_failed' and e['data']['class'] == 'context'
                               for e in events)
                else:
                    assert result.returncode == 0, result.stderr
                    assert any(e['type'] == 'turn_completed' for e in events)
            assert provider.failure is None, provider.failure
            print('minimal recovery usage', mode, 'PASS', flush=True)
    finally:
        provider.close()


if __name__ == '__main__':
    binary = Path(sys.argv[1]).resolve()
    for mode in ('unknown', 'exact', 'rejected'):
        check_minimal_recovery_usage(binary, mode)
    for native in (False, True):
        check(binary, native)
    check(binary, True, 26)
    check(binary, True, 14, 100000, reject_restored=True)
    check(binary, True, 14, 872000)
    check(binary, True, 3, 872000)
    for native in (False, True):
        for exact in (False, True):
            check(binary, native, 3, 100000, exact)

    for native in (False, True):
        for exact in (False, True):
            check_source_fit(binary, native, exact)
    for exact in (False, True):
        check_source_fit(binary, True, exact, reject_all=True)
    for native in (False, True):
        for model_switch in ('resume', 'active'):
            check_source_fit(binary, native, True, model_switch=model_switch)

    for native in (False, True):
        for mode in ('estimated', 'exact', 'rejection', 'counter_rejection', 'estimated_rejection'):
            check_capacity_recovery(binary, native, mode)
        check_capacity_recovery(binary, native, 'estimated', switch=True)
        check_capacity_recovery(binary, native, 'rejection', reject_all=True)
        check_capacity_recovery(binary, native, 'estimated', tool_turns=40)
    check_capacity_recovery(binary, True, 'rejection', restart=True)
