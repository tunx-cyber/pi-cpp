"""Exercise the real CLI against an isolated HTTPS endpoint and an ephemeral test CA."""

from http.server import BaseHTTPRequestHandler, HTTPServer
from pathlib import Path
import os
import ssl
import subprocess
import sys
import tempfile
import threading


class Endpoint(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def log_message(self, *args):
        pass

    def do_GET(self):
        if self.path == "/redirect/models":
            self.send_response(302)
            self.send_header("Location", f"http://127.0.0.1:{self.server.server_port}/models")
            self.send_header("Content-Length", "0")
            self.end_headers()
            return
        if self.path != "/v1/models" or self.headers.get("Authorization") != "Bearer test-key":
            self.send_error(400)
            return
        body = b'{"data":[{"id":"local-test"}]}'
        self.send_response(200)
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def do_POST(self):
        if self.path != "/v1/chat/completions":
            self.send_error(404)
            return
        self.rfile.read(int(self.headers["Content-Length"]))
        # Split status, headers, chunk delimiters and SSE data across TLS records.
        data = b'data: {"choices":[{"delta":{"content":"tls-ok"},"finish_reason":"stop"}]}\n\n'
        data += b"data: [DONE]\n\n"
        response = b"HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n"
        response += b"%x\r\n" % len(data) + data + b"\r\n0\r\n\r\n"
        for index in range(0, len(response), 3):
            self.wfile.write(response[index : index + 3])


def test_cli(directory, client, openssl):
    cert, key = directory / "cert.pem", directory / "key.pem"
    (directory / ".env").touch()
    config = directory / "openssl.cnf"
    config.write_text(
        "[req]\nprompt=no\ndistinguished_name=dn\nx509_extensions=ext\n"
        "[dn]\nCN=localhost\n[ext]\nsubjectAltName=DNS:localhost\n"
        "basicConstraints=critical,CA:TRUE\n",
        encoding="ascii",
    )
    subprocess.run(
        [openssl, "req", "-x509", "-newkey", "rsa:2048", "-nodes", "-days", "1",
         "-config", config, "-keyout", key, "-out", cert],
        check=True, capture_output=True,
    )
    context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    context.load_cert_chain(cert, key)
    with HTTPServer(("127.0.0.1", 0), Endpoint) as server:
        server.socket = context.wrap_socket(server.socket, server_side=True)
        worker = threading.Thread(target=server.serve_forever, daemon=True)
        worker.start()

        def request(host, path, trusted, expected):
            # Use a private HOME and a fresh environment, including for failed handshakes.
            env = {k: os.environ[k] for k in ("PATH", "UBSAN_OPTIONS", "ASAN_OPTIONS", "TSAN_OPTIONS")
                   if k in os.environ}
            env.update(HOME=str(directory), PI_API_KEY="test-key",
                       PI_BASE_URL=f"https://{host}:{server.server_port}/{path}")
            if trusted:
                env["SSL_CERT_FILE"] = str(cert)
            result = subprocess.run([client, "hello"], cwd=directory, env=env, text=True,
                                    capture_output=True, timeout=10)
            if expected not in result.stdout + result.stderr:
                raise AssertionError(f"Expected {expected!r}, received {result.stdout!r} {result.stderr!r}")

        try:
            request("localhost", "v1", True, "tls-ok")
            request("localhost", "v1", False, "TLS certificate verification failed")
            request("127.0.0.1", "v1", True, "TLS certificate verification failed")
            request("localhost", "redirect", True, "HTTPS downgrade blocked")
        finally:
            server.shutdown()
            worker.join()


if __name__ == "__main__":
    with tempfile.TemporaryDirectory(prefix="pi-tls-") as tmp:
        test_cli(Path(tmp), Path(sys.argv[1]).resolve(), sys.argv[2])
