"""Capture test mail on a local, isolated TLS SMTP endpoint."""

from contextlib import contextmanager
from email import message_from_bytes
from itertools import takewhile
from pathlib import Path
import socketserver
import ssl
import subprocess
import tempfile

from tests.support.databases import HOST
from tests.support.registration import fixture


class SmtpInbox(socketserver.StreamRequestHandler):
    def handle(self):
        self.wfile.write(b"220 chat SMTP fixture\r\n")
        while line := self.rfile.readline():
            command = line.partition(b" ")[0].strip().upper()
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
                # Test recipients are simple addresses local to this fixture.
                if "/" not in recipient and "\\" not in recipient:
                    with tempfile.NamedTemporaryFile(dir=self.server.messages, delete=False) as message:
                        message.write(body)
                    Path(message.name).replace(self.server.messages / recipient)
            elif command == b"QUIT":
                self.wfile.write(b"221 Bye\r\n")
                return
            self.wfile.write(b"250 OK\r\n")


@contextmanager
def tls_inbox(root):
    certificate = root / "certificate.pem"
    key = root / "key.pem"
    subprocess.run(["openssl", "req", "-x509", "-newkey", "ec", "-pkeyopt", "ec_paramgen_curve:P-256",
                    "-noenc", "-days", "1", "-subj", f"/CN={HOST}", "-addext", f"subjectAltName=IP:{HOST}",
                    "-out", certificate, "-keyout", key], check=True, capture_output=True, timeout=15)
    tls = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    tls.load_cert_chain(certificate, key)

    with socketserver.ThreadingTCPServer((HOST, 0), SmtpInbox) as server:
        server.socket = tls.wrap_socket(server.socket, server_side=True)
        server.messages = root / "inbox"
        server.messages.mkdir()
        server.rejected_subject = None
        server.certificate = certificate
        with fixture(server) as inbox:
            yield inbox
