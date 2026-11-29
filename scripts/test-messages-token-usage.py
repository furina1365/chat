#!/usr/bin/env python3
"""Check Messages token settlement through chat HTTP and a mock Messages upstream."""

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


QUOTA = runpy.run_path(str(Path(__file__).with_name('test-personal-token-quota.py')))
SUITE = QUOTA['SUITE']
HOST = SUITE['HOST']
require = SUITE['require']
question = QUOTA['question']
snapshot = QUOTA['snapshot']
stream = QUOTA['stream']


class Model(BaseHTTPRequestHandler):
    def log_message(self, *_):
        pass

    def do_POST(self):
        require(self.path == '/v1/messages', f'unexpected upstream path {self.path}')
        request = json.loads(self.rfile.read(int(self.headers['Content-Length'])))
        question = request['messages'][-1]['content']
        self.server.calls[question] += 1
        if not request['stream']:
            self.reply(question)
            return
        self.stream_reply(question)

    def stream_reply(self, question):
        self.send_response(200)
        self.send_header('Content-Type', 'text/event-stream')
        self.end_headers()
        usage = {
            'input_tokens': 30, 'cache_read_input_tokens': 10, 'cache_creation_input_tokens': 5,
            'cache_creation': {'ephemeral_5m_input_tokens': 5}, 'output_tokens': 1,
        }
        if question == 'no-final-output':
            usage = {'input_tokens': 25, 'output_tokens': 1}
        self.event('message_start', message={'content': [], 'usage': usage})
        self.event('content_block_start', index=0, content_block={'type': 'text', 'text': 'answer'})
        self.event('content_block_stop', index=0)
        if question == 'no-final-output':
            self.event('message_delta', delta={'stop_reason': 'end_turn'})
            self.event('message_stop')
            return
        self.event('message_delta', delta={}, usage={'output_tokens': 4, 'cache_read_input_tokens': 11})
        if question == 'interrupted':
            return
        if question == 'error-stream':
            self.event('error', error={'type': 'api_error', 'message': 'mock generation failure'},
                       usage={'output_tokens': 8})
            return
        self.event('message_delta', delta={'stop_reason': 'end_turn'}, usage={
            'output_tokens': 9, 'output_tokens_details': {'thinking_tokens': 3},
        })
        self.event('message_stop')

    def reply(self, question):
        usage = {'input_tokens': 10, 'cache_read_input_tokens': 5, 'cache_creation_input_tokens': 3,
                 'output_tokens': 7, 'cache_creation': {'ephemeral_5m_input_tokens': 3},
                 'output_tokens_details': {'thinking_tokens': 2}}
        body = {'type': 'message', 'content': [{'type': 'text', 'text': 'answer'}], 'stop_reason': 'end_turn'}
        if question == 'zero-body':
            usage = {'input_tokens': 0, 'output_tokens': 0}
        elif question == 'partial-body':
            usage = {'cache_read_input_tokens': 6, 'cache_creation_input_tokens': None, 'output_tokens': 0}
        elif question == 'error-body':
            body = {'type': 'error', 'error': {'type': 'api_error', 'message': 'mock generation failure'}}
            usage = {'input_tokens': 9, 'output_tokens': 4}
        self.send_response(200)
        self.send_header('Content-Type', 'application/json')
        self.end_headers()
        self.wfile.write(json.dumps({**body, 'usage': usage}).encode())

    def event(self, event, **payload):
        data = json.dumps({'type': event, **payload})
        self.wfile.write(f'event: {event}\ndata: {data}\n\n'.encode())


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


def cumulative_limit(chat, model):
    request = question(chat, 'cumulative', stream=True)
    with stream(chat, request) as events:
        received = list(events)
    require([event for event, _ in received] == ['meta', 'delta', 'done'], f'unexpected stream {received}')

    data, _ = chat.api('/api/token-usage', 200)
    recover_at = data['personal']['recover_at']
    snapshot(chat, 55, limit=55, recover_at=recover_at)
    require(isinstance(recover_at, int), f'no recovery time at the quota limit: {data}')

    with stream(chat, request) as replay:
        require(list(replay)[-1][0] == 'done', 'replay failed at the quota limit')
    snapshot(chat, 55, limit=55, recover_at=recover_at)

    error, _ = chat.api('/api/chat', 429, question(chat, 'blocked'))
    require(error['code'] == 'personal_token_quota_exceeded' and error['recover_at'] == recover_at,
            f'unexpected quota rejection {error}')
    require(model.calls == {'cumulative': 1}, f'unexpected upstream requests {model.calls}')


def nonstream(chat, _model):
    chat.api('/api/chat', 200, question(chat, 'complete-body'))
    snapshot(chat, 25)
    chat.api('/api/chat', 200, question(chat, 'zero-body'))
    snapshot(chat, 25)
    chat.api('/api/chat', 200, question(chat, 'partial-body'))
    snapshot(chat, 31, missing=True)


def error_body(chat, _model):
    error, _ = chat.api('/api/chat', 502, question(chat, 'error-body'))
    snapshot(chat, 13)
    require(error['code'] == 'generation_failed' and '服务返回错误' in error['error'],
            f'unexpected generation error {error}')


def check_stream(chat, name, terminal):
    with stream(chat, question(chat, name, stream=True)) as events:
        received = list(events)
    require([event for event, _ in received] == ['meta', 'delta', terminal], f'unexpected stream {received}')


def no_final_output(chat, _model):
    check_stream(chat, 'no-final-output', 'done')
    snapshot(chat, 26, missing=True)


def interrupted(chat, _model):
    check_stream(chat, 'interrupted', 'error')
    snapshot(chat, 50, missing=True)


def error_stream(chat, _model):
    check_stream(chat, 'error-stream', 'error')
    snapshot(chat, 54)


CASES = {'cumulative-limit': cumulative_limit, 'nonstream': nonstream, 'error-body': error_body,
         'no-final-output': no_final_output, 'interrupted': interrupted, 'error-stream': error_stream}


def run_backend(name, binary, ports, cases):
    failures = 0
    for case in cases:
        with model_server() as model:
            models = [{'provider': 'deepseek', 'model': 'deepseek-flash', 'api': 'anthropic-messages',
                       'base_url': f'http://{HOST}:{model.server_port}/v1', 'api_key': 'local-test'}]
            options = {'personal_token_quota': 55} if case == 'cumulative-limit' else None
            try:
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
