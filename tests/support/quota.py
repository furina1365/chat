import argparse
from collections import Counter
from concurrent.futures import ThreadPoolExecutor
from contextlib import ExitStack, contextmanager
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import http.client
import json
from pathlib import Path
import subprocess
import threading
import uuid
from tests.support import http as SUITE

HOST = SUITE.HOST
require = SUITE.require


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


def run_backend(name, binary, databases, cases, model_factory, api, options_by_case):
    failures = 0
    for case, test in cases.items():
        with model_factory() as model:
            models = [{'provider': 'deepseek', 'model': 'deepseek-flash', 'api': api,
                       'base_url': f'http://{HOST}:{model.server_port}/v1', 'api_key': 'local-test'}]
            try:
                options = options_by_case.get(case)
                with SUITE.chat_server(binary, model, databases, models=models, server_options=options) as chat:
                    test(chat, model)
            except Exception as error:
                print(f'FAIL {name}/{case}: {error}', flush=True)
                failures += 1
            else:
                print(f'PASS {name}/{case}', flush=True)
    return failures


def run_suite(description, cases, model_factory, api, options_by_case):
    parser = argparse.ArgumentParser(description=description)
    parser.add_argument('--reactor', type=Path)
    parser.add_argument('--proactor', type=Path)
    parser.add_argument('--case', action='append', choices=cases)
    args = parser.parse_args()
    backends = {name: getattr(args, name).resolve() for name in ('reactor', 'proactor') if getattr(args, name)}
    if not backends:
        parser.error("provide at least one of --reactor and --proactor")
    for name, binary in backends.items():
        actual = subprocess.check_output([binary, '--network-backend'], text=True, timeout=5).strip()
        require(actual == name, f'--{name} received a {actual} binary')
    selected = {case: cases[case] for case in args.case or cases}
    with ExitStack() as stack, ThreadPoolExecutor(max_workers=2) as pool:
        databases = SUITE.start_databases(stack)
        futures = [pool.submit(run_backend, name, binary, databases, selected, model_factory, api, options_by_case)
                   for name, binary in backends.items()]
        failures = sum(future.result() for future in futures)
    print(f'{2 * len(selected) - failures} passed, {failures} failed')
    return int(failures > 0)
