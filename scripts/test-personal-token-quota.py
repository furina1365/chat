#!/usr/bin/env python3
"""Check personal token usage through chat HTTP and a Chat Completions upstream."""

import argparse
from collections import Counter
from concurrent.futures import ThreadPoolExecutor
from contextlib import ExitStack, contextmanager
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import http.client
import json
from pathlib import Path
import runpy
import subprocess
import threading
import time
import uuid


SUITE = runpy.run_path(str(Path(__file__).with_name('test-sse-idle-timeout.py')))
HOST = SUITE['HOST']
require = SUITE['require']


class Model(BaseHTTPRequestHandler):
    def log_message(self, *_):
        pass

    def do_POST(self):
        request = json.loads(self.rfile.read(int(self.headers['Content-Length'])))
        question = request['messages'][0]['content']
        if request['messages'][-1].get('prefix'):
            question = 'continued-' + question
        self.server.calls[question] += 1
        if request['stream']:
            try:
                self.stream(question, request)
            except (BrokenPipeError, ConnectionResetError):
                pass
            return
        if question == 'body-error':
            self.send_response(502)
            self.send_header('Content-Type', 'application/json')
            self.end_headers()
            self.wfile.write(b'{"error":{},"usage":{"prompt_tokens":9}}')
            return
        usage = {'prompt_tokens': 12, 'completion_tokens': 6, 'total_tokens': 18,
                 'prompt_tokens_details': {'cached_tokens': 5},
                 'completion_tokens_details': {'reasoning_tokens': 4}}
        if question == 'detail-only':
            usage = {'prompt_tokens_details': {'cached_tokens': 5},
                     'prompt_cache_hit_tokens': 5, 'prompt_cache_miss_tokens': 7,
                     'completion_tokens_details': {'reasoning_tokens': 4}}
        reason = "length" if question == "capped" else "stop"
        self.send_response(200)
        self.send_header('Content-Type', 'application/json')
        self.end_headers()
        self.wfile.write(json.dumps({'usage': usage, 'choices': [
            {'message': {'content': 'answer'}, 'finish_reason': reason}
        ]}).encode())


    def stream(self, question, request):
        if request.get('stream_options', {}).get('include_usage') is not True:
            self.send_error(400)
            return
        self.send_response(200)
        self.send_header('Content-Type', 'text/event-stream')
        self.end_headers()
        self.event({'choices': [{'delta': {'content': 'answer'}}]})
        ended = {'choices': [{'delta': {}, 'finish_reason': 'stop'}]}
        if question == 'asynchronous-error':
            self.event({'choices': [], 'usage': {'prompt_tokens': 8}})
            self.event({'error': {}, 'usage': {'completion_tokens': 'bad'}})
            return
        if question == 'with-choices':
            self.event({'choices': [], 'usage': {'prompt_tokens': 12, 'completion_tokens': 1}})
            ended['usage'] = {'completion_tokens': 6, 'total_tokens': 18,
                              'completion_tokens_details': {'reasoning_tokens': 4}}
        if question == 'details-after-totals':
            self.event({'choices': [], 'usage': {'prompt_tokens': 12, 'completion_tokens': 6}})
            ended['usage'] = {'prompt_tokens_details': {'cached_tokens': 5},
                              'completion_tokens_details': {'reasoning_tokens': 4}}
        if question in self.server.gates:
            self.server.started[question].set()
            if not self.server.gates[question].wait(5):
                return
        self.event(ended)
        if question == 'detached' or question.startswith('worker-'):
            self.event({'choices': [], 'usage': {'total_tokens': 18}})
        self.wfile.write(b'data: [DONE]\n\n')

    def event(self, value):
        self.wfile.write(('data: ' + json.dumps(value) + '\n\n').encode())


@contextmanager
def model_server():
    with ThreadingHTTPServer((HOST, 0), Model) as model:
        model.calls = Counter()
        model.gates = {key: threading.Event() for key in ('worker-first', 'worker-second')}
        model.started = {key: threading.Event() for key in model.gates}
        thread = threading.Thread(target=model.serve_forever, kwargs={'poll_interval': 0.05})
        thread.start()
        try:
            yield model
        finally:
            for gate in model.gates.values():
                gate.set()
            model.shutdown()
            thread.join()


def snapshot(chat, tokens, *, limit=1_000_000, missing=False, recover_at=None):
    data, _ = chat.api('/api/token-usage', 200)
    view = data['personal']
    require(view == {'confirmed_tokens': tokens, 'limit': limit,
                     'missing_usage': missing, 'recover_at': recover_at}, f'unexpected personal view {view}')


def question(chat, content, *, stream=False):
    data, _ = chat.api('/api/conversations', 201, {'title': content})
    return {'conversation_id': data['conversation']['id'], 'request_id': uuid.uuid4().hex,
            'provider': 'deepseek', 'model': 'deepseek-flash', 'stream': stream, 'content': content}


def nonstream(chat, model):
    anonymous = SUITE['Chat'](chat.port, chat.process)
    anonymous.api('/api/token-usage', 401)
    snapshot(chat, 0)
    request = question(chat, 'nonstream')
    original, _ = chat.api('/api/chat', 200, request)
    snapshot(chat, 18)
    replay, _ = chat.api('/api/chat', 200, request)
    require(replay == original, f'replay changed the saved reply {replay}')
    snapshot(chat, 18)
    require(model.calls['nonstream'] == 1, 'replay made another upstream request')


def personal_limit(chat, model):
    request = question(chat, 'capped')
    reply, _ = chat.api('/api/chat', 200, request)
    data, _ = chat.api('/api/token-usage', 200)
    recover_at = data['personal']['recover_at']
    now = time.time() * 1000
    require(isinstance(recover_at, int) and now + 86_395_000 < recover_at <= now + 86_400_000,
            f'unexpected recovery time: {recover_at}')
    snapshot(chat, 18, limit=18, recover_at=recover_at)
    replay, _ = chat.api('/api/chat', 200, request)
    require(replay == reply and model.calls['capped'] == 1, 'exhaustion blocked completed replay')

    new = question(chat, 'blocked-new')
    for action in [new, {
        **{key: value for key, value in request.items() if key != 'content'},
        'request_id': uuid.uuid4().hex, 'regenerate_message_id': reply['user_message_id'],
    }, {
        'conversation_id': request['conversation_id'], 'request_id': uuid.uuid4().hex, 'stream': False,
        'continue_message_id': reply['assistant_message_id'], 'continue_from': request['request_id'],
    }]:
        error, _ = chat.api('/api/chat', 429, action)
        require(error['code'] == 'personal_token_quota_exceeded' and error['recover_at'] == recover_at,
                f'unexpected quota error {error}')
    conversation, _ = chat.api(f"/api/conversation?id={new['conversation_id']}", 200)
    require(conversation['messages'] == [], f'rejected turn posted messages: {conversation}')
    conversation, _ = chat.api(f"/api/conversation?id={request['conversation_id']}", 200)
    answer = conversation['messages'][-1]
    require(answer['state'] == 'completed' and answer['continue_from'] == request['request_id'],
            f'rejected actions changed the existing answer: {answer}')
    require(sum(model.calls.values()) == 1, f'rejected action contacted the model: {model.calls}')
    snapshot(chat, 18, limit=18, recover_at=recover_at)

    device = SUITE['Chat'](chat.port, chat.process)
    account, _ = chat.api('/api/auth/me', 200)
    _, cookie = device.api('/api/auth/login', 200, {'identifier': account['user']['username'],
                                                    'password': 'isolated SSE regression password'})
    device.cookie = cookie.split(';', 1)[0]
    snapshot(device, 18, limit=18, recover_at=recover_at)

    other_user = SUITE['Chat'](chat.port, chat.process)
    other_user.login()
    snapshot(other_user, 0, limit=18)
    other_user.api('/api/chat', 200, question(other_user, 'other-user'))
    require(model.calls['other-user'] == 1, 'another account was blocked by personal quota')


@contextmanager
def stream(chat, request):
    connection = http.client.HTTPConnection(HOST, chat.port, timeout=6)
    headers = {'Content-Type': 'application/json', 'X-Chat-Request': '1', 'Cookie': chat.cookie}
    try:
        connection.request('POST', '/api/chat', json.dumps(request), headers)
        with connection.getresponse() as response:
            require(response.status == 200 and response.getheader('Content-Type', '').startswith('text/event-stream'),
                    f'missing SSE response: {response.status}')

            def events():
                event = None
                for line in response:
                    if line.startswith(b'event: '):
                        event = line[7:].strip().decode()
                    if line.startswith(b'data: '):
                        yield event, json.loads(line[6:])

            yield events()
    finally:
        connection.close()


def stream_usage(chat, _model):
    for name, total, missing in [('detached', 18, False), ('with-choices', 36, False), ('missing', 36, True)]:
        with stream(chat, question(chat, name, stream=True)) as events:
            received = list(events)
        require([event for event, _ in received] == ['meta', 'delta', 'done'], f'unexpected stream {received}')
        snapshot(chat, total, missing=missing)


def error_usage(chat, _model):
    chat.api('/api/chat', 502, question(chat, 'body-error'))
    snapshot(chat, 9, missing=True)
    with stream(chat, question(chat, 'asynchronous-error', stream=True)) as events:
        received = list(events)
    require([event for event, _ in received] == ['meta', 'delta', 'error'], f'unexpected stream {received}')
    snapshot(chat, 17, missing=True)


def detail_usage(chat, _model):
    with stream(chat, question(chat, 'details-after-totals', stream=True)) as events:
        require(list(events)[-1][0] == 'done', 'later usage details prevented completion')
    snapshot(chat, 18)
    chat.api('/api/chat', 200, question(chat, 'detail-only'))
    snapshot(chat, 34, missing=True)


def queued_limit(chat, model):
    first = question(chat, 'worker-first', stream=True)
    second = question(chat, 'worker-second', stream=True)
    waiting = question(chat, 'worker-queued', stream=True)
    with stream(chat, first) as first_events, stream(chat, second) as second_events:
        require(model.started['worker-first'].wait(3) and model.started['worker-second'].wait(3),
                'workers did not contact the upstream')
        with stream(chat, waiting) as waiting_events:
            model.gates['worker-first'].set()
            require(list(first_events)[-1][0] == 'done', 'first worker failed to settle')
            received = list(waiting_events)
            event, rejection = received[-1]
            require(event == 'error' and rejection['code'] == 'personal_token_quota_exceeded',
                    f'queued request got unexpected stream {received}')
            require(model.calls['worker-queued'] == 0, 'queued request reached the upstream')
        snapshot(chat, 18, limit=18, recover_at=rejection['recover_at'])
        model.gates['worker-second'].set()
        require(list(second_events)[-1][0] == 'done', 'an already dispatched request was stopped')
    data, _ = chat.api('/api/conversation?id=' + waiting['conversation_id'], 200)
    require(data['conversation']['active_message_id'] is None and data['messages'][-1]['state'] == 'failed',
            f'rejected queue task kept its generation slot: {data}')
    usage, _ = chat.api('/api/token-usage', 200)
    snapshot(chat, 36, limit=18, recover_at=usage['personal']['recover_at'])
    require(usage['personal']['recover_at'] >= rejection['recover_at'], 'recovery discarded a later charge')


CASES = {'nonstream': nonstream, 'personal-limit': personal_limit, 'stream-usage': stream_usage,
         'error-usage': error_usage, 'detail-usage': detail_usage, 'queued-limit': queued_limit}


def run_backend(name, binary, databases, cases, model_factory, api, options_by_case):
    failures = 0
    for case, test in cases.items():
        with model_factory() as model:
            models = [{'provider': 'deepseek', 'model': 'deepseek-flash', 'api': api,
                       'base_url': f'http://{HOST}:{model.server_port}/v1', 'api_key': 'local-test'}]
            try:
                options = options_by_case.get(case)
                with SUITE['chat_server'](binary, model, databases, models=models, server_options=options) as chat:
                    test(chat, model)
            except Exception as error:
                print(f'FAIL {name}/{case}: {error}', flush=True)
                failures += 1
            else:
                print(f'PASS {name}/{case}', flush=True)
    return failures


def run_suite(description, cases, model_factory, api, options_by_case):
    parser = argparse.ArgumentParser(description=description)
    parser.add_argument('--reactor', type=Path, required=True)
    parser.add_argument('--proactor', type=Path, required=True)
    parser.add_argument('--case', action='append', choices=cases)
    args = parser.parse_args()
    backends = {name: getattr(args, name).resolve() for name in ('reactor', 'proactor')}
    for name, binary in backends.items():
        actual = subprocess.check_output([binary, '--network-backend'], text=True, timeout=5).strip()
        require(actual == name, f'--{name} received a {actual} binary')
    selected = {case: cases[case] for case in args.case or cases}
    with ExitStack() as stack, ThreadPoolExecutor(max_workers=2) as pool:
        databases = SUITE['start_databases'](stack)
        futures = [pool.submit(run_backend, name, binary, databases, selected, model_factory, api, options_by_case)
                   for name, binary in backends.items()]
        failures = sum(future.result() for future in futures)
    print(f'{2 * len(selected) - failures} passed, {failures} failed')
    return int(failures > 0)


if __name__ == '__main__':
    limit = {'personal_token_quota': 18, 'worker_threads': 2}
    raise SystemExit(run_suite(__doc__, CASES, model_server, 'openai-completions',
                               {'personal-limit': limit, 'queued-limit': limit}))
