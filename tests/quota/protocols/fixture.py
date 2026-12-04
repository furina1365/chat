"""Run a quota protocol GoogleTest suite with isolated databases and model fixtures."""

import argparse
from contextlib import ExitStack, contextmanager
from http.server import ThreadingHTTPServer
import os
from pathlib import Path
import tempfile
import threading

from tests.quota.protocols.models import MessagesModel, ResponsesModel
from tests.support import gtest
from tests.support.http import HOST, chat_server, model_config
from tests.support.databases import start_databases


@contextmanager
def model_server(handler, calls):
    with ThreadingHTTPServer((HOST, 0), handler) as model:
        model.calls = calls
        model.calls.touch()
        model.capture_lock = threading.Lock()
        thread = threading.Thread(target=model.serve_forever, kwargs={"poll_interval": 0.05})
        thread.start()
        try:
            yield model
        finally:
            model.shutdown()
            thread.join()


def main():
    protocols = {
        "messages": (MessagesModel, "anthropic-messages", "Messages", 55),
        "responses": (ResponsesModel, "openai-responses", "Responses", 18),
    }
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--server", required=True, type=Path)
    parser.add_argument("--protocol", required=True, choices=protocols)
    parser.add_argument("binary", type=Path)
    args = parser.parse_args()
    handler, api, suite, limit = protocols[args.protocol]
    failures = 0

    with ExitStack() as stack:
        databases = start_databases(stack)
        root = Path(stack.enter_context(tempfile.TemporaryDirectory(prefix="chat-quota-protocol-")))
        for name, settings, test_filter in (
            ("standard", {}, f"{suite}QuotaTest.*"),
            ("limit", {"personal_token_quota": limit}, f"{suite}QuotaLimitTest.*"),
        ):
            with model_server(handler, root / f"{name}.jsonl") as upstream:
                model = model_config("deepseek-flash", upstream.server_port, 5)
                model.update(provider="deepseek", api=api)
                with chat_server(args.server.resolve(), upstream, databases,
                                 models=[model], server_options=settings) as chat:
                    env = {
                        **os.environ,
                        "CHAT_TEST_PORT": str(chat.port),
                        "CHAT_TEST_QUOTA_CALLS": str(upstream.calls),
                        "CHAT_TEST_QUOTA_RUN": f"{args.protocol}_{name}",
                    }
                    result = gtest.run(
                        [args.binary.resolve(), f"--gtest_filter={test_filter}"], env=env, timeout=80)
                    failures += result.returncode != 0
    return int(bool(failures))


if __name__ == "__main__":
    raise SystemExit(main())
