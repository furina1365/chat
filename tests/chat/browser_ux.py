"""Run chat interface regressions in Chromium."""

import argparse
import base64
from contextlib import ExitStack
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
import os
from pathlib import Path
import subprocess
import threading
import time
import uuid

from tests.support.databases import HOST, start_databases
from tests.support.http import ROOT, chat_server, model_config
from tests.support.quota import model_server
from tests.support.registration import fixture


class GatedModel(BaseHTTPRequestHandler):
    def log_message(self, *_):
        pass

    def do_POST(self):
        if self.path.startswith("/control/"):
            gate = self.server.gates.get(self.path.removeprefix("/control/"))
            if gate is None:
                self.send_error(404)
                return
            gate.set()
            body = b'{"ok":true}'
            self.send_response(200)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)
            return
        if self.path != "/v1/chat/completions":
            self.send_error(404)
            return
        request = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream")
        self.end_headers()
        try:
            self.stream(request["messages"][-1]["content"])
            self.wfile.write(b'data: {"choices":[{"delta":{},"finish_reason":"stop"}]}\n\ndata: [DONE]\n\n')
            self.wfile.flush()
        except (BrokenPipeError, ConnectionResetError):
            pass

    def delta(self, **fields):
        event = json.dumps({"choices": [{"delta": fields}]}, ensure_ascii=False)
        self.wfile.write(f"data: {event}\n\n".encode())
        self.wfile.flush()


class ScrollModel(GatedModel):
    gate_names = ("release-turn-2", "release-mobile-2", "finish-mobile-2")

    def stream(self, prompt):
        if prompt == "请给我一份 80 项出行准备清单。":
            self.delta(content="## 出行准备清单\n\n")
            self.server.gates["release-mobile-2"].wait(10)
            items = ("核对证件和预订信息", "检查随身用品", "确认交通与住宿安排", "备份重要文件")
            self.delta(content="".join(f"{index + 1}. {items[index % len(items)]}\n" for index in range(80)))
            self.server.gates["finish-mobile-2"].wait(10)
            self.delta(content="\n## 最后总结\n\n出发前再核对一次证件、行程和随身用品。")
            return
        if prompt == "long-turn-2":
            self.delta(content="Opening paragraph of turn 2 response.\n\n")
            self.server.gates["release-turn-2"].wait(10)
            for index in range(45):
                self.delta(content=f"Paragraph {index}: streaming long output that overflows the visible chat viewport.\n\n")
                time.sleep(0.01)
            return
        replies = {
            "short-turn-1": "First short answer.",
            "short-turn-3": "Short final reply.",
            "mobile-turn-1": "Mobile first reply.\n\nLine two.",
        }
        self.delta(content=replies[prompt])


class ThinkingModel(GatedModel):
    gate_names = ("release-body", "release-done", "release-mid-open", "release-poll")

    def stream(self, prompt):
        if prompt == "stream-thinking-click":
            gate = self.server.gates["release-body"]
            for index in range(400):
                self.delta(reasoning_content=f"Reasoning step {index}: verifying stream stability.\n\n")
                if gate.wait(0.016):
                    break
            for index in range(8):
                self.delta(content=f"Answer chunk {index}. ")
                time.sleep(0.016)
        elif prompt == "stream-body-click":
            gate = self.server.gates["release-done"]
            for index in range(10):
                self.delta(reasoning_content=f"Pre-answer reasoning {index}.\n")
            for index in range(400):
                self.delta(content=f"Body chunk {index}. ")
                if gate.wait(0.016):
                    break
        elif prompt == "mid-think-open-overflow":
            gate = self.server.gates["release-mid-open"]
            for index in range(40):
                self.delta(reasoning_content=f"Pre-open reasoning paragraph {index}: overflowing collapsed box.\n\n")
            for index in range(400):
                self.delta(reasoning_content=f"Continued reasoning {index}.\n\n")
                if gate.wait(0.02):
                    break
            self.delta(content="Final answer after overflow.")
        elif prompt == "poll-thinking-keep-open":
            gate = self.server.gates["release-poll"]
            for index in range(25):
                self.delta(reasoning_content=f"Polled initial reasoning {index}.\n\n")
            for index in range(120):
                self.delta(reasoning_content=f"Polled reasoning step {index}.\n\n")
                if gate.wait(0.15):
                    break
            self.delta(content="Polled final answer.")
        else:
            raise ValueError(f"unknown thinking test case: {prompt}")


class ComposerModel(GatedModel):
    gate_names = ("release-recent-reply",)

    def stream(self, prompt):
        self.delta(content="answer")
        if prompt == "a follow-up in A":
            self.server.gates["release-recent-reply"].wait(12)


class AttachmentModel(GatedModel):
    gate_names = ()

    def stream(self, prompt):
        parts = prompt if isinstance(prompt, list) else [{"type": "text", "text": prompt}]
        text = " ".join(part["text"] for part in parts if part["type"] == "text")
        images = [part["image_url"]["url"] for part in parts if part["type"] == "image_url"]
        image = (ROOT / "postman/fixtures/chat-attachment.png").read_bytes()
        expected_image = "data:image/png;base64," + base64.b64encode(image).decode("ascii")
        if images == [expected_image] and "请对照图片和笔记。" in text and "attachment-e2e-notes" in text:
            self.delta(content="收到图片和笔记正文。")
        elif images == [expected_image] and "请再看一次图片。" in text:
            self.delta(content="收到追问中的图片。")
        elif not images and "请核对这份演示步骤。" in text and "attachment-e2e-notes" in text:
            self.delta(content="收到演示步骤和问题。")
        elif not images and "请阅读并概述这些附件的主要内容。" in text and "attachment-e2e-notes" in text:
            self.delta(content="收到单独发送的笔记。")
        else:
            self.delta(content="附件内容不符合预期。")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--server", type=Path, required=True)
    parser.add_argument("--chromium", type=Path, required=True)
    parser.add_argument("case", choices=("landing-page", "conversation-rename", "scroll-top-anchor",
                                         "thinking-toggle", "composer-and-sidebar", "chat-attachments"))
    args = parser.parse_args()
    server = args.server.resolve()

    with ExitStack() as stack:
        databases = start_databases(stack)
        handler = {
            "scroll-top-anchor": ScrollModel,
            "thinking-toggle": ThinkingModel,
            "composer-and-sidebar": ComposerModel,
            "chat-attachments": AttachmentModel,
        }.get(args.case)
        model_options = None
        models = None
        env = os.environ.copy()
        if handler:
            upstream = stack.enter_context(fixture(ThreadingHTTPServer((HOST, 0), handler)))
            upstream.gates = {name: threading.Event() for name in handler.gate_names}
            for gate in upstream.gates.values():
                stack.callback(gate.set)
            model_options = {"timeout_ms": 30000, "stream_idle_timeout_ms": 15000}
            env["CHAT_UPSTREAM_CONTROL_URL"] = f"http://{HOST}:{upstream.server_port}"
        else:
            upstream = stack.enter_context(model_server())
        if args.case == "chat-attachments":
            models = [model_config("text-only", upstream.server_port, 10),
                      {**model_config("vision", upstream.server_port, 10), "supports_image_input": True}]
        chat = stack.enter_context(chat_server(server, upstream, databases,
                                              model_options=model_options, models=models, serve_frontend=True))
        env["CHAT_TEST_SESSION_COOKIE"] = chat.cookie
        if args.case == "landing-page":
            username = f"landing_{uuid.uuid4().hex[:12]}"
            password = "landing-page-regression-pw"
            chat.api("/api/auth/register", 201, {"username": username, "password": password})
            version = subprocess.check_output([server, "--version"], text=True, timeout=5)
            tag = version.strip().rsplit(" (", 1)[0]
            env.update(CHAT_LANDING_USER=username, CHAT_LANDING_PASSWORD=password, CHAT_LANDING_TAG=tag)

        browser = Path(__file__).with_name(f"{args.case}-browser.cjs")
        return subprocess.run(["node", browser, f"http://{HOST}:{chat.port}/", args.chromium],
                              env=env, timeout=70).returncode


if __name__ == "__main__":
    raise SystemExit(main())
