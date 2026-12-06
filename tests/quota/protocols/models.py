"""Deterministic Messages and Responses endpoints for quota settlement tests."""

from http.server import BaseHTTPRequestHandler
import json


class RecordingModel(BaseHTTPRequestHandler):
    def log_message(self, *_):
        pass

    def record(self, question):
        with self.server.capture_lock, self.server.calls.open("a", encoding="utf-8") as output:
            print(json.dumps(question), file=output)


class MessagesModel(RecordingModel):
    def do_POST(self):
        if self.path != '/v1/messages':
            self.send_error(404)
            return
        request = json.loads(self.rfile.read(int(self.headers['Content-Length'])))
        question = request['messages'][-1]['content']
        self.record(question)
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
        elif question == 'cache-creation-details':
            usage = {'input_tokens': 10, 'cache_creation_input_tokens': None, 'output_tokens': 7,
                     'cache_creation': {'ephemeral_5m_input_tokens': 3, 'ephemeral_1h_input_tokens': 4}}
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


class ResponsesModel(RecordingModel):
    def do_POST(self):
        if self.path != '/v1/responses':
            self.send_error(404)
            return
        request = json.loads(self.rfile.read(int(self.headers['Content-Length'])))
        content = request['input'][0]['content']
        self.record(content)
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
