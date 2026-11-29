#!/usr/bin/env python3
"""Check token usage through chat HTTP and a Responses upstream."""

import argparse
from collections import Counter
from concurrent.futures import ThreadPoolExecutor
from contextlib import ExitStack, contextmanager
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
from pathlib import Path
import runpy
import subprocess
import threading
import uuid


QUOTA = runpy.run_path(str(Path(__file__).with_name('test-personal-token-quota.py')))
SUITE = QUOTA['SUITE']
HOST = QUOTA['HOST']
require = QUOTA['require']
question = QUOTA['question']
snapshot = QUOTA['snapshot']
stream = QUOTA['stream']

FULL_USAGE = {
    'input_tokens': 12,
    'input_tokens_details': {'cached_tokens': 7},
    'output_tokens': 6,
    'output_tokens_details': {'reasoning_tokens': 4, 'safety_tokens': 1},
    'total_tokens': 18,
}
TERMINAL_RESPONSES = {
    'length': {
        'status': 'incomplete',
        'incomplete_details': {'reason': 'max_output_tokens'},
        'usage': {'input_tokens': 9, 'output_tokens': 5,
                  'input_tokens_details': {'cached_tokens': 3},
                  'output_tokens_details': {'reasoning_tokens': 2}},
    },
    'upstream-failed': {
        'status': 'failed',
        'error': {'code': 'server_error', 'message': 'upstream failed'},
        'usage': {'input_tokens': 8, 'output_tokens': -1, 'total_tokens': '8'},
    },
    'details-only': {
        'status': 'completed',
        'usage': {'input_tokens_details': {'cached_tokens': 7},
                  'output_tokens_details': {'reasoning_tokens': 4, 'safety_tokens': 2}},
    },
    'zero': {'status': 'completed', 'usage': {'total_tokens': 0}},
    'not-reported': {'status': 'completed', 'usage': None},
}


class Model(BaseHTTPRequestHandler):
    def log_message(self, *_):
        pass

    def do_POST(self):
        if self.path != '/v1/responses':
            self.send_error(404)
            return
        request = json.loads(self.rfile.read(int(self.headers['Content-Length'])))
        content = request['input'][0]['content']
        self.server.calls[content] += 1
        if request['stream']:
            self.send_stream(content)
            return
        body = {
            'status': 'completed',
            'usage': FULL_USAGE,
            'output': [{
                'type': 'message',
                'content': [{'type': 'output_text', 'text': 'answer'}],
            }],
        }
        if content == 'bad-body':
            body.update(usage={'total_tokens': 10}, output=None)
        self.send_response(200)
        self.send_header('Content-Type', 'application/json')
        self.end_headers()
        self.wfile.write(json.dumps(body).encode())

    def send_stream(self, content):
        self.send_response(200)
        self.send_header('Content-Type', 'text/event-stream')
        self.end_headers()
        self.event('response.created', response={'status': 'in_progress', 'usage': None})
        self.event('response.output_text.delta', delta='answer')
        if content == 'cutoff':
            return
        terminal = TERMINAL_RESPONSES.get(content, {'status': 'completed', 'usage': FULL_USAGE})
        self.event(f"response.{terminal['status']}", response=terminal)

    def event(self, kind, **data):
        payload = json.dumps({'type': kind, **data})
        self.wfile.write(f'event: {kind}\ndata: {payload}\n\n'.encode())


@contextmanager
def model_server():
    with ThreadingHTTPServer((HOST, 0), Model) as model:
        model.calls = Counter()
        thread = threading.Thread(target=model.serve_forever, kwargs={'poll_interval': 0.05})
        thread.start()
        try:
            yield model
        finally:
            model.shutdown()
            thread.join()


def nonstream(chat, model):
    request = question(chat, 'nonstream')
    reply, _ = chat.api('/api/chat', 200, request)
    require(reply['reply'] == 'answer' and reply['finish_reason'] == 'stop', f'unexpected reply {reply}')
    snapshot(chat, 18)
    replay, _ = chat.api('/api/chat', 200, request)
    require(replay == reply and model.calls['nonstream'] == 1, 'replay changed the reply or invoked the model')
    snapshot(chat, 18)


def completion_gate(chat, model):
    request = question(chat, 'stream', stream=True)
    with stream(chat, request) as events:
        initial = list(events)
    require([kind for kind, _ in initial] == ['meta', 'delta', 'done'], f'unexpected stream {initial}')
    require(initial[-1][1]['finish_reason'] == 'stop', f'unexpected completion {initial[-1]}')

    data, _ = chat.api('/api/token-usage', 200)
    recover_at = data['personal']['recover_at']
    require(isinstance(recover_at, int), f'completed stream did not exhaust quota: {data}')
    snapshot(chat, 18, limit=18, recover_at=recover_at)

    with stream(chat, request) as events:
        replay = list(events)
    require(replay == initial and model.calls['stream'] == 1, f'replay changed the stream {replay}')
    snapshot(chat, 18, limit=18, recover_at=recover_at)

    error, _ = chat.api('/api/chat', 429, question(chat, 'blocked'))
    require(error['code'] == 'personal_token_quota_exceeded' and error['recover_at'] == recover_at,
            f'unexpected quota error {error}')
    require(model.calls['blocked'] == 0, 'request over quota reached the model')


def incomplete(chat, model):
    request = question(chat, 'length', stream=True)
    with stream(chat, request) as events:
        received = list(events)
    require([kind for kind, _ in received] == ['meta', 'delta', 'done'], f'unexpected stream {received}')
    completion = received[-1][1]
    require(completion['finish_reason'] == 'length' and completion['truncated'],
            f'unexpected completion {completion}')
    snapshot(chat, 14)

    regenerate = {key: value for key, value in request.items() if key != 'content'}
    regenerate.update(request_id=uuid.uuid4().hex, stream=False,
                      regenerate_message_id=completion['user_message_id'])
    reply, _ = chat.api('/api/chat', 200, regenerate)
    require(reply['assistant_message_id'] != completion['assistant_message_id'] and model.calls['length'] == 2,
            f'regeneration did not return a fresh reply: {reply}')
    snapshot(chat, 32)


def upstream_failed(chat, _model):
    with stream(chat, question(chat, 'upstream-failed', stream=True)) as events:
        received = list(events)
    require([kind for kind, _ in received] == ['meta', 'delta', 'error'], f'unexpected stream {received}')
    require(received[-1][1]['code'] == 'generation_failed', f'unexpected failure {received[-1]}')
    snapshot(chat, 8, missing=True)


def details_only(chat, _model):
    with stream(chat, question(chat, 'details-only', stream=True)) as events:
        received = list(events)
    require(received[-1][0] == 'done', f'unexpected stream {received}')
    snapshot(chat, 13, missing=True)


def bad_body(chat, _model):
    chat.api('/api/chat', 502, question(chat, 'bad-body'))
    snapshot(chat, 10)


def not_reported(chat, _model):
    with stream(chat, question(chat, 'not-reported', stream=True)) as events:
        received = list(events)
    require(received[-1][0] == 'done', f'unexpected stream {received}')
    snapshot(chat, 0, missing=True)


def cutoff(chat, _model):
    with stream(chat, question(chat, 'zero', stream=True)) as events:
        received = list(events)
    require(received[-1][0] == 'done', f'unexpected stream {received}')
    snapshot(chat, 0)

    with stream(chat, question(chat, 'cutoff', stream=True)) as events:
        received = list(events)
    require([kind for kind, _ in received] == ['meta', 'delta', 'error'], f'unexpected stream {received}')
    snapshot(chat, 0, missing=True)


CASES = {'nonstream': nonstream, 'completion-gate': completion_gate,
         'incomplete': incomplete, 'upstream-failed': upstream_failed,
         'details-only': details_only, 'bad-body': bad_body, 'not-reported': not_reported, 'cutoff': cutoff}


def run_backend(name, binary, ports, cases):
    failures = 0
    for case in cases:
        with model_server() as model:
            models = [{'provider': 'deepseek', 'model': 'deepseek-flash', 'api': 'openai-responses',
                       'base_url': f'http://{HOST}:{model.server_port}/v1', 'api_key': 'local-test'}]
            try:
                options = {'personal_token_quota': 18} if case == 'completion-gate' else None
                with SUITE['chat_server'](binary, model, *ports, models=models, server_options=options) as chat:
                    CASES[case](chat, model)
            except Exception as error:
                print(f'FAIL {name}/{case}: {error}', flush=True)
                failures += 1
            else:
                print(f'PASS {name}/{case}', flush=True)
    return failures


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--reactor', type=Path, required=True)
    parser.add_argument('--proactor', type=Path, required=True)
    parser.add_argument('--case', action='append', choices=CASES)
    args = parser.parse_args()
    backends = {name: getattr(args, name).resolve() for name in ('reactor', 'proactor')}
    for name, binary in backends.items():
        actual = subprocess.check_output([binary, '--network-backend'], text=True, timeout=5).strip()
        require(actual == name, f'--{name} received a {actual} binary')
    cases = args.case or CASES
    with ExitStack() as stack, ThreadPoolExecutor(max_workers=2) as pool:
        ports = SUITE['start_databases'](stack)
        futures = [pool.submit(run_backend, name, binary, ports, cases) for name, binary in backends.items()]
        failures = sum(future.result() for future in futures)
    print(f'{2 * len(cases) - failures} passed, {failures} failed')
    return int(failures > 0)


if __name__ == '__main__':
    raise SystemExit(main())
