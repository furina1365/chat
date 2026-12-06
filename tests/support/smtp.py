"""Capture test mail on a local, isolated TLS SMTP endpoint."""

from base64 import b64encode
from contextlib import contextmanager
from email import message_from_bytes
from itertools import takewhile
from pathlib import Path
import socket
import socketserver
import ssl
import subprocess
import tempfile

from tests.support.databases import HOST
from tests.support.registration import fixture


class SmtpInbox(socketserver.StreamRequestHandler):
    def handle(self):
        authenticated = self.server.auth_plain is None
        encrypted = not self.server.starttls
        self.wfile.write(b"220 chat SMTP fixture\r\n")
        while line := self.rfile.readline():
            command, _, arguments = line.strip().partition(b" ")
            command = command.upper()
            if not encrypted:
                if command == b"EHLO":
                    self.wfile.write(b"250-chat SMTP fixture\r\n250 STARTTLS\r\n")
                elif command == b"STARTTLS":
                    self.wfile.write(b"220 Begin TLS\r\n")
                    self.finish()
                    self.request = self.server.tls.wrap_socket(self.request, server_side=True)
                    self.setup()
                    encrypted = True
                else:
                    self.wfile.write(b"530 STARTTLS required\r\n")
                continue
            if self.server.auth_plain is not None:
                if command == b"EHLO":
                    self.wfile.write(b"250-chat SMTP fixture\r\n250 AUTH PLAIN\r\n")
                    continue
                if command == b"AUTH":
                    mechanism, _, token = arguments.partition(b" ")
                    if mechanism.upper() != b"PLAIN":
                        self.wfile.write(b"504 Unsupported fixture authentication\r\n")
                        continue
                    if not token:
                        self.wfile.write(b"334 \r\n")
                        token = self.rfile.readline().strip()
                    authenticated = token == self.server.auth_plain
                    response = b"235 Authenticated\r\n" if authenticated else b"535 Authentication failed\r\n"
                    self.wfile.write(response)
                    continue
                if command == b"MAIL" and not authenticated:
                    self.wfile.write(b"530 Authentication required\r\n")
                    continue
            if command == b"DATA":
                self.wfile.write(b"354 Send message\r\n")
                lines = iter(self.rfile.readline, b"")
                body = b"".join(takewhile(lambda line: line != b".\r\n", lines))
                headers = message_from_bytes(body)
                if self.server.rejected_subject and headers["Subject"] == self.server.rejected_subject:
                    self.wfile.write(b"554 Message rejected by fixture\r\n")
                    continue
                self.server.message = body.decode()
                recipient = headers["To"].strip("<>")
                if self.server.before_delivery is not None:
                    self.server.before_delivery(recipient)
                # Test recipients are simple addresses local to this fixture.
                if "/" not in recipient and "\\" not in recipient:
                    with tempfile.NamedTemporaryFile(dir=self.server.messages, delete=False) as message:
                        message.write(body)
                    Path(message.name).replace(self.server.messages / recipient)
            elif command == b"QUIT":
                self.wfile.write(b"221 Bye\r\n")
                return
            self.wfile.write(b"250 OK\r\n")


class Ipv6SmtpServer(socketserver.ThreadingTCPServer):
    address_family = socket.AF_INET6


@contextmanager
def tls_inbox(root, credentials=None, *, before_delivery=None, starttls=False, host=HOST):
    certificate = root / "certificate.pem"
    key = root / "key.pem"
    subprocess.run(["openssl", "req", "-x509", "-newkey", "ec", "-pkeyopt", "ec_paramgen_curve:P-256",
                    "-noenc", "-days", "1", "-subj", f"/CN={host}", "-addext", f"subjectAltName=IP:{host}",
                    "-out", certificate, "-keyout", key], check=True, capture_output=True, timeout=15)
    tls = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    tls.load_cert_chain(certificate, key)

    server_class = Ipv6SmtpServer if host == "::1" else socketserver.ThreadingTCPServer
    with server_class((host, 0), SmtpInbox) as server:
        if not starttls:
            server.socket = tls.wrap_socket(server.socket, server_side=True)
        server.tls = tls
        server.starttls = starttls
        server.messages = root / "inbox"
        server.messages.mkdir()
        server.rejected_subject = None
        server.before_delivery = before_delivery
        server.auth_plain = None if credentials is None else b64encode(
            b"\0" + credentials[0].encode() + b"\0" + credentials[1].encode())
        server.certificate = certificate
        with fixture(server) as inbox:
            yield inbox
