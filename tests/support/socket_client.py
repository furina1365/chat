from tests.support.databases import HOST

import json


def send_chat(chat, peer, request):
    body = json.dumps(request).encode()
    peer.sendall((
        f"POST /api/chat HTTP/1.1\r\nHost: {HOST}:{chat.port}\r\n"
        f"Cookie: {chat.cookie}\r\nX-Chat-Request: 1\r\nContent-Type: application/json\r\n"
        f"Content-Length: {len(body)}\r\n\r\n"
    ).encode() + body)
