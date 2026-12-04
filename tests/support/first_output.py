from http.server import BaseHTTPRequestHandler
import json
import select
from tests.support import http as SUITE
HOST = SUITE.HOST
require = SUITE.require
wait_for = SUITE.wait_for


MODEL_CASES = {
    "first-reasoning", "first-content", "first-after-whitespace",
    "length-content", "length-reasoning", "unexpected-end", "short-body",
    "zero-output", "regenerate-failed", "regenerate-stopped",
}

FIRST_TEXT = "first fragment"


WHITESPACE = " \n\t"


class Model(BaseHTTPRequestHandler):
    def log_message(self, *_):
        pass

    def do_POST(self):
        request = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
        question = request["messages"][-1]["content"]
        case = question.partition(":")[0]
        if self.path != "/v1/chat/completions" or not request["stream"] or case not in MODEL_CASES:
            self.send_error(400)
            return
        with self.server.calls_lock:
            self.server.calls[question] += 1
            attempt = self.server.calls[question]
        try:
            self.send_response(200)
            self.send_header("Content-Type", "text/event-stream")
            if case == "short-body":
                self.send_header("Content-Length", "4096")
            self.end_headers()
            field = "reasoning_content" if case.endswith("reasoning") else "content"
            if case.startswith("first-"):
                self.delta({field: ""})
                if case == "first-after-whitespace":
                    self.delta({field: WHITESPACE})
                self.delta({field: FIRST_TEXT})
                self.wait_for_disconnect()
            elif case.startswith("length-"):
                self.delta({field: FIRST_TEXT})
                self.end_stream("length")
            elif case in ("unexpected-end", "short-body"):
                self.delta({field: FIRST_TEXT})
                self.send('{"choices":[{"delta":{},"finish_reason":"length"}]}')
            elif case == "zero-output" and attempt == 1:
                self.send('{"error":{"message":"mock failure"}}')
            elif case == "zero-output" or attempt == 1:
                self.delta({"content": "saved answer"})
                self.end_stream("stop")
            else:
                self.delta({"content": "alternate fragment"})
                if case == "regenerate-failed":
                    self.send('{"error":{"message":"mock failure"}}')
                else:
                    self.wait_for_disconnect()
        except (BrokenPipeError, ConnectionResetError):
            pass

    def send(self, payload):
        self.wfile.write(f"data: {payload}\n\n".encode())

    def delta(self, delta):
        self.send(json.dumps({"choices": [{"delta": delta}]}))

    def end_stream(self, reason):
        self.send(json.dumps({"choices": [{"delta": {}, "finish_reason": reason}]}))
        self.send("[DONE]")

    def wait_for_disconnect(self):
        while not self.server.stopping.is_set():
            if select.select([self.connection], [], [], 0.02)[0] and not self.connection.recv(1):
                return


def history(chat, conversation):
    return chat.api(f"/api/conversation?id={conversation}", 200)[0]


def settled_history(chat, conversation):
    def finished():
        data = history(chat, conversation)
        return data if data["conversation"]["active_message_id"] is None else None
    return wait_for("history to record the terminal state", 3, finished)
