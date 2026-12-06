"""Launch Chromium against the real chat frontend with a deterministic model."""

import argparse
from contextlib import ExitStack
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
import os
from pathlib import Path
import subprocess

from tests.support.databases import HOST, start_databases
from tests.support.http import chat_server
from tests.support.registration import fixture

NARROW_CONTENT = "\n\n".join((
    "```text\n" + "code" * 120 + "\n```",
    "| " + "Wide column | " * 12 + "\n| " + "--- | " * 12 + "\n| " + "Value | " * 12,
    "$$\n" + "x^2+" * 30 + "1\n$$",
    "LongWord" * 90,
))

MARKDOWN = r"""## Rendering marker

- A list item
- [x] Task finished

> A quote

| Name | Value |
| --- | --- |
| Alpha | 1 |

~~removed~~

```unknown-language
inline $math$ stays literal
```

```html
<p>These are HTML bytes.</p>
```

```svg
<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 10 10"><circle cx="5" cy="5" r="4"/></svg>
```

Inline $x^2$ and an equation

$$
y = x^2
$$

<script>window.chatFixtureScriptRan = true</script>

<img src="/missing-fixture" onerror="window.chatFixtureScriptRan = true">

[Blocked scheme](javascript:alert%281%29)
[Allowed link](https://example.test/)

![Data text fixture](data:text/html,not-an-image)
![File fixture](file:///fixture/sandbox.png)
![Inline PNG fixture](data:image/png;base64,iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAYAAAAfFcSJAAAADUlEQVR4nGNgYGD4DwABBAEAX+XDSwAAAABJRU5ErkJggg==)
![HTTPS image fixture](https://example.test/image.png)

""" + NARROW_CONTENT + "\n\nRendering end marker\n"


class RenderingModel(BaseHTTPRequestHandler):
    def log_message(self, *_):
        pass

    def do_POST(self):
        if self.path != "/v1/chat/completions":
            self.send_error(404)
            return
        request = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
        if not request["stream"]:
            self.send_error(400)
            return

        parts = [MARKDOWN[:140], MARKDOWN[140:]]
        chunks = [
            {"choices": [{"delta": {"content": part}}]} for part in parts
        ] + [{"choices": [{"delta": {}, "finish_reason": "stop"}]}]
        wire = ("".join(f"data: {json.dumps(chunk)}\n\n" for chunk in chunks) + "data: [DONE]\n\n").encode()
        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream")
        self.send_header("Content-Length", str(len(wire)))
        self.end_headers()
        self.wfile.write(wire)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--server", type=Path, required=True)
    parser.add_argument("--chromium", type=Path, required=True)
    args = parser.parse_args()

    with ExitStack() as stack:
        databases = start_databases(stack)
        upstream = stack.enter_context(fixture(ThreadingHTTPServer((HOST, 0), RenderingModel)))
        chat = stack.enter_context(chat_server(args.server.resolve(), upstream, databases, serve_frontend=True))
        return subprocess.run(
            ["node", Path(__file__).with_name("rendering-browser.cjs"), f"http://{HOST}:{chat.port}/", args.chromium],
            env={**os.environ, "CHAT_TEST_SESSION_COOKIE": chat.cookie},
            timeout=80,
        ).returncode


if __name__ == "__main__":
    raise SystemExit(main())
