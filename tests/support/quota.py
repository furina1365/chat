from collections import Counter
from contextlib import contextmanager
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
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


def question(chat, content, *, stream=False):
    data, _ = chat.api('/api/conversations', 201, {'title': content})
    return {'conversation_id': data['conversation']['id'], 'request_id': uuid.uuid4().hex,
            'provider': 'deepseek', 'model': 'deepseek-flash', 'stream': stream, 'content': content}
